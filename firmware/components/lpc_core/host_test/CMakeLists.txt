# Host tests of the LP-core pulse counter logic.
#
# Built for the Linux target: IDF_TARGET=linux. The real lpc_hal component
# (header-only) is overridden by the CMock mock in ./mocks, which is listed in
# EXTRA_COMPONENT_DIRS after the real components, so it is discovered later.
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(COMPONENTS main)

list(APPEND EXTRA_COMPONENT_DIRS
     "${CMAKE_CURRENT_LIST_DIR}/.."
     "${CMAKE_CURRENT_LIST_DIR}/../../lpc_hal"
     "${CMAKE_CURRENT_LIST_DIR}/mocks")

project(lpc_core_host_test)
