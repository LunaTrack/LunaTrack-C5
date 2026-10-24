# The production app builds on the shared components that the hw-test proved
# on the board.
idf_component_register(SRCS "main.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES ag32_control spi_receiver udp_forwarder wifi_link)
