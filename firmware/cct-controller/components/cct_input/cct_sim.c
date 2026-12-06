// Имитация входов (§16.8) — «чистая» логика маски, срока и переполнения.
//
// Сравнения времени сделаны через знаковую разность: esp_timer_get_time()/1000
// переполняется через 49 суток, и «expires_ms > now_ms» на переходе через ноль
// соврало бы. (int32_t)(expires - now) > 0 корректно на любом расстоянии
// меньше 2^31 мс.

#include "cct_sim.h"

static int32_t ms_left(uint32_t expires_ms, uint32_t now_ms)
{
    return (int32_t)(expires_ms - now_ms);
}

void sim_init(cct_sim_t *s)
{
    if (s == NULL) {
        return;
    }
    s->mask = 0;
    s->present = 0;
    s->on = false;
    s->expires_ms = 0;
}

void sim_clear(cct_sim_t *s)
{
    sim_init(s);
}

void sim_set(cct_sim_t *s, uint8_t mask, uint8_t present, uint32_t hold_ms, uint32_t now_ms)
{
    if (s == NULL) {
        return;
    }
    mask &= CCT_SIM_MASK_ALL;
    if (mask == 0u) {
        sim_clear(s);
        return;
    }
    uint32_t hold = (hold_ms == 0u) ? CCT_SIM_TTL_MS : hold_ms;
    if (hold < CCT_SIM_MIN_MS) {
        hold = CCT_SIM_MIN_MS;
    }
    if (hold > CCT_SIM_MAX_MS) {
        hold = CCT_SIM_MAX_MS;
    }
    s->mask = mask;
    // «220 В» имеет смысл только на переопределённом входе.
    s->present = (uint8_t)(present & mask);
    s->on = true;
    s->expires_ms = now_ms + hold;
}

bool sim_poll(cct_sim_t *s, uint32_t now_ms)
{
    if (s == NULL || !s->on) {
        return false;
    }
    if (ms_left(s->expires_ms, now_ms) > 0) {
        return false;
    }
    sim_clear(s);
    return true;
}

bool sim_active(const cct_sim_t *s, uint32_t now_ms)
{
    if (s == NULL || !s->on) {
        return false;
    }
    return ms_left(s->expires_ms, now_ms) > 0;
}

bool sim_override(const cct_sim_t *s, int i, uint32_t now_ms)
{
    if (i < 0 || (unsigned)i >= CCT_SIM_INPUTS || !sim_active(s, now_ms)) {
        return false;
    }
    return ((s->mask >> i) & 1u) != 0u;
}

bool sim_present(const cct_sim_t *s, int i, uint32_t now_ms)
{
    if (!sim_override(s, i, now_ms)) {
        return false;
    }
    return ((s->present >> i) & 1u) != 0u;
}

bool sim_effective_present(bool sim_on, uint8_t present, int i, bool real_present)
{
    // Тестовый режим выключает реальные уровни целиком, а не по каналам:
    // непереопределённый вход — это «нет 220 В» (§16.8 п.3).
    if (!sim_on) {
        return real_present;
    }
    if (i < 0 || (unsigned)i >= CCT_SIM_INPUTS) {
        return false;
    }
    return ((present >> i) & 1u) != 0u;
}

uint32_t sim_remaining_ms(const cct_sim_t *s, uint32_t now_ms)
{
    if (!sim_active(s, now_ms)) {
        return 0u;
    }
    const int32_t left = ms_left(s->expires_ms, now_ms);
    return (left > 0) ? (uint32_t)left : 0u;
}
