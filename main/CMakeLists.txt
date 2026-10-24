idf_component_register(SRCS "udp_forwarder.cpp" "wifi_link.cpp" "main.cpp" "control_client.cpp" "record_check.cpp" "spi_receiver.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_driver_gpio esp_driver_spi esp_driver_uart esp_timer esp_wifi esp_netif lwip nvs_flash)
