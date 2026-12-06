idf_component_register(
    SRCS "cct_wifi.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_config cct_ip esp_wifi esp_netif esp_event esp_timer
)
