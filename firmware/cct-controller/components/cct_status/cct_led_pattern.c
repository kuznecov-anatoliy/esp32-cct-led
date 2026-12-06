// Узоры индикации: таблица состояний и расчёт уровня (§5.5).
// Чистый C — покрыто хост-тестами, как proto/fade/pwm.

#include "cct_led_pattern.h"

#include <stdio.h>

// Узоры подобраны так, чтобы различаться не длиной, а ритмом: наблюдатель
// считает вспышки, а не измеряет миллисекунды.
static const cct_led_pattern_t kPatterns[CCT_LED_STATE_COUNT] = {
    // Норма: 30 мс раз в 10 с. Компромисс между «ничего не светит» и «модуль
    // жив»: в темноте импульс заметен, но не мешает.
    [CCT_LED_STATE_NORMAL] = {CCT_LED_SERIES, 10000u, 30u, 0u, 1u},
    // Поиск/окно привязки: ровный свет — модуль сам себя показывает.
    [CCT_LED_STATE_PAIRING] = {CCT_LED_STEADY, 0u, 0u, 0u, 0u},
    // Не привязан: частое двойное мигание, видно с расстояния.
    [CCT_LED_STATE_UNBOUND] = {CCT_LED_SERIES, 1500u, 120u, 180u, 2u},
    // Привязан, связи нет: одиночная вспышка раз в 2 с — реже и короче.
    [CCT_LED_STATE_NO_LINK] = {CCT_LED_SERIES, 2000u, 60u, 0u, 1u},
    // Сети нет: две вспышки раз в 5 с — медленнее, чем «не привязан».
    [CCT_LED_STATE_NO_NET] = {CCT_LED_SERIES, 5000u, 100u, 150u, 2u},
};

// Подтверждение привязки: три быстрые вспышки и темно.
static const cct_led_pattern_t kSuccess = {CCT_LED_SERIES, CCT_LED_SUCCESS_MS, 80u, 70u, 3u};

const cct_led_pattern_t *cct_led_pattern_for(cct_led_state_t state)
{
    if ((int)state < 0 || (int)state >= (int)CCT_LED_STATE_COUNT) {
        return &kPatterns[CCT_LED_STATE_NORMAL];
    }
    return &kPatterns[state];
}

const cct_led_pattern_t *cct_led_success_pattern(void)
{
    return &kSuccess;
}

uint32_t cct_led_blink_pattern(cct_led_pattern_t *out, uint8_t count, uint16_t half_ms)
{
    uint32_t n = (count == 0u) ? 1u : count;
    if (n > CCT_LED_BLINK_COUNT_MAX) {
        n = CCT_LED_BLINK_COUNT_MAX;
    }
    uint32_t half = (half_ms == 0u) ? 1u : half_ms;
    if (half > CCT_LED_BLINK_HALF_MS_MAX) {
        half = CCT_LED_BLINK_HALF_MS_MAX;
    }
    // Период — вся серия целиком, включая последнюю паузу: так узор кончается
    // темнотой, ровно как у fade_task_blink() на ленте (вкл + выкл на вспышку).
    // Предел 2 * 10 * 2000 = 40 000 мс в uint16_t помещается.
    const uint32_t period = 2u * n * half;
    if (out != NULL) {
        out->kind = CCT_LED_SERIES;
        out->period_ms = (uint16_t)period;
        out->on_ms = (uint16_t)half;
        out->gap_ms = (uint16_t)half;
        out->count = (uint8_t)n;
    }
    return period;
}

bool cct_led_level(const cct_led_pattern_t *pattern, uint32_t t_ms)
{
    if (pattern == NULL) {
        return false;
    }
    if (pattern->kind == CCT_LED_DARK) {
        return false;
    }
    if (pattern->kind == CCT_LED_STEADY) {
        return true;
    }

    const uint32_t on = (pattern->on_ms != 0u) ? pattern->on_ms : 1u;
    const uint32_t gap = pattern->gap_ms;
    const uint32_t count = (pattern->count != 0u) ? pattern->count : 1u;
    const uint32_t series = count * on + (count - 1u) * gap;
    uint32_t period = pattern->period_ms;
    if (period == 0u) {
        period = series;  // серия без паузы: период равен её длительности
    }
    if (period == 0u) {
        return false;
    }

    const uint32_t t = t_ms % period;
    if (t >= series) {
        return false;  // хвост периода — темно
    }
    // Внутри серии вспышки идут строго по шагу on+gap, поэтому номер вспышки
    // и фаза считаются делением: без массива и без состояния.
    const uint32_t step = on + gap;
    const uint32_t index = t / step;
    return (index < count) && ((t % step) < on);
}

cct_led_state_t cct_led_pick_state(const cct_led_inputs_t *in)
{
    if (in == NULL) {
        return CCT_LED_STATE_NORMAL;
    }
    // Порядок важен: пока идёт поиск, всё остальное неинформативно (Hub на
    // время поиска вообще выходит из сети), а непривязанный Node не может
    // «потерять связь» — он её ещё не имел.
    if (in->pairing) {
        return CCT_LED_STATE_PAIRING;
    }
    if (in->node && !in->bound) {
        return CCT_LED_STATE_UNBOUND;
    }
    if (in->wifi_offline) {
        return CCT_LED_STATE_NO_NET;
    }
    if (in->node && !in->online) {
        return CCT_LED_STATE_NO_LINK;
    }
    return CCT_LED_STATE_NORMAL;
}

const char *cct_led_state_name(cct_led_state_t state)
{
    switch (state) {
    case CCT_LED_STATE_NORMAL:
        return "normal";
    case CCT_LED_STATE_PAIRING:
        return "pairing";
    case CCT_LED_STATE_UNBOUND:
        return "unbound";
    case CCT_LED_STATE_NO_LINK:
        return "no-link";
    case CCT_LED_STATE_NO_NET:
        return "no-net";
    default:
        return "?";
    }
}

void cct_led_pattern_text(const cct_led_pattern_t *pattern, char *buf, size_t len)
{
    if (buf == NULL || len == 0u) {
        return;
    }
    if (pattern == NULL) {
        (void)snprintf(buf, len, "?");
        return;
    }
    switch (pattern->kind) {
    case CCT_LED_DARK:
        (void)snprintf(buf, len, "dark");
        break;
    case CCT_LED_STEADY:
        (void)snprintf(buf, len, "steady");
        break;
    case CCT_LED_SERIES:
    default:
        if (pattern->count <= 1u) {
            (void)snprintf(buf, len, "pulse %u/%u", (unsigned)pattern->on_ms,
                           (unsigned)pattern->period_ms);
        } else {
            (void)snprintf(buf, len, "%ux%u/%u per %u", (unsigned)pattern->count,
                           (unsigned)pattern->on_ms, (unsigned)pattern->gap_ms,
                           (unsigned)pattern->period_ms);
        }
        break;
    }
}
