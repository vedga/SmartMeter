# Host tests of the pure wall-clock math (no mocks needed: time_core has no
# hardware or IDF dependency at all).
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(COMPONENTS main)

list(APPEND EXTRA_COMPONENT_DIRS
     "${CMAKE_CURRENT_LIST_DIR}/..")

project(time_core_host_test)
