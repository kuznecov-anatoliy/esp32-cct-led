// Wi-Fi: STA (§11) и режим настройки по SoftAP (1.8 §11.4). Подключение только
// через события, без блокирующих ожиданий. Отсутствие Wi-Fi не влияет ни на
// входы, ни на PWM, ни на ESP-NOW в broadcast-режиме на фиксированном канале.

#include "cct_wifi.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "cct_config.h"
#include "cct_ip.h"

static const char *TAG = "wifi";

// Ступенчатый backoff §11.1 п.3: 1, 2, 5, 10, 30 с (максимум 30 с).
static const uint32_t kBackoffMs[] = {1000, 2000, 5000, 10000, 30000};
#define BACKOFF_STEPS (sizeof(kBackoffMs) / sizeof(kBackoffMs[0]))

// §11.3: после N неудачных попыток — штатный офлайн-режим.
#define WIFI_MAX_FAILED_ATTEMPTS 8

#define WIFI_MAX_SUBSCRIBERS 4

// §11.4: точка доступа настройки.
#define WIFI_AP_MAX_CLIENTS 4
// Сколько AP живёт после успешного подключения: столько, чтобы клиент успел
// прочитать итоговую страницу со своим IP.
#define WIFI_AP_GRACE_MS 8000
// Очередь команд задачи управления Wi-Fi (переключение режима делает только она).
#define WIFI_CTL_QUEUE_LEN 4
#define WIFI_CTL_STACK 3072

typedef enum {
    WIFI_CTL_OPEN_AP = 0,  // поднять точку доступа настройки
    WIFI_CTL_CLOSE_AP,     // закрыть точку доступа
    WIFI_CTL_AP_TIMEOUT,   // истёк срок ожидания клиента
} wifi_ctl_msg_t;

typedef struct {
    wifi_event_cb_t cb;
    void *ctx;
} subscriber_t;

static wifi_status_t s_status;
static subscriber_t s_subs[WIFI_MAX_SUBSCRIBERS];
static size_t s_subs_count;
static uint32_t s_fail_count;
static uint8_t s_last_channel;
static esp_timer_handle_t s_retry_timer;
static bool s_initialised;

// §11.4: состояние режима настройки.
static bool s_ap_on;
static uint8_t s_ap_clients;
static bool s_want_ap;      // отложенный запрос на AP (нельзя из обработчика событий)
static bool s_setup_mode;   // STA не пытается подключиться, идёт настройка
static bool s_boot_ap_pending;  // AP нужно поднять при первом STA_START после старта
static esp_timer_handle_t s_ap_timer;
static esp_timer_handle_t s_ap_grace_timer;
static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static bool s_ip_static;  // адрес задан вручную (§12)
static QueueHandle_t s_ctl_q;
static char s_ap_ssid[WIFI_SSID_MAX_LEN + 1];

// §10.12: временный выход из сети ради поиска Node по каналу.
static bool s_search;
static esp_timer_handle_t s_search_timer;


static void notify(cct_wifi_event_t ev, uint8_t channel)
{
    for (size_t i = 0; i < s_subs_count; ++i) {
        if (s_subs[i].cb != NULL) {
            s_subs[i].cb(ev, channel, s_subs[i].ctx);
        }
    }
}

esp_err_t wifi_subscribe(wifi_event_cb_t cb, void *ctx)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_subs_count >= WIFI_MAX_SUBSCRIBERS) {
        return ESP_ERR_NO_MEM;
    }
    s_subs[s_subs_count].cb = cb;
    s_subs[s_subs_count].ctx = ctx;
    ++s_subs_count;
    return ESP_OK;
}

// --- Режим настройки по SoftAP (§11.4) --------------------------------

static void ap_status_sync(void)
{
    s_status.ap_on = s_ap_on;
    s_status.ap_setup = s_setup_mode;
    s_status.ap_clients = s_ap_clients;
}

// Имя точки доступа: CCT-Setup-XXYYZZ по последним трём байтам MAC станции,
// чтобы имя на экране телефона совпадало с наклейкой и логом старта.
static void setup_ssid_build(void)
{
    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK) {
        (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);
    }
    (void)snprintf(s_ap_ssid, sizeof(s_ap_ssid), "CCT-Setup-%02X%02X%02X", mac[3], mac[4],
                   mac[5]);
}

// Срок жизни AP без клиентов. Перезапускается при подключении клиента: пока
// человек на странице, точка доступа не должна закрыться у него из-под рук.
static void setup_arm_timer(void)
{
    if (s_ap_timer == NULL) {
        return;
    }
    const cct_config_t *cfg = config_get();
    (void)esp_timer_stop(s_ap_timer);
    const uint64_t us = (uint64_t)cfg->ap_timeout_s * 1000000ull;
    (void)esp_timer_start_once(s_ap_timer, us);
}

static void ap_timer_cb(void *arg)
{
    (void)arg;
    const wifi_ctl_msg_t msg = WIFI_CTL_AP_TIMEOUT;
    (void)xQueueSend(s_ctl_q, &msg, 0);
}

static void ap_grace_cb(void *arg)
{
    (void)arg;
    const wifi_ctl_msg_t msg = WIFI_CTL_CLOSE_AP;
    (void)xQueueSend(s_ctl_q, &msg, 0);
}

// Поднять AP. Вызывается только из задачи wifi_ctl или из cli_task: смена
// режима Wi-Fi — блокирующая операция, её нельзя делать из обработчика событий.
static esp_err_t ap_raise(void)
{
    if (s_ap_on) {
        return ESP_OK;
    }
    // §11.4: точка доступа настройки — функция Hub. Страницу отдаёт только
    // Hub (§16.1 п.1), а поднятая AP фиксирует канал: esp_wifi_set_channel()
    // отклоняется, пока AP работает, поэтому обязательный поиск канала Hub
    // (§10.6.1) на Node стал бы невозможен — он навсегда остался бы на канале 1.
    if (config_build_role() == CCT_ROLE_NODE) {
        ESP_LOGW(TAG, "setup AP refused: node has no setup page (§11.4)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    // §11.4: AP разрешена только без связи с роутером. Иначе канал AP
    // разойдётся с каналом STA, а вслед за ним уедет ESP-NOW.
    if (s_status.connected) {
        ESP_LOGW(TAG, "setup AP refused: station is connected");
        return ESP_ERR_INVALID_STATE;
    }

    const cct_config_t *cfg = config_get();
    setup_ssid_build();

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_mode(APSTA): %s", esp_err_to_name(err));
        return err;
    }

    wifi_config_t ap;
    memset(&ap, 0, sizeof(ap));
    const size_t n = strnlen(s_ap_ssid, sizeof(ap.ap.ssid));
    memcpy(ap.ap.ssid, s_ap_ssid, n);
    ap.ap.ssid_len = (uint8_t)n;
    ap.ap.channel = cfg->espnow_ch;  // AP и ESP-NOW на одном канале
    ap.ap.authmode = WIFI_AUTH_OPEN;  // §11.4: страница не требует пароля
    ap.ap.max_connection = WIFI_AP_MAX_CLIENTS;
    err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config(AP): %s", esp_err_to_name(err));
        (void)esp_wifi_set_mode(WIFI_MODE_STA);
        return err;
    }
    // Канал задаётся ещё и явно: станция могла покинуть espnow_ch после
    // неудачных попыток подключения.
    (void)esp_wifi_set_channel(cfg->espnow_ch, WIFI_SECOND_CHAN_NONE);

    s_ap_on = true;
    s_setup_mode = true;
    s_ap_clients = 0;
    s_status.channel = cfg->espnow_ch;
    s_last_channel = cfg->espnow_ch;
    (void)snprintf(s_status.ap_ssid, sizeof(s_status.ap_ssid), "%s", s_ap_ssid);
    s_status.ap_ip[0] = '\0';
    if (s_ap_netif != NULL) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(s_ap_netif, &ip) == ESP_OK) {
            (void)snprintf(s_status.ap_ip, sizeof(s_status.ap_ip), IPSTR, IP2STR(&ip.ip));
        }
    }
    if (s_status.ap_ip[0] == '\0') {
        (void)snprintf(s_status.ap_ip, sizeof(s_status.ap_ip), "192.168.4.1");
    }
    setup_arm_timer();
    ap_status_sync();

    ESP_LOGI(TAG, "setup AP '%s' up on channel %u, http://%s/ (idle timeout %us)",
             s_status.ap_ssid, (unsigned)cfg->espnow_ch, s_status.ap_ip,
             (unsigned)cfg->ap_timeout_s);
    notify(WIFI_EVT_AP_STARTED, cfg->espnow_ch);
    return ESP_OK;
}

// Закрыть AP и вернуться к STA. Переключение режима перезапускает станцию,
// поэтому после закрытия связь восстанавливается по обычному backoff (§11.1 п.3).
static void ap_drop(void)
{
    if (s_ap_timer != NULL) {
        (void)esp_timer_stop(s_ap_timer);
    }
    if (s_ap_grace_timer != NULL) {
        (void)esp_timer_stop(s_ap_grace_timer);
    }
    if (!s_ap_on) {
        s_setup_mode = false;
        ap_status_sync();
        return;
    }
    const esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_on = false;
    s_setup_mode = false;
    s_ap_clients = 0;
    ap_status_sync();
    ESP_LOGI(TAG, "setup AP closed (%s)", esp_err_to_name(err));
    notify(WIFI_EVT_AP_STOPPED, s_status.channel);
}

esp_err_t wifi_setup_open(bool manual)
{
    if (!s_initialised) {
        return ESP_ERR_INVALID_STATE;
    }
    const cct_config_t *cfg = config_get();
    if (!manual && cfg->ap_enable == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_ap_on) {
        return ESP_OK;
    }
    return ap_raise();
}

esp_err_t wifi_setup_close(void)
{
    if (!s_initialised) {
        return ESP_ERR_INVALID_STATE;
    }
    ap_drop();
    return ESP_OK;
}

bool wifi_setup_active(void)
{
    return s_ap_on;
}

uint8_t wifi_setup_clients(uint8_t macs[][6], uint8_t max)
{
    if (!s_ap_on || macs == NULL || max == 0) {
        return 0;
    }
    wifi_sta_list_t list;
    memset(&list, 0, sizeof(list));
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return 0;
    }
    const uint8_t n = (list.num > max) ? max : (uint8_t)list.num;
    for (uint8_t i = 0; i < n; ++i) {
        memcpy(macs[i], list.sta[i].mac, 6);
    }
    return n;
}

const char *wifi_setup_ssid(void)
{
    return s_ap_ssid;
}

// Задача управления режимом Wi-Fi: все смены режима идут из неё, поэтому
// обработчик событий и esp_timer остаются неблокирующими.
static void wifi_ctl_task(void *arg)
{
    (void)arg;
    for (;;) {
        wifi_ctl_msg_t msg;
        if (xQueueReceive(s_ctl_q, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (msg) {
        case WIFI_CTL_OPEN_AP:
            if (wifi_setup_open(false) != ESP_OK) {
                // Не поднялась — не блокируем обычные попытки подключения.
                if (!s_status.offline) {
                    s_status.connecting = true;
                    esp_wifi_connect();
                }
            }
            break;
        case WIFI_CTL_CLOSE_AP:
            ap_drop();
            break;
        case WIFI_CTL_AP_TIMEOUT: {
            const cct_config_t *cfg = config_get();
            if (cfg->wifi_ssid[0] == '\0') {
                // Настроек нет: точка доступа — единственный способ их задать,
                // поэтому она остаётся (таймер перевзводится).
                setup_arm_timer();
                break;
            }
            ESP_LOGW(TAG, "setup AP idle for %us, back to station",
                     (unsigned)cfg->ap_timeout_s);
            ap_drop();
            s_fail_count = 0;
            s_status.offline = false;
            s_status.connecting = true;
            (void)esp_wifi_connect();
            break;
        }
        default:
            break;
        }
    }
}

static void retry_timer_cb(void *arg)
{
    (void)arg;
    // Вызывается из задачи esp_timer: esp_wifi_connect() не блокирует.
    if (s_want_ap) {
        // Смену режима делает задача wifi_ctl, а не таймер.
        const wifi_ctl_msg_t msg = WIFI_CTL_OPEN_AP;
        s_want_ap = false;
        if (xQueueSend(s_ctl_q, &msg, 0) == pdTRUE) {
            return;
        }
    }
    s_status.connecting = true;
    esp_wifi_connect();
}

// §10.12: страховочный вывод из поиска. Таймер не знает, чем занят
// вызывающий, поэтому просто возвращает станцию в сеть: если поиск к этому
// моменту уже закончился, флаг снят и обработчик ничего не делает.
static void search_timer_cb(void *arg)
{
    (void)arg;
    if (!s_search) {
        return;
    }
    ESP_LOGW(TAG, "search not finished in %u ms, back to station",
             (unsigned)WIFI_SEARCH_TIMEOUT_MS);
    s_search = false;
    if (s_status.connected) {
        return;
    }
    s_status.connecting = true;
    (void)esp_wifi_connect();
}

static void apply_ps_mode(void)
{
    const cct_config_t *cfg = config_get();
    const esp_err_t err = esp_wifi_set_ps((wifi_ps_type_t)cfg->ps_mode);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_ps(%u) failed: %s", (unsigned)cfg->ps_mode, esp_err_to_name(err));
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;

    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            if (!s_status.offline) {
                s_status.connecting = true;
                esp_wifi_connect();
            } else if (s_boot_ap_pending && !s_ap_on) {
                // §11.4: настроек нет — поднимаем точку доступа. Флаг снимается,
                // чтобы `wifi ap off` не отменялся следующей сменой режима.
                s_boot_ap_pending = false;
                const wifi_ctl_msg_t msg = WIFI_CTL_OPEN_AP;
                (void)xQueueSend(s_ctl_q, &msg, 0);
            }
            break;
        case WIFI_EVENT_AP_STACONNECTED: {
            if (s_ap_clients < UINT8_MAX) {
                ++s_ap_clients;
            }
            const wifi_event_ap_staconnected_t *ev =
                (const wifi_event_ap_staconnected_t *)data;
            setup_arm_timer();
            ap_status_sync();
            ESP_LOGI(TAG, "setup AP client joined %02x:%02x:%02x:%02x:%02x:%02x (clients=%u)",
                     ev != NULL ? ev->mac[0] : 0, ev != NULL ? ev->mac[1] : 0,
                     ev != NULL ? ev->mac[2] : 0, ev != NULL ? ev->mac[3] : 0,
                     ev != NULL ? ev->mac[4] : 0, ev != NULL ? ev->mac[5] : 0,
                     (unsigned)s_ap_clients);
            break;
        }
        case WIFI_EVENT_AP_STADISCONNECTED:
            if (s_ap_clients > 0) {
                --s_ap_clients;
            }
            setup_arm_timer();
            ap_status_sync();
            ESP_LOGI(TAG, "setup AP client left (clients=%u)", (unsigned)s_ap_clients);
            break;
        case WIFI_EVENT_STA_CONNECTED: {
            // Ассоциация есть, IP ещё нет: канал менять по-прежнему нельзя —
            // смена канала на этом шаге ломает DHCP.
            s_status.connecting = true;
            // Канал известен уже здесь; смена канала после переподключения к
            // роутеру ломает ESP-NOW, поэтому она логируется и рассылается (§10.6).
            uint8_t ch = 0;
            wifi_second_chan_t second;
            if (esp_wifi_get_channel(&ch, &second) == ESP_OK) {
                if (s_last_channel != 0 && s_last_channel != ch) {
                    ESP_LOGW(TAG, "channel changed %u->%u", (unsigned)s_last_channel, (unsigned)ch);
                    notify(WIFI_EVT_CHANNEL_CHANGED, ch);
                }
                s_last_channel = ch;
                s_status.channel = ch;
            }
            break;
        }
        case WIFI_EVENT_STA_DISCONNECTED: {
            s_status.connected = false;
            s_status.connecting = false;
            ++s_status.reconnects;
            const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)data;
            const uint32_t reason = (ev != NULL) ? ev->reason : 0u;
            notify(WIFI_EVT_DISCONNECTED, s_last_channel);

            if (s_search) {
                // §10.12: отключение ожидаемое — канал освобождаем для поиска.
                // Считать его неудачной попыткой нельзя: иначе backoff и
                // офлайн-режим (§11.3) включились бы прямо посреди прохода, и
                // Hub не вернулся бы в сеть сам.
                break;
            }

            if (s_status.offline) {
                break;
            }
            ++s_fail_count;
            if (s_fail_count >= WIFI_MAX_FAILED_ATTEMPTS) {
                // §11.3: остаёмся на фиксированном канале и работаем офлайн.
                s_status.offline = true;
                const cct_config_t *cfg = config_get();
                const esp_err_t ch_err =
                    esp_wifi_set_channel(cfg->espnow_ch, WIFI_SECOND_CHAN_NONE);
                ESP_LOGW(TAG, "offline mode after %u attempts (reason=%lu), channel=%u (%s)",
                         (unsigned)s_fail_count, (unsigned long)reason, (unsigned)cfg->espnow_ch,
                         esp_err_to_name(ch_err));
                // §11.4: роутер не отвечает (сменили SSID или пароль) — даём
                // возможность перенастроить сеть без кабеля. Режим меняет
                // задача wifi_ctl, здесь только отложенный запрос.
                if (cfg->ap_enable != 0 && !s_ap_on) {
                    s_want_ap = true;
                    if (s_retry_timer != NULL) {
                        (void)esp_timer_stop(s_retry_timer);
                        (void)esp_timer_start_once(s_retry_timer, 1000u * 1000u);
                    }
                }
                break;
            }

            size_t step = s_fail_count - 1u;
            if (step >= BACKOFF_STEPS) {
                step = BACKOFF_STEPS - 1u;
            }
            const uint32_t delay_ms = kBackoffMs[step];
            ESP_LOGW(TAG, "disconnected reason=%lu, retry in %lums", (unsigned long)reason,
                     (unsigned long)delay_ms);
            if (s_retry_timer != NULL) {
                (void)esp_timer_stop(s_retry_timer);
                (void)esp_timer_start_once(s_retry_timer, (uint64_t)delay_ms * 1000u);
            }
            break;
        }
        default:
            break;
        }
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        s_status.connected = true;
        s_status.connecting = false;
        s_status.offline = false;
        s_fail_count = 0;
        if (s_retry_timer != NULL) {
            (void)esp_timer_stop(s_retry_timer);
        }
        s_setup_mode = false;
        ap_status_sync();
        // §11.4: подключились к роутеру — даём клиенту дочитать итоговую
        // страницу с адресом и закрываем точку доступа настройки.
        if (s_ap_on && s_ap_grace_timer != NULL) {
            (void)esp_timer_stop(s_ap_grace_timer);
            (void)esp_timer_start_once(s_ap_grace_timer, (uint64_t)WIFI_AP_GRACE_MS * 1000u);
        }

        wifi_ap_record_t ap;
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
            (void)snprintf(s_status.ssid, sizeof(s_status.ssid), "%s", (const char *)ap.ssid);
        }
        s_status.rssi = rssi;

        uint8_t ch = 0;
        wifi_second_chan_t second;
        if (esp_wifi_get_channel(&ch, &second) == ESP_OK) {
            s_status.channel = ch;
            if (s_last_channel != 0 && s_last_channel != ch) {
                ESP_LOGW(TAG, "channel changed %u->%u", (unsigned)s_last_channel, (unsigned)ch);
                notify(WIFI_EVT_CHANNEL_CHANGED, ch);
            }
            s_last_channel = ch;
        }
        if (ev != NULL) {
            (void)snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&ev->ip_info.ip));
        }
        // §11.1 п.7: сообщение при подключении.
        ESP_LOGI(TAG, "connected ssid=%s ch=%u rssi=%d ip=%s", s_status.ssid,
                 (unsigned)s_status.channel, (int)rssi, s_status.ip);
        notify(WIFI_EVT_CONNECTED, s_status.channel);
    }
}

// §12: постоянный адрес вместо DHCP. Вызывается один раз в wifi_init —
// до esp_wifi_start, поэтому при подключении адрес уже задан и DHCP не нужен.
// Любая ошибка означает возврат к DHCP с WARN: устройство не должно остаться без
// адреса, иначе веб-интерфейс станет недоступен.
static void apply_ip_config(const cct_config_t *cfg)
{
    s_ip_static = false;
    if (cfg->ip_mode == 0u || cfg->ip_addr[0] == '\0') {
        return;
    }
    uint32_t addr = 0;
    uint32_t mask = 0;
    if (!ip_parse(cfg->ip_addr, &addr)) {
        ESP_LOGW(TAG, "ip_addr '%s' is not an address, using DHCP", cfg->ip_addr);
        return;
    }
    if (!ip_parse(cfg->ip_mask, &mask)) {
        mask = 0xFFFFFF00u;  // 255.255.255.0
    }
    esp_netif_ip_info_t info;
    memset(&info, 0, sizeof(info));
    // esp_netif_set_ip_info() ждёт адрес в сетевом порядке байт: без htonl()
    // 192.168.1.50 превращается в 50.1.168.192 (проверено на железе).
    info.ip.addr = htonl(addr);
    info.netmask.addr = htonl(mask);
    uint32_t gw = 0;
    if (cfg->ip_gw[0] != '\0' && ip_parse(cfg->ip_gw, &gw)) {
        info.gw.addr = htonl(gw);
    }

    const esp_err_t stop = esp_netif_dhcpc_stop(s_sta_netif);
    if (stop != ESP_OK && stop != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "dhcpc_stop: %s, using DHCP", esp_err_to_name(stop));
        return;
    }
    const esp_err_t set = esp_netif_set_ip_info(s_sta_netif, &info);
    if (set != ESP_OK) {
        ESP_LOGW(TAG, "set_ip_info: %s, using DHCP", esp_err_to_name(set));
        (void)esp_netif_dhcpc_start(s_sta_netif);
        return;
    }
    s_ip_static = true;
    char a[16];
    char m[16];
    char g[16];
    ip_format(addr, a, sizeof(a));
    ip_format(mask, m, sizeof(m));
    ip_format(gw, g, sizeof(g));
    ESP_LOGI(TAG, "static ip %s mask %s gw %s", a, m, (gw != 0u) ? g : "-");
}

esp_err_t wifi_init(void)
{
    if (s_initialised) {
        return ESP_OK;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    // §11.4: свой netif для точки доступа настройки — нужен её адрес и DHCP.
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    const cct_config_t *cfg = config_get();
    apply_ip_config(cfg);
    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    memcpy(wcfg.sta.ssid, cfg->wifi_ssid, sizeof(wcfg.sta.ssid));
    memcpy(wcfg.sta.password, cfg->wifi_password, sizeof(wcfg.sta.password));
    wcfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));

    const esp_timer_create_args_t targs = {
        .callback = retry_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    // §11.4: таймеры режима настройки.
    const esp_timer_create_args_t ap_args = {
        .callback = ap_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ap_idle",
    };
    ESP_ERROR_CHECK(esp_timer_create(&ap_args, &s_ap_timer));
    const esp_timer_create_args_t grace_args = {
        .callback = ap_grace_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ap_grace",
    };
    ESP_ERROR_CHECK(esp_timer_create(&grace_args, &s_ap_grace_timer));

    // §10.12: страховка поиска Node.
    const esp_timer_create_args_t search_args = {
        .callback = search_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_search",
    };
    ESP_ERROR_CHECK(esp_timer_create(&search_args, &s_search_timer));

    s_ctl_q = xQueueCreate(WIFI_CTL_QUEUE_LEN, sizeof(wifi_ctl_msg_t));
    if (s_ctl_q == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(wifi_ctl_task, "wifi_ctl", WIFI_CTL_STACK, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    s_status.started = false;
    s_status.offline = (cfg->wifi_ssid[0] == '\0');
    s_initialised = true;
    ESP_LOGI(TAG, "init: ssid='%s' ps=%u offline=%d", cfg->wifi_ssid, (unsigned)cfg->ps_mode,
             (int)s_status.offline);
    return ESP_OK;
}

esp_err_t wifi_start(void)
{
    if (!s_initialised) {
        return ESP_ERR_INVALID_STATE;
    }
    // §11.4: если настроек нет, точка доступа поднимается по первому STA_START.
    // Флаг ставится ДО start: событие обрабатывается асинхронно и может
    // прийти раньше, чем эта функция вернёт управление.
    const cct_config_t *cfg = config_get();
    if (cfg->wifi_ssid[0] == '\0' && cfg->ap_enable != 0 &&
        config_build_role() != CCT_ROLE_NODE) {
        s_boot_ap_pending = true;
    }

    const esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(err));
        return err;
    }
    s_status.started = true;
    apply_ps_mode();

    if (cfg->wifi_ssid[0] == '\0') {
        // §11.3: пустой SSID — штатный офлайн-режим без попыток подключения.
        s_status.offline = true;
        const esp_err_t ch = esp_wifi_set_channel(cfg->espnow_ch, WIFI_SECOND_CHAN_NONE);
        ESP_LOGI(TAG, "no credentials, offline mode on channel %u (%s)", (unsigned)cfg->espnow_ch,
                 esp_err_to_name(ch));
    }
    return ESP_OK;
}

esp_err_t wifi_connect(const char *ssid, const char *password)
{
    if (!s_initialised) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    if (ssid != NULL) {
        // Копирование, а не snprintf: SSID в ESP-IDF — ровно 32 байта без
        // обязательного терминатора, и snprintf по sizeof(wcfg.sta.ssid) молча
        // обрезал бы 32-символьный SSID до 31 (wifi_config_t.sta.ssid[32]).
        const size_t n = strnlen(ssid, sizeof(wcfg.sta.ssid));
        memcpy(wcfg.sta.ssid, ssid, n);
    }
    if (password != NULL) {
        (void)snprintf((char *)wcfg.sta.password, sizeof(wcfg.sta.password), "%s", password);
    }
    wcfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    const esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    if (err != ESP_OK) {
        return err;
    }
    // s_status.ssid — обычная C-строка, поэтому длина ограничивается явно.
    const size_t ssid_len = strnlen((const char *)wcfg.sta.ssid, sizeof(wcfg.sta.ssid));
    memcpy(s_status.ssid, wcfg.sta.ssid, ssid_len);
    s_status.ssid[ssid_len] = '\0';
    s_fail_count = 0;
    s_status.offline = (ssid_len == 0u);
    s_boot_ap_pending = false;  // новые учётные данные — авто-AP больше не нужен
    // §11.4: новые учётные данные — это выход из режима настройки. Точка
    // доступа закроется по таймеру после получения IP либо по бездействию.
    s_setup_mode = false;
    ap_status_sync();
    if (s_ap_on) {
        setup_arm_timer();
    }
    (void)esp_wifi_disconnect();
    if (!s_status.offline) {
        s_status.connecting = true;
        return esp_wifi_connect();
    }
    return ESP_OK;
}

esp_err_t wifi_scan(wifi_scan_cb_t cb, void *ctx, uint16_t *out_count)
{
    if (out_count != NULL) {
        *out_count = 0;
    }
    // Сканирование прерывает текущее соединение — предупреждение выводит CLI.
    wifi_scan_config_t scan_cfg;
    memset(&scan_cfg, 0, sizeof(scan_cfg));
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        return err;
    }
    uint16_t found = 0;
    if (esp_wifi_scan_get_ap_num(&found) != ESP_OK) {
        return ESP_FAIL;
    }
    // Статический буфер, а не стек: wifi_ap_record_t занимает ~130 байт, и
    // 16 записей (≈2 КБ) не помещаются в 4-КБ стек cli_task с запасом.
    // Функция вызывается только из cli_task, повторного входа нет.
    static wifi_ap_record_t records[WIFI_MAX_SCAN_RESULTS];
    uint16_t want = (found > WIFI_MAX_SCAN_RESULTS) ? (uint16_t)WIFI_MAX_SCAN_RESULTS : found;
    if (want == 0) {
        return ESP_OK;
    }
    if (esp_wifi_scan_get_ap_records(&want, records) != ESP_OK) {
        return ESP_FAIL;
    }
    for (uint16_t i = 0; i < want; ++i) {
        wifi_scan_entry_t e;
        memset(&e, 0, sizeof(e));
        (void)snprintf(e.ssid, sizeof(e.ssid), "%s", (const char *)records[i].ssid);
        e.channel = records[i].primary;
        e.rssi = records[i].rssi;
        e.secure = (records[i].authmode != WIFI_AUTH_OPEN);
        if (cb != NULL) {
            cb(&e, ctx);
        }
    }
    if (out_count != NULL) {
        *out_count = want;
    }
    return ESP_OK;
}

void wifi_get_status(wifi_status_t *out)
{
    if (out == NULL) {
        return;
    }
    *out = s_status;
    wifi_ap_record_t ap;
    if (s_status.connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        out->rssi = ap.rssi;
        out->channel = ap.primary;
    }
    out->attempts_failed = s_fail_count;
    out->ip_static = s_ip_static;
}

esp_err_t wifi_set_channel(uint8_t channel)
{
    if (channel < 1u || channel > 13u) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_status.started) {
        return ESP_ERR_INVALID_STATE;
    }
    // При подключении к роутеру канал задаёт точка доступа: переключать нельзя,
    // иначе станция потеряет сеть. Во время ассоциации или получения IP смена
    // канала так же рвёт соединение (§10.6). При поднятой точке доступа
    // настройки канал фиксирован: он совпадает с каналом ESP-NOW (§11.4).
    if (s_status.connected || s_status.connecting || s_ap_on) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_status.channel == channel) {
        return ESP_OK;
    }
    const esp_err_t err = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    if (err != ESP_OK) {
        return err;
    }
    const uint8_t prev = s_status.channel;
    s_status.channel = channel;
    // Умышленная смена канала (поиск Hub, §10.6.1) — это штатный шаг скана,
    // поэтому DEBUG: WARN остаётся за сменой канала роутером (on_sta_start).
    if (prev != 0u && prev != channel) {
        ESP_LOGD(TAG, "channel changed %u->%u", (unsigned)prev, (unsigned)channel);
    }
    s_last_channel = channel;
    notify(WIFI_EVT_CHANNEL_CHANGED, channel);
    return ESP_OK;
}

// --- §10.12: временный выход из сети ради поиска Node -----------------------

esp_err_t wifi_search_begin(void)
{
    if (!s_initialised || !s_status.started) {
        return ESP_ERR_INVALID_STATE;
    }
    // Точка доступа настройки фиксирует канал, как и подключение к роутеру.
    if (s_ap_on) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_search) {
        return ESP_OK;
    }
    s_search = true;
    // Отложенное переподключение по backoff больше не нужно: его место занимает
    // wifi_search_end().
    if (s_retry_timer != NULL) {
        (void)esp_timer_stop(s_retry_timer);
    }
    if (s_search_timer != NULL) {
        (void)esp_timer_stop(s_search_timer);
        (void)esp_timer_start_once(s_search_timer, (uint64_t)WIFI_SEARCH_TIMEOUT_MS * 1000u);
    }
    if (s_status.connected) {
        // Отключение придёт событием; канал освободится, когда станция уйдёт из
        // сети. Ждать нужно по wifi_get_status().connected.
        (void)esp_wifi_disconnect();
    }
    return ESP_OK;
}

esp_err_t wifi_search_channel(uint8_t channel)
{
    if (!s_search) {
        return ESP_ERR_INVALID_STATE;
    }
    if (channel < 1u || channel > WIFI_SEARCH_CH_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    if (err != ESP_OK) {
        return err;
    }
    s_status.channel = channel;
    s_last_channel = channel;
    // WIFI_EVT_CHANNEL_CHANGED не рассылается: это шаг поиска, а не смена канала
    // роутером. Иначе Hub пересобирал бы таблицу пиров на каждом из 26 шагов.
    return ESP_OK;
}

esp_err_t wifi_search_end(void)
{
    if (!s_search) {
        return ESP_OK;
    }
    s_search = false;
    if (s_search_timer != NULL) {
        (void)esp_timer_stop(s_search_timer);
    }
    // Backoff начинается заново: первая же попытка идёт через 1 с, а не через
    // 30 с, как было бы после серии «неудач» во время поиска.
    s_fail_count = 0;
    const cct_config_t *cfg = config_get();
    if (cfg->wifi_ssid[0] == '\0') {
        // Настроек нет: устройство и так офлайновое, его канал — espnow_ch.
        s_status.offline = true;
        (void)esp_wifi_set_channel(cfg->espnow_ch, WIFI_SECOND_CHAN_NONE);
        s_status.channel = cfg->espnow_ch;
        s_last_channel = cfg->espnow_ch;
        ESP_LOGW(TAG, "search finished, no credentials: offline on channel %u",
                 (unsigned)cfg->espnow_ch);
        return ESP_OK;
    }
    if (s_status.connected) {
        return ESP_OK;  // станция уже успела подключиться (страховочный таймер)
    }
    s_status.connecting = true;
    ESP_LOGI(TAG, "search finished, reconnecting to '%s'", cfg->wifi_ssid);
    return esp_wifi_connect();
}

bool wifi_search_active(void)
{
    return s_search;
}
