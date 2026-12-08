/*
 * ripple_core — pure math of the pressure-ripple burst. See ripple_core.h.
 *
 * All arithmetic uses 64-bit intermediates; the detrend is a least-squares
 * line over the sample index, residuals are computed without floats as
 * (den*y - a_num*i - b_num)/den, then rounded toward the nearest int32.
 */
#include "ripple_core.h"

#include <string.h>

static int32_t clamp_i32(int64_t v)
{
    if (v > INT32_MAX) {
        return INT32_MAX;
    }
    if (v < INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)v;
}

static uint16_t clamp_u16(int64_t v)
{
    if (v > UINT16_MAX) {
        return UINT16_MAX;
    }
    if (v < 0) {
        return 0;
    }
    return (uint16_t)v;
}

/* Median of three values. */
static int32_t med3(int32_t a, int32_t b, int32_t c)
{
    if (a > b) {
        int32_t t = a;
        a = b;
        b = t;
    }
    if (b > c) {
        b = c;
    }
    return a > b ? a : b;
}

static int cmp_i32(const void *a, const void *b)
{
    const int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

bool ripple_process(const int32_t *raw, uint16_t n, int32_t *scratch_y, int32_t *scratch_r,
                    int32_t zero_raw, int32_t ref_raw, uint16_t ref_mbar,
                    uint16_t threshold_mbar, ripple_result_t *out)
{
    memset(out, 0, sizeof(*out));

    if (n < RIPPLE_MIN_SAMPLES || raw == NULL || scratch_y == NULL || scratch_r == NULL) {
        return false;
    }
    const int32_t span = ref_raw - zero_raw;
    if (span == 0) {
        return false; /* degenerate calibration: no scale, no verdict */
    }

    /* 1. median-3: isolated single-sample spikes disappear, a sawtooth
     *    survives (a high/low alternation is kept by the median). */
    for (uint16_t i = 0; i < n; i++) {
        int32_t a = raw[i > 0 ? i - 1 : 0];
        int32_t b = raw[i];
        int32_t c = raw[i < n - 1 ? i + 1 : n - 1];
        scratch_y[i] = med3(a, b, c);
    }

    /* 2. least-squares line over the sample index, residuals in scratch_r. */
    int64_t sx = 0, sx2 = 0, sy = 0, sxy = 0;
    for (uint16_t i = 0; i < n; i++) {
        sx += i;
        sx2 += (int64_t)i * i;
        sy += scratch_y[i];
        sxy += (int64_t)i * scratch_y[i];
    }
    const int64_t den  = (int64_t)n * sx2 - sx * sx;
    if (den == 0) {
        return false; /* cannot happen for n >= 2, kept for safety */
    }
    const int64_t a_num = (int64_t)n * sxy - sx * sy;
    const int64_t b_num = sy * sx2 - sx * sxy;
    for (uint16_t i = 0; i < n; i++) {
        const int64_t r = (den * (int64_t)scratch_y[i] - a_num * (int64_t)i - b_num) / den;
        scratch_r[i] = clamp_i32(r);
    }

    /* 3. trimmed range: sort the residuals, drop k extremes per side. */
    int32_t *sorted = scratch_y; /* the median-filtered data is not needed anymore */
    memcpy(sorted, scratch_r, n * sizeof(int32_t));
    /* insertion sort: n is small (tens) */
    for (uint16_t i = 1; i < n; i++) {
        int32_t v = sorted[i];
        int16_t j = (int16_t)(i - 1);
        while (j >= 0 && sorted[j] > v) {
            sorted[j + 1] = sorted[j];
            j--;
        }
        sorted[j + 1] = v;
    }
    uint16_t k = (uint16_t)(n / 10);
    if (k < 1) {
        k = 1;
    }
    const int32_t range_raw = sorted[n - 1 - k] - sorted[k];

    /* zero crossings of the residual sequence (the shape descriptor). */
    uint16_t crossings = 0;
    for (uint16_t i = 1; i < n; i++) {
        if ((scratch_r[i - 1] > 0 && scratch_r[i] < 0) ||
            (scratch_r[i - 1] < 0 && scratch_r[i] > 0)) {
            crossings++;
        }
    }

    /* 4. convert to engineering units. */
    const int64_t mean_raw = sy / n;
    const int64_t ripple_mbar = ((int64_t)range_raw * ref_mbar) / span;
    const int64_t mean_mbar   = ((mean_raw - zero_raw) * ref_mbar) / span;

    out->valid     = true;
    out->samples   = n;
    out->mean_raw  = (int32_t)mean_raw;
    out->ripple_mbar = clamp_u16(ripple_mbar);
    out->ripple_pct  = mean_mbar > 0 ? clamp_u16((ripple_mbar * 10000) / mean_mbar) : UINT16_MAX;
    out->crossings = crossings > 255 ? 255 : crossings;
    out->anomaly   = out->ripple_mbar >= threshold_mbar;
    return true;
}
