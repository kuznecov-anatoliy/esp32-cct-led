// Таблица параметров, умолчания и валидация (§12).
// Чистый C — покрыто host-тестами. Сцены в таблицу не входят: их состав
// меняется из веб-интерфейса и хранится отдельным blob (см. cct_config.c).

#include "cct_params.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cct_ip.h"
#include "cct_scenes.h"

#define OFF(field) ((uint16_t)offsetof(cct_config_t, field))

static const cct_param_t kParams[] = {
    {"fade_in_ms", "fade_in_ms", CCT_P_U16, OFF(fade.in_ms), 0, 0, CCT_FADE_MS_MAX, 0},
    {"fade_shift_ms", "fade_shift_ms", CCT_P_U16, OFF(fade.shift_ms), 0, 0, CCT_FADE_MS_MAX, 0},

    {"input_window_ms", "in_win_ms", CCT_P_U16, OFF(input_window_ms), 0, CCT_WINDOW_MIN_MS,
     CCT_WINDOW_MAX_MS, CCT_PARAM_F_EVEN},
    {"in_density_pct", "in_density", CCT_P_U8, OFF(in_density_pct), 0, CCT_DENSITY_MIN_PCT,
     CCT_DENSITY_MAX_PCT, 0},
    {"input_confirm_ms", "in_confirm", CCT_P_U16, OFF(input_confirm_ms), 0, CCT_CONFIRM_MIN_MS,
     CCT_CONFIRM_MAX_MS, CCT_PARAM_F_EVEN},

    {"heartbeat_interval_ms", "hb_int_ms", CCT_P_U16, OFF(heartbeat_interval_ms), 0, 100, 5000, 0},
    {"connection_timeout_ms", "conn_to_ms", CCT_P_U16, OFF(connection_timeout_ms), 0, 500, 30000,
     0},
    {"node_fallback_ms", "nod_fb_ms", CCT_P_U32, OFF(node_fallback_ms), 0, 0, 600000, 0},
    {"hub_mac", "hub_mac", CCT_P_MAC, OFF(hub_mac), 6, 0, 0, 0},

    {"pwm_frequency", "pwm_freq", CCT_P_U32, OFF(pwm_frequency), 0, 500, 40000, 0},
    {"pwm_resolution", "pwm_bits", CCT_P_U8, OFF(pwm_resolution), 0, 8, 20, 0},
    {"gamma_on", "gamma_on", CCT_P_U8, OFF(gamma_on), 0, 0, 1, 0},

    {"wifi_ssid", "wifi_ssid", CCT_P_STR, OFF(wifi_ssid), CCT_SSID_LEN, 0, 0, 0},
    {"wifi_password", "wifi_pass", CCT_P_STR, OFF(wifi_password), CCT_WIFI_PASS_LEN, 0, 0,
     CCT_PARAM_F_SECRET},
    {"ps_mode", "ps_mode", CCT_P_U8, OFF(ps_mode), 0, 0, 2, 0},

    {"ip_mode", "ip_mode", CCT_P_U8, OFF(ip_mode), 0, 0, 1, 0},
    {"ip_addr", "ip_addr", CCT_P_STR, OFF(ip_addr), CCT_IP_LEN, 0, 0, 0},
    {"ip_mask", "ip_mask", CCT_P_STR, OFF(ip_mask), CCT_IP_LEN, 0, 0, 0},
    {"ip_gw", "ip_gw", CCT_P_STR, OFF(ip_gw), CCT_IP_LEN, 0, 0, 0},
    {"espnow_ch", "espnow_ch", CCT_P_U8, OFF(espnow_ch), 0, 1, 13, 0},

    {"ap_enable", "ap_en", CCT_P_U8, OFF(ap_enable), 0, 0, 1, 0},
    {"ap_timeout_s", "ap_tmo", CCT_P_U16, OFF(ap_timeout_s), 0, 60, 3600, 0},

    {"ota_enable", "ota_enbl", CCT_P_U8, OFF(ota_enable), 0, 0, 1, 0},
    {"ota_password", "ota_pass", CCT_P_STR, OFF(ota_password), CCT_OTA_PASS_LEN, 0, 0,
     CCT_PARAM_F_SECRET},

    {"device_role", "role", CCT_P_U8, OFF(device_role), 0, 0, 1, 0},
    {"device_id", "dev_id", CCT_P_U8, OFF(device_id), 0, 1, 254, 0},
    {"log_level", "log_lvl", CCT_P_U8, OFF(log_level), 0, 0, 5, 0},
    {"config_version", "cfg_ver", CCT_P_U16, OFF(config_version), 0, 0, 0xFFFF, 0},
};

static const size_t kParamsCount = sizeof(kParams) / sizeof(kParams[0]);

static uint8_t *field_ptr(const cct_param_t *p, cct_config_t *cfg)
{
    return (uint8_t *)cfg + p->offset;
}

static const uint8_t *field_ptr_const(const cct_param_t *p, const cct_config_t *cfg)
{
    return (const uint8_t *)cfg + p->offset;
}

uint32_t params_get_u32(const cct_param_t *p, const cct_config_t *cfg)
{
    if (p == NULL || cfg == NULL) {
        return 0;
    }
    const uint8_t *base = field_ptr_const(p, cfg);
    switch (p->type) {
    case CCT_P_U8:
        return *base;
    case CCT_P_U16: {
        uint16_t v = 0;
        memcpy(&v, base, sizeof(v));
        return v;
    }
    case CCT_P_U32: {
        uint32_t v = 0;
        memcpy(&v, base, sizeof(v));
        return v;
    }
    default:
        return 0;
    }
}

size_t params_str_len(const cct_param_t *p, const cct_config_t *cfg)
{
    if (p == NULL || cfg == NULL || p->type != CCT_P_STR) {
        return 0;
    }
    return strlen((const char *)field_ptr_const(p, cfg));
}

static void put_u32(const cct_param_t *p, cct_config_t *cfg, uint32_t v)
{
    uint8_t *base = field_ptr(p, cfg);
    switch (p->type) {
    case CCT_P_U8:
        *base = (uint8_t)v;
        break;
    case CCT_P_U16: {
        const uint16_t x = (uint16_t)v;
        memcpy(base, &x, sizeof(x));
        break;
    }
    case CCT_P_U32:
        memcpy(base, &v, sizeof(v));
        break;
    default:
        break;
    }
}

const cct_param_t *params_all(size_t *count)
{
    if (count != NULL) {
        *count = kParamsCount;
    }
    return kParams;
}

const cct_param_t *params_find(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < kParamsCount; ++i) {
        if (strcmp(kParams[i].name, name) == 0) {
            return &kParams[i];
        }
    }
    return NULL;
}

void params_defaults(cct_config_t *cfg, uint8_t build_role)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));

    // Список сцен пуст: после обновления сцены создаются заново
    // (§12).
    cfg->scenes.count = 0;

    cfg->fade.in_ms = 300;
    cfg->fade.shift_ms = 1000;

    cfg->input_window_ms = 100;
    cfg->in_density_pct = 25;
    cfg->input_confirm_ms = 60;

    cfg->heartbeat_interval_ms = 500;
    cfg->connection_timeout_ms = 3000;
    cfg->node_fallback_ms = 30000;
    cfg->espnow_ch = 1;

    cfg->pwm_frequency = 5000;
    cfg->pwm_resolution = 12;
    cfg->gamma_on = 1;

    cfg->ps_mode = 0;

    cfg->ip_mode = 0;

    cfg->ap_enable = (build_role == CCT_ROLE_NODE) ? 0 : 1;
    cfg->ap_timeout_s = 600;

    cfg->ota_enable = 1;

    cfg->device_role = build_role;
    cfg->device_id = (build_role == CCT_ROLE_NODE) ? 2 : 1;
    cfg->log_level = 3;
    cfg->config_version = CCT_CONFIG_VERSION;
}

int params_validate(cct_config_t *cfg, void (*on_fix)(const char *name, void *ctx), void *ctx)
{
    if (cfg == NULL) {
        return 0;
    }
    int fixes = 0;

    for (size_t i = 0; i < kParamsCount; ++i) {
        const cct_param_t *p = &kParams[i];
        if (p->type == CCT_P_STR) {
            char *s = (char *)field_ptr(p, cfg);
            bool terminated = false;
            for (uint16_t j = 0; j < p->str_len; ++j) {
                if (s[j] == '\0') {
                    terminated = true;
                    break;
                }
            }
            if (!terminated) {
                s[p->str_len - 1] = '\0';
                ++fixes;
                if (on_fix != NULL) {
                    on_fix(p->name, ctx);
                }
            }
            continue;
        }
        if (p->type == CCT_P_MAC) {
            continue;
        }

        const uint32_t v = params_get_u32(p, cfg);
        uint32_t fixed = v;

        if ((p->flags & CCT_PARAM_F_EVEN) != 0u) {
            fixed &= ~1u;
        }
        if (fixed < p->min) {
            fixed = p->min;
        }
        if (fixed > p->max) {
            fixed = p->max;
        }
        if (fixed != v) {
            put_u32(p, cfg, fixed);
            ++fixes;
            if (on_fix != NULL) {
                on_fix(p->name, ctx);
            }
        }
    }

    // §10.7: id 1 закреплён за Hub. Node с таким id отбрасывал бы команды
    // Hub как собственное эхо — принудительно 2.
    if (cfg->device_role == CCT_ROLE_NODE && cfg->device_id == 1u) {
        cfg->device_id = 2u;
        ++fixes;
        if (on_fix != NULL) {
            on_fix("device_id", ctx);
        }
    }

    // Связанные параметры: порог потери связи не меньше двух heartbeat (§10.4).
    {
        const uint32_t min_timeout = 2u * (uint32_t)cfg->heartbeat_interval_ms;
        if ((uint32_t)cfg->connection_timeout_ms < min_timeout) {
            cfg->connection_timeout_ms = (uint16_t)min_timeout;
            ++fixes;
            if (on_fix != NULL) {
                on_fix("connection_timeout_ms", ctx);
            }
        }
    }

    // Постоянный адрес (§11): ошибка возвращает на DHCP, чтобы опечатка не
    // оставила устройство без веб-интерфейса.
    if (cfg->ip_mode != 0u) {
        uint32_t addr = 0;
        const bool have_addr = (cfg->ip_addr[0] != '\0');
        if (have_addr && (!ip_parse(cfg->ip_addr, &addr) || !ip_host_valid(addr))) {
            cfg->ip_mode = 0;
            ++fixes;
            if (on_fix != NULL) {
                on_fix("ip_addr", ctx);
            }
        } else if (have_addr) {
            uint32_t mask = 0;
            if (cfg->ip_mask[0] == '\0') {
                (void)snprintf(cfg->ip_mask, sizeof(cfg->ip_mask), "255.255.255.0");
            } else if (!ip_parse(cfg->ip_mask, &mask) || !ip_mask_valid(mask)) {
                (void)snprintf(cfg->ip_mask, sizeof(cfg->ip_mask), "255.255.255.0");
                ++fixes;
                if (on_fix != NULL) {
                    on_fix("ip_mask", ctx);
                }
            }
            (void)ip_parse(cfg->ip_mask, &mask);
            if ((addr & ~mask) == 0u) {
                cfg->ip_mode = 0;
                ++fixes;
                if (on_fix != NULL) {
                    on_fix("ip_addr", ctx);
                }
            } else if (cfg->ip_gw[0] != '\0') {
                uint32_t gw = 0;
                if (!ip_parse(cfg->ip_gw, &gw) || !ip_host_valid(gw) ||
                    !ip_same_subnet(addr, gw, mask)) {
                    cfg->ip_gw[0] = '\0';
                    ++fixes;
                    if (on_fix != NULL) {
                        on_fix("ip_gw", ctx);
                    }
                }
            }
        }
    }

    // Сцены: количество, приоритеты, пины, уровни.
    if (scenes_validate(&cfg->scenes) > 0) {
        ++fixes;
        if (on_fix != NULL) {
            on_fix("scenes", ctx);
        }
    }

    return fixes;
}

const char *params_get(const cct_param_t *p, const cct_config_t *cfg, char *buf, size_t len)
{
    if (p == NULL || cfg == NULL || buf == NULL || len == 0) {
        return buf;
    }
    if (p->type == CCT_P_STR) {
        const char *s = (const char *)field_ptr_const(p, cfg);
        (void)snprintf(buf, len, "%s", (p->flags & CCT_PARAM_F_SECRET) != 0u ? "***" : s);
        return buf;
    }
    if (p->type == CCT_P_MAC) {
        params_format_mac(field_ptr_const(p, cfg), buf, len);
        return buf;
    }
    const uint32_t v = params_get_u32(p, cfg);
    (void)snprintf(buf, len, "%lu", (unsigned long)v);
    return buf;
}

static bool parse_u32(const char *text, uint32_t *out)
{
    if (text == NULL || out == NULL || text[0] == '\0') {
        return false;
    }
    if (text[0] == '-' || text[0] == '+') {
        return false;
    }
    char *end = NULL;
    const unsigned long v = strtoul(text, &end, 10);
    if (end == text || end == NULL || *end != '\0') {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

bool params_parse_mac(const char *text, uint8_t out[6])
{
    if (text == NULL || out == NULL) {
        return false;
    }
    uint8_t mac[6];
    const char *s = text;
    for (int byte = 0; byte < 6; ++byte) {
        const int hi = hex_nibble(s[0]);
        const int lo = (hi < 0) ? -1 : hex_nibble(s[1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        mac[byte] = (uint8_t)((hi << 4) | lo);
        s += 2;
        const char sep = *s;
        if (byte < 5) {
            if (sep != ':' && sep != '-' && sep != '.') {
                return false;
            }
            ++s;
        } else if (sep != '\0') {
            return false;
        }
    }
    memcpy(out, mac, sizeof(mac));
    return true;
}

void params_format_mac(const uint8_t mac[6], char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    if (mac == NULL) {
        buf[0] = '\0';
        return;
    }
    (void)snprintf(buf, len, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
                   mac[5]);
}

cct_param_result_t params_set(const cct_param_t *p, const char *value, cct_config_t *cfg)
{
    if (p == NULL || value == NULL || cfg == NULL) {
        return CCT_PARAM_ERR_VALUE;
    }
    if (p->type == CCT_P_STR) {
        char *dst = (char *)field_ptr(p, cfg);
        const size_t n = strlen(value);
        if (n > (size_t)(p->str_len - 1)) {
            return CCT_PARAM_ERR_VALUE;
        }
        memcpy(dst, value, n);
        dst[n] = '\0';
        return CCT_PARAM_OK;
    }
    if (p->type == CCT_P_MAC) {
        return params_parse_mac(value, (uint8_t *)field_ptr(p, cfg)) ? CCT_PARAM_OK
                                                                    : CCT_PARAM_ERR_VALUE;
    }

    uint32_t v = 0;
    if (!parse_u32(value, &v)) {
        return CCT_PARAM_ERR_VALUE;
    }
    if ((p->flags & CCT_PARAM_F_EVEN) != 0u) {
        v &= ~1u;
    }
    if (v < p->min) {
        v = p->min;
    }
    if (v > p->max) {
        v = p->max;
    }
    put_u32(p, cfg, v);
    return CCT_PARAM_OK;
}

// Ключи, переименованные в 1.11 вместе с ролями (Master -> Hub, Slave -> Node).
// Читаются один раз при загрузке и сохраняются под новым ключом — иначе
// обновление прошивки отвязало бы Node от Hub и сбросило его автономность.
typedef struct {
    const char *name;
    const char *old_key;
} legacy_key_t;

static const legacy_key_t kLegacyKeys[] = {
    {"hub_mac", "master_mac"},
    {"node_fallback_ms", "slv_fb_ms"},
};

const char *params_legacy_key(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(kLegacyKeys) / sizeof(kLegacyKeys[0]); ++i) {
        if (strcmp(kLegacyKeys[i].name, name) == 0) {
            return kLegacyKeys[i].old_key;
        }
    }
    return NULL;
}

const char *params_check_keys(void)
{
    for (size_t i = 0; i < kParamsCount; ++i) {
        if (strlen(kParams[i].key) > CCT_NVS_KEY_MAX) {
            return kParams[i].name;
        }
        const char *old = params_legacy_key(kParams[i].name);
        if (old != NULL && strlen(old) > CCT_NVS_KEY_MAX) {
            return kParams[i].name;
        }
    }
    return NULL;
}
