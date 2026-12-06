// Гамма-таблица и допустимая разрядность (§8.2, §8.3).

#include "cct_gamma.h"

#include <math.h>

uint8_t gamma_max_bits(uint32_t freq_hz, uint32_t clock_hz, uint8_t hw_limit)
{
    if (freq_hz == 0u) {
        return hw_limit;
    }
    // Условие §8.2: freq × 2^bits ≤ clock_hz, т.е. 2^bits ≤ clock/freq.
    const uint64_t limit = (uint64_t)clock_hz / (uint64_t)freq_hz;
    uint8_t bits = 0;
    while (bits < hw_limit && ((uint64_t)1u << (bits + 1u)) <= limit) {
        ++bits;
    }
    return bits;
}

void gamma_build(uint32_t *table, uint8_t bits, bool gamma_on)
{
    if (table == NULL) {
        return;
    }
    const uint32_t max_duty = gamma_max_duty(bits);
    for (int32_t level = 0; level <= CCT_LEVEL_MAX; ++level) {
        const double x = (double)level / (double)CCT_LEVEL_MAX;
        const double y = gamma_on ? pow(x, CCT_GAMMA_EXPONENT) : x;
        uint32_t duty = (uint32_t)(y * (double)max_duty + 0.5);
        if (duty > max_duty) {
            duty = max_duty;
        }
        table[level] = duty;
    }
    // Края фиксируются точно: 0 → 0 (канал гарантированно закрыт) и
    // 1000 → полная шкала (нет «недобора» из-за погрешности double).
    table[0] = 0;
    table[CCT_LEVEL_MAX] = max_duty;
}
