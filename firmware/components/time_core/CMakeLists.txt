# time_core — pure wall clock of the device (ZCL UTCTime from the RTC counter
# and the coordinator offset).
#
# No ESP-IDF dependency on purpose: host tests build it for the Linux target
# (host_test/), the firmware uses it from main/time_sync.c.
idf_component_register(SRCS "time_core.c"
                       INCLUDE_DIRS "include")
