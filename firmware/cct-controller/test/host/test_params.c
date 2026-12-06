// Тесты конфигурации (§12): умолчания, таблица параметров, клампинг,
// связанные значения и список сцен.

#include "test_util.h"

#include "cct_params.h"
#include "cct_scenes.h"

static void test_defaults(void)
{
    cct_config_t cfg;
    params_defaults(&cfg, CCT_ROLE_HUB);

    // Список сцен пуст: после обновления сцены создаются заново.
    CHECK_I(cfg.scenes.count, 0);
    CHECK_I(cfg.fade.in_ms, 300);
    CHECK_I(cfg.fade.shift_ms, 1000);
    // Время зажигания новой сцены: 1 с и в пределах общего диапазона.
    CHECK_I(CCT_SCENE_FADE_IN_DEFAULT_MS, 1000);
    CHECK(CCT_SCENE_FADE_IN_DEFAULT_MS <= CCT_FADE_MS_MAX);
    CHECK_I(cfg.input_window_ms, 100);
    CHECK_I(cfg.in_density_pct, 25);
    CHECK_I(cfg.input_confirm_ms, 60);
    CHECK_I(cfg.heartbeat_interval_ms, 500);
    CHECK_I(cfg.connection_timeout_ms, 3000);
    CHECK_I(cfg.node_fallback_ms, 30000);
    CHECK_I(cfg.espnow_ch, 1);
    CHECK_I(cfg.pwm_frequency, 5000);
    CHECK_I(cfg.pwm_resolution, 12);
    CHECK_I(cfg.gamma_on, 1);
    CHECK(cfg.wifi_ssid[0] == '\0');
    CHECK(cfg.wifi_password[0] == '\0');
    CHECK_I(cfg.ps_mode, 0);
    CHECK_I(cfg.ip_mode, 0);
    CHECK_I(cfg.ap_enable, 1);
    CHECK_I(cfg.ap_timeout_s, 600);
    CHECK_I(cfg.ota_enable, 1);
    CHECK_I(cfg.device_role, CCT_ROLE_HUB);
    CHECK_I(cfg.device_id, 1);
    CHECK_I(cfg.log_level, 3);
    CHECK_I(cfg.config_version, CCT_CONFIG_VERSION);
    CHECK_I(CCT_CONFIG_VERSION, 3);

    params_defaults(&cfg, CCT_ROLE_NODE);
    CHECK_I(cfg.device_role, CCT_ROLE_NODE);
    CHECK_I(cfg.device_id, 2);
    CHECK_I(cfg.ap_enable, 0);
}

static void test_table(void)
{
    size_t count = 0;
    const cct_param_t *params = params_all(&count);
    CHECK(params != NULL);
    CHECK_I(count, 28);
    CHECK(params_check_keys() == NULL);

    for (size_t i = 0; i < count; ++i) {
        CHECK(params[i].min <= params[i].max);
        CHECK(params[i].name[0] != '\0');
        CHECK(params[i].key[0] != '\0');
        CHECK(params_find(params[i].name) == &params[i]);
    }

    // Параметров сцен и старой адресации Node больше нет: ими управляет API сцен.
    CHECK(params_find("white_warm") == NULL);
    CHECK(params_find("in1_name") == NULL);
    CHECK(params_find("in1_hold_ms") == NULL);
    CHECK(params_find("in_pol") == NULL);
    CHECK(params_find("node_count") == NULL);
    CHECK(params_find("node1_mac") == NULL);

    CHECK(params_find("fade_in_ms") != NULL);
    CHECK(params_find("input_window_ms") != NULL);
    CHECK(params_find("node_fallback_ms") != NULL);
    CHECK(params_find("ip_addr") != NULL);
    CHECK(params_find("ota_password") != NULL);
    CHECK(params_find("config_version") != NULL);

    // Имя параметра и ключ NVS — разные поля: config_set() ищет по имени.
    // Ключ «wifi_pass» именем не является, и обращение по нему молча ничего не
    // сохраняло (Node терял сеть после перезагрузки, reason=210).
    CHECK(params_find("wifi_password") != NULL);
    CHECK(params_find("espnow_ch") != NULL);
    CHECK(strcmp(params_find("wifi_password")->key, "wifi_pass") == 0);
    CHECK(params_find("wifi_pass") == NULL);

    // 1.11: роли переименованы, и вместе с ними — два ключа NVS. Новые ключи
    // отличаются от старых, старые остаются известны как legacy: по ним
    // значение читается один раз при первом старте (§12.1 п.5).
    CHECK(params_find("hub_mac") != NULL);
    CHECK(strcmp(params_find("hub_mac")->key, "hub_mac") == 0);
    CHECK(strcmp(params_legacy_key("hub_mac"), "master_mac") == 0);
    CHECK(params_find("node_fallback_ms") != NULL);
    CHECK(strcmp(params_find("node_fallback_ms")->key, "nod_fb_ms") == 0);
    CHECK(strcmp(params_legacy_key("node_fallback_ms"), "slv_fb_ms") == 0);
    CHECK(strlen(params_legacy_key("hub_mac")) <= CCT_NVS_KEY_MAX);
    CHECK(strlen(params_legacy_key("node_fallback_ms")) <= CCT_NVS_KEY_MAX);

    // Остальные ключи не переименовывались: миграция им не нужна.
    CHECK(params_legacy_key("wifi_ssid") == NULL);
    CHECK(params_legacy_key("device_id") == NULL);
    CHECK(params_legacy_key("no_such_param") == NULL);
    CHECK(params_legacy_key(NULL) == NULL);
}

static void test_set_and_clamp(void)
{
    cct_config_t cfg;
    params_defaults(&cfg, CCT_ROLE_HUB);

    const cct_param_t *p = params_find("input_window_ms");
    CHECK(p != NULL);
    CHECK_I(params_set(p, "39", &cfg), CCT_PARAM_OK);
    CHECK_I(cfg.input_window_ms, 40);  // чётное и не ниже минимума
    CHECK_I(params_set(p, "501", &cfg), CCT_PARAM_OK);
    CHECK_I(cfg.input_window_ms, 500);
    CHECK_I(params_set(p, "abc", &cfg), CCT_PARAM_ERR_VALUE);
    CHECK_I(params_set(p, "-20", &cfg), CCT_PARAM_ERR_VALUE);

    p = params_find("pwm_resolution");
    CHECK_I(params_set(p, "25", &cfg), CCT_PARAM_OK);
    CHECK_I(cfg.pwm_resolution, 20);
    CHECK_I(params_set(p, "7", &cfg), CCT_PARAM_OK);
    CHECK_I(cfg.pwm_resolution, 8);

    p = params_find("device_id");
    CHECK_I(params_set(p, "0", &cfg), CCT_PARAM_OK);
    CHECK_I(cfg.device_id, 1);
    CHECK_I(params_set(p, "255", &cfg), CCT_PARAM_OK);
    CHECK_I(cfg.device_id, 254);

    p = params_find("wifi_ssid");
    CHECK_I(params_set(p, "home", &cfg), CCT_PARAM_OK);
    CHECK(strcmp(cfg.wifi_ssid, "home") == 0);
    char long_ssid[64];
    memset(long_ssid, 'a', sizeof(long_ssid));
    long_ssid[63] = '\0';
    CHECK_I(params_set(p, long_ssid, &cfg), CCT_PARAM_ERR_VALUE);

    // Секрет печатается маской, но длина сохраняется.
    p = params_find("ota_password");
    CHECK_I(params_set(p, "secret", &cfg), CCT_PARAM_OK);
    char buf[32];
    CHECK(strcmp(params_get(p, &cfg, buf, sizeof(buf)), "***") == 0);
    // длина секрета доступна отдельно — по ней строится placeholder.
    CHECK_I(params_str_len(p, &cfg), 6);
    CHECK_I(params_str_len(params_find("device_id"), &cfg), 0);

    // MAC-хелперы остались для протокола/привязки.
    uint8_t mac[6];
    CHECK(params_parse_mac("aa:bb:cc:dd:ee:02", mac));
    CHECK_I(mac[0], 0xaa);
    CHECK_I(mac[5], 0x02);
    CHECK(!params_parse_mac("aa:bb:cc:dd:ee", mac));
    params_format_mac(mac, buf, sizeof(buf));
    CHECK(strcmp(buf, "aa:bb:cc:dd:ee:02") == 0);
}

static void test_validate(void)
{
    cct_config_t cfg;
    params_defaults(&cfg, CCT_ROLE_HUB);

    // heartbeat → минимальный таймаут связи.
    cfg.heartbeat_interval_ms = 5000;
    cfg.connection_timeout_ms = 500;
    CHECK_I(params_validate(&cfg, NULL, NULL), 1);
    CHECK_I(cfg.connection_timeout_ms, 10000);

    // Постоянный адрес: ошибка возвращает на DHCP.
    cfg.ip_mode = 1;
    (void)snprintf(cfg.ip_addr, sizeof(cfg.ip_addr), "192.168.1.999");
    CHECK(params_validate(&cfg, NULL, NULL) > 0);
    CHECK_I(cfg.ip_mode, 0);

    cfg.ip_mode = 1;
    (void)snprintf(cfg.ip_addr, sizeof(cfg.ip_addr), "192.168.1.50");
    cfg.ip_mask[0] = '\0';
    (void)params_validate(&cfg, NULL, NULL);
    CHECK_I(cfg.ip_mode, 1);
    CHECK(strcmp(cfg.ip_mask, "255.255.255.0") == 0);

    // Строка без терминатора исправляется.
    memset(cfg.wifi_ssid, 'A', sizeof(cfg.wifi_ssid));
    CHECK(params_validate(&cfg, NULL, NULL) > 0);
    CHECK_I(cfg.wifi_ssid[sizeof(cfg.wifi_ssid) - 1], '\0');

    // Node не может иметь id 1 (он принадлежит Hub).
    cfg.device_role = CCT_ROLE_NODE;
    cfg.device_id = 1u;
    CHECK(params_validate(&cfg, NULL, NULL) > 0);
    CHECK_I(cfg.device_id, 2);
}

static void test_scenes(void)
{
    cct_scenes_t s;
    memset(&s, 0, sizeof(s));

    cct_scene_cfg_t sc;
    memset(&sc, 0, sizeof(sc));
    (void)snprintf(sc.name, sizeof(sc.name), "White");
    sc.warm = 100;
    sc.cool = 60;
    sc.priority = 10;
    sc.pin = 16;
    sc.pin_low = 1;
    CHECK_I(scenes_add(&s, &sc), 1);
    CHECK_I(s.count, 1);

    // Второй пин — другой; дубликаты пина и приоритета исправляются.
    (void)snprintf(sc.name, sizeof(sc.name), "Warm");
    sc.priority = 9;
    sc.pin = 0;
    CHECK_I(scenes_add(&s, &sc), 2);
    CHECK_I(s.count, 2);
    CHECK_I(s.items[0].priority, 10);
    CHECK_I(s.items[1].priority, 9);

    (void)snprintf(sc.name, sizeof(sc.name), "Dup");
    sc.priority = 9;
    sc.pin = 16;
    CHECK_I(scenes_add(&s, &sc), 3);
    CHECK_I(s.count, 3);
    CHECK_I(s.items[2].pin, CCT_PIN_NONE);
    CHECK_I(s.items[2].priority, 1);

    // ручная защёлка хранится приоритетом. Добавление сцены со средним
    // приоритетом сдвигает индексы, но не приоритет: именно по нему input_task
    // находит ту же сцену, а не соседнюю.
    CHECK_I(scenes_by_prio(&s, 10), 1);
    CHECK_I(scenes_by_prio(&s, 9), 2);
    CHECK_I(scenes_by_prio(&s, 1), 3);
    CHECK_I(scenes_by_prio(&s, 7), 0);

    (void)snprintf(sc.name, sizeof(sc.name), "Mid");
    sc.priority = 5;
    sc.pin = CCT_PIN_NONE;
    CHECK_I(scenes_add(&s, &sc), 3);  // 10, 9, 5, 1
    CHECK_I(scenes_by_prio(&s, 1), 4);
    CHECK(strcmp(s.items[scenes_by_prio(&s, 1) - 1].name, "Dup") == 0);
}

static void test_scenes_validate(void)
{
    cct_scenes_t s;
    memset(&s, 0, sizeof(s));
    s.count = 6;
    for (int i = 0; i < 6; ++i) {
        s.items[i].warm = 200;
        s.items[i].cool = 200;
        s.items[i].priority = 3;  // все одинаковые
        s.items[i].pin = (i < 3) ? 16 : 0;
        s.items[i].pin_low = 7;
        memset(s.items[i].name, 'B', sizeof(s.items[i].name));
        s.items[i].hold_ms = 1000000;
        s.items[i].fade_out_ms = 20000;
        s.items[i].fade_in_ms = 20000;
        s.items[i].curve_in = 9;   // вне списка кривых
        s.items[i].curve_out = 200;
    }
    CHECK(scenes_validate(&s) > 0);
    CHECK_I(s.items[0].warm, 100);
    CHECK_I(s.items[0].cool, 100);
    CHECK_I(s.items[0].hold_ms, CCT_HOLD_MS_MAX);
    CHECK_I(s.items[0].fade_out_ms, CCT_FADE_MS_MAX);
    CHECK_I(s.items[0].fade_in_ms, CCT_FADE_MS_MAX);
    CHECK_I(s.items[0].curve_in, CCT_CURVE_LINEAR);
    CHECK_I(s.items[0].curve_out, CCT_CURVE_LINEAR);
    CHECK_I(s.items[0].pin_low, 1);
    CHECK_I(s.items[0].name[CCT_SCENE_NAME_LEN - 1], '\0');

    // Приоритеты уникальны, пины не повторяются.
    for (int i = 0; i < 6; ++i) {
        for (int j = i + 1; j < 6; ++j) {
            CHECK(s.items[i].priority != s.items[j].priority);
        }
    }
    const int p1 = s.items[0].pin;
    const int p2 = s.items[1].pin;
    CHECK(p1 != p2);

    // Пин вне списка превращается в «без пина».
    s.items[0].pin = 99;
    CHECK(scenes_validate(&s) > 0);
    CHECK_I(s.items[0].pin, CCT_PIN_NONE);

    // Границы списка: сортировка и удаление.
    scenes_sort(&s);
    for (int i = 1; i < 6; ++i) {
        CHECK(s.items[i - 1].priority >= s.items[i].priority);
    }
    CHECK(scenes_del(&s, 1));
    CHECK_I(s.count, 5);
    CHECK(!scenes_del(&s, 9));
}

static void test_config_core(void)
{
    cct_config_t cfg;
    params_defaults(&cfg, CCT_ROLE_HUB);

    // Сцены: добавление в конфиг через валидацию.
    cct_scene_cfg_t sc;
    memset(&sc, 0, sizeof(sc));
    (void)snprintf(sc.name, sizeof(sc.name), "Test");
    sc.warm = 10;
    sc.cool = 20;
    sc.priority = 5;
    sc.pin = 17;
    sc.fade_out_ms = 1500;
    sc.pin_low = 1;
    CHECK_I(scenes_add(&cfg.scenes, &sc), 1);
    CHECK_I(params_validate(&cfg, NULL, NULL), 0);
    CHECK_I(cfg.scenes.count, 1);
    CHECK_I(cfg.scenes.items[0].pin, 17);
}

static void test_scenes_pins(void)
{
    // Переназначение пина с подтверждением (§7.2): пин не «занят
    // навсегда», а переносится, прежняя сцена остаётся без входа.
    cct_scenes_t s;
    memset(&s, 0, sizeof(s));

    cct_scene_cfg_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.warm = 100;
    sc.cool = 50;
    sc.pin_low = 1;

    (void)snprintf(sc.name, sizeof(sc.name), "White");
    sc.priority = 10;
    sc.pin = 16;
    CHECK_I(scenes_add(&s, &sc), 1);
    (void)snprintf(sc.name, sizeof(sc.name), "Warm");
    sc.priority = 9;
    sc.pin = 0;
    CHECK_I(scenes_add(&s, &sc), 2);
    CHECK_I(scenes_by_pin(&s, 0), 2);

    // Сцена 1 забирает GPIO0 у сцены 2: та остаётся «только с пульта».
    CHECK_I(scenes_take_pin(&s, 1, 0), 2);
    CHECK_I(s.items[0].pin, 0);
    CHECK_I(s.items[1].pin, CCT_PIN_NONE);
    CHECK_I(scenes_by_pin(&s, 0), 1);
    CHECK_I(scenes_by_pin(&s, CCT_PIN_NONE), 0);  // «без пина» владельца не имеет

    // Свободный пин: никто не теряет.
    CHECK_I(scenes_take_pin(&s, 2, 17), 0);
    CHECK_I(s.items[1].pin, 17);

    // Свой же пин: не освобождается и потерей не считается.
    CHECK_I(scenes_take_pin(&s, 2, 17), 0);
    CHECK_I(s.items[1].pin, 17);

    // Аргументы вне диапазона — без изменений.
    CHECK_I(scenes_take_pin(&s, 9, 16), 0);
    CHECK_I(scenes_take_pin(&s, 0, 16), 0);
    CHECK_I(scenes_take_pin(NULL, 1, 16), 0);
    CHECK_I(s.items[0].pin, 0);

    // Освобождение пина как отдельная операция: номер владелицы известен.
    CHECK_I(scenes_release_pin(&s, 0), 1);
    CHECK_I(s.items[0].pin, CCT_PIN_NONE);
    CHECK_I(scenes_release_pin(&s, 0), 0);            // уже свободен
    CHECK_I(scenes_release_pin(&s, CCT_PIN_NONE), 0);  // «без пина» не освобождают
    CHECK_I(scenes_release_pin(NULL, 16), 0);

    // Перенос на занятый пин не оставляет дубликатов.
    (void)scenes_take_pin(&s, 2, 16);
    CHECK_I(s.items[1].pin, 16);
    CHECK_I(scenes_by_pin(&s, 16), 2);
    CHECK(scenes_pin_free(&s, 16, 2));
    // «Без пина» — не пин: он свободен всегда.
    CHECK(scenes_pin_free(&s, CCT_PIN_NONE, 0));
}

static void test_scenes_no_pin(void)
{
    // Сцен без пина может быть больше одной. «Без входа» не занимает
    // пин, не считается владельцем и не «исправляется» валидацией (§7.2).
    cct_scenes_t s;
    memset(&s, 0, sizeof(s));
    CHECK(scenes_pin_free(&s, CCT_PIN_NONE, 0));

    cct_scene_cfg_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.warm = 10;
    sc.cool = 20;
    sc.pin_low = 1;
    sc.pin = CCT_PIN_NONE;
    sc.fade_in_ms = 300;

    static const char *const names[6] = {"Film", "Night", "Reading", "Dim", "Sleep", "Extra"};
    for (int i = 0; i < 3; ++i) {
        (void)snprintf(sc.name, sizeof(sc.name), "%s", names[i]);
        sc.priority = (uint8_t)(6 - i);
        CHECK_I(scenes_add(&s, &sc), i + 1);
    }
    CHECK_I(s.count, 3);
    for (int i = 0; i < 3; ++i) {
        CHECK_I(s.items[i].pin, CCT_PIN_NONE);
    }
    CHECK_I(scenes_by_pin(&s, CCT_PIN_NONE), 0);
    CHECK_I(scenes_validate(&s), 0);  // повтор -1 не считается ошибкой
    CHECK_I(s.count, 3);

    // Место кончается только по общему лимиту: шесть слотов на всё.
    for (int i = 0; i < 3; ++i) {
        (void)snprintf(sc.name, sizeof(sc.name), "%s", names[3 + i]);
        sc.priority = (uint8_t)(3 - i);
        CHECK_I(scenes_add(&s, &sc), 4 + i);
    }
    CHECK_I(s.count, CCT_SCENES_MAX);
    sc.priority = 9;
    CHECK_I(scenes_add(&s, &sc), 0);
}

void test_params(void)
{
    test_defaults();
    test_table();
    test_set_and_clamp();
    test_validate();
    test_scenes();
    test_scenes_validate();
    test_scenes_pins();
    test_scenes_no_pin();
    test_config_core();
}
