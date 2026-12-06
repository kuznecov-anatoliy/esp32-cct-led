// Индикация состояния на встроенных светодиодах платы (§5.5).
//
// Синий светодиод (GPIO15) — единственный светодиод, которым прошивка может
// управлять без драйверов: он висит на обычном пине, анодом на 3,3 В. Логика
// узоров живёт в cct_led_pattern.c и покрыта хост-тестами; здесь — железо:
// пин, задача, ручной режим и однократное гашение WS2812B.

#include "cct_status.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "cct_config.h"
#include "cct_link.h"
#include "cct_wifi.h"

static const char *TAG = "led";

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile cct_led_force_t s_force;
static volatile cct_led_state_t s_state;

// Однократная серия поверх состояния: подтверждение привязки или тестовое
// мигание MSG_BLINK. Обе означают одно и то же — «показывай этот узор от такого
// момента столько-то», — поэтому живут в одной записи: кто записал позже, тот и
// виден. Так привязка и мигание не накладываются друг на друга.
typedef struct {
    bool active;
    uint32_t from;
    uint32_t duration_ms;
    cct_led_pattern_t pattern;
} led_episode_t;

static led_episode_t s_episode;

// Переход «не привязан → привязан» на Node: подтверждение показывается один раз
// на привязку, поэтому нужен предыдущий снимок, а не текущее состояние.
static bool s_last_bound;
static uint32_t s_state_since;
// Wi-Fi опрашивается редко: wifi_get_status() при подключённой станции зовёт
// esp_wifi_sta_get_ap_info(), а задача просыпается каждые 5 мс — 200 раз в
// секунду дёргать Wi-Fi API незачем (§15.3).
static uint32_t s_wifi_poll_ms;
static bool s_wifi_offline;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// Уровень пина для «горит / не горит». Светодиод подключён анодом к 3,3 В,
// поэтому свечение — это низкий уровень.
static int led_out_level(bool on)
{
#if CCT_STATUS_LED_ACTIVE_LOW
    return on ? 0 : 1;
#else
    return on ? 1 : 0;
#endif
}

static void led_write(bool on)
{
    (void)gpio_set_level((gpio_num_t)CCT_STATUS_LED_GPIO, led_out_level(on));
}

// Кадр из 24 нулей гасит встроенный WS2812B. Разрядность RMT — 100 нс на тик,
// бит «0» = 0,4 мкс высокого + 0,9 мкс низкого (допуски WS2812B: 0,4 ± 0,15 и
// 0,85 ± 0,15 мкс). Всё остальное время линия должна стоять в нуле.
static esp_err_t rgb_dark(void)
{
#if !CCT_STATUS_RGB_DARK
    return ESP_ERR_NOT_SUPPORTED;
#else
    const rmt_tx_channel_config_t cfg = {
        .gpio_num = (gpio_num_t)CCT_STATUS_RGB_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000u,
        .mem_block_symbols = 64,
        .trans_queue_depth = 1,
    };
    rmt_channel_handle_t chan = NULL;
    esp_err_t err = rmt_new_tx_channel(&cfg, &chan);
    if (err != ESP_OK) {
        return err;
    }

    // Структура настроек копирующего кодера пустая (C23: {} — пустой инициализатор).
    const rmt_copy_encoder_config_t enc_cfg = {};
    rmt_encoder_handle_t enc = NULL;
    err = rmt_new_copy_encoder(&enc_cfg, &enc);
    if (err != ESP_OK) {
        (void)rmt_del_channel(chan);
        return err;
    }

    // Поля символа: младшие 16 бит — level0/duration0, старшие 16 — level1/
    // duration1. Для «0»: 4 тика высокого, 9 тиков низкого.
    rmt_symbol_word_t bits[24];
    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); ++i) {
        const uint32_t high = (uint32_t)(uint16_t)((1u << 15) | 4u);
        const uint32_t low = (uint32_t)(uint16_t)9u;
        bits[i].val = high | (low << 16);
    }

    err = rmt_enable(chan);
    if (err == ESP_OK) {
        const rmt_transmit_config_t tx = {.loop_count = 0};
        err = rmt_transmit(chan, enc, bits, sizeof(bits), &tx);
        if (err == ESP_OK) {
            err = rmt_tx_wait_all_done(chan, 100);
        }
        (void)rmt_disable(chan);
    }
    (void)rmt_del_encoder(enc);
    (void)rmt_del_channel(chan);

    // Удаление канала отпускает пин (gpio_output_disable): он снова «в воздухе»
    // и опять начнёт ловить помеху — ровно то, из-за чего светодиод мерцал.
    // Забираем его себе: уровень пишем до включения выхода, чтобы на линии
    // данных не появилось лишнего фронта.
    gpio_set_level((gpio_num_t)CCT_STATUS_RGB_GPIO, 0);
    const esp_err_t dir = gpio_set_direction((gpio_num_t)CCT_STATUS_RGB_GPIO, GPIO_MODE_OUTPUT);
    if (err == ESP_OK) {
        err = dir;
    }
    return err;
#endif
}

esp_err_t status_init(void)
{
    // Уровень выставляется до включения выхода — тот же приём, что в
    // pwm_prepare_pins(): иначе на пине успевает появиться импульс.
    gpio_set_level((gpio_num_t)CCT_STATUS_LED_GPIO, led_out_level(false));
    const esp_err_t err = gpio_set_direction((gpio_num_t)CCT_STATUS_LED_GPIO, GPIO_MODE_OUTPUT);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "status led GPIO%d: %s", CCT_STATUS_LED_GPIO, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "status led GPIO%d, active %s, tick %u ms", CCT_STATUS_LED_GPIO,
             CCT_STATUS_LED_ACTIVE_LOW ? "low" : "high", (unsigned)CCT_STATUS_TICK_MS);

    const esp_err_t rgb = rgb_dark();
    if (rgb == ESP_OK) {
        ESP_LOGI(TAG, "rgb led GPIO%d cleared (WS2812B, 24 zero bits)", CCT_STATUS_RGB_GPIO);
    } else {
        ESP_LOGW(TAG, "rgb led GPIO%d not cleared: %s, it may flicker on noise",
                 CCT_STATUS_RGB_GPIO, esp_err_to_name(rgb));
    }
    return err;
}

void status_note_bind_ok(void)
{
    led_episode_t ep;
    ep.active = true;
    ep.from = now_ms();
    ep.duration_ms = CCT_LED_SUCCESS_MS;
    ep.pattern = *cct_led_success_pattern();

    portENTER_CRITICAL(&s_mux);
    s_episode = ep;
    portEXIT_CRITICAL(&s_mux);
}

void status_note_blink(uint8_t count, uint16_t half_ms)
{
    led_episode_t ep;
    ep.active = true;
    ep.from = now_ms();
    ep.duration_ms = cct_led_blink_pattern(&ep.pattern, count, half_ms);

    portENTER_CRITICAL(&s_mux);
    s_episode = ep;
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "blink %u x %u ms on the plate led", (unsigned)count, (unsigned)half_ms);
}

// Снимок входных данных. Ничего не блокирует дольше десятков микросекунд:
// wifi_get_status() и link_get_remote() — копии под своими блокировками.
static void collect(cct_led_inputs_t *in, uint32_t now)
{
    memset(in, 0, sizeof(*in));

    // Офлайн-режим при заданном SSID — это потеря сети, а не штатная работа без
    // роутера (§11.3): у модуля с пустым SSID Wi-Fi не нужен вообще.
    if ((uint32_t)(now - s_wifi_poll_ms) >= CCT_STATUS_WIFI_POLL_MS) {
        s_wifi_poll_ms = now;
        wifi_status_t ws;
        wifi_get_status(&ws);
        const cct_config_t *cfg = config_get();
        s_wifi_offline = ws.offline && (cfg->wifi_ssid[0] != '\0');
    }
    in->wifi_offline = s_wifi_offline;

    in->node = (config_build_role() == CCT_ROLE_NODE);
    if (!in->node) {
        in->pairing = link_search_active();
        return;
    }

    in->bound = link_node_bound();
    link_remote_status_t remote;
    link_get_remote(&remote);
    in->online = remote.online;
    // Окно привязки: Node услышал объявление Hub и ждёт BIND (§10.12).
    in->pairing = (remote.hold_ms > 0u) && !in->bound;
}

static void status_task(void *arg)
{
    (void)arg;
    for (;;) {
        const uint32_t now = now_ms();

        cct_led_inputs_t in;
        collect(&in, now);

        if (in.node && in.bound != s_last_bound) {
            s_last_bound = in.bound;
            if (in.bound) {
                status_note_bind_ok();
            }
        }

        const cct_led_state_t next = cct_led_pick_state(&in);
        if (next != s_state) {
            ESP_LOGI(TAG, "state %s -> %s", cct_led_state_name(s_state), cct_led_state_name(next));
            s_state = next;
            s_state_since = now;
        }

        const cct_led_pattern_t *pattern = cct_led_pattern_for(s_state);
        uint32_t t = now - s_state_since;

        // Однократная серия важнее состояния: она короткая и должна быть видна
        // целиком, иначе наблюдатель не отличит её от штатного импульса.
        led_episode_t episode;
        portENTER_CRITICAL(&s_mux);
        episode = s_episode;
        if (episode.active && (uint32_t)(now - episode.from) >= episode.duration_ms) {
            s_episode.active = false;
            episode.active = false;
        }
        portEXIT_CRITICAL(&s_mux);
        if (episode.active) {
            pattern = &episode.pattern;
            t = now - episode.from;
        }

        bool on = cct_led_level(pattern, t);
        switch (s_force) {
        case CCT_LED_FORCE_ON:
            on = true;
            break;
        case CCT_LED_FORCE_OFF:
            on = false;
            break;
        default:
            break;
        }
        led_write(on);

        vTaskDelay(pdMS_TO_TICKS(CCT_STATUS_TICK_MS));
    }
}

esp_err_t status_start(void)
{
    // Привязанный на старте Node не должен мигать «только что привязался».
    s_last_bound = link_node_bound();
    s_state = CCT_LED_STATE_NORMAL;
    s_state_since = now_ms();

    const BaseType_t ok = xTaskCreate(status_task, "status_task",
                                      3072 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 2, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "cannot create status_task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

cct_led_state_t status_state(void)
{
    return s_state;
}

const cct_led_pattern_t *status_pattern(void)
{
    return cct_led_pattern_for(s_state);
}

void status_set_force(cct_led_force_t mode)
{
    s_force = mode;
    ESP_LOGI(TAG, "manual mode %s", (mode == CCT_LED_FORCE_ON)   ? "on"
                                   : (mode == CCT_LED_FORCE_OFF) ? "off"
                                                                 : "auto");
}

cct_led_force_t status_force(void)
{
    return s_force;
}
