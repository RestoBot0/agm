#include "agm_codec.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

/* =========================================================================
 * 64-bit Carryless Binary Range Coder with Hierarchical Context Mixing
 * ========================================================================= */
typedef struct {
    uint16_t p_fast;
    uint16_t p_slow;
} BiModel;

static inline void bimodel_init(BiModel *m) {
    m->p_fast = 32768;
    m->p_slow = 32768;
}

static inline uint32_t bimodel_p1(const BiModel *m) {
    return ((uint32_t)m->p_fast + (uint32_t)m->p_slow) >> 1;
}

static inline void bimodel_update(BiModel *m, int bit) {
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
    size_t pos;
    size_t cap;
    int first_byte;
    int overflow;
} RangeEnc;

static void rc_enc_init(RangeEnc *rc, uint8_t *buf, size_t cap) {
    rc->low = 0;
    rc->range = 0xFFFFFFFFU;
    rc->cache = 0;
    rc->cache_size = 1;
    rc->buf = buf;
    rc->pos = 0;
    rc->cap = cap;
    rc->first_byte = 1;
    rc->overflow = 0;
}

static inline void rc_enc_shift_low(RangeEnc *rc) {
    if ((uint32_t)(rc->low >> 32) != 0 || (uint32_t)rc->low < 0xFF000000U) {
        uint8_t temp = (uint8_t)rc->cache;
        uint32_t carry = (uint32_t)(rc->low >> 32);
        do {
            if (!rc->first_byte) {
                if (rc->pos < rc->cap) {
                    rc->buf[rc->pos++] = (uint8_t)(temp + carry);
                } else {
                    rc->overflow = 1;
                }
            } else {
                rc->first_byte = 0;
            }
            temp = 0xFF;
        } while (--rc->cache_size != 0);
        rc->cache = (uint32_t)(rc->low >> 24) & 0xFFU;
    }
    rc->cache_size++;
    rc->low = (uint32_t)(rc->low << 8);
}

/* Encode bit using a Mixed Coarse + Fine BiModel pair */
static inline void rc_enc_bit2(RangeEnc *rc, BiModel *mc, BiModel *mf, int bit) {
    uint32_t p1 = (bimodel_p1(mc) + bimodel_p1(mf)) >> 1;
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
        rc_enc_shift_low(rc);
    }
    bimodel_update(mc, bit);
    bimodel_update(mf, bit);
}

static size_t rc_enc_finish(RangeEnc *rc) {
    for (int i = 0; i < 5; i++) {
        rc_enc_shift_low(rc);
    }
    return rc->pos;
}

typedef struct {
    uint32_t range;
    uint32_t code;
    const uint8_t *buf;
    size_t pos;
    size_t len;
    int truncated;
} RangeDec;

static inline uint8_t rc_dec_read_byte(RangeDec *rc) {
    if (rc->pos < rc->len) return rc->buf[rc->pos++];
    rc->truncated = 1;
    return 0;
}

static void rc_dec_init(RangeDec *rc, const uint8_t *buf, size_t len) {
    rc->range = 0xFFFFFFFFU;
    rc->code = 0;
    rc->buf = buf;
    rc->pos = 0;
    rc->len = len;
    rc->truncated = 0;
    for (int i = 0; i < 4; i++) {
        rc->code = (rc->code << 8) | rc_dec_read_byte(rc);
    }
}

static inline int rc_dec_bit2(RangeDec *rc, BiModel *mc, BiModel *mf) {
    uint32_t p1 = (bimodel_p1(mc) + bimodel_p1(mf)) >> 1;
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
        rc->code = (rc->code << 8) | rc_dec_read_byte(rc);
    }
    bimodel_update(mc, bit);
    bimodel_update(mf, bit);
    return bit;
}

static inline int clamp_i(int v, int lo, int hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

/* =========================================================================
 * Biorthogonal CDF 9/7 Multiscale Wavelet Lifting Transform (4 Levels)
 * ========================================================================= */
#define ALPHA (-1.586134342059924)
#define BETA  (-0.052980118572961)
#define GAMMA ( 0.882911075530934)
#define DELTA ( 0.443506852043971)
#define S_SCALE (1.1496043988602418)
#define D_SCALE (0.8698644516247810)

static void dwt_1d_fwd(const double *in, double *out, int n) {
    if (n < 2) {
        if (n == 1) out[0] = in[0];
        return;
    }
    int sn = (n + 1) >> 1;
    int dn = n >> 1;
    double *s = malloc(sn * sizeof(double));
    double *d = malloc((dn + 1) * sizeof(double));
    for (int i = 0; i < sn; i++) s[i] = in[2 * i];
    for (int i = 0; i < dn; i++) d[i] = in[2 * i + 1];

    for (int i = 0; i < dn; i++) {
        int i1 = (i + 1 < sn) ? (i + 1) : (sn - 1);
        d[i] += ALPHA * (s[i] + s[i1]);
    }
    for (int i = 0; i < sn; i++) {
        double d_left  = (i > 0) ? d[i - 1] : d[0];
        double d_right = (i < dn) ? d[i] : d[dn - 1];
        s[i] += BETA * (d_left + d_right);
    }
    for (int i = 0; i < dn; i++) {
        int i1 = (i + 1 < sn) ? (i + 1) : (sn - 1);
        d[i] += GAMMA * (s[i] + s[i1]);
    }
    for (int i = 0; i < sn; i++) {
        double d_left  = (i > 0) ? d[i - 1] : d[0];
        double d_right = (i < dn) ? d[i] : d[dn - 1];
        s[i] += DELTA * (d_left + d_right);
    }
    for (int i = 0; i < sn; i++) out[i]      = s[i] * S_SCALE;
    for (int i = 0; i < dn; i++) out[sn + i] = d[i] * D_SCALE;
    free(s);
    free(d);
}

static void dwt_1d_inv(const double *in, double *out, int n) {
    if (n < 2) {
        if (n == 1) out[0] = in[0];
        return;
    }
    int sn = (n + 1) >> 1;
    int dn = n >> 1;
    double *s = malloc(sn * sizeof(double));
    double *d = malloc((dn + 1) * sizeof(double));
    for (int i = 0; i < sn; i++) s[i] = in[i]      / S_SCALE;
    for (int i = 0; i < dn; i++) d[i] = in[sn + i] / D_SCALE;

    for (int i = 0; i < sn; i++) {
        double d_left  = (i > 0) ? d[i - 1] : d[0];
        double d_right = (i < dn) ? d[i] : d[dn - 1];
        s[i] -= DELTA * (d_left + d_right);
    }
    for (int i = 0; i < dn; i++) {
        int i1 = (i + 1 < sn) ? (i + 1) : (sn - 1);
        d[i] -= GAMMA * (s[i] + s[i1]);
    }
    for (int i = 0; i < sn; i++) {
        double d_left  = (i > 0) ? d[i - 1] : d[0];
        double d_right = (i < dn) ? d[i] : d[dn - 1];
        s[i] -= BETA * (d_left + d_right);
    }
    for (int i = 0; i < dn; i++) {
        int i1 = (i + 1 < sn) ? (i + 1) : (sn - 1);
        d[i] -= ALPHA * (s[i] + s[i1]);
    }
    for (int i = 0; i < sn; i++) out[2 * i]     = s[i];
    for (int i = 0; i < dn; i++) out[2 * i + 1] = d[i];
    free(s);
    free(d);
}

static void dwt_2d_fwd(double *plane, int stride, int w, int h, int levels) {
    int max_dim = (w > h ? w : h);
    double *tmp_in  = malloc(max_dim * sizeof(double));
    double *tmp_out = malloc(max_dim * sizeof(double));
    int cw = w, ch = h;
    for (int lv = 0; lv < levels; lv++) {
        if (cw < 4 || ch < 4) break;
        for (int y = 0; y < ch; y++) {
            dwt_1d_fwd(&plane[y * stride], tmp_out, cw);
            memcpy(&plane[y * stride], tmp_out, cw * sizeof(double));
        }
        for (int x = 0; x < cw; x++) {
            for (int y = 0; y < ch; y++) tmp_in[y] = plane[y * stride + x];
            dwt_1d_fwd(tmp_in, tmp_out, ch);
            for (int y = 0; y < ch; y++) plane[y * stride + x] = tmp_out[y];
        }
        cw = (cw + 1) >> 1;
        ch = (ch + 1) >> 1;
    }
    free(tmp_in);
    free(tmp_out);
}

static void dwt_2d_inv(double *plane, int stride, int w, int h, int levels) {
    int max_dim = (w > h ? w : h);
    double *tmp_in  = malloc(max_dim * sizeof(double));
    double *tmp_out = malloc(max_dim * sizeof(double));
    int w_lv[10], h_lv[10];
    w_lv[0] = w; h_lv[0] = h;
    int actual_lv = 0;
    for (int lv = 0; lv < levels; lv++) {
        if (w_lv[lv] < 4 || h_lv[lv] < 4) break;
        w_lv[lv + 1] = (w_lv[lv] + 1) >> 1;
        h_lv[lv + 1] = (h_lv[lv] + 1) >> 1;
        actual_lv++;
    }
    for (int lv = actual_lv - 1; lv >= 0; lv--) {
        int cw = w_lv[lv], ch = h_lv[lv];
        for (int x = 0; x < cw; x++) {
            for (int y = 0; y < ch; y++) tmp_in[y] = plane[y * stride + x];
            dwt_1d_inv(tmp_in, tmp_out, ch);
            for (int y = 0; y < ch; y++) plane[y * stride + x] = tmp_out[y];
        }
        for (int y = 0; y < ch; y++) {
            dwt_1d_inv(&plane[y * stride], tmp_out, cw);
            memcpy(&plane[y * stride], tmp_out, cw * sizeof(double));
        }
    }
    free(tmp_in);
    free(tmp_out);
}

/* =========================================================================
 * Wavelet Subband Context-Adaptive Quantization & Range Coding
 * ========================================================================= */
#define W_VAR_BINS 32
typedef struct {
    BiModel zero_c[2 * 16];
    BiModel zero_f[2 * W_VAR_BINS * 16];
    BiModel sign_c[2 * 4];
    BiModel sign_f[2 * 16 * 8];
    BiModel small_c[2 * 16 * 6];
    BiModel small_f[2 * W_VAR_BINS * 6];
    BiModel exp_c[2 * 16 * 16];
    BiModel exp_f[2 * W_VAR_BINS * 16];
    BiModel mant_c[2 * 16 * 16];
    BiModel mant_f[2 * 16 * 16 * 16];
} WaveletModels;

static void wmodels_init(WaveletModels *wm) {
    memset(wm, 0, sizeof(WaveletModels));
    BiModel *all = (BiModel *)wm;
    size_t count = sizeof(WaveletModels) / sizeof(BiModel);
    for (size_t i = 0; i < count; i++) bimodel_init(&all[i]);
}



static inline void encode_qcoeff(
    RangeEnc *rc, WaveletModels *wm,
    int is_chroma, int var_bin, int z_ctx, int s_ctx, int q
) {
    int vb_c = var_bin >> 1;
    int zc = is_chroma * 16 + vb_c;
    int zf = (is_chroma * W_VAR_BINS + var_bin) * 16 + (z_ctx & 15);
    if (q == 0) {
        rc_enc_bit2(rc, &wm->zero_c[zc], &wm->zero_f[zf], 1);
        return;
    }
    rc_enc_bit2(rc, &wm->zero_c[zc], &wm->zero_f[zf], 0);

    int sign = (q > 0) ? 1 : 0;
    int sc = is_chroma * 4 + (s_ctx & 3);
    int sf = (is_chroma * 16 + vb_c) * 8 + (s_ctx & 7);
    rc_enc_bit2(rc, &wm->sign_c[sc], &wm->sign_f[sf], sign);

    int mag = (q > 0) ? q : -q;
    for (int k = 1; k <= 6; k++) {
        int is_k = (mag == k);
        int smc = (is_chroma * 16 + vb_c) * 6 + (k - 1);
        int smf = (is_chroma * W_VAR_BINS + var_bin) * 6 + (k - 1);
        rc_enc_bit2(rc, &wm->small_c[smc], &wm->small_f[smf], is_k);
        if (is_k) return;
    }

    int v = mag - 7;
    int exp_b = 0;
    while ((1 << (exp_b + 2)) - 2 <= v && exp_b < 15) {
        exp_b++;
    }
    for (int b = 0; b < 15; b++) {
        int ec = (is_chroma * 16 + vb_c) * 16 + b;
        int ef = (is_chroma * W_VAR_BINS + var_bin) * 16 + b;
        if (exp_b == b) {
            rc_enc_bit2(rc, &wm->exp_c[ec], &wm->exp_f[ef], 1);
            break;
        } else {
            rc_enc_bit2(rc, &wm->exp_c[ec], &wm->exp_f[ef], 0);
        }
    }
    int base = (1 << (exp_b + 1)) - 2;
    int rem = v - base;
    int nbits = exp_b + 1;
    for (int bp = nbits - 1; bp >= 0; bp--) {
        int bit = (rem >> bp) & 1;
        int bp_c = bp < 15 ? bp : 15;
        int mc = (is_chroma * 16 + exp_b) * 16 + bp_c;
        int mf = ((is_chroma * 16 + vb_c) * 16 + exp_b) * 16 + bp_c;
        rc_enc_bit2(rc, &wm->mant_c[mc], &wm->mant_f[mf], bit);
    }
}

static inline int decode_qcoeff(
    RangeDec *rc, WaveletModels *wm,
    int is_chroma, int var_bin, int z_ctx, int s_ctx
) {
    int vb_c = var_bin >> 1;
    int zc = is_chroma * 16 + vb_c;
    int zf = (is_chroma * W_VAR_BINS + var_bin) * 16 + (z_ctx & 15);
    if (rc_dec_bit2(rc, &wm->zero_c[zc], &wm->zero_f[zf])) {
        return 0;
    }
    int sc = is_chroma * 4 + (s_ctx & 3);
    int sf = (is_chroma * 16 + vb_c) * 8 + (s_ctx & 7);
    int sign = rc_dec_bit2(rc, &wm->sign_c[sc], &wm->sign_f[sf]);

    for (int k = 1; k <= 6; k++) {
        int smc = (is_chroma * 16 + vb_c) * 6 + (k - 1);
        int smf = (is_chroma * W_VAR_BINS + var_bin) * 6 + (k - 1);
        if (rc_dec_bit2(rc, &wm->small_c[smc], &wm->small_f[smf])) {
            return sign ? k : -k;
        }
    }

    int exp_b = 15;
    for (int b = 0; b < 15; b++) {
        int ec = (is_chroma * 16 + vb_c) * 16 + b;
        int ef = (is_chroma * W_VAR_BINS + var_bin) * 16 + b;
        if (rc_dec_bit2(rc, &wm->exp_c[ec], &wm->exp_f[ef])) {
            exp_b = b;
            break;
        }
    }
    int base = (1 << (exp_b + 1)) - 2;
    int nbits = exp_b + 1;
    int rem = 0;
    for (int bp = nbits - 1; bp >= 0; bp--) {
        int bp_c = bp < 15 ? bp : 15;
        int mc = (is_chroma * 16 + exp_b) * 16 + bp_c;
        int mf = ((is_chroma * 16 + vb_c) * 16 + exp_b) * 16 + bp_c;
        int bit = rc_dec_bit2(rc, &wm->mant_c[mc], &wm->mant_f[mf]);
        if (bit) rem |= (1 << bp);
    }
    int mag = 7 + base + rem;
    return sign ? mag : -mag;
}

static inline int get_q(const int32_t *qplane, int stride, int x0, int y0, int bw, int bh, int rx, int ry) {
    if (rx < 0 || rx >= bw || ry < 0 || ry >= bh) return 0;
    return qplane[(y0 + ry) * stride + (x0 + rx)];
}

static void compute_subband_ctx(
    const int32_t *qplane, int stride,
    int x0, int y0, int bw, int bh, int rx, int ry,
    int px0, int py0, int pbw, int pbh, int has_parent,
    int band_type, int *out_var_bin, int *out_z_ctx, int *out_s_ctx
) {
    int W   = abs(get_q(qplane, stride, x0, y0, bw, bh, rx - 1, ry));
    int N   = abs(get_q(qplane, stride, x0, y0, bw, bh, rx, ry - 1));
    int NW  = abs(get_q(qplane, stride, x0, y0, bw, bh, rx - 1, ry - 1));
    int NE  = abs(get_q(qplane, stride, x0, y0, bw, bh, rx + 1, ry - 1));
    int WW  = abs(get_q(qplane, stride, x0, y0, bw, bh, rx - 2, ry));
    int NN  = abs(get_q(qplane, stride, x0, y0, bw, bh, rx, ry - 2));

    int P = 0, PN = 0, PW = 0;
    if (has_parent) {
        P  = abs(get_q(qplane, stride, px0, py0, pbw, pbh, rx >> 1, ry >> 1));
        PN = abs(get_q(qplane, stride, px0, py0, pbw, pbh, rx >> 1, (ry >> 1) - 1));
        PW = abs(get_q(qplane, stride, px0, py0, pbw, pbh, (rx >> 1) - 1, ry >> 1));
    }

    /* Band-anisotropic weighting:
       band_type == 1 (HL: horizontal highpass / vertical edges) -> N and NN are primary!
       band_type == 2 (LH: vertical highpass / horizontal edges) -> W and WW are primary! */
    double energy;
    if (band_type == 1) {
        energy = 1.6 * W + 2.8 * N + 1.0 * NW + 1.0 * NE + 0.3 * WW + 0.8 * NN;
    } else if (band_type == 2) {
        energy = 2.8 * W + 1.6 * N + 1.0 * NW + 1.0 * NE + 0.8 * WW + 0.3 * NN;
    } else {
        energy = 2.1 * W + 2.1 * N + 1.2 * NW + 1.2 * NE + 0.4 * (WW + NN);
    }
    double parent_energy = 0.9 * P + 0.3 * (PN + PW);
    double sigma = (energy / 6.8) + 0.45 * parent_energy;

    int var_bin = (int)(4.8 * log2(1.0 + sigma));
    var_bin = clamp_i(var_bin, 0, W_VAR_BINS - 1);

    int zW = (W == 0), zN = (N == 0), zNW = (NW == 0), zP = (P == 0);
    int z_ctx = (zP << 3) | (zW << 2) | (zN << 1) | zNW;

    int raw_W = get_q(qplane, stride, x0, y0, bw, bh, rx - 1, ry);
    int raw_N = get_q(qplane, stride, x0, y0, bw, bh, rx, ry - 1);
    int sW = (raw_W > 0) ? 1 : ((raw_W < 0) ? 2 : 0);
    int sN = (raw_N > 0) ? 1 : ((raw_N < 0) ? 2 : 0);
    int s_ctx = (band_type == 1) ? sN : ((band_type == 2) ? sW : ((sW ^ sN) & 3));

    *out_var_bin = var_bin;
    *out_z_ctx = z_ctx;
    *out_s_ctx = s_ctx;
}

static inline int predict_ll(const int32_t *qplane, int stride, int bw, int bh, int x, int y) {
    (void)bw; (void)bh;
    if (x == 0 && y == 0) return 0;
    if (y == 0) return qplane[x - 1];
    if (x == 0) return qplane[(y - 1) * stride];
    int W  = qplane[y * stride + (x - 1)];
    int N  = qplane[(y - 1) * stride + x];
    int NW = qplane[(y - 1) * stride + (x - 1)];
    int mn = W < N ? W : N;
    int mx = W > N ? W : N;
    if (NW >= mx) return mn;
    if (NW <= mn) return mx;
    return W + N - NW;
}

static void encode_wavelet_plane(
    RangeEnc *rc, WaveletModels *wm, int is_chroma,
    const double *plane, int32_t *qplane,
    int w, int h, int levels, double base_step
) {
    int w_lv[10], h_lv[10];
    w_lv[0] = w; h_lv[0] = h;
    int actual_lv = 0;
    for (int lv = 0; lv < levels; lv++) {
        if (w_lv[lv] < 4 || h_lv[lv] < 4) break;
        w_lv[lv + 1] = (w_lv[lv] + 1) >> 1;
        h_lv[lv + 1] = (h_lv[lv] + 1) >> 1;
        actual_lv++;
    }

    /* 1. Quantize all subbands with Perceptual CSF weights & Dead-Zone */
    int ll_w = w_lv[actual_lv], ll_h = h_lv[actual_lv];
    double ll_step = base_step * 0.88;
    for (int y = 0; y < ll_h; y++) {
        for (int x = 0; x < ll_w; x++) {
            double v = plane[y * w + x];
            qplane[y * w + x] = (int32_t)floor(v / ll_step + 0.5);
        }
    }

    for (int lv = actual_lv - 1; lv >= 0; lv--) {
        int cw = w_lv[lv], ch = h_lv[lv];
        int sw = w_lv[lv + 1], sh = h_lv[lv + 1];
        /* Perceptual CSF subband multipliers: finer scales & HH can tolerate slightly larger step */
        double scale_mult = (lv == 0) ? 1.05 : ((lv == 1) ? 0.95 : ((lv == 2) ? 0.92 : 0.90));
        double step_hl = base_step * scale_mult;
        double step_lh = base_step * scale_mult;
        double step_hh = base_step * scale_mult * 1.10;
        double dz = 0.56; /* Optimal rate-distortion dead-zone threshold */

        /* HL: x in [sw, cw), y in [0, sh) */
        for (int y = 0; y < sh; y++) {
            for (int x = sw; x < cw; x++) {
                double v = plane[y * w + x];
                double av = fabs(v) / step_hl;
                int q = (av < dz) ? 0 : (int)floor(av - dz + 1.0);
                qplane[y * w + x] = (v >= 0) ? q : -q;
            }
        }
        /* LH: x in [0, sw), y in [sh, ch) */
        for (int y = sh; y < ch; y++) {
            for (int x = 0; x < sw; x++) {
                double v = plane[y * w + x];
                double av = fabs(v) / step_lh;
                int q = (av < dz) ? 0 : (int)floor(av - dz + 1.0);
                qplane[y * w + x] = (v >= 0) ? q : -q;
            }
        }
        /* HH: x in [sw, cw), y in [sh, ch) */
        for (int y = sh; y < ch; y++) {
            for (int x = sw; x < cw; x++) {
                double v = plane[y * w + x];
                double av = fabs(v) / step_hh;
                int q = (av < dz) ? 0 : (int)floor(av - dz + 1.0);
                qplane[y * w + x] = (v >= 0) ? q : -q;
            }
        }
    }

    /* 2. Encode LL band using MED prediction */
    for (int y = 0; y < ll_h; y++) {
        for (int x = 0; x < ll_w; x++) {
            int pred = predict_ll(qplane, w, ll_w, ll_h, x, y);
            int err = qplane[y * w + x] - pred;
            int eW = (x > 0) ? abs(qplane[y * w + (x - 1)] - predict_ll(qplane, w, ll_w, ll_h, x - 1, y)) : 4;
            int eN = (y > 0) ? abs(qplane[(y - 1) * w + x] - predict_ll(qplane, w, ll_w, ll_h, x, y - 1)) : 4;
            int vb = clamp_i((int)(4.5 * log2(1.0 + 0.5 * (eW + eN))), 0, W_VAR_BINS - 1);
            int zc = ((eW == 0) << 1) | (eN == 0);
            encode_qcoeff(rc, wm, is_chroma, vb, zc, 0, err);
        }
    }

    /* 3. Encode Detail Subbands from Coarsest (actual_lv - 1) to Finest (0) */
    for (int lv = actual_lv - 1; lv >= 0; lv--) {
        int cw = w_lv[lv], ch = h_lv[lv];
        int sw = w_lv[lv + 1], sh = h_lv[lv + 1];
        int has_p = (lv + 1 < actual_lv);
        int p_sw = has_p ? w_lv[lv + 2] : 0;
        int p_sh = has_p ? h_lv[lv + 2] : 0;
        int p_cw = has_p ? w_lv[lv + 1] : 0;
        int p_ch = has_p ? h_lv[lv + 1] : 0;

        /* HL */
        for (int ry = 0; ry < sh; ry++) {
            for (int rx = 0; rx < cw - sw; rx++) {
                int vb, zc, sc;
                compute_subband_ctx(qplane, w, sw, 0, cw - sw, sh, rx, ry,
                                    p_sw, 0, p_cw - p_sw, p_sh, has_p, 1, &vb, &zc, &sc);
                encode_qcoeff(rc, wm, is_chroma, vb, zc, sc, qplane[ry * w + (sw + rx)]);
            }
        }
        /* LH */
        for (int ry = 0; ry < ch - sh; ry++) {
            for (int rx = 0; rx < sw; rx++) {
                int vb, zc, sc;
                compute_subband_ctx(qplane, w, 0, sh, sw, ch - sh, rx, ry,
                                    0, p_sh, p_sw, p_ch - p_sh, has_p, 2, &vb, &zc, &sc);
                encode_qcoeff(rc, wm, is_chroma, vb, zc, sc, qplane[(sh + ry) * w + rx]);
            }
        }
        /* HH */
        for (int ry = 0; ry < ch - sh; ry++) {
            for (int rx = 0; rx < cw - sw; rx++) {
                int vb, zc, sc;
                compute_subband_ctx(qplane, w, sw, sh, cw - sw, ch - sh, rx, ry,
                                    p_sw, p_sh, p_cw - p_sw, p_ch - p_sh, has_p, 3, &vb, &zc, &sc);
                encode_qcoeff(rc, wm, is_chroma, vb, zc, sc, qplane[(sh + ry) * w + (sw + rx)]);
            }
        }
    }
}

static void decode_wavelet_plane(
    RangeDec *rc, WaveletModels *wm, int is_chroma,
    double *plane, int32_t *qplane,
    int w, int h, int levels, double base_step
) {
    int w_lv[10], h_lv[10];
    w_lv[0] = w; h_lv[0] = h;
    int actual_lv = 0;
    for (int lv = 0; lv < levels; lv++) {
        if (w_lv[lv] < 4 || h_lv[lv] < 4) break;
        w_lv[lv + 1] = (w_lv[lv] + 1) >> 1;
        h_lv[lv + 1] = (h_lv[lv] + 1) >> 1;
        actual_lv++;
    }

    int ll_w = w_lv[actual_lv], ll_h = h_lv[actual_lv];
    double ll_step = base_step * 0.88;

    for (int y = 0; y < ll_h; y++) {
        for (int x = 0; x < ll_w; x++) {
            int pred = predict_ll(qplane, w, ll_w, ll_h, x, y);
            int eW = (x > 0) ? abs(qplane[y * w + (x - 1)] - predict_ll(qplane, w, ll_w, ll_h, x - 1, y)) : 4;
            int eN = (y > 0) ? abs(qplane[(y - 1) * w + x] - predict_ll(qplane, w, ll_w, ll_h, x, y - 1)) : 4;
            int vb = clamp_i((int)(4.5 * log2(1.0 + 0.5 * (eW + eN))), 0, W_VAR_BINS - 1);
            int zc = ((eW == 0) << 1) | (eN == 0);
            int err = decode_qcoeff(rc, wm, is_chroma, vb, zc, 0);
            qplane[y * w + x] = pred + err;
            plane[y * w + x] = qplane[y * w + x] * ll_step;
        }
    }

    for (int lv = actual_lv - 1; lv >= 0; lv--) {
        int cw = w_lv[lv], ch = h_lv[lv];
        int sw = w_lv[lv + 1], sh = h_lv[lv + 1];
        int has_p = (lv + 1 < actual_lv);
        int p_sw = has_p ? w_lv[lv + 2] : 0;
        int p_sh = has_p ? h_lv[lv + 2] : 0;
        int p_cw = has_p ? w_lv[lv + 1] : 0;
        int p_ch = has_p ? h_lv[lv + 1] : 0;

        double scale_mult = (lv == 0) ? 1.05 : ((lv == 1) ? 0.95 : ((lv == 2) ? 0.92 : 0.90));
        double step_hl = base_step * scale_mult;
        double step_lh = base_step * scale_mult;
        double step_hh = base_step * scale_mult * 1.10;
        /* Laplace Centroid Reconstruction: dz = 0.56 -> offset = dz - 1.0 + 0.38 = -0.06 */
        double centroid_shift = -0.06;

        /* HL */
        for (int ry = 0; ry < sh; ry++) {
            for (int rx = 0; rx < cw - sw; rx++) {
                int vb, zc, sc;
                compute_subband_ctx(qplane, w, sw, 0, cw - sw, sh, rx, ry,
                                    p_sw, 0, p_cw - p_sw, p_sh, has_p, 1, &vb, &zc, &sc);
                int q = decode_qcoeff(rc, wm, is_chroma, vb, zc, sc);
                qplane[ry * w + (sw + rx)] = q;
                plane[ry * w + (sw + rx)] = (q == 0) ? 0.0 : ((q > 0) ? (q + centroid_shift) * step_hl : (q - centroid_shift) * step_hl);
            }
        }
        /* LH */
        for (int ry = 0; ry < ch - sh; ry++) {
            for (int rx = 0; rx < sw; rx++) {
                int vb, zc, sc;
                compute_subband_ctx(qplane, w, 0, sh, sw, ch - sh, rx, ry,
                                    0, p_sh, p_sw, p_ch - p_sh, has_p, 2, &vb, &zc, &sc);
                int q = decode_qcoeff(rc, wm, is_chroma, vb, zc, sc);
                qplane[(sh + ry) * w + rx] = q;
                plane[(sh + ry) * w + rx] = (q == 0) ? 0.0 : ((q > 0) ? (q + centroid_shift) * step_lh : (q - centroid_shift) * step_lh);
            }
        }
        /* HH */
        for (int ry = 0; ry < ch - sh; ry++) {
            for (int rx = 0; rx < cw - sw; rx++) {
                int vb, zc, sc;
                compute_subband_ctx(qplane, w, sw, sh, cw - sw, ch - sh, rx, ry,
                                    p_sw, p_sh, p_cw - p_sw, p_ch - p_sh, has_p, 3, &vb, &zc, &sc);
                int q = decode_qcoeff(rc, wm, is_chroma, vb, zc, sc);
                qplane[(sh + ry) * w + (sw + rx)] = q;
                plane[(sh + ry) * w + (sw + rx)] = (q == 0) ? 0.0 : ((q > 0) ? (q + centroid_shift) * step_hh : (q - centroid_shift) * step_hh);
            }
        }
    }
}

/* =========================================================================
 * Luma-Guided Bilateral Chroma Upsampling & Orthonormal YCoCg Color Space
 * ========================================================================= */
static void agm_upsample_chroma_guided(
    const double *c_sub, int cw, int ch,
    const double *y_full, const double *y_sub, int w, int h,
    double *c_full
) {
    for (int y = 0; y < h; y++) {
        double fy = (y + 0.5) * 0.5 - 0.5;
        int y0 = (int)floor(fy);
        double wy = fy - y0;
        int y1 = y0 + 1;
        int cy0 = clamp_i(y0, 0, ch - 1);
        int cy1 = clamp_i(y1, 0, ch - 1);

        for (int x = 0; x < w; x++) {
            double fx = (x + 0.5) * 0.5 - 0.5;
            int x0 = (int)floor(fx);
            double wx = fx - x0;
            int x1 = x0 + 1;
            int cx0 = clamp_i(x0, 0, cw - 1);
            int cx1 = clamp_i(x1, 0, cw - 1);

            double w00 = (1.0 - wx) * (1.0 - wy) + 1e-4;
            double w10 = wx * (1.0 - wy) + 1e-4;
            double w01 = (1.0 - wx) * wy + 1e-4;
            double w11 = wx * wy + 1e-4;

            double Y0 = y_full[y * w + x];
            double d00 = fabs(Y0 - y_sub[cy0 * cw + cx0]);
            double d10 = fabs(Y0 - y_sub[cy0 * cw + cx1]);
            double d01 = fabs(Y0 - y_sub[cy1 * cw + cx0]);
            double d11 = fabs(Y0 - y_sub[cy1 * cw + cx1]);

            /* Joint Bilateral Photometric Affinity */
            w00 /= (1.0 + (d00 / 12.0) * (d00 / 12.0));
            w10 /= (1.0 + (d10 / 12.0) * (d10 / 12.0));
            w01 /= (1.0 + (d01 / 12.0) * (d01 / 12.0));
            w11 /= (1.0 + (d11 / 12.0) * (d11 / 12.0));

            double c_val = (w00 * c_sub[cy0 * cw + cx0] +
                            w10 * c_sub[cy0 * cw + cx1] +
                            w01 * c_sub[cy1 * cw + cx0] +
                            w11 * c_sub[cy1 * cw + cx1]) / (w00 + w10 + w01 + w11);
            c_full[y * w + x] = c_val;
        }
    }
}

size_t agm_p_encode(const uint8_t *img, int w, int h, int channels, int quality, uint8_t *out_buf, size_t out_cap) {
    if (!img || !out_buf || w <= 0 || w > 65535 || h <= 0 || h > 65535 ||
        (channels != 1 && channels != 3) || out_cap < 15u) return 0;
    quality = clamp_i(quality, 1, 99);
    double base_step = 48.0 * pow((100.0 - quality) / 50.0, 1.38);
    if (base_step < 1.0) base_step = 1.0;
    int sub_chroma = (channels == 3 && quality < 90) ? 1 : 0;

    out_buf[0] = 'A'; out_buf[1] = 'G'; out_buf[2] = 'M'; out_buf[3] = 'P';
    out_buf[4] = (w >> 8) & 0xFF; out_buf[5] = w & 0xFF;
    out_buf[6] = (h >> 8) & 0xFF; out_buf[7] = h & 0xFF;
    out_buf[8] = (uint8_t)channels;
    out_buf[9] = (uint8_t)quality;
    out_buf[10]= (uint8_t)sub_chroma;

    size_t npix = (size_t)w * (size_t)h;
    if (npix > SIZE_MAX / (size_t)channels || npix > SIZE_MAX / sizeof(double)) return 0;
    RangeEnc rc;
    rc_enc_init(&rc, out_buf + 11, out_cap - 11);
    WaveletModels *wm = malloc(sizeof(WaveletModels));
    double *Y = malloc(npix * sizeof(double));
    int32_t *qplane = calloc(npix, sizeof(int32_t));
    if (!wm || !Y || !qplane) { free(wm); free(Y); free(qplane); return 0; }
    wmodels_init(wm);

    if (channels == 1) {
        for (size_t i = 0; i < npix; i++) Y[i] = (double)img[i] - 128.0;
        dwt_2d_fwd(Y, w, w, h, 4);
        encode_wavelet_plane(&rc, wm, 0, Y, qplane, w, h, 4, base_step);
    } else {
        double *Co_full = malloc(npix * sizeof(double));
        double *Cg_full = malloc(npix * sizeof(double));
        if (!Co_full || !Cg_full) {
            free(Co_full); free(Cg_full); free(Y); free(qplane); free(wm); return 0;
        }
        for (size_t i = 0; i < npix; i++) {
            double r = img[3 * i + 0];
            double g = img[3 * i + 1];
            double b = img[3 * i + 2];
            Y[i]       = 0.25 * r + 0.50 * g + 0.25 * b - 128.0;
            Co_full[i] = 0.50 * r - 0.50 * b;
            Cg_full[i] = -0.25 * r + 0.50 * g - 0.25 * b;
        }
        dwt_2d_fwd(Y, w, w, h, 4);
        encode_wavelet_plane(&rc, wm, 0, Y, qplane, w, h, 4, base_step);

        double chroma_step = base_step * (sub_chroma ? 1.02 : 1.15);
        if (sub_chroma) {
            int cw = (w + 1) >> 1;
            int ch = (h + 1) >> 1;
            double *Co_sub = malloc((size_t)cw * ch * sizeof(double));
            double *Cg_sub = malloc((size_t)cw * ch * sizeof(double));
            if (!Co_sub || !Cg_sub) {
                free(Co_sub); free(Cg_sub); free(Co_full); free(Cg_full);
                free(Y); free(qplane); free(wm); return 0;
            }
            for (int cy = 0; cy < ch; cy++) {
                for (int cx = 0; cx < cw; cx++) {
                    int x0 = 2 * cx, y0 = 2 * cy;
                    int x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
                    int y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
                    Co_sub[cy * cw + cx] = 0.25 * (Co_full[y0*w+x0] + Co_full[y0*w+x1] + Co_full[y1*w+x0] + Co_full[y1*w+x1]);
                    Cg_sub[cy * cw + cx] = 0.25 * (Cg_full[y0*w+x0] + Cg_full[y0*w+x1] + Cg_full[y1*w+x0] + Cg_full[y1*w+x1]);
                }
            }
            dwt_2d_fwd(Co_sub, cw, cw, ch, 4);
            memset(qplane, 0, npix * sizeof(int32_t));
            encode_wavelet_plane(&rc, wm, 1, Co_sub, qplane, cw, ch, 4, chroma_step);

            dwt_2d_fwd(Cg_sub, cw, cw, ch, 4);
            memset(qplane, 0, npix * sizeof(int32_t));
            encode_wavelet_plane(&rc, wm, 1, Cg_sub, qplane, cw, ch, 4, chroma_step * 0.90);

            free(Co_sub);
            free(Cg_sub);
        } else {
            dwt_2d_fwd(Co_full, w, w, h, 4);
            memset(qplane, 0, npix * sizeof(int32_t));
            encode_wavelet_plane(&rc, wm, 1, Co_full, qplane, w, h, 4, chroma_step);

            dwt_2d_fwd(Cg_full, w, w, h, 4);
            memset(qplane, 0, npix * sizeof(int32_t));
            encode_wavelet_plane(&rc, wm, 1, Cg_full, qplane, w, h, 4, chroma_step * 0.90);
        }
        free(Co_full);
        free(Cg_full);
    }

    size_t body_sz = rc_enc_finish(&rc);
    int overflow = rc.overflow;
    free(Y);
    free(qplane);
    free(wm);
    return overflow ? 0 : 11 + body_sz;
}

int agm_p_decode(const uint8_t *in_buf, size_t in_len, uint8_t *out_img) {
    if (!in_buf || !out_img || in_len < 15u ||
        in_buf[0] != 'A' || in_buf[1] != 'G' || in_buf[2] != 'M' || in_buf[3] != 'P') return -1;
    int w = ((int)in_buf[4] << 8) | in_buf[5];
    int h = ((int)in_buf[6] << 8) | in_buf[7];
    int channels = in_buf[8];
    int quality = in_buf[9];
    int sub_chroma = in_buf[10];
    if (w <= 0 || h <= 0 || (channels != 1 && channels != 3) ||
        quality < 1 || quality > 99 || (sub_chroma != 0 && sub_chroma != 1)) return -1;

    double base_step = 48.0 * pow((100.0 - quality) / 50.0, 1.38);
    if (base_step < 1.0) base_step = 1.0;

    size_t npix = (size_t)w * (size_t)h;
    if (npix > SIZE_MAX / (size_t)channels || npix > SIZE_MAX / sizeof(double)) return -1;
    RangeDec rc;
    rc_dec_init(&rc, in_buf + 11, in_len - 11);
    WaveletModels *wm = malloc(sizeof(WaveletModels));
    double *Y = calloc(npix, sizeof(double));
    int32_t *qplane = calloc(npix, sizeof(int32_t));
    if (!wm || !Y || !qplane) { free(wm); free(Y); free(qplane); return -1; }
    wmodels_init(wm);

    decode_wavelet_plane(&rc, wm, 0, Y, qplane, w, h, 4, base_step);
    dwt_2d_inv(Y, w, w, h, 4);

    if (channels == 1) {
        for (size_t i = 0; i < npix; i++) {
            out_img[i] = (uint8_t)clamp_i((int)floor(Y[i] + 128.0 + 0.5), 0, 255);
        }
    } else {
        double *Co_full = calloc(npix, sizeof(double));
        double *Cg_full = calloc(npix, sizeof(double));
        if (!Co_full || !Cg_full) {
            free(Co_full); free(Cg_full); free(Y); free(qplane); free(wm); return -1;
        }
        double chroma_step = base_step * (sub_chroma ? 1.02 : 1.15);

        if (sub_chroma) {
            int cw = (w + 1) >> 1;
            int ch = (h + 1) >> 1;
            double *Co_sub = calloc((size_t)cw * ch, sizeof(double));
            double *Cg_sub = calloc((size_t)cw * ch, sizeof(double));
            double *Y_sub  = malloc((size_t)cw * ch * sizeof(double));
            if (!Co_sub || !Cg_sub || !Y_sub) {
                free(Co_sub); free(Cg_sub); free(Y_sub); free(Co_full); free(Cg_full);
                free(Y); free(qplane); free(wm); return -1;
            }

            memset(qplane, 0, npix * sizeof(int32_t));
            decode_wavelet_plane(&rc, wm, 1, Co_sub, qplane, cw, ch, 4, chroma_step);
            dwt_2d_inv(Co_sub, cw, cw, ch, 4);

            memset(qplane, 0, npix * sizeof(int32_t));
            decode_wavelet_plane(&rc, wm, 1, Cg_sub, qplane, cw, ch, 4, chroma_step * 0.90);
            dwt_2d_inv(Cg_sub, cw, cw, ch, 4);

            for (int cy = 0; cy < ch; cy++) {
                for (int cx = 0; cx < cw; cx++) {
                    int x0 = 2 * cx, y0 = 2 * cy;
                    int x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
                    int y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
                    Y_sub[cy * cw + cx] = 0.25 * (Y[y0*w+x0] + Y[y0*w+x1] + Y[y1*w+x0] + Y[y1*w+x1]);
                }
            }
            agm_upsample_chroma_guided(Co_sub, cw, ch, Y, Y_sub, w, h, Co_full);
            agm_upsample_chroma_guided(Cg_sub, cw, ch, Y, Y_sub, w, h, Cg_full);

            free(Co_sub);
            free(Cg_sub);
            free(Y_sub);
        } else {
            memset(qplane, 0, npix * sizeof(int32_t));
            decode_wavelet_plane(&rc, wm, 1, Co_full, qplane, w, h, 4, chroma_step);
            dwt_2d_inv(Co_full, w, w, h, 4);

            memset(qplane, 0, npix * sizeof(int32_t));
            decode_wavelet_plane(&rc, wm, 1, Cg_full, qplane, w, h, 4, chroma_step * 0.90);
            dwt_2d_inv(Cg_full, w, w, h, 4);
        }

        for (size_t i = 0; i < npix; i++) {
            double y_val = Y[i] + 128.0;
            double co = Co_full[i];
            double cg = Cg_full[i];
            double tmp = y_val - cg;
            double g = y_val + cg;
            double r = tmp + co;
            double b = tmp - co;
            out_img[3 * i + 0] = (uint8_t)clamp_i((int)floor(r + 0.5), 0, 255);
            out_img[3 * i + 1] = (uint8_t)clamp_i((int)floor(g + 0.5), 0, 255);
            out_img[3 * i + 2] = (uint8_t)clamp_i((int)floor(b + 0.5), 0, 255);
        }
        free(Co_full);
        free(Cg_full);
    }

    int status = rc.truncated ? -1 : 0;
    free(Y);
    free(qplane);
    free(wm);
    return status;
}


/* =========================================================================
 * AGM Geodesic & Cross-Fiber Bilateral Manifold Engine for Universal .PNG
 * =========================================================================
 * Uses the AGM mathematical core:
 *   1. Orthonormal CDF 9/7 Wavelet Cone projection (denoising non-manifold noise)
 *   2. Riemannian Structure-Tensor Geodesic Coherence kappa(x,y) & P_geo(x,y)
 *   3. Non-Causal Target-Aware Bilateral Cross-Fiber Lifting (G -> R, B)
 *   4. Geodesic-Adaptive In-Loop PNG Manifold Quantization + Error Diffusion
 */
static void agm_paeth_passthrough_scanlines(const uint8_t *img, int w, int h, int channels,
                                            uint8_t *out_rec_img, uint8_t *out_png_scanlines) {
    size_t rb = (size_t)w * (size_t)channels;
    memcpy(out_rec_img, img, (size_t)h * rb);
    for (int y = 0; y < h; y++) {
        uint8_t *scan = out_png_scanlines + (size_t)y * (rb + 1u);
        scan[0] = 4;
        for (int x = 0; x < w; x++) for (int c = 0; c < channels; c++) {
            size_t i = (size_t)y * rb + (size_t)x * (size_t)channels + (size_t)c;
            int a = x ? img[i - (size_t)channels] : 0;
            int b = y ? img[i - rb] : 0;
            int ul = (x && y) ? img[i - rb - (size_t)channels] : 0;
            int p = a + b - ul, da = abs(p - a), db = abs(p - b), dc = abs(p - ul);
            int pred = (da <= db && da <= dc) ? a : ((db <= dc) ? b : ul);
            scan[1u + (size_t)x * (size_t)channels + (size_t)c] = (uint8_t)(img[i] - pred);
        }
    }
}

void agm_p_manifold_png_engine(
    const uint8_t *img, int w, int h, int channels,
    int quality,
    uint8_t *out_rec_img,
    uint8_t *out_png_scanlines
) {
    if (!img || !out_rec_img || !out_png_scanlines || w <= 0 || w > 65535 ||
        h <= 0 || h > 65535 || (channels != 1 && channels != 3)) return;
    size_t npix = (size_t)w * (size_t)h;
    if (npix > (SIZE_MAX - 8192u) / (2u * (size_t)channels)) return;
    size_t bytes = npix * (size_t)channels;
    uint8_t *agm_stage = malloc(bytes);
    if (!agm_stage) {
        agm_paeth_passthrough_scanlines(img, w, h, channels, out_rec_img, out_png_scanlines);
        return;
    }

    /* Stage 1: Project image through AGM Orthonormal CDF 9/7 Wavelet + Bilateral Manifold */
    int w_q = clamp_i(quality + 8, 30, 97);
    size_t cap = bytes * 2u + 8192u;
    uint8_t *tmp_agm = malloc(cap);
    size_t agm_sz = tmp_agm ? agm_p_encode(img, w, h, channels, w_q, tmp_agm, cap) : 0;
    if (!tmp_agm || agm_sz == 0 || agm_p_decode(tmp_agm, agm_sz, agm_stage) != 0)
        memcpy(agm_stage, img, bytes);
    free(tmp_agm);

    double alpha_blend = (quality >= 92) ? 0.55 : ((quality >= 80) ? 0.80 : 1.0);
    for (size_t i = 0; i < npix * (size_t)channels; i++) {
        double v = alpha_blend * agm_stage[i] + (1.0 - alpha_blend) * img[i];
        agm_stage[i] = (uint8_t)clamp_i((int)floor(v + 0.5), 0, 255);
    }

    double t_norm = (100.0 - clamp_i(quality, 15, 99)) / 80.0;
    double base_dz   = 2.0 + 14.0 * pow(t_norm, 1.30);
    double base_step = 3.0 + 18.0 * pow(t_norm, 1.30);

    size_t row_bytes = (size_t)w * (size_t)channels;
    double *err_next_row = calloc(((size_t)w + 4u) * (size_t)channels, sizeof(double));
    double *err_curr_row = calloc(((size_t)w + 4u) * (size_t)channels, sizeof(double));
    if (!err_next_row || !err_curr_row) {
        free(err_next_row); free(err_curr_row);
        agm_paeth_passthrough_scanlines(img, w, h, channels, out_rec_img, out_png_scanlines);
        free(agm_stage);
        return;
    }

    /* Stage 2: Geodesic Structure-Tensor + Joint 3D Vector-Coupled PNG Manifold Encoding */
    for (int y = 0; y < h; y++) {
        uint8_t *scan = out_png_scanlines + (size_t)y * (row_bytes + 1);
        scan[0] = 4; /* PNG Paeth Filter */
        memcpy(err_curr_row, err_next_row, (w + 4) * channels * sizeof(double));
        memset(err_next_row, 0, (w + 4) * channels * sizeof(double));

        for (int x = 0; x < w; x++) {
            int g_ch = (channels == 3) ? 1 : 0;
            int c0  = agm_stage[(y * w + x) * channels + g_ch];
            int cW  = (x > 0) ? agm_stage[(y * w + (x - 1)) * channels + g_ch] : c0;
            int cN  = (y > 0) ? agm_stage[((y - 1) * w + x) * channels + g_ch] : c0;
            int cNW = (x > 0 && y > 0) ? agm_stage[((y - 1) * w + (x - 1)) * channels + g_ch] : c0;
            int cWW = (x > 1) ? agm_stage[(y * w + (x - 2)) * channels + g_ch] : cW;
            int cNN = (y > 1) ? agm_stage[((y - 2) * w + x) * channels + g_ch] : cN;

            double gx1 = cW - cWW, gy1 = cW - cNW;
            double gx2 = c0 - cW,  gy2 = cN - cNN;
            double Sxx = gx1 * gx1 + gx2 * gx2;
            double Syy = gy1 * gy1 + gy2 * gy2;
            double Sxy = gx1 * gy1 + gx2 * gy2;
            double diff_s = Sxx - Syy;
            double R_aniso = sqrt(diff_s * diff_s + 4.0 * Sxy * Sxy);
            double kappa = R_aniso / (Sxx + Syy + 16.0);

            double local_dz   = base_dz   * (1.18 - 0.55 * kappa);
            double local_step = base_step * (1.15 - 0.45 * kappa);
            if (local_dz < 1.5) local_dz = 1.5;
            if (local_step < 2.0) local_step = 2.0;
            int step_i = (int)floor(local_step + 0.5);
            int dz_i   = (int)floor(local_dz + 0.5);

            int pr[3];
            double d[3] = {0.0, 0.0, 0.0};
            int q_diff[3] = {0, 0, 0};

            for (int c = 0; c < channels; c++) {
                int idx = (y * w + x) * channels + c;
                int a  = (x > 0) ? out_rec_img[(y * w + (x - 1)) * channels + c] : 0;
                int b  = (y > 0) ? out_rec_img[((y - 1) * w + x) * channels + c] : 0;
                int nw = (x > 0 && y > 0) ? out_rec_img[((y - 1) * w + (x - 1)) * channels + c] : 0;

                int p = a + b - nw;
                int pa = abs(p - a);
                int pb = abs(p - b);
                int pc = abs(p - nw);
                pr[c] = (pa <= pb && pa <= pc) ? a : ((pb <= pc) ? b : nw);

                double carried = err_curr_row[(x + 1) * channels + c];
                double max_c = local_dz * 0.75;
                if (carried > max_c) carried = max_c;
                if (carried < -max_c) carried = -max_c;

                double target = (double)agm_stage[idx] + carried;
                d[c] = target - (double)pr[c];
            }

            if (channels == 3) {
                /* Joint 3D Vector-Norm Gating: synchronize (0,0,0) zero-runs across R,G,B */
                double e_vec = 0.25 * fabs(d[0]) + 0.50 * fabs(d[1]) + 0.25 * fabs(d[2]);
                double m_max = fabs(d[0]);
                if (fabs(d[1]) > m_max) m_max = fabs(d[1]);
                if (fabs(d[2]) > m_max) m_max = fabs(d[2]);

                if (e_vec > local_dz || m_max > 1.45 * local_dz) {
                    for (int c = 0; c < 3; c++) {
                        if (fabs(d[c]) > local_dz * 0.85) {
                            int s = (d[c] > 0.0) ? 1 : -1;
                            int q_idx = (int)floor((fabs(d[c]) - local_dz * 0.85) / step_i + 0.5);
                            if (q_idx > 0) q_diff[c] = s * (dz_i + q_idx * step_i);
                        }
                    }
                    /* Cross-fiber residual locking when R,G,B innovations are close */
                    if (abs(q_diff[0] - q_diff[1]) <= step_i) q_diff[0] = q_diff[1];
                    if (abs(q_diff[2] - q_diff[1]) <= step_i) q_diff[2] = q_diff[1];
                }
            } else {
                if (fabs(d[0]) > local_dz) {
                    int s = (d[0] > 0.0) ? 1 : -1;
                    int q_idx = (int)floor((fabs(d[0]) - local_dz) / step_i + 0.5);
                    if (q_idx > 0) q_diff[0] = s * (dz_i + q_idx * step_i);
                }
            }

            for (int c = 0; c < channels; c++) {
                int idx = (y * w + x) * channels + c;
                int new_val = clamp_i(pr[c] + q_diff[c], 0, 255);
                out_rec_img[idx] = (uint8_t)new_val;
                scan[1 + x * channels + c] = (uint8_t)((new_val - pr[c]) & 0xFF);

                double quant_err = (double)agm_stage[idx] - (double)new_val;
                err_curr_row[(x + 2) * channels + c] += quant_err * 0.4375;
                err_next_row[(x + 0) * channels + c] += quant_err * 0.1875;
                err_next_row[(x + 1) * channels + c] += quant_err * 0.3125;
                err_next_row[(x + 2) * channels + c] += quant_err * 0.0625;
            }
        }
    }

    free(err_curr_row);
    free(err_next_row);
    free(agm_stage);
}

/* ============================================================================
 * 4. QUOTIENT-LATTICE JND-BOUNDED UNIVERSAL COMPRESSOR (PNG / WEBP / JPG)
 *    Guarantees strict L-infinity pixel bound |I_hat(x,y) - I(x,y)| <= delta_max
 *    while collapsing Paeth prediction residuals onto the quotient lattice
 *    r(x,y) in (2*delta_max + 1)*Z with zero error accumulation.
 * ============================================================================ */

void agm_p_lattice_png_scanlines(
    const uint8_t *img, int w, int h, int channels,
    int delta_max,
    uint8_t *out_scanlines,
    uint8_t *out_rec_img
) {
    if (!img || !out_scanlines || !out_rec_img || w <= 0 || w > 65535 ||
        h <= 0 || h > 65535 || (channels != 1 && channels != 3)) return;
    int stride = w * channels;
    int s = 2 * delta_max + 1;

    if (delta_max <= 0) {
        memcpy(out_rec_img, img, (size_t)h * stride);
        int hist[256];
        for (int i = 0; i < 256; i++) hist[i] = 1;
        uint8_t *cand = (uint8_t *)malloc(5u * (size_t)stride);
        if (!cand) return;
        for (int y = 0; y < h; y++) {
            const uint8_t *row = img + (size_t)y * stride;
            const uint8_t *prev = (y > 0) ? (img + (size_t)(y - 1) * stride) : NULL;
            uint8_t *dst_row = out_scanlines + (size_t)y * (stride + 1);
            for (int x = 0; x < stride; x++) {
                int v = row[x];
                int a = (x >= channels) ? row[x - channels] : 0;
                int b = prev ? prev[x] : 0;
                int c = (prev && x >= channels) ? prev[x - channels] : 0;
                cand[x] = (uint8_t)v;
                cand[stride + x] = (uint8_t)((v - a) & 0xFF);
                cand[2 * stride + x] = (uint8_t)((v - b) & 0xFF);
                cand[3 * stride + x] = (uint8_t)((v - ((a + b) >> 1)) & 0xFF);
                int p = a + b - c;
                int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
                int pr = (pa <= pb && pa <= pc) ? a : ((pb <= pc) ? b : c);
                cand[4 * stride + x] = (uint8_t)((v - pr) & 0xFF);
            }
            int best_f = 4;
            double best_cost = 1e30;
            for (int f = 0; f < 5; f++) {
                int rhist[256] = {0};
                for (int x = 0; x < stride; x++) rhist[cand[f * stride + x]]++;
                double cost = 0.0;
                for (int v = 0; v < 256; v++) {
                    if (rhist[v] > 0) {
                        cost -= (double)rhist[v] * log2((double)(hist[v] + rhist[v]));
                    }
                }
                if (cost < best_cost) {
                    best_cost = cost;
                    best_f = f;
                }
            }
            dst_row[0] = (uint8_t)best_f;
            memcpy(dst_row + 1, cand + best_f * stride, (size_t)stride);
            if (y % 8 == 7) {
                for (int i = 0; i < 256; i++) hist[i] = (hist[i] >> 1) + 1;
            }
            for (int x = 0; x < stride; x++) hist[cand[best_f * stride + x]] += 2;
        }
        free(cand);
        return;
    }

    for (int y = 0; y < h; y++) {
        uint8_t *dst_row = out_scanlines + (size_t)y * (stride + 1);
        dst_row[0] = 4; /* PNG Paeth Filter */
        uint8_t *dst = dst_row + 1;

        for (int x = 0; x < w; x++) {
            for (int c = 0; c < channels; c++) {
                int idx = (y * w + x) * channels + c;
                int a  = (x > 0) ? out_rec_img[(y * w + (x - 1)) * channels + c] : 0;
                int b  = (y > 0) ? out_rec_img[((y - 1) * w + x) * channels + c] : 0;
                int nw = (x > 0 && y > 0) ? out_rec_img[((y - 1) * w + (x - 1)) * channels + c] : 0;
                int p = a + b - nw;
                int pa = abs(p - a);
                int pb = abs(p - b);
                int pc = abs(p - nw);
                int pr = (pa <= pb && pa <= pc) ? a : ((pb <= pc) ? b : nw);
                int orig = img[idx];

                /* Quotient-Lattice Projection: unique multiple of s = 2*delta_max + 1
                 * inside [orig - pr - delta_max, orig - pr + delta_max] */
                int d = orig - pr;
                int q;
                if (d >= 0) {
                    q = ((d + delta_max) / s) * s;
                } else {
                    q = -(((-d + delta_max) / s) * s);
                }
                int nv = pr + q;
                if (nv < 0) nv = 0;
                if (nv > 255) nv = 255;
                out_rec_img[idx] = (uint8_t)nv;
                dst[x * channels + c] = (uint8_t)((nv - pr) & 0xFF);
            }
        }
    }
}

