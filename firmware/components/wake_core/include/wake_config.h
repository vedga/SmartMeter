/*
 * Compile-time configuration of the HPC wake cycle.
 *
 * Pure logic: no ESP-IDF headers. Values marked "after measurement" are
 * initial guesses recorded in AGENTS.md (section 19) and revisited on the
 * bench.
 */
#pragma once

/** Standard wake period in seconds (LP timer). 60 s is the production value
 *  (deep-sleep current measurement, battery life); set 2 for bench debugging
 *  of the report cadence. The LP pulse wake is immediate in any case. */
#define WAKE_PERIOD_S 60

/** How long the cycle waits for the network to resolve, in milliseconds.
 *  A rejoin attempt with the coordinator absent ends with NO_NETWORK after
 *  5-8 s (measured 2026-12-07, AGENTS section 19), so the wait must cover it. */
#define WAKE_NET_WAIT_MS 8000

/** Network steering window for a factory-new (or removed) device, seconds. */
#define WAKE_JOIN_WINDOW_S 300

/** A full report (all values, even unchanged) at least this often, seconds. */
#define WAKE_REPORT_ALL_S 3600

/** Upper bound of the "new pulses arrived while reporting" loop. */
#define WAKE_CYCLE_MAX_LOOP 10

/** The LP core is declared dead when its wake counter did not move for this
 *  long. Matches LPC_WATCHDOG_S (components/lpc_core/include/lpc_config.h). */
#define WAKE_LIVENESS_TIMEOUT_S 60

/** Battery millivolts: report when the value moved by at least this much. */
#define WAKE_BATTERY_MV_DELTA 10

/** Pressure: report on >= 0.5 kPa change (value unit is 0.1 kPa). */
#define WAKE_PRESSURE_DELTA_01KPA 5

/** Temperature: report on >= 0.2 C change (value unit is 0.01 C). */
#define WAKE_TEMP_DELTA_001C 20

/** How long to keep the device awake for an asynchronous leave (network
 *  reset, factory reset) to complete and the cleared NIB/keys to reach NVS.
 *  Bounds both a live parent (leave completes fast) and a force-removed one
 *  (the leave is never answered; the grace expires). */
#define WAKE_RESET_GRACE_MS 5000

/** PipeEmpty inference (task 26): a gauge pressure near zero marks an empty
 *  or vented pipe. Set/clear thresholds in mbar, with hysteresis. Initial
 *  values chosen above the sensor noise floor by estimate; to be tuned from
 *  the object's graphs (the sensors stay at the object). */
#define WAKE_PIPE_EMPTY_SET_MBAR   50
#define WAKE_PIPE_EMPTY_CLEAR_MBAR 100

/** Service window opened by a short BOOT press, seconds: the device stays
 *  awake with a fast poll (z2m commands are guaranteed to arrive) and the
 *  sensors are re-read ~once a second, so calibration entries show up
 *  immediately. Repeated presses extend the window (task 20). */
#define WAKE_SERVICE_WINDOW_S 300
