idf_component_register(
    SRCS "cct_fade.c" "cct_fade_task.c"
    INCLUDE_DIRS "include"
    # cct_fade.c — чистый C без ESP-IDF (§15.1); cct_fade_task.c — задача на FreeRTOS.
    REQUIRES cct_common cct_pwm cct_config esp_timer
)
