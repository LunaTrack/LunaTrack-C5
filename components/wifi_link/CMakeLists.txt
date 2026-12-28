# secrets.hpp next to this file is an optional, git-ignored development seed
# (copy secrets.hpp.example); production boards keep their credentials in NVS.
idf_component_register(SRCS "wifi_link.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_wifi esp_netif esp_event esp_timer nvs_flash)
