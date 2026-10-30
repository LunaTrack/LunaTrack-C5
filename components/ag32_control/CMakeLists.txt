idf_component_register(SRCS "control_codec.cpp" "control_link.cpp" "ag32_link.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES board esp_driver_gpio esp_driver_uart esp_timer)
