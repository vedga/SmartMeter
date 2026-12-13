/*
 * HPC side of the LP-core pulse counter.
 *
 * Responsibilities:
 *  - prepare the reed pads and (re)start the LP program when needed;
 *  - hand the LP timer requests over (request block + kick) and wait for the
 *    LP core to consume them;
 *  - drain the pulse deltas for the meter task;
 *  - keep the safety net: the LP heartbeat must keep moving, otherwise the LP
 *    core is restarted and the restart is reported.
 *
 * The LP program itself is pure logic (components/lpc_core) plus a thin
 * hardware adapter (components/lpc_hal/lp) and shares its state with this
 * module through LP RAM (lpc_shared_t).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "lpc_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Event bits returned by lpc_link_poll(). */
#define LPC_LINK_EV_RESTARTED 0x01u

/**
 * @brief Prepare the reed pads and start the LP program.
 *
 * Called once from meter_init(), before the Zigbee device is created. The LP
 * binary is (re)loaded on a cold boot and on any reset; after a wakeup caused
 * by the LP core itself the running program and its counters are kept.
 *
 * The binary is embedded by the component that owns the ulp_embed_binary()
 * call (main), which passes its bounds in: lpc_link must not depend on the
 * archive/symbol layout of that component.
 *
 * @param gpio0     GPIO of reed channel 0 (GPIO0 on both boards).
 * @param gpio1     GPIO of reed channel 1 (GPIO1 on both boards).
 * @param bin_start Start of the embedded LP binary.
 * @param bin_end   End of the embedded LP binary.
 * @param fw_changed True when this boot runs a NEW firmware image (it may
 *                   arrive as a deep-sleep wake, in which case the RTC
 *                   baseline s_seen[] holds foreign data and must be
 *                   resynchronised by reloading the LP program).
 */
esp_err_t lpc_link_init(int gpio0, int gpio1, const uint8_t *bin_start, const uint8_t *bin_end,
                        bool fw_changed);

/**
 * @brief Drain pulse deltas and check the LP core liveness.
 *
 * Called from the meter task. Returns a bit mask of LPC_LINK_EV_* events: a
 * set LPC_LINK_EV_RESTARTED means the LP core was just restarted by the
 * safety net (the counters restart from zero, the caller must republish the
 * restart counter).
 *
 * @param[out] delta New pulses per channel since the previous call.
 * @return LPC_LINK_EV_* bits.
 */
uint32_t lpc_link_poll(uint32_t delta[2]);

/**
 * @brief Arm an HPC timer in the LP core.
 *
 * The request is published through the shared request block and the LP core is
 * kicked; the call waits until the LP core has consumed the request.
 *
 * @param id Timer id, LPC_HP_TIMER_FIRST..LPC_HP_TIMER_FIRST+LPC_HP_TIMER_COUNT-1.
 * @param ms Interval in milliseconds; 0 cancels the timer.
 * @return ESP_OK, ESP_ERR_INVALID_ARG for a foreign id, ESP_ERR_TIMEOUT when
 *         the LP core did not consume the request in time.
 */
esp_err_t lpc_link_timer_set(uint32_t id, uint32_t ms);

/** @brief Cancel an HPC timer (same as lpc_link_timer_set(id, 0)). */
esp_err_t lpc_link_timer_cancel(uint32_t id);

/**
 * @brief True while the timer cell is armed (the HPC armed it before sleeping
 *        and has not seen it fire yet).
 */
bool lpc_link_timer_is_active(uint32_t id);

/**
 * @brief True when the cell is empty; for a timer the HPC armed before sleep
 *        this means it fired.
 */
bool lpc_link_timer_has_fired(uint32_t id);

/** @brief Number of automatic LP core restarts since power-on. */
uint16_t lpc_link_restart_count(void);

/** @brief LP program runs since it was loaded (diagnostics and the deep-sleep
 *         self-test: it must keep moving while the HPC sleeps). */
uint32_t lpc_link_wake_count(void);

/** @brief Longest series of reed level changes per channel since the LP
 *         program was loaded (contact-quality diagnostics). */
uint32_t lpc_link_series_max(uint8_t ch);

/** @brief Raw reed edge count / dropped transitions / confirmed pulses per
 *         channel since the LP program was loaded (diagnostics). */
uint32_t lpc_link_edges(uint8_t ch);
uint32_t lpc_link_unstable(uint8_t ch);
uint32_t lpc_link_pulse(uint8_t ch);

/**
 * @brief Wake a halted LP core ("kick").
 *
 * Used by the timer request path and by the target tests that drive the LP
 * state machine with injected levels.
 */
void lpc_link_kick(void);

/** @brief Log the shared block (diagnostics, once a minute from the meter task). */
void lpc_link_diag(void);

#if CONFIG_LPC_TEST_HOOKS
/** Test build only: make channel @p ch read @p level (1 = open) instead of the
 *  pad, and wake the LP core so it processes the change. */
void lpc_link_test_inject(uint8_t ch, uint32_t level);

/** Test build only: return the channel to reading the real pad. */
void lpc_link_test_clear(uint8_t ch);
#endif

#ifdef __cplusplus
}
#endif
