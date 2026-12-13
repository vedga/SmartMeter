#include "app_config.h"
#include "battery.h"
#include "button.h"
#include "lpc_link.h"
#include "meter.h"
#include "net_mgr.h"
#include "ota.h"
#include "pressure.h"
#include "storage.h"
#include "status_led.h"
#include "wake_mgr.h"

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
#include "time_sync.h"

#if VEDGA_LED_TEST && VEDGA_CONSOLE_USB
#include "driver/usb_serial_jtag.h"
#endif

#include "esp_zigbee.h"
#include "ezbee/core.h"

#if defined(CONFIG_VEDGA_BOARD_SUPERMINI) && VEDGA_CONSOLE_USB == 0 && \
    defined(CONFIG_IDF_TARGET_ESP32C6)
#include "hal/usb_serial_jtag_ll.h"
#endif
#include "ezbee/zha.h"
#include "ezbee/zcl/cluster/analog_input_desc.h"
#include "ezbee/zcl/cluster/custom.h"
#include "ezbee/zcl/cluster/metering_desc.h"
#include "ezbee/zcl/cluster/ota_upgrade_desc.h"
#include "ezbee/zcl/cluster/power_config_desc.h"
#include "ezbee/zcl/cluster/time_desc.h"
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


/* ------------------------------------------------------------------------- */
/* Button / device control                                                   */
/* ------------------------------------------------------------------------- */
typedef enum {
    CTRL_FORCE_REPORT, /* BOOT short press: measure + report (never in the Zigbee cb) */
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

static void do_net_reset(void)
{
    /* net_mgr keeps the cycle awake until the asynchronous leave finishes. */
    net_mgr_reset_network();
}

/** BOOT short press: measure + report the current state, without opening the
 *  service window (that is reserved for RESET / power-on). */
static void do_force_report(void)
{
    pressure_collect_now();
    pressure_report_ep(0);
    pressure_report_ep(1);
    esp_zigbee_lock_acquire(portMAX_DELAY);
    meter_force_report();
    esp_zigbee_lock_release();
}

static void do_factory_reset(void)
{
    /* The wake cycle holds while the flag is set (stay_awake_if_needed), so
     * nothing can go to deep sleep in the middle of the reset. */
    s_factory_reset = true;
    storage_pause(); /* no persistence between erase and restart */
    meter_erase_nvs();

    /* The policy (leave? + grace) is pure wake_core logic; the mechanics are
     * the net_mgr leave machinery shared with the network-reset gesture. The
     * wait is essential: a flat 2-s delay let the restart overtake the
     * leave/persistence, the device booted still knowing its network and
     * rejoined without permit-join (07.12, bench). The bound covers the
     * force-removed case too, where the leave is never answered. */
    esp_zigbee_lock_acquire(portMAX_DELAY);
    const bool joined = ezb_bdb_dev_joined();
    esp_zigbee_lock_release();
    const wake_factory_plan_t plan = wake_core_factory_reset_plan(joined);

    status_led_set_mode(LED_MODE_FACTORY_RESET_ARMED);

    if (plan.leave) {
        net_mgr_expect_reset();
        net_mgr_reset_network();
        while (net_mgr_reset_pending()) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    esp_restart();
}

/** True while a factory reset is in flight (the wake cycle holds for it). */
bool app_factory_reset_in_flight(void)
{
    return s_factory_reset;
}

static void button_event_handler(button_event_t event)
{
    ctrl_cmd_t cmd;
    switch (event) {
    case BUTTON_EVENT_SHORT_PRESS:
        ESP_LOGI(TAG, "button: force report");
        status_led_pulse(0, 48, 48, 100); /* cyan activity pulse */
        cmd = CTRL_FORCE_REPORT;
        break;
    case BUTTON_EVENT_NETWORK_RESET:
        ESP_LOGI(TAG, "button: network reset");
        /* The cycle must stay awake until the asynchronous leave completes;
         * otherwise the NIB survives and the next wake rejoins the network. */
        net_mgr_expect_reset();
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
            case CTRL_FORCE_REPORT:
                do_force_report();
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

    uint32_t multiplier = 1;
    uint32_t divisor    = 1;

    ezb_zcl_metering_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_METERING_MULTIPLIER_ID, &multiplier);
    ezb_zcl_metering_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_METERING_DIVISOR_ID, &divisor);

    cluster_mark_reportable(desc, EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID);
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

    uint32_t pulses       = meter_pulse_count(index);
    uint32_t ml_per_pulse = meter_ml_per_pulse(index);
    uint16_t battery_mv   = 0; /* updated by battery.c via ezb_zcl_set_attr_value */
    /* Seed everything from the preloaded snapshot: a read right after join
     * must return real values, not the defaults (pressure.c fills this in
     * by pressure_init(), before the device is created). */
    const pressure_values_t *pv = pressure_values(index);

    /* Write-only calibration actions are seeded with the values a fresh read
     * would produce: after the device captures its own point, the reported
     * value equals what the operator entered. */
    uint64_t set_current_ml = meter_total_ml(index);
    uint16_t pressure_set_mbar = (pv && pv->present) ? (uint16_t)pv->mbar : 0;
    int16_t  temp_set_point    = pv ? pv->temp : 0;

    struct {
        uint16_t   id;
        uint8_t    type;
        uint8_t    access;
        const void *value;
    } attrs[] = {
        {VEDGA_ATTR_PULSE_COUNT,    EZB_ZCL_ATTR_TYPE_UINT32, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &pulses},
        {VEDGA_ATTR_ML_PER_PULSE,   EZB_ZCL_ATTR_TYPE_UINT32, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE,     &ml_per_pulse},
        {VEDGA_ATTR_SET_CURRENT_ML, EZB_ZCL_ATTR_TYPE_UINT48, EZB_ZCL_ATTR_ACCESS_WRITE,                                &set_current_ml},
        {VEDGA_ATTR_BATTERY_MV,     EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &battery_mv},
        {VEDGA_ATTR_PRESSURE_SET_MBAR, EZB_ZCL_ATTR_TYPE_UINT16, EZB_ZCL_ATTR_ACCESS_WRITE, &pressure_set_mbar},
        {VEDGA_ATTR_TEMP_SET_POINT,    EZB_ZCL_ATTR_TYPE_INT16,  EZB_ZCL_ATTR_ACCESS_WRITE, &temp_set_point},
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

    /* Device-wide diagnostics live on EP1 only: the LP safety net restarted
     * the counter (bit0). */
    if (index == 0) {
        uint8_t device_status = (lpc_link_restart_count() != 0) ? 0x01 : 0x00;
        ezb_err_t err = ezb_zcl_custom_cluster_desc_add_attr(desc, VEDGA_ATTR_DEVICE_STATUS,
                                                             EZB_ZCL_ATTR_TYPE_UINT8,
                                                             EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING,
                                                             &device_status);
        if (err != 0) {
            ESP_LOGE(TAG, "custom attr 0x%04x add failed: 0x%x (ep%u)", VEDGA_ATTR_DEVICE_STATUS, err, ep_desc);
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

/**
 * ZCL Time cluster (0x000A, task 25): server = the standard attributes a
 * client reads (Time, TimeStatus, TimeZone/DST rule, LocalTime, LastSetTime),
 * client = the hourly pull of the coordinator's clock. The values are seeded
 * from the RTC state, so a read right after the join returns the real clock
 * (0xFFFFFFFF = not synced yet). LocalTime and TimeStatus are marked
 * reportable (the explicit report of the wake cycle, WAKE_GROUP_TIME).
 */
static void add_time_cluster(ezb_af_ep_desc_t ep_desc)
{
    time_sync_values_t v;
    time_sync_values(&v);

    const ezb_zcl_time_cluster_server_config_t cfg = {
        .time        = v.utc_s,
        .time_status = v.status,
    };
    ezb_zcl_cluster_desc_t desc = ezb_zcl_time_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_SERVER);

    /* StandardTime = Time + TimeZone; LocalTime is the synced local offset
     * applied (kept by the interface/report path, see time_sync.c). */
    int32_t  zone          = v.zone_s;
    uint32_t dst_start     = v.dst_start;
    uint32_t dst_end       = v.dst_end;
    int32_t  dst_shift     = v.dst_shift;
    uint32_t standard_time = v.utc_s + (uint32_t)v.zone_s;
    uint32_t local_time    = v.local_s;
    uint32_t last_set      = v.last_set_s;

    /* Optional attributes: the return codes are the E1 evidence (which of
     * them the lib already registers itself). */
    const struct {
        uint16_t    id;
        const char *name;
        const void *value;
    } attrs[] = {
        {EZB_ZCL_ATTR_TIME_TIME_ZONE_ID,     "TimeZone",    &zone},
        {EZB_ZCL_ATTR_TIME_DST_START_ID,     "DstStart",    &dst_start},
        {EZB_ZCL_ATTR_TIME_DST_END_ID,       "DstEnd",      &dst_end},
        {EZB_ZCL_ATTR_TIME_DST_SHIFT_ID,     "DstShift",    &dst_shift},
        {EZB_ZCL_ATTR_TIME_STANDARD_TIME_ID, "StandardTime", &standard_time},
        {EZB_ZCL_ATTR_TIME_LOCAL_TIME_ID,    "LocalTime",   &local_time},
        {EZB_ZCL_ATTR_TIME_LAST_SET_TIME_ID, "LastSetTime", &last_set},
    };

    char results[sizeof(attrs) / sizeof(attrs[0]) * 25 + 1];
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        const ezb_err_t arc = ezb_zcl_time_cluster_desc_add_attr(desc, attrs[i].id,
                                                                 attrs[i].value);
        /* pos is clamped: a wide error code could otherwise overflow the
         * buffer on the next iteration (sizeof - pos underflows). */
        if (pos < sizeof(results) - 1) {
            pos += snprintf(results + pos, sizeof(results) - pos, " %s=0x%x", attrs[i].name, arc);
        }
    }
    ESP_LOGI(TAG, "time cluster attrs add:%s (0 = added, non-zero = already present/rejected)",
             results);

    cluster_mark_reportable(desc, EZB_ZCL_ATTR_TIME_LOCAL_TIME_ID);
    cluster_mark_reportable(desc, EZB_ZCL_ATTR_TIME_TIME_STATUS_ID);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, desc));

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(
        ep_desc, ezb_zcl_time_create_cluster_desc(NULL, EZB_ZCL_CLUSTER_CLIENT)));
}

/**
 * Analog Input (Basic) cluster (0x000C, task 26): the standard diagnostics
 * of the channel's pressure sensor - Reliability (NoSensor/OpenLoop/
 * UnreliableOther), StatusFlags (Fault/OutOfService), OutOfService - plus
 * PresentValue in kPa (NaN while the reading is unreliable). Kept ALONGSIDE
 * Pressure Measurement (0x0403), which stays the native pressure point for
 * generic gateways. Seed values come from the sensor snapshot (NaN +
 * NoSensor while the sensor is absent).
 */
static void add_analog_input_cluster(ezb_af_ep_desc_t ep_desc, uint8_t index)
{
    const pressure_values_t *pv = pressure_values(index);
    float   present_kpa;
    uint8_t reliability, status_flags;
    bool    out_of_service;
    wake_core_analog_input(pv ? pv->status : 0, pv ? pv->mbar : 0, &present_kpa, &reliability,
                           &status_flags, &out_of_service);

    const ezb_zcl_analog_input_cluster_server_config_t cfg = {
        .out_of_service = out_of_service,
        .present_value  = present_kpa,
        .status_flags   = status_flags,
    };
    ezb_zcl_cluster_desc_t desc = ezb_zcl_analog_input_create_cluster_desc(&cfg,
                                                                           EZB_ZCL_CLUSTER_SERVER);

    /* Optional attributes: the return codes show what the lib registers
     * itself. EngineeringUnits is expected to be kilopascals (0x0103) - to
     * be confirmed on the bench. */
    uint8_t  reliability_seed = reliability;
    float    fmin             = 0.0f;
    float    fmax             = 1000.0f; /* 10 bar, as in Pressure Measurement */
    uint16_t units            = 0x0103;  /* kilopascals (ZCL EngineeringUnits) */
    uint32_t app_type         = EZB_ZCL_ANALOG_INPUT_APPLICATION_TYPE_PRESSURE;

    const struct {
        uint16_t    id;
        const char *name;
        const void *value;
    } attrs[] = {
        {EZB_ZCL_ATTR_ANALOG_INPUT_RELIABILITY_ID,       "Reliability",      &reliability_seed},
        {EZB_ZCL_ATTR_ANALOG_INPUT_MIN_PRESENT_VALUE_ID, "MinPresentValue",  &fmin},
        {EZB_ZCL_ATTR_ANALOG_INPUT_MAX_PRESENT_VALUE_ID, "MaxPresentValue",  &fmax},
        {EZB_ZCL_ATTR_ANALOG_INPUT_ENGINEERING_UNITS_ID, "EngineeringUnits", &units},
        {EZB_ZCL_ATTR_ANALOG_INPUT_APPLICATION_TYPE_ID,  "ApplicationType",  &app_type},
    };

    char results[sizeof(attrs) / sizeof(attrs[0]) * 29 + 1];
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        const ezb_err_t arc = ezb_zcl_analog_input_cluster_desc_add_attr(desc, attrs[i].id,
                                                                         attrs[i].value);
        if (pos < sizeof(results) - 1) {
            pos += snprintf(results + pos, sizeof(results) - pos, " %s=0x%x", attrs[i].name, arc);
        }
    }
    ESP_LOGI(TAG, "analog input attrs add:%s (0 = added, non-zero = already present/rejected)",
             results);

    cluster_mark_reportable(desc, EZB_ZCL_ATTR_ANALOG_INPUT_PRESENT_VALUE_ID);
    cluster_mark_reportable(desc, EZB_ZCL_ATTR_ANALOG_INPUT_STATUS_FLAGS_ID);
    cluster_mark_reportable(desc, EZB_ZCL_ATTR_ANALOG_INPUT_RELIABILITY_ID);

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
    ESP_LOGD(TAG, "ep %u: analog input", ep_id);
    add_analog_input_cluster(ep_desc, index);

    if (device_services) {
        ESP_LOGD(TAG, "ep %u: power config", ep_id);
        add_power_config_cluster(ep_desc);
        ESP_LOGD(TAG, "ep %u: ota", ep_id);
        add_ota_cluster(ep_desc);
        ESP_LOGD(TAG, "ep %u: time", ep_id);
        add_time_cluster(ep_desc);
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
    /* The Time interface must be registered after the cluster is created
     * (ezbee: the interface is looked up per endpoint instance). */
    time_sync_interface_register();

    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Zigbee callbacks                                                          */
/* ------------------------------------------------------------------------- */
static void core_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    if (time_sync_handle_core_action(callback_id, message)) {
        return;
    }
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

static bool app_signal_handler(const ezb_app_signal_t *app_signal)
{
    ezb_app_signal_type_t type = ezb_app_signal_get_type(app_signal);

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
            net_mgr_on_joined();
        }
        return true;
    }

    case EZB_BDB_SIGNAL_STEERING: {
        const ezb_bdb_comm_status_t status =
            *(ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal);
        net_mgr_on_signal(type, status, false);
        if (status == EZB_BDB_STATUS_SUCCESS) {
            net_mgr_on_joined();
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

/** Confirm a freshly OTA-installed image (disable the bootloader rollback).
 *  The logic (state read-back, otadata repair, per-cycle retry) lives in
 *  ota_confirm_image(); the wake cycle calls it too. */
static void mark_image_valid(void)
{
    (void)ota_confirm_image();
}

/*
 * The stack task only creates the ZCL model and starts the stack. There are
 * no periodic application tasks: the wake cycle (wake_mgr) drives the
 * counters, the sensors and the reports.
 */
static void zigbee_task(void *arg)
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
    if (xTaskCreate(zigbee_task, "zigbee", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create zigbee task");
        esp_restart();
    }
}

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

#if defined(CONFIG_VEDGA_BOARD_SUPERMINI) && VEDGA_CONSOLE_USB == 0 && \
    defined(CONFIG_IDF_TARGET_ESP32C6)
/** Release build of the Super Mini: power down the USB Serial/JTAG PHY pad.
 *  The ROM leaves the pad enabled at boot even when the console is off, and an
 *  enabled pad keeps the CDC download-mode trap alive (any host asserting
 *  DTR/RTS on the port drops the chip into download mode) and draws power in
 *  every awake window. Boot-mode flashing is unaffected — the ROM re-enables
 *  USB itself when it enters download mode. (Task 21; bench experiment E1
 *  verifies the board disappears from lsusb.) */
static void usb_release_power_down(void)
{
    usb_serial_jtag_ll_phy_enable_pad(false);
}
#endif

void app_main(void)
{
#if defined(CONFIG_VEDGA_BOARD_SUPERMINI) && VEDGA_CONSOLE_USB == 0 && \
    defined(CONFIG_IDF_TARGET_ESP32C6)
    usb_release_power_down();
#endif

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }

    /* Classify this boot before anything RTC-resident is used: the first boot
     * of a new firmware image may arrive as a deep-sleep wake (the OTA reboot
     * can lose the race against the wake cycle's deep sleep), and the RTC
     * memory then holds the previous image's layout. */
    ota_boot_state_init();
    const bool fw_changed = ota_image_first_boot();

    ESP_ERROR_CHECK(meter_init(fw_changed));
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
#else
    /* The button/control tasks keep the gestures working while the device is
     * briefly awake; wake_mgr runs the cycle and ends in deep sleep (never
     * returns). */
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
    wake_mgr_run(fw_changed);
#endif
}
