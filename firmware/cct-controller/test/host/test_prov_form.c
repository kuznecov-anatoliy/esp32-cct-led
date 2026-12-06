// Разбор form-urlencoded для страницы настройки (§11.4).

#include "test_util.h"

#include <string.h>

#include "prov_form.h"

static void test_decode(void)
{
    char out[64];

    CHECK_I(prov_url_decode("Home", out, sizeof(out)), 4u);
    CHECK(strcmp(out, "Home") == 0);

    // %XX и '+': именно так браузер кодирует пробел и не-ASCII байты.
    CHECK_I(prov_url_decode("My+Net", out, sizeof(out)), 6u);
    CHECK(strcmp(out, "My Net") == 0);

    CHECK_I(prov_url_decode("a%20b", out, sizeof(out)), 3u);
    CHECK(strcmp(out, "a b") == 0);

    CHECK_I(prov_url_decode("%41%42%43", out, sizeof(out)), 3u);
    CHECK(strcmp(out, "ABC") == 0);

    // Шестнадцатеричные цифры в нижнем регистре тоже допустимы.
    CHECK_I(prov_url_decode("%2f", out, sizeof(out)), 1u);
    CHECK(strcmp(out, "/") == 0);

    // Кириллица в UTF-8: %D0%9F%D1%80%D0%B8%D0%B2%D0%B5%D1%82.
    CHECK_I(prov_url_decode("%D0%9F%D1%80%D0%B8%D0%B2%D0%B5%D1%82", out, sizeof(out)),
           strlen("Привет"));
    CHECK(strcmp(out, "Привет") == 0);

    // Неполная последовательность остаётся как есть, а не съедает соседний байт.
    CHECK_I(prov_url_decode("a%4", out, sizeof(out)), 3u);
    CHECK(strcmp(out, "a%4") == 0);
    CHECK_I(prov_url_decode("a%zz", out, sizeof(out)), 4u);
    CHECK(strcmp(out, "a%zz") == 0);

    // Пустая строка и NULL.
    CHECK_I(prov_url_decode("", out, sizeof(out)), 0u);
    CHECK(strcmp(out, "") == 0);
    CHECK_I(prov_url_decode(NULL, out, sizeof(out)), 0u);

    // Обрезка по размеру буфера: результат всегда с терминатором.
    char small[5];
    CHECK_I(prov_url_decode("abcdefgh", small, sizeof(small)), 4u);
    CHECK(strcmp(small, "abcd") == 0);
}

static void test_form(void)
{
    char ssid[40];
    char pass[70];

    CHECK_I(prov_form_get("ssid=Home&pass=secret", "ssid", ssid, sizeof(ssid)), PROV_FORM_OK);
    CHECK(strcmp(ssid, "Home") == 0);
    CHECK_I(prov_form_get("ssid=Home&pass=secret", "pass", pass, sizeof(pass)), PROV_FORM_OK);
    CHECK(strcmp(pass, "secret") == 0);

    // Пробелы в SSID и пароле — частая причина «не подключается».
    CHECK_I(prov_form_get("ssid=My+Net&pass=a+b+c", "ssid", ssid, sizeof(ssid)), PROV_FORM_OK);
    CHECK(strcmp(ssid, "My Net") == 0);
    CHECK_I(prov_form_get("ssid=My+Net&pass=a+b+c", "pass", pass, sizeof(pass)), PROV_FORM_OK);
    CHECK(strcmp(pass, "a b c") == 0);

    // Пустое значение — это найденное поле с пустой строкой (открытая сеть).
    CHECK_I(prov_form_get("ssid=Home&pass=", "pass", pass, sizeof(pass)), PROV_FORM_OK);
    CHECK(strcmp(pass, "") == 0);

    // Отсутствующее поле.
    CHECK_I(prov_form_get("ssid=Home", "pass", pass, sizeof(pass)), PROV_FORM_MISSING);
    CHECK(strcmp(pass, "") == 0);

    // Имя поля сравнивается целиком, а не по префиксу.
    CHECK_I(prov_form_get("ssid2=Home", "ssid", ssid, sizeof(ssid)), PROV_FORM_MISSING);

    // Первое совпадение выигрывает, как в браузере.
    CHECK_I(prov_form_get("ssid=A&ssid=B", "ssid", ssid, sizeof(ssid)), PROV_FORM_OK);
    CHECK(strcmp(ssid, "A") == 0);

    // Значение с '=' внутри (base64-подобное) не обрезается на втором '='.
    CHECK_I(prov_form_get("pass=ab%3Dcd", "pass", pass, sizeof(pass)), PROV_FORM_OK);
    CHECK(strcmp(pass, "ab=cd") == 0);

    // Тело без '=' вообще.
    CHECK_I(prov_form_get("garbage", "ssid", ssid, sizeof(ssid)), PROV_FORM_MISSING);

    // Ключ в конце без завершающего '&'.
    CHECK_I(prov_form_get("pass=x&ssid=Last", "ssid", ssid, sizeof(ssid)), PROV_FORM_OK);
    CHECK(strcmp(ssid, "Last") == 0);

    // Пустые сегменты (двойной '&') не ломают разбор.
    CHECK_I(prov_form_get("&&ssid=Home&&", "ssid", ssid, sizeof(ssid)), PROV_FORM_OK);
    CHECK(strcmp(ssid, "Home") == 0);

    // Слишком длинное значение для буфера — это не «пусто», а отдельный код.
    char tiny[4];
    CHECK_I(prov_form_get("ssid=LongNetwork", "ssid", tiny, sizeof(tiny)), PROV_FORM_TOO_LONG);
    CHECK(strcmp(tiny, "Lon") == 0);

    // NULL-аргументы.
    CHECK_I(prov_form_get(NULL, "ssid", ssid, sizeof(ssid)), PROV_FORM_MISSING);
    CHECK_I(prov_form_get("ssid=x", NULL, ssid, sizeof(ssid)), PROV_FORM_MISSING);
    CHECK_I(prov_form_get("ssid=x", "ssid", NULL, 0), PROV_FORM_MISSING);
}

void test_prov_form(void)
{
    test_decode();
    test_form();
}
