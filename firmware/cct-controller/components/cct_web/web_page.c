// Страница веб-интерфейса (§16.7).
//
// Три вкладки, каждая отвечает на свой вопрос:
//   0 «Пульт»      — что горит, как переключить и как настроить: режим, лента,
//                    каналы, кнопки сцен с «⋯» (панель настроек сцены), карточки
//                    входов, внизу — свёрнутые «Тонкая настройка», «Связь» и «Wi-Fi»;
//   1 «Прошивка»   — hub.bin и node.bin через веб, список Node;
//   2 «Сервис»     — служебные параметры, перезагрузка, схема подключения.
//
// Настройки сцены живут в выдвижной панели (#sheet): «⋯» на кнопке сцены
// открывает её, и она не занимает экран, пока её не позвали. Разметку панели
// строит только скрипт (buildSheet) по ответу GET /api/scenes; сервер отдаёт
// пустой каркас. Поэтому поля сцены больше не дублируются в C и в JS — раньше
// render_editor_card и editorCard приходилось держать зеркально.
//
// Сцены — динамический список (до CCT_SCENES_MAX), он приходит из конфигурации и
// /api/scenes; имён и уровней в коде страницы нет.
//
// Оформление — по одному набору токенов (см. kHead): четыре кегля (12/14/17/24),
// палитра из шести ступеней серого плюс акцент, три статусных цвета и два цвета
// самой ленты (--warm/--cool для шкал тёплого и холодного канала), шаг 4 px,
// интерактив не меньше 44 px по высоте.
//
// HTML отдаётся чанками: страница весит больше буфера ответа, а собирать её в
// one-shot строку (10+ КБ в BSS или heap) незачем.

#include "web_page.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "cct_config.h"

static const char *TAG = "web";

// Пиктограммы — inline SVG (§16.10 п.7: никаких внешних файлов). 16 px,
// stroke=currentColor, поэтому цвет задаёт текст рядом.
#define I_PULT \
    "<svg width='16' height='16' viewBox='0 0 16 16' fill='none' stroke='currentColor' " \
    "stroke-width='1.6' stroke-linecap='round'><circle cx='8' cy='8' r='5.2'/>" \
    "<path d='M8 3.2v2.1'/></svg>"
#define I_FW \
    "<svg width='16' height='16' viewBox='0 0 16 16' fill='none' stroke='currentColor' " \
    "stroke-width='1.6' stroke-linecap='round' stroke-linejoin='round'><path d='M8 2.2v6.6'/>" \
    "<path d='M5.2 6.2 8 9l2.8-2.8'/><path d='M3 12.4h10'/></svg>"
#define I_TUNE \
    "<svg width='16' height='16' viewBox='0 0 16 16' fill='none' stroke='currentColor' " \
    "stroke-width='1.6' stroke-linecap='round'><path d='M2.5 5h11M2.5 11h11'/>" \
    "<circle cx='6' cy='5' r='1.9' fill='var(--surf)'/><circle cx='10' cy='11' r='1.9' " \
    "fill='var(--surf)'/></svg>"
#define I_LINK \
    "<svg width='16' height='16' viewBox='0 0 16 16' fill='none' stroke='currentColor' " \
    "stroke-width='1.6' stroke-linecap='round'><path d='M6.4 9.6 9.6 6.4'/>" \
    "<path d='M7.2 5.2 8.7 3.7a2.7 2.7 0 0 1 3.8 3.8L11 9'/>" \
    "<path d='M8.8 10.8 7.3 12.3a2.7 2.7 0 0 1-3.8-3.8L5 7'/></svg>"
#define I_WIFI \
    "<svg width='16' height='16' viewBox='0 0 16 16' fill='none' stroke='currentColor' " \
    "stroke-width='1.6' stroke-linecap='round'><path d='M2.2 6.2a8.6 8.6 0 0 1 11.6 0'/>" \
    "<path d='M4.8 8.9a4.8 4.8 0 0 1 6.4 0'/><circle cx='8' cy='11.7' r='1.1' " \
    "fill='currentColor' stroke='none'/></svg>"
#define I_CHEV \
    "<svg class='chev' width='14' height='14' viewBox='0 0 14 14' fill='none' " \
    "stroke='currentColor' stroke-width='1.8' stroke-linecap='round' " \
    "stroke-linejoin='round'><path d='M5 3.4 9 7l-4 3.6'/></svg>"

#define WEB_TABS 3  // Пульт + Прошивка + Сервис

static const char *const kTabNames[WEB_TABS] = {"Пульт", "Прошивка", "Сервис"};
static const char *const kTabIcons[WEB_TABS] = {I_PULT, I_FW, I_TUNE};

// Метаданные полей: раздел формы, группа внутри раздела и подпись. Порядок строк
// задаёт порядок полей на странице (совпадает с §12). sec — к какому разделу
// относится поле: 1 — «Тонкая настройка» внизу «Пульта» (фильтры и ШИМ, одна
// форма), 2 — свёрнутый блок «Связь» там же, 3 — свёрнутый блок «Wi-Fi», 4 —
// «Сервис». group — заголовок группы внутри формы ("" — без заголовка): группы
// печатаются один раз, при смене значения.
typedef struct {
    const char *name;  // имя параметра (§12)
    uint8_t sec;       // 1 — фильтры/ШИМ, 2 — связь, 3 — Wi-Fi, 4 — сервис
    const char *group; // заголовок группы ("" — нет)
    const char *title; // подпись
    const char *hint;  // пояснение под подписью ("" — нет)
} field_meta_t;

static const field_meta_t kFields[] = {
    // --- Настройка: фильтры, переходы, ШИМ и гамма (форма 1) ---
    {"input_window_ms", 1, "Фильтры входа", "Окно фильтра, мс", "чётное, 40…500"},
    {"input_confirm_ms", 1, "Фильтры входа", "Подтверждение переключения, мс",
     "чётное, 20…500"},
    {"in_density_pct", 1, "Фильтры входа", "Порог плотности, %", "10…90"},
    {"fade_shift_ms", 1, "Переходы", "Переход между сценами, мс",
     "когда лента уже горит и меняется сцена; время включения — у каждой сцены"},
    {"pwm_frequency", 1, "ШИМ и гамма", "Частота PWM, Гц", "500…40000"},
    {"pwm_resolution", 1, "ШИМ и гамма", "Разрядность PWM, бит", "8…20"},
    {"gamma_on", 1, "ШИМ и гамма", "Гамма-коррекция", "сглаживает низкие уровни"},

    // --- Настройка: связь (форма 2) ---
    {"espnow_ch", 2, "", "Канал ESP-NOW", "1…13; при работе через роутер берётся его канал"},
    {"heartbeat_interval_ms", 2, "", "Период heartbeat, мс", "100…5000"},
    {"connection_timeout_ms", 2, "", "Таймаут связи, мс", "не меньше двух периодов heartbeat"},
    {"node_fallback_ms", 2, "", "Node: переход на свои входы, мс", "0 — никогда; нужны свои сцены"},

    // --- Настройка: Wi-Fi (форма 3) ---
    {"wifi_ssid", 3, "Сеть", "Сеть (SSID)", "пусто — режим настройки по точке доступа"},
    {"wifi_password", 3, "Сеть", "Пароль сети", "пусто — открытая сеть"},
    {"ip_mode", 3, "Сеть", "Адрес устройства", ""},
    {"ip_addr", 3, "Сеть", "Постоянный IP", "например 192.168.1.50; нужна перезагрузка"},
    {"ip_mask", 3, "Сеть", "Маска подсети", "255.255.255.0"},
    {"ip_gw", 3, "Сеть", "Шлюз", "можно оставить пустым"},
    {"ps_mode", 3, "Сеть", "Энергосбережение Wi-Fi", ""},
    {"ap_enable", 3, "Точка доступа", "Точка доступа настройки", "поднимать, когда сети нет"},
    {"ap_timeout_s", 3, "Точка доступа", "Таймаут точки доступа, с", "60…3600"},

    // --- Сервис (форма 4) ---
    {"device_id", 4, "", "ID устройства", "1…254"},
    {"log_level", 4, "", "Уровень логов", ""},
    {"ota_enable", 4, "", "Обновление по Wi-Fi", "1 — веб и OTA на порту 80; 0 — выключит их после перезагрузки (вернуть: USB «ota enable 1»)"},
    {"ota_password", 4, "", "Пароль администратора", "логин admin; пусто — без пароля"},
    {"config_version", 4, "", "Версия конфигурации", "служебное"},
};

static const size_t kFieldsCount = sizeof(kFields) / sizeof(kFields[0]);

static esp_err_t chunk(httpd_req_t *req, const char *s)
{
    return httpd_resp_send_chunk(req, s, (ssize_t)strlen(s));
}

// Кнопка «⋯» в разметке сервера: три точки, как dots() в скрипте. Символом «⋯»
// не пользуемся — он есть не в каждом системном шрифте.
static const char kDots[] =
    "<span class='dots' aria-hidden='true'><i></i><i></i><i></i></span>";

// Экранирование значений формы: SSID и имя сцены могут содержать кавычки и
// угловые скобки, а подставляются они в HTML-атрибут.
static void html_escape(const char *in, char *out, size_t len)
{
    size_t o = 0;
    for (const char *p = in; p != NULL && *p != '\0' && o + 7 < len; ++p) {
        switch (*p) {
        case '&':
            memcpy(out + o, "&amp;", 5);
            o += 5;
            break;
        case '<':
            memcpy(out + o, "&lt;", 4);
            o += 4;
            break;
        case '>':
            memcpy(out + o, "&gt;", 4);
            o += 4;
            break;
        case '"':
            memcpy(out + o, "&quot;", 6);
            o += 6;
            break;
        case '\'':
            memcpy(out + o, "&#39;", 5);
            o += 5;
            break;
        default:
            out[o++] = *p;
            break;
        }
    }
    out[o] = '\0';
}

static const char kHead[] =
    "<!doctype html>\n"
    "<html lang='ru'><head><meta charset='utf-8'>\n"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>\n"
    "<meta name='color-scheme' content='dark'>\n"
    "<title>CCT — пульт подсветки</title><style>\n"
    // Палитра тёплая и тёмная: страницу открывают вечером, и нейтрально-серый
    // «админский» фон рядом с тёплой лентой выглядит мёртвым. Акцент — янтарный,
    // текст на нём тёмный: белый на янтаре не дотягивает до AA.
    ":root{--bg:#0f0e0c;--surf:#1a1815;--surf2:#252119;--field:#131110;--line:#2b2620;"
    "--line2:#3b342b;--tx:#f2ece4;--tx2:#c2b8ac;--tx3:#a49a8e;--accent:#e0912f;"
    "--accent-ink:#1a1409;--accent-soft:#3a2a15;--warm:#ffb468;--cool:#cde4ff;"
    "--ok:#7ad99b;--ok-bg:#12291d;--bad:#f87171;--bad-bg:#331818;--bad-line:#7f1d1d;"
    "--warn:#ffd28a;--warn-bg:#3a2c10;--toast-bg:#252119;--toast-ink:#f2ece4;"
    "--r:16px;--r2:12px;--tap:44px}\n"
    "*{box-sizing:border-box}\n"
    "[hidden]{display:none!important}\n"
    "body{font-size:14px;line-height:1.45;margin:0;"
    "font-family:-apple-system,'Segoe UI',Roboto,'Helvetica Neue',Arial,sans-serif;"
    "background:var(--bg);color:var(--tx);-webkit-text-size-adjust:100%}\n"
    "h1{font-size:17px;margin:0;letter-spacing:-.01em;font-weight:650}\n"
    "h2{font-size:17px;margin:24px 0 8px;letter-spacing:-.01em;font-weight:650}\n"
    "h3{font-size:12px;font-weight:650;letter-spacing:.06em;text-transform:uppercase;"
    "color:var(--tx3);margin:16px 0 4px}\n"
    "header{display:flex;align-items:baseline;gap:8px;flex-wrap:wrap;padding:16px 16px 8px;"
    "max-width:792px;margin:0 auto}\n"
    ".sub{font-size:12px;color:var(--tx3);margin-left:auto;font-variant-numeric:tabular-nums}\n"
    // Вкладки: подпись и пиктограмма. Ниже 480 px пиктограммы скрываются — иначе
    // три подписи с иконками не влезают, а текст важнее.
    "nav{display:flex;gap:8px;padding:4px 16px 8px;overflow-x:auto;scrollbar-width:none;"
    "max-width:792px;margin:0 auto;box-sizing:border-box;"
    "position:sticky;top:0;background:var(--bg);z-index:6}\n"
    "nav::-webkit-scrollbar{display:none}\n"
    "nav button{flex:0 0 auto;min-height:var(--tap);padding:0 16px;border:1px solid "
    "var(--line);border-radius:999px;background:var(--surf);color:var(--tx2);"
    "font-size:14px;font-weight:400;display:inline-flex;align-items:center;gap:8px}\n"
    "nav button svg{opacity:.75;flex:0 0 auto}\n"
    "nav button.on{background:var(--accent);color:var(--accent-ink);font-weight:650;"
    "border-color:var(--accent)}\n"
    "nav button.on svg{opacity:1}\n"
    "@media (max-width:479px){nav{gap:4px;padding:4px 12px 8px}"
    "nav button{flex:1 1 0;min-width:0;padding:0 6px;font-size:12px;justify-content:center;"
    "white-space:nowrap;overflow:hidden}nav button svg{display:none}}\n"
    "main{padding:16px 16px 64px;max-width:760px;margin:0 auto}\n"
    "section.panel{display:none}\n"
    "section.panel.on{display:block}\n"
    "button{font-family:inherit;cursor:pointer}\n"
    "label{display:block;font-size:12px;color:var(--tx2);margin:16px 0 4px}\n"
    ".hint{font-size:12px;color:var(--tx3)}\n"
    "input,select{width:100%;height:52px;min-height:52px;padding:0 12px;border-radius:var(--r2);"
    "border:1px solid var(--line2);background:var(--field);color:var(--tx);font-size:17px;"
    "font-family:inherit}\n"
    "input[type=file]{padding:8px 12px}\n"
    "button.go{width:100%;min-height:48px;margin-top:16px;padding:0 16px;border:0;"
    "border-radius:var(--r2);background:var(--accent);color:var(--accent-ink);font-size:14px;"
    "font-weight:650}\n"
    "button.go:disabled{opacity:.6;cursor:default}\n"
    "button.ghost{width:100%;min-height:var(--tap);margin-top:8px;padding:0 16px;"
    "border:1px solid var(--line2);border-radius:var(--r2);background:transparent;"
    "color:var(--tx);font-size:14px}\n"
    "button.mini{min-height:var(--tap);padding:0 16px;border:1px solid var(--line2);"
    "border-radius:var(--r2);background:var(--surf2);color:var(--tx);font-size:12px;"
    "white-space:nowrap}\n"
    "button.mini.del{background:var(--bad-bg);border-color:var(--bad-line);color:var(--bad)}\n"
    ".msg{margin-top:12px;font-size:14px;min-height:20px}\n"
    ".ok{color:var(--ok)}.err{color:var(--bad)}\n"
    ".card,.block{background:var(--surf);border:1px solid var(--line);border-radius:var(--r);"
    "padding:16px}\n"
    ".block{margin:12px 0}\n"
    ".k{font-size:12px;color:var(--tx3)}\n"
    ".v{font-size:14px;margin-top:4px}\n"
    ".net,.peer,.dev{display:flex;justify-content:space-between;align-items:center;gap:12px;"
    "min-height:var(--tap);padding:8px 0;border-bottom:1px solid var(--line);font-size:14px}\n"
    ".net{cursor:pointer}\n"
    ".net:last-child,.peer:last-child,.dev:last-child{border-bottom:0}\n"
    ".mac{font-family:ui-monospace,Consolas,monospace;font-size:12px;color:var(--tx3);"
    "overflow-wrap:anywhere}\n"
    ".rssi{font-size:12px;color:var(--tx3);white-space:nowrap}\n"
    // --- Состояние и лента: главный блок экрана ---------------------------------
    ".state{background:var(--surf);border:1px solid var(--line);border-radius:var(--r);"
    "padding:16px;margin-top:4px}\n"
    ".state-h{display:flex;align-items:center;gap:12px;justify-content:space-between}\n"
    ".mode{font-size:24px;font-weight:650;line-height:1.15;letter-spacing:-.02em}\n"
    ".strip{height:80px;border-radius:var(--r2);margin:12px 0 4px;background:#000;"
    "transition:background .35s linear,box-shadow .35s linear}\n"
    // Выключено — не чёрная дыра, а погасшая лента: тот же блок, но приглушён.
    ".state.off .strip{background:linear-gradient(180deg,#1b1712,#12100d);"
    "box-shadow:inset 0 0 0 1px var(--line),inset 0 2px 10px rgba(0,0,0,.6)}\n"
    ".ch-row{display:flex;align-items:baseline;gap:8px;font-size:12px;color:var(--tx2);"
    "margin-top:12px}\n"
    ".ch-row b{font-size:17px;font-weight:650;color:var(--tx);font-variant-numeric:tabular-nums;"
    "margin-left:auto}\n"
    ".ch-row i{font-style:normal;color:var(--tx3);min-width:62px;text-align:right;"
    "font-variant-numeric:tabular-nums}\n"
    ".ch-bar{height:6px;border-radius:3px;background:var(--line);margin-top:8px;"
    "overflow:hidden}\n"
    ".ch-bar i{display:block;height:100%;width:0;border-radius:3px;transition:width .3s}\n"
    ".ch-bar.warm i{background:var(--warm);box-shadow:0 0 8px rgba(255,180,104,.55)}\n"
    ".ch-bar.cool i{background:var(--cool);box-shadow:0 0 8px rgba(205,228,255,.45)}\n"
    ".pill{display:inline-block;font-size:12px;padding:4px 12px;border-radius:999px;"
    "background:var(--surf2);color:var(--tx2);white-space:nowrap}\n"
    ".pill.ok{background:var(--ok-bg);color:var(--ok)}\n"
    ".pill.bad{background:var(--bad-bg);color:var(--bad)}\n"
    ".pill.warn{background:var(--warn-bg);color:var(--warn)}\n"
    // --- Сцены: цвет каждой кнопки — цвет её света (--edge/--tint ставит скрипт) --
    ".scenes{display:flex;flex-wrap:wrap;gap:8px;margin:16px 0 8px}\n"
    ".scn{position:relative;display:flex;flex:1 1 148px;min-width:0}\n"
    "@media (min-width:760px){.scn{max-width:220px}}\n"
    ".scn .hit{flex:1;min-width:0;min-height:72px;padding:12px 52px 12px 12px;"
    "border-radius:var(--r);border:1px solid var(--edge,var(--line2));color:var(--tx);"
    "font-size:14px;text-align:left;display:flex;flex-direction:column;gap:4px;"
    "background:linear-gradient(168deg,var(--tint,rgba(255,255,255,0)),var(--surf) 74%),var(--surf)}\n"
    ".scn .hit b{font-size:14px;font-weight:650;overflow-wrap:anywhere}\n"
    ".scn .hit small{color:var(--tx3);font-size:12px}\n"
    ".scn.act .hit{box-shadow:inset 0 0 0 2px var(--edge,var(--accent))}\n"
    ".scn.off .hit{border-color:rgba(248,113,113,.45);"
    "background:linear-gradient(168deg,rgba(248,113,113,.12),var(--surf) 74%),var(--surf)}\n"
    ".scn.off .hit b{color:var(--bad)}\n"
    "button.ed{width:var(--tap);height:var(--tap);display:inline-flex;align-items:center;"
    "justify-content:center;padding:0;border:0;border-radius:var(--r2);background:transparent;"
    "color:var(--tx3);flex:0 0 auto}\n"
    "button.ed:hover,button.ed:active{background:var(--surf2);color:var(--tx)}\n"
    ".scn button.ed{position:absolute;top:8px;right:8px}\n"
    ".dots{display:inline-flex;gap:4px}\n"
    ".dots i{width:4px;height:4px;border-radius:50%;background:currentColor}\n"
    "button.addsc{width:100%;min-height:52px;padding:12px;border-radius:var(--r);"
    "border:1px dashed var(--line2);background:transparent;color:var(--tx2);font-size:14px;"
    "display:flex;align-items:center;justify-content:center;gap:8px;margin:0 0 16px}\n"
    ".empty{border:1px dashed var(--line2);border-radius:var(--r);padding:16px;display:flex;"
    "gap:12px;align-items:center;justify-content:space-between;flex-wrap:wrap;"
    "font-size:14px;color:var(--tx2);margin:16px 0}\n"
    // --- Карточки сцен с пином: полоса света слева ------------------------------
    ".pin{position:relative;background:var(--surf);border:1px solid var(--line);"
    "border-left:4px solid var(--c,var(--line2));border-radius:var(--r);"
    "padding:16px 52px 16px 16px;margin:8px 0}\n"
    ".pin .ed{position:absolute;top:8px;right:8px}\n"
    ".pin.act{border-color:var(--c,var(--accent));"
    "box-shadow:inset 0 0 0 1px var(--c,var(--accent))}\n"
    ".pin-h{display:flex;justify-content:space-between;gap:8px;align-items:baseline;"
    "flex-wrap:wrap;padding-right:8px}\n"
    // Нажатие на карточку включает сцену, как и кнопку ручной сцены:
    // пульт должен включать любую сцену, а не только ту, у которой нет входа.
    // Кнопка своя (а не onclick на div) — ради клавиатуры и фокуса.
    ".pin .hit{flex:1;min-width:0;min-height:var(--tap);padding:4px 8px 4px 0;border:0;"
    "background:transparent;color:var(--tx);text-align:left;display:flex;flex-wrap:wrap;"
    "gap:8px;align-items:baseline;cursor:pointer}\n"
    ".pin .hit b{font-size:14px;font-weight:650;overflow-wrap:anywhere}\n"
    ".pin .hit:active{opacity:.72}\n"
    ".pin-h b{font-size:14px;font-weight:650;flex:1;min-width:0;overflow-wrap:anywhere}\n"
    ".pin-l{color:var(--tx2);font-size:12px;margin:4px 0 12px}\n"
    ".pin-f{display:flex;justify-content:space-between;gap:8px;align-items:center;"
    "flex-wrap:wrap}\n"
    ".simbadge{display:none;margin:12px 0 4px;padding:8px 12px;border-radius:var(--r2);"
    "background:var(--warn-bg);border:1px solid var(--warn);color:var(--warn);font-size:12px;"
    "justify-content:space-between;align-items:center;gap:8px}\n"
    ".simbadge.on{display:flex}\n"
    ".simbadge button{min-height:var(--tap);padding:0 12px;border:0;border-radius:var(--r2);"
    "background:transparent;border:1px solid var(--warn);color:var(--warn);font-size:12px}\n"
    // --- Панель сцены: шкала, точное значение, образец света ---------------------
    // Приоритет и вход — одной строкой: приоритет узкий (две цифры + подпись),
    // вход забирает остаток ширины. Раньше два поля стояли друг под другом и
    // занимали 130 px высоты панели без пользы.
    ".sc-row{display:grid;grid-template-columns:92px minmax(0,1fr);gap:12px;"
    "align-items:end;margin:12px 0 4px}\n"
    ".sc-row label{margin:0;min-width:0}\n"
    // display:block — иначе поле остаётся inline-block и под ним остаётся
    // строка-хвост от базовой линии. margin:0 — у <select> в панели не должно
    // быть отступов карточки: класс поля входа (psel) не совпадает с классом
    // карточки сцены (pin), иначе select получал её рамку и отступы.
    ".sc-row input,.sc-row select{display:block;margin:0}\n"
    ".sc-row .prio{text-align:center;padding:0 4px}\n"
    "button.curve{width:44px;height:36px;display:inline-flex;align-items:center;"
    "justify-content:center;margin-left:auto;padding:0;border:1px solid var(--line2);"
    "border-radius:var(--r2);background:var(--field);color:var(--accent);flex:0 0 auto}\n"
    "button.curve:active{background:var(--accent-soft)}\n"
    // Ползунок свой, не input[type=range]: у нативного касание дорожки сразу ставит
    // значение, поэтому прокрутка страницы пальцем «сбивала» настройки.
    ".lr{display:grid;grid-template-columns:minmax(0,1fr) 120px;gap:0 12px;align-items:center;"
    "margin:12px 0}\n"
    ".lr .lbl{grid-column:1/3;display:flex;align-items:center;gap:8px;font-size:12px;"
    "color:var(--tx2);min-height:36px}\n"
    ".sl{position:relative;height:var(--tap);display:flex;align-items:center;touch-action:pan-y;"
    "cursor:pointer;border-radius:var(--r2);-webkit-user-select:none;user-select:none;"
    "-webkit-tap-highlight-color:transparent}\n"
    ".sl-t{position:relative;display:block;width:100%;height:8px;margin:0 14px;"
    "border-radius:999px;background:var(--field);border:1px solid var(--line2)}\n"
    ".sl-f{position:absolute;left:0;top:0;bottom:0;width:calc(var(--p,0)*100%);"
    "border-radius:999px;background:var(--c,var(--accent));"
    "box-shadow:0 0 10px var(--c,var(--accent))}\n"
    ".sl-k{position:absolute;top:50%;left:calc(var(--p,0)*100%);width:26px;height:26px;"
    "margin:-13px 0 0 -13px;border-radius:50%;background:var(--tx);border:2px solid var(--bg);"
    "box-shadow:0 0 0 1px var(--line2)}\n"
    ".sl.warm{--c:var(--warm)}.sl.cool{--c:var(--cool)}\n"
    ".lr .u{position:relative;display:block;font-size:12px;color:var(--tx3);margin:0;min-width:0}\n"
    ".lr .u span{position:absolute;right:8px;top:50%;transform:translateY(-50%);"
    "pointer-events:none}\n"
    ".lr .num{width:100%;min-width:0;height:var(--tap);min-height:var(--tap);padding:0 26px 0 4px;text-align:right;"
    "font-size:17px;font-variant-numeric:tabular-nums;-moz-appearance:textfield;"
    "appearance:textfield}\n"
    ".lr .num::-webkit-outer-spin-button,.lr .num::-webkit-inner-spin-button{"
    "-webkit-appearance:none;margin:0}\n"
    // Образец света в шапке панели: тянете каналы — он меняется сразу.
    ".sheet-prev{height:10px;border-radius:999px;background:var(--field);margin:4px 16px 8px;"
    "transition:background .2s,box-shadow .2s}\n"
    // --- Свёрнутые блоки внизу «Пульта» -----------------------------------------
    "details.fold{background:var(--surf);border:1px solid var(--line);border-radius:var(--r);"
    "margin-top:8px;padding:0 16px}\n"
    "details.fold>summary{list-style:none;min-height:var(--tap);display:flex;align-items:center;"
    "gap:8px;font-size:14px;color:var(--tx2);cursor:pointer;padding:12px 0}\n"
    "details.fold>summary::-webkit-details-marker{display:none}\n"
    "details.fold>summary svg.i{flex:0 0 auto;color:var(--tx3)}\n"
    "details.fold>summary svg.chev{margin-left:auto;color:var(--tx3);transition:transform .2s}\n"
    "details.fold[open]>summary svg.chev{transform:rotate(90deg)}\n"
    "body.lock{overflow:hidden}\n"
    ".scrim{position:fixed;inset:0;background:#000;opacity:0;transition:opacity .22s;z-index:40}\n"
    ".scrim.on{opacity:.6}\n"
    // 92dvh, а не 92vh: на телефоне vh считается по «большому» экрану (без
    // адресной строки), поэтому панель выходила выше видимой области и шапка с
    // крестиком уезжала за верхний край. Скрипт дополнительно ставит max-height
    // в пикселях по visualViewport — это же спасает при открытой клавиатуре.
    ".sheet{position:fixed;left:0;right:0;bottom:0;z-index:41;background:var(--surf);"
    "border-top:1px solid var(--line2);border-radius:16px 16px 0 0;display:flex;"
    "flex-direction:column;max-height:92vh;max-height:92dvh;transform:translateY(100%);"
    "transition:transform .22s ease-out}\n"
    ".sheet:focus{outline:none}\n"
    ".sheet.on{transform:none}\n"
    ".sheet-h{display:flex;align-items:center;gap:8px;padding:4px 8px 4px 16px;"
    "border-bottom:1px solid var(--line)}\n"
    ".sheet-h b{flex:1;min-width:0;font-size:17px;font-weight:650;overflow-wrap:anywhere}\n"
    ".sheet-h .x{width:var(--tap);height:var(--tap);border:0;border-radius:var(--r2);"
    "background:transparent;color:var(--tx2);font-size:17px;flex:0 0 auto}\n"
    ".sheet-b{overflow-y:auto;padding:4px 16px 12px;flex:1;min-height:0;"
    "overscroll-behavior:contain;-webkit-overflow-scrolling:touch;"
    "scrollbar-width:none}\n"
".sheet-b::-webkit-scrollbar{display:none}\n"
    ".sheet-f{display:flex;gap:8px;padding:12px 16px;border-top:1px solid var(--line);"
    "padding-bottom:calc(12px + env(safe-area-inset-bottom))}\n"
    ".sheet-f .go{flex:1;margin-top:0}\n"
    ".sheet-f .ghost{flex:0 0 auto;width:auto;margin-top:0;padding:0 16px}\n"
    // Боковая колонка — только там, где хватает и ширины, и высоты. Телефон
    // в альбомной ориентации (844×390) остаётся нижней панелью: иначе шапка
    // колонки уходила под адресную строку, и крестик было не нажать.
    "@media (min-width:760px) and (min-height:480px){.sheet{left:auto;top:0;bottom:0;"
    "width:440px;max-height:none;"
    "border-radius:0;border-top:0;border-left:1px solid var(--line2);"
    "transform:translateX(100%)}.sheet.on{transform:none}}\n"
    // --- Обновление прошивки: список Node и прогресс ---------------------------
    ".dev .who{display:flex;flex-direction:column;gap:4px;min-width:0}\n"
    "@media (max-width:520px){.dev{flex-wrap:wrap;justify-content:flex-start}"
    ".dev .who{flex:1 1 100%}}\n"
    ".prog{height:6px;background:var(--surf2);border-radius:3px;overflow:hidden;margin-top:12px}\n"
    ".prog i{display:block;height:100%;width:0;background:var(--accent);transition:width .2s}\n"
    ".banner{display:none;background:var(--bad-bg);border:1px solid var(--bad-line);"
    "color:var(--bad);padding:8px 12px;border-radius:var(--r);margin:8px auto 0;font-size:14px;"
    "justify-content:space-between;align-items:center;gap:12px;max-width:760px}\n"
    ".banner.on{display:flex}\n"
    ".banner button{min-height:var(--tap);padding:0 12px;border:0;border-radius:var(--r2);"
    "background:var(--bad-line);color:var(--tx);font-size:12px}\n"
    ".toast{position:fixed;left:50%;bottom:16px;transform:translateX(-50%) translateY(80px);"
    "opacity:0;transition:transform .25s,opacity .25s;background:var(--toast-bg);"
    "color:var(--toast-ink);padding:12px 16px;border-radius:var(--r);font-size:14px;z-index:50;"
    "max-width:90vw;pointer-events:none;border:1px solid var(--line2)}\n"
    ".toast.on{transform:translateX(-50%) translateY(0);opacity:1}\n"
    ".toast.err{background:var(--bad-bg);color:var(--bad)}\n"
    ".wire{width:100%;border-radius:var(--r);background:#fff;display:block}\n"
    ".file{display:block;font-size:12px;color:var(--tx3);margin:16px 0 4px}\n"
    ":focus-visible{outline:2px solid var(--accent);outline-offset:2px}\n"
    "@media (prefers-reduced-motion:reduce){*{transition:none!important;"
    "animation:none!important}}\n"
    "</style></head><body>\n"
    "<header><h1>CCT</h1><span class='pill' id='hlink'>—</span>"
    "<div class='sub' id='hsub'>подключение…</div></header>\n";


// Верх «Пульта»: один блок состояния — имя сцены, лента и два канала со своими
// шкалами. Раньше здесь стояли две одинаковые серые плашки с «0 %»: экран
// «выключено» выглядел пустым. Шкалы каналов и цвет ленты задаёт preview().
static const char kPultTop[] =
    "<div class='state' id='stateCard'>\n"
    "<div class='state-h'><div class='mode' id='ps_scene'>—</div>"
    "<span class='pill' id='ps_state'>—</span></div>\n"
    "<div class='strip' id='strip' role='img' aria-label='Лента выключена'></div>\n"
    "<div class='ch-row'><span>Тёплый</span><b id='ps_warm'>0 %</b>"
    "<i id='ps_warmt'>цель 0 %</i></div>\n"
    "<div class='ch-bar warm'><i id='ps_warmb'></i></div>\n"
    "<div class='ch-row'><span>Холодный</span><b id='ps_cool'>0 %</b>"
    "<i id='ps_coolt'>цель 0 %</i></div>\n"
    "<div class='ch-bar cool'><i id='ps_coolb'></i></div>\n"
    "</div>\n";



// Связь: состояние ESP-NOW и пиры; ниже — поля §12.
static const char kLinkPanel[] =
    "<div class='card block'><div class='k'>Связь ESP-NOW</div>"
    "<div class='v' id='linkState'>—</div><div class='hint' id='linkNote'></div></div>\n"
    "<div id='peers'></div>\n";

// Схема подключения: картинка вшита в прошивку (assets/wiring.png, /wiring.png).
// Живёт в «Сервисе» и больше не занимает отдельную вкладку.
static const char kWiringPanel[] =
    "<h2>Схема подключения</h2>\n"
    "<p class='hint'>Что и на какую ножку: плата ESP32-C6, входы — готовые детекторы "
    "220 В с выходом TTL, каналы ленты — через MOSFET-модули, питание — БП 12 В и "
    "DC-DC 12 → 5 В. Нажмите на картинку — откроется в полном размере, там схему "
    "можно масштабировать.</p>\n"
    "<a href='/wiring.png' target='_blank' rel='noopener'>"
    "<img class='wire' src='/wiring.png' alt='Схема подключения CCT-контроллера'></a>\n"
    "<p class='hint' style='margin-top:12px'>Коротко: общий «+» ленты — на 12 В, «−» "
    "каналов — в OUT− модулей; на вход детектора идут L с выключателя и общий N, его "
    "выход — на GPIO; детектор стоит на линии, а не в разрыве нагрузки; земля платы, "
    "БП, DC-DC и модулей — одна цепь. Вход без детектора сцене не назначать: пин без "
    "подтяжки читается активным.</p>\n"
    "<p class='hint'>Проверить без 220 В можно на вкладке «Пульт»: кнопки ручных сцен "
    "включают свет по сцене, переключатели «220 В» на карточках подают сигнал на вход "
    "и сразу показывают состояние ленты.</p>\n";

// Прошивка: сначала сам Hub, затем Node. Адрес Node не вводится руками —
// он пришёл по ESP-NOW (MSG_INFO, §16.9), поэтому список строится по /api/devices.
static const char kFirmwarePanel[] =
    "<section class='panel'>\n"
    "<h2>Прошивка</h2>\n"
    "<div class='card block'><div class='k'>Этот модуль (Hub)</div>"
    "<div class='v' id='fwSelf'>—</div>"
    "<div class='hint'>Файл <b>hub.bin</b> этой сборки. Образ с чужим суффиксом "
    "(<b>node.bin</b>) будет отвергнут до записи. Во время загрузки свет продолжает "
    "работать, после проверки образа устройство перезагрузится само.</div></div>\n"
    "<form id='otaForm' method='POST' action='/ota' enctype='multipart/form-data'>\n"
    "<label class='file'>Файл прошивки hub.bin"
    "<input type='file' name='firmware' accept='.bin' required></label>\n"
    "<button class='go' type='submit'>Загрузить hub.bin</button>\n"
    "</form>\n"
    "<p class='hint' id='ota_msg'>Загрузка идёт на устройство; страница обновится, "
    "когда оно перезагрузится.</p>\n"
    "<h2>Node</h2>\n"
    "<div class='card block'><div class='k'>На связи</div>"
    "<div class='v' id='fwNodes'>—</div>"
    "<div class='hint'>Адрес каждого Node приходит сам по ESP-NOW — прописывать IP не "
    "нужно, их может быть сколько угодно. Список обновляется автоматически; «нет ответа» "
    "означает, что модуль давно не выходил на связь.</div></div>\n"
    "<div id='fwList' class='hint'>Node пока не сообщили адрес. Это происходит после "
    "обновления Node до 1.10.1: впервые — по USB, дальше по воздуху.</div>\n"
    // Поиск модуля, который ещё не слышал Hub (§10.12): свежий
    // Node работает на канале 1, а Hub — на канале роутера, и без этого
    // шага они не встречаются никогда. Кнопка нужна именно при монтаже.
    "<button class='go' type='button' id='nodeSearch'>Найти Node</button>\n"
    "<p class='hint'>Если модуль только из коробки, нажмите «Найти Node»: Hub на "
    "несколько секунд выйдет из Wi-Fi, объявит свой канал, и модуль перейдёт на него. "
    "Страница на это время станет недоступна и вернётся сама.</p>\n"
    "<form id='nodeForm'>\n"
    "<label class='file'>Файл прошивки node.bin"
    "<input type='file' id='nodeFile' accept='.bin'></label>\n"
    "<button class='go' type='button' id='nodeAll'>Обновить все Node</button>\n"
    "</form>\n"
    "<div class='prog' id='fwProg'><i></i></div>\n"
    "<p class='hint' id='nodeMsg'>Выберите <b>node.bin</b> и нажмите «Обновить» у "
    "нужного модуля или «Обновить все». Модули обновляются по очереди и перезагружаются "
    "сами; свет на них гаснет на несколько секунд.</p>\n"
    "</section>\n";

static const char kScript[] =
    "<script>\n"
    "(function(){\n"
    "function $(id){return document.getElementById(id);}\n"
    "function setTxt(id,t){var e=$(id);if(e)e.textContent=t;}\n"
    "function toast(msg,bad){var t=$('toast');if(!t)return;t.textContent=msg;\n"
    "t.className='toast on'+(bad?' err':'');clearTimeout(t._h);\n"
    "t._h=setTimeout(function(){t.className='toast';},2600);}\n"
    "var tabs=[].slice.call(document.querySelectorAll('nav button'));\n"
    "var panels=[].slice.call(document.querySelectorAll('main .panel'));\n"
    "var state={tab:0};\n"
    "var simMask=0,simPres=0,scenesData=[],lastSig='',lastIn=[],sheetId=0,sheetDirty=false;\n"
    "function show(i){tabs.forEach(function(b,j){b.className=(j===i)?'on':'';});\n"
    "panels.forEach(function(p,j){p.className='panel'+(j===i?' on':'');});state.tab=i;\n"
    "if(history.replaceState)history.replaceState(null,'','#'+i);}\n"
    // Вкладка «Прошивка» сразу перечитывает список Node; «Связь» и «Wi-Fi» —
    // свёрнутые блоки на «Пульте», их данные подтягиваются при раскрытии.
    "tabs.forEach(function(b,i){b.onclick=function(){show(i);if(i===1)devices();};});\n"
    "var h=parseInt((location.hash||'').replace('#',''),10);\n"
    "if(isNaN(h)||h<0||h>=tabs.length)h=0;\n"
    "show(h);\n"
    "function pad(n){return (n<10?'0':'')+n;}\n"
    // Цвет полосы: смесь тёплого (255,180,104) и холодного (205,228,255) каналов,
    // яркость — по максимуму. Гамма-коррекция в прошивке (§8.2) на глаз даёт
    // ровно такое ощущение, поэтому имитация не претендует на колориметрию.
    "function cct(wpm,cpm){var w=wpm/1000,c=cpm/1000,s=w+c,m=(s>0)?(w/s):0.5,b=Math.max(w,c);\n"
    "return 'rgb('+Math.round((255*m+205*(1-m))*b)+','+Math.round((180*m+228*(1-m))*b)+','+"
    "Math.round((104*m+255*(1-m))*b)+')';}\n"
    "function preview(j){\n"
    // wpm/cpm — уровни ШИМ 0…1000 (имитация цвета ленты), warm/cool — проценты (§8.2):
    // в подписи идёт процент, иначе на экране «1000 %».
    "var w=j.wpm||0,c=j.cpm||0,el=$('strip');\n"
    "var wp=(typeof j.warm==='number')?j.warm:Math.round(w/10),"
    "cp=(typeof j.cool==='number')?j.cool:Math.round(c/10);\n"
    "if(el){el.style.background=(w+c>0)?cct(w,c):'';\n"
    "var b=Math.max(w,c)/1000;\n"
    "el.style.boxShadow=(b>0.01)?('0 0 '+Math.round(6+22*b)+'px rgba(255,214,160,'+"
    "(0.25+0.5*b).toFixed(2)+')'):'none';\n"
    "el.setAttribute('aria-label','Лента: тёплый '+wp+' %, холодный '+cp+' %');}\n"
    "var sb=$('ps_warmb'),cb=$('ps_coolb'),sc=$('stateCard');\n"
    "if(sb)sb.style.width=Math.max(0,Math.min(100,wp))+'%';\n"
    "if(cb)cb.style.width=Math.max(0,Math.min(100,cp))+'%';\n"
    "if(sc)sc.className='state'+((w+c>0)?'':' off');\n"
    "setTxt('ps_scene',j.mode||'—');\n"
    "setTxt('ps_warm',wp+' %');setTxt('ps_warmt','цель '+(j.tw||0)+' %');\n"
    "setTxt('ps_cool',cp+' %');setTxt('ps_coolt','цель '+(j.tc||0)+' %');\n"
    "var st=$('ps_state'),s=j.fade?('переход '+(j.fade_ms||0)+' мс'):((w+c>0)?'горит':'выключено');\n"
    "if(st){st.textContent=s+(j.sim?' · имитация':'');\n"
    "st.className='pill'+(j.sim?' warn':((w+c>0)?' ok':''));}\n"
    "}\n"
    // --- Сцены: кнопки на «Пульте» и выдвижная панель настроек (§7, §16.7) ---
    // Ни имён, ни уровней в скрипте нет: всё приходит из /api/scenes. Сервер рисует
    // кнопки при первой отдаче, дальше их перерисовывает renderScenes(). Поля сцены
    // живут только здесь: панель строит buildSheet(), серверного двойника у неё нет.
    "function post(url,body){return fetch(url,{method:'POST',headers:{'Content-Type':"
    "'application/x-www-form-urlencoded'},body:body||''});}\n"
    "function parseErr(j){return (j&&(j.error||(j.errors&&Object.keys(j.errors).join(', '))))||'?';}\n"
    "function esc(s){var r=String(s==null?'':s);r=r.split('&').join('&amp;');"
    "r=r.split('<').join('&lt;');r=r.split('>').join('&gt;');"
    "r=r.split(String.fromCharCode(34)).join('&quot;');"
    "r=r.split(String.fromCharCode(39)).join('&#39;');return r;}\n"
    "function prioMax(){var e=$('sheet');"
    "var m=e?parseInt(e.getAttribute('data-prio-max'),10):0;return (m>0)?m:10;}\n"
    // --- Формы перехода (§9.7). Порядок и формулы совпадают с прошивкой
    // (cct_common.h, cct_fade.c), поэтому пиктограмма показывает ровно то, что
    // исполнит устройство: 0 линейная, 1 торможение, 2 S-кривая, 3 косинус,
    // 4 разгон. Клик по кнопке листает по кругу.
    "var CURVE_NAMES=['Линейная','Торможение','S-кривая','Косинус','Разгон'];\n"
    "function easeAt(k,t){if(k===1)return 1-(1-t)*(1-t);if(k===2)return t*t*(3-2*t);"
    "if(k===3)return (1-Math.cos(Math.PI*t))/2;if(k===4)return t*t;return t;}\n"
    "function curveName(k){return CURVE_NAMES[k]||CURVE_NAMES[0];}\n"
    "function curveSvg(k){var p='',n=12;for(var i=0;i<=n;i++){var t=i/n,f=easeAt(k,t);"
    "p+=(2+t*26).toFixed(1)+','+(16-f*13).toFixed(1)+' ';}"
    "return '<svg viewBox=\"0 0 30 20\" width=\"28\" height=\"18\" aria-hidden=\"true\">'+"
    "'<polyline points=\"2,16 28,3\" fill=\"none\" stroke=\"#3c3c46\" stroke-width=\"1\" "
    "stroke-dasharray=\"2 2\"/>'+"
    "'<polyline points=\"'+p+'\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" "
    "stroke-linecap=\"round\" stroke-linejoin=\"round\"/></svg>';}\n"
    "function curveOf(card,dir){var b=card.querySelector('button.curve[data-dir=\"'+dir+'\"]');"
    "return b?parseInt(b.dataset.c,10)||0:0;}\n"
    "function channelOf(gpio){for(var i=0;i<lastIn.length;i++){"
    "if(lastIn[i].gpio===gpio)return i;}return -1;}\n"
    // Кнопка «⋯»: три точки разметкой, а не символом шрифта — «⋯» есть не в
    // каждом системном шрифте, а точки видны всегда.
    "function dots(){return `<span class='dots' aria-hidden='true'><i></i><i></i><i></i></span>`;}\n"
    // Строка панели: подпись, ползунок и поле точного значения. aria-label у
    // ползунка обязателен: подпись рядом — <span>, а не <label for>.
    // Единицы строки: pct — проценты, sec — целые секунды, ds — секунды с
    // десятыми (значение внутри — десятые доли: 15 = 1,5 с), ms — миллисекунды.
    // Поле точного значения показывает те же единицы, что и подпись, поэтому у
    // «зажигать/гасить за» это «1,5 с», а не «1500 мс».
    "function sliderRow(key,lbl,min,max,step,pps,unit,cls,val,curve,dir){"
    "var sc=(unit==='ds')?10:1;"
    "var suf=(unit==='pct')?' %':((unit==='ms')?' мс':' с');"
    "var dmin=min/sc,dmax=max/sc,dstep=(sc===1)?step:0.1;"
    "var dval=(sc===1)?(''+val):((val/sc).toFixed(1));"
    "var icon=dir?`<button type='button' class='curve' data-dir='${dir}' data-c='${curve|0}' "
    "aria-label='Форма перехода: ${curveName(curve|0)}'>${curveSvg(curve|0)}</button>`:'';"
    "return `<div class='lr' data-f='${key}' data-unit='${unit}' data-scale='${sc}' "
    "data-min='${min}' data-max='${max}' data-step='${step}' data-pps='${pps}'>`+"
    "`<div class='lbl'><span>${lbl}</span>${icon}</div>`+"
    "`<div class='sl ${cls}' role='slider' tabindex='0' aria-label='${lbl}' "
    "aria-valuemin='${dmin}' aria-valuemax='${dmax}' aria-valuenow='${dval}' "
    "aria-valuetext='${dval}${suf}'><span class='sl-t'><span class='sl-f'></span>"
    "<span class='sl-k'></span></span></div>`+"
    "`<label class='u'><input class='num' type='number' inputmode='${sc===1?'numeric':'decimal'}' "
    "min='${dmin}' max='${dmax}' step='${dstep}' value='${dval}' aria-label='${lbl}: "
    "точное значение'><span>${suf}</span></label></div>`;}\n"
    "function normName(s){return s.name||('Сцена '+s.id);}\n"
    "function rgba(rgb,a){return rgb.replace('rgb(','rgba(').replace(')',','+a+')');}\n"
    "function paintScenes(){"
    "[].forEach.call(document.querySelectorAll('#sceneBtns .scn[data-id],#pinCards .pin'),"
    "function(card){var id=parseInt(card.dataset.id,10)||0;if(!id)return;"
    "var sc=byId(id);if(!sc)return;var col=cct((sc.warm|0)*10,(sc.cool|0)*10);"
    "card.style.setProperty('--c',col);"
    "card.style.setProperty('--edge',rgba(col,0.55));"
    "card.style.setProperty('--tint',rgba(col,0.20));});}\n"
    // Ячейка сцены без входа: включение — кнопкой, настройки — «⋯» в углу.
    "function cell(s){var nm=normName(s);"
    "return `<div class='scn' data-id='${s.id}'>`+"
    "`<button type='button' class='hit' data-id='${s.id}'><b>${esc(nm)}</b>`+"
    "`<small>приоритет ${s.priority}</small></button>`+"
    "`<button type='button' class='ed' data-edit='${s.id}' "
    "aria-label='Настройки сцены: ${esc(nm)}'>${dots()}</button></div>`;}\n"
    "function offCell(){return `<div class='scn off' data-id='0'><button type='button' "
    "class='hit' data-id='0' id='offBtn'><b>Выключить</b><small>до изменения входа</small>"
    "</button></div>`;}\n"

    // Карточка сцены с пином: «⋯» стоит в шапке, рядом с приоритетом и GPIO.
    // Шапка — кнопка: нажатие включает сцену (§7.1).
    "function pinCard(s){var nm=normName(s);"
    "return `<div class='pin' data-id='${s.id}' data-gpio='${s.pin}'>`+"
    "`<div class='pin-h'><button type='button' class='hit' data-id='${s.id}'>`+"
    "`<b>${esc(nm)}</b>`+"
    "`<span class='pill'>приоритет ${s.priority} · GPIO${s.pin}</span></button>`+"
    "`<button type='button' class='ed' data-edit='${s.id}' "
    "aria-label='Настройки сцены: ${esc(nm)}'>${dots()}</button></div>`+"
    "`<div class='pin-l'>тёплый ${s.warm} % · холодный ${s.cool} %`+"
    "(s.hold_ms?(' · удержание '+Math.round(s.hold_ms/1000)+' с'):'')+`</div>`+"
    "`<div class='pin-f'><span class='pill' id='pc${s.id}'>—</span>`+"
    "`<button type='button' class='mini' data-gpio='${s.pin}' data-act='sim'>220 В</button>`+"
    "`</div></div>`;}\n"
    // Владелец пина — только настоящий GPIO. «Без входа» (pin = -1) пином не
    // является и занятым быть не может: сцен без входа сколько угодно (§7.2).
    "function pinOwner(gpio,self){if(gpio<0)return null;"
    "for(var i=0;i<scenesData.length;i++){var s=scenesData[i];"
    "if(s.pin===gpio&&s.pin>=0&&s.id!==self)return s;}return null;}\n"
    "function pinOptions(cur,self){var t=$('pinTpl'),h='';if(!t)return h;"
    "for(var i=0;i<t.options.length;i++){var o=t.options[i],v=parseInt(o.value,10),"
    "own=pinOwner(v,self),txt=o.text;"
    "if(own)txt+=' · занят: '+(own.name||('сцена '+own.id));"
    "h+=`<option value='${o.value}'${v===cur?' selected':''}>"
    "${esc(txt)}</option>`;}return h;}\n"
    "function markActive(j){var act=j.active|0;"
    "[].forEach.call(document.querySelectorAll('.scn[data-id]'),function(c){"
    "var id=parseInt(c.dataset.id,10)||0;"
    "c.className=(id===0)?('scn off'+(act===0?' act':'')):('scn'+(id===act?' act':''));});"
    "[].forEach.call(document.querySelectorAll('#pinCards .pin'),function(c){"
    "var id=parseInt(c.dataset.id,10)||0;c.className='pin'+(id===act?' act':'');});}\n"
    "function bindScenes(){"
    "[].forEach.call(document.querySelectorAll('#sceneBtns .hit,#pinCards .pin .hit'),"
    "function(b){"
    "b.onclick=function(){selScene(parseInt(b.dataset.id,10)||0);};});"
    "[].forEach.call(document.querySelectorAll('[data-edit]'),function(b){"
    "b.onclick=function(){openSheet(parseInt(b.dataset.edit,10));};});"
    "[].forEach.call(document.querySelectorAll('[data-act=\"new\"]'),function(b){"
    "b.onclick=function(){openSheet(-1);};});"
    "[].forEach.call(document.querySelectorAll('#pinCards button[data-act=\"sim\"]'),function(b){"
    "b.onclick=function(){simTick(parseInt(b.dataset.gpio,10));};});}\n"
    // Клик по пиктограмме: следующая кривая по кругу, без запроса к устройству —
    // значение уходит на плату вместе с остальными полями по «Сохранить».
    "function cycleCurve(b){var k=((parseInt(b.dataset.c,10)||0)+1)%CURVE_NAMES.length;"
    "b.dataset.c=k;b.innerHTML=curveSvg(k);"
    "b.setAttribute('aria-label','Форма перехода: '+curveName(k));}\n"
    // Пустое состояние одно — на «Пульте». Аргумент — «сцен нет», а атрибут hidden
    // означает «скрыто», отсюда отрицание.
    "function setEmpty(empty){[].forEach.call(document.querySelectorAll('.empty'),"
    "function(e){e.hidden=!empty;});"
    // Кнопка «+ Создать сцену» дублирует ту, что внутри .empty, поэтому при
    // пустом списке она скрыта.
    "[].forEach.call(document.querySelectorAll('.addsc'),function(e){e.hidden=!!empty;});}\n"
    "function renderScenes(j){scenesData=j.scenes||[];lastSig=JSON.stringify(scenesData);"
    "var a=scenesData;setEmpty(!a.length);"
    "var btns=offCell();a.forEach(function(s){if(s.pin<0)btns+=cell(s);});"
    "var box=$('sceneBtns');if(box)box.innerHTML=btns;"
    "var pins='';a.forEach(function(s){if(s.pin>=0)pins+=pinCard(s);});"
    "var pb=$('pinCards');if(pb)pb.innerHTML=pins;"
    "bindScenes();markActive({active:j.active,off:j.off});paintScenes();"
    // Открытую панель обновляем только когда в ней нет несохранённых правок:
    // иначе опрос раз в 5,6 с возвращал ползунки к сохранённым значениям.
    "var sh=$('sheet');if(sh&&!sh.hidden&&!sheetDirty){"
    "if(sheetId>0){var cur=byId(sheetId);if(cur)buildSheet(cur);else closeSheet(true);}"
    "else if(sheetId<0){buildSheet(newScene());}}}\n"
    "function reloadScenes(){fetch('/api/scenes').then(function(r){return r.json();})"
    ".then(function(j){renderScenes(j);}).catch(function(){});}\n"
    // --- Панель сцены: открыть, построить, сохранить, закрыть ---
    "function byId(id){for(var i=0;i<scenesData.length;i++){"
    "if(scenesData[i].id===id)return scenesData[i];}return null;}\n"
    "function markDirty(){sheetDirty=true;}\n"
    "function updateSheetPrev(){var el=$('sheetPrev');if(!el)return;var b=$('sheetBody');"
    "function n(f){var e=b.querySelector(`[data-f='${f}'] .num`);"
    "return e?(parseInt(e.value,10)||0):0;}"
    "var w=n('warm'),c=n('cool'),col=cct(w*10,c*10);el.style.background=col;"
    "el.style.boxShadow=((w+c)>0)?('0 0 18px '+rgba(col,0.5)):'none';}\n"
    // Новая сцена: приоритет выше всех, время включения 1 с — как
    // CCT_SCENE_FADE_IN_DEFAULT_MS в прошивке (§7.2).
    "function newScene(){var p=1;scenesData.forEach(function(s){if(s.priority>=p)p=s.priority+1;});"
    "if(p>prioMax())p=prioMax();"
    "return {id:0,name:'',warm:0,cool:0,hold_ms:0,fade_in_ms:1000,fade_out_ms:1500,"
    "curve_in:0,curve_out:0,priority:p,pin:-1,pin_low:1};}\n"
    // Ползунок: значение живёт в поле .num, шкала его только показывает и меняет.
    "function slClamp(r,v){var mn=+r.dataset.min,mx=+r.dataset.max,st=+r.dataset.step;"
    "if(isNaN(v))v=mn;v=Math.round((v-mn)/st)*st+mn;"
    "return Math.max(mn,Math.min(mx,v));}\n"
    // Значение внутри строки — целое (проценты, секунды, десятые доли секунды),
    // а показывается оно в единицах строки: dispOf/intOf — единственное место,
    // где происходит пересчёт, поэтому шкала, поле и aria всегда согласованы.
    "function sufOf(r){var u=r.dataset.unit;return (u==='pct')?' %':((u==='ms')?' мс':' с');}\n"
    "function dispOf(r,v){var sc=+r.dataset.scale||1;return (sc===1)?(''+v):((v/sc).toFixed(1));}\n"
    "function intOf(r,s){var sc=+r.dataset.scale||1;"
    "var d=parseFloat(String(s).replace(',','.'));"
    "if(isNaN(d))return +r.dataset.min;return slClamp(r,Math.round(d*sc));}\n"
    "function slPaint(r,v){var mn=+r.dataset.min,mx=+r.dataset.max,el=r.querySelector('.sl');"
    "var p=(mx>mn)?((v-mn)/(mx-mn)):0;"
    "el.style.setProperty('--p',Math.max(0,Math.min(1,p)).toFixed(4));"
    "var d=dispOf(r,v),suf=sufOf(r);"
    "el.setAttribute('aria-valuenow',d);el.setAttribute('aria-valuetext',d+suf);}\n"
    "function slSet(r,v){var n=r.querySelector('.num'),d=dispOf(r,v);"
    "if(n&&n.value!==d)n.value=d;slPaint(r,v);updateSheetPrev();}\n"
    // Перетаскивание: значение меняется только по горизонтальному движению и
    // только на величину смещения (без прыжка под палец). Касание без движения
    // и вертикальный свайп не делают ничего: touch-action:pan-y оставляет
    // прокрутку странице, а браузер присылает pointercancel.
    "function slBind(el){var r=el.parentNode,sx=0,sy=0,base=0,mode=0,active=false;"
    "function cur(){var n=r.querySelector('.num');return intOf(r,n.value);}"
    "el.onpointerdown=function(e){if(e.button&&e.button!==0)return;"
    "sx=e.clientX;sy=e.clientY;base=cur();mode=0;active=true;"
    "try{el.setPointerCapture(e.pointerId);}catch(_){}};"
    "el.onpointermove=function(e){if(!active)return;"
    "var dx=e.clientX-sx,dy=e.clientY-sy;"
    "if(mode===0){if(Math.abs(dx)<6&&Math.abs(dy)<6)return;"
    "mode=(Math.abs(dx)>Math.abs(dy))?1:-1;}"
    "if(mode!==1)return;"
    "var st=+r.dataset.step,pps=+r.dataset.pps||3;"
    "slSet(r,slClamp(r,base+dx/pps*st));markDirty();e.preventDefault();};"
    "el.onpointerup=function(e){active=false;mode=0;"
    "try{el.releasePointerCapture(e.pointerId);}catch(_){}};"
    "el.onpointercancel=function(){active=false;mode=-1;};"
    "el.onkeydown=function(e){var st=+r.dataset.step,mn=+r.dataset.min,mx=+r.dataset.max,"
    "v=cur(),d=0;"
    "if(e.key==='ArrowRight'||e.key==='ArrowUp')d=st;"
    "else if(e.key==='ArrowLeft'||e.key==='ArrowDown')d=-st;"
    "else if(e.key==='PageUp')d=st*10;else if(e.key==='PageDown')d=-st*10;"
    "else if(e.key==='Home')d=mn-v;else if(e.key==='End')d=mx-v;else return;"
    "e.preventDefault();slSet(r,slClamp(r,v+d));markDirty();};}\n"
    "function buildSheet(s){sheetId=(s.id>0)?s.id:-1;sheetDirty=false;"
    "setTxt('sheetTitle',(s.id>0)?normName(s):'Новая сцена');"
    "var low=(s.pin_low==null?1:s.pin_low),b=$('sheetBody');"
    "b.innerHTML=`<label>Имя сцены<input class='nm' value='${esc(s.name||'')}' "
    "placeholder='до 31 байта UTF-8' autocomplete='off' spellcheck='false'></label>`+"
    "sliderRow('warm','Тёплый канал',0,100,1,3,'pct','warm',(s.warm|0))+"
    "sliderRow('cool','Холодный канал',0,100,1,3,'pct','cool',(s.cool|0))+"
    "sliderRow('hold','Держать после пропадания',0,600,1,1,'sec','time',"
    "Math.round((s.hold_ms|0)/1000))+"
    "sliderRow('fin','Зажигать за',0,100,1,2,'ds','time',Math.round((s.fade_in_ms|0)/100),"
    "(s.curve_in|0),'in')+"
    "sliderRow('fout','Гасить за',0,100,1,2,'ds','time',Math.round((s.fade_out_ms|0)/100),"
    "(s.curve_out|0),'out')+"
    "`<div class='sc-row'><label>Приоритет<input class='prio' type='number' min='1' "
    "max='${prioMax()}' value='${s.priority||1}'></label>`+"
    "`<label>Вход<select class='psel'>${pinOptions((s.pin==null?-1:s.pin),s.id)}</select>"
    "</label></div>`;"
    "b.dataset.low=low;b.dataset.id=(s.id||0);bindSheet();}\n"
    "function bindSheet(){var b=$('sheetBody');"
    "[].forEach.call(b.querySelectorAll('.sl'),function(el){slBind(el);});"
    "[].forEach.call(b.querySelectorAll('.lr'),function(r){"
    "slPaint(r,intOf(r,r.querySelector('.num').value));});"
    "[].forEach.call(b.querySelectorAll('.num'),function(n){"
    "n.onfocus=function(){n.select();};"
    "n.oninput=function(){var r=n.parentNode.parentNode;"
    "slPaint(r,intOf(r,n.value));updateSheetPrev();markDirty();};"
    "n.onblur=function(){var r=n.parentNode.parentNode;"
    "slSet(r,intOf(r,n.value));updateSheetPrev();};});"
    "[].forEach.call(b.querySelectorAll('button.curve'),function(c){"
    "c.onclick=function(){cycleCurve(c);markDirty();};});"
    "var nm=b.querySelector('.nm');if(nm){nm.oninput=markDirty;"
    "nm.onkeydown=function(e){if(e.key==='Enter'){e.preventDefault();sheetSave(false);}};}"
    "var pr=b.querySelector('.prio');if(pr){pr.oninput=markDirty;}"
    "var ps=b.querySelector('select.psel');if(ps){ps.onchange=markDirty;}"
    "updateSheetPrev();}\n"
    "function openSheet(id){if(id>0){var s=byId(id);"
    "if(!s){fetch('/api/scenes').then(function(r){return r.json();})"
    ".then(function(j){scenesData=j.scenes||[];var s2=byId(id);"
    "if(s2){buildSheet(s2);showSheet();}else{toast('Сцена не найдена',true);}})"
    ".catch(function(){toast('Устройство не отвечает',true);});return;}"
    "buildSheet(s);}else{buildSheet(newScene());}showSheet();}\n"
    // Высота панели по видимой области. vh на телефоне считается по экрану без
    // адресной строки, а visualViewport — по тому, что реально видно (в том числе
    // с открытой клавиатурой). На широком экране панель — колонка во всю высоту,
    // там ограничение снимаем.
    "function sheetFit(){var sh=$('sheet');if(!sh)return;"
    "if(window.innerWidth>=760&&window.innerHeight>=480){sh.style.maxHeight='';return;}"
    "var h=window.innerHeight,vv=window.visualViewport;"
    "if(vv&&vv.height)h=Math.min(h,vv.height);"
    "sh.style.maxHeight=Math.max(220,Math.round(h*0.92))+'px';}\n"
    "function showSheet(){var sh=$('sheet'),sc=$('scrim');if(!sh)return;"
    "sc.hidden=false;sh.hidden=false;sheetFit();document.body.className='lock';"
    "requestAnimationFrame(function(){sh.className='sheet on';sc.className='scrim on';});"
    "try{sh.focus();}catch(_){}}\n"
    "function closeSheet(force){"
    "if(!force&&sheetDirty&&!confirm('Изменения не сохранены. Закрыть панель?'))return;"
    "sheetDirty=false;var sh=$('sheet'),sc=$('scrim');if(!sh)return;"
    "sh.className='sheet';sc.className='scrim';document.body.className='';"
    "setTimeout(function(){if(sh.className==='sheet'){sh.hidden=true;sc.hidden=true;}},240);}\n"
    "function sheetSave(take){var b=$('sheetBody');if(!b)return;"
    "var nmEl=b.querySelector('.nm'),nm=nmEl?nmEl.value:'';"
    // maxlength считает символы, а сервер — байты UTF-8. Проверяем заранее,
    // иначе 16 русских букв дают непонятный общий 400.
    "if(new TextEncoder().encode(nm).length>31){toast('Имя сцены — до 31 байта UTF-8 "
    "(около 15 русских букв)',true);return;}"
    "function num(f){var e=b.querySelector(`.lr[data-f='${f}'] .num`);"
    "return e?intOf(e.parentNode.parentNode,e.value):0;}"
    "var pe=b.querySelector('.prio'),se=b.querySelector('select.psel');"
    "var body='id='+((sheetId>0)?sheetId:0)+'&name='+encodeURIComponent(nm)+"
    "'&warm='+num('warm')+'&cool='+num('cool')+'&hold_ms='+(num('hold')*1000)+"
    "'&fade_in_ms='+(num('fin')*100)+'&fade_out_ms='+(num('fout')*100)+"
    "'&curve_in='+curveOf(b,'in')+'&curve_out='+curveOf(b,'out')+"
    "'&priority='+((pe&&parseInt(pe.value,10))||1)+"
    "'&pin='+encodeURIComponent((se&&se.value)||'-1')+"
    "'&pin_low='+(b.dataset.low||'1')+'&pin_take='+(take?1:0);"
    "post('/api/scene/save',body).then(function(r){return r.json();}).then(function(j){"
    "if(j.ok){var nm2='';for(var i=0;i<scenesData.length;i++){"
    "if(scenesData[i].id===j.freed)nm2=scenesData[i].name;}"
    "sheetDirty=false;closeSheet(true);reloadScenes();"
    "toast(j.freed?('Сохранено; пин забран у сцены «'+(nm2||('#'+j.freed))+'»')"
    ":'Сцена сохранена');return;}"
    // Пин занят: сервер не запрещает навсегда, а просит подтверждение. Сцена,
    // у которой пин забрали, остаётся без входа — «только с пульта» (§7.2).
    "if(j.error==='pin_busy'){var who=j.busy_name||('#'+j.busy_id);"
    "if(!take&&confirm('GPIO'+j.pin+' занят сценой «'+who+'». Забрать пин? '"
    "+'Сцена «'+who+'» останется без входа (только с пульта).')){sheetSave(true);}"
    // Отказ: возвращаем в списке только вход — остальные несохранённые поля
    // пользователя не трогаем, но и занятый пин в форме не оставляем.
    "else{toast('Пин GPIO'+j.pin+' занят сценой «'+who+'»',true);"
    "var saved=null;for(var k=0;k<scenesData.length;k++){"
    "if(scenesData[k].id===sheetId)saved=scenesData[k].pin;}"
    "if(se&&saved!==null)se.value=String(saved);}return;}"
    "toast('Не сохранено: '+parseErr(j),true);"
    "}).catch(function(){toast('Устройство не отвечает',true);});}\n"
    "function sheetDel(){if(sheetId<=0){closeSheet(true);return;}"
    "if(!confirm('Удалить сцену?'))return;var id=sheetId;"
    "post('/api/scene/del','id='+id).then(function(r){return r.json();}).then(function(j){"
    "if(j.ok){sheetDirty=false;closeSheet(true);toast('Удалено');reloadScenes();}"
    "else{toast('Не удалено: '+parseErr(j),true);}})"
    ".catch(function(){toast('Устройство не отвечает',true);});}\n"
    // Сервер принимает любое нажатие (§7.1): 409 lower_priority больше
    // не приходит, остаётся только «сцены нет».
    "function selScene(id){if(id===0){offAll();return;}"
    "post('/api/scene/sel','id='+id).then(function(r){return r.json();})"
    ".then(function(j){if(j.ok){refresh();}else{toast('Не выбрано: '+(j.error||'?'),true);}})"
    ".catch(function(){toast('Устройство не отвечает',true);});}\n"
    "function offAll(){post('/api/off','').then(function(){refresh();toast('Выключено');})"
    ".catch(function(){toast('Устройство не отвечает',true);});}\n"
    "function simScene(gpio,on){var ch=channelOf(gpio);if(ch<0)return;"
    "var bit=1<<ch,m=simMask|bit,p=simPres;if(on)p|=bit;else p&=~bit;simSend(m,p,0);}\n"
    "function simClear(gpio){var ch=channelOf(gpio);if(ch<0)return;var bit=1<<ch;"
    "simSend(simMask&~bit,simPres&~bit,0);}\n"
    "function simTick(gpio){var ch=channelOf(gpio);if(ch<0)return;var bit=1<<ch;"
    "if(!(simMask&bit)){simScene(gpio,true);return;}"
    "if(simPres&bit){simScene(gpio,false);return;}simClear(gpio);}\n"
    "function scenes(){fetch('/api/scenes').then(function(r){return r.json();}).then(function(j){"
    "var a=j.scenes||[],sig=JSON.stringify(a);scenesData=a;"
    "if(lastSig===''){lastSig=sig;}else if(sig!==lastSig){renderScenes(j);return;}"
    "markActive({active:j.active,off:j.off});paintScenes();}).catch(function(){});}\n"
    "function inputs(){fetch('/api/inputs').then(function(r){return r.json();}).then(function(j){"
    "lastIn=j.in||[];"
    "for(var i=0;i<scenesData.length;i++){var s=scenesData[i];if(s.pin<0)continue;"
    "var d=lastIn[channelOf(s.pin)];if(!d)continue;var p=$('pc'+s.id);"
    "if(p){p.textContent=d.active?'сигнал':'нет сигнала';"
    "p.className='pill'+(d.active?' ok':'');}}"
    "[].forEach.call(document.querySelectorAll('#pinCards button[data-act=\"sim\"]'),function(b){"
    "var ch=channelOf(parseInt(b.dataset.gpio,10));if(ch<0)return;var bit=1<<ch;"
    // В тестовом режиме реальные сигналы не читаются: канал вне маски — «нет 220»
    // (§16.8 п.3), поэтому и подпись кнопки это показывает.
    "b.textContent=(simMask&bit)?((simPres&bit)?'220 В':'нет 220'):(simMask?'нет 220':'220 В');});"
    "markActive({active:j.scene,off:j.off});}).catch(function(){});}\n"
    "function status(){\n"
    "fetch('/api/status').then(function(r){return r.json();}).then(function(j){\n"
    "var lk=$('hlink');if(lk){lk.textContent=j.link;"
    "lk.className='pill'+(j.link==='—'?'':(j.link.charAt(0)==='0'?' bad':' ok'));}\n"
    "setTxt('hsub',j.ver+' · '+(j.ip||'—')+' · '+Math.floor((j.up||0)/60)+' мин');\n"
    "if($('sv_info'))setTxt('sv_info','версия '+j.ver+', слот '+j.slot+', uptime '+\n"
    "Math.floor(j.up/3600)+':'+pad(Math.floor(j.up/60)%60)+':'+pad(j.up%60)+', heap '+\n"
    "Math.round(j.heap/1024)+' КБ');\n"
    "if($('fwSelf'))setTxt('fwSelf','версия '+j.ver+', слот '+j.slot);\n"
    "preview(j);\n"
    "simMask=j.sim|0;simPres=j.sp|0;\n"
    "var bd=$('simbadge');if(bd)bd.className='simbadge'+(j.sim?' on':'');\n"
    "setTxt('simleft',Math.round((j.sim_left_ms||0)/1000)+' с');\n"
    "}).catch(function(){});\n"
    "}\n"
    "function renderPeers(j){\n"
    "var box=$('peers');if(!box)return;\n"
    "box.textContent='';\n"
    "if(!j.count){var e=document.createElement('div');e.className='hint';\n"
    "e.textContent='Node не обнаружены: включите модуль — он появится здесь после "
    "привязки (она же видна на вкладке «Прошивка»).';\n"
    "box.appendChild(e);return;}\n"
    "(j.peers||[]).forEach(function(p){\n"
    "var d=document.createElement('div');d.className='peer';\n"
    "var l=document.createElement('div');\n"
    "var t=document.createElement('div');t.textContent='id '+p.id+(p.bcast?' · broadcast':'');\n"
    "var m=document.createElement('div');m.className='mac';m.textContent=p.mac;\n"
    "l.appendChild(t);l.appendChild(m);\n"
    "var r=document.createElement('div');r.className='hint';r.style.textAlign='right';\n"
    "r.textContent=(p.online?'на связи':'нет ответа')+' · ACK '+p.ack_age_ms+' мс';\n"
    "r.textContent+=' · ok '+p.tx_ok+' / fail '+p.tx_fail;\n"
    "d.appendChild(l);d.appendChild(r);box.appendChild(d);});\n"
    "}\n"
    "function link(){\n"
    "fetch('/api/link').then(function(r){return r.json();}).then(function(j){\n"
    "var bad=(j.count>0)&&(j.online===0);\n"
    "var b=$('banner');if(b){b.className='banner'+(bad?' on':'');\n"
    "setTxt('bannerText',bad?('Node не отвечает: '+j.online+' из '+j.count+' на связи'):'');}\n"
    "var ls=$('linkState');\n"
    "if(ls)ls.textContent=j.ready?((j.count?j.online+' из '+j.count+' на связи':'пиров нет')):\n"
    "'ESP-NOW не готов';\n"
    "setTxt('linkNote',j.ready?'канал и пиры — из блока «Связь» внизу «Пульта»; "
    "«Проверить» перечитывает состояние':'');\n"
    "renderPeers(j);\n"
    "}).catch(function(){});\n"
    "}\n"
    // --- Прошивка Node: список адресов, пришедших по ESP-NOW, и передача файла ---
    // Файл уходит в Hub как есть (application/octet-stream), Hub упаковывает
    // multipart и стримит на Node — поэтому 1,25 МБ не занимают RAM ни там, ни там.
    "var fwDevs=[],fwBusy=false;\n"
    "function fwProgress(p){var e=$('fwProg');if(e&&e.firstChild)e.firstChild.style.width="
    "Math.max(0,Math.min(100,p))+'%';}\n"
    "function devices(){\n"
    "if(fwBusy)return;\n"
    "fetch('/api/devices').then(function(r){return r.json();}).then(function(j){\n"
    // Устаревшие непривязанные записи (модуль унесли или его привязали к другому
    // Hub) в списке не показываем: иначе строка предлагает «Привязать» то,
    // чего уже нет в эфире (§10.7).
    "fwDevs=(j.devices||[]).filter(function(d){return d.bound||d.online;});\n"
    "var box=$('fwList');if(!box)return;\n"
    "box.textContent='';\n"
    "if(!fwDevs.length){box.className='hint';box.textContent='Node не найдены. Модуль "
    "должен быть в той же Wi-Fi-сети, что Hub, и включён: адрес приходит по ESP-NOW "
    "сам, IP вводить не нужно.';\n"
    "setTxt('fwNodes','нет данных');return;}\n"
    "box.className='';\n"
    "fwDevs.forEach(function(d){\n"
    "var row=document.createElement('div');row.className='dev';\n"
    "var who=document.createElement('div');who.className='who';\n"
    "var t=document.createElement('div');\n"
    "t.textContent='Node '+d.id+(d.online?'':' · нет ответа')+(d.bound?'':' · не привязан');\n"
    "var m=document.createElement('div');m.className='mac';\n"
    "m.textContent=d.mac+((d.ip&&d.ip!=='0.0.0.0')?' · '+d.ip:'');\n"
    "who.appendChild(t);who.appendChild(m);\n"
    "row.appendChild(who);\n"
    // «Мигнуть» есть у любой строки: именно так находят нужный модуль в коробке
    // до привязки (§10.9).
    "var bl=document.createElement('button');bl.type='button';bl.className='mini';\n"
    "bl.textContent='Мигнуть';bl.onclick=function(){blinkDev(d.mac);};row.appendChild(bl);\n"
    "if(d.bound){if(d.ip&&d.ip!=='0.0.0.0'){var b=document.createElement('button');"
    "b.type='button';b.className='mini';\n"
    "b.textContent='Обновить';b.onclick=function(){nodeUpdate(d.id);};row.appendChild(b);\n"
    "var vb=document.createElement('button');vb.type='button';vb.className='mini';\n"
    "vb.textContent='Версия';vb.onclick=function(){nodeVersion(d.id);};row.appendChild(vb);}\n"
    "var ub=document.createElement('button');ub.type='button';ub.className='mini';\n"
    "ub.textContent='Отвязать';ub.onclick=function(){unbindDev(d.mac);};row.appendChild(ub);}\n"
    "else{var bb=document.createElement('button');bb.type='button';bb.className='mini';\n"
    "bb.textContent='Привязать';bb.onclick=function(){bindDev(d.mac);};row.appendChild(bb);}\n"
    "box.appendChild(row);\n"
    "});\n"
    "var on=fwDevs.filter(function(d){return d.online;}).length;\n"
    "setTxt('fwNodes',on+' из '+fwDevs.length+' на связи');\n"
    "}).catch(function(){});\n"
    "}\n"
    "function postForm(u,b,done){\n"
    "fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})\n"
    ".then(function(r){return r.json();}).then(done)\n"
    ".catch(function(){toast('Устройство не отвечает',true);});}\n"
    "function blinkDev(mac){\n"
    "toast('Мигаю: 3 вспышки по 300 мс',false);\n"
    "postForm('/api/blink','mac='+encodeURIComponent(mac)+'&n=3&ms=300',function(j){\n"
    "if(!j.ok)toast('Не удалось: '+(j.error||'нет ответа'),true);});}\n"
    "function unbindDev(mac){\n"
    "postForm('/api/unbind','mac='+encodeURIComponent(mac),function(j){\n"
    "var e=j.error||'нет ответа';\n"
    "if(e==='unbind_timeout')e='Node не подтвердил отвязку (нет ACK)';\n"
    "toast(j.ok?'Отвязан':('Ошибка: '+e),!j.ok);devices();});}\n"
    "function bindDev(mac){\n"
    "fetch('/api/bind',{method:'POST',headers:{'Content-Type':"
    "'application/x-www-form-urlencoded'},body:'mac='+encodeURIComponent(mac)})\n"
    ".then(function(r){return r.json();}).then(function(j){\n"
    "var e=j.error||'нет ответа';\n"
    "if(e==='bind_timeout')e='Node не подтвердил привязку (нет ACK)';\n"
    "if(e==='not_bound')e='Node не привязан';\n"
    "toast(j.ok?('Привязан, id '+j.id):('Ошибка: '+e),!j.ok);\n"
    "devices();\n"
    "}).catch(function(){toast('Устройство не отвечает',true);});}\n"
    // Поиск модуля по каналу (§10.12). Ответ приходит до отключения
    // Hub от сети, поэтому отсчёт и переподключение делает страница.
    // Если ответ всё-таки потерялся (Hub уже ушёл в эфир), считаем, что поиск
    // начался: обратный отсчёт — единственное, что остаётся пользователю.
    "function searchNodes(){\n"
    "var b=$('nodeSearch');if(!b||b.disabled)return;b.disabled=true;\n"
    "var started=false;\n"
    "function begin(sec){if(started)return;started=true;\n"
    "var left=Math.max(5,sec);\n"
    "toast('Hub ищет модуль, страница вернётся сама',false);\n"
    "setTxt('nodeMsg','Поиск: Hub вышел из сети, осталось '+left+' с');\n"
    "var tick=setInterval(function(){left--;\n"
    "if(left<=0){clearInterval(tick);b.disabled=false;\n"
    "setTxt('nodeMsg','Поиск завершён, переподключаюсь к Hub');reconnect();return;}\n"
    "setTxt('nodeMsg','Поиск: Hub вышел из сети, осталось '+left+' с');},1000);\n"
    "}\n"
    "fetch('/api/search',{method:'POST',cache:'no-store'})\n"
    ".then(function(r){return r.json();}).then(function(j){\n"
    "if(!j.ok){b.disabled=false;\n"
    "var e=j.error||'нет ответа';\n"
    "if(e==='node')e='это Node, у него нет поиска';\n"
    "if(e==='busy')e='поиск уже идёт';\n"
    "toast('Поиск недоступен: '+e,true);return;}\n"
    "begin(Math.round((j.duration_ms||12000)/1000));\n"
    "}).catch(function(){begin(12);});}\n"
    "function reconnect(){\n"
    "var tries=0;\n"
    "function probe(){tries++;\n"
    "fetch('/api/status',{cache:'no-store'}).then(function(r){if(!r.ok)throw new Error('http');\n"
    "return r.json();}).then(function(){devices();\n"
    "toast('Поиск завершён: модули в списке ниже',false);\n"
    "setTimeout(devices,3000);})\n"
    ".catch(function(){if(tries<20){setTimeout(probe,1000);}\n"
    "else{toast('Hub не вернулся в сеть',true);}});}\n"
    "setTimeout(probe,1500);}\n"
    "function pushImage(id,done){\n"
    "var f=$('nodeFile');\n"
    "var x=new XMLHttpRequest();x.open('POST','/api/node/ota?id='+id);\n"
    "x.setRequestHeader('Content-Type','application/octet-stream');\n"
    "x.upload.onprogress=function(e){if(e.lengthComputable)fwProgress(Math.round(e.loaded*100/"
    "e.total));};\n"
    "x.onload=function(){var j={};try{j=JSON.parse(x.responseText);}catch(e){}\n"
    "done(x.status===200&&j.ok,j);};\n"
    "x.onerror=function(){done(false,{});};\n"
    "x.send(f.files[0]);\n"
    "}\n"
    "function nodeVersion(id){\n"
    "fetch('/api/node/status?id='+id).then(function(r){return r.json();}).then(function(j){\n"
    "var s=j.node||{};\n"
    "if(j.ok&&s.ver){toast('Node '+id+': '+s.ver+' · слот '+s.slot);}\n"
    "else{toast('Node '+id+': '+(j.error||('HTTP '+j.http)),true);}\n"
    "}).catch(function(){toast('Устройство не отвечает',true);});}\n"
    "function nodeUpdate(id){\n"
    "var f=$('nodeFile');\n"
    "if(!f||!f.files.length){toast('Сначала выберите node.bin',true);return;}\n"
    "if(fwBusy){toast('Обновление уже идёт',true);return;}\n"
    "fwBusy=true;fwProgress(0);setTxt('nodeMsg','Node '+id+': отправляю образ...');\n"
    "pushImage(id,function(ok,j){\n"
    "fwBusy=false;\n"
    "if(ok){fwProgress(100);setTxt('nodeMsg','Node '+id+': образ принят, модуль "
    "перезагружается');toast('Node '+id+' обновлён');}\n"
    "else{fwProgress(0);var e=j.error||'нет ответа';\n"
    "if(e==='not_bound')e='Node не привязан';\n"
    "setTxt('nodeMsg','Node '+id+': ошибка '+e);\n"
    "toast('Node '+id+': '+e,true);}\n"
    "setTimeout(devices,1500);});\n"
    "}\n"
    "function nodeAll(){\n"
    "var f=$('nodeFile');\n"
    "if(!f||!f.files.length){toast('Сначала выберите node.bin',true);return;}\n"
    "if(fwBusy){toast('Обновление уже идёт',true);return;}\n"
    "var list=fwDevs.filter(function(d){return d.online&&d.bound&&d.ip&&d.ip!=='0.0.0.0';});\n"
    "if(!list.length){toast('Нет привязанных Node с адресом на связи',true);return;}\n"
    "fwBusy=true;var i=0,fail=0;\n"
    "function step(){\n"
    "if(i>=list.length){fwBusy=false;setTxt('nodeMsg','Готово: '+list.length+' модулей, "
    "ошибок '+fail);toast('Обновление завершено');devices();return;}\n"
    "var id=list[i++].id;fwProgress(0);\n"
    "setTxt('nodeMsg','Node '+id+': отправляю ('+i+' из '+list.length+')');\n"
    "pushImage(id,function(ok,j){if(!ok){fail++;toast('Node '+id+': '+(j.error||'ошибка'),true);}\n"
    "setTimeout(step,1500);});\n"
    "}\n"
    "step();\n"
    "}\n"
    "function simSend(mask,present,ms){\n"
    "fetch('/api/sim',{method:'POST',headers:{'Content-Type':"
    "'application/x-www-form-urlencoded'},body:'mask='+mask+'&present='+present+'&ms='+(ms||0)})\n"
    ".then(function(r){return r.json();}).then(function(j){\n"
    "if(!j.ok){toast('Симуляция недоступна: '+(j.error||'?'),true);return;}\n"
    "simMask=j.sim|0;simPres=j.sp|0;refresh();\n"
    "}).catch(function(){toast('Устройство не отвечает',true);});\n"
    "}\n"
    // Кнопка «220 В» на карточке сцены переключает три состояния входа:
    // как есть → «220 В» → «нет 220» → как есть (§16.8). Сцену при этом выбирает
    // input_task по приоритету — как с реальным сигналом, а не браузер.
    "if($('simstop'))$('simstop').onclick=function(){simSend(0,0,0);};\n"
    "if($('nodeAll'))$('nodeAll').onclick=nodeAll;\n"
    "if($('nodeSearch'))$('nodeSearch').onclick=searchNodes;\n"
    // Панель сцены: крестик, подложка, «Сохранить», «Удалить», Escape и ловушка
    // фокуса — пока панель открыта, Tab не убегает на страницу под ней.
    "if($('sheetX'))$('sheetX').onclick=function(){closeSheet();};\n"
    "if($('scrim'))$('scrim').onclick=function(){closeSheet();};\n"
    "if($('sheetSave'))$('sheetSave').onclick=function(){sheetSave(false);};\n"
    "if($('sheetDel'))$('sheetDel').onclick=sheetDel;\n"
    // Поворот экрана, адресная строка, клавиатура — высота панели пересчитывается,
    // иначе шапка с крестиком снова уезжает за верхний край.
    "window.addEventListener('resize',sheetFit);"
    "if(window.visualViewport)window.visualViewport.addEventListener('resize',sheetFit);\n"
    "document.addEventListener('keydown',function(e){"
    "var sh=$('sheet');if(!sh||sh.hidden)return;"
    "if(e.key==='Escape'){e.preventDefault();closeSheet();return;}"
    "if(e.key!=='Tab')return;"
    "var n=sh.querySelectorAll('button,input,select,[tabindex=\"0\"]'),list=[];"
    "for(var i=0;i<n.length;i++){if(!n[i].disabled)list.push(n[i]);}"
    "if(!list.length)return;var first=list[0],last=list[list.length-1];"
    "if(e.shiftKey&&document.activeElement===first){e.preventDefault();last.focus();}"
    "else if(!e.shiftKey&&document.activeElement===last){e.preventDefault();first.focus();}});\n"
    // Раскрытие «Связь» перечитывает состояние ESP-NOW: блок свёрнут по умолчанию,
    // поэтому данные нужны в момент открытия, а не при загрузке страницы.
    "[].forEach.call(document.querySelectorAll('details.fold'),function(d){"
    "d.addEventListener('toggle',function(){if(d.open&&d.dataset.kind==='link')link();});});\n"
    "function apply(f){\n"
    "var m=f.querySelector('.msg');var b=f.querySelector('button.go');\n"
    "if(b)b.disabled=true;if(m){m.className='msg';m.textContent='Сохраняю...';}\n"
    "var body=new URLSearchParams(new FormData(f)).toString();\n"
    "fetch('/api/params',{method:'POST',headers:{'Content-Type':"
    "'application/x-www-form-urlencoded'},body:body})\n"
    ".then(function(r){return r.json();}).then(function(j){\n"
    "if(b)b.disabled=false;\n"
    "if(j.ok){refresh();scenes();\n"
    "var t='Сохранено параметров: '+j.saved;\n"
    "if(j.wifi)t+='. Переподключаюсь к сети — если адрес изменится, откройте новый. "
    "Не получится за 20 секунд — поднимется точка доступа CCT-Setup.';\n"
    "else if(j.reboot)t+='. Для части параметров нужна перезагрузка.';\n"
    "if(m){m.className='msg ok';m.textContent=t;}toast('Сохранено');\n"
    "}else if(m){m.className='msg err';\n"
    "var e=j.error||Object.keys(j.errors||{}).join(', ');\n"
    "m.textContent='Не принято: '+e;toast('Не принято: '+e,true);}\n"
    "}).catch(function(){if(b)b.disabled=false;\n"
    "if(m){m.className='msg err';m.textContent='Устройство не отвечает: возможно, "
    "оно переподключается к сети.';}toast('Устройство не отвечает',true);});\n"
    "}\n"
    "[].forEach.call(document.querySelectorAll('main form'),function(f){\n"
    "if(f.id==='otaForm'||f.id==='nodeForm')return;\n"
    "f.onsubmit=function(e){e.preventDefault();apply(f);};});\n"
    "if($('linkCheck'))$('linkCheck').onclick=function(){link();toast('Состояние связи обновлено');};\n"
    "if($('bannerBtn'))$('bannerBtn').onclick=function(){link();};\n"
    "var sc=$('scan');\n"
    "if(sc)sc.onclick=function(){\n"
    "var box=$('nets');box.textContent='Сканирую...';\n"
    "fetch('/api/scan').then(function(r){return r.json();}).then(function(j){\n"
    "box.textContent='';var a=j.nets||[];\n"
    "if(!a.length){box.textContent='Сети не найдены';return;}\n"
    "a.forEach(function(x){var d=document.createElement('div');d.className='net';\n"
    "var n=document.createElement('span');n.textContent=x.ssid?x.ssid:'(без имени)';\n"
    "var s=document.createElement('span');s.className='rssi';\n"
    "s.textContent=x.rssi+' dBm, канал '+x.ch;\n"
    "d.appendChild(n);d.appendChild(s);\n"
    "d.onclick=function(){var i=$('p_wifi_ssid');if(i)i.value=x.ssid;};\n"
    "box.appendChild(d);});\n"
    "}).catch(function(){box.textContent='Ошибка сканирования';});\n"
    "};\n"
    "if($('reboot'))$('reboot').onclick=function(){\n"
    "if(!confirm('Перезагрузить устройство?'))return;\n"
    "fetch('/api/reboot',{method:'POST'});\n"
    "document.querySelector('main').textContent='Перезагрузка...';\n"
    "};\n"
    "var tick=0;\n"
    "function refresh(){status();inputs();\n"
    "if((tick%3)===0)link();\n"
    "if((tick%5)===0)devices();\n"
    "if((tick%8)===0)scenes();\n"
    "tick++;}\n"
    "bindScenes();\n"
    "refresh();setInterval(refresh,700);\n"
    "})();\n"
    "</script>\n"
    "</body></html>\n";

// Список вариантов для select: "значение|подпись", завершается NULL.
static const char *const kOptBool[] = {"1|Да", "0|Нет", NULL};
static const char *const kOptIpMode[] = {"0|Автоматически (DHCP)", "1|Постоянный адрес", NULL};
static const char *const kOptPsMode[] = {"0|Нет", "1|Минимальное", "2|Максимальное", NULL};
static const char *const kOptLogLevel[] = {"0|Нет",        "1|Ошибки",  "2|Предупреждения",
                                           "3|Информация", "4|Отладка", "5|Подробно",
                                           NULL};

static const char *find_option_label(const char *const *opts, const char *value)
{
    for (size_t i = 0; opts[i] != NULL; ++i) {
        const char *bar = strchr(opts[i], '|');
        if (bar == NULL) {
            continue;
        }
        const size_t vlen = (size_t)(bar - opts[i]);
        if (strlen(value) == vlen && strncmp(opts[i], value, vlen) == 0) {
            return bar + 1;
        }
    }
    return NULL;
}

// Подпись поля: title, под ним подсказка (если есть).
static esp_err_t render_label(httpd_req_t *req, const cct_param_t *p, const field_meta_t *m)
{
    char buf[320];
    if (m->hint[0] != '\0') {
        (void)snprintf(buf, sizeof(buf),
                       "<label for='p_%s'>%s<br><span class='hint'>%s</span></label>\n", p->name,
                       m->title, m->hint);
    } else {
        (void)snprintf(buf, sizeof(buf), "<label for='p_%s'>%s</label>\n", p->name, m->title);
    }
    return chunk(req, buf);
}

// Только тег select и варианты: подпись рисует render_label, чтобы не дублировать
// её и не забыть подсказку.
static esp_err_t render_select(httpd_req_t *req, const cct_param_t *p, const char *cur,
                               const char *const *opts)
{
    char buf[200];
    (void)snprintf(buf, sizeof(buf), "<select id='p_%s' name='%s'>", p->name, p->name);
    esp_err_t err = chunk(req, buf);
    for (size_t i = 0; opts[i] != NULL && err == ESP_OK; ++i) {
        const char *bar = strchr(opts[i], '|');
        if (bar == NULL) {
            continue;
        }
        char opt[128];
        (void)snprintf(opt, sizeof(opt), "<option value='%.*s'%s>%s</option>",
                       (int)(bar - opts[i]), opts[i],
                       (find_option_label(opts, cur) == bar + 1) ? " selected" : "", bar + 1);
        err = chunk(req, opt);
    }
    return (err == ESP_OK) ? chunk(req, "</select>\n") : err;
}

static esp_err_t render_field(httpd_req_t *req, const field_meta_t *m, const cct_config_t *cfg)
{
    const cct_param_t *p = params_find(m->name);
    if (p == NULL) {
        // Таблица §12 и страница разошлись — это ошибка сборки, но страницу
        // отдаём: лучше без одного поля, чем без интерфейса.
        ESP_LOGW(TAG, "field '%s' is not in params table", m->name);
        return ESP_OK;
    }

    char val[80];
    (void)params_get(p, cfg, val, sizeof(val));

    char buf[512];
    esp_err_t err = render_label(req, p, m);
    if (err != ESP_OK) {
        return err;
    }
    if (strcmp(p->name, "ip_mode") == 0) {
        return render_select(req, p, val, kOptIpMode);
    }
    if (p->type == CCT_P_U8 && p->max == 1u) {
        return render_select(req, p, val, kOptBool);
    }
    if (strcmp(p->name, "ps_mode") == 0) {
        return render_select(req, p, val, kOptPsMode);
    }
    if (strcmp(p->name, "log_level") == 0) {
        return render_select(req, p, val, kOptLogLevel);
    }

    if (p->type == CCT_P_STR) {
        const bool secret = ((p->flags & CCT_PARAM_F_SECRET) != 0u);
        char esc[160];
        const char *type = secret ? "password" : "text";
        char placeholder[96];
        if (secret) {
            // Секрет НЕ отдаётся в HTML: params_get() возвращает маску, и она
            // стала бы новым паролем при сохранении формы. Пустое поле означает
            // «не менять» (см. handler_params). Длину берём у params_str_len:
            // params_get_u32() для строки всегда 0.
            esc[0] = '\0';
            const size_t len = params_str_len(p, cfg);
            if (len > 0u) {
                (void)snprintf(placeholder, sizeof(placeholder),
                               "не менять (сохранено %u симв.)", (unsigned)len);
            } else {
                (void)snprintf(placeholder, sizeof(placeholder), "не задан");
            }
        } else {
            html_escape(val, esc, sizeof(esc));
            placeholder[0] = '\0';
        }
        (void)snprintf(buf, sizeof(buf),
                       "<input id='p_%s' name='%s' type='%s' value='%s' placeholder='%s' "
                       "autocomplete='off' autocapitalize='none' spellcheck='false'>\n",
                       p->name, p->name, type, esc, placeholder);
        return chunk(req, buf);
    }
    if (p->type == CCT_P_MAC) {
        (void)snprintf(buf, sizeof(buf),
                       "<input id='p_%s' name='%s' type='text' value='%s' placeholder='aa:bb:cc:dd:ee:ff' "
                       "autocomplete='off' spellcheck='false'>\n",
                       p->name, p->name, val);
        return chunk(req, buf);
    }

    // Числовое поле: границы берутся из таблицы §12, поэтому браузер не даст
    // отправить значение вне диапазона.
    (void)snprintf(buf, sizeof(buf),
                   "<input id='p_%s' name='%s' type='number' value='%s' min='%lu' max='%lu' "
                   "step='1' inputmode='numeric'>\n",
                   p->name, p->name, val, (unsigned long)p->min, (unsigned long)p->max);
    return chunk(req, buf);
}

// Варианты выбора входа: «без входа» и шесть пинов из cct_input_pins (§5.3,
// §7.2). Один и тот же список используется в карточке редактора и в шаблоне
// #pinTpl, из которого скрипт берёт варианты при перерисовке.
static esp_err_t render_pin_choices(httpd_req_t *req, int cur)
{
    char buf[96];
    (void)snprintf(buf, sizeof(buf), "<option value='-1'%s>без входа</option>",
                   (cur == CCT_PIN_NONE) ? " selected" : "");
    esp_err_t err = chunk(req, buf);
    for (int i = 0; i < CCT_INPUT_COUNT && err == ESP_OK; ++i) {
        const int gpio = (int)cct_input_pins[i];
        (void)snprintf(buf, sizeof(buf), "<option value='%d'%s>GPIO%d</option>", gpio,
                       (gpio == cur) ? " selected" : "", gpio);
        err = chunk(req, buf);
    }
    return err;
}

// Шаблон вариантов для скрипта: панель сцены строится в браузере, а список пинов
// живёт только в прошивке — отсюда его и берёт pinOptions().
static esp_err_t render_pin_template(httpd_req_t *req)
{
    esp_err_t err = chunk(req, "<select id='pinTpl' hidden>");
    if (err == ESP_OK) {
        err = render_pin_choices(req, CCT_PIN_NONE);
    }
    return (err == ESP_OK) ? chunk(req, "</select>\n") : err;
}

// Ячейка сцены без входа (pin == CCT_PIN_NONE): включение — кнопкой, настройки —
// «⋯» в углу. Разметка совпадает с cell() в скрипте: после сохранения список
// перерисовывается через GET /api/scenes.
static esp_err_t render_manual_button(httpd_req_t *req, int id, const cct_scene_cfg_t *s)
{
    char name[192];
    html_escape(s->name, name, sizeof(name));
    char title[224];
    if (name[0] != '\0') {
        (void)snprintf(title, sizeof(title), "%s", name);
    } else {
        (void)snprintf(title, sizeof(title), "Сцена %d", id);
    }
    char buf[1024];
    (void)snprintf(buf, sizeof(buf),
                   "<div class='scn' data-id='%d'>"
                   "<button type='button' class='hit' data-id='%d'><b>%s</b>"
                   "<small>приоритет %u</small></button>"
                   "<button type='button' class='ed' data-edit='%d' "
                   "aria-label='Настройки сцены: %s'>%s</button></div>\n",
                   id, id, title, (unsigned)s->priority, id, title, kDots);
    return chunk(req, buf);
}

// Карточка сцены с пином: имя, приоритет, GPIO, уровни и переключатель «220 В».
// Нажатие на карточку включает сцену (§7.1): пульт управляет любой
// сценой, независимо от того, есть у неё вход и подан ли на него сигнал.
// Настройки открывает «⋯» в шапке; «220 В» — имитация сигнала на пине.
static esp_err_t render_pin_card(httpd_req_t *req, int id, const cct_scene_cfg_t *s)
{
    char name[192];
    html_escape(s->name, name, sizeof(name));
    char title[224];
    if (name[0] != '\0') {
        (void)snprintf(title, sizeof(title), "%s", name);
    } else {
        (void)snprintf(title, sizeof(title), "Сцена %d", id);
    }
    char hold[48];
    hold[0] = '\0';
    if (s->hold_ms > 0u) {
        (void)snprintf(hold, sizeof(hold), " · удержание %lu с",
                       (unsigned long)((s->hold_ms + 500u) / 1000u));
    }
    char buf[1400];
    (void)snprintf(buf, sizeof(buf),
                   "<div class='pin' data-id='%d' data-gpio='%d'>"
                   "<div class='pin-h'>"
                   "<button type='button' class='hit' data-id='%d'><b>%s</b>"
                   "<span class='pill'>приоритет %u · GPIO%d</span></button>"
                   "<button type='button' class='ed' data-edit='%d' "
                   "aria-label='Настройки сцены: %s'>%s</button></div>"
                   "<div class='pin-l'>тёплый %u %% · холодный %u %%%s</div>"
                   "<div class='pin-f'><span class='pill' id='pc%d'>—</span>"
                   "<button type='button' class='mini' data-gpio='%d' data-act='sim'>"
                   "220 В</button></div></div>\n",
                   id, (int)s->pin, id, title, (unsigned)s->priority, (int)s->pin, id, title,
                   kDots, (unsigned)s->warm, (unsigned)s->cool, hold, id, (int)s->pin);
    return chunk(req, buf);
}

// Поля одного раздела формы. Заголовок группы («Фильтры входа», «ШИМ и гамма»…)
// печатается один раз — при первом поле группы, поэтому в таблице kFields
// достаточно повторить имя группы в каждой строке.
static esp_err_t render_fields(httpd_req_t *req, const cct_config_t *cfg, uint8_t sec)
{
    const char *group = NULL;
    for (size_t i = 0; i < kFieldsCount; ++i) {
        if (kFields[i].sec != sec) {
            continue;
        }
        if (kFields[i].group[0] != '\0' &&
            (group == NULL || strcmp(group, kFields[i].group) != 0)) {
            group = kFields[i].group;
            char head[128];
            (void)snprintf(head, sizeof(head), "<h3>%s</h3>\n", group);
            esp_err_t err = chunk(req, head);
            if (err != ESP_OK) {
                return err;
            }
        }
        esp_err_t err = render_field(req, &kFields[i], cfg);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

// Пустое состояние «Пульта»: пока сцен нет, включать нечего, а кнопка открывает
// панель новой сцены (data-act='new'). hidden=true — блок уже спрятан (сцены есть);
// скрипт дальше держит его в актуальном виде (setEmpty).
static esp_err_t render_empty_state(httpd_req_t *req, const char *id, const char *text,
                                    bool hidden)
{
    char buf[384];
    (void)snprintf(buf, sizeof(buf),
                   "<div class='empty' id='%s'%s><span>%s</span>"
                   "<button class='mini' type='button' data-act='new'>Создать сцену</button>"
                   "</div>\n",
                   id, hidden ? " hidden" : "", text);
    return chunk(req, buf);
}

esp_err_t web_page_send(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    esp_err_t err = chunk(req, kHead);
    if (err != ESP_OK) {
        return err;
    }

    // Вкладки: кнопки навигации. Порядок обязан совпадать с порядком панелей ниже.
    err = chunk(req, "<nav>");
    for (int i = 0; i < WEB_TABS && err == ESP_OK; ++i) {
        // 512, а не 256: кнопка вкладки теперь несёт inline-SVG пиктограмму
        // (≈200 байт), и на 256 строка обрезалась посередине тега.
        char b[512];
        (void)snprintf(b, sizeof(b), "<button>%s%s</button>", kTabIcons[i],
                       kTabNames[i]);
        err = chunk(req, b);
    }
    if (err != ESP_OK) {
        return err;
    }
    err = chunk(req,
                "</nav>\n"
                "<div class='banner' id='banner'><span id='bannerText'></span>"
                "<button type='button' id='bannerBtn'>Проверить</button></div>\n"
                "<main>\n");
    if (err != ESP_OK) {
        return err;
    }

    const cct_config_t *cfg = config_get();

    // --- Экран 0: «Пульт» ---------------------------------------------------
    err = chunk(req, "<section class='panel on'>\n");
    if (err != ESP_OK) {
        return err;
    }
    err = chunk(req, kPultTop);
    if (err != ESP_OK) {
        return err;
    }

    // Кнопки: «Выключить», ручные сцены (pin == CCT_PIN_NONE) и последней плиткой
    // «+ Создать сцену». Сцены с пином ниже рисуются карточками: их включает
    // сигнал на входе, а теперь — и нажатие на карточку (§7.1). Настройки у любой
    // сцены открывает «⋯».
    err = chunk(req, "<div class='scenes' id='sceneBtns'>\n"
                     "<div class='scn off' data-id='0'><button type='button' class='hit' "
                     "data-id='0' id='offBtn'><b>Выключить</b>"
                     "<small>до изменения входа</small></button></div>\n");
    for (uint8_t i = 0; i < cfg->scenes.count && err == ESP_OK; ++i) {
        const cct_scene_cfg_t *s = &cfg->scenes.items[i];
        if (s->pin == CCT_PIN_NONE) {
            err = render_manual_button(req, (int)i + 1, s);
        }
    }
    if (err == ESP_OK) {
        err = chunk(req, "</div>\n<div id='pinCards'>\n");
    }
    for (uint8_t i = 0; i < cfg->scenes.count && err == ESP_OK; ++i) {
        const cct_scene_cfg_t *s = &cfg->scenes.items[i];
        if (s->pin != CCT_PIN_NONE) {
            err = render_pin_card(req, (int)i + 1, s);
        }
    }
    if (err == ESP_OK) {
        // «+ Создать сцену» — под всеми плашками сцен, а не между ручными и
        // карточками с пином: добавление относится ко всему списку. При пустом
        // списке кнопку прячет setEmpty(): там свою кнопку показывает .empty.
        err = chunk(req, "</div>\n"
                         "<button type='button' class='addsc' data-act='new'>"
                         "<span>+</span>Создать сцену</button>\n"
                         "<div class='simbadge' id='simbadge'>"
                         "<span>имитация входов · <span id='simleft'>0 с</span></span>"
                         "<button type='button' id='simstop'>Стоп</button></div>\n");
    }
    if (err != ESP_OK) {
        return err;
    }

    // Пустое состояние: пока сцен нет, включать нечего, а кнопка открывает панель
    // новой сцены.
    err = render_empty_state(req, "sceneEmpty",
                             "Сцен нет: включение — только через входы.",
                             cfg->scenes.count != 0u);
    if (err != ESP_OK) {
        return err;
    }

    // Внизу «Пульта» — свёрнутые блоки, как в прежней версии: тонкая настройка, связь, Wi-Fi.
    // Каждый блок — своя форма со своим «Применить»: один общий submit на три
    // формы отправлял бы чужие поля (пустое поле = «не менять», но лишний раз).
    err = chunk(req, "<details class='fold'><summary>" I_TUNE "Тонкая настройка" I_CHEV
                     "</summary>\n<form>\n");
    if (err == ESP_OK) {
        err = render_fields(req, cfg, 1);
    }
    if (err == ESP_OK) {
        err = chunk(req, "<div class='msg'></div>\n"
                         "<button class='go' type='submit'>Применить</button>\n</form>\n"
                         "</details>\n");
    }
    if (err == ESP_OK) {
        err = chunk(req, "<details class='fold' data-kind='link'><summary>" I_LINK
                         "Связь ESP-NOW" I_CHEV "</summary>\n");
    }
    if (err == ESP_OK) {
        err = chunk(req, kLinkPanel);
    }
    if (err == ESP_OK) {
        err = chunk(req, "<form>\n");
    }
    if (err == ESP_OK) {
        err = render_fields(req, cfg, 2);
    }
    if (err == ESP_OK) {
        err = chunk(req, "<div class='msg'></div>\n"
                         "<button class='go' type='submit'>Применить</button>\n"
                         "<button class='ghost' type='button' id='linkCheck'>"
                         "Проверить Node</button>\n</form>\n</details>\n");
    }
    if (err == ESP_OK) {
        err = chunk(req, "<details class='fold'><summary>" I_WIFI "Wi-Fi" I_CHEV
                         "</summary>\n<form>\n");
    }
    if (err == ESP_OK) {
        err = render_fields(req, cfg, 3);
    }
    if (err == ESP_OK) {
        err = chunk(req, "<div class='msg'></div>\n"
                         "<button class='go' type='submit'>Применить</button>\n"
                         "<button class='ghost' type='button' id='scan'>Найти сети</button>\n"
                         "<div id='nets' class='hint' style='margin-top:12px'></div>\n"
                         "</form>\n</details>\n</section>\n");
    }
    if (err != ESP_OK) {
        return err;
    }

    // --- 1: «Прошивка» ------------------------------------------------------
    err = chunk(req, kFirmwarePanel);
    if (err != ESP_OK) {
        return err;
    }

    // --- 2: «Сервис» — служебное, перезагрузка и схема ----------------------
    err = chunk(req, "<section class='panel'>\n<h2>Сервис</h2>\n"
                     "<div class='hint' id='sv_info'></div>\n<form>\n");
    if (err == ESP_OK) {
        err = render_fields(req, cfg, 4);
    }
    if (err == ESP_OK) {
        err = chunk(req, "<div class='msg'></div>\n"
                         "<button class='go' type='submit'>Применить</button>\n"
                         "<button class='ghost' type='button' id='reboot'>"
                         "Перезагрузить устройство</button>\n</form>\n");
    }
    if (err == ESP_OK) {
        err = chunk(req, kWiringPanel);
    }
    if (err == ESP_OK) {
        err = chunk(req, "</section>\n");
    }
    if (err != ESP_OK) {
        return err;
    }

    err = chunk(req, "</main>\n<div class='toast' id='toast'></div>\n");
    if (err != ESP_OK) {
        return err;
    }

    // Панель сцены: пустой каркас — тело строит скрипт (buildSheet). Панель лежит
    // вне <main>: она перекрывает страницу, а не прокручивается вместе с ней.
    // data-prio-max читает prioMax(): предел приоритета задаёт прошивка (§7.2).
    char sheet[768];
    (void)snprintf(sheet, sizeof(sheet),
                   "<div class='scrim' id='scrim' hidden></div>\n"
                   "<div class='sheet' id='sheet' data-prio-max='%d' role='dialog' "
                   "aria-modal='true' aria-labelledby='sheetTitle' tabindex='-1' hidden>\n"
                   "<div class='sheet-h'><b id='sheetTitle'>Сцена</b>"
                   "<button type='button' class='x' id='sheetX' aria-label='Закрыть'>✕"
                   "</button></div>\n"
                   "<div class='sheet-prev' id='sheetPrev' aria-hidden='true'></div>\n"
                   "<div class='sheet-b' id='sheetBody'></div>\n"
                   "<div class='sheet-f'>"
                   "<button class='go' type='button' id='sheetSave'>Сохранить</button>"
                   "<button class='ghost' type='button' id='sheetDel'>Удалить</button>\n"
                   "</div></div>\n",
                   (int)CCT_SCENES_PRIO_MAX);
    err = chunk(req, sheet);
    if (err != ESP_OK) {
        return err;
    }
    // Список входов для панели: <select> спрятан, скрипт берёт из него варианты.
    err = render_pin_template(req);
    if (err != ESP_OK) {
        return err;
    }
    err = chunk(req, kScript);
    if (err != ESP_OK) {
        return err;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}
