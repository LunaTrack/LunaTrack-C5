idf_component_register(SRCS "control_server.cpp" "fv2_crypto.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES config_store diag_log udp_forwarder log_ring lwip mbedtls esp_timer esp_hw_support esp_system freertos log)
