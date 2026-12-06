// NVS-часть конфигурации (§12.1). Таблица параметров и валидация — в
// cct_params.c (чистый C, покрыт host-тестами).

#include "cct_config.h"

#include <string.h>

#include "cct_scenes.h"
#include "cct_logic.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "cfg";

#if defined(CONFIG_CCT_ROLE_HUB)
#define CCT_BUILD_ROLE CCT_ROLE_HUB
#elif defined(CONFIG_CCT_ROLE_NODE)
#define CCT_BUILD_ROLE CCT_ROLE_NODE
#else
#error "CCT role is not selected: CONFIG_CCT_ROLE_HUB / CONFIG_CCT_ROLE_NODE (main/Kconfig.projbuild)"
#endif

#define CCT_MAX_SUBSCRIBERS 4
#define CCT_CONFIG_LOCK_TIMEOUT_MS 3000

static cct_config_t s_cfg;
static bool s_dirty;
static bool s_initialised;

static SemaphoreHandle_t s_lock;  // защита NVS-операций и записи полей
static StaticSemaphore_t s_lock_buf;

typedef struct {
    config_change_cb_t cb;
    void *ctx;
} subscriber_t;

static subscriber_t s_subs[CCT_MAX_SUBSCRIBERS];
static size_t s_subs_count;

uint8_t config_build_role(void)
{
    return (uint8_t)CCT_BUILD_ROLE;
}

const char *config_role_name(uint8_t role)
{
    return (role == (uint8_t)CCT_ROLE_HUB) ? "hub" : "node";
}

static void cfg_unlock(void)
{
    if (s_lock != NULL) {
        (void)xSemaphoreGive(s_lock);
    }
}

bool config_lock(uint32_t timeout_ms)
{
    if (s_lock == NULL) {
        return true;
    }
    return xSemaphoreTake(s_lock, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void config_unlock(void)
{
    cfg_unlock();
}

static void notify_change(const char *name)
{
    for (size_t i = 0; i < s_subs_count; ++i) {
        if (s_subs[i].cb != NULL) {
            s_subs[i].cb(name, s_subs[i].ctx);
        }
    }
}

esp_err_t config_subscribe(config_change_cb_t cb, void *ctx)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_subs_count >= CCT_MAX_SUBSCRIBERS) {
        return ESP_ERR_NO_MEM;
    }
    s_subs[s_subs_count].cb = cb;
    s_subs[s_subs_count].ctx = ctx;
    ++s_subs_count;
    return ESP_OK;
}

// --- Чтение одного ключа -----------------------------------------------------

// Возвращает ESP_ERR_NVS_NOT_FOUND, если ключа нет: вызывающий оставляет
// значение по умолчанию и пишет INFO cfg: default <key>=<value> (§12.1 п.2).
// Ключ передаётся отдельно от параметра: при миграции 1.10 -> 1.11 значение
// читается по прежнему ключу, но раскладывается в поле нового (params_legacy_key).
static esp_err_t load_param_key(nvs_handle_t h, const cct_param_t *p, const char *key,
                               cct_config_t *cfg)
{
    uint8_t *base = (uint8_t *)cfg + p->offset;
    switch (p->type) {
    case CCT_P_U8: {
        uint8_t v = 0;
        const esp_err_t err = nvs_get_u8(h, key, &v);
        if (err == ESP_OK) {
            *base = v;
        }
        return err;
    }
    case CCT_P_U16: {
        uint16_t v = 0;
        const esp_err_t err = nvs_get_u16(h, key, &v);
        if (err == ESP_OK) {
            memcpy(base, &v, sizeof(v));
        }
        return err;
    }
    case CCT_P_U32: {
        uint32_t v = 0;
        const esp_err_t err = nvs_get_u32(h, key, &v);
        if (err == ESP_OK) {
            memcpy(base, &v, sizeof(v));
        }
        return err;
    }
    case CCT_P_STR: {
        size_t len = p->str_len;
        return nvs_get_str(h, key, (char *)base, &len);
    }
    case CCT_P_MAC: {
        size_t len = 6;
        return nvs_get_blob(h, key, base, &len);
    }
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

static esp_err_t load_param(nvs_handle_t h, const cct_param_t *p, cct_config_t *cfg)
{
    return load_param_key(h, p, p->key, cfg);
}

static esp_err_t store_param(nvs_handle_t h, const cct_param_t *p, const cct_config_t *cfg)
{
    const uint8_t *base = (const uint8_t *)cfg + p->offset;
    switch (p->type) {
    case CCT_P_U8:
        return nvs_set_u8(h, p->key, *base);
    case CCT_P_U16: {
        uint16_t v = 0;
        memcpy(&v, base, sizeof(v));
        return nvs_set_u16(h, p->key, v);
    }
    case CCT_P_U32: {
        uint32_t v = 0;
        memcpy(&v, base, sizeof(v));
        return nvs_set_u32(h, p->key, v);
    }
    case CCT_P_STR:
        return nvs_set_str(h, p->key, (const char *)base);
    case CCT_P_MAC:
        return nvs_set_blob(h, p->key, base, 6);
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

// --- Валидация с логированием ------------------------------------------------

static void log_fix(const char *name, void *ctx)
{
    (void)ctx;
    ESP_LOGW(TAG, "%s out of range, clamped", name);
}

static void check_key_lengths(void)
{
    size_t count = 0;
    const cct_param_t *params = params_all(&count);
    for (size_t i = 0; i < count; ++i) {
        // NVS_KEY_NAME_MAX_SIZE = 16, т.е. имя ≤ 15 символов (§12).
        if (strlen(params[i].key) > CCT_NVS_KEY_MAX) {
            ESP_LOGE(TAG, "NVS key '%s' is longer than %d chars", params[i].key, CCT_NVS_KEY_MAX);
        }
    }
}

// Сцены хранятся одним blob (§12): их состав меняется из веб-интерфейса,
// а таблица параметров статична. Версия внутри blob позволяет отличать раскладку.
#define CCT_SCENES_KEY "scenes"
// 2 — у сцены появились своё время включения и две кривые (§9.5, §9.7).
#define CCT_SCENES_BLOB_VER 2u

typedef struct {
    uint8_t ver;
    uint8_t count;
    cct_scene_cfg_t items[CCT_SCENES_MAX];
} scenes_blob_t;

// Раскладка сцены в blob'е v1 (прежний формат). Размер тот же — 48 байт, поэтому по
// длине blob'а версии не различить: раскладку различает только поле ver.
typedef struct {
    char name[CCT_SCENE_NAME_LEN];
    uint8_t warm;
    uint8_t cool;
    uint32_t hold_ms;
    uint16_t fade_out_ms;
    uint8_t priority;
    int8_t pin;
    uint8_t pin_low;
} scene_v1_t;

_Static_assert(sizeof(scene_v1_t) == sizeof(cct_scene_cfg_t),
               "v1 scene record must be the same size as the current one");

typedef struct {
    uint8_t ver;
    uint8_t count;
    scene_v1_t items[CCT_SCENES_MAX];
} scenes_blob_v1_t;

_Static_assert(sizeof(scenes_blob_v1_t) == sizeof(scenes_blob_t),
               "v1 blob must be readable into the current one");

// Возвращает true, если список был перенесён из v1 и его нужно перезаписать.
static bool load_scenes(nvs_handle_t h, cct_config_t *cfg, uint16_t default_fade_in_ms)
{
    scenes_blob_t blob;
    size_t len = sizeof(blob);
    const esp_err_t err = nvs_get_blob(h, CCT_SCENES_KEY, &blob, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        cfg->scenes.count = 0;
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "read scenes failed: %s, list is empty", esp_err_to_name(err));
        cfg->scenes.count = 0;
        return false;
    }
    if (len != sizeof(blob)) {
        ESP_LOGW(TAG, "scenes blob size %u != %u, list is empty", (unsigned)len,
                 (unsigned)sizeof(blob));
        cfg->scenes.count = 0;
        return false;
    }

    if (blob.ver == CCT_SCENES_BLOB_VER) {
        cfg->scenes.count = (blob.count <= CCT_SCENES_MAX) ? blob.count : CCT_SCENES_MAX;
        memcpy(cfg->scenes.items, blob.items, sizeof(blob.items));
        return false;
    }

    if (blob.ver == 1u) {
        // 1 → 2: сцены СОХРАНЯЮТСЯ (в отличие от миграции конфигурации 2 → 3).
        // Время включения было общим — переносим его в каждую сцену, кривые
        // ставим линейными: после обновления лента ведёт себя как до него, пока
        // пользователь сам не выберет форму перехода.
        const scenes_blob_v1_t *old = (const scenes_blob_v1_t *)&blob;
        const uint8_t count = (old->count <= CCT_SCENES_MAX) ? old->count : CCT_SCENES_MAX;
        memset(&cfg->scenes, 0, sizeof(cfg->scenes));
        cfg->scenes.count = count;
        for (int i = 0; i < (int)count; ++i) {
            const scene_v1_t *o = &old->items[i];
            cct_scene_cfg_t *n = &cfg->scenes.items[i];
            memcpy(n->name, o->name, sizeof(n->name));
            n->warm = o->warm;
            n->cool = o->cool;
            n->hold_ms = o->hold_ms;
            n->fade_out_ms = o->fade_out_ms;
            n->fade_in_ms = default_fade_in_ms;
            n->priority = o->priority;
            n->pin = o->pin;
            n->pin_low = o->pin_low;
            n->curve_in = (uint8_t)CCT_CURVE_LINEAR;
            n->curve_out = (uint8_t)CCT_CURVE_LINEAR;
        }
        ESP_LOGW(TAG, "migrate scenes 1 -> 2: %u scene(s) kept, fade_in=%ums",
                 (unsigned)count, (unsigned)default_fade_in_ms);
        return true;
    }

    ESP_LOGW(TAG, "scenes blob version %u is unknown, list is empty", (unsigned)blob.ver);
    cfg->scenes.count = 0;
    return false;
}

static esp_err_t store_scenes(nvs_handle_t h, const cct_config_t *cfg)
{
    scenes_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.ver = CCT_SCENES_BLOB_VER;
    blob.count = cfg->scenes.count;
    memcpy(blob.items, cfg->scenes.items, sizeof(blob.items));
    return nvs_set_blob(h, CCT_SCENES_KEY, &blob, sizeof(blob));
}

esp_err_t config_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    }
    // s_subs_count здесь НЕ сбрасывается: config_init() вызывается и из
    // config_reload(), а подписка делается один раз в app_main. Сброс приводил бы
    // к тому, что после `cfg reload` не остаётся ни одного подписчика и все
    // последующие `cfg set` перестают применять изменения (фильтр, PWM, пиры).
    params_defaults(&s_cfg, config_build_role());
    check_key_lengths();

    nvs_handle_t h;
    esp_err_t err = nvs_open(CCT_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s, using factory defaults", esp_err_to_name(err));
        s_initialised = true;
        s_dirty = true;
        return ESP_OK;  // работа продолжается на умолчаниях (§12.1 п.4)
    }

    size_t count = 0;
    const cct_param_t *params = params_all(&count);
    char vals[48];
    for (size_t i = 0; i < count; ++i) {
        const cct_param_t *p = &params[i];
        const esp_err_t r = load_param(h, p, &s_cfg);
        if (r == ESP_ERR_NVS_NOT_FOUND) {
            // §12.1 п.5: ключ переименован в 1.11 (Master/Slave ->
            // Hub/Node) — значение берём по старому ключу и сохраняем ниже под
            // новым. Старый ключ остаётся в NVS неиспользованным: удалять его
            // незачем, повторное чтение безопасно и даёт ту же величину.
            const char *old = params_legacy_key(p->name);
            if (old != NULL && load_param_key(h, p, old, &s_cfg) == ESP_OK) {
                ESP_LOGW(TAG, "migrate NVS key %s -> %s", old, p->key);
                s_dirty = true;
            } else {
                // §12.1 п.2: ключа нет — остаётся умолчание.
                ESP_LOGI(TAG, "default %s=%s", p->name,
                         params_get(p, &s_cfg, vals, sizeof(vals)));
            }
        } else if (r != ESP_OK) {
            ESP_LOGW(TAG, "read %s failed: %s, keeping default", p->name, esp_err_to_name(r));
        }
    }

    // §12.1 п.5: версия конфигурации. 2 → 3 — сцены переехали в список, старые
    // настройки сцен не переносятся (§12). Остальные
    // поля сохраняются: ключи не менялись.
    if (s_cfg.config_version == 2 && CCT_CONFIG_VERSION == 3) {
        s_cfg.scenes.count = 0;
        memset(&s_cfg.scenes.items, 0, sizeof(s_cfg.scenes.items));
        s_cfg.config_version = CCT_CONFIG_VERSION;
        s_dirty = true;
        ESP_LOGW(TAG, "migrate 2 -> 3: scenes are cleared, create them again");
    } else if (s_cfg.config_version != CCT_CONFIG_VERSION) {
        ESP_LOGW(TAG, "config_version %u != %u, resetting to defaults",
                 (unsigned)s_cfg.config_version, (unsigned)CCT_CONFIG_VERSION);
        params_defaults(&s_cfg, config_build_role());
        s_dirty = true;
    } else if (load_scenes(h, &s_cfg, s_cfg.fade.in_ms)) {
        // Blob сцен перенесён из v1: раскладка в RAM уже новая, NVS — ещё старая.
        s_dirty = true;
    }

    // §12 примечание 1: роль из сборки побеждает, NVS-значение — только диагностика.
    if (s_cfg.device_role != config_build_role()) {
        ESP_LOGW(TAG, "role mismatch (nvs=%u, build=%u), using build", (unsigned)s_cfg.device_role,
                 (unsigned)config_build_role());
        s_cfg.device_role = config_build_role();
        s_dirty = true;
    }

    // Node мог сохранить id 1 от старой прошивки. С ним он отбрасывает
    // команды Hub (src_id = 1) как собственное эхо — исправляем при старте.
    if (s_cfg.device_role == CCT_ROLE_NODE && s_cfg.device_id == 1u) {
        ESP_LOGW(TAG, "node device_id 1 is reserved for hub, using 2");
        s_cfg.device_id = 2u;
        s_dirty = true;
    }

    if (params_validate(&s_cfg, log_fix, NULL) > 0) {
        s_dirty = true;
    }

    if (s_dirty) {
        // Приведение к допустимым значениям фиксируем сразу: иначе расхождение
        // RAM ↔ NVS будет воспроизводиться при каждом старте.
        const esp_err_t w = config_save();
        if (w != ESP_OK) {
            ESP_LOGW(TAG, "initial save failed: %s", esp_err_to_name(w));
        }
    }

    nvs_close(h);
    s_initialised = true;
    ESP_LOGI(TAG, "loaded: role=%s id=%u pwm=%luHz/%ubit gamma=%u shift=%u ms",
             config_role_name(config_build_role()), (unsigned)s_cfg.device_id,
             (unsigned long)s_cfg.pwm_frequency, (unsigned)s_cfg.pwm_resolution,
             (unsigned)s_cfg.gamma_on, (unsigned)s_cfg.fade.shift_ms);
    ESP_LOGI(TAG, "scenes: %u", (unsigned)s_cfg.scenes.count);
    for (int i = 0; i < (int)s_cfg.scenes.count; ++i) {
        const cct_scene_cfg_t *sc = &s_cfg.scenes.items[i];
        ESP_LOGI(TAG, "  %d: '%s' prio=%u %u/%u pin=%d low=%u hold=%lums in=%ums/%u out=%ums/%u",
                 i + 1, sc->name, (unsigned)sc->priority, (unsigned)sc->warm, (unsigned)sc->cool,
                 (int)sc->pin, (unsigned)sc->pin_low, (unsigned long)sc->hold_ms,
                 (unsigned)sc->fade_in_ms, (unsigned)sc->curve_in, (unsigned)sc->fade_out_ms,
                 (unsigned)sc->curve_out);
    }
    return ESP_OK;
}

const cct_config_t *config_get(void)
{
    return &s_cfg;
}

bool config_dirty(void)
{
    return s_dirty;
}

// Запись RAM → NVS. Вызывается под уже взятым config_lock(): и config_save(), и
// правка сцен держат мьютекс, а config_save_locked() его повторно не берёт.
static esp_err_t config_save_locked(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CCT_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    size_t count = 0;
    const cct_param_t *params = params_all(&count);
    for (size_t i = 0; i < count; ++i) {
        err = store_param(h, &params[i], &s_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "write %s failed: %s", params[i].name, esp_err_to_name(err));
            break;
        }
    }
    if (err == ESP_OK) {
        err = store_scenes(h, &s_cfg);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    if (err == ESP_ERR_NVS_NO_FREE_PAGES) {
        // §12.1 п.4: переформатирование namespace и сообщение о заводских настройках.
        ESP_LOGE(TAG, "NVS is full, erasing namespace %s: factory settings will be used",
                 CCT_NVS_NAMESPACE);
        (void)nvs_erase_all(h);
        (void)nvs_commit(h);
    }
    nvs_close(h);

    if (err == ESP_OK) {
        s_dirty = false;
        ESP_LOGI(TAG, "saved");
    } else {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t config_save(void)
{
    if (!config_lock(CCT_CONFIG_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = config_save_locked();
    config_unlock();
    return err;
}

esp_err_t config_scene_save(int index, const cct_scene_cfg_t *scene, bool take_pin, int *busy,
                            int *freed, int *out_index)
{
    if (busy != NULL) {
        *busy = 0;
    }
    if (freed != NULL) {
        *freed = 0;
    }
    if (out_index != NULL) {
        *out_index = 0;
    }
    if (scene == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!config_lock(CCT_CONFIG_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }

    cct_scene_cfg_t item = *scene;
    esp_err_t err = ESP_OK;
    const bool create = (index == 0);
    const int count = (int)s_cfg.scenes.count;
    int saved = 0;
    int lost = 0;

    if (!create && (index < 1 || index > count)) {
        err = ESP_ERR_INVALID_ARG;
    }
    // Пин либо из списка пинов, либо «только с пульта» (§7.2).
    if (err == ESP_OK && item.pin != CCT_PIN_NONE && cct_pin_channel((int)item.pin) < 0) {
        err = ESP_ERR_INVALID_ARG;
    }
    // Занятый пин: без подтверждения — отказ с номером владелицы, с ним — перенос.
    // Свой собственный пин занятым не считается: иначе повторное сохранение
    // формы без изменений падало бы с «занято».
    if (err == ESP_OK && item.pin != CCT_PIN_NONE) {
        const int owner = scenes_by_pin(&s_cfg.scenes, item.pin);
        const bool own = !create && owner == index;
        if (owner != 0 && !own && !take_pin) {
            if (busy != NULL) {
                *busy = owner;
            }
            err = ESP_ERR_INVALID_STATE;
        }
    }
    if (err == ESP_OK) {
        // Приоритет владелицы пина запоминаем до вставки: и добавление, и
        // сортировка сдвигают индексы, а приоритет — нет. По нему и вернём
        // номер сцены, которая осталась без входа. Своя же сцена владелицей не
        // считается: иначе повторное сохранение сообщало бы «пин забран у себя».
        const int holder = (item.pin == CCT_PIN_NONE) ? 0 : scenes_by_pin(&s_cfg.scenes, item.pin);
        const int foreign = (holder == index) ? 0 : holder;
        const uint8_t holder_prio =
            (foreign != 0) ? s_cfg.scenes.items[foreign - 1].priority : 0u;
        if (create) {
            // У создания ещё нет своей записи в списке — сначала отпускаем пин
            // у владелицы, потом добавляем сцену (scenes_add проверит свободу).
            if (foreign != 0) {
                (void)scenes_release_pin(&s_cfg.scenes, item.pin);
            }
            saved = scenes_add(&s_cfg.scenes, &item);
            if (saved == 0) {
                err = ESP_ERR_NO_MEM;
            }
        } else {
            s_cfg.scenes.items[index - 1] = item;
            saved = index;
            // Правка: перенос делает scenes_take_pin() — ставит пин нашей сцене
            // и обнуляет у прежней владелицы.
            if (foreign != 0) {
                (void)scenes_take_pin(&s_cfg.scenes, index, item.pin);
            }
        }
        if (err == ESP_OK) {
            (void)scenes_validate(&s_cfg.scenes);
            const uint8_t prio = s_cfg.scenes.items[saved - 1].priority;
            scenes_sort(&s_cfg.scenes);
            if (holder_prio != 0u) {
                lost = scenes_by_prio(&s_cfg.scenes, holder_prio);
            }
            const int dark_idx = scenes_by_prio(&s_cfg.scenes, prio);
            const bool dark = (dark_idx >= 1) && logic_scene_is_dark(dark_idx, &s_cfg.scenes);
            if (dark) {
                ESP_LOGW(TAG, "scene %d is dark", dark_idx);
            }
            s_dirty = true;
            err = config_save_locked();
        }
    }
    config_unlock();

    if (err == ESP_OK) {
        if (lost != 0) {
            // Переназначение пина: важно для разбора «почему сцена перестала
            // включаться по входу» (§18 п.9).
            ESP_LOGW(TAG, "scene %d took GPIO%d from scene %d", saved, (int)item.pin, lost);
        }
        if (freed != NULL) {
            *freed = lost;
        }
        if (out_index != NULL) {
            *out_index = saved;
        }
        notify_change("scenes");
    }
    return err;
}

esp_err_t config_scene_add(const cct_scene_cfg_t *scene, int *new_index)
{
    return config_scene_save(0, scene, false, NULL, NULL, new_index);
}

esp_err_t config_scene_update(int index, const cct_scene_cfg_t *scene)
{
    return config_scene_save(index, scene, false, NULL, NULL, NULL);
}

esp_err_t config_scene_del(int index)
{
    if (!config_lock(CCT_CONFIG_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ESP_OK;
    if (!scenes_del(&s_cfg.scenes, index)) {
        err = ESP_ERR_INVALID_ARG;
    } else {
        s_dirty = true;
        err = config_save_locked();
    }
    config_unlock();

    if (err == ESP_OK) {
        notify_change("scenes");
    }
    return err;
}

esp_err_t config_reload(void)
{
    // Повторная инициализация из NVS отбрасывает несохранённые изменения —
    // именно это и требуется от `cfg reload`.
    const esp_err_t err = config_init();
    if (err == ESP_OK) {
        notify_change(NULL);
    }
    return err;
}

esp_err_t config_reset_all(void)
{
    params_defaults(&s_cfg, config_build_role());
    s_dirty = true;
    const esp_err_t err = config_save();
    notify_change(NULL);
    return err;
}

esp_err_t config_set(const char *name, const char *value, const cct_param_t **applied)
{
    if (applied != NULL) {
        *applied = NULL;
    }
    const cct_param_t *p = params_find(name);
    if (p == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    // Пишем под мьютексом: CLI и OTA не должны пересекаться (§16.4 п.6).
    if (!config_lock(CCT_CONFIG_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    const cct_param_result_t r = params_set(p, value, &s_cfg);
    if (r == CCT_PARAM_OK) {
        // Связанные параметры (connection_timeout_ms ⟂ heartbeat_interval_ms)
        // проверяются и при изменении на лету, а не только при старте: иначе
        // `cfg set heartbeat_interval_ms 4000` оставлял бы Node без связи.
        (void)params_validate(&s_cfg, log_fix, NULL);
    }
    config_unlock();
    if (r != CCT_PARAM_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    s_dirty = true;
    if (applied != NULL) {
        *applied = p;
    }
    notify_change(p->name);
    return ESP_OK;
}

bool config_initialised(void)
{
    return s_initialised;
}

int config_revalidate(void)
{
    if (!config_lock(CCT_CONFIG_LOCK_TIMEOUT_MS)) {
        return 0;
    }
    const int fixes = params_validate(&s_cfg, log_fix, NULL);
    config_unlock();
    if (fixes > 0) {
        s_dirty = true;
        notify_change(NULL);
    }
    return fixes;
}
