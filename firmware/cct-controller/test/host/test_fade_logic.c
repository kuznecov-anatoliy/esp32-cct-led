// Тесты переходов (§9) и выбора сцены по приоритету (§7).

#include "test_util.h"

#include "cct_fade.h"
#include "cct_logic.h"

static cct_scenes_t make_scenes(void)
{
    cct_scenes_t s;
    memset(&s, 0, sizeof(s));
    s.count = 3;

    // Отсортировано по убыванию приоритета.
    (void)snprintf(s.items[0].name, sizeof(s.items[0].name), "High");
    s.items[0].warm = 100;
    s.items[0].cool = 0;
    s.items[0].priority = 30;
    s.items[0].pin = 17;  // канал 1
    s.items[0].fade_in_ms = 400;
    s.items[0].fade_out_ms = 1500;
    s.items[0].curve_in = (uint8_t)CCT_CURVE_EASE_OUT;
    s.items[0].curve_out = (uint8_t)CCT_CURVE_LINEAR;
    s.items[0].pin_low = 1;

    (void)snprintf(s.items[1].name, sizeof(s.items[1].name), "Mid");
    s.items[1].warm = 50;
    s.items[1].cool = 50;
    s.items[1].priority = 20;
    s.items[1].pin = 16;  // канал 0
    s.items[1].fade_in_ms = 500;
    s.items[1].fade_out_ms = 2000;
    s.items[1].curve_in = (uint8_t)CCT_CURVE_SMOOTHSTEP;
    s.items[1].curve_out = (uint8_t)CCT_CURVE_COSINE;
    s.items[1].pin_low = 1;

    (void)snprintf(s.items[2].name, sizeof(s.items[2].name), "Manual");
    s.items[2].warm = 10;
    s.items[2].cool = 20;
    s.items[2].priority = 10;
    s.items[2].pin = CCT_PIN_NONE;
    s.items[2].fade_in_ms = 600;
    s.items[2].fade_out_ms = 2500;
    s.items[2].curve_in = (uint8_t)CCT_CURVE_EASE_IN;
    s.items[2].curve_out = (uint8_t)CCT_CURVE_EASE_IN;
    s.items[2].pin_low = 1;

    return s;
}

static void test_fade(void)
{
    fade_ch_t c;
    fade_init(&c);
    CHECK_I(c.cur, 0);
    CHECK_I(c.curve, CCT_CURVE_LINEAR);
    CHECK(!fade_is_running(&c));

    fade_set_target(&c, 1000, 100000u, (uint8_t)CCT_CURVE_LINEAR, 0u);
    CHECK(fade_is_running(&c));
    CHECK_I(fade_update(&c, 0u), 0);
    CHECK_I(fade_update(&c, 50000u), 500);
    CHECK_I(fade_update(&c, 100000u), 1000);
    CHECK_I(fade_update(&c, 200000u), 1000);
    CHECK(!fade_is_running(&c));

    // Перенацеливание на ходу: старт от текущего значения, без скачка.
    fade_set_target(&c, 400, 100000u, (uint8_t)CCT_CURVE_LINEAR, 100000u);
    CHECK_I(fade_update(&c, 150000u), 700);
    CHECK_I(fade_update(&c, 200000u), 400);

    // Нулевая длительность — мгновенный переход.
    fade_set_target(&c, 0, 0u, (uint8_t)CCT_CURVE_LINEAR, 200000u);
    CHECK_I(fade_update(&c, 200000u), 0);

    // Выход за границы не пробивает 0…1000.
    fade_set_target(&c, 2000, 1000u, (uint8_t)CCT_CURVE_LINEAR, 300000u);
    CHECK_I(fade_update(&c, 400000u), 1000);

    // Номер кривой вне списка трактуется как линейная (§9.7).
    fade_set_target(&c, 0, 100000u, 99u, 500000u);
    CHECK_I(c.curve, CCT_CURVE_LINEAR);
}

// Формы перехода (§9.7): крайние точки, середина, монотонность.
static void test_curves(void)
{
    const uint32_t dur = 100000u;

    // f(0) = 0, f(1) = 1 для всех кривых: иначе переход не дойдёт до цели или
    // начнётся со скачка.
    for (uint8_t k = 0; k < CCT_CURVE_COUNT; ++k) {
        CHECK_I(fade_ease_us(k, 0u, dur), 0);
        CHECK_I(fade_ease_us(k, dur, dur), dur);
        CHECK_I(fade_ease_us(k, dur + 5000u, dur), dur);   // за концом — ровно dur
        CHECK_I(fade_ease_us(k, 12345u, 0u), 0);          // нулевая длительность
    }

    // Середина перехода: у линейной и S-кривой — ровно половина пути, у
    // торможения заметно больше, у разгона — меньше.
    CHECK_I(fade_ease_us(CCT_CURVE_LINEAR, 50000u, dur), 50000);
    CHECK_I(fade_ease_us(CCT_CURVE_EASE_IN, 50000u, dur), 25000);
    CHECK_I(fade_ease_us(CCT_CURVE_EASE_OUT, 50000u, dur), 75000);
    CHECK_I(fade_ease_us(CCT_CURVE_SMOOTHSTEP, 50000u, dur), 50000);
    CHECK_I(fade_ease_us(CCT_CURVE_COSINE, 50000u, dur), 50000);

    // Четверть: линейная 25 %, разгон 6,25 %, торможение 43,75 %.
    CHECK_I(fade_ease_us(CCT_CURVE_EASE_IN, 25000u, dur), 6250);
    CHECK_I(fade_ease_us(CCT_CURVE_EASE_OUT, 25000u, dur), 43750);

    // Монотонность и отсутствие перелёта на всей сетке шагов.
    for (uint8_t k = 0; k < CCT_CURVE_COUNT; ++k) {
        uint32_t prev = 0;
        bool mono = true;
        bool within = true;
        for (uint32_t ms = 0; ms <= dur; ms += 1000u) {
            const uint32_t v = fade_ease_us(k, ms, dur);
            if (v < prev) {
                mono = false;
            }
            if (v > dur) {
                within = false;
            }
            prev = v;
        }
        CHECK(mono);
        CHECK(within);
    }

    // Середина сходится к половине и у «мягких» кривых, но не совпадает с ней
    // по форме: проверяем, что в начале разгон отстаёт от линейной.
    CHECK(fade_ease_us(CCT_CURVE_EASE_IN, 10000u, dur) < 10000u);
    CHECK(fade_ease_us(CCT_CURVE_EASE_OUT, 10000u, dur) > 10000u);

    // Переход целиком идёт по кривой: при разгоне половина времени даёт четверть
    // яркости, а в конце значение точно равно цели.
    fade_ch_t c;
    fade_init(&c);
    fade_set_target(&c, 1000, dur, (uint8_t)CCT_CURVE_EASE_IN, 0u);
    CHECK_I(fade_update(&c, 50000u), 250);
    CHECK_I(fade_update(&c, 75000u), 562);  // 0,75² = 0,5625
    CHECK_I(fade_update(&c, dur), 1000);

    // Обратный переход с торможением: быстрый уход из максимума.
    fade_set_target(&c, 0, dur, (uint8_t)CCT_CURVE_EASE_OUT, dur);
    CHECK_I(fade_update(&c, dur + 25000u), 563);  // 43,75 % пути за 25 % времени
    CHECK_I(fade_update(&c, dur + 50000u), 250);
    CHECK_I(fade_update(&c, dur + dur), 0);

    // Имя кривой для логов и консоли.
    CHECK(strcmp(fade_curve_name(CCT_CURVE_LINEAR), "linear") == 0);
    CHECK(strcmp(fade_curve_name(CCT_CURVE_EASE_OUT), "ease_out") == 0);
    CHECK(strcmp(fade_curve_name(CCT_CURVE_SMOOTHSTEP), "smoothstep") == 0);
    CHECK(strcmp(fade_curve_name(CCT_CURVE_COSINE), "cosine") == 0);
    CHECK(strcmp(fade_curve_name(CCT_CURVE_EASE_IN), "ease_in") == 0);
    CHECK(strcmp(fade_curve_name(77u), "linear") == 0);
}

static void test_pick(void)
{
    const cct_scenes_t s = make_scenes();
    bool active[CCT_INPUT_COUNT] = {false};

    CHECK_I(logic_pick(&s, active, false, 0, false), CCT_SCENE_OFF);
    CHECK_I(logic_pick(NULL, active, false, 0, false), CCT_SCENE_OFF);

    active[0] = true;  // Mid, приоритет 20
    CHECK_I(logic_pick(&s, active, false, 0, false), 2);

    active[1] = true;  // High, приоритет 30
    CHECK_I(logic_pick(&s, active, false, 0, false), 1);

    // Принудительное гашение сильнее любого входа и любого нажатия.
    CHECK_I(logic_pick(&s, active, true, 0, false), CCT_SCENE_OFF);
    CHECK_I(logic_pick(&s, active, true, 3, true), CCT_SCENE_OFF);

    // Ручная сцена участвует наравне с входами.
    active[0] = false;
    active[1] = false;
    CHECK_I(logic_pick(&s, active, false, 3, false), 3);
    CHECK_I(logic_pick(&s, active, false, 1, false), 1);

    // Младшая ручная не перебивает активный вход, пока её не нажали.
    active[1] = true;
    CHECK_I(logic_pick(&s, active, false, 3, false), 1);

    // Старшая ручная перебивает вход; при равенстве приоритета побеждает вход.
    CHECK_I(logic_pick(&s, active, false, 1, false), 1);
    CHECK_I(logic_pick(&s, active, false, 2, false), 1);

    // Нажатие на «Пульте» — команда, а не ещё один вход: горит выбранная
    // сцена, даже если активен старший вход и даже если у сцены нет пина (§7.1).
    CHECK_I(logic_pick(&s, active, false, 3, true), 3);
    CHECK_I(logic_pick(&s, active, false, 2, true), 2);
    CHECK_I(logic_pick(&s, active, false, 1, true), 1);
    // Нажатие без валидной сцены ничего не навязывает.
    CHECK_I(logic_pick(&s, active, false, 0, true), 1);
    CHECK_I(logic_pick(&s, active, false, 9, true), 1);

    // Индекс вне списка игнорируется.
    CHECK_I(logic_pick(&s, active, false, 9, false), 1);

    bool none[CCT_INPUT_COUNT] = {false};
    CHECK_I(logic_pick(&s, none, false, 99, false), CCT_SCENE_OFF);
}

static void test_fade_ms(void)
{
    const cct_scenes_t s = make_scenes();
    const cct_fade_times_t times = {.in_ms = 300, .shift_ms = 1000};

    // Включение — время сцены-цели, гашение — время сцены-источника.
    CHECK_I(logic_fade_ms(CCT_SCENE_OFF, 1, &times, &s), 400);
    CHECK_I(logic_fade_ms(CCT_SCENE_OFF, 2, &times, &s), 500);
    CHECK_I(logic_fade_ms(CCT_SCENE_OFF, 3, &times, &s), 600);
    CHECK_I(logic_fade_ms(1, CCT_SCENE_OFF, &times, &s), 1500);
    CHECK_I(logic_fade_ms(2, CCT_SCENE_OFF, &times, &s), 2000);
    CHECK_I(logic_fade_ms(3, CCT_SCENE_OFF, &times, &s), 2500);
    // Сцена → сцена — общий fade_shift_ms, кривые при этом разные.
    CHECK_I(logic_fade_ms(1, 2, &times, &s), 1000);
    CHECK_I(logic_fade_ms(2, 1, &times, &s), 1000);
    CHECK_I(logic_fade_ms(1, 1, &times, &s), 0);
    CHECK_I(logic_fade_ms(CCT_SCENE_OFF, CCT_SCENE_OFF, &times, &s), 0);
    CHECK_I(logic_fade_ms(1, CCT_SCENE_OFF, NULL, &s), 0);
    CHECK_I(logic_fade_ms(9, CCT_SCENE_OFF, &times, &s), 0);
    CHECK_I(logic_fade_ms(CCT_SCENE_OFF, 9, &times, &s), 0);
}

static void test_transition_curves(void)
{
    const cct_scenes_t s = make_scenes();
    uint8_t up = 0;
    uint8_t down = 0;

    // Включение из OFF: обе стороны по кривой нарастания целевой сцены.
    logic_transition_curves(CCT_SCENE_OFF, 1, &s, &up, &down);
    CHECK_I(up, CCT_CURVE_EASE_OUT);
    CHECK_I(down, CCT_CURVE_EASE_OUT);

    // Гашение в OFF: обе стороны по кривой гашения уходящей сцены.
    logic_transition_curves(1, CCT_SCENE_OFF, &s, &up, &down);
    CHECK_I(up, CCT_CURVE_LINEAR);
    CHECK_I(down, CCT_CURVE_LINEAR);

    // Сцена → сцена: растёт по целевой, гаснет по исходной.
    logic_transition_curves(1, 2, &s, &up, &down);
    CHECK_I(up, CCT_CURVE_SMOOTHSTEP);
    CHECK_I(down, CCT_CURVE_LINEAR);
    logic_transition_curves(2, 1, &s, &up, &down);
    CHECK_I(up, CCT_CURVE_EASE_OUT);
    CHECK_I(down, CCT_CURVE_COSINE);

    // Та же сцена: сменились только уровни.
    logic_transition_curves(2, 2, &s, &up, &down);
    CHECK_I(up, CCT_CURVE_SMOOTHSTEP);
    CHECK_I(down, CCT_CURVE_COSINE);

    // Некорректные индексы и NULL: линейные, без разыменования.
    logic_transition_curves(CCT_SCENE_OFF, 9, &s, &up, &down);
    CHECK_I(up, CCT_CURVE_LINEAR);
    CHECK_I(down, CCT_CURVE_LINEAR);
    logic_transition_curves(9, 1, &s, &up, &down);
    CHECK_I(up, CCT_CURVE_EASE_OUT);
    CHECK_I(down, CCT_CURVE_LINEAR);
    up = 7;
    down = 7;
    logic_transition_curves(1, 2, NULL, &up, &down);
    CHECK_I(up, CCT_CURVE_LINEAR);
    CHECK_I(down, CCT_CURVE_LINEAR);
    logic_transition_curves(1, 2, &s, NULL, NULL);
}

static void test_levels(void)
{
    cct_scenes_t s = make_scenes();
    uint8_t w = 0;
    uint8_t c = 0;

    logic_scene_levels(1, &s, &w, &c);
    CHECK_I(w, 100);
    CHECK_I(c, 0);
    logic_scene_levels(2, &s, &w, &c);
    CHECK_I(w, 50);
    CHECK_I(c, 50);
    logic_scene_levels(3, &s, &w, &c);
    CHECK_I(w, 10);
    CHECK_I(c, 20);
    logic_scene_levels(CCT_SCENE_OFF, &s, &w, &c);
    CHECK_I(w, 0);
    CHECK_I(c, 0);
    logic_scene_levels(99, &s, &w, &c);
    CHECK_I(w, 0);
    CHECK_I(c, 0);
    logic_scene_levels(1, NULL, &w, &c);
    CHECK_I(w, 0);
    CHECK_I(c, 0);

    CHECK(!logic_scene_is_dark(1, &s));
    s.items[1].warm = 0;
    s.items[1].cool = 0;
    CHECK(logic_scene_is_dark(2, &s));
    CHECK(logic_scene_is_dark(CCT_SCENE_OFF, &s));
}

void test_fade_logic(void)
{
    test_fade();
    test_curves();
    test_pick();
    test_fade_ms();
    test_transition_curves();
    test_levels();
}
