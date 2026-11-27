/*
 * Vedga water meter — application-wide constants.
 *
 * Device: two water meters with dry-contact (reed) pulse outputs.
 * Role:   Zigbee End Device (ZED), always-on receiver in stage 1.
 */
#pragma once

/* ------------------------------------------------------------------------- */
/* Device identity (ZCL Basic cluster)                                       */
/* ------------------------------------------------------------------------- */
/* ZCL character strings are length-prefixed. */
#define VEDGA_MANUFACTURER_NAME "\x05" "Vedga"
#define VEDGA_MODEL_IDENTIFIER  "\x11" "Vedga Smart Meter"
#define VEDGA_DATE_CODE         "\x08" "20261126"

/* Plain firmware version string (for logs); keep in sync with the length prefix. */
#define VEDGA_FW_VERSION  "0.10.2"
#define VEDGA_SW_BUILD_ID "\x06" VEDGA_FW_VERSION

#define VEDGA_APP_VERSION 14
#define VEDGA_HW_VERSION  1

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

/* ------------------------------------------------------------------------- */
/* Manufacturer / OTA                                                        */
/* ------------------------------------------------------------------------- */
/* Temporary test code. Register a real code with the CSA before release. */
#define VEDGA_MANUFACTURER_CODE 0x1234
#define VEDGA_OTA_IMAGE_TYPE    0x0001
/* ZCL file version: [app release][app build][stack release][stack build].
 * 0.10.2 -> app 0.10 / build 2; stack 0.0 / build 0. Must increase monotonically. */
#define VEDGA_OTA_FILE_VERSION  0x0A020000u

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
    VEDGA_ATTR_DEBOUNCE_MS        = 0x0002, /* uint16, read/write + persist */
    VEDGA_ATTR_LEAK_AFTER_MINUTES = 0x0003, /* uint16, read/write + persist, 0 = off */
    VEDGA_ATTR_LEAK_ACK           = 0x0004, /* uint16, write action: clears the leak latch */
    VEDGA_ATTR_FLOW_WINDOW_S      = 0x0005, /* uint16, read/write + persist, 10..3600 s */
    VEDGA_ATTR_BASE_VOLUME_ML     = 0x0006, /* uint48, read/write + persist, initial reading */
};

/* ------------------------------------------------------------------------- */
/* Pulse inputs                                                              */
/* ------------------------------------------------------------------------- */
/* Dry contact between GPIO and GND; internal pull-up is enabled in firmware. */
#define VEDGA_GPIO_METER1 0
#define VEDGA_GPIO_METER2 1

/* BOOT button on the DevKitC (active low, strapping pin). */
#define VEDGA_GPIO_BUTTON 9

#define VEDGA_PULSES_PER_LITER_DEFAULT 1
#define VEDGA_DEBOUNCE_MS_DEFAULT      50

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
/* Battery measurement (optional, hardware not finalised yet)                */
/* ------------------------------------------------------------------------- */
/* Set to 1 once the divider is wired. GPIO3 = ADC1_CH3 on ESP32-C6. */
#ifndef VEDGA_BATTERY_ADC_ENABLED
#define VEDGA_BATTERY_ADC_ENABLED 0
#endif

#define VEDGA_BATTERY_ADC_GPIO 3

/* Measured voltage = ADC pin voltage * NUM / DEN. */
#define VEDGA_BATTERY_DIVIDER_NUM 2
#define VEDGA_BATTERY_DIVIDER_DEN 1

/* 2xAA pack: 3.2 V full, 2.0 V empty. */
#define VEDGA_BATTERY_FULL_MV  3200
#define VEDGA_BATTERY_EMPTY_MV 2000
