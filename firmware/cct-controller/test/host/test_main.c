// Прогон хост-тестов: протокол, переходы, приоритеты, гамма, фильтр входов,
// конфигурация, индикация. Проверяются только модули, которые по §15.1
// обязаны собираться без Wi-Fi/ESP-NOW. Прошивка целиком проверяется только
// сборкой в ESP-IDF (idf.py build) — см. README.md.

#include "test_util.h"

int g_checks = 0;
int g_fails = 0;

int main(void)
{
    printf("CCT controller - host unit tests\n\n");

    printf("[1/10] proto: frame 22 bytes, CRC-16/CCITT-FALSE, validation (§10.2, §10.3)\n");
    test_proto();
    printf("[2/10] fade + logic: interpolation, retargeting, priority, durations (§7, 9)\n");
    test_fade_logic();
    printf("[3/10] pwm: gamma table and max resolution (§8.2, 8.3)\n");
    test_pwm_gamma();
    printf("[4/10] input: window, density, hysteresis, confirm, motion hold (§6)\n");
    test_input();
    printf("[5/10] sim: mask, TTL, pulse, counter wrap (§16.8)\n");
    test_sim();
    printf("[6/10] config: defaults, ranges, clamping, NVS keys (§12)\n");
    test_params();
    printf("[7/10] provision: form-urlencoded parsing for the setup page (§11.4)\n");
    test_prov_form();
    printf("[8/10] ip: IPv4 parsing, mask and host checks (12)\n");
    test_ip();
    printf("[9/10] json: escaping and bounded scan-array append\n");
    test_json();
    printf("[10/10] led: indication patterns and state priority (§5.5)\n\n");
    test_led();

    printf("%d checks, %d failure(s)\n", g_checks, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
