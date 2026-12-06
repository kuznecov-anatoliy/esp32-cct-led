// Удержание сцены IN3 после пропадания сигнала датчика движения (§6.4).
// Чистый C — тестируется на хосте.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t last_active_ms;  // момент последнего активного состояния IN3
    bool seen_active;         // датчик хоть раз срабатывал с момента старта
} cct_hold_t;

void hold_init(cct_hold_t *h);

// Возвращает ДЕЙСТВУЮЩЕЕ состояние IN3: пока датчик активен — true; после
// пропадания — ещё hold_ms, затем false. hold_ms = 0 — удержания нет.
// Никак не влияет на приоритеты IN1/IN2: они проверяются раньше (§6.4).
bool hold_update(cct_hold_t *h, bool in3_active, uint32_t now_ms, uint32_t hold_ms);

// Остаток удержания, мс (0 — удержание не действует) — для команды `mode`.
uint32_t hold_remaining_ms(const cct_hold_t *h, uint32_t now_ms, uint32_t hold_ms);

#ifdef __cplusplus
}
#endif
