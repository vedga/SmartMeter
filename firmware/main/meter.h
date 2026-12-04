#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "ezbee/zcl/zcl_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Load persisted counters/settings (NVS "vedga", keys m{1,2}_*) into the
 * meter states. Must be called before the Zigbee device is created so the
 * attribute table is seeded with the restored values.
 *
 * @return ESP_OK, or ESP_ERR_NO_MEM when the internal mutex cannot be created.
 */
esp_err_t meter_init(void);

/**
 * Start the meter task: it starts the LP-core pulse counter (the LP core
 * counts reed pulses independently of the HP core), drains the LP counters
 * into the meter states, updates/reports the Zigbee attributes and persists
 * dirty channels to NVS.
 *
 * @return ESP_OK, or ESP_ERR_NO_MEM when the task cannot be created.
 */
esp_err_t meter_start(void);

/** Configure default reporting intervals; call after the device joined. */
void meter_setup_reporting(void);

/** Send an immediate volume report for both endpoints plus the battery
 *  values; called on a short BOOT press and at startup (Zigbee lock held). */
void meter_force_report(void);

/** Erase the meter NVS namespace and reset in-RAM state. */
void meter_erase_nvs(void);

/** Accessors used while building the ZCL data model. */
uint32_t meter_pulse_count(uint8_t index);
uint64_t meter_total_ml(uint8_t index);
uint16_t meter_pulses_per_liter(uint8_t index);
uint16_t meter_debounce_ms(uint8_t index);
uint16_t meter_leak_after_min(uint8_t index);
uint16_t meter_flow_window_s(uint8_t index);
uint64_t meter_base_ml(uint8_t index);
uint8_t  meter_status_bits(uint8_t index);

/**
 * Zigbee write callback for the meter's custom-cluster attributes
 * (pulses-per-litre, debounce, leak threshold/ack, flow window, base volume;
 * pressure calibration is forwarded to pressure.c). Runs in the Zigbee task:
 * only mutates state and asks for a persist - it must not publish attributes
 * or touch NVS directly.
 *
 * @param[in] ep_id      Endpoint the write was addressed to.
 * @param[in] attr_id    Custom-cluster attribute ID (VEDGA_ATTR_*).
 * @param[in] new_value  Raw received value (little-endian ZCL bytes).
 * @param[in] manuf_code Manufacturer code (unused).
 */
void meter_write_attr_cb(uint8_t ep_id, uint16_t attr_id, void *new_value, uint16_t manuf_code);

#ifdef __cplusplus
}
#endif
