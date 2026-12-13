/*
 * Report decision of the deep-sleep wake cycle (task 19, AGENTS.md 19.3).
 *
 * The cycle reports only the values that changed since the last SENT report
 * (the shadow lives in wake_core's RTC state), plus a full report once an
 * hour. The ZCL reporting engine (min interval 1 s) cannot be used here: the
 * stack is only up for a fraction of a second per cycle.
 */
#pragma once

#include <stdint.h>

#include "wake_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Gather the current values of this cycle from the modules. Also feeds the
 *  PipeEmpty hysteresis (the sensor readings are the input). */
void report_mgr_snapshot(wake_state_t *st, wake_cur_t *cur);

/**
 * Decide and send the reports of the changed groups.
 *
 * @param[in,out] st     Persistent cycle state (the report shadow).
 * @param[in]     now_us Current RTC time.
 * @param[out]    full   Set to true when this was a full report.
 * @return The sent group mask (0 = nothing changed).
 */
uint32_t report_mgr_flush(wake_state_t *st, int64_t now_us, bool *full);

/** Publish DeviceStatus now (after an LP restart); the report follows from
 *  the wake cycle (the BOARD group carries the change). Requires the ZCL
 *  model (call from a task context, never from a Zigbee callback). */
void report_mgr_device_status_now(void);

#ifdef __cplusplus
}
#endif
