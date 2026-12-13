#include "pressure.h"

#include "app_config.h"

#include "calib_core.h"
#include "meter.h"

#include "esp_check.h"
#include "esp_rtc_time.h"

#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "storage.h"
#include "soc/clk_tree_defs.h"
#include <stdio.h>

#include "esp_zigbee.h"
#include "ezbee/zcl/cluster/analog_input_desc.h"
#include "ezbee/zcl/cluster/pressure_measurement_desc.h"
#include "ezbee/zcl/cluster/temperature_measurement_desc.h"
#include "ezbee/zcl/zcl_reporting.h"
#include "wake_core.h"

static const char *TAG = "pressure";

/* JHM1200: same fixed address on both modules -> one bus per pipe. */
#define SENSOR_I2C_ADDR      0x78
#define SENSOR_I2C_HZ        100000

/* Command: start a conversion; the status byte's bit5 is "busy". */
#define SENSOR_CMD_CONVERT   0xAC
#define SENSOR_BUSY_BIT      0x20

/* Default mapping from the manufacturer's example for the 0..1 MPa (10 bar)
 * module: pressure_Pa = raw/2^24 * (CAL_H - CAL_L) + CAL_L with
 * CAL_L = -125000 Pa, CAL_H = 1125000 Pa. Expressed as our two-point form:
 *   raw 0x199999 (10% of scale) = 0 bar, raw 0xFFFFFF = 11.25 bar.
 * Replaced by the on-site two-point calibration. */
/* Calibration defaults (nominal module values and the family fit of the
 * temperature correction) live in calib_core; the operator replaces them via
 * the PressureSetPointMbar / TempSetPoint actions (task 20). */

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

    /* Calibration (math in calib_core, persisted in NVS):
     * pressure - two points captured by the device itself; temperature -
     * scale/offset fitted from the captured set points. */
    calib_press_t cal;
    calib_temp_t  tcal;

    /* Calibration requests from the Zigbee callback (write-only actions):
     * only flags here - the raw capture needs a fresh I2C reading and an NVS
     * write, both are done by this task in sensor_poll(). */
    volatile bool     press_set_req;
    volatile uint16_t press_set_mbar;
    volatile bool     temp_set_req;
    volatile int16_t  temp_set_c01;

    bool published_invalid;
    bool logged_raw; /* one-time dump of the first frame (bench diagnostics) */

    pressure_values_t snap; /* public snapshot (seeded into the clusters) */

} sensor_t;

/* Factory formula (0.01 C) + linear calibration (scale in per-mille). */
static int16_t temp_from_raw(const sensor_t *s);
static void    snapshot_update(sensor_t *s, bool present);
static esp_err_t bus_create(sensor_t *s);

/* Cold line: LP-I2C (the ONLY port whose pins are fixed in silicon: 6/7).
 * Hot line: HP-I2C (any pins, via the GPIO matrix). */
/* Calibration writes arrive in the Zigbee callback: only mark them here, the
 * NVS write is done by our own task (never in the callback). */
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
    calib_press_defaults(&s->cal);
    calib_temp_defaults(&s->tcal);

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
        s->cal.zero_raw = i32;
    }
    snprintf(key, sizeof(key), "%s_refraw", p);
    if (nvs_get_i32(handle, key, &i32) == ESP_OK) {
        s->cal.ref_raw = i32;
    }
    snprintf(key, sizeof(key), "%s_refmbar", p);
    if (nvs_get_u16(handle, key, &u16) == ESP_OK && u16 > 0) {
        s->cal.ref_mbar = u16;
    }
    snprintf(key, sizeof(key), "%s_toff", p);
    if (nvs_get_i16(handle, key, &i16) == ESP_OK) {
        s->tcal.offset_c01 = i16;
    }
    snprintf(key, sizeof(key), "%s_tscl", p);
    if (nvs_get_i16(handle, key, &i16) == ESP_OK && i16 != 0) {
        s->tcal.scale_permille = i16;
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
    nvs_set_i32(handle, key, s->cal.zero_raw);
    snprintf(key, sizeof(key), "%s_refraw", p);
    nvs_set_i32(handle, key, s->cal.ref_raw);
    snprintf(key, sizeof(key), "%s_refmbar", p);
    nvs_set_u16(handle, key, s->cal.ref_mbar);
    snprintf(key, sizeof(key), "%s_toff", p);
    nvs_set_i16(handle, key, s->tcal.offset_c01);
    snprintf(key, sizeof(key), "%s_tscl", p);
    nvs_set_i16(handle, key, s->tcal.scale_permille);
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
        ESP_LOGI(TAG, "%s sensor: calibration saved zero=%ld ref=%ld refmbar=%u toff=%d tscl=%d",
                 s->name, (long)s->cal.zero_raw, (long)s->cal.ref_raw, s->cal.ref_mbar,
                 s->tcal.offset_c01, s->tcal.scale_permille);
    }
}

/* ------------------------------------------------------------------------- */
/* Zigbee publishing                                                          */
/* ------------------------------------------------------------------------- */
static void publish_attr(uint8_t ep, uint16_t cluster, uint16_t attr, const void *value)
{
    ezb_zcl_set_attr_value(ep, cluster, EZB_ZCL_CLUSTER_SERVER, attr, EZB_ZCL_STD_MANUF_CODE, value, false);
}

/* Analog Input (Basic) attributes of one sensor (task 26): the standard
 * Reliability/StatusFlags/OutOfService diagnostics instead of the former
 * custom ChannelStatus. PresentValue is NaN while the reading is unreliable
 * - the float analogue of the 0x8000 the measurement clusters use. The
 * mapping is pure wake_core logic (host-tested). The Zigbee lock must be
 * held by the caller (same contract as publish_attr). */
static void publish_analog_input(sensor_t *s)
{
    float   present_kpa;
    uint8_t reliability, status_flags;
    bool    out_of_service;
    wake_core_analog_input(s->status, s->snap.mbar, &present_kpa, &reliability, &status_flags,
                           &out_of_service);
    const uint8_t oos = out_of_service ? 1 : 0;
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_ANALOG_INPUT,
                 EZB_ZCL_ATTR_ANALOG_INPUT_PRESENT_VALUE_ID, &present_kpa);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_ANALOG_INPUT,
                 EZB_ZCL_ATTR_ANALOG_INPUT_STATUS_FLAGS_ID, &status_flags);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_ANALOG_INPUT,
                 EZB_ZCL_ATTR_ANALOG_INPUT_RELIABILITY_ID, &reliability);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_ANALOG_INPUT,
                 EZB_ZCL_ATTR_ANALOG_INPUT_OUT_OF_SERVICE_ID, &oos);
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
    publish_analog_input(s);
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
    /* Poll the BUSY bit by reading ONE status byte, with no fixed waits: the
     * command is followed by a ~8 ms "no-read" window (reads NACK) and then the
     * conversion (bit5 = BUSY). Retry immediately on both until the bit clears;
     * a time deadline, not an attempt counter, guards a stuck conversion. */
    const int64_t deadline = esp_timer_get_time() + 1000000;
    bool ready = false;
    while (esp_timer_get_time() < deadline) {
        uint8_t status = 0;
        err = i2c_master_receive(s->dev, &status, 1, 50);
        if (err == ESP_OK && (status & SENSOR_BUSY_BIT) == 0) {
            ready = true;
            break;
        }
    }
    if (!ready) {
        ESP_LOGW(TAG, "%s busy poll: conversion did not finish in 1 s", s->name);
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

static int16_t raw_to_pressure_mbar(const sensor_t *s)
{
    return calib_press_mbar(&s->cal, s->raw_p);
}

static int16_t temp_from_raw(const sensor_t *s)
{
    return calib_temp_apply(&s->tcal, calib_temp_factory_c01(s->raw_t));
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

/* Presence can change while the sensor is absent (no pressure sample); report
 * the status attribute alone so z2m still sees connect/disconnect events. */

/** Apply the pending calibration actions (from the Zigbee callback): capture
 *  the just-read raw values as the points the operator described. Runs in our
 *  own task - I2C reads and NVS writes are fine here. A rejected pressure
 *  capture (the raw did not change since the other point) keeps the previous
 *  calibration and only logs. */
static void apply_capture_requests(sensor_t *s)
{
    const uint8_t idx = (uint8_t)(s - s_sensors);

    if (s->press_set_req) {
        s->press_set_req = false;
        if (calib_press_capture(&s->cal, s->raw_p, s->press_set_mbar)) {
            s_cal_dirty[idx] = true;
            ESP_LOGI(TAG, "%s: pressure point captured: raw=%ld = %u mbar", s->name,
                     (long)s->raw_p, s->press_set_mbar);
        } else {
            ESP_LOGW(TAG, "%s: pressure capture rejected (raw %ld matches the other point)",
                     s->name, (long)s->raw_p);
        }
    }

    if (s->temp_set_req) {
        s->temp_set_req = false;
        const int16_t factory = calib_temp_factory_c01(s->raw_t);
        calib_temp_capture(&s->tcal, s->temp_set_c01, factory);
        s_cal_dirty[idx] = true;
        ESP_LOGI(TAG, "%s: temperature point captured: raw_t=%u (factory %d) = %d c01 "
                       "[scale %d offset %d]", s->name, s->raw_t, factory, s->temp_set_c01,
                 s->tcal.scale_permille, s->tcal.offset_c01);
    }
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

    /* Calibration actions captured BEFORE the conversion: the just-read raw
     * becomes the point the operator described, and the published values
     * already reflect the new calibration (the service window shows them
     * within a second). */
    apply_capture_requests(s);

    int16_t mbar = raw_to_pressure_mbar(s);
    int16_t temp = temp_from_raw(s);
    snapshot_update(s, true);

    esp_zigbee_lock_acquire(portMAX_DELAY);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_PRESSURE_MEASUREMENT,
                 EZB_ZCL_ATTR_PRESSURE_MEASUREMENT_MEASURED_VALUE_ID, &mbar);
    publish_attr(s->ep, EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT,
                 EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID, &temp);
    publish_analog_input(s);
    esp_zigbee_lock_release();
}

/**
 * Sleep-state configuration of the I2C pads: the digital pads are isolated by
 * the sleep machinery, so the bus is given an explicit input+pull-up state
 * before sleep; otherwise the lines float and the bus stays stuck after the
 * wakeup. (NEVER gpio_sleep_sel_dis: it crashed the isolated sleep path.)
 */
static void bus_pins_sleep_config(sensor_t *s)
{
    const gpio_num_t pads[2] = { s->sda, s->scl };
    for (int i = 0; i < 2; i++) {
        gpio_sleep_set_direction(pads[i], GPIO_MODE_INPUT);
        gpio_sleep_set_pull_mode(pads[i], GPIO_PULLUP_ONLY);
    }
}

/**
 * Create the I2C master bus and add the sensor device. A failure is not
 * fatal: the sensor is simply marked "bus error" and monitored.
 */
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

/**
 * Create both I2C buses and load the calibration from NVS. No sensor reads:
 * the wake cycle reads the sensors in parallel with the Zigbee stack start,
 * and the ZCL attributes are seeded from this snapshot so a read right after
 * the join returns the persisted calibration values.
 */
esp_err_t pressure_init(void)
{
    for (int i = 0; i < 2; i++) {
        sensor_t *s = &s_sensors[i];
        cal_load(s, i);

        if (bus_create(s) != ESP_OK) {
            s->present = false;
            s->status  = VEDGA_SENSOR_BUS_ERR; /* the I2C bus itself failed */
        }
        snapshot_update(s, false);
    }
    return ESP_OK;
}

/* Deep-sleep cycle (task 19): read both sensors now; reports are decided by
 * the cycle (report_mgr), not by the per-sensor policy here. */
/**
 * Read both sensors now (the deep-sleep cycle calls this once per wakeup,
 * after the buses were created by pressure_init()). The calibration writes
 * arrive in the Zigbee callback and only set a dirty flag there, so the NVS
 * persistence happens here, in the task that owns the NVS keys.
 */
void pressure_collect_now(void)
{
    for (int i = 0; i < 2; i++) {
        sensor_poll(&s_sensors[i]);
    }
    pressure_persist_dirty();
}

/** Explicit reports of one sensor endpoint (pressure, temperature, Analog
 *  Input diagnostics). */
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
    send_attr_report(s->ep, EZB_ZCL_CLUSTER_ID_ANALOG_INPUT,
                     EZB_ZCL_ATTR_ANALOG_INPUT_PRESENT_VALUE_ID);
    send_attr_report(s->ep, EZB_ZCL_CLUSTER_ID_ANALOG_INPUT,
                     EZB_ZCL_ATTR_ANALOG_INPUT_STATUS_FLAGS_ID);
    send_attr_report(s->ep, EZB_ZCL_CLUSTER_ID_ANALOG_INPUT,
                     EZB_ZCL_ATTR_ANALOG_INPUT_RELIABILITY_ID);
    esp_zigbee_lock_release();
}

const pressure_values_t *pressure_values(uint8_t index)
{
    return index < 2 ? &s_sensors[index].snap : NULL;
}

/* Snapshot kept in sync for the attribute table / diagnostics. */
static void snapshot_update(sensor_t *s, bool present)
{
    s->snap.present = present;
    s->snap.status  = s->status;
    s->snap.raw_p   = s->raw_p;
    s->snap.raw_t   = s->raw_t;
    s->snap.mbar    = present ? raw_to_pressure_mbar(s) : 0;
    s->snap.temp    = present ? temp_from_raw(s) : 0;
}

bool pressure_write_attr(uint8_t ep_id, uint16_t attr_id, void *new_value)
{
    for (int i = 0; i < 2; i++) {
        sensor_t *s = &s_sensors[i];
        if (s->ep != ep_id) {
            continue;
        }

        switch (attr_id) {
        case VEDGA_ATTR_PRESSURE_SET_MBAR: {
            /* "The pressure is now X mbar": the device captures its own raw
             * at the next reading (0 → the zero point, >0 → the reference
             * point). No NVS/I2C here - Zigbee callback context. */
            s->press_set_mbar = *(uint16_t *)new_value;
            s->press_set_req  = true;
        } break;
        case VEDGA_ATTR_TEMP_SET_POINT: {
            /* "The temperature is now X (0.01 C)": the raw_t of the next
             * reading becomes the fit point. */
            s->temp_set_c01 = *(int16_t *)new_value;
            s->temp_set_req = true;
        } break;
        default:
            return false;
        }

        ESP_LOGI(TAG, "%s: calibration request queued (attr 0x%04x)", s->name, attr_id);
        return true;
    }
    return false;
}
