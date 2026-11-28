idf_component_register(SRCS "main.c"
                            "meter.c"
                            "battery.c"
                            "ota.c"
                            "ota_file_parser.c"
                            "status_led.c"
                            "button.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES nvs_flash driver esp_timer esp_adc app_update led_strip esp_driver_usb_serial_jtag)
