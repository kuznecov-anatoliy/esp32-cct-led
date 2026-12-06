# mDNS (дублирование адреса именем cct-<id>.local, §16.1) — опция: компонент
# mdns в ESP-IDF v5.3 поставляется отдельно (espressif/mdns), поэтому по
# умолчанию выключен. При включении CONFIG_CCT_MDNS добавьте зависимость
# espressif/mdns в main/idf_component.yml — см. docs/OTA.md.
set(cct_ota_reqs cct_common cct_config cct_diag cct_input cct_link cct_wifi cct_web esp_http_server
                 esp_http_client app_update esp_timer esp_app_format)
if(CONFIG_CCT_MDNS)
    list(APPEND cct_ota_reqs mdns)
endif()

idf_component_register(
    SRCS "cct_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES ${cct_ota_reqs}
)
