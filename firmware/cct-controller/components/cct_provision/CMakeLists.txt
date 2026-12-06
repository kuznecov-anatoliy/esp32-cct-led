idf_component_register(
    SRCS "cct_provision.c" "prov_form.c" "prov_dns.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_config cct_wifi cct_common esp_http_server lwip)
