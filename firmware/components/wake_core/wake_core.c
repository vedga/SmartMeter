/*
 * Pure logic of the HPC wake cycle. See include/wake_core.h.
 */
#include <stddef.h>
#include <string.h>

#include "wake_core.h"

/** Absolute value of a signed difference of two reportable values. */
static uint32_t delta_u32(int32_t a, int32_t b)
{
    int32_t d = a - b;
    return (uint32_t)(d < 0 ? -d : d);
}

void wake_core_reset(wake_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->mode = WAKE_MODE_NORMAL;
    /* lp_progress_us = 0: the first liveness check on this boot sees progress
     * (or a fresh window) and starts the timer from the boot time. */
}

void wake_core_invalidate(wake_state_t *st)
{
    st->valid               = 0;
    st->last_full_report_us = 0;
}

bool wake_core_boot_is_cold(bool deep_sleep_wake, bool image_first_boot)
{
    return !deep_sleep_wake || image_first_boot;
}

uint8_t wake_core_device_status(bool lp_restarted, bool image_first_boot, bool image_unconfirmed)
{
    uint8_t status = 0;
    if (lp_restarted) {
        status |= WAKE_DEVICE_LP_RESTARTED;
    }
    if (image_first_boot) {
        status |= WAKE_DEVICE_IMAGE_FIRST_BOOT;
    }
    if (image_unconfirmed) {
        status |= WAKE_DEVICE_IMAGE_UNCONFIRMED;
    }
    return status;
}

bool wake_core_liveness(wake_state_t *st, uint32_t lp_wakes, int64_t now_us)
{
    if (lp_wakes != st->lp_wakes_seen) {
        st->lp_wakes_seen  = lp_wakes;
        st->lp_progress_us = now_us;
        return false;
    }
    if (now_us - st->lp_progress_us > (int64_t)WAKE_LIVENESS_TIMEOUT_S * 1000000) {
        st->lp_progress_us = now_us; /* the restarted core gets a fresh window */
        return true;
    }
    return false;
}

/** Does the meter group of one channel differ from the last sent snapshot? */
static bool meter_changed(const wake_state_t *st, uint8_t ch, const wake_cur_t *cur)
{
    if (cur->total_ml[ch] != st->sent_total_ml[ch]) {
        return true;
    }
    if (cur->pulses[ch] != st->sent_pulses[ch]) {
        return true;
    }
    if (cur->status[ch] != st->sent_status[ch]) {
        return true;
    }
    return false;
}

/** Does the sensor group of one channel differ from the last sent snapshot? */
static bool sensor_changed(const wake_state_t *st, uint8_t ch, const wake_cur_t *cur)
{
    if (cur->sensor_status[ch] != st->sent_sensor_status[ch]) {
        return true;
    }
    if (!cur->sensor_ok[ch]) {
        return false; /* no reading: only the status attribute is meaningful */
    }
    if (delta_u32((int32_t)cur->mbar[ch], (int32_t)st->sent_mbar[ch]) >= WAKE_PRESSURE_DELTA_01KPA) {
        return true;
    }
    if (delta_u32((int32_t)cur->temp[ch], (int32_t)st->sent_temp[ch]) >= WAKE_TEMP_DELTA_001C) {
        return true;
    }
    return false;
}

uint32_t wake_core_report_plan(const wake_state_t *st, int64_t now_us, const wake_cur_t *cur,
                               bool *full)
{
    const bool due_full = (now_us - st->last_full_report_us) >= (int64_t)WAKE_REPORT_ALL_S * 1000000;
    if (full) {
        *full = due_full;
    }
    if (due_full) {
        /* The full report refreshes everything - except the wall clock while
         * it is invalid (nothing to report: LocalTime would be "not set"). */
        uint32_t all = WAKE_GROUPS_ALL;
        if (!cur->time_valid) {
            all &= ~WAKE_GROUP_BIT(WAKE_GROUP_TIME);
        }
        return all;
    }

    uint32_t mask = 0;

    for (uint8_t ch = 0; ch < 2; ch++) {
        const uint32_t bit = WAKE_GROUP_BIT(WAKE_GROUP_METER0 + ch);
        if (!(st->valid & bit) || meter_changed(st, ch, cur)) {
            mask |= bit;
        }
    }
    for (uint8_t ch = 0; ch < 2; ch++) {
        const uint32_t bit = WAKE_GROUP_BIT(WAKE_GROUP_SENSOR0 + ch);
        if (!(st->valid & bit) || sensor_changed(st, ch, cur)) {
            mask |= bit;
        }
    }
    if (cur->battery_ok &&
        (!(st->valid & WAKE_GROUP_BIT(WAKE_GROUP_BATTERY)) ||
         cur->volt_100mv != st->sent_volt_100mv || cur->pct != st->sent_pct ||
         delta_u32((int32_t)cur->mv, (int32_t)st->sent_mv) >= WAKE_BATTERY_MV_DELTA)) {
        mask |= WAKE_GROUP_BIT(WAKE_GROUP_BATTERY);
    }
    /* Board type never changes at runtime; DeviceStatus (same group) does:
     * a LP restart must reach the coordinator. */
    if (!(st->valid & WAKE_GROUP_BIT(WAKE_GROUP_BOARD)) ||
        cur->device_status != st->sent_device_status) {
        mask |= WAKE_GROUP_BIT(WAKE_GROUP_BOARD);
    }
    /* Device time (task 25): report every cycle while the clock is valid -
     * the LocalTime value moves every second, so the shadow never sticks. */
    if (cur->time_valid &&
        (!(st->valid & WAKE_GROUP_BIT(WAKE_GROUP_TIME)) ||
         cur->local_time_s != st->sent_local_time ||
         cur->time_status != st->sent_time_status)) {
        mask |= WAKE_GROUP_BIT(WAKE_GROUP_TIME);
    }

    return mask;
}

void wake_core_report_commit(wake_state_t *st, int64_t now_us, uint32_t mask, bool full,
                             const wake_cur_t *cur)
{
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_METER0)) {
        st->sent_total_ml[0] = cur->total_ml[0];
        st->sent_pulses[0]   = cur->pulses[0];
        st->sent_status[0]   = cur->status[0];
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_METER1)) {
        st->sent_total_ml[1] = cur->total_ml[1];
        st->sent_pulses[1]   = cur->pulses[1];
        st->sent_status[1]   = cur->status[1];
    }
    for (uint8_t ch = 0; ch < 2; ch++) {
        if (mask & WAKE_GROUP_BIT(WAKE_GROUP_SENSOR0 + ch)) {
            st->sent_mbar[ch]          = cur->mbar[ch];
            st->sent_temp[ch]          = cur->temp[ch];
            st->sent_sensor_status[ch] = cur->sensor_status[ch];
        }
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_BATTERY)) {
        st->sent_volt_100mv = cur->volt_100mv;
        st->sent_pct        = cur->pct;
        st->sent_mv         = cur->mv;
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_BOARD)) {
        st->sent_device_status = cur->device_status;
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_TIME)) {
        st->sent_local_time  = cur->local_time_s;
        st->sent_time_status = cur->time_status;
    }

    st->valid |= mask;
    if (full) {
        st->last_full_report_us = now_us;
    }
}

bool wake_core_loop_again(uint32_t iteration, uint32_t new_pulses, bool joined)
{
    if (!joined || new_pulses == 0) {
        return false;
    }
    return iteration + 1 < WAKE_CYCLE_MAX_LOOP;
}

wake_net_state_t wake_core_net_on_signal(wake_net_state_t cur, wake_net_sig_t sig,
                                         wake_net_status_t status, bool factory_new)
{
    switch (sig) {
    case WAKE_NET_SIG_FIRST_START:
    case WAKE_NET_SIG_REBOOT:
        if (status == WAKE_NET_STATUS_SUCCESS) {
            return factory_new ? WAKE_NET_FACTORY_NEW : WAKE_NET_JOINED;
        }
        if (status == WAKE_NET_STATUS_NO_NETWORK) {
            /* The configured network was not found: coordinator off/out of
             * range. Keep the NIB and retry next cycle. */
            return WAKE_NET_UNREACHABLE;
        }
        if (status == WAKE_NET_STATUS_TCLK_FAILURE) {
            /* Network audible but the Trust Center refused the rejoin: the
             * device was removed from the network while it was asleep. */
            return WAKE_NET_REJECTED;
        }
        return WAKE_NET_UNREACHABLE;

    case WAKE_NET_SIG_STEERING:
        if (status == WAKE_NET_STATUS_SUCCESS) {
            return WAKE_NET_JOINED;
        }
        /* A failed attempt: the join window retries; keep the state unless a
         * window already concluded. */
        return cur == WAKE_NET_JOIN_FAILED ? cur : WAKE_NET_STARTING;

    case WAKE_NET_SIG_LEAVE:
        return WAKE_NET_REJECTED;

    default:
        return cur;
    }
}

wake_net_state_t wake_core_net_on_timeout(wake_net_state_t cur)
{
    return wake_core_net_resolved(cur) ? cur : WAKE_NET_UNREACHABLE;
}

bool wake_core_net_resolved(wake_net_state_t state)
{
    return state == WAKE_NET_JOINED || state == WAKE_NET_UNREACHABLE ||
           state == WAKE_NET_FACTORY_NEW || state == WAKE_NET_REJECTED ||
           state == WAKE_NET_JOIN_FAILED;
}

void wake_core_net_plan(wake_net_state_t state, wake_net_plan_t *plan)
{
    plan->start_join_window = (state == WAKE_NET_FACTORY_NEW || state == WAKE_NET_REJECTED);
    plan->reset_network     = (state == WAKE_NET_REJECTED);
    plan->report            = (state == WAKE_NET_JOINED);
}

void wake_core_plan_sleep(wake_state_t *st, wake_net_state_t net, uint32_t *sleep_ms)
{
    if (net == WAKE_NET_JOINED || net == WAKE_NET_UNREACHABLE) {
        st->mode  = WAKE_MODE_NORMAL;
        *sleep_ms = (uint32_t)WAKE_PERIOD_S * 1000u;
        return;
    }
    /* Not on a network (window failed, factory new, rejected): wake only on
     * pulses, the watchdog and RESET. */
    st->mode  = WAKE_MODE_UNJOINED;
    *sleep_ms = 0;
}

/* --- factory reset (task 20) ------------------------------------------------ */

wake_factory_plan_t wake_core_factory_reset_plan(bool joined)
{
    wake_factory_plan_t plan = {.leave = joined, .grace_ms = 0};
    if (joined) {
        plan.grace_ms = WAKE_RESET_GRACE_MS;
    }
    return plan;
}

/* --- window LED policy (task 21) -------------------------------------------- */

wake_led_mode_t wake_core_window_led(bool service_active, bool commissioning_active)
{
    return (service_active || commissioning_active) ? WAKE_LED_HEARTBEAT : WAKE_LED_OFF;
}

/* --- service window (task 20) --------------------------------------------- */

void wake_core_service_open(wake_state_t *st, int64_t now_us, uint32_t window_s)
{
    const int64_t until = now_us + (int64_t)window_s * 1000000;
    /* A repeated press extends the window, never shortens it. */
    if (until > st->svc_until_us) {
        st->svc_until_us = until;
    }
}

bool wake_core_service_active(const wake_state_t *st, int64_t now_us)
{
    return now_us < st->svc_until_us;
}

/* --- standard status composition (task 26) --------------------------------- */

bool wake_core_pipe_empty(bool sensor_ok, int16_t mbar, bool current)
{
    if (!sensor_ok) {
        return current; /* never set or cleared from a missing/failed sensor */
    }
    const int32_t abs_mbar = mbar < 0 ? -(int32_t)mbar : mbar;
    if (abs_mbar <= WAKE_PIPE_EMPTY_SET_MBAR) {
        return true;
    }
    if (abs_mbar > WAKE_PIPE_EMPTY_CLEAR_MBAR) {
        return false;
    }
    return current; /* between the thresholds: hysteresis holds */
}

uint8_t wake_core_meter_status(bool noisy_reed, bool lp_restarted, bool pipe_empty)
{
    uint8_t bits = 0;
    if (noisy_reed || lp_restarted) {
        bits |= WAKE_METERING_CHECK_METER;
    }
    if (pipe_empty) {
        bits |= WAKE_METERING_PIPE_EMPTY;
    }
    return bits;
}

void wake_core_analog_input(uint8_t sensor_status, int16_t mbar, float *present_kpa,
                            uint8_t *reliability, uint8_t *status_flags, bool *out_of_service)
{
    const bool present = (sensor_status & WAKE_SENSOR_PRESENT) != 0;
    *out_of_service = !present;

    if (!present) {
        /* The sensor does not answer: the point is out of service. */
        *present_kpa  = __builtin_nanf("");
        *reliability  = WAKE_AI_RELIABILITY_NO_SENSOR;
        *status_flags = WAKE_AI_STATUS_FAULT | WAKE_AI_STATUS_OUT_OF_SERVICE;
        return;
    }
    if (sensor_status & WAKE_SENSOR_BUS_ERR) {
        /* The bus itself failed (wiring / stuck lines). */
        *present_kpa  = __builtin_nanf("");
        *reliability  = WAKE_AI_RELIABILITY_OPEN_LOOP;
        *status_flags = WAKE_AI_STATUS_FAULT;
        return;
    }
    if (sensor_status & WAKE_SENSOR_READ_ERR) {
        /* A transient conversion/transaction failure. */
        *present_kpa  = __builtin_nanf("");
        *reliability  = WAKE_AI_RELIABILITY_UNRELIABLE_OTHER;
        *status_flags = WAKE_AI_STATUS_FAULT;
        return;
    }
    *present_kpa  = mbar / 100.0f; /* 0.1 kPa steps -> kPa */
    *reliability  = WAKE_AI_RELIABILITY_NO_FAULT;
    *status_flags = 0;
}
