/*
 * Pure logic of the LP-core pulse counter and software timer table.
 *
 * No ESP-IDF or peripheral headers here: every hardware access goes through
 * lpc_hal.h, which the LP adapter implements on the device and CMock replaces
 * in host tests.
 *
 * The LP program runs once per wakeup (ulp_lp_core_halt() restarts it), so the
 * whole state lives in `lpc_shared` - plain LP RAM, retained across halts and
 * readable by the HPC through the generated ulp_*.h header.
 *
 * Timer table: LPC_MAX_TIMERS one-shot timers, each a uint32 cell holding the
 * remaining time in milliseconds (0 = inactive). Ids 0 and 1 are the debounce
 * timers of the reed channels, ids LPC_HP_TIMER_FIRST.. belong to the HPC and
 * LPC_HEARTBEAT_TIMER re-arms itself to prove liveness. Cells are written by
 * the LP core only. The HPC asks for a change by writing req_ms[i] and bumping
 * req_gen[i]; the LP core copies the request into the cell and echoes the
 * generation in applied_gen[i].
 *
 * Time accounting: on every run the elapsed time is measured with the free
 * running hardware counter, not with the interval that was requested from the
 * alarm. A wakeup caused by a reed edge or by an HPC request therefore never
 * shifts the timers.
 */

#include <stdint.h>

#include "sdkconfig.h"

#include "lpc_core.h"
#include "lpc_hal.h"

lpc_shared_t lpc_shared;

/** Pack a 64-bit counter value into the shared block. */
static void store_ticks(lpc_shared_t *s, uint64_t ticks)
{
    s->last_ticks_hi = (uint32_t)(ticks >> 32);
    s->last_ticks_lo = (uint32_t)ticks;
}

/** Unpack the counter value stored at the previous arming. */
static uint64_t load_ticks(const lpc_shared_t *s)
{
    return ((uint64_t)s->last_ticks_hi << 32) | s->last_ticks_lo;
}

/**
 * Milliseconds elapsed since the previous run.
 *
 * The counter is free-running and 48 bits wide, so the difference is taken
 * modulo 2^48: the wrap (once per ~65 years at 136 kHz) costs nothing to
 * handle.
 */
static uint32_t elapsed_ms(uint64_t now, const lpc_shared_t *s, uint32_t ticks_per_s)
{
    if (!ticks_per_s) {
        return 0;
    }
    const uint64_t ticks = (now - load_ticks(s)) & LPC_TICKS_MASK;
    return (uint32_t)(ticks * 1000u / ticks_per_s);
}

/**
 * Tick every active cell by the elapsed time.
 *
 * @return Bit mask of the timers that fired; their cells are already cleared.
 */
static uint32_t expire_timers(lpc_shared_t *s, uint32_t elapsed)
{
    uint32_t fired = 0;

    for (uint32_t i = 0; i < LPC_MAX_TIMERS; i++) {
        const uint32_t left = s->timer_ms[i];
        if (!left) {
            continue;
        }
        if (left <= elapsed) {
            const uint32_t late = elapsed - left;
            if (late > s->late_max_ms) {
                s->late_max_ms = late;
            }
            fired |= 1u << i;
            s->timer_ms[i] = 0;
        } else {
            s->timer_ms[i] = left - elapsed;
        }
    }

    return fired;
}

/**
 * Run the pulse state machine of both channels.
 *
 * Step 1 (timer): a transition is confirmed only if the level did not change
 * during the debounce window. The first confirmed transition of a pulse pair
 * is remembered, the second one is a pulse (1 litre).
 * Step 2 (level): any change of the level starts (or restarts) the channel's
 * debounce window.
 *
 * Bounce diagnostics: every level change is counted in edges[]; consecutive
 * changes, each inside the previous window, form a series whose length is
 * tracked in series_max[] (a clean contact shows 1); a window that expired
 * with the level changed again is counted in unstable[].
 */
static void step_channels(lpc_shared_t *s, uint32_t fired)
{
    for (uint32_t ch = 0; ch < LPC_CHANNEL_COUNT; ch++) {
        const uint32_t level = lpc_hal_level(ch);

        if (fired & (1u << ch)) {
            if (level == s->last_level[ch]) {
                if (s->half[ch]) {
                    s->half[ch] = 0;
                    s->pulse[ch]++;
                    s->since_wake[ch]++;
                } else {
                    s->half[ch] = 1;
                }
                s->series[ch] = 0; /* the transition survived: series complete */
            } else {
                s->unstable[ch]++; /* the recorded transition did not survive */
            }
        }

        if (level != s->last_level[ch]) {
            if (s->timer_ms[ch]) {
                s->series[ch]++; /* inside the previous window: same burst */
            } else {
                s->series[ch] = 1; /* a new burst starts */
            }
            if (s->series[ch] > s->series_max[ch]) {
                s->series_max[ch] = s->series[ch];
            }
            s->edges[ch]++;
            s->last_level[ch] = level;
            s->timer_ms[ch] = LPC_COUNTER_DEBOUNCE_MS;
        }
    }
}

/** Copy pending HPC timer requests into the cells. */
static void apply_hp_requests(lpc_shared_t *s)
{
    for (uint32_t i = LPC_HP_TIMER_FIRST; i < LPC_MAX_TIMERS; i++) {
        /* The HPC publishes a request as "write req_ms, fence, bump req_gen".
         * Read the generation first and fence before the interval so the
         * compiler cannot hoist a stale req_ms load above the generation
         * check; the fields themselves are single 32-bit words, which are
         * atomic on both cores, so no lock is needed. */
        const uint32_t gen = s->req_gen[i];
        __sync_synchronize();
        const uint32_t ms = s->req_ms[i];

        if (gen != s->applied_gen[i]) {
            s->applied_gen[i] = gen;
            s->timer_ms[i] = ms;
        }
    }
}

/** Decide whether the HPC must be woken and clear the per-channel counters. */
static int want_wake_hp(lpc_shared_t *s, uint32_t fired)
{
    int wake = (fired & LPC_HP_TIMER_MASK) ? 1 : 0;

    for (uint32_t ch = 0; ch < LPC_CHANNEL_COUNT; ch++) {
        if (s->since_wake[ch] >= LPC_COUNTER_WAKEUP) {
            wake = 1;
        }
    }

    if (wake) {
        for (uint32_t ch = 0; ch < LPC_CHANNEL_COUNT; ch++) {
            s->since_wake[ch] = 0;
        }
    }

    return wake;
}

/** Arm the alarm for the nearest active timer, or disable it. */
static void arm_alarm(lpc_shared_t *s)
{
    uint32_t min_ms = UINT32_MAX;

    for (uint32_t i = 0; i < LPC_MAX_TIMERS; i++) {
        if (s->timer_ms[i] && s->timer_ms[i] < min_ms) {
            min_ms = s->timer_ms[i];
        }
    }

    /* Take the reference before arming: the arming overhead is then counted as
     * elapsed time on the next run instead of being lost. */
    store_ticks(s, lpc_hal_ticks());

    if (min_ms != UINT32_MAX) {
        lpc_hal_alarm_us((uint64_t)min_ms * 1000u);
    } else {
        lpc_hal_alarm_cancel();
    }
}

void lpc_core_step(void)
{
    lpc_shared_t *s = &lpc_shared;

#if CONFIG_LPC_TEST_HOOKS
    /* Test build only: hang the LP core here to exercise the HPC watchdog. */
    if (s->test_hang) {
        for (;;) {
        }
    }
#endif

    s->boot_flag = 0xA5; /* Liveness mark for the HPC. */
    s->wake_count++;

    const uint32_t ticks_per_s = lpc_hal_ticks_per_s();
    const uint64_t now = lpc_hal_ticks();

    uint32_t fired = 0;

    if (!s->initialized) {
        /* Cold start: the current pin levels are the confirmed ones. A reed
         * that is already closed at power-on is not a pulse. */
        for (uint32_t ch = 0; ch < LPC_CHANNEL_COUNT; ch++) {
            s->last_level[ch] = lpc_hal_level(ch);
            s->half[ch] = 0;
        }
        s->initialized = 1;
        s->timer_ms[LPC_HEARTBEAT_TIMER] = LPC_HEARTBEAT_MS;
        lpc_hal_pins_arm();
    } else {
        fired = expire_timers(s, elapsed_ms(now, s, ticks_per_s));
        if (fired & (1u << LPC_HEARTBEAT_TIMER)) {
            /* The heartbeat proves liveness to the HPC and never wakes it. */
            s->timer_ms[LPC_HEARTBEAT_TIMER] = LPC_HEARTBEAT_MS;
        }
        step_channels(s, fired);
    }

    apply_hp_requests(s);

    const int wake = want_wake_hp(s, fired);

    arm_alarm(s);

    if (wake) {
        lpc_hal_wake_hp();
    }
}
