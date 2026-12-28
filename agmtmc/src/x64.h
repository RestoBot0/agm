/* A small x86-64 assembler.
 *
 * The native backend of AGMtMC writes machine code directly, so it needs
 * an encoder. This is it: the subset of the instruction set that the
 * backend emits, with labels and fixups.
 *
 * The registers use the numbering of the instruction set: 0 is rax, 1 is
 * rcx, 2 is rdx, 3 is rbx, 4 is rsp, 5 is rbp, 6 is rsi, 7 is rdi, and
 * 8 to 15 are r8 to r15. The vector registers are xmm0 to xmm15.
 */
#ifndef AGMTMC_X64_H
#define AGMTMC_X64_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct X64Asm X64Asm;

/* General purpose registers. */
#define X64_RAX 0
#define X64_RCX 1
#define X64_RDX 2
#define X64_RBX 3
#define X64_RSP 4
#define X64_RBP 5
#define X64_RSI 6
#define X64_RDI 7
#define X64_R8  8
#define X64_R9  9
#define X64_R10 10
#define X64_R11 11
#define X64_R12 12
#define X64_R13 13
#define X64_R14 14
#define X64_R15 15

/* The vector registers: xmm0 to xmm15. */
#define X64_XMM0 0
#define X64_XMM1 1
#define X64_XMM2 2
#define X64_XMM3 3
#define X64_XMM4 4
#define X64_XMM5 5
#define X64_XMM6 6
#define X64_XMM7 7
#define X64_XMM8 8
#define X64_XMM9 9
#define X64_XMM10 10
#define X64_XMM11 11
#define X64_XMM12 12
#define X64_XMM13 13
#define X64_XMM14 14
#define X64_XMM15 15

/* Condition codes, in the order of the instruction set. */
enum {
    X64_O, X64_NO, X64_B, X64_AE, X64_E, X64_NE, X64_BE, X64_A,
    X64_S, X64_NS, X64_P, X64_NP, X64_L, X64_GE, X64_LE, X64_G
};

X64Asm *x64_new(void);
void x64_free(X64Asm *a);

/* The bytes written so far. */
const uint8_t *x64_data(X64Asm *a, size_t *len);
size_t x64_here(X64Asm *a);

/* Raw output. */
void x64_u8(X64Asm *a, uint8_t v);
void x64_u32(X64Asm *a, uint32_t v);
void x64_u64(X64Asm *a, uint64_t v);
void x64_bytes(X64Asm *a, const void *p, size_t n);
void x64_align(X64Asm *a, size_t n);
void x64_reserve(X64Asm *a, size_t n, size_t *at); /* n bytes of room, patched later */

/* Labels. A label is a small integer; a fixup names one. */
int x64_label(X64Asm *a);
void x64_bind(X64Asm *a, int label);
bool x64_bound(X64Asm *a, int label);

/* Fixups: a place in the buffer that is filled in when the target is
 * known. `addend` is added to the target address. */
void x64_fixup_label(X64Asm *a, size_t at, int label, int64_t addend);
void x64_fixup_label64(X64Asm *a, size_t at, int label, int64_t addend);
void x64_fixup_symbol(X64Asm *a, size_t at, const char *sym, int64_t addend);
void x64_fixup_symbol64(X64Asm *a, size_t at, const char *sym, int64_t addend);

/* The list of symbols the code names. A symbol is either an import - the
 * program does not define it - or a piece of data the program hands to
 * the linker. The linker turns the imports into entries of the dynamic
 * symbol table and resolves the others to the address of their data. */
int x64_symbol_count(X64Asm *a);
const char *x64_symbol(X64Asm *a, int index);

/* Declares that the program defines a symbol with a piece of data. The
 * index is the place of that data in the list the linker is given. */
int x64_define_data(X64Asm *a, const char *sym, int data_index);
int x64_data_index(X64Asm *a, const char *sym); /* -1 when unknown */

/* A place in the buffer that waits for an address. The linker fills them
 * in once it knows where everything is. */
typedef struct {
    size_t at;       /* where the fixup is */
    int label;       /* the label, or -1 when it is a symbol */
    int symbol;      /* the index of the symbol, or -1 */
    int data;        /* the data the symbol names, or -1 when it is an import */
    int64_t addend;
    int width;       /* 32 or 64 bits */
} X64Fixup;

int x64_fixup_count(X64Asm *a);
bool x64_fixup(X64Asm *a, int index, X64Fixup *out);
int x64_label_offset(X64Asm *a, int label);
int x64_symbol_index(X64Asm *a, const char *sym); /* -1 when unknown */
void x64_patch32(X64Asm *a, size_t at, uint32_t v);
void x64_patch64(X64Asm *a, size_t at, uint64_t v);

/* --------------------------------------------------------------- moves */
void x64_mov_r64_r64(X64Asm *a, int dst, int src);
void x64_mov_r32_r32(X64Asm *a, int dst, int src);
void x64_mov_r64_imm64(X64Asm *a, int dst, uint64_t imm);
void x64_mov_r32_imm32(X64Asm *a, int dst, uint32_t imm);
/* A whole number that fits in thirty-two bits: the sign is carried
 * into the sixty-four bits of the register. */
void x64_mov_r64_imm32(X64Asm *a, int dst, int32_t imm);
void x64_mov_r64_mem(X64Asm *a, int dst, int base, int32_t disp);
void x64_mov_mem_r64(X64Asm *a, int base, int32_t disp, int src);
void x64_mov_r64_rip(X64Asm *a, int dst, int32_t disp); /* mov dst, [rip+disp32] */

/* A value is sixteen bytes: the payload first, the tag at offset eight.
 * These move whole values. */
void x64_movdqu_xmm_mem(X64Asm *a, int dst, int base, int32_t disp);
void x64_movdqu_mem_xmm(X64Asm *a, int base, int32_t disp, int src);
void x64_movq_xmm_r64(X64Asm *a, int dst, int src);
void x64_movq_r64_xmm(X64Asm *a, int dst, int src);
void x64_movq_xmm_xmm(X64Asm *a, int dst, int src);
void x64_pextrd_r32_xmm(X64Asm *a, int dst, int src, int index);
void x64_movsd_xmm_mem(X64Asm *a, int dst, int base, int32_t disp);
void x64_movsd_mem_xmm(X64Asm *a, int base, int32_t disp, int src);
/* The double of one vector register into another. */
void x64_movsd_xmm_xmm(X64Asm *a, int dst, int src);
/* The double that lies at the place of a name of the program. */
void x64_movsd_xmm_rip_symbol(X64Asm *a, int dst, const char *sym);

/* ---------------------------------------------------------- arithmetic */
void x64_add_r64(X64Asm *a, int dst, int src);
void x64_sub_r64(X64Asm *a, int dst, int src);
void x64_imul_r64(X64Asm *a, int dst, int src);
void x64_imul_r64_imm32(X64Asm *a, int dst, int32_t imm);
void x64_and_r64(X64Asm *a, int dst, int src);
void x64_or_r64(X64Asm *a, int dst, int src);
void x64_xor_r64(X64Asm *a, int dst, int src);
/* The flags of dst against src: the difference is dst - src. The jump
 * conditions read as they do in the assembler, so that the carry set
 * means dst is below src. */
void x64_cmp_r64(X64Asm *a, int dst, int src);
/* The same, against a number that is written in the instruction. */
void x64_cmp_r64_imm32(X64Asm *a, int dst, int32_t imm);
void x64_add_r64_imm32(X64Asm *a, int dst, int32_t imm);
void x64_sub_r64_imm32(X64Asm *a, int dst, int32_t imm);
void x64_idiv_r64(X64Asm *a, int reg);   /* idiv reg: rax / reg */
void x64_neg_r64(X64Asm *a, int reg);    /* neg reg */
void x64_mov_m64_imm32(X64Asm *a, int base, int32_t disp, uint32_t imm);
/* The flags of dst and src: the zero flag is set when the two have no
 * bit in common. */
void x64_test_r64(X64Asm *a, int dst, int src);
void x64_addsd(X64Asm *a, int dst, int src);
void x64_subsd(X64Asm *a, int dst, int src);
void x64_mulsd(X64Asm *a, int dst, int src);
void x64_divsd(X64Asm *a, int dst, int src);
/* The flags of dst against src: the difference is dst - src. */
void x64_ucomisd(X64Asm *a, int dst, int src);
/* The exclusive or of two vector registers: dst = dst ^ src. */
void x64_xorpd(X64Asm *a, int dst, int src);
void x64_cvtsi2sd(X64Asm *a, int dst, int src);
void x64_cvttsd2si(X64Asm *a, int dst, int src);
/* The condition sets the lowest byte of the register; the rest of it
 * keeps what was there. This moves the byte up into the whole register,
 * so that the value is a clean zero or one. */
void x64_movzx_r64_r8(X64Asm *a, int dst, int src);
void x64_setcc(X64Asm *a, int cc, int dst);
/* The condition, and the whole register holds the answer. */
void x64_setcc_z(X64Asm *a, int cc, int dst);
void x64_cqo(X64Asm *a); /* sign extend rax into rdx:rax */

/* ------------------------------------------------------------- control */
void x64_jmp(X64Asm *a, int label);
void x64_jcc(X64Asm *a, int cc, int label);
void x64_call_label(X64Asm *a, int label);
void x64_call_symbol(X64Asm *a, const char *sym);
void x64_call_r64(X64Asm *a, int reg);
void x64_ret(X64Asm *a);
void x64_lea_r64(X64Asm *a, int dst, int base, int32_t disp);
void x64_lea_r64_rip(X64Asm *a, int dst, int32_t disp); /* lea dst, [rip+disp32] */
void x64_lea_r64_rip_label(X64Asm *a, int dst, int label);
void x64_lea_r64_rip_symbol(X64Asm *a, int dst, const char *sym);
void x64_mov_r64_abs_symbol(X64Asm *a, int dst, const char *sym);
void x64_push_r64(X64Asm *a, int reg);
void x64_pop_r64(X64Asm *a, int reg);

#endif /* AGMTMC_X64_H */
