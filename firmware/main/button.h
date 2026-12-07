/*
 * BOOT button (GPIO9, active low) gesture handling.
 *
 * The button task polls the pin, debounces by polling, and classifies the
 * release duration:
 *   < 1 s    -> short press (report + announce)
 *   5..10 s  -> network reset (keep calibration/counters)
 *   >= 10 s  -> factory reset (network + calibration + counters)
 *
 * LED feedback while holding: white at 1 s, blue fast at 5 s, red fast at 10 s.
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BUTTON_EVENT_NONE = 0,
    BUTTON_EVENT_SHORT_PRESS,
    BUTTON_EVENT_NETWORK_RESET,
    BUTTON_EVENT_FACTORY_RESET,
} button_event_t;

typedef void (*button_handler_t)(button_event_t event);

/** Configure the BOOT button and start the poll task.
 *  @p handler runs in the button task; it must not block. */
esp_err_t button_init(button_handler_t handler);

/** True while the button is physically pressed (active low). Valid after
 *  button_init(); used by the wake cycle to stay awake during a hold. */
bool button_is_down(void);

#ifdef __cplusplus
}
#endif
