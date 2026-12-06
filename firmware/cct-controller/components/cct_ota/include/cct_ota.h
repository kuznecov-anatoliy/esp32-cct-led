// Обновление прошивки по Wi-Fi (§16): HTTP-сервер на устройстве, приём
// образа в неактивный слот, проверка esp_app_desc_t, автоматический откат.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_HTTP_PORT 80
#define OTA_MIN_FREE_HEAP 61440u  // §16.1 п.5: ≥ 60 КБ перед приёмом
#define OTA_VALID_DELAY_MS 10000  // §14.1 шаг 9: отметка валидности через 10 с
#define OTA_REBOOT_DELAY_MS 1000  // §16.3 п.5: перезагрузка через 1 с

typedef enum {
    OTA_STATE_DISABLED = 0,
    OTA_STATE_OFFLINE,   // нет STA-подключения (§16.1 п.1)
    OTA_STATE_READY,
    OTA_STATE_RECEIVING,
    OTA_STATE_ERROR,
} ota_state_t;

typedef struct {
    ota_state_t state;
    bool enabled;
    bool server_running;
    bool pending_verify;   // текущий образ ещё не подтверждён (§16.4 п.3)
    char ip[16];
    char slot[17];          // метка раздела: до 16 символов + NUL (esp_partition_t.label)
    char version[33];
    uint32_t received_bytes;
    uint32_t total_bytes;
} ota_status_t;

const char *ota_state_name(ota_state_t state);

// Проверка слота и состояния образа, детект откатов, подписка на события Wi-Fi.
esp_err_t ota_init(void);

// §14.1 шаг 9: если образ в PENDING_VERIFY — отметка валидности через 10 с.
void ota_start_valid_timer(void);

// Команда `ota enable 0|1` (§13.1).
esp_err_t ota_set_enabled(bool enabled);

void ota_get_status(ota_status_t *out);

// Команда `ota rollback`: принудительное переключение загрузочного раздела.
esp_err_t ota_rollback_now(void);

#ifdef __cplusplus
}
#endif
