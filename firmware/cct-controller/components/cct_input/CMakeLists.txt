idf_component_register(
    SRCS "cct_input.c" "cct_filter.c" "cct_hold.c" "cct_sim.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_common cct_config cct_logic cct_link esp_driver_gpio esp_timer
)
