// Тесты фильтра входов (§6.2, §6.3) и удержания IN3 (§6.4).
//
// Модель сети: модуль EL817 с одним светодиодом проводит положительные
// полупериоды, поэтому при 220 В активный (LOW) уровень занимает ≈50 % времени.
// Период сети 20 мс = 10 выборок по 2 мс; в тестах — 5 активных из 10.

#include "test_util.h"

#include "cct_filter.h"
#include "cct_hold.h"

#define WINDOW_MS 100u
#define DENSITY_PCT 25u
#define CONFIRM_MS 60u

// Подать ticks выборок: активны первые active_of_period из каждого period.
static void feed_pattern(cct_filter_t *f, int ticks, int period, int active_of_period)
{
    for (int i = 0; i < ticks; ++i) {
        const bool raw = (period > 0) && ((i % period) < active_of_period);
        (void)filter_push(f, raw);
    }
}

static void feed_const(cct_filter_t *f, int ticks, bool raw)
{
    for (int i = 0; i < ticks; ++i) {
        (void)filter_push(f, raw);
    }
}

static void test_filter_basic_params(void)
{
    cct_filter_t f;
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);
    CHECK_I(filter_window(&f), 50);   // 100 мс / 2 мс
    CHECK_I(f.density_pct, 25u);
    CHECK_I(f.confirm_need, 30u);     // 60 мс / 2 мс
    CHECK(!f.level);                  // до заполнения окна вход неактивен

    // Клампинг параметров фильтра (границы §6.4 применяет cct_config, здесь —
    // защита самого модуля от выхода за массив выборок).
    filter_init(&f, 10u, 5u, 0u);
    CHECK_I(filter_window(&f), 5);
    CHECK_I(f.density_pct, 10u);
    CHECK_I(f.confirm_need, 1u);

    filter_init(&f, 5000u, 95u, 5000u);
    CHECK_I(filter_window(&f), CCT_FILTER_MAX_SAMPLES);
    CHECK_I(f.density_pct, 90u);
}

static void test_filter_pulses(void)
{
    // 50 %-ная пульсация 50 Гц (полупериоды EL817) → активен.
    cct_filter_t f;
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);
    feed_pattern(&f, 200, 10, 5);
    CHECK(f.level);
    CHECK_I(filter_density(&f), 50);

    // Постоянный уровень (плата со сглаживающим конденсатором) → тоже активен.
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);
    feed_const(&f, 200, true);
    CHECK(f.level);
    CHECK_I(filter_density(&f), 100);

    // Одиночные помехи: 1 выборка из 20 (5 %) — порог 25 % не достигается.
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);
    feed_pattern(&f, 1000, 20, 1);
    CHECK(!f.level);

    // Обрыв сети на 30 мс: при уже активном входе состояние не меняется.
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);
    feed_const(&f, 200, true);
    CHECK(f.level);
    feed_const(&f, 15, false);  // 30 мс без сигнала
    CHECK(f.level);
    feed_const(&f, 200, true);
    CHECK(f.level);
}

static void test_filter_delays(void)
{
    // Заполнение окна + подтверждение: не раньше ~43 выборок (13 + 30).
    cct_filter_t f;
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);
    feed_const(&f, 20, true);
    CHECK(!f.level);
    feed_const(&f, 40, true);
    CHECK(f.level);

    // Снятие сигнала. Окно должно «высохнуть» до ≤6 активных выборок (порог
    // выключения 12,5 % = 6 из 50) — это 44 тика, затем подтверждение 30 тиков.
    // Итого спад на 73-м тике ≈146 мс; бюджет §6.3 (250 мс) не нарушен.
    feed_const(&f, 10, false);
    CHECK(f.level);
    feed_const(&f, 62, false);  // всего 72 тика — ещё удерживается
    CHECK(f.level);
    feed_const(&f, 1, false);   // 73-й тик — подтверждение завершено
    CHECK(!f.level);
    feed_const(&f, 10, false);
    CHECK_I(filter_density(&f), 0);
}

static void test_filter_hysteresis_threshold(void)
{
    // Пороги §6.2 п.6: включение при ≥13 выборках из 50, выключение при ≤6.
    cct_filter_t f;
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);

    // 12 активных из 50 = 24 % — ниже порога включения (25 %).
    feed_const(&f, 12, true);
    feed_const(&f, 38, false);
    CHECK(!f.level);

    // 13 активных из 50 = 26 % — выше порога; вместе с подтверждением активен.
    filter_init(&f, WINDOW_MS, DENSITY_PCT, CONFIRM_MS);
    feed_const(&f, 13, true);
    feed_const(&f, 37, false);
    feed_const(&f, 30, true);  // подтверждение
    CHECK(f.level);
}

static void test_hold(void)
{
    cct_hold_t h;
    hold_init(&h);

    // До первого срабатывания удержание не действует.
    CHECK(!hold_update(&h, false, 1000u, 30000u));
    CHECK_I(hold_remaining_ms(&h, 1000u, 30000u), 0u);

    // Сработал датчик.
    CHECK(hold_update(&h, true, 5000u, 30000u));
    CHECK_I(hold_remaining_ms(&h, 5000u, 30000u), 30000u);

    // Пропал: держим ровно scene_hold_ms (допуск ±0,5 с).
    CHECK(hold_update(&h, false, 6000u, 30000u));
    CHECK(hold_update(&h, false, 34999u, 30000u));
    CHECK_I(hold_remaining_ms(&h, 34999u, 30000u), 1u);
    CHECK(!hold_update(&h, false, 35000u, 30000u));
    CHECK_I(hold_remaining_ms(&h, 35000u, 30000u), 0u);

    // Повторное срабатывание в течение удержания продлевает его.
    hold_init(&h);
    (void)hold_update(&h, true, 1000u, 30000u);
    (void)hold_update(&h, false, 2000u, 30000u);
    CHECK(hold_update(&h, false, 20000u, 30000u));
    CHECK(hold_update(&h, true, 21000u, 30000u));
    CHECK(hold_update(&h, false, 22000u, 30000u));
    CHECK(hold_update(&h, false, 50999u, 30000u));
    CHECK(!hold_update(&h, false, 51000u, 30000u));

    // scene_hold_ms = 0 — удержания нет (§6.4).
    hold_init(&h);
    CHECK(hold_update(&h, true, 0u, 0u));
    CHECK(!hold_update(&h, false, 1u, 0u));
}

void test_input(void)
{
    test_filter_basic_params();
    test_filter_pulses();
    test_filter_delays();
    test_filter_hysteresis_threshold();
    test_hold();
}
