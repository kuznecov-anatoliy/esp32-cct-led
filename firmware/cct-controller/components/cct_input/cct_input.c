// input_task: дискретизация 2 мс, фильтр, удержание, выбор сцены по приоритету
// и публикация цели в fade_task/link_task (§6, §7, §9.5, §15.2).
//
// Задача обязана укладываться в 2 мс: работа на тик — шесть чтений GPIO, шесть
// вызовов фильтра (O(1)), сравнение уровней и, при изменении, одна запись в
// очередь. Никаких блокирующих вызовов и никакого malloc (§15.3).

#include "cct_input.h"

#include <inttypes.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "cct_config.h"
#include "cct_filter.h"
#include "cct_hold.h"
#include "cct_link.h"
#include "cct_logic.h"
#include "cct_scenes.h"
#include "cct_sim.h"

static const char *TAG = "input";

static cct_filter_t s_filter[INPUT_COUNT];
static cct_hold_t s_hold[INPUT_COUNT];
static QueueHandle_t s_fade_q;
static QueueHandle_t s_link_q;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static input_status_t s_status;
static uint8_t s_last_scene;
// Ручная сцена хранится ПРИОРИТЕТОМ, а не индексом: список пересортировывается
// при добавлении/правке/удалении, и индекс после этого указывает на другую сцену.
// Приоритет уникален и переживает правку чужих сцен.
static uint8_t s_manual_prio;  // приоритет ручной сцены, 0 — автоматика
// Нажатие на «Пульте» применено и держится поверх входов. Снимается
// первым же изменением сигнала на пине (как и OFF): дальше снова решает
// приоритет, а ручная сцена остаётся защёлкнутой и вернётся после старших.
static bool s_manual_override;
static bool s_off_forced;      // принудительное гашение

// Имитация входов (§16.8). Живёт под s_mux: пишут httpd/CLI, читает input_task
// раз в тик одной копией — без блокировок в горячем пути.
static cct_sim_t s_sim;

// Для снятия OFF по изменению входа. Пишет только input_task.
static uint8_t s_prev_filtered[INPUT_COUNT];

static volatile bool s_reconfig;

void input_note_reconfig(void)
{
    s_reconfig = true;
}

void input_get_status(input_status_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_mux);
}

uint8_t input_last_scene(void)
{
    return s_last_scene;
}

bool input_scene_select(int scene)
{
    const cct_config_t *cfg = config_get();
    bool ok = false;
    portENTER_CRITICAL(&s_mux);
    if (scene == CCT_SCENE_OFF) {
        // OFF всегда включается и снимает ручную сцену.
        s_off_forced = true;
        s_manual_prio = 0;
        s_manual_override = false;
        ok = true;
    } else if (scene >= 1 && scene <= (int)cfg->scenes.count) {
        // Нажатие применяется всегда, независимо от текущей сцены, её
        // приоритета и состояния входов (§7.1): это пульт, а не ещё один вход.
        // Приоритеты продолжают работать для сигналов на пинах — как только
        // картина входов изменится, override снимется (input_task).
        s_manual_prio = cfg->scenes.items[scene - 1].priority;
        s_manual_override = true;
        s_off_forced = false;
        ok = true;
    }
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

void input_off(void)
{
    portENTER_CRITICAL(&s_mux);
    s_off_forced = true;
    s_manual_prio = 0;
    s_manual_override = false;
    portEXIT_CRITICAL(&s_mux);
}

void input_sim_set(uint8_t mask, uint8_t present, uint32_t hold_ms)
{
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    sim_set(&s_sim, mask, present, hold_ms, now);
    const uint8_t m = s_sim.mask;
    const uint8_t p = s_sim.present;
    const bool on = s_sim.on;
    portEXIT_CRITICAL(&s_mux);
    if (!on) {
        return;
    }
    ESP_LOGW(TAG, "simulation set: mask=0x%x present=0x%x hold_ms=%lu (§16.8)", (unsigned)m,
             (unsigned)p, (unsigned long)hold_ms);
}

void input_sim_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    sim_clear(&s_sim);
    portEXIT_CRITICAL(&s_mux);
}

void input_sim_get(uint8_t *mask, uint8_t *present, uint32_t *remaining_ms)
{
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    uint8_t m = 0;
    uint8_t p = 0;
    uint32_t left = 0;
    portENTER_CRITICAL(&s_mux);
    if (sim_active(&s_sim, now)) {
        m = s_sim.mask;
        p = s_sim.present;
        left = sim_remaining_ms(&s_sim, now);
    }
    portEXIT_CRITICAL(&s_mux);
    if (mask != NULL) {
        *mask = m;
    }
    if (present != NULL) {
        *present = p;
    }
    if (remaining_ms != NULL) {
        *remaining_ms = left;
    }
}

// Снимок имитации на тик + снятие по сроку. Вызывается до чтения входов.
static void sim_tick(uint32_t now_ms, bool *on, uint8_t *mask, uint8_t *present, uint32_t *left_ms)
{
    portENTER_CRITICAL(&s_mux);
    const bool expired = sim_poll(&s_sim, now_ms);
    const bool active = sim_active(&s_sim, now_ms);
    if (active) {
        *on = true;
        *mask = s_sim.mask;
        *present = s_sim.present;
        *left_ms = sim_remaining_ms(&s_sim, now_ms);
    } else {
        *on = false;
        *mask = 0;
        *present = 0;
        *left_ms = 0;
    }
    portEXIT_CRITICAL(&s_mux);
    if (expired) {
        ESP_LOGW(TAG, "simulation expired: GPIO inputs take over (§16.8)");
    }
}

static void input_setup_gpio(void)
{
    // Внешняя подтяжка 10 кОм к 3,3 В обязательна (§5.2 п.6): «нет 220 В» —
    // высокий уровень, который должен создавать резистор. Внутренняя подтяжка
    // ESP32 (~45 кОм) выключена: два источника дали бы лишний ток.
    uint64_t mask = 0;
    for (int i = 0; i < INPUT_COUNT; ++i) {
        mask |= (1ULL << cct_input_pins[i]);
    }
    const gpio_config_t io = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
}

static void input_filters_init(const cct_config_t *cfg, bool keep_levels)
{
    for (int i = 0; i < INPUT_COUNT; ++i) {
        // При переинициализации на лету сохраняем подтверждённый уровень: иначе
        // смена параметра фильтра давала бы «мигание» (≈160 мс).
        const cct_filter_t old = s_filter[i];
        filter_init(&s_filter[i], cfg->input_window_ms, cfg->in_density_pct, cfg->input_confirm_ms);
        if (keep_levels) {
            s_filter[i].level = old.level;
            s_filter[i].candidate = old.level;
            if (old.level) {
                memset(s_filter[i].samples, 1, sizeof(s_filter[i].samples));
                s_filter[i].active = s_filter[i].window;
            }
        }
    }
}

// Параметры входа, которые задаёт сцена: удержание и полярность. Если пин никому
// не принадлежит, он всё равно опрашивается (диагностика), но в выборе не
// участвует.
static void scene_input_params(const cct_config_t *cfg, uint32_t hold_ms[INPUT_COUNT],
                               bool low[INPUT_COUNT], bool used[INPUT_COUNT])
{
    for (int i = 0; i < INPUT_COUNT; ++i) {
        hold_ms[i] = 0;
        low[i] = true;
        used[i] = false;
    }
    for (int i = 0; i < (int)cfg->scenes.count; ++i) {
        const cct_scene_cfg_t *sc = &cfg->scenes.items[i];
        const int ch = scenes_channel(sc);
        if (ch >= 0) {
            hold_ms[ch] = sc->hold_ms;
            low[ch] = (sc->pin_low != 0u);
            used[ch] = true;
        }
    }
}

static void poll_inputs(const cct_config_t *cfg, uint32_t now_ms, input_status_t *st,
                        bool filtered[INPUT_COUNT], bool active[INPUT_COUNT])
{
    uint32_t hold_ms[INPUT_COUNT];
    bool low[INPUT_COUNT];
    bool used[INPUT_COUNT];
    scene_input_params(cfg, hold_ms, low, used);
    (void)used;

    bool sim_on = false;
    uint8_t sim_mask = 0;
    uint8_t sim_pres = 0;  // не sim_present: так называется функция cct_sim
    uint32_t sim_left = 0;
    sim_tick(now_ms, &sim_on, &sim_mask, &sim_pres, &sim_left);

    for (int i = 0; i < INPUT_COUNT; ++i) {
        const int active_level = low[i] ? 0 : 1;
        const int idle_level = low[i] ? 1 : 0;
        const int real_raw = gpio_get_level((gpio_num_t)cct_input_pins[i]);
        const bool real_act = low[i] ? (real_raw == 0) : (real_raw != 0);
        // Тестовый режим (§16.8 п.3): пока имитация включена, реальные уровни не
        // участвуют — канал вне маски это «нет 220 В». Иначе висящий в воздухе
        // пин на стенде читался бы активным и перебивал имитацию по приоритету.
        const bool has = sim_effective_present(sim_on, sim_pres, i, real_act);
        const int raw = sim_on ? (has ? active_level : idle_level) : real_raw;
        const bool act = low[i] ? (raw == 0) : (raw != 0);
        filtered[i] = filter_push(&s_filter[i], act);
        st->raw[i] = (raw != 0) ? 1u : 0u;
        st->active_raw[i] = act ? 1u : 0u;
        st->filtered[i] = filtered[i] ? 1u : 0u;
        st->density_pct[i] = filter_density(&s_filter[i]);
        active[i] = hold_update(&s_hold[i], filtered[i], now_ms, hold_ms[i]);
        st->active[i] = active[i] ? 1u : 0u;
        st->hold_remaining_ms[i] = hold_remaining_ms(&s_hold[i], now_ms, hold_ms[i]);
    }
    st->sim_mask = sim_mask;
    st->sim_present = sim_pres;
    st->sim_remaining_ms = sim_left;
}

// Любое изменение сигнала на пине, за которым закреплена сцена, снимает
// принудительное гашение (§9). На Node принудительного гашения нет,
// поэтому функция нужна только Hub — иначе -Wunused-function.
#if !defined(CONFIG_CCT_ROLE_NODE)
static bool input_edge(const cct_config_t *cfg, const bool filtered[INPUT_COUNT])
{
    bool used[INPUT_COUNT] = {false};
    for (int i = 0; i < (int)cfg->scenes.count; ++i) {
        const int ch = scenes_channel(&cfg->scenes.items[i]);
        if (ch >= 0) {
            used[ch] = true;
        }
    }
    bool edge = false;
    for (int i = 0; i < INPUT_COUNT; ++i) {
        if (used[i] && (uint8_t)filtered[i] != s_prev_filtered[i]) {
            edge = true;
        }
        s_prev_filtered[i] = filtered[i] ? 1u : 0u;
    }
    return edge;
}
#endif

#if defined(CONFIG_CCT_ROLE_NODE)
static bool scenes_have_pins(const cct_scenes_t *s)
{
    for (int i = 0; i < (int)s->count; ++i) {
        if (s->items[i].pin != CCT_PIN_NONE) {
            return true;
        }
    }
    return false;
}
#endif

static void log_simulation(uint8_t mask, uint8_t present, uint32_t left, uint8_t *prev)
{
    if (mask != *prev) {
        ESP_LOGW(TAG, "input simulation %s: mask=0x%x present=0x%x left=%" PRIu32
                      " ms (§16.8)",
                 (mask != 0u) ? "on" : "off", (unsigned)mask, (unsigned)present, left);
        *prev = mask;
    }
}

#if !defined(CONFIG_CCT_ROLE_NODE)
static void input_task(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    TickType_t last_wake = xTaskGetTickCount();
    const cct_config_t *cfg = config_get();
    input_filters_init(cfg, false);
    for (int i = 0; i < INPUT_COUNT; ++i) {
        hold_init(&s_hold[i]);
        s_prev_filtered[i] = 0;
    }
    s_reconfig = false;

    const uint32_t settle_ticks =
        ((uint32_t)cfg->input_window_ms + (uint32_t)cfg->input_confirm_ms) / CCT_INPUT_TICK_MS;
    uint32_t ticks = 0;
    bool published = false;
    uint8_t prev_sim = 0;
    uint8_t prev_scene = CCT_SCENE_OFF;
    cct_target_t prev_target;
    memset(&prev_target, 0, sizeof(prev_target));

    for (;;) {
        cfg = config_get();

        if (s_reconfig) {
            input_filters_init(cfg, true);
            s_reconfig = false;
            ESP_LOGI(TAG, "filter reconfigured: win=%ums density=%u%% confirm=%ums",
                     (unsigned)cfg->input_window_ms, (unsigned)cfg->in_density_pct,
                     (unsigned)cfg->input_confirm_ms);
        }

        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        input_status_t st;
        memset(&st, 0, sizeof(st));
        bool filtered[INPUT_COUNT];
        bool active[INPUT_COUNT];
        poll_inputs(cfg, now_ms, &st, filtered, active);
        log_simulation(st.sim_mask, st.sim_present, st.sim_remaining_ms, &prev_sim);

        // Ручная сцена могла исчезнуть после правки списка. Защёлка хранит
        // приоритет, поэтому добавление/удаление ЧУЖИХ сцен её не трогает;
        // снимаем только если приоритет самой ручной сцены пропал.
        portENTER_CRITICAL(&s_mux);
        const uint8_t manual_prio = s_manual_prio;
        portEXIT_CRITICAL(&s_mux);
        uint8_t manual = (uint8_t)scenes_by_prio(&cfg->scenes, manual_prio);
        if (manual_prio != 0u && manual == 0u) {
            portENTER_CRITICAL(&s_mux);
            if (s_manual_prio == manual_prio) {
                s_manual_prio = 0;
            }
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGW(TAG, "manual scene (prio %u) is gone: latch released",
                     (unsigned)manual_prio);
        }
        // Любое изменение сигнала на пине, за которым закреплена сцена, снимает
        // и принудительное гашение (§9.6), и свежесть ручного выбора: дальше
        // снова решает приоритет, а ручная сцена остаётся защёлкнутой (§7.1).
        // Флаги читаем до снятия: по ним видно, что именно было снято (для лога),
        // а нажатие, пришедшее в этом же тике, не теряется — оно ставит флаги
        // заново под тем же мьютексом.
        const bool edge = input_edge(cfg, filtered);

        bool off;
        bool hold;
        portENTER_CRITICAL(&s_mux);
        off = s_off_forced;
        hold = s_manual_override;
        if (edge) {
            s_off_forced = false;
            s_manual_override = false;
        }
        portEXIT_CRITICAL(&s_mux);

        if (edge) {
            if (off) {
                ESP_LOGW(TAG, "input changed: forced off released (§9)");
            }
            if (hold) {
                ESP_LOGD(TAG, "input changed: manual pick released, priorities apply");
            }
            off = false;
            hold = false;
        }

        const uint8_t scene = (uint8_t)logic_pick(&cfg->scenes, active, off, (int)manual, hold);
        uint8_t warm_pct = 0;
        uint8_t cool_pct = 0;
        logic_scene_levels(scene, &cfg->scenes, &warm_pct, &cool_pct);

        st.scene = scene;
        st.manual = manual;
        st.off_forced = off;
        s_last_scene = scene;

        if (ticks < settle_ticks) {
            ++ticks;
        }

        const bool levels_changed =
            (warm_pct != prev_target.warm_pct) || (cool_pct != prev_target.cool_pct);
        if (ticks >= settle_ticks && (!published || scene != prev_scene || levels_changed)) {
            cct_target_t target;
            memset(&target, 0, sizeof(target));
            target.scene = scene;
            target.warm_pct = warm_pct;
            target.cool_pct = cool_pct;
            // Откуда идём: до первой публикации считаем, что из OFF — тогда время
            // берётся у сцены-цели, как и для любого включения (§9.5 п.2).
            const int from = published ? prev_scene : CCT_SCENE_OFF;
            if (from == scene) {
                target.fade_ms = cfg->fade.shift_ms;  // сменились только уровни
            } else {
                target.fade_ms =
                    (uint16_t)logic_fade_ms(from, scene, &cfg->fade, &cfg->scenes);
            }
            logic_transition_curves(from, scene, &cfg->scenes, &target.curve_up,
                                    &target.curve_down);

            (void)xQueueOverwrite(s_fade_q, &target);
            (void)xQueueOverwrite(s_link_q, &target);

            ESP_LOGD(TAG,
                     "scene %u->%u a0=%d a1=%d a2=%d a3=%d a4=%d a5=%d warm=%u cool=%u "
                     "fade=%u curve=%u/%u",
                     (unsigned)prev_scene, (unsigned)scene, (int)active[0], (int)active[1],
                     (int)active[2], (int)active[3], (int)active[4], (int)active[5],
                     (unsigned)warm_pct, (unsigned)cool_pct, (unsigned)target.fade_ms,
                     (unsigned)target.curve_up, (unsigned)target.curve_down);

            prev_scene = scene;
            prev_target = target;
            published = true;
            st.settled = true;
        } else {
            st.settled = published;
        }

        portENTER_CRITICAL(&s_mux);
        s_status = st;
        portEXIT_CRITICAL(&s_mux);

        esp_task_wdt_reset();
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(CCT_INPUT_TICK_MS));
    }
}
#else
static void input_task_node(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    TickType_t last_wake = xTaskGetTickCount();
    const cct_config_t *cfg = config_get();
    input_filters_init(cfg, false);
    for (int i = 0; i < INPUT_COUNT; ++i) {
        hold_init(&s_hold[i]);
        s_prev_filtered[i] = 0;
    }
    s_reconfig = false;

    const uint32_t settle_ticks =
        ((uint32_t)cfg->input_window_ms + (uint32_t)cfg->input_confirm_ms) / CCT_INPUT_TICK_MS;
    const uint32_t started_ms = (uint32_t)(esp_timer_get_time() / 1000);

    uint32_t ticks = 0;
    bool published = false;
    bool local_mode = false;
    uint8_t prev_sim = 0;
    uint32_t lost_since = 0;
    cct_target_t prev;
    memset(&prev, 0, sizeof(prev));

    for (;;) {
        cfg = config_get();

        if (s_reconfig) {
            input_filters_init(cfg, true);
            s_reconfig = false;
            ESP_LOGI(TAG, "filter reconfigured: win=%ums density=%u%% confirm=%ums",
                     (unsigned)cfg->input_window_ms, (unsigned)cfg->in_density_pct,
                     (unsigned)cfg->input_confirm_ms);
        }

        const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        input_status_t st;
        memset(&st, 0, sizeof(st));
        bool filtered[INPUT_COUNT];
        bool active[INPUT_COUNT];
        poll_inputs(cfg, now, &st, filtered, active);
        log_simulation(st.sim_mask, st.sim_present, st.sim_remaining_ms, &prev_sim);

        const uint8_t local_scene = (uint8_t)logic_pick(&cfg->scenes, active, false, 0, false);
        uint8_t local_warm = 0;
        uint8_t local_cool = 0;
        logic_scene_levels(local_scene, &cfg->scenes, &local_warm, &local_cool);

        link_remote_status_t rs;
        link_get_remote(&rs);

        // §16.7: «mode» — то, что реально применено. Пока Node слушает Hub,
        // это принятая от него сцена, а не локальный резерв по своим пинам;
        // иначе /status показывал OFF при горящей ленте.
        const uint8_t shown_scene =
            (rs.online && rs.mode <= CCT_SCENES_MAX) ? rs.mode : local_scene;
        st.scene = shown_scene;
        st.manual = 0;
        st.off_forced = false;
        s_last_scene = shown_scene;

        if (ticks < settle_ticks) {
            ++ticks;
        }
        const bool settled = (ticks >= settle_ticks);

        cct_target_t target;
        memset(&target, 0, sizeof(target));
        bool want = false;

        if (rs.online) {
            if (local_mode) {
                ESP_LOGW(TAG, "hub is back (id=%u): remote control restored",
                         (unsigned)rs.hub_id);
                local_mode = false;
            }
            lost_since = 0;
            target.scene = rs.mode;
            target.warm_pct = rs.warm;
            target.cool_pct = rs.cool;
            target.fade_ms = rs.fade_ms;
            target.curve_up = rs.curve_up;
            target.curve_down = rs.curve_down;
            want = true;
        } else {
            if (rs.valid) {
                if (lost_since == 0u) {
                    lost_since = now;
                    ESP_LOGW(TAG, "hub link lost: holding last state, scanning channel");
                }
            } else if (lost_since == 0u) {
                lost_since = started_ms;
            }

            const uint32_t lost_for = now - lost_since;
            if (!local_mode && cfg->node_fallback_ms != 0u &&
                lost_for >= cfg->node_fallback_ms) {
                local_mode = true;
                if (scenes_have_pins(&cfg->scenes)) {
                    ESP_LOGW(TAG, "no hub for %" PRIu32 " ms: local inputs take over",
                             lost_for);
                } else {
                    ESP_LOGW(TAG, "no hub for %" PRIu32
                                  " ms: no local scenes, holding last state",
                             lost_for);
                }
            }
            // Без своих сцен Node не может решать — держит последнее состояние.
            if (local_mode && settled && scenes_have_pins(&cfg->scenes)) {
                target.scene = local_scene;
                target.warm_pct = local_warm;
                target.cool_pct = local_cool;
                const int from = published ? prev.scene : CCT_SCENE_OFF;
                target.fade_ms =
                    (uint16_t)((local_scene != from)
                                   ? logic_fade_ms(from, local_scene, &cfg->fade, &cfg->scenes)
                                   : cfg->fade.shift_ms);
                logic_transition_curves(from, local_scene, &cfg->scenes, &target.curve_up,
                                        &target.curve_down);
                want = true;
            }
        }

        const bool changed = want && (!published || target.scene != prev.scene ||
                                      target.warm_pct != prev.warm_pct ||
                                      target.cool_pct != prev.cool_pct);
        if (changed) {
            (void)xQueueOverwrite(s_fade_q, &target);
            prev = target;
            published = true;
            ESP_LOGD(TAG, "node target scene=%u warm=%u cool=%u fade=%u local=%d",
                     (unsigned)target.scene, (unsigned)target.warm_pct,
                     (unsigned)target.cool_pct, (unsigned)target.fade_ms, (int)local_mode);
        }
        st.settled = published;

        portENTER_CRITICAL(&s_mux);
        s_status = st;
        portEXIT_CRITICAL(&s_mux);

        esp_task_wdt_reset();
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(CCT_INPUT_TICK_MS));
    }
}
#endif

esp_err_t input_init(QueueHandle_t fade_q, QueueHandle_t link_q)
{
    if (fade_q == NULL || link_q == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_fade_q = fade_q;
    s_link_q = link_q;
    s_last_scene = CCT_SCENE_OFF;
    s_manual_prio = 0;
    s_manual_override = false;
    s_off_forced = false;
    s_reconfig = true;
    sim_init(&s_sim);

    input_setup_gpio();
    for (int i = 0; i < INPUT_COUNT; ++i) {
        hold_init(&s_hold[i]);
        s_prev_filtered[i] = 0;
    }

    const BaseType_t ok =
#if defined(CONFIG_CCT_ROLE_NODE)
        xTaskCreate(input_task_node, "input_task", 3072 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 4,
                    NULL);
#else
        xTaskCreate(input_task, "input_task", 3072 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 4, NULL);
#endif
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "cannot create input_task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
