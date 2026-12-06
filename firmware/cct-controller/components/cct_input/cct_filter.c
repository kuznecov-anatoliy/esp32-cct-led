// Скользящее окно, плотность, гистерезис и подтверждение (§6.2, §6.3).

#include "cct_filter.h"

#include <string.h>

void filter_init(cct_filter_t *f, uint16_t window_ms, uint8_t density_pct, uint16_t confirm_ms)
{
    if (f == NULL) {
        return;
    }
    memset(f, 0, sizeof(*f));

    uint32_t win = (uint32_t)window_ms / CCT_INPUT_TICK_MS;
    if (win < 1u) {
        win = 1u;
    }
    if (win > CCT_FILTER_MAX_SAMPLES) {
        win = CCT_FILTER_MAX_SAMPLES;
    }
    f->window = (uint16_t)win;

    if (density_pct < CCT_DENSITY_MIN_PCT) {
        density_pct = CCT_DENSITY_MIN_PCT;
    }
    if (density_pct > CCT_DENSITY_MAX_PCT) {
        density_pct = CCT_DENSITY_MAX_PCT;
    }
    f->density_pct = density_pct;

    uint32_t need = (uint32_t)confirm_ms / CCT_INPUT_TICK_MS;
    if (need < 1u) {
        need = 1u;
    }
    f->confirm_need = (uint16_t)((need > 0xFFFFu) ? 0xFFFFu : need);

    f->head = 0;
    f->active = 0;
    f->confirm_cnt = 0;
    f->candidate = false;
    f->level = false;
}

void filter_reset(cct_filter_t *f)
{
    if (f == NULL) {
        return;
    }
    memset(f->samples, 0, sizeof(f->samples));
    f->head = 0;
    f->active = 0;
    f->confirm_cnt = 0;
    f->candidate = false;
    f->level = false;
}

bool filter_push(cct_filter_t *f, bool raw_active)
{
    if (f == NULL || f->window == 0) {
        return false;
    }

    // Кольцевой буфер: вычитаем выбывающую выборку, добавляем новую.
    // O(1) на тик вместо пересчёта всего окна — 2 мс не оставляют запаса.
    const uint8_t sample = raw_active ? 1u : 0u;
    const uint16_t slot = f->head;
    if (f->samples[slot] != 0u) {
        --f->active;
    }
    f->samples[slot] = sample;
    if (sample != 0u) {
        ++f->active;
    }
    f->head = (uint16_t)((f->head + 1u) % f->window);

    // Гистерезис (§6.2 п.6): включение при density ≥ pct, выключение при
    // density ≤ pct/2. В окне 50 выборок при pct = 25 это 13 и 6 выборок.
    const uint32_t scaled = (uint32_t)f->active * 100u;
    if (!f->candidate) {
        if (scaled >= (uint32_t)f->density_pct * (uint32_t)f->window) {
            f->candidate = true;
        }
    } else {
        if (scaled <= (uint32_t)(f->density_pct / 2u) * (uint32_t)f->window) {
            f->candidate = false;
        }
    }

    // Подтверждение (§6.2 п.3): новое состояние принимается только после
    // устойчивого удержания input_confirm_ms подряд.
    if (f->candidate == f->level) {
        f->confirm_cnt = 0;
    } else {
        ++f->confirm_cnt;
        if (f->confirm_cnt >= f->confirm_need) {
            f->level = f->candidate;
            f->confirm_cnt = 0;
        }
    }
    return f->level;
}

uint8_t filter_density(const cct_filter_t *f)
{
    if (f == NULL || f->window == 0) {
        return 0;
    }
    return (uint8_t)(((uint32_t)f->active * 100u) / (uint32_t)f->window);
}
