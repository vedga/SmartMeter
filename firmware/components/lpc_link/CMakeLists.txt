# lpc_link — HPC side of the LP-core pulse counter (shared state, timer
# requests, safety net). Depends on lpc_core for the shared memory layout.
idf_component_register(SRCS "lpc_link.c"
                       INCLUDE_DIRS "include"
                       REQUIRES lpc_core ulp esp_timer esp_hw_support freertos esp_driver_gpio log esp_common)
