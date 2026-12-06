// JSON-хелперы: экранирование и запись элемента скана, включая границу буфера
// Старый formatter писал за границей при длинном SSID.

#include "test_util.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cct_json.h"

static void fill_quotes(char *dst, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        dst[i] = '"';
    }
    dst[len] = '\0';
}

static void test_escape(void)
{
    char out[64];
    cct_json_escape("a\"b\\c", out, sizeof(out));
    CHECK(strcmp(out, "a\\\"b\\\\c") == 0);

    // Управляющий символ не ломает JSON: заменяется пробелом.
    cct_json_escape("a\x01"
                    "b",
                    out, sizeof(out));
    CHECK(strcmp(out, "a b") == 0);

    // Обрезка: буфер всегда завершён, даже если строка длиннее.
    char small[8];
    memset(small, 'X', sizeof(small));
    cct_json_escape("aaaaaaaaaaaaaaaa", small, sizeof(small));
    CHECK(small[0] == 'a');
    CHECK(small[1] == '\0');
    CHECK(strlen(small) < sizeof(small));
}

static void test_scan_append(void)
{
    char buf[256];
    const char head[] = "{\"nets\":[";
    size_t len = strlen(head);
    memcpy(buf, head, len);
    size_t count = 0;

    CHECK(cct_json_scan_append(buf, sizeof(buf), &len, &count, "Home", -70, 6, true));
    CHECK_I(count, 1);
    CHECK(strstr(buf, "{\"ssid\":\"Home\",\"rssi\":-70,\"ch\":6,\"sec\":1}") != NULL);

    // 32 кавычки в SSID: после экранирования это 64 байта; запись должна
    // добавиться целиком, а не обрезаться по границе буфера.
    char hostile[33];
    fill_quotes(hostile, 32);
    const size_t before = len;
    CHECK(cct_json_scan_append(buf, sizeof(buf), &len, &count, hostile, -40, 1, false));
    CHECK_I(count, 2);
    CHECK(len > before);
    CHECK(len + 2 < sizeof(buf));
    CHECK(strstr(buf, "\\\"\\\"") != NULL);

    // Закрываем массив так же, как обработчик, и проверяем, что длина не врёт.
    CHECK(len + 2 < sizeof(buf));
    buf[len++] = ']';
    buf[len++] = '}';
    buf[len] = '\0';
    CHECK(strcmp(buf + len - 2, "]}") == 0);
}

static void test_scan_capacity(void)
{
    // Буфер с «канарейкой» после cap: helper не имеет права писать дальше cap.
    uint8_t raw[96];
    memset(raw, 0xA5, sizeof(raw));
    char *buf = (char *)raw;
    const size_t cap = 64;
    const char head[] = "{\"nets\":[";
    const size_t head_len = strlen(head);
    memcpy(buf, head, head_len);
    size_t len = head_len;
    size_t count = 0;

    // Запись, которая не влезает целиком: helper обязан вернуть false и не
    // сдвинуть len — иначе обработчик писал бы buf[len] за границей.
    char long_ssid[64];
    memset(long_ssid, 'a', sizeof(long_ssid));
    long_ssid[63] = '\0';
    const size_t before_len = len;
    CHECK(!cct_json_scan_append(buf, cap, &len, &count, long_ssid, -1, 1, false));
    CHECK_I(len, before_len);
    CHECK_I(count, 0);
    for (size_t i = cap; i < sizeof(raw); ++i) {
        CHECK_I(raw[i], 0xA5);
    }
    CHECK(len + 2 < cap);
    buf[len] = '\0';

    // Маленькая запись в тот же буфер проходит.
    CHECK(cct_json_scan_append(buf, cap, &len, &count, "x", -1, 1, false));
    CHECK_I(count, 1);
    CHECK(len + 2 < cap);
}

static void test_scan_fill(void)
{
    // Шесть записей с длинными SSID: helper добавляет столько, сколько влезает,
    // и ни одна не выходит за cap.
    char buf[1200];
    const char head[] = "{\"nets\":[";
    size_t len = strlen(head);
    memcpy(buf, head, len);
    size_t count = 0;
    char ssid[33];
    for (int i = 0; i < 6; ++i) {
        memset(ssid, 'A' + i, 32);
        ssid[32] = '\0';
        const bool ok = cct_json_scan_append(buf, sizeof(buf), &len, &count, ssid, -i, (unsigned)i + 1,
                                             (i % 2) == 0);
        if (!ok) {
            break;
        }
        CHECK(len + 2 < sizeof(buf));
    }
    CHECK(count >= 1);
    CHECK(count <= 6);
    buf[len] = '\0';
    // Строка должна оставаться валидным префиксом JSON-массива.
    CHECK(buf[0] == '{');
    CHECK(strstr(buf, "\"nets\":[") == buf + 1);
}

void test_json(void)
{
    test_escape();
    test_scan_append();
    test_scan_capacity();
    test_scan_fill();
}
