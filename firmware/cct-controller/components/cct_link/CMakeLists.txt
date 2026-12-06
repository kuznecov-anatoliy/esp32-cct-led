idf_component_register(
    SRCS "cct_link.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_common cct_config cct_diag cct_fade cct_ip cct_proto cct_wifi esp_wifi esp_hw_support
)
