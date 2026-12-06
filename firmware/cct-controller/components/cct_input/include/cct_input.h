// Обработка входов: дискретизация 2 мс, фильтр, удержание, выбор сцены и
// публикация цели (§6, §7, §15.2).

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

#define INPUT_COUNT CCT_INPUT_COUNT

typedef struct {
    uint8_t raw[INPUT_COUNT];          // уровень на выводе (0/1)
    uint8_t active_raw[INPUT_COUNT];   // после полярности сцены
    uint8_t filtered[INPUT_COUNT];     // подтверждённое состояние
    uint8_t active[INPUT_COUNT];       // после удержания (участвует в выборе)
    uint8_t density_pct[INPUT_COUNT];  // плотность активных выборок в окне
    uint32_t hold_remaining_ms[INPUT_COUNT];
    uint8_t scene;        // текущая сцена: 0 — OFF, 1…count
    uint8_t manual;       // ручная сцена (1…count) или 0
    bool off_forced;      // принудительное гашение до изменения входа
    bool settled;         // первый расчёт режима уже выполнен
    uint8_t sim_present;  // маска каналов, где «подано 220 В» (§16.8)
    uint8_t sim_mask;     // маска переопределённых каналов (0 — выкл.)
    uint32_t sim_remaining_ms;
} input_status_t;

esp_err_t input_init(QueueHandle_t fade_q, QueueHandle_t link_q);

// Изменились параметры фильтра (окно, плотность, подтверждение).
void input_note_reconfig(void);

void input_get_status(input_status_t *out);

// Последняя вычисленная сцена: 0 — OFF, 1…count.
uint8_t input_last_scene(void);

// Ручной выбор сцены с «Пульта». scene = 0 — OFF.
//
// Нажатие применяется всегда: независимо от текущей сцены, её приоритета
// и состояния входов (§7.1) — это команда человека, а не ещё один вход. Выбор
// держится поверх автоматики до первого изменения сигнала на пине, после чего
// снова решает приоритет, а выбранная сцена остаётся защёлкнутой (возвращается,
// когда старшие гаснут). OFF включается всегда и снимается изменением входа или
// выбором сцены (§9.6). Возвращает false только если такой сцены нет.
bool input_scene_select(int scene);

// Принудительное гашение: держится, пока не изменится сигнал на любом пине,
// за которым закреплена сцена, или пока не выберут сцену.
void input_off(void);

// Имитация входов для проверки без 220 В (§16.8).
// mask/present — маски каналов (бит 0 — GPIO16, бит 1 — GPIO17 и т.д.).
void input_sim_set(uint8_t mask, uint8_t present, uint32_t hold_ms);
void input_sim_clear(void);
void input_sim_get(uint8_t *mask, uint8_t *present, uint32_t *remaining_ms);

#ifdef __cplusplus
}
#endif
