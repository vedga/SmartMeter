# calib_core — pure calibration math of the pressure/temperature channels.
#
# No ESP-IDF dependency on purpose: host tests build it for the Linux target
# (host_test/), the firmware uses it from main/pressure.c.
idf_component_register(SRCS "calib_core.c"
                       INCLUDE_DIRS "include")
