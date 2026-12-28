/* The x86-64 encoder. See x64.h for the interface. */
#include "x64.h"

#include <stdlib.h>
#include <string.h>

typedef enum {
    FIX_LABEL32,   /* a 32 bit displacement to a label */
    FIX_LABEL64,   /* a 64 bit address of a label */
    FIX_SYMBOL32,  /* a 32 bit displacement to an imported symbol */
    FIX_SYMBOL64,  /* a 64 bit address of an imported symbol */
} FixKind;

typedef struct {
    size_t at;       /* where the fixup is */
    FixKind kind;
    int label;       /* for the label kinds */
    int symbol;      /* index into the symbol table */
    int64_t addend;
} Fixup;

/* A name the code uses. */
typedef struct {
    char *name;
    int data;        /* the piece of data the program gives it, or -1 */
} Sym;

struct X64Asm {
    uint8_t *buf;
    size_t len, cap;

    int *labels;        /* offset of every label, -1 when unbound */
    int nlabels, clabels;

    Fixup *fixups;
    int nfixups, cfixups;

    Sym *symbols;       /* the names the code uses */
    int nsymbols, csymbols;
};

/* ------------------------------------------------------------------ grow */

static void need(X64Asm *a, size_t extra) {
    if (a->len + extra <= a->cap) return;
    size_t cap = a->cap ? a->cap : 256;
    while (cap < a->len + extra) cap *= 2;
    a->buf = realloc(a->buf, cap);
    if (!a->buf) abort();
    a->cap = cap;
}

X64Asm *x64_new(void) {
    X64Asm *a = calloc(1, sizeof(X64Asm));
    if (!a) abort();
    return a;
}

void x64_free(X64Asm *a) {
    if (!a) return;
    free(a->buf);
    free(a->labels);
    free(a->fixups);
    for (int i = 0; i < a->nsymbols; i++) free(a->symbols[i].name);
    free(a->symbols);
    free(a);
}

const uint8_t *x64_data(X64Asm *a, size_t *len) {
    if (len) *len = a->len;
    return a->buf;
}

size_t x64_here(X64Asm *a) { return a->len; }

void x64_u8(X64Asm *a, uint8_t v) { need(a, 1); a->buf[a->len++] = v; }

void x64_u32(X64Asm *a, uint32_t v) {
    x64_u8(a, (uint8_t)(v & 0xff));
    x64_u8(a, (uint8_t)((v >> 8) & 0xff));
    x64_u8(a, (uint8_t)((v >> 16) & 0xff));
    x64_u8(a, (uint8_t)((v >> 24) & 0xff));
}

void x64_u64(X64Asm *a, uint64_t v) {
    x64_u32(a, (uint32_t)(v & 0xffffffffu));
    x64_u32(a, (uint32_t)(v >> 32));
}

void x64_bytes(X64Asm *a, const void *p, size_t n) {
    need(a, n);
    memcpy(a->buf + a->len, p, n);
    a->len += n;
}

void x64_align(X64Asm *a, size_t n) {
    while (a->len % n) x64_u8(a, 0);
}

void x64_reserve(X64Asm *a, size_t n, size_t *at) {
    need(a, n);
    if (at) *at = a->len;
    a->len += n;
}

/* ---------------------------------------------------------------- labels */

int x64_label(X64Asm *a) {
    if (a->nlabels == a->clabels) {
        a->clabels = a->clabels ? a->clabels * 2 : 64;
        a->labels = realloc(a->labels, sizeof(int) * (size_t)a->clabels);
        if (!a->labels) abort();
    }
    a->labels[a->nlabels] = -1;
    return a->nlabels++;
}

void x64_bind(X64Asm *a, int label) {
    if (label < 0 || label >= a->nlabels) return;
    a->labels[label] = (int)a->len;
}

bool x64_bound(X64Asm *a, int label) {
    if (label < 0 || label >= a->nlabels) return false;
    return a->labels[label] >= 0;
}

static void add_fixup(X64Asm *a, size_t at, FixKind kind, int label, int symbol,
                      int64_t addend) {
    if (a->nfixups == a->cfixups) {
        a->cfixups = a->cfixups ? a->cfixups * 2 : 64;
        a->fixups = realloc(a->fixups, sizeof(Fixup) * (size_t)a->cfixups);
        if (!a->fixups) abort();
    }
    Fixup *f = &a->fixups[a->nfixups++];
    f->at = at;
    f->kind = kind;
    f->label = label;
    f->symbol = symbol;
    f->addend = addend;
}

void x64_fixup_label(X64Asm *a, size_t at, int label, int64_t addend) {
    add_fixup(a, at, FIX_LABEL32, label, -1, addend);
}

void x64_fixup_label64(X64Asm *a, size_t at, int label, int64_t addend) {
    add_fixup(a, at, FIX_LABEL64, label, -1, addend);
}

static int symbol_index(X64Asm *a, const char *sym) {
    for (int i = 0; i < a->nsymbols; i++) {
        if (strcmp(a->symbols[i].name, sym) == 0) return i;
    }
    if (a->nsymbols == a->csymbols) {
        a->csymbols = a->csymbols ? a->csymbols * 2 : 32;
        a->symbols = realloc(a->symbols, sizeof(Sym) * (size_t)a->csymbols);
        if (!a->symbols) abort();
    }
    a->symbols[a->nsymbols].name = strdup(sym);
    if (!a->symbols[a->nsymbols].name) abort();
    a->symbols[a->nsymbols].data = -1;
    return a->nsymbols++;
}

int x64_define_data(X64Asm *a, const char *sym, int data_index) {
    int i = symbol_index(a, sym);
    a->symbols[i].data = data_index;
    return i;
}

int x64_data_index(X64Asm *a, const char *sym) {
    int i = x64_symbol_index(a, sym);
    if (i < 0) return -1;
    return a->symbols[i].data;
}

void x64_fixup_symbol(X64Asm *a, size_t at, const char *sym, int64_t addend) {
    add_fixup(a, at, FIX_SYMBOL32, -1, symbol_index(a, sym), addend);
}

void x64_fixup_symbol64(X64Asm *a, size_t at, const char *sym, int64_t addend) {
    add_fixup(a, at, FIX_SYMBOL64, -1, symbol_index(a, sym), addend);
}

int x64_fixup_count(X64Asm *a) { return a->nfixups; }

bool x64_fixup(X64Asm *a, int index, X64Fixup *out) {
    if (index < 0 || index >= a->nfixups || !out) return false;
    const Fixup *f = &a->fixups[index];
    out->at = f->at;
    out->label = f->label;
    out->symbol = f->symbol;
    out->data = (f->symbol >= 0 && f->symbol < a->nsymbols)
                    ? a->symbols[f->symbol].data : -1;
    out->addend = f->addend;
    out->width = (f->kind == FIX_LABEL64 || f->kind == FIX_SYMBOL64) ? 64 : 32;
    return true;
}

int x64_symbol_index(X64Asm *a, const char *sym) {
    if (!sym) return -1;
    for (int i = 0; i < a->nsymbols; i++)
        if (strcmp(a->symbols[i].name, sym) == 0) return i;
    return -1;
}

int x64_label_offset(X64Asm *a, int label) {
    if (label < 0 || label >= a->nlabels) return -1;
    return a->labels[label];
}

void x64_patch32(X64Asm *a, size_t at, uint32_t v) {
    if (at + 4 > a->len) return;
    memcpy(a->buf + at, &v, 4);
}

void x64_patch64(X64Asm *a, size_t at, uint64_t v) {
    if (at + 8 > a->len) return;
    memcpy(a->buf + at, &v, 8);
}

int x64_symbol_count(X64Asm *a) { return a->nsymbols; }
const char *x64_symbol(X64Asm *a, int index) {
    if (index < 0 || index >= a->nsymbols) return NULL;
    return a->symbols[index].name;
}

/* ------------------------------------------------------------- encoding */

/* The REX prefix. It is written whenever the operation is 64 bits wide,
 * and whenever an extended register - one of r8 to r15 - is used. The
 * prefix comes after the mandatory prefix of a floating point
 * instruction, so it is written by the caller of this function. */
static void rex(X64Asm *a, int w, int r, int x, int b) {
    int v = 0x40 | (w ? 8 : 0) | (r >= 8 ? 4 : 0) | (x >= 8 ? 2 : 0) | (b >= 8 ? 1 : 0);
    if (v != 0x40) x64_u8(a, (uint8_t)v);
}

/* ModRM with a register operand. */
static void modrm_reg(X64Asm *a, int mod, int reg, int rm) {
    x64_u8(a, (uint8_t)(((mod & 3) << 6) | ((reg & 7) << 3) | (rm & 7)));
}

/* ModRM and the displacement of [base + disp]. A displacement of zero is
 * only free when the base is neither rbp nor r13, because then the
 * encoding would mean "relative to the instruction pointer". */
static void modrm_mem(X64Asm *a, int reg, int base, int32_t disp) {
    int b = base & 7;
    int mod;
    if (disp == 0 && b != 5) mod = 0;
    else if (disp >= -128 && disp <= 127) mod = 1;
    else mod = 2;
    if (b == 4) {
        /* rsp and r12 need a scale-index-base byte. */
        modrm_reg(a, mod, reg, 4);
        x64_u8(a, (uint8_t)(0x24)); /* scale 1, no index, base */
        if (mod == 1) x64_u8(a, (uint8_t)(int8_t)disp);
        else if (mod == 2) x64_u32(a, (uint32_t)disp);
    } else {
        modrm_reg(a, mod, reg, b);
        if (mod == 1) x64_u8(a, (uint8_t)(int8_t)disp);
        else if (mod == 2) x64_u32(a, (uint32_t)disp);
    }
}

/* A memory operand that is relative to the instruction pointer. */
static void modrm_rip(X64Asm *a, int reg, int32_t disp) {
    modrm_reg(a, 0, reg, 5);
    x64_u32(a, (uint32_t)disp);
}

void x64_mov_r64_r64(X64Asm *a, int dst, int src) {
    rex(a, 1, src, 0, dst);
    x64_u8(a, 0x89);
    modrm_reg(a, 3, src, dst);
}

void x64_mov_r32_r32(X64Asm *a, int dst, int src) {
    rex(a, 0, src, 0, dst);
    x64_u8(a, 0x89);
    modrm_reg(a, 3, src, dst);
}

void x64_mov_r64_imm64(X64Asm *a, int dst, uint64_t imm) {
    rex(a, 1, 0, 0, dst);
    x64_u8(a, (uint8_t)(0xb8 + (dst & 7)));
    x64_u64(a, imm);
}

void x64_mov_r32_imm32(X64Asm *a, int dst, uint32_t imm) {
    rex(a, 0, 0, 0, dst);
    x64_u8(a, (uint8_t)(0xb8 + (dst & 7)));
    x64_u32(a, imm);
}

void x64_mov_r64_imm32(X64Asm *a, int dst, int32_t imm) {
    rex(a, 1, 0, 0, dst);
    x64_u8(a, 0xc7);
    modrm_reg(a, 3, 0, dst);
    x64_u32(a, (uint32_t)imm);
}

void x64_mov_r64_mem(X64Asm *a, int dst, int base, int32_t disp) {
    rex(a, 1, dst, 0, base);
    x64_u8(a, 0x8b);
    modrm_mem(a, dst, base, disp);
}

void x64_mov_mem_r64(X64Asm *a, int base, int32_t disp, int src) {
    rex(a, 1, src, 0, base);
    x64_u8(a, 0x89);
    modrm_mem(a, src, base, disp);
}

void x64_mov_r64_rip(X64Asm *a, int dst, int32_t disp) {
    rex(a, 1, dst, 0, 0);
    x64_u8(a, 0x8b);
    modrm_rip(a, dst, disp);
}

/* A whole value: sixteen bytes, moved as one unit. */
void x64_movdqu_xmm_mem(X64Asm *a, int dst, int base, int32_t disp) {
    x64_u8(a, 0xf3);
    rex(a, 0, dst, 0, base);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x6f);
    modrm_mem(a, dst, base, disp);
}

void x64_movdqu_mem_xmm(X64Asm *a, int base, int32_t disp, int src) {
    x64_u8(a, 0xf3);
    rex(a, 0, src, 0, base);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x7f);
    modrm_mem(a, src, base, disp);
}

/* 66 REX.W 0F 6E /r is MOVQ xmm, r/m64: the vector register is the
 * source and the general register is the destination. */
void x64_movq_xmm_r64(X64Asm *a, int dst, int src) {
    x64_u8(a, 0x66);
    rex(a, 1, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x6e);
    modrm_reg(a, 3, dst, src);
}

/* 66 REX.W 0F 7E /r is MOVQ r/m64, xmm: the other way round. */
void x64_movq_r64_xmm(X64Asm *a, int dst, int src) {
    x64_u8(a, 0x66);
    rex(a, 1, src, 0, dst);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x7e);
    modrm_reg(a, 3, src, dst);
}

void x64_movq_xmm_xmm(X64Asm *a, int dst, int src) {
    x64_u8(a, 0xf3);
    rex(a, 0, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x7e);
    modrm_reg(a, 3, dst, src);
}

/* 66 0F 3A 16 /r ib is PEXTRD r/m32, xmm, imm8. */
void x64_pextrd_r32_xmm(X64Asm *a, int dst, int src, int index) {
    x64_u8(a, 0x66);
    rex(a, 0, src, 0, dst);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x3a);
    x64_u8(a, 0x16);
    modrm_reg(a, 3, src, dst);
    x64_u8(a, (uint8_t)index);
}

void x64_movsd_xmm_mem(X64Asm *a, int dst, int base, int32_t disp) {
    x64_u8(a, 0xf2);
    rex(a, 0, dst, 0, base);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x10);
    modrm_mem(a, dst, base, disp);
}

void x64_movsd_mem_xmm(X64Asm *a, int base, int32_t disp, int src) {
    x64_u8(a, 0xf2);
    rex(a, 0, src, 0, base);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x11);
    modrm_mem(a, src, base, disp);
}

void x64_movsd_xmm_xmm(X64Asm *a, int dst, int src) {
    x64_u8(a, 0xf2);
    rex(a, 0, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x10);
    modrm_reg(a, 3, dst, src);
}

/* The double that lies at the place of a name of the program. */
void x64_movsd_xmm_rip_symbol(X64Asm *a, int dst, const char *sym) {
    x64_u8(a, 0xf2);
    rex(a, 0, dst, 0, 0);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x10);
    modrm_rip(a, dst, 0);
    x64_fixup_symbol(a, x64_here(a) - 4, sym, 0);
}

/* ---------------------------------------------------------- arithmetic */

static void alu_r64(X64Asm *a, int op, int dst, int src) {
    rex(a, 1, src, 0, dst);
    x64_u8(a, (uint8_t)op);
    modrm_reg(a, 3, src, dst);
}

void x64_add_r64(X64Asm *a, int dst, int src) { alu_r64(a, 0x01, dst, src); }
void x64_sub_r64(X64Asm *a, int dst, int src) { alu_r64(a, 0x29, dst, src); }
void x64_and_r64(X64Asm *a, int dst, int src) { alu_r64(a, 0x21, dst, src); }
void x64_or_r64(X64Asm *a, int dst, int src) { alu_r64(a, 0x09, dst, src); }
void x64_xor_r64(X64Asm *a, int dst, int src) { alu_r64(a, 0x31, dst, src); }

void x64_imul_r64(X64Asm *a, int dst, int src) {
    rex(a, 1, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0xaf);
    modrm_reg(a, 3, dst, src);
}

/* The multiplication of a register by a number written in the
 * instruction. */
void x64_imul_r64_imm32(X64Asm *a, int dst, int32_t imm) {
    rex(a, 1, dst, 0, dst);
    x64_u8(a, 0x69);
    modrm_reg(a, 3, dst, dst);
    x64_u32(a, (uint32_t)imm);
}

void x64_cmp_r64(X64Asm *a, int dst, int src) {
    rex(a, 1, src, 0, dst);
    x64_u8(a, 0x39);
    modrm_reg(a, 3, src, dst);
}

/* The arithmetic of a register and a number written in the instruction.
 * A small number travels in a byte, a larger one in four bytes; the
 * sign of the byte is carried into the sixty-four bits. */
static void alu_r64_imm(X64Asm *a, int op, int dst, int32_t imm) {
    rex(a, 1, 0, 0, dst);
    if (imm >= -128 && imm <= 127) {
        x64_u8(a, 0x83);
        modrm_reg(a, 3, op, dst);
        x64_u8(a, (uint8_t)(int8_t)imm);
    } else {
        x64_u8(a, 0x81);
        modrm_reg(a, 3, op, dst);
        x64_u32(a, (uint32_t)imm);
    }
}

void x64_cmp_r64_imm32(X64Asm *a, int dst, int32_t imm) { alu_r64_imm(a, 7, dst, imm); }
void x64_add_r64_imm32(X64Asm *a, int dst, int32_t imm) { alu_r64_imm(a, 0, dst, imm); }
void x64_sub_r64_imm32(X64Asm *a, int dst, int32_t imm) { alu_r64_imm(a, 5, dst, imm); }

void x64_idiv_r64(X64Asm *a, int reg) {
    rex(a, 1, 0, 0, reg);
    x64_u8(a, 0xf7);
    modrm_reg(a, 3, 7, reg);
}

void x64_neg_r64(X64Asm *a, int reg) {
    rex(a, 1, 0, 0, reg);
    x64_u8(a, 0xf7);
    modrm_reg(a, 3, 3, reg);
}

void x64_mov_m64_imm32(X64Asm *a, int base, int32_t disp, uint32_t imm) {
    rex(a, 1, 0, 0, base);
    x64_u8(a, 0xc7);
    modrm_mem(a, 0, base, disp);
    x64_u32(a, imm);
}

void x64_test_r64(X64Asm *a, int dst, int src) {
    rex(a, 1, src, 0, dst);
    x64_u8(a, 0x85);
    modrm_reg(a, 3, src, dst);
}

static void sse_arith(X64Asm *a, int op, int dst, int src) {
    x64_u8(a, 0xf2);
    rex(a, 0, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, (uint8_t)op);
    modrm_reg(a, 3, dst, src);
}

void x64_addsd(X64Asm *a, int dst, int src) { sse_arith(a, 0x58, dst, src); }
void x64_subsd(X64Asm *a, int dst, int src) { sse_arith(a, 0x5c, dst, src); }
void x64_mulsd(X64Asm *a, int dst, int src) { sse_arith(a, 0x59, dst, src); }
void x64_divsd(X64Asm *a, int dst, int src) { sse_arith(a, 0x5e, dst, src); }

void x64_ucomisd(X64Asm *a, int dst, int src) {
    x64_u8(a, 0x66);
    rex(a, 0, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x2e);
    modrm_reg(a, 3, dst, src);
}

void x64_xorpd(X64Asm *a, int dst, int src) {
    x64_u8(a, 0x66);
    rex(a, 0, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x57);
    modrm_reg(a, 3, dst, src);
}

void x64_cvtsi2sd(X64Asm *a, int dst, int src) {
    x64_u8(a, 0xf2);
    rex(a, 1, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x2a);
    modrm_reg(a, 3, dst, src);
}

void x64_cvttsd2si(X64Asm *a, int dst, int src) {
    x64_u8(a, 0xf2);
    rex(a, 1, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0x2c);
    modrm_reg(a, 3, dst, src);
}

void x64_setcc(X64Asm *a, int cc, int dst) {
    rex(a, 0, 0, 0, dst);
    x64_u8(a, 0x0f);
    x64_u8(a, (uint8_t)(0x90 + (cc & 15)));
    modrm_reg(a, 3, 0, dst);
}

/* 0F B6 /r is MOVZX r64, r/m8. */
void x64_movzx_r64_r8(X64Asm *a, int dst, int src) {
    rex(a, 1, dst, 0, src);
    x64_u8(a, 0x0f);
    x64_u8(a, 0xb6);
    modrm_reg(a, 3, dst, src);
}

void x64_setcc_z(X64Asm *a, int cc, int dst) {
    x64_setcc(a, cc, dst);
    x64_movzx_r64_r8(a, dst, dst);
}

void x64_cqo(X64Asm *a) {
    rex(a, 1, 0, 0, 0);
    x64_u8(a, 0x99);
}

/* -------------------------------------------------------------- control */

void x64_jmp(X64Asm *a, int label) {
    x64_u8(a, 0xe9);
    size_t at = x64_here(a);
    x64_u32(a, 0);
    x64_fixup_label(a, at, label, 0);
}

void x64_jcc(X64Asm *a, int cc, int label) {
    x64_u8(a, 0x0f);
    x64_u8(a, (uint8_t)(0x80 + (cc & 15)));
    size_t at = x64_here(a);
    x64_u32(a, 0);
    x64_fixup_label(a, at, label, 0);
}

void x64_call_label(X64Asm *a, int label) {
    x64_u8(a, 0xe8);
    size_t at = x64_here(a);
    x64_u32(a, 0);
    x64_fixup_label(a, at, label, 0);
}

void x64_call_symbol(X64Asm *a, const char *sym) {
    x64_u8(a, 0xe8);
    size_t at = x64_here(a);
    x64_u32(a, 0);
    x64_fixup_symbol(a, at, sym, 0);
}

void x64_call_r64(X64Asm *a, int reg) {
    rex(a, 0, 0, 0, reg);
    x64_u8(a, 0xff);
    modrm_reg(a, 3, 2, reg);
}

void x64_ret(X64Asm *a) { x64_u8(a, 0xc3); }

void x64_lea_r64(X64Asm *a, int dst, int base, int32_t disp) {
    rex(a, 1, dst, 0, base);
    x64_u8(a, 0x8d);
    modrm_mem(a, dst, base, disp);
}

void x64_lea_r64_rip(X64Asm *a, int dst, int32_t disp) {
    rex(a, 1, dst, 0, 0);
    x64_u8(a, 0x8d);
    modrm_rip(a, dst, disp);
}

void x64_lea_r64_rip_label(X64Asm *a, int dst, int label) {
    x64_lea_r64_rip(a, dst, 0);
    x64_fixup_label(a, x64_here(a) - 4, label, 0);
}

void x64_lea_r64_rip_symbol(X64Asm *a, int dst, const char *sym) {
    x64_lea_r64_rip(a, dst, 0);
    x64_fixup_symbol(a, x64_here(a) - 4, sym, 0);
}

void x64_mov_r64_abs_symbol(X64Asm *a, int dst, const char *sym) {
    x64_u8(a, 0x48);
    x64_u8(a, (uint8_t)(0xb8 + (dst & 7)));
    size_t at = x64_here(a);
    x64_u64(a, 0);
    x64_fixup_symbol64(a, at, sym, 0);
}

void x64_push_r64(X64Asm *a, int reg) {
    rex(a, 0, 0, 0, reg);
    x64_u8(a, (uint8_t)(0x50 + (reg & 7)));
}

void x64_pop_r64(X64Asm *a, int reg) {
    rex(a, 0, 0, 0, reg);
    x64_u8(a, (uint8_t)(0x58 + (reg & 7)));
}
