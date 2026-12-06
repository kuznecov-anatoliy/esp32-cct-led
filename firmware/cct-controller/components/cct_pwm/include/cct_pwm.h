// Управление PWM: LEDC + гамма-таблица (§8).

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

// GPIO по §5.3. Вынесены в заголовок, чтобы app_main мог зафиксировать их в лог
// (§18 п.2) и чтобы docs/GPIO.md сверялся с кодом.
#define PWM_GPIO_WARM 6
#define PWM_GPIO_COOL 7

#define PWM_CHANNEL_WARM 0  // LEDC_CHANNEL_0
#define PWM_CHANNEL_COOL 1  // LEDC_CHANNEL_1
#define PWM_TIMER_COMMON 0  // один таймер на оба канала — нет «биения» цвета (§8.1)

typedef struct {
    uint32_t freq_hz;    // запрошенная частота
    uint32_t actual_hz;  // фактическая частота из ledc_get_freq()
    uint8_t bits;        // фактическая разрядность после валидации
    bool gamma_on;
    bool res_reduced;    // разрядность была снижена (§8.2 п.1)
} pwm_info_t;

// Шаг 1 §14.1: PWM-выводы немедленно в 0 и в режим output — ДО инициализации LEDC
// и до любых других действий, чтобы на затворе не было импульса при старте.
void pwm_prepare_pins(void);

// Шаг 3 §14.1: LEDC, скважность 0 на обоих каналах. Разрядность при
// необходимости снижается с WARN (§8.2 п.1).
esp_err_t pwm_init(uint32_t freq_hz, uint8_t bits, bool gamma_on);

// Запись уровней (‰). Физическая запись в LEDC выполняется только при изменении
// скважности (§9.3 п.10); повторные вызовы с теми же значениями бесплатны.
void pwm_apply_level(int32_t warm_pm, int32_t cool_pm);

// Принудительный ноль на обоих каналах (аварийное выключение).
void pwm_force_zero(void);

const pwm_info_t *pwm_info(void);

// Фактические скважности — для команды `pwm` (§13.1).
uint32_t pwm_duty(int channel);

#ifdef __cplusplus
}
#endif
