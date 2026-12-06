// Реализация кадра протокола (§10.2, §10.3). Чистый C, без зависимостей.

#include "cct_proto.h"

#include <string.h>

uint16_t cct_crc16_ccitt_false(const uint8_t *data, size_t len)
{
    uint16_t crc = CCT_CRC16_INIT;
    if (data == NULL) {
        return crc;
    }
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (int bit = 0; bit < 8; ++bit) {
            if ((crc & 0x8000u) != 0u) {
                crc = (uint16_t)((crc << 1) ^ CCT_CRC16_POLY);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

size_t cct_proto_pack(uint8_t *buf, size_t cap, const cct_hdr_t *hdr, const cct_cmd_t *cmd)
{
    if (buf == NULL || hdr == NULL || cmd == NULL || cap < CCT_FRAME_LEN) {
        return 0;
    }
    memcpy(buf, hdr, sizeof(cct_hdr_t));
    memcpy(buf + sizeof(cct_hdr_t), cmd, sizeof(cct_cmd_t));

    // Поле crc16 при расчёте должно быть нулевым (§10.2).
    uint8_t *crc_field = buf + sizeof(cct_hdr_t) + offsetof(cct_cmd_t, crc16);
    crc_field[0] = 0;
    crc_field[1] = 0;

    const uint16_t crc = cct_crc16_ccitt_false(buf, CCT_FRAME_LEN);
    crc_field[0] = (uint8_t)(crc & 0xFFu);
    crc_field[1] = (uint8_t)(crc >> 8);
    return CCT_FRAME_LEN;
}

size_t cct_proto_pack_info(uint8_t *buf, size_t cap, const cct_hdr_t *hdr,
                           const cct_info_t *info)
{
    if (info == NULL) {
        return 0;
    }
    // Размеры и смещение CRC совпадают (static_assert в заголовке), поэтому
    // упаковка — та же самая операция.
    cct_cmd_t payload;
    memcpy(&payload, info, sizeof(payload));
    return cct_proto_pack(buf, cap, hdr, &payload);
}

size_t cct_proto_pack_bind(uint8_t *buf, size_t cap, const cct_hdr_t *hdr,
                           const cct_bind_t *bind)
{
    if (bind == NULL) {
        return 0;
    }
    cct_cmd_t payload;
    memcpy(&payload, bind, sizeof(payload));
    return cct_proto_pack(buf, cap, hdr, &payload);
}

void cct_proto_unpack_info(const cct_cmd_t *payload, cct_info_t *out)
{
    if (payload == NULL || out == NULL) {
        return;
    }
    memcpy(out, payload, sizeof(*out));
}

void cct_proto_unpack_bind(const cct_cmd_t *payload, cct_bind_t *out)
{
    if (payload == NULL || out == NULL) {
        return;
    }
    memcpy(out, payload, sizeof(*out));
}

// --- PROV: SSID и пароль в одном кадре (§10.11) ------------------------------

size_t cct_proto_pack_prov(uint8_t *buf, size_t cap, const cct_hdr_t *hdr, const char *ssid,
                           const char *pass)
{
    if (buf == NULL || hdr == NULL || ssid == NULL || pass == NULL || cap < CCT_FRAME_PROV_LEN) {
        return 0;
    }
    const size_t ssid_len = strlen(ssid);
    const size_t pass_len = strlen(pass);
    // Пустой SSID — бессмысленный кадр (сеть не названа), слишком длинный не
    // влезает в поле. Пароль пустой допустим: открытая сеть.
    if (ssid_len == 0u || ssid_len > CCT_PROV_SSID_MAX || pass_len > CCT_PROV_PASS_MAX) {
        return 0;
    }

    cct_prov_t p;
    memset(&p, 0, sizeof(p));
    p.hdr = *hdr;
    p.ssid_len = (uint8_t)ssid_len;
    p.pass_len = (uint8_t)pass_len;
    memcpy(p.ssid, ssid, ssid_len);
    memcpy(p.pass, pass, pass_len);
    p.crc16 = 0;  // при расчёте CRC поле нулевое (§10.2)
    memcpy(buf, &p, sizeof(p));

    const uint16_t crc = cct_crc16_ccitt_false(buf, CCT_FRAME_PROV_LEN);
    buf[CCT_FRAME_PROV_LEN - 2u] = (uint8_t)(crc & 0xFFu);
    buf[CCT_FRAME_PROV_LEN - 1u] = (uint8_t)(crc >> 8);
    return CCT_FRAME_PROV_LEN;
}

cct_proto_err_t cct_proto_validate_prov(const uint8_t *buf, size_t len, uint8_t my_id,
                                        cct_hdr_t *hdr_out,
                                        char ssid_out[CCT_PROV_SSID_MAX + 1u],
                                        char pass_out[CCT_PROV_PASS_MAX + 1u])
{
    if (buf == NULL || hdr_out == NULL || ssid_out == NULL || pass_out == NULL) {
        return CCT_PROTO_ERR_ARG;
    }
    if (len != CCT_FRAME_PROV_LEN) {
        return CCT_PROTO_ERR_LEN;
    }

    cct_prov_t p;
    memcpy(&p, buf, sizeof(p));
    if (p.hdr.ver != CCT_PROTO_VER) {
        return CCT_PROTO_ERR_VER;
    }
    if (p.hdr.type != CCT_MSG_PROV) {
        return CCT_PROTO_ERR_TYPE;
    }
    if (p.ssid_len == 0u || p.ssid_len > CCT_PROV_SSID_MAX || p.pass_len > CCT_PROV_PASS_MAX) {
        return CCT_PROTO_ERR_RANGE;
    }

    uint8_t tmp[CCT_FRAME_PROV_LEN];
    memcpy(tmp, buf, sizeof(tmp));
    tmp[CCT_FRAME_PROV_LEN - 2u] = 0;
    tmp[CCT_FRAME_PROV_LEN - 1u] = 0;
    if (cct_crc16_ccitt_false(tmp, CCT_FRAME_PROV_LEN) != p.crc16) {
        return CCT_PROTO_ERR_CRC;
    }
    if (p.hdr.dst_id != CCT_ID_BROADCAST && p.hdr.dst_id != my_id) {
        return CCT_PROTO_ERR_DST;
    }

    *hdr_out = p.hdr;
    memcpy(ssid_out, p.ssid, p.ssid_len);
    ssid_out[p.ssid_len] = '\0';
    memcpy(pass_out, p.pass, p.pass_len);
    pass_out[p.pass_len] = '\0';
    return CCT_PROTO_OK;
}

cct_proto_err_t cct_proto_validate(const uint8_t *buf, size_t len, uint8_t my_id,
                                   cct_hdr_t *hdr_out, cct_cmd_t *cmd_out)
{
    if (buf == NULL || hdr_out == NULL || cmd_out == NULL) {
        return CCT_PROTO_ERR_ARG;
    }
    // Порядок проверок — строго по таблице §10.3.
    if (len != CCT_FRAME_LEN) {
        return CCT_PROTO_ERR_LEN;
    }

    cct_hdr_t hdr;
    cct_cmd_t cmd;
    memcpy(&hdr, buf, sizeof(hdr));
    memcpy(&cmd, buf + sizeof(hdr), sizeof(cmd));

    if (hdr.ver != CCT_PROTO_VER) {
        return CCT_PROTO_ERR_VER;
    }
    if (hdr.type < CCT_MSG_CMD || hdr.type > CCT_MSG_ANNOUNCE) {
        return CCT_PROTO_ERR_TYPE;
    }
    if (hdr.type == CCT_MSG_PROV) {
        // PROV — единственный кадр длиной 113 байт (§10.11). Двадцать два байта
        // с типом 10 — это не PROV, а мусор: разбирать его как cct_cmd_t нельзя.
        return CCT_PROTO_ERR_LEN;
    }
    if (hdr.type == CCT_MSG_INFO) {
        // Диапазоны mode/warm/cool/fade_ms к INFO не относятся: те же байты —
        // это адрес и порт. Порт 0 — не адрес веб-сервера.
        //
        // Адрес 0.0.0.0 допустим с (§10.12): Node без Wi-Fi ещё не
        // получил IP, но именно так он и становится виден Hub — по MAC.
        // Без этого кадра свежий модуль нельзя было ни увидеть, ни привязать, ни
        // передать ему сеть: адрес он получает уже ПОСЛЕ привязки.
        cct_info_t info;
        memcpy(&info, &cmd, sizeof(info));
        if (info.port == 0u) {
            return CCT_PROTO_ERR_RANGE;
        }
    } else if (hdr.type == CCT_MSG_BIND) {
        // Назначенный id: 2…254. 1 закреплён за Hub: Node с таким id
        // отбрасывал бы команды Hub как собственное эхо.
        if (cmd.mode < 2u || cmd.mode == 0xFFu) {
            return CCT_PROTO_ERR_RANGE;
        }
    } else if (hdr.type == CCT_MSG_BLINK) {
        // mode — число вспышек, fade_ms — половина периода (§10.9). Уровни в
        // этом кадре не используются: свет мигает белым на 100 %.
        if (cmd.mode < 1u || cmd.mode > CCT_BLINK_COUNT_MAX || cmd.fade_ms > CCT_BLINK_HALF_MS_MAX) {
            return CCT_PROTO_ERR_RANGE;
        }
    } else if (hdr.type == CCT_MSG_UNBIND) {
        // Содержимое не используется: решение принимается по типу кадра.
    } else if (hdr.type == CCT_MSG_ANNOUNCE) {
        // mode — канал, на котором Hub работает постоянно (§10.12). Кадр
        // приходит на перебираемом канале, поэтому нули здесь бессмысленны, а
        // 14 — несуществующий канал 2,4 ГГц: Node не должен туда уходить.
        if (cmd.mode < CCT_ANNOUNCE_CH_MIN || cmd.mode > CCT_ANNOUNCE_CH_MAX) {
            return CCT_PROTO_ERR_RANGE;
        }
    } else if (hdr.type != CCT_MSG_DISCOVER) {
        // CMD/heartbeat/ACK: диапазоны уровней и сцены.
        if (cmd.mode > CCT_SCENES_MAX || cmd.warm > CCT_LEVEL_PCT_MAX ||
            cmd.cool > CCT_LEVEL_PCT_MAX || cmd.fade_ms > CCT_FADE_MS_MAX) {
            return CCT_PROTO_ERR_RANGE;
        }
    }

    uint8_t tmp[CCT_FRAME_LEN];
    memcpy(tmp, buf, CCT_FRAME_LEN);
    tmp[sizeof(hdr) + offsetof(cct_cmd_t, crc16)] = 0;
    tmp[sizeof(hdr) + offsetof(cct_cmd_t, crc16) + 1] = 0;
    if (cct_crc16_ccitt_false(tmp, CCT_FRAME_LEN) != cmd.crc16) {
        return CCT_PROTO_ERR_CRC;
    }

    if (hdr.dst_id != CCT_ID_BROADCAST && hdr.dst_id != my_id) {
        return CCT_PROTO_ERR_DST;
    }

    *hdr_out = hdr;
    *cmd_out = cmd;
    return CCT_PROTO_OK;
}

// --- Последовательность кадров (§10.3) --------------------------------------

cct_proto_seq_result_t cct_proto_accept_seq(cct_proto_seq_t *st, const cct_hdr_t *hdr,
                                            const cct_cmd_t *cmd, uint32_t *skipped)
{
    if (st == NULL || hdr == NULL) {
        return CCT_PROTO_SEQ_DUP;
    }
    if (skipped != NULL) {
        *skipped = 0;
    }
    const bool force = (cmd != NULL) && ((cmd->flags & CCT_FLAG_FORCE) != 0u);

    // Первый кадр новой эпохи: приёмник только что стартовал или отправитель
    // перезагрузился (сменился boot_id). Кадр принимается безусловно.
    if (!st->have_frame || st->boot_id != hdr->boot_id) {
        st->boot_id = hdr->boot_id;
        st->have_frame = true;
        st->last_seq = hdr->seq;
        return CCT_PROTO_SEQ_NEW;
    }

    if (!force && !cct_proto_seq_is_newer(hdr->seq, st->last_seq)) {
        return CCT_PROTO_SEQ_DUP;
    }

    if (!force && skipped != NULL) {
        const uint16_t gap = (uint16_t)(hdr->seq - st->last_seq);
        *skipped = (gap > 1u) ? (uint32_t)(gap - 1u) : 0u;
    }
    st->last_seq = hdr->seq;
    return CCT_PROTO_SEQ_NEW;
}
