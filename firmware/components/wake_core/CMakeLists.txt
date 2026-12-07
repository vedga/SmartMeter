# wake_core — pure logic of the HPC wake cycle.
#
# No ESP-IDF or peripheral headers: compiled into the HPC firmware and into
# the Linux-target host tests.
idf_component_register(SRCS "wake_core.c"
                       INCLUDE_DIRS "include")
