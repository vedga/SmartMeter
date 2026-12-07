/*
 * Orchestrator of the deep-sleep wake cycle (task 19, AGENTS.md section 19).
 *
 * app_main ends in wake_mgr_run(); the function runs one full cycle and
 * enters deep sleep:
 *   1. restore the persistent cycle state (RTC memory);
 *   2. drain the LP counters, persist the new litres to NVS;
 *   3. start the Zigbee stack task, read the sensors and the battery in
 *      parallel with the stack initialisation/rejoin;
 *   4. resolve the network outcome, report only the changed values;
 *   5. repeat the collection while new pulses keep arriving;
 *   6. arm the LP wake timer (or none in the unjoined mode) and sleep.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Run one deep-sleep cycle; never returns (ends in deep sleep). */
void wake_mgr_run(void);

/** Open (or extend) the 5-minute service window (task 20): the current cycle
 *  stays awake with a fast poll, the sensors are re-read ~once a second and
 *  every change is reported immediately, so z2m commands and calibration
 *  entries land while the operator watches. Called from the control task
 *  (a short BOOT press); a press during deep sleep cannot wake the device
 *  (GPIO9 is not an LP pad) - it lands in the already-running cycle. */
void wake_mgr_service_open(void);

/** True while a factory reset is in flight (implemented in main.c next to
 *  app_zigbee_start_deep): the cycle must not sleep in the middle of it. */
bool app_factory_reset_in_flight(void);

/**
 * Implemented in main.c (it owns the ZCL data model): create and start the
 * Zigbee stack task of the deep-sleep mode. Unlike the light-sleep build it
 * creates no periodic application tasks; the cycle drives everything.
 */
void app_zigbee_start_deep(void);

#ifdef __cplusplus
}
#endif
