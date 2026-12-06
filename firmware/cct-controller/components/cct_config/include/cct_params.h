// Конфигурация: структура, таблица параметров, умолчания и валидация (§12).
//
// Модуль чистый: ни NVS, ни ESP-IDF. Сцены живут в отдельном blob (cct_config.c),
// потому что их число и состав меняются из веб-интерфейса.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CCT_NVS_KEY_MAX 15
#define CCT_NVS_NAMESPACE "cctcfg"
// 3 — сцены переехали в список с приоритетами и пинами (§12). Старые
// ключи сцен не читаются: список после обновления пуст.
#define CCT_CONFIG_VERSION 3

#define CCT_SSID_LEN 33
#define CCT_WIFI_PASS_LEN 64
#define CCT_OTA_PASS_LEN 33
#define CCT_IP_LEN 16

typedef enum {
    CCT_ROLE_NODE = 0,
    CCT_ROLE_HUB = 1,
} cct_role_t;

typedef struct {
    // --- Сцены (§7) ---
    cct_scenes_t scenes;

    // --- Переходы (§9.5) ---
    cct_fade_times_t fade;

    // --- Входы (§6.4) ---
    uint16_t input_window_ms;
    uint16_t input_confirm_ms;
    uint8_t in_density_pct;

    // --- Связь (§10.4, §10.5) ---
    uint16_t heartbeat_interval_ms;
    uint16_t connection_timeout_ms;
    uint32_t node_fallback_ms;  // Node: через сколько без Hub перейти на свои входы
    uint8_t espnow_ch;

    // --- Привязка Node к Hub (§10.7) ---
    // Нулевой MAC — не привязан: Node отвечает на «кто здесь» и ждёт привязки.
    uint8_t hub_mac[6];

    // --- PWM (§8) ---
    uint32_t pwm_frequency;
    uint8_t pwm_resolution;
    uint8_t gamma_on;

    // --- Wi-Fi (§11) ---
    char wifi_ssid[CCT_SSID_LEN];
    char wifi_password[CCT_WIFI_PASS_LEN];
    uint8_t ps_mode;

    // --- Постоянный адрес (§11) ---
    uint8_t ip_mode;  // 0 — DHCP, 1 — постоянный
    char ip_addr[CCT_IP_LEN];
    char ip_mask[CCT_IP_LEN];
    char ip_gw[CCT_IP_LEN];

    // --- Режим настройки по SoftAP (§11.4) ---
    uint8_t ap_enable;
    uint16_t ap_timeout_s;

    // --- OTA (§16.6) ---
    uint8_t ota_enable;
    char ota_password[CCT_OTA_PASS_LEN];

    // --- Идентификация и служебное ---
    uint8_t device_role;  // только для диагностики, перезаписывается из сборки
    uint8_t device_id;
    uint8_t log_level;
    uint16_t config_version;
} cct_config_t;

typedef enum {
    CCT_P_U8 = 0,
    CCT_P_U16,
    CCT_P_U32,
    CCT_P_STR,
    CCT_P_MAC,
} cct_param_type_t;

#define CCT_PARAM_F_EVEN 0x01u
#define CCT_PARAM_F_SECRET 0x02u

typedef struct {
    const char *name;
    const char *key;
    cct_param_type_t type;
    uint16_t offset;
    uint16_t str_len;
    uint32_t min;
    uint32_t max;
    uint8_t flags;
} cct_param_t;

typedef enum {
    CCT_PARAM_OK = 0,
    CCT_PARAM_ERR_VALUE,
    CCT_PARAM_ERR_TYPE,
} cct_param_result_t;

const cct_param_t *params_all(size_t *count);
const cct_param_t *params_find(const char *name);

void params_defaults(cct_config_t *cfg, uint8_t build_role);

// Приведение к допустимым значениям. Возвращает число исправлений; для каждого
// исправления вызывается on_fix (может быть NULL).
int params_validate(cct_config_t *cfg, void (*on_fix)(const char *name, void *ctx), void *ctx);

cct_param_result_t params_set(const cct_param_t *p, const char *value, cct_config_t *cfg);

const char *params_get(const cct_param_t *p, const cct_config_t *cfg, char *buf, size_t len);

uint32_t params_get_u32(const cct_param_t *p, const cct_config_t *cfg);

// Длина строкового параметра в байтах (0 — не строка). Нужна для placeholder
// секрета: params_get() отдаёт маску, и по ней длину не узнать.
size_t params_str_len(const cct_param_t *p, const cct_config_t *cfg);

bool params_parse_mac(const char *text, uint8_t out[6]);
void params_format_mac(const uint8_t mac[6], char *buf, size_t len);

const char *params_check_keys(void);

// Ключ NVS, под которым параметр хранился до 1.11, когда роли назывались
// Master/Slave (§12.1 п.5). NULL — параметр не переименовывался.
// Значение нужно ровно один раз: при загрузке оно переносится под новый ключ,
// иначе обновление прошивки теряло бы привязку к Hub и таймаут автономности Node.
const char *params_legacy_key(const char *name);

#ifdef __cplusplus
}
#endif
