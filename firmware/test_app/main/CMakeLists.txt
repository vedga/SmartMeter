idf_component_register(SRCS "test_lpc_target.c"
                       INCLUDE_DIRS "."
                                    "../../components/lpc_core/include"
                                    "../../components/lpc_hal/include"
                       REQUIRES unity lpc_link lpc_core esp_timer esp_hw_support freertos
                                esp_driver_gpio)

# Same LP program as the firmware: thin entry point + pure logic + adapter.
ulp_embed_binary(ulp_lpc
                 "../../main/ulp/main.c ../../components/lpc_core/lpc_core.c ../../components/lpc_hal/lp/lpc_hal_lp.c"
                 "test_lpc_target.c")
