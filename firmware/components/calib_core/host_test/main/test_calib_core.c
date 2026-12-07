/*
 * Host tests (Linux target) of the pure calibration math.
 *
 * The scenario mirrors the service-window usage: the operator writes
 * pressure/temperature set points, the device captures its own raw readings
 * and the math must produce the readings the operator entered - and reject
 * degenerate captures instead of pinning the channel.
 */

#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "calib_core.h"

/** Fresh nominal state, as after a factory reset. */
static void reset_all(calib_press_t *p, calib_temp_t *t)
{
    calib_press_defaults(p);
    calib_temp_defaults(t);
}

/* --- pressure ------------------------------------------------------------- */

static void test_press_nominal_conversion(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Nominal module: raw at 0 bar → 0 mbar, full scale → 11250 mbar. */
    TEST_ASSERT_EQUAL_INT16(0, calib_press_mbar(&p, CALIB_PRESS_ZERO_RAW_NOMINAL));
    TEST_ASSERT_EQUAL_INT16(11250, calib_press_mbar(&p, CALIB_PRESS_REF_RAW_NOMINAL));
    /* Half way on the raw span → half the reference pressure. */
    const int32_t mid = (CALIB_PRESS_ZERO_RAW_NOMINAL + CALIB_PRESS_REF_RAW_NOMINAL) / 2;
    TEST_ASSERT_EQUAL_INT16(5625, calib_press_mbar(&p, mid));
}

static void test_press_capture_zero_then_ref(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Zero capture at raw 300000, reference (4000 mbar) at raw 3100000. */
    TEST_ASSERT_TRUE(calib_press_capture(&p, 300000, 0));
    TEST_ASSERT_TRUE(calib_press_capture(&p, 3100000, 4000));
    TEST_ASSERT_EQUAL_INT16(0, calib_press_mbar(&p, 300000));
    TEST_ASSERT_EQUAL_INT16(4000, calib_press_mbar(&p, 3100000));
    TEST_ASSERT_EQUAL_INT16(2000, calib_press_mbar(&p, (300000 + 3100000) / 2));
}

static void test_press_capture_degenerate_rejected(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    TEST_ASSERT_TRUE(calib_press_capture(&p, 300000, 0));
    const calib_press_t before = p;

    /* Reference capture at the same raw: span would become 0 - rejected, the
     * previous calibration stays intact. */
    TEST_ASSERT_FALSE(calib_press_capture(&p, 300000, 4000));
    TEST_ASSERT_EQUAL_INT32(before.zero_raw, p.zero_raw);
    TEST_ASSERT_EQUAL_INT32(before.ref_raw, p.ref_raw);
    TEST_ASSERT_EQUAL_UINT16(before.ref_mbar, p.ref_mbar);
    /* And the conversion still works. */
    TEST_ASSERT_EQUAL_INT16(0, calib_press_mbar(&p, 300000));
}

static void test_press_capture_updates_one_point_at_a_time(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Capturing the reference does not touch the zero point. */
    TEST_ASSERT_TRUE(calib_press_capture(&p, 1000000, 2500));
    TEST_ASSERT_EQUAL_INT32(CALIB_PRESS_ZERO_RAW_NOMINAL, p.zero_raw);
    /* Recapturing the zero keeps the reference. */
    TEST_ASSERT_TRUE(calib_press_capture(&p, 900000, 0));
    TEST_ASSERT_EQUAL_INT32(1000000, p.ref_raw);
    TEST_ASSERT_EQUAL_UINT16(2500, p.ref_mbar);
    TEST_ASSERT_EQUAL_INT16(0, calib_press_mbar(&p, 900000));
    TEST_ASSERT_EQUAL_INT16(2500, calib_press_mbar(&p, 1000000));
}

static void test_press_conversion_sign_and_saturation(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Below the zero point (raw < zero_raw) the pressure is negative. */
    /* (0 - 0x199999) * 11250 / span = -1249.99… → -1249 (integer division) */
    TEST_ASSERT_EQUAL_INT16(-1249, calib_press_mbar(&p, 0));
    /* Far beyond the reference point → saturated, not wrapped. (There is no
     * negative saturation to test: the sensor raw is a 24-bit counter, so
     * raw - zero_raw can never come anywhere near -span * 32768 / ref_mbar.) */
    TEST_ASSERT_EQUAL_INT16(INT16_MAX, calib_press_mbar(&p, INT32_MAX));
}

/* --- temperature ---------------------------------------------------------- */

static void test_temp_factory_curve(void)
{
    /* raw/2^16*190 - 40, rounded to the nearest 0.01 C:
     * 65535/65536*19000 - 4000 = 14999.7 → 15000. */
    TEST_ASSERT_EQUAL_INT16(15000, calib_temp_factory_c01(65535));
    TEST_ASSERT_EQUAL_INT16(-4000, calib_temp_factory_c01(0));
}

static void test_temp_first_capture_offset_only(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Factory says 77.33 C (raw 40474), the thermometer says 17.5 C: the
     * family scale stays, the offset pins the curve to the point. */
    const int16_t factory = calib_temp_factory_c01(40474);
    TEST_ASSERT_EQUAL_INT16(7734, factory); /* datasheet sanity (nearest rounding) */
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 1750, factory));
    TEST_ASSERT_EQUAL_INT16(CALIB_TEMP_SCALE_NOMINAL, t.scale_permille);
    TEST_ASSERT_EQUAL_INT16(1750, calib_temp_apply(&t, factory));
}

static void test_temp_second_capture_fits_scale(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Two points 10 C apart on both scales: the offset pins the NEWEST point
     * exactly; the older point keeps the integer-division truncation error of
     * the scale (a few 0.01 C at most - far below thermometer precision). */
    const int16_t f1 = calib_temp_factory_c01(40474);
    const int16_t f2 = calib_temp_factory_c01(60000);
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 1750, f1));
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 2750, f2));

    TEST_ASSERT_EQUAL_INT16(2750, calib_temp_apply(&t, f2));
    TEST_ASSERT_INT_WITHIN(10, 1750, calib_temp_apply(&t, f1));
}

static void test_temp_close_capture_offset_only(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Second capture only 1 C apart: too close for a fit, offset-only. */
    const int16_t f1 = calib_temp_factory_c01(40474);
    const int16_t f2 = f1 + 700; /* ~7 C on the factory curve */
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 1750, f1));
    const int16_t scale_before = t.scale_permille;
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 1850, f2));
    TEST_ASSERT_EQUAL_INT16(scale_before, t.scale_permille);
    /* The curve still passes through the newest point. */
    TEST_ASSERT_EQUAL_INT16(1850, calib_temp_apply(&t, f2));
}

static void test_temp_repeated_capture_same_raw_offset_only(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* Same raw twice: the factory values carry no slope → offset-only, and
     * the scale is untouched (no division blow-up). */
    const int16_t f = calib_temp_factory_c01(40474);
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 1750, f));
    const int16_t scale_before = t.scale_permille;
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 3000, f));
    TEST_ASSERT_EQUAL_INT16(scale_before, t.scale_permille);
    TEST_ASSERT_EQUAL_INT16(3000, calib_temp_apply(&t, f));
}

static void test_temp_apply_saturates(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* With the family fit the extremes stay inside int16 (apply(32767) =
     * -28117) - saturation only triggers for extreme scales, so use one. */
    t.offset_c01     = 0;
    t.scale_permille = 8000;
    TEST_ASSERT_EQUAL_INT16(INT16_MAX, calib_temp_apply(&t, INT16_MAX));
    TEST_ASSERT_EQUAL_INT16(INT16_MIN, calib_temp_apply(&t, INT16_MIN));
}

static void test_temp_three_captures_use_two_latest(void)
{
    calib_press_t p;
    calib_temp_t  t;
    reset_all(&p, &t);

    /* The fit slides: after three points the last two define the line. */
    const int16_t f1 = calib_temp_factory_c01(40000);
    const int16_t f2 = calib_temp_factory_c01(45000);
    const int16_t f3 = calib_temp_factory_c01(50000);
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 1700, f1));
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 2700, f2));
    TEST_ASSERT_TRUE(calib_temp_capture(&t, 2700, f3)); /* same actual, other raw */
    TEST_ASSERT_EQUAL_INT16(2700, calib_temp_apply(&t, f3));
}

/* app_main is provided by Unity's runner on the Linux target. */
void app_main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_press_nominal_conversion);
    RUN_TEST(test_press_capture_zero_then_ref);
    RUN_TEST(test_press_capture_degenerate_rejected);
    RUN_TEST(test_press_capture_updates_one_point_at_a_time);
    RUN_TEST(test_press_conversion_sign_and_saturation);
    RUN_TEST(test_temp_factory_curve);
    RUN_TEST(test_temp_first_capture_offset_only);
    RUN_TEST(test_temp_second_capture_fits_scale);
    RUN_TEST(test_temp_close_capture_offset_only);
    RUN_TEST(test_temp_repeated_capture_same_raw_offset_only);
    RUN_TEST(test_temp_apply_saturates);
    RUN_TEST(test_temp_three_captures_use_two_latest);
    /* The FreeRTOS Linux simulator never exits on its own after app_main
     * returns - every host suite terminates the process explicitly. */
    exit(UNITY_END());
}
