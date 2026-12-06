// Веб-интерфейс настройки (§16.7).
//
// Модуль владеет не сервером, а его содержимым: HTTP-сервер на порту 80 поднимает
// cct_ota (только при подключённой станции), а cct_web регистрирует на нём свои
// обработчики. Это принципиально: порт 80 один, и два httpd_start на нём
// невозможны — тот же приём уже используется связкой cct_provision/cct_ota (§11.4).
//
// Здесь же живут общие HTTP-хелперы (авторизация, JSON, чтение тела запроса),
// потому что ими пользуются и веб-интерфейс, и приём прошивки.

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

// Сколько раз параметров отдаёт страница — для тестов и лога.
esp_err_t web_init(void);

// Регистрация обработчиков на уже запущенном сервере (зовёт cct_ota из start_server).
esp_err_t web_register_httpd(httpd_handle_t server);

// --- Общие HTTP-хелперы (используются и cct_ota) ------------------------------

// §16.1: HTTP Basic admin:<ota_password>. Пустой пароль — доступ без авторизации.
bool web_check_auth(httpd_req_t *req);

// То же, но при отказе отправляет 401 с WWW-Authenticate и возвращает ESP_FAIL.
esp_err_t web_require_auth(httpd_req_t *req);

// Ответ в JSON. status == NULL — код 200.
esp_err_t web_send_json(httpd_req_t *req, const char *status, const char *body);

// Прочитать тело запроса целиком (не более cap - 1 байт). Возвращает длину или -1.
int web_read_body(httpd_req_t *req, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
