// Тесты гамма-таблицы и расчёта разрядности (§8.2, §8.3).

#include "test_util.h"

#include "cct_gamma.h"

static uint32_t s_table[CCT_GAMMA_LEVELS];

static double duty_pct(uint32_t duty, uint8_t bits)
{
    return 100.0 * (double)duty / (double)gamma_max_duty(bits);
}

void test_pwm_gamma(void)
{
    // §8.2: допустимая разрядность при PLL 80 МГц. Значения — из таблицы.
    CHECK_I(gamma_max_bits(1000u, CCT_LEDC_CLOCK_HZ, 20u), 16);
    CHECK_I(gamma_max_bits(2000u, CCT_LEDC_CLOCK_HZ, 20u), 15);
    CHECK_I(gamma_max_bits(5000u, CCT_LEDC_CLOCK_HZ, 20u), 13);
    CHECK_I(gamma_max_bits(10000u, CCT_LEDC_CLOCK_HZ, 20u), 12);
    CHECK_I(gamma_max_bits(20000u, CCT_LEDC_CLOCK_HZ, 20u), 11);
    CHECK_I(gamma_max_bits(40000u, CCT_LEDC_CLOCK_HZ, 20u), 10);
    CHECK_I(gamma_max_bits(500u, CCT_LEDC_CLOCK_HZ, 20u), 17);
    // Аппаратный предел SoC не превышается никогда.
    CHECK_I(gamma_max_bits(1u, CCT_LEDC_CLOCK_HZ, 20u), 20);
    CHECK_I(gamma_max_bits(1000u, CCT_LEDC_CLOCK_HZ, 12u), 12);
    // Нулевая частота — защита от деления на ноль.
    CHECK_I(gamma_max_bits(0u, CCT_LEDC_CLOCK_HZ, 20u), 20);

    // §8.3: таблица 12 бит, gamma_on = 1.
    gamma_build(s_table, 12u, true);
    CHECK_I(s_table[0], 0);          // канал гарантированно закрыт
    CHECK_I(s_table[1000], 4095);    // полная шкала без «недобора»

    // Значения из таблицы примеров §8.3 (полная шкала 4095).
    CHECK_NEAR(duty_pct(s_table[1000], 12u), 100.0, 0.05);
    CHECK_NEAR(duty_pct(s_table[620], 12u), 34.94, 0.15);   //: 34,8 (в допуске ±1 п.п.)
    CHECK_NEAR(duty_pct(s_table[500], 12u), 21.76, 0.15);   //: 21,8
    CHECK_NEAR(duty_pct(s_table[380], 12u), 11.90, 0.15);   //: 11,9
    CHECK_NEAR(duty_pct(s_table[100], 12u), 0.63, 0.10);    //: 0,63

    // Конкретные значения скважности при 12 битах.
    CHECK_I(s_table[620], 1431);
    CHECK_I(s_table[500], 891);
    CHECK_I(s_table[380], 487);

    // Монотонность: рост уровня не может уменьшать скважность.
    bool monotonic = true;
    for (int32_t i = 1; i <= CCT_LEVEL_MAX; ++i) {
        if (s_table[i] < s_table[i - 1]) {
            monotonic = false;
        }
    }
    CHECK(monotonic);

    // Выборка за пределами диапазона клампится (§9.3 п.11).
    CHECK_I(gamma_lookup(s_table, -500), 0);
    CHECK_I(gamma_lookup(s_table, 5000), 4095);

    // §8.3, gamma_on = 0: линейный режим — критерий №3 требует 62 % при уровне 62.
    gamma_build(s_table, 12u, false);
    CHECK_I(s_table[1000], 4095);
    CHECK_NEAR(duty_pct(s_table[620], 12u), 62.0, 0.05);
    CHECK_NEAR(duty_pct(s_table[380], 12u), 38.0, 0.05);
    CHECK_I(s_table[0], 0);

    // Малая разрядность: края точные, переполнения нет.
    gamma_build(s_table, 8u, true);
    CHECK_I(s_table[1000], 255);
    CHECK_I(s_table[0], 0);
    CHECK_I(gamma_max_duty(8u), 255);
    CHECK_I(gamma_max_duty(20u), 1048575);
}
