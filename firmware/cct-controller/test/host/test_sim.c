// Тесты имитации входов (§16.8).
//
// Модуль cct_sim «чистый»: время передаётся параметром, поэтому вся логика
// срока, масок и переполнения счётчика проверяется без железа.

#include "test_util.h"

#include "cct_sim.h"

static void test_sim_init_and_clear(void)
{
    cct_sim_t s;
    sim_init(&s);
    CHECK(!sim_active(&s, 0u));
    CHECK_I(sim_remaining_ms(&s, 0u), 0u);
    CHECK(!sim_present(&s, 0, 0u));
    CHECK(!sim_override(&s, 0, 0u));
    CHECK(!sim_poll(&s, 1000u));  // нечего снимать

    // Включение: вход 1 переопределён, «220 В» подано.
    sim_set(&s, 0x1u, 0x1u, 0u, 1000u);
    CHECK(sim_active(&s, 1000u));
    CHECK(sim_override(&s, 0, 1000u));
    CHECK(sim_present(&s, 0, 1000u));
    CHECK(!sim_override(&s, 1, 1000u));
    CHECK(!sim_present(&s, 1, 1000u));

    // Явное снятие.
    sim_clear(&s);
    CHECK(!sim_active(&s, 1000u));
    CHECK_I(s.mask, 0);
    CHECK_I(s.present, 0);
    CHECK(!s.on);
}

static void test_sim_ttl(void)
{
    cct_sim_t s;
    sim_init(&s);
    // hold_ms = 0 — «до снятия», но не дольше TTL (§16.8 п.4).
    sim_set(&s, 0x1u, 0x1u, 0u, 1000u);
    CHECK_I(sim_remaining_ms(&s, 1000u), CCT_SIM_TTL_MS);
    CHECK_I(sim_remaining_ms(&s, 1000u + CCT_SIM_TTL_MS - 1u), 1u);
    CHECK(sim_active(&s, 1000u + CCT_SIM_TTL_MS - 1u));
    CHECK(!sim_poll(&s, 1000u + CCT_SIM_TTL_MS - 1u));
    CHECK(sim_poll(&s, 1000u + CCT_SIM_TTL_MS));
    CHECK(!sim_active(&s, 1000u + CCT_SIM_TTL_MS));
    CHECK_I(sim_remaining_ms(&s, 1000u + CCT_SIM_TTL_MS), 0u);
    CHECK(!sim_poll(&s, 2000u + CCT_SIM_TTL_MS));  // повторно не «истекает»
}

static void test_sim_pulse_and_clamp(void)
{
    cct_sim_t s;
    sim_init(&s);
    // Импульс 300 мс: снимается ровно по сроку.
    sim_set(&s, 0x4u, 0x4u, 300u, 500u);
    CHECK(sim_present(&s, 2, 500u));
    CHECK(sim_present(&s, 2, 799u));
    CHECK(!sim_poll(&s, 799u));
    CHECK(sim_poll(&s, 800u));
    CHECK(!sim_present(&s, 2, 800u));
    CHECK(!sim_override(&s, 2, 800u));

    // Слишком короткий импульс поднимается до минимума: фильтр его всё равно
    // не увидит, но состояние должно быть предсказуемым.
    sim_set(&s, 0x1u, 0x1u, 1u, 0u);
    CHECK_I(sim_remaining_ms(&s, 0u), CCT_SIM_MIN_MS);
    // Слишком длинный — урезается до максимума.
    sim_set(&s, 0x1u, 0x1u, 10000000u, 0u);
    CHECK_I(sim_remaining_ms(&s, 0u), CCT_SIM_MAX_MS);
}

static void test_sim_masks(void)
{
    cct_sim_t s;
    sim_init(&s);
    // Лишние биты масок отбрасываются: входов ровно шесть (§5.3).
    sim_set(&s, 0xFFu, 0xFFu, 0u, 0u);
    CHECK_I(s.mask, (int)CCT_SIM_MASK_ALL);
    CHECK_I(s.present, (int)CCT_SIM_MASK_ALL);
    for (int i = 0; i < 6; ++i) {
        CHECK(sim_present(&s, i, 0u));
    }
    CHECK(!sim_present(&s, 6, 0u));   // за пределами входов
    CHECK(!sim_present(&s, -1, 0u));  // отрицательный индекс
    CHECK(!sim_override(&s, 6, 0u));

    // Три состояния: вход 0 — «220 В», вход 1 — «нет 220 В», вход 2 — как есть.
    sim_set(&s, 0x3u, 0x1u, 0u, 0u);
    CHECK(sim_override(&s, 0, 0u));
    CHECK(sim_present(&s, 0, 0u));
    CHECK(sim_override(&s, 1, 0u));
    CHECK(!sim_present(&s, 1, 0u));  // переопределён, но «сигнала нет»
    CHECK(!sim_override(&s, 2, 0u));
    CHECK(!sim_present(&s, 2, 0u));

    // present вне mask не «включает» вход: маска переопределения главнее.
    sim_set(&s, 0x1u, 0x6u, 0u, 0u);
    CHECK_I(s.present, 0);  // биты 1 и 2 отброшены
    CHECK(sim_override(&s, 0, 0u));
    CHECK(!sim_present(&s, 0, 0u));
    CHECK(!sim_override(&s, 1, 0u));

    // Пустая маска — это «снять», а не «нулевое состояние при включённой».
    sim_set(&s, 0x0u, 0x7u, 0u, 0u);
    CHECK(!sim_active(&s, 0u));
    CHECK_I(s.mask, 0);
    CHECK_I(s.present, 0);
    CHECK_I(s.on ? 1 : 0, 0);
}

static void test_sim_counter_wrap(void)
{
    // esp_timer_get_time()/1000 переполняется через 49 суток. Срок должен
    // считаться по знаковой разности, иначе имитация «застрянет» навсегда.
    cct_sim_t s;
    sim_init(&s);
    const uint32_t start = 0xFFFFFF00u;  // за 256 мс до переполнения
    sim_set(&s, 0x2u, 0x2u, 1000u, start);
    CHECK(sim_active(&s, start));
    CHECK(sim_active(&s, 0x00000200u));  // 768 мс после переполнения
    // Срок = (start + 1000) mod 2^32 = 0x2E8; в 0x200 остаётся 0xE8 = 232 мс.
    CHECK_I(sim_remaining_ms(&s, 0x00000200u), 232u);
    CHECK(!sim_poll(&s, 0x00000200u));
    CHECK(sim_poll(&s, 0x00000300u));  // 0x300 > 0x2E8 — срок истёк
    CHECK(!sim_active(&s, 0x00000300u));

    // Нулевой now_ms тоже валиден (старт устройства).
    sim_init(&s);
    sim_set(&s, 0x1u, 0x1u, 100u, 0u);
    CHECK(sim_present(&s, 0, 0u));
    CHECK_I(sim_remaining_ms(&s, 0u), 100u);
}

static void test_sim_effective_present(void)
{
    // Вне имитации вход ведёт себя по реальному уровню, present не участвует.
    CHECK(sim_effective_present(false, 0u, 0, true));
    CHECK(!sim_effective_present(false, 0u, 0, false));
    CHECK(sim_effective_present(false, 0u, 5, true));
    CHECK(!sim_effective_present(false, 0x3Fu, 1, false));

    // Тестовый режим (§16.8 п.3): реальные уровни не читаются вовсе.
    // Вход из маски — «220 В» независимо от GPIO…
    CHECK(sim_effective_present(true, 0x01u, 0, false));
    CHECK(sim_effective_present(true, 0x01u, 0, true));
    // …а вход вне маски — «нет 220 В», даже если пин читается активным.
    CHECK(!sim_effective_present(true, 0x01u, 1, true));
    CHECK(!sim_effective_present(true, 0x0u, 2, true));
    CHECK(!sim_effective_present(true, 0x01u, 5, true));
    // Все шесть каналов из маски — «220 В» на каждом.
    for (int i = 0; i < 6; ++i) {
        CHECK(sim_effective_present(true, (uint8_t)CCT_SIM_MASK_ALL, i, false));
    }
    // За границами входов тестовый режим ничего не «подаёт».
    CHECK(!sim_effective_present(true, 0xFFu, 6, true));
    CHECK(!sim_effective_present(true, 0xFFu, -1, true));
    // Вне имитации отрицательный индекс — просто реальный уровень.
    CHECK(sim_effective_present(false, 0xFFu, -1, true));
}

void test_sim(void)
{
    test_sim_init_and_clear();
    test_sim_ttl();
    test_sim_pulse_and_clamp();
    test_sim_masks();
    test_sim_counter_wrap();
    test_sim_effective_present();
}
