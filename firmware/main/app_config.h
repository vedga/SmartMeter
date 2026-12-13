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
#define VEDGA_DATE_CODE         "\x08" "20261213"

/* Plain firmware version string (for logs); keep in sync with the length prefix. */
#define VEDGA_FW_VERSION  "0.22.1"
#define VEDGA_SW_BUILD_ID "\x06" VEDGA_FW_VERSION

#define VEDGA_APP_VERSION 32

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

/* ------------------------------------------------------------------------- */
/* Device wall clock (ZCL Time, task 25)                                     */
/* ------------------------------------------------------------------------- */
/* Pull the coordinator's clock once per hour; while the clock is not valid
 * (right after a boot) retry in every networked cycle instead. No repeats
 * inside one cycle: a lost answer is retried in the next slot, the discovery
 * runs on every sync (the device cannot distinguish a lost answer from a
 * moved server). */
#define VEDGA_TIME_SYNC_PERIOD_S 3600
#define VEDGA_TIME_SYNC_RETRY_S  60

/* Pressure/temperature sampling period, seconds. 60 s is the production value
 * (water pressure changes slowly, the sensors are nearly free energy-wise);
 * shorter values are for bench tests only. */
#ifndef VEDGA_PRESSURE_PERIOD_S
#define VEDGA_PRESSURE_PERIOD_S 2
#endif

/* Reed contact diagnostics: a bounce series longer than this many level
 * changes (since power-on) sets the "noisy contact" bit of ChannelStatus.
 * A healthy reed gives 1-3 changes per transition; the bench wire gave up
 * to 7. Heuristic - revisit after field observations. */
#define VEDGA_COUNTER_NOISY_SERIES 20

/* ------------------------------------------------------------------------- */
/* Manufacturer / OTA                                                        */
/* ------------------------------------------------------------------------- */
/* Temporary test code. Register a real code with the CSA before release. */
#define VEDGA_MANUFACTURER_CODE 0x1234
/* ZCL file version: [app release][app build][stack release][stack build].
 * 0.12.5 -> app 0.12 / build 5; stack 0.0 / build 0. Must increase monotonically.
 * VEDGA_OTA_IMAGE_TYPE (per board) comes from the board header above. */
#define VEDGA_OTA_FILE_VERSION  0x16000001u

/* ------------------------------------------------------------------------- */
/* Endpoints                                                                 */
/* ------------------------------------------------------------------------- */
#define VEDGA_EP_METER1 1
#define VEDGA_EP_METER2 2

/* ------------------------------------------------------------------------- */
/* Custom Vedga cluster (manufacturer-specific)                              */
/* ------------------------------------------------------------------------- */
#define VEDGA_CLUSTER_ID_CUSTOM 0xFC00

/* Attribute IDs are frozen as of 0.20.0 (renumbered without gaps when the
 * leak/flow attributes were removed). Task 26 (0.22.0) removed BoardType
 * (0x0003, moved to the standard Basic HWVersion) and ChannelStatus (0x0007,
 * moved to the standard Analog Input Basic attributes): per the 12.12
 * decision these two IDs are FREE and may be assigned to new attributes in a
 * release after ALL devices run >= 0.22.0 (the converter must not process
 * them before that). Other IDs are never renumbered or reused; new
 * attributes continue from 0x0009. */
enum {
    VEDGA_ATTR_PULSE_COUNT       = 0x0000, /* uint32, read + report */
    VEDGA_ATTR_ML_PER_PULSE      = 0x0001, /* uint32, read/write + persist (ml per pulse; 10000 = 10 l/pulse) */
    VEDGA_ATTR_SET_CURRENT_ML    = 0x0002, /* uint48, write action: set the current meter reading (m3*1e6) */
    /* 0x0003: FREE (was BoardType; the board code is Basic HWVersion now) */
    VEDGA_ATTR_BATTERY_MV        = 0x0004, /* uint16, read-only (reported): pack voltage, mV */
    /* Per-channel calibration (one instance per endpoint) */
    VEDGA_ATTR_PRESSURE_SET_MBAR = 0x0005, /* uint16, write action: the current raw is captured for this pressure */
    VEDGA_ATTR_TEMP_SET_POINT    = 0x0006, /* int16, write action (0.01 C): the current raw_t is captured for this temperature */
    /* 0x0007: FREE (was ChannelStatus; now the Analog Input Basic attributes) */
    /* Device-wide diagnostics */
    VEDGA_ATTR_DEVICE_STATUS     = 0x0008, /* uint8, read + report (EP1): bit0 LP core was restarted
                                             * by the safety net; 1..7 reserved */
};

/* ------------------------------------------------------------------------- */
/* Pulse inputs                                                              */
/* ------------------------------------------------------------------------- */
/* Dry contact between GPIO and GND; internal pull-up is enabled in firmware.
 * Pins VEDGA_GPIO_METER1/METER2 and VEDGA_GPIO_BUTTON come from the board
 * headers in main/boards/. */

/* Volume per pulse, millilitres. The object meters (ITELMA WFW2, impulse
 * output "10") give 1 pulse per 10 litres (10000 ml); a "1 l/pulse" meter
 * would be 1000. The mechanical dial is finer, but the reed pulses every
 * 10 l to save contact life. */
#define VEDGA_ML_PER_PULSE_DEFAULT 10000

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
