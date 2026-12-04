#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Configure the reed pads and start the LP-core pulse counter.
 *
 * Must be called from meter_init(), before the Zigbee device is created.
 *
 * What it does:
 *  1. Puts GPIO0/GPIO1 into RTC-IO input mode with the internal pull-up
 *     enabled. This MUST happen before the LP binary is loaded - the LP core
 *     assumes the pads are already in RTC function and pulled up.
 *  2. Loads the embedded LP binary (ulp/main.c) into LP RAM and starts the
 *     LP core with the wake sources HP_CPU | LP_IO | LP_TIMER.
 *  3. Enables the ULP as an HP wake source, so a confirmed pulse wakes the
 *     HP core out of light sleep immediately (otherwise the pulse would only
 *     be picked up at the next 3 s Zigbee poll).
 *
 * @param[in] debounce_ms Debounce window in milliseconds; copied into the LP
 *                        shared memory and used for the verification window.
 *                        Must be non-zero (guarded by the caller: meter_load()
 *                        substitutes the default for 0).
 * @return ESP_OK on success, or the error from the RTC-IO setup, binary load,
 *         LP core start or wake-source configuration.
 */
esp_err_t meter_lp_init(uint16_t debounce_ms);

/**
 * Fetch the pulses counted by the LP core since the previous call.
 *
 * The LP core owns the authoritative per-pin counters in LP RAM; this function
 * only reads them and translates the difference into per-channel deltas for
 * the meter task. There is no critical section: both sides access the 32-bit
 * counters with single aligned loads/stores.
 *
 * @param[out] delta delta[0] / delta[1] receive the number of new confirmed
 *                   pulses on GPIO0 / GPIO1 since the previous call. Never
 *                   negative: the HP core resets the LP counters to 0 before
 *                   the LP core starts, and they only grow afterwards.
 */
void meter_lp_poll(uint32_t delta[2]);

/** Log the LP core liveness counters (once a minute from the meter task). */
void meter_lp_diag(void);

#ifdef __cplusplus
}
#endif
