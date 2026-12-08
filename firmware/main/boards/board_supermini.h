/*
 * Board description: ESP32-C6 Super Mini (ESP32-C6FH4, 4 MB embedded flash).
 *
 * Console/flashing: native USB Serial/JTAG only (no UART bridge). Note: the
 * USB-Serial/JTAG DTR/RTS lines are wired to reset/boot straps, so opening
 * the CDC port with a plain terminal resets the chip into download mode —
 * see AGENTS.md. WS2812 on GPIO8 expects GRB byte order on this board; the
 * plain blue LED sits on GPIO15 (strapping pin, wired to the LED on the
 * board, safe to drive after boot).
 */
#pragma once

/* Human-readable board id (also used by the z2m converter via BoardType). */
#define VEDGA_BOARD_NAME "supermini"

/* 0xFC00 custom cluster, BoardType attribute (read-only). */
#define VEDGA_BOARD_TYPE 2

/* Basic cluster HWVersion attribute. */
#define VEDGA_HW_VERSION 2

/* Status LEDs. AUX LED is configured but stays off by default. */
#define VEDGA_LED_RGB_GPIO 8
#define VEDGA_LED_FMT_RGB  0 /* 1 = RGB byte order, 0 = GRB */
#define VEDGA_HAS_AUX_LED  1
#define VEDGA_AUX_LED_GPIO 15

/* Reed (pulse) inputs, BOOT button, battery ADC. */
#define VEDGA_GPIO_METER1 0
#define VEDGA_GPIO_METER2 1
#define VEDGA_GPIO_BUTTON 9

#define VEDGA_BATTERY_ADC_GPIO 3

/* Voltage divider from BAT to GPIO3 is wired (2026-11): ratio calibrated
 * against a multimeter (pack 3972.5 mV / pin 1571 mV -> 2.529). */
#define VEDGA_BATTERY_ADC_ENABLED 1
#define VEDGA_BATTERY_DIVIDER_NUM 253
#define VEDGA_BATTERY_DIVIDER_DEN 100

/* Zigbee OTA upgrade image type: must be unique per board variant so z2m
 * never delivers this image to another board. */
#define VEDGA_OTA_IMAGE_TYPE 0x0002

/* 1 = the only console is the native USB Serial/JTAG (no UART bridge);
 * 0 = UART0 via a USB-UART bridge. */
/* Console follows the build variant: the debug build (VEDGA_DEBUG=1) uses
 * the native USB Serial/JTAG; the release build has no console and powers
 * the USB pad down (field safety: an enabled pad keeps the CDC download-mode
 * trap alive). */
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#define VEDGA_CONSOLE_USB 1
#else
#define VEDGA_CONSOLE_USB 0
#endif
