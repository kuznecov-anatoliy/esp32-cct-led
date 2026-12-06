// Страница настройки Wi-Fi на точке доступа (§11.4).
//
// Сервер живёт только пока поднята AP настройки: cct_wifi сообщает об этом
// событиями WIFI_EVT_AP_STARTED / WIFI_EVT_AP_STOPPED. Порт 80 — тот же, что у
// OTA; одновременно они не работают, а cct_ota повторяет попытку привязки.

#include "cct_provision.h"

#include <stdio.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "cct_config.h"
#include "cct_wifi.h"
#include "prov_dns.h"
#include "prov_form.h"

static const char *TAG = "prov";

#define PROV_HTTP_PORT 80
// wifi_scan() внутри обработчика блокирует задачу на 1–2 с и требует запаса.
#define PROV_TASK_STACK 6144

static httpd_handle_t s_server;

// §11.4: страница без внешних файлов — прошивка должна работать без интернета.
// Атрибуты и строки в одинарных кавычках, чтобы не экранировать их в C.
static const char kPage[] =
    "<!doctype html>\n"
    "<html lang='ru'><head><meta charset='utf-8'>\n"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>\n"
    "<title>CCT - настройка Wi-Fi</title><style>\n"
    "body{font:16px system-ui,sans-serif;margin:0;padding:16px;background:#101012;color:#eee}\n"
    "h1{font-size:18px;margin:0 0 12px}\n"
    ".card{background:#1c1c1f;border-radius:10px;padding:14px;margin-bottom:12px}\n"
    "label{display:block;font-size:13px;color:#9a9aa0;margin:10px 0 4px}\n"
    "input{width:100%;box-sizing:border-box;padding:11px;border-radius:8px;border:1px solid #333;"
    "background:#0b0b0c;color:#eee;font-size:16px}\n"
    "button{width:100%;padding:12px;margin-top:12px;border:0;border-radius:8px;background:#2f6feb;"
    "color:#fff;font-size:16px}\n"
    "button.ghost{background:#2a2a2e;color:#ddd;margin-top:8px}\n"
    ".net{display:flex;justify-content:space-between;gap:8px;padding:9px 2px;"
    "border-bottom:1px solid #26262a;cursor:pointer}\n"
    ".net:last-child{border-bottom:0}\n"
    ".rssi{color:#8a8a90;font-size:13px;white-space:nowrap}\n"
    "#msg{margin-top:10px;font-size:14px;min-height:20px}\n"
    ".ok{color:#4ade80}.err{color:#f87171}.dim{color:#9a9aa0;font-size:13px}\n"
    "</style></head><body>\n"
    "<h1>Настройка Wi-Fi</h1>\n"
    "<div class='card'>\n"
    "<div class='dim' id='state'>Состояние...</div>\n"
    "<form id='f'>\n"
    "<label for='s'>Сеть (SSID)</label>\n"
    "<input id='s' name='ssid' placeholder='Имя сети' autocomplete='off' autocapitalize='none' "
    "spellcheck='false'>\n"
    "<label for='p'>Пароль</label>\n"
    "<input id='p' name='pass' type='password' placeholder='Пусто для открытой сети'>\n"
    "<button type='submit'>Сохранить и подключиться</button>\n"
    "<button type='button' class='ghost' id='scan'>Обновить список сетей</button>\n"
    "</form>\n"
    "<div id='msg'></div>\n"
    "</div>\n"
    "<div class='card' id='nets'><div class='dim'>Список сетей...</div></div>\n"
    "<script>\n"
    "var s=document.getElementById('s'),p=document.getElementById('p');\n"
    "var msg=document.getElementById('msg'),nets=document.getElementById('nets');\n"
    "function set(t,c){msg.textContent=t;msg.className=c||'';}\n"
    "function state(){fetch('/prov/status').then(function(r){return r.json();}).then(function(j){\n"
    "var d=document.getElementById('state');\n"
    "if(j.connected){d.textContent='Подключено к '+j.ssid+' , адрес '+j.ip;}\n"
    "else if(j.setup){d.textContent='Режим настройки: выберите сеть';}\n"
    "else{d.textContent='Состояние: '+j.state;}\n"
    "}).catch(function(){});}\n"
    "function scan(){nets.innerHTML='<div class=\\'dim\\'>Сканирую...</div>';\n"
    "fetch('/prov/scan').then(function(r){return r.json();}).then(function(j){\n"
    "nets.innerHTML='';\n"
    "var a=j.nets||[];if(!a.length){nets.innerHTML='<div class=\\'dim\\'>Сети не найдены</div>';return;}\n"
    "a.forEach(function(x){\n"
    "var d=document.createElement('div');d.className='net';\n"
    "var n=document.createElement('span');n.textContent=x.ssid||'(скрытая)';\n"
    "var r=document.createElement('span');r.className='rssi';\n"
    "r.textContent=x.ch+' • '+x.rssi+' dBm'+(x.secure?' •':' • откр.');\n"
    "d.appendChild(n);d.appendChild(r);\n"
    "d.onclick=function(){s.value=x.ssid;p.value='';set('Выбрана сеть '+x.ssid,'');};\n"
    "nets.appendChild(d);});\n"
    "}).catch(function(){nets.innerHTML='<div class=\\'dim\\'>Ошибка сканирования</div>';});}\n"
    "document.getElementById('scan').onclick=scan;\n"
    "document.getElementById('f').onsubmit=function(e){e.preventDefault();\n"
    "if(!s.value){set('Введите имя сети','err');return;}\n"
    "set('Отправляю...','');\n"
    "var body='ssid='+encodeURIComponent(s.value)+'&pass='+encodeURIComponent(p.value);\n"
    "fetch('/prov/wifi',{method:'POST',"
    "headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})\n"
    ".then(function(r){return r.json();}).then(function(j){\n"
    "if(!j.ok){set('Ошибка: '+(j.error||'неизвестно'),'err');return;}\n"
    "set('Подключаюсь к сети...','');\n"
    "var n=0,h=setInterval(function(){n++;\n"
    "fetch('/prov/status').then(function(r){return r.json();}).then(function(k){\n"
    "if(k.connected){clearInterval(h);set('Готово: '+k.ssid+', адрес '+k.ip+'. "
    "Точка настройки сейчас закроется, переключитесь обратно на домашнюю сеть.','ok');}\n"
    "else if(n>25){clearInterval(h);set('Не удалось подключиться. Проверьте пароль и повторите.',"
    "'err');}\n"
    "}).catch(function(){});},1000);\n"
    "}).catch(function(){set('Ошибка сети','err');});};\n"
    "state();scan();\n"
    "</script></body></html>\n";

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    if (status != NULL) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

// Экранирование строки для JSON: кавычки, обратный слэш и управляющие байты.
// Байты >= 0x20 пропускаются как есть (SSID обычно в UTF-8).
static void json_escape(const char *src, char *dst, size_t len)
{
    if (len == 0) {
        return;
    }
    size_t o = 0;
    for (const char *p = src; p != NULL && *p != '\0' && o + 7u < len; ++p) {
        const unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c < 0x20u) {
            o += (size_t)snprintf(dst + o, len - o, "\\u%04x", c);
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

static esp_err_t handler_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // §11.4: страница должна обновляться при каждом открытии, иначе телефон
    // покажет закешированную копию со старым состоянием.
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kPage, HTTPD_RESP_USE_STRLEN);
}

// Captive portal: проверка связи у телефона приходит на наш сервер (DNS отдаёт
// адрес платы на любой вопрос), и любой незнакомый путь отвечает редиректом на
// страницу настройки. Без этого ОС не открывает страницу автоматически.
static esp_err_t redirect_to_portal(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "setup page: http://192.168.4.1/", HTTPD_RESP_USE_STRLEN);
}

typedef struct {
    httpd_req_t *req;
    bool first;
    int count;
} scan_ctx_t;

static void scan_entry_cb(const wifi_scan_entry_t *entry, void *ctx)
{
    scan_ctx_t *c = (scan_ctx_t *)ctx;
    char ssid[192];
    json_escape(entry->ssid, ssid, sizeof(ssid));
    char chunk[320];
    const int n = snprintf(chunk, sizeof(chunk),
                           "%s{\"ssid\":\"%s\",\"ch\":%u,\"rssi\":%d,\"secure\":%d}",
                           c->first ? "" : ",", ssid, (unsigned)entry->channel, (int)entry->rssi,
                           entry->secure ? 1 : 0);
    if (n < 0 || (size_t)n >= sizeof(chunk)) {
        return;
    }
    if (httpd_resp_sendstr_chunk(c->req, chunk) == ESP_OK) {
        c->first = false;
        ++c->count;
    }
}

static esp_err_t handler_scan(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // Заголовок открывается до сканирования: записи уходят потоком из колбэка.
    if (httpd_resp_sendstr_chunk(req, "{\"nets\":[") != ESP_OK) {
        return ESP_FAIL;
    }
    scan_ctx_t ctx = {.req = req, .first = true, .count = 0};
    const esp_err_t err = wifi_scan(scan_entry_cb, &ctx, NULL);
    char tail[72];
    (void)snprintf(tail, sizeof(tail), "],\"count\":%d,\"ok\":%s}", ctx.count,
                   (err == ESP_OK) ? "true" : "false");
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
    }
    (void)httpd_resp_sendstr_chunk(req, tail);
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t handler_status(httpd_req_t *req)
{
    wifi_status_t st;
    wifi_get_status(&st);
    char ssid[96];
    json_escape(st.ssid, ssid, sizeof(ssid));
    char json[256];
    const char *state = "idle";
    if (st.connected) {
        state = "connected";
    } else if (st.connecting) {
        state = "connecting";
    } else if (st.ap_setup) {
        state = "setup";
    }
    (void)snprintf(json, sizeof(json),
                   "{\"state\":\"%s\",\"connected\":%s,\"setup\":%s,\"ssid\":\"%s\",\"ip\":\"%s\","
                   "\"ap\":%s,\"ap_ip\":\"%s\"}",
                   state, st.connected ? "true" : "false", st.ap_setup ? "true" : "false", ssid,
                   st.ip, st.ap_on ? "true" : "false", st.ap_ip);
    return send_json(req, NULL, json);
}

static esp_err_t handler_wifi_post(httpd_req_t *req)
{
    // Тело — application/x-www-form-urlencoded, максимум ssid (32) + pass (63).
    char body[256];
    const size_t want = (size_t)req->content_len;
    if (want == 0u || want >= sizeof(body)) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_length\"}");
    }
    size_t got = 0;
    while (got < want) {
        const int r = httpd_req_recv(req, body + got, want - got);
        if (r <= 0) {
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"recv\"}");
        }
        got += (size_t)r;
    }
    body[got] = '\0';

    char ssid[CCT_SSID_LEN];
    char pass[CCT_WIFI_PASS_LEN];
    const prov_form_result_t rs = prov_form_get(body, "ssid", ssid, sizeof(ssid));
    const prov_form_result_t rp = prov_form_get(body, "pass", pass, sizeof(pass));
    if (rs == PROV_FORM_TOO_LONG || rp == PROV_FORM_TOO_LONG) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"too_long\"}");
    }
    if (rs != PROV_FORM_OK || ssid[0] == '\0') {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"ssid_required\"}");
    }
    if (rp != PROV_FORM_OK) {
        pass[0] = '\0';
    }

    esp_err_t err = config_set("wifi_ssid", ssid, NULL);
    if (err == ESP_OK) {
        err = config_set("wifi_password", pass, NULL);
    }
    if (err == ESP_OK) {
        err = config_save();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"save\"}");
    }

    err = wifi_connect(ssid, pass);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "connect failed: %s", esp_err_to_name(err));
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"connect\"}");
    }
    ESP_LOGI(TAG, "credentials saved (ssid='%s', %u chars), connecting", ssid,
             (unsigned)strlen(ssid));
    return send_json(req, NULL, "{\"ok\":true}");
}

esp_err_t provision_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = PROV_HTTP_PORT;
    cfg.task_priority = 3;  // ниже задач света (§15.2)
    cfg.stack_size = PROV_TASK_STACK;
    cfg.max_uri_handlers = 4;
    cfg.max_open_sockets = 2;  // телефон + ноутбук
    cfg.lru_purge_enable = true;

    const esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        s_server = NULL;
        return err;
    }

    const httpd_uri_t uri_index = {
        .uri = "/", .method = HTTP_GET, .handler = handler_index, .user_ctx = NULL};
    const httpd_uri_t uri_scan = {
        .uri = "/prov/scan", .method = HTTP_GET, .handler = handler_scan, .user_ctx = NULL};
    const httpd_uri_t uri_status = {
        .uri = "/prov/status", .method = HTTP_GET, .handler = handler_status, .user_ctx = NULL};
    const httpd_uri_t uri_wifi = {
        .uri = "/prov/wifi", .method = HTTP_POST, .handler = handler_wifi_post, .user_ctx = NULL};
    (void)httpd_register_uri_handler(s_server, &uri_index);
    (void)httpd_register_uri_handler(s_server, &uri_scan);
    (void)httpd_register_uri_handler(s_server, &uri_status);
    (void)httpd_register_uri_handler(s_server, &uri_wifi);

    // Незнакомые пути (проверки captive portal у Android/iOS/Windows) — на
    // страницу настройки. 404 сюда попадать уже не должен.
    (void)httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, redirect_to_portal);

    // DNS, отвечающий адресом платы на любой A-запрос: без него телефон не
    // сможет открыть проверку связи и не покажет «войти в сеть».
    wifi_status_t st;
    wifi_get_status(&st);
    uint8_t ip[4] = {192, 168, 4, 1};
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (sscanf(st.ap_ip, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
        ip[0] = (uint8_t)a;
        ip[1] = (uint8_t)b;
        ip[2] = (uint8_t)c;
        ip[3] = (uint8_t)d;
    }
    (void)prov_dns_start(ip);

    ESP_LOGI(TAG, "setup page ready on http://%s/ (%s)", st.ap_ip, st.ap_ssid);
    return ESP_OK;
}

void provision_stop(void)
{
    if (s_server == NULL) {
        return;
    }
    prov_dns_stop();
    (void)httpd_stop(s_server);
    s_server = NULL;
    ESP_LOGI(TAG, "setup page stopped");
}

bool provision_active(void)
{
    return s_server != NULL;
}

static void on_wifi_event(cct_wifi_event_t event, uint8_t channel, void *ctx)
{
    (void)channel;
    (void)ctx;
    switch (event) {
    case WIFI_EVT_AP_STARTED:
        (void)provision_start();
        break;
    case WIFI_EVT_AP_STOPPED:
        provision_stop();
        break;
    default:
        break;
    }
}

esp_err_t provision_init(void)
{
    return wifi_subscribe(on_wifi_event, NULL);
}
