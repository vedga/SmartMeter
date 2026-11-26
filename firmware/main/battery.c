#include "battery.h"

#include "app_config.h"

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_zigbee.h"
#include "ezbee/zcl/zcl_reporting.h"

#if VEDGA_BATTERY_ADC_ENABLED
#include "esp_adc/adc_oneshot.h"
#endif

static const char *TAG = "battery";

#if VEDGA_BATTERY_ADC_ENABLED

static adc_oneshot_unit_handle_t s_adc;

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

    uint8_t voltage = (uint8_t)(pack_mv / 100u);

    uint8_t percentage;
    if (pack_mv >= VEDGA_BATTERY_FULL_MV) {
        percentage = 200;
    } else if (pack_mv <= VEDGA_BATTERY_EMPTY_MV) {
        percentage = 0;
    } else {
        percentage = (uint8_t)((pack_mv - VEDGA_BATTERY_EMPTY_MV) * 200u /
                               (VEDGA_BATTERY_FULL_MV - VEDGA_BATTERY_EMPTY_MV));
    }

    ESP_LOGI(TAG, "battery: %lu mV, %u%%", (unsigned long)pack_mv, percentage / 2);
    battery_publish(voltage, percentage);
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

void battery_setup_reporting(void)
{
}

#endif /* VEDGA_BATTERY_ADC_ENABLED */
