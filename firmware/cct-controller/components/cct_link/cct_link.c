// ESP-NOW: Hub отправляет MSG_CMD/heartbeat и принимает ACK; Node принимает
// команды, подтверждает их ACK и супервизирует связь (§10, §10.6.1).
//
// Hub — единственный отправитель команд: локальная лента управляется
// независимо от результата отправки (критерий №7, §10.7). Node команд не
// отправляет, его единственный кадр — ACK (§10.1), поэтому «перезагрузка Hub
// не требует перезагрузки Node» (§10.6.1 п.4) выполняется само собой.

#include "cct_link.h"

#include <inttypes.h>
#include <string.h>

#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_now.h"
#include "esp_random.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "cct_config.h"
#include "cct_diag.h"
#include "cct_fade_task.h"
#include "cct_ip.h"
#include "cct_proto.h"
#include "cct_wifi.h"

static const char *TAG = "link";

typedef struct {
    uint8_t id;
    uint8_t mac[6];
    bool broadcast;
    bool online;
    volatile uint32_t last_ack_ms;
    uint32_t tx_ok;
    uint32_t tx_fail;
} peer_t;

static const uint8_t k_broadcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static peer_t s_peers[LINK_MAX_PEERS];
static size_t s_peer_count;
static QueueHandle_t s_q;
static uint16_t s_seq;
static uint32_t s_boot_id;
static uint32_t s_last_tx_ms;
static uint32_t s_last_discover_ms;
static bool s_ready;

// Роль: Hub отправляет, Node принимает (§10.1).
static bool s_node;
static uint8_t s_my_id;

// seq общий для link_task и httpd (BIND). Инкремент под критической секцией:
// иначе два кадра уходят с одинаковым номером, и Node отбрасывает второй как
// дубликат.
static portMUX_TYPE s_seq_mux = portMUX_INITIALIZER_UNLOCKED;

static uint16_t seq_take(void)
{
    portENTER_CRITICAL(&s_seq_mux);
    const uint16_t v = s_seq++;
    portEXIT_CRITICAL(&s_seq_mux);
    return v;
}

// --- Состояние приёма на Node ------------------------------------------------
// Пишется из колбэка Wi-Fi (своя задача драйвера), читается input_task и CLI,
// поэтому изменения идут под критической секцией: кадр должен применяться
// целиком (mode+warm+cool+fade), а не частично.
static portMUX_TYPE s_rx_mux = portMUX_INITIALIZER_UNLOCKED;
static cct_proto_seq_t s_rx_seq;
static bool s_remote_valid;
static uint8_t s_remote_mode;
static uint8_t s_remote_warm;
static uint8_t s_remote_cool;
static uint16_t s_remote_fade_ms;
static uint8_t s_remote_curve_up;
static uint8_t s_remote_curve_down;
static uint32_t s_last_rx_ms;
static uint32_t s_rx_frames;
static uint32_t s_rx_dup;
static uint32_t s_lost_count;
static uint32_t s_scans;
static uint32_t s_scan_ok;
static volatile bool s_scan_active;
static volatile bool s_ack_pending;
static volatile uint8_t s_remote_ch;  // канал, на котором работает Node (кэш для CLI)
static uint8_t s_hub_mac[6];
static uint8_t s_hub_id;
static volatile bool s_hub_known;

// --- Привязка к Hub (§10.7) ---------------------------------------
// Node хранит MAC своего Hub в NVS (hub_mac). Пока не привязан — команд
// не принимает, отвечает только на MSG_DISCOVER.
static volatile bool s_bound;
static uint8_t s_bound_mac[6];
static volatile bool s_info_force;
static volatile bool s_bind_pending;
static uint8_t s_bind_mac[6];
static uint8_t s_bind_hub_id;
static uint8_t s_bind_id;

// --- Монтаж на объекте (§10.9–§10.11) --------------------------------
// Мигание, отвязка и приём сети приходят из колбэка приёма, а применяются в
// link_task: в колбэке нельзя ни писать в NVS, ни переключать Wi-Fi (§15.3).
static volatile bool s_blink_pending;
static volatile uint8_t s_blink_count;
static volatile uint16_t s_blink_half_ms;
// Куда сообщить о принятом мигании (индикация на плате, §5.5).
static volatile link_blink_note_t s_blink_note;
static volatile bool s_unbind_pending;
static volatile bool s_prov_pending;
static char s_prov_ssid[CCT_PROV_SSID_MAX + 1u];
static char s_prov_pass[CCT_PROV_PASS_MAX + 1u];

// --- Поиск Node по каналу (§10.12) ----------------------------------
// Hub: объявление своего канала (MSG_ANNOUNCE) на перебираемых каналах.
// Node: канал, услышанный от Hub, — запоминается в espnow_ch навсегда.
static volatile bool s_search_pending;   // запрос принят, поиск ещё не начат
static volatile bool s_search_active;    // идёт проход по каналам
static uint32_t s_search_at_ms;
static volatile bool s_announce_pending;
static volatile uint8_t s_announce_ch;
static uint8_t s_announce_mac[6];
static uint32_t s_scan_hold_until;       // до этого времени скан каналов не нужен

// --- Hub: известные Node (MSG_INFO, §16.9) ------------------------
// Пишется из колбэка приёма (задача драйвера Wi-Fi), читается веб-интерфейсом,
// поэтому доступ под отдельным мьютексом. В NVS таблица не хранится: адрес —
// свойство текущей сети, после перезагрузки Node пришлёт его снова.
typedef struct {
    uint8_t id;
    uint8_t mac[6];
    uint8_t ip[4];
    uint16_t port;
    uint32_t last_ms;
    uint32_t last_ack_ms;  // 0 — ACK ещё не было
    bool bound;            // INFO пришёл unicast — Node привязан к нам
} device_t;

static device_t s_devices[LINK_DEVICES_MAX];
static size_t s_device_count;
static portMUX_TYPE s_dev_mux = portMUX_INITIALIZER_UNLOCKED;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static uint8_t radio_channel(void)
{
    wifi_status_t ws;
    wifi_get_status(&ws);
    return ws.channel;
}

// §10.6: пиры держатся на channel = 0 («текущий канал интерфейса»), поэтому при
// переподключении к роутеру пересборка не требуется. Событие логируется и
// таблица пересобирается на случай, если пир был добавлен с явным каналом.
static void on_wifi_event(cct_wifi_event_t event, uint8_t channel, void *ctx)
{
    (void)ctx;
    if (event != WIFI_EVT_CHANNEL_CHANGED) {
        return;
    }
    if (s_node) {
        // Канал Node переключает сам при поиске (§10.6.1) — это не событие для
        // лога, и таблицы пиров у него нет. Иначе каждый шаг скана давал бы WARN.
        return;
    }
    ESP_LOGW(TAG, "channel %u changed, refreshing peers", (unsigned)channel);
    (void)link_rebuild_peers();
}

static esp_err_t peer_upsert(const peer_t *p)
{
    esp_now_peer_info_t info;
    memset(&info, 0, sizeof(info));
    memcpy(info.peer_addr, p->mac, sizeof(info.peer_addr));
    info.channel = 0;  // «текущий канал интерфейса» (§10.6): переживает смену канала
    info.ifidx = WIFI_IF_STA;
    info.encrypt = false;

    // esp_now_add_peer() на уже существующего пира пишет в лог предупреждение
    // «Peer exists. Please call API esp_now_mod_peer()!», а зовут его на каждый
    // ACK и INFO — то есть дважды в секунду. Сначала спрашиваем таблицу: если
    // пир на нужном интерфейсе и с текущим каналом (channel 0 = «текущий»),
    // пересобирать нечего.
    esp_now_peer_info_t cur;
    if (esp_now_get_peer(p->mac, &cur) == ESP_OK) {
        const uint8_t ch = radio_channel();
        const bool chan_ok = (cur.channel == 0u) || (ch != 0u && cur.channel == ch);
        if (cur.ifidx == WIFI_IF_STA && chan_ok) {
            return ESP_OK;
        }
        return esp_now_mod_peer(&info);
    }
    return esp_now_add_peer(&info);
}

// Привязка: обработчики определены ниже, а вызываются из link_recv_cb.
static void node_on_discover(const uint8_t src[6]);
static void node_on_bind(const uint8_t src[6], const cct_hdr_t *hdr, const cct_cmd_t *payload);

static void count_proto_error(cct_proto_err_t r)
{    switch (r) {
    case CCT_PROTO_ERR_LEN:
        diag_inc(CCT_STAT_RX_BAD_LEN);
        break;
    case CCT_PROTO_ERR_VER:
        diag_inc(CCT_STAT_RX_BAD_VER);
        break;
    case CCT_PROTO_ERR_RANGE:
        diag_inc(CCT_STAT_RX_BAD_RANGE);
        break;
    case CCT_PROTO_ERR_CRC:
        diag_inc(CCT_STAT_RX_BAD_CRC);
        break;
    default:
        break;
    }
}

// --- Общие колбэки ------------------------------------------------------------

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
// IDF v6: send-callback получает esp_now_send_info_t (адрес назначения внутри),
// в v5.x это был голый MAC. Параметр не используется — важна только судьба кадра.
typedef const esp_now_send_info_t *send_cb_arg_t;
#else
typedef const uint8_t *send_cb_arg_t;
#endif

static void link_send_cb(send_cb_arg_t arg, esp_now_send_status_t status)
{
    (void)arg;
    if (status == ESP_NOW_SEND_SUCCESS) {
        diag_inc(CCT_STAT_TX_OK);
    } else {
        diag_inc(CCT_STAT_TX_FAIL);
    }
}

// Hub: ACK от пира (§10.1). Команды идут broadcast, поэтому ACK приходит от
// конкретного MAC — по нему и обновляется запись в таблице устройств.
//
// ACK шлёт только привязанный Node, поэтому он же — источник id: после
// перезагрузки Hub таблица пуста, и без этого новый Node получил бы номер,
// уже занятый старым.
static void hub_on_ack(const esp_now_recv_info_t *info, const cct_hdr_t *hdr)
{
    if (hdr->src_id < 2u) {
        return;  // 0 — broadcast, 1 — Hub: такие id Node не выдаются
    }
    const uint32_t ts = now_ms();
    const uint32_t stamp = (ts != 0u) ? ts : 1u;
    portENTER_CRITICAL(&s_dev_mux);
    size_t i = 0;
    for (; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].mac, info->src_addr, 6) == 0) {
            break;
        }
    }
    if (i == s_device_count) {
        if (s_device_count < LINK_DEVICES_MAX) {
            ++s_device_count;
        } else {
            i = 0;
            for (size_t k = 1; k < s_device_count; ++k) {
                if ((int32_t)(s_devices[k].last_ms - s_devices[i].last_ms) < 0) {
                    i = k;  // самая давняя запись
                }
            }
        }
        memset(&s_devices[i], 0, sizeof(s_devices[i]));
    }
    s_devices[i].id = hdr->src_id;
    memcpy(s_devices[i].mac, info->src_addr, sizeof(s_devices[i].mac));
    s_devices[i].last_ack_ms = stamp;
    s_devices[i].last_ms = stamp;
    s_devices[i].bound = true;
    portEXIT_CRITICAL(&s_dev_mux);
}

// Hub: Node сообщил свой адрес (MSG_INFO). Запись ищется по MAC, а не по id:
// два исполнителя с одинаковым device_id (после клонирования NVS) не должны
// затирать друг друга. Таблица не переполняется: при LINK_DEVICES_MAX записях
// вытесняется самая старая.
static void hub_on_info(const cct_info_t *info, const cct_hdr_t *hdr, const uint8_t mac[6],
                           bool to_broadcast)
{
    const uint32_t now = now_ms();
    portENTER_CRITICAL(&s_dev_mux);
    size_t i = 0;
    for (; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].mac, mac, sizeof(s_devices[i].mac)) == 0) {
            break;
        }
    }
    if (i == s_device_count) {
        if (s_device_count < LINK_DEVICES_MAX) {
            ++s_device_count;
        } else {
            i = 0;
            for (size_t k = 1; k < s_device_count; ++k) {
                if ((int32_t)(s_devices[k].last_ms - s_devices[i].last_ms) < 0) {
                    i = k;  // самая давняя запись
                }
            }
        }
        memset(&s_devices[i], 0, sizeof(s_devices[i]));
    }
    s_devices[i].id = hdr->src_id;
    memcpy(s_devices[i].mac, mac, sizeof(s_devices[i].mac));
    memcpy(s_devices[i].ip, info->ip, sizeof(s_devices[i].ip));
    s_devices[i].port = info->port;
    s_devices[i].last_ms = now;
    // Привязанный Node шлёт INFO unicast, непривязанный — в broadcast.
    s_devices[i].bound = !to_broadcast;
    portEXIT_CRITICAL(&s_dev_mux);
}

size_t link_get_devices(link_device_t *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    const uint32_t now = now_ms();
    const uint32_t timeout = (uint32_t)config_get()->connection_timeout_ms;
    size_t n = 0;
    portENTER_CRITICAL(&s_dev_mux);
    for (size_t i = 0; i < s_device_count && n < cap; ++i) {
        out[n].id = s_devices[i].id;
        memcpy(out[n].mac, s_devices[i].mac, sizeof(out[n].mac));
        memcpy(out[n].ip, s_devices[i].ip, sizeof(out[n].ip));
        out[n].port = s_devices[i].port;
        out[n].age_ms = now - s_devices[i].last_ms;
        out[n].ack_age_ms =
            (s_devices[i].last_ack_ms == 0u) ? 0u : (now - s_devices[i].last_ack_ms);
        out[n].online = (out[n].age_ms < timeout) ||
                        (out[n].ack_age_ms != 0u && out[n].ack_age_ms < timeout);
        out[n].bound = s_devices[i].bound;
        ++n;
    }
    portEXIT_CRITICAL(&s_dev_mux);
    return n;
}

// Node: приём MSG_CMD/MSG_HEARTBEAT с проверкой последовательности (§10.3).
// Обработчик короткий: без логов и без блокирующих вызовов — он живёт в задаче
// драйвера Wi-Fi. ACK отправляет link_task, чтобы не вызывать esp_now_send
// из колбэка приёма.
static void node_on_frame(const esp_now_recv_info_t *info, const cct_hdr_t *hdr,
                           const cct_cmd_t *cmd)
{
    if (hdr->src_id == s_my_id) {
        return;  // собственный кадр, прилетевший эхом через broadcast
    }

    uint32_t skipped = 0;
    if (cct_proto_accept_seq(&s_rx_seq, hdr, cmd, &skipped) != CCT_PROTO_SEQ_NEW) {
        portENTER_CRITICAL(&s_rx_mux);
        ++s_rx_dup;
        portEXIT_CRITICAL(&s_rx_mux);
        return;  // дубликат не перезапускает переход (§9.3 п.9)
    }
    if (skipped != 0u) {
        diag_add(CCT_STAT_SEQ_SKIPS, skipped);
    }

    portENTER_CRITICAL(&s_rx_mux);
    s_remote_valid = true;
    s_remote_mode = cmd->mode;
    s_remote_warm = cmd->warm;
    s_remote_cool = cmd->cool;
    s_remote_fade_ms = cmd->fade_ms;
    // Кривые приходят в flags (§9.7). Номер вне списка — линейная: лучше прямая,
    // чем сценарий, которого в этой прошивке нет.
    const uint8_t cu = cct_flags_curve_up(cmd->flags);
    const uint8_t cd = cct_flags_curve_down(cmd->flags);
    s_remote_curve_up = (cu < CCT_CURVE_COUNT) ? cu : (uint8_t)CCT_CURVE_LINEAR;
    s_remote_curve_down = (cd < CCT_CURVE_COUNT) ? cd : (uint8_t)CCT_CURVE_LINEAR;
    s_last_rx_ms = now_ms();
    ++s_rx_frames;
    memcpy(s_hub_mac, info->src_addr, sizeof(s_hub_mac));
    s_hub_id = hdr->src_id;
    s_hub_known = true;
    // ACK отправляется и на broadcast (§10.5): у Hub нет unicast-пира
    // на каждого Node, и ACK — единственный признак, что конкретный модуль жив.
    s_ack_pending = true;
    portEXIT_CRITICAL(&s_rx_mux);
}

static void link_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (info == NULL || data == NULL || len <= 0) {
        return;
    }

    // PROV — единственный кадр длиной не 22 байта (§10.11). Длина —
    // достаточный признак: тип с другим размером отвергнет разбор.
    if (len == (int)CCT_FRAME_PROV_LEN) {
        if (!s_node) {
            return;  // Hub чужую сеть не принимает
        }
        cct_hdr_t ph;
        char ssid[CCT_PROV_SSID_MAX + 1u];
        char pass[CCT_PROV_PASS_MAX + 1u];
        const cct_proto_err_t pr =
            cct_proto_validate_prov(data, (size_t)len, s_my_id, &ph, ssid, pass);
        if (pr != CCT_PROTO_OK) {
            count_proto_error(pr);
            return;
        }
        // Привязанный Node слушает только своего Hub: чужая сеть порвала бы
        // ему связь с тем, кто им управляет.
        if (s_bound && memcmp(info->src_addr, s_bound_mac, sizeof(s_bound_mac)) != 0) {
            return;
        }
        memcpy(s_prov_ssid, ssid, sizeof(s_prov_ssid));
        memcpy(s_prov_pass, pass, sizeof(s_prov_pass));
        s_prov_pending = true;
        return;
    }

    cct_hdr_t hdr;
    cct_cmd_t cmd;
    const cct_proto_err_t r = cct_proto_validate(data, (size_t)len, s_my_id, &hdr, &cmd);
    if (r != CCT_PROTO_OK) {
        count_proto_error(r);
        return;
    }

    if (!s_node) {
        // §10.1: Hub не принимает решений по данным от Node — обрабатываются
        // ACK (диагностика) и INFO (адрес для обновления прошивки, §16.9).
        if (hdr.type == CCT_MSG_ACK) {
            hub_on_ack(info, &hdr);
        } else if (hdr.type == CCT_MSG_INFO) {
            cct_info_t dev;
            cct_proto_unpack_info(&cmd, &dev);
            const bool to_broadcast =
                memcmp(info->des_addr, k_broadcast_mac, sizeof(k_broadcast_mac)) == 0;
            hub_on_info(&dev, &hdr, info->src_addr, to_broadcast);
        } else {
            ESP_LOGD(TAG, "ignore msg type=%u src=%u", (unsigned)hdr.type, (unsigned)hdr.src_id);
        }
        return;
    }

    // Node: привязка и «кто здесь» — отдельно от команд.
    if (hdr.type == CCT_MSG_DISCOVER) {
        node_on_discover(info->src_addr);
        return;
    }
    if (hdr.type == CCT_MSG_BIND) {
        node_on_bind(info->src_addr, &hdr, &cmd);
        return;
    }
    if (hdr.type == CCT_MSG_BLINK) {
        // Мигает тот модуль, кому адресован кадр: он пришёл unicast по MAC, а
        // dst_id = 0 (id непривязанного Node ещё не известен Hub).
        s_blink_count = cmd.mode;
        s_blink_half_ms = cmd.fade_ms;
        s_blink_pending = true;
        return;
    }
    if (hdr.type == CCT_MSG_UNBIND) {
        // Отвязка принимается только от своего Hub (§10.10): иначе любой
        // Hub в округе «отпускал» бы чужих Node.
        if (s_bound && memcmp(info->src_addr, s_bound_mac, sizeof(s_bound_mac)) == 0) {
            s_ack_pending = true;  // ACK уходит до сброса привязки
            s_unbind_pending = true;
        }
        return;
    }
    if (hdr.type == CCT_MSG_ANNOUNCE) {
        // §10.12: «я на канале N, ищи меня там». Привязанный Node слушает
        // только своего Hub — чужой канал увёл бы его от того, кто им
        // управляет. Непривязанный принимает любого: цель поиска именно в том,
        // чтобы найти хоть одного Hub.
        if (s_bound && memcmp(info->src_addr, s_bound_mac, sizeof(s_bound_mac)) != 0) {
            return;
        }
        memcpy(s_announce_mac, info->src_addr, sizeof(s_announce_mac));
        s_announce_ch = cmd.mode;
        s_announce_pending = true;
        return;
    }
    if (hdr.type != CCT_MSG_CMD && hdr.type != CCT_MSG_HEARTBEAT) {
        return;
    }
    // Чужой Hub и непривязанное состояние: команды не применяются.
    if (!s_bound || memcmp(info->src_addr, s_bound_mac, sizeof(s_bound_mac)) != 0) {
        return;
    }
    node_on_frame(info, &hdr, &cmd);
}

// --- Node: ACK ----------------------------------------------------------------

static void node_send_ack(void)
{
    // Проверки ДО сброса флага: иначе ACK, отправленный сразу после BIND,
    // терялся бы навсегда — s_hub_known тогда ещё false.
    if (!s_ready) {
        return;
    }
    if (!s_hub_known) {
        return;
    }

    uint8_t mac[6];
    uint8_t dst_id;

    portENTER_CRITICAL(&s_rx_mux);
    s_ack_pending = false;
    memcpy(mac, s_hub_mac, sizeof(mac));
    dst_id = s_hub_id;
    portEXIT_CRITICAL(&s_rx_mux);

    // Пир нужен для unicast-отправки (§10.5 п.3). Ошибка не фатальна: ACK —
    // диагностика, состояние Node от него не зависит.
    peer_t p;
    memset(&p, 0, sizeof(p));
    p.id = dst_id;
    memcpy(p.mac, mac, sizeof(p.mac));
    if (peer_upsert(&p) != ESP_OK) {
        ESP_LOGD(TAG, "ack peer upsert failed");
        return;
    }

    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_ACK,
        .src_id = s_my_id,
        .dst_id = dst_id,
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now_ms(),
    };
    cct_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));  // ACK несёт нули (docs/PROTOCOL.md)

    uint8_t frame[CCT_FRAME_LEN];
    if (cct_proto_pack(frame, sizeof(frame), &hdr, &cmd) != CCT_FRAME_LEN) {
        return;
    }
    (void)esp_now_send(mac, frame, sizeof(frame));
}

// --- Node: адрес для обновления прошивки (MSG_INFO, §16.9) -------------------

#define LINK_INFO_PERIOD_MS 10000u  // как часто повторять адрес, если он не менялся
#define LINK_WEB_PORT 80u           // HTTP-сервер OTA на Node (OTA_HTTP_PORT)

// Node знает свой адрес, а Hub — нет (§11.3: адрес выдаёт роутер). Поэтому
// адрес идёт в эфир: при двадцати модулях вручную его не прописать. Привязанный
// Node шлёт INFO своему Hub, непривязанный — в broadcast: так его видят все
// Hub’ы в округе и могут привязать (§10.7).
static void node_send_info(void)
{
    static uint8_t last_ip[4];
    static uint32_t last_ms;
    static bool sent;

    if (!s_ready) {
        return;
    }
    const bool bound = s_bound;
    if (bound && !s_hub_known) {
        return;  // канал Hub ещё не найден
    }

    wifi_status_t ws;
    wifi_get_status(&ws);
    uint32_t addr = 0;
    uint8_t ip[4] = {0, 0, 0, 0};
    const bool have_ip = ws.connected && ws.ip[0] != '\0' && ip_parse(ws.ip, &addr) && addr != 0u;
    if (have_ip) {
        // В кадре INFO адрес идёт октетами в порядке строки: ip[0] — первый.
        // Перевод — через ip_to_bytes(), чтобы порядок не толковался заново.
        ip_to_bytes(addr, ip);
    } else if (bound) {
        // Привязанному Node broadcast не нужен: Hub знает его MAC и получит
        // адрес отдельным unicast-кадром, как только Node войдёт в сеть.
        return;
    }
    // Непривязанный Node без Wi-Fi сообщает о себе с адресом 0.0.0.0 (§10.12):
    // иначе свежий модуль не виден никому, а привязать и передать ему сеть
    // можно только по MAC — его и достаточно.
    const uint32_t now = now_ms();
    const bool force = s_info_force;
    s_info_force = false;
    if (sent && memcmp(ip, last_ip, sizeof(ip)) == 0 && !force &&
        (uint32_t)(now - last_ms) < LINK_INFO_PERIOD_MS) {
        return;
    }
    if (force && sent && (uint32_t)(now - last_ms) < 1000u) {
        return;  // ответ на DISCOVER — не чаще раза в секунду
    }

    uint8_t mac[6];
    uint8_t dst_id;
    if (bound) {
        portENTER_CRITICAL(&s_rx_mux);
        memcpy(mac, s_hub_mac, sizeof(mac));
        dst_id = s_hub_id;
        portEXIT_CRITICAL(&s_rx_mux);
    } else {
        memset(mac, 0xFF, sizeof(mac));
        dst_id = CCT_ID_BROADCAST;
    }

    peer_t p;
    memset(&p, 0, sizeof(p));
    p.id = dst_id;
    p.broadcast = !bound;
    memcpy(p.mac, mac, sizeof(p.mac));
    if (peer_upsert(&p) != ESP_OK) {
        ESP_LOGD(TAG, "info peer upsert failed");
        return;
    }

    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_INFO,
        .src_id = s_my_id,
        .dst_id = dst_id,
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now,
    };
    cct_info_t info;
    memcpy(info.ip, ip, sizeof(info.ip));
    info.port = LINK_WEB_PORT;

    uint8_t frame[CCT_FRAME_LEN];
    if (cct_proto_pack_info(frame, sizeof(frame), &hdr, &info) != CCT_FRAME_LEN) {
        return;
    }
    if (esp_now_send(mac, frame, sizeof(frame)) == ESP_OK) {
        memcpy(last_ip, ip, sizeof(last_ip));
        last_ms = now;
        sent = true;
    }
}

// --- Node: привязка к Hub (§10.7) --------------------------------

static bool mac_nonzero(const uint8_t mac[6])
{
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u;
}

// MSG_DISCOVER от Hub: Node отвечает INFO — непривязанный в broadcast (его
// увидят все), привязанный unicast'ом своему Hub. Раньше привязанный молчал, и
// после перезагрузки Hub не знал о нём ничего до первой команды: на вкладке
// «Прошивка» не было ни версии, ни возможности обновить. Чужой Hub привязанный
// Node по-прежнему не слушает (§10.7).
static void node_on_discover(const uint8_t src[6])
{
    if (s_bound && memcmp(src, s_bound_mac, sizeof(s_bound_mac)) != 0) {
        return;
    }
    s_info_force = true;
}

// MSG_BIND: Hub закрепляет Node за собой и выдаёт номер. Принимается только
// непривязанным Node; запись в NVS делает link_task, а не колбэк Wi-Fi.
static void node_on_bind(const uint8_t src[6], const cct_hdr_t *hdr, const cct_cmd_t *payload)
{
    if (s_bound) {
        ESP_LOGW(TAG, "bind ignored: already bound to another hub");
        return;
    }
    cct_bind_t bind;
    cct_proto_unpack_bind(payload, &bind);
    if (bind.id < 2u || bind.id == 0xFFu) {
        // 1 — id Hub: с ним Node отбрасывал бы команды как своё эхо.
        return;
    }
    memcpy(s_bind_mac, src, sizeof(s_bind_mac));
    s_bind_hub_id = hdr->src_id;
    s_bind_id = bind.id;
    s_bind_pending = true;
}

// Применение привязки в link_task: NVS + состояние приёма.
static void node_apply_bind(void)
{
    if (!s_bind_pending) {
        return;
    }
    s_bind_pending = false;

    uint8_t mac[6];
    uint8_t hub_id;
    uint8_t id;
    memcpy(mac, s_bind_mac, sizeof(mac));
    hub_id = s_bind_hub_id;
    id = s_bind_id;

    char mac_text[18];
    char id_text[4];
    params_format_mac(mac, mac_text, sizeof(mac_text));
    (void)snprintf(id_text, sizeof(id_text), "%u", (unsigned)id);
    const esp_err_t e1 = config_set("hub_mac", mac_text, NULL);
    const esp_err_t e2 = config_set("device_id", id_text, NULL);
    const esp_err_t e3 = config_save();

    // Старый hub-пир больше не нужен: иначе каждая перепривязка оставляет
    // запись в таблице ESP-NOW до её заполнения.
    uint8_t old_hub[6];
    portENTER_CRITICAL(&s_rx_mux);
    memcpy(old_hub, s_hub_mac, sizeof(old_hub));
    portEXIT_CRITICAL(&s_rx_mux);
    if (mac_nonzero(old_hub) && memcmp(old_hub, mac, sizeof(old_hub)) != 0) {
        (void)esp_now_del_peer(old_hub);
    }

    // Канал запрашиваем до критической секции: wifi_get_status() берёт свои
    // блокировки и внутри portENTER_CRITICAL недопустим.
    const uint8_t ch = radio_channel();

    portENTER_CRITICAL(&s_rx_mux);
    memcpy(s_bound_mac, mac, sizeof(s_bound_mac));
    memcpy(s_hub_mac, mac, sizeof(s_hub_mac));
    s_hub_id = hub_id;
    // BIND пришёл по радио на текущем канале — Hub известен сразу, иначе ACK
    // уходил бы только после первого CMD/heartbeat.
    s_hub_known = true;
    s_remote_ch = ch;
    s_my_id = id;
    s_ack_pending = true;
    s_bound = true;
    portEXIT_CRITICAL(&s_rx_mux);
    s_info_force = true;
    ESP_LOGW(TAG, "bound to hub %s as id=%u (nvs=%s/%s/%s)", mac_text, (unsigned)id,
             esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(e3));
}

// --- Монтаж на объекте: применение команд Hub ----------------------

// Мигание (§10.9). Само мигание выполняет fade_task — здесь только передаём
// запрос: своих путей к LEDC у link нет и быть не должно (§9.3 п.12).
static void node_apply_blink(void)
{
    if (!s_blink_pending) {
        return;
    }
    s_blink_pending = false;
    const uint8_t count = s_blink_count;
    const uint16_t half = s_blink_half_ms;
    fade_task_blink(count, half);
    // Индикация на плате — тем же ритмом (§5.5). Колбэк вызывается из
    // link_task, а не из колбэка приёма: тот живёт в задаче драйвера Wi-Fi (§15.3).
    const link_blink_note_t note = s_blink_note;
    if (note != NULL) {
        note(count, half);
    }
    ESP_LOGI(TAG, "blink: %u flash(es), %u ms on / %u ms off", (unsigned)count, (unsigned)half,
             (unsigned)half);
}

// Отвязка по команде Hub (§10.10). NVS чистит link_unbind_node(); номер
// возвращается к умолчанию (2), чтобы модуль снова выглядел как новый: при
// привязке к другому Hub он получит назначенный id заново.
static void node_apply_unbind(void)
{
    if (!s_unbind_pending) {
        return;
    }
    s_unbind_pending = false;
    ESP_LOGW(TAG, "unbind requested by hub");
    (void)link_unbind_node();
    (void)config_set("device_id", "2", NULL);
    (void)config_save();
}

// Сеть от Hub (§10.11): то же, что `wifi connect` — RAM, NVS и подключение.
// Пароль идёт по эфиру открытым текстом: ESP-NOW не шифруется, а сеть и так
// известна всем, кто в радиусе (ограничение зафиксировано в).
static void node_apply_prov(void)
{
    if (!s_prov_pending) {
        return;
    }
    s_prov_pending = false;

    char ssid[CCT_PROV_SSID_MAX + 1u];
    char pass[CCT_PROV_PASS_MAX + 1u];
    memcpy(ssid, s_prov_ssid, sizeof(ssid));
    memcpy(pass, s_prov_pass, sizeof(pass));
    if (ssid[0] == '\0') {
        return;
    }

    // Имя параметра — wifi_password; wifi_pass — только ключ NVS (§12).
    // Ошибка в имени оставляла пароль в RAM: после перезагрузки Node терял
    // сеть с reason=210 «нет AP с совместимой защитой».
    const esp_err_t e1 = config_set("wifi_ssid", ssid, NULL);
    const esp_err_t e2 = config_set("wifi_password", pass, NULL);
    const esp_err_t e3 = config_save();
    const esp_err_t e4 = wifi_connect(ssid, pass);
    ESP_LOGW(TAG, "wifi from hub: ssid='%s' (set %s/%s, save %s, connect %s)", ssid,
             esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(e3),
             esp_err_to_name(e4));
}

// --- Поиск Node по каналу: Node (§10.12) ---------------------------

#define LINK_ANNOUNCE_HOLD_MS 15000u  // сколько держаться объявленного канала

// Node услышал канал Hub. Канал запоминается в NVS: без этого Node после
// каждых трёх неудачных сканов возвращался бы на espnow_ch (канал 1) и снова
// терял Hub. Применяется в link_task: в колбэке нельзя ни NVS, ни Wi-Fi.
static void node_apply_announce(void)
{
    if (!s_announce_pending) {
        return;
    }
    s_announce_pending = false;
    const uint8_t ch = s_announce_ch;
    if (ch < CCT_ANNOUNCE_CH_MIN || ch > CCT_ANNOUNCE_CH_MAX) {
        return;  // диапазон уже проверен разбором кадра, но дважды надёжнее
    }

    const cct_config_t *cfg = config_get();
    const bool changed = (cfg->espnow_ch != ch);
    if (changed) {
        char text[4];
        (void)snprintf(text, sizeof(text), "%u", (unsigned)ch);
        const esp_err_t e1 = config_set("espnow_ch", text, NULL);
        const esp_err_t e2 = config_save();
        ESP_LOGW(TAG, "hub declared channel %u, remembered (nvs %s/%s)", (unsigned)ch,
                 esp_err_to_name(e1), esp_err_to_name(e2));
    }

    // Канал переключаем только если Wi-Fi не держит своё соединение: при STA
    // канал задаёт роутер, и смена разорвала бы сеть (§10.6). Записанного
    // espnow_ch достаточно: после потери связи Node вернётся на него сам.
    wifi_status_t ws;
    wifi_get_status(&ws);
    esp_err_t e3 = ESP_ERR_INVALID_STATE;
    if (!ws.connected && !ws.connecting) {
        e3 = wifi_set_channel(ch);
    }
    // Кэш канала для `link`: показываем только то, на чём радио действительно
    // стоит. При подключённой станции канал задаёт роутер, и объявленный может
    // отличаться — тогда врачующее значение не выдаём за факт.
    if (e3 == ESP_OK || ws.channel == ch) {
        s_remote_ch = ch;
    }
    // Держимся за объявленный канал: Hub сейчас вернётся в сеть и начнёт
    // «кто здесь» (раз в 5 с), а не уйдём в скан с первого же тика.
    s_scan_hold_until = now_ms() + LINK_ANNOUNCE_HOLD_MS;
    s_info_force = true;
    if (!changed) {
        ESP_LOGD(TAG, "channel %u confirmed by hub (%s)", (unsigned)ch, esp_err_to_name(e3));
    }
}

// --- Node: поиск канала (§10.6.1) --------------------------------------------

// Пауза с кормлением watchdog: за один заход нельзя спать дольше таймаута TWDT.
static void node_sleep(uint32_t ms)
{
    const uint32_t step = 250u;
    while (ms > 0u) {
        const uint32_t chunk = (ms > step) ? step : ms;
        vTaskDelay(pdMS_TO_TICKS(chunk));
        esp_task_wdt_reset();
        if (s_ack_pending) {
            node_send_ack();
        }
        ms -= chunk;
    }
}

static uint32_t rx_frame_count(void)
{
    portENTER_CRITICAL(&s_rx_mux);
    const uint32_t n = s_rx_frames;
    portEXIT_CRITICAL(&s_rx_mux);
    return n;
}

// Один цикл: каналы 1…13 по 60 мс. Возвращает true, если кадр найден.
static bool node_scan_cycle(void)
{
    wifi_status_t ws;
    wifi_get_status(&ws);
    if (ws.connected || ws.connecting) {
        // Канал задаёт роутер, а смена канала во время ассоциации/получения IP
        // рвёт подключение (§10.6). Если подключиться не удастся, Wi-Fi уйдёт в
        // офлайн-режим (§11.3) и следующий цикл поиска выполнится как обычно.
        return false;
    }

    const uint32_t before = rx_frame_count();
    s_scan_active = true;
    for (uint8_t ch = 1; ch <= LINK_SCAN_CH_MAX; ++ch) {
        if (wifi_set_channel(ch) != ESP_OK) {
            continue;
        }
        node_sleep(LINK_SCAN_DWELL_MS);
        // Непривязанный Node: MSG_DISCOVER не увеличивает rx_frame_count (команда
        // не применяется), но ответ INFO должен уйти на ЭТОМ канале. Оставляем
        // канал и возвращаем «найдено» — link_task отправит INFO до нового скана.
        if (!s_bound && s_info_force) {
            s_scan_active = false;
            s_remote_ch = ch;
            return true;
        }
        if (rx_frame_count() != before) {
            s_scan_active = false;
            s_remote_ch = ch;
            portENTER_CRITICAL(&s_rx_mux);
            const uint8_t hub = s_hub_id;
            portEXIT_CRITICAL(&s_rx_mux);
            ESP_LOGI(TAG, "hub found on channel %u (id=%u)", (unsigned)ch, (unsigned)hub);
            portENTER_CRITICAL(&s_rx_mux);
            ++s_scan_ok;
            portEXIT_CRITICAL(&s_rx_mux);
            return true;
        }
    }
    s_scan_active = false;
    // Возвращаемся на штатный канал: оставаться на последнем проверенном (13)
    // бессмысленно — Hub в офлайн-режиме сидит на espnow_ch.
    const cct_config_t *cfg = config_get();
    (void)wifi_set_channel(cfg->espnow_ch);
    s_remote_ch = cfg->espnow_ch;
    return false;
}

static void node_supervise(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    const cct_config_t *cfg = config_get();
    uint32_t attempts = 0;
    uint32_t online_ticks = 0;
    uint32_t info_ms = 0;
    bool was_online = false;

    for (;;) {
        cfg = config_get();
        const uint32_t now = now_ms();

        portENTER_CRITICAL(&s_rx_mux);
        const uint32_t last = s_last_rx_ms;
        portEXIT_CRITICAL(&s_rx_mux);
        const bool online =
            (last != 0u) && ((uint32_t)(now - last) < (uint32_t)cfg->connection_timeout_ms);

        if (online != was_online) {
            if (online) {
                attempts = 0;
                s_remote_ch = radio_channel();
                ESP_LOGI(TAG, "hub link up (id=%u, channel=%u)", (unsigned)s_hub_id,
                         (unsigned)s_remote_ch);
            } else if (was_online) {
                ESP_LOGW(TAG, "hub link lost: no frames for %" PRIu32
                              " ms, channel scan starts (§10.6.1)",
                         (uint32_t)(now - last));
                diag_inc(CCT_STAT_LINK_LOST);
                portENTER_CRITICAL(&s_rx_mux);
                ++s_lost_count;
                portEXIT_CRITICAL(&s_rx_mux);
            }
            was_online = online;
        }

        // Привязка приходит из колбэка; NVS и состояние обновляются здесь.
        node_apply_bind();
        // §10.12: канал от Hub — до мигания и до поиска каналов.
        node_apply_announce();
        node_apply_blink();

        if (s_ack_pending) {
            node_send_ack();
        }

        // Отвязка — после ACK: подтверждение уходит ещё по старой привязке
        // (§10.10), иначе Hub не узнал бы, что команда дошла.
        node_apply_unbind();
        node_apply_prov();

        // Раз в секунду проверяем, не пора ли напомнить Hub свой адрес.
        // Непривязанный Node тоже напоминает о себе — broadcast'ом, чтобы его
        // увидели все Hub'ы (§10.7). Проверка «online» здесь больше не
        // нужна: период (10 с) и защита от спама живут в node_send_info(), а с
        // прежним условием любой сбой связи навсегда отнимал у Hub адрес Node.
        if ((uint32_t)(now - info_ms) >= 1000u) {
            info_ms = now;
            node_send_info();
        }

        if (!online && (int32_t)(now - s_scan_hold_until) >= 0) {
            if (!node_scan_cycle()) {
                portENTER_CRITICAL(&s_rx_mux);
                ++s_scans;
                portEXIT_CRITICAL(&s_rx_mux);
                ++attempts;
                ESP_LOGW(TAG, "channel scan %" PRIu32 "/%u found nothing", attempts,
                         (unsigned)LINK_SCAN_ATTEMPTS);
                if (attempts >= LINK_SCAN_ATTEMPTS) {
                    attempts = 0;
                    ESP_LOGW(TAG, "%u scans in a row failed, pause %u ms", (unsigned)LINK_SCAN_ATTEMPTS,
                             (unsigned)LINK_SCAN_PAUSE_MS);
                    // Пауза сроком, а не сном: node_sleep() на 10 с останавливал
                    // и отправку ACK — Node «глохал» именно тогда, когда должен
                    // был восстанавливаться (на старте и сразу после сбоя).
                    s_scan_hold_until = now + LINK_SCAN_PAUSE_MS;
                }
            }
        }

        // Канал кэшируется здесь, чтобы link_get_remote() можно было вызывать из
        // input_task (2 мс): опрос Wi-Fi API оттуда нарушил бы §15.3.
        if (online) {
            if (online_ticks == 0u || ++online_ticks >= 20u) {
                online_ticks = 1u;
                s_remote_ch = radio_channel();
            }
        } else {
            online_ticks = 0u;
        }

        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(LINK_NODE_TICK_MS));
    }
}

// --- Hub: отправка ----------------------------------------------------------

// Отправка с обработкой кодов ошибок по таблице §10.7.
static esp_err_t send_with_recovery(const peer_t *p, const uint8_t *frame, size_t len)
{
    esp_err_t err = esp_now_send(p->mac, frame, len);
    if (err == ESP_OK) {
        return ESP_OK;
    }

    switch (err) {
    case ESP_ERR_ESPNOW_NOT_FOUND:
        // Пир не добавлен: добавляем из конфигурации и повторяем один раз.
        ESP_LOGW(TAG, "peer %u not found, re-adding", (unsigned)p->id);
        if (peer_upsert(p) == ESP_OK) {
            err = esp_now_send(p->mac, frame, len);
        }
        break;
    case ESP_ERR_ESPNOW_IF:
        // «current Wi-Fi interface doesn't match that of peer» (§10.7).
        ESP_LOGW(TAG, "peer %u interface mismatch, forcing STA", (unsigned)p->id);
        if (peer_upsert(p) == ESP_OK) {
            err = esp_now_send(p->mac, frame, len);
        }
        break;
    case ESP_ERR_ESPNOW_CHAN:
        // Канал изменился (переподключение к роутеру): channel = 0 → за интерфейсом.
        ESP_LOGW(TAG, "peer %u channel changed, resetting", (unsigned)p->id);
        if (peer_upsert(p) == ESP_OK) {
            err = esp_now_send(p->mac, frame, len);
        }
        break;
    case ESP_ERR_ESPNOW_NO_MEM:
        // Пакет отбросить, повторить на следующем heartbeat (§10.7).
        ESP_LOGW(TAG, "tx no mem, retry on next heartbeat");
        break;
    case ESP_ERR_ESPNOW_FULL:
        ESP_LOGE(TAG, "peer table full (limit %d)", ESP_NOW_MAX_TOTAL_PEER_NUM);
        break;
    default:
        ESP_LOGE(TAG, "send failed: %s", esp_err_to_name(err));
        break;
    }
    return err;
}

// Одна «волна» рассылки: кадр собирается отдельно для каждого пира, потому что
// поле dst_id различается (§10.5 п.3–4).
static void link_send(uint8_t type, const cct_target_t *state)
{
    if (!s_ready || s_node) {
        return;
    }
    const uint32_t uptime_ms = now_ms();

    for (size_t i = 0; i < s_peer_count; ++i) {
        peer_t *p = &s_peers[i];
        uint8_t frame[CCT_FRAME_LEN];
        const cct_hdr_t hdr = {
            .ver = CCT_PROTO_VER,
            .type = type,
            .src_id = s_my_id,
            .dst_id = p->broadcast ? CCT_ID_BROADCAST : p->id,
            .seq = seq_take(),
            .boot_id = s_boot_id,
            .uptime_ms = uptime_ms,
        };
        cct_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        if (state != NULL) {
            cmd.mode = state->scene;
            cmd.warm = state->warm_pct;
            cmd.cool = state->cool_pct;
            cmd.fade_ms = state->fade_ms;
            // Кривые уходят вместе с длительностью: Node не знает сцен Hub
            // и не может выбрать форму сам (§9.7).
            cmd.flags = cct_flags_curves(state->curve_up, state->curve_down);
        }
        if (cct_proto_pack(frame, sizeof(frame), &hdr, &cmd) != CCT_FRAME_LEN) {
            continue;
        }
        if (send_with_recovery(p, frame, sizeof(frame)) == ESP_OK) {
            ++p->tx_ok;
        } else {
            ++p->tx_fail;
        }
    }
    s_last_tx_ms = uptime_ms;
}

// Период, с которым link_task Hub просыпается, даже если heartbeat ещё не
// наступил. TWDT (5 с, §17) требует кормить задачу чаще таймаута, а
// heartbeat_interval_ms по §12 допускает до 5000 мс — ждать его целиком нельзя.
#define LINK_HUB_WAIT_MAX_MS 250u

// «Кто здесь» (§10.7): broadcast раз в 5 с. Непривязанные Node
// отвечают INFO, привязанные игнорируют.
#define LINK_DISCOVER_PERIOD_MS 5000u

static void hub_send_discover(void)
{
    if (!s_ready || s_node || s_peer_count == 0u) {
        return;
    }
    const uint32_t now = now_ms();
    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_DISCOVER,
        .src_id = s_my_id,
        .dst_id = CCT_ID_BROADCAST,
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now,
    };
    cct_cmd_t zero;
    memset(&zero, 0, sizeof(zero));
    uint8_t frame[CCT_FRAME_LEN];
    if (cct_proto_pack(frame, sizeof(frame), &hdr, &zero) != CCT_FRAME_LEN) {
        return;
    }
    (void)send_with_recovery(&s_peers[0], frame, sizeof(frame));
}

// --- Поиск Node по каналу: Hub (§10.12) --------------------------

#define LINK_SEARCH_DELAY_MS 800u      // дать HTTP-ответу уйти до отключения
#define LINK_SEARCH_PASSES 2           // два прохода: кадр может не дойти
#define LINK_SEARCH_FRAME_GAP_MS 60u   // пауза между повторами объявления
#define LINK_SEARCH_FRAMES 3           // повторов на каждом канале
#define LINK_SEARCH_DWELL_MS 40u       // сколько постоять на канале после кадров

// Объявление «я на канале N». Кадр идёт в broadcast на перебираемом канале:
// MAC Hub Node берёт из эфира, поэтому пир ему не нужен.
static void hub_send_announce(uint8_t channel)
{
    if (!s_ready || s_node || s_peer_count == 0u) {
        return;
    }
    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_ANNOUNCE,
        .src_id = s_my_id,
        .dst_id = CCT_ID_BROADCAST,
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now_ms(),
    };
    cct_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.mode = channel;

    uint8_t frame[CCT_FRAME_LEN];
    if (cct_proto_pack(frame, sizeof(frame), &hdr, &cmd) != CCT_FRAME_LEN) {
        return;
    }
    (void)send_with_recovery(&s_peers[0], frame, sizeof(frame));
}

// Проход по каналам. Выполняется в link_task: HTTP-обработчик только ставит
// запрос, иначе ответ не успел бы уйти до отключения сети.
static void hub_run_search(void)
{
    wifi_status_t ws;
    wifi_get_status(&ws);
    uint8_t home = ws.channel;
    if (home < CCT_ANNOUNCE_CH_MIN || home > CCT_ANNOUNCE_CH_MAX) {
        home = config_get()->espnow_ch;
    }

    s_search_pending = false;
    s_search_active = true;

    const esp_err_t begin = wifi_search_begin();
    ESP_LOGW(TAG, "search: home channel %u, leaving Wi-Fi (%s)", (unsigned)home,
             esp_err_to_name(begin));
    if (begin == ESP_OK) {
        // До отключения esp_wifi_set_channel() отказывает: станция ещё держит
        // канал роутера. Ждём события, но не бесконечно.
        for (uint32_t waited = 0; waited < 3000u; waited += 50u) {
            wifi_get_status(&ws);
            if (!ws.connected) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        for (uint8_t pass = 0; pass < LINK_SEARCH_PASSES; ++pass) {
            for (uint8_t ch = 1u; ch <= WIFI_SEARCH_CH_MAX; ++ch) {
                if (wifi_search_channel(ch) != ESP_OK) {
                    // Канал не встал: станция могла ещё не отпустить предыдущий.
                    // Одна повторная попытка — и дальше, чтобы проход не встал.
                    vTaskDelay(pdMS_TO_TICKS(50));
                    if (wifi_search_channel(ch) != ESP_OK) {
                        ESP_LOGD(TAG, "search: channel %u not set, skipped", (unsigned)ch);
                        continue;
                    }
                }
                for (uint8_t n = 0; n < LINK_SEARCH_FRAMES; ++n) {
                    hub_send_announce(home);
                    vTaskDelay(pdMS_TO_TICKS(LINK_SEARCH_FRAME_GAP_MS));
                }
                vTaskDelay(pdMS_TO_TICKS(LINK_SEARCH_DWELL_MS));
                // Проход длиннее таймаута TWDT (5 с, §17): кормим его на каждом
                // канале, иначе задача будет снята посреди поиска.
                esp_task_wdt_reset();
            }
        }
    }

    const esp_err_t end = wifi_search_end();
    s_search_active = false;
    // Сразу после возврата в сеть — «кто здесь»: Node уже на канале Hub и
    // ответит INFO, не дожидаясь очередных пяти секунд.
    s_last_discover_ms = now_ms() - LINK_DISCOVER_PERIOD_MS;
    ESP_LOGW(TAG, "search finished (%s), back on channel %u", esp_err_to_name(end),
             (unsigned)home);
}

esp_err_t link_search_start(void)
{
    if (s_node || !s_ready) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_search_pending || s_search_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_peer_count == 0u) {
        return ESP_ERR_INVALID_STATE;
    }
    s_search_at_ms = now_ms() + LINK_SEARCH_DELAY_MS;
    s_search_pending = true;
    return ESP_OK;
}

bool link_search_active(void)
{
    return s_search_pending || s_search_active;
}

static void peer_drop(const uint8_t mac[6])
{
    if (esp_now_del_peer(mac) != ESP_OK) {
        ESP_LOGD(TAG, "peer %02x:%02x:%02x:%02x:%02x:%02x not deleted", mac[0], mac[1], mac[2],
                 mac[3], mac[4], mac[5]);
    }
}

esp_err_t link_rebuild_peers(void)
{
    if (s_node) {
        // На Node пиры не настраиваются: адрес Hub берётся из принятого кадра.
        return ESP_OK;
    }

    // Hub: одна broadcast-запись на всех Node (§10.5). Кому именно
    // адресован кадр, решает Node: он принимает команды только от MAC своего
    // Hub, а чужие игнорирует. Поэтому число Node не упирается в таблицу
    // пиров ESP-NOW (20 записей).
    uint8_t old_mac[6];
    const bool have_old = (s_peer_count > 0u);
    if (have_old) {
        memcpy(old_mac, s_peers[0].mac, sizeof(old_mac));
    }
    s_peer_count = 0;

    peer_t p;
    memset(&p, 0, sizeof(p));
    p.id = CCT_ID_BROADCAST;
    p.broadcast = true;
    memcpy(p.mac, k_broadcast_mac, sizeof(p.mac));

    if (have_old && memcmp(old_mac, p.mac, sizeof(old_mac)) != 0) {
        peer_drop(old_mac);
    }

    const esp_err_t err = peer_upsert(&p);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot add broadcast peer: %s", esp_err_to_name(err));
        return err;
    }
    s_peers[0] = p;
    s_peer_count = 1;
    ESP_LOGI(TAG, "peer broadcast ff:ff:ff:ff:ff:ff (all bound nodes)");
    return ESP_OK;
}

static void link_hub_task(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    cct_target_t state;
    memset(&state, 0, sizeof(state));
    bool have_state = false;

    for (;;) {
        const cct_config_t *cfg = config_get();
        const uint32_t hb = cfg->heartbeat_interval_ms;

        // Ждать heartbeat целиком нельзя: heartbeat_interval_ms доходит до 5000 мс,
        // а TWDT срабатывает через 5000 мс (§17). Ждём не дольше 250 мс, поэтому
        // задача кормит watchdog всегда; внеочередной MSG_CMD по-прежнему уходит
        // немедленно — очередь будит ожидание.
        uint32_t wait_ms = LINK_HUB_WAIT_MAX_MS;
        if (have_state) {
            // До очередного heartbeat осталось меньше — просыпаемся к нему,
            // чтобы интервал не «плыл» на величину шага ожидания.
            const uint32_t now = now_ms();
            const uint32_t due = s_last_tx_ms + hb;
            const uint32_t left = ((int32_t)(due - now) > 0) ? (due - now) : 0u;
            if (left < wait_ms) {
                wait_ms = left;
            }
        }

        cct_target_t t;
        if (xQueueReceive(s_q, &t, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
            state = t;
            have_state = true;
            link_send(CCT_MSG_CMD, &state);
        }

        const uint32_t now = now_ms();
        // §10.12: поиск Node. Задержка после запроса нужна, чтобы HTTP-ответ
        // успел уйти до отключения станции от сети.
        if (s_search_pending && (int32_t)(now - s_search_at_ms) >= 0) {
            hub_run_search();
        }
        if (have_state && (uint32_t)(now - s_last_tx_ms) >= hb) {
            link_send(CCT_MSG_HEARTBEAT, &state);
        }
        if ((uint32_t)(now - s_last_discover_ms) >= LINK_DISCOVER_PERIOD_MS) {
            s_last_discover_ms = now;
            hub_send_discover();
        }

        for (size_t i = 0; i < s_peer_count; ++i) {
            const uint32_t ack = s_peers[i].last_ack_ms;
            s_peers[i].online = (ack != 0u) && ((uint32_t)(now - ack) < 3u * hb);
        }
        esp_task_wdt_reset();
    }
}

esp_err_t link_init(void)
{
    s_node = (config_build_role() == CCT_ROLE_NODE);
    s_my_id = config_get()->device_id;
    s_remote_ch = config_get()->espnow_ch;

    // Привязка переживает перезагрузку: MAC Hub лежит в NVS (§10.7).
    memcpy(s_bound_mac, config_get()->hub_mac, sizeof(s_bound_mac));
    s_bound = mac_nonzero(s_bound_mac);
    if (s_bound) {
        memcpy(s_hub_mac, s_bound_mac, sizeof(s_hub_mac));
        ESP_LOGI(TAG, "bound to hub %02x:%02x:%02x:%02x:%02x:%02x", s_bound_mac[0],
                 s_bound_mac[1], s_bound_mac[2], s_bound_mac[3], s_bound_mac[4], s_bound_mac[5]);
    } else if (s_node) {
        ESP_LOGI(TAG, "not bound: waiting for a hub (MSG_DISCOVER)");
    }

    // boot_id случайный при каждом старте (§10.2): Node по нему сбрасывает seq.
    s_boot_id = esp_random();
    // seq начинается с 0, а не со случайного значения: приёмник, впервые
    // увидев новый boot_id, принимает кадр безусловно (cct_proto_accept_seq),
    // но нулевой старт делает первый кадр «новее» любого прежнего состояния и
    // для приёмников, которые ещё не знают про новую эпоху.
    s_seq = 0;
    s_last_tx_ms = now_ms();
    s_last_discover_ms = now_ms();

    esp_err_t err = esp_now_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_init failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_ERROR_CHECK(esp_now_register_send_cb(link_send_cb));
    ESP_ERROR_CHECK(esp_now_register_recv_cb(link_recv_cb));

    s_ready = true;
    // Ошибка в конфигурации пира НЕ фатальна: локальная лента управляется и без
    // связи, а неверный node1_id (0 или совпадающий с device_id) исправляется
    // командой `cfg set` без перезагрузки. Возврат ошибки отсюда останавливал бы
    // запуск (в app_main стоит ESP_ERROR_CHECK) — то есть ошибка в NVS давала бы
    // вечную перезагрузку.
    const esp_err_t peer_err = link_rebuild_peers();
    if (!s_node && peer_err != ESP_OK) {
        ESP_LOGE(TAG, "peer table not built: %s, state will not be sent",
                 esp_err_to_name(peer_err));
    }
    const esp_err_t sub = wifi_subscribe(on_wifi_event, NULL);
    if (sub != ESP_OK) {
        ESP_LOGW(TAG, "cannot subscribe to wifi events: %s", esp_err_to_name(sub));
    }
    ESP_LOGI(TAG, "esp-now ready id=%u role=%s boot_id=0x%08lx peers=%u", (unsigned)s_my_id,
             s_node ? "node" : "hub", (unsigned long)s_boot_id, (unsigned)s_peer_count);
    return ESP_OK;
}

esp_err_t link_start(QueueHandle_t state_q)
{
    s_q = state_q;
    const BaseType_t ok = s_node
                            ? xTaskCreate(node_supervise, "link_task",
                                          4096 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 3, NULL)
                            : xTaskCreate(link_hub_task, "link_task",
                                          4096 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 3, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "cannot create link_task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void link_get_status(link_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->ready = s_ready;
    portENTER_CRITICAL(&s_seq_mux);
    out->seq = s_seq;
    portEXIT_CRITICAL(&s_seq_mux);
    out->boot_id = s_boot_id;
    if (s_node) {
        return;
    }

    // Hub: «пиры» для диагностики — это привязанные Node (непривязанные
    // видны только на вкладке «Прошивка», где их можно привязать).
    const uint32_t now = now_ms();
    link_device_t devs[LINK_DEVICES_MAX];
    const size_t n = link_get_devices(devs, LINK_DEVICES_MAX);
    size_t shown = 0;
    for (size_t i = 0; i < n && shown < (size_t)LINK_MAX_PEERS; ++i) {
        if (!devs[i].bound) {
            continue;
        }
        link_peer_status_t *d = &out->peers[shown];
        d->id = devs[i].id;
        memcpy(d->mac, devs[i].mac, sizeof(d->mac));
        d->broadcast = false;
        d->online = devs[i].online;
        d->ack_age_ms = devs[i].ack_age_ms;
        d->last_ack_ms =
            (devs[i].ack_age_ms == 0u) ? 0u : (uint32_t)(now - devs[i].ack_age_ms);
        if (d->online) {
            ++out->online;
        }
        ++shown;
    }
    out->count = shown;
}

void link_get_remote(link_remote_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_node) {
        return;
    }
    const cct_config_t *cfg = config_get();
    const uint32_t now = now_ms();

    portENTER_CRITICAL(&s_rx_mux);
    const bool valid = s_remote_valid;
    const uint32_t last = s_last_rx_ms;
    out->valid = valid;
    out->age_ms = (last == 0u) ? 0u : (uint32_t)(now - last);
    out->online = valid && (out->age_ms < (uint32_t)cfg->connection_timeout_ms);
    out->hub_id = s_hub_id;
    out->mode = s_remote_mode;
    out->warm = s_remote_warm;
    out->cool = s_remote_cool;
    out->fade_ms = s_remote_fade_ms;
    out->curve_up = s_remote_curve_up;
    out->curve_down = s_remote_curve_down;
    out->rx_ok = s_rx_frames;
    out->dup = s_rx_dup;
    out->lost_count = s_lost_count;
    out->scans = s_scans;
    out->scan_ok = s_scan_ok;
    portEXIT_CRITICAL(&s_rx_mux);

    out->scanning = s_scan_active;
    // Кэш, а не wifi_get_status(): эту функцию вызывает input_task каждые 2 мс,
    // блокирующие вызовы Wi-Fi там запрещены (§15.3).
    out->channel = s_remote_ch;

    // Окно привязки после объявления канала (§10.12, индикация
    // §5.5): пока оно идёт, Node не сканирует и ждёт MSG_BIND. Поле читают
    // input_task и status_task, пишет link_task; слово читается атомарно, а
    // неточность в один тик на индикацию не влияет.
    const int32_t hold_left = (int32_t)(s_scan_hold_until - now);
    out->hold_ms = (hold_left > 0) ? (uint32_t)hold_left : 0u;
}

// --- Привязка: API (§10.7) ------------------------------------------

esp_err_t link_bind_node(const uint8_t mac[6], uint8_t assigned_id)
{
    if (s_node || !s_ready || mac == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (assigned_id < 2u || assigned_id == 0xFFu) {
        // 1 — Hub, 0 — broadcast.
        return ESP_ERR_INVALID_ARG;
    }

    // Текущий id нужен для dst_id: Node фильтрует кадры по своему номеру до
    // того, как применит новый.
    uint8_t current_id = 0;
    portENTER_CRITICAL(&s_dev_mux);
    for (size_t i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].mac, mac, sizeof(s_devices[i].mac)) == 0) {
            current_id = s_devices[i].id;
            break;
        }
    }
    portEXIT_CRITICAL(&s_dev_mux);
    if (current_id == 0u) {
        return ESP_ERR_NOT_FOUND;
    }

    peer_t p;
    memset(&p, 0, sizeof(p));
    p.id = assigned_id;
    memcpy(p.mac, mac, sizeof(p.mac));
    const esp_err_t perr = peer_upsert(&p);
    if (perr != ESP_OK) {
        return perr;
    }

    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_BIND,
        .src_id = s_my_id,
        .dst_id = current_id,
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now_ms(),
    };
    cct_bind_t bind;
    memset(&bind, 0, sizeof(bind));
    bind.id = assigned_id;

    uint8_t frame[CCT_FRAME_LEN];
    if (cct_proto_pack_bind(frame, sizeof(frame), &hdr, &bind) != CCT_FRAME_LEN) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = send_with_recovery(&p, frame, sizeof(frame));
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "bind sent to %02x:%02x:%02x:%02x:%02x:%02x as id=%u", mac[0], mac[1],
                 mac[2], mac[3], mac[4], mac[5], (unsigned)assigned_id);
    }
    return err;
}

// Ждать подтверждения привязки: ACK с назначенным id от этого MAC. Нужна
// вызывающему (httpd), чтобы не отвечать «ok» на потерянный BIND.
bool link_wait_bound(const uint8_t mac[6], uint8_t id, uint32_t timeout_ms)
{
    if (s_node || mac == NULL) {
        return false;
    }
    const uint32_t step = 20u;
    uint32_t waited = 0;
    for (;;) {
        bool ok = false;
        portENTER_CRITICAL(&s_dev_mux);
        for (size_t i = 0; i < s_device_count; ++i) {
            if (s_devices[i].bound && s_devices[i].id == id &&
                memcmp(s_devices[i].mac, mac, sizeof(s_devices[i].mac)) == 0) {
                ok = true;
                break;
            }
        }
        portEXIT_CRITICAL(&s_dev_mux);
        if (ok) {
            return true;
        }
        if (waited >= timeout_ms) {
            return false;
        }
        const uint32_t left = timeout_ms - waited;
        const uint32_t chunk = (left < step) ? left : step;
        vTaskDelay(pdMS_TO_TICKS(chunk));
        waited += chunk;
    }
}

esp_err_t link_unbind_node(void)
{
    if (!s_node) {
        return ESP_ERR_INVALID_ARG;
    }

    // Удалить unicast-пир Hub до обнуления MAC: иначе каждая привязка
    // оставляет запись, и после ~20 перепривязок таблица ESP-NOW заполнится.
    uint8_t old_hub[6];
    portENTER_CRITICAL(&s_rx_mux);
    memcpy(old_hub, s_hub_mac, sizeof(old_hub));
    portEXIT_CRITICAL(&s_rx_mux);
    if (mac_nonzero(old_hub)) {
        (void)esp_now_del_peer(old_hub);
    }

    const esp_err_t e1 = config_set("hub_mac", "00:00:00:00:00:00", NULL);
    const esp_err_t e2 = config_save();

    portENTER_CRITICAL(&s_rx_mux);
    s_bound = false;
    memset(s_bound_mac, 0, sizeof(s_bound_mac));
    memset(s_hub_mac, 0, sizeof(s_hub_mac));
    s_hub_known = false;
    s_remote_valid = false;
    s_ack_pending = false;
    portEXIT_CRITICAL(&s_rx_mux);
    s_info_force = true;
    ESP_LOGW(TAG, "unbound from hub (%s/%s), waiting for a new one", esp_err_to_name(e1),
             esp_err_to_name(e2));
    return ESP_OK;
}

bool link_node_bound(void)
{
    return s_bound;
}

void link_node_hub(uint8_t mac[6])
{
    if (mac != NULL) {
        memcpy(mac, (const void *)s_bound_mac, sizeof(s_bound_mac));
    }
}

// --- Монтаж на объекте: Hub → Node (§10.9–§10.11) ----------------

// Отправка конкретному MAC. ESP-NOW требует зарегистрированного пира даже для
// одного кадра, поэтому пир создаётся и остаётся: мигание, отвязка и передача
// сети адресуются тому же модулю повторно. Удаляется запись в
// link_forget_device() — иначе таблица ESP-NOW (20 записей) забилась бы при
// работе с чужими модулями в округе.
static esp_err_t send_to_mac(const uint8_t mac[6], const uint8_t *frame, size_t len)
{
    peer_t p;
    memset(&p, 0, sizeof(p));
    memcpy(p.mac, mac, sizeof(p.mac));
    const esp_err_t err = peer_upsert(&p);
    if (err != ESP_OK) {
        return err;
    }
    return send_with_recovery(&p, frame, len);
}

// Метка последнего ACK от этого MAC (0 — ACK не было).
static uint32_t device_ack_stamp(const uint8_t mac[6])
{
    uint32_t stamp = 0;
    portENTER_CRITICAL(&s_dev_mux);
    for (size_t i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].mac, mac, sizeof(s_devices[i].mac)) == 0) {
            stamp = s_devices[i].last_ack_ms;
            break;
        }
    }
    portEXIT_CRITICAL(&s_dev_mux);
    return stamp;
}

static bool wait_ack_after(const uint8_t mac[6], uint32_t before, uint32_t timeout_ms)
{
    const uint32_t step = 20u;
    uint32_t waited = 0;
    for (;;) {
        const uint32_t stamp = device_ack_stamp(mac);
        if (stamp != 0u && stamp != before) {
            return true;
        }
        if (waited >= timeout_ms) {
            return false;
        }
        const uint32_t left = timeout_ms - waited;
        const uint32_t chunk = (left < step) ? left : step;
        vTaskDelay(pdMS_TO_TICKS(chunk));
        waited += chunk;
    }
}

esp_err_t link_blink_node(const uint8_t mac[6], uint8_t count, uint16_t half_ms)
{
    if (s_node || !s_ready || mac == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (count == 0u || count > CCT_BLINK_COUNT_MAX || half_ms == 0u ||
        half_ms > CCT_BLINK_HALF_MS_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_BLINK,
        .src_id = s_my_id,
        // 0 — id непривязанного Node ещё неизвестен Hub; адресат задан
        // MAC'ом в unicast (§10.9).
        .dst_id = CCT_ID_BROADCAST,
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now_ms(),
    };
    cct_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.mode = count;
    cmd.warm = CCT_LEVEL_PCT_MAX;
    cmd.cool = CCT_LEVEL_PCT_MAX;
    cmd.fade_ms = half_ms;

    uint8_t frame[CCT_FRAME_LEN];
    if (cct_proto_pack(frame, sizeof(frame), &hdr, &cmd) != CCT_FRAME_LEN) {
        return ESP_ERR_INVALID_STATE;
    }

    // Два кадра подряд: ESP-NOW доставку не подтверждает, а мигание —
    // единственный способ понять, какой модуль стоит в этой коробке. Для глаза
    // повтор сливается в ту же серию вспышек.
    esp_err_t err = send_to_mac(mac, frame, sizeof(frame));
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(120));
        err = send_to_mac(mac, frame, sizeof(frame));
    }
    ESP_LOGW(TAG, "blink %02x:%02x:%02x:%02x:%02x:%02x x%u: %s%s", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5], (unsigned)count, (err == ESP_OK) ? "sent" : "failed",
             (err == ESP_OK) ? "" : esp_err_to_name(err));
    return err;
}

void link_set_blink_note(link_blink_note_t note)
{
    // Указатель на 32-битной платформе пишется атомарно; читатель берёт его в
    // локальную переменную один раз и вызывает только если не NULL.
    s_blink_note = note;
}

bool link_unbind_remote(const uint8_t mac[6], uint32_t timeout_ms)
{
    if (s_node || !s_ready || mac == NULL) {
        return false;
    }

    // id нужен для dst_id: Node фильтрует кадры по своему номеру.
    uint8_t id = 0;
    portENTER_CRITICAL(&s_dev_mux);
    for (size_t i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].mac, mac, sizeof(s_devices[i].mac)) == 0) {
            id = s_devices[i].id;
            break;
        }
    }
    portEXIT_CRITICAL(&s_dev_mux);
    if (id == 0u) {
        return false;
    }

    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_UNBIND,
        .src_id = s_my_id,
        .dst_id = id,
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now_ms(),
    };
    cct_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));  // содержимое UNBIND не используется

    uint8_t frame[CCT_FRAME_LEN];
    if (cct_proto_pack(frame, sizeof(frame), &hdr, &cmd) != CCT_FRAME_LEN) {
        return false;
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint32_t before = device_ack_stamp(mac);
        if (send_to_mac(mac, frame, sizeof(frame)) != ESP_OK) {
            return false;
        }
        // Node отвечает ACK до сброса привязки: свежий ACK — доказательство,
        // что команда дошла, а не потерялась в эфире.
        if (wait_ack_after(mac, before, timeout_ms)) {
            ESP_LOGW(TAG, "unbind sent to %02x:%02x:%02x:%02x:%02x:%02x (id=%u)", mac[0], mac[1],
                     mac[2], mac[3], mac[4], mac[5], (unsigned)id);
            return true;
        }
    }
    return false;
}

esp_err_t link_prov_node(const uint8_t mac[6], const char *ssid, const char *pass)
{
    if (s_node || !s_ready || mac == NULL || ssid == NULL || pass == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_PROV,
        .src_id = s_my_id,
        .dst_id = CCT_ID_BROADCAST,  // адресат — MAC в unicast (§10.11)
        .seq = seq_take(),
        .boot_id = s_boot_id,
        .uptime_ms = now_ms(),
    };
    uint8_t frame[CCT_FRAME_PROV_LEN];
    if (cct_proto_pack_prov(frame, sizeof(frame), &hdr, ssid, pass) != CCT_FRAME_PROV_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    // Подтверждения нет: Node ответит INFO уже из новой сети, и адрес появится
    // в таблице устройств. Три кадра — страховка от потери в эфире.
    esp_err_t err = ESP_ERR_INVALID_STATE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        err = send_to_mac(mac, frame, sizeof(frame));
        if (err != ESP_OK) {
            break;
        }
        if (attempt < 2) {
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    ESP_LOGW(TAG, "wifi '%s' sent to %02x:%02x:%02x:%02x:%02x:%02x: %s", ssid, mac[0], mac[1],
             mac[2], mac[3], mac[4], mac[5],
             (err == ESP_OK) ? "sent" : esp_err_to_name(err));
    return err;
}

bool link_forget_device(const uint8_t mac[6])
{
    if (s_node || mac == NULL) {
        return false;
    }
    bool found = false;
    portENTER_CRITICAL(&s_dev_mux);
    for (size_t i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].mac, mac, sizeof(s_devices[i].mac)) == 0) {
            for (size_t k = i + 1u; k < s_device_count; ++k) {
                s_devices[k - 1u] = s_devices[k];
            }
            --s_device_count;
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_dev_mux);
    if (found) {
        // Пир держался ради мигания/отвязки этого модуля — больше не нужен.
        (void)esp_now_del_peer(mac);
        ESP_LOGW(TAG, "device %02x:%02x:%02x:%02x:%02x:%02x forgotten", mac[0], mac[1], mac[2],
                 mac[3], mac[4], mac[5]);
    }
    return found;
}
