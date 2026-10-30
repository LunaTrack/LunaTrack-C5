idf_component_register(SRCS "ota_update.cpp"
                    INCLUDE_DIRS "."
                    REQUIRES app_update freertos mbedtls
                    PRIV_REQUIRES esp_system lwip log esp_hw_support)
