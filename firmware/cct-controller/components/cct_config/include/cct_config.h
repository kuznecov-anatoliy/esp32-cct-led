// Конфигурация в NVS (§12, §12.1). Чтение при старте целиком в RAM,
// запись — только по команде `cfg save` (§12.1 п.7: запрет записи на каждом тике).

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "cct_common.h"
#include "cct_params.h"

#ifdef __cplusplus
extern "C" {
#endif

// Роль из сборки — единственный источник истины (§12, примечание 1).
uint8_t config_build_role(void);
const char *config_role_name(uint8_t role);

// Шаг 2 §14.1: чтение NVS, валидация, заполнение RAM-структуры (≤ 100 мс).
// При отсутствии ключей применяются умолчания, при выходе за диапазон —
// клампинг с WARN.
esp_err_t config_init(void);

// Текущая конфигурация. Структура живёт всё время работы; поля читаются
// задачами напрямую (все — выровненные скаляры, запись возможна только из
// cli_task через config_set/params API).
const cct_config_t *config_get(void);

// RAM → NVS одним коммитом (§12.1 п.4).
esp_err_t config_save(void);

// NVS → RAM (команда `cfg reload`).
esp_err_t config_reload(void);

// Сброс к заводским значениям (§12.1 п.6). Сохраняет в NVS.
esp_err_t config_reset_all(void);

bool config_dirty(void);

// Была ли конфигурация инициализирована (нужно CLI для `cfg show` до config_init).
bool config_initialised(void);

// Прогнать валидацию §12 по текущей RAM-копии ещё раз. Нужна после групповой
// записи (веб-интерфейс): связанные параметры проверяются по итоговому набору, а
// не по промежуточному состоянию. Возвращает число исправлений.
int config_revalidate(void);

// Изменение одного параметра по имени (команда `cfg set`). Возвращает
// ESP_ERR_NOT_FOUND для неизвестного имени и ESP_ERR_INVALID_ARG для мусора.
// Изменение применяется в RAM сразу (без cfg save) — §13.2 п.2.
esp_err_t config_set(const char *name, const char *value, const cct_param_t **applied);

// Правка списка сцен из веб-интерфейса и CLI. Изменения сразу пишутся в NVS:
// список сцен — не «черновик параметров», а результат действия пользователя.
// index — 1…count (как в cct_scenes); при добавлении возвращается новый индекс.
esp_err_t config_scene_add(const cct_scene_cfg_t *scene, int *new_index);
esp_err_t config_scene_update(int index, const cct_scene_cfg_t *scene);
esp_err_t config_scene_del(int index);

// Сохранение сцены с переназначением пина (§7.2): index = 0 — создать,
// иначе изменить. Если пин занят другой сценой, то
//   take_pin = false → ESP_ERR_INVALID_STATE, *busy = номер сцены-владелицы;
//   take_pin = true  → пин забирается у неё, она остаётся без входа;
// *freed — номер сцены, потерявшей пин (0, если пин был свободен);
// *out_index — номер сохранённой сцены. Любой из указателей может быть NULL.
esp_err_t config_scene_save(int index, const cct_scene_cfg_t *scene, bool take_pin, int *busy,
                            int *freed, int *out_index);

// Подписка на изменение параметров. Обработчик вызывается синхронно в задаче,
// которая изменила параметр, поэтому он обязан быть быстрым и не блокирующим.
// Используется app_main, чтобы пометить необходимость переинициализации.
typedef void (*config_change_cb_t)(const char *name, void *ctx);
esp_err_t config_subscribe(config_change_cb_t cb, void *ctx);

// Мьютекс «cfg save ⟂ приём образа» (§16.4 п.6). Блокирует не дольше timeout_ms.
bool config_lock(uint32_t timeout_ms);
void config_unlock(void);

#ifdef __cplusplus
}
#endif
