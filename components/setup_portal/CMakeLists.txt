idf_component_register(SRCS "setup_portal.cpp" "captive_dns.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_http_server config_store diag_log wifi_link log_ring device_key lwip esp_timer esp_system
                                  esp_wifi freertos log espressif__mdns ota_update)

# The page's files are inlined into one and gzip-compressed at build time, then
# embedded as _binary_index_html_gz_start/_end (target_add_binary_data names the
# symbols after the file in the build directory).
idf_build_get_property(python PYTHON)

add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/index.html.gz
                   COMMAND ${python} ${CMAKE_CURRENT_SOURCE_DIR}/page/pack_page.py
                           ${CMAKE_CURRENT_SOURCE_DIR}/page/index.html ${CMAKE_CURRENT_BINARY_DIR}/index.html.gz
                   DEPENDS page/index.html page/setup.css page/pack_page.py
                           page/js/app.js page/js/status.js page/js/wifi.js page/js/device.js page/js/logs.js page/js/update.js
                   VERBATIM)
add_custom_target(setup_page_gz DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/index.html.gz)
add_dependencies(${COMPONENT_LIB} setup_page_gz)
target_add_binary_data(${COMPONENT_LIB} ${CMAKE_CURRENT_BINARY_DIR}/index.html.gz BINARY)
