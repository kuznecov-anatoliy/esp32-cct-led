// OTA по Wi-Fi (§16). Модель push: устройство само поднимает HTTP-сервер,
// образ заливается «на устройство» из браузера или curl; интернет не нужен.
//
// Ключевые свойства, которые здесь обеспечиваются:
//  * пишется только НЕактивный слот, работающее приложение не меняется (§16.4 п.1);
//  * образ не буферизуется целиком в RAM — только потоковая запись чанками;
//  * чужой образ (node.bin) отвергается до активации слота (§16.3 п.4);
//  * приём не влияет на свет: задача httpd имеет приоритет 3, fade (5) и
//    input (4) её вытесняют (§16.1 п.4).

#include "cct_ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#include "cct_config.h"
#include "cct_diag.h"
#include "cct_input.h"
#include "cct_link.h"
#include "cct_web.h"
#include "cct_wifi.h"

#if CONFIG_CCT_MDNS
#include "mdns.h"
#endif

static const char *TAG = "ota";

#define OTA_IO_BUFFER 4096
#define OTA_BOUNDARY_MAX 72
// Сколько подряд пустых ожиданий данных (по recv_wait_timeout httpd, 5 с)
// допускается до отмены приёма. Без этого «зависший» клиент, не закрывая
// соединение, держал бы обработчик и флаг s_receiving бесконечно — повторная
// загрузка получала бы 409 до перезагрузки устройства.
#define OTA_RECV_TIMEOUT_MAX 12
// Порт 80 может быть ещё занят сервером настройки (§11.4): после успешного
// провижининга он живёт несколько секунд, пока клиент читает итоговую страницу.
// Поэтому неудачный httpd_start не фатален — несколько повторных попыток.
#define OTA_SERVER_RETRY_MAX 4
#define OTA_SERVER_RETRY_MS 3000
#define OTA_PROJECT_NAME "cct-controller"
// §16.3 п.4: принимается только образ, собранный для текущей роли. В сборке
// Hub это суффикс "-hub", в сборке Node — "-node": node.bin на Hub
// и hub.bin на Node отвергаются до активации слота. С 1.9.1 сервер
// поднимается на обеих ролях; у Node он отдаёт только форму загрузки, /status
// и /ota — веб-интерфейса настроек у исполнителя нет (docs/OTA.md).
//
// 1.11: роли переименованы (Master -> Hub, Slave -> Node), суффикс версии
// сменился. Старый суффикс принимается наравне с новым: иначе плату с 1.10.x
// нельзя было бы обновить по воздуху — её страж ждёт "-master"/"-slave" и
// отверг бы первый же образ 1.11. Роль при этом по-прежнему своя: чужой
// суффикс отвергается в обе стороны.
#if defined(CONFIG_CCT_ROLE_NODE)
#define OTA_ROLE_SUFFIX     "-node"
#define OTA_ROLE_SUFFIX_OLD "-slave"
#define OTA_ROLE_NAME       "node"
#else
#define OTA_ROLE_SUFFIX     "-hub"
#define OTA_ROLE_SUFFIX_OLD "-master"
#define OTA_ROLE_NAME       "hub"
#endif

static httpd_handle_t s_server;
static bool s_enabled;
static bool s_receiving;
static ota_state_t s_state = OTA_STATE_DISABLED;
static uint32_t s_received;
static uint32_t s_total;
static esp_timer_handle_t s_reboot_timer;
static esp_timer_handle_t s_valid_timer;
static esp_timer_handle_t s_srv_retry_timer;
static uint8_t s_srv_retry_left;

const char *ota_state_name(ota_state_t state)
{
    switch (state) {
    case OTA_STATE_DISABLED:
        return "disabled";
    case OTA_STATE_OFFLINE:
        return "offline";
    case OTA_STATE_READY:
        return "ready";
    case OTA_STATE_RECEIVING:
        return "receiving";
    case OTA_STATE_ERROR:
        return "error";
    default:
        return "unknown";
    }
}

// --- Утилиты -----------------------------------------------------------------

static void reboot_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "rebooting now");
    esp_restart();
}

static void valid_timer_cb(void *arg)
{
    (void)arg;
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "image confirmed valid, rollback cancelled");
    } else {
        ESP_LOGW(TAG, "cannot confirm image: %s", esp_err_to_name(err));
    }
}

static void schedule_reboot(void)
{
    if (s_reboot_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = reboot_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ota_reboot",
        };
        if (esp_timer_create(&args, &s_reboot_timer) != ESP_OK) {
            ESP_LOGW(TAG, "cannot create reboot timer, rebooting immediately");
            esp_restart();
            return;
        }
    }
    (void)esp_timer_start_once(s_reboot_timer, (uint64_t)OTA_REBOOT_DELAY_MS * 1000u);
}

static size_t httpd_get_header(httpd_req_t *req, const char *name, char *buf, size_t len)
{
    const size_t hdr_len = httpd_req_get_hdr_value_len(req, name);
    if (hdr_len == 0 || hdr_len + 1 > len) {
        return 0;
    }
    if (httpd_req_get_hdr_value_str(req, name, buf, len) != ESP_OK) {
        return 0;
    }
    return hdr_len;
}

// --- HTML и /status ----------------------------------------------------------

static esp_err_t handler_status(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    wifi_status_t wifi;
    wifi_get_status(&wifi);

    // Имя сцены берётся из нумерации: Node не хранит чужие названия, а JSON
    // должен оставаться стабильным для скриптов (§16.7).
    char scene_name[16];
    const uint8_t scene = input_last_scene();
    if (scene == 0u) {
        (void)snprintf(scene_name, sizeof(scene_name), "OFF");
    } else {
        (void)snprintf(scene_name, sizeof(scene_name), "SCENE_%u", (unsigned)scene);
    }

    // Счётчики ESP-NOW в том же ответе: у Node нет страницы настроек, и без них
    // состояние радиолинка снаружи не видно вообще (разбор связи 1.11.1).
    const uint32_t tx_ok = diag_get(CCT_STAT_TX_OK);
    const uint32_t tx_fail = diag_get(CCT_STAT_TX_FAIL);
    const uint32_t skips = diag_get(CCT_STAT_SEQ_SKIPS);
    const uint32_t bad = diag_get(CCT_STAT_RX_BAD_LEN) + diag_get(CCT_STAT_RX_BAD_VER) +
                         diag_get(CCT_STAT_RX_BAD_RANGE) + diag_get(CCT_STAT_RX_BAD_CRC);

    char body[448];
    (void)snprintf(body, sizeof(body),
                   "{\"app\":\"%s\",\"ver\":\"%s\",\"slot\":\"%s\",\"uptime_s\":%lu,"
                   "\"mode\":\"%s\",\"rssi\":%d,\"ch\":%u,\"tx\":%lu,\"txf\":%lu,"
                   "\"skips\":%lu,\"bad\":%lu,\"ota\":\"%s\",\"received\":%lu,\"total\":%lu}",
                   OTA_PROJECT_NAME, desc->version,
                   (running != NULL) ? running->label : "?", (unsigned long)diag_uptime_s(),
                   scene_name, (int)wifi.rssi, (unsigned)wifi.channel, (unsigned long)tx_ok,
                   (unsigned long)tx_fail, (unsigned long)skips, (unsigned long)bad,
                   ota_state_name(s_state), (unsigned long)s_received, (unsigned long)s_total);
    return web_send_json(req, NULL, body);
}

// --- POST /ota ---------------------------------------------------------------

// Разбор Content-Type: нужно только значение boundary (§16.3 п.1).
static bool parse_boundary(const char *content_type, char *out, size_t out_len)
{
    const char *p = strstr(content_type, "boundary=");
    if (p == NULL) {
        return false;
    }
    p += strlen("boundary=");
    if (*p == '"') {
        ++p;
    }
    size_t n = 0;
    while (*p != '\0' && *p != '"' && *p != ';' && *p != '\r' && *p != '\n' && n + 1 < out_len) {
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n > 0;
}

// Заканчивается ли version на suffix. Пустой суффикс и version короче суффикса
// не совпадают: иначе сравнение с пустой строкой всегда истинно.
static bool version_has_suffix(const char *version, size_t vlen, const char *suffix)
{
    const size_t slen = strlen(suffix);
    return slen > 0 && vlen > slen && strncmp(version + vlen - slen, suffix, slen) == 0;
}

static bool image_matches_role(const esp_app_desc_t *desc)
{
    // §16.3 п.4: project_name = "cct-controller" и version с суффиксом роли
    // ("-hub" / "-node" или прежние "-master" / "-slave", см. OTA_ROLE_SUFFIX).
    // project_name приходит из CMake project() и всегда короче 32 байт, поэтому
    // strcmp безопасен; при более длинном имени буфер был бы без терминатора.
    if (strcmp(desc->project_name, OTA_PROJECT_NAME) != 0) {
        ESP_LOGW(TAG, "wrong project_name '%s'", desc->project_name);
        return false;
    }
    const size_t vlen = strnlen(desc->version, sizeof(desc->version));
    if (!version_has_suffix(desc->version, vlen, OTA_ROLE_SUFFIX) &&
        !version_has_suffix(desc->version, vlen, OTA_ROLE_SUFFIX_OLD)) {
        ESP_LOGW(TAG, "version '%s' has no '%s' suffix: not a %s build", desc->version,
                 OTA_ROLE_SUFFIX, OTA_ROLE_NAME);
        return false;
    }
    return true;
}

// Приём тела запроса: заголовки части разбираются в буфере, затем ровно
// image_size байт пишутся в слот потоком (без полной буферизации образа).
static esp_err_t ota_receive(httpd_req_t *req, size_t content_len, const char *boundary)
{
    const size_t boundary_len = strlen(boundary);
    // Хвост multipart: "\r\n--<boundary>--\r\n" → 2 + 2 + len + 2 + 2.
    const size_t trailer_len = boundary_len + 8u;
    if (content_len <= trailer_len) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
    }

    uint8_t *buf = malloc(OTA_IO_BUFFER);
    if (buf == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    // 1. Читаем до конца заголовков части: \r\n\r\n.
    size_t filled = 0;
    size_t header_end = 0;
    bool headers_done = false;
    int timeouts = 0;
    while (filled < OTA_IO_BUFFER - 1u) {
        const int n = httpd_req_recv(req, (char *)buf + filled, OTA_IO_BUFFER - 1u - filled);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > OTA_RECV_TIMEOUT_MAX) {
                free(buf);
                diag_inc(CCT_STAT_OTA_ABORTED);
                ESP_LOGW(TAG, "no data while reading part headers, aborting");
                return httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "recv timeout");
            }
            continue;
        }
        if (n <= 0) {
            free(buf);
            diag_inc(CCT_STAT_OTA_ABORTED);
            return httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "recv failed");
        }
        timeouts = 0;
        filled += (size_t)n;
        for (size_t i = 0; i + 3u < filled; ++i) {
            if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
                header_end = i + 4u;
                headers_done = true;
                break;
            }
        }
        if (headers_done) {
            break;
        }
    }
    if (!headers_done) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad multipart headers");
    }

    // 2. Проверяем, что поле называется firmware (§16.3). Разбор идёт по копии
    // заголовков: в buf сразу за \r\n\r\n лежит первый байт образа, и
    // терминатор, записанный поверх него, испортил бы magic образа (0xE9).
    char part_hdr[512];
    if (header_end >= sizeof(part_hdr)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "multipart headers too long");
    }
    memcpy(part_hdr, buf, header_end);
    part_hdr[header_end] = '\0';
    if (strstr(part_hdr, "name=\"firmware\"") == NULL) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "field firmware not found");
    }

    // 3. Размер образа известен заранее: Content-Length − заголовки − хвост.
    if (content_len < header_end + trailer_len) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad content length");
    }
    const size_t image_size = content_len - header_end - trailer_len;

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        free(buf);
        diag_inc(CCT_STAT_OTA_ABORTED);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no ota slot");
    }
    if (image_size > target->size) {
        // §16.3 п.1: больше слота — 413 без единой записи во флеш.
        free(buf);
        ESP_LOGW(TAG, "image %u > slot %u", (unsigned)image_size, (unsigned)target->size);
        httpd_resp_set_status(req, "413 Payload Too Large");
        return web_send_json(req, "413 Payload Too Large",
                         "{\"ok\":false,\"error\":\"image_too_large\"}");
    }

    // §16.3 п.3: если текущий образ в PENDING_VERIFY, esp_ota_begin() откажет —
    // сначала подтверждаем его.
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running != NULL && esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        (void)esp_ota_mark_app_valid_cancel_rollback();
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, image_size, &handle);
    if (err != ESP_OK) {
        free(buf);
        diag_inc(CCT_STAT_OTA_ABORTED);
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin failed");
    }

    ESP_LOGI(TAG, "start size=%u slot=%s", (unsigned)image_size, target->label);
    s_received = 0;
    s_total = (uint32_t)image_size;

    // 4. В буфере уже лежит начало данных (а для маленького файла — и хвост).
    const size_t data_in_buf = filled - header_end;
    const size_t img_in_buf = (data_in_buf > image_size) ? image_size : data_in_buf;
    if (img_in_buf > 0) {
        err = esp_ota_write(handle, buf + header_end, img_in_buf);
        if (err != ESP_OK) {
            goto fail;
        }
        s_received = (uint32_t)img_in_buf;
    }
    // Хвост multipart, попавший в тот же буфер (маленький образ). Если его не
    // учесть, шаг 6 ждал бы с сокета байты, которые уже прочитаны, — таймаут и
    // отмена исправной загрузки.
    const size_t tail_in_buf = data_in_buf - img_in_buf;

    // 5. Остальное — потоком.
    uint32_t next_log = 25;
    timeouts = 0;
    while (s_received < s_total) {
        const size_t want = (s_total - s_received > OTA_IO_BUFFER) ? OTA_IO_BUFFER
                                                                   : (size_t)(s_total - s_received);
        const int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > OTA_RECV_TIMEOUT_MAX) {
                ESP_LOGW(TAG, "no data at %u/%u, aborting", (unsigned)s_received,
                         (unsigned)s_total);
                goto fail;
            }
            continue;
        }
        if (n <= 0) {
            ESP_LOGW(TAG, "recv interrupted at %u/%u", (unsigned)s_received, (unsigned)s_total);
            goto fail;
        }
        timeouts = 0;
        err = esp_ota_write(handle, buf, (size_t)n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            goto fail;
        }
        s_received += (uint32_t)n;

        const uint32_t pct = (uint32_t)((uint64_t)s_received * 100u / s_total);
        if (pct >= next_log) {
            ESP_LOGI(TAG, "progress %u%% (%u/%u)", (unsigned)pct, (unsigned)s_received,
                     (unsigned)s_total);
            next_log = ((pct / 25u) + 1u) * 25u;
        }
    }

    // 6. Хвост multipart: проверяем, что данные закончились границей.
    {
        uint8_t tail[96];
        size_t tail_len = 0;
        if (tail_in_buf > 0) {
            const size_t copy = (tail_in_buf < sizeof(tail)) ? tail_in_buf : sizeof(tail);
            memcpy(tail, buf + header_end + img_in_buf, copy);
            tail_len = copy;
        }
        timeouts = 0;
        while (tail_len < trailer_len && tail_len < sizeof(tail)) {
            const int n = httpd_req_recv(req, (char *)tail + tail_len, sizeof(tail) - tail_len);
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++timeouts > OTA_RECV_TIMEOUT_MAX) {
                    break;
                }
                continue;
            }
            if (n <= 0) {
                break;
            }
            timeouts = 0;
            tail_len += (size_t)n;
        }
        if (tail_len >= 4u && memcmp(tail, "\r\n--", 4) != 0) {
            ESP_LOGW(TAG, "unexpected trailer (image may be truncated)");
            goto fail;
        }
        if (tail_len < 4u) {
            ESP_LOGW(TAG, "no multipart trailer (%u bytes)", (unsigned)tail_len);
            goto fail;
        }
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        // esp_ota_end() уже освободил handle при ошибке.
        handle = 0;
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        goto fail;
    }
    handle = 0;

    // 7. Проверка образа ДО активации слота (§16.3 п.4).
    esp_app_desc_t new_desc;
    if (esp_ota_get_partition_description(target, &new_desc) != ESP_OK) {
        ESP_LOGE(TAG, "cannot read image description");
        diag_inc(CCT_STAT_OTA_ABORTED);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no image description");
    }
    if (!image_matches_role(&new_desc)) {
        diag_inc(CCT_STAT_OTA_ABORTED);
        free(buf);
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"wrong_image\"}");
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_boot_partition: %s", esp_err_to_name(err));
        diag_inc(CCT_STAT_OTA_ABORTED);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "activation failed");
    }

    diag_inc(CCT_STAT_OTA_OK);
    s_state = OTA_STATE_READY;
    ESP_LOGI(TAG, "done ver=%s slot=%s, rebooting", new_desc.version, target->label);
    free(buf);

    char body[128];
    (void)snprintf(body, sizeof(body), "{\"ok\":true,\"ver\":\"%s\",\"reboot_in_ms\":%d}",
                   new_desc.version, OTA_REBOOT_DELAY_MS);
    const esp_err_t send_err = web_send_json(req, NULL, body);
    schedule_reboot();
    return send_err;

fail:
    if (handle != 0) {
        (void)esp_ota_abort(handle);
    }
    s_received = 0;
    s_total = 0;
    free(buf);
    diag_inc(CCT_STAT_OTA_ABORTED);
    s_state = OTA_STATE_READY;
    ESP_LOGE(TAG, "aborted");
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota aborted");
}

static esp_err_t handler_ota(httpd_req_t *req)
{
    const esp_err_t auth = web_require_auth(req);
    if (auth != ESP_OK) {
        return ESP_OK;
    }
    if (!s_enabled) {
        // §16.3 п.6: приём только при ota_enable = 1.
        return web_send_json(req, "403 Forbidden", "{\"ok\":false,\"error\":\"ota_disabled\"}");
    }
    if (s_receiving) {
        // §16.3 п.8: одновременно допускается одна загрузка.
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"busy\"}");
    }

    char content_type[160];
    if (httpd_get_header(req, "Content-Type", content_type, sizeof(content_type)) == 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no content type");
    }
    if (strstr(content_type, "multipart/form-data") == NULL) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "multipart required");
    }
    char boundary[OTA_BOUNDARY_MAX];
    if (!parse_boundary(content_type, boundary, sizeof(boundary))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no boundary");
    }

    // §16.3 п.1: Content-Length обязателен (chunked не поддерживается).
    const size_t content_len = req->content_len;
    if (content_len == 0) {
        httpd_resp_set_status(req, "411 Length Required");
        return web_send_json(req, "411 Length Required", "{\"ok\":false,\"error\":\"length_required\"}");
    }

    // §16.1 п.5: свободный heap перед приёмом.
    if (esp_get_free_heap_size() < OTA_MIN_FREE_HEAP) {
        ESP_LOGW(TAG, "insufficient heap: %u", (unsigned)esp_get_free_heap_size());
        httpd_resp_set_status(req, "503 Service Unavailable");
        return web_send_json(req, "503 Service Unavailable",
                         "{\"ok\":false,\"error\":\"insufficient_memory\"}");
    }

    s_receiving = true;
    s_state = OTA_STATE_RECEIVING;
    const esp_err_t err = ota_receive(req, content_len, boundary);
    s_receiving = false;
    if (s_state == OTA_STATE_RECEIVING) {
        s_state = OTA_STATE_READY;
    }
    return err;
}

// --- Hub: обновление Node через его собственный /ota (§16.9) -----
//
// Единая точка обновления: пользователь открывает страницу Hub, выбирает
// node.bin — и адрес Node знать не нужно, потому что Node сам прислал его по
// ESP-NOW (MSG_INFO, cct_link). Образ не буферизуется: тело запроса читается
// чанками и сразу уходит в multipart на Node, поэтому 1,25 МБ не занимают RAM.
//
// Сервер Node принимает тот же multipart, что и браузер (POST /ota), — на нём
// не меняется ни строки, и загрузка «напрямую» из браузера тоже работает.

#if !defined(CONFIG_CCT_ROLE_NODE)

#define NODE_OTA_MAX_IMAGE (2u * 1024u * 1024u)  // слот Node — 0x1B0000
#define NODE_OTA_BOUNDARY "CCTOTA"
#define NODE_OTA_TIMEOUT_MS 15000
#define NODE_OTA_BODY_MAX 512
#define NODE_OTA_CONNECT_MS 5000

// Поиск устройства по id. Если два Node сообщились с одним id (клонированная
// NVS), предпочитается тот, что на связи: обновлять «мёртвый» адрес бессмысленно.
static bool node_lookup(uint8_t id, link_device_t *out)
{
    link_device_t devs[LINK_DEVICES_MAX];
    const size_t n = link_get_devices(devs, LINK_DEVICES_MAX);
    bool found = false;
    for (size_t i = 0; i < n; ++i) {
        if (devs[i].id != id) {
            continue;
        }
        if (!found || (!out->online && devs[i].online)) {
            *out = devs[i];
            found = true;
        }
    }
    return found;
}

// ?id=N — единственный параметр обоих запросов.
static bool request_id(httpd_req_t *req, uint8_t *out)
{
    char q[48];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return false;
    }
    char val[8];
    if (httpd_query_key_value(q, "id", val, sizeof(val)) != ESP_OK) {
        return false;
    }
    const size_t len = strlen(val);
    if (len == 0 || len > 3) {
        return false;
    }
    uint32_t v = 0;
    for (const char *p = val; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10u + (uint32_t)(*p - '0');
    }
    if (v < 1u || v > 254u) {
        return false;
    }
    *out = (uint8_t)v;
    return true;
}

static void node_url(const link_device_t *dev, const char *path, char *buf, size_t len)
{
    (void)snprintf(buf, len, "http://%u.%u.%u.%u:%u%s", dev->ip[0], dev->ip[1], dev->ip[2],
                   dev->ip[3], (unsigned)dev->port, path);
}

// Node проверяет пароль сам (§16.6): без заголовка Authorization он ответил бы
// 401, и обновление «через Hub» не работало бы при заданном пароле.
static void node_http_auth(esp_http_client_handle_t client)
{
    const cct_config_t *cfg = config_get();
    if (cfg->ota_password[0] == '\0') {
        return;
    }
    (void)esp_http_client_set_username(client, "admin");
    (void)esp_http_client_set_password(client, cfg->ota_password);
}

// GET /api/node/status?id=N — версия и слот Node для страницы «Прошивка».
static esp_err_t handler_node_status(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    uint8_t id = 0;
    if (!request_id(req, &id)) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_id\"}");
    }
    link_device_t dev;
    if (!node_lookup(id, &dev)) {
        return web_send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not_found\"}");
    }

    char url[64];
    node_url(&dev, "/status", url, sizeof(url));
    const esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = NODE_OTA_CONNECT_MS,
        .method = HTTP_METHOD_GET,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (client == NULL) {
        return web_send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"no_memory\"}");
    }
    node_http_auth(client);

    char node_body[NODE_OTA_BODY_MAX];
    node_body[0] = '\0';
    int code = 0;
    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        (void)esp_http_client_fetch_headers(client);
        code = esp_http_client_get_status_code(client);
        const int n = esp_http_client_read_response(client, node_body, sizeof(node_body) - 1);
        if (n > 0) {
            node_body[n] = '\0';
        }
        ok = true;
        (void)esp_http_client_close(client);
    }
    (void)esp_http_client_cleanup(client);

    if (!ok) {
        return web_send_json(req, "502 Bad Gateway",
                             "{\"ok\":false,\"error\":\"unreachable\"}");
    }
    char out[NODE_OTA_BODY_MAX + 64];
    if (node_body[0] == '{') {
        (void)snprintf(out, sizeof(out), "{\"ok\":true,\"http\":%d,\"node\":%s}", code, node_body);
    } else {
        (void)snprintf(out, sizeof(out), "{\"ok\":true,\"http\":%d}", code);
    }
    return web_send_json(req, NULL, out);
}

// POST /api/node/ota?id=N — тело запроса: сырой образ (application/octet-stream).
// Multipart собирается здесь: сервер Node разбирает его так же, как загрузку из
// браузера, и проверяет суффикс роли до активации слота.
static esp_err_t handler_node_ota(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    if (!s_enabled) {
        return web_send_json(req, "403 Forbidden", "{\"ok\":false,\"error\":\"ota_disabled\"}");
    }
    uint8_t id = 0;
    if (!request_id(req, &id)) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_id\"}");
    }
    link_device_t dev;
    if (!node_lookup(id, &dev)) {
        return web_send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not_found\"}");
    }
    if (!dev.bound) {
        // WEBUI: обновлять можно только привязанные Node. Найденный, но
        // не привязанный модуль — чужой для этого Hub.
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"not_bound\"}");
    }
    if (s_receiving) {
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"busy\"}");
    }

    const size_t image_len = req->content_len;
    if (image_len == 0) {
        httpd_resp_set_status(req, "411 Length Required");
        return web_send_json(req, "411 Length Required",
                             "{\"ok\":false,\"error\":\"length_required\"}");
    }
    if (image_len > NODE_OTA_MAX_IMAGE) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        return web_send_json(req, "413 Payload Too Large",
                             "{\"ok\":false,\"error\":\"image_too_large\"}");
    }
    if (esp_get_free_heap_size() < OTA_MIN_FREE_HEAP) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return web_send_json(req, "503 Service Unavailable",
                             "{\"ok\":false,\"error\":\"insufficient_memory\"}");
    }

    char pre[192];
    char post[64];
    const int pre_len = snprintf(pre, sizeof(pre),
                                 "--%s\r\n"
                                 "Content-Disposition: form-data; name=\"firmware\"; "
                                 "filename=\"node.bin\"\r\n"
                                 "Content-Type: application/octet-stream\r\n\r\n",
                                 NODE_OTA_BOUNDARY);
    const int post_len = snprintf(post, sizeof(post), "\r\n--%s--\r\n", NODE_OTA_BOUNDARY);
    if (pre_len <= 0 || post_len <= 0) {
        return web_send_json(req, "500 Internal Server Error", "{\"ok\":false}");
    }
    const int total = pre_len + (int)image_len + post_len;

    char url[64];
    node_url(&dev, "/ota", url, sizeof(url));
    const esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = NODE_OTA_TIMEOUT_MS,
        .method = HTTP_METHOD_POST,
        .buffer_size = 1024,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (client == NULL) {
        return web_send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"no_memory\"}");
    }
    node_http_auth(client);
    (void)esp_http_client_set_header(client, "Content-Type",
                                     "multipart/form-data; boundary=" NODE_OTA_BOUNDARY);
    (void)esp_http_client_set_header(client, "Connection", "close");

    s_receiving = true;
    s_state = OTA_STATE_RECEIVING;
    bool ok = (esp_http_client_open(client, total) == ESP_OK);
    if (ok && esp_http_client_write(client, pre, pre_len) != pre_len) {
        ok = false;
    }

    uint8_t *buf = ok ? malloc(OTA_IO_BUFFER) : NULL;
    if (ok && buf == NULL) {
        ok = false;
    }
    uint32_t sent = 0;
    int timeouts = 0;
    while (ok && sent < image_len) {
        const size_t left = image_len - sent;
        const int want = (int)((left > OTA_IO_BUFFER) ? OTA_IO_BUFFER : left);
        const int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > OTA_RECV_TIMEOUT_MAX) {
                ESP_LOGW(TAG, "node ota: no data at %u/%u", (unsigned)sent, (unsigned)image_len);
                ok = false;
            }
            continue;
        }
        if (n <= 0) {
            ok = false;
            break;
        }
        timeouts = 0;
        if (esp_http_client_write(client, (const char *)buf, n) != n) {
            ok = false;
            break;
        }
        sent += (uint32_t)n;
    }
    if (ok && esp_http_client_write(client, post, post_len) != post_len) {
        ok = false;
    }

    int code = 0;
    char node_body[NODE_OTA_BODY_MAX];
    node_body[0] = '\0';
    if (ok) {
        (void)esp_http_client_fetch_headers(client);
        code = esp_http_client_get_status_code(client);
        const int n = esp_http_client_read_response(client, node_body, sizeof(node_body) - 1);
        if (n > 0) {
            node_body[n] = '\0';
        }
    }
    (void)esp_http_client_close(client);
    (void)esp_http_client_cleanup(client);
    free(buf);
    s_receiving = false;
    s_state = OTA_STATE_READY;

    char out[NODE_OTA_BODY_MAX + 96];
    if (!ok) {
        (void)snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"transfer_failed\",\"sent\":%u}",
                       (unsigned)sent);
        return web_send_json(req, "502 Bad Gateway", out);
    }
    if (code == 200) {
        ESP_LOGI(TAG, "node %u updated via %s (%u bytes)", (unsigned)id, url,
                 (unsigned)image_len);
        diag_inc(CCT_STAT_OTA_OK);
        if (node_body[0] == '{') {
            (void)snprintf(out, sizeof(out), "{\"ok\":true,\"http\":200,\"node\":%s}", node_body);
        } else {
            (void)snprintf(out, sizeof(out), "{\"ok\":true,\"http\":200}");
        }
        return web_send_json(req, NULL, out);
    }
    ESP_LOGW(TAG, "node %u rejected image: http %d", (unsigned)id, code);
    diag_inc(CCT_STAT_OTA_ABORTED);
    if (node_body[0] == '{') {
        (void)snprintf(out, sizeof(out),
                       "{\"ok\":false,\"error\":\"node_rejected\",\"http\":%d,\"node\":%s}", code,
                       node_body);
    } else {
        (void)snprintf(out, sizeof(out),
                       "{\"ok\":false,\"error\":\"node_rejected\",\"http\":%d}", code);
    }
    return web_send_json(req, "502 Bad Gateway", out);
}

#endif  // !CONFIG_CCT_ROLE_NODE

// --- Жизненный цикл сервера --------------------------------------------------

#if defined(CONFIG_CCT_ROLE_NODE)
// Простая страница загрузки на Node (с 1.9.1). Полноценный веб-интерфейс
// настроек остаётся только у Hub: у исполнителя нечего настраивать, а менять
// ему espnow_ch или Wi-Fi — лишний риск для связи.
static esp_err_t handler_node_index(httpd_req_t *req)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();

    // Привязка к Hub (§10.7): показываем, к кому привязан Node, и
    // даём кнопку «Отвязать» — иначе передать его другому Hub нельзя.
    char hub_text[24];
    const char *unbind_html = "";
    if (link_node_bound()) {
        uint8_t hub_mac[6];
        link_node_hub(hub_mac);
        params_format_mac(hub_mac, hub_text, sizeof(hub_text));
        unbind_html = "<button type='button' id='ub'>Отвязать от Hub</button>";
    } else {
        (void)snprintf(hub_text, sizeof(hub_text), "не привязан");
    }

    char body[2200];
    (void)snprintf(body, sizeof(body),
                   "<!doctype html><html lang='ru'><head><meta charset='utf-8'>"
                   "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                   "<title>CCT Node - обновление</title><style>"
                   "body{font:15px system-ui,sans-serif;margin:0;padding:20px;"
                   "background:#0f0f11;color:#ececec}"
                   "h1{font-size:18px;margin:0 0 4px}.sub{color:#8f8f96;font-size:13px;"
                   "margin-bottom:18px}"
                   "input{width:100%%;padding:12px;border-radius:8px;border:1px solid #333;"
                   "background:#0b0b0c;color:#eee;font-size:15px}"
                   "button{width:100%%;padding:12px;margin-top:10px;border:0;border-radius:8px;"
                   "background:#2f6feb;color:#fff;font-size:15px}"
                   ".msg{margin-top:14px;font-size:13px;color:#9a9aa0}"
                   "</style></head><body>"
                   "<h1>CCT Node - обновление прошивки</h1>"
                   "<div class='sub'>версия %s, слот %s</div>"
                   "<div class='sub'>Hub: %s</div>"
                   "%s"
                   "<form method='POST' action='/ota' enctype='multipart/form-data'>"
                   "<input type='file' name='firmware' accept='.bin' required>"
                   "<button type='submit'>Загрузить node.bin</button></form>"
                   "<p class='msg'>Принимается только образ с суффиксом -node. "
                   "После загрузки устройство перезагрузится само, связь с Hub "
                   "восстановится.</p>"
                   "<script>var u=document.getElementById('ub');"
                   "if(u)u.onclick=function(){fetch('/api/unbind',{method:'POST'})"
                   ".then(function(){location.reload();});};</script>"
                   "</body></html>",
                   (desc != NULL) ? desc->version : "?",
                   (running != NULL) ? running->label : "?", hub_text, unbind_html);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}
#endif  // CONFIG_CCT_ROLE_NODE

#if defined(CONFIG_CCT_ROLE_NODE)
// Отвязка от Hub со страницы Node (§10.7). Полноценный cct_web на
// Node не поднимается, поэтому обработчик живёт здесь.
static esp_err_t handler_node_unbind(httpd_req_t *req)
{
    (void)link_unbind_node();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}
#endif

static esp_err_t start_server(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = OTA_HTTP_PORT;
    cfg.task_priority = 3;      // §16.1 п.4: ниже fade (5) и input (4)
    cfg.stack_size = 8192;      // §15.2
    cfg.max_uri_handlers = 26;  // /status, /ota + 19 обработчиков cct_web + Node OTA + запас
    cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        s_server = NULL;
        s_state = OTA_STATE_ERROR;
        return err;
    }

    // Обработчики: /status и /ota — здесь, страница и /api/* — cct_web (
    // §16.4). Порт 80 один, поэтому сервер общий, а не два параллельных.
    const httpd_uri_t uri_status = {
        .uri = "/status", .method = HTTP_GET, .handler = handler_status, .user_ctx = NULL};
    const httpd_uri_t uri_ota = {
        .uri = "/ota", .method = HTTP_POST, .handler = handler_ota, .user_ctx = NULL};
    (void)httpd_register_uri_handler(s_server, &uri_status);
    (void)httpd_register_uri_handler(s_server, &uri_ota);
#if defined(CONFIG_CCT_ROLE_NODE)
    // Node: только форма загрузки; страница настроек и `/api/*` ему не нужны.
    const httpd_uri_t uri_index = {
        .uri = "/", .method = HTTP_GET, .handler = handler_node_index, .user_ctx = NULL};
    (void)httpd_register_uri_handler(s_server, &uri_index);
    const httpd_uri_t uri_unbind = {.uri = "/api/unbind",
                                    .method = HTTP_POST,
                                    .handler = handler_node_unbind,
                                    .user_ctx = NULL};
    (void)httpd_register_uri_handler(s_server, &uri_unbind);
#else
    // Hub: обновление Node по адресу, который тот прислал сам (§16.9).
    const httpd_uri_t uri_node_status = {.uri = "/api/node/status",
                                          .method = HTTP_GET,
                                          .handler = handler_node_status,
                                          .user_ctx = NULL};
    const httpd_uri_t uri_node_ota = {.uri = "/api/node/ota",
                                       .method = HTTP_POST,
                                       .handler = handler_node_ota,
                                       .user_ctx = NULL};
    (void)httpd_register_uri_handler(s_server, &uri_node_status);
    (void)httpd_register_uri_handler(s_server, &uri_node_ota);
    (void)web_register_httpd(s_server);
#endif

    wifi_status_t wifi;
    wifi_get_status(&wifi);
    s_state = OTA_STATE_READY;

#if CONFIG_CCT_MDNS
    // §16.1: адрес дублируется mDNS-именем cct-<device_id>.local. Опция
    // выключена по умолчанию: компонент mdns в ESP-IDF v5.3 поставляется
    // отдельно (espressif/mdns) — см. docs/OTA.md.
    {
        static bool s_mdns_done;
        if (!s_mdns_done) {
            if (mdns_init() == ESP_OK) {
                char host[16];
                (void)snprintf(host, sizeof(host), "cct-%u", (unsigned)config_get()->device_id);
                (void)mdns_hostname_set(host);
                s_mdns_done = true;
                ESP_LOGI(TAG, "mdns: %s.local", host);
            } else {
                ESP_LOGW(TAG, "mdns init failed, use IP address");
            }
        }
    }
#endif
    const cct_config_t *c = config_get();
    if (c->ota_password[0] == '\0') {
        // §16.1: пустой пароль — работа без авторизации и предупреждение.
        ESP_LOGW(TAG, "started on %s:%d WITHOUT password (set ota_password)", wifi.ip, OTA_HTTP_PORT);
    } else {
        ESP_LOGI(TAG, "started on %s:%d as admin", wifi.ip, OTA_HTTP_PORT);
    }
    return ESP_OK;
}

static void stop_server(void)
{
    if (s_srv_retry_timer != NULL) {
        (void)esp_timer_stop(s_srv_retry_timer);
    }
    s_srv_retry_left = 0;
    if (s_server == NULL) {
        return;
    }
    (void)httpd_stop(s_server);
    s_server = NULL;
    s_state = OTA_STATE_OFFLINE;
    ESP_LOGI(TAG, "stopped (wifi disconnected)");
}

// Порт 80 мог остаться занятым сервером настройки (§11.4) — тогда поднимаем
// сервер чуть позже, вместо того чтобы остаться без OTA до перезагрузки.
static void srv_retry_cb(void *arg)
{
    (void)arg;
    if (start_server() == ESP_OK) {
        s_srv_retry_left = 0;
        return;
    }
    if (s_srv_retry_left > 0) {
        --s_srv_retry_left;
        (void)esp_timer_start_once(s_srv_retry_timer, (uint64_t)OTA_SERVER_RETRY_MS * 1000u);
    }
}

static void start_server_with_retry(void)
{
    if (start_server() == ESP_OK) {
        s_srv_retry_left = 0;
        return;
    }
    if (s_srv_retry_timer == NULL || s_srv_retry_left == 0) {
        return;
    }
    (void)esp_timer_stop(s_srv_retry_timer);
    (void)esp_timer_start_once(s_srv_retry_timer, (uint64_t)OTA_SERVER_RETRY_MS * 1000u);
}

static void on_wifi_event(cct_wifi_event_t event, uint8_t channel, void *ctx)
{
    (void)channel;
    (void)ctx;
    const cct_config_t *cfg = config_get();
    s_enabled = (cfg->ota_enable != 0u);
    switch (event) {
    case WIFI_EVT_CONNECTED:
        // §16.1 п.3: сервер поднимается после подключения, без перезагрузки.
        if (s_enabled) {
            start_server_with_retry();
        } else {
            s_state = OTA_STATE_DISABLED;
        }
        break;
    case WIFI_EVT_DISCONNECTED:
        stop_server();
        break;
    default:
        break;
    }
}

esp_err_t ota_init(void)
{
    const cct_config_t *cfg = config_get();
    s_enabled = (cfg->ota_enable != 0u);

    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    ESP_LOGI(TAG, "app=%s ver=%s slot=%s", OTA_PROJECT_NAME, desc->version,
             (running != NULL) ? running->label : "?");

    // §16.4 п.4: после отката загрузчик оставляет предыдущий слот в состоянии
    // INVALID/ABORTED. Счётчик инкрементируется один раз за загрузку — он
    // показывает, сколько включений начались после неудачного обновления.
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    if (invalid != NULL && running != NULL && invalid->address != running->address) {
        diag_inc(CCT_STAT_OTA_ROLLBACKS);
        ESP_LOGE(TAG, "rollback to %s, image in %s is invalid", desc->version, invalid->label);
    }

    s_state = s_enabled ? OTA_STATE_OFFLINE : OTA_STATE_DISABLED;
    s_server = NULL;
    s_receiving = false;
    s_received = 0;
    s_total = 0;

    // §11.4: сервер настройки может держать порт 80 ещё несколько секунд после
    // успешного провижининга — готовим таймер повторных попыток.
    s_srv_retry_left = OTA_SERVER_RETRY_MAX;
    const esp_timer_create_args_t srv_args = {
        .callback = srv_retry_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ota_srv",
    };
    if (esp_timer_create(&srv_args, &s_srv_retry_timer) != ESP_OK) {
        s_srv_retry_timer = NULL;
    }

    const esp_err_t sub = wifi_subscribe(on_wifi_event, NULL);
    if (sub != ESP_OK) {
        return sub;
    }

    // Если Wi-Fi успел подключиться до подписки (быстрый роутер или повторное
    // подключение), событие WIFI_EVT_CONNECTED уже прошло и сервер сам бы не поднялся.
    wifi_status_t ws;
    wifi_get_status(&ws);
    if (s_enabled && ws.connected) {
        start_server_with_retry();
    }
    return ESP_OK;
}

void ota_start_valid_timer(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) {
        return;
    }
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;  // обычный старт: подтверждать нечего
    }
    ESP_LOGW(TAG, "running image is PENDING_VERIFY, confirming in %d ms", OTA_VALID_DELAY_MS);
    if (s_valid_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = valid_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ota_valid",
        };
        if (esp_timer_create(&args, &s_valid_timer) != ESP_OK) {
            // Нет возможности отложить — подтверждаем сразу, иначе следующая
            // перезагрузка вернёт прежний образ (§16.4 п.3).
            valid_timer_cb(NULL);
            return;
        }
    }
    (void)esp_timer_start_once(s_valid_timer, (uint64_t)OTA_VALID_DELAY_MS * 1000u);
}

esp_err_t ota_set_enabled(bool enabled)
{
    const esp_err_t err = config_set("ota_enable", enabled ? "1" : "0", NULL);
    if (err != ESP_OK) {
        return err;
    }
    s_enabled = enabled;
    if (enabled) {
        wifi_status_t wifi;
        wifi_get_status(&wifi);
        if (wifi.connected) {
            start_server_with_retry();
            return (s_server != NULL) ? ESP_OK : ESP_FAIL;
        }
        s_state = OTA_STATE_OFFLINE;
        return ESP_OK;
    }
    stop_server();
    s_state = OTA_STATE_DISABLED;
    return ESP_OK;
}

void ota_get_status(ota_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    wifi_status_t wifi;
    wifi_get_status(&wifi);

    out->state = s_state;
    out->enabled = s_enabled;
    out->server_running = (s_server != NULL);
    out->received_bytes = s_received;
    out->total_bytes = s_total;
    (void)snprintf(out->ip, sizeof(out->ip), "%s", wifi.ip);
    (void)snprintf(out->slot, sizeof(out->slot), "%s", (running != NULL) ? running->label : "?");
    (void)snprintf(out->version, sizeof(out->version), "%s", desc->version);

    esp_ota_img_states_t st;
    out->pending_verify =
        (running != NULL) && (esp_ota_get_state_partition(running, &st) == ESP_OK) &&
        (st == ESP_OTA_IMG_PENDING_VERIFY);
}

esp_err_t ota_rollback_now(void)
{
    // §16.4 п.5: переключаем загрузочный раздел на другой слот и перезагружаемся.
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    if (running == NULL || other == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (other->address == running->address) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = esp_ota_set_boot_partition(other);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rollback: set_boot_partition %s failed: %s", other->label,
                 esp_err_to_name(err));
        return err;
    }
    ESP_LOGW(TAG, "rollback: booting %s instead of %s", other->label, running->label);
    schedule_reboot();
    return ESP_OK;
}
