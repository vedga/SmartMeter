# ripple_core — pure math of the pressure-ripple burst.
#
# No ESP-IDF dependency on purpose: host tests build it for the Linux target
# (host_test/), the firmware uses it from main/pressure.c.
idf_component_register(SRCS "ripple_core.c"
                       INCLUDE_DIRS "include")
