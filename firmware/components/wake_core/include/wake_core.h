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

/** Magic of an initialised wake_state_t ("WAK2"): bumped when the layout of
 *  the state changes (0.17.0 diagnostics/service window) so stale RTC memory
 *  from a previous firmware is discarded instead of misinterpreted. */
#define WAKE_CORE_MAGIC 0x57414B32u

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
    uint8_t  device_status; /* DeviceStatus bitmap (EP1), bit0 = LP restarted */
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
    /* service window (BOOT): while now_us < svc_until_us the cycle keeps the
     * device awake with a fast poll (task 20). */
    int64_t  svc_until_us;
    /* last-sent snapshots (the report shadow) */
    uint64_t sent_total_ml[2];
    uint32_t sent_pulses[2];
    uint16_t sent_lph[2];
    uint8_t  sent_status[2];
    uint8_t  sent_device_status;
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

/* --- factory reset (task 20) ------------------------------------------------ */

/** What a factory reset must do about the network. */
typedef struct {
    bool     leave;    /* the device believes it is joined: send the leave */
    uint32_t grace_ms; /* keep the device awake for the leave to complete and
                        * the cleared NIB/keys to reach NVS; 0 = restart now */
} wake_factory_plan_t;

/**
 * Factory-reset network policy (07.12 bench finding): a flat 2-s wait let the
 * restart overtake the leave/persistence, the device booted still knowing its
 * network and rejoined WITHOUT permit-join. The wait is bounded by
 * WAKE_RESET_GRACE_MS, so it also covers the "thinks joined but was
 * force-removed" case, where the leave is never answered. A factory-new
 * device has nothing to leave.
 */
wake_factory_plan_t wake_core_factory_reset_plan(bool joined);

/* --- window LED policy (task 21) -------------------------------------------- */

/** LED policy of the service/commissioning windows: while the device is ready
 *  for commands, a green heartbeat (50 ms per second) marks the window;
 *  outside the windows the LED is dark (energy). The adapter maps
 *  WAKE_LED_HEARTBEAT onto the green heartbeat pattern of status_led. */
typedef enum {
    WAKE_LED_OFF = 0,
    WAKE_LED_HEARTBEAT = 1,
} wake_led_mode_t;

wake_led_mode_t wake_core_window_led(bool service_active, bool commissioning_active);

/* --- service window (task 20) ---------------------------------------------- */

/** Open (or extend) the service window: the cycle keeps the device awake with
 *  a fast poll for WAKE_SERVICE_WINDOW_S. A repeated call never shortens the
 *  window. The state is RTC-persistent, but the window only matters within
 *  one awake session (BOOT cannot wake the device from deep sleep). */
void wake_core_service_open(wake_state_t *st, int64_t now_us, uint32_t window_s);

/** True while the service window is open. */
bool wake_core_service_active(const wake_state_t *st, int64_t now_us);

/* --- network outcome (pure part of net_mgr) ------------------------------- */

/** Network state of the cycle. */
typedef enum {
    WAKE_NET_IDLE = 0,        /* the stack has not started yet */
    WAKE_NET_STARTING,        /* stack started, no outcome yet */
    WAKE_NET_JOINED,          /* on the network, reachable */
    WAKE_NET_UNREACHABLE,     /* knows the network, the network is not there */
    WAKE_NET_FACTORY_NEW,     /* not on a network: steering needed */
    WAKE_NET_REJECTED,        /* membership refused (TC rejoin) / left */
    WAKE_NET_JOIN_FAILED,     /* the steering window expired */
} wake_net_state_t;

/** Stack signal kinds that change the network state (mapped from ezbee). */
typedef enum {
    WAKE_NET_SIG_FIRST_START = 0, /* EZB_BDB_SIGNAL_DEVICE_FIRST_START */
    WAKE_NET_SIG_REBOOT,          /* EZB_BDB_SIGNAL_DEVICE_REBOOT */
    WAKE_NET_SIG_STEERING,        /* EZB_BDB_SIGNAL_STEERING */
    WAKE_NET_SIG_LEAVE,           /* EZB_ZDO_SIGNAL_LEAVE */
} wake_net_sig_t;

/** Status of a stack signal (mapped from EZB_BDB_STATUS_*). */
typedef enum {
    WAKE_NET_STATUS_SUCCESS = 0,
    WAKE_NET_STATUS_NO_NETWORK,    /* EZB_BDB_STATUS_NO_NETWORK */
    WAKE_NET_STATUS_TCLK_FAILURE,  /* EZB_BDB_STATUS_TCLK_EX_FAILURE */
    WAKE_NET_STATUS_OTHER,
} wake_net_status_t;

/** Apply a stack signal to the network state. Factory-new is reported by the
 *  stack in the start signals (ezb_bdb_is_factory_new()). */
wake_net_state_t wake_core_net_on_signal(wake_net_state_t cur, wake_net_sig_t sig,
                                         wake_net_status_t status, bool factory_new);

/** The wait for an outcome expired: an unresolved state becomes unreachable. */
wake_net_state_t wake_core_net_on_timeout(wake_net_state_t cur);

/** True for the states that end the wait (an outcome is known). */
bool wake_core_net_resolved(wake_net_state_t state);

/** Actions of one cycle derived from the network outcome. */
typedef struct {
    bool start_join_window; /* run the steering window (factory new/rejected) */
    bool reset_network;     /* local network reset first (membership rejected) */
    bool report;            /* the device may send reports */
} wake_net_plan_t;

/** Decide the cycle actions from the network outcome. */
void wake_core_net_plan(wake_net_state_t state, wake_net_plan_t *plan);

/**
 * Plan the next sleep.
 *
 * @param[in,out] st       State; the mode is updated.
 * @param[in]     net      Network outcome of the cycle.
 * @param[out]    sleep_ms Periodic wake interval; 0 = wake only on pulses,
 *                         the watchdog timer and RESET (unjoined mode).
 */
void wake_core_plan_sleep(wake_state_t *st, wake_net_state_t net, uint32_t *sleep_ms);

#ifdef __cplusplus
}
#endif
