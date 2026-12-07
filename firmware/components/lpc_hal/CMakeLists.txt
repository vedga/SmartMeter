# lpc_hal — peripheral adapter of the LP-core pulse counter.
#
# The implementation (lp/lpc_hal_lp.c) is compiled into the LP binary only,
# where it is listed as a ULP source by main/CMakeLists.txt; it cannot be built
# for the HPC because it uses LP-specific headers. For the HPC and for host
# tests this component therefore exports nothing but the interface header,
# which is what CMock mocks in components/lpc_core/host_test.
idf_component_register(INCLUDE_DIRS "include")
