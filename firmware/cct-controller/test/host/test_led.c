// Хост-тесты индикации: таблица узоров, расчёт уровня, выбор состояния
// (§5.5). Железо (GPIO, RMT) здесь не проверяется — только логика.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cct_led_pattern.h"
#include "test_util.h"

static void check_pattern(const cct_led_pattern_t *p, cct_led_kind_t kind, uint16_t period,
                          uint16_t on, uint16_t gap, uint8_t count)
{
    CHECK(p != NULL);
    if (p == NULL) {
        return;
    }
    CHECK_I(p->kind, kind);
    CHECK_I(p->period_ms, period);
    CHECK_I(p->on_ms, on);
    CHECK_I(p->gap_ms, gap);
    CHECK_I(p->count, count);
}

void test_led(void)
{
    // --- Узоры состояний ---
    check_pattern(cct_led_pattern_for(CCT_LED_STATE_NORMAL), CCT_LED_SERIES, 10000u, 30u, 0u, 1u);
    check_pattern(cct_led_pattern_for(CCT_LED_STATE_PAIRING), CCT_LED_STEADY, 0u, 0u, 0u, 0u);
    check_pattern(cct_led_pattern_for(CCT_LED_STATE_UNBOUND), CCT_LED_SERIES, 1500u, 120u, 180u, 2u);
    check_pattern(cct_led_pattern_for(CCT_LED_STATE_NO_LINK), CCT_LED_SERIES, 2000u, 60u, 0u, 1u);
    check_pattern(cct_led_pattern_for(CCT_LED_STATE_NO_NET), CCT_LED_SERIES, 5000u, 100u, 150u, 2u);
    check_pattern(cct_led_success_pattern(), CCT_LED_SERIES, 700u, 80u, 70u, 3u);

    // Номер состояния вне диапазона не должен ломать индикацию.
    check_pattern(cct_led_pattern_for((cct_led_state_t)CCT_LED_STATE_COUNT), CCT_LED_SERIES, 10000u,
                  30u, 0u, 1u);
    check_pattern(cct_led_pattern_for((cct_led_state_t)99), CCT_LED_SERIES, 10000u, 30u, 0u, 1u);

    // --- Статический узор ---
    CHECK(cct_led_level(cct_led_pattern_for(CCT_LED_STATE_PAIRING), 0u));
    CHECK(cct_led_level(cct_led_pattern_for(CCT_LED_STATE_PAIRING), 123456u));
    CHECK(!cct_led_level(NULL, 0u));
    CHECK(!cct_led_level(NULL, 1000u));

    // --- Норма: 30 мс раз в 10 с ---
    const cct_led_pattern_t *normal = cct_led_pattern_for(CCT_LED_STATE_NORMAL);
    CHECK(cct_led_level(normal, 0u));
    CHECK(cct_led_level(normal, 29u));
    CHECK(!cct_led_level(normal, 30u));
    CHECK(!cct_led_level(normal, 5000u));
    CHECK(!cct_led_level(normal, 9999u));
    CHECK(cct_led_level(normal, 10000u));   // следующий период
    CHECK(cct_led_level(normal, 10029u));
    CHECK(!cct_led_level(normal, 10030u));

    // --- Не привязан: две вспышки по 120 мс, пауза 180, период 1500 ---
    const cct_led_pattern_t *unbound = cct_led_pattern_for(CCT_LED_STATE_UNBOUND);
    CHECK(cct_led_level(unbound, 0u));
    CHECK(cct_led_level(unbound, 119u));
    CHECK(!cct_led_level(unbound, 120u));
    CHECK(!cct_led_level(unbound, 299u));
    CHECK(cct_led_level(unbound, 300u));   // вторая вспышка
    CHECK(cct_led_level(unbound, 419u));
    CHECK(!cct_led_level(unbound, 420u));
    CHECK(!cct_led_level(unbound, 1499u));
    CHECK(cct_led_level(unbound, 1500u));  // новый период

    // --- Нет связи: одиночная вспышка 60 мс раз в 2 с ---
    const cct_led_pattern_t *no_link = cct_led_pattern_for(CCT_LED_STATE_NO_LINK);
    CHECK(cct_led_level(no_link, 0u));
    CHECK(cct_led_level(no_link, 59u));
    CHECK(!cct_led_level(no_link, 60u));
    CHECK(!cct_led_level(no_link, 1999u));
    CHECK(cct_led_level(no_link, 2000u));

    // --- Нет сети: две вспышки по 100 мс, пауза 150, период 5 с ---
    const cct_led_pattern_t *no_net = cct_led_pattern_for(CCT_LED_STATE_NO_NET);
    CHECK(cct_led_level(no_net, 0u));
    CHECK(cct_led_level(no_net, 99u));
    CHECK(!cct_led_level(no_net, 100u));
    CHECK(!cct_led_level(no_net, 249u));
    CHECK(cct_led_level(no_net, 250u));
    CHECK(cct_led_level(no_net, 349u));
    CHECK(!cct_led_level(no_net, 350u));
    CHECK(!cct_led_level(no_net, 4999u));
    CHECK(cct_led_level(no_net, 5000u));

    // --- Подтверждение привязки: три вспышки по 80 мс через 70 ---
    const cct_led_pattern_t *ok = cct_led_success_pattern();
    CHECK(cct_led_level(ok, 0u));
    CHECK(cct_led_level(ok, 79u));
    CHECK(!cct_led_level(ok, 80u));
    CHECK(!cct_led_level(ok, 149u));
    CHECK(cct_led_level(ok, 150u));
    CHECK(cct_led_level(ok, 229u));
    CHECK(!cct_led_level(ok, 230u));
    CHECK(cct_led_level(ok, 300u));
    CHECK(cct_led_level(ok, 379u));
    CHECK(!cct_led_level(ok, 380u));  // серия кончилась
    CHECK(!cct_led_level(ok, 699u));
    CHECK(cct_led_level(ok, 700u));   // период повторился
    CHECK_I(cct_led_level(ok, CCT_LED_SUCCESS_MS - 1u), false);

    // --- Тестовое мигание MSG_BLINK (§5.5): тот же ритм, что у ленты ---
    cct_led_pattern_t blink;
    memset(&blink, 0xff, sizeof(blink));  // мусор: узор должен заполниться весь
    CHECK_I(cct_led_blink_pattern(&blink, 3u, 300u), 1800u);
    check_pattern(&blink, CCT_LED_SERIES, 1800u, 300u, 300u, 3u);
    // Длительность совпадает с периодом: индикация снимает узор ровно перед тем,
    // как серия началась бы заново, — повторной «тройки» не будет.
    CHECK_I(blink.period_ms, 1800u);
    CHECK(cct_led_level(&blink, 0u));
    CHECK(cct_led_level(&blink, 299u));
    CHECK(!cct_led_level(&blink, 300u));
    CHECK(!cct_led_level(&blink, 599u));
    CHECK(cct_led_level(&blink, 600u));    // вторая вспышка
    CHECK(cct_led_level(&blink, 899u));
    CHECK(!cct_led_level(&blink, 900u));
    CHECK(cct_led_level(&blink, 1200u));   // третья
    CHECK(!cct_led_level(&blink, 1500u));  // последняя пауза — темно
    CHECK(!cct_led_level(&blink, 1799u));

    // Границы протокола приводятся к норме до расчёта: count 0 → одна вспышка.
    CHECK_I(cct_led_blink_pattern(&blink, 0u, 100u), 200u);
    check_pattern(&blink, CCT_LED_SERIES, 200u, 100u, 100u, 1u);
    CHECK_I(cct_led_blink_pattern(&blink, 15u, 100u), 2000u);  // > 10 → 10
    check_pattern(&blink, CCT_LED_SERIES, 2000u, 100u, 100u, 10u);
    CHECK_I(cct_led_blink_pattern(&blink, 1u, 0u), 2u);        // half 0 → 1 мс
    check_pattern(&blink, CCT_LED_SERIES, 2u, 1u, 1u, 1u);
    CHECK_I(cct_led_blink_pattern(&blink, 1u, 5000u), 4000u);  // > 2000 → 2000
    check_pattern(&blink, CCT_LED_SERIES, 4000u, 2000u, 2000u, 1u);
    // NULL — только длительность, без заполнения.
    CHECK_I(cct_led_blink_pattern(NULL, 3u, 300u), 1800u);

    // --- Граничные случаи узора ---
    const cct_led_pattern_t dark = {CCT_LED_DARK, 1000u, 100u, 0u, 1u};
    CHECK(!cct_led_level(&dark, 0u));
    CHECK(!cct_led_level(&dark, 50u));

    const cct_led_pattern_t no_count = {CCT_LED_SERIES, 1000u, 100u, 0u, 0u};
    CHECK(cct_led_level(&no_count, 0u));   // count = 0 трактуется как одна вспышка
    CHECK(cct_led_level(&no_count, 99u));
    CHECK(!cct_led_level(&no_count, 100u));

    // Период не задан: серия повторяется сразу, паузы нет.
    const cct_led_pattern_t tight = {CCT_LED_SERIES, 0u, 100u, 50u, 2u};
    CHECK(cct_led_level(&tight, 0u));
    CHECK(!cct_led_level(&tight, 100u));
    CHECK(cct_led_level(&tight, 150u));
    CHECK(cct_led_level(&tight, 249u));
    CHECK(cct_led_level(&tight, 250u));  // 250 = длина серии -> новый цикл

    // --- Выбор состояния ---
    cct_led_inputs_t in;
    memset(&in, 0, sizeof(in));

    in.node = false;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_NORMAL);
    in.pairing = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_PAIRING);
    in.pairing = false;
    in.wifi_offline = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_NO_NET);
    in.pairing = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_PAIRING);  // поиск важнее сети

    // Node, не привязанный: двойное мигание, даже если сети нет.
    memset(&in, 0, sizeof(in));
    in.node = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_UNBOUND);
    in.wifi_offline = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_UNBOUND);
    in.pairing = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_PAIRING);
    in.pairing = false;
    in.wifi_offline = false;
    in.bound = true;
    in.online = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_NORMAL);
    in.online = false;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_NO_LINK);
    in.wifi_offline = true;
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_NO_NET);  // причина важнее следствия
    in.wifi_offline = false;
    in.bound = false;
    in.online = true;  // «связи нет» без привязки не бывает
    CHECK_I(cct_led_pick_state(&in), CCT_LED_STATE_UNBOUND);

    CHECK_I(cct_led_pick_state(NULL), CCT_LED_STATE_NORMAL);

    // --- Имена и текст для консоли ---
    CHECK(strcmp(cct_led_state_name(CCT_LED_STATE_NORMAL), "normal") == 0);
    CHECK(strcmp(cct_led_state_name(CCT_LED_STATE_PAIRING), "pairing") == 0);
    CHECK(strcmp(cct_led_state_name(CCT_LED_STATE_UNBOUND), "unbound") == 0);
    CHECK(strcmp(cct_led_state_name(CCT_LED_STATE_NO_LINK), "no-link") == 0);
    CHECK(strcmp(cct_led_state_name(CCT_LED_STATE_NO_NET), "no-net") == 0);
    CHECK(strcmp(cct_led_state_name((cct_led_state_t)77), "?") == 0);

    char text[48];
    cct_led_pattern_text(normal, text, sizeof(text));
    CHECK(strcmp(text, "pulse 30/10000") == 0);
    cct_led_pattern_text(cct_led_pattern_for(CCT_LED_STATE_PAIRING), text, sizeof(text));
    CHECK(strcmp(text, "steady") == 0);
    cct_led_pattern_text(unbound, text, sizeof(text));
    CHECK(strcmp(text, "2x120/180 per 1500") == 0);
    cct_led_pattern_text(&dark, text, sizeof(text));
    CHECK(strcmp(text, "dark") == 0);
    cct_led_pattern_text(NULL, text, sizeof(text));
    CHECK(strcmp(text, "?") == 0);
}
