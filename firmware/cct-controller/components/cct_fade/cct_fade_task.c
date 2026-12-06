// fade_task (§9, §15.2): тик 20 мс, оба канала обновляются одновременно с
// одинаковыми t_start и t_dur (§9.3 п.1), запись в LEDC — только при изменении
// уровня (§9.3 п.10).

#include "cct_fade_task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/task.h"

#include "cct_config.h"
#include "cct_fade.h"
#include "cct_pwm.h"

static const char *TAG = "fade";

#define FADE_TICK_MS 20

static fade_ch_t s_warm;
static fade_ch_t s_cool;
static QueueHandle_t s_q;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static cct_target_t s_target;
static bool s_have_target;
static bool s_running;
static volatile bool s_pwm_reconfig;

// Мигание (§10.9). Запрос пишется из другой задачи, поэтому поля под
// s_mux; исполнение (фазы) живёт только в fade_task и под тем же s_mux.
static volatile bool s_blink_req;
static volatile uint8_t s_blink_count;
static volatile uint16_t s_blink_half_ms;
static bool s_blink_active;
static bool s_blink_on;
static uint8_t s_blink_left;
static uint16_t s_blink_half;
static uint32_t s_blink_next_ms;

// Вызывается только из fade_task под s_mux. Возвращает true, если начался новый
// переход из покоя. Логировать ЗДЕСЬ нельзя: вызов идёт при запрещённых
// прерываниях, а esp_log() берёт рекурсивный мьютекс, и libc зовёт abort()
// (locks.c: «recursive mutexes make no sense in ISR context»). Поэтому решение
// возвращается наружу, а ESP_LOGD печатается после portEXIT_CRITICAL.
static bool fade_apply_target(const cct_target_t *t)
{
    const uint32_t now_us = (uint32_t)esp_timer_get_time();
    const uint32_t dur_us = (uint32_t)t->fade_ms * 1000u;

    // §9.3 п.9: неизменившаяся целевая пара не перезапускает переход. Сравнение
    // здесь — вторая линия защиты: input_task тоже не публикует дубликаты.
    if (s_have_target && s_target.warm_pct == t->warm_pct && s_target.cool_pct == t->cool_pct) {
        return false;
    }

    const bool was_running = fade_is_running(&s_warm) || fade_is_running(&s_cool);
    // Форма перехода — по направлению канала (§9.7): растущий идёт по curve_up,
    // гасящий — по curve_down. При равных уровнях канал не движется, и кривая на
    // него не влияет. Оба канала получают один и тот же момент старта и одну
    // длительность.
    const int32_t warm_tgt = cct_pct_to_pm(t->warm_pct);
    const int32_t cool_tgt = cct_pct_to_pm(t->cool_pct);
    const uint8_t warm_curve = (warm_tgt < s_warm.cur) ? t->curve_down : t->curve_up;
    const uint8_t cool_curve = (cool_tgt < s_cool.cur) ? t->curve_down : t->curve_up;
    fade_set_target(&s_warm, warm_tgt, dur_us, warm_curve, now_us);
    fade_set_target(&s_cool, cool_tgt, dur_us, cool_curve, now_us);

    s_target = *t;
    s_have_target = true;

    return !was_running;
}

static void fade_task(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    TickType_t last_wake = xTaskGetTickCount();

    for (;;) {
        if (s_pwm_reconfig) {
            s_pwm_reconfig = false;
            const cct_config_t *cfg = config_get();
            const esp_err_t err = pwm_init(cfg->pwm_frequency, cfg->pwm_resolution, cfg->gamma_on);
            if (err != ESP_OK) {
                // pwm_init() уже обнулил трекеры скважности, поэтому повторная
                // запись текущих уровней обязательна: иначе канал, который
                // успел получить duty = 0, останется тёмным до смены цели.
                ESP_LOGE(TAG, "pwm reinit failed: %s", esp_err_to_name(err));
                pwm_apply_level(s_warm.cur, s_cool.cur);
            } else {
                // §8.4: изменять частоту/разрядность можно только с пересчётом
                // гамма-таблицы. Уровни (‰) не меняются, поэтому переход
                // продолжается с того же места.
                ESP_LOGI(TAG, "pwm reconfigured: %lu Hz, %u bit, gamma=%d",
                         (unsigned long)cfg->pwm_frequency, (unsigned)cfg->pwm_resolution,
                         (int)cfg->gamma_on);
                pwm_apply_level(s_warm.cur, s_cool.cur);
            }
        }

        cct_target_t t;
        // Неблокирующее чтение: период задачи задан vTaskDelayUntil (§9.3 п.6),
        // задержка реакции ≤ 20 мс — в бюджете 250 мс (§6.3).
        const bool has_target = (xQueueReceive(s_q, &t, 0) == pdTRUE);

        // Состояние каналов меняется только здесь и только под критической
        // секцией: CLI (`mode`) читает те же поля из другой задачи. Внутри
        // секции — только целочисленная арифметика, без блокирующих вызовов.
        portENTER_CRITICAL(&s_mux);
        bool started = false;
        if (has_target) {
            started = fade_apply_target(&t);
        }
        const bool was_running = s_running;
        const uint32_t now_us = (uint32_t)esp_timer_get_time();
        const int32_t warm = fade_update(&s_warm, now_us);
        const int32_t cool = fade_update(&s_cool, now_us);
        s_running = fade_is_running(&s_warm) || fade_is_running(&s_cool);
        const bool finished = was_running && !s_running;

        // Мигание (§10.9) перекрывает выход, но не состояние переходов:
        // fade_update продолжает считать уровни, поэтому после последней вспышки
        // свет возвращается сам, без отдельного «восстановления цели».
        const uint32_t now_ms = now_us / 1000u;
        if (s_blink_req) {
            s_blink_req = false;
            s_blink_active = true;
            s_blink_on = true;
            const uint8_t count = (s_blink_count == 0u) ? 1u : s_blink_count;
            s_blink_left = (uint8_t)(count * 2u);  // вкл + выкл на каждую вспышку
            s_blink_half = (s_blink_half_ms == 0u) ? 1u : s_blink_half_ms;
            s_blink_next_ms = now_ms + s_blink_half;
        }
        if (s_blink_active && (int32_t)(now_ms - s_blink_next_ms) >= 0) {
            s_blink_on = !s_blink_on;
            if (s_blink_left > 0u) {
                --s_blink_left;
            }
            s_blink_next_ms = now_ms + s_blink_half;
            if (s_blink_left == 0u) {
                s_blink_active = false;
                s_blink_on = false;
            }
        }
        const int32_t out_warm = s_blink_active ? (s_blink_on ? CCT_LEVEL_MAX : 0) : warm;
        const int32_t out_cool = s_blink_active ? (s_blink_on ? CCT_LEVEL_MAX : 0) : cool;
        portEXIT_CRITICAL(&s_mux);

        pwm_apply_level(out_warm, out_cool);

        if (started) {
            ESP_LOGD(TAG, "start scene=%u warm=%u cool=%u dur=%ums curve=%s/%s", (unsigned)t.scene,
                     (unsigned)t.warm_pct, (unsigned)t.cool_pct, (unsigned)t.fade_ms,
                     fade_curve_name(s_warm.curve), fade_curve_name(s_cool.curve));
        }
        if (finished) {
            ESP_LOGD(TAG, "end warm=%ld cool=%ld", (long)warm, (long)cool);
        }

        esp_task_wdt_reset();
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(FADE_TICK_MS));
    }
}

esp_err_t fade_task_init(QueueHandle_t fade_q)
{
    if (fade_q == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_q = fade_q;
    fade_init(&s_warm);
    fade_init(&s_cool);
    s_have_target = false;
    s_running = false;
    pwm_apply_level(0, 0);

    const BaseType_t ok =
        xTaskCreate(fade_task, "fade_task", 3072 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 5, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "cannot create fade_task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void fade_task_get_levels(int32_t *warm_pm, int32_t *cool_pm, bool *running)
{
    portENTER_CRITICAL(&s_mux);
    if (warm_pm != NULL) {
        *warm_pm = s_warm.cur;
    }
    if (cool_pm != NULL) {
        *cool_pm = s_cool.cur;
    }
    if (running != NULL) {
        *running = s_running;
    }
    portEXIT_CRITICAL(&s_mux);
}

void fade_task_note_pwm_reconfig(void)
{
    s_pwm_reconfig = true;
}

void fade_task_blink(uint8_t count, uint16_t half_ms)
{
    portENTER_CRITICAL(&s_mux);
    s_blink_count = count;
    s_blink_half_ms = half_ms;
    s_blink_req = true;
    portEXIT_CRITICAL(&s_mux);
}

void fade_task_get_target(uint8_t *warm_pct, uint8_t *cool_pct, uint16_t *fade_ms)
{
    portENTER_CRITICAL(&s_mux);
    if (warm_pct != NULL) {
        *warm_pct = s_target.warm_pct;
    }
    if (cool_pct != NULL) {
        *cool_pct = s_target.cool_pct;
    }
    if (fade_ms != NULL) {
        *fade_ms = s_target.fade_ms;
    }
    portEXIT_CRITICAL(&s_mux);
}
