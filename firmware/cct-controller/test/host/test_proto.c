// Тесты кадра протокола: размеры, CRC, порядок проверок (§10.2, §10.3).

#include "test_util.h"

#include <stddef.h>
#include <string.h>

#include "cct_proto.h"

static void make_frame(uint8_t *buf, uint8_t dst_id, uint16_t seq)
{
    cct_hdr_t hdr = {
        .ver = CCT_PROTO_VER,
        .type = CCT_MSG_CMD,
        .src_id = CCT_ID_HUB,
        .dst_id = dst_id,
        .seq = seq,
        .boot_id = 0xDEADBEEFu,
        .uptime_ms = 1234u,
    };
    cct_cmd_t cmd = {
        .mode = 1u,
        .warm = 100u,
        .cool = 60u,
        .flags = 0u,
        .fade_ms = 300u,
        .crc16 = 0u,
    };
    CHECK_I(cct_proto_pack(buf, CCT_FRAME_LEN, &hdr, &cmd), CCT_FRAME_LEN);
}

// Пересчёт CRC у кадра PROV после правки полей в тестах: значение поля
// обнуляется, CRC считается по всем 113 байтам (§10.2), затем пишется обратно.
static void prov_fix_crc(uint8_t *buf)
{
    buf[CCT_FRAME_PROV_LEN - 2u] = 0;
    buf[CCT_FRAME_PROV_LEN - 1u] = 0;
    const uint16_t crc = cct_crc16_ccitt_false(buf, CCT_FRAME_PROV_LEN);
    buf[CCT_FRAME_PROV_LEN - 2u] = (uint8_t)(crc & 0xFFu);
    buf[CCT_FRAME_PROV_LEN - 1u] = (uint8_t)(crc >> 8);
}

// Кривые перехода в flags (§9.7): биты 1…3 — растущий канал, 4…6 —
// гасящий. Форма уезжает на Node вместе с длительностью, размер кадра тот же.
static void test_flags_curves(void)
{
    for (uint8_t up = 0; up < CCT_CURVE_COUNT; ++up) {
        for (uint8_t down = 0; down < CCT_CURVE_COUNT; ++down) {
            const uint8_t f = cct_flags_curves(up, down);
            CHECK_I(cct_flags_curve_up(f), up);
            CHECK_I(cct_flags_curve_down(f), down);
            CHECK((f & CCT_FLAG_FORCE) == 0u);  // бит FORCE не трогаем
        }
    }
    // Все пять кривых различимы на обеих позициях.
    CHECK_I(cct_flags_curves(0, 0), 0x00);
    CHECK_I(cct_flags_curves(CCT_CURVE_EASE_IN, 0), 0x08);
    CHECK_I(cct_flags_curves(0, CCT_CURVE_EASE_IN), 0x40);
    // FORCE в тех же flags не мешает разбору кривых.
    const uint8_t forced = (uint8_t)(cct_flags_curves(CCT_CURVE_COSINE, CCT_CURVE_EASE_OUT) |
                                     CCT_FLAG_FORCE);
    CHECK_I(cct_flags_curve_up(forced), CCT_CURVE_COSINE);
    CHECK_I(cct_flags_curve_down(forced), CCT_CURVE_EASE_OUT);
    CHECK((forced & CCT_FLAG_FORCE) != 0u);
}

void test_proto(void)
{
    test_flags_curves();

    // Проверочное значение CRC-16/CCITT-FALSE из стандарта: "123456789" → 0x29B1.
    const uint8_t check[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK_I(cct_crc16_ccitt_false(check, sizeof(check)), 0x29B1);
    CHECK_I(cct_crc16_ccitt_false(check, 0), 0xFFFF);  // init без данных

    // Упаковка и разбор корректного кадра.
    uint8_t frame[CCT_FRAME_LEN];
    make_frame(frame, 2u, 100u);
    cct_hdr_t hdr;
    cct_cmd_t cmd;
    CHECK_I(cct_proto_validate(frame, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_OK);
    CHECK_I(hdr.ver, CCT_PROTO_VER);
    CHECK_I(hdr.type, CCT_MSG_CMD);
    CHECK_I(hdr.src_id, CCT_ID_HUB);
    CHECK_I(hdr.dst_id, 2u);
    CHECK_I(hdr.boot_id, 0xDEADBEEFu);
    CHECK_I(hdr.uptime_ms, 1234u);
    CHECK_I(cmd.mode, 1u);
    CHECK_I(cmd.warm, 100u);
    CHECK_I(cmd.cool, 60u);
    CHECK_I(cmd.fade_ms, 300u);
    CHECK(cmd.crc16 != 0u);

    // Broadcast принимается любым id.
    uint8_t bcast[CCT_FRAME_LEN];
    make_frame(bcast, CCT_ID_BROADCAST, 1u);
    CHECK_I(cct_proto_validate(bcast, CCT_FRAME_LEN, 7u, &hdr, &cmd), CCT_PROTO_OK);

    // Чужой адрес отвергается (§10.3).
    uint8_t foreign[CCT_FRAME_LEN];
    make_frame(foreign, 3u, 1u);
    CHECK_I(cct_proto_validate(foreign, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_DST);

    // Длина кадра: 21 и 23 байта недопустимы.
    uint8_t big[CCT_FRAME_LEN + 1];
    memcpy(big, frame, CCT_FRAME_LEN);
    big[CCT_FRAME_LEN] = 0;
    CHECK_I(cct_proto_validate(frame, CCT_FRAME_LEN - 1, 2u, &hdr, &cmd), CCT_PROTO_ERR_LEN);
    CHECK_I(cct_proto_validate(big, CCT_FRAME_LEN + 1, 2u, &hdr, &cmd), CCT_PROTO_ERR_LEN);

    // Версия проверяется ДО CRC (§10.3), поэтому порча байта версии даёт ERR_VER.
    uint8_t bad[CCT_FRAME_LEN];
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[offsetof(cct_hdr_t, ver)] = 1u;
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_VER);

    // Тип: 0 и 12 недопустимы (1…11 — CMD, heartbeat, ACK, HELLO, INFO, DISCOVER,
    // BIND, BLINK, UNBIND, PROV, ANNOUNCE).
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[offsetof(cct_hdr_t, type)] = 0u;
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_TYPE);
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[offsetof(cct_hdr_t, type)] = (uint8_t)(CCT_MSG_ANNOUNCE + 1u);
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_TYPE);

    // Диапазоны (§10.3): warm=200, mode=7 (сцен максимум 6), fade_ms=10001.
    const size_t cmd_off = sizeof(cct_hdr_t);
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[cmd_off + offsetof(cct_cmd_t, warm)] = 200u;
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_RANGE);
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[cmd_off + offsetof(cct_cmd_t, mode)] = 7u;
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_RANGE);
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[cmd_off + offsetof(cct_cmd_t, fade_ms)] = 0x11u;      // 0x2711 = 10001
    bad[cmd_off + offsetof(cct_cmd_t, fade_ms) + 1] = 0x27u;
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_RANGE);

    // CRC: любое изменение байта seq при неизменной CRC-поле отвергается.
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[offsetof(cct_hdr_t, seq)] ^= 0xFFu;
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_CRC);
    memcpy(bad, frame, CCT_FRAME_LEN);
    bad[cmd_off + offsetof(cct_cmd_t, crc16)] ^= 0x01u;
    CHECK_I(cct_proto_validate(bad, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_CRC);

    // Нулевые указатели — ошибка программиста, а не эфира.
    CHECK_I(cct_proto_validate(NULL, CCT_FRAME_LEN, 2u, &hdr, &cmd), CCT_PROTO_ERR_ARG);
    CHECK_I(cct_proto_pack(NULL, CCT_FRAME_LEN, &hdr, &cmd), 0u);
    // Мало места в буфере — кадр не усекается молча.
    CHECK_I(cct_proto_pack(bad, CCT_FRAME_LEN - 1, &hdr, &cmd), 0u);

    // Порядковая арифметика (RFC 1982), §10.3.
    CHECK(!cct_proto_seq_is_newer(5u, 10u));
    CHECK(cct_proto_seq_is_newer(11u, 10u));
    CHECK(!cct_proto_seq_is_newer(10u, 10u));
    CHECK(cct_proto_seq_is_newer(0u, 0xFFFFu));              // первый пакет после ребута при seq = 0
    CHECK(cct_proto_seq_is_newer(5u, 65000u));               // переход через ноль
    CHECK(!cct_proto_seq_is_newer(0u, 0x8000u));             // разрыв 32768 — уже не «новее»

    // --- Приём на Node: дубликаты и перезагрузка отправителя (§10.3) --------
    {
        cct_proto_seq_t st;
        memset(&st, 0, sizeof(st));
        cct_hdr_t h = {
            .ver = CCT_PROTO_VER,
            .type = CCT_MSG_HEARTBEAT,
            .src_id = CCT_ID_HUB,
            .dst_id = 2u,
            .seq = 0u,
            .boot_id = 0xAAu,
            .uptime_ms = 0u,
        };
        cct_cmd_t c = {
            .mode = 1u,
            .warm = 100u,
            .cool = 60u,
            .flags = 0u,
            .fade_ms = 300u,
            .crc16 = 0u,
        };
        uint32_t skipped = 123u;

        // Первый кадр после старта приёмника: seq = 0 не считается дубликатом.
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(skipped, 0u);
        CHECK(st.have_frame);
        CHECK_I(st.last_seq, 0u);
        CHECK_I(st.boot_id, 0xAAu);

        // Повтор того же seq — дубликат: переход не перезапускается (§9.3 п.9).
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_DUP);

        // Устаревший seq — тоже дубликат.
        h.seq = 0xFFFFu;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_DUP);

        // Следующий по порядку — новый, разрыва нет.
        h.seq = 1u;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(skipped, 0u);

        // Пропуск двух кадров: 1 → 4 даёт seq_skips = 2.
        h.seq = 4u;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(skipped, 2u);
        CHECK_I(st.last_seq, 4u);

        // FORCE принимается независимо от seq (§10.3).
        h.seq = 2u;
        c.flags = CCT_FLAG_FORCE;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(skipped, 0u);
        CHECK_I(st.last_seq, 2u);

        // Перезагрузка Hub: seq снова 0, но boot_id другой — кадр принимается,
        // иначе Node игнорировал бы Hub до переполнения счётчика.
        h.boot_id = 0xBBu;
        c.flags = 0u;
        h.seq = 0u;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(st.last_seq, 0u);

        // Переход через ноль: 0xFFFE → 1 — это разрыв в 3, а не «устаревший» кадр.
        st.last_seq = 0xFFFEu;
        h.seq = 1u;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(skipped, 2u);

        // NULL-состояние — ошибка программиста, кадр не применяется.
        CHECK_I(cct_proto_accept_seq(NULL, &h, &c, &skipped), CCT_PROTO_SEQ_DUP);
        // NULL для skipped допустим (счётчик не нужен).
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, NULL), CCT_PROTO_SEQ_DUP);
    }

    // --- Первый кадр новой эпохи принимается при любом seq ------------------
    // Приёмник, перезагруженный при seq Hub ≈ 40000, не должен «ослепнуть»
    // на 4,5 часа до переполнения счётчика: точки отсчёта у него ещё нет.
    {
        cct_proto_seq_t st;
        memset(&st, 0, sizeof(st));
        cct_hdr_t h = {
            .ver = CCT_PROTO_VER,
            .type = CCT_MSG_HEARTBEAT,
            .src_id = CCT_ID_HUB,
            .dst_id = 2u,
            .seq = 0x9000u,
            .boot_id = 0x1234u,
            .uptime_ms = 0u,
        };
        cct_cmd_t c = {.mode = 1u, .warm = 100u, .cool = 60u, .flags = 0u, .fade_ms = 300u};
        uint32_t skipped = 7u;

        // Первый кадр после старта приёмника — принимается, last_seq = seq.
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(st.last_seq, 0x9000u);
        CHECK_I(skipped, 0u);  // разрыв не считается: до кадра отсчёта не было

        // Дальше — обычная порядковая арифметика.
        h.seq = 0x9001u;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        h.seq = 0x8FFFu;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_DUP);

        // Перезагрузка отправителя с «поздним» seq — тоже принимается.
        h.boot_id = 0x5678u;
        h.seq = 0xA000u;
        CHECK_I(cct_proto_accept_seq(&st, &h, &c, &skipped), CCT_PROTO_SEQ_NEW);
        CHECK_I(st.last_seq, 0xA000u);
        CHECK_I(st.boot_id, 0x5678u);
    }

    // --- MSG_INFO: Node сообщает адрес для OTA (§16.9) --------------
    // Кадр остаётся 22 байта: адрес и порт занимают те же 8 байт, что и команда.
    {
        cct_hdr_t ih = {
            .ver = CCT_PROTO_VER,
            .type = CCT_MSG_INFO,
            .src_id = 2u,
            .dst_id = CCT_ID_HUB,
            .seq = 7u,
            .boot_id = 0x55u,
            .uptime_ms = 900u,
        };
        cct_info_t info;
        memset(&info, 0, sizeof(info));
        info.ip[0] = 192u;
        info.ip[1] = 168u;
        info.ip[2] = 1u;
        info.ip[3] = 51u;
        info.port = 80u;

        uint8_t f[CCT_FRAME_LEN];
        CHECK_I(cct_proto_pack_info(f, sizeof(f), &ih, &info), CCT_FRAME_LEN);

        cct_hdr_t oh;
        cct_cmd_t payload;
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, CCT_ID_HUB, &oh, &payload), CCT_PROTO_OK);
        CHECK_I(oh.type, CCT_MSG_INFO);
        CHECK_I(oh.src_id, 2u);

        cct_info_t got;
        cct_proto_unpack_info(&payload, &got);
        CHECK_I(got.ip[0], 192u);
        CHECK_I(got.ip[1], 168u);
        CHECK_I(got.ip[2], 1u);
        CHECK_I(got.ip[3], 51u);
        CHECK_I(got.port, 80u);

        // Порт 0 — бессмысленный адрес: кадр не принимается (ERR_RANGE), иначе
        // Hub запомнил бы «устройство, к которому нельзя подключиться».
        cct_info_t no_port = info;
        no_port.port = 0u;
        uint8_t f2[CCT_FRAME_LEN];
        CHECK_I(cct_proto_pack_info(f2, sizeof(f2), &ih, &no_port), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f2, CCT_FRAME_LEN, CCT_ID_HUB, &oh, &payload),
                CCT_PROTO_ERR_RANGE);

        // 0.0.0.0 — «адрес ещё не получен» (§10.12): такой кадр
        // принимается, иначе свежий Node не смог бы сообщить о себе до привязки.
        cct_info_t no_ip;
        memset(&no_ip, 0, sizeof(no_ip));
        no_ip.port = 80u;
        CHECK_I(cct_proto_pack_info(f2, sizeof(f2), &ih, &no_ip), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f2, CCT_FRAME_LEN, CCT_ID_HUB, &oh, &payload),
                CCT_PROTO_OK);
        CHECK_I(oh.type, CCT_MSG_INFO);
        CHECK_I(payload.warm, 0u);  // тот же байт, что и ip[1] в cct_info_t

        // Чужой dst — ERR_DST, как и для команд.
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 3u, &oh, &payload), CCT_PROTO_ERR_DST);

        // Порча CRC ловится так же.
        memcpy(f2, f, CCT_FRAME_LEN);
        f2[cmd_off + offsetof(cct_info_t, crc16)] ^= 0x01u;
        CHECK_I(cct_proto_validate(f2, CCT_FRAME_LEN, CCT_ID_HUB, &oh, &payload),
                CCT_PROTO_ERR_CRC);

        // NULL-аргументы не роняют упаковку и разбор.
        CHECK_I(cct_proto_pack_info(NULL, CCT_FRAME_LEN, &ih, &info), 0u);
        CHECK_I(cct_proto_pack_info(f2, CCT_FRAME_LEN, &ih, NULL), 0u);
        cct_proto_unpack_info(NULL, &got);
        cct_proto_unpack_info(&payload, NULL);
    }

    // --- MSG_DISCOVER/MSG_BIND: несколько Hub (§10.7) -------------
    {
        cct_hdr_t dh = {
            .ver = CCT_PROTO_VER,
            .type = CCT_MSG_DISCOVER,
            .src_id = CCT_ID_HUB,
            .dst_id = CCT_ID_BROADCAST,
            .seq = 1u,
            .boot_id = 0x11u,
            .uptime_ms = 10u,
        };
        cct_cmd_t zero;
        memset(&zero, 0, sizeof(zero));
        uint8_t f[CCT_FRAME_LEN];
        CHECK_I(cct_proto_pack(f, sizeof(f), &dh, &zero), CCT_FRAME_LEN);
        cct_hdr_t oh;
        cct_cmd_t payload;
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);
        CHECK_I(oh.type, CCT_MSG_DISCOVER);

        cct_hdr_t bh = dh;
        bh.type = CCT_MSG_BIND;
        bh.dst_id = 2u;
        cct_bind_t bind;
        memset(&bind, 0, sizeof(bind));
        bind.id = 7u;
        CHECK_I(cct_proto_pack_bind(f, sizeof(f), &bh, &bind), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);
        cct_bind_t got_bind;
        cct_proto_unpack_bind(&payload, &got_bind);
        CHECK_I(got_bind.id, 7u);

        // id 0 (broadcast) и 255 недопустимы как назначенный номер.
        bind.id = 0u;
        CHECK_I(cct_proto_pack_bind(f, sizeof(f), &bh, &bind), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);

        // id 1 закреплён за Hub: Node с таким id отбрасывал бы команды
        // Hub как собственное эхо.
        bind.id = 1u;
        CHECK_I(cct_proto_pack_bind(f, sizeof(f), &bh, &bind), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);
        bind.id = 2u;
        CHECK_I(cct_proto_pack_bind(f, sizeof(f), &bh, &bind), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);

        // Граница сцен: mode = 6 допустим, 7 — нет.
        cct_hdr_t ch = dh;
        ch.type = CCT_MSG_CMD;
        ch.dst_id = 2u;
        cct_cmd_t c;
        memset(&c, 0, sizeof(c));
        c.mode = CCT_SCENES_MAX;
        CHECK_I(cct_proto_pack(f, sizeof(f), &ch, &c), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);
        c.mode = CCT_SCENES_MAX + 1u;
        CHECK_I(cct_proto_pack(f, sizeof(f), &ch, &c), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);
    }

    // --- BLINK / UNBIND / PROV: монтаж «3 Hub × 10 Node» -------
    // §10.9 — идентификация модуля миганием, §10.10 — отвязка с Hub,
    // §10.11 — передача SSID/пароля по воздуху.
    {
        cct_hdr_t mh = {
            .ver = CCT_PROTO_VER,
            .type = CCT_MSG_BLINK,
            .src_id = CCT_ID_HUB,
            .dst_id = CCT_ID_BROADCAST,  // адресат — MAC в ESP-NOW unicast
            .seq = 5u,
            .boot_id = 0x77u,
            .uptime_ms = 100u,
        };
        cct_cmd_t blink;
        memset(&blink, 0, sizeof(blink));
        blink.mode = 3u;       // три вспышки
        blink.warm = 100u;
        blink.cool = 100u;
        blink.fade_ms = 200u;  // 200 мс вкл / 200 мс выкл

        uint8_t f[CCT_FRAME_LEN];
        cct_hdr_t oh;
        cct_cmd_t payload;
        CHECK_I(cct_proto_pack(f, sizeof(f), &mh, &blink), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);
        CHECK_I(oh.type, CCT_MSG_BLINK);
        CHECK_I(payload.mode, 3u);
        CHECK_I(payload.fade_ms, 200u);

        // Границы: 0 и 11 вспышек, период больше 2000 мс — ERR_RANGE.
        cct_cmd_t bad_blink = blink;
        bad_blink.mode = 0u;
        CHECK_I(cct_proto_pack(f, sizeof(f), &mh, &bad_blink), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);
        bad_blink.mode = (uint8_t)(CCT_BLINK_COUNT_MAX + 1u);
        CHECK_I(cct_proto_pack(f, sizeof(f), &mh, &bad_blink), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);
        bad_blink = blink;
        bad_blink.fade_ms = (uint16_t)(CCT_BLINK_HALF_MS_MAX + 1u);
        CHECK_I(cct_proto_pack(f, sizeof(f), &mh, &bad_blink), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);
        // Верхняя граница проходит.
        bad_blink = blink;
        bad_blink.mode = (uint8_t)CCT_BLINK_COUNT_MAX;
        bad_blink.fade_ms = (uint16_t)CCT_BLINK_HALF_MS_MAX;
        CHECK_I(cct_proto_pack(f, sizeof(f), &mh, &bad_blink), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);

        // UNBIND: содержимое не используется, кадр всё равно валидируется.
        cct_hdr_t uh = mh;
        uh.type = CCT_MSG_UNBIND;
        cct_cmd_t zero;
        memset(&zero, 0, sizeof(zero));
        CHECK_I(cct_proto_pack(f, sizeof(f), &uh, &zero), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);
        CHECK_I(oh.type, CCT_MSG_UNBIND);

        // ANNOUNCE (§10.12): mode — канал Hub, 1…13. Кадр идёт в broadcast,
        // поэтому dst_id = 0; адрес отправителя Node узнаёт из эфира.
        cct_hdr_t ah = mh;
        ah.type = CCT_MSG_ANNOUNCE;
        cct_cmd_t ann = zero;
        ann.mode = 6u;
        CHECK_I(cct_proto_pack(f, sizeof(f), &ah, &ann), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);
        CHECK_I(oh.type, CCT_MSG_ANNOUNCE);
        CHECK_I(payload.mode, 6u);

        // Канал 0 (нет данных) и 14 (за пределами 2,4 ГГц) — ERR_RANGE.
        cct_cmd_t bad_ann = ann;
        bad_ann.mode = 0u;
        CHECK_I(cct_proto_pack(f, sizeof(f), &ah, &bad_ann), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);
        bad_ann.mode = (uint8_t)(CCT_ANNOUNCE_CH_MAX + 1u);
        CHECK_I(cct_proto_pack(f, sizeof(f), &ah, &bad_ann), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_RANGE);
        // Обе границы проходят.
        bad_ann.mode = (uint8_t)CCT_ANNOUNCE_CH_MIN;
        CHECK_I(cct_proto_pack(f, sizeof(f), &ah, &bad_ann), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);
        bad_ann.mode = (uint8_t)CCT_ANNOUNCE_CH_MAX;
        CHECK_I(cct_proto_pack(f, sizeof(f), &ah, &bad_ann), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_OK);

        // Чужой адресат — ERR_DST, как у всех кадров.
        cct_hdr_t dh = ah;
        dh.dst_id = 7u;
        CHECK_I(cct_proto_pack(f, sizeof(f), &dh, &ann), CCT_FRAME_LEN);
        CHECK_I(cct_proto_validate(f, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_DST);

        // PROV: один кадр 113 байт вместо дробления на части.
        cct_hdr_t ph = mh;
        ph.type = CCT_MSG_PROV;
        uint8_t pv[CCT_FRAME_PROV_LEN];
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), &ph, "HomeNet", "secret123"),
                CCT_FRAME_PROV_LEN);

        char ssid[CCT_PROV_SSID_MAX + 1u];
        char pass[CCT_PROV_PASS_MAX + 1u];
        CHECK_I(cct_proto_validate_prov(pv, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass), CCT_PROTO_OK);
        CHECK_I(oh.type, CCT_MSG_PROV);
        CHECK(strcmp(ssid, "HomeNet") == 0);
        CHECK(strcmp(pass, "secret123") == 0);

        // Кадры разных длин не подменяют друг друга.
        CHECK_I(cct_proto_validate_prov(f, CCT_FRAME_LEN, 2u, &oh, ssid, pass), CCT_PROTO_ERR_LEN);
        CHECK_I(cct_proto_validate(pv, CCT_FRAME_PROV_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_LEN);
        CHECK_I(cct_proto_validate_prov(pv, CCT_FRAME_PROV_LEN - 1u, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_LEN);
        // 22 байта с типом PROV: длина проверяется раньше CRC, поэтому ERR_LEN,
        // а не ERR_CRC — иначе мусор разбирался бы как команда.
        uint8_t fake[CCT_FRAME_LEN];
        memcpy(fake, f, sizeof(fake));
        fake[offsetof(cct_hdr_t, type)] = (uint8_t)CCT_MSG_PROV;
        CHECK_I(cct_proto_validate(fake, CCT_FRAME_LEN, 2u, &oh, &payload), CCT_PROTO_ERR_LEN);

        // Чужой тип в 113-байтовом кадре — ERR_TYPE.
        uint8_t prov_bad[CCT_FRAME_PROV_LEN];
        memcpy(prov_bad, pv, sizeof(prov_bad));
        prov_bad[offsetof(cct_hdr_t, type)] = (uint8_t)CCT_MSG_CMD;
        CHECK_I(cct_proto_validate_prov(prov_bad, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_TYPE);

        // Порча CRC ловится.
        memcpy(prov_bad, pv, sizeof(prov_bad));
        prov_bad[CCT_FRAME_PROV_LEN - 1u] ^= 0x01u;
        CHECK_I(cct_proto_validate_prov(prov_bad, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_CRC);

        // Чужой адресат — ERR_DST (адрес 0 — «всем»).
        memcpy(prov_bad, pv, sizeof(prov_bad));
        prov_bad[offsetof(cct_hdr_t, dst_id)] = 5u;
        prov_fix_crc(prov_bad);
        CHECK_I(cct_proto_validate_prov(prov_bad, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_DST);

        // Тот же адресат, что и у получателя, — принимается.
        CHECK_I(cct_proto_validate_prov(prov_bad, CCT_FRAME_PROV_LEN, 5u, &oh, ssid, pass),
                CCT_PROTO_OK);

        // Границы полей: ssid_len 0 и 33, pass_len 65 — ERR_RANGE (CRC верный,
        // чтобы проверялась именно граница).
        const size_t ssid_len_off = offsetof(cct_prov_t, ssid_len);
        const size_t pass_len_off = offsetof(cct_prov_t, pass_len);

        // ssid_len = 0
        memcpy(prov_bad, pv, sizeof(prov_bad));
        prov_bad[ssid_len_off] = 0u;
        prov_fix_crc(prov_bad);
        CHECK_I(cct_proto_validate_prov(prov_bad, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_RANGE);
        // ssid_len = 33
        memcpy(prov_bad, pv, sizeof(prov_bad));
        prov_bad[ssid_len_off] = (uint8_t)CCT_PROV_SSID_MAX + 1u;
        prov_fix_crc(prov_bad);
        CHECK_I(cct_proto_validate_prov(prov_bad, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_RANGE);
        // pass_len = 65
        memcpy(prov_bad, pv, sizeof(prov_bad));
        prov_bad[pass_len_off] = (uint8_t)CCT_PROV_PASS_MAX + 1u;
        prov_fix_crc(prov_bad);
        CHECK_I(cct_proto_validate_prov(prov_bad, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_RANGE);

        // Максимальные длины SSID (32) и пароля (63) проходят целиком.
        const char *ssid32 = "0123456789abcdef0123456789abcdef";   // 32
        const char *pass63 =
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde";  // 63
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), &ph, ssid32, pass63), CCT_FRAME_PROV_LEN);
        CHECK_I(cct_proto_validate_prov(pv, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass), CCT_PROTO_OK);
        CHECK(strcmp(ssid, ssid32) == 0);
        CHECK(strcmp(pass, pass63) == 0);

        // 33 символа SSID и 64 символа пароля упаковка не принимает.
        char ssid33[CCT_PROV_SSID_MAX + 2u];
        char pass64[CCT_PROV_PASS_MAX + 2u];
        memset(ssid33, 's', sizeof(ssid33) - 1u);
        ssid33[sizeof(ssid33) - 1u] = '\0';
        memset(pass64, 'p', sizeof(pass64) - 1u);
        pass64[sizeof(pass64) - 1u] = '\0';

        // Упаковка отказывает: пустой SSID, SSID из 33 символов, пароль из 64,
        // мало места, NULL-аргументы.
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), &ph, "", "secret123"), 0u);
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), &ph, ssid33, "secret123"), 0u);
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), &ph, "HomeNet", pass64), 0u);
        CHECK_I(cct_proto_pack_prov(pv, CCT_FRAME_PROV_LEN - 1u, &ph, "HomeNet", "secret123"), 0u);
        CHECK_I(cct_proto_pack_prov(NULL, sizeof(pv), &ph, "HomeNet", "secret123"), 0u);
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), NULL, "HomeNet", "secret123"), 0u);
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), &ph, NULL, "secret123"), 0u);
        CHECK_I(cct_proto_pack_prov(pv, sizeof(pv), &ph, "HomeNet", NULL), 0u);
        CHECK_I(cct_proto_validate_prov(NULL, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, pass),
                CCT_PROTO_ERR_ARG);
        CHECK_I(cct_proto_validate_prov(pv, CCT_FRAME_PROV_LEN, 2u, NULL, ssid, pass),
                CCT_PROTO_ERR_ARG);
        CHECK_I(cct_proto_validate_prov(pv, CCT_FRAME_PROV_LEN, 2u, &oh, NULL, pass),
                CCT_PROTO_ERR_ARG);
        CHECK_I(cct_proto_validate_prov(pv, CCT_FRAME_PROV_LEN, 2u, &oh, ssid, NULL),
                CCT_PROTO_ERR_ARG);
    }
}
