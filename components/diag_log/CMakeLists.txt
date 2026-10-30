idf_component_register(SRCS "diag_log.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES log_ring nvs_flash esp_partition esp_timer esp_system esp_hw_support riscv freertos log)

# The panic handler goes through __wrap_esp_panic_handler first, which keeps
# the panic details for the next boot's FAULT record.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
