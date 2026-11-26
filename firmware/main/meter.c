#include "meter.h"

#include <stdio.h>
#include <string.h>

#include "app_config.h"

#include "driver/gpio.h"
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

#define METER_COUNT     2
#define METER_QUEUE_LEN 32
#define METER_PERSIST_MS (60 * 1000)

typedef struct {
    uint8_t  ep;
    gpio_num_t gpio;
    uint32_t pulse_count;
    uint16_t pulses_per_liter;
    uint16_t debounce_ms;
    int64_t  last_edge_us;
    bool     dirty;
} meter_state_t;

static meter_state_t s_meters[METER_COUNT] = {
    {
        .ep               = VEDGA_EP_METER1,
        .gpio             = VEDGA_GPIO_METER1,
        .pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT,
        .debounce_ms      = VEDGA_DEBOUNCE_MS_DEFAULT,
    },
    {
        .ep               = VEDGA_EP_METER2,
        .gpio             = VEDGA_GPIO_METER2,
        .pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT,
        .debounce_ms      = VEDGA_DEBOUNCE_MS_DEFAULT,
    },
};

static QueueHandle_t     s_queue;
static SemaphoreHandle_t s_lock;

static inline uint32_t meter_volume(const meter_state_t *m)
{
    return m->pulses_per_liter ? (m->pulse_count / m->pulses_per_liter) : 0;
}

uint32_t meter_pulse_count(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].pulse_count : 0;
}

uint32_t meter_volume_liters(uint8_t index)
{
    return index < METER_COUNT ? meter_volume(&s_meters[index]) : 0;
}

uint16_t meter_pulses_per_liter(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].pulses_per_liter : VEDGA_PULSES_PER_LITER_DEFAULT;
}

uint16_t meter_debounce_ms(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].debounce_ms : VEDGA_DEBOUNCE_MS_DEFAULT;
}

static void meter_persist_locked(void)
{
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

        char key[8];
        snprintf(key, sizeof(key), "m%d_cnt", i + 1);
        nvs_set_u32(handle, key, m->pulse_count);
        snprintf(key, sizeof(key), "m%d_ppl", i + 1);
        nvs_set_u16(handle, key, m->pulses_per_liter);
        snprintf(key, sizeof(key), "m%d_deb", i + 1);
        nvs_set_u16(handle, key, m->debounce_ms);

        m->dirty = false;
        saved    = true;
    }

    if (saved) {
        nvs_commit(handle);
    }
    nvs_close(handle);
}

static void meter_persist(void)
{
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        meter_persist_locked();
        xSemaphoreGive(s_lock);
    }
}

static void meter_load(void)
{
    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];
        char           key[8];

        snprintf(key, sizeof(key), "m%d_cnt", i + 1);
        nvs_get_u32(handle, key, &m->pulse_count);
        snprintf(key, sizeof(key), "m%d_ppl", i + 1);
        nvs_get_u16(handle, key, &m->pulses_per_liter);
        snprintf(key, sizeof(key), "m%d_deb", i + 1);
        nvs_get_u16(handle, key, &m->debounce_ms);

        if (m->pulses_per_liter == 0) {
            m->pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT;
        }
        if (m->debounce_ms == 0) {
            m->debounce_ms = VEDGA_DEBOUNCE_MS_DEFAULT;
        }
    }

    nvs_close(handle);
}

static void IRAM_ATTR meter_gpio_isr(void *arg)
{
    uint32_t       index = (uint32_t)arg;
    meter_state_t *m     = &s_meters[index];
    int64_t        now   = esp_timer_get_time();

    if (now - m->last_edge_us < (int64_t)m->debounce_ms * 1000) {
        return;
    }
    m->last_edge_us = now;

    BaseType_t higher_priority_task_woken = pdFALSE;
    xQueueSendFromISR(s_queue, &index, &higher_priority_task_woken);
    if (higher_priority_task_woken) {
        portYIELD_FROM_ISR();
    }
}

static void meter_publish(meter_state_t *m)
{
    uint64_t volume   = meter_volume(m);
    uint32_t pulses   = m->pulse_count;
    uint32_t liters   = (uint32_t)volume;

    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_set_attr_value(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID, EZB_ZCL_STD_MANUF_CODE,
                           &volume, false);
    ezb_zcl_set_attr_value(m->ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER, VEDGA_ATTR_PULSE_COUNT,
                           EZB_ZCL_STD_MANUF_CODE, &pulses, false);
    ezb_zcl_set_attr_value(m->ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER, VEDGA_ATTR_VOLUME_LITERS,
                           EZB_ZCL_STD_MANUF_CODE, &liters, false);
    esp_zigbee_lock_release();
}

static void meter_on_pulse(uint32_t index)
{
    if (index >= METER_COUNT) {
        return;
    }

    meter_state_t *m = &s_meters[index];
    uint32_t       pulses;
    uint32_t       volume;

    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        m->pulse_count++;
        m->dirty = true;
        pulses   = m->pulse_count;
        volume   = meter_volume(m);
        xSemaphoreGive(s_lock);
    } else {
        return;
    }

    ESP_LOGD(TAG, "meter %u: pulses=%lu volume=%lu L", index + 1, (unsigned long)pulses,
             (unsigned long)volume);

    meter_publish(m);
}

static void meter_task(void *arg)
{
    (void)arg;

    int64_t last_persist = esp_timer_get_time();

    for (;;) {
        uint32_t index;
        if (xQueueReceive(s_queue, &index, pdMS_TO_TICKS(1000)) == pdTRUE) {
            meter_on_pulse(index);
        }

        /* Persist on a fixed schedule: a steady pulse stream must not postpone it. */
        int64_t now = esp_timer_get_time();
        if (now - last_persist >= (int64_t)METER_PERSIST_MS * 1000) {
            meter_persist();
            last_persist = now;
        }
    }
}

esp_err_t meter_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "Failed to create mutex");

    meter_load();

    s_queue = xQueueCreate(METER_QUEUE_LEN, sizeof(uint32_t));
    ESP_RETURN_ON_FALSE(s_queue, ESP_ERR_NO_MEM, TAG, "Failed to create queue");

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << VEDGA_GPIO_METER1) | (1ULL << VEDGA_GPIO_METER2),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "Failed to configure pulse GPIOs");

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(err, TAG, "Failed to install GPIO ISR service");
    }

    for (uint32_t i = 0; i < METER_COUNT; i++) {
        ESP_RETURN_ON_ERROR(gpio_isr_handler_add(s_meters[i].gpio, meter_gpio_isr, (void *)i), TAG,
                            "Failed to add ISR handler for GPIO%d", s_meters[i].gpio);
    }

    ESP_LOGI(TAG, "Pulse inputs: GPIO%d (meter 1), GPIO%d (meter 2)", VEDGA_GPIO_METER1, VEDGA_GPIO_METER2);
    return ESP_OK;
}

esp_err_t meter_start(void)
{
    if (xTaskCreate(meter_task, "meter", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void meter_write_attr_cb(uint8_t ep_id, uint16_t attr_id, void *new_value, uint16_t manuf_code)
{
    (void)manuf_code;

    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];
        if (m->ep != ep_id) {
            continue;
        }

        if (attr_id != VEDGA_ATTR_PULSES_PER_LITER && attr_id != VEDGA_ATTR_DEBOUNCE_MS) {
            return;
        }

        if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
            return;
        }

        if (attr_id == VEDGA_ATTR_PULSES_PER_LITER) {
            uint16_t value = *(uint16_t *)new_value;
            m->pulses_per_liter = value ? value : 1;
        } else {
            uint16_t value = *(uint16_t *)new_value;
            m->debounce_ms = value ? value : VEDGA_DEBOUNCE_MS_DEFAULT;
        }
        m->dirty = true;

        /* Recompute the derived volume while the counters are stable. */
        uint32_t volume = meter_volume(m);
        xSemaphoreGive(s_lock);

        /* Calibration writes are rare: store them right away. */
        meter_persist();

        ezb_zcl_set_attr_value(ep_id, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER, VEDGA_ATTR_VOLUME_LITERS,
                               EZB_ZCL_STD_MANUF_CODE, &volume, false);
        uint64_t zcl_volume = volume;
        ezb_zcl_set_attr_value(ep_id, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                               EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID, EZB_ZCL_STD_MANUF_CODE,
                               &zcl_volume, false);
        break;
    }
}

void meter_setup_reporting(void)
{
    for (int i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];

        ezb_zcl_reporting_info_t info =
            ezb_zcl_reporting_info_find(m->ep, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER,
                                        EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
                                        EZB_ZCL_STD_MANUF_CODE);
        if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
            ezb_zcl_attr_variable_t delta = {.u48 = 1};
            ezb_zcl_reporting_info_update(info, VEDGA_REPORT_MIN_S, VEDGA_REPORT_MAX_S, &delta);
            ezb_zcl_reporting_start_attr_report(info);
        }

        info = ezb_zcl_reporting_info_find(m->ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                                           VEDGA_ATTR_VOLUME_LITERS, EZB_ZCL_STD_MANUF_CODE);
        if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
            ezb_zcl_attr_variable_t delta = {.u32 = 1};
            ezb_zcl_reporting_info_update(info, VEDGA_REPORT_MIN_S, VEDGA_REPORT_MAX_S, &delta);
            ezb_zcl_reporting_start_attr_report(info);
        }

        info = ezb_zcl_reporting_info_find(m->ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER,
                                           VEDGA_ATTR_PULSE_COUNT, EZB_ZCL_STD_MANUF_CODE);
        if (info != EZB_ZCL_INVALID_REPORTING_INFO) {
            ezb_zcl_attr_variable_t delta = {.u32 = 1};
            ezb_zcl_reporting_info_update(info, VEDGA_REPORT_MIN_S, VEDGA_REPORT_MAX_S, &delta);
            ezb_zcl_reporting_start_attr_report(info);
        }
    }
}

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
            .cmd_ctrl      = ctrl,
            .payload.attr_id = EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
        };
        ezb_zcl_report_attr_cmd_req(&req);
    }
}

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
            s_meters[i].pulse_count      = 0;
            s_meters[i].pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT;
            s_meters[i].debounce_ms      = VEDGA_DEBOUNCE_MS_DEFAULT;
            s_meters[i].dirty            = true;
        }
        xSemaphoreGive(s_lock);
    }
}
