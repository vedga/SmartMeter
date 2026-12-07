#include "battery.h"

#include "app_config.h"

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>

#include "esp_zigbee.h"
#include "ezbee/zcl/zcl_reporting.h"

#include "sleep_mgr.h"

#if VEDGA_BATTERY_ADC_ENABLED
#include "esp_adc/adc_oneshot.h"
#endif

static const char *TAG = "battery";

#if VEDGA_BATTERY_ADC_ENABLED

static adc_oneshot_unit_handle_t s_adc;

/* Last measurement (consumed by the deep-sleep cycle snapshot). */
static uint8_t  s_last_volt;
static uint8_t  s_last_pct;
static uint16_t s_last_mv;

/* State-of-charge from pack voltage.
 *
 * 2x AA: linear between EMPTY and FULL (alkaline sags under load, the meter
 * reading is approximate anyway).
 *
 * Li-ion 1S: piecewise interpolation over a resting-voltage curve. Note that
 * while the charger is attached the pack sits at 4.0-4.2 V regardless of the
 * real state of charge, so percentage is only meaningful off the charger. */
static uint8_t battery_percentage(uint32_t pack_mv)
{
#if CONFIG_VEDGA_POWER_LIION_1S
    static const struct { uint16_t mv; uint8_t pct; } curve[] = {
        {VEDGA_BATTERY_EMPTY_MV, 0},   /* 3400 */
        {3500, 8},
        {3600, 22},
        {3700, 43},
        {3750, 55},
        {3800, 68},
        {3850, 77},
        {3900, 84},
        {3950, 90},
        {4000, 95},
        {4050, 98},
        {VEDGA_BATTERY_FULL_MV, 100},  /* 4200 */
    };
    const size_t points = sizeof(curve) / sizeof(curve[0]);

    if (pack_mv <= curve[0].mv) {
        return 0;
    }
    for (size_t i = 1; i < points; i++) {
        if (pack_mv < curve[i].mv) {
            uint32_t span_mv  = curve[i].mv - curve[i - 1].mv;
            uint32_t span_pct = curve[i].pct - curve[i - 1].pct;
            uint32_t pct = curve[i - 1].pct +
                           (pack_mv - curve[i - 1].mv) * span_pct / span_mv;
            return (uint8_t)(pct * 2u); /* ZCL: 0.5 % per unit, 0..200 */
        }
    }
    return 200;
#else
    if (pack_mv >= VEDGA_BATTERY_FULL_MV) {
        return 200;
    }
    if (pack_mv <= VEDGA_BATTERY_EMPTY_MV) {
        return 0;
    }
    return (uint8_t)((pack_mv - VEDGA_BATTERY_EMPTY_MV) * 200u /
                     (VEDGA_BATTERY_FULL_MV - VEDGA_BATTERY_EMPTY_MV));
#endif
}

static void battery_publish(uint8_t voltage_100mv, uint8_t percentage)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, EZB_ZCL_STD_MANUF_CODE, &voltage_100mv,
                           false);
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID, EZB_ZCL_STD_MANUF_CODE,
                           &percentage, false);
    esp_zigbee_lock_release();
}

static void battery_update(void)
{
    int raw = 0;
    /* GPIO3 = ADC1_CH3 on ESP32-C6; keep in sync with VEDGA_BATTERY_ADC_GPIO. */
    if (adc_oneshot_read(s_adc, ADC_CHANNEL_3, &raw) != ESP_OK) {
        ESP_LOGW(TAG, "ADC read failed");
        return;
    }

    uint32_t pin_mv = (uint32_t)raw * 3300u / 4095u;
    uint32_t pack_mv = pin_mv * VEDGA_BATTERY_DIVIDER_NUM / VEDGA_BATTERY_DIVIDER_DEN;

    /* ZCL BatteryVoltage is u8 in 0.1 V steps: round to nearest instead of
     * truncating (truncation skews the reported value down by up to 99 mV). */
    uint8_t voltage = (uint8_t)((pack_mv + 50u) / 100u);
    uint8_t percentage = battery_percentage(pack_mv);

    s_last_volt = voltage;
    s_last_pct  = percentage;
    s_last_mv   = (uint16_t)pack_mv;

    ESP_LOGI(TAG, "battery: %lu mV, %u%%", (unsigned long)pack_mv, percentage / 2);
    battery_publish(voltage, percentage);

    /* Exact millivolts into the custom cluster (EP1/EP2 copies) + the sleep
     * quality diagnostic (diagnostic only; 0 = radio sleeps between polls). */
    uint16_t mv16 = (uint16_t)pack_mv;
    uint16_t radio_active = sleep_mgr_radio_active_permille();
    esp_zigbee_lock_acquire(portMAX_DELAY);
    for (uint8_t ep = VEDGA_EP_METER1; ep <= VEDGA_EP_METER2; ep++) {
        ezb_zcl_set_attr_value(ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER, VEDGA_ATTR_BATTERY_MV,
                               EZB_ZCL_STD_MANUF_CODE, &mv16, false);
    }
    ezb_zcl_set_attr_value(VEDGA_EP_METER1, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                           VEDGA_ATTR_RADIO_ACTIVE, EZB_ZCL_STD_MANUF_CODE, &radio_active, false);
    esp_zigbee_lock_release();
}

static void battery_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(5000));

    for (;;) {
        battery_update();
        vTaskDelay(pdMS_TO_TICKS(5 * 60 * 1000));
    }
}

esp_err_t battery_init(void)
{
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_adc), TAG, "Failed to create ADC unit");

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, ADC_CHANNEL_3, &chan_cfg), TAG,
                        "Failed to configure ADC channel");

    return ESP_OK;
}

esp_err_t battery_start(void)
{
    if (xTaskCreate(battery_task, "battery", 3072, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* --- deep-sleep cycle API (task 19, AGENTS.md section 19) ----------------- */

/** Measure now and publish the attributes (no reports: the cycle decides). */
void battery_measure_now(void)
{
    battery_update();
}

/** Send the explicit battery reports (voltage, percentage, exact mV). */
void battery_report_now(void)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_cmd_ctrl_t ctrl = {
        .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
        .dst_ep     = 1,
        .src_ep     = VEDGA_EP_METER1,
        .cluster_id = EZB_ZCL_CLUSTER_ID_POWER_CONFIG,
        .manuf_code = EZB_ZCL_STD_MANUF_CODE,
        .fc         = {.direction = 1, .dis_default_rsp = 1},
    };
    ezb_zcl_report_attr_cmd_t req = {
        .cmd_ctrl        = ctrl,
        .payload.attr_id = EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID,
    };
    ezb_zcl_report_attr_cmd_req(&req);
    req.payload.attr_id = EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID;
    ezb_zcl_report_attr_cmd_req(&req);
    ctrl.cluster_id     = VEDGA_CLUSTER_ID_CUSTOM;
    req.cmd_ctrl        = ctrl;
    req.payload.attr_id = VEDGA_ATTR_BATTERY_MV;
    ezb_zcl_report_attr_cmd_req(&req);
    esp_zigbee_lock_release();
}

/** Last measured values (voltage 0.1 V, percentage 0.5 %, exact mV). */
void battery_last(uint8_t *volt_100mv, uint8_t *pct, uint16_t *mv)
{
    if (volt_100mv) {
        *volt_100mv = s_last_volt;
    }
    if (pct) {
        *pct = s_last_pct;
    }
    if (mv) {
        *mv = s_last_mv;
    }
}

/* Debug helper (LED test console, `bat` command): read the ADC right now and
 * print per-sample and average values, both at the pin and converted through
 * the divider. Not used by the production measurement path. */
void battery_measure_print(void)
{
#if VEDGA_BATTERY_ADC_ENABLED
    enum { SAMPLES = 8 };
    int    raw    = 0;
    uint32_t sum_mv = 0;

    printf("bat ADC (GPIO%d), %d samples:\n", VEDGA_BATTERY_ADC_GPIO, SAMPLES);
    for (int i = 0; i < SAMPLES; i++) {
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_3, &raw) != ESP_OK) {
            printf("  [%d] read failed\n", i);
            return;
        }
        uint32_t pin_mv = (uint32_t)raw * 3300u / 4095u;
        uint32_t pack_mv = pin_mv * VEDGA_BATTERY_DIVIDER_NUM / VEDGA_BATTERY_DIVIDER_DEN;
        sum_mv += pin_mv;
        printf("  [%d] raw=%d pin=%lu mV pack=%lu mV\n", i, raw,
               (unsigned long)pin_mv, (unsigned long)pack_mv);
    }
    uint32_t avg_pin = sum_mv / SAMPLES;
    printf("bat avg pin=%lu mV, pack=%lu mV (divider %u/%u)\n", (unsigned long)avg_pin,
           (unsigned long)(avg_pin * VEDGA_BATTERY_DIVIDER_NUM / VEDGA_BATTERY_DIVIDER_DEN),
           VEDGA_BATTERY_DIVIDER_NUM, VEDGA_BATTERY_DIVIDER_DEN);
#else
    printf("bat: ADC disabled (VEDGA_BATTERY_ADC_ENABLED=0)\n");
#endif
}

void battery_setup_reporting(void)
{
    /* Battery changes slowly; report on change, at least hourly. */
    const uint16_t min_s = 60;
    const uint16_t max_s = 3600;

    ezb_zcl_reporting_info_t info =
        ezb_zcl_reporting_info_find(VEDGA_EP_METER1, EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_CLUSTER_SERVER,
                                    EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, EZB_ZCL_STD_MANUF_CODE);
    if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
        ezb_zcl_attr_variable_t delta = {.u8 = 1}; /* 0.1 V */
        ezb_zcl_reporting_info_update(info, min_s, max_s, &delta);
        ezb_zcl_reporting_start_attr_report(info);
    }

    info = ezb_zcl_reporting_info_find(VEDGA_EP_METER1, EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_CLUSTER_SERVER,
                                       EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID,
                                       EZB_ZCL_STD_MANUF_CODE);
    if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
        ezb_zcl_attr_variable_t delta = {.u8 = 2}; /* 1 % */
        ezb_zcl_reporting_info_update(info, min_s, max_s, &delta);
        ezb_zcl_reporting_start_attr_report(info);
    }

#if VEDGA_BATTERY_MV_REPORT_MAX_S > 0
    /* Test instrumentation: exact mV periodically (see app_config.h). A max
     * interval forces a report even without change, giving z2m a curve. */
    info = ezb_zcl_reporting_info_find(VEDGA_EP_METER1, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                                       VEDGA_ATTR_BATTERY_MV, EZB_ZCL_STD_MANUF_CODE);
    if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
        ezb_zcl_attr_variable_t delta = {.u16 = 5}; /* report on >=5 mV change */
        ezb_zcl_reporting_info_update(info, 60, VEDGA_BATTERY_MV_REPORT_MAX_S, &delta);
        ezb_zcl_reporting_start_attr_report(info);
    }
#endif
}

#else /* !VEDGA_BATTERY_ADC_ENABLED */

esp_err_t battery_init(void)
{
    ESP_LOGI(TAG, "Battery ADC disabled (set VEDGA_BATTERY_ADC_ENABLED in app_config.h)");
    return ESP_OK;
}

esp_err_t battery_start(void)
{
    return ESP_OK;
}

/* --- deep-sleep cycle API (disabled ADC): nothing to measure/report -------- */

void battery_measure_now(void)
{
}

void battery_report_now(void)
{
}

void battery_last(uint8_t *volt_100mv, uint8_t *pct, uint16_t *mv)
{
    if (volt_100mv) {
        *volt_100mv = 0;
    }
    if (pct) {
        *pct = 0;
    }
    if (mv) {
        *mv = 0;
    }
}

void battery_setup_reporting(void)
{
}

#endif /* VEDGA_BATTERY_ADC_ENABLED */
