// Wi-Fi: STA + режим настройки по SoftAP (§11, §10.6, 1.8 §11.4).
// Неблокирующее подключение, backoff, отслеживание канала.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MAX_SCAN_RESULTS 16
#define WIFI_SSID_MAX_LEN 32
#define WIFI_PASS_MAX_LEN 63

// Имя типа намеренно с префиксом cct_: wifi_event_t уже занят ESP-IDF
// (esp_wifi_types_generic.h), совпадение имён дало бы ошибку сборки.
typedef enum {
    WIFI_EVT_CONNECTED = 0,   // получен IP
    WIFI_EVT_DISCONNECTED,
    WIFI_EVT_CHANNEL_CHANGED, // канал сменился после переподключения (§10.6)
    WIFI_EVT_AP_STARTED,      // §11.4: точка доступа настройки поднята
    WIFI_EVT_AP_STOPPED,      // §11.4: режим настройки выключен
} cct_wifi_event_t;

typedef void (*wifi_event_cb_t)(cct_wifi_event_t event, uint8_t channel, void *ctx);

typedef struct {
    bool started;
    bool connected;
    bool connecting;     // идёт попытка подключения / ожидание IP
    bool offline;        // штатный офлайн-режим (§11.3)
    bool ap_on;          // точка доступа настройки поднята (§11.4)
    bool ap_setup;       // режим настройки: STA не пытается подключиться
    bool ip_static;      // адрес задан вручную (§12)
    uint8_t channel;
    int8_t rssi;
    uint32_t reconnects;
    uint32_t attempts_failed;
    uint8_t ap_clients;  // клиентов на точке доступа настройки
    char ssid[WIFI_SSID_MAX_LEN + 1];
    char ip[16];
    char ap_ssid[WIFI_SSID_MAX_LEN + 1];
    char ap_ip[16];
} wifi_status_t;

typedef struct {
    char ssid[WIFI_SSID_MAX_LEN + 1];
    uint8_t channel;
    int8_t rssi;
    bool secure;
} wifi_scan_entry_t;

// Инициализация: netif (STA и AP), event loop, esp_wifi_init. Подключение НЕ
// выполняется.
esp_err_t wifi_init(void);

// Запуск радио и асинхронного подключения. Пустой SSID → офлайн-режим (§11.3)
// и, если включён `ap_enable`, режим настройки по SoftAP (§11.4).
esp_err_t wifi_start(void);

// Новые учётные данные: применяются сразу, сохранение в NVS — на стороне
// вызывающего (§13.1). Выход из режима настройки выполняется здесь же.
esp_err_t wifi_connect(const char *ssid, const char *password);

// Сканирование. Блокирующее: вызывать из cli_task или задачи HTTP, не из задач
// света. cb вызывается для каждой найденной сети.
typedef void (*wifi_scan_cb_t)(const wifi_scan_entry_t *entry, void *ctx);
esp_err_t wifi_scan(wifi_scan_cb_t cb, void *ctx, uint16_t *out_count);

void wifi_get_status(wifi_status_t *out);

// Принудительная установка канала (Node ищет канал Hub, §10.6.1).
// Работает только в офлайн-режиме и только при закрытой точке доступа настройки.
// Возвращает ESP_ERR_INVALID_STATE, если радио не запущено, идёт подключение,
// станция уже подключена или поднята AP.
esp_err_t wifi_set_channel(uint8_t channel);

// --- Временный выход из сети: поиск Node по каналу (§10.12) ----------
// Hub не может переключать канал, пока подключён к роутеру, поэтому свежий
// Node (канал 1) его никогда не слышит. На время поиска Hub отключается от
// сети, перебирает каналы 1…13 и возвращается. Страница всё это время
// недоступна — это осознанная плата за первый контакт.

#define WIFI_SEARCH_CH_MAX 13u
// Страховка: если вызывающий не закончит поиск, Wi-Fi вернётся в сеть сам.
#define WIFI_SEARCH_TIMEOUT_MS 30000u

// Выйти из сети и разрешить смену канала. Возвращает ESP_ERR_INVALID_STATE,
// если радио не запущено или поднята точка доступа настройки (она фиксирует
// канал). Отключение асинхронное: дождаться нужно по wifi_get_status().
esp_err_t wifi_search_begin(void);

// Переключить канал во время поиска. Вне поиска — ESP_ERR_INVALID_STATE.
esp_err_t wifi_search_channel(uint8_t channel);

// Вернуться в сеть с сохранёнными учётными данными. Безопасна, если поиск не
// начинался.
esp_err_t wifi_search_end(void);

bool wifi_search_active(void);

// --- Режим настройки по SoftAP (§11.4) --------------------------------

// Поднять точку доступа настройки. manual=true — по команде `wifi ap on`:
// проверка `ap_enable` пропускается. При подключённой станции возвращает
// ESP_ERR_INVALID_STATE: AP разрешена только без связи с роутером.
esp_err_t wifi_setup_open(bool manual);

// Закрыть точку доступа и вернуться к обычной работе STA. Безопасна, если AP не
// поднята.
esp_err_t wifi_setup_close(void);

bool wifi_setup_active(void);

// Список клиентов точки доступа настройки (диагностика: кто подключён).
// Заполняет macs не более max записей, возвращает их число.
uint8_t wifi_setup_clients(uint8_t macs[][6], uint8_t max);

// Имя точки доступа настройки, например "CCT-Setup-7175E0". Строка живёт в
// статической памяти; до первого вызова может быть пустой.
const char *wifi_setup_ssid(void);

esp_err_t wifi_subscribe(wifi_event_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
