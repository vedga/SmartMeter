/*
 * Host tests (Linux target) of the pure LP-core logic.
 *
 * Hardware access is replaced by the CMock mock of lpc_hal (see ./mocks), so
 * the scenarios below are deterministic: the test drives the clock value, the
 * pin levels and checks every alarm/wakeup request the logic makes.
 *
 * Time base used in the tests: 136 calibrated RTC_SLOW ticks per millisecond
 * (the RC oscillator of ESP32-C6 runs at ~136 kHz, 1 tick = 7.35 us).
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "lpc_core.h"
#include "lpc_hal.h"
#include "Mocklpc_hal.h"

#define TICKS_PER_MS 136u
#define TICKS_PER_S  (TICKS_PER_MS * 1000u)

#define LEVEL_OPEN   1u /* reed open: internal pull-up */
#define LEVEL_CLOSED 0u /* reed closed to GND */

#define HB LPC_HEARTBEAT_MS /* the heartbeat timer is always armed */

/** Counter value for a millisecond timestamp. */
static uint64_t ms(uint32_t t)
{
    return (uint64_t)t * TICKS_PER_MS;
}

/** Fresh state, as after a new LP binary load. */
static void reset_state(void)
{
    memset(&lpc_shared, 0, sizeof(lpc_shared));
}

/**
 * Expectations for the beginning of a run: the clock reads and the levels of
 * both channels.
 */
static void expect_run(uint64_t now, uint32_t level0, uint32_t level1)
{
    lpc_hal_ticks_per_s_ExpectAndReturn(TICKS_PER_S);
    lpc_hal_ticks_ExpectAndReturn(now);
    lpc_hal_level_ExpectAndReturn(0, level0);
    lpc_hal_level_ExpectAndReturn(1, level1);
}

/**
 * Expectations for the end of a run: the reference read taken before arming,
 * then either an alarm for the nearest timer or its cancellation.
 */
static void expect_arm(uint64_t now, uint32_t min_ms)
{
    lpc_hal_ticks_ExpectAndReturn(now);
    if (min_ms) {
        lpc_hal_alarm_us_Expect((uint64_t)min_ms * 1000u);
    } else {
        lpc_hal_alarm_cancel_Expect();
    }
}

/** Cold start at t = 0 with both reeds open and no HPC timer pending. */
static void cold_start(void)
{
    reset_state();
    expect_run(ms(0), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_pins_arm_Expect();
    expect_arm(ms(0), HB);
    lpc_core_step();
}

/* A reed that is already closed at power-on is not a pulse. */
static void test_cold_start_syncs_levels(void)
{
    reset_state();
    expect_run(ms(10), LEVEL_CLOSED, LEVEL_OPEN);
    lpc_hal_pins_arm_Expect();
    expect_arm(ms(10), HB);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.initialized);
    TEST_ASSERT_EQUAL_UINT32(0xA5, lpc_shared.boot_flag);
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.wake_count);
    TEST_ASSERT_EQUAL_UINT32(LEVEL_CLOSED, lpc_shared.last_level[0]);
    TEST_ASSERT_EQUAL_UINT32(LEVEL_OPEN, lpc_shared.last_level[1]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.pulse[1]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[0]);
    TEST_ASSERT_EQUAL_UINT32(HB, lpc_shared.timer_ms[LPC_HEARTBEAT_TIMER]);
}

/* A level change starts the debounce window and arms the alarm for it. */
static void test_close_starts_window(void)
{
    cold_start();

    expect_run(ms(100), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(100), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(LEVEL_CLOSED, lpc_shared.last_level[0]);
    TEST_ASSERT_EQUAL_UINT32(LPC_COUNTER_DEBOUNCE_MS, lpc_shared.timer_ms[0]);
    TEST_ASSERT_EQUAL_UINT32(HB - 100, lpc_shared.timer_ms[LPC_HEARTBEAT_TIMER]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.pulse[0]);
}

/* The first stable transition of a pair only starts the pair. */
static void test_window_expiry_confirms_first_transition(void)
{
    cold_start();

    expect_run(ms(100), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(100), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(150), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(150), HB - 150);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.half[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[0]);
}

/* Close + release, both confirmed: one litre and a wakeup of the HPC. */
static void test_full_pulse_counts_litre_and_wakes_hp(void)
{
    cold_start();

    expect_run(ms(100), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(100), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(150), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(150), HB - 150);
    lpc_core_step();

    expect_run(ms(200), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(200), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(250), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_wake_hp_Expect();
    expect_arm(ms(250), HB - 250);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.half[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.since_wake[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.pulse[1]);
    TEST_ASSERT_EQUAL_UINT32(5, lpc_shared.wake_count);
}

/*
 * The early-wake test from AGENTS.md: an HPC timer for 10 s must fire at 10 s
 * even when reed edges at 4 s and 5 s wake the LP core in between.
 */
static void test_early_wake_does_not_shift_hp_timer(void)
{
    cold_start();

    /* HPC asks for a 10 s timer at t = 1000 ms */
    lpc_shared.req_ms[2] = 10000;
    lpc_shared.req_gen[2] = 1;
    expect_run(ms(1000), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(1000), 9000); /* the heartbeat is closer than the request */
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(10000, lpc_shared.timer_ms[2]);
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.applied_gen[2]);

    /* reed closes at 4000 ms: early wake, the timer keeps its deadline */
    expect_run(ms(4000), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(4000), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(7000, lpc_shared.timer_ms[2]);

    /* debounce window over at 4050 ms */
    expect_run(ms(4050), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(4050), 5950);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.half[0]);

    /* release at 5000 ms */
    expect_run(ms(5000), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(5000), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(6000, lpc_shared.timer_ms[2]);

    /* window over at 5050 ms: second stable transition -> one litre */
    expect_run(ms(5050), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_wake_hp_Expect();
    expect_arm(ms(5050), 4950);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.half[0]);

    /* heartbeat fires at 10000 ms: it must not wake the HPC */
    expect_run(ms(10000), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(10000), 1000);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(HB, lpc_shared.timer_ms[LPC_HEARTBEAT_TIMER]);
    TEST_ASSERT_EQUAL_UINT32(1000, lpc_shared.timer_ms[2]);

    /* the HPC timer fires at 11000 ms, not at 16000 ms */
    expect_run(ms(11000), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_wake_hp_Expect();
    expect_arm(ms(11000), HB - 1000);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[2]);
}

/* Timers with equal values fire on the same run. */
static void test_equal_timers_fire_together(void)
{
    reset_state();
    lpc_shared.req_ms[2] = 100;
    lpc_shared.req_gen[2] = 1;
    lpc_shared.req_ms[3] = 100;
    lpc_shared.req_gen[3] = 1;

    expect_run(ms(0), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_pins_arm_Expect();
    expect_arm(ms(0), 100);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(100, lpc_shared.timer_ms[2]);
    TEST_ASSERT_EQUAL_UINT32(100, lpc_shared.timer_ms[3]);

    expect_run(ms(100), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_wake_hp_Expect();
    expect_arm(ms(100), HB - 100);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[2]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[3]);
}

/* A request with a zero interval cancels the timer. */
static void test_cancel_request_clears_timer(void)
{
    cold_start();

    lpc_shared.req_ms[2] = 500;
    lpc_shared.req_gen[2] = 1;
    expect_run(ms(10), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(10), 500);
    lpc_core_step();
    TEST_ASSERT_EQUAL_UINT32(500, lpc_shared.timer_ms[2]);

    lpc_shared.req_ms[2] = 0;
    lpc_shared.req_gen[2] = 2;
    expect_run(ms(20), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(20), HB - 20);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[2]);
    TEST_ASSERT_EQUAL_UINT32(2, lpc_shared.applied_gen[2]);
}

/* A late wakeup is normal: it is reported through late_max_ms, not as a fault. */
static void test_late_wake_reports_overshoot(void)
{
    cold_start();

    expect_run(ms(10), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(10), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    /* 60 ms instead of 50 ms */
    expect_run(ms(70), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(70), HB - 70);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(10, lpc_shared.late_max_ms);
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.half[0]);
}

/* An HPC timer and a litre confirmed on the same run wake the HPC once. */
static void test_pulse_and_hp_timer_wake_once(void)
{
    reset_state();
    lpc_shared.req_ms[2] = 170;
    lpc_shared.req_gen[2] = 1;

    expect_run(ms(0), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_pins_arm_Expect();
    expect_arm(ms(0), 170);
    lpc_core_step();

    expect_run(ms(50), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(50), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(100), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(100), 70);
    lpc_core_step();

    expect_run(ms(120), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(120), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(170), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_wake_hp_Expect();
    expect_arm(ms(170), HB - 170);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[2]);
}

/* The heartbeat alone never wakes the HPC; it just re-arms itself. */
static void test_heartbeat_does_not_wake_hp(void)
{
    cold_start();

    expect_run(ms(HB), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(HB), HB);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(HB, lpc_shared.timer_ms[LPC_HEARTBEAT_TIMER]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[0]);
}

/* A missing calibration must not divide by zero. */
static void test_zero_calibration_does_not_crash(void)
{
    cold_start();

    lpc_hal_ticks_per_s_ExpectAndReturn(0);
    lpc_hal_ticks_ExpectAndReturn(ms(1000));
    lpc_hal_level_ExpectAndReturn(0, LEVEL_OPEN);
    lpc_hal_level_ExpectAndReturn(1, LEVEL_OPEN);
    expect_arm(ms(1000), HB);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.timer_ms[0]);
}

/* Diagnostics of a clean pulse: two edges, no bounce series, no instability. */
static void test_clean_pulse_diagnostics(void)
{
    cold_start();

    expect_run(ms(100), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(100), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(150), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(150), HB - 150);
    lpc_core_step();

    expect_run(ms(200), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(200), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(250), LEVEL_OPEN, LEVEL_OPEN);
    lpc_hal_wake_hp_Expect();
    expect_arm(ms(250), HB - 250);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(2, lpc_shared.edges[0]);
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.series_max[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.unstable[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.series[0]);
}

/* Diagnostics of a bounce burst: four edges inside the debounce window are
 * counted, the longest series is 4, the pulse is not counted. */
static void test_bounce_series_diagnostics(void)
{
    cold_start();

    /* A burst: close, open, close, open with 10 ms gaps, all inside the
     * previous window; it settles at the original (open) level. */
    expect_run(ms(100), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(100), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(110), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(110), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(120), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(120), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    expect_run(ms(130), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(130), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(4, lpc_shared.edges[0]);
    TEST_ASSERT_EQUAL_UINT32(4, lpc_shared.series_max[0]);
    TEST_ASSERT_EQUAL_UINT32(4, lpc_shared.series[0]);

    /* The window expires with the level stable: the burst is confirmed as a
     * single transition (the pair phase moves), the series is closed. */
    expect_run(ms(180), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(180), HB - 180);
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.half[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.unstable[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.series[0]);
}

/* A window that expired with the level changed again counts as unstable. */
static void test_unstable_window_diagnostics(void)
{
    cold_start();

    expect_run(ms(100), LEVEL_CLOSED, LEVEL_OPEN);
    expect_arm(ms(100), LPC_COUNTER_DEBOUNCE_MS);
    lpc_core_step();

    /* The level changed back (edges missed by the LP core): the window
     * expires with a mismatched level. */
    expect_run(ms(160), LEVEL_OPEN, LEVEL_OPEN);
    expect_arm(ms(160), LPC_COUNTER_DEBOUNCE_MS); /* the new level is armed */
    lpc_core_step();

    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.unstable[0]);
    TEST_ASSERT_EQUAL_UINT32(2, lpc_shared.edges[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.pulse[0]);
    TEST_ASSERT_EQUAL_UINT32(0, lpc_shared.half[0]);
    /* The re-detected level starts a new series. */
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.series[0]);
    TEST_ASSERT_EQUAL_UINT32(1, lpc_shared.series_max[0]);
}

/*
 * Entry point of the Linux-target build: the FreeRTOS Linux port provides
 * main() and calls app_main(); the process is terminated explicitly after the
 * summary so the runner gets the exit status.
 */
void app_main(void)
{
    UNITY_BEGIN();

    RUN_TEST(test_cold_start_syncs_levels);
    RUN_TEST(test_close_starts_window);
    RUN_TEST(test_window_expiry_confirms_first_transition);
    RUN_TEST(test_full_pulse_counts_litre_and_wakes_hp);
    RUN_TEST(test_early_wake_does_not_shift_hp_timer);
    RUN_TEST(test_equal_timers_fire_together);
    RUN_TEST(test_cancel_request_clears_timer);
    RUN_TEST(test_late_wake_reports_overshoot);
    RUN_TEST(test_pulse_and_hp_timer_wake_once);
    RUN_TEST(test_heartbeat_does_not_wake_hp);
    RUN_TEST(test_zero_calibration_does_not_crash);
    RUN_TEST(test_clean_pulse_diagnostics);
    RUN_TEST(test_bounce_series_diagnostics);
    RUN_TEST(test_unstable_window_diagnostics);

    exit(UNITY_END());
}
