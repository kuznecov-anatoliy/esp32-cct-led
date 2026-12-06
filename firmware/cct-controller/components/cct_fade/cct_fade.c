// Реализация движка переходов (§9.2 — нормативный алгоритм, §9.7 — кривые).

#include "cct_fade.h"

// cos(π·k/64) в Q16, k = 0…64. Ровно 65 значений: обе крайние точки попадают в
// таблицу точно (65536 и −65536), поэтому f(0) = 0 и f(1) = 1 без погрешности.
static const int32_t kCosQ16[65] = {
    65536,  65457,  65220,  64827,  64277,  63572,  62714,  61705,  60547,  59244,  57798,
    56212,  54491,  52639,  50660,  48559,  46341,  44011,  41576,  39040,  36410,  33692,
    30893,  28020,  25080,  22078,  19024,  15924,  12785,  9616,   6424,   3216,   0,
    -3216,  -6424,  -9616,  -12785, -15924, -19024, -22078, -25080, -28020, -30893, -33692,
    -36410, -39040, -41576, -44011, -46341, -48559, -50660, -52639, -54491, -56212, -57798,
    -59244, -60547, -61705, -62714, -63572, -64277, -64827, -65220, -65457, -65536,
};

const char *fade_curve_name(uint8_t curve)
{
    switch (curve) {
    case CCT_CURVE_EASE_OUT:
        return "ease_out";
    case CCT_CURVE_SMOOTHSTEP:
        return "smoothstep";
    case CCT_CURVE_COSINE:
        return "cosine";
    case CCT_CURVE_EASE_IN:
        return "ease_in";
    case CCT_CURVE_LINEAR:
    default:
        return "linear";
    }
}

// cos(π·t) для t ∈ [0…65536] (Q16) по таблице с линейной интерполяцией.
static int32_t cos_pi_q16(uint32_t t_q16)
{
    // 65536 / 64 = 1024: старшие биты — номер узла, младшие — доля между узлами.
    uint32_t idx = t_q16 >> 10;
    if (idx >= 64u) {
        return kCosQ16[64];
    }
    const int32_t c0 = kCosQ16[idx];
    const int32_t dc = kCosQ16[idx + 1u] - c0;
    const uint32_t frac = t_q16 & 1023u;
    return c0 + (int32_t)(((int64_t)dc * (int64_t)frac) / 1024);
}

// Доля пути (Q16, 0…65536) по доле времени (Q16, 0…65536).
static uint32_t ease_q16(uint8_t curve, uint32_t t_q16)
{
    switch (curve) {
    case CCT_CURVE_EASE_IN: {  // t²
        return (uint32_t)(((uint64_t)t_q16 * t_q16) >> 16);
    }
    case CCT_CURVE_EASE_OUT: {  // 1 − (1 − t)²  =  2t − t²
        const uint32_t sq = (uint32_t)(((uint64_t)t_q16 * t_q16) >> 16);
        return 2u * t_q16 - sq;
    }
    case CCT_CURVE_SMOOTHSTEP: {  // 3t² − 2t³
        const uint32_t t2 = (uint32_t)(((uint64_t)t_q16 * t_q16) >> 16);
        const uint32_t t3 = (uint32_t)(((uint64_t)t2 * t_q16) >> 16);
        return 3u * t2 - 2u * t3;
    }
    case CCT_CURVE_COSINE: {  // (1 − cos πt) / 2
        return (uint32_t)((65536 - cos_pi_q16(t_q16)) / 2);
    }
    case CCT_CURVE_LINEAR:
    default:
        return t_q16;
    }
}

uint32_t fade_ease_us(uint8_t curve, uint32_t elapsed_us, uint32_t dur_us)
{
    if (dur_us == 0u) {
        return 0u;
    }
    if (elapsed_us >= dur_us) {
        return dur_us;
    }
    if (curve == (uint8_t)CCT_CURVE_LINEAR) {
        return elapsed_us;  // самый частый случай — без пересчёта в Q16
    }
    const uint32_t t_q16 = (uint32_t)(((uint64_t)elapsed_us << 16) / dur_us);
    const uint32_t e_q16 = ease_q16(curve, t_q16);
    const uint32_t out = (uint32_t)(((uint64_t)e_q16 * dur_us) >> 16);
    return (out > dur_us) ? dur_us : out;
}

void fade_set_target(fade_ch_t *c, int32_t tgt, uint32_t dur_us, uint8_t curve, uint32_t now_us)
{
    // От ФАКТИЧЕСКОГО значения, а не от прошлого target: иначе при смене цели
    // на середине перехода яркость скачком прыгнет на старую траекторию (§9.3 п.3).
    c->start = c->cur;
    c->target = clamp_level(tgt);
    c->t_start = now_us;
    c->t_dur = dur_us;
    c->curve = (curve < CCT_CURVE_COUNT) ? curve : (uint8_t)CCT_CURVE_LINEAR;
}

int32_t fade_update(fade_ch_t *c, uint32_t now_us)
{
    if (c->t_dur == 0) {
        c->cur = c->target;
        return c->cur;
    }
    // Защита от now_us < t_start (переполнение счётчика или вызов до старта).
    if ((int32_t)(now_us - c->t_start) < 0) {
        return c->cur;
    }
    const uint32_t elapsed = now_us - c->t_start;
    if (elapsed >= c->t_dur) {
        c->cur = c->target;
        return c->cur;
    }
    // Переполнения нет: |target-start| ≤ 1000 и t_dur ≤ 10 с → ≤ 1,0e10 в int64_t.
    const uint32_t passed = fade_ease_us(c->curve, elapsed, c->t_dur);
    const int64_t num = (int64_t)(c->target - c->start) * (int64_t)passed;
    c->cur = clamp_level(c->start + (int32_t)(num / (int64_t)c->t_dur));
    return c->cur;
}
