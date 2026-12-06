// Общие типы и константы CCT-контроллера.
//
// Модуль не зависит ни от ESP-IDF, ни от FreeRTOS: он компилируется и на хосте
// (используется юнит-тестами из test/host).

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- Упаковка структур кадра (§10.2) ---------------------------------------
#if defined(_MSC_VER)
#  define CCT_PACK_BEGIN() __pragma(pack(push, 1))
#  define CCT_PACK_END() __pragma(pack(pop))
#  define CCT_PACKED
#else
#  define CCT_PACK_BEGIN()
#  define CCT_PACK_END()
#  define CCT_PACKED __attribute__((packed))
#endif

#define CCT_LEVEL_MAX 1000
#define CCT_LEVEL_PCT_MAX 100

#define CCT_INPUT_TICK_MS 2
#define CCT_FILTER_MAX_SAMPLES (500 / CCT_INPUT_TICK_MS)

#define CCT_WINDOW_MIN_MS 40
#define CCT_WINDOW_MAX_MS 500
#define CCT_CONFIRM_MIN_MS 20
#define CCT_CONFIRM_MAX_MS 500
#define CCT_DENSITY_MIN_PCT 10
#define CCT_DENSITY_MAX_PCT 90
#define CCT_FADE_MS_MAX 10000
#define CCT_HOLD_MS_MAX 600000

// Время зажигания новой сцены, если пользователь не задал своё.
// Общая настройка `fade_in_ms` из интерфейса убрана — она осталась только
// значением по умолчанию для этих сцен и источником для миграции списка.
#define CCT_SCENE_FADE_IN_DEFAULT_MS 1000u

// --- Кривые перехода (§9.7) ----------------------------------------
// f(t) — доля пройденного пути по доле пройденного времени. Порядок значений
// совпадает с порядком листания пиктограммы в карточке сцены: от прямой к
// «мягкому старту». Номера входят в настройки сцены и в кадр ESP-NOW, поэтому
// переставлять их нельзя — только добавлять в конец.
typedef enum {
    CCT_CURVE_LINEAR = 0,     // f(t) = t
    CCT_CURVE_EASE_OUT = 1,   // f(t) = 1 − (1 − t)²  — быстрый старт, мягкий конец
    CCT_CURVE_SMOOTHSTEP = 2, // f(t) = 3t² − 2t³     — плавно с двух сторон
    CCT_CURVE_COSINE = 3,     // f(t) = (1 − cos πt)/2
    CCT_CURVE_EASE_IN = 4,    // f(t) = t²            — мягкий старт, быстрый конец
} cct_curve_t;

#define CCT_CURVE_COUNT 5

// --- Сцены (§7) -----------------------------------------------------
// Сцен не больше, чем свободных входных пинов на одной стороне платы: 16, 17,
// 0, 1, 2, 3. Пины 4/5 — страппинг, 6/7 заняты PWM (docs/GPIO.md).
#define CCT_INPUT_COUNT 6
#define CCT_SCENES_MAX CCT_INPUT_COUNT
#define CCT_SCENES_PRIO_MAX 10
#define CCT_SCENE_NAME_LEN 32
#define CCT_PIN_NONE (-1)

// Канал 0 — «выключено». Сцена с индексом 1…count лежит в items[index-1].
#define CCT_SCENE_OFF 0

// Входные пины в порядке каналов. Индекс в этом массиве — «канал» входа,
// он же бит в масках имитации и позиция в status.
extern const uint8_t cct_input_pins[CCT_INPUT_COUNT];

// Канал по номеру GPIO или -1, если пин не годится для входа.
static inline int cct_pin_channel(int pin)
{
    for (int i = 0; i < CCT_INPUT_COUNT; ++i) {
        if ((int)cct_input_pins[i] == pin) {
            return i;
        }
    }
    return -1;
}

// Одна сцена: уровни, времена и кривые в обе стороны, удержание, приоритет, вход.
//
// Порядок полей подобран так, чтобы запись осталась 48 байт, как в blob'е v1:
// кривые лежат в двух байтах, которые в v1 были выравнивающим заполнением.
typedef struct {
    char name[CCT_SCENE_NAME_LEN];  // UTF-8, пустая строка допустима
    uint8_t warm;                   // 0…100 %
    uint8_t cool;                   // 0…100 %
    uint8_t curve_in;               // cct_curve_t — форма нарастания
    uint8_t curve_out;              // cct_curve_t — форма гашения
    uint32_t hold_ms;               // удержание после пропадания сигнала
    uint16_t fade_in_ms;            // своё время зажигания
    uint16_t fade_out_ms;           // своё время гашения
    uint8_t priority;               // 1…CCT_SCENES_PRIO_MAX, больше — главнее
    int8_t pin;                     // GPIO или CCT_PIN_NONE — только с пульта
    uint8_t pin_low;                // 1 — активный низкий (по умолчанию)
} cct_scene_cfg_t;

_Static_assert(sizeof(cct_scene_cfg_t) == 48, "scene record must stay 48 bytes (§12.1)");

// Список сцен. Хранится отсортированным по убыванию приоритета: items[0] —
// самая главная.
typedef struct {
    uint8_t count;
    cct_scene_cfg_t items[CCT_SCENES_MAX];
} cct_scenes_t;

typedef struct {
    uint16_t in_ms;     // выключено → сцена
    uint16_t shift_ms;  // сцена → сцена
} cct_fade_times_t;

// Цель, публикуемая input_task → fade_task (§15.2).
typedef struct {
    uint8_t scene;     // 0 — OFF, 1…count — сцена
    uint8_t warm_pct;
    uint8_t cool_pct;
    uint16_t fade_ms;
    // Формы перехода по направлению канала (§9.7): растущий канал идёт по
    // curve_up, гасящий — по curve_down. Готовятся в input_task, потому что там
    // известны сцена-источник и сцена-цель; Node получает их в кадре.
    uint8_t curve_up;
    uint8_t curve_down;
} cct_target_t;

static inline int32_t cct_clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) {
        return lo;
    }
    return (v > hi) ? hi : v;
}

static inline uint32_t cct_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo) {
        return lo;
    }
    return (v > hi) ? hi : v;
}

static inline int32_t cct_pct_to_pm(uint8_t pct)
{
    return (int32_t)pct * 10;
}

static inline uint8_t cct_pm_to_pct(int32_t pm)
{
    if (pm <= 0) {
        return 0;
    }
    if (pm >= CCT_LEVEL_MAX) {
        return CCT_LEVEL_PCT_MAX;
    }
    return (uint8_t)((pm + 5) / 10);
}

#ifdef __cplusplus
}
#endif
