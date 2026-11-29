/*
 * Sleepy end device power manager (stage 2).
 * See sleep_mgr.c and AGENTS.md section "Энергопотребление (этап 2)".
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Configure power management and GPIO wakeup sources. Call once in
 *  app_main after the meter inputs are configured, before Zigbee start. */
void sleep_mgr_init(void);

/** Apply sleepy-ZED poll intervals. Call after each successful (re)join
 *  (Zigbee callback context: ezb_* calls are allowed without the lock). */
void sleep_mgr_on_joined(void);

/** Suppress light sleep while an OTA download is running. */
void sleep_mgr_ota_lock(bool hold);

#ifdef __cplusplus
}
#endif
