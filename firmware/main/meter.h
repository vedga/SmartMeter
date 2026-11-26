#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "ezbee/zcl/zcl_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Load persisted counters and configure the pulse GPIOs.
 * Must be called before the Zigbee device is created (attribute defaults).
 */
esp_err_t meter_init(void);

/** Start the task that turns GPIO edges into Zigbee attribute updates. */
esp_err_t meter_start(void);

/** Configure default reporting intervals; call after the device joined. */
void meter_setup_reporting(void);

/** Send an immediate Metering report for both endpoints (coordinator). */
void meter_force_report(void);

/** Erase the meter NVS namespace and reset in-RAM counters/calibration. */
void meter_erase_nvs(void);

/** Accessors used while building the ZCL data model. */
uint32_t meter_pulse_count(uint8_t index);
uint32_t meter_volume_liters(uint8_t index);
uint16_t meter_pulses_per_liter(uint8_t index);
uint16_t meter_debounce_ms(uint8_t index);

/** Handler for writes to the custom cluster (pulses/litre, debounce). */
void meter_write_attr_cb(uint8_t ep_id, uint16_t attr_id, void *new_value, uint16_t manuf_code);

#ifdef __cplusplus
}
#endif
