/*
 * Pure logic of the HPC wake cycle (task 19, AGENTS.md section 19).
 *
 * The HPC spends its life in deep sleep and runs one cycle per wakeup. This
 * module owns the decisions that must survive deep sleep:
 *  - is the LP core alive (its wake counter must keep moving);
 *  - the per-cycle flow ring (the 1 s tick of the light-sleep firmware does
 *    not exist here: a bin is one wake cycle, its duration is the period);
 *  - which values must be reported ("changed since the last SENT report"),
 *    including the hourly full report and the retry after a network outage;
 *  - how long to sleep next and whether the device is in the "unjoined" mode.
 *
 * No ESP-IDF or peripheral headers here: the adapter (main/wake_mgr.c) gathers
 * the current values, performs the reports and places `wake_state_t` in RTC
 * memory. Host tests: host_test/.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "wake_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Magic of an initialised wake_state_t ("WAKE"). */
#define WAKE_CORE_MAGIC 0x57414B45u

/** Device mode: normal (joined or retrying a known network) or unjoined
 *  (steering failed; sleeps until RESET or a new pulse). */
typedef enum {
    WAKE_MODE_NORMAL   = 0,
    WAKE_MODE_UNJOINED = 1,
} wake_mode_t;

/** Report groups. Each group is one coherent set of ZCL attributes. */
enum {
    WAKE_GROUP_METER0  = 0, /* EP1: summation, demand, status, pulses */
    WAKE_GROUP_METER1  = 1, /* EP2: same */
    WAKE_GROUP_SENSOR0 = 2, /* EP1: pressure, temperature, sensor status */
    WAKE_GROUP_SENSOR1 = 3, /* EP2: same */
    WAKE_GROUP_BATTERY = 4, /* voltage, percentage, exact mV */
    WAKE_GROUP_BOARD   = 5, /* board type (once, at join) */
    WAKE_GROUP_COUNT   = 6,
};

#define WAKE_GROUP_BIT(g) (1u << (g))
#define WAKE_GROUPS_ALL   ((1u << WAKE_GROUP_COUNT) - 1u)

/** Current values of one cycle, gathered by the adapter. */
typedef struct {
    /* meters */
    uint64_t total_ml[2];
    uint32_t pulses[2];
    uint16_t lph[2];      /* InstantaneousDemand, l/h */
    uint8_t  status[2];   /* Metering Status bitmap */
    uint16_t restarts;    /* LpRestarts */
    /* sensors: sensor_ok=false means "no reading" (absent or failed) */
    bool     sensor_ok[2];
    int16_t  mbar[2];     /* 0.1 kPa */
    int16_t  temp[2];     /* 0.01 C */
    uint8_t  sensor_status[2];
    /* battery + board */
    bool     battery_ok;  /* false: no measurement (ADC disabled) */
    uint8_t  volt_100mv;
    uint8_t  pct;         /* 0.5 % units */
    uint16_t mv;          /* exact millivolts (custom cluster) */
    uint8_t  board;
} wake_cur_t;

/** Persistent state: the adapter keeps it in RTC memory. */
typedef struct {
    uint32_t magic;              /* WAKE_CORE_MAGIC when initialised */
    uint32_t valid;              /* bit g: the sent[] shadow of group g is valid */
    /* LP liveness */
    uint32_t lp_wakes_seen;      /* last seen LP wake_count */
    int64_t  lp_progress_us;     /* when the counter last moved (RTC time) */
    /* report pacing */
    int64_t  last_full_report_us;
    /* flow ring: one bin per wake cycle, flow_bin_s seconds each */
    int64_t  last_cycle_us;
    uint32_t flow_bin_s;
    uint16_t flow_head;
    uint16_t flow[2][WAKE_FLOW_BINS];
    /* mode */
    uint8_t  mode;
    uint8_t  pad[3];
    /* last-sent snapshots (the report shadow) */
    uint64_t sent_total_ml[2];
    uint32_t sent_pulses[2];
    uint16_t sent_lph[2];
    uint8_t  sent_status[2];
    uint16_t sent_restarts;
    int16_t  sent_mbar[2];
    int16_t  sent_temp[2];
    uint8_t  sent_sensor_status[2];
    uint8_t  sent_volt_100mv;
    uint8_t  sent_pct;
    uint16_t sent_mv;
    uint8_t  sent_board;
} wake_state_t;

/** Initialise the state (cold start, RESET, power-on): everything invalid. */
void wake_core_reset(wake_state_t *st);

/** True when the state carries the right magic (RTC memory was initialised). */
bool wake_core_state_ok(const wake_state_t *st);

/** Forget what was sent (new network membership): the next plan reports every
 *  group, even the unchanged ones, and restarts the hourly clock. */
void wake_core_invalidate(wake_state_t *st);

/**
 * LP liveness check, run on every cycle.
 *
 * @return true when the LP core must be restarted (its wake counter did not
 *         move for WAKE_LIVENESS_TIMEOUT_S). The watermark is refreshed in
 *         both cases so the restarted core gets a fresh window.
 */
bool wake_core_liveness(wake_state_t *st, uint32_t lp_wakes, int64_t now_us);

/** Set the flow bin duration (the wake period); a change clears the ring. */
void wake_core_flow_configure(wake_state_t *st, uint32_t bin_s);

/**
 * Age the flow ring by the time since the previous cycle and add the pulses
 * of this cycle to the newest bin.
 */
void wake_core_flow_add(wake_state_t *st, uint32_t p0, uint32_t p1, int64_t now_us);

/** Instantaneous demand of one channel over `window_s` seconds, l/h. */
uint32_t wake_core_flow_lph(const wake_state_t *st, uint8_t ch, uint32_t window_s);

/**
 * Decide what to report.
 *
 * @param[in,out] st  State (read only, kept const-compatible).
 * @param[in]     now Current RTC time, microseconds.
 * @param[in]     cur Values of this cycle.
 * @param[out]    full Set to true when this must be a full report (hourly).
 * @return Bit mask of WAKE_GROUP_BIT(g) to report; 0 = nothing changed.
 */
uint32_t wake_core_report_plan(const wake_state_t *st, int64_t now_us, const wake_cur_t *cur,
                               bool *full);

/**
 * Record that the masked groups were sent (updates the shadow and the hourly
 * full-report clock). Must only be called after a successful submission.
 */
void wake_core_report_commit(wake_state_t *st, int64_t now_us, uint32_t mask, bool full,
                             const wake_cur_t *cur);

/** True when new pulses arrived while reporting and the loop may repeat. */
bool wake_core_loop_again(uint32_t iteration, uint32_t new_pulses, bool joined);

/** Network outcome of a cycle. */
typedef enum {
    WAKE_NET_JOINED       = 0, /* on the network, reachable */
    WAKE_NET_UNREACHABLE  = 1, /* knows the network, the network is not there */
    WAKE_NET_JOIN_FAILED  = 2, /* steering window expired: not on a network */
} wake_net_t;

/**
 * Plan the next sleep.
 *
 * @param[in,out] st       State; the mode is updated.
 * @param[in]     net      Network outcome of the cycle.
 * @param[out]    sleep_ms Periodic wake interval; 0 = wake only on pulses,
 *                         the watchdog timer and RESET (unjoined mode).
 */
void wake_core_plan_sleep(wake_state_t *st, wake_net_t net, uint32_t *sleep_ms);

#ifdef __cplusplus
}
#endif
