/*
 * Report decision of the deep-sleep wake cycle. See report_mgr.h.
 */
#include "report_mgr.h"

#include <string.h>

#include "app_config.h"

#include "battery.h"
#include "lpc_link.h"
#include "meter.h"
#include "ota.h"
#include "pressure.h"
#include "time_sync.h"

#include "esp_log.h"
#include "esp_zigbee.h"
#include "ezbee/zcl/cluster/time_desc.h"
#include "ezbee/zcl/zcl_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "report";

/** Gap between the report groups of one flush (see report_mgr_flush). */
#define REPORT_GROUP_GAP_MS 15

void report_mgr_snapshot(wake_state_t *st, wake_cur_t *cur)
{
    memset(cur, 0, sizeof(*cur));

    for (uint8_t i = 0; i < 2; i++) {
        const pressure_values_t *pv = pressure_values(i);
        const bool sensor_ok = pv && pv->present &&
                               (pv->status & (VEDGA_SENSOR_READ_ERR | VEDGA_SENSOR_BUS_ERR)) == 0;

        /* PipeEmpty (task 26): the standard Metering Status bit inferred from
         * the channel pressure with hysteresis (never set without a valid
         * reading); the state lives in meter.c's RTC memory. */
        meter_update_pipe_empty(i, sensor_ok, pv ? pv->mbar : 0);

        cur->total_ml[i] = meter_total_ml(i);
        cur->pulses[i]   = meter_pulse_count(i);
        cur->status[i]   = meter_status_bits(i);

        if (pv) {
            cur->sensor_ok[i] = pv->present;
            cur->mbar[i]      = pv->mbar;
            cur->temp[i]      = pv->temp;
        }
        /* The Analog Input Reliability is the change key of the SENSOR group:
         * a connect/disconnect or an error class change must be reported even
         * without a fresh reading. The Fault/OutOfService flags follow it
         * deterministically (wake_core_analog_input). */
        float   present_kpa;
        uint8_t reliability, status_flags;
        bool    out_of_service;
        wake_core_analog_input(pv ? pv->status : 0, pv ? pv->mbar : 0, &present_kpa, &reliability,
                               &status_flags, &out_of_service);
        cur->sensor_status[i] = reliability;
    }

    /* DeviceStatus (EP1): bit0 = the LP safety net restarted the core; bits
     * 1/2 = OTA image diagnostics (0.22.2). */
    cur->device_status = wake_core_device_status(lpc_link_restart_count() != 0,
                                                 ota_image_first_boot(),
                                                 ota_image_unconfirmed());
    cur->battery_ok    = VEDGA_BATTERY_ADC_ENABLED != 0;
    battery_last(&cur->volt_100mv, &cur->pct, &cur->mv);

    /* Device wall clock (task 25): invalid until the first sync from the
     * coordinator; then LocalTime moves every second. */
    cur->time_valid   = time_sync_valid();
    cur->local_time_s = time_sync_local_now();
    cur->time_status  = time_sync_status();
}

/** DeviceStatus value of this boot (the attribute and the report frame). */
static uint8_t device_status_now(void)
{
    return wake_core_device_status(lpc_link_restart_count() != 0,
                                   ota_image_first_boot(), ota_image_unconfirmed());
}

/**
 * Report the device-wide DeviceStatus (EP1): bit0 = the LP safety net
 * restarted the core; bits 1/2 = OTA image diagnostics (0.22.2). The value
 * lives in RTC memory; the report follows from the wake cycle (the BOARD
 * group carries the change). Callable only when the ZCL model exists.
 */
static void report_device_status(void)
{
    const uint8_t status = device_status_now();

    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                           VEDGA_ATTR_DEVICE_STATUS, EZB_ZCL_STD_MANUF_CODE, &status, false);
    ezb_zcl_cmd_ctrl_t ctrl = {
        .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
        .dst_ep     = 1,
        .src_ep     = VEDGA_EP_METER1,
        .cluster_id = VEDGA_CLUSTER_ID_CUSTOM,
        .manuf_code = EZB_ZCL_STD_MANUF_CODE,
        .fc         = {.direction = 1, .dis_default_rsp = 1},
    };
    ezb_zcl_report_attr_cmd_t req = {
        .cmd_ctrl        = ctrl,
        .payload.attr_id = VEDGA_ATTR_DEVICE_STATUS,
    };
    ezb_zcl_report_attr_cmd_req(&req);
    esp_zigbee_lock_release();
}

/**
 * Report the device wall clock (task 25): LocalTime is recomputed from the
 * RTC counter right before the frame, so the coordinator sees the clock at
 * report time - the base of the time_offset diagnostic. Task context.
 *
 * TimeStatus is reported when it changed, on a full report and on the first
 * report of the group: z2m derives time_synced from it, and only LocalTime
 * frames left it stuck at N/A on the object (0.22.2 finding).
 */
static void report_time(const wake_state_t *st, bool full)
{
    const uint32_t local  = time_sync_local_now();
    const uint8_t  status = time_sync_status();
    const bool with_status = full || !(st->valid & WAKE_GROUP_BIT(WAKE_GROUP_TIME)) ||
                             st->sent_time_status != status;

    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, EZB_ZCL_CLUSTER_ID_TIME, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_TIME_LOCAL_TIME_ID, EZB_ZCL_STD_MANUF_CODE, &local,
                           false);
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, EZB_ZCL_CLUSTER_ID_TIME, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_TIME_TIME_STATUS_ID, EZB_ZCL_STD_MANUF_CODE, &status,
                           false);
    ezb_zcl_cmd_ctrl_t ctrl = {
        .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
        .dst_ep     = 1,
        .src_ep     = VEDGA_EP_METER1,
        .cluster_id = EZB_ZCL_CLUSTER_ID_TIME,
        .manuf_code = EZB_ZCL_STD_MANUF_CODE,
        .fc         = {.direction = 1, .dis_default_rsp = 1},
    };
    ezb_zcl_report_attr_cmd_t req = {
        .cmd_ctrl        = ctrl,
        .payload.attr_id = EZB_ZCL_ATTR_TIME_LOCAL_TIME_ID,
    };
    const ezb_err_t rc = ezb_zcl_report_attr_cmd_req(&req);
    if (with_status) {
        req.payload.attr_id = EZB_ZCL_ATTR_TIME_TIME_STATUS_ID;
        ezb_zcl_report_attr_cmd_req(&req);
    }
    esp_zigbee_lock_release();
    if (rc != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "time report failed: 0x%x", rc);
    }
}

/**
 * Publish DeviceStatus after the LP safety net restarted the core (replaces
 * the 0.16.x LpRestarts attribute, task 20). The value lives in RTC memory;
 * the report itself follows from the wake cycle (the BOARD group carries the
 * change). Callable only when the ZCL model exists.
 */
void report_mgr_device_status_now(void)
{
    const uint8_t status = device_status_now();

    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                           VEDGA_ATTR_DEVICE_STATUS, EZB_ZCL_STD_MANUF_CODE, &status, false);
    esp_zigbee_lock_release();
}

uint32_t report_mgr_flush(wake_state_t *st, int64_t now_us, bool *full)
{
    wake_cur_t cur;
    report_mgr_snapshot(st, &cur);

    bool     is_full = false;
    uint32_t mask    = wake_core_report_plan(st, now_us, &cur, &is_full);
    if (full) {
        *full = is_full;
    }
    if (mask == 0) {
        return 0;
    }

    /* One group per step, with a short gap: a burst of ~20 Report Attributes
     * frames overflows the APS transmit path of the sleepy child and the tail
     * of the burst is dropped (z2m kept N/A for the sensor groups). */
    for (uint8_t ch = 0; ch < 2; ch++) {
        if (mask & WAKE_GROUP_BIT(WAKE_GROUP_METER0 + ch)) {
            meter_report_ep(ch);
            vTaskDelay(pdMS_TO_TICKS(REPORT_GROUP_GAP_MS));
        }
        if (mask & WAKE_GROUP_BIT(WAKE_GROUP_SENSOR0 + ch)) {
            pressure_report_ep(ch);
            vTaskDelay(pdMS_TO_TICKS(REPORT_GROUP_GAP_MS));
        }
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_BATTERY)) {
        battery_report_now();
        vTaskDelay(pdMS_TO_TICKS(REPORT_GROUP_GAP_MS));
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_BOARD)) {
        report_device_status();
        vTaskDelay(pdMS_TO_TICKS(REPORT_GROUP_GAP_MS));
    }
    if (mask & WAKE_GROUP_BIT(WAKE_GROUP_TIME)) {
        report_time(st, is_full);
        vTaskDelay(pdMS_TO_TICKS(REPORT_GROUP_GAP_MS));
    }

    wake_core_report_commit(st, now_us, mask, is_full, &cur);
    return mask;
}
