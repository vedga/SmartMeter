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
 * @param fw_changed True when this boot runs a NEW firmware image (passed to
 *                   lpc_link_init: the LP baselines must be resynchronised).
 * @return ESP_OK, or ESP_ERR_NO_MEM when the internal mutex cannot be created.
 */
esp_err_t meter_init(bool fw_changed);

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

/** Explicit reports of one endpoint (summation, status, pulses); no-op when
 *  the device is not joined. */
void meter_report_ep(uint8_t index);

/** Accessors used while building the ZCL data model. */
uint32_t meter_pulse_count(uint8_t index);
uint64_t meter_total_ml(uint8_t index);
uint32_t meter_ml_per_pulse(uint8_t index);
uint64_t meter_base_ml(uint8_t index);
uint8_t  meter_status_bits(uint8_t index);

/**
 * Feed the PipeEmpty hysteresis of one channel with the fresh reading
 * (task 26). Called by the report snapshot, which owns the sensor values;
 * the decision itself is pure logic (wake_core_pipe_empty) and the state
 * survives deep sleep in RTC memory. The standard Metering Status bit3 is
 * composed live in meter_status_bits().
 *
 * @param[in] index     Channel index, 0 or 1.
 * @param[in] sensor_ok The sensor answered and the read is reliable.
 * @param[in] mbar      Gauge pressure, mbar.
 */
void meter_update_pipe_empty(uint8_t index, bool sensor_ok, int16_t mbar);

/** Clear the PipeEmpty hysteresis state of both channels: cold start (the
 *  RTC state may hold garbage from a previous firmware, task 26 fix). */
void meter_reset_pipe_empty(void);

/**
 * Zigbee write callback for the meter's custom-cluster attributes
 * (millilitres-per-pulse, base volume; pressure calibration is forwarded to
 * pressure.c). Runs in the Zigbee task: only mutates state and asks for a
 * persist - it must not publish attributes or touch NVS directly.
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
