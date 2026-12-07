#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialise battery measurement (no-op when disabled in app_config.h). */
esp_err_t battery_init(void);

/** Start periodic battery measurement (no-op when disabled). */
esp_err_t battery_start(void);

/** Configure default reporting intervals; call after the device joined. */
void battery_setup_reporting(void);

/** Debug: read the ADC now and print voltages to the console. */
void battery_measure_print(void);

/* --- deep-sleep cycle API (task 19, AGENTS.md section 19) ----------------- */

/** Measure now and publish the attributes (reporting is left to the cycle). */
void battery_measure_now(void);

/** Send the explicit battery reports (voltage, percentage, exact mV). */
void battery_report_now(void);

/** Last measured values (voltage 0.1 V, percentage 0.5 %, exact mV; zeros
 *  when the ADC is disabled). */
void battery_last(uint8_t *volt_100mv, uint8_t *pct, uint16_t *mv);

#ifdef __cplusplus
}
#endif
