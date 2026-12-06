// Кадр протокола Hub ↔ Node: упаковка, CRC, валидация (§10.2, §10.3).
//
// Модуль не содержит вызовов Wi-Fi/ESP-NOW и не требует ESP-IDF — это прямое
// требование §15.1 (юнит-тестируемость).

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

// 2 — сцены переехали на список с приоритетами, появились DISCOVER/BIND
// (§10.2). Совместимости с 1.x нет: всё перепрошивается разом.
#define CCT_PROTO_VER 2
#define CCT_ID_BROADCAST 0x00
#define CCT_ID_HUB 1

// 14 + 8 байт (§10.2). Лимит ESP-NOW — 250 байт.
#define CCT_FRAME_LEN 22

#define CCT_CRC16_INIT 0xFFFFu
#define CCT_CRC16_POLY 0x1021u

// cct_cmd_t.flags
#define CCT_FLAG_FORCE 0x01u
// Биты 1…3 — кривая растущего канала, 4…6 — гасящего (§9.7). Форму
// перехода выбирает Hub (у него сцены с кривыми), Node обязан исполнить ту
// же, иначе ленты разойдутся по характеру, оставаясь в одинаковых уровнях.
// Размер кадра и CCT_PROTO_VER из-за этого не меняются: поле flags и так было.
#define CCT_FLAG_CURVE_UP_SHIFT 1u
#define CCT_FLAG_CURVE_DN_SHIFT 4u
#define CCT_FLAG_CURVE_MASK 0x07u

// Упаковка двух кривых в flags. Значения больше CCT_CURVE_COUNT-1 обрезаются
// вызывающей стороной (scene sanitize) — здесь только маска.
static inline uint8_t cct_flags_curves(uint8_t curve_up, uint8_t curve_down)
{
    return (uint8_t)(((curve_up & CCT_FLAG_CURVE_MASK) << CCT_FLAG_CURVE_UP_SHIFT) |
                     ((curve_down & CCT_FLAG_CURVE_MASK) << CCT_FLAG_CURVE_DN_SHIFT));
}

static inline uint8_t cct_flags_curve_up(uint8_t flags)
{
    return (uint8_t)((flags >> CCT_FLAG_CURVE_UP_SHIFT) & CCT_FLAG_CURVE_MASK);
}

static inline uint8_t cct_flags_curve_down(uint8_t flags)
{
    return (uint8_t)((flags >> CCT_FLAG_CURVE_DN_SHIFT) & CCT_FLAG_CURVE_MASK);
}

// Типы сообщений (поле cct_hdr_t.type).
enum {
    CCT_MSG_CMD = 1,
    CCT_MSG_HEARTBEAT = 2,
    CCT_MSG_ACK = 3,
    CCT_MSG_HELLO = 4,
    // INFO (§10.2): Node → Hub, раз в 10 с. Несёт адрес веб-сервера
    // Node, чтобы Hub мог обновить его прошивку, не зная IP заранее.
    CCT_MSG_INFO = 5,
    // DISCOVER (§10.7): Hub → broadcast, «кто здесь». Непривязанный
    // Node отвечает INFO в broadcast и появляется в списке любого Hub.
    CCT_MSG_DISCOVER = 6,
    // BIND: Hub → Node unicast, привязка к Hub и выдача device_id.
    CCT_MSG_BIND = 7,
    // BLINK (§10.9): Hub → Node unicast, «мигни». Идентификация
    // модуля на объекте до привязки: в таблице устройств виден только MAC.
    CCT_MSG_BLINK = 8,
    // UNBIND (§10.10): Hub → Node unicast, «забудь меня». Обратная операция
    // к BIND; отвязка бывает нужна при монтаже и при замене Hub.
    CCT_MSG_UNBIND = 9,
    // PROV (§10.11): Hub → Node unicast, SSID и пароль сети Hub.
    // Впервые Node прописывается по USB; дальше сеть передаётся по воздуху
    // при привязке, чтобы не лазить в каждую распредкоробку.
    CCT_MSG_PROV = 10,
    // ANNOUNCE (§10.12): Hub → broadcast, номер канала, на котором его искать.
    // Hub временно уходит из своей сети и перебирает каналы 1…13; свежий
    // Node, стоящий на канале по умолчанию, из этого кадра узнаёт, где искать
    // Hub, и больше не теряется при первом подключении.
    CCT_MSG_ANNOUNCE = 11,
};

// Номер канала, который несёт MSG_ANNOUNCE (поле cct_cmd_t.mode). Диапазон
// 2,4 ГГц: 1…13. Кадр передаётся НА перебираемом канале, а число внутри — это
// канал, на котором Hub работает постоянно.
#define CCT_ANNOUNCE_CH_MIN 1u
#define CCT_ANNOUNCE_CH_MAX 13u

// Границы мигания (MSG_BLINK). count — число вспышек, fade_ms — половина
// периода (включено/выключено), поэтому 2000 мс — это 2 с вкл и 2 с выкл.
#define CCT_BLINK_COUNT_MAX 10u
#define CCT_BLINK_HALF_MS_MAX 2000u

CCT_PACK_BEGIN()

typedef struct CCT_PACKED {
    uint8_t ver;       // CCT_PROTO_VER
    uint8_t type;      // CCT_MSG_*
    uint8_t src_id;    // 1 — Hub
    uint8_t dst_id;    // 0 — всем; иначе id получателя
    uint16_t seq;      // монотонный счётчик отправителя
    uint32_t boot_id;  // случайный при каждом старте
    uint32_t uptime_ms;
} cct_hdr_t;  // 14 байт

typedef struct CCT_PACKED {
    uint8_t mode;     // 0 — OFF, 1…CCT_SCENES_MAX — сцена
    uint8_t warm;     // уровень 0…100 %
    uint8_t cool;     // уровень 0…100 %
    uint8_t flags;    // bit0 = CCT_FLAG_FORCE; биты 1…3 и 4…6 — кривые
    uint16_t fade_ms; // 0…10000
    uint16_t crc16;   // CRC-16/CCITT-FALSE, при расчёте поле = 0
} cct_cmd_t;  // 8 байт

// Полезная нагрузка MSG_INFO. Размер и место CRC совпадают с cct_cmd_t: кадр
// остаётся 22 байта, упаковка переиспользует тот же код.
typedef struct CCT_PACKED {
    uint8_t ip[4];    // адрес Node, 0.0.0.0 — «ещё нет адреса»
    uint16_t port;    // порт HTTP-сервера Node (80)
    uint16_t crc16;   // CRC-16/CCITT-FALSE, при расчёте поле = 0
} cct_info_t;  // 8 байт

// Полезная нагрузка MSG_BIND: Hub выдаёт Node номер и закрепляет его за
// собой. Сам MAC Hub берётся из заголовка ESP-NOW (src_addr).
typedef struct CCT_PACKED {
    uint8_t id;        // назначаемый device_id, 2…254 (1 — Hub)
    uint8_t flags;     // зарезервировано, 0
    uint8_t reserved[4];
    uint16_t crc16;    // CRC-16/CCITT-FALSE, при расчёте поле = 0
} cct_bind_t;  // 8 байт

// Полезная нагрузка MSG_PROV — единственный кадр длиннее 22 байт (§10.11):
// SSID и пароль не помещаются в 8 байт, а дробление на части потребовало бы
// своего состояния и повторов на обеих сторонах. Лимит ESP-NOW — 250 байт, так
// что 113 проходят целиком.
#define CCT_PROV_SSID_MAX 32u
// 63, а не 64: ровно столько принимает esp_wifi_set_config для WPA2. Кадр
// поэтому 113 байт: 14 + 1 + 1 + 32 + 63 + 2.
#define CCT_PROV_PASS_MAX 63u

typedef struct CCT_PACKED {
    cct_hdr_t hdr;                 // 14 байт
    uint8_t ssid_len;              // 0…32
    uint8_t pass_len;              // 0…63
    uint8_t ssid[CCT_PROV_SSID_MAX];
    uint8_t pass[CCT_PROV_PASS_MAX];
    uint16_t crc16;                // CRC-16/CCITT-FALSE, при расчёте поле = 0
} cct_prov_t;  // 113 байт

#define CCT_FRAME_PROV_LEN 113u

CCT_PACK_END()

_Static_assert(sizeof(cct_hdr_t) == 14, "cct_hdr_t must be 14 bytes (§10.2)");
_Static_assert(sizeof(cct_cmd_t) == 8, "cct_cmd_t must be 8 bytes (§10.2)");
_Static_assert(sizeof(cct_info_t) == 8, "cct_info_t must be 8 bytes (§10.2)");
_Static_assert(sizeof(cct_bind_t) == 8, "cct_bind_t must be 8 bytes (§10.2)");
_Static_assert(offsetof(cct_info_t, crc16) == offsetof(cct_cmd_t, crc16),
               "CRC must live at the same offset in all payloads");
_Static_assert(offsetof(cct_bind_t, crc16) == offsetof(cct_cmd_t, crc16),
               "CRC must live at the same offset in all payloads");
_Static_assert(sizeof(cct_hdr_t) + sizeof(cct_cmd_t) == CCT_FRAME_LEN, "frame must be 22 bytes");
_Static_assert(sizeof(cct_prov_t) == CCT_FRAME_PROV_LEN, "prov frame must be 113 bytes (§10.11)");

typedef enum {
    CCT_PROTO_OK = 0,
    CCT_PROTO_ERR_ARG,
    CCT_PROTO_ERR_LEN,
    CCT_PROTO_ERR_VER,
    CCT_PROTO_ERR_TYPE,
    CCT_PROTO_ERR_RANGE,
    CCT_PROTO_ERR_CRC,
    CCT_PROTO_ERR_DST,
} cct_proto_err_t;

uint16_t cct_crc16_ccitt_false(const uint8_t *data, size_t len);

size_t cct_proto_pack(uint8_t *buf, size_t cap, const cct_hdr_t *hdr, const cct_cmd_t *cmd);

// Упаковка INFO/BIND: полезная нагрузка раскладывается как cct_cmd_t (размер и
// смещение CRC совпадают), поэтому отдельной реализации не требуется.
size_t cct_proto_pack_info(uint8_t *buf, size_t cap, const cct_hdr_t *hdr,
                           const cct_info_t *info);
size_t cct_proto_pack_bind(uint8_t *buf, size_t cap, const cct_hdr_t *hdr,
                           const cct_bind_t *bind);

// Упаковка PROV (§10.11). ssid/pass — строки; пустой ssid или слишком длинный
// (вместе с '\0') — ошибка, возвращается 0. Пароль может быть пустым (открытая
// сеть), но не длиннее CCT_PROV_PASS_MAX.
size_t cct_proto_pack_prov(uint8_t *buf, size_t cap, const cct_hdr_t *hdr, const char *ssid,
                           const char *pass);

// Разбор подтверждённого кадра: cct_proto_validate() отдаёт нагрузку в cmd_out,
// здесь она перекладывается в структуру.
void cct_proto_unpack_info(const cct_cmd_t *payload, cct_info_t *out);
void cct_proto_unpack_bind(const cct_cmd_t *payload, cct_bind_t *out);

// Полная валидация входящего кадра по §10.3. При CCT_PROTO_OK структуры
// заполнены, иначе выходные параметры не изменяются.
cct_proto_err_t cct_proto_validate(const uint8_t *buf, size_t len, uint8_t my_id,
                                   cct_hdr_t *hdr_out, cct_cmd_t *cmd_out);

// Разбор PROV: длина 113, версия, тип, границы ssid_len/pass_len, CRC. Строки
// копируются с завершающим '\0' (буферы ssid_out — 33 байта, pass_out — 65).
// Адрес получателя проверяется только на «broadcast или мой id», как у всех.
cct_proto_err_t cct_proto_validate_prov(const uint8_t *buf, size_t len, uint8_t my_id,
                                        cct_hdr_t *hdr_out,
                                        char ssid_out[CCT_PROV_SSID_MAX + 1u],
                                        char pass_out[CCT_PROV_PASS_MAX + 1u]);

// Арифметика порядковых номеров по RFC 1982 (§10.3).
static inline bool cct_proto_seq_is_newer(uint16_t seq, uint16_t last_seq)
{
    return (int16_t)(uint16_t)(seq - last_seq) > 0;
}

typedef struct {
    uint32_t boot_id;
    uint16_t last_seq;
    bool have_frame;
} cct_proto_seq_t;

typedef enum {
    CCT_PROTO_SEQ_NEW = 0,
    CCT_PROTO_SEQ_DUP,
} cct_proto_seq_result_t;

cct_proto_seq_result_t cct_proto_accept_seq(cct_proto_seq_t *st, const cct_hdr_t *hdr,
                                            const cct_cmd_t *cmd, uint32_t *skipped);

#ifdef __cplusplus
}
#endif
