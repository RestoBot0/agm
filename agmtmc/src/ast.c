/* AGMtMC abstract syntax tree helpers.
 *
 * The tree is shared by the parser, the compiler, the contract evaluator
 * and the ahead-of-time backend, so its lifetime rules and its on-disk
 * encoding live in a file of their own.
 */
#include "agmtmc.h"

#include <stdlib.h>
#include <string.h>

Node *agmt_node_clone(const Node *n) {
    if (!n) return NULL;
    Node *c = agmt_xmalloc(sizeof(Node));
    memset(c, 0, sizeof(*c));
    c->kind = n->kind;
    c->line = n->line;
    c->ival = n->ival;
    c->fval = n->fval;
    c->op = n->op;
    if (n->sval) c->sval = agmt_xstrdup(n->sval);
    if (n->name) c->name = agmt_xstrdup(n->name);
    c->nkids = n->nkids;
    if (n->nkids > 0) {
        c->kids = agmt_xmalloc(sizeof(Node *) * (size_t)n->nkids);
        for (int i = 0; i < n->nkids; i++) c->kids[i] = agmt_node_clone(n->kids[i]);
    }
    c->a = agmt_node_clone(n->a);
    c->b = agmt_node_clone(n->b);
    c->c = agmt_node_clone(n->c);
    return c;
}

void agmt_node_free(Node *n) {
    if (!n) return;
    for (int i = 0; i < n->nkids; i++) agmt_node_free(n->kids[i]);
    agmt_node_free(n->a);
    agmt_node_free(n->b);
    agmt_node_free(n->c);
    free(n->sval);
    free(n->name);
    free(n->kids);
    free(n);
}

/* ------------------------------------------------------------- encoding */

typedef struct {
    unsigned char *p;
    size_t len, cap;
} AstBuf;

static void ab_need(AstBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < b->len + extra) cap *= 2;
    b->p = agmt_xrealloc(b->p, cap);
    b->cap = cap;
}

static void ab_u8(AstBuf *b, unsigned v) {
    ab_need(b, 1);
    b->p[b->len++] = (unsigned char)(v & 0xFF);
}

static void ab_u32(AstBuf *b, uint32_t v) {
    for (int i = 0; i < 4; i++) ab_u8(b, (v >> (8 * i)) & 0xFF);
}

static void ab_i32(AstBuf *b, int32_t v) { ab_u32(b, (uint32_t)v); }

static void ab_i64(AstBuf *b, int64_t v) {
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++) ab_u8(b, (unsigned)((u >> (8 * i)) & 0xFF));
}

static void ab_f64(AstBuf *b, double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    ab_i64(b, (int64_t)u);
}

static void ab_str(AstBuf *b, const char *s) {
    if (!s) { ab_u8(b, 0); return; }
    ab_u8(b, 1);
    uint32_t n = (uint32_t)strlen(s);
    ab_u32(b, n);
    ab_need(b, n);
    memcpy(b->p + b->len, s, n);
    b->len += n;
}

static void encode_node(AstBuf *b, const Node *n) {
    if (!n) { ab_u8(b, 0); return; }
    ab_u8(b, 1);
    ab_u8(b, (unsigned)n->kind);
    ab_i32(b, n->line);
    ab_i64(b, n->ival);
    ab_f64(b, n->fval);
    ab_i32(b, n->op);
    ab_str(b, n->sval);
    ab_str(b, n->name);
    ab_u32(b, (uint32_t)n->nkids);
    for (int i = 0; i < n->nkids; i++) encode_node(b, n->kids[i]);
    encode_node(b, n->a);
    encode_node(b, n->b);
    encode_node(b, n->c);
}

/* Encodes a tree into a self-contained buffer. The caller owns the result
 * and frees it with free(). */
char *agmt_ast_encode(const Node *n, size_t *out_len) {
    AstBuf b;
    memset(&b, 0, sizeof(b));
    encode_node(&b, n);
    if (out_len) *out_len = b.len;
    return (char *)b.p;
}

/* ------------------------------------------------------------- decoding */

typedef struct {
    const unsigned char *p;
    size_t len, pos;
    int bad;
} AstRd;

static unsigned ar_u8(AstRd *r) {
    if (r->pos >= r->len) { r->bad = 1; return 0; }
    return r->p[r->pos++];
}

static uint32_t ar_u32(AstRd *r) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)ar_u8(r) << (8 * i);
    return v;
}

static int32_t ar_i32(AstRd *r) { return (int32_t)ar_u32(r); }

static int64_t ar_i64(AstRd *r) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)ar_u8(r) << (8 * i);
    return (int64_t)v;
}

static double ar_f64(AstRd *r) {
    uint64_t u = (uint64_t)ar_i64(r);
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static char *ar_str(AstRd *r) {
    if (!ar_u8(r)) return NULL;
    uint32_t n = ar_u32(r);
    if (r->pos + n > r->len) { r->bad = 1; return NULL; }
    char *s = agmt_xmalloc((size_t)n + 1);
    memcpy(s, r->p + r->pos, n);
    s[n] = 0;
    r->pos += n;
    return s;
}

static Node *decode_node(AstRd *r) {
    if (!ar_u8(r)) return NULL;
    Node *n = agmt_xmalloc(sizeof(Node));
    memset(n, 0, sizeof(*n));
    n->kind = (NodeKind)ar_u8(r);
    n->line = ar_i32(r);
    n->ival = ar_i64(r);
    n->fval = ar_f64(r);
    n->op = ar_i32(r);
    n->sval = ar_str(r);
    n->name = ar_str(r);
    uint32_t nkids = ar_u32(r);
    if (nkids > 0) {
        n->kids = agmt_xmalloc(sizeof(Node *) * (size_t)nkids);
        for (uint32_t i = 0; i < nkids; i++) n->kids[i] = decode_node(r);
    }
    n->nkids = (int)nkids;
    n->a = decode_node(r);
    n->b = decode_node(r);
    n->c = decode_node(r);
    return n;
}

Node *agmt_ast_decode(const char *data, size_t len) {
    AstRd r;
    r.p = (const unsigned char *)data;
    r.len = len;
    r.pos = 0;
    r.bad = 0;
    Node *n = decode_node(&r);
    if (r.bad) {
        agmt_node_free(n);
        return NULL;
    }
    return n;
}
