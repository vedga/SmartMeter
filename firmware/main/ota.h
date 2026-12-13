#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ezbee/zcl/zcl_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Configure OTA client parameters for the given endpoint. */
void ota_setup(uint8_t ep_id);

/** Keep the device awake while an OTA download is in progress (the parser
 *  state and the image offset live in RAM). */
void ota_hold_awake(bool hold);

/**
 * Ask the coordinator for a newer image (queryNextImageRequest).
 *
 * The server cannot push an Image Notify to a device that sleeps for a
 * minute: the parent keeps the frame for ~7.7 s only. So the deep-sleep cycle
 * polls instead - throttled to OTA_QUERY_PERIOD_S, and the response is fetched
 * by the polls of the same awake window. Call with the Zigbee lock held (the
 * cycle does); returns true when a query was sent.
 */
bool ota_poll_upgrade(void);

/** Clear the OTA query throttle: cold start (the RTC state may hold garbage
 *  from a previous firmware with a different RTC layout, task 26 fix —
 *  otherwise the device would never query for a new image). */
void ota_reset(void);

/** True while an OTA download keeps the device awake. */
bool ota_is_holding_awake(void);

/** Handle OTA-related ZCL core callbacks. Returns true when handled. */
bool ota_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message);

#ifdef __cplusplus
}
#endif
