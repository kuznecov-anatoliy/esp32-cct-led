// Движок плавных переходов (§9). Чистый C, без ESP-IDF.
//
// Уровень хранится в промилле (0…1000). Алгоритм и имена функций повторяют
// нормативный код §9.2, чтобы расхождение с было видно построчно.
//
// Переход идёт не по прямой, а по выбранной кривой (§9.7): форма задаётся
// отдельно для нарастающего и гасящего канала и приезжает вместе с целью.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t cur;      // текущий уровень, ‰, 0…1000
    int32_t start;    // уровень в момент старта перехода
    int32_t target;   // целевой уровень, ‰, 0…1000
    uint32_t t_start; // мкс, esp_timer_get_time()
    uint32_t t_dur;   // длительность перехода, мкс
    uint8_t curve;    // cct_curve_t — форма этого перехода
} fade_ch_t;

static inline int32_t clamp_level(int32_t v)
{
    return v < 0 ? 0 : (v > CCT_LEVEL_MAX ? CCT_LEVEL_MAX : v);
}

// Имя кривой для логов и консоли; вне диапазона — "linear".
const char *fade_curve_name(uint8_t curve);

// Форма перехода: доля пройденного времени (elapsed/dur) превращается в долю
// пройденного пути. Возвращает время «по кривой», мкс, 0…dur.
//
// Целочисленно: fade_update() вызывается под критической секцией, где нет ни
// FPU-гарантий, ни права звать libm. Косинус берётся из таблицы на 65 точек
// (шаг π/64) с линейной интерполяцией между ними.
uint32_t fade_ease_us(uint8_t curve, uint32_t elapsed_us, uint32_t dur_us);

// Канал в нуле и без перехода. Вызывается при инициализации (§14.1 шаг 3:
// скважность 0 на обоих каналах, без вспышек).
static inline void fade_init(fade_ch_t *c)
{
    c->cur = 0;
    c->start = 0;
    c->target = 0;
    c->t_start = 0;
    c->t_dur = 0;
    c->curve = (uint8_t)CCT_CURVE_LINEAR;
}

// Перенацеливание. ВЫЗЫВАТЬ ТОЛЬКО ИЗ fade_task — §9.3 п.12: вызов из input_task
// без критической секции даёт разрыв непрерывности C⁰.
void fade_set_target(fade_ch_t *c, int32_t tgt, uint32_t dur_us, uint8_t curve,
                     uint32_t now_us);

// Шаг интерполяции. Возвращает текущий уровень, ‰.
int32_t fade_update(fade_ch_t *c, uint32_t now_us);

// Идёт ли переход. Нужен для лога «старт/конец перехода» (§18 п.3) и для того,
// чтобы не трогать LEDC без изменения значения (§9.3 п.10).
static inline bool fade_is_running(const fade_ch_t *c)
{
    return c->cur != c->target;
}

// Признак «сцена включена» для выбора длительности перехода (§9.5).
static inline bool fade_is_dark(const fade_ch_t *c)
{
    return c->target == 0;
}

#ifdef __cplusplus
}
#endif
