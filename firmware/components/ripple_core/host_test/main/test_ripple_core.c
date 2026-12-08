/*
 * Host tests (Linux target) of the pure ripple math.
 *
 * The scenarios mirror the field behaviour agreed with the customer:
 *  - constant pressure and smooth changes are NOT an anomaly;
 *  - isolated single-sample spikes (normal conversion errors) are removed;
 *  - a sawtooth (the hum, possibly aliased to a few cycles per window) IS
 *    the anomaly, its amplitude lands in the result;
 *  - too few samples -> no verdict.
 */

#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "ripple_core.h"

#define ZERO_RAW 0x199999
#define REF_RAW  0xFFFFFF
#define REF_MBAR 11250
#define THR_MBAR 30

static int32_t  s_raw[RIPPLE_MAX_SAMPLES];
static int32_t  s_y[RIPPLE_MAX_SAMPLES];
static int32_t  s_r[RIPPLE_MAX_SAMPLES];
static ripple_result_t s_res;

/** Feed n samples, return the processed result (calibration = nominal). */
static ripple_result_t run(const int32_t *samples, uint16_t n, uint16_t thr)
{
    memcpy(s_raw, samples, n * sizeof(int32_t));
    TEST_ASSERT_TRUE(ripple_process(s_raw, n, s_y, s_r, ZERO_RAW, REF_RAW, REF_MBAR, thr, &s_res));
    return s_res;
}

static void test_constant_is_silent(void)
{
    int32_t c[20];
    for (int i = 0; i < 20; i++) {
        c[i] = 2500000;
    }
    ripple_result_t r = run(c, 20, THR_MBAR);
    TEST_ASSERT_TRUE(r.valid);
    TEST_ASSERT_EQUAL_UINT32(20, r.samples);
    TEST_ASSERT_EQUAL_UINT16(0, r.ripple_mbar);
    TEST_ASSERT_EQUAL_UINT8(0, r.crossings);
    TEST_ASSERT_FALSE(r.anomaly);
    /* 2500000 raw → (2500000-0x199999)*11250/span = 612 mbar */
    TEST_ASSERT_INT_WITHIN(2, 612, (int32_t)(((int64_t)(r.mean_raw - ZERO_RAW) * REF_MBAR) / (REF_RAW - ZERO_RAW)));
}

static void test_smooth_ramp_is_absorbed(void)
{
    /* 150 mbar over the window: a smooth change must not look like a hum.
     * 150 mbar = 150*span/11250 ≈ 201177 raw counts. */
    int32_t c[20];
    for (int i = 0; i < 20; i++) {
        c[i] = 2500000 + (int32_t)((int64_t)i * 201177 / 19);
    }
    ripple_result_t r = run(c, 20, THR_MBAR);
    TEST_ASSERT_TRUE(r.valid);
    TEST_ASSERT_INT_WITHIN(THR_MBAR / 2, 0, r.ripple_mbar); /* rounding noise only */
    TEST_ASSERT_FALSE(r.anomaly);
}

static void test_single_spikes_are_removed(void)
{
    int32_t c[20];
    for (int i = 0; i < 20; i++) {
        c[i] = 2500000;
    }
    c[5]  += 400000; /* ~+300 mbar spike */
    c[12] -= 400000;
    ripple_result_t r = run(c, 20, THR_MBAR);
    TEST_ASSERT_TRUE(r.valid);
    TEST_ASSERT_INT_WITHIN(THR_MBAR / 2, 0, r.ripple_mbar);
    TEST_ASSERT_FALSE(r.anomaly);
}

static void test_sawtooth_is_detected_with_amplitude(void)
{
    /* Sawtooth ±100 mbar (peak-to-peak 200 mbar = 6.7 %), 3 cycles in the
     * window: raw amplitude = 100 mbar * span/11250 ≈ 133985 counts. */
    const int32_t amp = 133985;
    int32_t c[30];
    for (int i = 0; i < 30; i++) {
        c[i] = 2500000 + ((i % 10) < 5 ? amp : -amp);
    }
    ripple_result_t r = run(c, 30, THR_MBAR);
    TEST_ASSERT_TRUE(r.valid);
    /* The LS detrend on the alternating pattern leaves ~1.2x the raw
     * amplitude (documented): expect ~200-260 mbar, not exactly 200. */
    TEST_ASSERT_INT_WITHIN(70, 230, r.ripple_mbar);
    TEST_ASSERT_TRUE(r.anomaly);
    /* 230 mbar / 612 mbar ≈ 37.6 % → ~3760 (0.01 % units). */
    TEST_ASSERT_INT_WITHIN(800, 3760, r.ripple_pct);
}

static void test_sawtooth_plus_spikes_still_detected(void)
{
    const int32_t amp = 133985;
    int32_t c[30];
    for (int i = 0; i < 30; i++) {
        c[i] = 2500000 + ((i % 10) < 5 ? amp : -amp);
    }
    c[3]  += 400000;  /* spikes on top of the hum */
    c[17] -= 300000;
    ripple_result_t r = run(c, 30, THR_MBAR);
    TEST_ASSERT_TRUE(r.valid);
    TEST_ASSERT_TRUE(r.anomaly);
    TEST_ASSERT_INT_WITHIN(100, 230, r.ripple_mbar);
}

static void test_too_few_samples_invalid(void)
{
    int32_t c[4] = {2500000, 2500000, 2500000, 2500000};
    memset(&s_res, 0xFF, sizeof(s_res));
    TEST_ASSERT_FALSE(ripple_process(c, RIPPLE_MIN_SAMPLES - 1, s_y, s_r,
                                     ZERO_RAW, REF_RAW, REF_MBAR, THR_MBAR, &s_res));
    TEST_ASSERT_FALSE(s_res.valid);
    /* The minimum works. */
    run(c, RIPPLE_MIN_SAMPLES, THR_MBAR);
}

static void test_degenerate_calibration_invalid(void)
{
    int32_t c[10];
    for (int i = 0; i < 10; i++) {
        c[i] = 2500000;
    }
    TEST_ASSERT_FALSE(ripple_process(c, 10, s_y, s_r, ZERO_RAW, ZERO_RAW, REF_MBAR,
                                     THR_MBAR, &s_res));
}

static void test_crossings_count_oscillation_shape(void)
{
    /* 3 full square cycles: 5 sign changes expected (edges of the square
     * pattern: -,+,-,+,-). */
    const int32_t amp = 133985;
    int32_t c[30];
    for (int i = 0; i < 30; i++) {
        c[i] = 2500000 + ((i % 10) < 5 ? amp : -amp);
    }
    run(c, 30, THR_MBAR);
    TEST_ASSERT_INT_WITHIN(1, 5, s_res.crossings);

    /* A pure ramp: 0 crossings. */
    int32_t r[20];
    for (int i = 0; i < 20; i++) {
        r[i] = 2500000 + (int32_t)((int64_t)i * 201177 / 19);
    }
    run(r, 20, THR_MBAR);
    TEST_ASSERT_EQUAL_UINT8(0, s_res.crossings);
}

static void test_mean_near_zero_pct_invalid(void)
{
    /* Pressure below the zero point: mean_mbar < 0 → % is undefined (0xFFFF),
     * but the absolute ripple and the anomaly verdict still work. */
    int32_t c[20];
    for (int i = 0; i < 20; i++) {
        c[i] = ZERO_RAW + ((i % 2) ? 40000 : -40000); /* ±29.7 mbar */
    }
    ripple_result_t r = run(c, 20, THR_MBAR);
    TEST_ASSERT_TRUE(r.valid);
    TEST_ASSERT_EQUAL_UINT16(UINT16_MAX, r.ripple_pct);
    /* ±40000 raw ≈ ±29.8 mbar; the detrend inflates the alternating range to
     * ~68 mbar (documented). */
    TEST_ASSERT_INT_WITHIN(15, 68, r.ripple_mbar);
    TEST_ASSERT_TRUE(r.anomaly);
}

void app_main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_constant_is_silent);
    RUN_TEST(test_smooth_ramp_is_absorbed);
    RUN_TEST(test_single_spikes_are_removed);
    RUN_TEST(test_sawtooth_is_detected_with_amplitude);
    RUN_TEST(test_sawtooth_plus_spikes_still_detected);
    RUN_TEST(test_too_few_samples_invalid);
    RUN_TEST(test_degenerate_calibration_invalid);
    RUN_TEST(test_crossings_count_oscillation_shape);
    RUN_TEST(test_mean_near_zero_pct_invalid);
    /* The Linux FreeRTOS simulator never exits on its own after app_main
     * returns - every host suite terminates the process explicitly. */
    exit(UNITY_END());
}
