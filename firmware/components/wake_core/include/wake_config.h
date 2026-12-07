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

/** Flow ring capacity in bins; one bin per wake cycle. 256 bins x 2 channels
 *  x 2 bytes = 1 KB in RTC memory. */
#define WAKE_FLOW_BINS 256

/** Battery millivolts: report when the value moved by at least this much. */
#define WAKE_BATTERY_MV_DELTA 10

/** Pressure: report on >= 0.5 kPa change (value unit is 0.1 kPa). */
#define WAKE_PRESSURE_DELTA_01KPA 5

/** Temperature: report on >= 0.2 C change (value unit is 0.01 C). */
#define WAKE_TEMP_DELTA_001C 20

/** Instantaneous demand: report on >= 5 l/h change (or a drop to zero). */
#define WAKE_DEMAND_DELTA_LPH 5
