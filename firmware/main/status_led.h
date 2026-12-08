/*
 * Status LED driver — one WS2812 (RGB) on the board.
 *
 * A single high-priority task owns the LED strip and renders patterns
 * non-blockingly. Other modules only post events / update a few volatile
 * counters, so the LED keeps working (and can show "stalled") even if the
 * Zigbee task is busy or stuck.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LED_MODE_OFF = 0,
    LED_MODE_BOOT,           /* white flash */
    LED_MODE_STEERING,       /* blue slow blink — waiting for network */
    LED_MODE_JOINED,         /* green heartbeat — normal operation */
    LED_MODE_OTA_RECEIVING,  /* yellow flash per data chunk; stalled >10 s = alternating red/orange */
    LED_MODE_OTA_VERIFY,     /* cyan fast blink — check/apply */
    LED_MODE_OTA_SUCCESS,    /* green solid — about to reboot */
    LED_MODE_OTA_ERROR,      /* red flashes, then back to the previous network mode */
    LED_MODE_SERVICE,             /* green heartbeat 50 ms/s — service/commissioning
                                   * window: the device is awake and ready for commands */
    LED_MODE_NET_RESET_ARMED,     /* blue fast blink — network reset armed (button hold) */
    LED_MODE_FACTORY_RESET_ARMED, /* red fast blink — factory reset armed (button hold) */
} led_mode_t;

/** Create the strip + LED task. Must be called once, before any other call. */
esp_err_t status_led_init(void);

/** Set the base mode (network / OTA state). */
void status_led_set_mode(led_mode_t mode);

/** One-shot activity pulse (e.g. a data report), ignored during OTA modes. */
void status_led_pulse(uint8_t r, uint8_t g, uint8_t b, uint32_t ms);

/** Current mode (for guarded transitions: do not stomp OTA/steering modes). */
led_mode_t status_led_mode(void);

/** Mark a received OTA block: @p file_offset is the current download offset.
 *  Resets the stall timer and drives the yellow "data heartbeat". */
void status_led_ota_activity(uint32_t file_offset);

/** Drive the secondary plain LED, if the board has one (no-op otherwise).
 *  Off by default; the firmware does not call this yet (battery budget). */
void status_led_aux_set(bool on);

#ifdef __cplusplus
}
#endif
