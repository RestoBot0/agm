/* AGMtMC ahead-of-time backend.
 *
 * The backend serialises the *compiled* module - bytecode, constants, name
 * pools and contract sources - into a compact binary blob and writes a C
 * translation unit that embeds that blob. Linking the translation unit with
 * the AGMtMC runtime produces a self-contained native executable.
 *
 * What this buys is exactly what an ahead-of-time step can buy for a
 * bytecode language: the lexer, the parser and the compiler never run
 * again. The program still executes on the same virtual machine, so the
 * semantics are bit-for-bit the semantics of `agmtmc run`.
 *
 * The blob format is deliberately simple and explicit rather than clever:
 *
 *   magic "AGMT" | version | entry | entry_name
 *   nfuncs, then for every function:
 *       name, code, locals, params, defaults, cells, upvalues, contracts
 *   module constants, module names, global slots
 */
#include "agmtmc.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- byte buffer */

typedef struct {
    unsigned char *p;
    size_t len, cap;
} Buf;

static void buf_need(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra) cap *= 2;
    b->p = agmt_xrealloc(b->p, cap);
    b->cap = cap;
}

static void buf_bytes(Buf *b, const void *data, size_t n) {
    buf_need(b, n);
    if (n) memcpy(b->p + b->len, data, n);
    b->len += n;
}

static void buf_u8(Buf *b, unsigned v) {
    buf_need(b, 1);
    b->p[b->len++] = (unsigned char)(v & 0xFF);
}

static void buf_u32(Buf *b, uint32_t v) {
    buf_u8(b, v & 0xFF);
    buf_u8(b, (v >> 8) & 0xFF);
    buf_u8(b, (v >> 16) & 0xFF);
    buf_u8(b, (v >> 24) & 0xFF);
}

static void buf_i32(Buf *b, int32_t v) { buf_u32(b, (uint32_t)v); }

static void buf_i64(Buf *b, int64_t v) {
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++) buf_u8(b, (unsigned)((u >> (8 * i)) & 0xFF));
}

static void buf_f64(Buf *b, double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    buf_i64(b, (int64_t)u);
}

static void buf_str(Buf *b, const char *s) {
    if (!s) { buf_u32(b, 0xFFFFFFFFu); return; }
    uint32_t n = (uint32_t)strlen(s);
    buf_u32(b, n);
    buf_bytes(b, s, n);
}

/* --------------------------------------------------------- value encoding */

static void encode_value(Buf *b, AgmValue v) {
    buf_u8(b, (unsigned)v.t);
    switch (v.t) {
        case AGM_NIL: break;
        case AGM_BOOL: buf_u8(b, v.u.i ? 1u : 0u); break;
        case AGM_INT: buf_i64(b, v.u.i); break;
        case AGM_FLOAT: buf_f64(b, v.u.f); break;
        case AGM_STR:
        case AGM_BYTES:
            buf_u32(b, (uint32_t)v.u.str->len);
            buf_bytes(b, v.u.str->p, v.u.str->len);
            break;
        case AGM_TUPLE: {
            buf_u32(b, (uint32_t)v.u.tuple->len);
            for (size_t i = 0; i < v.u.tuple->len; i++) encode_value(b, v.u.tuple->items[i]);
            break;
        }
        default:
            /* Only literal constants reach the pool; anything else is a
             * compile-time error rather than a silently wrong program. */
            buf_u8(b, 0xFF);
            break;
    }
}

/* --------------------------------------------------------------- encoding */

static void encode_func(Buf *b, Func *fn) {
    buf_str(b, fn->name);
    buf_u32(b, (uint32_t)fn->len);
    for (int i = 0; i < fn->len; i++) {
        Instr *in = &fn->code[i];
        buf_u8(b, (unsigned)in->op);
        buf_i32(b, in->a);
        buf_i32(b, in->b);
        buf_i64(b, in->i);
        buf_f64(b, in->f);
        buf_str(b, in->s);
        buf_i32(b, in->line);
    }
    buf_u32(b, (uint32_t)fn->nlocals);
    buf_u32(b, (uint32_t)fn->nparams);
    buf_u32(b, (uint32_t)fn->ndefaults);
    for (int i = 0; i < fn->ndefaults; i++) buf_i32(b, fn->def_idx[i]);
    buf_u32(b, (uint32_t)fn->nparam_names);
    for (int i = 0; i < fn->nparam_names; i++) buf_str(b, fn->param_names[i]);
    buf_u32(b, (uint32_t)fn->nlocals);
    for (int i = 0; i < fn->nlocals; i++) buf_u8(b, fn->captured && fn->captured[i] ? 1u : 0u);
    buf_u32(b, (uint32_t)fn->nupvals);
    for (int i = 0; i < fn->nupvals; i++) buf_i32(b, fn->up_kind[i]);
    for (int i = 0; i < fn->nupvals; i++) buf_i32(b, fn->up_idx[i]);
    for (int i = 0; i < fn->nupvals; i++) buf_str(b, fn->up_names ? fn->up_names[i] : NULL);
    /* Contracts travel as trees, not as text, so that a compiled program
     * does not need the lexer or the parser at all. */
    size_t n = 0;
    char *enc = agmt_ast_encode(fn->contract_requires, &n);
    buf_u32(b, (uint32_t)n);
    buf_bytes(b, enc, n);
    free(enc);
    enc = agmt_ast_encode(fn->contract_ensures, &n);
    buf_u32(b, (uint32_t)n);
    buf_bytes(b, enc, n);
    free(enc);
}

static void encode_module(Buf *b, Module *mod, const char *source_path) {
    buf_bytes(b, "AGMT", 4);
    buf_u32(b, 1); /* format version */
    buf_u32(b, (uint32_t)mod->entry);
    buf_str(b, mod->entry_name);
    buf_str(b, source_path);

    buf_u32(b, (uint32_t)mod->nfuncs);
    for (int i = 0; i < mod->nfuncs; i++) encode_func(b, mod->funcs[i]);

    buf_u32(b, (uint32_t)mod->nconsts);
    for (int i = 0; i < mod->nconsts; i++) encode_value(b, mod->consts[i]);

    buf_u32(b, (uint32_t)mod->nnames);
    for (int i = 0; i < mod->nnames; i++) buf_str(b, mod->names[i]);

    buf_u32(b, (uint32_t)mod->nglobals);
    for (int i = 0; i < mod->nglobals; i++) buf_i32(b, mod->gslots[i]);
}

/* ----------------------------------------------------------------- emitter */

static void write_c_array(FILE *f, const unsigned char *data, size_t n) {
    fputs("static const unsigned char agmt_blob[] = {", f);
    for (size_t i = 0; i < n; i++) {
        if (i % 16 == 0) fputs("\n    ", f);
        fprintf(f, "0x%02X,", data[i]);
    }
    fputs("\n};\n", f);
}

bool agmt_aot_emit(Program *prog, AgmCtx *ctx, Module *mod, const char *out_c,
                   char *err, size_t errlen) {
    (void)prog;
    if (!mod) {
        snprintf(err, errlen, "nothing to compile");
        return false;
    }
    if (mod->nfuncs == 0) {
        snprintf(err, errlen, "the module has no entry point");
        return false;
    }
    Buf b;
    memset(&b, 0, sizeof(b));
    encode_module(&b, mod, prog ? prog->source_path : NULL);

    FILE *f = fopen(out_c, "wb");
    if (!f) {
        snprintf(err, errlen, "cannot write %s", out_c);
        free(b.p);
        return false;
    }
    fputs("/* Generated by agmtmc -- ahead-of-time compiled AGMtMC program. */\n", f);
    fputs("#include \"agmtmc.h\"\n\n", f);
    fputs("int agmt_rt_main(const unsigned char *blob, unsigned long len);\n\n", f);
    write_c_array(f, b.p, b.len);
    fputs("\nint main(int argc, char **argv) {\n", f);
    fputs("    (void)argc; (void)argv;\n", f);
    fprintf(f, "    return agmt_rt_main(agmt_blob, (unsigned long)sizeof(agmt_blob));\n");
    fputs("}\n", f);
    fclose(f);
    free(b.p);
    (void)ctx;
    return true;
}
