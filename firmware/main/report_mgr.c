/*
 * Report decision of the deep-sleep wake cycle. See report_mgr.h.
 */
#include "report_mgr.h"

#include <string.h>

#include "app_config.h"

#include "battery.h"
#include "lpc_link.h"
#include "meter.h"
#include "pressure.h"

#include "esp_zigbee.h"
#include "ezbee/zcl/zcl_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/** Gap between the report groups of one flush (see report_mgr_flush). */
#define REPORT_GROUP_GAP_MS 15

void report_mgr_snapshot(wake_cur_t *cur)
{
    memset(cur, 0, sizeof(*cur));

    for (uint8_t i = 0; i < 2; i++) {
        cur->total_ml[i] = meter_total_ml(i);
        cur->pulses[i]   = meter_pulse_count(i);
        const uint32_t lph = meter_flow_lph(i);
        cur->lph[i]      = lph > UINT16_MAX ? UINT16_MAX : (uint16_t)lph;
        cur->status[i]   = meter_status_bits(i);

        const pressure_values_t *pv = pressure_values(i);
        if (pv) {
            cur->sensor_ok[i] = pv->present;
            cur->mbar[i]      = pv->mbar;
            cur->temp[i]      = pv->temp;
        }
        /* ChannelStatus: sensor bits + the noisy-reed bit (task 20). */
        cur->sensor_status[i] = pressure_channel_status(i);
    }

    /* DeviceStatus (EP1): bit0 = the LP safety net restarted the core. */
    cur->device_status = lpc_link_restart_count() != 0 ? 0x01 : 0x00;
    cur->battery_ok    = VEDGA_BATTERY_ADC_ENABLED != 0;
    battery_last(&cur->volt_100mv, &cur->pct, &cur->mv);
    cur->board = VEDGA_BOARD_TYPE;
}

/** Explicit report of the BoardType attribute on both endpoints. */
static void report_board(void)
{
    uint8_t board = VEDGA_BOARD_TYPE;

    esp_zigbee_lock_acquire(portMAX_DELAY);
    for (uint8_t ep = VEDGA_EP_METER1; ep <= VEDGA_EP_METER2; ep++) {
        ezb_zcl_set_attr_value(ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                               VEDGA_ATTR_BOARD_TYPE, EZB_ZCL_STD_MANUF_CODE, &board, false);
        ezb_zcl_cmd_ctrl_t ctrl = {
            .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
            .dst_ep     = 1,
            .src_ep     = ep,
            .cluster_id = VEDGA_CLUSTER_ID_CUSTOM,
            .manuf_code = EZB_ZCL_STD_MANUF_CODE,
            .fc         = {.direction = 1, .dis_default_rsp = 1},
        };
        ezb_zcl_report_attr_cmd_t req = {
            .cmd_ctrl        = ctrl,
            .payload.attr_id = VEDGA_ATTR_BOARD_TYPE,
        };
        ezb_zcl_report_attr_cmd_req(&req);
    }
    esp_zigbee_lock_release();
}

/**
 * Publish DeviceStatus after the LP safety net restarted the core (replaces
 * the 0.16.x LpRestarts attribute, task 20). The value lives in RTC memory;
 * the report itself follows from the wake cycle (the BOARD group carries the
 * change). Callable only when the ZCL model exists.
 */
void report_mgr_device_status_now(void)
{
    const uint8_t status = lpc_link_restart_count() != 0 ? 0x01 : 0x00;

    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                           VEDGA_ATTR_DEVICE_STATUS, EZB_ZCL_STD_MANUF_CODE, &status, false);
    esp_zigbee_lock_release();
}

uint32_t report_mgr_flush(wake_state_t *st, int64_t now_us, bool *full)
{
    wake_cur_t cur;
    report_mgr_snapshot(&cur);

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
        report_board();
        vTaskDelay(pdMS_TO_TICKS(REPORT_GROUP_GAP_MS));
    }

    wake_core_report_commit(st, now_us, mask, is_full, &cur);
    return mask;
}
