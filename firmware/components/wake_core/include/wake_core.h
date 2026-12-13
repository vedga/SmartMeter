/*
 * Pure logic of the HPC wake cycle (task 19, AGENTS.md section 19).
 *
 * The HPC spends its life in deep sleep and runs one cycle per wakeup. This
 * module owns the decisions that must survive deep sleep:
 *  - is the LP core alive (its wake counter must keep moving);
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

/** Device mode: normal (joined or retrying a known network) or unjoined
 *  (steering failed; sleeps until RESET or a new pulse). */
typedef enum {
    WAKE_MODE_NORMAL   = 0,
    WAKE_MODE_UNJOINED = 1,
} wake_mode_t;

/** Report groups. Each group is one coherent set of ZCL attributes. */
enum {
    WAKE_GROUP_METER0  = 0, /* EP1: summation, status, pulses */
    WAKE_GROUP_METER1  = 1, /* EP2: same */
    WAKE_GROUP_SENSOR0 = 2, /* EP1: pressure, temperature, Analog Input status */
    WAKE_GROUP_SENSOR1 = 3, /* EP2: same */
    WAKE_GROUP_BATTERY = 4, /* voltage, percentage, exact mV */
    WAKE_GROUP_BOARD   = 5, /* EP1: DeviceStatus (LP restart); named after the
                             * former BoardType attribute, which moved to the
                             * standard Basic HWVersion in task 26 */
    WAKE_GROUP_TIME    = 6, /* EP1: LocalTime (every cycle), TimeStatus (task 25) */
    WAKE_GROUP_COUNT   = 7,
};

#define WAKE_GROUP_BIT(g) (1u << (g))
#define WAKE_GROUPS_ALL   ((1u << WAKE_GROUP_COUNT) - 1u)

/** Current values of one cycle, gathered by the adapter. */
typedef struct {
    /* meters */
    uint64_t total_ml[2];
    uint32_t pulses[2];
    uint8_t  status[2];   /* Metering Status bitmap */
    uint8_t  device_status; /* DeviceStatus bitmap (EP1), bit0 = LP restarted */
    /* sensors: sensor_ok=false means "no reading" (absent or failed) */
    bool     sensor_ok[2];
    int16_t  mbar[2];     /* 0.1 kPa */
    int16_t  temp[2];     /* 0.01 C */
    uint8_t  sensor_status[2]; /* Analog Input Reliability (the SENSOR group
                                * change key; the Fault/OutOfService flags are
                                * derived from it deterministically) */
    /* battery */
    bool     battery_ok;  /* false: no measurement (ADC disabled) */
    uint8_t  volt_100mv;
    uint8_t  pct;         /* 0.5 % units */
    uint16_t mv;          /* exact millivolts (custom cluster) */
    /* device wall clock (task 25): LocalTime is reported every cycle while
     * the clock is valid (it moves every second), TimeStatus on change. */
    bool     time_valid;
    uint32_t local_time_s;
    uint8_t  time_status;
} wake_cur_t;

/** Persistent state: the adapter keeps it in RTC memory. */
typedef struct {
    uint32_t valid;              /* bit g: the sent[] shadow of group g is valid */
    /* LP liveness */
    uint32_t lp_wakes_seen;      /* last seen LP wake_count */
    int64_t  lp_progress_us;     /* when the counter last moved (RTC time) */
    /* report pacing */
    int64_t  last_full_report_us;
    /* mode */
    uint8_t  mode;
    uint8_t  pad[3];
    /* service window (BOOT): while now_us < svc_until_us the cycle keeps the
     * device awake with a fast poll (task 20). */
    int64_t  svc_until_us;
    /* last-sent snapshots (the report shadow) */
    uint64_t sent_total_ml[2];
    uint32_t sent_pulses[2];
    uint8_t  sent_status[2];
    uint8_t  sent_device_status;
    int16_t  sent_mbar[2];
    int16_t  sent_temp[2];
    uint8_t  sent_sensor_status[2];
    uint8_t  sent_volt_100mv;
    uint8_t  sent_pct;
    uint16_t sent_mv;
    uint32_t sent_local_time;
    uint8_t  sent_time_status;
} wake_state_t;

/** Initialise the state (cold start, RESET, power-on): everything invalid. */
void wake_core_reset(wake_state_t *st);

/** Forget what was sent (new network membership): the next plan reports every
 *  group, even the unchanged ones, and restarts the hourly clock. */
void wake_core_invalidate(wake_state_t *st);

/* --- boot classification (0.22.2, OTA rollback fix) ------------------------- */

/**
 * Cold-start decision of the cycle. Any non-deep-sleep boot is cold: the boot
 * machinery reloaded/cleared the RTC memory. The first boot of a NEW firmware
 * image is cold too, even though it may arrive as a deep-sleep wake: the OTA
 * reboot can lose the race against the wake cycle's deep sleep (ota.c FINISH),
 * and on such a boot the bootloader skips the RTC segments, so the new image
 * inherits the previous image's RTC layout (the 0.22.0 rollback on the object,
 * 13.12). The first-boot flag is the SDK's own "new image" marker
 * (ESP_OTA_IMG_PENDING_VERIFY).
 */
bool wake_core_boot_is_cold(bool deep_sleep_wake, bool image_first_boot);

/* --- DeviceStatus bits (0xFC00/0x0008, 0.22.2) ------------------------------ */

#define WAKE_DEVICE_LP_RESTARTED      0x01 /* the LP safety net restarted the core */
#define WAKE_DEVICE_IMAGE_FIRST_BOOT  0x02 /* first boot of a new firmware image  */
#define WAKE_DEVICE_IMAGE_UNCONFIRMED 0x04 /* image not confirmed: it will roll
                                            * back at the next reset              */

/** Build the DeviceStatus attribute value from the diagnostic flags. */
uint8_t wake_core_device_status(bool lp_restarted, bool image_first_boot,
                                bool image_unconfirmed);

/**
 * LP liveness check, run on every cycle.
 *
 * @return true when the LP core must be restarted (its wake counter did not
 *         move for WAKE_LIVENESS_TIMEOUT_S). The watermark is refreshed in
 *         both cases so the restarted core gets a fresh window.
 */
bool wake_core_liveness(wake_state_t *st, uint32_t lp_wakes, int64_t now_us);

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

/* --- standard status composition (task 26, AGENTS.md 26) ------------------- */

/* Water Metering Status bits used by the device (EZB_ZCL_METERING_WATER_*). */
#define WAKE_METERING_CHECK_METER 0x01
#define WAKE_METERING_PIPE_EMPTY  0x08

/* Analog Input (Basic) codes in use (EZB_ZCL_ANALOG_INPUT_*): Reliability
 *  enum and StatusFlags bits. */
#define WAKE_AI_RELIABILITY_NO_FAULT         0x00
#define WAKE_AI_RELIABILITY_NO_SENSOR        0x01
#define WAKE_AI_RELIABILITY_OPEN_LOOP        0x04
#define WAKE_AI_RELIABILITY_UNRELIABLE_OTHER 0x07
#define WAKE_AI_STATUS_FAULT                 0x02
#define WAKE_AI_STATUS_OUT_OF_SERVICE        0x08

/* Sensor diagnostic bits, identical to VEDGA_SENSOR_* in main/pressure.h
 *  (duplicated here to keep wake_core free of adapter headers):
 *  bit0 = the sensor answered on the bus, bit1 = read error, bit2 = bus error. */
#define WAKE_SENSOR_PRESENT  0x01
#define WAKE_SENSOR_READ_ERR 0x02
#define WAKE_SENSOR_BUS_ERR  0x04

/**
 * PipeEmpty inference with hysteresis (task 26): a gauge pressure near zero
 * marks an empty/vented pipe. Set when the sensor is ok and |P| <=
 * WAKE_PIPE_EMPTY_SET_MBAR, cleared when |P| > WAKE_PIPE_EMPTY_CLEAR_MBAR;
 * unchanged between the thresholds and without a valid reading (the bit is
 * never set from a missing or failing sensor).
 *
 * @param[in]     sensor_ok The sensor answered and the read is reliable.
 * @param[in]     mbar      Gauge pressure, mbar (may be slightly negative).
 * @param[in]     current   The previous PipeEmpty decision.
 * @return The new PipeEmpty decision.
 */
bool wake_core_pipe_empty(bool sensor_ok, int16_t mbar, bool current);

/**
 * Water Metering Status bits of one channel (task 26): the standard
 * CheckMeter covers BOTH the noisy reed of this channel and the LP-core
 * restart (both meters may have missed pulses; the cause is told apart by
 * the custom DeviceStatus attribute), PipeEmpty comes from the hysteresis.
 *
 * @param[in] noisy_reed The reed bounce series of this channel is over the
 *                       noisy-contact threshold.
 * @param[in] lp_restarted The LP core was restarted by the safety net.
 * @param[in] pipe_empty   The current PipeEmpty decision.
 * @return The Metering Status byte published in cluster 0x0702.
 */
uint8_t wake_core_meter_status(bool noisy_reed, bool lp_restarted, bool pipe_empty);

/**
 * Analog Input (Basic) attributes of one sensor (task 26): the sensor
 * diagnostics map onto the standard Reliability / StatusFlags /
 * OutOfService, and PresentValue is NaN while the reading is unreliable
 * (the float analogue of the 0x8000 "invalid value" of the measurement
 * clusters). Reliability determines the flags deterministically, so it is
 * enough as the report change key.
 *
 * @param[in]  sensor_status  WAKE_SENSOR_* bit mask of the channel.
 * @param[in]  mbar           Gauge pressure, mbar (used when reliable).
 * @param[out] present_kpa    PresentValue in kPa (NaN when unreliable).
 * @param[out] reliability    Reliability enum value.
 * @param[out] status_flags   StatusFlags bitmap.
 * @param[out] out_of_service OutOfService flag.
 */
void wake_core_analog_input(uint8_t sensor_status, int16_t mbar, float *present_kpa,
                            uint8_t *reliability, uint8_t *status_flags, bool *out_of_service);

#ifdef __cplusplus
}
#endif
