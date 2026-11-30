idf_component_register(
    SRCS "portal_net.cpp" "portal_send_core.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    REQUIRES esp_http_server
    PRIV_REQUIRES esp_timer heap log lwip freertos task_config
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
