idf_component_register(
    SRCS "wifi_service.cpp" "wifi_known_networks.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_event esp_http_server esp_netif esp_rom esp_timer esp_wifi json lwip nvs_flash
             portal_net task_config
    EMBED_FILES "portal/index.js" "portal/index.css"
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)

# Portal assets: portal/build_assets.py inlines index.css + index.js into one page and writes
# gzip -9 copies (reproducible, mtime 0). The identity copies stay embedded for clients that
# don't send Accept-Encoding: gzip.
idf_build_get_property(python PYTHON)
set(portal_src "${COMPONENT_DIR}/portal")
set(portal_out "${CMAKE_CURRENT_BINARY_DIR}/portal")
set(portal_generated
    "${portal_out}/portal_page.html"
    "${portal_out}/portal_page.html.gz"
    "${portal_out}/index.js.gz"
    "${portal_out}/index.css.gz")
add_custom_command(
    OUTPUT ${portal_generated}
    COMMAND ${python} "${portal_src}/build_assets.py" "${portal_src}" "${portal_out}"
    DEPENDS "${portal_src}/build_assets.py" "${portal_src}/index.html" "${portal_src}/index.js"
            "${portal_src}/index.css"
    COMMENT "Packing captive portal assets (inline + gzip -9)"
    VERBATIM)
add_custom_target(wifi_portal_assets DEPENDS ${portal_generated})
foreach(asset ${portal_generated})
    target_add_binary_data(${COMPONENT_LIB} "${asset}" BINARY DEPENDS wifi_portal_assets)
endforeach()
