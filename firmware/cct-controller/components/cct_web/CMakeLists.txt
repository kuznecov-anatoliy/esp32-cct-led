# cct_web — страница и API веб-интерфейса (§16.7). Сервер поднимает
# cct_ota; здесь только обработчики. prov_form переиспользуется как общий разбор
# application/x-www-form-urlencoded (у него же host-тесты).
#
# assets/wiring.png — схема подключения (§16.8), вшивается в образ:
# отдаётся по /wiring.png, внешние файлы устройству не нужны. Пересборка:
#   pwsh -File ../../../docs/wiring/build_wiring.ps1
idf_component_register(
    SRCS "cct_web.c" "web_page.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_common cct_config cct_diag cct_fade cct_input cct_ip cct_link cct_logic cct_pwm
             cct_status cct_wifi cct_provision esp_http_server esp_app_format app_update
    EMBED_FILES "assets/wiring.png"
)
