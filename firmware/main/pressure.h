/*
 * Water pressure / temperature sensors (JHM1200, KY-3V3-IIC-10Bar-B).
 *
 * One sensor per pipe: EP1 = cold line (SDA GPIO6 / SCL GPIO7),
 * EP2 = hot line (SDA GPIO18 / SCL GPIO19). Both modules use the same fixed
 * I2C address (0x78) and ESP32-C6 has only ONE hardware I2C master
 * (SOC_HP_I2C_NUM = 1; the second controller in SOC_I2C_NUM is the LP-I2C,
 * not usable from the standard driver), so BOTH buses are bit-banged
 * (open-drain GPIO, ~50 kHz). Reads happen once a minute - the CPU cost is
 * negligible and no extra parts are needed.
 *
 * Sensor wiring (confirmed by module marking, 2026-12-03):
 *   red = V+ (3.3 V only), yellow = SDA, white = SCL, black = V- (GND).
 *
 * The sensors are optional: any combination of 0/1/2 connected sensors is
 * supported. A missing sensor is reported as "invalid" in the standard
 * clusters (MeasuredValue = 0x8000) and flagged in SensorStatus; nothing
 * blocks or crashes.
 *
 * Absolute pressure needs the module's CAL_L/CAL_H coefficients, which were
 * not supplied. Instead the value is mapped linearly from raw counts using
 * two calibration points. The operator never sees raw values (task 20): they
 * write a set point over Zigbee ("pressure is now X mbar" / "temperature is
 * now X C") and the device captures its own raw reading at that moment as
 * the calibration point ( PressureSetPointMbar / TempSetPoint actions). The
 * math lives in the pure calib_core component (host-tested).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Bit mask reported in VEDGA_ATTR_CHANNEL_STATUS (bits 0..2 are the sensor
 *  diagnostics; bit 3 is added by pressure_channel_status()). */
#define VEDGA_SENSOR_PRESENT  0x01 /* sensor ACKed on the bus */
#define VEDGA_SENSOR_READ_ERR 0x02 /* last read failed */
#define VEDGA_SENSOR_BUS_ERR  0x04 /* the I2C bus could not be created */

/** Values of one sensor, seeded into the ZCL attribute table at cluster
 *  creation (so the coordinator sees real data on its very first read).
 *  Raw counts are internal since 0.17.0 - they are kept in the snapshot for
 *  the bench diagnostics only, nothing publishes them over Zigbee. */
typedef struct {
    bool     present;
    uint8_t  status;
    int32_t  raw_p;
    uint16_t raw_t;
    int16_t  mbar;
    int16_t  temp;  /* 0.01 C */
} pressure_values_t;

/** Create the I2C buses and load the calibration (no sensor reads). Used by
 *  the deep-sleep cycle, which reads the sensors in parallel with the stack
 *  start. */
esp_err_t pressure_init(void);


/* --- deep-sleep cycle API (task 19, AGENTS.md section 19) ----------------- */

/** Read both sensors now (bounded by the driver timeouts), publish the
 *  attributes. Reporting is left to the wake cycle. */
void pressure_collect_now(void);

/** Explicit reports of one sensor endpoint (pressure, temperature, status). */
void pressure_report_ep(uint8_t index);

/** Snapshot of one sensor (index 0 = cold/EP1, 1 = hot/EP2). */
const pressure_values_t *pressure_values(uint8_t index);

/** Composed ChannelStatus of one channel: sensor bits 0..2 plus bit 3 when
 *  the reed contact of this channel has been noisy since power-on (LP bounce
 *  diagnostics). Reported in the custom cluster and used by report_mgr. */
uint8_t pressure_channel_status(uint8_t index);


/** Handle a write to the custom cluster. Returns true if the attribute is a
 *  pressure/temperature one (and was consumed). */
bool pressure_write_attr(uint8_t ep_id, uint16_t attr_id, void *new_value);

#if CONFIG_VEDGA_RIPPLE_EXPERIMENT
/* --- pressure ripple experiment (task 22, debug builds only) --------------
 * Collects a short burst of samples (readiness-polled, no fixed waits) over
 * RippleWindowMs and reduces it to a robust range + zero-crossings via
 * ripple_core. The config lives in RTC memory (survives deep sleep, resets on
 * power-up); the results mirror the last burst per channel. */
void      pressure_ripple_experiment(void);
uint16_t *pressure_ripple_window_ptr(void);     /* RTC: window, ms */
uint16_t *pressure_ripple_threshold_ptr(void);  /* RTC: threshold, mbar */
uint8_t  *pressure_ripple_force_ptr(void);      /* RTC: 1 = always */
uint16_t *pressure_ripple_mbar_ptr(uint8_t ch); /* mirror: last ripple, mbar */
uint16_t *pressure_ripple_pct_ptr(uint8_t ch);  /* mirror: last ripple, 0.01 % */
uint16_t *pressure_ripple_info_ptr(uint8_t ch); /* mirror: [15:8] crossings, [7:0] samples */
uint32_t *pressure_reed_edges_ptr(uint8_t ch);    /* mirror: raw reed edges */
uint32_t *pressure_reed_unstable_ptr(uint8_t ch); /* mirror: dropped transitions */
uint32_t *pressure_reed_pulse_ptr(uint8_t ch);    /* mirror: LP-confirmed pulses */

/** Report the raw reed counters (called from the wake cycle after the network
 *  is up, so the reports are actually delivered). */
void pressure_report_diag(void);
#endif

#if CONFIG_VEDGA_SENSOR_PROBE
/* --- sensor command-grid probe (task 22 diagnostic) ------------------------
 * Sweeps the JHM1200 command grid on both sensors (Get_Cal_S 0xB0..0xB7,
 * Get_Raw 0xA0/0xA7, and 3-byte variants), measures each command's conversion
 * time and status byte. The results are reported through the reed_edges
 * mirror: reed_edges_N = (cmd_idx << 24) | (time_ms << 8) | status_byte. */
void pressure_probe_sweep(void);
void pressure_probe_report(void);
#endif

#ifdef __cplusplus
}
#endif
