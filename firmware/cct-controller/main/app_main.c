// CCT-контроллер на ESP32-C6: точка входа и супервизия (§14.1, §15.2).
//
// Порядок инициализации строго по §14.1:
//   1. GPIO PWM → 0 (до LEDC и до всего остального);
//   2. NVS → RAM-конфигурация;
//   3. LEDC, скважность 0;
//   4. входы, окно фильтра заполнено нулями;
//   5. Wi-Fi (асинхронно) и ESP-NOW;
//   6. первый расчёт режима — в input_task после заполнения окна и подтверждения;
//   7. первое применение сцены с fade_in_ms;
//   8. немедленный MSG_CMD пирам — очередь уже содержит цель, link_task отправит
//      её первым же получением, не дожидаясь heartbeat;
//   9. подтверждение нового образа в PENDING_VERIFY через 10 с.
//
// Роль Node проходит те же шаги, но источник цели — не собственные входы, а
// принятые команды Hub (§10.1, docs/NODE.md). Отличия:
//   * шаг 6 выполняется по первому валидному кадру, а не по окну фильтра;
//   * OTA-сервера нет (§1.3 — Node не обновляется по Wi-Fi);
//   * собственные входы управляют лентой только в локальном режиме, то есть если
//     Hub не найден дольше node_fallback_ms.

#include <inttypes.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "cct_cli.h"
#include "cct_config.h"
#include "cct_diag.h"
#include "cct_fade_task.h"
#include "cct_input.h"
#include "cct_link.h"
#include "cct_ota.h"
#include "cct_pwm.h"
#include "cct_provision.h"
#include "cct_status.h"
#include "cct_web.h"
#include "cct_wifi.h"

static const char *TAG = "app";

#define DIAG_TASK_PERIOD_MS 1000
#define HEAP_WARN_THRESHOLD 20480u

static QueueHandle_t s_fade_q;
static QueueHandle_t s_link_q;

// --- Реакция на изменение конфигурации ---------------------------------------
// Обработчик вызывается синхронно из задачи, изменившей параметр (CLI, OTA),
// поэтому только выставляет флаги: переинициализацию выполняют владельцы
// ресурсов (input_task и fade_task).

static void on_config_change(const char *name, void *ctx)
{
    (void)ctx;
    const cct_config_t *cfg = config_get();

    if (name == NULL) {
        // cfg reload / cfg reset: изменилось всё.
        input_note_reconfig();
        fade_task_note_pwm_reconfig();
        esp_log_level_set("*", (esp_log_level_t)cfg->log_level);
        (void)link_rebuild_peers();
        return;
    }

    if (strcmp(name, "input_window_ms") == 0 || strcmp(name, "input_confirm_ms") == 0 ||
        strcmp(name, "in_density_pct") == 0) {
        input_note_reconfig();
    } else if (strcmp(name, "pwm_frequency") == 0 || strcmp(name, "pwm_resolution") == 0 ||
               strcmp(name, "gamma_on") == 0) {
        fade_task_note_pwm_reconfig();
    } else if (strcmp(name, "log_level") == 0) {
        esp_log_level_set("*", (esp_log_level_t)cfg->log_level);
    }
    // Сцены (уровни, пины, приоритеты) и node_fallback_ms применяются
    // автоматически: input_task читает конфигурацию каждый тик (§7.3 п.3).
}

// --- Диагностика -------------------------------------------------------------

static void diag_task(void *arg)
{
    (void)arg;
    for (;;) {
        const uint32_t free_heap = diag_heap_free();
        if (free_heap < HEAP_WARN_THRESHOLD) {
            ESP_LOGW(TAG, "heap low: free=%" PRIu32 " min=%" PRIu32, free_heap, diag_heap_min());
        } else {
            ESP_LOGD(TAG, "heap free=%" PRIu32 " min=%" PRIu32 " uptime=%" PRIu32 "s", free_heap,
                     diag_heap_min(), diag_uptime_s());
        }
        // diag_task НЕ подписан на TWDT (§17): иначе он кормил бы watchdog на
        // границе таймаута и маскировал зависание горячих задач.
        vTaskDelay(pdMS_TO_TICKS(DIAG_TASK_PERIOD_MS));
    }
}

static void configure_twdt(void)
{
    const esp_task_wdt_config_t cfg = {
        .timeout_ms = 5000,
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    esp_err_t err = esp_task_wdt_reconfigure(&cfg);
    if (err == ESP_ERR_INVALID_STATE) {
        err = esp_task_wdt_init(&cfg);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "twdt setup: %s", esp_err_to_name(err));
    } else {
        // Состав подписчиков одинаков в обеих ролях: input_task, fade_task,
        // link_task. На Node link_task выполняет супервизию связи и поиск канала.
        ESP_LOGI(TAG, "twdt 5000 ms, subscribers: input_task, fade_task, link_task");
    }
}

static void log_banner(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const cct_config_t *cfg = config_get();
    const pwm_info_t *pwm = pwm_info();
    wifi_status_t wifi;
    wifi_get_status(&wifi);

    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);

    // §18 п.2: обязательный набор сообщений при старте.
    ESP_LOGI(TAG, "cct-controller ver=%s prj=%s slot=%s", desc->version, desc->project_name,
             (running != NULL) ? running->label : "?");
    ESP_LOGI(TAG, "role=%s (source=build) device_id=%u mac=%02x:%02x:%02x:%02x:%02x:%02x",
             config_role_name(config_build_role()), (unsigned)cfg->device_id, mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "pwm freq=%" PRIu32 " actual=%" PRIu32 " bits=%u clk=pll80m gamma=%d", pwm->freq_hz,
             pwm->actual_hz, (unsigned)pwm->bits, (int)pwm->gamma_on);
    ESP_LOGI(TAG, "fade in/shift=%u/%u ms", (unsigned)cfg->fade.in_ms,
             (unsigned)cfg->fade.shift_ms);
    for (int i = 0; i < (int)cfg->scenes.count; ++i) {
        const cct_scene_cfg_t *sc = &cfg->scenes.items[i];
        ESP_LOGI(TAG, "scene %d '%s' prio=%u %u/%u pin=%d hold=%" PRIu32 " out=%u", i + 1, sc->name,
                 (unsigned)sc->priority, (unsigned)sc->warm, (unsigned)sc->cool, (int)sc->pin,
                 sc->hold_ms, (unsigned)sc->fade_out_ms);
    }
    if (cfg->scenes.count == 0u) {
        ESP_LOGI(TAG, "scenes: none, create them in the web interface");
    }
    if (wifi.connected) {
        ESP_LOGI(TAG, "wifi connected ssid='%s' ch=%u", wifi.ssid, (unsigned)wifi.channel);
    } else if (wifi.offline) {
        ESP_LOGI(TAG, "wifi offline mode, esp-now channel=%u", (unsigned)cfg->espnow_ch);
    } else {
        ESP_LOGI(TAG, "wifi connecting ssid='%s'", cfg->wifi_ssid);
    }

    // §16.5 п.1: если версия собрана без суффикса роли, OTA отвергнет свой же
    // образ (§16.3 п.4) — предупреждаем сразу, а не при первом обновлении.
    // С 1.9.1 сервер OTA есть у обеих ролей, поэтому проверка общая. Суффиксы
    // прежних версий ("-master" / "-slave") тоже считаются верными: они
    // принимаются стражем OTA до конца перехода на Hub/Node (1.11).
    const size_t vlen = strlen(desc->version);
#if defined(CONFIG_CCT_ROLE_NODE)
    const char *const role_suffix = "-node";
    const char *const role_suffix_old = "-slave";
#else
    const char *const role_suffix = "-hub";
    const char *const role_suffix_old = "-master";
#endif
    const size_t slen = strlen(role_suffix);
    const size_t slen_old = strlen(role_suffix_old);
    const bool has_suffix = (vlen > slen && strcmp(desc->version + vlen - slen, role_suffix) == 0);
    const bool has_suffix_old =
        (vlen > slen_old && strcmp(desc->version + vlen - slen_old, role_suffix_old) == 0);
    if (!has_suffix && !has_suffix_old) {
        ESP_LOGW(TAG, "firmware version '%s' has no '%s' suffix: OTA will reject it "
                      "(set CONFIG_APP_PROJECT_VER, see §16.5)",
                 desc->version, role_suffix);
    }
}

static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs init: %s, erasing NVS (settings will be reset)",
                 esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

void app_main(void)
{
    // 1. §14.1 шаг 1: PWM-выводы в 0 — ДО инициализации LEDC и всего остального.
    pwm_prepare_pins();

    // 1a. §5.5: индикация. Оба светодиода платы прежде не управлялись
    // (синий висел в воздухе, RGB ловил помеху), поэтому здесь они становятся
    // выходами: синий гаснет до первого узора, RGB получает кадр из 24 нулей.
    // Ошибка индикации не фатальна: свет и связь работают без неё.
    const esp_err_t led_err = status_init();
    if (led_err != ESP_OK) {
        ESP_LOGW(TAG, "status indication unavailable: %s", esp_err_to_name(led_err));
    }

    // 2. NVS и конфигурация.
    ESP_ERROR_CHECK(init_nvs());
    ESP_ERROR_CHECK(config_init());
    const cct_config_t *cfg = config_get();
    esp_log_level_set("*", (esp_log_level_t)cfg->log_level);
    ESP_ERROR_CHECK(config_subscribe(on_config_change, NULL));

    // TWDT настраивается ДО создания задач: fade_task и input_task подписываются
    // на него первым же действием (esp_task_wdt_add), а подписка на неинициали-
    // зированный TWDT возвращает ошибку → ESP_ERROR_CHECK дал бы перезагрузку.
    // Сейчас это не проявляется только потому, что CONFIG_ESP_TASK_WDT_INIT=y
    // (sdkconfig.defaults); полагаться на это не стоит.
    configure_twdt();

    // 3. LEDC: скважность 0 на обоих каналах.
    ESP_ERROR_CHECK(pwm_init(cfg->pwm_frequency, cfg->pwm_resolution, cfg->gamma_on));

    // Очереди §15.2: глубина 1 с перезаписью — актуальное состояние важнее
    // промежуточных, а fade_set_target() вызывается только из fade_task.
    s_fade_q = xQueueCreate(1, sizeof(cct_target_t));
    s_link_q = xQueueCreate(1, sizeof(cct_target_t));
    if (s_fade_q == NULL || s_link_q == NULL) {
        ESP_LOGE(TAG, "cannot create queues");
        esp_restart();
    }

    // fade_task создаётся в обеих ролях: он владелец состояния каналов и LEDC.
    // На Node в его очередь пишет input_task, получив команду Hub.
    ESP_ERROR_CHECK(fade_task_init(s_fade_q));

    // 4. Входы: задача создаётся здесь, окно заполняется нулями. У Hub она же
    // считает сцену, у Node — только готовит локальный резерв (docs/NODE.md).
    ESP_ERROR_CHECK(input_init(s_fade_q, s_link_q));

    // 5. Wi-Fi стартует асинхронно: подключение не блокирует управление светом.
    // Радио нужно и Node: без него не будет ESP-NOW (§10.6).
    ESP_ERROR_CHECK(wifi_init());
#if !defined(CONFIG_CCT_ROLE_NODE)
    // §11.4: страница настройки живёт на точке доступа. Подписка должна быть
    // оформлена до wifi_start(): событие AP_STARTED приходит уже оттуда.
    // У Node Wi-Fi только для ESP-NOW, настраивать нечего.
    ESP_ERROR_CHECK(provision_init());
    // §16.7: веб-интерфейс настройки. Таймеры и подписка на события Wi-Fi —
    // тоже до wifi_start(), иначе первое WIFI_EVT_CONNECTED потеряется.
    ESP_ERROR_CHECK(web_init());
#endif
    ESP_ERROR_CHECK(wifi_start());
    ESP_ERROR_CHECK(link_init());
    ESP_ERROR_CHECK(link_start(s_link_q));

    // §5.5: задача индикации создаётся после link — она читает его
    // состояние (привязка, связь, окно поиска), чтобы выбрать узор.
    const esp_err_t st_err = status_start();
    if (st_err != ESP_OK) {
        ESP_LOGW(TAG, "status task not started: %s", esp_err_to_name(st_err));
    }
    // §5.5: тестовое мигание (MSG_BLINK) дублируется на светодиод платы
    // тем же ритмом. Подписка идёт здесь, потому что cct_link не должен знать о
    // светодиодах, а обратная зависимость компонентов дала бы цикл.
    link_set_blink_note(status_note_blink);

    // §14.1 шаг 9 и §16: сервер OTA и подтверждение образа — на обеих ролях.
    // С 1.9.1 Node тоже обновляется по Wi-Fi: у него нет страницы настроек, но
    // есть /ota, /status и простая форма загрузки (docs/OTA.md).
    ESP_ERROR_CHECK(ota_init());
    ota_start_valid_timer();

    ESP_ERROR_CHECK(cli_init());
    if (xTaskCreate(diag_task, "diag_task", 3072 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 1, NULL) !=
        pdPASS) {
        ESP_LOGW(TAG, "cannot create diag_task");
    }

    log_banner();

#if defined(CONFIG_CCT_ROLE_NODE)
    // §10.2: id = 1 — адрес Hub. Если в NVS остался id от Hub-прошивки,
    // Node не примет ни одной команды (валидация dst_id) — предупреждаем сразу.
    if (cfg->device_id == 1u) {
        ESP_LOGW(TAG, "device_id=1 is reserved for Hub (§10.2): run 'cfg set device_id 2'");
    }
    ESP_LOGI(TAG, "node role: waiting for hub commands; local inputs after %" PRIu32 " ms",
             (uint32_t)cfg->node_fallback_ms);
#endif

    ESP_LOGI(TAG, "init complete, heap free=%" PRIu32, diag_heap_free());
    // app_main больше не нужен: все задачи созданы, стек main освобождается.
}
