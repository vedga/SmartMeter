/*
 * Pure logic of the LP-core pulse counter and its software timer table.
 *
 * The LP program runs once per wakeup (ulp_lp_core_halt() restarts it), so the
 * whole state lives in `lpc_shared` and every decision is recomputed from the
 * hardware counter and the current pin levels on each run.
 */
#pragma once

#include "lpc_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief One LP-core run: account the elapsed time, run the pulse state
 *        machines, apply HPC timer requests and arm the next alarm.
 *
 * Called from the LP program entry point on every wakeup, and once on the cold
 * start right after the HP core has loaded the binary. Always leaves the alarm
 * armed for the nearest active timer, or disabled when no timer is active.
 */
void lpc_core_step(void);

#ifdef __cplusplus
}
#endif
