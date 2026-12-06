idf_component_register(
    SRCS "cct_config.c" "cct_params.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_common cct_ip cct_logic nvs_flash
)
