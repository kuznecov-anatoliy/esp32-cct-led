// CLI (§13). Задача с приоритетом 2: консоль не может задержать свет.
// Длительные операции (скан Wi-Fi) выполняются здесь же — задача не подписана
// на TWDT, поэтому блокировка допустима и не влияет на fade/input.

#include "cct_cli.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "cct_config.h"
#include "cct_diag.h"
#include "cct_fade.h"
#include "cct_fade_task.h"
#include "cct_input.h"
#include "cct_link.h"
#include "cct_logic.h"
#include "cct_ota.h"
#include "cct_pwm.h"
#include "cct_scenes.h"
#include "cct_status.h"
#include "cct_wifi.h"

static const char *TAG = "cli";

#define CLI_LINE_MAX 128
#define CLI_TOKENS_MAX 8
#define CLI_CONFIRM_TIMEOUT_MS 30000u
// Сколько MAC-адресов клиентов точки доступа печатать в `wifi ap status`.
#define CCT_CLI_MAX_AP_CLIENTS 4

// Строгий разбор целого: пустая строка, хвосты и выход за диапазон — ошибка.
// atoi("abc") == 0 превращал опечатку в «выключить свет».
static bool parse_int(const char *s, long min, long max, long *out)
{
    if (s == NULL || out == NULL || s[0] == '\0') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    const long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || end == NULL || *end != '\0' || v < min || v > max) {
        return false;
    }
    *out = v;
    return true;
}

static const char *scene_name(uint8_t scene)
{
    const cct_config_t *cfg = config_get();
    if (scene == CCT_SCENE_OFF) {
        return "OFF";
    }
    if (scene <= cfg->scenes.count) {
        const cct_scene_cfg_t *sc = &cfg->scenes.items[scene - 1];
        return (sc->name[0] != '\0') ? sc->name : "(no name)";
    }
    return "?";
}

typedef enum {
    PENDING_NONE = 0,
    PENDING_CFG_RESET,
    PENDING_FACTORY,
    PENDING_OTA_ROLLBACK,
} pending_t;

static pending_t s_pending;
static uint32_t s_pending_ms;

// Вывод через драйвер USB Serial/JTAG: ESP_LOG и CLI не смешивают буферы.
static void cli_out(const char *fmt, ...)
{
    char buf[224];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    size_t len = (size_t)n;
    if (len >= sizeof(buf)) {
        len = sizeof(buf) - 1u;
    }
    (void)usb_serial_jtag_write_bytes(buf, len, pdMS_TO_TICKS(100));
}

// --- Команды -----------------------------------------------------------------

static void cmd_help(void)
{
    cli_out("help                          - this list\r\n");
    cli_out("cfg show                      - all parameters\r\n");
    cli_out("cfg get <param>               - one parameter\r\n");
    cli_out("cfg set <param> <value>       - change in RAM (applied immediately)\r\n");
    cli_out("cfg save                      - RAM -> NVS\r\n");
    cli_out("cfg reload                    - NVS -> RAM\r\n");
    cli_out("cfg reset --all               - factory defaults (needs 'yes')\r\n");
    cli_out("in status                     - raw/filtered inputs and density\r\n");
    cli_out("sim [status|clear]            - input simulation state (§16.8)\r\n");
    cli_out("sim <in1..in6|gpioN> on|off|gpio - 220V present / absent / real GPIO\r\n");
    cli_out("sim pulse <in1..in6|gpioN> [ms]  - 220 V pulse, default 300 ms\r\n");
    cli_out("scene list                    - scenes by priority, active scene\r\n");
    cli_out("scene sel <n>|off             - select scene by priority / force off\r\n");
    cli_out("scene add \"<name>\" <w> <c> <prio> <pin|none> - create scene\r\n");
    cli_out("scene set <n> <field> <value> - name|warm|cool|hold|fade_in|fade_out|"
            "curve_in|curve_out|prio|pin|low\r\n");
    cli_out("scene del <n>                 - delete scene\r\n");
    cli_out("mode                          - scene, target and actual levels\r\n");
    cli_out("pwm                           - frequency, resolution, duty\r\n");
    cli_out("led [on|off|auto]             - board blue LED: force on/off or auto (§5.5)\r\n");
    cli_out("link                          - ESP-NOW peers / node link state\r\n");
    cli_out("link search           - announce channel to nodes (drops Wi-Fi ~12 s)\r\n");
    cli_out("wifi status                   - STA state, channel, RSSI, setup AP\r\n");
    cli_out("wifi ap [on|off|status]       - setup access point (§11.4)\r\n");
    cli_out("wifi scan                     - networks around (drops link briefly)\r\n");
    cli_out("wifi connect <ssid> <pass>    - set credentials, save, connect\r\n");
    cli_out("diag stats                    - counters, heap, uptime\r\n");
    cli_out("reboot                        - software reset\r\n");
    cli_out("factory                       - wipe NVS and reboot (needs 'yes')\r\n");
    cli_out("ota status                    - OTA server state\r\n");
    cli_out("ota enable 0|1                - start/stop the OTA server\r\n");
    cli_out("ota rollback                  - boot the other slot (needs 'yes')\r\n");
    cli_out("web status                    - settings web UI address (§16.7)\r\n");
}

static void cmd_cfg_show(void)
{
    size_t count = 0;
    const cct_param_t *params = params_all(&count);
    const cct_config_t *cfg = config_get();
    cli_out("# cfg dirty=%d role=%s id=%u\r\n", (int)config_dirty(),
            config_role_name(config_build_role()), (unsigned)cfg->device_id);
    char buf[64];
    for (size_t i = 0; i < count; ++i) {
        cli_out("%s=%s\r\n", params[i].name, params_get(&params[i], cfg, buf, sizeof(buf)));
    }
}

static void cmd_cfg_get(const char *name)
{
    const cct_param_t *p = params_find(name);
    if (p == NULL) {
        cli_out("ERR unknown param %s\r\n", name);
        return;
    }
    char buf[64];
    cli_out("%s=%s\r\n", p->name, params_get(p, config_get(), buf, sizeof(buf)));
}

static void cmd_cfg_set(const char *name, const char *value)
{
    if (name == NULL || value == NULL) {
        cli_out("ERR usage: cfg set <param> <value>\r\n");
        return;
    }
    const cct_param_t *applied = NULL;
    const esp_err_t err = config_set(name, value, &applied);
    if (err == ESP_ERR_NOT_FOUND) {
        cli_out("ERR unknown param %s\r\n", name);
        return;
    }
    if (err != ESP_OK) {
        cli_out("ERR bad value '%s' for %s\r\n", value, name);
        return;
    }
    char buf[64];
    cli_out("OK %s=%s%s\r\n", applied->name,
            params_get(applied, config_get(), buf, sizeof(buf)),
            config_dirty() ? " (not saved)" : "");
}

static void cmd_in_status(void)
{
    input_status_t st;
    input_get_status(&st);
    for (int i = 0; i < INPUT_COUNT; ++i) {
        cli_out("in%d gpio=%u raw=%u active=%u filtered=%u density=%u%% hold_left=%lu\r\n", i + 1,
                (unsigned)cct_input_pins[i], (unsigned)st.raw[i], (unsigned)st.active_raw[i],
                (unsigned)st.filtered[i], (unsigned)st.density_pct[i],
                (unsigned long)st.hold_remaining_ms[i]);
    }
    cli_out("scene=%s manual=%u off_forced=%d settled=%d\r\n", scene_name(st.scene),
            (unsigned)st.manual, (int)st.off_forced, (int)st.settled);
    if (st.sim_mask != 0u) {
        cli_out("SIMULATION mask=0x%x present=0x%x left_ms=%lu\r\n", (unsigned)st.sim_mask,
                (unsigned)st.sim_present, (unsigned long)st.sim_remaining_ms);
    }
}

// --- Имитация входов (§16.8) ----------------------------------------

static int sim_input_index(const char *name)
{
    if (name == NULL) {
        return -1;
    }
    // in1…in6 — номер канала; gpioN — номер вывода (принимается только из списка
    // разрешённых, иначе вернётся -1).
    if (name[0] == 'i' && name[1] == 'n') {
        const int n = atoi(name + 2);
        return (n >= 1 && n <= INPUT_COUNT) ? n - 1 : -1;
    }
    if (strncmp(name, "gpio", 4) == 0) {
        return cct_pin_channel(atoi(name + 4));
    }
    return -1;
}

static void cmd_sim(const char *sub, const char *a1, const char *a2)
{
    if (config_build_role() == CCT_ROLE_NODE) {
        cli_out("ERR simulation is hub-only: node takes the scene from hub\r\n");
        return;
    }

    uint8_t mask = 0;
    uint8_t present = 0;
    uint32_t left = 0;
    input_sim_get(&mask, &present, &left);

    if (sub == NULL || strcmp(sub, "status") == 0) {
        if (mask == 0u) {
            cli_out("simulation off (inputs from GPIO)\r\n");
        } else {
            cli_out("simulation mask=0x%x present=0x%x left_ms=%lu\r\n", (unsigned)mask,
                    (unsigned)present, (unsigned long)left);
        }
        return;
    }
    if (strcmp(sub, "clear") == 0 || strcmp(sub, "off") == 0) {
        input_sim_clear();
        cli_out("OK simulation off\r\n");
        return;
    }
    if (strcmp(sub, "pulse") == 0) {
        const int idx = sim_input_index(a1);
        if (idx < 0) {
            cli_out("ERR usage: sim pulse <in1..in6|gpioN> [ms]\r\n");
            return;
        }
        uint32_t ms = 300;
        if (a2 != NULL) {
            ms = (uint32_t)strtoul(a2, NULL, 10);
            if (ms == 0u) {
                ms = 300;
            }
        }
        input_sim_set((uint8_t)(mask | (1u << idx)), (uint8_t)(present | (1u << idx)), ms);
        cli_out("OK pulse gpio%u %lu ms\r\n", (unsigned)cct_input_pins[idx], (unsigned long)ms);
        return;
    }

    // sim <in1..in6|gpioN> on|off|gpio
    const int idx = sim_input_index(sub);
    if (idx < 0 || a1 == NULL) {
        cli_out("ERR usage: sim [status|clear|pulse <in> 300|<in> on|off|gpio]\r\n");
        return;
    }
    const uint8_t bit = (uint8_t)(1u << idx);
    if (strcmp(a1, "gpio") == 0) {
        // Снять канал с имитации. Пока тестовый режим включён, реальные уровни
        // не читаются вовсе (§16.8 п.3), поэтому канал становится «нет 220», а
        // настоящий сигнал возвращается только со снятием последнего бита.
        mask = (uint8_t)(mask & ~bit);
        present = (uint8_t)(present & ~bit);
    } else {
        // on  — «220 В подано»; off — «220 В нет» (вход переопределён!).
        const bool on = (strcmp(a1, "on") == 0);
        mask = (uint8_t)(mask | bit);
        present = on ? (uint8_t)(present | bit) : (uint8_t)(present & ~bit);
    }
    input_sim_set(mask, present, 0);
    if (mask == 0u) {
        cli_out("OK simulation off\r\n");
    } else {
        cli_out("OK simulation mask=0x%x present=0x%x\r\n", (unsigned)mask, (unsigned)present);
    }
}

static void cmd_mode(void)
{
    input_status_t st;
    input_get_status(&st);
    int32_t warm_pm = 0;
    int32_t cool_pm = 0;
    bool running = false;
    uint8_t tw = 0;
    uint8_t tc = 0;
    uint16_t fade_ms = 0;
    fade_task_get_levels(&warm_pm, &cool_pm, &running);
    fade_task_get_target(&tw, &tc, &fade_ms);

    const char *scene = scene_name(st.scene);
    if (config_build_role() == CCT_ROLE_NODE) {
        link_remote_status_t rs;
        link_get_remote(&rs);
        if (rs.valid) {
            scene = scene_name(rs.mode);
        }
        cli_out("scene=%s local_manual=%u local_off=%d\r\n", scene, (unsigned)st.manual,
                (int)st.off_forced);
        for (int i = 0; i < INPUT_COUNT; ++i) {
            cli_out("in%d gpio=%u active=%u filtered=%u\r\n", i + 1,
                    (unsigned)cct_input_pins[i], (unsigned)st.active[i],
                    (unsigned)st.filtered[i]);
        }
        cli_out("remote online=%d hub=%u mode=%s warm=%u cool=%u fade_ms=%u age_ms=%lu\r\n",
                (int)rs.online, (unsigned)rs.hub_id, scene_name(rs.mode), (unsigned)rs.warm,
                (unsigned)rs.cool, (unsigned)rs.fade_ms, (unsigned long)rs.age_ms);
    } else {
        cli_out("scene=%s manual=%u off_forced=%d\r\n", scene, (unsigned)st.manual,
                (int)st.off_forced);
        for (int i = 0; i < INPUT_COUNT; ++i) {
            cli_out("in%d gpio=%u active=%u filtered=%u\r\n", i + 1,
                    (unsigned)cct_input_pins[i], (unsigned)st.active[i],
                    (unsigned)st.filtered[i]);
        }
    }
    cli_out("target warm=%u%% cool=%u%% fade_ms=%u\r\n", (unsigned)tw, (unsigned)tc,
            (unsigned)fade_ms);
    cli_out("actual warm=%ldpm/%u%% cool=%ldpm/%u%% fading=%d\r\n", (long)warm_pm,
            cct_pm_to_pct(warm_pm), (long)cool_pm, cct_pm_to_pct(cool_pm), (int)running);

    uint32_t hold_left = 0;
    const cct_config_t *cfg = config_get();
    if (st.scene >= 1 && st.scene <= cfg->scenes.count) {
        const int ch = scenes_channel(&cfg->scenes.items[st.scene - 1]);
        if (ch >= 0) {
            hold_left = st.hold_remaining_ms[ch];
        }
    }
    cli_out("hold_left_ms=%lu settled=%d\r\n", (unsigned long)hold_left, (int)st.settled);
}

static void cmd_scene_list(void)
{
    const cct_config_t *cfg = config_get();
    input_status_t st;
    input_get_status(&st);
    cli_out("scenes=%u active=%s manual=%u off_forced=%d\r\n", (unsigned)cfg->scenes.count,
            scene_name(st.scene), (unsigned)st.manual, (int)st.off_forced);
    for (int i = 0; i < (int)cfg->scenes.count; ++i) {
        const cct_scene_cfg_t *sc = &cfg->scenes.items[i];
        char pin[16];
        if (sc->pin == CCT_PIN_NONE) {
            (void)snprintf(pin, sizeof(pin), "none");
        } else {
            (void)snprintf(pin, sizeof(pin), "gpio%d", (int)sc->pin);
        }
        cli_out("%d prio=%u '%s' %u/%u pin=%s low=%u hold=%lu in=%u/%s out=%u/%s\r\n", i + 1,
                (unsigned)sc->priority, sc->name, (unsigned)sc->warm, (unsigned)sc->cool, pin,
                (unsigned)sc->pin_low, (unsigned long)sc->hold_ms, (unsigned)sc->fade_in_ms,
                fade_curve_name(sc->curve_in), (unsigned)sc->fade_out_ms,
                fade_curve_name(sc->curve_out));
    }
}

static void cmd_scene_add(const char *name, const char *warm, const char *cool, const char *prio,
                          const char *pin)
{
    if (name == NULL || warm == NULL || cool == NULL || prio == NULL) {
        cli_out("ERR usage: scene add \"<name>\" <warm> <cool> <prio> <pin|none>\r\n");
        return;
    }
    cct_scene_cfg_t sc;
    memset(&sc, 0, sizeof(sc));
    (void)snprintf(sc.name, sizeof(sc.name), "%s", name);
    sc.warm = (uint8_t)strtoul(warm, NULL, 10);
    sc.cool = (uint8_t)strtoul(cool, NULL, 10);
    sc.priority = (uint8_t)strtoul(prio, NULL, 10);
    // Время зажигания новой сцены — 1 с по умолчанию (§9.5), кривые линейные.
    sc.fade_in_ms = (uint16_t)CCT_SCENE_FADE_IN_DEFAULT_MS;
    sc.fade_out_ms = 1500;
    sc.curve_in = (uint8_t)CCT_CURVE_LINEAR;
    sc.curve_out = (uint8_t)CCT_CURVE_LINEAR;
    sc.pin_low = 1;
    sc.pin = CCT_PIN_NONE;
    if (pin != NULL && strcmp(pin, "none") != 0) {
        long gpio = 0;
        if (!parse_int(pin, 0, 48, &gpio) || cct_pin_channel((int)gpio) < 0) {
            cli_out("ERR usage: pin is 'none' or one of GPIO16,17,0,1,2,3\r\n");
            return;
        }
        sc.pin = (int8_t)gpio;
    }
    int idx = 0;
    int busy = 0;
    const esp_err_t err = config_scene_save(0, &sc, false, &busy, NULL, &idx);
    if (err == ESP_OK) {
        cli_out("OK scene %d created\r\n", idx);
    } else if (err == ESP_ERR_INVALID_STATE) {
        // Занятый пин не переназначаем молча: сначала освободить явно.
        cli_out("ERR pin is used by scene %d, free it: scene set %d pin none\r\n", busy, busy);
    } else {
        cli_out("ERR %s\r\n", esp_err_to_name(err));
    }
}

// Кривая по номеру 0…4 или по имени (linear, ease_out, smoothstep, cosine,
// ease_in) — в консоли удобнее имя, в скриптах номер.
static bool parse_curve(const char *text, uint8_t *out)
{
    long n = 0;
    if (parse_int(text, 0, (long)CCT_CURVE_COUNT - 1, &n)) {
        *out = (uint8_t)n;
        return true;
    }
    for (uint8_t c = 0; c < CCT_CURVE_COUNT; ++c) {
        if (strcmp(text, fade_curve_name(c)) == 0) {
            *out = c;
            return true;
        }
    }
    return false;
}

static void cmd_scene_set(int index, const char *field, const char *value)
{
    const cct_config_t *cfg = config_get();
    if (field == NULL || value == NULL || index < 1 || index > (int)cfg->scenes.count) {
        cli_out("ERR usage: scene set <n> <field> <value>\r\n");
        return;
    }
    cct_scene_cfg_t sc = cfg->scenes.items[index - 1];
    if (strcmp(field, "name") == 0) {
        (void)snprintf(sc.name, sizeof(sc.name), "%s", value);
    } else if (strcmp(field, "warm") == 0) {
        sc.warm = (uint8_t)strtoul(value, NULL, 10);
    } else if (strcmp(field, "cool") == 0) {
        sc.cool = (uint8_t)strtoul(value, NULL, 10);
    } else if (strcmp(field, "hold") == 0) {
        sc.hold_ms = (uint32_t)strtoul(value, NULL, 10);
    } else if (strcmp(field, "fade") == 0) {  // раньше имя было единственным
        sc.fade_out_ms = (uint16_t)strtoul(value, NULL, 10);
    } else if (strcmp(field, "fade_in") == 0) {
        sc.fade_in_ms = (uint16_t)strtoul(value, NULL, 10);
    } else if (strcmp(field, "fade_out") == 0) {
        sc.fade_out_ms = (uint16_t)strtoul(value, NULL, 10);
    } else if (strcmp(field, "curve_in") == 0 || strcmp(field, "curve_out") == 0) {
        uint8_t curve = 0;
        if (!parse_curve(value, &curve)) {
            cli_out("ERR usage: curve is 0…%u or linear|ease_out|smoothstep|cosine|ease_in\r\n",
                    (unsigned)(CCT_CURVE_COUNT - 1));
            return;
        }
        if (field[6] == 'i') {
            sc.curve_in = curve;
        } else {
            sc.curve_out = curve;
        }
    } else if (strcmp(field, "prio") == 0) {
        sc.priority = (uint8_t)strtoul(value, NULL, 10);
    } else if (strcmp(field, "pin") == 0) {
        if (strcmp(value, "none") == 0) {
            sc.pin = CCT_PIN_NONE;
        } else {
            long gpio = 0;
            if (!parse_int(value, 0, 48, &gpio) || cct_pin_channel((int)gpio) < 0) {
                cli_out("ERR usage: pin is 'none' or one of GPIO16,17,0,1,2,3\r\n");
                return;
            }
            sc.pin = (int8_t)gpio;
        }
    } else if (strcmp(field, "low") == 0) {
        sc.pin_low = (strtoul(value, NULL, 10) != 0u) ? 1u : 0u;
    } else {
        cli_out("ERR unknown field '%s'\r\n", field);
        return;
    }
    int busy = 0;
    const esp_err_t err = config_scene_save(index, &sc, false, &busy, NULL, NULL);
    if (err == ESP_OK) {
        cli_out("OK scene updated\r\n");
    } else if (err == ESP_ERR_INVALID_STATE) {
        cli_out("ERR pin is used by scene %d, free it: scene set %d pin none\r\n", busy, busy);
    } else {
        cli_out("ERR %s\r\n", esp_err_to_name(err));
    }
}

static void cmd_pwm(void)
{
    const pwm_info_t *info = pwm_info();
    const uint32_t max_duty = (info->bits == 0) ? 1u : ((1u << info->bits) - 1u);
    const uint32_t dw = pwm_duty(PWM_CHANNEL_WARM);
    const uint32_t dc = pwm_duty(PWM_CHANNEL_COOL);
    cli_out("freq=%lu actual=%lu bits=%u gamma=%d res_reduced=%d\r\n", (unsigned long)info->freq_hz,
            (unsigned long)info->actual_hz, (unsigned)info->bits, (int)info->gamma_on,
            (int)info->res_reduced);
    cli_out("duty warm=%lu/%lu (%lu%%) cool=%lu/%lu (%lu%%)\r\n", (unsigned long)dw,
            (unsigned long)max_duty, (unsigned long)(dw * 100u / max_duty), (unsigned long)dc,
            (unsigned long)max_duty, (unsigned long)(dc * 100u / max_duty));
}

// §5.5: индикация состояния и ручной режим для проверки на монтаже.
// `led on` — самый быстрый способ убедиться, что полярность пина угадана: если
// светодиод не загорелся, значит плата разведена наоборот.
static void cmd_led(const char *sub)
{
    if (sub == NULL || strcmp(sub, "status") == 0) {
        char text[48];
        cct_led_pattern_text(status_pattern(), text, sizeof(text));
        const cct_led_force_t force = status_force();
        const char *forced =
            (force == CCT_LED_FORCE_ON) ? "on" : (force == CCT_LED_FORCE_OFF) ? "off" : "auto";
        cli_out("led gpio=%d active_low=%d state=%s pattern=%s forced=%s\r\n",
                CCT_STATUS_LED_GPIO, (int)CCT_STATUS_LED_ACTIVE_LOW,
                cct_led_state_name(status_state()), text, forced);
    } else if (strcmp(sub, "on") == 0) {
        status_set_force(CCT_LED_FORCE_ON);
        cli_out("OK led on (manual)\r\n");
    } else if (strcmp(sub, "off") == 0) {
        status_set_force(CCT_LED_FORCE_OFF);
        cli_out("OK led off (manual)\r\n");
    } else if (strcmp(sub, "auto") == 0) {
        status_set_force(CCT_LED_FORCE_AUTO);
        cli_out("OK led auto\r\n");
    } else {
        cli_out("ERR usage: led [on|off|auto|status]\r\n");
    }
}

static void cmd_link(void)
{
    link_status_t st;
    link_get_status(&st);

    if (config_build_role() == CCT_ROLE_NODE) {
        // §10.6.1: у Node нет таблицы пиров — есть только состояние приёма.
        link_remote_status_t rs;
        link_get_remote(&rs);
        cli_out("role=node hub=%u online=%d age_ms=%lu ch=%u scanning=%d\r\n",
                (unsigned)rs.hub_id, (int)rs.online, (unsigned long)rs.age_ms,
                (unsigned)rs.channel, (int)rs.scanning);
        cli_out("state mode=%s warm=%u cool=%u fade_ms=%u rx_ok=%lu dup=%lu lost=%lu\r\n",
                scene_name(rs.mode), (unsigned)rs.warm, (unsigned)rs.cool, (unsigned)rs.fade_ms,
                (unsigned long)rs.rx_ok, (unsigned long)rs.dup, (unsigned long)rs.lost_count);
        cli_out("scan cycles=%lu ok=%lu boot_id=0x%08lx seq=%u\r\n", (unsigned long)rs.scans,
                (unsigned long)rs.scan_ok, (unsigned long)st.boot_id, (unsigned)st.seq);
        return;
    }

    cli_out("espnow=%d seq=%u boot_id=0x%08lx peers=%u online=%u\r\n", (int)st.ready,
            (unsigned)st.seq, (unsigned long)st.boot_id, (unsigned)st.count, (unsigned)st.online);
    for (size_t i = 0; i < st.count; ++i) {
        const link_peer_status_t *p = &st.peers[i];
        cli_out("peer%d id=%u mac=%02x:%02x:%02x:%02x:%02x:%02x broadcast=%d online=%d "
                "ack_age_ms=%lu tx_ok=%lu tx_fail=%lu\r\n",
                (int)(i + 1), (unsigned)p->id, p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4],
                p->mac[5], (int)p->broadcast, (int)p->online, (unsigned long)p->ack_age_ms,
                (unsigned long)p->tx_ok, (unsigned long)p->tx_fail);
    }
}

static void cmd_wifi_status(void)
{
    wifi_status_t st;
    wifi_get_status(&st);
    const char *state = st.connected ? "connected"
                        : st.offline ? "offline"
                        : st.connecting ? "connecting"
                        : st.started ? "disconnected"
                                     : "not started";
    // Пароль не печатается ни в каком виде (§13.2 п.3).
    cli_out("state=%s ssid='%s' ch=%u rssi=%d ip=%s reconnects=%lu failed=%lu\r\n", state, st.ssid,
            (unsigned)st.channel, (int)st.rssi, st.ip, (unsigned long)st.reconnects,
            (unsigned long)st.attempts_failed);
    // §11.4: режим настройки.
    if (st.ap_on) {
        cli_out("setup ap=on ssid='%s' url=http://%s/ clients=%u%s\r\n", st.ap_ssid, st.ap_ip,
                (unsigned)st.ap_clients, st.ap_setup ? "" : " (closing)");
    } else {
        cli_out("setup ap=off\r\n");
    }
}

// §11.4: ручное управление точкой доступа настройки.
static void cmd_wifi_ap(const char *arg)
{
    if (arg == NULL || strcmp(arg, "status") == 0) {
        wifi_status_t st;
        wifi_get_status(&st);
        cli_out("ap=%s ssid='%s' url=http://%s/ clients=%u\r\n", st.ap_on ? "on" : "off",
                st.ap_ssid, st.ap_ip, (unsigned)st.ap_clients);
        // §11.4: MAC подключённых клиентов — чтобы видеть, кто на точке доступа.
        uint8_t macs[CCT_CLI_MAX_AP_CLIENTS][6];
        const uint8_t n = wifi_setup_clients(macs, (uint8_t)CCT_CLI_MAX_AP_CLIENTS);
        for (uint8_t i = 0; i < n; ++i) {
            cli_out("client%u=%02x:%02x:%02x:%02x:%02x:%02x\r\n", (unsigned)(i + 1u), macs[i][0],
                    macs[i][1], macs[i][2], macs[i][3], macs[i][4], macs[i][5]);
        }
        return;
    }
    if (strcmp(arg, "on") == 0) {
        const esp_err_t err = wifi_setup_open(true);
        if (err != ESP_OK) {
            // §11.4: у Node точки доступа нет вовсе — подсказка про роутер здесь
            // сбивала бы с толку.
            if (err == ESP_ERR_NOT_SUPPORTED && config_build_role() == CCT_ROLE_NODE) {
                cli_out("ERR cannot start setup AP: node has no setup page (§11.4)\r\n");
            } else {
                cli_out("ERR cannot start setup AP: %s (already connected to the router?)\r\n",
                        esp_err_to_name(err));
            }
            return;
        }
        wifi_status_t st;
        wifi_get_status(&st);
        cli_out("OK setup AP '%s' up: http://%s/\r\n", st.ap_ssid, st.ap_ip);
        return;
    }
    if (strcmp(arg, "off") == 0) {
        const esp_err_t err = wifi_setup_close();
        if (err != ESP_OK) {
            cli_out("ERR cannot stop setup AP: %s\r\n", esp_err_to_name(err));
            return;
        }
        cli_out("OK setup AP stopped\r\n");
        return;
    }
    cli_out("ERR usage: wifi ap [on|off|status]\r\n");
}

static void scan_cb(const wifi_scan_entry_t *entry, void *ctx)
{
    (void)ctx;
    cli_out("net ssid='%s' ch=%u rssi=%d secure=%d\r\n", entry->ssid, (unsigned)entry->channel,
            (int)entry->rssi, (int)entry->secure);
}

static void cmd_wifi_scan(void)
{
    cli_out("scanning: the current connection may drop for a moment\r\n");
    uint16_t count = 0;
    const esp_err_t err = wifi_scan(scan_cb, NULL, &count);
    if (err != ESP_OK) {
        cli_out("ERR scan failed: %s\r\n", esp_err_to_name(err));
        return;
    }
    cli_out("scan done: %u network(s)\r\n", (unsigned)count);
}

static void cmd_wifi_connect(const char *ssid, const char *pass)
{
    if (ssid == NULL) {
        cli_out("ERR usage: wifi connect <ssid> <pass>\r\n");
        return;
    }
    const char *password = (pass != NULL) ? pass : "";
    esp_err_t err = config_set("wifi_ssid", ssid, NULL);
    if (err == ESP_OK) {
        err = config_set("wifi_password", password, NULL);
    }
    if (err != ESP_OK) {
        cli_out("ERR cannot apply credentials: %s\r\n", esp_err_to_name(err));
        return;
    }
    // §13.1: «задать и сохранить учётные данные, подключиться».
    (void)config_save();
    err = wifi_connect(ssid, password);
    if (err != ESP_OK) {
        cli_out("ERR connect failed: %s\r\n", esp_err_to_name(err));
        return;
    }
    cli_out("OK saved, connecting to '%s'\r\n", ssid);
}

static void cmd_diag_stats(void)
{
    for (int i = 0; i < (int)CCT_STAT_COUNT; ++i) {
        cli_out("%s=%lu\r\n", diag_stat_name((cct_stat_t)i),
                (unsigned long)diag_get((cct_stat_t)i));
    }
    cli_out("heap_free=%lu min_heap_free=%lu uptime_s=%lu\r\n", (unsigned long)diag_heap_free(),
            (unsigned long)diag_heap_min(), (unsigned long)diag_uptime_s());
    const esp_app_desc_t *desc = esp_app_get_description();
    cli_out("ver=%s idf=%s\r\n", desc->version, desc->idf_ver);
}

// §16.7: адрес веб-интерфейса настройки. Печатается то, что реально доступно
// сейчас: адрес в домашней сети либо адрес точки доступа настройки.
static void cmd_web(void)
{
    wifi_status_t ws;
    wifi_get_status(&ws);
    const cct_config_t *cfg = config_get();
    const char *auth = (cfg->ota_password[0] != '\0') ? "on (admin)" : "off (no password)";
    if (ws.connected) {
        cli_out("web: http://%s/ auth=%s%s\r\n", ws.ip, auth,
                ws.ip_static ? " static-ip" : " dhcp");
    } else if (ws.ap_on) {
        cli_out("web: setup mode http://%s/ auth=%s\r\n", ws.ap_ip, auth);
    } else {
        cli_out("web: offline (no network); 'wifi ap on' raises the setup AP\r\n");
    }
}

static void cmd_ota_status(void)
{
    ota_status_t st;
    ota_get_status(&st);
    cli_out("ota enabled=%d server=%d state=%s ip=%s slot=%s ver=%s pending_verify=%d\r\n",
            (int)st.enabled, (int)st.server_running, ota_state_name(st.state), st.ip, st.slot,
            st.version, (int)st.pending_verify);
    if (st.state == OTA_STATE_RECEIVING) {
        cli_out("received=%lu/%lu\r\n", (unsigned long)st.received_bytes,
                (unsigned long)st.total_bytes);
    }
}

// --- Подтверждения -----------------------------------------------------------

static void request_confirm(pending_t kind, const char *what)
{
    s_pending = kind;
    s_pending_ms = (uint32_t)(esp_timer_get_time() / 1000);
    cli_out("confirm %s: type 'yes' within 30 s\r\n", what);
}

static void cancel_pending(void)
{
    s_pending = PENDING_NONE;
    cli_out("cancelled\r\n");
}

static void run_pending(void)
{
    const pending_t kind = s_pending;
    s_pending = PENDING_NONE;
    switch (kind) {
    case PENDING_CFG_RESET:
        if (config_reset_all() == ESP_OK) {
            cli_out("OK factory defaults saved\r\n");
        } else {
            cli_out("ERR reset failed\r\n");
        }
        break;
    case PENDING_FACTORY:
        cli_out("wiping NVS and rebooting\r\n");
        (void)config_reset_all();
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
        break;
    case PENDING_OTA_ROLLBACK: {
        const esp_err_t err = ota_rollback_now();
        if (err == ESP_OK) {
            cli_out("OK switching slot, rebooting\r\n");
        } else {
            cli_out("ERR rollback failed: %s\r\n", esp_err_to_name(err));
        }
        break;
    }
    case PENDING_NONE:
    default:
        break;
    }
}

// --- Разбор строки -----------------------------------------------------------

// Пробелы разделяют аргументы, "" и '' позволяют передать аргумент с пробелами
// (SSID и пароль Wi-Fi сплошь и рядом их содержат). Токен собирается на месте:
// dst всегда не дальше read, поэтому строка не удлиняется.
static int tokenize(char *line, char *tokens[], int max)
{
    int n = 0;
    char *p = line;
    while (*p != '\0' && n < max) {
        while (*p == ' ' || *p == '\t') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        char *dst = p;
        char *read = p;
        char quote = '\0';
        if (*read == '"' || *read == '\'') {
            quote = *read++;
        }
        tokens[n++] = dst;
        while (*read != '\0') {
            if (quote != '\0') {
                if (*read == quote) {
                    ++read;
                    break;
                }
            } else if (*read == ' ' || *read == '\t') {
                break;
            }
            *dst++ = *read++;
        }
        p = (*read == '\0') ? read : read + 1;
        *dst = '\0';
    }
    return n;
}

static void execute(char *line, char *tokens[], int count)
{
    (void)line;
    if (count == 0) {
        return;
    }

    if (s_pending != PENDING_NONE) {
        if (strcmp(tokens[0], "yes") == 0) {
            run_pending();
        } else {
            cancel_pending();
        }
        return;
    }

    const char *cmd = tokens[0];

    if (strcmp(cmd, "help") == 0) {
        cmd_help();
    } else if (strcmp(cmd, "cfg") == 0) {
        const char *sub = (count > 1) ? tokens[1] : "";
        if (strcmp(sub, "show") == 0) {
            cmd_cfg_show();
        } else if (strcmp(sub, "get") == 0 && count > 2) {
            cmd_cfg_get(tokens[2]);
        } else if (strcmp(sub, "set") == 0 && count > 3) {
            cmd_cfg_set(tokens[2], tokens[3]);
        } else if (strcmp(sub, "save") == 0) {
            const esp_err_t err = config_save();
            if (err == ESP_OK) {
                cli_out("OK saved\r\n");
            } else {
                cli_out("ERR save failed: %s\r\n", esp_err_to_name(err));
            }
        } else if (strcmp(sub, "reload") == 0) {
            const esp_err_t err = config_reload();
            if (err == ESP_OK) {
                cli_out("OK reloaded\r\n");
            } else {
                cli_out("ERR reload failed: %s\r\n", esp_err_to_name(err));
            }
        } else if (strcmp(sub, "reset") == 0) {
            // §12.1 п.6: сброс только с подтверждением и только с --all.
            if (count > 2 && strcmp(tokens[2], "--all") == 0) {
                request_confirm(PENDING_CFG_RESET, "factory reset");
            } else {
                cli_out("use 'cfg reset --all' to reset all parameters\r\n");
            }
        } else {
            cli_out("ERR unknown command\r\n");
        }
    } else if (strcmp(cmd, "in") == 0 && count > 1 && strcmp(tokens[1], "status") == 0) {
        cmd_in_status();
    } else if (strcmp(cmd, "sim") == 0) {
        cmd_sim((count > 1) ? tokens[1] : NULL, (count > 2) ? tokens[2] : NULL,
                (count > 3) ? tokens[3] : NULL);
    } else if (strcmp(cmd, "scene") == 0) {
        const char *sub = (count > 1) ? tokens[1] : "";
        if (strcmp(sub, "list") == 0) {
            cmd_scene_list();
        } else if (strcmp(sub, "sel") == 0 && count > 2) {
            const long total = (long)config_get()->scenes.count;
            long n = 0;
            if (strcmp(tokens[2], "off") == 0) {
                input_off();
                cli_out("OK off\r\n");
            } else if (!parse_int(tokens[2], 1, total, &n)) {
                // Раньше atoi("abc") == 0 молча выключал свет.
                cli_out("ERR usage: scene sel off|<1..%ld>\r\n", total);
            } else if (input_scene_select((int)n)) {
                cli_out("OK scene selected\r\n");
            } else {
                cli_out("ERR scene not found\r\n");
            }
        } else if (strcmp(sub, "off") == 0) {
            input_off();
            cli_out("OK forced off until an input changes\r\n");
        } else if (strcmp(sub, "add") == 0 && count > 5) {
            cmd_scene_add(tokens[2], tokens[3], tokens[4], tokens[5],
                          (count > 6) ? tokens[6] : NULL);
        } else if (strcmp(sub, "set") == 0 && count > 4) {
            cmd_scene_set(atoi(tokens[2]), tokens[3], tokens[4]);
        } else if (strcmp(sub, "del") == 0 && count > 2) {
            const esp_err_t err = config_scene_del(atoi(tokens[2]));
            cli_out(err == ESP_OK ? "OK deleted\r\n" : "ERR bad index\r\n");
        } else {
            cli_out("ERR usage: scene list|sel|off|add|set|del\r\n");
        }
    } else if (strcmp(cmd, "mode") == 0) {
        cmd_mode();
    } else if (strcmp(cmd, "pwm") == 0) {
        cmd_pwm();
    } else if (strcmp(cmd, "led") == 0) {
        cmd_led((count > 1) ? tokens[1] : NULL);
    } else if (strcmp(cmd, "link") == 0) {
        // §10.12: поиск Node по каналу — та же кнопка, что и на странице.
        if (count > 1 && strcmp(tokens[1], "search") == 0) {
            const esp_err_t err = link_search_start();
            if (err == ESP_ERR_INVALID_ARG) {
                cli_out("ERR search is for hub only\r\n");
            } else if (err == ESP_ERR_INVALID_STATE) {
                cli_out("ERR search already running\r\n");
            } else if (err != ESP_OK) {
                cli_out("ERR search failed: %s\r\n", esp_err_to_name(err));
            } else {
                cli_out("OK search started: hub leaves Wi-Fi for ~12 s, "
                        "nodes switch to its channel\r\n");
            }
        } else {
            cmd_link();
        }
    } else if (strcmp(cmd, "wifi") == 0) {
        const char *sub = (count > 1) ? tokens[1] : "";
        if (strcmp(sub, "status") == 0) {
            cmd_wifi_status();
        } else if (strcmp(sub, "scan") == 0) {
            cmd_wifi_scan();
        } else if (strcmp(sub, "connect") == 0) {
            cmd_wifi_connect((count > 2) ? tokens[2] : NULL, (count > 3) ? tokens[3] : NULL);
        } else if (strcmp(sub, "ap") == 0) {
            cmd_wifi_ap((count > 2) ? tokens[2] : NULL);
        } else {
            cli_out("ERR unknown command\r\n");
        }
    } else if (strcmp(cmd, "diag") == 0 && count > 1 && strcmp(tokens[1], "stats") == 0) {
        cmd_diag_stats();
    } else if (strcmp(cmd, "reboot") == 0) {
        cli_out("rebooting\r\n");
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_restart();
    } else if (strcmp(cmd, "factory") == 0) {
        request_confirm(PENDING_FACTORY, "factory reset and reboot");
    } else if (strcmp(cmd, "ota") == 0) {
        const char *sub = (count > 1) ? tokens[1] : "";
        if (strcmp(sub, "status") == 0) {
            cmd_ota_status();
        } else if (strcmp(sub, "enable") == 0 && count > 2) {
            const bool on = (strcmp(tokens[2], "1") == 0);
            const esp_err_t err = ota_set_enabled(on);
            if (err == ESP_OK) {
                cli_out("OK ota_enable=%d\r\n", (int)on);
            } else {
                cli_out("ERR %s\r\n", esp_err_to_name(err));
            }
        } else if (strcmp(sub, "rollback") == 0) {
            request_confirm(PENDING_OTA_ROLLBACK, "switch boot slot");
        } else {
            cli_out("ERR unknown command\r\n");
        }
    } else if (strcmp(cmd, "web") == 0) {
        cmd_web();
    } else {
        // §13.2 п.4: неизвестная команда — сообщение, без перезагрузки.
        cli_out("ERR unknown command\r\n");
    }
}

static void cli_task(void *arg)
{
    (void)arg;
    char line[CLI_LINE_MAX];
    size_t len = 0;
    char *tokens[CLI_TOKENS_MAX];
    uint8_t buf[64];

    cli_out("\r\ncct-controller console (type 'help')\r\n> ");

    for (;;) {
        const int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; ++i) {
            const char ch = (char)buf[i];
            if (ch == '\r') {
                continue;
            }
            if (ch == '\n') {
                line[len] = '\0';
                if (len > 0) {
                    const int count = tokenize(line, tokens, CLI_TOKENS_MAX);
                    execute(line, tokens, count);
                }
                len = 0;
                cli_out("> ");
            } else if (len + 1u < sizeof(line)) {
                line[len++] = ch;
            }
        }

        if (s_pending != PENDING_NONE) {
            const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
            if ((uint32_t)(now - s_pending_ms) > CLI_CONFIRM_TIMEOUT_MS) {
                cancel_pending();
            }
        }
    }
}

esp_err_t cli_init(void)
{
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 512;
    cfg.tx_buffer_size = 512;
    const esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "usb_serial_jtag_driver_install: %s", esp_err_to_name(err));
        return err;
    }

    const BaseType_t ok =
        xTaskCreate(cli_task, "cli_task", 4096 + CONFIG_CCT_TASK_STACK_OVERHEAD, NULL, 2, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "cannot create cli_task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
