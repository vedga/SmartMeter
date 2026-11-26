# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly.
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Trim mbedTLS to what the Zigbee stack needs.
list(PREPEND SDKCONFIG_DEFAULTS "sdkconfig.mbedtls_minimal" "sdkconfig.defaults")

# Keep the ESP-IDF app version (esp_app_desc_t.version) in sync with the ZCL
# firmware version. Single source of truth: main/app_config.h.
# Re-run the configure step when the version macro changes.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_LIST_DIR}/main/app_config.h")
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/main/app_config.h" VEDGA_FW_LINE
     REGEX "^#define VEDGA_FW_VERSION")
string(REGEX REPLACE ".*\"([0-9.]+)\".*" "\\1" VEDGA_FW_VERSION "${VEDGA_FW_LINE}")
if(NOT VEDGA_FW_VERSION)
    message(FATAL_ERROR "VEDGA_FW_VERSION not found in main/app_config.h")
endif()

project(vedga_water_meter VERSION ${VEDGA_FW_VERSION})
