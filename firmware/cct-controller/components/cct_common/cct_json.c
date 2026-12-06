// JSON-хелперы: экранирование и запись элемента скана (см. cct_json.h).

#include "cct_json.h"

#include <stdio.h>
#include <string.h>

void cct_json_escape(const char *in, char *out, size_t len)
{
    if (out == NULL || len == 0) {
        return;
    }
    size_t o = 0;
    for (const char *p = in; p != NULL && *p != '\0' && o + 7 < len; ++p) {
        const unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20u) {
            out[o++] = ' ';
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

bool cct_json_scan_append(char *buf, size_t cap, size_t *len, size_t *count,
                          const char *ssid, int rssi, unsigned channel, bool secure)
{
    if (buf == NULL || len == NULL || count == NULL || *len >= cap) {
        return false;
    }
    // Сначала собираем запись отдельно: snprintf при нехватке места обрезает
    // строку, но возвращает полную длину. Проверка этой длины до копирования —
    // и есть защита от переполнения.
    char item[192];
    char esc[96];
    cct_json_escape(ssid, esc, sizeof(esc));
    const int n = snprintf(item, sizeof(item), "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,\"sec\":%u}",
                           (*count != 0u) ? "," : "", esc, rssi, channel, secure ? 1u : 0u);
    if (n <= 0 || (size_t)n >= sizeof(item)) {
        return false;
    }
    const size_t room = cap - *len;
    // Два байта остаются под "]}"; запись, которая не влезает целиком, не
    // добавляется (лучше меньше сетей, чем битый JSON или запись за границей).
    if ((size_t)n + 2u >= room) {
        return false;
    }
    memcpy(buf + *len, item, (size_t)n);
    *len += (size_t)n;
    ++*count;
    return true;
}
