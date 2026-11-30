idf_component_register(
    SRCS "log_capture.cpp" "log_ring.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server esp_timer log esp_rom esp_system esp_hw_support xtensa portal_net
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
# lc_tail_write runs from IRAM with the cache possibly off: keep GCC from turning its byte loop
# into a memcpy call.
set_source_files_properties(log_ring.c PROPERTIES COMPILE_OPTIONS "-fno-tree-loop-distribute-patterns")
# Record abort() reasons in the RTC tail before the panic handler runs.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_system_abort"
                                                 "-Wl,--wrap=esp_panic_handler")
