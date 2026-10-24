# The credentials come from secrets.hpp next to this file, which is git-ignored.
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/secrets.hpp")
    message(FATAL_ERROR "components/wifi_link/secrets.hpp is missing: copy secrets.hpp.example next to it "
                        "and fill in the Wi-Fi credentials")
endif()

idf_component_register(SRCS "wifi_link.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash)
