/*
 * Sleepy end device power manager (stage 2).
 * See sleep_mgr.c and AGENTS.md section "Энергопотребление (этап 2)".
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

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

/** True while an OTA session keeps the device awake (the deep-sleep wake
 *  cycle must not enter deep sleep then). */
bool sleep_mgr_ota_locked(void);

/** Sleep quality diagnostic: permille of 1/min probe samples taken since boot
 *  in which the IEEE 802.15.4 radio was actively RX/TX. 0 = the radio sleeps
 *  between polls (healthy); ~1000 = radio never sleeps (rx_on_when_idle=1 or
 *  a held PM lock) - the ~76 mA failure mode found 2026-12-02. */
uint16_t sleep_mgr_radio_active_permille(void);

#ifdef __cplusplus
}
#endif
