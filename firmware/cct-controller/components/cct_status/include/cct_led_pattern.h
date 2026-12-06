// Индикация состояния на встроенном светодиоде платы (§5.5).
//
// Модуль чистый: ни GPIO, ни ESP-IDF. Здесь только «что показывать» — состояние
// и узор, — поэтому вся логика проверяется хост-тестами (test/host/test_led.c).
// Железо (пин, задача, гашение RGB-LED) — в cct_status.c.
//
// Язык индикации:
//   темно  — всё в порядке (раз в 10 с едва заметный импульс 30 мс);
//   ровно  — идёт поиск/сопряжение;
//   мигает — нужно внимание (не привязан, нет связи, нет сети).

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Тип узора. Период отсчитывается от момента входа в состояние, поэтому после
// переключения состояния серия начинается сразу — ждать 10 с не нужно.
typedef enum {
    CCT_LED_DARK = 0,  // всегда выключен
    CCT_LED_STEADY,    // постоянный свет
    CCT_LED_SERIES,    // count вспышек в начале периода, остальное время темно
} cct_led_kind_t;

typedef struct {
    cct_led_kind_t kind;
    uint16_t period_ms;  // период серии, мс; 0 — серия повторяется без паузы
    uint16_t on_ms;      // длительность одной вспышки, мс
    uint16_t gap_ms;     // пауза между вспышками внутри серии, мс
    uint8_t count;       // вспышек в серии, 0 трактуется как 1
} cct_led_pattern_t;

// Состояния. Порядок — это приоритет: первое подходящее побеждает (§5.5 п.2).
typedef enum {
    CCT_LED_STATE_NORMAL = 0,  // всё в порядке
    CCT_LED_STATE_PAIRING,     // идёт поиск Node / окно привязки
    CCT_LED_STATE_UNBOUND,     // Node не привязан: ждёт Hub
    CCT_LED_STATE_NO_LINK,     // привязан, но связи с Hub нет
    CCT_LED_STATE_NO_NET,      // сеть задана, но модуль работает офлайн
    CCT_LED_STATE_COUNT,
} cct_led_state_t;

// Сколько длится подтверждение привязки (три быстрые вспышки).
#define CCT_LED_SUCCESS_MS 700u

// Тестовое мигание (MSG_BLINK, §5.5): границы те же, что у протокола
// (§10.9). Модуль про протокол не знает, поэтому проверяет вход сам — кадр с
// чужими границами не должен растянуть индикацию на минуту.
#define CCT_LED_BLINK_COUNT_MAX 10u
#define CCT_LED_BLINK_HALF_MS_MAX 2000u

// Входные данные для выбора состояния: то, что знают link и wifi.
typedef struct {
    bool node;         // роль: true — Node
    bool bound;         // Node привязан к Hub
    bool online;        // Node: связь с Hub есть
    bool pairing;       // идёт поиск (Hub) или окно привязки (Node)
    bool wifi_offline;  // SSID задан, но подключения нет (§11.3)
} cct_led_inputs_t;

// Узор состояния и узор подтверждения привязки. Указатель на статическую
// таблицу: освобождать не нужно.
const cct_led_pattern_t *cct_led_pattern_for(cct_led_state_t state);
const cct_led_pattern_t *cct_led_success_pattern(void);

// Узор тестового мигания по параметрам кадра MSG_BLINK: count вспышек с
// полупериодом half_ms — тот же ритм, что видно на ленте, поэтому плата и лента
// мигают синхронно. Возвращает длительность узора (после неё индикация
// возвращается к состоянию), мс. Выход за границы приводится к ним, count 0
// трактуется как одна вспышка. NULL — только посчитать длительность.
uint32_t cct_led_blink_pattern(cct_led_pattern_t *out, uint8_t count, uint16_t half_ms);

// Горит ли светодиод в момент t_ms от начала узора.
bool cct_led_level(const cct_led_pattern_t *pattern, uint32_t t_ms);

// Состояние по входным данным (NULL — NORMAL).
cct_led_state_t cct_led_pick_state(const cct_led_inputs_t *in);

// Имя состояния для лога и консоли: "normal", "pairing", "unbound",
// "no-link", "no-net".
const char *cct_led_state_name(cct_led_state_t state);

// Узор словами для консоли: "steady", "dark", "pulse 30/10000",
// "2x120/180 per 1500".
void cct_led_pattern_text(const cct_led_pattern_t *pattern, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
