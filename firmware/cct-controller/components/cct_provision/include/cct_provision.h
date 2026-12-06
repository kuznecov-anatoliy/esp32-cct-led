// Страница настройки Wi-Fi на точке доступа (§11.4).
// Сервер поднимается и опускается по событиям cct_wifi (AP_STARTED/AP_STOPPED).

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Подписка на события Wi-Fi. Вызывать до wifi_start().
esp_err_t provision_init(void);

// Явное управление сервером (обычно не нужно: его ведёт подписка).
esp_err_t provision_start(void);
void provision_stop(void);
bool provision_active(void);

#ifdef __cplusplus
}
#endif
