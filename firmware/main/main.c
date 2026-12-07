#include "app_config.h"
#include "battery.h"
#include "button.h"
#include "lpc_link.h"
#include "meter.h"
#include "net_mgr.h"
#include "ota.h"
#include "pressure.h"
#include "sleep_mgr.h"
#include "storage.h"
#include "status_led.h"
#if VEDGA_DEEP_SLEEP
#include "wake_mgr.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#if VEDGA_LED_TEST && VEDGA_CONSOLE_USB
#include "driver/usb_serial_jtag.h"
#endif

#include "esp_zigbee.h"
#include "ezbee/core.h"
#include "ezbee/zha.h"
#include "ezbee/zcl/cluster/custom.h"
#include "ezbee/zcl/cluster/metering_desc.h"
#include "ezbee/zcl/cluster/ota_upgrade_desc.h"
#include "ezbee/zcl/cluster/power_config_desc.h"
#include "ezbee/zcl/zcl_desc.h"
#include "ezbee/zdo/zdo_dev_srv_disc.h"

static const char *TAG = "app";

/* Channels 11..26. */
#define VEDGA_CHANNEL_MASK_ALL 0x07FFF800u

#define VEDGA_ZED_CONFIG()                        \
    {                                             \
        .device_type         = EZB_NWK_DEVICE_TYPE_END_DEVICE, \
        .install_code_policy = false,             \
        .zed_config          = {                  \
            .ed_timeout = EZB_NWK_ED_TIMEOUT_64MIN, \
            .keep_alive = VEDGA_POLL_INTERVAL_MS,   \
        },                                        \
    }

#define VEDGA_PLATFORM_CONFIG()                                 \
    {                                                           \
        .storage_partition_name = "nvs",                        \
        .radio_config           = {                             \
            .radio_mode = ESP_ZIGBEE_RADIO_MODE_NATIVE,         \
        },                                                      \
    }

#define VEDGA_DEFAULT_CONFIG()                     \
    {                                              \
        .device_config   = VEDGA_ZED_CONFIG(),     \
        .platform_config = VEDGA_PLATFORM_CONFIG(),\
    }

static uint8_t           s_retry_mode;
static esp_timer_handle_t s_retry_timer;

/* ------------------------------------------------------------------------- */
/* Button / device control                                                   */
/* ------------------------------------------------------------------------- */
typedef enum {
    CTRL_REPORT,
    CTRL_NET_RESET,
    CTRL_FACTORY_RESET,
    CTRL_SAVE_LOCATION, /* persist LocationDescription (never in the Zigbee cb) */
} ctrl_cmd_t;

static QueueHandle_t s_ctrl_queue;
static volatile bool s_factory_reset;


/* ------------------------------------------------------------------------- */
/* Basic cluster LocationDescription (persisted per meter)                   */
/* ------------------------------------------------------------------------- */
#define VEDGA_LOCATION_MAX 16

/* ZCL character string: [length][text up to VEDGA_LOCATION_MAX]. The length
 * byte is authoritative - never treat the text as a C string (that missing
 * terminator bug persisted a runaway string and erased the value on reboot). */
static char s_location[2][VEDGA_LOCATION_MAX + 1];

static int ep_to_index(uint8_t ep)
{
    if (ep == VEDGA_EP_METER1) {
        return 0;
    }
    if (ep == VEDGA_EP_METER2) {
        return 1;
    }
    return -1;
}

static void location_set(uint8_t index, const char *text, size_t len)
{
    if (index >= 2 || !text) {
        return;
    }
    if (len > VEDGA_LOCATION_MAX) {
        len = VEDGA_LOCATION_MAX;
    }
    s_location[index][0] = (char)len;
    memcpy(&s_location[index][1], text, len);
}

static void location_load(void)
{
    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READONLY, &handle) != ESP_OK) {
        for (int i = 0; i < 2; i++) {
            location_set(i, "", 0);
        }
        return;
    }

    for (int i = 0; i < 2; i++) {
        char   key[16];
        /* Read into a buffer larger than the ZCL limit: a value persisted by an
         * older firmware could exceed 16 characters (the missing-terminator bug
         * stored a runaway string). Treating ESP_ERR_NVS_INVALID_LENGTH as
         * "missing" silently erased the location on the next boot - only a real
         * missing key may be treated as empty. */
        char   value[64] = {0};
        size_t len       = sizeof(value);

        snprintf(key, sizeof(key), "m%d_loc", i + 1);
        if (nvs_get_str(handle, key, value, &len) == ESP_OK) {
            size_t n = strlen(value);
            location_set(i, value, n > VEDGA_LOCATION_MAX ? VEDGA_LOCATION_MAX : n);
        } else {
            location_set(i, "", 0);
        }
    }

    nvs_close(handle);
}

static void location_save(uint8_t ep, const void *value, uint16_t size)
{
    int index = ep_to_index(ep);
    if (index < 0 || !value || size < 1) {
        return;
    }

    const uint8_t *zcl_str = (const uint8_t *)value;
    size_t         len     = zcl_str[0];
    if (len > VEDGA_LOCATION_MAX) {
        len = VEDGA_LOCATION_MAX;
    }
    if (len > size - 1) {
        len = size - 1;
    }

    char text[VEDGA_LOCATION_MAX + 1] = {0};
    memcpy(text, &zcl_str[1], len);
    location_set(index, text, len);

    /* Runs in the Zigbee callback: no flash I/O here. Ask the ctrl task to
     * persist (NVS writes stay in a single task). */
    if (s_ctrl_queue) {
        ctrl_cmd_t cmd = CTRL_SAVE_LOCATION;
        xQueueSend(s_ctrl_queue, &cmd, 0);
    }
}

/* NVS write of both locations; called from the ctrl task only. */
static void location_persist(void)
{
    if (storage_is_paused()) {
        return;
    }
    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        char   key[16];
        char   text[VEDGA_LOCATION_MAX + 1] = {0};
        size_t len                          = (uint8_t)s_location[i][0];

        /* nvs_set_str() wants a C string; build it from the ZCL length byte
         * instead of relying on a terminator that does not exist in the
         * [len][text] buffer (that bug read past the buffer into the other
         * channel and stored an over-long value). */
        memcpy(text, &s_location[i][1], len);
        text[len] = '\0';
        snprintf(key, sizeof(key), "m%d_loc", i + 1);
        nvs_set_str(handle, key, text);
    }
    nvs_commit(handle);
    nvs_close(handle);
}

/* ------------------------------------------------------------------------- */
/* Retry helper                                                              */
/* ------------------------------------------------------------------------- */
static void commissioning_retry_cb(void *arg)
{
    (void)arg;
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_bdb_start_top_level_commissioning(s_retry_mode);
    esp_zigbee_lock_release();
}

static void schedule_commissioning(uint8_t mode)
{
    s_retry_mode = mode;

    if (!s_retry_timer) {
        const esp_timer_create_args_t args = {
            .callback = commissioning_retry_cb,
            .name     = "bdb_retry",
        };
        ESP_ERROR_CHECK(esp_timer_create(&args, &s_retry_timer));
    }

    esp_timer_stop(s_retry_timer);
    esp_timer_start_once(s_retry_timer, 1000 * 1000);
}

static void device_annce_cb(const ezb_zdo_device_annce_req_result_t *result, void *user_ctx)
{
    (void)result;
    (void)user_ctx;
}

static void do_report(void)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zdo_device_annce_req_t req = {.cb = device_annce_cb, .user_ctx = NULL};
    ezb_zdo_device_annce_req(&req);
    meter_force_report();
    esp_zigbee_lock_release();
}

static void do_net_reset(void)
{
#if VEDGA_DEEP_SLEEP
    /* Deep-sleep mode: net_mgr keeps the cycle awake until the leave. */
    net_mgr_reset_network();
#else
    esp_zigbee_lock_acquire(portMAX_DELAY);
    if (ezb_bdb_dev_joined()) {
        ezb_bdb_reset_via_local_action();
    } else {
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
    }
    esp_zigbee_lock_release();
#endif
}

static void do_factory_reset(void)
{
    s_factory_reset = true;
    storage_pause(); /* no persistence between erase and restart */
    meter_erase_nvs();

    esp_zigbee_lock_acquire(portMAX_DELAY);
    if (ezb_bdb_dev_joined()) {
        ezb_bdb_reset_via_local_action();
    }
    esp_zigbee_lock_release();

    status_led_set_mode(LED_MODE_FACTORY_RESET_ARMED);
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
}

static void button_event_handler(button_event_t event)
{
    ctrl_cmd_t cmd;
    switch (event) {
    case BUTTON_EVENT_SHORT_PRESS:
        ESP_LOGI(TAG, "button: report");
        status_led_pulse(0, 48, 48, 100); /* cyan activity pulse */
        cmd = CTRL_REPORT;
        break;
    case BUTTON_EVENT_NETWORK_RESET:
        ESP_LOGI(TAG, "button: network reset");
#if VEDGA_DEEP_SLEEP
        /* The cycle must stay awake until the asynchronous leave completes;
         * otherwise the NIB survives and the next wake rejoins the network. */
        net_mgr_expect_reset();
#endif
        cmd = CTRL_NET_RESET;
        break;
    case BUTTON_EVENT_FACTORY_RESET:
        ESP_LOGI(TAG, "button: factory reset");
        cmd = CTRL_FACTORY_RESET;
        break;
    default:
        return;
    }
    xQueueSend(s_ctrl_queue, &cmd, 0);
}

static void control_task(void *arg)
{
    (void)arg;
    ctrl_cmd_t cmd;
    for (;;) {
        if (xQueueReceive(s_ctrl_queue, &cmd, portMAX_DELAY) == pdTRUE) {
            switch (cmd) {
            case CTRL_REPORT:
                do_report();
                break;
            case CTRL_NET_RESET:
                do_net_reset();
                break;
            case CTRL_FACTORY_RESET:
                do_factory_reset();
                break;
            case CTRL_SAVE_LOCATION:
                location_persist();
                break;
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* ZCL data model                                                            */
/* ------------------------------------------------------------------------- */
static void add_basic_cluster(ezb_af_ep_desc_t ep_desc, uint8_t index)
{
    ezb_zcl_basic_cluster_server_config_t cfg = {
        .zcl_version  = 0x08,
        .power_source = EZB_ZCL_BASIC_POWER_SOURCE_BATTERY,
    };
    ezb_zcl_cluster_desc_t desc = ezb_zcl_basic_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_SERVER);

    ezb_zcl_basic_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, (void *)VEDGA_MANUFACTURER_NAME);
    ezb_zcl_basic_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, (void *)VEDGA_MODEL_IDENTIFIER);
    ezb_zcl_basic_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_BASIC_DATE_CODE_ID, (void *)VEDGA_DATE_CODE);
    ezb_zcl_basic_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_BASIC_SW_BUILD_ID_ID, (void *)VEDGA_SW_BUILD_ID);
    ezb_zcl_basic_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_BASIC_APPLICATION_VERSION_ID, &(uint8_t){VEDGA_APP_VERSION});
    ezb_zcl_basic_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_BASIC_HW_VERSION_ID, &(uint8_t){VEDGA_HW_VERSION});
    ezb_zcl_basic_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_BASIC_LOCATION_DESCRIPTION_ID,
                                        s_location[index % 2]);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));
}

/* The SDK registers the standard Metering and Power Configuration attributes
 * read-only (access 0x01), so reporting can never be configured for them and
 * water_N/battery froze in z2m. Mark them reportable on the cluster descriptor
 * BEFORE the endpoint is registered: after registration the SDK refuses the
 * change (INV_STATE). */
static void cluster_mark_reportable(ezb_zcl_cluster_desc_t desc, uint16_t attr_id)
{
    ezb_zcl_attr_desc_t attr = ezb_zcl_cluster_get_attr_desc(desc, attr_id, EZB_ZCL_STD_MANUF_CODE);
    if (!attr) {
        ESP_LOGW(TAG, "attr 0x%04x not in cluster", attr_id);
        return;
    }
    ezb_zcl_attr_access_t access = ezb_zcl_attr_desc_get_access(attr);
    if (!(access & EZB_ZCL_ATTR_ACCESS_REPORTING)) {
        ezb_zcl_attr_desc_set_access(attr, access | EZB_ZCL_ATTR_ACCESS_REPORTING);
    }
}

static void add_metering_cluster(ezb_af_ep_desc_t ep_desc, uint8_t index)
{
    ezb_zcl_metering_cluster_server_config_t cfg = {
        .current_summation_delivered = meter_total_ml(index),
        .status                      = meter_status_bits(index),
        .unit_of_measure             = 0x05, /* litres */
        .summation_formatting        = 0x03, /* three decimal places (value is in ml) */
        .metering_device_type        = 0x02, /* water */
    };
    ezb_zcl_cluster_desc_t desc = ezb_zcl_metering_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_SERVER);

    uint32_t multiplier    = 1;
    uint32_t divisor       = 1;
    uint8_t  demand_format = 0x00; /* integer litres per hour */
    int32_t  demand        = 0;

    ezb_zcl_metering_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_METERING_MULTIPLIER_ID, &multiplier);
    ezb_zcl_metering_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_METERING_DIVISOR_ID, &divisor);
    ezb_zcl_metering_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_METERING_DEMAND_FORMATTING_ID, &demand_format);
    ezb_zcl_metering_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_METERING_INSTANTANEOUS_DEMAND_ID, &demand);

    cluster_mark_reportable(desc, EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID);
    cluster_mark_reportable(desc, EZB_ZCL_ATTR_METERING_INSTANTANEOUS_DEMAND_ID);
    cluster_mark_reportable(desc, EZB_ZCL_ATTR_METERING_STATUS_ID);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));
}

static void custom_cluster_init(uint8_t ep_id)
{
    (void)ep_id;
    const ezb_zcl_custom_cluster_handlers_t handlers = {
        .cluster_id    = VEDGA_CLUSTER_ID_CUSTOM,
        .cluster_role  = EZB_ZCL_CLUSTER_SERVER,
        .write_attr_cb = meter_write_attr_cb,
    };
    ezb_zcl_custom_cluster_handlers_register(&handlers);
}

static void custom_cluster_deinit(uint8_t ep_id)
{
    (void)ep_id;
}

static void add_custom_cluster(ezb_af_ep_desc_t ep_desc, uint8_t index)
{
    ezb_zcl_custom_cluster_config_t cfg = {
        .cluster_id  = VEDGA_CLUSTER_ID_CUSTOM,
        .init_func   = custom_cluster_init,
        .deinit_func = custom_cluster_deinit,
    };
    ezb_zcl_cluster_desc_t desc = ezb_zcl_custom_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_SERVER);

    uint32_t pulses     = meter_pulse_count(index);
    uint16_t ppl        = meter_pulses_per_liter(index);
    uint16_t lp_restarts = lpc_link_restart_count();
    uint16_t leak_after = meter_leak_after_min(index);
    uint16_t leak_ack   = 0;
    uint16_t flow_win   = meter_flow_window_s(index);
    uint64_t base_ml    = meter_base_ml(index);
    uint8_t  board_type = VEDGA_BOARD_TYPE; /* read-only board variant id */
    uint16_t battery_mv = 0; /* updated by battery.c via ezb_zcl_set_attr_value */
    uint16_t radio_active = 0; /* permille, updated by battery.c from sleep_mgr */
    /* Seed everything from the preloaded snapshot: a read right after join
     * must return real values, not the defaults (pressure.c fills this in
     * during pressure_preload(), before the device is created). */
    const pressure_values_t *pv = pressure_values(index);
    int32_t  press_raw      = pv ? pv->raw_p : 0;
    uint16_t temp_raw       = pv ? pv->raw_t : 0;
    int32_t  press_zero     = pv ? pv->cal_zero : 0;
    int32_t  press_ref      = pv ? pv->cal_ref : 0;
    uint16_t press_ref_mbar = pv ? pv->cal_ref_mbar : 0;
    int16_t  temp_offset    = pv ? pv->temp_offset : 0;
    int16_t  temp_scale     = pv ? pv->temp_scale : 1000;
    uint8_t  sensor_status  = pv ? pv->status : 0;

    struct {
        uint16_t   id;
        uint8_t    type;
        uint8_t    access;
        const void *value;
    } attrs[] = {
        {VEDGA_ATTR_PULSE_COUNT,        EZB_ZCL_ATTR_TYPE_UINT32, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &pulses},
        {VEDGA_ATTR_PULSES_PER_LITER,   EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,     &ppl},
        {VEDGA_ATTR_LP_RESTARTS,        EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &lp_restarts},
        {VEDGA_ATTR_LEAK_AFTER_MINUTES, EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,     &leak_after},
        {VEDGA_ATTR_LEAK_ACK,           EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,     &leak_ack},
        {VEDGA_ATTR_FLOW_WINDOW_S,      EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,     &flow_win},
        {VEDGA_ATTR_BASE_VOLUME_ML,     EZB_ZCL_ATTR_TYPE_UINT48, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,     &base_ml},
        {VEDGA_ATTR_BOARD_TYPE,         EZB_ZCL_ATTR_TYPE_UINT8,  EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &board_type},
        {VEDGA_ATTR_RADIO_ACTIVE,       EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &radio_active},
        {VEDGA_ATTR_BATTERY_MV,         EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &battery_mv},
        {VEDGA_ATTR_PRESSURE_RAW,       EZB_ZCL_ATTR_TYPE_INT32,  EZB_ZCL_ATTR_ACCESS_READ,                               &press_raw},
        {VEDGA_ATTR_TEMP_RAW,           EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ,                               &temp_raw},
        {VEDGA_ATTR_PRESSURE_ZERO_RAW,  EZB_ZCL_ATTR_TYPE_INT32,  EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,   &press_zero},
        {VEDGA_ATTR_PRESSURE_REF_RAW,   EZB_ZCL_ATTR_TYPE_INT32,  EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,   &press_ref},
        {VEDGA_ATTR_PRESSURE_REF_MBAR,  EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,   &press_ref_mbar},
        {VEDGA_ATTR_TEMP_OFFSET,        EZB_ZCL_ATTR_TYPE_INT16,  EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,   &temp_offset},
        {VEDGA_ATTR_SENSOR_STATUS,      EZB_ZCL_ATTR_TYPE_UINT8,  EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &sensor_status},
        {VEDGA_ATTR_TEMP_SCALE,         EZB_ZCL_ATTR_TYPE_INT16,  EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,   &temp_scale},
    };

    for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        /* Registered WITHOUT a manufacturer code (Espressif's official custom
         * cluster pattern): ezbee's attribute lookup only matches these attrs
         * reliably; frames to/from this cluster are sent without a manuf code.
         * The cluster ID itself (0xFC00) stays manufacturer-specific. */
        ezb_err_t err = ezb_zcl_custom_cluster_desc_add_attr(desc, attrs[i].id, attrs[i].type,
                                                             attrs[i].access, attrs[i].value);
        if (err != 0) {
            ESP_LOGE(TAG, "custom attr 0x%04x add failed: 0x%x (ep%u)", attrs[i].id, err, ep_desc);
        }
    }

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));
}

static void add_power_config_cluster(ezb_af_ep_desc_t ep_desc)
{
    ezb_zcl_power_config_cluster_server_config_t cfg = {
        .mains_voltage               = 0xFFFF,
        .mains_voltage_min_threshold = 0,
        .mains_voltage_max_threshold = 0,
    };
    ezb_zcl_cluster_desc_t desc = ezb_zcl_power_config_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_SERVER);

    uint8_t unknown        = 0xFF;
    uint8_t battery_size   = EZB_ZCL_POWER_CONFIG_BATTERY_SIZE_AA;
    uint8_t battery_qty    = 2;
    uint8_t rated_voltage  = 15; /* 1.5 V */
    uint8_t min_threshold  = 20; /* 2.0 V */

    ezb_zcl_power_config_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, &unknown);
    ezb_zcl_power_config_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID,
                                               &unknown);
    ezb_zcl_power_config_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_SIZE_ID, &battery_size);
    ezb_zcl_power_config_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_QUANTITY_ID, &battery_qty);
    ezb_zcl_power_config_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_RATED_VOLTAGE_ID,
                                               &rated_voltage);
    ezb_zcl_power_config_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_MIN_THRESHOLD_ID,
                                               &min_threshold);

    cluster_mark_reportable(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID);
    cluster_mark_reportable(desc, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));
}

static void add_pressure_cluster(ezb_af_ep_desc_t ep_desc, uint8_t index)
{
    ezb_zcl_cluster_desc_t desc = ezb_zcl_pressure_measurement_create_cluster_desc(NULL, EZB_ZCL_CLUSTER_SERVER);

    const pressure_values_t *pv = pressure_values(index);
    int16_t measured = (pv && pv->present) ? pv->mbar : INT16_MIN; /* 0x8000 = invalid */
    int16_t  min_value = 0;         /* 0 kPa */
    int16_t  max_value = 10000;     /* 1000 kPa = 10 bar */
    uint16_t tolerance = 10;        /* 1 kPa */

    ezb_zcl_pressure_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MEASURED_VALUE_ID, &measured);
    ezb_zcl_pressure_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MIN_MEASURED_VALUE_ID, &min_value);
    ezb_zcl_pressure_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MAX_MEASURED_VALUE_ID, &max_value);
    ezb_zcl_pressure_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_TOLERANCE_ID, &tolerance);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));
}

static void add_temperature_cluster(ezb_af_ep_desc_t ep_desc, uint8_t index)
{
    ezb_zcl_cluster_desc_t desc = ezb_zcl_temperature_measurement_create_cluster_desc(NULL, EZB_ZCL_CLUSTER_SERVER);

    const pressure_values_t *pv = pressure_values(index);
    int16_t measured = (pv && pv->present) ? pv->temp : INT16_MIN;
    int16_t  min_value = -4000; /* -40 C */
    int16_t  max_value = 12500; /* +125 C */
    uint16_t tolerance = 50;    /* 0.5 C */

    ezb_zcl_temperature_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID, &measured);
    ezb_zcl_temperature_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MIN_MEASURED_VALUE_ID, &min_value);
    ezb_zcl_temperature_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MAX_MEASURED_VALUE_ID, &max_value);
    ezb_zcl_temperature_measurement_cluster_desc_add_attr(
        desc, EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_TOLERANCE_ID, &tolerance);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));
}

static void add_ota_cluster(ezb_af_ep_desc_t ep_desc)
{
    ezb_zcl_ota_upgrade_cluster_client_config_t cfg = {
        .upgrade_server_id    = EZB_ZCL_OTA_UPGRADE_UPGRADE_SERVER_ID_DEFAULT_VALUE,
        .file_offset          = 0,
        .image_upgrade_status = EZB_ZCL_OTA_UPGRADE_IMAGE_UPGRADE_STATUS_DEFAULT_VALUE,
        .manufacturer_id      = VEDGA_MANUFACTURER_CODE,
        .image_type_id        = VEDGA_OTA_IMAGE_TYPE,
    };
    ezb_zcl_cluster_desc_t desc = ezb_zcl_ota_upgrade_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_CLIENT);
    uint32_t               version       = VEDGA_OTA_FILE_VERSION;
    uint16_t               stack_version = EZB_ZIGBEE_STACK_PRO; /* Zigbee 3.0 runs on Zigbee Pro */

    ezb_zcl_ota_upgrade_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_OTA_UPGRADE_CURRENT_FILE_VERSION_ID, &version);
    ezb_zcl_ota_upgrade_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_OTA_UPGRADE_CURRENT_ZIGBEE_STACK_VERSION_ID,
                                              &stack_version);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));
}

static esp_err_t add_meter_endpoint(ezb_af_device_desc_t dev_desc, uint8_t ep_id, uint8_t index, bool device_services)
{
    ezb_af_ep_config_t ep_cfg = {
        .ep_id              = ep_id,
        .app_profile_id     = EZB_AF_HA_PROFILE_ID,
        .app_device_id      = EZB_ZHA_METER_INTERFACE_DEVICE_ID,
        .app_device_version = 1,
    };
    ezb_af_ep_desc_t ep_desc = ezb_af_create_endpoint_desc(&ep_cfg);

    ESP_LOGD(TAG, "ep %u: basic", ep_id);
    add_basic_cluster(ep_desc, index);
    ESP_LOGD(TAG, "ep %u: identify", ep_id);
    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(
        ep_desc, ezb_zcl_identify_create_cluster_desc(NULL, EZB_ZCL_CLUSTER_SERVER)));
    ESP_LOGD(TAG, "ep %u: metering", ep_id);
    add_metering_cluster(ep_desc, index);
    ESP_LOGD(TAG, "ep %u: custom", ep_id);
    add_custom_cluster(ep_desc, index);
    ESP_LOGD(TAG, "ep %u: pressure", ep_id);
    add_pressure_cluster(ep_desc, index);
    ESP_LOGD(TAG, "ep %u: temperature", ep_id);
    add_temperature_cluster(ep_desc, index);

    if (device_services) {
        ESP_LOGD(TAG, "ep %u: power config", ep_id);
        add_power_config_cluster(ep_desc);
        ESP_LOGD(TAG, "ep %u: ota", ep_id);
        add_ota_cluster(ep_desc);
    }

    ESP_LOGD(TAG, "ep %u: attach", ep_id);
    return ezb_af_device_add_endpoint_desc(dev_desc, ep_desc);
}

static esp_err_t create_device(void)
{
    ezb_af_device_desc_t dev_desc = ezb_af_create_device_desc();

    location_load();

    ESP_LOGD(TAG, "create ep1");
    ESP_RETURN_ON_ERROR(add_meter_endpoint(dev_desc, VEDGA_EP_METER1, 0, true), TAG, "Failed to add endpoint 1");
    ESP_LOGD(TAG, "create ep2");
    ESP_RETURN_ON_ERROR(add_meter_endpoint(dev_desc, VEDGA_EP_METER2, 1, false), TAG, "Failed to add endpoint 2");

    ESP_LOGD(TAG, "register device desc");
    ESP_RETURN_ON_ERROR(ezb_af_device_desc_register(dev_desc), TAG, "Failed to register device");
    ESP_LOGD(TAG, "device desc registered");

    ota_setup(VEDGA_EP_METER1);

    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Zigbee callbacks                                                          */
/* ------------------------------------------------------------------------- */
static void core_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    if (ota_handle_core_action(callback_id, message)) {
        return;
    }

    switch (callback_id) {
    case EZB_ZCL_CORE_SET_ATTR_VALUE_CB_ID: {
        ezb_zcl_set_attr_value_message_t *msg = (ezb_zcl_set_attr_value_message_t *)message;
        if (msg && msg->info.cluster_id == EZB_ZCL_CLUSTER_ID_BASIC &&
            msg->in.attribute.id == EZB_ZCL_ATTR_BASIC_LOCATION_DESCRIPTION_ID) {
            location_save(msg->info.dst_ep, msg->in.attribute.data.value, msg->in.attribute.data.size);
        }
    } break;
    case EZB_ZCL_CORE_DEFAULT_RSP_CB_ID: {
        ezb_zcl_cmd_default_rsp_message_t *rsp = (ezb_zcl_cmd_default_rsp_message_t *)message;
        ESP_LOGD(TAG, "default response: status 0x%02x ep%u cluster 0x%04x", rsp->in.status_code,
                 rsp->info.dst_ep, rsp->info.cluster_id);
    } break;
    default:
        ESP_LOGD(TAG, "ZCL core action: 0x%04lx", (unsigned long)callback_id);
        break;
    }
}

static void setup_reporting(void)
{
    meter_setup_reporting();
    battery_setup_reporting();
}

/* One-shot ReportAttributes of the board info to the coordinator. Sent on
 * every (re)join so z2m gets the board variant without waiting for a poll:
 * the coordinator-side read of the custom cluster is the less reliable path
 * (see AGENTS.md). */
static void report_board_info(void)
{
    const struct {
        uint8_t  ep;
        uint16_t attr;
    } items[] = {
        {VEDGA_EP_METER1, VEDGA_ATTR_BOARD_TYPE},
        {VEDGA_EP_METER1, VEDGA_ATTR_LP_RESTARTS},
        {VEDGA_EP_METER1, VEDGA_ATTR_PULSE_COUNT},
    };

    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        ezb_zcl_cmd_ctrl_t ctrl = {
            .dst_addr   = EZB_ADDRESS_SHORT(0x0000),
            .dst_ep     = 1,
            .src_ep     = items[i].ep,
            .cluster_id = VEDGA_CLUSTER_ID_CUSTOM,
            .manuf_code = EZB_ZCL_STD_MANUF_CODE,
            .fc         = {.direction = 1, .dis_default_rsp = 1},
        };
        ezb_zcl_report_attr_cmd_t req = {
            .cmd_ctrl        = ctrl,
            .payload.attr_id = items[i].attr,
        };
        ezb_err_t err = ezb_zcl_report_attr_cmd_req(&req);
        ESP_LOGI(TAG, "board info report 0x%04x: 0x%x", items[i].attr, err);
    }
}

static bool app_signal_handler(const ezb_app_signal_t *app_signal)
{
    ezb_app_signal_type_t type = ezb_app_signal_get_type(app_signal);

#if VEDGA_DEEP_SLEEP
    /* Deep-sleep cycle: the handler only records the network outcome for the
     * cycle (net_mgr); the stack's commissioning retries are driven by the
     * orchestrator within its timeouts. */
    switch (type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        ezb_nwk_set_rx_on_when_idle(!VEDGA_SLEEPY);
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
        return true;

    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        const ezb_bdb_comm_status_t status =
            *(ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal);
        net_mgr_on_signal(type, status, ezb_bdb_is_factory_new());
        if (status == EZB_BDB_STATUS_SUCCESS && !ezb_bdb_is_factory_new()) {
            sleep_mgr_on_joined();
        }
        return true;
    }

    case EZB_BDB_SIGNAL_STEERING: {
        const ezb_bdb_comm_status_t status =
            *(ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal);
        net_mgr_on_signal(type, status, false);
        if (status == EZB_BDB_STATUS_SUCCESS) {
            sleep_mgr_on_joined();
        }
        return true;
    }

    case EZB_ZDO_SIGNAL_LEAVE:
        net_mgr_on_leave();
        return true;

    case EZB_NWK_SIGNAL_PERMIT_JOIN_STATUS: {
        uint8_t duration = *(uint8_t *)ezb_app_signal_get_params(app_signal);
        ESP_LOGI(TAG, "permit join: %u s", duration);
        return true;
    }

    default:
        ESP_LOGD(TAG, "signal: %s (0x%02x)", ezb_app_signal_to_string(type), type);
        return true;
    }
#else
    switch (type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "initialising Zigbee stack");
        status_led_set_mode(LED_MODE_STEERING);
        /* Apply the sleepy flag BEFORE the stack initialises/re-joins: the NIB
         * restored from NVS carries macRxOnWhenIdle=1, and the MAC capability
         * sent in the association must say "receiver off when idle". If it says
         * "always on", the parent never buffers frames for us and every
         * downstream command (bind/configure/read) times out
         * ("Delivery failed"), while our own reports still get through. */
        ezb_nwk_set_rx_on_when_idle(!VEDGA_SLEEPY);
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
        break;

    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        ezb_bdb_comm_status_t status = *(ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal);
        if (status == EZB_BDB_STATUS_SUCCESS) {
            if (ezb_bdb_is_factory_new()) {
                ESP_LOGI(TAG, "factory new, starting network steering");
                status_led_set_mode(LED_MODE_STEERING);
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
            } else {
                ESP_LOGI(TAG, "reboot, already joined");
                status_led_set_mode(LED_MODE_JOINED);
                setup_reporting();
                report_board_info();
                sleep_mgr_on_joined();
            }
        } else {
            ESP_LOGW(TAG, "start failed (0x%02x), retrying", status);
            schedule_commissioning(EZB_BDB_MODE_INITIALIZATION);
        }
    } break;

    case EZB_BDB_SIGNAL_STEERING: {
        ezb_bdb_comm_status_t status = *(ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal);
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ezb_extpanid_t ext_pan_id;
            ezb_nwk_get_extended_panid(&ext_pan_id);
            ESP_LOGI(TAG, "joined: PAN 0x%04hx (ext 0x%llx), channel %d, short 0x%04hx", ezb_nwk_get_panid(),
                     ext_pan_id.u64, ezb_nwk_get_current_channel(), ezb_nwk_get_short_address());
            status_led_set_mode(LED_MODE_JOINED);
            setup_reporting();
            report_board_info();
            sleep_mgr_on_joined();
        } else {
            ESP_LOGW(TAG, "steering failed (0x%02x), retrying", status);
            status_led_set_mode(LED_MODE_STEERING);
            schedule_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
        }
    } break;

    case EZB_ZDO_SIGNAL_LEAVE: {
        const ezb_zdo_signal_leave_params_t *leave = ezb_app_signal_get_params(app_signal);
        ESP_LOGW(TAG, "left network (type 0x%02x), re-steering", leave->leave_type);
        if (s_factory_reset) {
            /* We are rebooting after a factory reset; keep the red indication
             * and do not re-steer. */
            status_led_set_mode(LED_MODE_FACTORY_RESET_ARMED);
        } else {
            status_led_set_mode(LED_MODE_STEERING);
            schedule_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
        }
    } break;

    case EZB_NWK_SIGNAL_PERMIT_JOIN_STATUS: {
        uint8_t duration = *(uint8_t *)ezb_app_signal_get_params(app_signal);
        ESP_LOGI(TAG, "permit join: %u s", duration);
    } break;

    default:
        ESP_LOGD(TAG, "signal: %s (0x%02x)", ezb_app_signal_to_string(type), type);
        break;
    }

    return true;
#endif /* VEDGA_DEEP_SLEEP */
}

static esp_err_t setup_commissioning(void)
{
    ezb_aps_secur_enable_distributed_security(false);
    ESP_ERROR_CHECK(ezb_bdb_set_primary_channel_set(VEDGA_CHANNEL_MASK_ALL));
    ESP_ERROR_CHECK(ezb_bdb_set_secondary_channel_set(0));
    ESP_ERROR_CHECK(ezb_app_signal_add_handler(app_signal_handler));

    /* Node descriptor manufacturer code (used for manufacturer-specific clusters). */
    ezb_af_node_desc_set_manuf_code(VEDGA_MANUFACTURER_CODE);

    /* Sleepy end device polls the parent (stage 2); stage 1 debug is
     * always-on. */
    ezb_nwk_set_rx_on_when_idle(!VEDGA_SLEEPY);

    return ESP_OK;
}

/** Confirm a freshly OTA-installed image (disable the bootloader rollback). */
static void mark_image_valid(void)
{
    const esp_partition_t *run_part = esp_ota_get_running_partition();
    const bool running_partition_is_ota = run_part && strcmp(run_part->label, "factory") != 0;

#if !VEDGA_OTA_SKIP_MARK_VALID
    if (running_partition_is_ota) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "OTA image marked valid");
    } else {
        ESP_LOGI(TAG, "Running from factory, nothing to mark valid");
    }
#else
    (void)running_partition_is_ota;
    ESP_LOGW(TAG, "OTA mark-valid SKIPPED (VEDGA_OTA_SKIP_MARK_VALID=1)");
#endif
}

static void zigbee_task(void *arg)
{
    (void)arg;

    esp_zigbee_config_t config = VEDGA_DEFAULT_CONFIG();

    ESP_LOGD(TAG, "esp_zigbee_init");
    ESP_ERROR_CHECK(esp_zigbee_init(&config));
    ESP_LOGD(TAG, "setup_commissioning");
    ESP_ERROR_CHECK(setup_commissioning());
    /* Read the sensors and load the calibration BEFORE the clusters are
     * created: their initial attribute values are then the real ones, so the
     * coordinator sees correct data on its very first read. */
    ESP_ERROR_CHECK(pressure_preload());
    ESP_LOGD(TAG, "create_device");
    ESP_ERROR_CHECK(create_device());
    ESP_LOGI(TAG, "device created");

    ezb_zcl_core_action_handler_register(core_action_handler);

    ESP_ERROR_CHECK(meter_start());
    ESP_ERROR_CHECK(battery_start());
    ESP_ERROR_CHECK(pressure_start());
    sleep_mgr_init();
#if CONFIG_ZB_DEBUG_MODE
    /* TEMP diagnostics: surface ezbee internal traces (Verbose). */
    esp_log_level_set("*", ESP_LOG_VERBOSE);
#endif

    ESP_LOGD(TAG, "esp_zigbee_start");
    ESP_ERROR_CHECK(esp_zigbee_start(false));

    /* The Zigbee stack is up; mark the OTA image as valid so the bootloader
     * does not roll it back. A firmware that crashes before this point will
     * be rolled back to the previous slot on the next reset. */
    mark_image_valid();

    esp_zigbee_launch_mainloop();

    esp_zigbee_deinit();
    vTaskDelete(NULL);
}

#if VEDGA_DEEP_SLEEP
/*
 * Deep-sleep mode (task 19): the stack task only creates the ZCL model and
 * starts the stack. There are no periodic application tasks - the wake cycle
 * (wake_mgr) drives the counters, the sensors and the reports.
 */
static void zigbee_task_deep(void *arg)
{
    (void)arg;

    esp_zigbee_config_t config = VEDGA_DEFAULT_CONFIG();

    ESP_ERROR_CHECK(esp_zigbee_init(&config));
    ESP_ERROR_CHECK(setup_commissioning());
    /* Buses + calibration only: the sensors are read by the cycle, in
     * parallel with the stack start (no blocking preload). */
    ESP_ERROR_CHECK(pressure_init());
    ESP_ERROR_CHECK(create_device());
    ezb_zcl_core_action_handler_register(core_action_handler);
    ESP_ERROR_CHECK(esp_zigbee_start(false));
    mark_image_valid();

    net_mgr_stack_started();

    esp_zigbee_launch_mainloop();

    esp_zigbee_deinit();
    vTaskDelete(NULL);
}

void app_zigbee_start_deep(void)
{
    if (xTaskCreate(zigbee_task_deep, "zigbee", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create zigbee task");
        esp_restart();
    }
}
#endif /* VEDGA_DEEP_SLEEP */

#if VEDGA_LED_TEST
/* USB debug console: type "led <mode>" to set a specific LED mode.
 *   led off|boot|steering|joined|receiving|verify|success|error
 *   pct <0-100>
 *
 * On boards whose only console is the native USB Serial/JTAG, stdin is not
 * wired up, so the console talks through the usb_serial_jtag driver. */
#if VEDGA_CONSOLE_USB
static bool s_console_usj_ready;
#endif

static void console_init(void)
{
#if VEDGA_CONSOLE_USB
    usb_serial_jtag_driver_config_t cfg = {
        .rx_buffer_size = 1024,
        .tx_buffer_size = 1024,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        /* ESP_OK: our driver; INVALID_STATE: the console already owns the
         * peripheral — the same driver serves both paths. */
        s_console_usj_ready = true;
    } else {
        printf("console: USJ driver install failed: %s\n", esp_err_to_name(err));
    }
#endif
}

static char *console_getline(char *buf, size_t len)
{
#if VEDGA_CONSOLE_USB
    if (!s_console_usj_ready) {
        vTaskDelay(pdMS_TO_TICKS(500));
        return NULL;
    }
    static size_t pos;
    char c;
    while (usb_serial_jtag_read_bytes(&c, 1, 0) == 1) {
        if (c == '\n' || c == '\r') {
            if (pos == 0) {
                continue; /* ignore empty lines / CRLF */
            }
            buf[pos] = '\0';
            pos = 0;
            return buf;
        }
        if (pos + 1 < len) {
            buf[pos++] = c;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    return NULL;
#else
    (void)len;
    return fgets(buf, sizeof(buf) / sizeof(buf[0]), stdin);
#endif
}

static void led_apply_command(const char *line)
{
    const char *m = line + 4; /* skip "led " */
    led_mode_t  mode;

    if (strcmp(m, "off") == 0) {
        mode = LED_MODE_OFF;
    } else if (strcmp(m, "boot") == 0) {
        mode = LED_MODE_BOOT;
    } else if (strcmp(m, "steering") == 0) {
        mode = LED_MODE_STEERING;
    } else if (strcmp(m, "joined") == 0) {
        mode = LED_MODE_JOINED;
    } else if (strcmp(m, "receiving") == 0) {
        mode = LED_MODE_OTA_RECEIVING;
        status_led_ota_activity(0);
    } else if (strcmp(m, "verify") == 0) {
        mode = LED_MODE_OTA_VERIFY;
    } else if (strcmp(m, "success") == 0) {
        mode = LED_MODE_OTA_SUCCESS;
    } else if (strcmp(m, "error") == 0) {
        mode = LED_MODE_OTA_ERROR;
    } else {
        printf("unknown mode: %s\n", m);
        return;
    }

    status_led_set_mode(mode);
    printf("-> %s\n", m);
}

static void led_test_task(void *arg)
{
    (void)arg;
    char line[64];

    console_init();
    printf("\nLED test console:\n");
    printf("  led off|boot|steering|joined|receiving|verify|success|error\n");
    printf("  bat\n");

    for (;;) {
        if (console_getline(line, sizeof(line)) == NULL) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        char *nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        if (strncmp(line, "led ", 4) == 0) {
            led_apply_command(line);
        } else if (strncmp(line, "bat", 3) == 0) {
            battery_measure_print();
        } else {
            printf("? %s\n", line);
        }
    }
}
#endif

#if VEDGA_LED_STRESS
/* Fires activity pulses right after light-sleep wakes: reproduces the
 * refresh-after-wake pattern that wedged the LED task (see status_led.c).
 * VEDGA_LED_STRESS is debug-only; keep 0 for production images. */
static void led_stress_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(15000)); /* let commissioning settle first */
    ESP_LOGW(TAG, "led stress: 300 pulses / 150 ms");
    for (int i = 0; i < 300; i++) {
        status_led_pulse(0, 48, 48, 100);
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    ESP_LOGW(TAG, "led stress done");
    vTaskDelete(NULL);
}
#endif

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }

    ESP_ERROR_CHECK(meter_init());
    ESP_ERROR_CHECK(battery_init());
    ESP_ERROR_CHECK(status_led_init());
    status_led_set_mode(LED_MODE_BOOT);

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_app_desc_t  *desc    = esp_app_get_description();
    /* Only OTA slots carry an OTA state; reading it from `factory` logs an error. */
    bool     in_ota_slot = running && strcmp(running->label, "factory") != 0;
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (in_ota_slot) {
        esp_ota_get_state_partition(running, &ota_state);
    }
    ESP_LOGI(TAG, "Vedga Smart Meter starting: partition=%s, app=%s v%s, ota_version=0x%08lx, sw=%s, reset_reason=%d, ota_state=%d",
             running ? running->label : "?", desc->project_name, desc->version,
             (unsigned long)VEDGA_OTA_FILE_VERSION, VEDGA_FW_VERSION, esp_reset_reason(), (int)ota_state);

#if VEDGA_LED_TEST
    ESP_LOGI(TAG, "LED test mode (VEDGA_LED_TEST=1)");
    if (xTaskCreate(led_test_task, "led_test", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create led_test task");
    }
#elif VEDGA_DEEP_SLEEP
    /* Deep-sleep cycle (task 19): the button/control tasks keep the gestures
     * working while the device is briefly awake; wake_mgr runs the cycle and
     * ends in deep sleep (never returns). */
    s_ctrl_queue = xQueueCreate(8, sizeof(ctrl_cmd_t));
    if (!s_ctrl_queue) {
        ESP_LOGE(TAG, "Failed to create control queue");
        esp_restart();
    }
    if (xTaskCreate(control_task, "ctrl", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create control task");
        esp_restart();
    }
    ESP_ERROR_CHECK(button_init(button_event_handler));
    status_led_set_mode(LED_MODE_OFF);
    wake_mgr_run();
#else
    s_ctrl_queue = xQueueCreate(8, sizeof(ctrl_cmd_t));
    if (!s_ctrl_queue) {
        ESP_LOGE(TAG, "Failed to create control queue");
        esp_restart();
    }
    if (xTaskCreate(control_task, "ctrl", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create control task");
        esp_restart();
    }
    ESP_ERROR_CHECK(button_init(button_event_handler));

#if VEDGA_LED_STRESS
    if (xTaskCreate(led_stress_task, "led_stress", 2048, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create led_stress task");
    }
#endif

    if (xTaskCreate(zigbee_task, "zigbee", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create zigbee task");
        esp_restart();
    }
#endif
}
