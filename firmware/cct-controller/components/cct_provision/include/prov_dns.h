// DNS-ответчик captive portal (§11.4).

#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Отвечать на все A-запросы адресом платы ip[4] (например {192,168,4,1}).
esp_err_t prov_dns_start(const uint8_t ip[4]);
void prov_dns_stop(void);

#ifdef __cplusplus
}
#endif
