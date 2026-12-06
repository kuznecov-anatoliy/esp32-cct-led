// Фильтр входа (§6). Чистый C: GPIO здесь нет, на вход подаётся уже
// логическое состояние «вход активен» (с учётом in_pol).
//
// Цепочка §6.1: дискретизация 2 мс → скользящее окно 100 мс → плотность →
// гистерезис → подтверждение 60 мс. Плотность считается по ЛОГИЧЕСКИ активным
// выборкам: для модуля EL817 при поданном 220 В активный уровень занимает
// половину периода сети, т.е. ≈50 % выборок, что выше порога 25 % (§5.2 п.4).

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t samples[CCT_FILTER_MAX_SAMPLES];  // 1 = выборка логически активна
    uint16_t head;                            // индекс следующей записи
    uint16_t window;                          // длина окна, выборок
    uint16_t active;                          // число активных выборок в окне
    uint8_t density_pct;                      // порог «активен», %
    uint16_t confirm_need;                    // выборок подтверждения
    uint16_t confirm_cnt;                     // накоплено выборок подтверждения
    bool candidate;                           // результат гистерезиса
    bool level;                               // подтверждённое состояние
} cct_filter_t;

// window_ms/confirm_ms обязаны быть кратны CCT_INPUT_TICK_MS и лежать в границах
// §6.4 — приведение к допустимым значениям делает cct_config (с WARN).
void filter_init(cct_filter_t *f, uint16_t window_ms, uint8_t density_pct, uint16_t confirm_ms);

// Окно заполняется нулями: до заполнения окна вход считается неактивным
// (§14.1 шаг 4). Используется и при изменении параметров фильтра на лету.
void filter_reset(cct_filter_t *f);

// Один тик дискретизации. raw_active — состояние после применения полярности.
// Возвращает подтверждённое логическое состояние.
bool filter_push(cct_filter_t *f, bool raw_active);

// Плотность активных выборок в окне, % — для `in status` (§13.1).
uint8_t filter_density(const cct_filter_t *f);

// Заполнено ли окно хотя бы одним периодом пульсации — только для диагностики.
static inline uint16_t filter_window(const cct_filter_t *f)
{
    return f->window;
}

#ifdef __cplusplus
}
#endif
