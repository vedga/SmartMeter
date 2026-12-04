#pragma once

#include <stdint.h>
#include "esp_err.h"

/** Load and start the LP-core pulse counter (CONFIG_VEDGA_METER_SOURCE_LP_CORE). */
esp_err_t meter_lp_init(uint16_t debounce_ms);

/** Read the LP counters and return how many new pulses each channel has seen
 *  since the previous call. */
void meter_lp_poll(uint32_t delta[2]);

