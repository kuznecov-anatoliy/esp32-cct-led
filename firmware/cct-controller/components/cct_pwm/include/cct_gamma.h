// Гамма-таблица «уровень → скважность» (§8.3) и расчёт допустимой
// разрядности (§8.2). Чистый C: ни LEDC, ни ESP-IDF — тестируется на хосте.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CCT_GAMMA_LEVELS (CCT_LEVEL_MAX + 1)

// Нормативная формула §8.3: duty = (level/1000)^2.2 × max_duty при gamma_on = 1.
#define CCT_GAMMA_EXPONENT 2.2

// Тактовая частота LEDC при явно выбранном LEDC_USE_PLL_DIV_CLK (§8.1).
// Задаётся явно, потому что при LEDC_AUTO_CLK драйвер может выбрать XTAL 40 МГц,
// и таблица §8.2 «уезжает» на 1 бит вниз.
#define CCT_LEDC_CLOCK_HZ 80000000u

// Максимальная разрядность при ограничении freq × 2^bits ≤ clock_hz (§8.2).
// hw_limit — аппаратный предел SoC (SOC_LEDC_TIMER_BIT_WIDTH = 20 на ESP32-C6).
// Проверено по таблице §8.2: 1 кГц→16, 2 кГц→15, 5 кГц→13, 10 кГц→12, 20 кГц→11.
uint8_t gamma_max_bits(uint32_t freq_hz, uint32_t clock_hz, uint8_t hw_limit);

// Построение таблицы (1001 значение). Допустимо применять double: это старт,
// а не горячий путь (§15.3 запрещает float только в тиках 2/20 мс).
void gamma_build(uint32_t *table, uint8_t bits, bool gamma_on);

// Выборка из таблицы. Уровень клампится, выхода за границы массива нет.
static inline uint32_t gamma_lookup(const uint32_t *table, int32_t level_pm)
{
    const int32_t idx = cct_clamp_i32(level_pm, 0, CCT_LEVEL_MAX);
    return table[idx];
}

// Полная шкала для разрядности: 2^bits − 1.
static inline uint32_t gamma_max_duty(uint8_t bits)
{
    return (bits == 0) ? 0u : (((uint32_t)1u << bits) - 1u);
}

#ifdef __cplusplus
}
#endif
