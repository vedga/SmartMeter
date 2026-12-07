# On-target tests of the LP-core pulse counter and its HPC link.
#
# A standalone project: it pulls the firmware components but not the firmware
# application (no Zigbee, no sensors), so a test run is fast and the LP program
# is exercised on the real hardware with a real LP timer.
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../components")

project(test_app)
