idf_component_get_property(lpc_hal_dir lpc_hal COMPONENT_OVERRIDEN_DIR)

idf_component_mock(INCLUDE_DIRS "${lpc_hal_dir}/include"
                   MOCK_HEADER_FILES "${lpc_hal_dir}/include/lpc_hal.h")
