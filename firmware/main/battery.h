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

#ifdef __cplusplus
}
#endif
