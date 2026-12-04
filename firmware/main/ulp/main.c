/*
 * LP-core pulse counter for the two reed inputs (GPIO0 / GPIO1).
 *
 * Hybrid FSM (minimum power + solid debounce), restartable model:
 *   - idle: both pins trigger on NEGEDGE (1 -> 0), LP core halted (~0 uA);
 *   - LP_IO wake (reed starts to close): mark a candidate, arm the LP timer
 *     for `debounce_us`, halt;
 *   - LP_TIMER wake: verify the settled level. A confirmed 1 -> 0 counts one
 *     litre; the pin trigger is then moved to the next transition (POSEDGE
 *     while closed, NEGEDGE while open) so a stuck reed never loops.
 *
 * The program restarts on every wakeup (`ulp_lp_core_halt()` fully resets the
 * core); the state below lives in LP RAM and is retained between runs. The
 * HP core reads pulse0/pulse1 over shared memory, persists them in NVS and
 * reports over Zigbee - the LP core only counts.
 */
#include <stdint.h>
#include <stdbool.h>

#include "ulp_lp_core.h"
#include "ulp_lp_core_utils.h"
#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_interrupts.h"
#include "ulp_lp_core_lp_timer_shared.h"

/* Wake cause bits, mirror of LP_CORE_LL_WAKEUP_SOURCE_* (ulp_lp_core_utils.c). */
#define CAUSE_LP_IO    (1UL << 2)
#define CAUSE_LP_TIMER (1UL << 4)

/* ---- shared with the HP core (do not rename without updating meter_lp.c) ---- */
uint32_t pulse0;             /* confirmed pulses, pin 0 (GPIO0) */
uint32_t pulse1;             /* confirmed pulses, pin 1 (GPIO1) */
uint32_t state0 = 1;         /* last confirmed level, 1 = open */
uint32_t state1 = 1;
uint32_t cand0;              /* closure candidate, waiting for verification */
uint32_t cand1;
uint32_t events;             /* pulses since the last HP wake */
uint32_t debounce_us = 50000;
uint32_t wake_threshold;     /* 0 = wake the HP on every pulse */
uint32_t boot_flag;          /* 0xA5 while the LP program is alive */
uint32_t wake_count;         /* diagnostics: LP wakes so far */
uint32_t initialized;        /* stable synced to the real pin levels */

static lp_io_num_t pin_io(int pin)
{
    return pin ? LP_IO_NUM_1 : LP_IO_NUM_0;
}

static uint32_t pin_level(int pin)
{
    return pin ? ulp_lp_core_gpio_get_level(LP_IO_NUM_1)
               : ulp_lp_core_gpio_get_level(LP_IO_NUM_0);
}

/* Point the pin trigger at the NEXT transition for its confirmed level. */
static void pin_set_trigger(int pin, uint32_t stable)
{
    ulp_lp_core_gpio_intr_enable(pin_io(pin),
                                 stable ? GPIO_INTR_NEGEDGE : GPIO_INTR_POSEDGE);
}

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
            (*pulse)++;
            events++;
        }
    }
}

static void mark_pin(int pin, uint32_t *state, uint32_t *cand)
{
    *cand = (pin_level(pin) != *state) ? 1u : 0u;
}

int main(void)
{
    boot_flag = 0xA5;
    wake_count++;

    /* LP IO clock + pad setup (rtc_gpio_init on the HP only selects the pad
     * function; without this the level reads and interrupts are dead). */
    ulp_lp_core_gpio_init(LP_IO_NUM_0);
    ulp_lp_core_gpio_init(LP_IO_NUM_1);
    ulp_lp_core_gpio_output_disable(LP_IO_NUM_0);
    ulp_lp_core_gpio_output_disable(LP_IO_NUM_1);
    ulp_lp_core_gpio_pullup_enable(LP_IO_NUM_0);
    ulp_lp_core_gpio_pullup_enable(LP_IO_NUM_1);

    uint32_t cause = ulp_lp_core_get_wakeup_cause();

    if (!initialized) {
        /* Cold start (power-on / fresh load): sync to the real levels. */
        state0 = pin_level(0);
        state1 = pin_level(1);
        initialized = 1;
    } else if (cause & CAUSE_LP_TIMER) {
        /* Verification pass for the pins marked on the edge. */
        ulp_lp_core_lp_timer_intr_clear();
        verify_pin(0, &state0, &cand0, &pulse0);
        verify_pin(1, &state1, &cand1, &pulse1);
    } else if (cause & CAUSE_LP_IO) {
        /* Edge pass: a pin whose level left its confirmed state becomes a
         * candidate for the timer verification. */
        mark_pin(0, &state0, &cand0);
        mark_pin(1, &state1, &cand1);
    }

    if (cand0 || cand1) {
        /* Something is mid-transition: wait out the bounce and verify. */
        ulp_lp_core_lp_timer_intr_enable(true);
        ulp_lp_core_lp_timer_set_wakeup_time(debounce_us);
        return 0; /* startup halts; the LP timer wakes us */
    }

    /* Idle: catch the next real transition on each pin. */
    pin_set_trigger(0, state0);
    pin_set_trigger(1, state1);
    ulp_lp_core_lp_timer_intr_clear();

    if (events && (wake_threshold == 0 || events >= wake_threshold)) {
        events = 0;
        ulp_lp_core_wakeup_main_processor();
    }

    return 0; /* startup halts; LP_IO wakes us on the next edge */
}
