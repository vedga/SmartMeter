#include "pressure.h"

#include "app_config.h"
#include "esp_check.h"
#include "esp_rtc_time.h"

#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "storage.h"
#include "soc/clk_tree_defs.h"
#include <stdio.h>

#include "esp_zigbee.h"
#include "ezbee/zcl/cluster/pressure_measurement_desc.h"
#include "ezbee/zcl/cluster/temperature_measurement_desc.h"
#include "ezbee/zcl/zcl_reporting.h"

static const char *TAG = "pressure";

/* JHM1200: same fixed address on both modules -> one bus per pipe. */
#define SENSOR_I2C_ADDR      0x78
#define SENSOR_READ_PERIOD   VEDGA_PRESSURE_PERIOD_S /* seconds */
#define SENSOR_I2C_HZ        100000

/* Command: start a conversion; the status byte's bit5 is "busy". */
#define SENSOR_CMD_CONVERT   0xAC
#define SENSOR_BUSY_BIT      0x20

/* Default mapping from the manufacturer's example for the 0..1 MPa (10 bar)
 * module: pressure_Pa = raw/2^24 * (CAL_H - CAL_L) + CAL_L with
 * CAL_L = -125000 Pa, CAL_H = 1125000 Pa. Expressed as our two-point form:
 *   raw 0x199999 (10% of scale) = 0 bar, raw 0xFFFFFF = 11.25 bar.
 * Replaced by the on-site two-point calibration. */
#define CAL_ZERO_RAW_DEFAULT 0x00199999
#define CAL_REF_RAW_DEFAULT  0x00FFFFFF
#define CAL_REF_MBAR_DEFAULT 11250 /* 0.001 bar units = 11.25 bar */

/* Temperature: the factory formula T = raw/2^16 * 190 - 40 gives ~77 C at room
 * temperature on these modules, so it needs a linear correction. Defaults are
 * an empirical fit for the KY-3V3/JHM1200 family (raw/2^16 * -226.8 + 157.8),
 * expressed as scale/offset on the factory formula. Verify with a reference
 * thermometer and adjust TempScale/TempOffset over Zigbee. */
#define TEMP_SCALE_DEFAULT  (-1194) /* per-mille */
#define TEMP_OFFSET_DEFAULT 11006   /* 0.01 C */

typedef struct {
    uint8_t ep;   /* Zigbee endpoint (1 = cold, 2 = hot) */
    i2c_port_num_t port;
    int         sda;
    int         scl;
    const char *name;
    const char *bus_name;

    i2c_master_bus_handle_t bus;
    i2c_master_dev_handle_t dev;

    bool    present;    /* sensor answered on the bus (dynamic, hot-plug) */
    uint8_t status;     /* VEDGA_SENSOR_* bits */
    uint8_t fail_count; /* consecutive read failures while present */


    int32_t raw_p; /* last raw 24-bit pressure */
    uint16_t raw_t; /* last raw temperature (unsigned per datasheet) */

    /* Two-point calibration: mbar = (raw - zero) * ref_mbar / (ref - zero) */
    int32_t  cal_zero;
    int32_t  cal_ref;
    uint16_t cal_ref_mbar;
    int16_t  temp_offset; /* 0.01 C */
    int16_t  temp_scale;  /* per-mille, applied to the base conversion */

    bool published_invalid;
    bool logged_raw; /* one-time dump of the first frame (bench diagnostics) */

    pressure_values_t snap; /* public snapshot (seeded into the clusters) */

    /* Explicit report policy (device-initiated; no dependency on the
     * coordinator's Configure Reporting / reporting destination). */
    int16_t  rep_mbar;
    int16_t  rep_temp;
    uint8_t  rep_status;
    int64_t  rep_last_us;
} sensor_t;

/* Factory formula (0.01 C) + linear calibration (scale in per-mille). */
static int16_t temp_from_raw(const sensor_t *s);
static void    snapshot_update(sensor_t *s, bool present);
static void    sensor_report_policy(sensor_t *s, int16_t mbar, int16_t temp);
static void    sensor_report_status_if_changed(sensor_t *s);

/* Cold line: LP-I2C (the ONLY port whose pins are fixed in silicon: 6/7).
 * Hot line: HP-I2C (any pins, via the GPIO matrix). */
/* Calibration writes arrive in the Zigbee callback: only mark them here, the
 * NVS write is done by our own task (never in the callback). */
static TaskHandle_t     s_task;
static volatile bool    s_cal_dirty[2];

static sensor_t s_sensors[2] = {
    {.ep = VEDGA_EP_METER1, .port = LP_I2C_NUM_0, .sda = 6,  .scl = 7,  .name = "cold", .bus_name = "LP-I2C"},
    {.ep = VEDGA_EP_METER2, .port = I2C_NUM_0,    .sda = 18, .scl = 19, .name = "hot",  .bus_name = "HP-I2C"},
};

/* ------------------------------------------------------------------------- */
/* Calibration (NVS)                                                          */
/* ------------------------------------------------------------------------- */
static const char *key_prefix(int index)
{
    return index == 0 ? "p1" : "p2";
}

static void cal_load(sensor_t *s, int index)
{
    s->cal_zero     = CAL_ZERO_RAW_DEFAULT;
    s->cal_ref      = CAL_REF_RAW_DEFAULT;
    s->cal_ref_mbar = CAL_REF_MBAR_DEFAULT;
    s->temp_offset  = TEMP_OFFSET_DEFAULT;
    s->temp_scale   = TEMP_SCALE_DEFAULT;

    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    char key[16];
    const char *p = key_prefix(index);
    int32_t i32 = 0;
    uint16_t u16 = 0;
    int16_t i16 = 0;

    snprintf(key, sizeof(key), "%s_zero", p);
    if (nvs_get_i32(handle, key, &i32) == ESP_OK) {
        s->cal_zero = i32;
    }
    snprintf(key, sizeof(key), "%s_refraw", p);
    if (nvs_get_i32(handle, key, &i32) == ESP_OK) {
        s->cal_ref = i32;
    }
    snprintf(key, sizeof(key), "%s_refmbar", p);
    if (nvs_get_u16(handle, key, &u16) == ESP_OK && u16 > 0) {
        s->cal_ref_mbar = u16;
    }
    snprintf(key, sizeof(key), "%s_toff", p);
    if (nvs_get_i16(handle, key, &i16) == ESP_OK) {
        s->temp_offset = i16;
    }
    snprintf(key, sizeof(key), "%s_tscl", p);
    if (nvs_get_i16(handle, key, &i16) == ESP_OK && i16 != 0) {
        s->temp_scale = i16;
    }
    nvs_close(handle);
}

static void cal_store(sensor_t *s, int index)
{
    nvs_handle_t handle;
    if (nvs_open("vedga", NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    char key[16];
    const char *p = key_prefix(index);

    snprintf(key, sizeof(key), "%s_zero", p);
    nvs_set_i32(handle, key, s->cal_zero);
    snprintf(key, sizeof(key), "%s_refraw", p);
    nvs_set_i32(handle, key, s->cal_ref);
    snprintf(key, sizeof(key), "%s_refmbar", p);
    nvs_set_u16(handle, key, s->cal_ref_mbar);
    snprintf(key, sizeof(key), "%s_toff", p);
    nvs_set_i16(handle, key, s->temp_offset);
    snprintf(key, sizeof(key), "%s_tscl", p);
    nvs_set_i16(handle, key, s->temp_scale);
    nvs_commit(handle);
    nvs_close(handle);
}

/* Persists calibration changes requested from the Zigbee callback. Runs in the
 * pressure task context only. */
static void pressure_persist_dirty(void)
{
    if (storage_is_paused()) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (!s_cal_dirty[i]) {
            continue;
        }
        s_cal_dirty[i] = false;
        sensor_t *s = &s_sensors[i];
        cal_store(s, i);
        ESP_LOGI(TAG, "%s sensor: calibration saved zero=%ld ref=%ld refmbar=%u toff=%d", s->name,
                 (long)s->cal_zero, (long)s->cal_ref, s->cal_ref_mbar, s->temp_offset);
    }
}

/* ------------------------------------------------------------------------- */
/* Zigbee publishing                                                          */
/* ------------------------------------------------------------------------- */
static void publish_attr(uint8_t ep, uint16_t cluster, uint16_t attr, const void *value)
{
    ezb_zcl_set_attr_value(ep, cluster, EZB_ZCL_CLUSTER_SERVER, attr, EZB_ZCL_STD_MANUF_CODE, value, false);
}

static void publish_custom(uint8_t ep, uint16_t attr, const void *value)
{
    ezb_zcl_set_attr_value(ep, VEDGA_CLUSTER_ID_CUSTOM, EZB_ZCL_CLUSTER_SERVER, attr, EZB_ZCL_STD_MANUF_CODE,
                           value, false);
}

/* Marks the sensor as invalid for the coordinator (ZCL "invalid value"). */
static void publish_invalid(sensor_t *s)
{
    if (s->published_invalid) {
        return;
    }
    int16_t invalid = INT16_MIN; /* 0x8000 per ZCL */
    esp_zigbee_lock_acquire(portMAX_DELAY);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_PRESSURE_MEASUREMENT,
                 EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MEASURED_VALUE_ID, &invalid);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT,
                 EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID, &invalid);
    publish_custom(s->ep, VEDGA_ATTR_SENSOR_STATUS, &s->status);
    if (!VEDGA_DEEP_SLEEP) {
        /* In the deep-sleep mode the wake cycle decides what to report. */
        sensor_report_status_if_changed(s);
    }
    esp_zigbee_lock_release();
    s->published_invalid = true;
}

/* ------------------------------------------------------------------------- */
/* Sensor protocol                                                            */
/* ------------------------------------------------------------------------- */
/* Reads 6 bytes: status, 24-bit pressure (MSB first), 16-bit temperature. */
static esp_err_t sensor_read(sensor_t *s)
{
    if (!s->dev) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t cmd = SENSOR_CMD_CONVERT;
    esp_err_t err = i2c_master_transmit(s->dev, &cmd, 1, 50);
    if (err != ESP_OK) {
        return err; /* NACK -> sensor absent or unplugged */
    }
    vTaskDelay(pdMS_TO_TICKS(8)); /* conversion time (datasheet: >= 8 ms) */

    /* Poll the BUSY bit by reading ONE status byte: while the conversion runs
     * the sensor does not serve the 6-byte payload (reading it times out). */
    uint8_t status = 0;
    uint8_t seen[6] = {0};
    int     nseen   = 0;
    bool    ready   = false;
    for (int attempt = 0; attempt < 100; attempt++) {
        err = i2c_master_receive(s->dev, &status, 1, 50);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s status read failed: %s", s->name, esp_err_to_name(err));
            return err;
        }
        if (nseen < (int)sizeof(seen)) {
            seen[nseen++] = status;
        }
        if ((status & SENSOR_BUSY_BIT) == 0) {
            ready = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!ready) {
        ESP_LOGW(TAG, "%s busy poll: %02x %02x %02x %02x %02x %02x", s->name,
                 seen[0], seen[1], seen[2], seen[3], seen[4], seen[5]);
        /* Diagnostic: try the payload anyway to see what the device serves. */
        uint8_t frame[6] = {0};
        esp_err_t ferr   = i2c_master_receive(s->dev, frame, sizeof(frame), 50);
        ESP_LOGW(TAG, "%s payload probe: err=%s bytes=%02x %02x %02x %02x %02x %02x", s->name,
                 esp_err_to_name(ferr), frame[0], frame[1], frame[2], frame[3], frame[4], frame[5]);
        return ESP_ERR_TIMEOUT;
    }

    uint8_t buf[6] = {0};
    err = i2c_master_receive(s->dev, buf, sizeof(buf), 50);
    if (err != ESP_OK) {
        return err;
    }
    s->raw_p = ((int32_t)buf[1] << 16) | ((int32_t)buf[2] << 8) | (int32_t)buf[3];
    s->raw_t = (uint16_t)(((uint16_t)buf[4] << 8) | (uint16_t)buf[5]);
    if (!s->logged_raw) {
        s->logged_raw = true;
        ESP_LOGI(TAG, "%s sensor first frame: %02x %02x %02x %02x %02x %02x -> raw_p=%ld raw_t=%u", s->name,
                 buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], (long)s->raw_p, (unsigned)s->raw_t);
    }
    return ESP_OK;
}

static int16_t raw_to_pressure_mbar(const sensor_t *s)
{
    int32_t span = s->cal_ref - s->cal_zero;
    if (span == 0) {
        return 0;
    }
    int64_t mbar = ((int64_t)(s->raw_p - s->cal_zero) * (int64_t)s->cal_ref_mbar) / (int64_t)span;
    if (mbar > INT16_MAX) {
        mbar = INT16_MAX;
    } else if (mbar < INT16_MIN) {
        mbar = INT16_MIN;
    }
    return (int16_t)mbar;
}

static bool sensor_probe(sensor_t *s)
{
    if (!s->bus) {
        return false;
    }
    esp_err_t err = i2c_master_probe(s->bus, SENSOR_I2C_ADDR, 50);
    if (err != ESP_OK) {
        /*
         * The bus reset matters: a failed/timeouted transaction leaves the
         * driver queue busy, and from then on EVERY operation returns
         * ESP_ERR_INVALID_STATE ("ready queue full") - that is how a channel
         * used to die permanently after its bus floated during light sleep.
         */
        i2c_master_bus_reset(s->bus);
        return false;
    }
    return true;
}

static int16_t temp_from_raw(const sensor_t *s)
{
    int32_t temp = ((int32_t)s->raw_t * 19000) / 65536 - 4000;
    temp = (temp * s->temp_scale) / 1000 + s->temp_offset;
    if (temp > INT16_MAX) {
        temp = INT16_MAX;
    } else if (temp < INT16_MIN) {
        temp = INT16_MIN;
    }
    return (int16_t)temp;
}

/* Sends a ZCL Report Attributes for one attribute to the coordinator. The
 * value is taken from the attribute table (already updated). */
static void send_attr_report(uint8_t ep, uint16_t cluster, uint16_t attr)
{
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

/* Report on change (>=0.5 kPa / >=0.2 C / status) and at least once an hour.
 * Uses an explicit Report Attributes command, so it does not depend on the
 * reporting table entry the coordinator creates via Configure Reporting
 * (that entry has no destination after a reboot and silently drops frames). */
static void sensor_report_policy(sensor_t *s, int16_t mbar, int16_t temp)
{
    if (!ezb_bdb_dev_joined()) {
        return; /* not joined yet: keep the state stale so the next sample reports */
    }
    int64_t now = esp_timer_get_time();
    bool changed = abs((int)mbar - (int)s->rep_mbar) >= 5 ||
                   abs((int)temp - (int)s->rep_temp) >= 20 ||
                   s->rep_status != s->status;
    bool due     = (now - s->rep_last_us) >= 3600LL * 1000 * 1000;

    if (!changed && !due) {
        return;
    }
    s->rep_mbar    = mbar;
    s->rep_temp    = temp;
    s->rep_status  = s->status;
    s->rep_last_us = now;

    send_attr_report(s->ep, EZB_ZCL_CLUSTER_ID_PRESSURE_MEASUREMENT,
                     EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MEASURED_VALUE_ID);
    send_attr_report(s->ep, EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT,
                     EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID);
    send_attr_report(s->ep, VEDGA_CLUSTER_ID_CUSTOM, VEDGA_ATTR_SENSOR_STATUS);
}

/* Presence can change while the sensor is absent (no pressure sample); report
 * the status attribute alone so z2m still sees connect/disconnect events. */
static void sensor_report_status_if_changed(sensor_t *s)
{
    if (s->rep_status == s->status) {
        return;
    }
    s->rep_status = s->status;
    send_attr_report(s->ep, VEDGA_CLUSTER_ID_CUSTOM, VEDGA_ATTR_SENSOR_STATUS);
}

static void sensor_poll(sensor_t *s)
{
    /* Presence is checked every cycle: sensors may be connected or removed
     * while the device is running (no pin is latched at boot). */
    if (!s->present) {
        if (!sensor_probe(s)) {
            publish_invalid(s);
            return;
        }
        s->present = true;
        ESP_LOGI(TAG, "%s sensor (EP%d) connected", s->name, s->ep);
    }

    esp_err_t err = sensor_read(s);
    if (err != ESP_OK) {
        s->status |= VEDGA_SENSOR_READ_ERR;
        ESP_LOGW(TAG, "%s sensor read failed: %s", s->name, esp_err_to_name(err));
        publish_invalid(s);
        /*
         * Reset the bus on EVERY failed transaction: a timeout (e.g. the
         * sensor lost its bus bias during light sleep) leaves the operation
         * stuck in the driver queue, and all later operations would fail with
         * ESP_ERR_INVALID_STATE ("ready queue full") - resetting only once, on
         * the transition to absent, was not enough and the channel stayed dead
         * forever. After the reset the periodic probe brings the sensor back.
         */
        i2c_master_bus_reset(s->bus);
        /* Three failures in a row = the sensor was removed (or the wiring
         * broke); the periodic probe above then takes over. */
        if (++s->fail_count >= 3) {
            s->present           = false;
            s->fail_count        = 0;
            s->status            = VEDGA_SENSOR_READ_ERR;
            s->published_invalid = false; /* republish the updated status */
            ESP_LOGW(TAG, "%s sensor (EP%d) disconnected", s->name, s->ep);
        }
        return;
    }

    s->present           = true;
    s->fail_count        = 0;
    s->status            = VEDGA_SENSOR_PRESENT;
    s->published_invalid = false;

    int16_t mbar = raw_to_pressure_mbar(s);
    int16_t temp = temp_from_raw(s);
    snapshot_update(s, true);

    esp_zigbee_lock_acquire(portMAX_DELAY);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_PRESSURE_MEASUREMENT,
                 EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MEASURED_VALUE_ID, &mbar);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT,
                 EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID, &temp);
    publish_custom(s->ep, VEDGA_ATTR_PRESSURE_RAW, &s->raw_p);
    publish_custom(s->ep, VEDGA_ATTR_TEMP_RAW, &s->raw_t);
    publish_custom(s->ep, VEDGA_ATTR_SENSOR_STATUS, &s->status);
    if (!VEDGA_DEEP_SLEEP) {
        sensor_report_policy(s, mbar, temp);
    }
    esp_zigbee_lock_release();
}

static void pressure_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(8000)); /* let the network settle first */


    uint32_t cycles = 0;
    for (;;) {
        for (int i = 0; i < 2; i++) {
            sensor_poll(&s_sensors[i]);
        }
        pressure_persist_dirty();
        /* Diagnostic: free stack of this task (words -> bytes). */
        if (++cycles <= 3) { /* bench diagnostic only */
            ESP_LOGI(TAG, "stack free: %u bytes", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
        }
        /* Wake on the 60 s period or immediately when calibration is written. */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SENSOR_READ_PERIOD * 1000));
    }
}

/* Creates one master bus. The LP-I2C pins are fixed in hardware (6/7). */
/**
 * Keep the I2C pads biased while the HP core is in light sleep.
 *
 * With CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND / CONFIG_PM_SLP_DISABLE_GPIO
 * (both enabled) IDF isolates every pad in its sleep state: input/output and
 * the internal pull-ups are disconnected. On digital pads that made the
 * hot-water bus (HP-I2C, GPIO18/19) float during light sleep - the JHM1200
 * picked up garbage and the channel was reported absent, while the cold
 * channel on the LP-I2C bus (GPIO6/7, LP domain) kept working.
 *
 * gpio_sleep_sel_dis() keeps the ACTIVE pad configuration (pull-up enabled by
 * the I2C driver) during sleep; the explicit sleep pull-up below is a
 * fallback in case sleep-sel gets re-enabled elsewhere.
 *
 * The LP/RTC pads (GPIO6/7) retain their pull-ups during sleep and need no
 * such fix - that is why this helper is skipped for the LP-I2C bus.
 *
 * @param[in,out] s Sensor whose bus pads are adjusted (uses s->port/s->sda/s->scl).
 */
/**
 * Configure the SLEEP-state pin configuration of both I2C buses: input with
 * pull-up. The I2C driver holds ESP_PM_NO_LIGHT_SLEEP for the duration of
 * every transaction (i2c_common.c), so the bus is never driven while the
 * pads use this configuration - it only matters for the light-sleep windows
 * BETWEEN transactions, where the pads would otherwise switch to the
 * isolated sleep state (no pull-up, esp_sleep_config_gpio_isolate()) and the
 * bus would float, locking up the JHM1200 sensors.
 *
 * The cold-water bus (LP-I2C, GPIO6/7) and the hot-water bus (HP-I2C,
 * GPIO18/19) get the same configuration; it only sets the SLP_* bits of the
 * pads and never touches the active configuration.
 *
 * IMPORTANT: do NOT call gpio_sleep_sel_dis() here. On this IDF 5.5.6 build
 * disabling the sleep switch left the pad stuck in the isolated sleep state
 * after waking, which broke the hot bus while the HP core was fully awake
 * (probe returned ESP_ERR_NOT_FOUND on every operation, bench-verified
 * 2026-12-04).
 *
 * @param[in,out] s Sensor (both channels of the array are configured via
 *                  the caller loop; only s->sda/s->scl are used).
 */
static void bus_pins_sleep_config(sensor_t *s)
{
    const gpio_num_t pads[2] = { s->sda, s->scl };
    for (int i = 0; i < 2; i++) {
        gpio_sleep_set_direction(pads[i], GPIO_MODE_INPUT);
        gpio_sleep_set_pull_mode(pads[i], GPIO_PULLUP_ONLY);
    }
}

static esp_err_t bus_create(sensor_t *s)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port          = s->port,
        .sda_io_num        = s->sda,
        .scl_io_num        = s->scl,
        .clk_source        = (s->port == LP_I2C_NUM_0) ? (i2c_clock_source_t)LP_I2C_SCLK_DEFAULT
                                                       : I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s->bus);
    if (err != ESP_OK) {
        s->bus = NULL;
        ESP_LOGE(TAG, "%s sensor: %s bus init failed (%s) - sensor disabled", s->name, s->bus_name,
                 esp_err_to_name(err));
        return err;
    }
    bus_pins_sleep_config(s);

    ESP_LOGI(TAG, "%s sensor: %s bus ready (SDA %d / SCL %d, %d Hz)", s->name, s->bus_name, s->sda, s->scl,
             SENSOR_I2C_HZ);

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = SENSOR_I2C_ADDR,
        .scl_speed_hz    = SENSOR_I2C_HZ,
    };
    err = i2c_master_bus_add_device(s->bus, &dev_cfg, &s->dev);
    if (err != ESP_OK) {
        s->dev = NULL;
        ESP_LOGE(TAG, "%s sensor: add_device failed (%s)", s->name, esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

esp_err_t pressure_init(void)
{
    for (int i = 0; i < 2; i++) {
        sensor_t *s = &s_sensors[i];
        cal_load(s, i);

        if (bus_create(s) != ESP_OK) {
            s->present = false;
            s->status  = VEDGA_SENSOR_BUS_ERR; /* I2C bus itself failed */
        }
        snapshot_update(s, false);
    }
    return ESP_OK;
}

esp_err_t pressure_preload(void)
{
    ESP_RETURN_ON_ERROR(pressure_init(), TAG, "sensor init");

    for (int i = 0; i < 2; i++) {
        sensor_t *s = &s_sensors[i];
        if (s->status == VEDGA_SENSOR_BUS_ERR) {
            continue;
        }

        /* Presence is dynamic; probe once here only to log the initial state. */
        s->present = sensor_probe(s);
        s->status  = s->present ? VEDGA_SENSOR_PRESENT : 0;
        if (s->present && sensor_read(s) == ESP_OK) {
            s->snap.mbar = raw_to_pressure_mbar(s);
            s->snap.temp = temp_from_raw(s);
        } else if (s->present) {
            s->status |= VEDGA_SENSOR_READ_ERR;
        }
        ESP_LOGI(TAG, "%s sensor at 0x%02x: %s", s->name, SENSOR_I2C_ADDR,
                 s->present ? "connected" : "not connected (monitoring)");
    }

    for (int i = 0; i < 2; i++) {
        sensor_t *s = &s_sensors[i];
        s->snap.present     = s->present;
        s->snap.status      = s->status;
        s->snap.raw_p       = s->raw_p;
        s->snap.raw_t       = s->raw_t;
        s->snap.cal_zero    = s->cal_zero;
        s->snap.cal_ref     = s->cal_ref;
        s->snap.cal_ref_mbar = s->cal_ref_mbar;
        s->snap.temp_offset = s->temp_offset;
        s->snap.temp_scale  = s->temp_scale;
    }
    return ESP_OK;
}

/* Deep-sleep cycle (task 19): read both sensors now; reports are decided by
 * the cycle (report_mgr), not by the per-sensor policy here. */
void pressure_collect_now(void)
{
    for (int i = 0; i < 2; i++) {
        sensor_poll(&s_sensors[i]);
    }
}

/** Explicit reports of one sensor endpoint (pressure, temperature, status). */
void pressure_report_ep(uint8_t index)
{
    if (index > 1) {
        return;
    }
    const sensor_t *s = &s_sensors[index];

    esp_zigbee_lock_acquire(portMAX_DELAY);
    send_attr_report(s->ep, EZB_ZCL_CLUSTER_ID_PRESSURE_MEASUREMENT,
                     EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MEASURED_VALUE_ID);
    send_attr_report(s->ep, EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT,
                     EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID);
    send_attr_report(s->ep, VEDGA_CLUSTER_ID_CUSTOM, VEDGA_ATTR_SENSOR_STATUS);
    esp_zigbee_lock_release();
}

const pressure_values_t *pressure_values(uint8_t index)
{
    return index < 2 ? &s_sensors[index].snap : NULL;
}

/* Snapshot kept in sync for the attribute table / diagnostics. */
static void snapshot_update(sensor_t *s, bool present)
{
    s->snap.present      = present;
    s->snap.status       = s->status;
    s->snap.raw_p        = s->raw_p;
    s->snap.raw_t        = s->raw_t;
    s->snap.mbar         = present ? raw_to_pressure_mbar(s) : 0;
    s->snap.temp         = present ? temp_from_raw(s) : 0;
    s->snap.cal_zero     = s->cal_zero;
    s->snap.cal_ref      = s->cal_ref;
    s->snap.cal_ref_mbar = s->cal_ref_mbar;
    s->snap.temp_offset  = s->temp_offset;
    s->snap.temp_scale   = s->temp_scale;
}

esp_err_t pressure_start(void)
{
    if (xTaskCreate(pressure_task, "pressure", 3072, NULL, 3, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool pressure_write_attr(uint8_t ep_id, uint16_t attr_id, void *new_value)
{
    for (int i = 0; i < 2; i++) {
        sensor_t *s = &s_sensors[i];
        if (s->ep != ep_id) {
            continue;
        }

        /* ezb_zcl_set_attr_value() also dispatches to this callback, so a
         * publish of an unchanged value must not touch NVS (flash wear). */
        switch (attr_id) {
        case VEDGA_ATTR_PRESSURE_ZERO_RAW: {
            int32_t v = *(int32_t *)new_value;
            if (v == s->cal_zero) return true;
            s->cal_zero = v;
        } break;
        case VEDGA_ATTR_PRESSURE_REF_RAW: {
            int32_t v = *(int32_t *)new_value;
            if (v == s->cal_ref) return true;
            s->cal_ref = v;
        } break;
        case VEDGA_ATTR_PRESSURE_REF_MBAR: {
            uint16_t v = *(uint16_t *)new_value;
            if (v == s->cal_ref_mbar) return true;
            s->cal_ref_mbar = v;
        } break;
        case VEDGA_ATTR_TEMP_OFFSET: {
            int16_t v = *(int16_t *)new_value;
            if (v == s->temp_offset) return true;
            s->temp_offset = v;
        } break;
        case VEDGA_ATTR_TEMP_SCALE: {
            int16_t v = *(int16_t *)new_value;
            if (v == s->temp_scale) return true;
            if (v == 0) return true; /* never a valid scale */
            s->temp_scale = v;
        } break;
        default:
            return false;
        }

        /* Zigbee callback context: no NVS, no ezb_* publishing here (both
         * would run flash I/O / re-enter the write handler). Just flag it and
         * let the pressure task persist. */
        snapshot_update(s, s->present);
        s_cal_dirty[i] = true;
        if (s_task) {
            xTaskNotifyGive(s_task);
        }
        return true;
    }
    return false;
}
