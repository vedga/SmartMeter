/*
 * calib_core — pure calibration math of the JHM1200 channels.
 *
 * No ESP-IDF includes, no hardware access: the adapter (main/pressure.c)
 * captures raw sensor readings and calls these functions. Host-tested on the
 * Linux target (host_test/).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Nominal calibration of the 0..1 MPa KY-3V3/JHM1200 modules (datasheet
 * formula raw/2^24 * 1.25 MPa - 125 kPa): raw at 0 bar is 10% of the span,
 * full scale raw corresponds to 11.25 bar over zero. Used until the operator
 * captures real points via the PressureSetPointMbar action. */
#define CALIB_PRESS_ZERO_RAW_NOMINAL     0x199999
#define CALIB_PRESS_REF_RAW_NOMINAL      0xFFFFFF
#define CALIB_PRESS_REF_MBAR_NOMINAL     11250

/* Defaults of the temperature correction: the factory formula gives ~77 C at
 * room temperature on these modules, so the family fit below is applied until
 * the operator captures real points via the TempSetPoint action. */
#define CALIB_TEMP_SCALE_NOMINAL   (-1194) /* per-mille of the factory curve */
#define CALIB_TEMP_OFFSET_NOMINAL  11006   /* 0.01 C */

/** Two-point pressure calibration: P = (raw - zero) * ref_mbar / (ref - zero). */
typedef struct {
    int32_t  zero_raw; /* captured raw at zero pressure */
    int32_t  ref_raw;  /* captured raw at the reference pressure */
    uint16_t ref_mbar; /* the reference pressure, mbar */
} calib_press_t;

/** Temperature correction: actual = factory * scale/1000 + offset (0.01 C).
 *  The previous capture point is kept for the two-point fit; it lives in RAM
 *  only - after a reboot the first capture corrects the offset again, which
 *  matches the service-window usage (both captures happen in one session). */
typedef struct {
    int16_t offset_c01;     /* 0.01 C */
    int16_t scale_permille; /* per-mille applied to the factory curve */
    bool    has_prev;
    int16_t prev_measured_c01;
    int16_t prev_factory_c01;
} calib_temp_t;

/** Nominal (pre-calibration) parameters. */
void calib_press_defaults(calib_press_t *c);
void calib_temp_defaults(calib_temp_t *t);

/**
 * Capture a pressure point from the current raw reading.
 *
 * mbar == 0 → the zero point; mbar > 0 → the reference point (the operator's
 * manometer reading). The other point is left as it was.
 *
 * @return false when the capture would make the two points equal (the
 *         pressure did not change since the other point) - the caller keeps
 *         the previous calibration in that case.
 */
bool calib_press_capture(calib_press_t *c, int32_t raw, uint16_t mbar);

/** Two-point conversion raw → mbar; 0 when the calibration is degenerate. */
int16_t calib_press_mbar(const calib_press_t *c, int32_t raw);

/** Factory temperature curve of the JHM1200: raw/2^16*190 - 40, in 0.01 C. */
int16_t calib_temp_factory_c01(uint16_t raw_t);

/**
 * Capture a temperature point: measured_c01 is the reference thermometer
 * reading (0.01 C) for the sample whose factory value is factory_c01.
 *
 * The first point corrects the offset only (the family scale is kept); a
 * second point at least CALIB_TEMP_TWO_POINT_MIN_C01 apart also fits the
 * scale from the two points. Later captures refit from the two most recent
 * distinct points.
 *
 * @return true when the parameters were updated.
 */
bool calib_temp_capture(calib_temp_t *t, int16_t measured_c01, int16_t factory_c01);

/** Apply the correction to a factory value, 0.01 C (saturated to int16). */
int16_t calib_temp_apply(const calib_temp_t *t, int16_t factory_c01);

#ifdef __cplusplus
}
#endif
