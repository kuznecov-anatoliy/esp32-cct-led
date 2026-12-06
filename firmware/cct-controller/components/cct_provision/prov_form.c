// Разбор form-urlencoded (§11.4). Чистый C: ни ESP-IDF, ни NVS.

#include "prov_form.h"

#include <stdbool.h>
#include <string.h>

static int hex_value(char c)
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

// Декодирование ограниченного отрезка: тело запроса — не C-строка, поэтому
// границы задаёт вызывающий. Возвращает true, если всё поместилось.
static bool decode_range(const char *in, size_t in_len, char *out, size_t out_len,
                         size_t *out_len_used)
{
    size_t o = 0;
    bool fits = true;
    for (size_t i = 0; i < in_len; ++i) {
        char c = in[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && i + 2 < in_len) {
            const int hi = hex_value(in[i + 1]);
            const int lo = hex_value(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                c = (char)((hi << 4) | lo);
                i += 2;
            }
        }
        if (o + 1u >= out_len) {  // оставляем место под '\0'
            fits = false;
            break;
        }
        out[o++] = c;
    }
    out[o] = '\0';
    if (out_len_used != NULL) {
        *out_len_used = o;
    }
    return fits;
}

size_t prov_url_decode(const char *in, char *out, size_t out_len)
{
    if (in == NULL || out == NULL || out_len == 0) {
        return 0;
    }
    size_t used = 0;
    (void)decode_range(in, strlen(in), out, out_len, &used);
    return used;
}

prov_form_result_t prov_form_get(const char *body, const char *key, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return PROV_FORM_MISSING;
    }
    out[0] = '\0';
    if (body == NULL || key == NULL) {
        return PROV_FORM_MISSING;
    }
    const size_t key_len = strlen(key);
    if (key_len == 0) {
        return PROV_FORM_MISSING;
    }

    const char *p = body;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        const char *end = (amp != NULL) ? amp : p + strlen(p);
        const char *eq = (const char *)memchr(p, '=', (size_t)(end - p));
        if (eq != NULL) {
            const size_t name_len = (size_t)(eq - p);
            if (name_len == key_len && memcmp(p, key, key_len) == 0) {
                size_t used = 0;
                const bool fits = decode_range(eq + 1, (size_t)(end - eq - 1), out, out_len, &used);
                return fits ? PROV_FORM_OK : PROV_FORM_TOO_LONG;
            }
        }
        if (amp == NULL) {
            break;
        }
        p = amp + 1;
    }
    return PROV_FORM_MISSING;
}
