/*
 * Water meter: two reed-switch channels (GPIO0 / GPIO1); the pulse weight is
 * configured in millilitres per pulse (default 10 litres per pulse).
 *
 * Division of labour:
 *   - The LP core (components/lpc_core) counts pulses: it wakes on the reed
 *     edges and increments its counters in LP RAM, independent of the HP core
 *     state. components/lpc_link is the HPC-side bridge: start, pulse deltas,
 *     timer requests and the safety net.
 *   - This module owns everything else: it drains the LP counters, keeps the
 *     authoritative NVS-backed counters and updates/reports the Zigbee
 *     Metering cluster (0x0702).
 *
 * Threading: the wake cycle is the only path that changes the counters and
 * persists them (meter_apply_delta* + meter_persist_now); the Zigbee write
 * callback only mutates settings and asks for a persist. Pulse accounting
 * never loses data to a flash write: the LP core counts independently in
 * LP RAM, and the cycle drains the delta after the persist completes.
 */
#include "meter.h"

#include <stdio.h>
#include <string.h>

#include "app_config.h"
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
#include "wake_core.h"

#include "esp_zigbee.h"
#include "ezbee/core_types.h"
#include "ezbee/zcl/cluster/custom.h"
#include "ezbee/zcl/cluster/metering.h"
#include "ezbee/zcl/cluster/metering_desc.h"
#include "ezbee/zcl/zcl_general_cmd.h"
#include "ezbee/zcl/zcl_reporting.h"

static const char *TAG = "meter";

#define METER_COUNT        2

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
    uint32_t    ml_per_pulse;     /* Millilitres per pulse (10 l/pulse = 10000). */
    bool        dirty;            /* Counters/settings changed since the last persist. */
} meter_state_t;

/* Channel 1 = EP1/GPIO0, channel 2 = EP2/GPIO1. Counters come from NVS in
 * meter_load(); the values here are the factory defaults. */
static meter_state_t s_meters[METER_COUNT] = {
    {
        .ep               = VEDGA_EP_METER1,
        .gpio             = VEDGA_GPIO_METER1,
        .ml_per_pulse     = VEDGA_ML_PER_PULSE_DEFAULT,
    },
    {
        .ep               = VEDGA_EP_METER2,
        .gpio             = VEDGA_GPIO_METER2,
        .ml_per_pulse     = VEDGA_ML_PER_PULSE_DEFAULT,
    },
};

static SemaphoreHandle_t s_lock;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */
/**
 * Compute the total registered volume in millilitres.
 *
 * total_ml = base_ml + pulse_count * ml_per_pulse
 *
 * @param[in] m Channel state (read-only, must hold the current counters).
 * @return Total volume in ml; base_ml is the operator-entered initial
 *         reading, so the value tracks the physical meter dial.
 */
static inline uint64_t meter_calc_total_ml(const meter_state_t *m)
{
    uint64_t ml = m->base_ml;
    ml += (uint64_t)m->pulse_count * m->ml_per_pulse;
    return ml;
}

/**
 * Build the Metering Status attribute (bitmap8) live (task 26):
 *  - bit0 CheckMeter: the noisy reed of this channel OR the LP-core restart
 *    (both meters may have missed pulses - the cause is told apart by the
 *    custom DeviceStatus attribute, which stays sensor-independent because
 *    the reed-noise signal cannot be trusted after a restart);
 *  - bit3 PipeEmpty: inferred from the channel pressure with hysteresis, the
 *    decision state lives in RTC memory and is fed by the report snapshot.
 *
 * @param[in] index Channel index.
 * @return The status byte published in cluster 0x0702.
 */
RTC_DATA_ATTR static bool s_pipe_empty[METER_COUNT];

void meter_update_pipe_empty(uint8_t index, bool sensor_ok, int16_t mbar)
{
    if (index < METER_COUNT) {
        s_pipe_empty[index] = wake_core_pipe_empty(sensor_ok, mbar, s_pipe_empty[index]);
    }
}

void meter_reset_pipe_empty(void)
{
    /* Cold start (power-on, RESET, an OTA reboot): the RTC state may hold
     * garbage from a previous firmware with a different RTC layout (task 26
     * fix) - a stale "true" would publish a spurious PipeEmpty until the
     * first pressure reading. */
    for (int i = 0; i < METER_COUNT; i++) {
        s_pipe_empty[i] = false;
    }
}

static inline uint8_t meter_calc_status(uint8_t index)
{
    return wake_core_meter_status(lpc_link_series_max(index) >= VEDGA_COUNTER_NOISY_SERIES,
                                  lpc_link_restart_count() != 0, s_pipe_empty[index]);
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

uint32_t meter_ml_per_pulse(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].ml_per_pulse : VEDGA_ML_PER_PULSE_DEFAULT;
}

uint64_t meter_base_ml(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].base_ml : 0;
}

uint8_t meter_status_bits(uint8_t index)
{
    return index < METER_COUNT ? meter_calc_status(index) : 0;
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
        snprintf(key, sizeof(key), "m%d_mlpp", i + 1);
        ok = ok && nvs_set_u32(handle, key, m->ml_per_pulse) == ESP_OK;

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
 * (ml_per_pulse == 0 would divide by zero) is replaced by the default.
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

        snprintf(key, sizeof(key), "m%d_cnt", i + 1);
        nvs_get_u32(handle, key, &m->pulse_count);
        snprintf(key, sizeof(key), "m%d_base", i + 1);
        nvs_get_u64(handle, key, &m->base_ml);
        snprintf(key, sizeof(key), "m%d_mlpp", i + 1);
        nvs_get_u32(handle, key, &m->ml_per_pulse);

        if (m->ml_per_pulse == 0) {
            m->ml_per_pulse = VEDGA_ML_PER_PULSE_DEFAULT;
        }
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
 * from here as well; the explicit Report Attributes of the wake cycle are the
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
 * Called from the wake cycle (meter_apply_delta / meter_apply_delta_quiet).
 * Updates the counters, refreshes the ZCL attributes (optional) and marks the
 * channel dirty for the NVS save done by meter_persist_now().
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

/** Send the explicit reports of one meter endpoint (summation, status,
 *  pulses). Silently skips when not joined. */
void meter_report_ep(uint8_t index)
{
    if (index >= METER_COUNT) {
        return;
    }
    meter_state_t *m = &s_meters[index];

    esp_zigbee_lock_acquire(portMAX_DELAY);
    /* Refresh the Status attribute before reporting it: meter_status_bits()
     * is computed live from the LP bounce diagnostics, and the explicit
     * report below reads the attribute table - without this write the report
     * would carry the value seeded at boot and the change would be lost until
     * the next reboot. */
    uint8_t status = meter_status_bits(index);
    ezb_zcl_set_attr_value(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_METERING_STATUS_ID, EZB_ZCL_STD_MANUF_CODE, &status, false);
    meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING,
                      EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID);
    meter_send_report(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_ATTR_METERING_STATUS_ID);
    meter_send_report(m->ep, VEDGA_CLUSTER_ID_CUSTOM, VEDGA_ATTR_PULSE_COUNT);
    esp_zigbee_lock_release();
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
esp_err_t meter_init(bool fw_changed)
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
                                      ulp_lpc_bin_start, ulp_lpc_bin_end, fw_changed),
                        TAG, "LP pulse counter init");

    return ESP_OK;
}


/* ------------------------------------------------------------------------- */
/* Attribute writes                                                          */
/* ------------------------------------------------------------------------- */
/**
 * Handler for ZCL writes into the custom cluster (0xFC00) that belong to a
 * meter: millilitres-per-pulse, base volume. Pressure/temperature calibration
 * is forwarded to pressure.c.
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
        uint64_t total_ml       = 0;

        if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
            return;
        }

        switch (attr_id) {
        case VEDGA_ATTR_ML_PER_PULSE: {
            uint32_t value = *(uint32_t *)new_value;
            m->ml_per_pulse = value ? value : VEDGA_ML_PER_PULSE_DEFAULT;
            publish_total   = true;
        } break;

        case VEDGA_ATTR_SET_CURRENT_ML: {
            /* "The meter now reads X" (task 20): recompute the offset so the
             * reported total equals the entered reading - the operator just
             * copies the dial, no arithmetic. Underflow (entered less than
             * already counted) clamps the offset to 0. */
            uint64_t value = 0;
            memcpy(&value, new_value, 6); /* ZCL uint48, little-endian */
            const uint64_t counted = (uint64_t)m->pulse_count * m->ml_per_pulse;
            m->base_ml    = value > counted ? value - counted : 0;
            publish_total = true;
        } break;

        default:
            xSemaphoreGive(s_lock);
            return;
        }

        m->dirty = true;
        if (publish_total) {
            total_ml = meter_calc_total_ml(m);
        }

        xSemaphoreGive(s_lock);

        /* Writes arrive in the Zigbee callback context: do not take the lock here. */
        if (publish_total) {
            ezb_zcl_set_attr_value(ep_id, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                   EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
                                   EZB_ZCL_STD_MANUF_CODE, &total_ml, false);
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
            m->ml_per_pulse     = VEDGA_ML_PER_PULSE_DEFAULT;
            m->dirty = true;
        }
        xSemaphoreGive(s_lock);
    }
}
