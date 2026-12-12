/*
 * Host tests (Linux target) of the pure wall-clock math (task 25).
 *
 * The scenarios mirror the device life: the coordinator's UTC/offset is
 * captured at a sync, the RTC counter keeps counting across deep sleeps, and
 * between syncs the wall time advances by the RTC reading alone. The
 * correction step returned by apply_sync is the drift measurement (E2).
 */

#include <stdlib.h>

#include "unity.h"

#include "time_core.h"

/* ZCL UTCTime: seconds since 2000-01-01 00:00:00 UTC. */
#define SEC 1
#define MIN (60 * SEC)
#define HOUR (60 * MIN)

/* 2026-12-12 10:00:00 UTC = 851733600 s since 2000-01-01. */
#define UTC_2026_12_12_1000 851733600u
/* Moscow: local = UTC + 3 h. */
#define ZONE_MSK (3 * HOUR)

void setUp(void)
{
}

void tearDown(void)
{
}

static void reset(time_core_state_t *st)
{
    time_core_reset(st);
}

/* --- validity ------------------------------------------------------------- */

static void test_reset_is_invalid(void)
{
    time_core_state_t st;
    reset(&st);
    TEST_ASSERT_FALSE(time_core_valid(&st));
    TEST_ASSERT_EQUAL_UINT32(TIME_CORE_UNKNOWN, time_core_utc_s(&st, 100));
    TEST_ASSERT_EQUAL_UINT32(TIME_CORE_UNKNOWN, time_core_local_s(&st, 100));
}

static void test_apply_makes_it_valid(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 1000, UTC_2026_12_12_1000, ZONE_MSK);
    TEST_ASSERT_TRUE(time_core_valid(&st));
}

/* --- utc / local arithmetic ----------------------------------------------- */

static void test_utc_tracks_the_rtc_counter(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 1000, UTC_2026_12_12_1000, ZONE_MSK);

    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000, time_core_utc_s(&st, 1000));
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000 + 90, time_core_utc_s(&st, 1000 + 90));
    /* Deep sleep is irrelevant: only the RTC difference matters. */
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000 + 3600, time_core_utc_s(&st, 1000 + HOUR));
    /* RTC readings before the sync instant (a slow boot) stay monotonic. */
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000 - 5, time_core_utc_s(&st, 1000 - 5));
}

static void test_local_adds_the_offset(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 1000, UTC_2026_12_12_1000, ZONE_MSK);

    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000 + ZONE_MSK, time_core_local_s(&st, 1000));
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000 + ZONE_MSK + 30,
                             time_core_local_s(&st, 1000 + 30));
}

static void test_offset_may_be_negative(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 0, 10 * MIN, -(5 * MIN));
    TEST_ASSERT_EQUAL_UINT32(5 * MIN, time_core_local_s(&st, 0));
}

/* --- correction step (the E2 drift measurement) ---------------------------- */

static void test_first_sync_step_is_zero(void)
{
    time_core_state_t st;
    reset(&st);
    const int32_t step = time_core_apply_sync(&st, 1000, UTC_2026_12_12_1000, ZONE_MSK);
    TEST_ASSERT_EQUAL_INT32(0, step);
}

static void test_step_is_the_drift_since_the_last_sync(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 0, UTC_2026_12_12_1000, ZONE_MSK);

    /* An hour later the RTC says 3605 s passed while the coordinator says the
     * UTC advanced by 3610 s: the device clock is 5 s behind (the RC ran
     * slow). The step must correct it forward. */
    const int32_t step = time_core_apply_sync(&st, 3605, UTC_2026_12_12_1000 + 3610, ZONE_MSK);
    TEST_ASSERT_EQUAL_INT32(5, step);
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000 + 3610, time_core_utc_s(&st, 3605));
}

static void test_step_is_negative_when_the_clock_ran_fast(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 0, UTC_2026_12_12_1000, ZONE_MSK);
    const int32_t step = time_core_apply_sync(&st, 3600, UTC_2026_12_12_1000 + 3598, ZONE_MSK);
    TEST_ASSERT_EQUAL_INT32(-2, step);
}

static void test_step_is_zero_after_a_clean_resync(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 0, UTC_2026_12_12_1000, ZONE_MSK);
    const int32_t step = time_core_apply_sync(&st, HOUR, UTC_2026_12_12_1000 + HOUR, ZONE_MSK);
    TEST_ASSERT_EQUAL_INT32(0, step);
}

/* --- edge cases ------------------------------------------------------------ */

static void test_backwards_sync_step_is_negative_and_clock_follows(void)
{
    time_core_state_t st;
    reset(&st);
    time_core_apply_sync(&st, 0, UTC_2026_12_12_1000, ZONE_MSK);
    /* The old clock predicted +90 s, the coordinator says it is still X: the
     * step is negative and the wall time moves back (occurrence dedupe is a
     * scheduler concern, task 26). */
    const int32_t step = time_core_apply_sync(&st, 90, UTC_2026_12_12_1000, ZONE_MSK);
    TEST_ASSERT_EQUAL_INT32(-90, step);
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000, time_core_utc_s(&st, 90));
}

static void test_utctime_wraps_modulo_2_32(void)
{
    time_core_state_t st;
    reset(&st);
    /* Sync right before the 2036 wrap (UTCTime spans ~136 years). */
    const uint32_t near_end = 0xFFFFFFF0u;
    time_core_apply_sync(&st, 0, near_end, ZONE_MSK);
    TEST_ASSERT_EQUAL_UINT32(near_end + 16, time_core_utc_s(&st, 16));
    TEST_ASSERT_EQUAL_UINT32(near_end + 16 + (uint32_t)ZONE_MSK, time_core_local_s(&st, 16));
}

static void test_zero_offset_is_valid(void)
{
    time_core_state_t st;
    reset(&st);
    /* UTC host: local == UTC. */
    time_core_apply_sync(&st, 500, UTC_2026_12_12_1000, 0);
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000, time_core_local_s(&st, 500));
}

static void test_int32_rtc_span_is_supported(void)
{
    time_core_state_t st;
    reset(&st);
    /* ~24 days between syncs (the retry path may run for weeks unjoined). */
    const int32_t days = 24 * 24 * HOUR;
    time_core_apply_sync(&st, 0, UTC_2026_12_12_1000, ZONE_MSK);
    TEST_ASSERT_EQUAL_UINT32(UTC_2026_12_12_1000 + (uint32_t)days, time_core_utc_s(&st, days));
}

void app_main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_reset_is_invalid);
    RUN_TEST(test_apply_makes_it_valid);
    RUN_TEST(test_utc_tracks_the_rtc_counter);
    RUN_TEST(test_local_adds_the_offset);
    RUN_TEST(test_offset_may_be_negative);
    RUN_TEST(test_first_sync_step_is_zero);
    RUN_TEST(test_step_is_the_drift_since_the_last_sync);
    RUN_TEST(test_step_is_negative_when_the_clock_ran_fast);
    RUN_TEST(test_step_is_zero_after_a_clean_resync);
    RUN_TEST(test_backwards_sync_step_is_negative_and_clock_follows);
    RUN_TEST(test_utctime_wraps_modulo_2_32);
    RUN_TEST(test_zero_offset_is_valid);
    RUN_TEST(test_int32_rtc_span_is_supported);
    /* The FreeRTOS Linux simulator never exits on its own after app_main
     * returns - every host suite terminates the process explicitly. */
    exit(UNITY_END());
}
