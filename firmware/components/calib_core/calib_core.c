/*
 * calib_core — pure calibration math. See calib_core.h.
 *
 * All conversions use 64-bit intermediates and saturate to the ZCL int16
 * attribute range; the captures validate their input so a bad operator entry
 * can never leave the channel with a degenerate calibration.
 */
#include "calib_core.h"

#include <stdlib.h>

/* A second capture must differ from the previous one by at least 2 C
 * (operator's scale) before the scale is refit - closer points are noise and
 * would blow the fit up. */
#define CALIB_TEMP_TWO_POINT_MIN_C01 200

/* Sane bounds of the fitted scale: the family fit is around -1200; a fit far
 * outside these margins means the operator mixed up the entries. */
#define CALIB_TEMP_SCALE_MIN (-8000)
#define CALIB_TEMP_SCALE_MAX 8000

static int16_t clamp_i16(int64_t v)
{
    if (v > INT16_MAX) {
        return INT16_MAX;
    }
    if (v < INT16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)v;
}

void calib_press_defaults(calib_press_t *c)
{
    c->zero_raw = CALIB_PRESS_ZERO_RAW_NOMINAL;
    c->ref_raw  = CALIB_PRESS_REF_RAW_NOMINAL;
    c->ref_mbar = CALIB_PRESS_REF_MBAR_NOMINAL;
}

void calib_temp_defaults(calib_temp_t *t)
{
    t->offset_c01     = CALIB_TEMP_OFFSET_NOMINAL;
    t->scale_permille = CALIB_TEMP_SCALE_NOMINAL;
    t->has_prev       = false;
    t->prev_measured_c01 = 0;
    t->prev_factory_c01  = 0;
}

bool calib_press_capture(calib_press_t *c, int32_t raw, uint16_t mbar)
{
    int32_t  new_zero = c->zero_raw;
    int32_t  new_ref  = c->ref_raw;
    uint16_t new_ref_mbar = c->ref_mbar;

    if (mbar == 0) {
        new_zero = raw;
    } else {
        new_ref = raw;
        new_ref_mbar = mbar;
    }

    /* Degenerate calibration (both points on the same raw) would divide by
     * zero and pin every reading to 0/0xffff: reject and keep the old one. */
    if (new_ref == new_zero) {
        return false;
    }

    c->zero_raw = new_zero;
    c->ref_raw  = new_ref;
    c->ref_mbar = new_ref_mbar;
    return true;
}

int16_t calib_press_mbar(const calib_press_t *c, int32_t raw)
{
    const int32_t span = c->ref_raw - c->zero_raw;
    if (span == 0) {
        return 0;
    }
    const int64_t mbar = ((int64_t)(raw - c->zero_raw) * (int64_t)c->ref_mbar) / (int64_t)span;
    return clamp_i16(mbar);
}

int16_t calib_temp_factory_c01(uint16_t raw_t)
{
    /* T = raw/2^16 * 190 - 40, rounded to nearest 0.01 C. */
    const int64_t c01 = (((int64_t)raw_t * 19000 + 32768) / 65536) - 4000;
    return clamp_i16(c01);
}

bool calib_temp_capture(calib_temp_t *t, int16_t measured_c01, int16_t factory_c01)
{
    /* Two-point fit: the slope between the previous and the current capture,
     * when they are far enough apart on the operator's scale AND on the
     * factory curve (a repeated capture at the same raw carries no slope
     * information). */
    if (t->has_prev) {
        const int32_t d_meas   = (int32_t)measured_c01 - t->prev_measured_c01;
        const int32_t d_factory = (int32_t)factory_c01 - t->prev_factory_c01;
        if (abs(d_meas) >= CALIB_TEMP_TWO_POINT_MIN_C01 && d_factory != 0) {
            const int64_t scale = ((int64_t)d_meas * 1000) / d_factory;
            if (scale != 0 && scale >= CALIB_TEMP_SCALE_MIN && scale <= CALIB_TEMP_SCALE_MAX) {
                t->scale_permille = (int16_t)scale;
            }
        }
    }

    /* Offset-only update always applies (also after the two-point fit, so the
     * curve passes exactly through the newest point). */
    const int64_t offset = (int64_t)measured_c01 - ((int64_t)factory_c01 * t->scale_permille) / 1000;
    t->offset_c01 = clamp_i16(offset);

    t->has_prev          = true;
    t->prev_measured_c01 = measured_c01;
    t->prev_factory_c01  = factory_c01;
    return true;
}

int16_t calib_temp_apply(const calib_temp_t *t, int16_t factory_c01)
{
    const int64_t applied = ((int64_t)factory_c01 * t->scale_permille) / 1000 + t->offset_c01;
    return clamp_i16(applied);
}
