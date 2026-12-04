#include "meter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "pressure.h"
#include "storage.h"

#if CONFIG_VEDGA_METER_SOURCE_LP_CORE
#include "meter_lp.h"
#endif

#include "driver/gpio.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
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
#define METER_QUEUE_LEN    32
#define METER_PERSIST_MS   (60 * 1000)
#define METER_IDLE_FLUSH_MS 5000
#define METER_TICK_MS      1000
#define FLOW_RING_MAX_S    VEDGA_FLOW_WINDOW_S_MAX

typedef struct {
    uint8_t     ep;
    gpio_num_t  gpio;
    uint32_t    pulse_count;
    uint64_t    base_ml;
    uint16_t    pulses_per_liter;
    uint16_t    debounce_ms;
    /* Light-sleep pulse state machine (meter_gpio_isr / meter_debounce_cb):
     * stable is the last confirmed level, the one-shot re-checks the line
     * after debounce_ms before a pulse is accepted. */
    volatile bool      stable;
    esp_timer_handle_t deb_timer;
    volatile bool      timer_armed;
    uint16_t    leak_after_min;
    uint16_t    flow_window_s;
    int64_t     last_edge_us;
    bool        dirty;
    bool        leak_latched;

    /* Sliding window: one pulse counter per second. */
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

static meter_state_t s_meters[METER_COUNT] = {
    {
        .ep               = VEDGA_EP_METER1,
        .gpio             = VEDGA_GPIO_METER1,
        .pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT,
        .debounce_ms      = VEDGA_DEBOUNCE_MS_DEFAULT,
        .leak_after_min   = VEDGA_LEAK_AFTER_MINUTES_DEFAULT,
        .flow_window_s    = VEDGA_FLOW_WINDOW_S_DEFAULT,
    },
    {
        .ep               = VEDGA_EP_METER2,
        .gpio             = VEDGA_GPIO_METER2,
        .pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT,
        .debounce_ms      = VEDGA_DEBOUNCE_MS_DEFAULT,
        .leak_after_min   = VEDGA_LEAK_AFTER_MINUTES_DEFAULT,
        .flow_window_s    = VEDGA_FLOW_WINDOW_S_DEFAULT,
    },
};

static QueueHandle_t     s_queue;
static SemaphoreHandle_t s_lock;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */
static inline uint64_t meter_calc_total_ml(const meter_state_t *m)
{
    uint64_t ml = m->base_ml;
    if (m->pulses_per_liter) {
        ml += (uint64_t)m->pulse_count * 1000ULL / m->pulses_per_liter;
    }
    return ml;
}

static inline uint8_t meter_calc_status(const meter_state_t *m)
{
    return m->leak_latched ? 0x01 : 0x00;
}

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

uint16_t meter_debounce_ms(uint8_t index)
{
    return index < METER_COUNT ? s_meters[index].debounce_ms : VEDGA_DEBOUNCE_MS_DEFAULT;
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
        snprintf(key, sizeof(key), "m%d_deb", i + 1);
        ok = ok && nvs_set_u16(handle, key, m->debounce_ms) == ESP_OK;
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
        char           key[16];
        uint8_t        lflag = 0;

        snprintf(key, sizeof(key), "m%d_cnt", i + 1);
        nvs_get_u32(handle, key, &m->pulse_count);
        snprintf(key, sizeof(key), "m%d_base", i + 1);
        nvs_get_u64(handle, key, &m->base_ml);
        snprintf(key, sizeof(key), "m%d_ppl", i + 1);
        nvs_get_u16(handle, key, &m->pulses_per_liter);
        snprintf(key, sizeof(key), "m%d_deb", i + 1);
        nvs_get_u16(handle, key, &m->debounce_ms);
        snprintf(key, sizeof(key), "m%d_leak", i + 1);
        nvs_get_u16(handle, key, &m->leak_after_min);
        snprintf(key, sizeof(key), "m%d_win", i + 1);
        nvs_get_u16(handle, key, &m->flow_window_s);
        snprintf(key, sizeof(key), "m%d_lflag", i + 1);
        nvs_get_u8(handle, key, &lflag);

        if (m->pulses_per_liter == 0) {
            m->pulses_per_liter = VEDGA_PULSES_PER_LITER_DEFAULT;
        }
        if (m->debounce_ms == 0) {
            m->debounce_ms = VEDGA_DEBOUNCE_MS_DEFAULT;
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
#if CONFIG_VEDGA_METER_SOURCE_HP_FSM

static void meter_debounce_cb(void *arg);

/* Level interrupt: fires when the pin reaches its configured level. The pin is
 * masked here (a level interrupt would re-fire while the line stays active) and
 * the wakeup is re-pointed at the opposite level, so a bounce that returns the
 * line to its old state wakes us out of the debounce sleep instead of costing a
 * busy wait. The one-shot then verifies the settled level in task context. */
static void IRAM_ATTR meter_gpio_isr(void *arg)
{
    uint32_t       index = (uint32_t)arg;
    meter_state_t *m     = &s_meters[index];

    gpio_ll_intr_disable(&GPIO, m->gpio);
    int level = gpio_ll_get_level(&GPIO, m->gpio);
    /* On this target the sleep wakeup level is taken from int_type. */
    gpio_ll_set_intr_type(&GPIO, m->gpio, level ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);

    if (!m->timer_armed) {
        m->timer_armed = true;
        esp_timer_start_once(m->deb_timer, (uint64_t)m->debounce_ms * 1000);
    }
}

/* Runs in the esp_timer task after the debounce window: only verifies the
 * level and re-arms the pin. Counting/NVS/Zigbee stay in the meter task. */
static void meter_debounce_cb(void *arg)
{
    uint32_t       index = (uint32_t)(uintptr_t)arg;
    meter_state_t *m     = &s_meters[index];

    m->timer_armed = false;

    int level = gpio_get_level(m->gpio);
    if (level != (int)m->stable) {
        m->stable = level != 0;
        if (level == 0) {
            /* Confirmed close (1 -> 0): one litre. */
            uint32_t idx = index;
            xQueueSend(s_queue, &idx, 0);
        }
    }

    /* Interrupt and wakeup always point at the NEXT transition, so a still
     * closed contact does not keep waking us until it opens. */
    gpio_int_type_t next = m->stable ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL;
    gpio_set_intr_type(m->gpio, next);
    gpio_wakeup_enable(m->gpio, next);
    gpio_intr_enable(m->gpio);
}

#endif /* CONFIG_VEDGA_METER_SOURCE_HP_FSM */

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

static void meter_on_pulse(uint32_t index);

static void meter_on_pulse(uint32_t index)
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
    m->flow_last_pulse_us = esp_timer_get_time();
    total_ml              = meter_calc_total_ml(m);
    pulses                = m->pulse_count;

    xSemaphoreGive(s_lock);

    ESP_LOGD(TAG, "meter %u: pulses=%lu total=%llu ml", index + 1, (unsigned long)pulses,
             (unsigned long long)total_ml);

    meter_publish_values(m, total_ml, pulses);
}

/* ------------------------------------------------------------------------- */
/* Flow / leak tick                                                          */
/* ------------------------------------------------------------------------- */
static void meter_tick(uint32_t seconds)
{
    int64_t  now = esp_timer_get_time();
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
static void meter_task(void *arg)
{
    (void)arg;

    int64_t last_tick    = esp_timer_get_time();
    int64_t last_persist = last_tick;

    for (;;) {
#if CONFIG_VEDGA_METER_SOURCE_LP_CORE
        /* The LP core owns the counting; drain the new pulses here. */
        uint32_t delta[METER_COUNT];
        meter_lp_poll(delta);
        for (int i = 0; i < METER_COUNT; i++) {
            for (uint32_t k = 0; k < delta[i]; k++) {
                meter_on_pulse((uint32_t)i);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
#else
        /* The debounce callback queues an index only for a confirmed close. */
        uint32_t index;
        if (xQueueReceive(s_queue, &index, pdMS_TO_TICKS(100)) == pdTRUE && index < METER_COUNT) {
            meter_on_pulse(index);
        }
#endif

        int64_t now = esp_timer_get_time();
        if (now - last_tick >= (int64_t)METER_TICK_MS * 1000) {
            uint32_t seconds = (uint32_t)((now - last_tick) / ((int64_t)METER_TICK_MS * 1000));
            if (seconds > 60) {
                /* A long stall (NVS, etc.) means the flow window is stale. */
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

esp_err_t meter_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "Failed to create mutex");

    meter_load();

    s_queue = xQueueCreate(METER_QUEUE_LEN, sizeof(uint32_t));
    ESP_RETURN_ON_FALSE(s_queue, ESP_ERR_NO_MEM, TAG, "Failed to create queue");

#if CONFIG_VEDGA_METER_SOURCE_HP_FSM
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << VEDGA_GPIO_METER1) | (1ULL << VEDGA_GPIO_METER2),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_LOW_LEVEL, /* reed closes to GND */
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "Failed to configure pulse GPIOs");

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(err, TAG, "Failed to install GPIO ISR service");
    }

    for (uint32_t i = 0; i < METER_COUNT; i++) {
        meter_state_t *m = &s_meters[i];
        m->stable        = gpio_get_level(m->gpio) != 0;

        const esp_timer_create_args_t targs = {
            .callback = meter_debounce_cb,
            .arg      = (void *)(uintptr_t)i,
            .name     = "meter_deb",
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&targs, &m->deb_timer), TAG, "Failed to create debounce timer");

        /* Wait for the next transition: open -> falling (close), closed ->
         * rising (release). */
        gpio_int_type_t next = m->stable ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL;
        gpio_set_intr_type(m->gpio, next);
        ESP_RETURN_ON_ERROR(gpio_wakeup_enable(m->gpio, next), TAG, "Failed to enable GPIO wakeup");
        ESP_RETURN_ON_ERROR(gpio_isr_handler_add(m->gpio, meter_gpio_isr, (void *)(uintptr_t)i), TAG,
                            "Failed to add ISR handler for GPIO%d", m->gpio);
    }
    ESP_RETURN_ON_ERROR(esp_sleep_enable_gpio_wakeup(), TAG, "Failed to enable GPIO sleep wakeup");

    ESP_LOGI(TAG, "Pulse source: HP FSM, GPIO%d/%d, debounce %u ms", VEDGA_GPIO_METER1,
             VEDGA_GPIO_METER2, (unsigned)s_meters[0].debounce_ms);
#else
    ESP_RETURN_ON_ERROR(meter_lp_init(s_meters[0].debounce_ms), TAG, "LP pulse counter init");
    ESP_LOGI(TAG, "Pulse source: LP core, GPIO%d/%d, debounce %u ms", VEDGA_GPIO_METER1,
             VEDGA_GPIO_METER2, (unsigned)s_meters[0].debounce_ms);
#endif
    return ESP_OK;
}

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

        case VEDGA_ATTR_DEBOUNCE_MS: {
            uint16_t value = *(uint16_t *)new_value;
            m->debounce_ms = value ? value : VEDGA_DEBOUNCE_MS_DEFAULT;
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
            m->flow_start_us = (m->flow_lph > 0) ? esp_timer_get_time() : 0;
            publish_status   = true;
            break;

        case VEDGA_ATTR_FLOW_WINDOW_S:
            m->flow_window_s = meter_clamp_window(*(uint16_t *)new_value);
            if (m->flow_lph > 0) {
                m->flow_start_us = esp_timer_get_time();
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
            m->debounce_ms      = VEDGA_DEBOUNCE_MS_DEFAULT;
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
