idf_component_register(SRCS "udp_forwarder.cpp" "discovery.cpp"
                    INCLUDE_DIRS "."
                    REQUIRES lwip mbedtls
                    PRIV_REQUIRES esp_hw_support)
