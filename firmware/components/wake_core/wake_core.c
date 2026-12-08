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
    st->magic         = WAKE_CORE_MAGIC;
    st->mode          = WAKE_MODE_NORMAL;
    st->flow_bin_s    = WAKE_PERIOD_S;
    /* lp_progress_us = 0: the first liveness check on this boot sees progress
     * (or a fresh window) and starts the timer from the boot time. */
}

bool wake_core_state_ok(const wake_state_t *st)
{
    return st && st->magic == WAKE_CORE_MAGIC;
}

void wake_core_invalidate(wake_state_t *st)
{
    st->valid               = 0;
    st->last_full_report_us = 0;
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

void wake_core_flow_configure(wake_state_t *st, uint32_t bin_s)
{
    if (bin_s == 0) {
        bin_s = 1;
    }
    if (st->flow_bin_s == bin_s) {
        return;
    }
    memset(st->flow, 0, sizeof(st->flow));
    st->flow_head     = 0;
    st->flow_bin_s    = bin_s;
    st->last_cycle_us = 0;
}

void wake_core_flow_add(wake_state_t *st, uint32_t p0, uint32_t p1, int64_t now_us)
{
    const int64_t bin_us = (int64_t)st->flow_bin_s * 1000000;

    if (st->last_cycle_us == 0) {
        /* First cycle after a reset: no history to age. */
        st->last_cycle_us = now_us;
    } else {
        const int64_t elapsed = now_us - st->last_cycle_us;
        if (elapsed >= bin_us) {
            int64_t advance = elapsed / bin_us;
            if (advance >= WAKE_FLOW_BINS) {
                memset(st->flow, 0, sizeof(st->flow));
                st->flow_head = 0;
            } else {
                for (int64_t i = 0; i < advance; i++) {
                    st->flow_head = (uint16_t)((st->flow_head + 1) % WAKE_FLOW_BINS);
                    st->flow[0][st->flow_head] = 0;
                    st->flow[1][st->flow_head] = 0;
                }
            }
            /* Keep the sub-bin phase so consecutive bins stay aligned. */
            st->last_cycle_us += advance * bin_us;
        }
    }

    const uint32_t add[2] = {p0, p1};
    for (int ch = 0; ch < 2; ch++) {
        uint32_t v = (uint32_t)st->flow[ch][st->flow_head] + add[ch];
        st->flow[ch][st->flow_head] = v > UINT16_MAX ? UINT16_MAX : (uint16_t)v;
    }
}

uint32_t wake_core_flow_lph(const wake_state_t *st, uint8_t ch, uint32_t window_s)
{
    if (ch > 1 || st->flow_bin_s == 0) {
        return 0;
    }

    uint32_t bins = window_s / st->flow_bin_s;
    if (bins == 0) {
        bins = 1;
    }
    if (bins > WAKE_FLOW_BINS) {
        bins = WAKE_FLOW_BINS;
    }

    uint32_t sum = 0;
    uint32_t idx = st->flow_head;
    for (uint32_t i = 0; i < bins; i++) {
        sum += st->flow[ch][idx];
        idx = (idx == 0) ? WAKE_FLOW_BINS - 1 : idx - 1;
    }

    /* sum pulses over bins*bin_s seconds -> pulses per hour. */
    return (uint32_t)((uint64_t)sum * 3600u / ((uint64_t)bins * st->flow_bin_s));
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
    /* Demand: report on a meaningful move or a drop to zero. */
    const uint32_t d = delta_u32((int32_t)cur->lph[ch], (int32_t)st->sent_lph[ch]);
    if (d >= WAKE_DEMAND_DELTA_LPH || (cur->lph[ch] == 0 && st->sent_lph[ch] != 0)) {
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
        return WAKE_GROUPS_ALL;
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
    if (!(st->valid & WAKE_GROUP_BIT(WAKE_GROUP_BOARD)) || cur->board != st->sent_board ||
        cur->device_status != st->sent_device_status) {
        mask |= WAKE_GROUP_BIT(WAKE_GROUP_BOARD);
    }

    return mask;
}

void wake_core_report_commit(wake_state_t *st, int64_t now_us, uint32_t mask, bool full,
                             const wake_cur_t *cur)
{
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_METER0)) {
        st->sent_total_ml[0] = cur->total_ml[0];
        st->sent_pulses[0]   = cur->pulses[0];
        st->sent_lph[0]      = cur->lph[0];
        st->sent_status[0]   = cur->status[0];
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_METER1)) {
        st->sent_total_ml[1] = cur->total_ml[1];
        st->sent_pulses[1]   = cur->pulses[1];
        st->sent_lph[1]      = cur->lph[1];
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
        st->sent_board        = cur->board;
        st->sent_device_status = cur->device_status;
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
