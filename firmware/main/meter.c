/*
 * Water meter: two reed-switch channels (GPIO0 / GPIO1), one litre per pulse.
 *
 * Division of labour:
 *   - The LP core (components/lpc_core) counts pulses: it wakes on the reed
 *     edges and increments its counters in LP RAM, independent of the HP core
 *     state. components/lpc_link is the HPC-side bridge: start, pulse deltas,
 *     timer requests and the safety net.
 *   - This module owns everything else: it drains the LP counters, keeps the
 *     authoritative NVS-backed counters, computes the volume/flow/leak state
 *     and updates/reports the Zigbee Metering cluster (0x0702).
 *
 * Threading: the meter task is the ONLY writer of the counters and of NVS
 * (the Zigbee write callback only mutates settings and asks for a persist).
 * NVS writes are deferred to 5 s after the last pulse (and at most every 60 s
 * during a continuous flow) - a flash erase/write masks CPU interrupts for
 * tens of milliseconds, and a pulse arriving inside that window would be
 * lost; writing only after the water stopped makes that window harmless.
 */
#include "meter.h"

#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "esp_rtc_time.h"
#include "pressure.h"
#include "storage.h"

#include "lpc_link.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "esp_zigbee.h"
#include "ezbee/core_types.h"
#include "ezbee/zcl/cluster/custom.h"
#include "ezbee/zcl/cluster/metering_desc.h"
#include "ezbee/zcl/zcl_general_cmd.h"
#include "ezbee/zcl/zcl_reporting.h"

static const char *TAG = "meter";

#define METER_COUNT        2
/* NVS write policy: never during the flow (a flash write masks interrupts for
 * 30-60 ms and a pulse inside that window would be lost), only 5 s after the
 * last pulse, or at least every 60 s during a continuous flow. */
#define METER_PERSIST_MS   (60 * 1000)
#define METER_IDLE_FLUSH_MS 5000
/* Flow/leak calculation period (sliding window advance). */
#define METER_TICK_MS      1000
#define FLOW_RING_MAX_S    VEDGA_FLOW_WINDOW_S_MAX

/*
 * The LP program is embedded by this component (ulp_embed_binary(ulp_lpc ...)
 * in main/CMakeLists.txt); its bounds are passed to lpc_link, which loads it.
 */
extern const uint8_t ulp_lpc_bin_start[] asm("_binary_ulp_lpc_bin_start");
extern const uint8_t ulp_lpc_bin_end[] asm("_binary_ulp_lpc_bin_end");

/* One reed-switch channel: counters, calibration and reporting state. */
typedef struct {
    uint8_t     ep;               /* Zigbee endpoint carrying this meter.   */
    gpio_num_t  gpio;             /* Reed input pad (informational now: the */
                                  /* pulses come from the LP core).         */
    uint32_t    pulse_count;      /* Confirmed pulses, persisted in NVS.    */
    uint64_t    base_ml;          /* Initial reading in ml (z2m-writeable). */
    uint16_t    pulses_per_liter;
    uint16_t    leak_after_min;   /* Flow duration that latches the leak flag. */
    uint16_t    flow_window_s;    /* Instantaneous-demand averaging window.    */
    bool        dirty;            /* Counters/settings changed since the last persist. */
    bool        leak_latched;     /* Latched leak alarm (cleared by LeakAck).  */

    /* Sliding window: one pulse counter per second (instantaneous demand). */
    uint16_t    flow_ring[FLOW_RING_MAX_S];
    uint16_t    flow_head;
    uint16_t    flow_accum;
    int64_t     flow_last_pulse_us;
    int64_t     flow_start_us;
    uint32_t    flow_lph;
    uint8_t     status;

    /* Explicit (device-initiated) reporting state: last reported values. */
    uint64_t    rep_total_ml;
    uint32_t    rep_pulses;
    uint32_t    rep_lph;
    int64_t     rep_total_us;
    int64_t     rep_lph_us;
} meter_state_t;

/* Channel 1 = EP1/GPIO0, channel 2 = EP2/GPIO1. Counters come from NVS in
 * meter_load(); the values here are the factory defaults. */
static meter_state_t s_meters[METER_COUNT] = {
    {
        .ep               = VEDGA_EP_METER1,
        .gpio             = VEDGA_GPIO_METER1,
        .pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT,
        .leak_after_min   = VEDGA_LEAK_AFTER_MINUTES_DEFAULT,
        .flow_window_s    = VEDGA_FLOW_WINDOW_S_DEFAULT,
    },
    {
        .ep               = VEDGA_EP_METER2,
        .gpio             = VEDGA_GPIO_METER2,
        .pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT,
        .leak_after_min   = VEDGA_LEAK_AFTER_MINUTES_DEFAULT,
        .flow_window_s    = VEDGA_FLOW_WINDOW_S_DEFAULT,
    },
};

static SemaphoreHandle_t s_lock;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */
/**
 * Compute the total registered volume in millilitres.
 *
 * total_ml = base_ml + pulse_count * 1000 / pulses_per_liter
 *
 * @param[in] m Channel state (read-only, must hold the current counters).
 * @return Total volume in ml; base_ml is the operator-entered initial
 *         reading, so the value tracks the physical meter dial.
 */
static inline uint64_t meter_calc_total_ml(const meter_state_t *m)
{
    uint64_t ml = m->base_ml;
    if (m->pulses_per_liter) {
        ml += (uint64_t)m->pulse_count * 1000ULL / m->pulses_per_liter;
    }
    return ml;
}

/**
 * Build the Metering Status attribute (bitmap8): bit0 = latched leak alarm.
 *
 * @param[in] m Channel state.
 * @return The status byte published in cluster 0x0702.
 */
static inline uint8_t meter_calc_status(const meter_state_t *m)
{
    return m->leak_latched ? 0x01 : 0x00;
}

/**
 * Clamp a user-provided flow window to the supported range (10..3600 s).
 *
 * @param[in] seconds Requested window.
 * @return Clamped window value.
 */
static inline uint16_t meter_clamp_window(uint16_t seconds)
{
    if (seconds < VEDGA_FLOW_WINDOW_S_MIN) {
        return VEDGA_FLOW_WINDOW_S_MIN;
    }
    if (seconds > VEDGA_FLOW_WINDOW_S_MAX) {
        return VEDGA_FLOW_WINDOW_S_MAX;
    }
    return seconds;
}

/**
 * Compute the instantaneous demand from the sliding per-second pulse window.
 *
 * @param[in] m Channel state; flow_ring[] holds one pulse counter per second.
 * @return Demand in litres per hour, rounded down, 0 when the meter is idle
 *         or pulses_per_liter is 0.
 */
static uint32_t meter_calc_flow_lph(const meter_state_t *m)
{
    uint32_t window = meter_clamp_window(m->flow_window_s);
    uint32_t sum    = 0;
    uint16_t idx    = m->flow_head;

    for (uint32_t i = 0; i < window; i++) {
        sum += m->flow_ring[idx];
        idx = (idx == 0) ? (FLOW_RING_MAX_S - 1) : (idx - 1);
    }

    if (!m->pulses_per_liter) {
        return 0;
    }

    uint64_t lph = (uint64_t)sum * 3600ULL / ((uint64_t)window * m->pulses_per_liter);
    return (lph > UINT32_MAX) ? UINT32_MAX : (uint32_t)lph;
}

/**
 * Age the sliding flow window by `seconds` seconds: shift the ring forward
 * and close the current second's accumulator into it.
 *
 * @param[in,out] m       Channel state.
 * @param[in]     seconds How many 1-second slots to advance (clamped by the
 *                        caller to FLOW_RING_MAX_S).
 */
static void meter_advance_flow(meter_state_t *m, uint32_t seconds)
{
    if (seconds == 0) {
        return;
    }

    if (seconds >= FLOW_RING_MAX_S) {
        memset(m->flow_ring, 0, sizeof(m->flow_ring));
        m->flow_head   = 0;
        m->flow_accum  = 0;
        return;
    }

    for (uint32_t i = 0; i < seconds; i++) {
        m->flow_head = (uint16_t)((m->flow_head + 1) % FLOW_RING_MAX_S);
        m->flow_ring[m->flow_head] = m->flow_accum;
        m->flow_accum = 0;
    }
}

/* ------------------------------------------------------------------------- */
/* Accessors                                                                 */
/* ------------------------------------------------------------------------- */
/* Read-only getters used by main.c while building the ZCL data model and by
 * the write callback to re-publish derived values. Each one bounds-checks the
 * channel index and returns the factory default for an invalid index. */
uint32_t meter_pulse_count(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].pulse_count : 0;
}

uint64_t meter_total_ml(uint8_t index)
{
    return index < METER_COUNT ? meter_calc_total_ml(&s_meters[index]) : 0;
}

uint16_t meter_pulses_per_liter(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].pulses_per_liter : VEDGA_PULSES_PER_LITER_DEFAULT;
}

uint16_t meter_leak_after_min(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].leak_after_min : VEDGA_LEAK_AFTER_MINUTES_DEFAULT;
}

uint16_t meter_flow_window_s(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].flow_window_s : VEDGA_FLOW_WINDOW_S_DEFAULT;
}

uint64_t meter_base_ml(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].base_ml : 0;
}

uint8_t meter_status_bits(uint8_t index)
{
    return index < METER_COUNT ? meter_calc_status(&s_meters[index]) : 0;
}

/* ------------------------------------------------------------------------- */
/* Persistence                                                               */
/* ------------------------------------------------------------------------- */
/**
 * Write dirty channels to NVS (namespace "vedga", keys m{1,2}_*).
 *
 * The caller must hold s_lock. This is the only writer of those keys.
 *
 * Two guards matter here:
 *  - storage_is_paused(): a factory reset has already erased the namespace;
 *    writing dirty counters back would resurrect the erased values.
 *  - The write happens only 5 s after the last pulse (or at most once a
 *    minute during a continuous flow, see the task loop): a flash write masks
 *    CPU interrupts for tens of milliseconds and a reed pulse inside that
 *    window would be lost.
 *
 * Failures keep the dirty flag set so the next pass retries.
 */
static void meter_persist_locked(void)
{
    /* Factory reset is erasing NVS: do not re-create keys after the erase. */
    if (storage_is_paused()) {
        return;
    }

    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }

    bool saved = false;
    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];
        if (!m->dirty) {
            continue;
        }

        char key[16];
        bool ok = true;
        snprintf(key, sizeof(key), "m%d_cnt", i + 1);
        ok = ok && nvs_set_u32(handle, key, m->pulse_count) == ESP_OK;
        snprintf(key, sizeof(key), "m%d_base", i + 1);
        ok = ok && nvs_set_u64(handle, key, m->base_ml) == ESP_OK;
        snprintf(key, sizeof(key), "m%d_ppl", i + 1);
        ok = ok && nvs_set_u16(handle, key, m->pulses_per_liter) == ESP_OK;
        snprintf(key, sizeof(key), "m%d_leak", i + 1);
        ok = ok && nvs_set_u16(handle, key, m->leak_after_min) == ESP_OK;
        snprintf(key, sizeof(key), "m%d_win", i + 1);
        ok = ok && nvs_set_u16(handle, key, m->flow_window_s) == ESP_OK;
        snprintf(key, sizeof(key), "m%d_lflag", i + 1);
        ok = ok && nvs_set_u8(handle, key, m->leak_latched ? 1 : 0) == ESP_OK;

        m->dirty = !ok;
        saved    = true;
    }

    if (saved) {
        nvs_commit(handle);
    }
    nvs_close(handle);
}

/**
 * Persist dirty channels (locking wrapper around meter_persist_locked()).
 * Callable from any task context; blocks until the meter mutex is free.
 */
static void meter_persist(void)
{
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        meter_persist_locked();
        xSemaphoreGive(s_lock);
    }
}

/**
 * Load counters and settings from NVS into the channel states.
 *
 * Missing keys silently keep the defaults; a nonsensical persisted value
 * (pulses_per_liter == 0 would divide by zero) is replaced by the default.
 *
 * Called once from meter_init(), before the Zigbee device is created, so the
 * attribute table is seeded with the restored values.
 */
static void meter_load(void)
{
    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];
        char           key[16];
        uint8_t        lflag = 0;

        snprintf(key, sizeof(key), "m%d_cnt", i + 1);
        nvs_get_u32(handle, key, &m->pulse_count);
        snprintf(key, sizeof(key), "m%d_base", i + 1);
        nvs_get_u64(handle, key, &m->base_ml);
        snprintf(key, sizeof(key), "m%d_ppl", i + 1);
        nvs_get_u16(handle, key, &m->pulses_per_liter);
        snprintf(key, sizeof(key), "m%d_leak", i + 1);
        nvs_get_u16(handle, key, &m->leak_after_min);
        snprintf(key, sizeof(key), "m%d_win", i + 1);
        nvs_get_u16(handle, key, &m->flow_window_s);
        snprintf(key, sizeof(key), "m%d_lflag", i + 1);
        nvs_get_u8(handle, key, &lflag);

        if (m->pulses_per_liter == 0) {
            m->pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT;
        }
        m->flow_window_s = meter_clamp_window(m->flow_window_s);
        m->leak_latched  = lflag != 0;
        m->status        = meter_calc_status(m);
    }

    nvs_close(handle);
}

/* ------------------------------------------------------------------------- */
/* Pulse handling                                                            */
/* ------------------------------------------------------------------------- */
/**
 * Push the current volume and pulse count into the ZCL attribute table.
 *
 * Updates both the standard Metering attribute (CurrentSummationDelivered)
 * and the custom-cluster PulseCount. ezb_zcl_set_attr_value() itself triggers
 * the stack's reporting engine, so a coordinator-configured report goes out
 * from here as well; the explicit Report Attributes in meter_tick() is the
 * backup path that works even without a coordinator configuration.
 *
 * @param[in] m         Channel state (only m->ep is used).
 * @param[in] total_ml  Total volume in ml (CurrentSummationDelivered).
 * @param[in] pulses    Raw pulse count (custom cluster 0xFC00/0x0000).
 */
static void meter_publish_values(const meter_state_t *m, uint64_t total_ml, uint32_t pulses)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID, EZB_ZCL_STD_MANUF_CODE,
                           &total_ml, false);
    ezb_zcl_set_attr_value(m->ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER, VEDGA_ATTR_PULSE_COUNT,
                           EZB_ZCL_STD_MANUF_CODE, &pulses, false);
    esp_zigbee_lock_release();
}

/* Device-initiated Report Attributes. The reporting table entry the coordinator
 * creates via Configure Reporting has no destination after a reboot and drops
 * frames silently, so the meter (like the pressure sensors) reports on its own. */
/**
 * Send an explicit ZCL Report Attributes command to the coordinator.
 *
 * Device-initiated reporting: it works right after a reboot, while the
 * reporting entry the coordinator creates via Configure Reporting has no
 * destination after a reboot and silently drops frames (root-caused when
 * water_N froze in z2m).
 *
 * @param[in] ep     Source endpoint (our meter endpoint).
 * @param[in] cluster Cluster the attribute belongs to (0x0702 or 0xFC00).
 * @param[in] attr   Attribute ID to report; the value is taken from the
 *                   attribute table (already updated by the caller).
 *
 * Silently does nothing when the device is not joined - the reported values
 * are not marked as sent, so the next tick retries.
 */
static void meter_send_report(uint8_t ep, uint16_t cluster, uint16_t attr)
{
    if (!ezb_bdb_dev_joined()) {
        return; /* retried by the next tick: the reported state is not updated */
    }
    ezb_zcl_cmd_ctrl_t ctrl = {
        .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
        .dst_ep     = 1,
        .src_ep     = ep,
        .cluster_id = cluster,
        .manuf_code = EZB_ZCL_STD_MANUF_CODE,
        .fc         = {.direction = 1, .dis_default_rsp = 1},
    };
    ezb_zcl_report_attr_cmd_t req = {.cmd_ctrl = ctrl, .payload.attr_id = attr};
    ezb_zcl_report_attr_cmd_req(&req);
}

/**
 * Account one confirmed pulse for a channel.
 *
 * Called only from the meter task (the single writer of the counters), once
 * per litre. Updates the counters, the per-second flow accumulator, refreshes
 * the ZCL attributes and marks the channel dirty for the deferred NVS save.
 *
 * @param[in] index Channel index, 0 or 1; out-of-range values are ignored.
 */
static void meter_on_pulse(uint32_t index, bool publish)
{
    if (index >= METER_COUNT) {
        return;
    }

    meter_state_t *m = &s_meters[index];
    uint64_t       total_ml;
    uint32_t       pulses;

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    m->pulse_count++;
    m->dirty = true;
    if (m->flow_accum < UINT16_MAX) {
        m->flow_accum++;
    }
    m->flow_last_pulse_us = esp_rtc_get_time_us();
    total_ml              = meter_calc_total_ml(m);
    pulses                = m->pulse_count;

    xSemaphoreGive(s_lock);

    ESP_LOGD(TAG, "meter %u: pulses=%lu total=%llu ml", index + 1, (unsigned long)pulses,
             (unsigned long long)total_ml);

    if (publish) {
        meter_publish_values(m, total_ml, pulses);
    }
}

/* ------------------------------------------------------------------------- */
/* Flow / leak tick                                                          */
/* ------------------------------------------------------------------------- */
/**
 * Periodic pass (every METER_TICK_MS): advance the flow windows, refresh the
 * instantaneous demand, evaluate the leak condition and send the device
 * initiated reports for volume/demand/status.
 *
 * The leak rule: demand non-zero continuously for leak_after_min minutes
 * latches bit0 of the Metering Status until LeakAck (or the threshold is set
 * to 0). A latched leak is persisted immediately - it must survive a power
 * loss.
 *
 * Reporting cadence (device-initiated, works without the coordinator's
 * Configure Reporting):
 *   - volume: on change, at most once per 2 s while water flows, plus the
 *     final value once the flow stops;
 *   - demand: on a change of >= VEDGA_DEMAND_REPORT_DELTA_LPH, at most every
 *     5 s; the drop to zero is always reported;
 *   - status: immediately on change.
 *
 * @param[in] seconds Seconds elapsed since the previous tick (clamped to the
 *                    flow window by the caller to survive a stalled task).
 */
static void meter_tick(uint32_t seconds)
{
    int64_t  now = esp_rtc_get_time_us();
    uint32_t demand[METER_COUNT];
    uint8_t  status[METER_COUNT];
    bool     demand_changed[METER_COUNT];
    bool     status_changed[METER_COUNT];
    uint64_t total[METER_COUNT];
    uint32_t pulses[METER_COUNT];

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];

        meter_advance_flow(m, seconds);

        uint32_t lph = meter_calc_flow_lph(m);
        demand_changed[i] = lph != m->flow_lph;
        m->flow_lph       = lph;

        if (lph > 0) {
            if (m->flow_start_us == 0) {
                m->flow_start_us = now;
            }
            if (m->leak_after_min > 0 && !m->leak_latched &&
                now - m->flow_start_us >= (int64_t)m->leak_after_min * 60 * 1000000LL) {
                m->leak_latched = true;
                m->dirty        = true;
            }
        } else {
            m->flow_start_us = 0;
        }

        uint8_t st = meter_calc_status(m);
        status_changed[i] = st != m->status;
        m->status         = st;
        demand[i]         = lph;
        status[i]         = st;
        total[i]          = meter_calc_total_ml(m);
        pulses[i]         = m->pulse_count;
    }

    xSemaphoreGive(s_lock);

    bool joined         = ezb_bdb_dev_joined();
    bool persist_status = false;
    esp_zigbee_lock_acquire(portMAX_DELAY);
    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];

        /* Counter: report when the volume moved, at most once per 2 s while
         * water flows, and immediately once the flow stops (final value). */
        if (joined && total[i] != m->rep_total_ml &&
            (demand[i] == 0 || now - m->rep_total_us >= 2LL * 1000 * 1000)) {
            m->rep_total_ml = total[i];
            m->rep_pulses   = pulses[i];
            m->rep_total_us = now;
            meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING,
                              EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID);
            meter_send_report(m->ep, VEDGA_CLUSTER_ID_CUSTOM, VEDGA_ATTR_PULSE_COUNT);
        }

        if (demand_changed[i]) {
            int32_t value = (int32_t)demand[i];
            ezb_zcl_set_attr_value(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                   EZB_ZCL_ATTR_METERING_INSTANTANEOUS_DEMAND_ID, EZB_ZCL_STD_MANUF_CODE,
                                   &value, false);

            /* Flow: report the movement, but at most every 5 s while it
             * changes; the drop to zero is always reported. */
            int32_t delta    = (int32_t)demand[i] - (int32_t)m->rep_lph;
            bool    stopping = demand[i] == 0 && m->rep_lph != 0;
            if (joined && (stopping || (abs(delta) >= VEDGA_DEMAND_REPORT_DELTA_LPH &&
                                        now - m->rep_lph_us >= 5LL * 1000 * 1000))) {
                m->rep_lph    = demand[i];
                m->rep_lph_us = now;
                meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING,
                                  EZB_ZCL_ATTR_METERING_INSTANTANEOUS_DEMAND_ID);
            }
        }
        if (status_changed[i]) {
            uint8_t value = status[i];
            ezb_zcl_set_attr_value(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                   EZB_ZCL_ATTR_METERING_STATUS_ID, EZB_ZCL_STD_MANUF_CODE, &value, false);
            meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_ATTR_METERING_STATUS_ID);
            persist_status = true;
        }
    }
    esp_zigbee_lock_release();

    /* A leak latch is rare and must survive a power loss immediately. */
    if (persist_status) {
        meter_persist();
    }
}

/* ------------------------------------------------------------------------- */
/* Task                                                                      */
/* ------------------------------------------------------------------------- */
/**
 * Meter task: drains the LP-core pulse counters, runs the periodic tick and
 * persists dirty channels.
 *
 * This task is the single writer of the counters and of the meter NVS keys:
 * pulses arrive here (from the LP core over shared memory), settings arrive
 * here (queued indirectly by the Zigbee write callback), and both leave
 * through meter_persist().
 *
 * @param arg Unused (FreeRTOS task entry).
 */
/**
 * Publish the LP core restart counter after the safety net restarted it.
 *
 * The value lives in RTC memory (lpc_link) and is read-only from ZCL. Called
 * from the meter task, which may take the Zigbee lock (it is not a callback).
 */
void meter_publish_lp_restarts(void)
{
    uint16_t restarts = lpc_link_restart_count();

    esp_zigbee_lock_acquire(portMAX_DELAY);
    for (uint8_t ep = VEDGA_EP_METER1; ep <= VEDGA_EP_METER2; ep++) {
        ezb_zcl_set_attr_value(ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                               VEDGA_ATTR_LP_RESTARTS, EZB_ZCL_STD_MANUF_CODE, &restarts, false);
    }
    esp_zigbee_lock_release();
}

/* ------------------------------------------------------------------------- */
/* Deep-sleep cycle API (task 19)                                            */
/* ------------------------------------------------------------------------- */

/** Account the drained LP deltas (one litre per pulse) and publish the new
 *  summation/pulse attributes. Called by the wake-cycle orchestrator. */
void meter_apply_delta(const uint32_t delta[METER_COUNT])
{
    for (int i = 0; i < METER_COUNT; i++) {
        for (uint32_t k = 0; k < delta[i]; k++) {
            meter_on_pulse((uint32_t)i, true);
        }
    }
}

/** Account the deltas WITHOUT touching the Zigbee attribute table (no stack
 *  this boot, e.g. the liveness-only cycle of the unjoined mode). The
 *  counters and NVS are updated; the next full cycle publishes/reports. */
void meter_apply_delta_quiet(const uint32_t delta[METER_COUNT])
{
    for (int i = 0; i < METER_COUNT; i++) {
        for (uint32_t k = 0; k < delta[i]; k++) {
            meter_on_pulse((uint32_t)i, false);
        }
    }
}

/** Persist the dirty channels right now (the cycle has no timer task). */
void meter_persist_now(void)
{
    meter_persist();
}

/** Last computed instantaneous demand of one channel, l/h. */
uint32_t meter_flow_lph(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].flow_lph : 0;
}

/**
 * Store a demand value computed by the cycle (wake_core's flow ring), update
 * the leak latch and publish the demand/status attributes.
 *
 * The leak rule is the same as in the light-sleep tick: demand non-zero
 * continuously for leak_after_min minutes latches bit0 of the Metering Status
 * until LeakAck. The timestamps come from the RTC clock, so the latch works
 * across deep sleep.
 */
void meter_set_demand(uint8_t index, uint32_t lph)
{
    if (index >= METER_COUNT) {
        return;
    }
    meter_state_t *m = &s_meters[index];
    const int64_t  now = esp_rtc_get_time_us();
    bool           latched = false;

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        m->flow_lph = lph;
        if (lph > 0) {
            if (m->flow_start_us == 0) {
                m->flow_start_us = now;
            }
            if (m->leak_after_min > 0 && !m->leak_latched &&
                now - m->flow_start_us >= (int64_t)m->leak_after_min * 60 * 1000000LL) {
                m->leak_latched = true;
                m->dirty        = true;
                latched         = true;
            }
        } else {
            m->flow_start_us = 0;
        }
        m->status = meter_calc_status(m);
        xSemaphoreGive(s_lock);
    }

    int32_t value  = (int32_t)lph;
    uint8_t status = m->status;
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_METERING_INSTANTANEOUS_DEMAND_ID, EZB_ZCL_STD_MANUF_CODE,
                           &value, false);
    ezb_zcl_set_attr_value(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_METERING_STATUS_ID, EZB_ZCL_STD_MANUF_CODE, &status, false);
    esp_zigbee_lock_release();

    if (latched) {
        meter_persist(); /* the latch must survive a power loss */
    }
}

/** Send the explicit reports of one meter endpoint (summation, demand,
 *  status, pulses, LP restarts). Silently skips when not joined. */
void meter_report_ep(uint8_t index)
{
    if (index >= METER_COUNT) {
        return;
    }
    meter_state_t *m = &s_meters[index];

    esp_zigbee_lock_acquire(portMAX_DELAY);
    meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING,
                      EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID);
    meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING,
                      EZB_ZCL_ATTR_METERING_INSTANTANEOUS_DEMAND_ID);
    meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_ATTR_METERING_STATUS_ID);
    meter_send_report(m->ep, VEDGA_CLUSTER_ID_CUSTOM, VEDGA_ATTR_PULSE_COUNT);
    meter_send_report(m->ep, VEDGA_CLUSTER_ID_CUSTOM, VEDGA_ATTR_LP_RESTARTS);
    esp_zigbee_lock_release();
}

static void meter_task(void *arg)
{
    (void)arg;

    int64_t last_tick    = esp_rtc_get_time_us();
    int64_t last_persist = last_tick;

    for (;;) {
        /* The LP core owns the edge detection and counting; drain the new
         * pulses here and turn each one into a litre + ZCL update. Deltas
         * are read every 100 ms; the LP counters keep growing meanwhile, so
         * no pulse is lost, only the z2m latency is up to one poll. */
        static int lp_diag_ticks;
        if (++lp_diag_ticks % 600 == 0) {
            lpc_link_diag(); /* LP state diagnostic: once a minute */
        }
        uint32_t delta[METER_COUNT];
        if (lpc_link_poll(delta) & LPC_LINK_EV_RESTARTED) {
            meter_publish_lp_restarts();
        }
        for (int i = 0; i < METER_COUNT; i++) {
            for (uint32_t k = 0; k < delta[i]; k++) {
                meter_on_pulse((uint32_t)i, true);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));

        int64_t now = esp_rtc_get_time_us();
        if (now - last_tick >= (int64_t)METER_TICK_MS * 1000) {
            uint32_t seconds = (uint32_t)((now - last_tick) / ((int64_t)METER_TICK_MS * 1000));
            if (seconds > 60) {
                /* A long stall (a slow NVS write, debugger halt) means the
                 * flow window data is stale: flatten it instead of feeding
                 * seconds of silence into the ring as one instant. */
                seconds = FLOW_RING_MAX_S;
            }
            meter_tick(seconds);
            last_tick += (int64_t)seconds * METER_TICK_MS * 1000;
            if (now - last_tick >= (int64_t)METER_TICK_MS * 1000) {
                last_tick = now;
            }
        }

        bool due = false;
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            for (int i = 0; i < METER_COUNT; i++) {
                meter_state_t *m = &s_meters[i];
                if (!m->dirty) {
                    continue;
                }
                if (now - m->flow_last_pulse_us >= (int64_t)METER_IDLE_FLUSH_MS * 1000 ||
                    now - last_persist >= (int64_t)METER_PERSIST_MS * 1000) {
                    due = true;
                    break;
                }
            }
            xSemaphoreGive(s_lock);
        }
        if (due) {
            meter_persist();
            last_persist = now;
        }
    }
}

/**
 * Load persisted counters/settings and prepare the module state.
 *
 * Must be called before the Zigbee device is created: the attribute table is
 * seeded with these values, so the first coordinator read returns the real
 * counters instead of zeros.
 *
 * The LP core itself is started here by lpc_link_init(), after the pads have
 * been prepared for RTC-IO use.
 *
 * @return ESP_OK, or ESP_ERR_NO_MEM when the meter mutex cannot be created.
 */
esp_err_t meter_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "Failed to create mutex");

    meter_load();

    /*
     * Start the LP-core pulse counter: configure the reed pads for RTC use,
     * load the embedded LP binary and start the LP core with its wake sources.
     * This call was accidentally dropped by the "LP is the only backend"
     * refactor (commit 390e54c): the counter kept working for a while only
     * because the LP core was still running the binary loaded by an older
     * firmware - it survives HP resets, until the first event that resets the
     * LP domain. Never remove it.
     */
    ESP_RETURN_ON_ERROR(lpc_link_init(VEDGA_GPIO_METER1, VEDGA_GPIO_METER2,
                                      ulp_lpc_bin_start, ulp_lpc_bin_end),
                        TAG, "LP pulse counter init");

    return ESP_OK;
}

/**
 * Create the meter task, which loops forever draining LP pulse deltas, running
 * the periodic tick and persisting dirty channels.
 *
 * @return ESP_OK, or ESP_ERR_NO_MEM when the task cannot be created.
 */
esp_err_t meter_start(void)
{
    if (xTaskCreate(meter_task, "meter", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Attribute writes                                                          */
/* ------------------------------------------------------------------------- */
/**
 * Handler for ZCL writes into the custom cluster (0xFC00) that belong to a
 * meter: pulses-per-litre, leak threshold/ack, flow window, base
 * volume. Pressure/temperature calibration is forwarded to pressure.c.
 *
 * Context: the Zigbee stack calls this from its own task while it already
 * holds the Zigbee lock, and ezb_zcl_set_attr_value() re-enters this callback
 * when the attribute is published. Therefore:
 *   - never call ezb_zcl_set_attr_value()/reports from here (recursion +
 *     recursive Zigbee-lock acquisition caused stack faults);
 *   - never write NVS from here (flash stalls the Zigbee task);
 *   - only mutate the state under s_lock and ask meter_persist() to store it.
 *
 * @param[in]     ep_id      Endpoint the write was addressed to.
 * @param[in]     attr_id    Custom-cluster attribute ID (VEDGA_ATTR_*).
 * @param[in]     new_value  Pointer to the received value (raw ZCL bytes,
 *                           little-endian; uint48 is stored in 6 bytes).
 * @param[in]     manuf_code Manufacturer code from the frame (unused: the
 *                           custom attributes are registered without one).
 */
void meter_write_attr_cb(uint8_t ep_id, uint16_t attr_id, void *new_value, uint16_t manuf_code)
{
    (void)manuf_code;

    if (!new_value) {
        return;
    }

    /* Pressure/temperature calibration belongs to pressure.c, not to a meter. */
    if (pressure_write_attr(ep_id, attr_id, new_value)) {
        return;
    }

    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];
        if (m->ep != ep_id) {
            continue;
        }

        bool     publish_total  = false;
        bool     publish_status = false;
        uint64_t total_ml       = 0;
        uint8_t  status         = 0;

        if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
            return;
        }

        switch (attr_id) {
        case VEDGA_ATTR_PULSES_PER_LITER: {
            uint16_t value = *(uint16_t *)new_value;
            m->pulses_per_liter = value ? value : 1;
            publish_total       = true;
        } break;

        case VEDGA_ATTR_LEAK_AFTER_MINUTES: {
            m->leak_after_min = *(uint16_t *)new_value;
            if (m->leak_after_min == 0) {
                m->leak_latched  = false;
                m->flow_start_us = 0;
            }
            publish_status = true;
        } break;

        case VEDGA_ATTR_LEAK_ACK:
            /* Writing any value acknowledges (clears) the latched leak flag. */
            m->leak_latched = false;
            m->flow_start_us = (m->flow_lph > 0) ? esp_rtc_get_time_us() : 0;
            publish_status   = true;
            break;

        case VEDGA_ATTR_FLOW_WINDOW_S:
            m->flow_window_s = meter_clamp_window(*(uint16_t *)new_value);
            if (m->flow_lph > 0) {
                m->flow_start_us = esp_rtc_get_time_us();
            }
            break;

        case VEDGA_ATTR_BASE_VOLUME_ML: {
            uint64_t value = 0;
            memcpy(&value, new_value, 6); /* ZCL uint48, little-endian */
            m->base_ml     = value;
            publish_total  = true;
        } break;

        default:
            xSemaphoreGive(s_lock);
            return;
        }

        m->dirty = true;
        if (publish_total) {
            total_ml = meter_calc_total_ml(m);
        }
        if (publish_status) {
            status      = meter_calc_status(m);
            m->status   = status;
        }

        xSemaphoreGive(s_lock);

        /* Writes arrive in the Zigbee callback context: do not take the lock here. */
        if (publish_total) {
            ezb_zcl_set_attr_value(ep_id, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                   EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
                                   EZB_ZCL_STD_MANUF_CODE, &total_ml, false);
        }
        if (publish_status) {
            ezb_zcl_set_attr_value(ep_id, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                   EZB_ZCL_ATTR_METERING_STATUS_ID, EZB_ZCL_STD_MANUF_CODE, &status, false);
        }

        /* Calibration/settings writes are rare: store them right away. */
        meter_persist();
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Reporting                                                                 */
/* ------------------------------------------------------------------------- */
/**
 * Refresh the reporting entries of the reportable meter attributes after a
 * (re)join: tighten the intervals/deltas to our policy.
 *
 * The attributes are reportable because main.c marks them on the cluster
 * descriptor (cluster_mark_reportable()); without that the SDK registers
 * CurrentSummationDelivered read-only and Configure Reporting cannot create
 * an entry at all. This function only finds existing entries (created by the
 * stack at registration or by the coordinator) and never creates new ones.
 *
 * Called from the Zigbee BDB signal handler, i.e. already in the Zigbee
 * context - no extra locking is taken here.
 */
void meter_setup_reporting(void)
{
    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];

        ezb_zcl_reporting_info_t info =
            ezb_zcl_reporting_info_find(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                        EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
                                        EZB_ZCL_STD_MANUF_CODE);
        if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
            ezb_zcl_attr_variable_t delta = {.u48 = VEDGA_SUMMATION_REPORT_DELTA_ML};
            ezb_err_t u = ezb_zcl_reporting_info_update(info, VEDGA_REPORT_MIN_S, VEDGA_REPORT_MAX_S, &delta);
            ezb_err_t r = ezb_zcl_reporting_start_attr_report(info);
            ESP_LOGI(TAG, "rep ep%u sum: found update=%d start=%d", m->ep, (int)u, (int)r);
        } else {
            ESP_LOGW(TAG, "rep ep%u sum: NOT FOUND", m->ep);
        }

        info = ezb_zcl_reporting_info_find(m->ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                                           VEDGA_ATTR_PULSE_COUNT, EZB_ZCL_STD_MANUF_CODE);
        if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
            ezb_zcl_attr_variable_t delta = {.u32 = 1};
            ezb_zcl_reporting_info_update(info, VEDGA_REPORT_MIN_S, VEDGA_REPORT_MAX_S, &delta);
            ezb_zcl_reporting_start_attr_report(info);
        }

        info = ezb_zcl_reporting_info_find(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                           EZB_ZCL_ATTR_METERING_INSTANTANEOUS_DEMAND_ID,
                                           EZB_ZCL_STD_MANUF_CODE);
        if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
            ezb_zcl_attr_variable_t delta = {.s24 = VEDGA_DEMAND_REPORT_DELTA_LPH};
            ezb_zcl_reporting_info_update(info, 60, VEDGA_REPORT_MAX_S, &delta);
            ezb_zcl_reporting_start_attr_report(info);
        }

        info = ezb_zcl_reporting_info_find(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                           EZB_ZCL_ATTR_METERING_STATUS_ID, EZB_ZCL_STD_MANUF_CODE);
        if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
            ezb_zcl_attr_variable_t delta = {.u8 = 1};
            ezb_zcl_reporting_info_update(info, 60, VEDGA_REPORT_MAX_S, &delta);
            ezb_zcl_reporting_start_attr_report(info);
        }
    }
}

/**
 * Send an immediate, device-initiated report of the volume (both endpoints)
 * plus the battery voltage/percentage to the coordinator.
 *
 * Triggered by a short BOOT press (and at startup): z2m shows fresh values
 * without waiting for a poll or a reporting interval.
 *
 * Must be called with the Zigbee lock held and only from a task context
 * (it is invoked from the control task, never from a Zigbee callback).
 */
void meter_force_report(void)
{
    /* Send an immediate Report Attributes for CurrentSummationDelivered to the
     * coordinator (short address 0x0000, endpoint 1 = z2m). */
    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];

        ezb_zcl_cmd_ctrl_t ctrl = {
            .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
            .dst_ep     = 1,
            .src_ep     = m->ep,
            .cluster_id = EZB_ZCL_CLUSTER_ID_METERING,
            .manuf_code = EZB_ZCL_STD_MANUF_CODE,
            .fc         = {.direction = 1, .dis_default_rsp = 1},
        };
        ezb_zcl_report_attr_cmd_t req = {
            .cmd_ctrl        = ctrl,
            .payload.attr_id = EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
        };
        ezb_err_t err = ezb_zcl_report_attr_cmd_req(&req);
        ESP_LOGI(TAG, "force report ep%u sum: %d", m->ep, (int)err);
    }

    /* Fresh battery snapshot (voltage 0.1 V, percentage, exact mV from the
     * custom cluster) — EP1 hosts the Power Config cluster. */
    ezb_zcl_cmd_ctrl_t bat_ctrl = {
        .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
        .dst_ep     = 1,
        .src_ep     = VEDGA_EP_METER1,
        .cluster_id = EZB_ZCL_CLUSTER_ID_POWER_CONFIG,
        .manuf_code = EZB_ZCL_STD_MANUF_CODE,
        .fc         = {.direction = 1, .dis_default_rsp = 1},
    };
    ezb_zcl_report_attr_cmd_t volt_req = {
        .cmd_ctrl        = bat_ctrl,
        .payload.attr_id = EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID,
    };
    ezb_zcl_report_attr_cmd_req(&volt_req);
    ezb_zcl_report_attr_cmd_t pct_req = {
        .cmd_ctrl        = bat_ctrl,
        .payload.attr_id = EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID,
    };
    ezb_zcl_report_attr_cmd_req(&pct_req);

    ezb_zcl_cmd_ctrl_t mv_ctrl         = bat_ctrl;
    mv_ctrl.cluster_id                 = VEDGA_CLUSTER_ID_CUSTOM;
    ezb_zcl_report_attr_cmd_t mv_req   = {
        .cmd_ctrl        = mv_ctrl,
        .payload.attr_id = VEDGA_ATTR_BATTERY_MV,
    };
    ezb_zcl_report_attr_cmd_req(&mv_req);
}

/**
 * Factory reset for the meter: erase the whole "vedga" NVS namespace and
 * reset the in-RAM state to the factory defaults.
 *
 * Called from the control task (BOOT held >10 s) with storage_paused set:
 * the pause flag makes meter_persist() drop dirty data, otherwise a pulse or
 * a settings write landing between the erase and the reboot would re-create
 * the keys with stale values.
 *
 * Must be called with the Zigbee lock held.
 */
void meter_erase_nvs(void)
{
    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_all(handle);
        nvs_commit(handle);
        nvs_close(handle);
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        for (int i = 0; i < METER_COUNT; i++) {
            meter_state_t *m = &s_meters[i];
            m->pulse_count      = 0;
            m->base_ml          = 0;
            m->pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT;
            m->leak_after_min   = VEDGA_LEAK_AFTER_MINUTES_DEFAULT;
            m->flow_window_s    = VEDGA_FLOW_WINDOW_S_DEFAULT;
            m->leak_latched     = false;
            m->flow_start_us    = 0;
            m->flow_lph         = 0;
            m->flow_head        = 0;
            m->flow_accum       = 0;
            m->flow_last_pulse_us = 0;
            m->status           = 0;
            memset(m->flow_ring, 0, sizeof(m->flow_ring));
            m->dirty = true;
        }
        xSemaphoreGive(s_lock);
    }
}
