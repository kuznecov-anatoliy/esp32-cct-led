# cct_ip — разбор IPv4 без ESP-IDF: нужен и прошивке (Wi-Fi, веб-интерфейс),
# и host-тестам. Поэтому отдельный компонент, а не часть cct_wifi.
idf_component_register(
    SRCS "cct_ip.c"
    INCLUDE_DIRS "include"
)
