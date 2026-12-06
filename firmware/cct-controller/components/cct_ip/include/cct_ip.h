// Разбор и форматирование IPv4-адресов (§12: ip_addr, ip_mask, ip_gw).
//
// Чистый C без ESP-IDF и lwIP: модуль компилируется на хосте и покрыт
// host-тестами. Адреса хранятся в сетевом порядке байт (uint32_t, как в lwIP).

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// "192.168.1.50" → 0xC0A80132 (сетевой порядок). false — синтаксическая ошибка:
// пустая строка, лишние символы, часть > 255, больше четырёх частей, пробелы.
bool ip_parse(const char *text, uint32_t *out);

// 0xC0A80132 → "192.168.1.50". Всегда завершает строку нулём; при нехватке
// места результат обрезается.
void ip_format(uint32_t addr, char *buf, size_t len);

// 0xC0A80132 → {192, 168, 1, 50}: байты в том же порядке, что октеты в строке,
// первый октет — в out[0]. Так адрес попадает в кадр MSG_INFO и в URL Node
// (`/api/node/ota`). Перепутать порядок здесь стоит и показа, и OTA.
void ip_to_bytes(uint32_t addr, uint8_t out[4]);

// Маска непрерывна слева: 255.255.255.0 — да, 255.0.255.0 — нет.
bool ip_mask_valid(uint32_t mask);

// Адрес пригоден для узла: не 0.0.0.0, не 127/8, не 169.254/16, не multicast,
// не broadcast.
bool ip_host_valid(uint32_t addr);

// Одна подсеть: (a & mask) == (b & mask).
bool ip_same_subnet(uint32_t a, uint32_t b, uint32_t mask);

#ifdef __cplusplus
}
#endif
