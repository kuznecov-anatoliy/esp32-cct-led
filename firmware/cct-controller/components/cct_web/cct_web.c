// Веб-интерфейс настройки: API и общие HTTP-хелперы (§16.7).
//
// Сервер поднимает cct_ota (порт 80, только при подключённой станции); здесь —
// регистрация обработчиков и вся логика страницы: /api/status, /api/scenes,
// /api/scene/{save,del,sel}, /api/off, /api/inputs, /api/sim, /api/params,
// /api/scan, /api/reboot, /api/wifi/forget, /wiring.png.
//
// Запись параметров идёт через тот же config_set, что и команда `cfg set` (§12):
// одна валидация на CLI и веб, расхождений быть не может.
//
// Сцены правятся через config_scene_add/update/del: список сразу пишется в NVS,
// потому что это результат действия пользователя, а не «черновик параметров».
//
// Симуляция входов (§16.8) — тонкая обёртка над input_sim_set(): решение о том,
// что считать активным, принимает input_task по полярности сцены, поэтому
// браузер не дублирует логику полярности.

#include "cct_web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "cct_common.h"
#include "cct_json.h"
#include "cct_config.h"
#include "cct_diag.h"
#include "cct_fade_task.h"
#include "cct_input.h"
#include "cct_ip.h"
#include "cct_link.h"
#include "cct_proto.h"
#include "cct_sim.h"
#include "cct_status.h"
#include "cct_wifi.h"
#include "prov_form.h"
#include "web_page.h"

static const char *TAG = "web";

// Тело запроса — только параметры формы; больше килобайта не бывает.
#define WEB_BODY_MAX 1024
// Пауза перед применением новых Wi-Fi-настроек: ответ должен уйти клиенту, иначе
// браузер покажет ошибку вместо «переподключаюсь».
#define WEB_WIFI_APPLY_MS 700
// Сколько ждать подключения, прежде чем поднять точку доступа настройки (§11.4).
#define WEB_WIFI_GUARD_MS 20000
#define WEB_REBOOT_MS 400

static esp_timer_handle_t s_wifi_timer;
static esp_timer_handle_t s_guard_timer;
static esp_timer_handle_t s_reboot_timer;

// --- Общие HTTP-хелперы ------------------------------------------------------

esp_err_t web_send_json(httpd_req_t *req, const char *status, const char *body)
{
    if (status != NULL) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

int web_read_body(httpd_req_t *req, char *buf, size_t cap)
{
    if (req == NULL || buf == NULL || cap < 2 || req->content_len == 0 ||
        req->content_len >= cap) {
        return -1;
    }
    size_t got = 0;
    while (got < req->content_len) {
        const int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;  // клиент медлит — ждём в пределах recv_timeout httpd
        }
        if (r <= 0) {
            return -1;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    return (int)got;
}

// --- HTTP Basic --------------------------------------------------------------

static int b64_value(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static size_t b64_decode(const char *in, uint8_t *out, size_t out_len)
{
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *p = in; *p != '\0'; ++p) {
        if (*p == '=') {
            break;
        }
        const int v = b64_value(*p);
        if (v < 0) {
            continue;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < out_len) {
                out[o] = (uint8_t)((acc >> bits) & 0xFFu);
            }
            ++o;
        }
    }
    return (o > out_len) ? out_len : o;
}

bool web_check_auth(httpd_req_t *req)
{
    const cct_config_t *cfg = config_get();
    if (cfg->ota_password[0] == '\0') {
        return true;  // §16.1: пустой пароль — без авторизации (WARN при старте)
    }
    char hdr[160];
    const size_t hdr_len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (hdr_len == 0 || hdr_len + 1 > sizeof(hdr)) {
        return false;
    }
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    const char *b64 = hdr;
    if (strncmp(hdr, "Basic ", 6) == 0) {
        b64 = hdr + 6;
    }
    uint8_t decoded[128];
    const size_t n = b64_decode(b64, decoded, sizeof(decoded) - 1);
    decoded[n] = '\0';

    char expected[64];
    (void)snprintf(expected, sizeof(expected), "admin:%s", cfg->ota_password);
    return strcmp((const char *)decoded, expected) == 0;
}

esp_err_t web_require_auth(httpd_req_t *req)
{
    if (web_check_auth(req)) {
        return ESP_OK;
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"cct\"");
    (void)web_send_json(req, "401 Unauthorized", "{\"ok\":false,\"error\":\"auth\"}");
    return ESP_FAIL;
}

// --- JSON-утилиты ------------------------------------------------------------

static void json_escape(const char *in, char *out, size_t len)
{
    // Общая реализация: она же проверяется host-тестами (cct_json).
    cct_json_escape(in, out, len);
}

// --- GET /api/status ---------------------------------------------------------

static esp_err_t handler_status(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    wifi_status_t w;
    wifi_get_status(&w);
    link_status_t link;
    link_get_status(&link);
    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();

    // §7: «mode» — имя активной сцены, а не номер входа. Список сцен живёт в
    // NVS и меняется из веб-интерфейса, поэтому имя берётся в момент запроса.
    const cct_config_t *cfg = config_get();
    input_status_t st;
    input_get_status(&st);
    char mode[96];
    if (st.scene >= 1u && st.scene <= cfg->scenes.count &&
        cfg->scenes.items[st.scene - 1u].name[0] != '\0') {
        json_escape(cfg->scenes.items[st.scene - 1u].name, mode, sizeof(mode));
    } else if (st.scene >= 1u) {
        // Сцена Hub может отсутствовать в локальном списке Node: номер есть,
        // имени нет. Это не OFF — лента горит.
        (void)snprintf(mode, sizeof(mode), "Сцена %u", (unsigned)st.scene);
    } else {
        (void)snprintf(mode, sizeof(mode), "OFF");
    }

    // Уровни для предпросмотра (§16.8): фактические в промилле (плавный переход
    // виден покадрово), цель и признак идущего перехода.
    //
    // ВАЖНО: проценты считаются из промилле, а не из pwm_duty(). Уровень в
    // промилле — перцептивный (§9.1), скважность же прошла гамма-коррекцию
    // (§8.2): при уровне 50 % скважность ≈21 %, и «50 % в карточке, 21 % в
    // полосе» выглядело бы как расхождение. Скважность по-прежнему видна в
    // `pwm` и `mode` по консоли — там она и нужна.
    int32_t warm_pm = 0;
    int32_t cool_pm = 0;
    bool fading = false;
    uint8_t target_warm = 0;
    uint8_t target_cool = 0;
    uint16_t fade_ms = 0;
    fade_task_get_levels(&warm_pm, &cool_pm, &fading);
    fade_task_get_target(&target_warm, &target_cool, &fade_ms);
    const uint32_t warm = (uint32_t)cct_pm_to_pct(warm_pm);
    const uint32_t cool = (uint32_t)cct_pm_to_pct(cool_pm);

    uint8_t sim_mask = 0;
    uint8_t sim_present = 0;
    uint32_t sim_left = 0;
    input_sim_get(&sim_mask, &sim_present, &sim_left);

    char ssid[96];
    json_escape(w.ssid, ssid, sizeof(ssid));

    // «—» вместо 0/0: когда Node не настроены, это не авария (§10.5).
    char link_text[16];
    if (link.count == 0u) {
        (void)snprintf(link_text, sizeof(link_text), "—");
    } else {
        (void)snprintf(link_text, sizeof(link_text), "%u/%u", (unsigned)link.online,
                       (unsigned)link.count);
    }

    // Имя сцены — до 31 символа UTF-8; после экранирования и с запасом на SSID.
    char body[768];
    (void)snprintf(body, sizeof(body),
                   "{\"ver\":\"%s\",\"slot\":\"%s\",\"up\":%lu,\"heap\":%lu,\"mode\":\"%s\","
                   "\"warm\":%lu,\"cool\":%lu,\"wpm\":%ld,\"cpm\":%ld,\"tw\":%u,\"tc\":%u,"
                   "\"fade\":%u,\"fade_ms\":%u,\"sim\":%u,\"sp\":%u,\"sim_left_ms\":%lu,"
                   "\"rssi\":%d,\"ip\":\"%s\",\"ssid\":\"%s\",\"ch\":%u,\"link\":\"%s\","
                   "\"ap\":%u,\"static\":%u}",
                   (desc != NULL) ? desc->version : "?",
                   (running != NULL) ? running->label : "?",
                   (unsigned long)diag_uptime_s(), (unsigned long)diag_heap_free(), mode,
                   (unsigned long)warm, (unsigned long)cool, (long)warm_pm, (long)cool_pm,
                   (unsigned)target_warm, (unsigned)target_cool, fading ? 1u : 0u,
                   (unsigned)fade_ms, (unsigned)sim_mask, (unsigned)sim_present,
                   (unsigned long)sim_left, (int)w.rssi, w.ip, ssid, (unsigned)w.channel,
                   link_text, w.ap_on ? 1u : 0u, w.ip_static ? 1u : 0u);
    return web_send_json(req, NULL, body);
}

// --- GET /api/scenes: список сцен (§7, §16.7) -----------------------
//
// Список приходит уже отсортированным по приоритету (cfg->scenes.items, §7.2).
// Страница строит по этому ответу кнопки ручных сцен, карточки сцен с пинами и
// редактор. Значения берутся из конфигурации в момент запроса: после сохранения
// достаточно перечитать ответ — перезагрузка не нужна.

static esp_err_t handler_scenes(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    const cct_config_t *cfg = config_get();
    input_status_t st;
    input_get_status(&st);

    // 6 записей по ~330 байт (имя до 31 символа с экранированием) — с запасом.
    static char body[2400];
    size_t used = 0;
    int n = snprintf(body, sizeof(body),
                     "{\"count\":%u,\"active\":%u,\"manual\":%u,\"off\":%s,\"scenes\":[",
                     (unsigned)cfg->scenes.count, (unsigned)st.scene, (unsigned)st.manual,
                     st.off_forced ? "true" : "false");
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        return web_send_json(req, "500 Internal Server Error", "{\"ok\":false}");
    }
    used = (size_t)n;

    for (uint8_t i = 0; i < cfg->scenes.count; ++i) {
        const cct_scene_cfg_t *s = &cfg->scenes.items[i];
        char name[96];
        json_escape(s->name, name, sizeof(name));
        n = snprintf(body + used, sizeof(body) - used,
                     "%s{\"id\":%u,\"name\":\"%s\",\"warm\":%u,\"cool\":%u,\"hold_ms\":%lu,"
                     "\"fade_in_ms\":%u,\"fade_out_ms\":%u,\"curve_in\":%u,\"curve_out\":%u,"
                     "\"priority\":%u,\"pin\":%d,\"pin_low\":%u}",
                     (i == 0u) ? "" : ",", (unsigned)(i + 1u), name, (unsigned)s->warm,
                     (unsigned)s->cool, (unsigned long)s->hold_ms, (unsigned)s->fade_in_ms,
                     (unsigned)s->fade_out_ms, (unsigned)s->curve_in, (unsigned)s->curve_out,
                     (unsigned)s->priority, (int)s->pin, (unsigned)s->pin_low);
        if (n <= 0 || (size_t)n >= sizeof(body) - used) {
            break;  // места на всех не хватило — отдаём сколько влезло
        }
        used += (size_t)n;
    }
    (void)snprintf(body + used, sizeof(body) - used, "]}");
    return web_send_json(req, NULL, body);
}

// --- GET /api/link: состояние ESP-NOW-связи (§16.7) -------------------
//
// Для баннера «Node не отвечает» и кнопки проверки: MAC пира, возраст
// последнего ACK, счётчики отправок. На Node пиров нет — ответ пустой.

static esp_err_t handler_link(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    link_status_t ls;
    link_get_status(&ls);

    char body[768];
    size_t used = 0;
    // Счётчики канала: без них «online=0» на странице не отличить от «Hub не
    // отправляет» и «Node не отвечает» — см. разбор связи 1.11.1.
    const uint32_t tx_ok = diag_get(CCT_STAT_TX_OK);
    const uint32_t tx_fail = diag_get(CCT_STAT_TX_FAIL);
    const uint32_t skips = diag_get(CCT_STAT_SEQ_SKIPS);
    const uint32_t bad = diag_get(CCT_STAT_RX_BAD_LEN) + diag_get(CCT_STAT_RX_BAD_VER) +
                         diag_get(CCT_STAT_RX_BAD_RANGE) + diag_get(CCT_STAT_RX_BAD_CRC);
    const int head = snprintf(body, sizeof(body),
                              "{\"ready\":%u,\"online\":%u,\"count\":%u,"
                              "\"tx_ok\":%lu,\"tx_fail\":%lu,\"skips\":%lu,\"bad\":%lu,\"peers\":[",
                              ls.ready ? 1u : 0u, (unsigned)ls.online, (unsigned)ls.count,
                              (unsigned long)tx_ok, (unsigned long)tx_fail,
                              (unsigned long)skips, (unsigned long)bad);
    if (head <= 0 || (size_t)head >= sizeof(body)) {
        return web_send_json(req, "500 Internal Server Error", "{\"ok\":false}");
    }
    used = (size_t)head;

    size_t emitted = 0;
    for (size_t i = 0; i < ls.count && i < LINK_MAX_PEERS; ++i) {
        const link_peer_status_t *p = &ls.peers[i];
        char mac[18];
        params_format_mac(p->mac, mac, sizeof(mac));
        const int n = snprintf(body + used, sizeof(body) - used,
                               "%s{\"id\":%u,\"mac\":\"%s\",\"bcast\":%u,\"online\":%u,"
                               "\"ack_age_ms\":%lu,\"tx_ok\":%lu,\"tx_fail\":%lu}",
                               (emitted == 0) ? "" : ",", (unsigned)p->id, mac,
                               p->broadcast ? 1u : 0u, p->online ? 1u : 0u,
                               (unsigned long)p->ack_age_ms, (unsigned long)p->tx_ok,
                               (unsigned long)p->tx_fail);
        if (n <= 0 || (size_t)n >= sizeof(body) - used) {
            break;  // места на всех не хватило — отдаём сколько влезло
        }
        used += (size_t)n;
        ++emitted;
    }
    (void)snprintf(body + used, sizeof(body) - used, "]}");
    return web_send_json(req, NULL, body);
}

// --- GET /api/devices: Node, приславшие свой адрес (§16.9) ----------
//
// Список нужен вкладке «Прошивка»: Hub обновляет Node по адресу, который
// Node сообщил сам, поэтому пользователю не нужно знать IP ни одного модуля.
// Тело собирается в куче: 32 записи по ~120 байт не помещаются в статический
// буфер, который был бы в BSS постоянно.

static esp_err_t handler_devices(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    static link_device_t devs[LINK_DEVICES_MAX];
    const size_t n = link_get_devices(devs, LINK_DEVICES_MAX);
    const size_t cap = 32u + n * 200u;
    char *body = malloc(cap);
    if (body == NULL) {
        return web_send_json(req, "500 Internal Server Error",
                             "{\"ok\":false,\"error\":\"no_memory\"}");
    }

    size_t used = 0;
    const int head = snprintf(body, cap, "{\"devices\":[");
    if (head <= 0) {
        free(body);
        return web_send_json(req, "500 Internal Server Error", "{\"ok\":false}");
    }
    used = (size_t)head;
    for (size_t i = 0; i < n; ++i) {
        char mac[18];
        params_format_mac(devs[i].mac, mac, sizeof(mac));
        const int w = snprintf(body + used, cap - used,
                               "%s{\"id\":%u,\"mac\":\"%s\",\"ip\":\"%u.%u.%u.%u\",\"port\":%u,"
                               "\"age_ms\":%lu,\"ack_age_ms\":%lu,\"online\":%s,"
                               "\"bound\":%s}",
                               (i == 0) ? "" : ",", (unsigned)devs[i].id, mac, devs[i].ip[0],
                               devs[i].ip[1], devs[i].ip[2], devs[i].ip[3], (unsigned)devs[i].port,
                               (unsigned long)devs[i].age_ms, (unsigned long)devs[i].ack_age_ms,
                               devs[i].online ? "true" : "false",
                               devs[i].bound ? "true" : "false");
        if (w <= 0 || (size_t)w >= cap - used) {
            break;
        }
        used += (size_t)w;
    }
    (void)snprintf(body + used, cap - used, "]}");
    const esp_err_t err = web_send_json(req, NULL, body);
    free(body);
    return err;
}

// --- GET /api/inputs: состояние входов и фильтра (§6, §16.8) -----------------
//
// Каналов ровно CCT_INPUT_COUNT (пины cct_input_pins), и они не зависят от
// списка сцен: сцена лишь ссылается на пин. Поле active — после удержания, оно
// же участвует в выборе сцены; filtered — после фильтра, до удержания.

static esp_err_t handler_inputs(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    input_status_t st;
    input_get_status(&st);

    // 6 каналов по ~70 байт + шапка — с запасом.
    static char body[768];
    size_t used = 0;
    int n = snprintf(body, sizeof(body), "{\"scene\":%u,\"manual\":%u,\"off\":%s,\"in\":[",
                     (unsigned)st.scene, (unsigned)st.manual,
                     st.off_forced ? "true" : "false");
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        return web_send_json(req, "500 Internal Server Error", "{\"ok\":false}");
    }
    used = (size_t)n;

    for (int i = 0; i < CCT_INPUT_COUNT; ++i) {
        n = snprintf(body + used, sizeof(body) - used,
                     "%s{\"gpio\":%u,\"raw\":%u,\"active\":%u,\"filtered\":%u,\"density\":%u,"
                     "\"hold_left\":%lu}",
                     (i == 0) ? "" : ",", (unsigned)cct_input_pins[i], (unsigned)st.raw[i],
                     (unsigned)st.active[i], (unsigned)st.filtered[i],
                     (unsigned)st.density_pct[i], (unsigned long)st.hold_remaining_ms[i]);
        if (n <= 0 || (size_t)n >= sizeof(body) - used) {
            break;
        }
        used += (size_t)n;
    }
    (void)snprintf(body + used, sizeof(body) - used, "]}");
    return web_send_json(req, NULL, body);
}

// --- POST /api/sim: имитация входов (§16.8) ---------------------------------

static bool parse_u32(const char *s, uint32_t *out)
{
    if (s == NULL || *s == '\0' || strlen(s) > 9u) {
        return false;
    }
    uint32_t v = 0;
    for (const char *p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10u + (uint32_t)(*p - '0');
    }
    *out = v;
    return true;
}

static esp_err_t handler_sim(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    if (config_build_role() == CCT_ROLE_NODE) {
        // §16.8: Node не управляет сценой (§10.1) — имитация на нём смысла не
        // имеет, а «тихий» успех только запутал бы.
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"node\"}");
    }
    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }

    char val[16];
    uint32_t mask = 0;
    uint32_t present = 0;
    uint32_t hold_ms = 0;
    if (prov_form_get(body, "mask", val, sizeof(val)) != PROV_FORM_OK ||
        !parse_u32(val, &mask)) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_mask\"}");
    }
    if (mask > (uint32_t)CCT_SIM_MASK_ALL) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_mask\"}");
    }
    if (prov_form_get(body, "present", val, sizeof(val)) == PROV_FORM_OK) {
        if (!parse_u32(val, &present) || present > (uint32_t)CCT_SIM_MASK_ALL) {
            return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_present\"}");
        }
    }
    if (prov_form_get(body, "ms", val, sizeof(val)) == PROV_FORM_OK) {
        if (!parse_u32(val, &hold_ms) || hold_ms > CCT_SIM_MAX_MS) {
            return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_ms\"}");
        }
    }

    input_sim_set((uint8_t)mask, (uint8_t)present, hold_ms);

    uint8_t now_mask = 0;
    uint8_t now_present = 0;
    uint32_t left = 0;
    input_sim_get(&now_mask, &now_present, &left);
    char out[128];
    (void)snprintf(out, sizeof(out),
                   "{\"ok\":true,\"sim\":%u,\"sp\":%u,\"left_ms\":%lu}", (unsigned)now_mask,
                   (unsigned)now_present, (unsigned long)left);
    return web_send_json(req, NULL, out);
}

// --- Сцены: правка списка (§7, §16.7) -------------------------------
//
// Сцены — не «черновик параметров»: config_scene_* сразу пишут NVS, потому что
// это результат действия пользователя. Формы те же, что у /api/params:
// application/x-www-form-urlencoded, разбор через prov_form_get.

static esp_err_t scene_bad_request(httpd_req_t *req)
{
    return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_param\"}");
}

// Числовое поле формы в границах [min, max].
static bool form_u32(const char *body, const char *key, uint32_t min, uint32_t max, uint32_t *out)
{
    char val[24];
    if (prov_form_get(body, key, val, sizeof(val)) != PROV_FORM_OK) {
        return false;
    }
    uint32_t v = 0;
    if (!parse_u32(val, &v) || v < min || v > max) {
        return false;
    }
    *out = v;
    return true;
}

// Необязательное числовое поле: отсутствие поля — не ошибка, остаётся значение
// по умолчанию. Нужно для полей, появившихся позже: прежние рецепты curl и
// скрипты (docs/WEBUI.md) не знают про fade_in_ms и кривые, и ломать их незачем.
static bool form_u32_opt(const char *body, const char *key, uint32_t min, uint32_t max,
                         uint32_t *out)
{
    char val[24];
    const prov_form_result_t r = prov_form_get(body, key, val, sizeof(val));
    if (r == PROV_FORM_MISSING) {
        return true;
    }
    if (r != PROV_FORM_OK) {
        return false;
    }
    uint32_t v = 0;
    if (!parse_u32(val, &v) || v < min || v > max) {
        return false;
    }
    *out = v;
    return true;
}

// Поле pin: -1, none или пусто — сцена без входа (только с пульта).
static bool form_pin(const char *body, int8_t *out)
{
    char val[16];
    if (prov_form_get(body, "pin", val, sizeof(val)) != PROV_FORM_OK) {
        return false;
    }
    if (val[0] == '\0' || strcmp(val, "none") == 0 || strcmp(val, "-1") == 0) {
        *out = CCT_PIN_NONE;
        return true;
    }
    uint32_t v = 0;
    if (!parse_u32(val, &v) || v > 30u || cct_pin_channel((int)v) < 0) {
        return false;
    }
    *out = (int8_t)v;
    return true;
}

// POST /api/scene/save: id = 0/пусто — создать, иначе изменить.
static esp_err_t handler_scene_save(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }

    uint32_t id = 0;
    char val[24];
    const prov_form_result_t idr = prov_form_get(body, "id", val, sizeof(val));
    if (idr == PROV_FORM_TOO_LONG) {
        return scene_bad_request(req);
    }
    if (idr == PROV_FORM_OK && val[0] != '\0' && (!parse_u32(val, &id) || id > CCT_SCENES_MAX)) {
        return scene_bad_request(req);
    }

    cct_scene_cfg_t sc;
    memset(&sc, 0, sizeof(sc));

    // Имя: до CCT_SCENE_NAME_LEN - 1 байт UTF-8. Буфер длиннее поля, чтобы
    // отличить «ровно влезло» от «обрезано» проверкой strlen.
    char name[CCT_SCENE_NAME_LEN + 8];
    if (prov_form_get(body, "name", name, sizeof(name)) != PROV_FORM_OK ||
        strlen(name) >= (size_t)CCT_SCENE_NAME_LEN) {
        return scene_bad_request(req);
    }

    uint32_t warm = 0;
    uint32_t cool = 0;
    uint32_t hold = 0;
    uint32_t fade = 0;
    uint32_t priority = 0;
    // Новые поля сцены: нет в форме — время включения берём умолчанием
    // для новых сцен (1 с), кривые — линейные.
    uint32_t fade_in = CCT_SCENE_FADE_IN_DEFAULT_MS;
    uint32_t curve_in = (uint32_t)CCT_CURVE_LINEAR;
    uint32_t curve_out = (uint32_t)CCT_CURVE_LINEAR;
    if (!form_u32(body, "warm", 0, CCT_LEVEL_PCT_MAX, &warm) ||
        !form_u32(body, "cool", 0, CCT_LEVEL_PCT_MAX, &cool) ||
        !form_u32(body, "hold_ms", 0, CCT_HOLD_MS_MAX, &hold) ||
        !form_u32(body, "fade_out_ms", 0, CCT_FADE_MS_MAX, &fade) ||
        !form_u32_opt(body, "fade_in_ms", 0, CCT_FADE_MS_MAX, &fade_in) ||
        !form_u32_opt(body, "curve_in", 0, CCT_CURVE_COUNT - 1u, &curve_in) ||
        !form_u32_opt(body, "curve_out", 0, CCT_CURVE_COUNT - 1u, &curve_out) ||
        !form_u32(body, "priority", 1, CCT_SCENES_PRIO_MAX, &priority)) {
        return scene_bad_request(req);
    }

    int8_t pin = CCT_PIN_NONE;
    if (!form_pin(body, &pin)) {
        return scene_bad_request(req);
    }

    // pin_take=1 — пользователь подтвердил переназначение: пин забирается у
    // сцены, которой он принадлежал (она остаётся «только с пульта», §7.2).
    // Без подтверждения сервер отвечает 409 pin_busy и называет владелицу.
    uint32_t pin_take = 0;
    const prov_form_result_t tr = prov_form_get(body, "pin_take", val, sizeof(val));
    if (tr == PROV_FORM_TOO_LONG || (tr == PROV_FORM_OK && (!parse_u32(val, &pin_take) || pin_take > 1u))) {
        return scene_bad_request(req);
    }

    // pin_low в редакторе не показывается: страница присылает текущее значение.
    // Если поля нет — активный низкий, как у модулей EL817 (§5.2 п.2).
    uint32_t pin_low = 1;
    const prov_form_result_t lr = prov_form_get(body, "pin_low", val, sizeof(val));
    if (lr == PROV_FORM_TOO_LONG) {
        return scene_bad_request(req);
    }
    if (lr == PROV_FORM_OK && (!parse_u32(val, &pin_low) || pin_low > 1u)) {
        return scene_bad_request(req);
    }

    // Длина уже проверена выше (strlen < CCT_SCENE_NAME_LEN), поэтому memcpy
    // вместо snprintf: компилятор не видит связи и ругается на возможное усечение.
    memcpy(sc.name, name, strlen(name) + 1u);
    sc.warm = (uint8_t)warm;
    sc.cool = (uint8_t)cool;
    sc.hold_ms = hold;
    sc.fade_in_ms = (uint16_t)fade_in;
    sc.fade_out_ms = (uint16_t)fade;
    sc.curve_in = (uint8_t)curve_in;
    sc.curve_out = (uint8_t)curve_out;
    sc.priority = (uint8_t)priority;
    sc.pin = pin;
    sc.pin_low = (uint8_t)pin_low;

    int new_id = (int)id;
    int busy = 0;
    int freed = 0;
    const esp_err_t err =
        config_scene_save((int)id, &sc, pin_take != 0u, &busy, &freed, &new_id);
    if (err == ESP_ERR_INVALID_STATE && busy >= 1) {
        // Пин занят: страница спрашивает подтверждение и повторяет запрос с
        // pin_take=1. Номер владелицы отдаём индексом 1…count — по нему
        // страница показывает имя и саму сцену.
        const cct_config_t *ccfg = config_get();
        const char *oname = "";
        if (busy <= (int)ccfg->scenes.count) {
            oname = ccfg->scenes.items[busy - 1].name;
        }
        char name[2 * CCT_SCENE_NAME_LEN + 8];
        json_escape(oname, name, sizeof(name));
        char out[256];
        (void)snprintf(out, sizeof(out),
                       "{\"ok\":false,\"error\":\"pin_busy\",\"pin\":%d,\"busy_id\":%d,"
                       "\"busy_name\":\"%s\"}",
                       (int)pin, busy, name);
        return web_send_json(req, "409 Conflict", out);
    }
    if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_NO_MEM) {
        return scene_bad_request(req);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "scene save: %s", esp_err_to_name(err));
        return web_send_json(req, "500 Internal Server Error",
                             "{\"ok\":false,\"error\":\"save_failed\"}");
    }

    char out[96];
    (void)snprintf(out, sizeof(out), "{\"ok\":true,\"id\":%d,\"freed\":%d}", new_id, freed);
    return web_send_json(req, NULL, out);
}

// POST /api/scene/del: удалить сцену по id.
static esp_err_t handler_scene_del(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }
    uint32_t id = 0;
    if (!form_u32(body, "id", 1, CCT_SCENES_MAX, &id)) {
        return scene_bad_request(req);
    }
    if (config_scene_del((int)id) != ESP_OK) {
        return scene_bad_request(req);
    }
    return web_send_json(req, NULL, "{\"ok\":true}");
}

// POST /api/scene/sel: ручной выбор; id = 0 — OFF. Нажатие на «Пульте»
// применяется всегда, независимо от приоритета и состояния входов (§7.1),
// поэтому 409 lower_priority больше не бывает: отказ — только на неверный id.
static esp_err_t handler_scene_sel(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }
    uint32_t id = 0;
    if (!form_u32(body, "id", 0, CCT_SCENES_MAX, &id)) {
        return scene_bad_request(req);
    }
    if (id == 0u) {
        input_off();
        return web_send_json(req, NULL, "{\"ok\":true}");
    }
    const cct_config_t *cfg = config_get();
    if (id > (uint32_t)cfg->scenes.count) {
        return scene_bad_request(req);
    }
    if (!input_scene_select((int)id)) {
        return scene_bad_request(req);
    }
    return web_send_json(req, NULL, "{\"ok\":true}");
}

// POST /api/off: принудительное гашение до изменения входа (§9).
static esp_err_t handler_off(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    input_off();
    return web_send_json(req, NULL, "{\"ok\":true}");
}

// --- Привязка Node к Hub (§10.7) --------------------------------

// POST /api/bind, поле mac: Hub закрепляет Node за собой и выдаёт ему
// свободный номер. Адрес приходит из MSG_INFO, MAC — из таблицы устройств.
static esp_err_t handler_bind(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    if (config_build_role() == CCT_ROLE_NODE) {
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"node\"}");
    }
    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }
    char mac_text[24];
    if (prov_form_get(body, "mac", mac_text, sizeof(mac_text)) != PROV_FORM_OK) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_param\"}");
    }
    uint8_t mac[6];
    if (!params_parse_mac(mac_text, mac)) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_param\"}");
    }

    link_device_t devs[LINK_DEVICES_MAX];
    const size_t n = link_get_devices(devs, LINK_DEVICES_MAX);
    bool found = false;
    bool used[256];
    memset(used, 0, sizeof(used));
    for (size_t i = 0; i < n; ++i) {
        if (memcmp(devs[i].mac, mac, sizeof(mac)) == 0) {
            found = true;
        }
        if (devs[i].bound) {
            used[devs[i].id] = true;
        }
    }
    if (!found) {
        return web_send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not_found\"}");
    }
    uint8_t id = 0;
    for (uint32_t cand = 2; cand < 255u; ++cand) {
        if (!used[cand]) {
            id = (uint8_t)cand;
            break;
        }
    }
    if (id == 0u) {
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"no_free_id\"}");
    }

    // BIND — unicast без подтверждения на уровне ESP-NOW: успешная постановка в
    // очередь ещё не значит, что Node его принял. Повторяем и ждём ACK с
    // назначенным id; иначе UI показывал «Привязан» при потерянном кадре.
    // Окно до ~4,5 с, а не 0,9 с: непривязанный Node, который давно не слышал
    // Hub’а, сканирует каналы и слушает свой канал урывками (60 мс на канал),
    // поэтому кадр может попасть в него только к концу прохода. На стенде
    // «холодная» привязка отвечала на 3,1 с, и Hub успевал сдаться раньше,
    // хотя привязка фактически состоялась. Нормальный случай (Node только что
    // искали или он уже на связи) отвечает за первый же шаг, ~0,45 с.
    bool confirmed = false;
    esp_err_t err = ESP_OK;
    for (int attempt = 0; attempt < 10 && !confirmed; ++attempt) {
        err = link_bind_node(mac, id);
        if (err != ESP_OK) {
            break;
        }
        confirmed = link_wait_bound(mac, id, 450u);
    }
    if (!confirmed) {
        // Модуль привязку не подтвердил: строку из таблицы убираем, иначе она
        // висит в списке до перезагрузки и предлагает «Привязать» то, чего уже
        // нет в эфире (§10.7).
        (void)link_forget_device(mac);
        return web_send_json(req, "504 Gateway Timeout",
                             "{\"ok\":false,\"error\":\"bind_timeout\"}");
    }

    // §5.5: привязка подтверждена — три быстрые вспышки на индикаторе
    // Hub’а. Node показывает то же самое сам, увидев переход «не привязан →
    // привязан» в link_task, поэтому второго кадра для этого не нужно.
    status_note_bind_ok();

    // Сеть передаём сразу после привязки (§10.11): при монтаже десятка модулей
    // не нужно прописывать Wi-Fi каждому по USB — Node сам подключится к сети
    // Hub и начнёт сообщать свой адрес.
    const cct_config_t *cfg = config_get();
    if (cfg->wifi_ssid[0] != '\0') {
        (void)link_prov_node(mac, cfg->wifi_ssid, cfg->wifi_password);
    }

    char out[48];
    (void)snprintf(out, sizeof(out), "{\"ok\":true,\"id\":%u}", (unsigned)id);
    return web_send_json(req, NULL, out);
}

// Ищет модуль в таблице устройств по полю `mac` (предпочтительно) или `id`.
// MAC — единственный однозначный ключ: у двух непривязанных Node id одинаковый
// (оба 2 по умолчанию), и по id легко мигнуть не тому.
static bool web_find_device_mac(const char *body, uint8_t mac[6])
{
    if (body == NULL || mac == NULL) {
        return false;
    }
    link_device_t devs[LINK_DEVICES_MAX];
    const size_t n = link_get_devices(devs, LINK_DEVICES_MAX);
    char text[24];

    if (prov_form_get(body, "mac", text, sizeof(text)) == PROV_FORM_OK) {
        uint8_t want[6];
        if (!params_parse_mac(text, want)) {
            return false;
        }
        for (size_t i = 0; i < n; ++i) {
            if (memcmp(devs[i].mac, want, sizeof(want)) == 0) {
                memcpy(mac, want, sizeof(want));
                return true;
            }
        }
        return false;
    }

    if (prov_form_get(body, "id", text, sizeof(text)) == PROV_FORM_OK) {
        const long want = strtol(text, NULL, 10);
        if (want < 2 || want > 254) {
            return false;
        }
        for (size_t i = 0; i < n; ++i) {
            if (devs[i].id == (uint8_t)want) {
                memcpy(mac, devs[i].mac, sizeof(devs[i].mac));
                return true;
            }
        }
    }
    return false;
}

// POST /api/unbind: Node — забыть Hub; Hub — отвязать выбранный модуль
// (§10.10). До 1.10.2 отвязка была только со страницы самого Node, а у
// него точки доступа нет: при монтаже это означало идти к каждой коробке с
// ноутбуком.
static esp_err_t handler_unbind(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    if (config_build_role() == CCT_ROLE_NODE) {
        (void)link_unbind_node();
        return web_send_json(req, NULL, "{\"ok\":true}");
    }

    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }
    uint8_t mac[6];
    if (!web_find_device_mac(body, mac)) {
        return web_send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not_found\"}");
    }
    // Node подтверждает отвязку ACK'ом ещё по старой привязке: если ACK не
    // пришёл, модуля нет на связи и утверждать «отвязан» нельзя.
    if (!link_unbind_remote(mac, 300u)) {
        return web_send_json(req, "504 Gateway Timeout",
                             "{\"ok\":false,\"error\":\"unbind_timeout\"}");
    }
    (void)link_forget_device(mac);
    return web_send_json(req, NULL, "{\"ok\":true}");
}

// POST /api/blink: мигнуть светом конкретного Node, чтобы найти его в коробке
// (§10.9). Поля: mac (предпочтительно) или id, n — число вспышек
// (1…10, по умолчанию 3), ms — длительность фазы (по умолчанию 300).
static esp_err_t handler_blink(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    if (config_build_role() == CCT_ROLE_NODE) {
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"node\"}");
    }

    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }
    uint8_t mac[6];
    if (!web_find_device_mac(body, mac)) {
        return web_send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not_found\"}");
    }

    uint8_t count = 3u;
    uint16_t half = 300u;
    char text[8];
    if (prov_form_get(body, "n", text, sizeof(text)) == PROV_FORM_OK) {
        const long v = strtol(text, NULL, 10);
        if (v >= 1 && v <= (long)CCT_BLINK_COUNT_MAX) {
            count = (uint8_t)v;
        }
    }
    if (prov_form_get(body, "ms", text, sizeof(text)) == PROV_FORM_OK) {
        const long v = strtol(text, NULL, 10);
        if (v >= 50 && v <= (long)CCT_BLINK_HALF_MS_MAX) {
            half = (uint16_t)v;
        }
    }

    const esp_err_t err = link_blink_node(mac, count, half);
    if (err != ESP_OK) {
        return web_send_json(req, "502 Bad Gateway", "{\"ok\":false,\"error\":\"send_failed\"}");
    }
    char out[64];
    (void)snprintf(out, sizeof(out), "{\"ok\":true,\"count\":%u,\"half_ms\":%u}", (unsigned)count,
                   (unsigned)half);
    return web_send_json(req, NULL, out);
}

// POST /api/search: Hub на несколько секунд выходит из сети и объявляет свой
// канал всем Node в округе (§10.12). Ответ уходит ДО отключения: сам
// поиск выполняет link_task с задержкой в 800 мс. Страница на это время
// недоступна — она предлагает подождать и переподключается сама.
static esp_err_t handler_search(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    if (config_build_role() == CCT_ROLE_NODE) {
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"node\"}");
    }
    const esp_err_t err = link_search_start();
    if (err == ESP_ERR_INVALID_STATE) {
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"busy\"}");
    }
    if (err != ESP_OK) {
        return web_send_json(req, "500 Internal Server Error",
                             "{\"ok\":false,\"error\":\"failed\"}");
    }
    char out[64];
    (void)snprintf(out, sizeof(out), "{\"ok\":true,\"duration_ms\":%u}",
                   (unsigned)LINK_SEARCH_DURATION_MS);
    return web_send_json(req, NULL, out);
}

// --- GET /wiring.png: схема подключения (§16.8) ------------------------------
// Встроенный файл (EMBED_FILES в CMakeLists): внешние файлы устройству не нужны,
// схема едет вместе с прошивкой и не может «отстать» от неё.
extern const uint8_t wiring_png_start[] asm("_binary_wiring_png_start");
extern const uint8_t wiring_png_end[] asm("_binary_wiring_png_end");

static esp_err_t handler_wiring(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    const size_t len = (size_t)(wiring_png_end - wiring_png_start);
    httpd_resp_set_type(req, "image/png");
    // Картинка меняется только с прошивкой: сутки кэша экономят ≈95 КБ на каждом
    // открытии страницы.
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(req, (const char *)wiring_png_start, (ssize_t)len);
}

// --- POST /api/params --------------------------------------------------------

static bool needs_reboot(const char *name)
{
    static const char *const kReboot[] = {"ip_mode", "ip_addr", "ip_mask", "ip_gw",
                                          "pwm_frequency", "pwm_resolution"};
    for (size_t i = 0; i < sizeof(kReboot) / sizeof(kReboot[0]); ++i) {
        if (strcmp(name, kReboot[i]) == 0) {
            return true;
        }
    }
    return false;
}

// Отложенное применение Wi-Fi: сначала ответ, потом переключение сети.
static void wifi_apply_cb(void *arg)
{
    (void)arg;
    const cct_config_t *cfg = config_get();
    ESP_LOGI(TAG, "applying wifi ssid='%s'", cfg->wifi_ssid);
    (void)wifi_connect(cfg->wifi_ssid, cfg->wifi_password);
    if (cfg->wifi_ssid[0] == '\0') {
        // Сети нет — сразу режим настройки: страница снова доступна с телефона.
        (void)wifi_setup_open(true);
        return;
    }
    if (s_guard_timer != NULL) {
        (void)esp_timer_start_once(s_guard_timer, (uint64_t)WEB_WIFI_GUARD_MS * 1000u);
    }
}

static void guard_cb(void *arg)
{
    (void)arg;
    wifi_status_t w;
    wifi_get_status(&w);
    if (w.connected) {
        return;
    }
    // §11.4 + §16.7: не смогли подключиться к новой сети — даём точку доступа,
    // чтобы сеть можно было поправить с телефона, не ища кабель.
    ESP_LOGW(TAG, "no connection in %d s, raising setup AP", WEB_WIFI_GUARD_MS / 1000);
    (void)wifi_setup_open(true);
}

static esp_err_t handler_params(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    static char body[WEB_BODY_MAX];
    if (web_read_body(req, body, sizeof(body)) < 0) {
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_body\"}");
    }

    size_t saved = 0;
    bool wifi_change = false;
    bool reboot = false;
    char failed[192];
    failed[0] = '\0';
    size_t failed_count = 0;

    size_t count = 0;
    const cct_param_t *all = params_all(&count);
    for (size_t i = 0; i < count; ++i) {
        const cct_param_t *p = &all[i];
        char val[96];
        const prov_form_result_t r = prov_form_get(body, p->name, val, sizeof(val));
        if (r == PROV_FORM_MISSING) {
            continue;
        }
        if (r == PROV_FORM_TOO_LONG) {
            if (failed_count > 0) {
                (void)strncat(failed, ", ", sizeof(failed) - strlen(failed) - 1);
            }
            (void)strncat(failed, p->name, sizeof(failed) - strlen(failed) - 1);
            ++failed_count;
            continue;
        }
        if (val[0] == '\0') {
            continue;  // пустое поле — «не менять»: иначе форма стирала бы пароли
        }
        // ip_addr/ip_mask/ip_gw: в статическом режиме мусор всё равно откатит
        // ip_mode, но лучше не сохранять его в NVS вовсе — ошибка видна сразу.
        if (strncmp(p->name, "ip_", 3) == 0 && p->type == CCT_P_STR) {
            uint32_t parsed = 0;
            if (!ip_parse(val, &parsed)) {
                if (failed_count > 0) {
                    (void)strncat(failed, ", ", sizeof(failed) - strlen(failed) - 1);
                }
                (void)strncat(failed, p->name, sizeof(failed) - strlen(failed) - 1);
                ++failed_count;
                continue;
            }
        }
        if (config_set(p->name, val, NULL) != ESP_OK) {
            if (failed_count > 0) {
                (void)strncat(failed, ", ", sizeof(failed) - strlen(failed) - 1);
            }
            (void)strncat(failed, p->name, sizeof(failed) - strlen(failed) - 1);
            ++failed_count;
            continue;
        }
        ++saved;
        if (strcmp(p->name, "wifi_ssid") == 0 || strcmp(p->name, "wifi_password") == 0) {
            wifi_change = true;
        }
        if (needs_reboot(p->name)) {
            reboot = true;
        }
    }

    if (saved > 0) {
        // Групповая запись: каждое значение уже прошло config_set, но связанные
        // параметры (ip_mode ⟂ ip_addr, timeout ⟂ heartbeat) надо проверить по
        // ИТОГОВОМУ набору, а не по промежуточному состоянию.
        const int fixes = config_revalidate();
        if (fixes > 0) {
            ESP_LOGW(TAG, "post-apply validation fixed %d parameter(s)", fixes);
        }
        const esp_err_t err = config_save();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "config_save: %s", esp_err_to_name(err));
            return web_send_json(req, "500 Internal Server Error",
                                 "{\"ok\":false,\"error\":\"save_failed\"}");
        }
        ESP_LOGI(TAG, "params applied: %u (wifi=%d reboot=%d)", (unsigned)saved, (int)wifi_change,
                 (int)reboot);
    }

    char out[384];
    if (failed_count == 0) {
        (void)snprintf(out, sizeof(out),
                       "{\"ok\":true,\"saved\":%u,\"wifi\":%s,\"reboot\":%s,\"errors\":{}}",
                       (unsigned)saved, wifi_change ? "true" : "false", reboot ? "true" : "false");
    } else {
        char esc[256];
        json_escape(failed, esc, sizeof(esc));
        (void)snprintf(out, sizeof(out),
                       "{\"ok\":false,\"saved\":%u,\"error\":\"%s\",\"wifi\":%s,\"reboot\":%s}",
                       (unsigned)saved, esc, wifi_change ? "true" : "false",
                       reboot ? "true" : "false");
    }

    if (wifi_change && s_wifi_timer != NULL) {
        (void)esp_timer_start_once(s_wifi_timer, (uint64_t)WEB_WIFI_APPLY_MS * 1000u);
    }
    return web_send_json(req, NULL, out);
}

// --- GET /api/scan -----------------------------------------------------------

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    size_t count;
} scan_ctx_t;

static void scan_cb(const wifi_scan_entry_t *entry, void *ctx)
{
    scan_ctx_t *sc = (scan_ctx_t *)ctx;
    if (sc == NULL || entry == NULL) {
        return;
    }
    (void)cct_json_scan_append(sc->buf, sc->cap, &sc->len, &sc->count, entry->ssid,
                               (int)entry->rssi, (unsigned)entry->channel, entry->secure);
}

static esp_err_t handler_scan(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    static char buf[1200];
    scan_ctx_t sc = {.buf = buf, .len = 0, .cap = sizeof(buf), .count = 0};
    // Префикс ровно из литерала: считать его «на глаз» (8 вместо 9) — готовый
    // сломанный JSON вида {"nets":{...}}.
    static const char kHead[] = "{\"nets\":[";
    const size_t head = sizeof(kHead) - 1;
    memcpy(buf, kHead, head);
    sc.len = head;
    const esp_err_t err = wifi_scan(scan_cb, &sc, NULL);
    if (err != ESP_OK) {
        return web_send_json(req, "500 Internal Server Error",
                             "{\"ok\":false,\"error\":\"scan_failed\"}");
    }
    if (sc.len >= sc.cap) {
        sc.len = sc.cap - 1u;
    }
    buf[sc.len] = '\0';
    // scan_cb держит два байта запаса, но проверяем и здесь: буфер статический,
    // а цена ошибки — запись за его границей.
    if (sc.len + 2u < sc.cap) {
        buf[sc.len++] = ']';
        buf[sc.len++] = '}';
        buf[sc.len] = '\0';
    }
    return web_send_json(req, NULL, buf);
}

// --- POST /api/reboot и /api/wifi/forget -------------------------------------

static void reboot_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static esp_err_t handler_reboot(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    const esp_err_t err = web_send_json(req, NULL, "{\"ok\":true,\"reboot\":true}");
    if (s_reboot_timer != NULL) {
        (void)esp_timer_start_once(s_reboot_timer, (uint64_t)WEB_REBOOT_MS * 1000u);
    }
    return err;
}

static esp_err_t handler_forget(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    // «Забыть сеть»: пустой SSID переводит устройство в режим настройки (§11.3).
    if (config_set("wifi_ssid", "", NULL) != ESP_OK || config_save() != ESP_OK) {
        return web_send_json(req, "500 Internal Server Error",
                             "{\"ok\":false,\"error\":\"save_failed\"}");
    }
    const esp_err_t err = web_send_json(req, NULL, "{\"ok\":true,\"setup\":true}");
    if (s_wifi_timer != NULL) {
        (void)esp_timer_start_once(s_wifi_timer, (uint64_t)WEB_WIFI_APPLY_MS * 1000u);
    }
    return err;
}

// --- GET / (страница) --------------------------------------------------------

static esp_err_t handler_index(httpd_req_t *req)
{
    if (web_require_auth(req) != ESP_OK) {
        return ESP_OK;
    }
    return web_page_send(req);
}

// --- Жизненный цикл ----------------------------------------------------------

static void on_wifi_event(cct_wifi_event_t event, uint8_t channel, void *ctx)
{
    (void)channel;
    (void)ctx;
    if (event == WIFI_EVT_CONNECTED && s_guard_timer != NULL) {
        (void)esp_timer_stop(s_guard_timer);  // подключились — точка доступа не нужна
    }
}

static esp_err_t create_timer(esp_timer_cb_t cb, const char *name, esp_timer_handle_t *out)
{
    const esp_timer_create_args_t args = {
        .callback = cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = name,
    };
    return esp_timer_create(&args, out);
}

esp_err_t web_init(void)
{
    if (s_reboot_timer != NULL) {
        return ESP_OK;  // повторная инициализация не нужна
    }
    esp_err_t err = create_timer(wifi_apply_cb, "web_wifi", &s_wifi_timer);
    if (err != ESP_OK) {
        return err;
    }
    err = create_timer(guard_cb, "web_guard", &s_guard_timer);
    if (err != ESP_OK) {
        return err;
    }
    err = create_timer(reboot_cb, "web_reboot", &s_reboot_timer);
    if (err != ESP_OK) {
        return err;
    }
    return wifi_subscribe(on_wifi_event, NULL);
}

esp_err_t web_register_httpd(httpd_handle_t server)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = handler_index, .user_ctx = NULL},
        {.uri = "/wiring.png", .method = HTTP_GET, .handler = handler_wiring, .user_ctx = NULL},
        {.uri = "/api/status", .method = HTTP_GET, .handler = handler_status, .user_ctx = NULL},
        {.uri = "/api/scenes", .method = HTTP_GET, .handler = handler_scenes, .user_ctx = NULL},
        {.uri = "/api/scene/save",
         .method = HTTP_POST,
         .handler = handler_scene_save,
         .user_ctx = NULL},
        {.uri = "/api/scene/del",
         .method = HTTP_POST,
         .handler = handler_scene_del,
         .user_ctx = NULL},
        {.uri = "/api/scene/sel",
         .method = HTTP_POST,
         .handler = handler_scene_sel,
         .user_ctx = NULL},
        {.uri = "/api/off", .method = HTTP_POST, .handler = handler_off, .user_ctx = NULL},
        {.uri = "/api/bind", .method = HTTP_POST, .handler = handler_bind, .user_ctx = NULL},
        {.uri = "/api/unbind", .method = HTTP_POST, .handler = handler_unbind, .user_ctx = NULL},
        {.uri = "/api/blink", .method = HTTP_POST, .handler = handler_blink, .user_ctx = NULL},
        {.uri = "/api/search", .method = HTTP_POST, .handler = handler_search,
         .user_ctx = NULL},
        {.uri = "/api/link", .method = HTTP_GET, .handler = handler_link, .user_ctx = NULL},
        {.uri = "/api/devices", .method = HTTP_GET, .handler = handler_devices, .user_ctx = NULL},
        {.uri = "/api/inputs", .method = HTTP_GET, .handler = handler_inputs, .user_ctx = NULL},
        {.uri = "/api/sim", .method = HTTP_POST, .handler = handler_sim, .user_ctx = NULL},
        {.uri = "/api/params", .method = HTTP_POST, .handler = handler_params, .user_ctx = NULL},
        {.uri = "/api/scan", .method = HTTP_GET, .handler = handler_scan, .user_ctx = NULL},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = handler_reboot, .user_ctx = NULL},
        {.uri = "/api/wifi/forget",
         .method = HTTP_POST,
         .handler = handler_forget,
         .user_ctx = NULL},
    };
    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        const esp_err_t r = httpd_register_uri_handler(server, &uris[i]);
        if (r != ESP_OK) {
            ESP_LOGE(TAG, "register %s: %s", uris[i].uri, esp_err_to_name(r));
            err = r;
        }
    }
    ESP_LOGI(TAG, "web ui registered (%u handlers)", (unsigned)(sizeof(uris) / sizeof(uris[0])));
    return err;
}
