// Список сцен: проверка, сортировка по приоритету, добавление и удаление.
// Чистый C — покрыт host-тестами (§7).

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

// Проверка и приведение списка к допустимому виду: count ≤ CCT_SCENES_MAX,
// приоритеты 1…CCT_SCENES_PRIO_MAX и уникальны, пины из списка и не повторяются,
// уровни/удержание/гашение в границах, имена завершены нулём. Возвращает число
// исправлений (0 — список уже корректен).
int scenes_validate(cct_scenes_t *scenes);

// Сортировка по убыванию приоритета; при равных — исходный порядок (стабильная).
void scenes_sort(cct_scenes_t *scenes);

// Индекс сцены (1…count), которой принадлежит пин; 0 — никому.
int scenes_by_pin(const cct_scenes_t *scenes, int8_t pin);

// Индекс сцены (1…count) с заданным приоритетом; 0 — такой сцены нет.
int scenes_by_prio(const cct_scenes_t *scenes, uint8_t priority);

// Свободен ли пин для сцены except (0 — проверить без исключения).
// CCT_PIN_NONE («без пина») пином не является и владельца не имеет — всегда
// свободен: сцен без входа может быть сколько угодно (§7.2).
bool scenes_pin_free(const cct_scenes_t *scenes, int8_t pin, int except);

// Забрать пин у сцены, которой он принадлежит (§7.2): та остаётся без
// входа — «только с пульта». Возвращает номер сцены, потерявшей пин (0 — пин был
// свободен). Нужно для переназначения с подтверждением: контроллер не запрещает
// занять пин, а переносит его, чтобы в интерфейсе не было «не сохранилось».
int scenes_release_pin(cct_scenes_t *scenes, int8_t pin);

// Передать пин сцене index (1…count), освободив его у прежней владелицы.
// Возвращает номер сцены, потерявшей пин (0 — пин был свободен или аргументы
// неверны). Проверка допустимости пина — на стороне вызывающего.
int scenes_take_pin(cct_scenes_t *scenes, int index, int8_t pin);

// Первый свободный приоритет 1…MAX, кроме сцены except; 0 — свободных нет.
int scenes_prio_free(const cct_scenes_t *scenes, int except);

// Добавить сцену. Пин и приоритет при необходимости заменяются свободными.
// Возвращает индекс новой сцены (1…count) или 0, если список полон.
int scenes_add(cct_scenes_t *scenes, const cct_scene_cfg_t *scene);

// Удалить сцену по индексу 1…count. Возвращает false, если индекса нет.
bool scenes_del(cct_scenes_t *scenes, int index);

// Индекс канала входа для сцены (0…CCT_INPUT_COUNT-1) или -1.
static inline int scenes_channel(const cct_scene_cfg_t *scene)
{
    return (scene == NULL) ? -1 : cct_pin_channel((int)scene->pin);
}

#ifdef __cplusplus
}
#endif
