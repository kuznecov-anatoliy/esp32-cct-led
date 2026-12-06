// Консоль настройки на встроенном USB Serial/JTAG (§13).
//
// Это USB CDC, а не UART: «115200 8N1» для него неприменимы (§13). Вывод —
// построчный `ключ=значение`, только ASCII (§13.2 п.5).

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Устанавливает драйвер USB Serial/JTAG и создаёт cli_task (prio 2).
esp_err_t cli_init(void);

#ifdef __cplusplus
}
#endif
