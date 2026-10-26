idf_component_register(SRCS "ag32_programmer.cpp" "probe_monitor.cpp" "riscv_debug.cpp" "swd_link.cpp"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_pcnt esp_timer
                    PRIV_REQUIRES board esp_driver_gpio esp_hw_support esp_rom freertos log soc)
