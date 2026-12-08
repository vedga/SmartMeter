/*
 * ripple_core — pure math of the pressure-ripple burst (task 22).
 *
 * Input: raw pressure samples collected over a short window by readiness
 * polling (0xAC -> busy -> 6-byte frame). Output: robust range of the
 * detrended samples (the anomaly sign) plus the sample count and the
 * zero-crossing count (the shape descriptor).
 *
 * The pipeline follows the field behaviour agreed with the customer:
 *  1. median-3  — kills isolated single-sample spikes (normal conversion
 *                 errors), keeps a periodic sawtooth;
 *  2. linear detrend (least squares over the sample index) — "pressure
 *                 changes smoothly" is absorbed by the line;
 *  3. trimmed range — sort the residuals, drop one extreme per side, so a
 *                 residual outlier or the tails of the noise do not win;
 *  4. zero crossings of the residual — the shape: 0..1 = step/drift,
 *                 >= 2..3 = sawtooth.
 *
 * No ESP-IDF includes; the adapter (main/pressure.c) collects samples and
 * converts raw counts to mbar through the calibration.
 *
 * Known behaviour: on a near-Nyquist alternation (every other sample high/low)
 * the least-squares line is NOT the mean — the sign correlates with the sample
 * index, so the fitted line picks up a slight slope and the residuals exceed
 * the raw amplitude by ~1.1-1.2x. The reported range therefore over-estimates
 * the true ripple at the very top of the band. This is accepted: the detector
 * stays monotonic in the amplitude and never misses a hum; the amplitude is
 * diagnostic, not a metering value.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A window with fewer samples cannot say anything about pulsation. */
#define RIPPLE_MIN_SAMPLES 8
/** Hard cap of the sample buffer (window_ms / t_conv). */
#define RIPPLE_MAX_SAMPLES 512

/** Result of one window. */
typedef struct {
    bool     valid;       /* enough samples, conversion succeeded */
    uint16_t samples;     /* samples actually collected */
    int32_t  mean_raw;    /* mean raw pressure (the adapter reports it as
                           * the channel pressure — free noise averaging) */
    uint16_t ripple_mbar; /* robust range converted to mbar */
    uint16_t ripple_pct;  /* 0.01 % of the mean pressure; 0xFFFF invalid */
    uint8_t  crossings;   /* residual sign changes (capped at 255) */
    bool     anomaly;     /* ripple_mbar >= threshold_mbar */
} ripple_result_t;

/**
 * Process one window.
 *
 * @param[in]  raw             sample buffer (raw 24-bit counts, 0..0xFFFFFF)
 * @param[in]  n               number of samples (>= RIPPLE_MIN_SAMPLES)
 * @param[out] scratch_y       scratch, >= n entries (median/detrend)
 * @param[out] scratch_r       scratch, >= n entries (residuals)
 * @param[in]  zero_raw        calibration: raw at zero pressure
 * @param[in]  ref_raw         calibration: raw at the reference pressure
 * @param[in]  ref_mbar        calibration: the reference pressure, mbar
 * @param[in]  threshold_mbar  anomaly threshold
 * @param[out] out             result
 * @return false when the inputs cannot produce a verdict (too few samples,
 *         degenerate calibration); *out is then zeroed with valid=false.
 */
bool ripple_process(const int32_t *raw, uint16_t n, int32_t *scratch_y, int32_t *scratch_r,
                    int32_t zero_raw, int32_t ref_raw, uint16_t ref_mbar,
                    uint16_t threshold_mbar, ripple_result_t *out);

#ifdef __cplusplus
}
#endif
