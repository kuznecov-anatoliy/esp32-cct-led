idf_component_register(
    SRCS "cct_status.c" "cct_led_pattern.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_common cct_config cct_link cct_wifi esp_driver_gpio esp_driver_rmt esp_timer
)
