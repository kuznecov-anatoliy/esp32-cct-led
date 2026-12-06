// ESP-NOW: Hub рассылает MSG_CMD/heartbeat и принимает ACK, Node принимает
// команды, подтверждает их ACK и следит за связью (§10, §10.6.1).
//
// Hub — единственный отправитель команд: локальная лента управляется
// независимо от результата отправки (критерий №7, §10.7). Node команд не
// отправляет: его единственный кадр — ACK (§10.1).

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "cct_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LINK_MAX_PEERS 10  // §10.5 п.1
// Сколько Node Hub помнит по их MSG_INFO (§16.9). Таблица нужна
// только для обновления прошивки, поэтому она больше таблицы пиров и не
// ограничена настройкой node_count: адрес приходит сам, без ручного ввода.
#define LINK_DEVICES_MAX 32

// Поиск канала Node (§10.6.1 п.1, п.3).
#define LINK_SCAN_CH_MAX 13
#define LINK_SCAN_ATTEMPTS 3         // не более 3 попыток подряд
#define LINK_SCAN_PAUSE_MS 10000u    // затем пауза 10 с
#define LINK_SCAN_DWELL_MS 60u       // сколько слушать канал за один заход
#define LINK_NODE_TICK_MS 50u       // период супервизии связи на Node

typedef struct {
    uint8_t id;
    uint8_t mac[6];
    bool broadcast;    // MAC не задан → FF:FF:FF:FF:FF:FF (§10.5 п.4)
    bool online;
    uint32_t last_ack_ms;   // 0 — ACK ещё не получен
    uint32_t ack_age_ms;
    uint32_t tx_ok;
    uint32_t tx_fail;
} link_peer_status_t;

typedef struct {
    bool ready;
    size_t count;
    size_t online;
    uint16_t seq;
    uint32_t boot_id;
    link_peer_status_t peers[LINK_MAX_PEERS];
} link_status_t;

// Node, приславший свой адрес (MSG_INFO, §16.9). Hub показывает этот
// список на вкладке «Прошивка»: пользователю не нужно знать IP ни одного модуля.
typedef struct {
    uint8_t id;        // device_id Node (из заголовка кадра)
    uint8_t mac[6];    // MAC из эфира — по нему устройство отличается от тёзки
    uint8_t ip[4];     // адрес веб-сервера Node
    uint16_t port;     // порт веб-сервера (80)
    uint32_t age_ms;     // сколько прошло с последнего INFO
    uint32_t ack_age_ms; // сколько прошло с последнего ACK (0 — ACK не было)
    bool online;       // online по INFO или ACK
    bool bound;        // Node привязан к этому Hub (INFO пришёл unicast)
} link_device_t;

// Снимок таблицы известных Node. Возвращает число записей (≤ cap), свежие —
// первыми. На Node всегда 0.
size_t link_get_devices(link_device_t *out, size_t cap);

// Состояние приёма на Node: то, что применяет input_task, и то, что печатает
// команда `link`. На Hub структура заполняется нулями (полей нет).
typedef struct {
    bool valid;       // был ли принят хотя бы один валидный кадр от Hub
    bool online;      // valid && возраст последнего кадра < connection_timeout_ms
    bool scanning;    // идёт поиск канала (§10.6.1)
    uint8_t channel;  // текущий канал радио (0 — неизвестен)
    uint8_t hub_id;
    uint8_t mode;     // последняя принятая сцена 0…3
    uint8_t warm;     // последние принятые уровни, %
    uint8_t cool;
    uint16_t fade_ms;
    // Кривые перехода из кадра (§9.7): Node их не выбирает, а исполняет.
    uint8_t curve_up;    // форма растущего канала
    uint8_t curve_down;  // форма гасящего канала
    uint32_t age_ms;     // возраст последнего кадра, мс (0 — кадров не было)
    uint32_t rx_ok;      // принято валидных кадров CMD/heartbeat
    uint32_t dup;        // отброшено как дубликаты/устаревшие
    uint32_t lost_count; // сколько раз связь терялась
    uint32_t scans;      // завершённых циклов поиска канала
    uint32_t scan_ok;    // успешных захватов канала
    uint32_t hold_ms;    // остаток окна привязки после MSG_ANNOUNCE, 0 — окна нет
} link_remote_status_t;

// Вызывать после wifi_start(): esp_now_init требует инициализированного Wi-Fi.
// Роль (Hub/Node) берётся из сборки: config_build_role().
esp_err_t link_init(void);

// Hub: link_task (prio 3) ждёт цель в очереди с таймаутом heartbeat_interval_ms,
// отправляет MSG_CMD при изменении и MSG_HEARTBEAT по таймеру (§10.4).
// Node: link_task следит за связью и ищет канал (§10.6.1); очередь не используется.
esp_err_t link_start(QueueHandle_t state_q);

// Пересобрать таблицу пиров из NVS-конфигурации (§10.5 п.2). На Node пиры
// создаются динамически по адресу отправителя, поэтому вызов ничего не делает.
esp_err_t link_rebuild_peers(void);

void link_get_status(link_status_t *out);

// Состояние приёма на Node (§10.3, §10.6.1). Безопасно вызывать из любой задачи.
void link_get_remote(link_remote_status_t *out);

// --- Привязка Node к Hub (§10.7) --------------------------------
// Hub: отправить BIND конкретному Node (MAC из таблицы устройств) и выдать
// ему номер. Node: принять привязку, сохранить MAC Hub и новый id в NVS.
esp_err_t link_bind_node(const uint8_t mac[6], uint8_t assigned_id);

// Hub: ждать, пока Node с этим MAC подтвердит привязку ACK с id (до
// timeout_ms). false — подтверждения нет: BIND потерян или Node не принял.
bool link_wait_bound(const uint8_t mac[6], uint8_t id, uint32_t timeout_ms);

// Node: отвязаться от Hub (вернуться в режим «кто здесь»).
esp_err_t link_unbind_node(void);

// Node: привязан ли он и к какому Hub.
bool link_node_bound(void);
void link_node_hub(uint8_t mac[6]);

// --- Монтаж на объекте (§10.9–§10.11) --------------------------------
// Hub, у которого в таблице десяток Node, не может отличить модуль в
// распредкоробке от соседнего: в списке виден только MAC. Эти три команды
// решают монтаж и обслуживание.

// Мигнуть светом конкретного Node: count вспышек белым на 100 %, half_ms —
// длительность включённой и выключенной фаз. Кадр идёт unicast по MAC, поэтому
// мигает ровно один модуль — тот, что в руках у монтажника.
esp_err_t link_blink_node(const uint8_t mac[6], uint8_t count, uint16_t half_ms);

// Уведомление о принятом MSG_BLINK: count и half_ms те же, что пришли в кадре.
// Нужно индикации на плате (§5.5), чтобы мигала не только лента.
// Ставится из main: cct_link о светодиодах не знает и знать не должен, а прямая
// зависимость cct_link → cct_status дала бы цикл (cct_status уже требует link).
typedef void (*link_blink_note_t)(uint8_t count, uint16_t half_ms);
void link_set_blink_note(link_blink_note_t note);

// Отправить Node команду «забудь меня» и дождаться ACK (до 3 попыток по
// timeout_ms). false — Node не подтвердил: строка в таблице остаётся.
bool link_unbind_remote(const uint8_t mac[6], uint32_t timeout_ms);

// Передать Node SSID и пароль сети Hub (MSG_PROV). Нужно при монтаже:
// иначе каждый модуль пришлось бы прописывать по USB. Пароль идёт открытым
// текстом — ESP-NOW не шифруется (ограничение зафиксировано в).
esp_err_t link_prov_node(const uint8_t mac[6], const char *ssid, const char *pass);

// Убрать запись из таблицы устройств (и пир ESP-NOW). Нужно после неудачной
// привязки и после отвязки, иначе в списке остаётся «мёртвая» строка, а таблица
// пиров постепенно заполняется чужими модулями.
bool link_forget_device(const uint8_t mac[6]);

// --- Поиск Node по каналу (§10.12) ----------------------------------
// Свежий Node работает на канале espnow_ch (по умолчанию 1), а Hub сидит на
// канале роутера и уйти с него не может, пока страница открыта: первый контакт
// не случается никогда. Поиск — единственный выход без провода: Hub на
// несколько секунд выходит из сети, проходит каналы 1…13 и объявляет свой канал
// (MSG_ANNOUNCE), а Node запоминает его в espnow_ch.
//
// Пока идёт поиск, страница Hub недоступна: такова цена. Привязанные Node
// связь теряют и держат последнее состояние (§9.3).

// Сколько длится поиск: выйти из сети, 2 прохода по 13 каналов, вернуться.
// Значение нужно странице, чтобы показать честный отсчёт до переподключения.
#define LINK_SEARCH_DURATION_MS 12000u

// Запустить поиск (Hub). Возврат — только «принято»: сам поиск выполняет
// link_task, иначе HTTP-ответ не успел бы уйти до отключения сети.
// ESP_ERR_INVALID_STATE — поиск уже идёт, ESP_ERR_INVALID_ARG — это Node.
esp_err_t link_search_start(void);

// Идёт ли поиск (включая короткую задержку перед отключением).
bool link_search_active(void);

#ifdef __cplusplus
}
#endif
