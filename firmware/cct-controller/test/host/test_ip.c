// Тесты разбора IPv4 (§12: ip_addr, ip_mask, ip_gw).
//
// Проверяется именно то, на чём ошибается наивный разбор: лишние символы,
// переполнение части, маска не «слева единицы», адрес узла вместо адреса сети.

#include "test_util.h"

#include <stdio.h>
#include <string.h>

#include "cct_ip.h"

static void test_parse(void)
{
    uint32_t a = 0;
    CHECK(ip_parse("192.168.1.50", &a));
    CHECK_I(a, 0xC0A80132u);
    CHECK(ip_parse("0.0.0.0", &a));
    CHECK_I(a, 0u);
    CHECK(ip_parse("255.255.255.255", &a));
    CHECK_I(a, 0xFFFFFFFFu);
    CHECK(ip_parse("10.0.0.1", &a));
    CHECK_I(a, 0x0A000001u);

    // Синтаксические ошибки: ни одна не должна дать «почти правильный» адрес.
    CHECK(!ip_parse("", &a));
    CHECK(!ip_parse("192.168.1", &a));
    CHECK(!ip_parse("192.168.1.1.1", &a));
    CHECK(!ip_parse("192.168.1.256", &a));
    CHECK(!ip_parse("192.168.1.1000", &a));
    CHECK(!ip_parse("192.168..1", &a));
    CHECK(!ip_parse(" 192.168.1.1", &a));
    CHECK(!ip_parse("192.168.1.1 ", &a));
    CHECK(!ip_parse("192.168.1.1/24", &a));
    CHECK(!ip_parse("-1.0.0.0", &a));
    CHECK(!ip_parse("a.b.c.d", &a));
    CHECK(!ip_parse("192.168.1.", &a));
    CHECK(!ip_parse(NULL, &a));
}

static void test_format(void)
{
    char buf[16];
    ip_format(0xC0A80132u, buf, sizeof(buf));
    CHECK(strcmp(buf, "192.168.1.50") == 0);
    ip_format(0u, buf, sizeof(buf));
    CHECK(strcmp(buf, "0.0.0.0") == 0);
    ip_format(0xFFFFFFFFu, buf, sizeof(buf));
    CHECK(strcmp(buf, "255.255.255.255") == 0);

    // Обрезка не должна выходить за буфер.
    char small[8];
    memset(small, 'x', sizeof(small));
    ip_format(0xC0A80132u, small, sizeof(small));
    CHECK(small[sizeof(small) - 1] == '\0');
}

static void test_mask_and_host(void)
{
    CHECK(ip_mask_valid(0xFFFFFF00u));  // 255.255.255.0
    CHECK(ip_mask_valid(0xFFFF0000u));  // 255.255.0.0
    CHECK(ip_mask_valid(0xFFFFFFFCu));  // 255.255.255.252
    CHECK(!ip_mask_valid(0xFF00FF00u)); // «дыра» в маске
    CHECK(!ip_mask_valid(0u));
    CHECK(!ip_mask_valid(0x0000FFFFu)); // единицы справа

    CHECK(ip_host_valid(0xC0A80132u));
    CHECK(!ip_host_valid(0u));
    CHECK(!ip_host_valid(0x7F000001u));    // 127.0.0.1
    CHECK(!ip_host_valid(0xA9FE0005u));    // 169.254.x.x
    CHECK(!ip_host_valid(0xE0000001u));    // multicast
    CHECK(!ip_host_valid(0xC0A801FFu));    // .255 — broadcast

    CHECK(ip_same_subnet(0xC0A80101u, 0xC0A801FEu, 0xFFFFFF00u));
    CHECK(!ip_same_subnet(0xC0A80101u, 0xC0A80201u, 0xFFFFFF00u));
}

static void test_bytes(void)
{
    // Порядок октетов в кадре MSG_INFO и в URL Node: ip[0] — первый октет.
    // Обратная запись (192.168.1.57 → 57.1.168.192) ломает и показ адреса,
    // и обращение Hub’а к /status и /ota.
    uint8_t b[4] = {0xAA, 0xAA, 0xAA, 0xAA};
    uint32_t a = 0;
    CHECK(ip_parse("192.168.1.57", &a));
    ip_to_bytes(a, b);
    CHECK_I(b[0], 192u);
    CHECK_I(b[1], 168u);
    CHECK_I(b[2], 1u);
    CHECK_I(b[3], 57u);

    ip_to_bytes(0u, b);
    CHECK_I(b[0], 0u);
    CHECK_I(b[3], 0u);

    ip_to_bytes(0xFFFFFFFFu, b);
    CHECK_I(b[0], 255u);
    CHECK_I(b[3], 255u);

    // Разбор → байты → строка даёт исходный адрес на всём наборе.
    const char *samples[] = {"10.1.2.3", "172.16.255.254", "1.2.3.4"};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
        CHECK(ip_parse(samples[i], &a));
        ip_to_bytes(a, b);
        char buf[16];
        (void)snprintf(buf, sizeof(buf), "%u.%u.%u.%u", (unsigned)b[0], (unsigned)b[1],
                       (unsigned)b[2], (unsigned)b[3]);
        CHECK(strcmp(buf, samples[i]) == 0);
    }
}

static void test_consistency(void)
{
    // Разбор и форматирование взаимно обратны на всём наборе адресов.
    const char *samples[] = {"192.168.1.50", "10.1.2.3", "172.16.255.254", "1.2.3.4"};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
        uint32_t a = 0;
        CHECK(ip_parse(samples[i], &a));
        char buf[16];
        ip_format(a, buf, sizeof(buf));
        CHECK(strcmp(buf, samples[i]) == 0);
    }
}

void test_ip(void)
{
    test_parse();
    test_format();
    test_bytes();
    test_mask_and_host();
    test_consistency();
}
