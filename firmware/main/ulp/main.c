/*
 * LP-core pulse counter for the two water-meter reed inputs (GPIO0 / GPIO1).
 *
 * ARCHITECTURE
 * ------------
 * The HP (main) core sleeps most of the time (Zigbee sleepy end device, light
 * sleep between polls) and must not lose pulses while it is asleep or busy
 * writing to flash (during a flash erase/write the ESP-IDF masks CPU
 * interrupts, so an HP-side interrupt handler can miss an edge entirely).
 *
 * Therefore the pulse counting lives on the LP (ULP RISC-V) core, which keeps
 * running independently of the HP core. The LP core only counts; everything
 * else (NVS persistence, flow/leak calculation, Zigbee reporting) stays on the
 * HP core.
 *
 * WAKE MODEL (why halt, and not a polling loop or wait_for_intr())
 * ---------------
 * The LP program is *restartable*: it runs once per wakeup and must call
 * ulp_lp_core_halt() (directly, or by returning from main()) to hand control
 * back to the hardware wake sources. This was forced by two findings on the
 * bench:
 *   1. A busy polling loop is frozen while the HP core is in light sleep: the
 *      LP domain is gated during HP sleep, so a `for(;;) { poll; delay; }`
 *      loop silently stops counting as soon as the HP core dozes off.
 *   2. ulp_lp_core_wait_for_intr() (a plain WFI) does not wake the LP core on
 *      an LP GPIO edge in IDF v5.5.6 - pulses were never counted that way.
 * The working pattern is hardware wake sources: the LP core halts, and the
 * PMU wakes it on the configured sources (LP_IO edge, LP timer).
 *
 * STATE MACHINE (per reed pin)
 * -------------
 *   IDLE      pin armed for NEGEDGE (1 -> 0 = reed closes to GND), LP core
 *             halted, ~0 uA.
 *   EDGE      LP_IO wake: the level left its confirmed value -> mark the pin
 *             as a closure candidate, arm the LP timer for `debounce_us`,
 *             halt again.
 *   VERIFY    LP_TIMER wake: re-read the level. A pin that is STILL at the
 *             new level is confirmed:
 *               - 1 -> 0 (still closed after the window) : one litre;
 *               - 0 -> 1 (still open)                    : release confirmed.
 *             The pin trigger is then moved to the NEXT transition (POSEDGE
 *             while closed, NEGEDGE while open) so a reed that stays closed
 *             never wakes the core in a loop.
 *
 * Counting only a *verified* 1 -> 0 keeps EMI and contact bounce out: on the
 * bench a floating wire produced 10+ edges/s on the old edge-ISR design, and
 * a stuck reed (permanent LOW) produces no 1 -> 0 transition at all, so it
 * neither counts nor re-triggers.
 *
 * STATE AND RESTARTS
 * -------------
 * ulp_lp_core_halt() fully resets the LP core: main() runs again from the top
 * on every wakeup. All state below therefore lives in plain LP RAM, which is
 * *retained* across halts/wakeups (and across HP deep sleep). Notes:
 *   - The C initializers (state0 = 1, ...) are applied only once, when the HP
 *     core loads the binary - NOT on every LP restart.
 *   - On the very first run `initialized == 0`, so the stable levels are
 *     synchronised to the real pin levels instead of assuming "open".
 *   - The HP core resets pulse0/pulse1 to 0 before starting the core, then
 *     reads them over shared memory and mirrors the deltas into its own NVS
 *     backed counters (see main/meter_lp.c).
 *
 * The HP-side loader and reader live in main/meter_lp.c.
 */
#include <stdint.h>
#include <stdbool.h>

#include "ulp_lp_core.h"
#include "ulp_lp_core_utils.h"
#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_interrupts.h"
#include "ulp_lp_core_lp_timer_shared.h"

/*
 * Wake-cause bits returned by ulp_lp_core_get_wakeup_cause(). The values
 * mirror LP_CORE_LL_WAKEUP_SOURCE_* from the IDF LP-core HAL; they are
 * repeated here because the LP program cannot include HP-side headers.
 */
#define CAUSE_LP_IO    (1UL << 2)
#define CAUSE_LP_TIMER (1UL << 4)

/*
 * State shared with the HP core over LP RAM. The HP accesses these symbols
 * through the generated ulp_meter.h (prefixed with ulp_) - renaming any of
 * them requires updating main/meter_lp.c as well.
 */
uint32_t pulse0;             /* Confirmed pulses on GPIO0 (one count = 1 litre). */
uint32_t pulse1;             /* Confirmed pulses on GPIO1. */
uint32_t state0 = 1;         /* Last confirmed level of GPIO0, 1 = open. */
uint32_t state1 = 1;         /* Last confirmed level of GPIO1. */
uint32_t cand0;              /* GPIO0 has an unverified level transition. */
uint32_t cand1;              /* GPIO1 has an unverified level transition. */
uint32_t events;             /* Pulses accumulated since the last HP wake. */
uint32_t debounce_us = 50000;/* Settled-level window; the HP seeds it from
                              * VEDGA_DEBOUNCE_MS_DEFAULT (NVS-configurable). */
uint32_t wake_threshold;     /* Wake the HP after N pulses; 0 = wake on every
                              * pulse. The HP may raise it to batch wakes. */
uint32_t boot_flag;          /* 0xA5 while the LP program is alive; lets the HP
                              * verify that the LP core actually started. */
uint32_t wake_count;         /* Diagnostics: total number of LP wakeups. */
uint32_t initialized;        /* Non-zero once state0/state1 hold real levels. */

/**
 * Map a logical channel number (0 = GPIO0/meter 1, 1 = GPIO1/meter 2) to its
 * LP IO number.
 *
 * @param pin Channel index, 0 or 1.
 * @return The corresponding lp_io_num_t for ulp_lp_core_gpio_* calls.
 */
static lp_io_num_t pin_io(int pin)
{
    return pin ? LP_IO_NUM_1 : LP_IO_NUM_0;
}

/**
 * Read the current input level of a reed channel.
 *
 * @param pin Channel index, 0 or 1.
 * @return 1 if the input is high (reed open, internal pull-up), 0 if low
 *         (reed closed to GND).
 */
static uint32_t pin_level(int pin)
{
    return pin ? ulp_lp_core_gpio_get_level(LP_IO_NUM_1)
               : ulp_lp_core_gpio_get_level(LP_IO_NUM_0);
}

/**
 * Arm a pin's trigger for its NEXT expected transition.
 *
 * The trigger type always points away from the confirmed level: an open reed
 * (stable = 1) waits for the closing falling edge (NEGEDGE), a closed reed
 * (stable = 0) waits for the release (POSEDGE). This way a reed that stays
 * closed (slow filling, or a stuck contact) never re-wakes the LP core.
 *
 * @param pin    Channel index, 0 or 1.
 * @param stable Currently confirmed level of that pin (1 = open, 0 = closed).
 */
static void pin_set_trigger(int pin, uint32_t stable)
{
    ulp_lp_core_gpio_intr_enable(pin_io(pin),
                                 stable ? GPIO_INTR_NEGEDGE : GPIO_INTR_POSEDGE);
}

/**
 * Verification pass (runs after the debounce window): a pin marked as a
 * candidate is counted only if its level really settled.
 *
 * On the bench this check is what keeps noise out: with the old HP-side edge
 * interrupt a floating wire generated 10+ edges per second, and every one of
 * them became a litre. Here a transition only counts if the level is still
 * away from the confirmed state after the whole debounce window.
 *
 * @param[in]     pin   Channel index, 0 or 1.
 * @param[in,out] state Confirmed level; updated when the transition settles.
 * @param[in,out] cand  Candidate flag; always cleared (verified or not).
 * @param[in,out] pulse Pulse counter; incremented only for a confirmed 1 -> 0.
 */
static void verify_pin(int pin, uint32_t *state, uint32_t *cand, uint32_t *pulse)
{
    if (!*cand) {
        return;
    }
    *cand = 0;

    uint32_t level = pin_level(pin);
    if (level != *state) {
        *state = level;
        if (level == 0) {
            (*pulse)++; /* Confirmed 1 -> 0: the reed really closed: one litre. */
            events++;
        }
    }
}

/**
 * Edge pass (runs right after an LP_IO wake): mark a pin as a candidate if
 * its level no longer matches the confirmed state. The actual counting is
 * deferred to verify_pin() after the debounce window, so a bouncing contact
 * produces at most one candidate per window instead of one count per edge.
 *
 * @param[in]     pin   Channel index, 0 or 1.
 * @param[in]     state Confirmed level of that pin.
 * @param[in,out] cand  Candidate flag; set when a transition is in progress.
 */
static void mark_pin(int pin, uint32_t *state, uint32_t *cand)
{
    *cand = (pin_level(pin) != *state) ? 1u : 0u;
}

/**
 * LP program entry point. Runs once per wakeup (LP_IO edge, LP timer alarm,
 * or the initial HP start) and always ends by returning - the LP startup code
 * then halts the core until the next hardware event.
 *
 * The function never blocks for the debounce: instead of busy-waiting it
 * arms the LP timer and returns, so the core draws ~0 uA for the whole
 * debounce window.
 */
int main(void)
{
    boot_flag = 0xA5; /* Tell the HP core the LP program is alive. */
    wake_count++;

    /*
     * Pad and LP IO clock setup.
     * rtc_gpio_init() on the HP core only selects the pad function; the LP IO
     * clock that feeds the level sampler and the interrupt logic is enabled
     * HERE. Without these calls the LP core reads a constant level and never
     * sees an edge - on the bench the counter stayed at zero until this was
     * added. The internal pull-up biases the open reed line high; the reed
     * contacts are dry contacts without external resistors.
     */
    ulp_lp_core_gpio_init(LP_IO_NUM_0);
    ulp_lp_core_gpio_init(LP_IO_NUM_1);
    ulp_lp_core_gpio_output_disable(LP_IO_NUM_0);
    ulp_lp_core_gpio_output_disable(LP_IO_NUM_1);
    ulp_lp_core_gpio_pullup_enable(LP_IO_NUM_0);
    ulp_lp_core_gpio_pullup_enable(LP_IO_NUM_1);

    /* The startup code calls ulp_lp_core_update_wakeup_cause() before main(),
     * so the cause bitmap is already up to date. */
    uint32_t cause = ulp_lp_core_get_wakeup_cause();

    if (!initialized) {
        /*
         * Cold start (power-on or fresh binary load): take the current levels
         * as confirmed. A reed that is closed at power-on must not be counted
         * as a pulse - it was closed before we started watching.
         */
        state0 = pin_level(0);
        state1 = pin_level(1);
        initialized = 1;
    } else if (cause & CAUSE_LP_TIMER) {
        /*
         * Verification pass: the debounce window has elapsed. Clear the timer
         * status first, otherwise the next halt -> wake cycle would report a
         * stale LP_TIMER cause and skip the edge pass below.
         */
        ulp_lp_core_lp_timer_intr_clear();
        verify_pin(0, &state0, &cand0, &pulse0);
        verify_pin(1, &state1, &cand1, &pulse1);
    } else if (cause & CAUSE_LP_IO) {
        /*
         * Edge pass: a reed started to move. Only a pin whose level differs
         * from its confirmed state becomes a candidate; the other pin is left
         * alone so a simultaneous edge on one pin does not count the other.
         */
        mark_pin(0, &state0, &cand0);
        mark_pin(1, &state1, &cand1);
    }

    if (cand0 || cand1) {
        /*
         * A transition is in progress: schedule the verification and power
         * down for the whole debounce window instead of busy-waiting.
         * Returning from main() runs the startup epilogue, which halts the
         * core; the LP timer alarm then restarts the program.
         */
        ulp_lp_core_lp_timer_intr_enable(true);
        ulp_lp_core_lp_timer_set_wakeup_time(debounce_us);
        return 0;
    }

    /*
     * Nothing in progress: arm each pin for its next transition and go idle.
     * The LP timer is left unarmed, so the core stays halted until a reed
     * actually moves (the LP_IO wake source is configured by the HP core).
     */
    pin_set_trigger(0, state0);
    pin_set_trigger(1, state1);
    ulp_lp_core_lp_timer_intr_clear();

    /*
     * Wake the HP core when pulses are pending. The HP re-reads pulse0/pulse1
     * over shared memory, updates the Zigbee attributes and persists the
     * counters. wake_threshold lets the HP batch several litres into one
     * wakeup (0 = wake on every litre, the current setting).
     */
    if (events && (wake_threshold == 0 || events >= wake_threshold)) {
        events = 0;
        ulp_lp_core_wakeup_main_processor();
    }

    return 0; /* The startup code halts the core; LP_IO wakes us next. */
}
