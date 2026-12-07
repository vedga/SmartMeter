# lpc_core — pure logic of the LP-core pulse counter.
#
# Compiled into the LP binary (listed as a ULP source by main/CMakeLists.txt)
# and into host tests for the Linux target. It must stay free of ESP-IDF and
# peripheral headers; all hardware access goes through lpc_hal.
idf_component_register(SRCS "lpc_core.c"
                       INCLUDE_DIRS "include"
                       REQUIRES lpc_hal)
