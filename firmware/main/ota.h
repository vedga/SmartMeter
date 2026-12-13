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
 *  from a previous firmware with a different RTC layout — otherwise the
 *  device would never query for a new image). */
void ota_reset(void);

/* --- image confirmation (0.22.2, OTA rollback fix) -------------------------- */

/** One-time classification of this boot, before any RTC-resident state is
 *  used (app_main calls it first). */
void ota_boot_state_init(void);

/** True when this boot runs a NEW firmware image (the SDK's own marker: the
 *  running OTA slot is still ESP_OTA_IMG_PENDING_VERIFY). The first boot of a
 *  new image may arrive as a deep-sleep wake and must be treated as cold. */
bool ota_image_first_boot(void);

/** Confirm the running image (cancel the bootloader rollback) with a
 *  read-back; repairs a lost otadata entry by re-selecting the slot. Idempotent
 *  and cheap when the image is already confirmed, so the wake cycle calls it
 *  every cycle. Returns true when the image is confirmed. */
bool ota_confirm_image(void);

/** True when the last confirmation attempt failed (DeviceStatus bit2): the
 *  image will roll back at the next reset until a retry succeeds. */
bool ota_image_unconfirmed(void);

/** True while an OTA download keeps the device awake. */
bool ota_is_holding_awake(void);

/** Handle OTA-related ZCL core callbacks. Returns true when handled. */
bool ota_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message);

#ifdef __cplusplus
}
#endif
