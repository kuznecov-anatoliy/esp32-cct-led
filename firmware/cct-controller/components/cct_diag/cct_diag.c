// Счётчики диагностики (§13.1, §18).

#include "cct_diag.h"

#include <inttypes.h>

#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_stats[CCT_STAT_COUNT];

static const char *kNames[CCT_STAT_COUNT] = {
    "tx_ok",      "tx_fail",   "rx_bad_len", "rx_bad_ver", "rx_bad_range", "rx_bad_crc",
    "seq_skips",  "link_lost", "ota_ok",     "ota_aborted", "ota_rollbacks",
};

void diag_inc(cct_stat_t stat)
{
    diag_add(stat, 1u);
}

void diag_add(cct_stat_t stat, uint32_t value)
{
    if ((unsigned)stat >= (unsigned)CCT_STAT_COUNT) {
        return;
    }
    // Задачи `link` (ESP-NOW callbacks) и `httpd` пишут одновременно: без
    // критической секции счётчик терял бы инкременты.
    portENTER_CRITICAL(&s_mux);
    s_stats[stat] += value;
    portEXIT_CRITICAL(&s_mux);
}

uint32_t diag_get(cct_stat_t stat)
{
    if ((unsigned)stat >= (unsigned)CCT_STAT_COUNT) {
        return 0;
    }
    portENTER_CRITICAL(&s_mux);
    const uint32_t v = s_stats[stat];
    portEXIT_CRITICAL(&s_mux);
    return v;
}

const char *diag_stat_name(cct_stat_t stat)
{
    if ((unsigned)stat >= (unsigned)CCT_STAT_COUNT) {
        return "unknown";
    }
    return kNames[stat];
}

uint32_t diag_uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

uint32_t diag_heap_free(void)
{
    return (uint32_t)esp_get_free_heap_size();
}

uint32_t diag_heap_min(void)
{
    return (uint32_t)esp_get_minimum_free_heap_size();
}
