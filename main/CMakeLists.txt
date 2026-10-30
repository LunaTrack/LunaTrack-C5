# The production app: the supervisor of docs/SUPERVISOR.md on the shared
# components that the hw-test proved on the board.
idf_component_register(SRCS "main.cpp" "ag32_manager.cpp" "app_backend.cpp" "build_identity.cpp" "self_test.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES ag32_control ag32_images swd_programmer ota_update board config_store control_server device_key diag_log log_ring setup_portal spi_receiver status_led
                                  udp_forwarder wifi_link esp_app_format esp_timer esp_hw_support esp_system app_update
                                  spi_flash lwip esp_driver_gpio nvs_flash bootloader_support)
