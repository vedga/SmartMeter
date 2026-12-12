idf_component_register(SRCS "main.c" "meter.c" "battery.c"
                            "ota.c"
                            "ota_file_parser.c"
                            "pressure.c"
                            "storage.c"
                            "status_led.c"
                            "button.c"
                            "net_mgr.c"
                            "report_mgr.c"
                            "time_sync.c"
                            "wake_mgr.c"
                       INCLUDE_DIRS "."
                                    # Needed by the LP program build (see
                                    # ulp_embed_binary below): main's include
                                    # dirs are passed to the LP build.
                                    "../components/lpc_core/include"
                                    "../components/lpc_hal/include"
                       REQUIRES ulp esp_driver_uart lpc_link wake_core calib_core time_core
                       PRIV_REQUIRES nvs_flash driver esp_timer esp_adc app_update led_strip esp_driver_usb_serial_jtag)

# Build the LP pulse-counter program (pure logic + hardware adapter) and embed
# it as ulp_lpc.bin + ulp_lpc.h. lpc_link.c on the HPC side declares the binary
# symbols and the shared block symbol (ulp_lpc_shared) itself.
ulp_embed_binary(ulp_lpc
                 "ulp/main.c ../components/lpc_core/lpc_core.c ../components/lpc_hal/lp/lpc_hal_lp.c"
                 "main.c")
