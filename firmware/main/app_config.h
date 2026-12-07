/*
 * Vedga water meter — application-wide constants.
 *
 * Device: two water meters with dry-contact (reed) pulse outputs.
 * Role:   Zigbee End Device (ZED), always-on receiver in stage 1.
 */
#pragma once

#include "sdkconfig.h" /* CONFIG_VEDGA_BOARD_* */

/* ------------------------------------------------------------------------- */
/* Device identity (ZCL Basic cluster)                                       */
/* ------------------------------------------------------------------------- */
/* ZCL character strings are length-prefixed. */
#define VEDGA_MANUFACTURER_NAME "\x05" "Vedga"
#define VEDGA_MODEL_IDENTIFIER  "\x11" "Vedga Smart Meter"
#define VEDGA_DATE_CODE         "\x08" "20261207"

/* Plain firmware version string (for logs); keep in sync with the length prefix. */
#define VEDGA_FW_VERSION  "0.15.0"
#define VEDGA_SW_BUILD_ID "\x06" VEDGA_FW_VERSION

#define VEDGA_APP_VERSION 23

/* ------------------------------------------------------------------------- */
/* Board selection (pins, LED layout, console, OTA image type)               */
/* ------------------------------------------------------------------------- */
#if CONFIG_VEDGA_BOARD_SUPERMINI
#include "boards/board_supermini.h"
#elif CONFIG_VEDGA_BOARD_DEVKITC1
#include "boards/board_devkitc1.h"
#else
#error "No Vedga board selected (Kconfig: VEDGA_BOARD; use tools/build.sh <board>)"
#endif

/* ------------------------------------------------------------------------- */
/* Status LED                                                                */
/* ------------------------------------------------------------------------- */
/* Debug-only: 1 = cycle LED modes every 3 s after boot (USB debug). Set to 0
 * for production and for the OTA test. */
#ifndef VEDGA_LED_TEST
#define VEDGA_LED_TEST 0
#endif

/* Debug-only: 1 = skip esp_ota_mark_app_valid_cancel_rollback() to test the
 * bootloader rollback path (the image stays PENDING_VERIFY and is rolled back
 * to the previous slot on the next reset). Keep 0 for production. */
#ifndef VEDGA_OTA_SKIP_MARK_VALID
#define VEDGA_OTA_SKIP_MARK_VALID 0
#endif

/* Debug-only: 1 = fire 300 activity pulses 15 s after boot, 150 ms apart.
 * Reproduces the refresh-after-wake pattern that wedged the LED task on
 * 2026-12-01; each pulse lands right after a light-sleep wake. Keep 0 for
 * production. */
#ifndef VEDGA_LED_STRESS
#define VEDGA_LED_STRESS 0
#endif

/* ------------------------------------------------------------------------- */
/* Deep-sleep wake cycle (task 19)                                           */
/* ------------------------------------------------------------------------- */
/* 1 = the HPC uses the deep-sleep cycle (AGENTS.md section 19): one short
 * cycle per wakeup, deep sleep between them. 0 = the light-sleep firmware. */
#ifndef VEDGA_DEEP_SLEEP
#if CONFIG_VEDGA_DEEP_SLEEP
#define VEDGA_DEEP_SLEEP 1
#else
#define VEDGA_DEEP_SLEEP 0
#endif
#endif

/* ------------------------------------------------------------------------- */
/* Sleepy end device (stage 2 power mode)                                    */
/* ------------------------------------------------------------------------- */
/* 1 = sleepy ZED: radio polls the parent, light sleep between polls.
 * 0 = always-on receiver (stage 1 debug; USB console stays alive). */
#ifndef VEDGA_SLEEPY
#define VEDGA_SLEEPY 1
#endif

/* Keep-alive interval of the sleepy ZED, in milliseconds. Bounds the latency
 * of z2m commands and buffered messages; larger values save power. Must be
 * well below the ED timeout (EZB_NWK_ED_TIMEOUT_64MIN). */
#define VEDGA_POLL_INTERVAL_MS 3000

/* Fast poll interval used right after network activity, in milliseconds. */
#define VEDGA_FAST_POLL_INTERVAL_MS 200

/* Pressure/temperature sampling period, seconds. 60 s is the production value
 * (water pressure changes slowly, the sensors are nearly free energy-wise);
 * shorter values are for bench tests only. */
#ifndef VEDGA_PRESSURE_PERIOD_S
#define VEDGA_PRESSURE_PERIOD_S 2
#endif

/* Measurement instrumentation for the discharge test: periodic report of
 * BatteryVoltageMv (0xFC00/0x0009). 0 = on-demand only (production: saves
 * battery, the value is read on configure/BOOT). 900 = every 15 min, one
 * small packet - negligible cost, gives a voltage curve in the z2m history.
 * Set back to 0 for release builds. */
#ifndef VEDGA_BATTERY_MV_REPORT_MAX_S
#define VEDGA_BATTERY_MV_REPORT_MAX_S 900
#endif

/* ------------------------------------------------------------------------- */
/* Manufacturer / OTA                                                        */
/* ------------------------------------------------------------------------- */
/* Temporary test code. Register a real code with the CSA before release. */
#define VEDGA_MANUFACTURER_CODE 0x1234
/* ZCL file version: [app release][app build][stack release][stack build].
 * 0.12.5 -> app 0.12 / build 5; stack 0.0 / build 0. Must increase monotonically.
 * VEDGA_OTA_IMAGE_TYPE (per board) comes from the board header above. */
#define VEDGA_OTA_FILE_VERSION  0x0F000000u

/* ------------------------------------------------------------------------- */
/* Endpoints                                                                 */
/* ------------------------------------------------------------------------- */
#define VEDGA_EP_METER1 1
#define VEDGA_EP_METER2 2

/* ------------------------------------------------------------------------- */
/* Custom Vedga cluster (manufacturer-specific)                              */
/* ------------------------------------------------------------------------- */
#define VEDGA_CLUSTER_ID_CUSTOM 0xFC00

enum {
    VEDGA_ATTR_PULSE_COUNT        = 0x0000, /* uint32, read + report */
    VEDGA_ATTR_PULSES_PER_LITER   = 0x0001, /* uint16, read/write + persist */
    /* 0x0002 is free: it used to be DebounceMs, now a compile-time constant in
     * the LP program (LPC_COUNTER_DEBOUNCE_MS). */
    VEDGA_ATTR_LEAK_AFTER_MINUTES = 0x0003, /* uint16, read/write + persist, 0 = off */
    VEDGA_ATTR_LEAK_ACK           = 0x0004, /* uint16, write action: clears the leak latch */
    VEDGA_ATTR_FLOW_WINDOW_S      = 0x0005, /* uint16, read/write + persist, 10..3600 s */
    VEDGA_ATTR_BASE_VOLUME_ML     = 0x0006, /* uint48, read/write + persist, initial reading */
    VEDGA_ATTR_BOARD_TYPE         = 0x0007, /* uint8, read-only (reported on join): board variant */
    VEDGA_ATTR_RADIO_ACTIVE       = 0x0008, /* uint16, read-only + report: permille of probe samples
                                              * with the 802.15.4 radio actively RX/TX (0 = sleepy OK,
                                              * ~1000 = radio never sleeps, e.g. rx_on_when_idle=1) */
    VEDGA_ATTR_BATTERY_MV         = 0x0009, /* uint16, read-only (reported): pack voltage, mV */
    /* Pressure/temperature sensors (JHM1200, one per pipe) */
    VEDGA_ATTR_PRESSURE_RAW       = 0x000A, /* int32, read-only: raw 24-bit pressure from the sensor */
    VEDGA_ATTR_TEMP_RAW           = 0x000B, /* uint16, read-only: raw temperature from the sensor */
    VEDGA_ATTR_PRESSURE_ZERO_RAW  = 0x000C, /* int32, read/write + persist: raw at 0 bar */
    VEDGA_ATTR_PRESSURE_REF_RAW   = 0x000D, /* int32, read/write + persist: raw at the reference pressure */
    VEDGA_ATTR_PRESSURE_REF_MBAR  = 0x000E, /* uint16, read/write + persist: reference pressure, mbar (0.001 bar) */
    VEDGA_ATTR_TEMP_OFFSET        = 0x000F, /* int16, read/write + persist: temperature offset, 0.01 C */
    VEDGA_ATTR_SENSOR_STATUS      = 0x0010, /* uint8, read + report: bit0 present, bit1 read error, bit2 bus error */
    VEDGA_ATTR_TEMP_SCALE         = 0x0011, /* int16, read/write + persist: temperature scale, per-mille */
    VEDGA_ATTR_LP_RESTARTS        = 0x0012, /* uint16, read-only + report: automatic LP core restarts */
};

/* ------------------------------------------------------------------------- */
/* Pulse inputs                                                              */
/* ------------------------------------------------------------------------- */
/* Dry contact between GPIO and GND; internal pull-up is enabled in firmware.
 * Pins VEDGA_GPIO_METER1/METER2 and VEDGA_GPIO_BUTTON come from the board
 * headers in main/boards/. */

#define VEDGA_PULSES_PER_LITER_DEFAULT 1

/* Leak detector: continuous flow longer than this many minutes sets Status bit0.
 * 0 disables the detector. Stored per meter and configurable from z2m. */
#define VEDGA_LEAK_AFTER_MINUTES_DEFAULT 1440

/* Sliding window for InstantaneousDemand, in seconds. */
#define VEDGA_FLOW_WINDOW_S_DEFAULT 60
#define VEDGA_FLOW_WINDOW_S_MIN     10
#define VEDGA_FLOW_WINDOW_S_MAX     3600

/* ------------------------------------------------------------------------- */
/* Reporting                                                                 */
/* ------------------------------------------------------------------------- */
#define VEDGA_REPORT_MIN_S 1
#define VEDGA_REPORT_MAX_S 3600

/* Summation is stored in millilitres; report every litre. */
#define VEDGA_SUMMATION_REPORT_DELTA_ML 1000
#define VEDGA_DEMAND_REPORT_DELTA_LPH   5

/* ------------------------------------------------------------------------- */
/* Battery measurement (ADC on GPIO3 = ADC1_CH3)                             */
/* ------------------------------------------------------------------------- */
/* VEDGA_BATTERY_ADC_ENABLED and the divider ratio NUM/DEN are per-board
 * (board headers in main/boards). Thresholds and the state-of-charge curve
 * follow the selected power source. */
#if CONFIG_VEDGA_POWER_LIION_1S
/* Li-ion 1S: usable floor ~3.4 V (board LDO dropout), full ~4.2 V. */
#define VEDGA_BATTERY_FULL_MV  4200
#define VEDGA_BATTERY_EMPTY_MV 3400
#else /* 2x AA */
/* 2xAA pack: 3.2 V full, 2.0 V empty. */
#define VEDGA_BATTERY_FULL_MV  3200
#define VEDGA_BATTERY_EMPTY_MV 2000
#endif
