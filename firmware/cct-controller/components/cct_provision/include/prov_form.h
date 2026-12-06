// Разбор тела application/x-www-form-urlencoded для страницы настройки
// (§11.4). Чистый C без ESP-IDF — покрыто host-тестами.

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PROV_FORM_MISSING = 0,  // поля в теле нет
    PROV_FORM_OK,           // найдено, декодировано и поместилось
    PROV_FORM_TOO_LONG,     // найдено, но не помещается в буфер
} prov_form_result_t;

// Декодирование %XX и '+' в ' '. Возвращает длину результата без терминатора.
// Обрезает по out_len - 1 всегда с завершающим нулём.
size_t prov_url_decode(const char *in, char *out, size_t out_len);

// Поиск поля key и декодирование значения. Первое совпадение выигрывает,
// как и в браузере. body == NULL или key == NULL → PROV_FORM_MISSING.
prov_form_result_t prov_form_get(const char *body, const char *key, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
