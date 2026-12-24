/* Pillar IV: reversible integer wavelet + heteroscedastic adaptive range coder.
 *
 * The AGM image codecs model residual scale (heteroscedasticity) and code
 * the result with a carryless range coder. AGMtMC reuses that idea for data:
 * `agm.pack` decorrelates an integer sequence with a reversible 5/3-style
 * lifting wavelet and entropy-codes the coefficients with adaptive binary
 * models whose context is the magnitude of the preceding coefficient.
 *
 * The range coder is the one the AGM V2 codec uses (versions/v2/agm-l):
 * a carryless coder with a 64-bit low register and adaptive coarse/fine
 * probability pairs. Keeping the same coder means the pillar primitive is
 * the same arithmetic the image codec already validates.
 */
#include "agmtmc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* --------------------------------------------------- carryless range coder */

/* A coarse/fine probability pair, exactly as the AGM V2 codec uses them.
 * The coarse model adapts quickly, the fine model slowly, and the two are
 * averaged; that gives fast response to a change of statistics without
 * losing stability on long runs. */
typedef struct {
    uint16_t p_fast;
    uint16_t p_slow;
} BiModel;

static void bimodel_init(BiModel *m) {
    m->p_fast = 32768;
    m->p_slow = 32768;
}

static uint32_t bimodel_p1(const BiModel *m) {
    return ((uint32_t)m->p_fast + (uint32_t)m->p_slow) >> 1;
}

static void bimodel_update(BiModel *m, int bit) {
    if (bit) {
        m->p_fast += (65535 - m->p_fast) >> 4;
        m->p_slow += (65535 - m->p_slow) >> 7;
    } else {
        m->p_fast -= m->p_fast >> 4;
        m->p_slow -= m->p_slow >> 7;
    }
}

typedef struct {
    uint64_t low;
    uint32_t range;
    uint32_t cache;
    uint64_t cache_size;
    uint8_t *buf;
    size_t pos, cap;
    int first_byte;   /* the leading byte is implicit and never stored */
    int overflow;
} RcEnc;

typedef struct {
    uint32_t range;
    uint32_t code;
    const uint8_t *buf;
    size_t pos, len;
} RcDec;

static void rc_enc_init(RcEnc *rc) {
    memset(rc, 0, sizeof(*rc));
    rc->range = 0xFFFFFFFFU;
    rc->cache_size = 1;
    rc->first_byte = 1;
}

static void rc_out(RcEnc *rc, uint8_t b) {
    if (rc->pos == rc->cap) {
        rc->cap = rc->cap ? rc->cap * 2 : 4096;
        rc->buf = agmt_xrealloc(rc->buf, rc->cap);
    }
    rc->buf[rc->pos++] = b;
}

/* Emits the pending byte and shifts the low register. The first byte the
 * encoder would produce is the implicit zero that opens every carryless
 * stream, so it is dropped; the decoder reads four bytes to fill its code
 * register and therefore starts on the first real byte. */
static void rc_shift_low(RcEnc *rc) {
    if ((uint32_t)(rc->low >> 32) != 0 || (uint32_t)rc->low < 0xFF000000U) {
        uint8_t temp = (uint8_t)rc->cache;
        uint32_t carry = (uint32_t)(rc->low >> 32);
        do {
            if (!rc->first_byte) rc_out(rc, (uint8_t)(temp + carry));
            else rc->first_byte = 0;
            temp = 0xFF;
        } while (--rc->cache_size != 0);
        rc->cache = (uint32_t)(rc->low >> 24) & 0xFFU;
    }
    rc->cache_size++;
    rc->low = (uint32_t)(rc->low << 8);
}

/* Encodes one bit with an adaptive probability pair. */
static void rc_encode_bit(RcEnc *rc, BiModel *m, int bit) {
    uint32_t p1 = bimodel_p1(m);
    uint32_t p0 = 65536U - p1;
    if (p0 < 8) p0 = 8;
    if (p0 > 65528) p0 = 65528;
    uint32_t bound = (rc->range >> 16) * p0;
    if (bit == 0) {
        rc->range = bound;
    } else {
        rc->low += bound;
        rc->range -= bound;
    }
    while (rc->range < 0x01000000U) {
        rc->range <<= 8;
        rc_shift_low(rc);
    }
    bimodel_update(m, bit);
}

static void rc_flush(RcEnc *rc) {
    for (int i = 0; i < 5; i++) rc_shift_low(rc);
}

static void rc_dec_init(RcDec *rc, const uint8_t *buf, size_t len) {
    rc->range = 0xFFFFFFFFU;
    rc->code = 0;
    rc->buf = buf;
    rc->pos = 0;
    rc->len = len;
    for (int i = 0; i < 4; i++) {
        rc->code = (rc->code << 8) | (rc->pos < rc->len ? rc->buf[rc->pos++] : 0);
    }
}

static int rc_decode_bit(RcDec *rc, BiModel *m) {
    uint32_t p1 = bimodel_p1(m);
    uint32_t p0 = 65536U - p1;
    if (p0 < 8) p0 = 8;
    if (p0 > 65528) p0 = 65528;
    uint32_t bound = (rc->range >> 16) * p0;
    int bit;
    if (rc->code < bound) {
        rc->range = bound;
        bit = 0;
    } else {
        rc->code -= bound;
        rc->range -= bound;
        bit = 1;
    }
    while (rc->range < 0x01000000U) {
        rc->range <<= 8;
        rc->code = (rc->code << 8) | (rc->pos < rc->len ? rc->buf[rc->pos++] : 0);
    }
    bimodel_update(m, bit);
    return bit;
}

/* ------------------------------------------- reversible integer wavelet */

/* One level of a reversible 5/3-style lifting transform.
 *
 * The odd samples are predicted from their even neighbours, then the even
 * samples are corrected from the odd ones. Both steps use exact integer
 * arithmetic, so the transform is bit-exact reversible: the decoder can
 * undo the update and then the prediction and recover the input exactly.
 *
 * On the way forward the signal is interleaved (even samples first) and on
 * the way back it is split (low coefficients first, then detail). The split
 * layout is what lets the next level work on the low half alone. */
static void dwt_level_fwd(int64_t *s, size_t len, int64_t *tmp) {
    size_t m = len / 2;
    for (size_t i = 0; i < m; i++) {
        tmp[i] = s[2 * i];
        tmp[m + i] = s[2 * i + 1];
    }
    /* Predict the odd samples from the even ones (symmetric extension). */
    for (size_t i = 0; i < m; i++) {
        int64_t a = (i == 0) ? tmp[0] : tmp[i - 1];
        int64_t b = (i + 1 < m) ? tmp[i + 1] : tmp[m - 1];
        tmp[m + i] -= (a + b) >> 1;
    }
    /* Correct the even samples from the odd ones. */
    for (size_t i = 0; i < m; i++) {
        int64_t a = (i == 0) ? tmp[m] : tmp[m + i - 1];
        int64_t b = (i + 1 < m) ? tmp[m + i + 1] : tmp[2 * m - 1];
        tmp[i] += (a + b) >> 2;
    }
    for (size_t i = 0; i < m; i++) {
        s[i] = tmp[i];
        s[m + i] = tmp[m + i];
    }
}

static void dwt_level_inv(int64_t *s, size_t len, int64_t *tmp) {
    size_t m = len / 2;
    for (size_t i = 0; i < m; i++) {
        tmp[i] = s[i];
        tmp[m + i] = s[m + i];
    }
    /* Undo the even-sample correction first: the prediction step needs the
     * original even values. */
    for (size_t i = 0; i < m; i++) {
        int64_t a = (i == 0) ? tmp[m] : tmp[m + i - 1];
        int64_t b = (i + 1 < m) ? tmp[m + i + 1] : tmp[2 * m - 1];
        tmp[i] -= (a + b) >> 2;
    }
    /* Undo the prediction. */
    for (size_t i = 0; i < m; i++) {
        int64_t a = (i == 0) ? tmp[0] : tmp[i - 1];
        int64_t b = (i + 1 < m) ? tmp[i + 1] : tmp[m - 1];
        tmp[m + i] += (a + b) >> 1;
    }
    for (size_t i = 0; i < m; i++) {
        s[2 * i] = tmp[i];
        s[2 * i + 1] = tmp[m + i];
    }
}

/* Number of decomposition levels usable for a signal of `n` samples. */
static int wavelet_levels(size_t n) {
    int levels = 0;
    size_t len = n;
    while (levels < 8 && len >= 4 && (len % 2) == 0) {
        levels++;
        len /= 2;
    }
    return levels;
}

static void wavelet_fwd(int64_t *s, size_t n, int levels, int64_t *tmp) {
    for (int l = 0; l < levels; l++) {
        size_t len = n >> l;
        if (len < 4 || (len % 2) != 0) break;
        dwt_level_fwd(s, len, tmp);
    }
}

static void wavelet_inv(int64_t *s, size_t n, int levels, int64_t *tmp) {
    for (int l = levels - 1; l >= 0; l--) {
        size_t len = n >> l;
        if (len < 4 || (len % 2) != 0) continue;
        dwt_level_inv(s, len, tmp);
    }
}

/* ------------------------------------------------------------- coefficient coding */

/* Number of significant bits of a value, 0 for zero. */
static int class_of(int64_t v) {
    uint64_t u = v < 0 ? (uint64_t)(0u - (uint64_t)v) : (uint64_t)v;
    int c = 0;
    while (u) { c++; u >>= 1; }
    return c;
}

/* Adaptive models for the coefficient stream.
 *
 * The context is the class of the previous coefficient: a coefficient that
 * follows a large one is likely to be large too, which is the
 * heteroscedastic assumption the AGM codecs are built on. */
#define WAVE_MAX_CLASS 64

typedef struct {
    BiModel class_prob[2][WAVE_MAX_CLASS + 1];
    BiModel sign_prob[2];
    BiModel bit_prob[2][WAVE_MAX_CLASS + 1][WAVE_MAX_CLASS];
} CoefModels;

static void models_init(CoefModels *m) {
    for (int i = 0; i < 2; i++) {
        for (int c = 0; c <= WAVE_MAX_CLASS; c++) {
            bimodel_init(&m->class_prob[i][c]);
            for (int b = 0; b < WAVE_MAX_CLASS; b++) bimodel_init(&m->bit_prob[i][c][b]);
        }
        bimodel_init(&m->sign_prob[i]);
    }
}

size_t agm_wave_packed_size(size_t n) { return n * 8 + 64; }

/* The container is a small header followed by the range-coded coefficients.
 * The header holds a magic, the sample count and the number of wavelet
 * levels, so a reader can size its buffers before touching the payload. */
#define WAVE_HEADER 13

AgmValue agm_wave_pack_i64(const int64_t *vals, size_t n, size_t *out_len) {
    int levels = wavelet_levels(n);

    int64_t *buf = agmt_xmalloc(sizeof(int64_t) * (n ? n : 1));
    int64_t *tmp = agmt_xmalloc(sizeof(int64_t) * (n ? n : 1));
    memcpy(buf, vals, sizeof(int64_t) * n);
    wavelet_fwd(buf, n, levels, tmp);

    RcEnc e;
    rc_enc_init(&e);
    CoefModels *models = agmt_xmalloc(sizeof(CoefModels));
    models_init(models);

    int prev_class = 0;
    for (size_t i = 0; i < n; i++) {
        int64_t v = buf[i];
        int c = class_of(v);
        int ctx = (prev_class > 3) ? 1 : 0;
        /* Unary class code: `c` ones followed by a stop bit. */
        for (int k = 0; k < c; k++) rc_encode_bit(&e, &models->class_prob[ctx][k], 1);
        rc_encode_bit(&e, &models->class_prob[ctx][c], 0);
        if (c > 0) {
            uint64_t u = v < 0 ? (uint64_t)(0u - (uint64_t)v) : (uint64_t)v;
            rc_encode_bit(&e, &models->sign_prob[ctx], v < 0 ? 1 : 0);
            for (int b = c - 2; b >= 0; b--) {
                int bit = (int)((u >> b) & 1u);
                rc_encode_bit(&e, &models->bit_prob[ctx][c][b], bit);
            }
        }
        prev_class = c;
    }
    rc_flush(&e);

    uint8_t header[WAVE_HEADER];
    memcpy(header, "AGWP", 4);
    for (int i = 0; i < 8; i++) header[4 + i] = (uint8_t)((n >> (8 * i)) & 0xFF);
    header[12] = (uint8_t)levels;

    size_t total = WAVE_HEADER + e.pos;
    char *out = agmt_xmalloc(total);
    memcpy(out, header, WAVE_HEADER);
    if (e.pos) memcpy(out + WAVE_HEADER, e.buf, e.pos);

    free(e.buf);
    free(models);
    free(tmp);
    free(buf);
    if (out_len) *out_len = total;
    AgmValue v = agm_bytes(out, total);
    free(out);
    return v;
}

AgmValue agm_wave_unpack_i64(const char *data, size_t len, size_t n) {
    if (len < WAVE_HEADER || memcmp(data, "AGWP", 4) != 0) return agm_nil();
    size_t count = 0;
    for (int i = 0; i < 8; i++) count |= (size_t)(uint8_t)data[4 + i] << (8 * i);
    int levels = (uint8_t)data[12];
    if (count != n) return agm_nil();

    int64_t *buf = agmt_xmalloc(sizeof(int64_t) * (n ? n : 1));
    int64_t *tmp = agmt_xmalloc(sizeof(int64_t) * (n ? n : 1));
    RcDec d;
    rc_dec_init(&d, (const uint8_t *)data + WAVE_HEADER, len - WAVE_HEADER);

    CoefModels *models = agmt_xmalloc(sizeof(CoefModels));
    models_init(models);

    int prev_class = 0;
    for (size_t i = 0; i < n; i++) {
        int c = 0;
        int ctx = (prev_class > 3) ? 1 : 0;
        while (c < WAVE_MAX_CLASS && rc_decode_bit(&d, &models->class_prob[ctx][c])) c++;
        int64_t v = 0;
        if (c > 0) {
            int neg = rc_decode_bit(&d, &models->sign_prob[ctx]);
            uint64_t u = 1;
            for (int b = c - 2; b >= 0; b--) {
                u = (u << 1) | (uint64_t)rc_decode_bit(&d, &models->bit_prob[ctx][c][b]);
            }
            v = neg ? (int64_t)(0u - u) : (int64_t)u;
        }
        buf[i] = v;
        prev_class = c;
    }
    wavelet_inv(buf, n, levels, tmp);
    AgmValue out = agm_list();
    for (size_t i = 0; i < n; i++) agm_list_append(out, agm_int(buf[i]));
    free(models);
    free(tmp);
    free(buf);
    return out;
}
