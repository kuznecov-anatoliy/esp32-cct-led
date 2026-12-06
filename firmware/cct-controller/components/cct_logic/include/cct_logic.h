// Выбор сцены по приоритету и длительности перехода (§7, §9.5).

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

// Какая сцена должна гореть: 0 — OFF, 1…count — сцена.
//
// active[] — состояние входов после фильтра и удержания, по каналам
// (cct_input_pins). off_forced — принудительное гашение: пока оно включено,
// возвращается 0. manual — ручная сцена (1…count) или 0. Побеждает сцена с
// наибольшим приоритетом; список отсортирован, поэтому достаточно первой
// активной сцены с пином.
//
// manual_override — нажатие на «Пульте» только что применили: выбор
// человека сильнее входов, сцена горит независимо от их состояния и приоритета
// (§7.1). Держится до изменения сигнала на пине, после чего снова действует
// приоритет, а ручная сцена остаётся защёлкнутой. OFF сильнее и этого.
int logic_pick(const cct_scenes_t *scenes, const bool active[CCT_INPUT_COUNT], bool off_forced,
               int manual, bool manual_override);

// Длительность перехода from → to по §9.5: 0 — OFF, 1…count — сцены.
// OFF → сцена берёт fade_in_ms сцены-цели, сцена → OFF — fade_out_ms сцены-
// источника, сцена → сцена — общий fade_shift_ms.
uint32_t logic_fade_ms(int from, int to, const cct_fade_times_t *times,
                       const cct_scenes_t *scenes);

// Кривые перехода по направлению канала (§9.7): растущий канал идёт по
// curve_up, гасящий — по curve_down. Нужны в момент публикации цели: дальше
// fade_task не знает, из какой сцены пришли.
void logic_transition_curves(int from, int to, const cct_scenes_t *scenes, uint8_t *curve_up,
                             uint8_t *curve_down);

// Целевые уровни сцены, проценты. Для OFF и неверного индекса — нули.
void logic_scene_levels(int scene, const cct_scenes_t *scenes, uint8_t *warm_pct,
                        uint8_t *cool_pct);

// Сцена полностью погашена (оба канала 0) — для WARN cfg.
bool logic_scene_is_dark(int scene, const cct_scenes_t *scenes);

#ifdef __cplusplus
}
#endif
