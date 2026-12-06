// Разбор/форматирование IPv4 (§12). Чистый C — покрыто host-тестами.

#include "cct_ip.h"

#include <stdio.h>
#include <string.h>

// Строка разбирается вручную, а не через inet_pton: так поведение одинаково на
// хосте и на ESP32, и не требуется lwIP в host-тестах.
bool ip_parse(const char *text, uint32_t *out)
{
    if (text == NULL || out == NULL) {
        return false;
    }
    const char *p = text;
    uint32_t parts[4];
    for (int i = 0; i < 4; ++i) {
        // Пробелы и знаки не допускаются: значение приходит из CLI или формы.
        if (*p < '0' || *p > '9') {
            return false;
        }
        uint32_t v = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10u + (uint32_t)(*p - '0');
            if (v > 255u) {
                return false;
            }
            ++p;
            if (++digits > 3) {
                return false;
            }
        }
        parts[i] = v;
        if (i < 3) {
            if (*p != '.') {
                return false;
            }
            ++p;
        }
    }
    if (*p != '\0') {
        return false;  // «192.168.1.1/24», «192.168.1.1 » и прочее
    }
    *out = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return true;
}

void ip_format(uint32_t addr, char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    (void)snprintf(buf, len, "%u.%u.%u.%u", (unsigned)((addr >> 24) & 0xFFu),
                   (unsigned)((addr >> 16) & 0xFFu), (unsigned)((addr >> 8) & 0xFFu),
                   (unsigned)(addr & 0xFFu));
}

void ip_to_bytes(uint32_t addr, uint8_t out[4])
{
    if (out == NULL) {
        return;
    }
    // Старший байт — первый октет: ровно то же соглашение, что в ip_parse и
    // ip_format. Обратный порядок превращал 192.168.1.57 в 57.1.168.192.
    out[0] = (uint8_t)((addr >> 24) & 0xFFu);
    out[1] = (uint8_t)((addr >> 16) & 0xFFu);
    out[2] = (uint8_t)((addr >> 8) & 0xFFu);
    out[3] = (uint8_t)(addr & 0xFFu);
}

bool ip_mask_valid(uint32_t mask)
{
    // Маска обязана начинаться с единиц: инвертируем и проверяем, что инверсия
    // — непрерывный хвост нулей.
    const uint32_t inv = ~mask;
    return (inv & (inv + 1u)) == 0u && mask != 0u;
}

bool ip_host_valid(uint32_t addr)
{
    if (addr == 0u) {
        return false;  // 0.0.0.0
    }
    if ((addr & 0xFF000000u) == 0x7F000000u) {
        return false;  // 127/8 — loopback
    }
    if ((addr & 0xFFFF0000u) == 0xA9FE0000u) {
        return false;  // 169.254/16 — link-local без DHCP
    }
    if ((addr & 0xF0000000u) == 0xE0000000u) {
        return false;  // 224/4 — multicast
    }
    if ((addr & 0xFFu) == 0xFFu) {
        return false;  // broadcast своей подсети
    }
    return true;
}

bool ip_same_subnet(uint32_t a, uint32_t b, uint32_t mask)
{
    return (a & mask) == (b & mask);
}
