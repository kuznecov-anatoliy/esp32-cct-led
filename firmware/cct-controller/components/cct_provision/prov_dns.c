// DNS-ответчик captive portal (§11.4).
//
// Телефон, подключившись к точке доступа без интернета, проверяет связь по своим
// адресам (connectivitycheck.gstatic.com, captive.apple.com, msftconnecttest.com).
// Чтобы ОС сама открыла страницу настройки, все A-запросы должны указывать на
// плату: тогда проверка попадает на наш HTTP-сервер, а он отвечает редиректом.
// Без этого человеку пришлось бы вручную вводить 192.168.4.1.

#include "prov_dns.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "prov_dns";

#define PROV_DNS_PORT 53
#define PROV_DNS_STACK 3072
#define PROV_DNS_RCV_TIMEOUT_MS 500
#define PROV_DNS_MAX_PACKET 512

static int s_sock = -1;
static volatile bool s_run;
static uint8_t s_ip[4];

// Копирует имя запроса и возвращает длину вопроса (имя + QTYPE + QCLASS) или 0,
// если пакет обрезан. Сжатие указателей в секции вопроса недопустимо по RFC,
// но защищаемся и от него.
static size_t question_length(const uint8_t *buf, size_t len, unsigned *qtype)
{
    size_t i = 12;
    while (i < len) {
        const uint8_t label = buf[i];
        if (label == 0u) {
            ++i;
            break;
        }
        if ((label & 0xC0u) != 0u) {
            return 0;
        }
        i += 1u + label;
    }
    if (i + 4u > len) {
        return 0;
    }
    *qtype = ((unsigned)buf[i] << 8) | (unsigned)buf[i + 1u];
    return i + 4u - 12u;
}

static void prov_dns_task(void *arg)
{
    (void)arg;
    const int sock = s_sock;
    uint8_t rx[PROV_DNS_MAX_PACKET];
    uint8_t tx[PROV_DNS_MAX_PACKET];
    while (s_run) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &from_len);
        if (n < 12) {
            continue;
        }
        if ((rx[2] & 0x80u) != 0u) {
            continue;  // это уже ответ, не запрос
        }
        const unsigned qdcount = ((unsigned)rx[4] << 8) | rx[5];
        if (qdcount != 1u) {
            continue;
        }
        unsigned qtype = 0;
        const size_t qlen = question_length(rx, (size_t)n, &qtype);
        if (qlen == 0u || 12u + qlen > sizeof(tx)) {
            continue;
        }

        memcpy(tx, rx, 12);
        tx[2] = 0x81;  // QR=1, opcode=0, RD=1
        tx[3] = 0x80;  // RA=1, rcode=0
        tx[6] = 0x00;
        tx[7] = (qtype == 1u) ? 0x01 : 0x00;  // ANCOUNT: отвечаем только на A
        tx[8] = 0x00;
        tx[9] = 0x00;  // NSCOUNT
        tx[10] = 0x00;
        tx[11] = 0x00;  // ARCOUNT
        memcpy(tx + 12, rx + 12, qlen);
        size_t pos = 12u + qlen;

        if (qtype == 1u) {
            static const uint8_t kHead[12] = {
                0xC0, 0x0C,              // имя — указатель на вопрос
                0x00, 0x01,              // TYPE A
                0x00, 0x01,              // CLASS IN
                0x00, 0x00, 0x00, 0x3C,  // TTL 60 с
                0x00, 0x04,              // RDLENGTH
            };
            memcpy(tx + pos, kHead, sizeof(kHead));
            pos += sizeof(kHead);
            memcpy(tx + pos, s_ip, sizeof(s_ip));
            pos += sizeof(s_ip);
        }
        (void)sendto(s_sock, tx, pos, 0, (struct sockaddr *)&from, from_len);
    }
    vTaskDelete(NULL);
}

esp_err_t prov_dns_start(const uint8_t ip[4])
{
    if (ip == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_sock >= 0) {
        memcpy(s_ip, ip, sizeof(s_ip));
        return ESP_OK;
    }
    memcpy(s_ip, ip, sizeof(s_ip));

    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return ESP_FAIL;
    }
    struct timeval tv = {.tv_sec = 0, .tv_usec = PROV_DNS_RCV_TIMEOUT_MS * 1000};
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PROV_DNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        (void)close(sock);
        ESP_LOGW(TAG, "cannot bind UDP/%d", PROV_DNS_PORT);
        return ESP_FAIL;
    }

    s_sock = sock;
    s_run = true;
    if (xTaskCreate(prov_dns_task, "prov_dns", PROV_DNS_STACK, NULL, 2, NULL) != pdPASS) {
        s_run = false;
        (void)close(s_sock);
        s_sock = -1;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "captive DNS on UDP/%d -> %u.%u.%u.%u", PROV_DNS_PORT, ip[0], ip[1], ip[2],
             ip[3]);
    return ESP_OK;
}

void prov_dns_stop(void)
{
    if (s_sock < 0) {
        return;
    }
    s_run = false;
    // Задача проснётся по таймауту приёма (≤ 500 мс), после чего закроет сокет
    // не она — дескриптор освобождаем здесь, recvfrom вернёт ошибку.
    (void)close(s_sock);
    s_sock = -1;
    vTaskDelay(pdMS_TO_TICKS(PROV_DNS_RCV_TIMEOUT_MS + 100));
}
