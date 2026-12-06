idf_component_register(
    SRCS "cct_pwm.c" "cct_gamma.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_common esp_driver_ledc esp_driver_gpio
)
