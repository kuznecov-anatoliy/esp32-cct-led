// Удержание IN3 (§6.4).

#include "cct_hold.h"

void hold_init(cct_hold_t *h)
{
    if (h == NULL) {
        return;
    }
    h->last_active_ms = 0;
    h->seen_active = false;
}

uint32_t hold_remaining_ms(const cct_hold_t *h, uint32_t now_ms, uint32_t hold_ms)
{
    if (h == NULL || hold_ms == 0u || !h->seen_active) {
        return 0u;
    }
    const uint32_t elapsed = now_ms - h->last_active_ms;
    if (elapsed >= hold_ms) {
        return 0u;
    }
    return hold_ms - elapsed;
}

bool hold_update(cct_hold_t *h, bool in3_active, uint32_t now_ms, uint32_t hold_ms)
{
    if (h == NULL) {
        return in3_active;
    }
    if (in3_active) {
        h->last_active_ms = now_ms;
        h->seen_active = true;
        return true;
    }
    if (!h->seen_active || hold_ms == 0u) {
        return false;
    }
    // Строгое неравенство: при elapsed == hold_ms удержание закончилось —
    // Требуется погасить ровно через заданное время (±0,5 с).
    return (now_ms - h->last_active_ms) < hold_ms;
}
