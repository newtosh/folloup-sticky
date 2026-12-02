idf_component_register(
    SRCS "todoist_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client esp_http_server esp-tls esp_hw_support esp_timer json nvs_flash
             recording_archive_service storage_service wifi_service
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
