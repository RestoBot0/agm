/* agm_cm.c — AGM native context-mixing coder.
 *
 * A bitwise binary arithmetic coder driven by a logistic mixer over several
 * byte-order contexts. This is a different model class from the BWT+PPM path:
 * it predicts each bit directly from recent byte history, so it targets data
 * with strong local structure (imagery, records) rather than long-range
 * repetition.
 *
 * No third-party code. Arithmetic coder is the standard carry-less range
 * coder; the mixer is a 1-layer logistic network with per-context weight sets.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define NIN 11
#define TBITS 24
#define TSIZE (1u << TBITS)
#define TMASK (TSIZE - 1)
#define MAXMEM 64

/* ---- squash / stretch ------------------------------------------------- */
static int squash(int d) {
    static const int t[33] = {
        1,2,3,6,10,16,27,45,73,120,194,310,488,747,1101,1546,2047,
        2549,2994,3348,3607,3785,3901,3975,4024,4050,4068,4079,4085,
        4089,4092,4093,4094};
    if (d > 2047) return 4095;
    if (d < -2047) return 1;
    int w = d & 127;
    d = (d >> 7) + 16;
    return (t[d] * (128 - w) + t[d + 1] * w + 64) >> 7;
}

static short STRETCH[4096];
static int stretch_ready = 0;
static void stretch_init(void) {
    if (stretch_ready) return;
    int pi = 0, x;
    for (x = -2047; x <= 2047; ++x) {
        int v = squash(x);
        int i;
        for (i = pi; i <= v; ++i) STRETCH[i] = (short)x;
        pi = v + 1;
    }
    for (; pi < 4096; ++pi) STRETCH[pi] = 2047;
    stretch_ready = 1;
}


typedef struct { uint16_t p; } Slot;

/* APM / SSE: refine the mixer output using a small context */
#define APM_CTX 1024
#define APM_BKT 33
static uint16_t APM_TAB[APM_CTX][APM_BKT];
static void apm_reset(void) {
    int c, i;
    for (c = 0; c < APM_CTX; ++c)
        for (i = 0; i < APM_BKT; ++i)
            APM_TAB[c][i] = (uint16_t)(squash((i - 16) * 128) * 16);
}
static int apm_apply(int cxt, int pr, int *idx_out) {
    int st = STRETCH[pr], lo, w;
    int i = (st + 2048) >> 7;          /* 0..31 */
    if (i > 31) i = 31;
    w = (st + 2048) & 127;
    lo = APM_TAB[cxt & (APM_CTX - 1)][i];
    int hi = APM_TAB[cxt & (APM_CTX - 1)][i + 1];
    *idx_out = i;
    return ((lo * (128 - w) + hi * w) >> 11);
}
static void apm_update(int cxt, int idx, int bit) {
    uint16_t *r = &APM_TAB[cxt & (APM_CTX - 1)][idx];
    int target = bit ? 65535 : 0;
    r[0] = (uint16_t)((int)r[0] + ((target - (int)r[0]) >> 6));
}

static uint32_t hash64(uint64_t x) {
    x ^= x >> 33; x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33; x *= UINT64_C(0xc4ceb9fe1a85ec53);
    x ^= x >> 33;
    return (uint32_t)x;
}

/* ---- arithmetic coder (encoder) --------------------------------------- */
typedef struct { uint32_t x1, x2, x; uint8_t *buf; size_t cap, n; int dec; } Coder;

static int put(Coder *c, int bit, int p) {
    /* p = probability that bit==1, scaled 0..4095 */
    if (p < 1) p = 1;
    if (p > 4095) p = 4095;
    uint32_t range = c->x2 - c->x1;
    uint32_t xmid = c->x1 + (range >> 12) * (uint32_t)p
                  + (((range & 4095) * (uint32_t)p) >> 12);
    if (bit) c->x2 = xmid; else c->x1 = xmid + 1;
    while (((c->x1 ^ c->x2) & 0xFF000000u) == 0) {
        if (c->n >= c->cap) {
            size_t nc = c->cap ? c->cap * 2 : 4096;
            uint8_t *nb = (uint8_t *)realloc(c->buf, nc);
            if (!nb) return -1;
            c->buf = nb; c->cap = nc;
        }
        c->buf[c->n++] = (uint8_t)(c->x2 >> 24);
        c->x1 <<= 8;
        c->x2 = (c->x2 << 8) | 255;
    }
    return 0;
}

static int getbit(Coder *c, int p) {
    if (p < 1) p = 1;
    if (p > 4095) p = 4095;
    uint32_t range = c->x2 - c->x1;
    uint32_t xmid = c->x1 + (range >> 12) * (uint32_t)p
                  + (((range & 4095) * (uint32_t)p) >> 12);
    int bit;
    if (c->x <= xmid) { bit = 1; c->x2 = xmid; } else { bit = 0; c->x1 = xmid + 1; }
    while (((c->x1 ^ c->x2) & 0xFF000000u) == 0) {
        c->x1 <<= 8;
        c->x2 = (c->x2 << 8) | 255;
        c->x = (c->x << 8) | (c->n < c->cap ? c->buf[c->n] : 0);
        c->n++;
    }
    return bit;
}

/* ---- model ------------------------------------------------------------ */
typedef struct {
    Slot *t[NIN];
    int *w;              /* mixer weights: 256 * NIN */
    int *w2;             /* second mixer layer */
    uint32_t cxt[NIN];   /* per-model context hash */
    uint32_t mask;       /* table index mask, must match allocation */
    uint8_t *ring;       /* history ring for strided (2D) contexts */
    size_t ringpos, ringsz, stride;
    uint64_t hist;       /* byte history */
    int st[NIN];
    int pr;
    int apm_idx, apm_cxt;
} CM;

static int cm_init(CM *m, uint32_t tsize, size_t stride) {
    int i;
    memset(m, 0, sizeof(*m));
    m->mask = tsize - 1;
    apm_reset();   /* per-stream: never share APM state between calls */
    for (i = 0; i < NIN; ++i) {
        m->t[i] = (Slot *)malloc((size_t)tsize * sizeof(Slot));
        if (!m->t[i]) return -1;
        for (uint32_t j = 0; j < tsize; ++j) m->t[i][j].p = 32768;
    }
    m->w = (int *)calloc((size_t)256 * NIN, sizeof(int));
    m->w2 = (int *)calloc((size_t)2048 * NIN, sizeof(int));
    if (!m->w || !m->w2) return -1;
    for (i = 0; i < 256 * NIN; ++i) m->w[i] = 65536 / NIN;
    for (i = 0; i < 2048 * NIN; ++i) m->w2[i] = 65536 / NIN;
    m->stride = stride;
    m->ringsz = stride * 2 + 1;
    if (stride) {
        m->ring = (uint8_t *)calloc(m->ringsz, 1);
        if (!m->ring) return -1;
    }
    return 0;
}

static void cm_free(CM *m) {
    int i;
    for (i = 0; i < NIN; ++i) free(m->t[i]);
    free(m->w);
    free(m->w2);
    free(m->ring);
}

/* update context hashes at byte boundaries */
static void cm_newbyte(CM *m, int c) {
    m->hist = (m->hist << 8) | (uint64_t)(uint8_t)c;
    /* orders 0,1,2,3,4,6 + a sparse context */
    m->cxt[0] = hash64(0x1000u);
    m->cxt[1] = hash64(0x2000u ^ (m->hist & 0xFF));
    m->cxt[2] = hash64(0x3000u ^ (m->hist & 0xFFFF));
    m->cxt[3] = hash64(0x4000u ^ (m->hist & 0xFFFFFF));
    m->cxt[4] = hash64(0x5000u ^ (m->hist & 0xFFFFFFFFu));
    m->cxt[5] = hash64(0x6000u ^ (m->hist & 0xFFFFFFFFFFu));
    m->cxt[6] = hash64(0x7000u ^ ((m->hist & 0xFF0000u) >> 8) ^ (m->hist & 0xFF00u));
    m->cxt[7] = hash64(0x8000u ^ (m->hist & 0xFFFFFFFFFFu));
    m->cxt[8] = hash64(0x9000u ^ (m->hist & 0xFFFFFFFFFFFFu));
    if (m->ring && m->ringsz) {
        uint64_t a = 0, b = 0;
        size_t s1 = m->stride, s2 = m->stride * 2;
        if (s1 < m->ringsz) a = m->ring[(m->ringpos + m->ringsz - s1) % m->ringsz];
        if (s2 < m->ringsz) b = m->ring[(m->ringpos + m->ringsz - s2) % m->ringsz];
        m->cxt[9]  = hash64(0xA000u ^ (a << 8) ^ (m->hist & 0xFF));
        m->cxt[10] = hash64(0xB000u ^ (a << 16) ^ (b << 8) ^ (m->hist & 0xFF));

        m->ring[m->ringpos] = (uint8_t)c;
        m->ringpos = (m->ringpos + 1) % m->ringsz;
    }
}

static int cm_predict(CM *m, int bitpos, int partial) {
    int i, dot = 0;
    int sel = (bitpos << 5) | (partial & 31);   /* mixer weight selector */
    for (i = 0; i < NIN; ++i) {
        uint32_t h = m->cxt[i] ^ hash64((uint64_t)partial * 0x9E3779B1u + (uint64_t)bitpos);
        m->st[i] = STRETCH[m->t[i][h & m->mask].p >> 4];
        dot += m->st[i] * m->w[sel * NIN + i];
    }
    dot >>= 16;
    if (dot > 2047) dot = 2047;
    if (dot < -2047) dot = -2047;
    if (dot > 2047) dot = 2047;
    if (dot < -2047) dot = -2047;
    m->pr = squash(dot);
    m->apm_cxt = (partial & 0xFF) | ((int)(m->hist & 0xFF) << 8);
    {
        int pr2 = apm_apply(m->apm_cxt, m->pr, &m->apm_idx);
        m->pr = (m->pr + 3 * pr2) >> 2;
    }
    if (m->pr < 1) m->pr = 1;
    if (m->pr > 4095) m->pr = 4095;
    return m->pr;
}

#define WMIN (1 << 9)
#define WMAX (1 << 19)

static void cm_update(CM *m, int bit, int bitpos, int partial, int lr) {
    int i, err = (bit << 12) - m->pr;
    apm_update(m->apm_cxt, m->apm_idx, bit);
    int sel = (bitpos << 5) | (partial & 31);
    for (i = 0; i < NIN; ++i) {
        int w = m->w[sel * NIN + i] + ((m->st[i] * err * lr) >> 16);
        if (w < WMIN) w = WMIN;
        else if (w > WMAX) w = WMAX;
        m->w[sel * NIN + i] = w;
        uint32_t h = m->cxt[i] ^ hash64((uint64_t)partial * 0x9E3779B1u + (uint64_t)bitpos);
        Slot *s = &m->t[i][h & m->mask];
        int target = bit ? 65535 : 0;
        int d = target - (int)s->p;
        s->p = (uint16_t)((int)s->p + (d >> 5));
    }
}

/* ---- public API ------------------------------------------------------- */
int agm_cm_encode(const uint8_t *src, size_t n, uint32_t tbits, uint32_t arg_stride,
                  uint8_t **out, size_t *out_n) {
    CM m; Coder c;
    size_t i;
    int b, bp, partial;
    if (!src || !out || !out_n || !n) return -20;
    if (tbits < 16 || tbits > TBITS) tbits = TBITS;
    stretch_init();
    if (cm_init(&m, 1u << tbits, arg_stride)) { cm_free(&m); return -21; }
    c.buf = NULL; c.cap = c.n = 0; c.x1 = 0; c.x2 = 0xFFFFFFFFu; c.dec = 0;
    cm_newbyte(&m, 0);
    for (i = 0; i < n; ++i) {
        int ch = src[i];
        partial = 1;
        for (bp = 7; bp >= 0; --bp) {
            b = (ch >> bp) & 1;
            int p = cm_predict(&m, bp, partial);
            if (put(&c, b, p)) { cm_free(&m); free(c.buf); return -22; }
            cm_update(&m, b, bp, partial, 3);
            partial = (partial << 1) | b;
        }
        cm_newbyte(&m, ch);
    }
    /* flush */
    for (b = 0; b < 4; ++b) {
        if (c.n >= c.cap) {
            size_t nc = c.cap ? c.cap * 2 : 4096;
            uint8_t *nb = (uint8_t *)realloc(c.buf, nc);
            if (!nb) { cm_free(&m); free(c.buf); return -22; }
            c.buf = nb; c.cap = nc;
        }
        c.buf[c.n++] = (uint8_t)(c.x1 >> 24);
        c.x1 <<= 8;
    }
    cm_free(&m);
    *out = c.buf; *out_n = c.n;
    return 0;
}

int agm_cm_decode(const uint8_t *src, size_t src_n, size_t n, uint32_t tbits, uint32_t arg_stride,
                  uint8_t **out) {
    CM m; Coder c;
    size_t i;
    uint8_t *dst;
    int b, bp, partial;
    if (!src || !out || !n) return -20;
    if (tbits < 16 || tbits > TBITS) tbits = TBITS;
    stretch_init();
    if (cm_init(&m, 1u << tbits, arg_stride)) { cm_free(&m); return -21; }
    dst = (uint8_t *)malloc(n);
    if (!dst) { cm_free(&m); return -21; }
    c.buf = (uint8_t *)src; c.cap = src_n; c.n = 0; c.x1 = 0; c.x2 = 0xFFFFFFFFu; c.dec = 1;
    c.x = 0;
    for (b = 0; b < 4; ++b) c.x = (c.x << 8) | (c.n < c.cap ? c.buf[c.n++] : 0);
    cm_newbyte(&m, 0);
    for (i = 0; i < n; ++i) {
        int ch = 0;
        partial = 1;
        for (bp = 7; bp >= 0; --bp) {
            int p = cm_predict(&m, bp, partial);
            b = getbit(&c, p);
            cm_update(&m, b, bp, partial, 3);
            partial = (partial << 1) | b;
            ch |= b << bp;
        }
        dst[i] = (uint8_t)ch;
        cm_newbyte(&m, ch);
    }
    cm_free(&m);
    *out = dst;
    return 0;
}

void agm_cm_free(void *p) { free(p); }
