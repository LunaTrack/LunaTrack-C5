idf_component_register(SRCS "spi_receiver.cpp"
                    INCLUDE_DIRS "."
                    REQUIRES lwip
                    PRIV_REQUIRES board esp_driver_gpio esp_driver_spi esp_hw_support
                    LDFRAGMENTS linker.lf)
