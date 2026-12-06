// fade_task: владелец состояния каналов и единственный вызывающий
// fade_set_target() (§9.3 п.12). Отдельный заголовок, потому что требует
// FreeRTOS и PWM, тогда как cct_fade.h остаётся чистым C для хост-тестов.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

// Обнуляет каналы и создаёт fade_task (prio 5, период 20 мс, §15.2).
esp_err_t fade_task_init(QueueHandle_t fade_q);

// Текущие фактические уровни в промилле — для команды `mode` (§13.1).
void fade_task_get_levels(int32_t *warm_pm, int32_t *cool_pm, bool *running);

// Последняя принятая цель (проценты) — для `mode`.
void fade_task_get_target(uint8_t *warm_pct, uint8_t *cool_pct, uint16_t *fade_ms);

// Пометить необходимость переинициализации LEDC после изменения pwm_frequency /
// pwm_resolution / gamma_on. Переинициализация выполняется в fade_task — там же,
// где идут записи в LEDC (§8.4: менять таймер при активном переходе нельзя,
// а разрядность/частота пересчитываются вместе с гамма-таблицей).
void fade_task_note_pwm_reconfig(void);

// Мигание для идентификации модуля на объекте (§10.9): count вспышек
// белым на 100 %, half_ms — длительность включённой и выключенной фаз.
// Запрос можно подавать из любой задачи, выполняет его fade_task (владелец
// LEDC). Состояние сцены не теряется: после последней вспышки применяется
// текущий уровень переходов. Повторный вызов перезапускает мигание.
void fade_task_blink(uint8_t count, uint16_t half_ms);

#ifdef __cplusplus
}
#endif
