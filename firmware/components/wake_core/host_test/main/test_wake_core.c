/*
 * Host tests (Linux target) of the HPC wake-cycle logic.
 *
 * Pure logic: no mocks needed. Time is passed in explicitly (RTC microseconds
 * on the device), values of a cycle come from a wake_cur_t.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "wake_core.h"

#define SEC 1000000LL

/** Baseline values of a cycle: everything "present" and steady. */
static wake_cur_t cur_base(void)
{
    wake_cur_t c;
    memset(&c, 0, sizeof(c));
    c.total_ml[0]     = 1000;
    c.total_ml[1]     = 2000;
    c.pulses[0]       = 1;
    c.pulses[1]       = 2;
    c.status[0]       = 0;
    c.status[1]       = 0;
    c.device_status   = 0;
    c.sensor_ok[0]    = true;
    c.sensor_ok[1]    = true;
    c.mbar[0]         = 2950; /* 295.0 kPa */
    c.mbar[1]         = 2900;
    c.temp[0]         = 1800; /* 18.00 C */
    c.temp[1]         = 1850;
    /* Analog Input Reliability of both sensors (task 26): reliable reading. */
    c.sensor_status[0] = 0;
    c.sensor_status[1] = 0;
    c.battery_ok      = true;
    c.volt_100mv      = 40;
    c.pct             = 180;
    c.mv              = 4000;
    /* Device clock (task 25): synced and steady, like the rest of the base. */
    c.time_valid      = true;
    c.local_time_s    = 850000000;
    c.time_status     = 0x02;
    return c;
}

/** Fresh state, committed once with cur_base(), so all groups are "sent". */
static void steady_state(wake_state_t *st, int64_t *now)
{
    wake_core_reset(st);
    wake_cur_t cur = cur_base();
    bool full;
    *now = 1 * SEC;
    uint32_t mask = wake_core_report_plan(st, *now, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUPS_ALL, mask);
    TEST_ASSERT_FALSE(full);
    wake_core_report_commit(st, *now, mask, full, &cur);
}

/* --- state ---------------------------------------------------------------- */

static void test_reset_invalidates_state(void)
{
    wake_state_t st;
    wake_core_reset(&st);
    TEST_ASSERT_EQUAL_UINT8(WAKE_MODE_NORMAL, st.mode);
}

/* --- report plan ---------------------------------------------------------- */

/* First cycle after RESET: everything is reported; after the commit nothing. */
static void test_first_cycle_reports_all(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    bool full = true;
    uint32_t mask = wake_core_report_plan(&st, now + 2 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(0, mask);
    TEST_ASSERT_FALSE(full);
}

/* A new litre reports only that channel's meter group. */
static void test_meter_change_reports_its_channel(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.total_ml[0] += 1000;
    cur.pulses[0] += 1;
    bool full;
    uint32_t mask = wake_core_report_plan(&st, now + 2 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_METER0), mask);
}

/* DeviceStatus (0.17.0, replaces LpRestarts) rides with the BOARD group: an
 * LP restart must reach the coordinator, the board itself never changes. */
static void test_device_status_reports_board_group(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.device_status = 0x01; /* LP core was restarted */
    bool full;
    uint32_t mask = wake_core_report_plan(&st, now + 2 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_BOARD), mask);

    /* Committed: no re-report while the bit stays the same. */
    wake_core_report_commit(&st, now + 2 * SEC, mask, false, &cur);
    mask = wake_core_report_plan(&st, now + 4 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(0, mask);
}

/* Status bitmap changes are reported (bit0 = CheckMeter). */
static void test_status_change_reports(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.status[1] = 1; /* CheckMeter */
    bool full;
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_METER1),
                             wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));
}

/* --- device wall clock (task 25, WAKE_GROUP_TIME) -------------------------- */

/* While the clock is not synced the group stays silent (0xFFFFFFFF would be
 * published as "unknown" otherwise) — also inside the hourly full report. */
static void test_time_not_reported_while_invalid(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.time_valid = false;
    bool full;
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    /* Due full report: everything except the wall clock. */
    st.last_full_report_us = now - (int64_t)WAKE_REPORT_ALL_S * SEC;
    const uint32_t mask = wake_core_report_plan(&st, now + 2 * SEC, &cur, &full);
    TEST_ASSERT_TRUE(full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUPS_ALL & ~WAKE_GROUP_BIT(WAKE_GROUP_TIME), mask);
}

/* Once synced, LocalTime moves every second: every cycle reports the group,
 * and the shadow never sticks. */
static void test_time_reported_every_cycle_when_valid(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.time_valid   = true;
    cur.local_time_s = cur_base().local_time_s + 60; /* the clock moved */
    cur.time_status  = 0x02;

    bool full;
    uint32_t mask = wake_core_report_plan(&st, now + 2 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_TIME), mask);

    /* Commit and repeat with the SAME value: no re-report (a cycle can repeat
     * within the loop, step 5). */
    wake_core_report_commit(&st, now + 2 * SEC, mask, false, &cur);
    mask = wake_core_report_plan(&st, now + 3 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(0, mask);

    /* The clock moved: report again. */
    cur.local_time_s += 60;
    mask = wake_core_report_plan(&st, now + 62 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_TIME), mask);
}

/* TimeStatus rides in the same group: losing the sync bit must reach the
 * coordinator even if LocalTime stayed the same. */
static void test_time_status_change_reports(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.time_status = 0; /* desynchronized (fresh boot with a stale clock) */
    bool full;
    uint32_t mask = wake_core_report_plan(&st, now + 2 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_TIME), mask);
    wake_core_report_commit(&st, now + 2 * SEC, mask, false, &cur);

    mask = wake_core_report_plan(&st, now + 4 * SEC, &cur, &full);
    TEST_ASSERT_EQUAL_UINT32(0, mask);
}

/* Pressure: >= 0.5 kPa; temperature: >= 0.2 C. */
static void test_sensor_thresholds(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    bool full;

    cur.mbar[0] = 2954; /* +4 = 0.4 kPa */
    cur.temp[0] = 1819; /* +19 = 0.19 C */
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    cur.mbar[0] = 2955; /* +5 = 0.5 kPa */
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_SENSOR0),
                             wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    cur = cur_base();
    cur.temp[0] = 1820; /* +20 = 0.20 C */
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_SENSOR0),
                             wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));
}

/* A disconnected sensor reports the status change; without a status change
 * nothing is reported even though mbar/temp are stale. */
static void test_sensor_absent_reports_status_only(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.sensor_ok[1]     = false;
    cur.sensor_status[1] = WAKE_AI_RELIABILITY_UNRELIABLE_OTHER; /* read error */
    bool full;
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_SENSOR1),
                             wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    /* Commit, then a cycle with the same absent status: nothing to report. */
    wake_core_report_commit(&st, now + 2 * SEC, WAKE_GROUP_BIT(WAKE_GROUP_SENSOR1), false, &cur);
    cur.mbar[1] = 1000; /* stale garbage while absent: must not count */
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, now + 4 * SEC, &cur, &full));
}

/* Battery: exact mV reports at >= 10 mV, the 0.1 V attribute and the
 * percentage report on any change. */
static void test_battery_deltas(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    bool full;

    cur.mv = 4009;
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    cur.mv = 4010;
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_BATTERY),
                             wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    cur = cur_base();
    cur.volt_100mv = 39;
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_BATTERY),
                             wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    cur = cur_base();
    cur.pct = 181;
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUP_BIT(WAKE_GROUP_BATTERY),
                             wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));
}

/* Without a battery measurement (ADC disabled) the group is never reported. */
static void test_battery_not_measured(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.battery_ok = false;
    cur.mv         = 0;
    bool full;
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));
}

/* --- standard status composition (task 26) --------------------------------- */

/* Metering Status: the standard CheckMeter covers BOTH causes (the noisy
 * reed of this channel and the device-wide LP-core restart), PipeEmpty is
 * passed through from the hysteresis decision. */
static void test_meter_status_composition(void)
{
    TEST_ASSERT_EQUAL_UINT8(0, wake_core_meter_status(false, false, false));
    TEST_ASSERT_EQUAL_UINT8(WAKE_METERING_CHECK_METER, wake_core_meter_status(true, false, false));
    TEST_ASSERT_EQUAL_UINT8(WAKE_METERING_CHECK_METER, wake_core_meter_status(false, true, false));
    TEST_ASSERT_EQUAL_UINT8(WAKE_METERING_CHECK_METER, wake_core_meter_status(true, true, false));
    TEST_ASSERT_EQUAL_UINT8(WAKE_METERING_CHECK_METER | WAKE_METERING_PIPE_EMPTY,
                            wake_core_meter_status(false, true, true));
}

/* PipeEmpty hysteresis: set near zero, clear above the clear threshold,
 * unchanged between them and never touched without a valid reading. */
static void test_pipe_empty_hysteresis(void)
{
    /* A valid reading near zero sets the bit (small suction is near zero). */
    TEST_ASSERT_TRUE(wake_core_pipe_empty(true, 0, false));
    TEST_ASSERT_TRUE(wake_core_pipe_empty(true, 50, false));
    TEST_ASSERT_TRUE(wake_core_pipe_empty(true, -30, false));
    /* Normal pressure clears it. */
    TEST_ASSERT_FALSE(wake_core_pipe_empty(true, 3500, true));
    TEST_ASSERT_FALSE(wake_core_pipe_empty(true, 101, true));
    /* Between the thresholds the previous decision holds. */
    TEST_ASSERT_TRUE(wake_core_pipe_empty(true, 75, true));
    TEST_ASSERT_FALSE(wake_core_pipe_empty(true, 75, false));
    TEST_ASSERT_EQUAL_INT(100, WAKE_PIPE_EMPTY_CLEAR_MBAR); /* 100 is NOT > 100 */
    /* No sensor: the decision is never touched. */
    TEST_ASSERT_TRUE(wake_core_pipe_empty(false, 3500, true));
    TEST_ASSERT_FALSE(wake_core_pipe_empty(false, 0, false));
}

/* Analog Input mapping: reliable -> the value; absent/bus/read -> NaN with
 * the standard Reliability and StatusFlags. */
static void test_analog_input_mapping(void)
{
    float   pv;
    uint8_t rel, flags;
    bool    oos;

    /* Reliable: kPa = mbar / 100, no flags. */
    wake_core_analog_input(WAKE_SENSOR_PRESENT, 4006, &pv, &rel, &flags, &oos);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 40.06f, pv);
    TEST_ASSERT_EQUAL_UINT8(WAKE_AI_RELIABILITY_NO_FAULT, rel);
    TEST_ASSERT_EQUAL_UINT8(0, flags);
    TEST_ASSERT_FALSE(oos);

    /* Absent: NoSensor, Fault | OutOfService, NaN. */
    wake_core_analog_input(0, 0, &pv, &rel, &flags, &oos);
    TEST_ASSERT_TRUE(isnan(pv));
    TEST_ASSERT_EQUAL_UINT8(WAKE_AI_RELIABILITY_NO_SENSOR, rel);
    TEST_ASSERT_EQUAL_UINT8(WAKE_AI_STATUS_FAULT | WAKE_AI_STATUS_OUT_OF_SERVICE, flags);
    TEST_ASSERT_TRUE(oos);

    /* Bus error wins over the read error (present but the bus failed). */
    wake_core_analog_input(WAKE_SENSOR_PRESENT | WAKE_SENSOR_BUS_ERR | WAKE_SENSOR_READ_ERR, 0,
                           &pv, &rel, &flags, &oos);
    TEST_ASSERT_TRUE(isnan(pv));
    TEST_ASSERT_EQUAL_UINT8(WAKE_AI_RELIABILITY_OPEN_LOOP, rel);
    TEST_ASSERT_EQUAL_UINT8(WAKE_AI_STATUS_FAULT, flags);
    TEST_ASSERT_FALSE(oos);

    /* Read error: present, unreliable. */
    wake_core_analog_input(WAKE_SENSOR_PRESENT | WAKE_SENSOR_READ_ERR, 0, &pv, &rel, &flags, &oos);
    TEST_ASSERT_TRUE(isnan(pv));
    TEST_ASSERT_EQUAL_UINT8(WAKE_AI_RELIABILITY_UNRELIABLE_OTHER, rel);
    TEST_ASSERT_EQUAL_UINT8(WAKE_AI_STATUS_FAULT, flags);
}

/* An unsent report is retried on the next cycle (network was absent). */
static void test_unsent_report_is_retried(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    cur.total_ml[0] += 1000;
    bool full;
    const uint32_t first = wake_core_report_plan(&st, now + 2 * SEC, &cur, &full);
    TEST_ASSERT_NOT_EQUAL_UINT32(0, first);
    /* No commit: the report did not go out. */
    TEST_ASSERT_EQUAL_UINT32(first, wake_core_report_plan(&st, now + 4 * SEC, &cur, &full));
}

/* Joining a new network invalidates the shadow: everything is reported. */
static void test_invalidate_reports_all(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    bool full;
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, now + 2 * SEC, &cur, &full));

    wake_core_invalidate(&st);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUPS_ALL,
                             wake_core_report_plan(&st, now + 4 * SEC, &cur, &full));
}

/* --- boot classification & DeviceStatus bits (0.22.2) ---------------------- */

/* Any reset is a cold start. The first boot of a new image is cold too - even
 * when it arrives as a deep-sleep wake: the OTA reboot can lose the race
 * against the wake cycle's deep sleep, and the new image then inherits the
 * previous image's RTC layout. A deep-sleep wake of the same image stays
 * warm. */
static void test_boot_is_cold(void)
{
    TEST_ASSERT_TRUE(wake_core_boot_is_cold(false, false));  /* reset/power-on */
    TEST_ASSERT_TRUE(wake_core_boot_is_cold(false, true));   /* reset          */
    TEST_ASSERT_TRUE(wake_core_boot_is_cold(true, true));    /* new image      */
    TEST_ASSERT_FALSE(wake_core_boot_is_cold(true, false));  /* routine wake   */
}

/* DeviceStatus bits: 0 = LP restarted, 1 = first boot of a new image,
 * 2 = image not confirmed (will roll back at the next reset). */
static void test_device_status_bits(void)
{
    TEST_ASSERT_EQUAL_HEX8(0x00, wake_core_device_status(false, false, false));
    TEST_ASSERT_EQUAL_HEX8(0x01, wake_core_device_status(true, false, false));
    TEST_ASSERT_EQUAL_HEX8(0x02, wake_core_device_status(false, true, false));
    TEST_ASSERT_EQUAL_HEX8(0x04, wake_core_device_status(false, false, true));
    TEST_ASSERT_EQUAL_HEX8(0x07, wake_core_device_status(true, true, true));
}

/* Everything is reported again once an hour (ZCL max interval). The clock
 * runs from the boot (last_full_report_us = 0 after reset). */
static void test_hourly_full_report(void)
{
    wake_state_t st;
    int64_t now;
    steady_state(&st, &now);

    wake_cur_t cur = cur_base();
    bool full = false;
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, WAKE_REPORT_ALL_S * SEC - 1, &cur,
                                                      &full));
    TEST_ASSERT_FALSE(full);

    uint32_t mask = wake_core_report_plan(&st, WAKE_REPORT_ALL_S * SEC, &cur, &full);
    TEST_ASSERT_TRUE(full);
    TEST_ASSERT_EQUAL_UINT32(WAKE_GROUPS_ALL, mask);

    wake_core_report_commit(&st, WAKE_REPORT_ALL_S * SEC, mask, full, &cur);
    /* The hourly clock restarts from the full report. */
    full = true;
    TEST_ASSERT_EQUAL_UINT32(0, wake_core_report_plan(&st, WAKE_REPORT_ALL_S * SEC + 2 * SEC,
                                                      &cur, &full));
    TEST_ASSERT_FALSE(full);
}

/* --- network outcome ------------------------------------------------------ */

/* Start/rejoin signals: the whole status table, factory-new or not. */
static void test_net_start_signals(void)
{
    const wake_net_sig_t sigs[] = {WAKE_NET_SIG_FIRST_START, WAKE_NET_SIG_REBOOT};

    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        TEST_ASSERT_EQUAL_UINT32(WAKE_NET_JOINED,
                                 wake_core_net_on_signal(WAKE_NET_STARTING, sigs[i],
                                                         WAKE_NET_STATUS_SUCCESS, false));
        TEST_ASSERT_EQUAL_UINT32(WAKE_NET_FACTORY_NEW,
                                 wake_core_net_on_signal(WAKE_NET_STARTING, sigs[i],
                                                         WAKE_NET_STATUS_SUCCESS, true));
        TEST_ASSERT_EQUAL_UINT32(WAKE_NET_UNREACHABLE,
                                 wake_core_net_on_signal(WAKE_NET_STARTING, sigs[i],
                                                         WAKE_NET_STATUS_NO_NETWORK, false));
        TEST_ASSERT_EQUAL_UINT32(WAKE_NET_REJECTED,
                                 wake_core_net_on_signal(WAKE_NET_STARTING, sigs[i],
                                                         WAKE_NET_STATUS_TCLK_FAILURE, false));
        TEST_ASSERT_EQUAL_UINT32(WAKE_NET_UNREACHABLE,
                                 wake_core_net_on_signal(WAKE_NET_STARTING, sigs[i],
                                                         WAKE_NET_STATUS_OTHER, false));
    }
}

/* Steering: success joins, a failed attempt returns to starting, and a
 * concluded window stays concluded. */
static void test_net_steering(void)
{
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_JOINED,
                             wake_core_net_on_signal(WAKE_NET_STARTING, WAKE_NET_SIG_STEERING,
                                                     WAKE_NET_STATUS_SUCCESS, false));
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_STARTING,
                             wake_core_net_on_signal(WAKE_NET_STARTING, WAKE_NET_SIG_STEERING,
                                                     WAKE_NET_STATUS_NO_NETWORK, false));
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_JOIN_FAILED,
                             wake_core_net_on_signal(WAKE_NET_JOIN_FAILED, WAKE_NET_SIG_STEERING,
                                                     WAKE_NET_STATUS_OTHER, false));
}

/* Leave always means "membership is gone". */
static void test_net_leave(void)
{
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_REJECTED,
                             wake_core_net_on_signal(WAKE_NET_JOINED, WAKE_NET_SIG_LEAVE,
                                                     WAKE_NET_STATUS_SUCCESS, false));
}

/* The wait timeout turns an unresolved state into "unreachable". */
static void test_net_timeout(void)
{
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_UNREACHABLE, wake_core_net_on_timeout(WAKE_NET_STARTING));
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_UNREACHABLE, wake_core_net_on_timeout(WAKE_NET_IDLE));
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_JOINED, wake_core_net_on_timeout(WAKE_NET_JOINED));
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_UNREACHABLE, wake_core_net_on_timeout(WAKE_NET_UNREACHABLE));
    TEST_ASSERT_EQUAL_UINT32(WAKE_NET_JOIN_FAILED, wake_core_net_on_timeout(WAKE_NET_JOIN_FAILED));
}

/* Which states end the wait. */
static void test_net_resolved(void)
{
    TEST_ASSERT_FALSE(wake_core_net_resolved(WAKE_NET_IDLE));
    TEST_ASSERT_FALSE(wake_core_net_resolved(WAKE_NET_STARTING));
    TEST_ASSERT_TRUE(wake_core_net_resolved(WAKE_NET_JOINED));
    TEST_ASSERT_TRUE(wake_core_net_resolved(WAKE_NET_UNREACHABLE));
    TEST_ASSERT_TRUE(wake_core_net_resolved(WAKE_NET_FACTORY_NEW));
    TEST_ASSERT_TRUE(wake_core_net_resolved(WAKE_NET_REJECTED));
    TEST_ASSERT_TRUE(wake_core_net_resolved(WAKE_NET_JOIN_FAILED));
}

/* The actions of one cycle follow from the outcome. */
static void test_net_plan(void)
{
    wake_net_plan_t p;

    wake_core_net_plan(WAKE_NET_JOINED, &p);
    TEST_ASSERT_FALSE(p.start_join_window);
    TEST_ASSERT_FALSE(p.reset_network);
    TEST_ASSERT_TRUE(p.report);

    wake_core_net_plan(WAKE_NET_UNREACHABLE, &p);
    TEST_ASSERT_FALSE(p.start_join_window);
    TEST_ASSERT_FALSE(p.reset_network);
    TEST_ASSERT_FALSE(p.report);

    wake_core_net_plan(WAKE_NET_FACTORY_NEW, &p);
    TEST_ASSERT_TRUE(p.start_join_window);
    TEST_ASSERT_FALSE(p.reset_network);
    TEST_ASSERT_FALSE(p.report);

    wake_core_net_plan(WAKE_NET_REJECTED, &p);
    TEST_ASSERT_TRUE(p.start_join_window);
    TEST_ASSERT_TRUE(p.reset_network);
    TEST_ASSERT_FALSE(p.report);
}

/* --- liveness ------------------------------------------------------------- */

static void test_liveness_progress_and_timeout(void)
{
    wake_state_t st;
    wake_core_reset(&st);

    /* First check: the watermark is taken from the current counter. */
    TEST_ASSERT_FALSE(wake_core_liveness(&st, 5, 10 * SEC));
    TEST_ASSERT_FALSE(wake_core_liveness(&st, 5, 20 * SEC));

    /* 61 s without progress: the LP core is declared dead. */
    TEST_ASSERT_TRUE(wake_core_liveness(&st, 5, 71 * SEC));

    /* The restarted core gets a fresh window. */
    TEST_ASSERT_FALSE(wake_core_liveness(&st, 5, 80 * SEC));
    TEST_ASSERT_FALSE(wake_core_liveness(&st, 6, 90 * SEC));
    /* Progress refreshes the window. */
    TEST_ASSERT_FALSE(wake_core_liveness(&st, 6, 91 * SEC));
    TEST_ASSERT_FALSE(wake_core_liveness(&st, 6, 150 * SEC));
    TEST_ASSERT_TRUE(wake_core_liveness(&st, 6, 151 * SEC));
}

/* --- loop and sleep plan -------------------------------------------------- */

static void test_loop_again(void)
{
    TEST_ASSERT_TRUE(wake_core_loop_again(0, 1, true));
    TEST_ASSERT_FALSE(wake_core_loop_again(0, 0, true));
    TEST_ASSERT_FALSE(wake_core_loop_again(0, 1, false));
    TEST_ASSERT_TRUE(wake_core_loop_again(WAKE_CYCLE_MAX_LOOP - 2, 1, true));
    TEST_ASSERT_FALSE(wake_core_loop_again(WAKE_CYCLE_MAX_LOOP - 1, 1, true));
}

static void test_sleep_plan(void)
{
    wake_state_t st;
    wake_core_reset(&st);

    uint32_t sleep_ms = 12345;
    wake_core_plan_sleep(&st, WAKE_NET_JOINED, &sleep_ms);
    TEST_ASSERT_EQUAL_UINT32(WAKE_PERIOD_S * 1000u, sleep_ms);
    TEST_ASSERT_EQUAL_UINT8(WAKE_MODE_NORMAL, st.mode);

    wake_core_plan_sleep(&st, WAKE_NET_UNREACHABLE, &sleep_ms);
    TEST_ASSERT_EQUAL_UINT32(WAKE_PERIOD_S * 1000u, sleep_ms);
    TEST_ASSERT_EQUAL_UINT8(WAKE_MODE_NORMAL, st.mode);

    wake_core_plan_sleep(&st, WAKE_NET_JOIN_FAILED, &sleep_ms);
    TEST_ASSERT_EQUAL_UINT32(0, sleep_ms);
    TEST_ASSERT_EQUAL_UINT8(WAKE_MODE_UNJOINED, st.mode);

    wake_core_plan_sleep(&st, WAKE_NET_FACTORY_NEW, &sleep_ms);
    TEST_ASSERT_EQUAL_UINT32(0, sleep_ms);
    TEST_ASSERT_EQUAL_UINT8(WAKE_MODE_UNJOINED, st.mode);

    wake_core_plan_sleep(&st, WAKE_NET_JOINED, &sleep_ms);
    TEST_ASSERT_EQUAL_UINT32(WAKE_PERIOD_S * 1000u, sleep_ms);
    TEST_ASSERT_EQUAL_UINT8(WAKE_MODE_NORMAL, st.mode);
}

/*
 * Entry point of the Linux-target build: the FreeRTOS Linux port provides
 * main() and calls app_main(); the process is terminated explicitly after the
 * summary so the runner gets the exit status.
 */
/* --- service window (task 20) --------------------------------------------- */

static void test_service_window_open_extend_expire(void)
{
    wake_state_t st;
    wake_core_reset(&st);
    const int64_t t0 = 1000 * SEC;

    TEST_ASSERT_FALSE(wake_core_service_active(&st, t0));

    /* Open for WAKE_SERVICE_WINDOW_S. */
    wake_core_service_open(&st, t0, WAKE_SERVICE_WINDOW_S);
    TEST_ASSERT_TRUE(wake_core_service_active(&st, t0 + 1 * SEC));
    TEST_ASSERT_TRUE(wake_core_service_active(&st, t0 + (WAKE_SERVICE_WINDOW_S - 1) * SEC));
    TEST_ASSERT_FALSE(wake_core_service_active(&st, t0 + WAKE_SERVICE_WINDOW_S * SEC));

    /* A repeated press before the expiry extends the window, never shortens. */
    wake_core_service_open(&st, t0 + 10 * SEC, WAKE_SERVICE_WINDOW_S);
    TEST_ASSERT_TRUE(wake_core_service_active(&st, t0 + WAKE_SERVICE_WINDOW_S * SEC));
    TEST_ASSERT_FALSE(wake_core_service_active(&st, t0 + (10 + WAKE_SERVICE_WINDOW_S) * SEC));
}

/* --- factory reset policy (task 20, 07.12 bench finding) ------------------- */

static void test_factory_reset_plan(void)
{
    /* Joined: leave + a bounded grace so the cleared NIB/keys reach NVS
     * before the restart (the flat 2-s wait let the device rejoin). */
    wake_factory_plan_t p = wake_core_factory_reset_plan(true);
    TEST_ASSERT_TRUE(p.leave);
    TEST_ASSERT_EQUAL_UINT32(WAKE_RESET_GRACE_MS, p.grace_ms);

    /* Factory new: nothing to leave, restart immediately. */
    p = wake_core_factory_reset_plan(false);
    TEST_ASSERT_FALSE(p.leave);
    TEST_ASSERT_EQUAL_UINT32(0, p.grace_ms);
}

/* --- window LED policy (task 21) -------------------------------------------- */

static void test_window_led_policy(void)
{
    /* Any open window → heartbeat (the device is ready for commands). */
    TEST_ASSERT_EQUAL(WAKE_LED_HEARTBEAT, wake_core_window_led(true, false));
    TEST_ASSERT_EQUAL(WAKE_LED_HEARTBEAT, wake_core_window_led(false, true));
    TEST_ASSERT_EQUAL(WAKE_LED_HEARTBEAT, wake_core_window_led(true, true));
    /* No window → dark (normal deep-sleep cycles save the battery). */
    TEST_ASSERT_EQUAL(WAKE_LED_OFF, wake_core_window_led(false, false));
}

void app_main(void)
{
    UNITY_BEGIN();

    RUN_TEST(test_reset_invalidates_state);
    RUN_TEST(test_first_cycle_reports_all);
    RUN_TEST(test_meter_change_reports_its_channel);
    RUN_TEST(test_device_status_reports_board_group);
    RUN_TEST(test_service_window_open_extend_expire);
    RUN_TEST(test_factory_reset_plan);
    RUN_TEST(test_window_led_policy);
    RUN_TEST(test_status_change_reports);
    RUN_TEST(test_time_not_reported_while_invalid);
    RUN_TEST(test_time_reported_every_cycle_when_valid);
    RUN_TEST(test_time_status_change_reports);
    RUN_TEST(test_meter_status_composition);
    RUN_TEST(test_pipe_empty_hysteresis);
    RUN_TEST(test_analog_input_mapping);
    RUN_TEST(test_sensor_thresholds);
    RUN_TEST(test_sensor_absent_reports_status_only);
    RUN_TEST(test_battery_deltas);
    RUN_TEST(test_battery_not_measured);
    RUN_TEST(test_unsent_report_is_retried);
    RUN_TEST(test_invalidate_reports_all);
    RUN_TEST(test_boot_is_cold);
    RUN_TEST(test_device_status_bits);
    RUN_TEST(test_hourly_full_report);
    RUN_TEST(test_liveness_progress_and_timeout);
    RUN_TEST(test_loop_again);
    RUN_TEST(test_net_start_signals);
    RUN_TEST(test_net_steering);
    RUN_TEST(test_net_leave);
    RUN_TEST(test_net_timeout);
    RUN_TEST(test_net_resolved);
    RUN_TEST(test_net_plan);
    RUN_TEST(test_sleep_plan);

    exit(UNITY_END());
}
