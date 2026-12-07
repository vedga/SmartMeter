/*
 * Hardware seam of the LP-core pulse counter.
 *
 * Implemented by the LP adapter (lpc_hal/lp/lpc_hal_lp.c), which is compiled
 * into the LP binary only, and replaced by a CMock mock in host tests. The pure
 * logic in components/lpc_core talks to the hardware through this header and
 * through nothing else.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Current value of the LP timer counter (48-bit, RTC_SLOW ticks). */
uint64_t lpc_hal_ticks(void);

/** @brief Calibrated RTC_SLOW ticks per second (0 if calibration is unavailable). */
uint32_t lpc_hal_ticks_per_s(void);

/**
 * @brief Read a reed input level.
 *
 * @param channel 0 = GPIO0 (meter 1), 1 = GPIO1 (meter 2).
 * @return 1 for open (internal pull-up high), 0 for closed to GND.
 */
uint32_t lpc_hal_level(uint32_t channel);

/** @brief Arm the wake-on-any-edge condition on both reed inputs (called once). */
void lpc_hal_pins_arm(void);

/** @brief Arm the single LP alarm to fire after @p us microseconds. */
void lpc_hal_alarm_us(uint64_t us);

/** @brief Disable the LP alarm (no active software timers left). */
void lpc_hal_alarm_cancel(void);

/** @brief Request a wakeup of the main (HPC) core. */
void lpc_hal_wake_hp(void);

/**
 * @brief Consume a pending HPC->LP kick, if one arrived while this run was
 *        executing.
 *
 * The HP trigger is a one-shot wakeup source: a kick that lands while the LP
 * core is already awake does not schedule another wakeup, it only leaves the
 * PMU interrupt raw bit set. The LP program checks this right before halting
 * and runs one more step instead of going deaf (see AGENTS: "pending kick").
 *
 * @return true when a kick was pending (and has been cleared).
 */
bool lpc_hal_kick_pending(void);

#ifdef __cplusplus
}
#endif
