/*
 * Board description: ESP32-C6-DevKitC-1-N8 (8 MB flash, ESP32-C6-WROOM-1).
 *
 * Console/flashing: UART0 via the on-board CH343 bridge (/dev/ttyACM0);
 * the native USB port (USB Serial/JTAG) stays free for JTAG debugging.
 * WS2812 on GPIO8 expects RGB byte order on this board.
 */
#pragma once

/* Human-readable board id (also used by the z2m converter via BoardType). */
#define VEDGA_BOARD_NAME "devkitc1"

/* 0xFC00 custom cluster, BoardType attribute (read-only). */
#define VEDGA_BOARD_TYPE 1

/* Basic cluster HWVersion attribute. */
#define VEDGA_HW_VERSION 1

/* Status LEDs. */
#define VEDGA_LED_RGB_GPIO 8
#define VEDGA_LED_FMT_RGB  1 /* 1 = RGB byte order, 0 = GRB */
#define VEDGA_HAS_AUX_LED  0
#define VEDGA_AUX_LED_GPIO (-1)

/* Reed (pulse) inputs, BOOT button, battery ADC. */
#define VEDGA_GPIO_METER1 0
#define VEDGA_GPIO_METER2 1
#define VEDGA_GPIO_BUTTON 9

#define VEDGA_BATTERY_ADC_GPIO 3

/* No voltage divider wired on this board yet: keep the ADC off so a floating
 * pin does not produce garbage readings. */
#define VEDGA_BATTERY_ADC_ENABLED 0

/* Zigbee OTA upgrade image type: must be unique per board variant so z2m
 * never delivers this image to another board. */
#define VEDGA_OTA_IMAGE_TYPE 0x0001

/* 1 = the only console is the native USB Serial/JTAG (no UART bridge);
 * 0 = UART0 via a USB-UART bridge. */
#define VEDGA_CONSOLE_USB 0
