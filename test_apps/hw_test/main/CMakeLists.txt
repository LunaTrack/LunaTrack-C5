idf_component_register(SRCS "main.cpp" "control_client.cpp" "record_check.cpp" "stream_server.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES ag32_control spi_receiver udp_forwarder wifi_link esp_hw_support esp_timer lwip)
