#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ezbee/zcl/zcl_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Configure OTA client parameters for the given endpoint. */
void ota_setup(uint8_t ep_id);

/** Handle OTA-related ZCL core callbacks. Returns true when handled. */
bool ota_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message);

#ifdef __cplusplus
}
#endif
