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

/* --- deep-sleep cycle API (task 19, AGENTS.md section 19) ----------------- */

/** Account the LP deltas drained by the wake cycle and publish the values. */
void meter_apply_delta(const uint32_t delta[2]);

/** Same accounting without publishing into the ZCL model (the stack is not
 *  up in the liveness-only cycle of the unjoined mode). */
void meter_apply_delta_quiet(const uint32_t delta[2]);

/** Persist the dirty channels immediately (the cycle has no timer task). */
void meter_persist_now(void);

/** Last computed instantaneous demand of one channel, l/h. */
uint32_t meter_flow_lph(uint8_t index);

/** Store the demand computed by the cycle, run the leak latch, publish. */
void meter_set_demand(uint8_t index, uint32_t lph);

/** Publish the LP restart counter into the attribute table. */
void meter_publish_lp_restarts(void);

/** Explicit reports of one endpoint (summation, demand, status, pulses,
 *  restarts); no-op when the device is not joined. */
void meter_report_ep(uint8_t index);

/** Accessors used while building the ZCL data model. */
uint32_t meter_pulse_count(uint8_t index);
uint64_t meter_total_ml(uint8_t index);
uint16_t meter_pulses_per_liter(uint8_t index);
uint16_t meter_leak_after_min(uint8_t index);
uint16_t meter_flow_window_s(uint8_t index);
uint64_t meter_base_ml(uint8_t index);
uint8_t  meter_status_bits(uint8_t index);

/**
 * Zigbee write callback for the meter's custom-cluster attributes
 * (pulses-per-litre, leak threshold/ack, flow window, base volume;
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
