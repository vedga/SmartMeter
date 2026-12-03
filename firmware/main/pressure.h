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
 * two calibration points (PressureZeroRaw / PressureRefRaw + PressureRefMbar),
 * all writable over Zigbee and persisted in NVS.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Diagnostic bit mask reported in VEDGA_ATTR_SENSOR_STATUS. */
#define VEDGA_SENSOR_PRESENT  0x01 /* sensor ACKed on the bus */
#define VEDGA_SENSOR_READ_ERR 0x02 /* last read failed */
#define VEDGA_SENSOR_BUS_ERR  0x04 /* the I2C bus could not be created */

/** Configure both bit-banged buses. Never fails because of a missing sensor. */
esp_err_t pressure_init(void);

/** Load calibration from NVS and start the sampling task. */
esp_err_t pressure_start(void);

/** Configure reporting for the standard pressure/temperature clusters. */
void pressure_setup_reporting(void);

/** Handle a write to the custom cluster. Returns true if the attribute is a
 *  pressure/temperature one (and was consumed). */
bool pressure_write_attr(uint8_t ep_id, uint16_t attr_id, void *new_value);

#ifdef __cplusplus
}
#endif
