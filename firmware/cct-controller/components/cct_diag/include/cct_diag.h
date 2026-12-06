// Счётчики диагностики и heap (§13.1 команда `diag stats`, §17).
// Модуль намеренно без зависимостей от других компонентов: счётчики пишутся из
// разных задач, поэтому доступ синхронизирован критической секцией.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CCT_STAT_TX_OK = 0,
    CCT_STAT_TX_FAIL,
    CCT_STAT_RX_BAD_LEN,
    CCT_STAT_RX_BAD_VER,
    CCT_STAT_RX_BAD_RANGE,
    CCT_STAT_RX_BAD_CRC,
    CCT_STAT_SEQ_SKIPS,
    CCT_STAT_LINK_LOST,
    CCT_STAT_OTA_OK,
    CCT_STAT_OTA_ABORTED,
    CCT_STAT_OTA_ROLLBACKS,
    CCT_STAT_COUNT,
} cct_stat_t;

void diag_inc(cct_stat_t stat);
void diag_add(cct_stat_t stat, uint32_t value);
uint32_t diag_get(cct_stat_t stat);

// Имя счётчика для машинночитаемого вывода `diag stats` (§13.1, §13.2 п.5).
const char *diag_stat_name(cct_stat_t stat);

uint32_t diag_uptime_s(void);
uint32_t diag_heap_free(void);
uint32_t diag_heap_min(void);

#ifdef __cplusplus
}
#endif
