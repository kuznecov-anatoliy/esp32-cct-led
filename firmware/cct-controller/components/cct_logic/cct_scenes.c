// Список сцен: проверка, сортировка, добавление/удаление (§7).

#include "cct_scenes.h"

#include <string.h>

const uint8_t cct_input_pins[CCT_INPUT_COUNT] = {16u, 17u, 0u, 1u, 2u, 3u};

static void sanitize_scene(cct_scene_cfg_t *s)
{
    // Имя обязано быть строкой: после чтения битого blob нуля может не быть.
    bool terminated = false;
    for (size_t i = 0; i < sizeof(s->name); ++i) {
        if (s->name[i] == '\0') {
            terminated = true;
            break;
        }
    }
    if (!terminated) {
        s->name[sizeof(s->name) - 1] = '\0';
    }

    if (s->warm > CCT_LEVEL_PCT_MAX) {
        s->warm = CCT_LEVEL_PCT_MAX;
    }
    if (s->cool > CCT_LEVEL_PCT_MAX) {
        s->cool = CCT_LEVEL_PCT_MAX;
    }
    if (s->hold_ms > CCT_HOLD_MS_MAX) {
        s->hold_ms = CCT_HOLD_MS_MAX;
    }
    if (s->fade_out_ms > CCT_FADE_MS_MAX) {
        s->fade_out_ms = CCT_FADE_MS_MAX;
    }
    if (s->fade_in_ms > CCT_FADE_MS_MAX) {
        s->fade_in_ms = CCT_FADE_MS_MAX;
    }
    // Кривая вне списка — линейная: номер мог прийти из старой формы, из CLI или
    // из битого blob'а, а падать из-за формы перехода незачем (§9.7).
    if (s->curve_in >= CCT_CURVE_COUNT) {
        s->curve_in = (uint8_t)CCT_CURVE_LINEAR;
    }
    if (s->curve_out >= CCT_CURVE_COUNT) {
        s->curve_out = (uint8_t)CCT_CURVE_LINEAR;
    }
    if (s->priority < 1u) {
        s->priority = 1u;
    }
    if (s->priority > CCT_SCENES_PRIO_MAX) {
        s->priority = CCT_SCENES_PRIO_MAX;
    }
    if (s->pin_low > 1u) {
        s->pin_low = 1u;
    }
}

static bool prio_used(const cct_scenes_t *s, uint8_t prio, int upto)
{
    for (int i = 0; i < upto; ++i) {
        if (s->items[i].priority == prio) {
            return true;
        }
    }
    return false;
}

int scenes_prio_free(const cct_scenes_t *s, int except)
{
    if (s == NULL) {
        return 1;
    }
    for (int prio = 1; prio <= CCT_SCENES_PRIO_MAX; ++prio) {
        bool used = false;
        for (int i = 0; i < (int)s->count; ++i) {
            if (i == except - 1) {
                continue;
            }
            if (s->items[i].priority == (uint8_t)prio) {
                used = true;
                break;
            }
        }
        if (!used) {
            return prio;
        }
    }
    return 0;
}

int scenes_validate(cct_scenes_t *s)
{
    if (s == NULL) {
        return 0;
    }
    int fixes = 0;
    if (s->count > CCT_SCENES_MAX) {
        s->count = CCT_SCENES_MAX;
        ++fixes;
    }
    for (int i = 0; i < (int)s->count; ++i) {
        cct_scene_cfg_t before = s->items[i];
        sanitize_scene(&s->items[i]);

        // Приоритеты уникальны: при совпадении берём первый свободный.
        if (prio_used(s, s->items[i].priority, i)) {
            for (int p = 1; p <= CCT_SCENES_PRIO_MAX; ++p) {
                if (!prio_used(s, (uint8_t)p, i)) {
                    s->items[i].priority = (uint8_t)p;
                    break;
                }
            }
        }

        // Пин либо из списка, либо «только с пульта»; повтор не допускается.
        if (s->items[i].pin != CCT_PIN_NONE) {
            const bool valid = cct_pin_channel((int)s->items[i].pin) >= 0;
            bool dup = false;
            for (int j = 0; j < i; ++j) {
                if (s->items[j].pin == s->items[i].pin) {
                    dup = true;
                    break;
                }
            }
            if (!valid || dup) {
                s->items[i].pin = CCT_PIN_NONE;
            }
        }

        if (memcmp(&before, &s->items[i], sizeof(before)) != 0) {
            ++fixes;
        }
    }
    return fixes;
}

void scenes_sort(cct_scenes_t *s)
{
    if (s == NULL) {
        return;
    }
    for (int i = 1; i < (int)s->count; ++i) {
        const cct_scene_cfg_t key = s->items[i];
        int j = i - 1;
        while (j >= 0 && s->items[j].priority < key.priority) {
            s->items[j + 1] = s->items[j];
            --j;
        }
        s->items[j + 1] = key;
    }
}

int scenes_by_pin(const cct_scenes_t *s, int8_t pin)
{
    if (s == NULL || pin == CCT_PIN_NONE) {
        return 0;
    }
    for (int i = 0; i < (int)s->count; ++i) {
        if (s->items[i].pin == pin) {
            return i + 1;
        }
    }
    return 0;
}

int scenes_by_prio(const cct_scenes_t *s, uint8_t priority)
{
    if (s == NULL || priority == 0u) {
        return 0;
    }
    for (int i = 0; i < (int)s->count; ++i) {
        if (s->items[i].priority == priority) {
            return i + 1;
        }
    }
    return 0;
}

bool scenes_pin_free(const cct_scenes_t *s, int8_t pin, int except)
{
    if (s == NULL) {
        return false;
    }
    // «Без пина» (-1) — не пин и владельца не имеет: сцен без входа может быть
    // сколько угодно (§7.2), поэтому для -1 ответ всегда «свободен». Проверка
    // тут, а не в вызывающих: иначе следующий вызов забудет про исключение и
    // откажется добавлять вторую ручную сцену.
    if (pin == CCT_PIN_NONE) {
        return true;
    }
    for (int i = 0; i < (int)s->count; ++i) {
        if (i == except - 1) {
            continue;
        }
        if (s->items[i].pin == pin) {
            return false;
        }
    }
    return true;
}

int scenes_release_pin(cct_scenes_t *s, int8_t pin)
{
    if (s == NULL || pin == CCT_PIN_NONE) {
        return 0;
    }
    for (int i = 0; i < (int)s->count; ++i) {
        if (s->items[i].pin == pin) {
            s->items[i].pin = CCT_PIN_NONE;
            return i + 1;
        }
    }
    return 0;
}

int scenes_take_pin(cct_scenes_t *s, int index, int8_t pin)
{
    if (s == NULL || pin == CCT_PIN_NONE || index < 1 || index > (int)s->count) {
        return 0;
    }
    // Свою же сцену не «освобождаем»: иначе вызов со сменой пина сбрасывал бы
    // пин у самой цели и возвращал её номер как потерявшую.
    const int owner = scenes_by_pin(s, pin);
    int freed = 0;
    if (owner != 0 && owner != index) {
        s->items[owner - 1].pin = CCT_PIN_NONE;
        freed = owner;
    }
    s->items[index - 1].pin = pin;
    return freed;
}

int scenes_add(cct_scenes_t *s, const cct_scene_cfg_t *scene)
{
    if (s == NULL || scene == NULL || s->count >= CCT_SCENES_MAX) {
        return 0;
    }
    cct_scene_cfg_t item = *scene;
    sanitize_scene(&item);

    if (item.pin != CCT_PIN_NONE && !scenes_pin_free(s, item.pin, 0)) {
        item.pin = CCT_PIN_NONE;
    }
    for (int i = 0; i < (int)s->count; ++i) {
        if (s->items[i].priority == item.priority) {
            const int free_prio = scenes_prio_free(s, 0);
            item.priority = (free_prio > 0) ? (uint8_t)free_prio : item.priority;
            break;
        }
    }

    s->items[s->count++] = item;
    scenes_sort(s);

    // После сортировки индекс сцены мог измениться; приоритет уникален, по нему
    // и находим добавленную.
    for (int i = 0; i < (int)s->count; ++i) {
        if (s->items[i].priority == item.priority) {
            return i + 1;
        }
    }
    return 0;
}

bool scenes_del(cct_scenes_t *s, int index)
{
    if (s == NULL || index < 1 || index > (int)s->count) {
        return false;
    }
    for (int i = index; i < (int)s->count; ++i) {
        s->items[i - 1] = s->items[i];
    }
    --s->count;
    memset(&s->items[s->count], 0, sizeof(s->items[0]));
    return true;
}
