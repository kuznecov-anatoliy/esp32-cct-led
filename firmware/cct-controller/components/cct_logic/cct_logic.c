// Приоритеты сцен и выбор длительности перехода (§7, §9.5).

#include "cct_logic.h"

#include "cct_scenes.h"

int logic_pick(const cct_scenes_t *scenes, const bool active[CCT_INPUT_COUNT], bool off_forced,
               int manual, bool manual_override)
{
    if (off_forced || scenes == NULL || scenes->count == 0u || active == NULL) {
        return CCT_SCENE_OFF;
    }

    // Нажатие на «Пульте» — команда человека, а не ещё один вход: пока оно свежее
    // (пин не менялся), горит выбранная сцена независимо от приоритетов и от
    // того, есть у неё пин или нет (§7.1). Приоритет вернётся сам, как
    // только изменится сигнал на любом пине.
    if (manual_override && manual >= 1 && manual <= (int)scenes->count) {
        return manual;
    }

    // Список отсортирован по убыванию приоритета, поэтому первая активная сцена
    // с пином — старшая из активных.
    int best = CCT_SCENE_OFF;
    for (int i = 0; i < (int)scenes->count; ++i) {
        const int ch = scenes_channel(&scenes->items[i]);
        if (ch >= 0 && active[ch]) {
            best = i + 1;
            break;
        }
    }

    if (manual < 1 || manual > (int)scenes->count) {
        return best;
    }
    if (best == CCT_SCENE_OFF) {
        return manual;
    }
    return (scenes->items[manual - 1].priority > scenes->items[best - 1].priority) ? manual : best;
}

static bool scene_valid(int idx, const cct_scenes_t *scenes)
{
    return scenes != NULL && idx >= 1 && idx <= (int)scenes->count;
}

uint32_t logic_fade_ms(int from, int to, const cct_fade_times_t *times,
                       const cct_scenes_t *scenes)
{
    if (times == NULL) {
        return 0;
    }
    if (from == to) {
        return 0;  // ничего не меняется — перезапуска перехода нет (§9.3 п.9)
    }
    if (from == CCT_SCENE_OFF) {
        // §9.5: нарастание принадлежит сцене, которую зажигаем.
        return scene_valid(to, scenes) ? scenes->items[to - 1].fade_in_ms : 0;
    }
    if (to == CCT_SCENE_OFF) {
        // §9.5: у каждой сцены своё время гашения.
        return scene_valid(from, scenes) ? scenes->items[from - 1].fade_out_ms : 0;
    }
    return times->shift_ms;
}

static uint8_t curve_of(int scene, const cct_scenes_t *scenes, bool rise)
{
    if (!scene_valid(scene, scenes)) {
        return (uint8_t)CCT_CURVE_LINEAR;
    }
    const cct_scene_cfg_t *s = &scenes->items[scene - 1];
    const uint8_t c = rise ? s->curve_in : s->curve_out;
    return (c < CCT_CURVE_COUNT) ? c : (uint8_t)CCT_CURVE_LINEAR;
}

void logic_transition_curves(int from, int to, const cct_scenes_t *scenes, uint8_t *curve_up,
                             uint8_t *curve_down)
{
    uint8_t up = (uint8_t)CCT_CURVE_LINEAR;
    uint8_t down = (uint8_t)CCT_CURVE_LINEAR;

    if (from == to) {
        // Изменились только уровни внутри одной сцены: растёт по её нарастанию,
        // гаснет по её гашению.
        up = curve_of(to, scenes, true);
        down = curve_of(to, scenes, false);
    } else if (from == CCT_SCENE_OFF) {
        up = curve_of(to, scenes, true);
        down = up;
    } else if (to == CCT_SCENE_OFF) {
        up = curve_of(from, scenes, false);
        down = up;
    } else {
        // Сцена → сцена (§9.5): входим в целевую — её кривая нарастания,
        // уходим из исходной — её кривая гашения. Время при этом общее.
        up = curve_of(to, scenes, true);
        down = curve_of(from, scenes, false);
    }

    if (curve_up != NULL) {
        *curve_up = up;
    }
    if (curve_down != NULL) {
        *curve_down = down;
    }
}

void logic_scene_levels(int scene, const cct_scenes_t *scenes, uint8_t *warm_pct,
                        uint8_t *cool_pct)
{
    uint8_t w = 0;
    uint8_t c = 0;
    if (scenes != NULL && scene >= 1 && scene <= (int)scenes->count) {
        w = scenes->items[scene - 1].warm;
        c = scenes->items[scene - 1].cool;
    }
    if (warm_pct != NULL) {
        *warm_pct = w;
    }
    if (cool_pct != NULL) {
        *cool_pct = c;
    }
}

bool logic_scene_is_dark(int scene, const cct_scenes_t *scenes)
{
    uint8_t w = 0;
    uint8_t c = 0;
    logic_scene_levels(scene, scenes, &w, &c);
    return (w == 0u) && (c == 0u);
}
