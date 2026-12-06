idf_component_register(
    SRCS "cct_cli.c"
    INCLUDE_DIRS "include"
    REQUIRES cct_common cct_config cct_diag cct_input cct_fade cct_logic cct_link cct_ota cct_pwm
             cct_status cct_wifi esp_driver_usb_serial_jtag esp_app_format esp_timer
)
