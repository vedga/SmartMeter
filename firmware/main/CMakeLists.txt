idf_component_register(SRCS "main.c" "meter.c" "meter_lp.c" "battery.c"
                            "ota.c"
                            "ota_file_parser.c"
                            "sleep_mgr.c"
                            "pressure.c"
                            "storage.c"
                            "status_led.c"
                            "button.c"
                       INCLUDE_DIRS "."
                       REQUIRES ulp esp_driver_uart
                       PRIV_REQUIRES nvs_flash driver esp_timer esp_adc app_update led_strip esp_driver_usb_serial_jtag)

# Build the ULP pulse-counter program and embed it as ulp_meter.bin + ulp_meter.h.
# The third argument lists the component sources that include the generated header.
ulp_embed_binary(ulp_meter "ulp/main.c" "meter_lp.c")
