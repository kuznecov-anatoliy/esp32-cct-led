idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS ""
    REQUIRES cct_common cct_config cct_diag cct_fade cct_input cct_cli cct_link cct_ota cct_pwm
             cct_status cct_wifi cct_provision cct_web nvs_flash esp_app_format esp_timer app_update
             esp_hw_support
)
