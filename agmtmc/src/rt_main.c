/* Runtime entry point for ahead-of-time compiled AGMtMC programs.
 *
 * The generated translation unit embeds the compiled module as a byte blob
 * and calls `agmt_rt_main`. This file rebuilds the module from that blob
 * and runs it on the ordinary virtual machine, so a natively built program
 * has exactly the same semantics as `agmtmc run`.
 */
#include "agmtmc.h"

#include <stdlib.h>
#include <string.h>

/* The path of the program that was compiled ahead of time, used to make
 * runtime error messages look the same as the ones from `agmtmc run`. */
static char *g_prog_path = NULL;

/* ------------------------------------------------------------- byte reader */

typedef struct {
    const unsigned char *p;
    size_t len, pos;
    int bad;
} Rd;

static void rd_need(Rd *r, size_t n) {
    if (r->pos + n > r->len) { r->bad = 1; r->pos = r->len; }
}

static unsigned rd_u8(Rd *r) {
    rd_need(r, 1);
    return r->p[r->pos++];
}

static uint32_t rd_u32(Rd *r) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)rd_u8(r) << (8 * i);
    return v;
}

static int32_t rd_i32(Rd *r) { return (int32_t)rd_u32(r); }

static int64_t rd_i64(Rd *r) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)rd_u8(r) << (8 * i);
    return (int64_t)v;
}

static double rd_f64(Rd *r) {
    uint64_t u = (uint64_t)rd_i64(r);
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static char *rd_str(Rd *r) {
    uint32_t n = rd_u32(r);
    if (n == 0xFFFFFFFFu) return NULL;
    rd_need(r, n);
    char *s = agmt_xmalloc((size_t)n + 1);
    memcpy(s, r->p + r->pos, n);
    s[n] = 0;
    r->pos += n;
    return s;
}

/* --------------------------------------------------------- value decoding */

static AgmValue decode_value(Rd *r) {
    unsigned t = rd_u8(r);
    switch (t) {
        case AGM_NIL: return agm_nil();
        case AGM_BOOL: return agm_bool(rd_u8(r) != 0);
        case AGM_INT: return agm_int(rd_i64(r));
        case AGM_FLOAT: return agm_float(rd_f64(r));
        case AGM_STR:
        case AGM_BYTES: {
            uint32_t n = rd_u32(r);
            rd_need(r, n);
            AgmValue v = agm_strn((const char *)(r->p + r->pos), n);
            r->pos += n;
            if (t == AGM_BYTES) v.t = AGM_BYTES;
            return v;
        }
        case AGM_TUPLE: {
            uint32_t n = rd_u32(r);
            AgmValue v = agm_tuple();
            v.u.tuple->items = agmt_xmalloc(sizeof(AgmValue) * (size_t)(n ? n : 1));
            for (uint32_t i = 0; i < n && !r->bad; i++) {
                v.u.tuple->items[i] = decode_value(r);
            }
            v.u.tuple->len = n;
            return v;
        }
        default:
            r->bad = 1;
            return agm_nil();
    }
}

/* ------------------------------------------------------- module decoding */

static Func *decode_func(Rd *r) {
    Func *fn = agmt_xmalloc(sizeof(Func));
    memset(fn, 0, sizeof(*fn));
    fn->name = rd_str(r);

    uint32_t ncode = rd_u32(r);
    fn->code = agmt_xmalloc(sizeof(Instr) * (size_t)(ncode ? ncode : 1));
    fn->len = (int)ncode;
    fn->cap = (int)ncode;
    for (uint32_t i = 0; i < ncode && !r->bad; i++) {
        Instr *in = &fn->code[i];
        in->op = (OpCode)rd_u8(r);
        in->a = rd_i32(r);
        in->b = rd_i32(r);
        in->i = rd_i64(r);
        in->f = rd_f64(r);
        in->s = rd_str(r);
        in->line = rd_i32(r);
    }

    fn->nlocals = (int)rd_u32(r);
    fn->nparams = (int)rd_u32(r);
    fn->ndefaults = (int)rd_u32(r);
    fn->def_idx = agmt_xmalloc(sizeof(int) * (size_t)(fn->ndefaults ? fn->ndefaults : 1));
    for (int i = 0; i < fn->ndefaults; i++) fn->def_idx[i] = rd_i32(r);

    fn->nparam_names = (int)rd_u32(r);
    fn->param_names = agmt_xmalloc(sizeof(char *) * (size_t)(fn->nparam_names ? fn->nparam_names : 1));
    for (int i = 0; i < fn->nparam_names; i++) fn->param_names[i] = rd_str(r);

    uint32_t ncaptured = rd_u32(r);
    fn->captured = agmt_xmalloc(sizeof(bool) * (size_t)(ncaptured ? ncaptured : 1));
    for (uint32_t i = 0; i < ncaptured; i++) fn->captured[i] = rd_u8(r) != 0;

    fn->nupvals = (int)rd_u32(r);
    fn->up_kind = agmt_xmalloc(sizeof(int) * (size_t)(fn->nupvals ? fn->nupvals : 1));
    fn->up_idx = agmt_xmalloc(sizeof(int) * (size_t)(fn->nupvals ? fn->nupvals : 1));
    for (int i = 0; i < fn->nupvals; i++) fn->up_kind[i] = rd_i32(r);
    for (int i = 0; i < fn->nupvals; i++) fn->up_idx[i] = rd_i32(r);
    if (fn->nupvals > 0) {
        fn->up_names = agmt_xmalloc(sizeof(char *) * (size_t)fn->nupvals);
        for (int i = 0; i < fn->nupvals; i++) fn->up_names[i] = rd_str(r);
    }

    uint32_t nreq = rd_u32(r);
    if (nreq) {
        rd_need(r, nreq);
        fn->contract_requires = agmt_ast_decode((const char *)(r->p + r->pos), nreq);
        r->pos += nreq;
    }
    uint32_t nens = rd_u32(r);
    if (nens) {
        rd_need(r, nens);
        fn->contract_ensures = agmt_ast_decode((const char *)(r->p + r->pos), nens);
        r->pos += nens;
    }
    return fn;
}

static Module *decode_module(Rd *r) {
    char magic[4];
    rd_need(r, 4);
    memcpy(magic, r->p + r->pos, 4);
    r->pos += 4;
    if (memcmp(magic, "AGMT", 4) != 0) return NULL;
    uint32_t version = rd_u32(r);
    if (version != 1) return NULL;

    Module *mod = agmt_xmalloc(sizeof(Module));
    memset(mod, 0, sizeof(*mod));
    mod->entry = (int)rd_u32(r);
    mod->entry_name = rd_str(r);
    g_prog_path = rd_str(r);

    uint32_t nfuncs = rd_u32(r);
    mod->funcs = agmt_xmalloc(sizeof(Func *) * (size_t)(nfuncs ? nfuncs : 1));
    mod->cfuncs = (int)nfuncs;
    for (uint32_t i = 0; i < nfuncs && !r->bad; i++) mod->funcs[i] = decode_func(r);
    mod->nfuncs = (int)nfuncs;

    uint32_t nconsts = rd_u32(r);
    mod->consts = agmt_xmalloc(sizeof(AgmValue) * (size_t)(nconsts ? nconsts : 1));
    mod->cconsts = (int)nconsts;
    for (uint32_t i = 0; i < nconsts && !r->bad; i++) mod->consts[i] = decode_value(r);
    mod->nconsts = (int)nconsts;

    uint32_t nnames = rd_u32(r);
    mod->names = agmt_xmalloc(sizeof(char *) * (size_t)(nnames ? nnames : 1));
    mod->cnames = (int)nnames;
    for (uint32_t i = 0; i < nnames; i++) mod->names[i] = rd_str(r);
    mod->nnames = (int)nnames;

    uint32_t nglobals = rd_u32(r);
    mod->gslots = agmt_xmalloc(sizeof(int) * (size_t)(nglobals ? nglobals : 1));
    mod->gmap = agmt_xmalloc(sizeof(int) * (size_t)(nnames ? nnames : 1));
    mod->cglobals = (int)nglobals;
    for (uint32_t i = 0; i < nglobals; i++) mod->gslots[i] = rd_i32(r);
    mod->nglobals = (int)nglobals;
    for (uint32_t i = 0; i < nnames; i++) mod->gmap[i] = -1;
    for (int i = 0; i < mod->nglobals; i++) {
        int idx = mod->gslots[i];
        if (idx >= 0 && idx < mod->nnames) mod->gmap[idx] = i;
    }
    return mod;
}

/* --------------------------------------------------------------- entry point */

int agmt_rt_main(const unsigned char *blob, unsigned long len) {
    Rd r;
    r.p = blob;
    r.len = (size_t)len;
    r.pos = 0;
    r.bad = 0;

    Module *mod = decode_module(&r);
    if (!mod || r.bad) {
        fprintf(stderr, "agmtmc: the compiled program image is damaged\n");
        if (mod) { agmt_module_dispose(mod); free(mod); }
        return 2;
    }

    AgmCtx *ctx = agmt_ctx_new();
    int rc = agmt_exec(ctx, mod);
    if (rc != 0 && ctx->error) {
        if (g_prog_path) fprintf(stderr, "agmtmc: %s: %s\n", g_prog_path, ctx->error);
        else fprintf(stderr, "agmtmc: %s\n", ctx->error);
    }
    agmt_ctx_free(ctx);
    agmt_module_dispose(mod);
    free(mod);
    agmt_builtin_cleanup();
    return rc == 0 ? 0 : 1;
}
