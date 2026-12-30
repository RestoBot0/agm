/* The native backend: the abstract syntax tree becomes machine code.
 *
 * The shape of the generated code.
 *
 * A function of the program is a piece of machine code with its own
 * frame. It receives its arguments in an array of values, and it returns
 * one value in two registers. A value is sixteen bytes: the payload
 * comes first, the tag follows.
 *
 *   rdi   the arguments, one value each
 *   rsi   the environment: the captured cells and the default values
 *   rdx   how many arguments the caller gave
 *   rax   the payload of the result
 *   rdx   the tag of the result
 *
 * A local whose type the compiler knows holds a plain number: eight
 * bytes, no tag, no reference count. A local whose type it does not
 * know holds a whole value. A local that an inner function captures
 * lives in a cell on the heap, so that every closure that shares it sees
 * the same value.
 *
 * The compiler infers the types of the locals, of the parameters and of
 * the results before it writes a single instruction. Where the types
 * are known, the arithmetic is a machine instruction; where they are
 * not, the runtime library does the work.
 *
 * The environment variable AGMT_DUMP_TYPES asks the compiler to write
 * what it inferred to the standard error: the functions, their locals,
 * their types, the cells and the captures. It is a help for the work
 * on the backend, and it changes nothing in the program itself.
 */
#include "native.h"

#include "native_abi.h"
#include "native_elf.h"
#include "x64.h"

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* Where the runtime library of AGMtMC lives. The program finds it
 * through the path the loader searches. */
#ifndef AGMTMC_RUNTIME_PATH
#define AGMTMC_RUNTIME_PATH "."
#endif

/* ------------------------------------------------------------------ types */

typedef enum {
    TY_ANY,    /* the compiler does not know */
    TY_INT,
    TY_FLOAT,
    TY_NUM,    /* a number, but the compiler does not know which */
    TY_BOOL,
    TY_STR,
    TY_LIST,
    TY_DICT,
    TY_TUPLE,
    TY_NONE,
    TY_FUNC,
    TY_ITER,
} NType;

static bool ty_num(NType t) { return t == TY_INT || t == TY_FLOAT || t == TY_NUM; }

/* The kinds a parameter can take. The kinds the call sites show are
 * gathered in a set of bits: the set only grows, so a disagreement
 * between two call sites stays visible for ever. */
#define TYB_INT   0x0002u
#define TYB_FLOAT 0x0004u
#define TYB_NUM   0x0008u
#define TYB_BOOL  0x0010u
#define TYB_STR   0x0020u
#define TYB_LIST  0x0040u
#define TYB_DICT  0x0080u
#define TYB_TUPLE 0x0100u
#define TYB_NONE  0x0200u
#define TYB_FUNC  0x0400u
#define TYB_ITER  0x0800u

/* The bit of a kind. The kind the compiler does not know gives no bit:
 * it says nothing about the parameter. */
static uint32_t ty_bit(NType t) {
    switch (t) {
        case TY_INT: return TYB_INT;
        case TY_FLOAT: return TYB_FLOAT;
        case TY_NUM: return TYB_NUM;
        case TY_BOOL: return TYB_BOOL;
        case TY_STR: return TYB_STR;
        case TY_LIST: return TYB_LIST;
        case TY_DICT: return TYB_DICT;
        case TY_TUPLE: return TYB_TUPLE;
        case TY_NONE: return TYB_NONE;
        case TY_FUNC: return TYB_FUNC;
        case TY_ITER: return TYB_ITER;
        default: return 0;
    }
}

/* The kind a set of kinds stands for. A set with one kind gives that
 * kind, a set with the two kinds of numbers gives a number of an
 * unknown kind, and a set with more gives no kind at all. */
static NType ty_from_mask(uint32_t m) {
    switch (m) {
        case 0: return TY_ANY;
        case TYB_INT: return TY_INT;
        case TYB_FLOAT: return TY_FLOAT;
        case TYB_NUM: return TY_NUM;
        case TYB_BOOL: return TY_BOOL;
        case TYB_STR: return TY_STR;
        case TYB_LIST: return TY_LIST;
        case TYB_DICT: return TY_DICT;
        case TYB_TUPLE: return TY_TUPLE;
        case TYB_NONE: return TY_NONE;
        case TYB_FUNC: return TY_FUNC;
        case TYB_ITER: return TY_ITER;
        case TYB_INT | TYB_FLOAT: return TY_NUM;
        default: return TY_ANY;
    }
}

static NType ty_merge(NType a, NType b) {
    if (a == b) return a;
    if (a == TY_ANY || b == TY_ANY) return TY_ANY;
    if (a == TY_NONE) return b;
    if (b == TY_NONE) return a;
    if (ty_num(a) && ty_num(b)) return TY_NUM;
    return TY_ANY;
}

/* The result of an arithmetic operation.
 *
 * The type that stands for "not known yet" travels through the
 * operation: an operation on a value whose kind is not known has a
 * result whose kind is not known either. Folding it into "any" at
 * once would lose the knowledge that another round may recover, and a
 * recursive function would never learn the kind of its parameter. */
static NType ty_binop(int op, NType a, NType b) {
    if (a == TY_NONE || b == TY_NONE) return TY_NONE;
    if (op == 7) return TY_ANY;               /* the power keeps its own rules */
    if (op == 3) return TY_FLOAT;             /* a division always gives a float */
    if (a == TY_INT && b == TY_INT) return TY_INT;
    if (a == TY_FLOAT && b == TY_FLOAT) return TY_FLOAT;
    if ((a == TY_INT || a == TY_FLOAT) && (b == TY_INT || b == TY_FLOAT)) return TY_FLOAT;
    if (ty_num(a) && ty_num(b)) return TY_NUM;
    return TY_ANY;
}

/* The kind a name takes after an augmented assignment.
 *
 * The operation says what the name holds afterwards: the sum of two
 * whole numbers is a whole number, and a division always gives a
 * double. When the operation is not one of those, the name keeps the
 * kind of the right side, the way a list that grows keeps being a
 * list. */
static NType aug_type(int op, NType a, NType b) {
    NType r = ty_binop(op, a, b);
    if (r != TY_ANY) return r;
    return b;
}

/* The kind of the items of a list.
 *
 * A list holds items of one kind when the program only ever puts that
 * kind in it. TY_NONE is the mark of "not known yet": it is what a
 * list holds before anything is known about its items. TY_ANY means
 * the items are of more than one kind, so that nothing may be assumed
 * about them.
 *
 * The mark of "not known yet" is different from the kind of the items
 * of a list of None: a list of None has items of more than one kind
 * than one kind can say, so it is told apart by the mark alone. */
static NType ty_elem_merge(NType a, NType b) {
    if (a == b) return a;
    if (a == TY_NONE) return b;
    if (b == TY_NONE) return a;
    return TY_ANY;
}

/* The kind of the items the set of kinds stands for. */
static NType ty_elem_from_mask(uint32_t m) {
    switch (m) {
        case 0: return TY_NONE;
        case TYB_INT: return TY_INT;
        case TYB_FLOAT: return TY_FLOAT;
        case TYB_BOOL: return TY_BOOL;
        case TYB_STR: return TY_STR;
        case TYB_LIST: return TY_LIST;
        case TYB_DICT: return TY_DICT;
        case TYB_TUPLE: return TY_TUPLE;
        case TYB_NONE: return TY_NONE;
        default: return TY_ANY;
    }
}

/* -------------------------------------------------------------- the state */

typedef struct NFunc NFunc;

typedef struct {
    char *name;
    NType type;
    NType elem;    /* the kind of the items of a list the local holds */
    int offset;    /* from the frame pointer */
    int cell;      /* the slot holds the address of a cell */
    int param;     /* the index of the parameter, or -1 */
    int def;        /* the function the name holds, or -1 */
    int need_init; /* the local may be read before an assignment: it is
                   * set to None when the function starts, the way the
                   * interpreter sets every local */
} NLocal;

/* A name the function captures from an enclosing one. */
typedef struct {
    int func;      /* the function that binds the name */
    int local;     /* the local within that function */
    char *name;
} NFree;

struct NFunc {
    char *name;
    Stmt *stmt;
    NFunc *parent;
    int index;
    int label;

    int nparams;
    char **pnames;
    Node **pdefaults;     /* NULL when the parameter has no default */
    int ndefaults;        /* how many parameters have a default */
    int min_args;         /* the fewest arguments any call site gives */
    NType *ptypes;
    uint32_t *pmask;      /* the kinds the call sites show */
    uint8_t *punknown;    /* a call site shows a kind the compiler cannot name */
    int *plocal;          /* the local of every parameter */
    NType *pelem;         /* the kind of the items of a list a parameter takes */
    uint32_t *pelemask;   /* the kinds of the items the call sites show */
    uint8_t *pelemunk;    /* a call site shows items of more than one kind */
    NType rettype;
    int generic;          /* the function is used as a value: keep it general */
    int mutates_lists;    /* the function may change the items of a list
                           * that was given to it */

    /* The arguments of a function whose call sites always give every
     * argument, and whose parameters are all whole numbers, come in
     * registers: the array of the arguments is not needed at all. */
    int fast_abi;
    int *arg_reg;         /* the register of every parameter */

    NLocal *locals;
    int nlocals;

    NFree *frees;
    int nfrees;

    int local_area;       /* the bytes the locals take */
    int temp_slots;       /* the number of temporary slots */
    int temp_base;        /* the offset of the temporary area */
    int frame;            /* the size of the frame */
    size_t frame_patch;   /* where the size of the frame is written */
    int max_tmp;          /* the deepest temporary the body used */

    /* The registers the caller leaves the arguments in. They are kept
     * in the frame, because the body calls the runtime before it reads
     * them, and the runtime would take them away. */
    int uses_rbx;         /* the body borrows the register the caller keeps */
    int off_saved;        /* the callee-saved register the body keeps */
    int off_args;         /* the array of the arguments */
    int off_env;          /* the environment */
    int off_count;        /* how many arguments the caller gave */
    int off_line;         /* the line of the call in the caller */

    int ret_local;        /* the local that holds the returned value,
                           * for the postcondition of the function */
    bool has_requires;    /* the function carries a precondition */
    bool has_ensures;     /* the function carries a postcondition */

    int break_label, continue_label;
};

/* The type of every expression, remembered so that the compiler does not
 * have to work it out twice. */
typedef struct {
    Node *key;
    NType val;
} NTypeSlot;

typedef struct {
    NTypeSlot *s;
    int cap, n;
} NTypeMap;

typedef struct {
    X64Asm *code;

    NFunc **funcs;
    int nfuncs, cfuncs;
    NFunc *cur;
    NFunc *mainfn;

    char **gnames;        /* the names of the module */
    int nglobals, cgnames;
    NType *gtypes;        /* the kind every name of the module takes */
    NType *gelem;         /* the kind of the items of the list every name
                           * of the module holds */
    uint8_t *gmutated;    /* a function declares the name global: its
                           * items are not known */

    ElfData *data;        /* the named data of the program */
    int ndata, cdata;

    /* The doubles the code knows. Every one of them is held once, in
     * the read only part of the program. */
    struct { uint64_t bits; int data; } *fconsts;
    int nfconsts, cfconsts;

    char **imports;       /* the modules the program imports */
    int nimports, cimports;

    int npar;             /* the counter of the synthetic parallel bodies */

    NTypeMap types;

    int tmp_used;         /* the temporaries of the statement being written */
    int max_tmp;

    int cur_line;         /* the line of the expression being written, for
                           * the failures the emitted code reports */

    char err[512];
    int failed;
    const char *source;   /* the path of the program, for the messages */
    Stmt *mstmt;         /* the statement of the module level */

    bool in_contract;      /* the expression being written is a contract */
    bool contract_has_ret; /* the contract may name the returned value */
} NComp;

/* ------------------------------------------------------------- the helpers */

static void fail(NComp *nc, int line, const char *fmt, ...) {
    if (nc->failed) return;
    nc->failed = 1;
    va_list ap;
    va_start(ap, fmt);
    char msg[400];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (line > 0) snprintf(nc->err, sizeof(nc->err), "line %d: %s", line, msg);
    else snprintf(nc->err, sizeof(nc->err), "%s", msg);
}

static void *xcalloc(size_t n, size_t s) {
    void *p = calloc(n ? n : 1, s ? s : 1);
    if (!p) abort();
    return p;
}

/* The type map. */
static void tm_init(NTypeMap *m) {
    m->cap = 1024;
    m->n = 0;
    m->s = xcalloc((size_t)m->cap, sizeof(NTypeSlot));
}

static size_t tm_hash(Node *k) {
    uint64_t h = (uint64_t)(uintptr_t)k;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (size_t)h;
}

static void tm_grow(NTypeMap *m) {
    int cap = m->cap * 2;
    NTypeSlot *s = xcalloc((size_t)cap, sizeof(NTypeSlot));
    for (int i = 0; i < m->cap; i++) {
        if (!m->s[i].key) continue;
        size_t j = tm_hash(m->s[i].key) & (size_t)(cap - 1);
        while (s[j].key) j = (j + 1) & (size_t)(cap - 1);
        s[j] = m->s[i];
    }
    free(m->s);
    m->s = s;
    m->cap = cap;
}

static void tm_set(NTypeMap *m, Node *k, NType v) {
    if ((m->n + 1) * 4 > m->cap * 3) tm_grow(m);
    size_t i = tm_hash(k) & (size_t)(m->cap - 1);
    while (m->s[i].key) {
        if (m->s[i].key == k) { m->s[i].val = v; return; }
        i = (i + 1) & (size_t)(m->cap - 1);
    }
    m->s[i].key = k;
    m->s[i].val = v;
    m->n++;
}

static bool tm_get(NTypeMap *m, Node *k, NType *out) {
    size_t i = tm_hash(k) & (size_t)(m->cap - 1);
    while (m->s[i].key) {
        if (m->s[i].key == k) { *out = m->s[i].val; return true; }
        i = (i + 1) & (size_t)(m->cap - 1);
    }
    return false;
}

/* The types of the last round are forgotten: the types change while
 * the rounds go on, and a type that was worked out with an older guess
 * must not be kept. */
static void tm_clear(NTypeMap *m) {
    for (int i = 0; i < m->cap; i++) m->s[i].key = NULL;
    m->n = 0;
}

/* ---------------------------------------------------------- the functions */

static NFunc *func_new(NComp *nc, const char *name) {
    NFunc *fn = xcalloc(1, sizeof(NFunc));
    fn->name = agmt_xstrdup(name);
    fn->index = nc->nfuncs;
    fn->label = x64_label(nc->code);
    fn->break_label = -1;
    fn->continue_label = -1;
    fn->ret_local = -1;
    if (nc->nfuncs == nc->cfuncs) {
        nc->cfuncs = nc->cfuncs ? nc->cfuncs * 2 : 32;
        nc->funcs = realloc(nc->funcs, sizeof(NFunc *) * (size_t)nc->cfuncs);
        if (!nc->funcs) abort();
    }
    nc->funcs[nc->nfuncs++] = fn;
    return fn;
}

static int local_find(NFunc *fn, const char *name) {
    for (int i = 0; i < fn->nlocals; i++)
        if (strcmp(fn->locals[i].name, name) == 0) return i;
    return -1;
}

static int local_add(NFunc *fn, const char *name) {
    int i = local_find(fn, name);
    if (i >= 0) return i;
    fn->locals = realloc(fn->locals, sizeof(NLocal) * (size_t)(fn->nlocals + 1));
    if (!fn->locals) abort();
    NLocal *l = &fn->locals[fn->nlocals];
    memset(l, 0, sizeof(*l));
    l->name = agmt_xstrdup(name);
    l->type = TY_NONE;
    l->param = -1;
    l->def = -1;
    return fn->nlocals++;
}

static int global_find(NComp *nc, const char *name) {
    for (int i = 0; i < nc->nglobals; i++)
        if (strcmp(nc->gnames[i], name) == 0) return i;
    return -1;
}

static int global_add(NComp *nc, const char *name) {
    int i = global_find(nc, name);
    if (i >= 0) return i;
    if (nc->nglobals == nc->cgnames) {
        nc->cgnames = nc->cgnames ? nc->cgnames * 2 : 32;
        nc->gnames = realloc(nc->gnames, sizeof(char *) * (size_t)nc->cgnames);
        if (!nc->gnames) abort();
    }
    nc->gnames[nc->nglobals] = agmt_xstrdup(name);
    return nc->nglobals++;
}

static int import_find(NComp *nc, const char *name) {
    for (int i = 0; i < nc->nimports; i++)
        if (strcmp(nc->imports[i], name) == 0) return i;
    return -1;
}

static void import_add(NComp *nc, const char *name) {
    if (import_find(nc, name) >= 0) return;
    if (nc->nimports == nc->cimports) {
        nc->cimports = nc->cimports ? nc->cimports * 2 : 8;
        nc->imports = realloc(nc->imports, sizeof(char *) * (size_t)nc->cimports);
        if (!nc->imports) abort();
    }
    nc->imports[nc->nimports++] = agmt_xstrdup(name);
}

/* The named data of the program. */
static int data_add(NComp *nc, const char *name, const uint8_t *bytes, size_t len,
                    size_t align, int writable) {
    if (nc->ndata == nc->cdata) {
        nc->cdata = nc->cdata ? nc->cdata * 2 : 32;
        nc->data = realloc(nc->data, sizeof(ElfData) * (size_t)nc->cdata);
        if (!nc->data) abort();
    }
    ElfData *d = &nc->data[nc->ndata];
    memset(d, 0, sizeof(*d));
    d->name = agmt_xstrdup(name);
    /* The bytes are copied: the caller may hand over a buffer that lives
     * no longer than the call. */
    d->bytes = (const uint8_t *)agmt_xmalloc(len ? len : 1);
    if (len) memcpy((void *)d->bytes, bytes, len);
    d->len = len;
    d->align = align;
    d->writable = writable;
    x64_define_data(nc->code, name, nc->ndata);
    return nc->ndata++;
}

/* The place of a double the code knows.
 *
 * The double is held in the read only part of the program, so that the
 * machine can read it with one instruction. The same double is held
 * once, however often the program uses it. */
static const char *float_const(NComp *nc, uint64_t bits) {
    for (int i = 0; i < nc->nfconsts; i++)
        if (nc->fconsts[i].bits == bits) return nc->data[nc->fconsts[i].data].name;
    uint8_t buf[8];
    memcpy(buf, &bits, sizeof(buf));
    char name[64];
    snprintf(name, sizeof(name), "agmt.f.%d", nc->nfconsts);
    int d = data_add(nc, name, buf, sizeof(buf), 8, 0);
    if (nc->nfconsts == nc->cfconsts) {
        nc->cfconsts = nc->cfconsts ? nc->cfconsts * 2 : 16;
        nc->fconsts = realloc(nc->fconsts, sizeof(*nc->fconsts) * (size_t)nc->cfconsts);
        if (!nc->fconsts) abort();
    }
    nc->fconsts[nc->nfconsts].bits = bits;
    nc->fconsts[nc->nfconsts].data = d;
    nc->nfconsts++;
    return nc->data[d].name;
}

/* ---------------------------------------------------------------- scopes */

/* Finds the local `name` in the chain of functions. It returns the
 * function that binds it and the index of the local, or -1. */
static int resolve_local(NFunc *fn, const char *name, int *out_local) {
    for (NFunc *f = fn; f; f = f->parent) {
        int i = local_find(f, name);
        if (i >= 0) { *out_local = i; return f->index; }
    }
    return -1;
}

/* The index of the environment slot that holds the capture of the
 * ancestor `func` local `local`. */
static int free_index(NFunc *fn, int func, int local) {
    for (int i = 0; i < fn->nfrees; i++)
        if (fn->frees[i].func == func && fn->frees[i].local == local) return i;
    return -1;
}

static void free_add(NFunc *fn, int func, int local, const char *name) {
    if (free_index(fn, func, local) >= 0) return;
    fn->frees = realloc(fn->frees, sizeof(NFree) * (size_t)(fn->nfrees + 1));
    if (!fn->frees) abort();
    fn->frees[fn->nfrees].func = func;
    fn->frees[fn->nfrees].local = local;
    fn->frees[fn->nfrees].name = agmt_xstrdup(name);
    fn->nfrees++;
}

/* ------------------------------------------------------------ the scanner */

/* Collects the names an expression reads. */
static void scan_names(Node *n, char ***names, int *n_names) {
    if (!n) return;
    if (n->kind == N_NAME && n->name) {
        bool seen = false;
        for (int i = 0; i < *n_names; i++)
            if (strcmp((*names)[i], n->name) == 0) { seen = true; break; }
        if (!seen) {
            *names = realloc(*names, sizeof(char *) * (size_t)(*n_names + 1));
            if (!*names) abort();
            (*names)[(*n_names)++] = agmt_xstrdup(n->name);
        }
    }
    for (int i = 0; i < n->nkids; i++) scan_names(n->kids[i], names, n_names);
    scan_names(n->a, names, n_names);
    scan_names(n->b, names, n_names);
    scan_names(n->c, names, n_names);
}

static void scan_stmt_names(Stmt *s, char ***names, int *n_names) {
    if (!s) return;
    scan_names(s->expr, names, n_names);
    scan_names(s->expr2, names, n_names);
    scan_names(s->target, names, n_names);
    scan_names(s->requires, names, n_names);
    scan_names(s->ensures, names, n_names);
    for (int i = 0; i < s->nbody; i++) scan_stmt_names(s->body[i], names, n_names);
    for (int i = 0; i < s->norelse; i++) scan_stmt_names(s->orelse[i], names, n_names);
}

/* Collects the names a block binds. */
static void collect_bound(Stmt **body, int nbody, char ***names, int *n_names) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        const char *bound = NULL;
        switch (s->kind) {
            case S_ASSIGN: case S_AUGASSIGN:
                if (s->target && s->target->kind == N_NAME) bound = s->target->name;
                break;
            case S_FOR:
                if (s->target && s->target->kind == N_NAME) bound = s->target->name;
                break;
            case S_DEF: bound = s->name; break;
            default: break;
        }
        if (bound) {
            bool seen = false;
            for (int j = 0; j < *n_names; j++)
                if (strcmp((*names)[j], bound) == 0) { seen = true; break; }
            if (!seen) {
                *names = realloc(*names, sizeof(char *) * (size_t)(*n_names + 1));
                if (!*names) abort();
                (*names)[(*n_names)++] = agmt_xstrdup(bound);
            }
        }
        if (s->kind == S_DEF) continue;   /* the nested function has its own */
        collect_bound(s->body, s->nbody, names, n_names);
        collect_bound(s->orelse, s->norelse, names, n_names);
    }
}

/* ---------------------------------------------------------- the inference */

static NType infer_expr(NComp *nc, NFunc *fn, Node *n);

static NType infer_name(NComp *nc, NFunc *fn, const char *name) {
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi >= 0) {
        NFunc *owner = nc->funcs[fi];
        return owner->generic ? TY_ANY : owner->locals[li].type;
    }
    /* A name of the module: the kind it takes is the kind every
     * assignment to it gives it. */
    int gi = global_find(nc, name);
    if (gi >= 0) return nc->gtypes[gi];
    return TY_ANY;
}

/* The function a call names.
 *
 * A name the function binds hides the function of the module: the call
 * then goes through the value the name holds. The only exception is a
 * name the function binds to a definition of its own: that one names
 * the nested function. */
static NFunc *call_target(NComp *nc, NFunc *fn, const char *name) {
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi >= 0) {
        NFunc *owner = nc->funcs[fi];
        NLocal *l = &owner->locals[li];
        if (owner == fn && l->def >= 0) return nc->funcs[l->def];
        return NULL;
    }
    for (int i = 0; i < nc->nfuncs; i++) {
        NFunc *f = nc->funcs[i];
        if (!f->parent && f->stmt && strcmp(f->name, name) == 0) return f;
    }
    return NULL;
}

/* The kind of the items of the list the expression names.
 *
 * A list holds items of one kind when the program only ever puts that
 * kind in it. The kind is not known when the list is given away, or
 * when something may be put in it that the compiler cannot name. */
static NType infer_elem(NComp *nc, NFunc *fn, Node *n) {
    if (!n) return TY_NONE;
    switch (n->kind) {
        case N_LIST: {
            NType t = TY_NONE;
            for (int i = 0; i < n->nkids; i++)
                t = ty_elem_merge(t, infer_expr(nc, fn, n->kids[i]));
            return t;
        }
        case N_NAME: {
            int li = -1;
            int fi = resolve_local(fn, n->name, &li);
            if (fi >= 0) {
                NFunc *owner = nc->funcs[fi];
                /* A capture is shared with another function: what is in
                 * it is not known here. */
                if (owner != fn) return TY_NONE;
                return owner->locals[li].elem;
            }
            int gi = global_find(nc, n->name);
            if (gi >= 0) return nc->gelem[gi];
            return TY_NONE;
        }
        default: return TY_NONE;
    }
}

static NType infer_expr(NComp *nc, NFunc *fn, Node *n) {
    if (!n) return TY_NONE;
    NType cached;
    if (tm_get(&nc->types, n, &cached)) return cached;
    NType t = TY_ANY;
    switch (n->kind) {
        case N_INT: t = TY_INT; break;
        case N_FLOAT: t = TY_FLOAT; break;
        case N_STR: t = TY_STR; break;
        case N_BOOL: t = TY_BOOL; break;
        case N_NONE: t = TY_NONE; break;
        case N_LIST: t = TY_LIST; break;
        case N_DICT: t = TY_DICT; break;
        case N_TUPLE: t = TY_TUPLE; break;
        case N_NAME: t = infer_name(nc, fn, n->name); break;
        case N_INDEX: {
            /* The item of a list is the kind of the items the list
             * holds. Nothing is said of the item of anything else. */
            NType ct = infer_expr(nc, fn, n->a);
            if (ct == TY_LIST) {
                NType e = infer_elem(nc, fn, n->a);
                t = (e == TY_NONE) ? TY_ANY : e;
            }
            break;
        }
        case N_BINOP:
            t = ty_binop(n->op, infer_expr(nc, fn, n->a), infer_expr(nc, fn, n->b));
            break;
        case N_UNOP:
            if (n->op == 1) t = TY_BOOL;
            else {
                NType a = infer_expr(nc, fn, n->a);
                if (a == TY_NONE) t = TY_NONE;
                else t = (a == TY_INT || a == TY_FLOAT || a == TY_NUM) ? a : TY_ANY;
            }
            break;
        case N_COMPARE: t = TY_BOOL; break;
        case N_AND: case N_OR:
            t = ty_merge(infer_expr(nc, fn, n->a), infer_expr(nc, fn, n->b));
            break;
        case N_COND:
            t = ty_merge(infer_expr(nc, fn, n->a), infer_expr(nc, fn, n->b));
            break;
        case N_CALL: {
            Node *callee = n->a;
            if (callee && callee->kind == N_NAME) {
                NFunc *target = call_target(nc, fn, callee->name);
                if (target) {
                    t = target->generic ? TY_ANY : target->rettype;
                    break;
                }
                const char *nm = callee->name;
                if (strcmp(nm, "len") == 0 || strcmp(nm, "int") == 0) t = TY_INT;
                else if (strcmp(nm, "float") == 0) t = TY_FLOAT;
                else if (strcmp(nm, "str") == 0 || strcmp(nm, "type") == 0 ||
                         strcmp(nm, "repr") == 0) t = TY_STR;
                else if (strcmp(nm, "bool") == 0) t = TY_BOOL;
                else if (strcmp(nm, "range") == 0) t = TY_ITER;
            }
            break;
        }
        default: t = TY_ANY; break;
    }
    if (fn->generic) t = TY_ANY;
    tm_set(&nc->types, n, t);
    return t;
}

/* Does the statement always leave the function? */
static bool always_returns(Stmt **body, int nbody) {
    if (nbody <= 0) return false;
    Stmt *last = body[nbody - 1];
    switch (last->kind) {
        case S_RETURN: return true;
        case S_IF:
            if (last->norelse <= 0) return false;
            return always_returns(last->body, last->nbody) &&
                   always_returns(last->orelse, last->norelse);
        default: return false;
    }
}

/* The builtins the compiler knows. */
typedef struct {
    const char *name;
    const char *helper;
    int nargs;      /* -1 when the count does not matter */
    NType rettype;
} NBuiltin;

static const NBuiltin BUILTINS[] = {
    {"len", "agm_rt_len", 1, TY_INT},
    {"int", "agm_rt_int", 1, TY_INT},
    {"float", "agm_rt_float", 1, TY_FLOAT},
    {"str", "agm_rt_str", 1, TY_STR},
    {"bool", "agm_rt_bool", 1, TY_BOOL},
    {"abs", "agm_rt_abs", 1, TY_ANY},
    {"type", "agm_rt_type", 1, TY_STR},
    {"repr", "agm_rt_repr", 1, TY_STR},
    {"sorted", "agm_rt_sorted", 1, TY_LIST},
    {"isinstance", "agm_rt_isinstance", 2, TY_BOOL},
    {"min", "agm_rt_min", -1, TY_ANY},
    {"max", "agm_rt_max", -1, TY_ANY},
    {"sum", "agm_rt_sum", -1, TY_ANY},
    {"print", "agm_rt_print", -1, TY_NONE},
};

static const NBuiltin *find_builtin(const char *name) {
    for (size_t i = 0; i < sizeof(BUILTINS) / sizeof(BUILTINS[0]); i++)
        if (strcmp(BUILTINS[i].name, name) == 0) return &BUILTINS[i];
    return NULL;
}

/* Gives every local of a function its type, and the function its result
 * type. */
static void infer_block(NComp *nc, NFunc *fn, Stmt **body, int nbody, bool *changed);

/* The name holds a list whose items are of the given kind.
 *
 * The kind is added to the kinds the name already takes: a list that
 * holds items of more than one kind holds items of every kind. */
static void elem_note(NComp *nc, NFunc *fn, const char *name, NType e) {
    if (!name) return;
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi >= 0) {
        NFunc *owner = nc->funcs[fi];
        /* A capture is shared with another function: what is in it is
         * not known here. */
        if (owner != fn) return;
        owner->locals[li].elem = ty_elem_merge(owner->locals[li].elem, e);
        return;
    }
    int gi = global_find(nc, name);
    if (gi < 0) return;
    /* A name of the module that a function declares global may be
     * changed by that function: its items are not known. */
    if (nc->gmutated[gi]) { nc->gelem[gi] = TY_ANY; return; }
    nc->gelem[gi] = ty_elem_merge(nc->gelem[gi], e);
}

/* The items of the list the name holds are not known.
 *
 * The list may be given to someone else, who may put anything in it. */
static void elem_forget(NComp *nc, NFunc *fn, const char *name) {
    if (!name) return;
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi >= 0) {
        NFunc *owner = nc->funcs[fi];
        if (owner != fn) return;
        owner->locals[li].elem = TY_ANY;
        return;
    }
    int gi = global_find(nc, name);
    if (gi >= 0) {
        nc->gelem[gi] = TY_ANY;
    }
}

/* True when a value of that kind may be a list.
 *
 * A value of a kind the compiler knows well is not a list, and then it
 * cannot hold a list that someone else may change. */
static bool may_be_list(NType t) {
    switch (t) {
        case TY_INT: case TY_FLOAT: case TY_BOOL: case TY_STR:
        case TY_NONE: case TY_NUM: case TY_FUNC: case TY_ITER:
            return false;
        default: return true;
    }
}

/* True when the value may be the list itself, and not a number that
 * was made out of it.
 *
 * A name is the list it names, and a call may answer with the list it
 * was given. The result of an operation is a new value, and it is not
 * the list the operation was made of. */
static bool value_may_be_list(Node *v, NType t) {
    if (!v) return false;
    if (v->kind == N_NAME) return true;
    /* A call may answer with the list it was given. */
    if (v->kind == N_CALL) return t == TY_LIST || t == TY_ANY;
    return false;
}

/* The items of the lists the expression names are not known any more.
 *
 * The items of a list are known only while the list stays in the hands
 * of the program. A list that is given to a call, put into another
 * list, written down or returned may be changed by someone else, and
 * then its items are not the ones the compiler knows.
 *
 * The flag tells whether the value is put somewhere: a value that is
 * only read leaves the lists it names alone. */
static void elem_scan(NComp *nc, NFunc *fn, Node *n, bool put) {
    if (!n) return;
    switch (n->kind) {
        case N_NAME:
            if (put) elem_forget(nc, fn, n->name);
            return;
        case N_LIST: case N_TUPLE: case N_DICT: {
            /* The items of the new container are put in it: a list that
             * is put in it may be changed through it. */
            for (int i = 0; i < n->nkids; i++) elem_scan(nc, fn, n->kids[i], true);
            return;
        }
        case N_INDEX:
            /* Reading an item does not change the list. */
            elem_scan(nc, fn, n->a, false);
            elem_scan(nc, fn, n->b, false);
            return;
        case N_ATTR:
            elem_scan(nc, fn, n->a, false);
            return;
        case N_BINOP: case N_COMPARE: case N_UNOP:
        case N_BOOLOP: case N_AND: case N_OR: case N_COND:
            elem_scan(nc, fn, n->a, false);
            elem_scan(nc, fn, n->b, false);
            elem_scan(nc, fn, n->c, false);
            return;
        case N_CALL: {
            Node *callee = n->a;
            if (callee && callee->kind == N_ATTR && callee->a &&
                callee->a->kind == N_NAME) {
                const char *m = callee->name ? callee->name : "";
                if (strcmp(m, "append") == 0 || strcmp(m, "insert") == 0) {
                    /* The caller says what is put in the list: the list
                     * holds items of that kind. */
                    if (n->nkids >= 1) {
                        NType t = infer_expr(nc, fn, n->kids[0]);
                        if (t == TY_NONE) t = TY_ANY;
                        elem_note(nc, fn, callee->a->name, t);
                    }
                } else if (strcmp(m, "extend") == 0) {
                    elem_forget(nc, fn, callee->a->name);
                }
                /* The other methods of a list leave the items alone. */
                for (int i = 0; i < n->nkids; i++) elem_scan(nc, fn, n->kids[i], true);
                return;
            }
            if (callee && callee->kind == N_NAME) {
                NFunc *target = call_target(nc, fn, callee->name);
                if (target) {
                    /* The function may change the lists it is given. */
                    bool puts = target->mutates_lists;
                    for (int i = 0; i < n->nkids; i++)
                        elem_scan(nc, fn, n->kids[i], puts);
                    return;
                }
                if (find_builtin(callee->name) ||
                    strcmp(callee->name, "range") == 0) {
                    /* The builtins do not change the lists they are
                     * given. */
                    for (int i = 0; i < n->nkids; i++)
                        elem_scan(nc, fn, n->kids[i], false);
                    return;
                }
                /* The callee is not known: it may change anything. */
                for (int i = 0; i < n->nkids; i++) elem_scan(nc, fn, n->kids[i], true);
                return;
            }
            /* The callee is a value: it may be anything. */
            for (int i = 0; i < n->nkids; i++) elem_scan(nc, fn, n->kids[i], true);
            elem_scan(nc, fn, callee, true);
            return;
        }
        default: return;
    }
}

/* The name of the list the expression names, when it names one. */
static const char *list_name_of(Node *n) {
    if (n && n->kind == N_NAME) return n->name;
    return NULL;
}

static void infer_stmt(NComp *nc, NFunc *fn, Stmt *s, bool *changed) {
    if (!s) return;
    switch (s->kind) {
        case S_ASSIGN:
            if (s->target && s->target->kind == N_NAME) {
                int li = local_find(fn, s->target->name);
                if (li >= 0) {
                    NType t = infer_expr(nc, fn, s->expr);
                    fn->locals[li].type = ty_merge(fn->locals[li].type, t);
                    /* The name holds a list of what the value holds. */
                    NType e = (t == TY_LIST) ? infer_elem(nc, fn, s->expr) : TY_ANY;
                    elem_note(nc, fn, s->target->name, e);
                } else {
                    /* A name of the module: every assignment to it says
                     * what kind it takes. */
                    int gi = global_find(nc, s->target->name);
                    if (gi >= 0) {
                        NType t = infer_expr(nc, fn, s->expr);
                        NType m = ty_merge(nc->gtypes[gi], t);
                        if (m != nc->gtypes[gi]) { nc->gtypes[gi] = m; *changed = true; }
                        /* The name holds a list of what the value holds. */
                        NType e = (t == TY_LIST) ? infer_elem(nc, fn, s->expr) : TY_ANY;
                        elem_note(nc, fn, s->target->name, e);
                    }
                }
                /* The value may be a list that someone else may change:
                 * the two names then hold the same list. */
                {
                    NType t = infer_expr(nc, fn, s->expr);
                    elem_scan(nc, fn, s->expr, may_be_list(t));
                    return;
                }
            } else if (s->target && s->target->kind == N_INDEX) {
                /* The items of the list change: they are not known. */
                elem_forget(nc, fn, list_name_of(s->target->a));
                elem_scan(nc, fn, s->expr, false);
            }
            break;
        case S_AUGASSIGN:
            if (s->target && s->target->kind == N_NAME) {
                int li = local_find(fn, s->target->name);
                if (li >= 0) {
                    NType t = infer_expr(nc, fn, s->expr2);
                    NType r = aug_type(s->op, fn->locals[li].type, t);
                    fn->locals[li].type = ty_merge(fn->locals[li].type, r);
                } else {
                    /* A name of the module: the operation says what kind
                     * the name takes afterwards. */
                    int gi = global_find(nc, s->target->name);
                    if (gi >= 0) {
                        NType t = infer_expr(nc, fn, s->expr2);
                        NType r = aug_type(s->op, nc->gtypes[gi], t);
                        NType m = ty_merge(nc->gtypes[gi], r);
                        if (m != nc->gtypes[gi]) { nc->gtypes[gi] = m; *changed = true; }
                    }
                }
                elem_scan(nc, fn, s->expr2, false);
            } else if (s->target && s->target->kind == N_INDEX) {
                /* The items of the list change: they are not known. */
                elem_forget(nc, fn, list_name_of(s->target->a));
                elem_scan(nc, fn, s->expr2, false);
            }
            break;
        case S_FOR:
            if (s->target && s->target->kind == N_NAME) {
                int li = local_find(fn, s->target->name);
                if (li >= 0)
                    fn->locals[li].type = ty_merge(fn->locals[li].type, TY_ANY);
            }
            break;
        case S_RETURN:
            if (s->expr) {
                NType t = infer_expr(nc, fn, s->expr);
                fn->rettype = ty_merge(fn->rettype, t);
                /* The list that is returned may be changed by whoever
                 * receives it. */
                elem_scan(nc, fn, s->expr, may_be_list(t));
            }
            break;
        case S_DEF: {
            int li = local_find(fn, s->name);
            if (li >= 0) fn->locals[li].type = ty_merge(fn->locals[li].type, TY_FUNC);
            /* The body of the definition belongs to the function it
             * defines: the names of that body are the names of the
             * inner function, and not the names of this one. The inner
             * function has a pass of its own. */
            return;
        }
        case S_EXPR:
            /* The value is thrown away, but the calls in it may change
             * the lists they are given. */
            break;
        default: break;
    }
    /* Every expression of the statement may hold a call. */
    elem_scan(nc, fn, s->expr, false);
    elem_scan(nc, fn, s->expr2, false);
    infer_block(nc, fn, s->body, s->nbody, changed);
    infer_block(nc, fn, s->orelse, s->norelse, changed);
}

static void infer_block(NComp *nc, NFunc *fn, Stmt **body, int nbody, bool *changed) {
    for (int i = 0; i < nbody; i++) infer_stmt(nc, fn, body[i], changed);
}

static void infer_function(NComp *nc, NFunc *fn, bool *changed) {
    if (fn->generic) {
        for (int i = 0; i < fn->nlocals; i++) fn->locals[i].type = TY_ANY;
        fn->rettype = TY_ANY;
        return;
    }
    /* The kinds of the locals are worked out afresh in every round: a
     * kind that was worked out with an older guess of the parameters
     * must not be kept. A local that has no kind yet keeps the mark of
     * "unknown": the mark is what lets the first assignment give it a
     * kind. */
    for (int i = 0; i < fn->nlocals; i++) {
        fn->locals[i].type = TY_NONE;
        /* A local that is shared with another function holds items that
         * the other function may change. */
        fn->locals[i].elem = fn->locals[i].cell ? TY_ANY : TY_NONE;
    }
    for (int i = 0; i < fn->nparams; i++) {
        int li = fn->plocal[i];
        if (li >= 0) {
            fn->locals[li].type = fn->ptypes[i];
            fn->locals[li].elem = fn->pelem[i];
        }
    }
    fn->rettype = TY_NONE;
    /* The contracts and the default values belong to the function: they
     * are read in its own names. */
    elem_scan(nc, fn, fn->stmt->requires, false);
    elem_scan(nc, fn, fn->stmt->ensures, false);
    for (int i = 0; i < fn->nparams; i++)
        elem_scan(nc, fn, fn->pdefaults[i], false);
    infer_block(nc, fn, fn->stmt->body, fn->stmt->nbody, changed);
    if (!always_returns(fn->stmt->body, fn->stmt->nbody))
        fn->rettype = ty_merge(fn->rettype, TY_ANY);
    for (int i = 0; i < fn->nlocals; i++)
        if (fn->locals[i].type == TY_NONE) fn->locals[i].type = TY_ANY;
}

/* Does the expression name one of the parameters of the function? */
static bool expr_mentions_param(NFunc *fn, Node *n) {
    if (!n) return false;
    if (n->kind == N_NAME && n->name) {
        for (int i = 0; i < fn->nparams; i++)
            if (fn->pnames[i] && strcmp(fn->pnames[i], n->name) == 0) return true;
    }
    if (expr_mentions_param(fn, n->a)) return true;
    if (expr_mentions_param(fn, n->b)) return true;
    if (expr_mentions_param(fn, n->c)) return true;
    for (int i = 0; i < n->nkids; i++)
        if (expr_mentions_param(fn, n->kids[i])) return true;
    return false;
}

/* The methods of a list that put something in it. */
static bool method_fills(const char *name) {
    if (!name) return false;
    return strcmp(name, "append") == 0 || strcmp(name, "insert") == 0 ||
           strcmp(name, "extend") == 0;
}

/* True when the function may change the items of a list that was given
 * to it.
 *
 * The compiler needs to know: the items of a list are known only while
 * the list stays in the hands of the program. A function that puts
 * something in a list it was given may put anything in it. */
static void mut_expr(NComp *nc, NFunc *fn, Node *n) {
    if (!n) return;
    if (n->kind == N_CALL) {
        Node *callee = n->a;
        bool may = true;
        if (callee && callee->kind == N_ATTR) {
            /* A method of the list it is called on. */
            if (callee->a && callee->a->kind == N_NAME &&
                method_fills(callee->name) &&
                expr_mentions_param(fn, callee->a)) {
                fn->mutates_lists = 1;
                return;
            }
            /* The other methods leave the items alone, but what is put
             * in the list may be a list of this function. */
            for (int i = 0; i < n->nkids; i++) {
                if (expr_mentions_param(fn, n->kids[i])) {
                    fn->mutates_lists = 1;
                    return;
                }
            }
            mut_expr(nc, fn, callee->a);
            for (int i = 0; i < n->nkids; i++) mut_expr(nc, fn, n->kids[i]);
            return;
        }
        if (callee && callee->kind == N_NAME) {
            NFunc *target = call_target(nc, fn, callee->name);
            if (target) {
                may = target->mutates_lists;
            } else if (find_builtin(callee->name) ||
                       strcmp(callee->name, "range") == 0) {
                may = false;
            }
        }
        if (may) {
            for (int i = 0; i < n->nkids; i++) {
                if (expr_mentions_param(fn, n->kids[i])) {
                    fn->mutates_lists = 1;
                    return;
                }
            }
        }
    }
    mut_expr(nc, fn, n->a);
    mut_expr(nc, fn, n->b);
    mut_expr(nc, fn, n->c);
    for (int i = 0; i < n->nkids; i++) mut_expr(nc, fn, n->kids[i]);
}

/* The function a definition statement belongs to. */
static NFunc *func_of_stmt(NComp *nc, Stmt *s);

/* True when one of the statements names one of the parameters. */
static bool stmt_mentions_param(NFunc *fn, Stmt *s) {
    if (!s) return false;
    if (expr_mentions_param(fn, s->expr)) return true;
    if (expr_mentions_param(fn, s->expr2)) return true;
    if (expr_mentions_param(fn, s->target)) return true;
    if (expr_mentions_param(fn, s->requires)) return true;
    if (expr_mentions_param(fn, s->ensures)) return true;
    for (int i = 0; i < s->nbody; i++)
        if (stmt_mentions_param(fn, s->body[i])) return true;
    for (int i = 0; i < s->norelse; i++)
        if (stmt_mentions_param(fn, s->orelse[i])) return true;
    return false;
}

static bool body_mentions_param(NFunc *fn, Stmt **body, int nbody) {
    for (int i = 0; i < nbody; i++)
        if (stmt_mentions_param(fn, body[i])) return true;
    return false;
}

/* The statements of a function, and the lists they may change. */
static void mut_stmt(NComp *nc, NFunc *fn, Stmt *s) {
    if (!s) return;
    switch (s->kind) {
        case S_ASSIGN: {
            /* The list may be given another name: then the two names
             * hold the same list, and a change to one is a change to the
             * other. */
            NType vt = infer_expr(nc, fn, s->expr);
            if (value_may_be_list(s->expr, vt) &&
                expr_mentions_param(fn, s->expr)) {
                fn->mutates_lists = 1;
                return;
            }
            if (s->target && s->target->kind == N_INDEX) {
                /* The items of the list change. */
                if (expr_mentions_param(fn, s->target->a)) {
                    fn->mutates_lists = 1;
                    return;
                }
            }
            break;
        }
        case S_AUGASSIGN:
            if (s->target && s->target->kind == N_INDEX) {
                if (expr_mentions_param(fn, s->target->a)) {
                    fn->mutates_lists = 1;
                    return;
                }
            }
            break;
        case S_RETURN:
            if (s->expr) {
                NType vt = infer_expr(nc, fn, s->expr);
                if (value_may_be_list(s->expr, vt) &&
                    expr_mentions_param(fn, s->expr)) {
                    fn->mutates_lists = 1;
                    return;
                }
            }
            break;
        case S_DEF:
            /* A nested function may change a list of this one: it may
             * capture it and put something in it. The body of the
             * definition belongs to the function it defines, and it has
             * a walk of its own. */
            if (body_mentions_param(fn, s->body, s->nbody)) {
                fn->mutates_lists = 1;
            }
            return;
        default: break;
    }
    /* Every expression of the statement may hold a call. */
    mut_expr(nc, fn, s->expr);
    mut_expr(nc, fn, s->expr2);
    for (int i = 0; i < s->nbody; i++) mut_stmt(nc, fn, s->body[i]);
    for (int i = 0; i < s->norelse; i++) mut_stmt(nc, fn, s->orelse[i]);
}

/* The statements of a function, and the lists they may change. */
static void mut_body(NComp *nc, NFunc *fn, Stmt **body, int nbody) {
    for (int i = 0; i < nbody; i++) mut_stmt(nc, fn, body[i]);
}

/* Does the expression name the given name? */
static bool expr_mentions(Node *n, const char *name) {
    if (!n || !name) return false;
    if (n->kind == N_NAME && n->name && strcmp(n->name, name) == 0) return true;
    if (expr_mentions(n->a, name)) return true;
    if (expr_mentions(n->b, name)) return true;
    if (expr_mentions(n->c, name)) return true;
    for (int i = 0; i < n->nkids; i++)
        if (expr_mentions(n->kids[i], name)) return true;
    return false;
}

/* Walks the call sites and gives the parameters their types. */
static void unify_calls(NComp *nc, NFunc *fn, Stmt **body, int nbody, bool *changed);

/* The types of the arguments of a call say what the parameters of the
 * function take. Every call of the function has a say: when two calls
 * disagree, the parameter keeps no type at all.
 *
 * The walk reaches every call of an expression, not only the outermost
 * one: a call that sits in the argument of another call, or in the
 * middle of an arithmetic operation, constrains the parameters just
 * as much as a call that stands on its own.
 *
 * A call that passes an argument of a kind the compiler cannot name
 * holds the kind of its parameter back. The one exception is a call of
 * the function itself that builds its argument out of the parameter:
 * there the unknownness comes from the parameter, and it goes away as
 * soon as the parameter has a kind of its own. */
static void unify_call(NComp *nc, NFunc *fn, Node *call, bool *changed) {
    if (!call) return;
    if (call->kind == N_CALL) {
        Node *callee = call->a;
        if (callee && callee->kind == N_NAME) {
            NFunc *target = call_target(nc, fn, callee->name);
            if (target) {
                /* The fewest arguments any call site gives: when every
                 * call site gives all the arguments, the function does
                 * not have to look at the count. */
                if (call->nkids < target->min_args) target->min_args = call->nkids;
                for (int i = 0; i < call->nkids && i < target->nparams; i++) {
                    NType t = infer_expr(nc, fn, call->kids[i]);
                    uint32_t bit = ty_bit(t);
                    /* The items of a list the argument holds say what
                     * the parameter holds. */
                    if (t == TY_LIST) {
                        NType e = infer_elem(nc, fn, call->kids[i]);
                        if (e != TY_NONE) {
                            uint32_t ebit = ty_bit(e);
                            if (ebit) {
                                if (!(target->pelemask[i] & ebit)) {
                                    target->pelemask[i] |= ebit;
                                    *changed = true;
                                }
                            } else if (!target->pelemunk[i]) {
                                target->pelemunk[i] = 1;
                                *changed = true;
                            }
                        }
                    }
                    if (bit) {
                        if (!(target->pmask[i] & bit)) {
                            target->pmask[i] |= bit;
                            *changed = true;
                        }
                        continue;
                    }
                    /* The kind of the argument is not known. */
                    bool from_self = (fn == target) && target->pnames[i] &&
                        expr_mentions(call->kids[i], target->pnames[i]);
                    if (from_self) {
                        /* The argument is built out of the parameter.
                         * When the parameter has a kind of its own and
                         * the argument still has none, the unknownness
                         * comes from somewhere else.
                         *
                         * The kind of the parameter is the one it has
                         * now, and not the one the call sites show: a
                         * call site that runs before the kind is
                         * settled must not hold it back. */
                        NType have = target->ptypes[i];
                        if (have != TY_ANY && have != TY_NONE) {
                            if (!target->punknown[i]) {
                                target->punknown[i] = 1;
                                *changed = true;
                            }
                        }
                        continue;
                    }
                    if (!target->punknown[i]) {
                        target->punknown[i] = 1;
                        *changed = true;
                    }
                }
            }
        }
        for (int i = 0; i < call->nkids; i++)
            unify_call(nc, fn, call->kids[i], changed);
        return;
    }
    for (int i = 0; i < call->nkids; i++)
        unify_call(nc, fn, call->kids[i], changed);
    unify_call(nc, fn, call->a, changed);
    unify_call(nc, fn, call->b, changed);
    unify_call(nc, fn, call->c, changed);
}

/* The function a definition statement belongs to. */
static NFunc *func_of_stmt(NComp *nc, Stmt *s) {
    for (int i = 0; i < nc->nfuncs; i++)
        if (nc->funcs[i]->stmt == s) return nc->funcs[i];
    return NULL;
}

static void unify_calls(NComp *nc, NFunc *fn, Stmt **body, int nbody, bool *changed) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        unify_call(nc, fn, s->expr, changed);
        unify_call(nc, fn, s->expr2, changed);
        unify_call(nc, fn, s->target, changed);
        /* The body of a definition belongs to the function that is
         * defined there, and not to the function that holds the
         * definition: the names of the body belong to the inner one. */
        if (s->kind == S_DEF) {
            NFunc *nested = func_of_stmt(nc, s);
            if (nested) unify_calls(nc, nested, s->body, s->nbody, changed);
            else unify_calls(nc, fn, s->body, s->nbody, changed);
        } else {
            unify_calls(nc, fn, s->body, s->nbody, changed);
        }
        unify_calls(nc, fn, s->orelse, s->norelse, changed);
    }
}

/* ------------------------------------------------------------ the emitting */

typedef enum {
    LOC_RAW,     /* a whole value: sixteen bytes */
    LOC_INT,     /* a plain number in a register */
    LOC_FLOAT,   /* a double in a vector register */
    LOC_BOOL     /* a boolean: a zero or a one in a register */
} LocKind;

typedef struct {
    LocKind kind;
    int reg;    /* the register that holds the value */
    int slot;   /* the temporary slot, for a raw value */
} Loc;

static int temp_off(NComp *nc, int slot) {
    return nc->cur->temp_base + slot * 16;
}

static int alloc_temp(NComp *nc) {
    int s = nc->tmp_used++;
    if (s > nc->cur->max_tmp) nc->cur->max_tmp = s;
    return s;
}

static void emit_expr(NComp *nc, Node *n, Loc *out);
static void emit_stmt(NComp *nc, Stmt *s);
static void emit_block(NComp *nc, Stmt **body, int nbody);

/* The contracts of a function. */
static bool contract_form_ok(int kind);
static bool contract_name_ok(NComp *nc, NFunc *fn, const char *name);
static void emit_contract(NComp *nc, Node *expr, NFunc *fn, bool post, int line);

/* A number becomes a raw value in a slot. */
static int num_to_raw(NComp *nc, Loc *l);

/* The payload of a number goes into a slot. */
static int num_to_payload(NComp *nc, Loc *l);

/* The place the payload of a number is.
 *
 * The payload of a number is the number itself: an integer, or the
 * bits of a double. It lies in the place of a local when the number
 * comes from a local, in a temporary slot when the number had to be
 * put somewhere, and in a name of the module when the number comes
 * from there. */
typedef struct {
    int kind;      /* TY_INT or TY_FLOAT */
    int off;       /* the offset from the frame pointer, or -1 */
    int gidx;      /* the name of the module, or -1 */
    int imm;       /* a whole number written in the instruction, or -1 */
    const char *fname; /* the name of the piece of the program that holds
                        * the double, when the number is a double the
                        * code knows */
    int fconst;    /* 1 when the number is a double the code knows */
    int inreg;     /* 1 when the number lies in a register */
    int reg;       /* the register that holds the number */
} NumPlace;

/* True when the number of the expression lies where it can be read
 * without the machine writing any code: the number is a local of the
 * function, a name of the module, or a number the code knows.
 *
 * Such a number does not take a register away from the number that is
 * read before it. */
static bool num_in_place(NComp *nc, Node *n, NType type) {
    if (type == TY_INT && n->kind == N_INT) return true;
    if (type == TY_FLOAT && n->kind == N_FLOAT) return true;
    if (type != TY_INT && type != TY_FLOAT) return false;
    if (n->kind != N_NAME) return false;
    int li = -1;
    int fi = resolve_local(nc->cur, n->name, &li);
    if (fi >= 0) {
        NFunc *owner = nc->funcs[fi];
        NLocal *l = &owner->locals[li];
        if (owner == nc->cur && !l->cell && l->type == type) return true;
    }
    int gi = global_find(nc, n->name);
    if (gi >= 0 && nc->gtypes[gi] == type) return true;
    return false;
}

/* The place the payload of the number of an expression is.
 *
 * A number that lies in a local is used where it lies: it is not put
 * in a temporary slot first. That saves the writing and the reading
 * back of every number that takes part in an operation. A number the
 * code knows is used where it is written, too: it never travels
 * through a temporary slot.
 *
 * When the caller allows it, a number the machine has just computed
 * stays in the register it was computed in: the writing of the value
 * in a temporary slot and the reading of it back are saved. The
 * caller must be sure that the number it reads afterwards does not
 * take that register away. */
static void num_place(NComp *nc, Node *n, NType type, NumPlace *p, bool keep_reg) {
    p->kind = type;
    p->off = -1;
    p->gidx = -1;
    p->imm = -1;
    p->fname = NULL;
    p->fconst = 0;
    p->inreg = 0;
    p->reg = 0;
    if (type == TY_INT && n->kind == N_INT &&
        n->ival >= -2147483647LL && n->ival <= 2147483647LL) {
        p->imm = (int)n->ival;
        return;
    }
    if (type == TY_FLOAT && n->kind == N_FLOAT) {
        double d = n->fval;
        uint64_t bits;
        memcpy(&bits, &d, sizeof(bits));
        p->fname = float_const(nc, bits);
        p->fconst = 1;
        return;
    }
    if (type == TY_INT || type == TY_FLOAT) {
        if (n->kind == N_NAME) {
            int li = -1;
            int fi = resolve_local(nc->cur, n->name, &li);
            if (fi >= 0) {
                NFunc *owner = nc->funcs[fi];
                NLocal *l = &owner->locals[li];
                if (owner == nc->cur && !l->cell && l->type == type) {
                    p->off = l->offset;
                    return;
                }
            }
            int gi = global_find(nc, n->name);
            if (gi >= 0 && nc->gtypes[gi] == type) {
                p->gidx = gi;
                return;
            }
        }
    }
    if (keep_reg) {
        /* The value may stay in the register it was computed in. */
        Loc l;
        memset(&l, 0, sizeof(l));
        emit_expr(nc, n, &l);
        if ((type == TY_FLOAT && l.kind == LOC_FLOAT) ||
            (type == TY_INT && l.kind == LOC_INT)) {
            p->inreg = 1;
            p->reg = l.reg;
            return;
        }
        p->off = temp_off(nc, num_to_payload(nc, &l));
        return;
    }
    /* The number goes into a temporary slot. */
    Loc l;
    memset(&l, 0, sizeof(l));
    emit_expr(nc, n, &l);
    p->off = temp_off(nc, num_to_payload(nc, &l));
}

/* True when the two places are the same place.
 *
 * The same number twice in an operation is read once: the machine
 * multiplies a register by itself. */
static bool places_same(NumPlace *pa, NumPlace *pb) {
    if (pa->inreg || pb->inreg) return false;
    if (pa->imm != -1 || pb->imm != -1) return false;
    if (pa->fconst || pb->fconst) return false;
    if (pa->gidx >= 0 || pb->gidx >= 0)
        return pa->gidx >= 0 && pa->gidx == pb->gidx;
    /* The places of the locals and of the temporaries lie under the
     * frame pointer, so their offsets are negative: the mark of a place
     * that is not there is the offset -1. */
    return pa->off != -1 && pa->off == pb->off;
}

/* True when the expression may call something.
 *
 * A call may change the value of a name of the module, and the
 * program reads the sides of an operation from the left to the right:
 * the value of the first side must be kept before the second side is
 * read. Nothing else in an expression reaches the program: reading an
 * attribute and reading an item do not call the program. */
static bool expr_may_call(Node *n) {
    if (!n) return false;
    switch (n->kind) {
        case N_CALL: return true;
        case N_ATTR: return expr_may_call(n->a);
        case N_INDEX: return expr_may_call(n->a) || expr_may_call(n->b);
        case N_BINOP: return expr_may_call(n->a) || expr_may_call(n->b);
        case N_UNOP: return expr_may_call(n->a);
        case N_COMPARE: return expr_may_call(n->a) || expr_may_call(n->b);
        case N_BOOLOP: case N_AND: case N_OR: case N_COND:
            return expr_may_call(n->a) || expr_may_call(n->b) ||
                   expr_may_call(n->c);
        case N_LIST: case N_TUPLE: case N_DICT: {
            for (int i = 0; i < n->nkids; i++)
                if (expr_may_call(n->kids[i])) return true;
            return false;
        }
        default: return false;
    }
}

/* Stops the program when a name of the module has not been assigned
 * yet. It is defined further down, where the globals are written. */
static void emit_global_bound_guard(NComp *nc, int gi, int line);

/* Keeps the value of a name of the module.
 *
 * The value of the name is read now and put in a slot of its own, so
 * that it is still the same when the other side of the operation is
 * read. The name may be changed by that other side. */
static void snapshot_global(NComp *nc, NumPlace *p) {
    if (p->gidx < 0) return;
    emit_global_bound_guard(nc, p->gidx, nc->cur_line);
    int s = alloc_temp(nc);
    int off = temp_off(nc, s);
    x64_lea_r64_rip_symbol(nc->code, X64_R10, nc->gnames[p->gidx]);
    if (p->kind == TY_INT) {
        x64_mov_r64_mem(nc->code, X64_RAX, X64_R10, 0);
        x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_INT);
    } else {
        x64_movsd_xmm_mem(nc->code, X64_XMM0, X64_R10, 0);
        x64_movsd_mem_xmm(nc->code, X64_RBP, off, X64_XMM0);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_FLOAT);
    }
    p->gidx = -1;
    p->off = off;
}

/* Puts the number of the place in a register: a whole number in a
 * general register, a real one in a vector register. The register the
 * scratch holds the address of a name of the module. */
static void load_num(NComp *nc, NumPlace *p, int dst, int scratch) {
    if (p->inreg) {
        /* The number lies in a register already. */
        if (p->kind == TY_INT) {
            if (dst != p->reg) x64_mov_r64_r64(nc->code, dst, p->reg);
        } else {
            if (dst != p->reg) x64_movsd_xmm_xmm(nc->code, dst, p->reg);
        }
        return;
    }
    if (p->imm != -1) {
        x64_mov_r64_imm32(nc->code, dst, p->imm);
        return;
    }
    if (p->fconst) {
        x64_movsd_xmm_rip_symbol(nc->code, dst, p->fname);
        return;
    }
    if (p->gidx >= 0) {
        emit_global_bound_guard(nc, p->gidx, nc->cur_line);
        x64_lea_r64_rip_symbol(nc->code, scratch, nc->gnames[p->gidx]);
        if (p->kind == TY_INT) x64_mov_r64_mem(nc->code, dst, scratch, 0);
        else x64_movsd_xmm_mem(nc->code, dst, scratch, 0);
        return;
    }
    if (p->kind == TY_INT) x64_mov_r64_mem(nc->code, dst, X64_RBP, p->off);
    else x64_movsd_xmm_mem(nc->code, dst, X64_RBP, p->off);
}

/* The payload of a number goes into a slot.
 *
 * The machine reads the payload of a number, and the tag of a number
 * says nothing that it needs: only the payload is written. */
static int num_to_payload(NComp *nc, Loc *l) {
    if (l->kind == LOC_RAW) return l->slot;
    int s = alloc_temp(nc);
    int off = temp_off(nc, s);
    if (l->kind == LOC_FLOAT) x64_movsd_mem_xmm(nc->code, X64_RBP, off, l->reg);
    else x64_mov_mem_r64(nc->code, X64_RBP, off, l->reg);
    l->kind = LOC_RAW;
    l->slot = s;
    return s;
}

/* A number becomes a raw value in a slot. */
static int num_to_raw(NComp *nc, Loc *l) {
    if (l->kind == LOC_RAW) return l->slot;
    int s = alloc_temp(nc);
    int off = temp_off(nc, s);
    if (l->kind == LOC_INT) {
        x64_mov_mem_r64(nc->code, X64_RBP, off, l->reg);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_INT);
    } else if (l->kind == LOC_FLOAT) {
        x64_movsd_mem_xmm(nc->code, X64_RBP, off, l->reg);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_FLOAT);
    } else {
        x64_mov_mem_r64(nc->code, X64_RBP, off, l->reg);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_BOOL);
    }
    l->kind = LOC_RAW;
    l->slot = s;
    return s;
}

/* The raw value in a slot, ready to be handed to the runtime. */
static void load_raw(NComp *nc, int slot, int reg_p, int reg_t) {
    int off = temp_off(nc, slot);
    x64_mov_r64_mem(nc->code, reg_p, X64_RBP, off);
    x64_mov_r64_mem(nc->code, reg_t, X64_RBP, off + 8);
}

/* Stores the result of a call into a slot. */
static void store_result(NComp *nc, int slot) {
    int off = temp_off(nc, slot);
    x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
    x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RDX);
}

/* The call of a runtime helper that takes two values and returns one.
 * The line travels with the call: the helpers that can fail name the
 * place they failed at. */
static void call_binary(NComp *nc, const char *helper, int a, int b, int out_slot, int line) {
    load_raw(nc, a, X64_RDI, X64_RSI);
    load_raw(nc, b, X64_RDX, X64_RCX);
    x64_mov_r32_imm32(nc->code, X64_R8, line);
    x64_call_symbol(nc->code, helper);
    store_result(nc, out_slot);
}

/* The call of a runtime helper that takes one value and returns one. */
static void call_unary(NComp *nc, const char *helper, int a, int out_slot) {
    load_raw(nc, a, X64_RDI, X64_RSI);
    x64_call_symbol(nc->code, helper);
    store_result(nc, out_slot);
}

/* The call of a runtime helper that takes one value and the line of
 * the operation, and returns one value. */
static void call_unary_at(NComp *nc, const char *helper, int a, int out_slot, int line) {
    load_raw(nc, a, X64_RDI, X64_RSI);
    x64_mov_r32_imm32(nc->code, X64_RDX, line);
    x64_call_symbol(nc->code, helper);
    store_result(nc, out_slot);
}

/* The program stops with the reason of an arithmetic failure and with
 * the place it happened, the way the interpreter stops. */
static void emit_fail_arith(NComp *nc, const char *reason, int line) {
    char name[64];
    snprintf(name, sizeof(name), "agmt.msg.%d", nc->ndata);
    data_add(nc, name, (const uint8_t *)reason, strlen(reason) + 1, 1, 0);
    x64_lea_r64_rip_symbol(nc->code, X64_RDI, name);
    x64_mov_r32_imm32(nc->code, X64_RSI, line);
    x64_call_symbol(nc->code, "agm_rt_fail_arith");
}

/* A failure that names the place it happened, the way the interpreter
 * names it: the path of the program, the line and the reason. The path
 * lives in the runtime, which the generated program hands it to when it
 * starts, so only the line and the reason travel with the call. */
static void emit_fail_at(NComp *nc, int line, const char *fmt, ...) {
    char reason[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);
    char name[64];
    snprintf(name, sizeof(name), "agmt.msg.%d", nc->ndata);
    data_add(nc, name, (const uint8_t *)reason, strlen(reason) + 1, 1, 0);
    x64_mov_r32_imm32(nc->code, X64_RDI, line);
    x64_lea_r64_rip_symbol(nc->code, X64_RSI, name);
    x64_call_symbol(nc->code, "agm_rt_fail_at");
}

/* The same failure, but the line is not known when the code is written:
 * it is read from the frame, where the caller left it. */
static void emit_fail_at_frame(NComp *nc, int off_line, const char *fmt, ...) {
    char reason[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);
    char name[64];
    snprintf(name, sizeof(name), "agmt.msg.%d", nc->ndata);
    data_add(nc, name, (const uint8_t *)reason, strlen(reason) + 1, 1, 0);
    x64_mov_r64_mem(nc->code, X64_RDI, X64_RBP, off_line);
    x64_lea_r64_rip_symbol(nc->code, X64_RSI, name);
    x64_call_symbol(nc->code, "agm_rt_fail_at");
}

/* ------------------------------------------------------------- the names */

/* The address of a global, in rax. */
static void emit_global_address(NComp *nc, const char *name) {
    x64_lea_r64_rip_symbol(nc->code, X64_RAX, name);
}

/* The name that holds the bound flag of every name of the module.
 *
 * A name of the module is not defined until the program assigns it, the
 * way the interpreter reports it. The flag of every name is one slot of
 * the data; the slot is zero until an assignment sets it. */
static const char *GBIND_SYM = "agmt.gbound";

/* Stops the program when the name of the module has not been assigned
 * yet, the way the interpreter stops. The failure names the line the
 * read was written at.
 *
 * The check uses registers the arithmetic does not hold its operands
 * in: the value of a name that was already read stays where it is. */
static void emit_global_bound_guard(NComp *nc, int gi, int line) {
    int bad = x64_label(nc->code);
    int after = x64_label(nc->code);
    x64_lea_r64_rip_symbol(nc->code, X64_RSI, GBIND_SYM);
    x64_mov_r64_mem(nc->code, X64_R8, X64_RSI, gi * 8);
    x64_test_r64(nc->code, X64_R8, X64_R8);
    x64_jcc(nc->code, X64_E, bad);
    x64_jmp(nc->code, after);
    x64_bind(nc->code, bad);
    emit_fail_at(nc, line, "name '%s' is not defined", nc->gnames[gi]);
    x64_bind(nc->code, after);
}

/* Loads a value out of a cell. The cell holds a whole value.
 *
 * The address of the cell is kept aside: the register that holds it
 * is taken by the payload of the cell. */
static int emit_cell_load(NComp *nc, int cell_reg) {
    int s = alloc_temp(nc);
    int off = temp_off(nc, s);
    x64_mov_r64_r64(nc->code, X64_R11, cell_reg);
    x64_mov_r64_mem(nc->code, X64_RAX, X64_R11, 0);
    x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
    x64_mov_r64_mem(nc->code, X64_RAX, X64_R11, 8);
    x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RAX);
    return s;
}

/* The cell of a local. */
static void emit_cell_pointer(NComp *nc, NFunc *fn, int local) {
    x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, fn->locals[local].offset);
}

/* The capture of a name, in rax: the address of the cell.
 *
 * The environment is read from the frame, not from the register the
 * caller left it in: the runtime takes that register away every time it
 * is called. */
static void emit_capture(NComp *nc, NFunc *fn, int func, int local) {
    int idx = free_index(fn, func, local);
    if (idx < 0) { fail(nc, 0, "the capture is missing"); return; }
    x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, fn->off_env);
    x64_mov_r64_mem(nc->code, X64_RAX, X64_RAX, idx * 8);
}

/* ------------------------------------------------------------ the loads */

/* Loads a name into a location. */
static bool emit_load_name(NComp *nc, const char *name, Loc *out) {
    NFunc *fn = nc->cur;
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi >= 0) {
        NFunc *owner = nc->funcs[fi];
        NLocal *l = &owner->locals[li];
        if (owner == fn) {
            if (l->cell) {
                emit_cell_pointer(nc, fn, li);
                out->kind = LOC_RAW;
                out->slot = emit_cell_load(nc, X64_RAX);
                return true;
            }
            if (!l->need_init && (l->type == TY_INT || l->type == TY_BOOL)) {
                x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, l->offset);
                out->kind = LOC_INT;
                out->reg = X64_RAX;
                return true;
            }
            if (!l->need_init && l->type == TY_FLOAT) {
                x64_movsd_xmm_mem(nc->code, X64_XMM0, X64_RBP, l->offset);
                out->kind = LOC_FLOAT;
                out->reg = X64_XMM0;
                return true;
            }
            /* A local that may be read before it is assigned holds a
             * whole value: the whole value is read, so that the None it
             * holds before the assignment is the None the interpreter
             * gives. */
            int s = alloc_temp(nc);
            int off = temp_off(nc, s);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, l->offset);
            x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, l->offset + 8);
            x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RAX);
            out->kind = LOC_RAW;
            out->slot = s;
            return true;
        }
        /* A capture: the cell lives in the environment. */
        emit_capture(nc, fn, fi, li);
        out->kind = LOC_RAW;
        out->slot = emit_cell_load(nc, X64_RAX);
        return true;
    }
    if (global_find(nc, name) >= 0) {
        int gi = global_find(nc, name);
        /* A name of the module that has not been assigned is not
         * defined: the program stops when it reads it, the way the
         * interpreter stops. */
        emit_global_bound_guard(nc, gi, nc->cur_line);
        NType gt = nc->gtypes[gi];
        /* A name of the module that holds a number is read as a number:
         * the payload of the name is the number itself. */
        if (gt == TY_INT || gt == TY_BOOL) {
            emit_global_address(nc, name);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RAX, 0);
            out->kind = LOC_INT;
            out->reg = X64_RAX;
            return true;
        }
        if (gt == TY_FLOAT) {
            emit_global_address(nc, name);
            x64_movsd_xmm_mem(nc->code, X64_XMM0, X64_RAX, 0);
            out->kind = LOC_FLOAT;
            out->reg = X64_XMM0;
            return true;
        }
        int s = alloc_temp(nc);
        int off = temp_off(nc, s);
        emit_global_address(nc, name);
        x64_mov_r64_mem(nc->code, X64_RCX, X64_RAX, 0);
        x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RCX);
        x64_mov_r64_mem(nc->code, X64_RCX, X64_RAX, 8);
        x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RCX);
        out->kind = LOC_RAW;
        out->slot = s;
        return true;
    }
    return false;
}

/* ---------------------------------------------------------- the truth test */

/* Branches to `label` when the value is false. */
static void emit_test_false(NComp *nc, Loc *l, NType type, int label) {
    if (l->kind == LOC_INT || l->kind == LOC_BOOL) {
        x64_test_r64(nc->code, l->reg, l->reg);
        x64_jcc(nc->code, X64_E, label);
        return;
    }
    if (l->kind == LOC_FLOAT) {
        /* A float is false when it is zero. A nan is not zero, so it is
         * true; the comparison tells the two apart. */
        x64_xorpd(nc->code, X64_XMM1, X64_XMM1);   /* xmm1 is zero */
        x64_ucomisd(nc->code, X64_XMM0, X64_XMM1);  /* the value against zero */
        x64_jcc(nc->code, X64_E, label);
        return;
    }
    int s = num_to_raw(nc, l);
    load_raw(nc, s, X64_RDI, X64_RSI);
    x64_call_symbol(nc->code, "agm_rt_truthy");
    x64_test_r64(nc->code, X64_RAX, X64_RAX);
    x64_jcc(nc->code, X64_E, label);
    (void)type;
}

/* -------------------------------------------------------------- the calls */

/* The functions of the modules the program imports. */
typedef struct {
    const char *module;
    const char *name;
    const char *helper;
} NModuleFn;

static const NModuleFn MODULE_FNS[] = {
    {"agm", "grad", "agm_rt_grad"},
    {"agm", "pack", "agm_rt_pack"},
    {"agm", "unpack", "agm_rt_unpack"},
    {"agm", "stats", "agm_rt_stats"},
    {"agm", "module", "agm_rt_module_new"},
    {"agm", "module_add", "agm_rt_module_add"},
    {"agm", "redirect", "agm_rt_redirect"},
    {"agm", "par_collect", "agm_rt_par_collect_fn"},
    {"agm", "par_run", "agm_rt_par_run_fn"},
    {"math", "sin", "agm_rt_math_sin"},
    {"math", "cos", "agm_rt_math_cos"},
    {"math", "tan", "agm_rt_math_tan"},
    {"math", "sqrt", "agm_rt_math_sqrt"},
    {"math", "exp", "agm_rt_math_exp"},
    {"math", "log", "agm_rt_math_log"},
    {"math", "pow", "agm_rt_math_pow"},
    {"math", "floor", "agm_rt_math_floor"},
    {"math", "ceil", "agm_rt_math_ceil"},
    {"math", "pi", "agm_rt_math_pi"},
    {"math", "e", "agm_rt_math_e"},
    {"time", "now", "agm_rt_time_now"},
    {"time", "clock", "agm_rt_time_clock"},
    {"rand", "seed", "agm_rt_rand_seed"},
    {"rand", "next", "agm_rt_rand_next"},
    {"rand", "uniform", "agm_rt_rand_uniform"},
};

static const NModuleFn *find_module_fn(const char *module, const char *name) {
    for (size_t i = 0; i < sizeof(MODULE_FNS) / sizeof(MODULE_FNS[0]); i++)
        if (strcmp(MODULE_FNS[i].module, module) == 0 &&
            strcmp(MODULE_FNS[i].name, name) == 0) return &MODULE_FNS[i];
    return NULL;
}

/* A number becomes a whole value in the slot that is given. The slot
 * may be one the value already lies in, and then nothing is done. */
static void num_to_raw_at(NComp *nc, Loc *l, int slot) {
    if (l->kind == LOC_RAW) {
        if (l->slot == slot) return;
        x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, l->slot));
        x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, slot), X64_RAX);
        x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, l->slot) + 8);
        x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, slot) + 8, X64_RAX);
        return;
    }
    int off = temp_off(nc, slot);
    if (l->kind == LOC_INT) {
        x64_mov_mem_r64(nc->code, X64_RBP, off, l->reg);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_INT);
    } else if (l->kind == LOC_FLOAT) {
        x64_movsd_mem_xmm(nc->code, X64_RBP, off, l->reg);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_FLOAT);
    } else {
        x64_mov_mem_r64(nc->code, X64_RBP, off, l->reg);
        x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_BOOL);
    }
}

/* The argument area of a call. Every argument takes one slot. */
static int emit_args(NComp *nc, Node *call, int *nargs) {
    int n = call->nkids;
    *nargs = n;
    /* The slots of the arguments are reserved first, so that they lie
     * next to each other: the callee reads them as an array. */
    int base = nc->tmp_used;
    for (int i = 0; i < n; i++) alloc_temp(nc);
    for (int i = 0; i < n; i++) {
        Loc l;
        memset(&l, 0, sizeof(l));
        emit_expr(nc, call->kids[i], &l);
        /* The value goes straight into the place of the argument: it
         * is not put in a temporary slot first. */
        num_to_raw_at(nc, &l, base + i);
    }
    return base;
}

/* The call of a method of a container.
 *
 * When the compiler knows the kind of the object the method belongs to,
 * the method is called by its number: the name is not looked up and the
 * method is not made, so the call costs a call and nothing else. The
 * answer is false when the kind is not known, and then the general way
 * is used. */
static bool emit_call_method(NComp *nc, Node *call, Node *callee, Loc *out) {
    if (!callee->name) return false;
    NType to = infer_expr(nc, nc->cur, callee->a);
    const char *kind = NULL;
    if (to == TY_LIST) kind = "list";
    else if (to == TY_STR) kind = "str";
    else if (to == TY_DICT) kind = "dict";
    if (!kind) return false;
    int id = agmt_method_id(kind, callee->name);
    if (id < 0) return false;
    /* the object the method belongs to */
    Loc recv;
    memset(&recv, 0, sizeof(recv));
    emit_expr(nc, callee->a, &recv);
    int rs = num_to_raw(nc, &recv);
    /* the arguments of the method */
    int nargs = 0;
    int base = emit_args(nc, call, &nargs);
    load_raw(nc, rs, X64_RDI, X64_RSI);
    x64_mov_r32_imm32(nc->code, X64_RDX, id);
    x64_lea_r64(nc->code, X64_RCX, X64_RBP, temp_off(nc, base));
    x64_mov_r32_imm32(nc->code, X64_R8, nargs);
    x64_mov_r32_imm32(nc->code, X64_R9, call->line);
    x64_call_symbol(nc->code, "agm_rt_call_method");
    int s = alloc_temp(nc);
    store_result(nc, s);
    out->kind = LOC_RAW;
    out->slot = s;
    return true;
}

/* The call of a function of the program. */
static void emit_call_function(NComp *nc, Node *call, NFunc *target, Loc *out) {    int nargs = 0;
    if (target->fast_abi) {
        /* The arguments of the function come in registers.
         *
         * The reading of an argument uses the registers of the
         * compiler, so the arguments go into the area of the
         * temporaries first when there is more than one of them: the
         * registers are filled at the end, when nothing can take them
         * away. One argument goes straight into its register.
         *
         * Only the payload of a number travels: the kind of the value
         * is known, so the tag is of no use. */
        int n = call->nkids;
        int base = -1;
        if (n > 1) {
            base = nc->tmp_used;
            for (int i = 0; i < n; i++) alloc_temp(nc);
        }
        for (int i = 0; i < n; i++) {
            Loc l;
            memset(&l, 0, sizeof(l));
            emit_expr(nc, call->kids[i], &l);
            int reg = target->arg_reg[i];
            if (base >= 0) {
                int off = temp_off(nc, base + i);
                if (l.kind == LOC_RAW) {
                    x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, l.slot));
                    x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
                } else {
                    x64_mov_mem_r64(nc->code, X64_RBP, off, l.reg);
                }
            } else if (l.kind == LOC_RAW) {
                x64_mov_r64_mem(nc->code, reg, X64_RBP, temp_off(nc, l.slot));
            } else {
                x64_mov_r64_r64(nc->code, reg, l.reg);
            }
        }
        if (base >= 0) {
            for (int i = 0; i < n; i++)
                x64_mov_r64_mem(nc->code, target->arg_reg[i], X64_RBP,
                                temp_off(nc, base + i));
        }
        x64_call_label(nc->code, target->label);
        int s = alloc_temp(nc);
        store_result(nc, s);
        out->kind = LOC_RAW;
        out->slot = s;
        return;
    }
    int base = emit_args(nc, call, &nargs);
    int ndefaults = 0;
    for (int i = 0; i < target->nparams; i++)
        if (target->pdefaults[i]) ndefaults++;
    if (target->parent == NULL && target->nfrees == 0 && ndefaults == 0) {
        /* A function of the module that captures nothing: the call is a
         * plain call, and the closure is not even needed. */
        x64_lea_r64(nc->code, X64_RDI, X64_RBP, temp_off(nc, base));
        x64_xor_r64(nc->code, X64_RSI, X64_RSI);
        x64_mov_r32_imm32(nc->code, X64_RDX, nargs);
        x64_mov_r32_imm32(nc->code, X64_RCX, call->line);
        x64_call_label(nc->code, target->label);
    } else {
        /* The closure lives in the name: the call goes through it. */
        Loc fl;
        memset(&fl, 0, sizeof(fl));
        if (!emit_load_name(nc, target->name, &fl)) {
            fail(nc, call->line, "the function '%s' is not known", target->name);
            return;
        }
        int fs = num_to_raw(nc, &fl);
        x64_mov_r64_mem(nc->code, X64_R11, X64_RBP, temp_off(nc, fs));
        x64_mov_r64_mem(nc->code, X64_RAX, X64_R11, 0);      /* the code */
        x64_mov_r64_mem(nc->code, X64_RSI, X64_R11, 8);      /* the environment */
        x64_lea_r64(nc->code, X64_RDI, X64_RBP, temp_off(nc, base));
        x64_mov_r32_imm32(nc->code, X64_RDX, nargs);
        x64_mov_r32_imm32(nc->code, X64_RCX, call->line);
        x64_call_r64(nc->code, X64_RAX);
    }
    int s = alloc_temp(nc);
    store_result(nc, s);
    out->kind = LOC_RAW;
    out->slot = s;
}

/* The statistics describe the work the bytecode machine did. A native
 * program runs no bytecode, so there is nothing there to measure: the
 * program is refused rather than given numbers that mean nothing. */
static bool refuse_stats(NComp *nc, Node *callee, int line) {
    if (!callee || callee->kind != N_ATTR) return false;
    Node *obj = callee->a;
    if (!obj || obj->kind != N_NAME) return false;
    if (strcmp(obj->name, "agm") != 0) return false;
    if (!callee->name || strcmp(callee->name, "stats") != 0) return false;
    fail(nc, line,
         "the statistics of the bytecode machine are not in the native backend yet");
    return true;
}

/* The call of a builtin. */
static void emit_call_builtin(NComp *nc, Node *call, const NBuiltin *b, Loc *out) {
    int nargs = 0;
    int base = emit_args(nc, call, &nargs);
    int s = alloc_temp(nc);
    if (b->nargs < 0) {
        x64_lea_r64(nc->code, X64_RDI, X64_RBP, temp_off(nc, base));
        x64_mov_r32_imm32(nc->code, X64_RSI, nargs);
    } else if (b->nargs == 1) {
        load_raw(nc, base, X64_RDI, X64_RSI);
    } else {
        load_raw(nc, base, X64_RDI, X64_RSI);
        load_raw(nc, base + 1, X64_RDX, X64_RCX);
    }
    x64_call_symbol(nc->code, b->helper);
    if (b->rettype == TY_NONE) {
        /* The print returns nothing. */
        x64_mov_r32_imm32(nc->code, X64_RAX, 0);
        x64_mov_r32_imm32(nc->code, X64_RDX, NT_NIL);
    }
    store_result(nc, s);
    out->kind = LOC_RAW;
    out->slot = s;
}

/* The call of a function of a module. */
/* Builds the raw value of a string into a slot. Used for the names a
 * module and its member are looked up by. */
static void emit_str_raw(NComp *nc, const char *s, size_t len, int slot);

static void emit_call_module(NComp *nc, Node *call, const NModuleFn *m, Loc *out) {
    int nargs = 0;
    int base = emit_args(nc, call, &nargs);
    if (m->helper[0] == '\0') {
        /* An AGM-implemented member. The module is resolved through the
         * redirect registry and the member is an AGM function, so the
         * call runs as AGM machine code. */
        int ms = alloc_temp(nc), fs = alloc_temp(nc);
        emit_str_raw(nc, m->module, strlen(m->module), ms);
        emit_str_raw(nc, m->name, strlen(m->name), fs);
        load_raw(nc, ms, X64_RDI, X64_RSI);
        load_raw(nc, fs, X64_RDX, X64_RCX);
        x64_lea_r64(nc->code, X64_R8, X64_RBP, temp_off(nc, base));
        x64_mov_r32_imm32(nc->code, X64_R9, nargs);
        x64_call_symbol(nc->code, "agm_rt_call_module_fn");
        int s = alloc_temp(nc);
        store_result(nc, s);
        out->kind = LOC_RAW;
        out->slot = s;
        return;
    }
    x64_lea_r64(nc->code, X64_RDI, X64_RBP, temp_off(nc, base));
    x64_mov_r32_imm32(nc->code, X64_RSI, nargs);
    x64_call_symbol(nc->code, m->helper);
    int s = alloc_temp(nc);
    store_result(nc, s);
    out->kind = LOC_RAW;
    out->slot = s;
}

/* The call of the range builtin. */
static void emit_call_range(NComp *nc, Node *call, Loc *out) {
    int nargs = 0;
    int base = emit_args(nc, call, &nargs);
    int s = alloc_temp(nc);
    x64_lea_r64(nc->code, X64_RDI, X64_RBP, temp_off(nc, base));
    x64_mov_r32_imm32(nc->code, X64_RSI, nargs);
    x64_call_symbol(nc->code, "agm_rt_range_args");
    store_result(nc, s);
    out->kind = LOC_RAW;
    out->slot = s;
}

/* ------------------------------------------------------------- arithmetic */

/* True when the expression is a name that may be read before it is
 * assigned.
 *
 * Such a name holds a whole value: before the assignment it holds None,
 * and the arithmetic and the comparison of the number it holds have to
 * go through the runtime, which refuses the None. The places that read
 * the number where it lies are left to the names that are assigned
 * before they are read. */
static bool operand_need_init(NComp *nc, Node *n) {
    if (!n || n->kind != N_NAME || !n->name) return false;
    int li = -1;
    int fi = resolve_local(nc->cur, n->name, &li);
    if (fi < 0 || nc->funcs[fi] != nc->cur) return false;
    return nc->cur->locals[li].need_init;
}

/* The arithmetic of two numbers, when the compiler knows the types. */
static bool emit_numeric_binop(NComp *nc, Node *n, NType ta, NType tb, Loc *out) {
    int op = n->op;
    if (op == 7) return false;                 /* the power is always general */
    if (operand_need_init(nc, n->a) || operand_need_init(nc, n->b))
        return false;                          /* the runtime checks the value */
    if (ta == TY_INT && tb == TY_INT) {
        /* The two operands are read where they lie. The registers the
         * compiler uses for plain numbers are few, so the places are
         * settled before the operands are read.
         *
         * When a side of the operation is a number the code knows, the
         * operation is made with that number written in the instruction,
         * and the other side goes into the first register. The
         * subtraction keeps the order of its sides, so only the other
         * two operations may turn the sides around. */
        NumPlace pa, pb;
        /* The first operand stays in its register when the second one
         * does not take that register away. */
        bool keep = num_in_place(nc, n->b, tb);
        num_place(nc, n->a, ta, &pa, keep);
        /* The program reads the sides from the left to the right: the
         * value of the first side is kept before the second side is
         * read, because the second side may change it. */
        if (expr_may_call(n->b)) snapshot_global(nc, &pa);
        num_place(nc, n->b, tb, &pb, false);
        bool same = places_same(&pa, &pb) && pa.kind == pb.kind;
        bool left_imm = (pa.imm != -1);
        bool right_imm = (pb.imm != -1);
        bool imm_form = false;
        int immval = 0;
        if (op == 0 || op == 2) {
            if (left_imm && !right_imm) { imm_form = true; immval = pa.imm; }
            else if (!left_imm && right_imm) { imm_form = true; immval = pb.imm; }
        } else if (op == 1) {
            if (!left_imm && right_imm) { imm_form = true; immval = pb.imm; }
        }
        if (imm_form) {
            if (left_imm) load_num(nc, &pb, X64_RAX, X64_R10);
            else load_num(nc, &pa, X64_RAX, X64_R10);
        } else {
            load_num(nc, &pa, X64_RAX, X64_R10);
            /* The same number twice is read once: the machine multiplies
             * a register by itself. */
            if (!(same && op == 2)) load_num(nc, &pb, X64_RCX, X64_R11);
        }
        if (op == 3) {
            /* A division always gives a float. The divisor may not be
             * zero, the way the runtime refuses it. */
            int not_zero = x64_label(nc->code);
            x64_test_r64(nc->code, X64_RCX, X64_RCX);
            x64_jcc(nc->code, X64_NE, not_zero);
            emit_fail_arith(nc, "division by zero", n->line);
            x64_bind(nc->code, not_zero);
            x64_cvtsi2sd(nc->code, X64_XMM0, X64_RAX);
            x64_cvtsi2sd(nc->code, X64_XMM1, X64_RCX);
            x64_divsd(nc->code, X64_XMM0, X64_XMM1);
            out->kind = LOC_FLOAT;
            out->reg = X64_XMM0;
            return true;
        }
        if (op == 0 || op == 1 || op == 2) {
            /* The addition, the subtraction and the multiplication of
             * two whole numbers may not overflow, the way the runtime
             * refuses it. */
            int fits = x64_label(nc->code);
            if (op == 0) {
                if (imm_form) x64_add_r64_imm32(nc->code, X64_RAX, immval);
                else x64_add_r64(nc->code, X64_RAX, X64_RCX);
            } else if (op == 1) {
                if (imm_form) x64_sub_r64_imm32(nc->code, X64_RAX, immval);
                else x64_sub_r64(nc->code, X64_RAX, X64_RCX);
            } else {
                if (imm_form) x64_imul_r64_imm32(nc->code, X64_RAX, immval);
                else if (same) x64_imul_r64(nc->code, X64_RAX, X64_RAX);
                else x64_imul_r64(nc->code, X64_RAX, X64_RCX);
            }
            x64_jcc(nc->code, X64_NO, fits);   /* the jump is taken when it fits */
            {
                /* The runtime names the operation that overflowed. */
                char reason[32];
                snprintf(reason, sizeof(reason), "integer overflow in '%c'",
                         op == 0 ? '+' : (op == 1 ? '-' : '*'));
                emit_fail_arith(nc, reason, n->line);
            }
            x64_bind(nc->code, fits);
        } else if (op == 4 || op == 5) {
            /* The floor and the remainder. The divisor may not be zero. */
            int not_zero = x64_label(nc->code);
            int done = x64_label(nc->code);
            x64_test_r64(nc->code, X64_RCX, X64_RCX);
            x64_jcc(nc->code, X64_NE, not_zero);
            emit_fail_arith(nc, "division by zero", n->line);
            x64_bind(nc->code, not_zero);
            x64_cqo(nc->code);
            x64_idiv_r64(nc->code, X64_RCX);
            /* The quotient is in rax and the remainder in rdx. When the
             * remainder is not zero and the signs differ, the answer
             * moves one step towards the floor. */
            x64_test_r64(nc->code, X64_RDX, X64_RDX);
            x64_jcc(nc->code, X64_E, done);
            x64_setcc_z(nc->code, X64_L, X64_R8);
            x64_test_r64(nc->code, X64_RCX, X64_RCX);
            x64_setcc_z(nc->code, X64_L, X64_R9);
            x64_xor_r64(nc->code, X64_R8, X64_R9);
            x64_jcc(nc->code, X64_E, done);
            if (op == 4) {
                /* the quotient moves one step towards the floor */
                x64_mov_r64_imm64(nc->code, X64_R11, 1);
                x64_sub_r64(nc->code, X64_RAX, X64_R11);
            } else {
                /* the remainder takes the sign of the divisor */
                x64_add_r64(nc->code, X64_RDX, X64_RCX);
            }
            x64_bind(nc->code, done);
            /* the remainder is the answer of the modulo */
            if (op == 5) x64_mov_r64_r64(nc->code, X64_RAX, X64_RDX);
            out->kind = LOC_INT;
            out->reg = X64_RAX;
            return true;
        }
        out->kind = LOC_INT;
        out->reg = X64_RAX;
        return true;
    }
    if ((ta == TY_FLOAT || ta == TY_INT) && (tb == TY_FLOAT || tb == TY_INT)) {
        /* The two operands are read as doubles. A whole number is
         * turned into one first. The type the compiler knows says how
         * the value is laid out: the kind of the place the value comes
         * from does not, because a whole value may be a double even
         * when it does not sit in a register. */
        NumPlace pa, pb;
        /* The first operand stays in its register when the second one
         * does not take that register away. */
        bool keep = num_in_place(nc, n->b, tb);
        num_place(nc, n->a, ta, &pa, keep);
        /* The program reads the sides from the left to the right: the
         * value of the first side is kept before the second side is
         * read, because the second side may change it. */
        if (expr_may_call(n->b)) snapshot_global(nc, &pa);
        num_place(nc, n->b, tb, &pb, false);
        bool same = places_same(&pa, &pb);
        if (pa.kind == TY_FLOAT) load_num(nc, &pa, X64_XMM0, X64_R10);
        else {
            load_num(nc, &pa, X64_RAX, X64_R10);
            x64_cvtsi2sd(nc->code, X64_XMM0, X64_RAX);
        }
        /* The same number twice is read once: the machine multiplies a
         * register by itself. */
        if (!(same && op == 2)) {
            if (pb.kind == TY_FLOAT) load_num(nc, &pb, X64_XMM1, X64_R11);
            else {
                load_num(nc, &pb, X64_RAX, X64_R11);
                x64_cvtsi2sd(nc->code, X64_XMM1, X64_RAX);
            }
        }
        if (op == 0) x64_addsd(nc->code, X64_XMM0, X64_XMM1);
        else if (op == 1) x64_subsd(nc->code, X64_XMM0, X64_XMM1);
        else if (op == 2) {
            if (same) x64_mulsd(nc->code, X64_XMM0, X64_XMM0);
            else x64_mulsd(nc->code, X64_XMM0, X64_XMM1);
        }
        else if (op == 3) {
            /* The divisor may not be zero, the way the runtime refuses
             * it. */
            int not_zero = x64_label(nc->code);
            x64_xorpd(nc->code, X64_XMM2, X64_XMM2);   /* xmm2 is zero */
            x64_ucomisd(nc->code, X64_XMM1, X64_XMM2);  /* the divisor against zero */
            x64_jcc(nc->code, X64_NE, not_zero);
            emit_fail_arith(nc, "division by zero", n->line);
            x64_bind(nc->code, not_zero);
            x64_divsd(nc->code, X64_XMM0, X64_XMM1);
        }
        else if (op == 4 || op == 5) {
            /* The floor and the remainder of two doubles are left to the
             * runtime, which knows the rules of the language. */
            return false;
        }
        out->kind = LOC_FLOAT;
        out->reg = X64_XMM0;
        return true;
    }
    return false;
}

/* The arithmetic of two values, whatever they are. */
static void emit_general_binop(NComp *nc, Node *n, Loc *out) {
    static const char *HELPERS[] = {
        "agm_rt_add", "agm_rt_sub", "agm_rt_mul", "agm_rt_div",
        "agm_rt_floordiv", "agm_rt_mod", NULL, "agm_rt_pow"
    };
    int op = n->op;
    if (op < 0 || op > 7 || !HELPERS[op]) {
        fail(nc, n->line, "unknown operator");
        return;
    }
    Loc a, b;
    /* Each side goes into its slot right away: the registers the
     * compiler uses for the plain numbers are few, and the reading of
     * the second side would take the first one away. */
    emit_expr(nc, n->a, &a);
    int as = num_to_raw(nc, &a);
    emit_expr(nc, n->b, &b);
    int bs = num_to_raw(nc, &b);
    int s = alloc_temp(nc);
    call_binary(nc, HELPERS[op], as, bs, s, n->line);
    out->kind = LOC_RAW;
    out->slot = s;
}

/* ------------------------------------------------------------- comparison */

/* The comparison of two numbers, left in the flags.
 *
 * The answer of the comparison is the state of the flags, so a branch
 * may read it there: the answer never has to become a boolean first.
 * The condition the answer gives is written in *cc: it is true when
 * the comparison holds.
 *
 * The types tell whether the comparison can be made by the machine
 * itself; the operands go into their slots first, because the
 * registers the compiler uses for plain numbers are few.
 *
 * A number whose kind is not known yet - the type that stands for
 * "an integer or a double" - is left to the runtime: the slot of
 * such a value holds a whole value, and the machine cannot read the
 * payload of a whole value as a number. */
static bool emit_compare_flags(NComp *nc, Node *n, NType ta, NType tb, int *cc) {
    int op = n->op;
    if (op > 5) return false;
    if (operand_need_init(nc, n->a) || operand_need_init(nc, n->b))
        return false;                          /* the runtime checks the value */
    bool a_int = (ta == TY_INT), b_int = (tb == TY_INT);
    bool a_num = (ta == TY_INT || ta == TY_FLOAT);
    bool b_num = (tb == TY_INT || tb == TY_FLOAT);
    if (!a_num || !b_num) return false;
    /* The equality of two doubles needs two conditions, so the machine
     * cannot leave the answer in the flags alone. The operands must not
     * be read yet: the caller reads them again, and a side of the
     * comparison that has a meaning of its own must happen once. */
    if ((op == 4 || op == 5) && !(a_int && b_int)) return false;
    NumPlace pa, pb;
    /* The first operand stays in its register when the second one does
     * not take that register away. */
    bool keep = num_in_place(nc, n->b, tb);
    num_place(nc, n->a, ta, &pa, keep);
    /* The program reads the sides from the left to the right: the value
     * of the first side is kept before the second side is read, because
     * the second side may change it. */
    if (expr_may_call(n->b)) snapshot_global(nc, &pa);
    num_place(nc, n->b, tb, &pb, false);
    if (a_int && b_int) {
        /* When a side of the comparison is a number the code knows, the
         * comparison is made with that number written in the
         * instruction. */
        if (pa.imm == -1 && pb.imm != -1) {
            load_num(nc, &pa, X64_RAX, X64_R10);
            x64_cmp_r64_imm32(nc->code, X64_RAX, pb.imm);
        } else {
            load_num(nc, &pa, X64_RAX, X64_R10);
            load_num(nc, &pb, X64_RCX, X64_R11);
            x64_cmp_r64(nc->code, X64_RAX, X64_RCX);   /* the flags of a against b */
        }
        switch (op) {
            case 0: *cc = X64_L; break;
            case 1: *cc = X64_LE; break;
            case 2: *cc = X64_G; break;
            case 3: *cc = X64_GE; break;
            case 4: *cc = X64_E; break;
            default: *cc = X64_NE; break;
        }
        return true;
    }
    /* The two operands are read as doubles. The type the compiler
     * knows says how the value is laid out. */
    if (pa.kind == TY_FLOAT) load_num(nc, &pa, X64_XMM0, X64_R10);
    else {
        load_num(nc, &pa, X64_RAX, X64_R10);
        x64_cvtsi2sd(nc->code, X64_XMM0, X64_RAX);
    }
    if (pb.kind == TY_FLOAT) load_num(nc, &pb, X64_XMM1, X64_R11);
    else {
        load_num(nc, &pb, X64_RAX, X64_R11);
        x64_cvtsi2sd(nc->code, X64_XMM1, X64_RAX);
    }
    /* The comparison is made the other way round, so that a nan gives
     * false for every order. */
    if (op == 0) { x64_ucomisd(nc->code, X64_XMM1, X64_XMM0); *cc = X64_A; }
    else if (op == 1) { x64_ucomisd(nc->code, X64_XMM1, X64_XMM0); *cc = X64_AE; }
    else if (op == 2) { x64_ucomisd(nc->code, X64_XMM0, X64_XMM1); *cc = X64_A; }
    else { x64_ucomisd(nc->code, X64_XMM0, X64_XMM1); *cc = X64_AE; }
    return true;
}

/* The comparison of two numbers. */
static bool emit_numeric_compare(NComp *nc, Node *n, NType ta, NType tb, Loc *out) {
    int op = n->op;
    if (op > 5) return false;
    if (operand_need_init(nc, n->a) || operand_need_init(nc, n->b))
        return false;                          /* the runtime checks the value */
    int cc;
    if (emit_compare_flags(nc, n, ta, tb, &cc)) {
        x64_setcc_z(nc->code, cc, X64_RAX);
        out->kind = LOC_BOOL;
        out->reg = X64_RAX;
        return true;
    }
    bool a_int = (ta == TY_INT), b_int = (tb == TY_INT);
    bool a_num = (ta == TY_INT || ta == TY_FLOAT);
    bool b_num = (tb == TY_INT || tb == TY_FLOAT);
    if (!a_num || !b_num) return false;
    if (a_int && b_int) return false;   /* the whole numbers were compared above */
    NumPlace pa, pb;
    /* The first operand stays in its register when the second one does
     * not take that register away. */
    bool keep = num_in_place(nc, n->b, tb);
    num_place(nc, n->a, ta, &pa, keep);
    /* The program reads the sides from the left to the right: the value
     * of the first side is kept before the second side is read, because
     * the second side may change it. */
    if (expr_may_call(n->b)) snapshot_global(nc, &pa);
    num_place(nc, n->b, tb, &pb, false);
    {
        /* The two operands are read as doubles. The type the compiler
         * knows says how the value is laid out. */
        if (pa.kind == TY_FLOAT) load_num(nc, &pa, X64_XMM0, X64_R10);
        else {
            load_num(nc, &pa, X64_RAX, X64_R10);
            x64_cvtsi2sd(nc->code, X64_XMM0, X64_RAX);
        }
        if (pb.kind == TY_FLOAT) load_num(nc, &pb, X64_XMM1, X64_R11);
        else {
            load_num(nc, &pb, X64_RAX, X64_R11);
            x64_cvtsi2sd(nc->code, X64_XMM1, X64_RAX);
        }
        if (op == 4) {
            /* equal, and not a nan */
            x64_ucomisd(nc->code, X64_XMM1, X64_XMM0);
            x64_setcc_z(nc->code, X64_E, X64_RAX);
            x64_setcc_z(nc->code, X64_NP, X64_RCX);
            x64_and_r64(nc->code, X64_RAX, X64_RCX);
        } else {
            x64_ucomisd(nc->code, X64_XMM1, X64_XMM0);
            x64_setcc_z(nc->code, X64_NE, X64_RAX);
            x64_setcc_z(nc->code, X64_P, X64_RCX);
            x64_or_r64(nc->code, X64_RAX, X64_RCX);
        }
        out->kind = LOC_BOOL;
        out->reg = X64_RAX;
        return true;
    }
}

/* The condition that tells the other way round. */
static int cc_turned(int cc) {
    switch (cc) {
        case X64_L: return X64_GE;
        case X64_GE: return X64_L;
        case X64_LE: return X64_G;
        case X64_G: return X64_LE;
        case X64_E: return X64_NE;
        case X64_NE: return X64_E;
        case X64_A: return X64_BE;
        case X64_BE: return X64_A;
        case X64_AE: return X64_B;
        case X64_B: return X64_AE;
        case X64_P: return X64_NP;
        case X64_NP: return X64_P;
        default: return cc;
    }
}

/* The branch of a statement, when the condition is false.
 *
 * A comparison of two numbers leaves its answer in the flags, so the
 * branch reads it there: the answer never becomes a boolean first. */
static void emit_cond_false(NComp *nc, Node *cond, int false_label) {
    if (cond) nc->cur_line = cond->line;
    if (cond && cond->kind == N_COMPARE) {
        NType ta = infer_expr(nc, nc->cur, cond->a);
        NType tb = infer_expr(nc, nc->cur, cond->b);
        int cc;
        if (emit_compare_flags(nc, cond, ta, tb, &cc)) {
            x64_jcc(nc->code, cc_turned(cc), false_label);
            return;
        }
    }
    Loc c;
    memset(&c, 0, sizeof(c));
    emit_expr(nc, cond, &c);
    NType tc = infer_expr(nc, nc->cur, cond);
    emit_test_false(nc, &c, tc, false_label);
}

/* The comparison of two values, whatever they are. */
static void emit_general_compare(NComp *nc, Node *n, Loc *out) {
    int op = n->op;
    Loc a, b;
    emit_expr(nc, n->a, &a);
    int as = num_to_raw(nc, &a);
    emit_expr(nc, n->b, &b);
    int bs = num_to_raw(nc, &b);
    int s = alloc_temp(nc);
    /* The container comes first in the call of the runtime: the helper
     * takes the container and the item, while the program writes the
     * item first. */
    if (op == 4 || op == 5) {
        call_binary(nc, "agm_rt_eq", as, bs, s, n->line);
    } else if (op == 6 || op == 7) {
        call_binary(nc, "agm_rt_contains", bs, as, s, n->line);
    } else if (op == 8 || op == 9) {
        call_binary(nc, "agm_rt_identical", as, bs, s, n->line);
    } else {
        call_binary(nc, "agm_rt_cmp", as, bs, s, n->line);
        /* the result is -1, 0 or 1 */
        x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, s));
        int cc;
        switch (op) {
            case 0: cc = X64_L; break;
            case 1: cc = X64_LE; break;
            case 2: cc = X64_G; break;
            default: cc = X64_GE; break;
        }
        x64_test_r64(nc->code, X64_RAX, X64_RAX);
        x64_setcc_z(nc->code, cc, X64_RAX);
        x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, s), X64_RAX);
    }
    /* The helpers that answer with a number need the answer turned into
     * a boolean; the ones that answer with a boolean need it left
     * alone. */
    if (op == 5 || op == 7 || op == 9) {
        x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, s));
        x64_mov_r64_imm64(nc->code, X64_RCX, 1);
        x64_xor_r64(nc->code, X64_RAX, X64_RCX);
        x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, s), X64_RAX);
    }
    x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, s));
    out->kind = LOC_BOOL;
    out->reg = X64_RAX;
}

/* ------------------------------------------------------------ the literals */

/* The string of a literal, kept in a hidden global so that it is made
 * only once. */
static int string_global(NComp *nc, const char *text, size_t len) {
    char name[64];
    snprintf(name, sizeof(name), "agmt.str.%d", nc->ndata);
    return data_add(nc, name, (const uint8_t *)text, len, 1, 0);
}

/* Builds the raw value of a string into a slot, the way a string
 * literal is made. */
static void emit_str_raw(NComp *nc, const char *s, size_t len, int slot) {
    int off = temp_off(nc, slot);
    int idx = string_global(nc, s, len);
    x64_lea_r64_rip_symbol(nc->code, X64_RDI, nc->data[idx].name);
    x64_mov_r64_imm64(nc->code, X64_RSI, len);
    x64_call_symbol(nc->code, "agm_rt_str_new");
    x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
    x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RDX);
}

/* ------------------------------------------------------------- expressions */

/* The offset of the frame slot of a local of the function, when the
 * expression names one and the local holds a value of that kind.
 *
 * The value of such a local lies in the frame: it may be read from
 * there without the machine copying it first. */
static bool local_offset_of(NComp *nc, Node *n, NType type, int *off) {
    if (!n || n->kind != N_NAME || !n->name) return false;
    int li = -1;
    int fi = resolve_local(nc->cur, n->name, &li);
    if (fi < 0) return false;
    NFunc *owner = nc->funcs[fi];
    NLocal *l = &owner->locals[li];
    if (owner != nc->cur || l->cell || l->type != type) return false;
    *off = l->offset;
    return true;
}

/* The item of a list, read by the machine.
 *
 * The compiler knows that the list holds items of one kind, and that
 * the index is a whole number, so the machine can find the item
 * itself: the count of the items is read, the index is checked against
 * it, and the item is read from the place the list keeps its items.
 *
 * The kind of the item is the kind the compiler knows: the payload of
 * the item is the number itself.
 *
 * The layout of a list is the one the runtime gives it, and the
 * offsets of that layout are written down in the contract between the
 * two. */
static bool emit_list_index(NComp *nc, Node *n, NType et, Loc *out) {
    /* The list. A local of the function keeps its address in the
     * frame: the value does not have to be copied, and there is nothing
     * to evaluate. */
    int loff = 0;
    bool has_loff = local_offset_of(nc, n->a, TY_LIST, &loff);
    int os = -1;
    if (!has_loff) {
        Loc o;
        emit_expr(nc, n->a, &o);
        os = num_to_raw(nc, &o);
    }
    /* The index. A whole number that is a local of the function lies in
     * the frame: it does not have to be copied either. */
    int ioff = 0;
    if (local_offset_of(nc, n->b, TY_INT, &ioff)) {
        x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, ioff);
    } else {
        Loc i;
        memset(&i, 0, sizeof(i));
        emit_expr(nc, n->b, &i);
        if (i.kind == LOC_INT) {
            x64_mov_r64_r64(nc->code, X64_RCX, i.reg);
        } else {
            int is = num_to_raw(nc, &i);
            x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, temp_off(nc, is));
        }
    }
    /* The list, and the count of its items. */
    if (has_loff) x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, loff);
    else x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, os));
    x64_mov_r64_mem(nc->code, X64_RDX, X64_RAX, AGL_LEN);
    /* A negative index counts from the end of the list. */
    int positive = x64_label(nc->code);
    int bad = x64_label(nc->code);
    x64_test_r64(nc->code, X64_RCX, X64_RCX);
    x64_jcc(nc->code, X64_NS, positive);
    x64_add_r64(nc->code, X64_RCX, X64_RDX);
    x64_jcc(nc->code, X64_S, bad);
    x64_bind(nc->code, positive);
    x64_cmp_r64(nc->code, X64_RCX, X64_RDX);
    x64_jcc(nc->code, X64_AE, bad);
    /* The item: the address of the place the list keeps it in. */
    x64_mov_r64_mem(nc->code, X64_RSI, X64_RAX, AGL_ITEMS);
    x64_imul_r64_imm32(nc->code, X64_RCX, 16);
    x64_add_r64(nc->code, X64_RSI, X64_RCX);
    x64_mov_r64_mem(nc->code, X64_RAX, X64_RSI, 0);
    if (et == TY_FLOAT) {
        x64_movq_xmm_r64(nc->code, X64_XMM0, X64_RAX);
        out->kind = LOC_FLOAT;
        out->reg = X64_XMM0;
    } else {
        out->kind = LOC_INT;
        out->reg = X64_RAX;
    }
    int done = x64_label(nc->code);
    x64_jmp(nc->code, done);
    x64_bind(nc->code, bad);
    /* The index is outside the list: the program stops, the way the
     * interpreter stops. */
    emit_fail_at(nc, 0, "list index out of range");
    x64_bind(nc->code, done);
    return true;
}

static void emit_expr(NComp *nc, Node *n, Loc *out) {
    if (!n) { out->kind = LOC_RAW; out->slot = alloc_temp(nc); return; }
    nc->cur_line = n->line;
    NType t = infer_expr(nc, nc->cur, n);
    /* A contract may only use the forms the language allows in one. The
     * interpreter refuses the others when it evaluates the contract,
     * and so does the native tier. */
    if (nc->in_contract && !contract_form_ok(n->kind)) {
        emit_fail_at(nc, n->line, "unsupported expression in contract");
        out->kind = LOC_RAW;
        out->slot = alloc_temp(nc);
        return;
    }
    switch (n->kind) {
        case N_INT: {
            x64_mov_r64_imm64(nc->code, X64_RAX, (uint64_t)n->ival);
            out->kind = LOC_INT;
            out->reg = X64_RAX;
            return;
        }
        case N_FLOAT: {
            uint64_t bits;
            double d = n->fval;
            memcpy(&bits, &d, sizeof(bits));
            x64_mov_r64_imm64(nc->code, X64_RAX, bits);
            x64_movq_xmm_r64(nc->code, X64_XMM0, X64_RAX);
            out->kind = LOC_FLOAT;
            out->reg = X64_XMM0;
            return;
        }
        case N_BOOL: {
            x64_mov_r64_imm64(nc->code, X64_RAX, n->ival ? 1 : 0);
            out->kind = LOC_BOOL;
            out->reg = X64_RAX;
            return;
        }
        case N_NONE: {
            int s = alloc_temp(nc);
            x64_mov_m64_imm32(nc->code, X64_RBP, temp_off(nc, s) + 8, NT_NIL);
            x64_mov_r64_imm64(nc->code, X64_RAX, 0);
            x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, s), X64_RAX);
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        case N_STR: {
            int s = alloc_temp(nc);
            int off = temp_off(nc, s);
            size_t len = strlen(n->sval ? n->sval : "");
            int idx = string_global(nc, n->sval ? n->sval : "", len);
            x64_lea_r64_rip_symbol(nc->code, X64_RDI, nc->data[idx].name);
            x64_mov_r64_imm64(nc->code, X64_RSI, len);
            x64_call_symbol(nc->code, "agm_rt_str_new");
            x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
            x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RDX);
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        case N_NAME: {
            /* A contract names the parameters of the function, the
             * variables it captures and, in a postcondition, the value
             * it returns. Any other name is unknown to the contract. */
            if (nc->in_contract && !contract_name_ok(nc, nc->cur, n->name)) {
                emit_fail_at(nc, n->line, "unknown name '%s' in contract", n->name);
                int s = alloc_temp(nc);
                int off = temp_off(nc, s);
                x64_mov_r64_imm64(nc->code, X64_RAX, 0);
                x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
                x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_NIL);
                out->kind = LOC_RAW;
                out->slot = s;
                return;
            }
            if (!emit_load_name(nc, n->name, out)) {
                /* The name is not known: the program stops when it reads
                 * it, the way the interpreter stops. */
                emit_fail_at(nc, n->line, "name '%s' is not defined", n->name);
                int s = alloc_temp(nc);
                int off = temp_off(nc, s);
                x64_mov_r64_imm64(nc->code, X64_RAX, 0);
                x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
                x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_NIL);
                out->kind = LOC_RAW;
                out->slot = s;
            }
            return;
        }
        case N_BINOP: {
            NType ta = infer_expr(nc, nc->cur, n->a);
            NType tb = infer_expr(nc, nc->cur, n->b);
            Loc tmp;
            memset(&tmp, 0, sizeof(tmp));
            if (emit_numeric_binop(nc, n, ta, tb, &tmp)) {
                /* the result may have to become a whole value */
                if (t == TY_INT || t == TY_FLOAT) { *out = tmp; return; }
                int s = num_to_raw(nc, &tmp);
                out->kind = LOC_RAW;
                out->slot = s;
                return;
            }
            emit_general_binop(nc, n, out);
            return;
        }
        case N_UNOP: {
            if (n->op == 1) {
                Loc a;
                emit_expr(nc, n->a, &a);
                int as = num_to_raw(nc, &a);
                int s = alloc_temp(nc);
                call_unary(nc, "agm_rt_not", as, s);
                out->kind = LOC_RAW;
                out->slot = s;
                return;
            }
            if (n->op == 0) {
                NType ta = infer_expr(nc, nc->cur, n->a);
                if (ta == TY_INT || ta == TY_FLOAT) {
                    Loc a;
                    emit_expr(nc, n->a, &a);
                    if (a.kind == LOC_INT) {
                        x64_neg_r64(nc->code, X64_RAX);
                        out->kind = LOC_INT;
                        out->reg = X64_RAX;
                        return;
                    }
                    if (a.kind == LOC_FLOAT) {
                        /* The sign of a double is flipped by the runtime,
                         * which keeps the rules of the language. */
                    }
                }
                Loc a;
                emit_expr(nc, n->a, &a);
                int as = num_to_raw(nc, &a);
                int s = alloc_temp(nc);
                call_unary_at(nc, "agm_rt_neg", as, s, n->line);
                out->kind = LOC_RAW;
                out->slot = s;
                return;
            }
            /* the plus of a unary operator leaves the value alone */
            emit_expr(nc, n->a, out);
            return;
        }
        case N_COMPARE: {
            NType ta = infer_expr(nc, nc->cur, n->a);
            NType tb = infer_expr(nc, nc->cur, n->b);
            Loc tmp;
            memset(&tmp, 0, sizeof(tmp));
            if (emit_numeric_compare(nc, n, ta, tb, &tmp)) {
                /* The answer is a boolean that stays in its register:
                 * the code that takes it either tests it or turns it
                 * into a whole value at once. */
                out->kind = LOC_BOOL;
                out->reg = tmp.reg;
                return;
            }
            emit_general_compare(nc, n, out);
            return;
        }
        case N_AND: case N_OR: {
            /* The value of the operator is the value of the side that
             * decides it: the second one when the first one lets it be
             * read, and a boolean otherwise. */
            int s = alloc_temp(nc);
            int off = temp_off(nc, s);
            Loc a;
            emit_expr(nc, n->a, &a);
            NType ta = infer_expr(nc, nc->cur, n->a);
            int end = x64_label(nc->code);
            if (n->kind == N_AND) {
                /* The second side is read when the first one is true. */
                int false_label = x64_label(nc->code);
                emit_test_false(nc, &a, ta, false_label);
                emit_expr(nc, n->b, &a);
                int bs = num_to_raw(nc, &a);
                x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, bs));
                x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
                x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, bs) + 8);
                x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RAX);
                x64_jmp(nc->code, end);
                x64_bind(nc->code, false_label);
                /* The first side is false: the value is false. */
                x64_mov_r64_imm64(nc->code, X64_RAX, 0);
                x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
                x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_BOOL);
            } else {
                /* The second side is read when the first one is false. */
                int false_label = x64_label(nc->code);
                emit_test_false(nc, &a, ta, false_label);
                /* The first side is true: the value is true. */
                x64_mov_r64_imm64(nc->code, X64_RAX, 1);
                x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
                x64_mov_m64_imm32(nc->code, X64_RBP, off + 8, NT_BOOL);
                x64_jmp(nc->code, end);
                x64_bind(nc->code, false_label);
                emit_expr(nc, n->b, &a);
                int bs = num_to_raw(nc, &a);
                x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, bs));
                x64_mov_mem_r64(nc->code, X64_RBP, off, X64_RAX);
                x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, bs) + 8);
                x64_mov_mem_r64(nc->code, X64_RBP, off + 8, X64_RAX);
            }
            x64_bind(nc->code, end);
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        case N_COND: {
            int else_label = x64_label(nc->code);
            int end = x64_label(nc->code);
            emit_cond_false(nc, n->c, else_label);
            Loc a;
            emit_expr(nc, n->a, &a);
            int s = alloc_temp(nc);
            int as = num_to_raw(nc, &a);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, as));
            x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, s), X64_RAX);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, as) + 8);
            x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, s) + 8, X64_RAX);
            x64_jmp(nc->code, end);
            x64_bind(nc->code, else_label);
            Loc b;
            emit_expr(nc, n->b, &b);
            int bs = num_to_raw(nc, &b);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, bs));
            x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, s), X64_RAX);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, bs) + 8);
            x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, s) + 8, X64_RAX);
            x64_bind(nc->code, end);
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        case N_LIST: case N_TUPLE: case N_DICT: {
            int s = alloc_temp(nc);
            if (n->kind == N_DICT) {
                x64_call_symbol(nc->code, "agm_rt_dict_new");
                store_result(nc, s);
                for (int i = 0; i + 1 < n->nkids; i += 2) {
                    Loc k, v;
                    emit_expr(nc, n->kids[i], &k);
                    int ks = num_to_raw(nc, &k);
                    emit_expr(nc, n->kids[i + 1], &v);
                    int vs = num_to_raw(nc, &v);
                    /* the dictionary, the key and the value */
                    load_raw(nc, s, X64_RDI, X64_RSI);
                    load_raw(nc, ks, X64_RDX, X64_RCX);
                    load_raw(nc, vs, X64_R8, X64_R9);
                    x64_call_symbol(nc->code, "agm_rt_dict_set");
                }
            } else {
                x64_call_symbol(nc->code, "agm_rt_list_new");
                store_result(nc, s);
                for (int i = 0; i < n->nkids; i++) {
                    Loc v;
                    emit_expr(nc, n->kids[i], &v);
                    int vs = num_to_raw(nc, &v);
                    load_raw(nc, s, X64_RDI, X64_RSI);
                    load_raw(nc, vs, X64_RDX, X64_RCX);
                    x64_call_symbol(nc->code, "agm_rt_list_append");
                }
            }
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        case N_INDEX: {
            /* The machine reads the item of a list itself when it knows
             * what the list holds: the runtime is not needed. */
            NType ct = infer_expr(nc, nc->cur, n->a);
            NType it = infer_expr(nc, nc->cur, n->b);
            NType et = infer_elem(nc, nc->cur, n->a);
            if (ct == TY_LIST && it == TY_INT &&
                (et == TY_INT || et == TY_FLOAT)) {
                if (emit_list_index(nc, n, et, out)) return;
            }
            Loc o, i;
            emit_expr(nc, n->a, &o);
            int os = num_to_raw(nc, &o);
            emit_expr(nc, n->b, &i);
            int is = num_to_raw(nc, &i);
            int s = alloc_temp(nc);
            load_raw(nc, os, X64_RDI, X64_RSI);
            load_raw(nc, is, X64_RDX, X64_RCX);
            x64_call_symbol(nc->code, "agm_rt_index");
            store_result(nc, s);
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        case N_ATTR: {
            /* an attribute of a module the program imported */
            Node *obj = n->a;
            if (obj && obj->kind == N_NAME && import_find(nc, obj->name) >= 0) {
                const NModuleFn *m = find_module_fn(obj->name, n->name);
                if (!m) {
                    /* The member is not a known C function of the module.
                     * It may be an AGM-implemented member of a module the
                     * program redirected a foreign backend to: the call is
                     * resolved through the redirect registry at run time
                     * and runs as AGM. */
                    NModuleFn agm;
                    memset(&agm, 0, sizeof(agm));
                    agm.module = obj->name;
                    agm.name = n->name;
                    agm.helper = "";
                    if (refuse_stats(nc, n, n->line)) {
                        out->kind = LOC_RAW;
                        out->slot = alloc_temp(nc);
                        return;
                    }
                    Node call;
                    memset(&call, 0, sizeof(call));
                    call.kind = N_CALL;
                    call.line = n->line;
                    emit_call_module(nc, &call, &agm, out);
                    return;
                }
                if (refuse_stats(nc, n, n->line)) {
                    out->kind = LOC_RAW;
                    out->slot = alloc_temp(nc);
                    return;
                }
                /* the call of the member */
                Node call;
                memset(&call, 0, sizeof(call));
                call.kind = N_CALL;
                call.line = n->line;
                emit_call_module(nc, &call, m, out);
                return;
            }
            /* The attribute of a value: the runtime knows the methods of
             * the lists, of the strings and of the dictionaries. */
            Loc o;
            emit_expr(nc, n->a, &o);
            int os = num_to_raw(nc, &o);
            int s = alloc_temp(nc);
            int idx = string_global(nc, n->name ? n->name : "", n->name ? strlen(n->name) : 0);
            x64_lea_r64_rip_symbol(nc->code, X64_RDI, nc->data[idx].name);
            x64_mov_r64_imm64(nc->code, X64_RSI, n->name ? strlen(n->name) : 0);
            x64_call_symbol(nc->code, "agm_rt_str_new");
            /* The name of the method is the second value of the call:
             * the tag goes to the fourth register, the payload to the
             * third. */
            load_raw(nc, os, X64_RDI, X64_RSI);
            x64_mov_r64_r64(nc->code, X64_RCX, X64_RDX);
            x64_mov_r64_r64(nc->code, X64_RDX, X64_RAX);
            x64_call_symbol(nc->code, "agm_rt_getattr");
            store_result(nc, s);
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        case N_CALL: {
            Node *callee = n->a;
            if (callee && callee->kind == N_ATTR && callee->a &&
                callee->a->kind == N_NAME &&
                import_find(nc, callee->a->name) < 0 &&
                emit_call_method(nc, n, callee, out)) {
                return;
            }
            if (callee && callee->kind == N_ATTR && callee->a &&
                callee->a->kind == N_NAME &&
                import_find(nc, callee->a->name) >= 0) {
                const NModuleFn *m = find_module_fn(callee->a->name, callee->name);
                if (!m) {
                    /* Not a known C function of the module: an
                     * AGM-implemented member of a module a foreign
                     * backend was redirected to. The call is resolved
                     * through the redirect registry at run time and runs
                     * as AGM. */
                    NModuleFn agm;
                    memset(&agm, 0, sizeof(agm));
                    agm.module = callee->a->name;
                    agm.name = callee->name;
                    agm.helper = "";
                    if (refuse_stats(nc, callee, n->line)) {
                        out->kind = LOC_RAW;
                        out->slot = alloc_temp(nc);
                        return;
                    }
                    emit_call_module(nc, n, &agm, out);
                    return;
                }
                if (refuse_stats(nc, callee, n->line)) {
                    out->kind = LOC_RAW;
                    out->slot = alloc_temp(nc);
                    return;
                }
                emit_call_module(nc, n, m, out);
                return;
            }
            if (callee && callee->kind == N_NAME) {
                NFunc *target = call_target(nc, nc->cur, callee->name);
                if (target) { emit_call_function(nc, n, target, out); return; }
                const NBuiltin *b = find_builtin(callee->name);
                if (b) { emit_call_builtin(nc, n, b, out); return; }
                if (strcmp(callee->name, "range") == 0) { emit_call_range(nc, n, out); return; }
            }
            /* the callee is a value */
            Loc f;
            emit_expr(nc, callee, &f);
            int fs = num_to_raw(nc, &f);
            int nargs = 0;
            int base = emit_args(nc, n, &nargs);
            /* The value is either a function of the program, which the
             * runtime calls, or anything else the runtime knows. The
             * function is a value, so it takes two registers; the array
             * of the arguments and the count follow. */
            x64_mov_r64_mem(nc->code, X64_RDI, X64_RBP, temp_off(nc, fs));
            x64_mov_r64_mem(nc->code, X64_RSI, X64_RBP, temp_off(nc, fs) + 8);
            x64_lea_r64(nc->code, X64_RDX, X64_RBP, temp_off(nc, base));
            x64_mov_r32_imm32(nc->code, X64_RCX, nargs);
            x64_mov_r32_imm32(nc->code, X64_R8, n->line);
            x64_call_symbol(nc->code, "agm_rt_call_value");
            int s = alloc_temp(nc);
            store_result(nc, s);
            out->kind = LOC_RAW;
            out->slot = s;
            return;
        }
        default:
            fail(nc, n->line, "the expression is not known");
            out->kind = LOC_RAW;
            out->slot = alloc_temp(nc);
            return;
    }
}

/* ------------------------------------------------------------- the storing */

/* Stores a value into a name. */
static void emit_store_name(NComp *nc, const char *name, Loc *value, int line) {
    NFunc *fn = nc->cur;
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi >= 0) {
        NFunc *owner = nc->funcs[fi];
        NLocal *l = &owner->locals[li];
        if (owner == fn) {
            if (l->cell) {
                int s = num_to_raw(nc, value);
                emit_cell_pointer(nc, fn, li);
                x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, temp_off(nc, s));
                x64_mov_mem_r64(nc->code, X64_RAX, 0, X64_RCX);
                x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, temp_off(nc, s) + 8);
                x64_mov_mem_r64(nc->code, X64_RAX, 8, X64_RCX);
                return;
            }
            if (!l->need_init && (l->type == TY_INT || l->type == TY_BOOL)) {
                if (value->kind == LOC_INT) {
                    x64_mov_mem_r64(nc->code, X64_RBP, l->offset, value->reg);
                    return;
                }
                int s = num_to_raw(nc, value);
                x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, s));
                x64_mov_mem_r64(nc->code, X64_RBP, l->offset, X64_RAX);
                return;
            }
            if (!l->need_init && l->type == TY_FLOAT) {
                if (value->kind == LOC_FLOAT) {
                    x64_movsd_mem_xmm(nc->code, X64_RBP, l->offset, value->reg);
                    return;
                }
                int s = num_to_raw(nc, value);
                x64_movsd_xmm_mem(nc->code, X64_XMM0, X64_RBP, temp_off(nc, s));
                x64_movsd_mem_xmm(nc->code, X64_RBP, l->offset, X64_XMM0);
                return;
            }
            /* A local that may be read before it is assigned holds a
             * whole value: the value is written with its kind. */
            int s = num_to_raw(nc, value);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, s));
            x64_mov_mem_r64(nc->code, X64_RBP, l->offset, X64_RAX);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, s) + 8);
            x64_mov_mem_r64(nc->code, X64_RBP, l->offset + 8, X64_RAX);
            return;
        }
        /* a capture: the cell is shared */
        int s = num_to_raw(nc, value);
        emit_capture(nc, fn, fi, li);
        x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, temp_off(nc, s));
        x64_mov_mem_r64(nc->code, X64_RAX, 0, X64_RCX);
        x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, temp_off(nc, s) + 8);
        x64_mov_mem_r64(nc->code, X64_RAX, 8, X64_RCX);
        return;
    }
    if (global_find(nc, name) >= 0) {
        int gi = global_find(nc, name);
        int s = num_to_raw(nc, value);
        emit_global_address(nc, name);
        x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, temp_off(nc, s));
        x64_mov_mem_r64(nc->code, X64_RAX, 0, X64_RCX);
        x64_mov_r64_mem(nc->code, X64_RCX, X64_RBP, temp_off(nc, s) + 8);
        x64_mov_mem_r64(nc->code, X64_RAX, 8, X64_RCX);
        /* The name holds a value from now on: a later read of it is a
         * read of a name that is defined. */
        x64_lea_r64_rip_symbol(nc->code, X64_RSI, GBIND_SYM);
        x64_mov_r64_imm64(nc->code, X64_RAX, 1);
        x64_mov_mem_r64(nc->code, X64_RSI, gi * 8, X64_RAX);
        return;
    }
    fail(nc, line, "the name '%s' is not known", name);
}

/* ------------------------------------------------------------- the statements */

/* The way out of a function.
 *
 * The register the body borrows belongs to the caller, by the calling
 * convention, so it is put back before the function returns. */
static void emit_epilogue(NComp *nc) {
    NFunc *fn = nc->cur;
    /* The register the body borrows belongs to the caller, so it is
     * given back. A body that borrows no register gives nothing
     * back. */
    if (fn->uses_rbx)
        x64_mov_r64_mem(nc->code, X64_RBX, X64_RBP, fn->off_saved);
    x64_mov_r64_r64(nc->code, X64_RSP, X64_RBP);
    x64_pop_r64(nc->code, X64_RBP);
    x64_ret(nc->code);
}

/* The value a statement leaves. */
static void emit_return(NComp *nc, Node *value, int line) {
    if (!value) {
        x64_mov_r64_imm64(nc->code, X64_RAX, 0);
        x64_mov_r32_imm32(nc->code, X64_RDX, NT_NIL);
    } else {
        Loc v;
        emit_expr(nc, value, &v);
        NType tv = infer_expr(nc, nc->cur, value);
        if (v.kind == LOC_INT && (tv == TY_INT || tv == TY_BOOL)) {
            /* The number lies in a register already: only its kind has
             * to be made. */
            x64_mov_r32_imm32(nc->code, X64_RDX, tv == TY_INT ? NT_INT : NT_BOOL);
        } else if (v.kind == LOC_FLOAT && tv == TY_FLOAT) {
            x64_movq_r64_xmm(nc->code, X64_RAX, v.reg);
            x64_mov_r32_imm32(nc->code, X64_RDX, NT_FLOAT);
        } else {
            int s = num_to_raw(nc, &v);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, s));
            x64_mov_r64_mem(nc->code, X64_RDX, X64_RBP, temp_off(nc, s) + 8);
        }
    }
    /* The postcondition is checked after the body returns, with the
     * returned value bound to `ret`. */
    NFunc *fn = nc->cur;
    if (fn->has_ensures && fn->ret_local >= 0) {
        int li = fn->ret_local;
        x64_mov_mem_r64(nc->code, X64_RBP, fn->locals[li].offset, X64_RAX);
        x64_mov_mem_r64(nc->code, X64_RBP, fn->locals[li].offset + 8, X64_RDX);
        emit_contract(nc, fn->stmt->ensures, fn, true, line);
        /* the value comes back from the local it was put in */
        x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, fn->locals[li].offset);
        x64_mov_r64_mem(nc->code, X64_RDX, X64_RBP, fn->locals[li].offset + 8);
    }
    emit_epilogue(nc);
}

/* The definition of a function: the closure is made and put in the name. */
static void emit_def(NComp *nc, Stmt *s) {
    NFunc *target = NULL;
    for (int i = 0; i < nc->nfuncs; i++)
        if (nc->funcs[i]->stmt == s) { target = nc->funcs[i]; break; }
    if (!target) { fail(nc, s->line, "the function is not known"); return; }

    int ncells = target->nfrees;
    int ndefaults = 0;
    for (int i = 0; i < target->nparams; i++)
        if (target->pdefaults[i]) ndefaults++;

    /* the environment */
    x64_mov_r32_imm32(nc->code, X64_RDI, ncells);
    x64_mov_r32_imm32(nc->code, X64_RSI, ndefaults);
    x64_call_symbol(nc->code, "agm_rt_alloc_env");
    x64_mov_r64_r64(nc->code, X64_RBX, X64_RAX);    /* the environment */

    /* the captured cells */
    for (int i = 0; i < target->nfrees; i++) {
        NFree *fr = &target->frees[i];
        NFunc *owner = nc->funcs[fr->func];
        if (owner == nc->cur) {
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, owner->locals[fr->local].offset);
        } else {
            int idx = free_index(nc->cur, fr->func, fr->local);
            if (idx < 0) { fail(nc, s->line, "the capture is missing"); return; }
            /* the cell comes from the environment of this function */
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, nc->cur->off_env);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RAX, idx * 8);
        }
        x64_mov_mem_r64(nc->code, X64_RBX, i * 8, X64_RAX);
    }

    /* the default values */
    int dj = 0;
    for (int i = 0; i < target->nparams; i++) {
        if (!target->pdefaults[i]) continue;
        Loc v;
        emit_expr(nc, target->pdefaults[i], &v);
        int vs = num_to_raw(nc, &v);
        int at = ncells * 8 + dj * 16;
        x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, vs));
        x64_mov_mem_r64(nc->code, X64_RBX, at, X64_RAX);
        x64_mov_r64_mem(nc->code, X64_RAX, X64_RBP, temp_off(nc, vs) + 8);
        x64_mov_mem_r64(nc->code, X64_RBX, at + 8, X64_RAX);
        dj++;
    }

    /* the function itself */
    x64_lea_r64_rip_label(nc->code, X64_RDI, target->label);
    x64_mov_r64_r64(nc->code, X64_RSI, X64_RBX);
    x64_mov_r32_imm32(nc->code, X64_RDX, target->nparams);
    x64_call_symbol(nc->code, "agm_rt_make_nfunc");
    /* the value is in rax and rdx */
    int slot = alloc_temp(nc);
    x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, slot), X64_RAX);
    x64_mov_mem_r64(nc->code, X64_RBP, temp_off(nc, slot) + 8, X64_RDX);
    Loc v;
    v.kind = LOC_RAW;
    v.slot = slot;
    emit_store_name(nc, s->name, &v, s->line);
}

static void emit_stmt_inner(NComp *nc, Stmt *s);

static void emit_stmt(NComp *nc, Stmt *s) {
    if (!s) return;
    /* The temporaries of a statement live above the ones the statement
     * that holds it is using: the body of a loop must not take the
     * iterator of the loop away. */
    int saved = nc->tmp_used;
    emit_stmt_inner(nc, s);
    nc->tmp_used = saved;
}

static void emit_stmt_inner(NComp *nc, Stmt *s) {
    if (!s) return;
    nc->cur_line = s->line;
    switch (s->kind) {
        case S_EXPR: {
            if (s->expr) {
                Loc v;
                emit_expr(nc, s->expr, &v);
            }
            return;
        }
        case S_EXPRLIST: {
            for (int i = 0; i < s->nbody; i++) emit_stmt(nc, s->body[i]);
            return;
        }
        case S_PASS: return;
        case S_ASSIGN: {
            Loc v;
            emit_expr(nc, s->expr, &v);
            if (s->target && s->target->kind == N_NAME) {
                emit_store_name(nc, s->target->name, &v, s->line);
                return;
            }
            if (s->target && s->target->kind == N_INDEX) {
                int vs = num_to_raw(nc, &v);
                Loc o, i;
                emit_expr(nc, s->target->a, &o);
                int os = num_to_raw(nc, &o);
                emit_expr(nc, s->target->b, &i);
                int is = num_to_raw(nc, &i);
                load_raw(nc, os, X64_RDI, X64_RSI);
                load_raw(nc, is, X64_RDX, X64_RCX);
                load_raw(nc, vs, X64_R8, X64_R9);
                x64_call_symbol(nc->code, "agm_rt_setindex");
                return;
            }
            fail(nc, s->line, "the target of the assignment is not known");
            return;
        }
        case S_AUGASSIGN: {
            if (s->target && s->target->kind == N_NAME) {
                Node bin;
                memset(&bin, 0, sizeof(bin));
                bin.kind = N_BINOP;
                bin.op = s->op;
                bin.line = s->line;
                bin.a = s->target;
                bin.b = s->expr2;
                Loc r;
                NType ta = infer_expr(nc, nc->cur, bin.a);
                NType tb = infer_expr(nc, nc->cur, bin.b);
                if (emit_numeric_binop(nc, &bin, ta, tb, &r)) {
                    emit_store_name(nc, s->target->name, &r, s->line);
                    return;
                }
                /* the general way: each side goes into its slot right
                 * away, because the reading of the second side would
                 * take the first one away */
                Loc a, b;
                emit_expr(nc, s->target, &a);
                int as = num_to_raw(nc, &a);
                emit_expr(nc, s->expr2, &b);
                int bs = num_to_raw(nc, &b);
                static const char *HELPERS[] = {
                    "agm_rt_add", "agm_rt_sub", "agm_rt_mul", "agm_rt_div",
                    "agm_rt_floordiv", "agm_rt_mod", NULL, "agm_rt_pow"
                };
                int op = s->op;
                if (op < 0 || op > 7 || !HELPERS[op]) {
                    fail(nc, s->line, "unknown operator");
                    return;
                }
                int rs = alloc_temp(nc);
                call_binary(nc, HELPERS[op], as, bs, rs, s->line);
                Loc v;
                v.kind = LOC_RAW;
                v.slot = rs;
                emit_store_name(nc, s->target->name, &v, s->line);
                return;
            }
            fail(nc, s->line, "the target of the assignment is not known");
            return;
        }
        case S_IF: {
            int else_label = x64_label(nc->code);
            int end = x64_label(nc->code);
            emit_cond_false(nc, s->expr, else_label);
            emit_block(nc, s->body, s->nbody);
            if (s->norelse > 0) x64_jmp(nc->code, end);
            x64_bind(nc->code, else_label);
            if (s->norelse > 0) {
                emit_block(nc, s->orelse, s->norelse);
                x64_bind(nc->code, end);
            }
            return;
        }
        case S_WHILE: {
            int start = x64_label(nc->code);
            int end = x64_label(nc->code);
            int old_break = nc->cur->break_label, old_cont = nc->cur->continue_label;
            nc->cur->break_label = end;
            nc->cur->continue_label = start;
            x64_bind(nc->code, start);
            emit_cond_false(nc, s->expr, end);
            emit_block(nc, s->body, s->nbody);
            x64_jmp(nc->code, start);
            x64_bind(nc->code, end);
            nc->cur->break_label = old_break;
            nc->cur->continue_label = old_cont;
            return;
        }
        case S_FOR: {
            Loc seq;
            emit_expr(nc, s->expr, &seq);
            int ss = num_to_raw(nc, &seq);
            int it = alloc_temp(nc);
            load_raw(nc, ss, X64_RDI, X64_RSI);
            x64_call_symbol(nc->code, "agm_rt_iter");
            store_result(nc, it);
            int start = x64_label(nc->code);
            int end = x64_label(nc->code);
            int old_break = nc->cur->break_label, old_cont = nc->cur->continue_label;
            nc->cur->break_label = end;
            nc->cur->continue_label = start;
            x64_bind(nc->code, start);
            int item = alloc_temp(nc);
            load_raw(nc, it, X64_RDI, X64_RSI);
            x64_lea_r64(nc->code, X64_RDX, X64_RBP, temp_off(nc, item));
            x64_call_symbol(nc->code, "agm_rt_iter_next");
            x64_test_r64(nc->code, X64_RAX, X64_RAX);
            x64_jcc(nc->code, X64_E, end);
            /* the item goes into the name */
            if (s->target && s->target->kind == N_NAME) {
                Loc v;
                v.kind = LOC_RAW;
                v.slot = item;
                emit_store_name(nc, s->target->name, &v, s->line);
            }
            emit_block(nc, s->body, s->nbody);
            x64_jmp(nc->code, start);
            x64_bind(nc->code, end);
            nc->cur->break_label = old_break;
            nc->cur->continue_label = old_cont;
            return;
        }
        case S_BREAK: {
            if (nc->cur->break_label < 0) { fail(nc, s->line, "a break outside a loop"); return; }
            x64_jmp(nc->code, nc->cur->break_label);
            return;
        }
        case S_CONTINUE: {
            if (nc->cur->continue_label < 0) { fail(nc, s->line, "a continue outside a loop"); return; }
            x64_jmp(nc->code, nc->cur->continue_label);
            return;
        }
        case S_RETURN: {
            emit_return(nc, s->expr, s->line);
            return;
        }
        case S_DEF: {
            emit_def(nc, s);
            return;
        }
        case S_ASSERT: {
            int bad = x64_label(nc->code);
            int after = x64_label(nc->code);
            emit_cond_false(nc, s->expr, bad);
            x64_jmp(nc->code, after);
            x64_bind(nc->code, bad);
            emit_fail_at(nc, s->line, "assertion failed");
            x64_bind(nc->code, after);
            return;
        }
        case S_IMPORT: {
            import_add(nc, s->name);
            return;
        }
        case S_GLOBAL: return;
        case S_PARFOR: {
            fail(nc, s->line, "the parallel loops are not in the native backend yet");
            return;
        }
        case S_PARASSIGN: {
            fail(nc, s->line, "the parallel loops are not in the native backend yet");
            return;
        }
        default:
            fail(nc, s->line, "the statement is not known");
            return;
    }
}

static void emit_block(NComp *nc, Stmt **body, int nbody) {
    for (int i = 0; i < nbody; i++) emit_stmt(nc, body[i]);
}

/* ------------------------------------------------------------- the memory */

/* Releases what the compiler holds.
 *
 * The tree of the program belongs to the caller, and so do the
 * statements of the functions: only what the compiler made for itself
 * is released here. */
static void comp_free(NComp *nc) {
    for (int i = 0; i < nc->nfuncs; i++) {
        NFunc *fn = nc->funcs[i];
        free(fn->name);
        for (int p = 0; p < fn->nparams; p++) free(fn->pnames[p]);
        free(fn->pnames);
        free(fn->pdefaults);
        free(fn->ptypes);
        free(fn->pmask);
        free(fn->punknown);
        free(fn->plocal);
        free(fn->pelem);
        free(fn->pelemask);
        free(fn->pelemunk);
        free(fn->arg_reg);
        for (int j = 0; j < fn->nlocals; j++) free(fn->locals[j].name);
        free(fn->locals);
        for (int j = 0; j < fn->nfrees; j++) free(fn->frees[j].name);
        free(fn->frees);
        free(fn);
    }
    free(nc->funcs);
    for (int i = 0; i < nc->nglobals; i++) free(nc->gnames[i]);
    free(nc->gnames);
    for (int i = 0; i < nc->nimports; i++) free(nc->imports[i]);
    free(nc->imports);
    for (int i = 0; i < nc->ndata; i++) {
        free((void *)nc->data[i].name);
        free((void *)nc->data[i].bytes);
    }
    free(nc->data);
    free(nc->gtypes);
    free(nc->gelem);
    free(nc->gmutated);
    free(nc->fconsts);
    free(nc->types.s);
    free(nc->mstmt);
    x64_free(nc->code);
    nc->code = NULL;
}

/* --------------------------------------------------------- the diagnostic */

/* The names of the types, for the diagnostic. The order is the order of
 * the enumeration of the types. */
static const char *TYPE_NAMES[] = {
    "any", "int", "float", "num", "bool", "str", "list", "dict", "tuple",
    "none", "func", "iter"
};

/* Writes what the compiler inferred: the functions, their locals, the
 * cells they live in and the names they capture. */
static void dump_types(NComp *nc) {
    for (int i = 0; i < nc->nglobals; i++)
        fprintf(stderr, "global %s type=%s items=%s%s\n", nc->gnames[i],
                TYPE_NAMES[nc->gtypes[i]], TYPE_NAMES[nc->gelem[i]],
                nc->gmutated[i] ? " mutated" : "");
    for (int i = 0; i < nc->nfuncs; i++) {
        NFunc *fn = nc->funcs[i];
        if (!fn->stmt) continue;
        fprintf(stderr, "fn %s%s rettype=%s temps=%d/%d frame=%d\n", fn->name,
                fn->generic ? " (used as a value)" : "",
                TYPE_NAMES[fn->rettype], fn->max_tmp, fn->temp_slots,
                fn->local_area + fn->temp_slots * 16 + 32);
        for (int j = 0; j < fn->nlocals; j++) {
            NLocal *l = &fn->locals[j];
            fprintf(stderr, "   local %s type=%s%s%s offset=%d items=%s\n", l->name,
                    TYPE_NAMES[l->type],
                    l->cell ? " cell" : "",
                    l->param >= 0 ? " parameter" : "",
                    l->offset, TYPE_NAMES[l->elem]);
        }
        for (int j = 0; j < fn->nfrees; j++) {
            NFree *fr = &fn->frees[j];
            fprintf(stderr, "   capture %s of %s\n", fr->name,
                    nc->funcs[fr->func]->name);
        }
    }
}

/* -------------------------------------------------------------- the driver */

/* ---------------------------------------------------------- parallel loops */

/* The constructors of the rewritten tree. The parser has its own, but
 * the rewrite builds nodes directly. */
static Node *rn_node(NodeKind kind, int line) {
    Node *n = agmt_xmalloc(sizeof(Node));
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->line = line;
    return n;
}
static void rn_add(Node *n, Node *k) {
    n->kids = agmt_xrealloc(n->kids, sizeof(Node *) * (size_t)(n->nkids + 1));
    n->kids[n->nkids++] = k;
}
static Stmt *rn_stmt(StmtKind kind, int line) {
    Stmt *s = agmt_xmalloc(sizeof(Stmt));
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->line = line;
    return s;
}

/* True when a `for` loop body is a pure independent map: every statement
 * assigns to a subscript, so the iterations write to distinct slots and
 * never share state. Such a loop is safe to run in parallel, and the
 * order of the iterations does not matter. Anything else stays
 * sequential, so automatic parallelism never changes a loop it cannot
 * prove independent. */
static bool loop_is_independent_map(Stmt **body, int nbody) {
    if (nbody <= 0) return false;
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (!s || s->kind != S_ASSIGN) return false;
        if (!s->target || s->target->kind != N_INDEX) return false;
    }
    return true;
}

/* True when a parallel body assigns a plain name other than the loop
 * variable. The interpreter starts such a name as a copy of the global
 * of the same name on every iteration; the native synthetic body has no
 * such copy-in, so the pattern is refused rather than run with a wrong
 * answer. */
static bool par_body_assigns_outer(Stmt **body, int nbody, const char *loopvar) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_ASSIGN || s->kind == S_AUGASSIGN) {
            if (s->target && s->target->kind == N_NAME && s->target->name &&
                strcmp(s->target->name, loopvar) != 0)
                return true;
        }
        par_body_assigns_outer(s->body, s->nbody, loopvar);
        par_body_assigns_outer(s->orelse, s->norelse, loopvar);
    }
    return false;
}

/* Rewrites one parallel loop into a synthetic function and the call that
 * runs it. The function holds the loop body and takes the loop variable
 * as its parameter; the call hands it to the parallel runner. The loop
 * is consumed. */
static void rewrite_par_loop(NComp *nc, Stmt *s, Stmt **out, int *nout) {
    char name[32];
    snprintf(name, sizeof(name), "__par%d", nc->npar++);
    const char *loopvar = (s->target && s->target->name) ? s->target->name : "x";

    if (s->kind != S_FOR && par_body_assigns_outer(s->body, s->nbody, loopvar)) {
        fail(nc, s->line,
             "a parallel loop body that assigns a name of its own is not "
             "supported by the native backend");
    }

    /* the synthetic body: def __parN(loopvar): <body> */
    Stmt *def = rn_stmt(S_DEF, s->line);
    def->name = agmt_xstrdup(name);
    Node *entry = rn_node(N_TUPLE, s->line);
    Node *pn = rn_node(N_NAME, s->line);
    pn->name = agmt_xstrdup(loopvar);
    rn_add(entry, pn);
    rn_add(entry, rn_node(N_NONE, s->line));
    rn_add(entry, rn_node(N_NONE, s->line));
    Node *params = rn_node(N_LIST, s->line);
    rn_add(params, entry);
    def->params = params;
    def->body = s->body;
    def->nbody = s->nbody;
    s->body = NULL;
    s->nbody = 0;
    /* A `parallel for` with a result collects the value of the last
     * expression of the body, the way the interpreter does. A def returns
     * only what it is told to, so the last expression becomes the return. */
    if (s->kind == S_PARASSIGN && def->nbody > 0) {
        Stmt *last = def->body[def->nbody - 1];
        if (last && last->kind == S_EXPR) last->kind = S_RETURN;
    }

    /* the call: agm.par_collect(__parN, seq) or agm.par_run(__parN, seq) */
    bool collect = (s->kind == S_PARASSIGN);
    const char *fn = collect ? "par_collect" : "par_run";
    Stmt *call = rn_stmt(collect ? S_ASSIGN : S_EXPR, s->line);
    Node *attr = rn_node(N_ATTR, s->line);
    Node *mod = rn_node(N_NAME, s->line);
    mod->name = agmt_xstrdup("agm");
    attr->a = mod;
    attr->name = agmt_xstrdup(fn);
    Node *callee = rn_node(N_CALL, s->line);
    callee->a = attr;
    Node *fnref = rn_node(N_NAME, s->line);
    fnref->name = agmt_xstrdup(name);
    rn_add(callee, fnref);
    Node *seq = s->expr;
    s->expr = NULL;
    rn_add(callee, seq);
    if (collect) {
        call->target = rn_node(N_NAME, s->line);
        call->target->name = agmt_xstrdup(s->name);
        call->expr = callee;
    } else {
        call->expr = callee;
    }

    out[(*nout)++] = def;
    out[(*nout)++] = call;
    agmt_stmt_free(s);
}

/* Walks a statement list and rewrites every parallel loop -- and every
 * `for` loop the compiler can prove is an independent map -- into the
 * synthetic-function form. A statement that is not a loop is kept, with
 * its own blocks walked first. The list is rebuilt in place. */
static void rewrite_parallel(NComp *nc, Stmt ***body, int *nbody) {
    Stmt **out = agmt_xmalloc(sizeof(Stmt *) * (size_t)(*nbody ? *nbody * 2 : 1));
    int nout = 0;
    for (int i = 0; i < *nbody; i++) {
        Stmt *s = (*body)[i];
        if (!s) continue;
        if (s->kind == S_PARFOR || s->kind == S_PARASSIGN ||
            (s->kind == S_FOR && loop_is_independent_map(s->body, s->nbody))) {
            /* a sequential independent map is auto-parallelised: the
             * compiler inserts the parallelism the user would have had
             * to ask for by hand */
            if (s->kind == S_FOR) s->kind = S_PARFOR;
            rewrite_par_loop(nc, s, out, &nout);
        } else {
            rewrite_parallel(nc, &s->body, &s->nbody);
            rewrite_parallel(nc, &s->orelse, &s->norelse);
            out[nout++] = s;
        }
    }
    free(*body);
    *body = out;
    *nbody = nout;
}

/* True when the program already imports the agm module. */
static bool has_agm_import(Stmt **body, int nbody) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_IMPORT && s->name && strcmp(s->name, "agm") == 0)
            return true;
    }
    return false;
}

/* Collects the functions of the program. */
static void collect_funcs(NComp *nc, Stmt **body, int nbody, NFunc *parent) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (s->kind == S_DEF) {
            NFunc *fn = func_new(nc, s->name);
            fn->stmt = s;
            fn->parent = parent;
            int nparams = s->params ? s->params->nkids : 0;
            fn->nparams = nparams;
            fn->pnames = xcalloc((size_t)(nparams ? nparams : 1), sizeof(char *));
            fn->pdefaults = xcalloc((size_t)(nparams ? nparams : 1), sizeof(Node *));
            fn->ptypes = xcalloc((size_t)(nparams ? nparams : 1), sizeof(NType));
            fn->pmask = xcalloc((size_t)(nparams ? nparams : 1), sizeof(uint32_t));
            fn->punknown = xcalloc((size_t)(nparams ? nparams : 1), sizeof(uint8_t));
            fn->plocal = xcalloc((size_t)(nparams ? nparams : 1), sizeof(int));
            fn->pelem = xcalloc((size_t)(nparams ? nparams : 1), sizeof(NType));
            fn->pelemask = xcalloc((size_t)(nparams ? nparams : 1), sizeof(uint32_t));
            fn->pelemunk = xcalloc((size_t)(nparams ? nparams : 1), sizeof(uint8_t));
            for (int p = 0; p < nparams; p++) {
                Node *entry = s->params->kids[p];
                fn->pnames[p] = agmt_xstrdup(entry->kids[0]->name);
                Node *d = entry->kids[2];
                fn->pdefaults[p] = (d && d->kind != N_NONE) ? d : NULL;
                fn->ptypes[p] = TY_NONE;
                fn->pelem[p] = TY_NONE;
                fn->plocal[p] = -1;
                if (fn->pdefaults[p]) fn->ndefaults++;
            }
            fn->min_args = fn->nparams;
            collect_funcs(nc, s->body, s->nbody, fn);
        } else {
            collect_funcs(nc, s->body, s->nbody, parent);
            collect_funcs(nc, s->orelse, s->norelse, parent);
        }
    }
}

/* The names a function reads that it does not bind. */
static void compute_frees(NComp *nc, NFunc *fn);

static void propagate_capture(NFunc *from, NFunc *owner, int local, const char *name) {
    if (!from || from == owner) return;
    free_add(from, owner->index, local, name);
    owner->locals[local].cell = 1;
    propagate_capture(from->parent, owner, local, name);
}

static void compute_frees(NComp *nc, NFunc *fn) {
    (void)nc;
    char **names = NULL;
    int n = 0;
    scan_stmt_names(fn->stmt, &names, &n);
    for (int i = 0; i < n; i++) {
        if (local_find(fn, names[i]) >= 0) continue;
        NFunc *owner = NULL;
        int li = -1;
        for (NFunc *f = fn->parent; f; f = f->parent) {
            int j = local_find(f, names[i]);
            if (j >= 0) { owner = f; li = j; break; }
        }
        if (!owner) continue;
        free_add(fn, owner->index, li, names[i]);
        owner->locals[li].cell = 1;
        propagate_capture(fn->parent, owner, li, names[i]);
    }
    for (int i = 0; i < n; i++) free(names[i]);
    free(names);
}

/* The names a function declares global.
 *
 * The declaration belongs to the function that holds it: a nested
 * function has its own. */
static void collect_globals_decl(Stmt **body, int nbody, char ***names, int *n_names) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_GLOBAL) {
            if (s->name) {
                bool seen = false;
                for (int j = 0; j < *n_names; j++)
                    if (strcmp((*names)[j], s->name) == 0) { seen = true; break; }
                if (!seen) {
                    *names = realloc(*names, sizeof(char *) * (size_t)(*n_names + 1));
                    if (!*names) abort();
                    (*names)[(*n_names)++] = agmt_xstrdup(s->name);
                }
            }
            continue;
        }
        if (s->kind == S_DEF) continue;   /* the nested function has its own */
        collect_globals_decl(s->body, s->nbody, names, n_names);
        collect_globals_decl(s->orelse, s->norelse, names, n_names);
    }
}

static bool is_declared_global(char **names, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], name) == 0) return true;
    return false;
}

/* The definitions the body of a function holds.
 *
 * The body of a nested function belongs to the nested function, so the
 * walk stops there. */
static void collect_defs(Stmt **body, int nbody, Stmt ***defs, int *n_defs) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_DEF) {
            *defs = realloc(*defs, sizeof(Stmt *) * (size_t)(*n_defs + 1));
            if (!*defs) abort();
            (*defs)[(*n_defs)++] = s;
            continue;
        }
        collect_defs(s->body, s->nbody, defs, n_defs);
        collect_defs(s->orelse, s->norelse, defs, n_defs);
    }
}

/* True when an enclosing function binds the name.
 *
 * A name an enclosing function binds stays that binding: an assignment
 * inside a closure writes through to it, the way the interpreter does. */
static bool bound_in_ancestor(NFunc *fn, const char *name) {
    for (NFunc *p = fn->parent; p; p = p->parent)
        if (local_find(p, name) >= 0) return true;
    return false;
}

/* The names a body declares global. */
static void mark_globals_decl(Stmt **body, int nbody, NComp *nc) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_GLOBAL) {
            if (s->name) {
                int gi = global_find(nc, s->name);
                if (gi >= 0) nc->gmutated[gi] = 1;
            }
            continue;
        }
        if (s->kind == S_DEF) continue;   /* the nested function has its own */
        mark_globals_decl(s->body, s->nbody, nc);
        mark_globals_decl(s->orelse, s->norelse, nc);
    }
}

/* The names the body of a function binds. */
static void collect_locals(NComp *nc, NFunc *fn) {
    /* A name the function declares global belongs to the module, not to
     * the function: it must not become a local of the function. */
    char **gnames = NULL;
    int ngnames = 0;
    collect_globals_decl(fn->stmt->body, fn->stmt->nbody, &gnames, &ngnames);
    char **names = NULL;
    int n = 0;
    collect_bound(fn->stmt->body, fn->stmt->nbody, &names, &n);
    for (int i = 0; i < n; i++) {
        if (!is_declared_global(gnames, ngnames, names[i]) &&
            !bound_in_ancestor(fn, names[i]))
            local_add(fn, names[i]);
        free(names[i]);
    }
    free(names);
    for (int i = 0; i < ngnames; i++) free(gnames[i]);
    free(gnames);

    /* The names that hold a definition know which function they hold:
     * a call of such a name goes straight to it. */
    Stmt **defs = NULL;
    int ndefs = 0;
    collect_defs(fn->stmt->body, fn->stmt->nbody, &defs, &ndefs);
    for (int i = 0; i < ndefs; i++) {
        int li = local_find(fn, defs[i]->name);
        if (li < 0) continue;
        for (int j = 0; j < nc->nfuncs; j++) {
            if (nc->funcs[j]->stmt == defs[i]) {
                fn->locals[li].def = j;
                break;
            }
        }
    }
    free(defs);
}

/* The names the program binds at the module level: they are the globals. */
static void collect_globals(NComp *nc, Program *prog) {
    char **names = NULL;
    int n = 0;
    collect_bound(prog->stmts, prog->nstmts, &names, &n);
    for (int i = 0; i < n; i++) {
        global_add(nc, names[i]);
        free(names[i]);
    }
    free(names);
}

/* Marks the functions that are used as a value: they must stay general,
 * because the runtime may call them with dual numbers. */
static void mark_used_as_value(NComp *nc, Node *n, int in_call);

static void mark_stmt_used(NComp *nc, Stmt *s) {
    if (!s) return;
    mark_used_as_value(nc, s->expr, 0);
    mark_used_as_value(nc, s->expr2, 0);
    mark_used_as_value(nc, s->target, 0);
    for (int i = 0; i < s->nbody; i++) mark_stmt_used(nc, s->body[i]);
    for (int i = 0; i < s->norelse; i++) mark_stmt_used(nc, s->orelse[i]);
}

static void mark_used_as_value(NComp *nc, Node *n, int in_call) {
    if (!n) return;
    if (n->kind == N_NAME && !in_call) {
        for (int i = 0; i < nc->nfuncs; i++) {
            NFunc *f = nc->funcs[i];
            if (f->stmt && strcmp(f->name, n->name) == 0) f->generic = 1;
        }
    }
    if (n->kind == N_CALL) {
        mark_used_as_value(nc, n->a, 1);
        for (int i = 0; i < n->nkids; i++) mark_used_as_value(nc, n->kids[i], 0);
        return;
    }
    for (int i = 0; i < n->nkids; i++) mark_used_as_value(nc, n->kids[i], in_call);
    mark_used_as_value(nc, n->a, in_call);
    mark_used_as_value(nc, n->b, in_call);
    mark_used_as_value(nc, n->c, in_call);
}

/* True when the body makes a closure.
 *
 * The closure is built in a register the body borrows, so the function
 * has to keep that register and give it back on the way out. A body
 * that makes no closure does not touch the register at all.
 *
 * The body of a nested function belongs to that function: the walk
 * stops there. */
static bool body_makes_closure(Stmt **body, int nbody) {
    for (int i = 0; i < nbody; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_DEF) return true;
        if (body_makes_closure(s->body, s->nbody)) return true;
        if (body_makes_closure(s->orelse, s->norelse)) return true;
    }
    return false;
}

/* The frame of a function: the locals first, then the temporaries.
 *
 * The frame grows downwards, so every slot is below the frame pointer.
 * The locals sit right under it, and the temporaries under them. */
/* How many nodes an expression holds. The compiler needs to know how
 * many temporary slots a function must have before it writes the
 * body, so the size of the area is settled with this count. */
static int count_expr(Node *n) {
    if (!n) return 0;
    int c = 1;
    c += count_expr(n->a);
    c += count_expr(n->b);
    c += count_expr(n->c);
    for (int i = 0; i < n->nkids; i++) c += count_expr(n->kids[i]);
    return c;
}

/* The same for a statement. The body of a function belongs to the
 * function, not to the statement that defines it. */
static int count_stmt(Stmt *s) {
    if (!s) return 0;
    int c = 1;
    if (s->kind != S_DEF) {
        for (int i = 0; i < s->nbody; i++) c += count_stmt(s->body[i]);
        for (int i = 0; i < s->norelse; i++) c += count_stmt(s->orelse[i]);

    }
    c += count_expr(s->expr);
    c += count_expr(s->expr2);
    c += count_expr(s->target);
    c += count_expr(s->requires);
    c += count_expr(s->ensures);
    c += count_expr(s->params);
    return c;
}

/* ------------------------------------------------------------ the contracts */

/* The forms a contract may take. The interpreter allows nothing else:
 * a contract may not call a function, index a collection, build a
 * collection or read an attribute. */
static bool contract_form_ok(int kind) {
    switch (kind) {
        case N_INT: case N_FLOAT: case N_STR: case N_BOOL: case N_NONE:
        case N_NAME: case N_UNOP: case N_BINOP: case N_COMPARE:
        case N_AND: case N_OR:
            return true;
        default:
            return false;
    }
}

/* The names a contract may mention: the parameters of the function, the
 * variables it captures and, in a postcondition, the value it returns.
 * The interpreter allows nothing else. */
static bool contract_name_ok(NComp *nc, NFunc *fn, const char *name) {
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi < 0) return false;
    if (fi == fn->index) {
        /* A local of the function: only a parameter will do. The value
         * the function returns is a name of its own, and it is only
         * there for a postcondition. */
        if (li == fn->ret_local) return nc->contract_has_ret;
        return fn->locals[li].param >= 0;
    }
    return true;    /* a capture */
}

/* Checks a contract of a function.
 *
 * The expression is written in the scope of the function: its
 * parameters are the locals of the frame and the variables it captures
 * are the cells of the environment. A precondition that does not hold
 * is reported at the line of the call, which the caller left in the
 * frame; a postcondition that does not hold is reported at the line of
 * the return. */
static void emit_contract(NComp *nc, Node *expr, NFunc *fn, bool post, int line) {
    if (!expr) return;
    bool outer_post = nc->contract_has_ret;
    bool outer_contract = nc->in_contract;
    nc->in_contract = true;
    nc->contract_has_ret = post;

    Loc l;
    memset(&l, 0, sizeof(l));
    emit_expr(nc, expr, &l);
    NType t = infer_expr(nc, fn, expr);

    nc->in_contract = outer_contract;
    nc->contract_has_ret = outer_post;

    int bad = x64_label(nc->code);
    int after = x64_label(nc->code);
    emit_test_false(nc, &l, t, bad);
    x64_jmp(nc->code, after);
    x64_bind(nc->code, bad);
    if (post)
        emit_fail_at(nc, line, "contract violation: 'ensures' failed");
    else
        emit_fail_at_frame(nc, fn->off_line, "contract violation: 'requires' failed");
    x64_bind(nc->code, after);
}

/* ----------------------------------------------------------- the local init */

/* The locals a function has to set to None when it starts.
 *
 * The interpreter sets every local of a frame to None. The native tier
 * sets a local to None only when the local may be read before an
 * assignment to it runs. A local the analysis proves is assigned before
 * any read is left alone, and the assignment gives it its value, so the
 * prologue of a function whose locals are all assigned before they are
 * read stays as short as it was.
 *
 * The analysis walks the body with the set of locals that are
 * definitely assigned. A read of a local that is not in the set marks
 * the local; the set is carried across the branches and the loops. A
 * loop body may not run, so the locals it assigns are not definitely
 * assigned after the loop. */

/* Marks the local a read names, when it is an ordinary local of the
 * function. A capture is a cell, which is None until it is written, and
 * a name of the module is not a local: neither is marked here. */
static void da_read_name(NComp *nc, NFunc *fn, const char *name, uint8_t *a) {
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi < 0 || nc->funcs[fi] != fn) return;
    if (fn->locals[li].cell) return;
    if (!a[li]) fn->locals[li].need_init = 1;
}

/* Marks the local a target names as assigned. */
static void da_assign(NComp *nc, NFunc *fn, const char *name, uint8_t *a) {
    (void)nc;
    if (!name) return;
    int li = -1;
    int fi = resolve_local(fn, name, &li);
    if (fi < 0 || nc->funcs[fi] != fn) return;
    if (fn->locals[li].cell) return;
    a[li] = 1;
}

static void da_expr(NComp *nc, NFunc *fn, Node *n, uint8_t *a) {
    if (!n) return;
    if (n->kind == N_NAME && n->name) {
        da_read_name(nc, fn, n->name, a);
        return;
    }
    da_expr(nc, fn, n->a, a);
    da_expr(nc, fn, n->b, a);
    da_expr(nc, fn, n->c, a);
    for (int i = 0; i < n->nkids; i++) da_expr(nc, fn, n->kids[i], a);
}

static void da_block(NComp *nc, NFunc *fn, Stmt **body, int nbody, uint8_t *a);

static void da_stmt(NComp *nc, NFunc *fn, Stmt *s, uint8_t *a) {
    if (!s) return;
    switch (s->kind) {
        case S_EXPR:
        case S_ASSERT:
            da_expr(nc, fn, s->expr, a);
            return;
        case S_RETURN:
            da_expr(nc, fn, s->expr, a);
            return;
        case S_ASSIGN:
            da_expr(nc, fn, s->expr, a);
            da_assign(nc, fn, s->target && s->target->kind == N_NAME
                          ? s->target->name : NULL, a);
            return;
        case S_AUGASSIGN:
            /* the target is read and then written */
            if (s->target && s->target->kind == N_NAME)
                da_read_name(nc, fn, s->target->name, a);
            da_expr(nc, fn, s->expr2, a);
            da_assign(nc, fn, s->target && s->target->kind == N_NAME
                          ? s->target->name : NULL, a);
            return;
        case S_IF: {
            uint8_t *then = xcalloc((size_t)(fn->nlocals ? fn->nlocals : 1), 1);
            memcpy(then, a, (size_t)(fn->nlocals ? fn->nlocals : 1));
            da_block(nc, fn, s->body, s->nbody, then);
            if (s->norelse > 0) {
                uint8_t *els = xcalloc((size_t)(fn->nlocals ? fn->nlocals : 1), 1);
                memcpy(els, a, (size_t)(fn->nlocals ? fn->nlocals : 1));
                da_block(nc, fn, s->orelse, s->norelse, els);
                for (int i = 0; i < fn->nlocals; i++) a[i] = then[i] && els[i];
                free(els);
            } else {
                /* with no else the branch may not run: a local is
                 * assigned after the statement only when it was assigned
                 * before and the branch assigns it */
                for (int i = 0; i < fn->nlocals; i++) a[i] = a[i] && then[i];
            }
            free(then);
            return;
        }
        case S_WHILE:
        case S_FOR:
        case S_PARFOR: {
            /* The body may not run: the locals it assigns are not
             * definitely assigned after the loop. The target of a for
             * is assigned at the start of every iteration, so it is
             * assigned within the body. */
            uint8_t *body = xcalloc((size_t)(fn->nlocals ? fn->nlocals : 1), 1);
            memcpy(body, a, (size_t)(fn->nlocals ? fn->nlocals : 1));
            if (s->kind == S_FOR && s->target && s->target->kind == N_NAME)
                da_assign(nc, fn, s->target->name, body);
            da_block(nc, fn, s->body, s->nbody, body);
            free(body);
            return;
        }
        case S_DEF:
            /* the name of the function is bound here; the body of the
             * nested function is its own function and is not walked */
            da_assign(nc, fn, s->name, a);
            return;
        case S_EXPRLIST:
            da_block(nc, fn, s->body, s->nbody, a);
            return;
        case S_GLOBAL:
        case S_IMPORT:
        case S_PASS:
        case S_BREAK:
        case S_CONTINUE:
        case S_PARASSIGN:
            return;
        default:
            return;
    }
}

static void da_block(NComp *nc, NFunc *fn, Stmt **body, int nbody, uint8_t *a) {
    for (int i = 0; i < nbody; i++) da_stmt(nc, fn, body[i], a);
}

/* Works out which locals of the function may be read before an
 * assignment to them runs. */
static void compute_need_init(NComp *nc, NFunc *fn) {
    if (!fn->stmt) return;
    int n = fn->nlocals ? fn->nlocals : 1;
    uint8_t *a = xcalloc((size_t)n, 1);
    /* The parameters are assigned when the function starts. */
    for (int i = 0; i < fn->nlocals; i++)
        if (fn->locals[i].param >= 0) a[i] = 1;
    /* The precondition is checked before the body runs, with only the
     * parameters assigned. */
    if (fn->stmt->requires) da_expr(nc, fn, fn->stmt->requires, a);
    /* The body. */
    da_block(nc, fn, fn->stmt->body, fn->stmt->nbody, a);
    /* The postcondition is checked after the body, with the value the
     * function returns bound to `ret`. */
    if (fn->stmt->ensures) {
        if (fn->ret_local >= 0) a[fn->ret_local] = 1;
        da_expr(nc, fn, fn->stmt->ensures, a);
    }
    free(a);
}

static void layout_frame(NComp *nc, NFunc *fn) {
    (void)nc;
    /* The three registers the caller leaves the arguments in come first,
     * right under the frame pointer: the body calls the runtime before
     * it reads them, and the runtime would take them away. */
    fn->off_saved = -8;
    fn->off_args = -16;
    fn->off_env = -24;
    fn->off_count = -32;
    /* The line of the call travels with the call: a contract that does
     * not hold is reported at the place the call was made. */
    fn->off_line = -40;
    int off = 40;
    for (int i = 0; i < fn->nlocals; i++) {
        NLocal *l = &fn->locals[i];
        if (l->cell) off += 8;
        else if (!l->need_init &&
                 (l->type == TY_INT || l->type == TY_BOOL || l->type == TY_FLOAT))
            off += 8;
        else off += 16;
        l->offset = -off;
    }
    fn->local_area = off;

    /* The temporaries come under the locals. Every node of the body
     * can need a few slots, and the slots of the statements that hold
     * each other stay alive, so the area is sized with the count of
     * the nodes of the body. */
    int nodes = fn->stmt ? count_stmt(fn->stmt) : 16;
    fn->temp_slots = 64 + 4 * nodes;
    fn->temp_base = -(fn->local_area + fn->temp_slots * 16);
}

/* The body of a function. */
static void emit_function(NComp *nc, NFunc *fn) {
    nc->cur = fn;
    nc->tmp_used = 0;
    x64_bind(nc->code, fn->label);

    /* the frame */
    x64_push_r64(nc->code, X64_RBP);
    x64_mov_r64_r64(nc->code, X64_RBP, X64_RSP);
    /* The frame is a multiple of sixteen bytes, and the stack is in
     * line when the function is entered, so the stack needs no
     * rounding: every call is made the way the calling convention
     * asks. */
    x64_u8(nc->code, 0x48);
    x64_u8(nc->code, 0x81);
    x64_u8(nc->code, 0xec);
    size_t at;
    x64_reserve(nc->code, 4, &at);
    fn->frame_patch = at;

    /* The register the body borrows belongs to the caller, by the
     * calling convention: it is kept in the frame and put back on the
     * way out. A body that borrows no register keeps nothing. */
    if (fn->uses_rbx)
        x64_mov_mem_r64(nc->code, X64_RBP, fn->off_saved, X64_RBX);

    /* The three registers the caller leaves the arguments in are kept in
     * the frame: the body calls the runtime before it reads them, and
     * the runtime would take them away. A register the function does
     * not read is not kept.
     *
     * A function whose arguments come in registers reads them there
     * right away, so the array of the arguments is never made. */
    if (fn->nparams > 0 && !fn->fast_abi)
        x64_mov_mem_r64(nc->code, X64_RBP, fn->off_args, X64_RDI);
    if (fn->nfrees > 0 || fn->ndefaults > 0)
        x64_mov_mem_r64(nc->code, X64_RBP, fn->off_env, X64_RSI);
    /* The count of the arguments is wanted when the parameters have to
     * look at it: when a call site may leave an argument out, or when
     * an argument has a default. */
    if (fn->ndefaults > 0 || fn->min_args < fn->nparams)
        x64_mov_mem_r64(nc->code, X64_RBP, fn->off_count, X64_RDX);

    /* The line of the call is kept as well: a contract that does not
     * hold is reported at the place the call was made. Only a function
     * with a precondition needs it. */
    if (fn->has_requires)
        x64_mov_mem_r64(nc->code, X64_RBP, fn->off_line, X64_RCX);

    /* The runtime learns the path of the program, so that a failure
     * names the place it happened, the way the interpreter names it. */
    if (fn == nc->mainfn && nc->source) {
        char name[64];
        snprintf(name, sizeof(name), "agmt.path.%d", nc->ndata);
        data_add(nc, name, (const uint8_t *)nc->source, strlen(nc->source) + 1, 1, 0);
        x64_lea_r64_rip_symbol(nc->code, X64_RDI, name);
        x64_call_symbol(nc->code, "agm_rt_set_path");
    }

    /* the cells of the captured locals */
    for (int i = 0; i < fn->nlocals; i++) {
        if (!fn->locals[i].cell) continue;
        x64_call_symbol(nc->code, "agm_rt_new_cell");
        x64_mov_mem_r64(nc->code, X64_RBP, fn->locals[i].offset, X64_RAX);
    }

    /* The locals that may be read before an assignment to them run are
     * set to None here, the way the interpreter sets every local when a
     * frame is made. A local the analysis proved is assigned before any
     * read is left alone: the assignment gives it its value.
     *
     * Such a local holds a whole value, so that the None it holds before
     * the assignment can be read; its slot is a whole slot of the frame. */
    for (int i = 0; i < fn->nlocals; i++) {
        NLocal *l = &fn->locals[i];
        if (l->cell || !l->need_init) continue;
        x64_mov_r64_imm64(nc->code, X64_RAX, 0);
        x64_mov_mem_r64(nc->code, X64_RBP, l->offset, X64_RAX);
        x64_mov_m64_imm32(nc->code, X64_RBP, l->offset + 8, NT_NIL);
    }

    /* The parameters. An argument that the caller did not give comes
     * from the default values of the closure.
     *
     * When every call site gives all the arguments, the function does
     * not have to look at the count: the arguments are there.
     *
     * A function whose arguments come in registers reads them there:
     * the array of the arguments is not made at all. */
    bool all_given = (fn->min_args >= fn->nparams);
    int dj = 0;
    if (fn->fast_abi) {
        for (int i = 0; i < fn->nparams; i++) {
            int li = fn->plocal[i];
            if (li < 0) continue;
            NLocal *l = &fn->locals[li];
            x64_mov_mem_r64(nc->code, X64_RBP, l->offset, fn->arg_reg[i]);
        }
    } else
    for (int i = 0; i < fn->nparams; i++) {
        int li = fn->plocal[i];
        if (li < 0) continue;
        NLocal *l = &fn->locals[li];
        if (!all_given) {
            int from_args = x64_label(nc->code);
            int store = x64_label(nc->code);
            /* The count of the arguments is in the frame. */
            x64_mov_r64_mem(nc->code, X64_RDX, X64_RBP, fn->off_count);
            x64_mov_r32_imm32(nc->code, X64_RCX, i + 1);
            x64_cmp_r64(nc->code, X64_RDX, X64_RCX);   /* the flags of the count */
            x64_jcc(nc->code, X64_AE, from_args);
            if (l->param >= 0 && fn->pdefaults[i]) {
                /* the default value is in the environment */
                int at = fn->nfrees * 8 + dj * 16;
                x64_mov_r64_mem(nc->code, X64_RSI, X64_RBP, fn->off_env);
                x64_mov_r64_mem(nc->code, X64_RAX, X64_RSI, at);
                x64_mov_r64_mem(nc->code, X64_RCX, X64_RSI, at + 8);
                dj++;
            } else {
                x64_mov_r64_imm64(nc->code, X64_RAX, 0);
                x64_mov_r32_imm32(nc->code, X64_RCX, NT_NIL);
            }
            x64_jmp(nc->code, store);
            x64_bind(nc->code, from_args);
            /* the value the caller gave */
            x64_mov_r64_mem(nc->code, X64_RDI, X64_RBP, fn->off_args);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RDI, i * 16);
            x64_mov_r64_mem(nc->code, X64_RCX, X64_RDI, i * 16 + 8);
            x64_bind(nc->code, store);
        } else {
            /* Every call site gives all the arguments: the value the
             * caller gave is the value of the parameter. */
            x64_mov_r64_mem(nc->code, X64_RDI, X64_RBP, fn->off_args);
            x64_mov_r64_mem(nc->code, X64_RAX, X64_RDI, i * 16);
            x64_mov_r64_mem(nc->code, X64_RCX, X64_RDI, i * 16 + 8);
        }
        if (l->cell) {
            x64_mov_r64_mem(nc->code, X64_RDX, X64_RBP, l->offset);
            x64_mov_mem_r64(nc->code, X64_RDX, 0, X64_RAX);
            x64_mov_mem_r64(nc->code, X64_RDX, 8, X64_RCX);
        } else if (l->type == TY_INT || l->type == TY_BOOL || l->type == TY_FLOAT) {
            x64_mov_mem_r64(nc->code, X64_RBP, l->offset, X64_RAX);
        } else {
            x64_mov_mem_r64(nc->code, X64_RBP, l->offset, X64_RAX);
            x64_mov_mem_r64(nc->code, X64_RBP, l->offset + 8, X64_RCX);
        }
    }

    /* The precondition is checked before the body runs, at the line of
     * the call that brought the function here. */
    if (fn->has_requires)
        emit_contract(nc, fn->stmt->requires, fn, false, 0);

    /* the body */
    emit_block(nc, fn->stmt->body, fn->stmt->nbody);

    if (fn == nc->mainfn) {
        x64_mov_r32_imm32(nc->code, X64_RDI, 0);
        x64_call_symbol(nc->code, "agm_rt_exit");
    }

    /* the function ends without a value */
    x64_mov_r64_imm64(nc->code, X64_RAX, 0);
    x64_mov_r32_imm32(nc->code, X64_RDX, NT_NIL);
    emit_epilogue(nc);

    /* The size of the frame is known now. */
    int frame = fn->frame;
    x64_patch32(nc->code, fn->frame_patch, (uint32_t)frame);

    /* The body must have fitted in the area of the temporaries. */
    if (fn->max_tmp + 8 > fn->temp_slots)
        fail(nc, 0, "the function '%s' is too deep", fn->name ? fn->name : "?");
}

/* The whole program. */
bool agmt_native_build(Program *prog, const char *out_path,
                        char *err, size_t errlen) {
    /* The typed tier is tried first. It compiles a program whose every
     * value has one static type with its locals in registers and no
     * boxing; a program outside its subset is refused, and the general
     * tier below writes it. AGMT_NO_FAST=1 skips the typed tier. */
    if (!getenv("AGMT_NO_FAST")) {
        int fast = agmt_native_fast(prog, out_path, err, errlen);
        if (fast) return fast > 0;
    }
    NComp nc;
    memset(&nc, 0, sizeof(nc));
    nc.code = x64_new();
    tm_init(&nc.types);
    nc.mainfn = func_new(&nc, "__main__");
    /* The module level is a function of its own: it holds the globals
     * and runs the statements of the program. */
    Stmt *mstmt = xcalloc(1, sizeof(Stmt));
    mstmt->kind = S_EXPRLIST;
    mstmt->nbody = prog->nstmts;
    mstmt->body = prog->stmts;
    nc.mainfn->stmt = mstmt;
    nc.mstmt = mstmt;

    /* The parallel loops are rewritten into a synthetic function and the
     * call that runs it, before the functions are collected, so the
     * synthetic bodies are compiled like any other def. A sequential
     * `for` the compiler can prove is an independent map is parallelised
     * here: the parallelism is inserted by the compiler, and the user
     * never writes `parallel`. */
    rewrite_parallel(&nc, &prog->stmts, &prog->nstmts);
    nc.mstmt->body = prog->stmts;
    nc.mstmt->nbody = prog->nstmts;
    if (nc.npar > 0 && !has_agm_import(prog->stmts, prog->nstmts)) {
        Stmt *imp = rn_stmt(S_IMPORT, 1);
        imp->name = agmt_xstrdup("agm");
        Stmt **nb = agmt_xrealloc(NULL, sizeof(Stmt *) * (size_t)(prog->nstmts + 1));
        nb[0] = imp;
        for (int i = 0; i < prog->nstmts; i++) nb[i + 1] = prog->stmts[i];
        free(prog->stmts);
        prog->stmts = nb;
        prog->nstmts++;
        nc.mstmt->body = prog->stmts;
        nc.mstmt->nbody = prog->nstmts;
    }

    nc.source = prog->source_path;
    collect_globals(&nc, prog);
    /* The kind every name of the module takes. It is worked out with
     * the kinds of the locals, and it changes while they are worked
     * out, so it starts with the mark of "not known". */
    nc.gtypes = xcalloc((size_t)(nc.nglobals ? nc.nglobals : 1), sizeof(NType));
    for (int i = 0; i < nc.nglobals; i++) nc.gtypes[i] = TY_NONE;
    /* The kind of the items of the list every name holds. */
    nc.gelem = xcalloc((size_t)(nc.nglobals ? nc.nglobals : 1), sizeof(NType));
    for (int i = 0; i < nc.nglobals; i++) nc.gelem[i] = TY_NONE;
    /* The names a function declares global: their items are not known,
     * because that function may put anything in them. */
    nc.gmutated = xcalloc((size_t)(nc.nglobals ? nc.nglobals : 1), sizeof(uint8_t));
    collect_funcs(&nc, prog->stmts, prog->nstmts, NULL);

    /* The names a function declares global: that function may put
     * anything in them, so the items of the lists they hold are not
     * known. */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        if (!fn->stmt) continue;
        mark_globals_decl(fn->stmt->body, fn->stmt->nbody, &nc);
    }

    /* the locals of every function */
    for (int i = 0; i < nc.nfuncs; i++)
        if (nc.funcs[i]->stmt && nc.funcs[i] != nc.mainfn)
            collect_locals(&nc, nc.funcs[i]);

    /* the parameters are locals too */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        if (!fn->stmt) continue;
        for (int p = 0; p < fn->nparams; p++) {
            fn->plocal[p] = local_add(fn, fn->pnames[p]);
            /* the local knows it is a parameter, so that the prologue
             * knows which default value belongs to it */
            fn->locals[fn->plocal[p]].param = p;
        }
    }

    /* the captures */
    for (int i = 0; i < nc.nfuncs; i++)
        if (nc.funcs[i]->stmt) compute_frees(&nc, nc.funcs[i]);

    /* The contracts. A postcondition names the value the function
     * returns `ret`, so the function needs a local of that name. A
     * parameter or a capture of that name takes its place: the
     * contract then means that one, the way the interpreter reads it. */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        if (!fn->stmt || fn->stmt->kind != S_DEF) continue;
        fn->has_requires = fn->stmt->requires != NULL;
        fn->has_ensures = fn->stmt->ensures != NULL;
        if (!fn->has_ensures) continue;
        bool taken = false;
        for (int p = 0; p < fn->nparams; p++)
            if (fn->pnames[p] && strcmp(fn->pnames[p], "ret") == 0) taken = true;
        for (int f = 0; f < fn->nfrees; f++)
            if (fn->frees[f].name && strcmp(fn->frees[f].name, "ret") == 0) taken = true;
        if (taken) continue;
        fn->ret_local = local_add(fn, "ret");
        fn->locals[fn->ret_local].type = TY_NONE;
    }

    /* the functions that are used as a value stay general */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        if (!fn->stmt) continue;
        mark_stmt_used(&nc, fn->stmt);
    }

    /* the types */
    for (int round = 0; round < 12; round++) {
        bool changed = false;
        /* The parameters take the kinds their call sites show. A call
         * site that shows a kind the compiler cannot name holds the
         * kind of the parameter back for ever. */
        for (int i = 0; i < nc.nfuncs; i++) {
            NFunc *fn = nc.funcs[i];
            if (!fn->stmt) continue;
            for (int p = 0; p < fn->nparams; p++) {
                NType want = fn->punknown[p] ? TY_ANY : ty_from_mask(fn->pmask[p]);
                if (want != fn->ptypes[p]) { fn->ptypes[p] = want; changed = true; }
                /* The items of the list a parameter holds. */
                NType e = fn->pelemunk[p] ? TY_ANY : ty_elem_from_mask(fn->pelemask[p]);
                if (e != fn->pelem[p]) { fn->pelem[p] = e; changed = true; }
            }
        }
        /* The types of the last round are forgotten: a type that was
         * worked out with an older guess must not be kept. */
        tm_clear(&nc.types);
        for (int i = 0; i < nc.nglobals; i++) {
            nc.gtypes[i] = TY_NONE;
            nc.gelem[i] = TY_NONE;
        }
        for (int i = 0; i < nc.nfuncs; i++) {
            if (!nc.funcs[i]->stmt) continue;
            infer_function(&nc, nc.funcs[i], &changed);
        }
        /* The functions that may change the items of the lists they are
         * given. The kinds of the items are known now, so the answer is
         * known too. */
        for (int i = 0; i < nc.nfuncs; i++) {
            NFunc *fn = nc.funcs[i];
            if (!fn->stmt) continue;
            int was = fn->mutates_lists;
            fn->mutates_lists = 0;
            mut_body(&nc, fn, fn->stmt->body, fn->stmt->nbody);
            if (was != fn->mutates_lists) changed = true;
        }
        /* A default value says what a parameter takes as well: a call
         * that leaves the argument out takes the default. */
        for (int i = 0; i < nc.nfuncs; i++) {
            NFunc *fn = nc.funcs[i];
            if (!fn->stmt) continue;
            for (int p = 0; p < fn->nparams; p++) {
                if (!fn->pdefaults[p]) continue;
                NType t = infer_expr(&nc, fn, fn->pdefaults[p]);
                uint32_t bit = ty_bit(t);
                if (bit) {
                    if (!(fn->pmask[p] & bit)) { fn->pmask[p] |= bit; changed = true; }
                } else if (!fn->punknown[p]) {
                    fn->punknown[p] = 1;
                    changed = true;
                }
            }
        }
        for (int i = 0; i < nc.nfuncs; i++) {
            NFunc *fn = nc.funcs[i];
            if (!fn->stmt) continue;
            unify_calls(&nc, fn, fn->stmt->body, fn->stmt->nbody, &changed);
        }
        if (!changed) break;
    }

    /* A function that is used as a value may be called with any number
     * of arguments. So may a function that is called through its
     * closure: the closure does not know how many arguments the
     * caller gives. Only a function that is always called directly
     * knows how many arguments it gets. */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        bool direct = !fn->generic && fn->parent == NULL &&
                      fn->nfrees == 0 && fn->ndefaults == 0;
        if (!direct) fn->min_args = 0;
    }

    /* The arguments of a function whose call sites always give every
     * argument, and whose parameters are all whole numbers, come in
     * registers: the array of the arguments is not needed at all, and
     * the caller does not have to build it.
     *
     * A function that carries a precondition is left alone: the line
     * of the call travels with the arguments, and it needs a place of
     * its own. So is a function whose parameter lives in a cell: the
     * cell is made by a call of the runtime, and the call would take
     * the arguments away. */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        fn->fast_abi = 0;
        if (!fn->stmt || fn == nc.mainfn) continue;
        if (fn->generic || fn->parent != NULL || fn->nfrees != 0 ||
            fn->ndefaults != 0 || fn->has_requires) continue;
        if (fn->nparams < 1 || fn->nparams > 6) continue;
        if (fn->min_args < fn->nparams) continue;
        bool ok = true;
        for (int p = 0; p < fn->nparams; p++) {
            if (fn->ptypes[p] != TY_INT) { ok = false; break; }
            int li = fn->plocal[p];
            if (li < 0 || fn->locals[li].cell || fn->locals[li].type != TY_INT) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        /* The registers: the first arguments come in the first
         * registers of the machine. */
        static const int REGS[] = { X64_RDI, X64_RSI, X64_RDX,
                                    X64_RCX, X64_R8, X64_R9 };
        fn->arg_reg = xcalloc((size_t)fn->nparams, sizeof(int));
        for (int p = 0; p < fn->nparams; p++) fn->arg_reg[p] = REGS[p];
        fn->fast_abi = 1;
    }

    /* the frames */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        compute_need_init(&nc, fn);
        fn->uses_rbx = body_makes_closure(fn->stmt ? fn->stmt->body : NULL,
                                          fn->stmt ? fn->stmt->nbody : 0);
        layout_frame(&nc, fn);
    }

    /* the globals become named data */
    for (int i = 0; i < nc.nglobals; i++) {
        static const uint8_t zero[16] = {0};
        data_add(&nc, nc.gnames[i], zero, 16, 16, 1);
    }

    /* the bound flag of every name of the module: a name the program
     * has not assigned yet is not defined, the way the interpreter
     * reports it. Every flag is one slot; the slots start at zero. */
    {
        size_t gb = (size_t)(nc.nglobals ? nc.nglobals : 1) * 8;
        uint8_t *buf = xcalloc(gb, 1);
        data_add(&nc, GBIND_SYM, buf, gb, 8, 1);
        free(buf);
    }

    /* the code */
    emit_function(&nc, nc.mainfn);
    for (int i = 0; i < nc.nfuncs; i++) {
        if (!nc.funcs[i]->stmt || nc.funcs[i] == nc.mainfn) continue;
        emit_function(&nc, nc.funcs[i]);
    }

    if (getenv("AGMT_DUMP_TYPES")) dump_types(&nc);

    if (nc.failed) {
        snprintf(err, errlen, "%s", nc.err);
        comp_free(&nc);
        return false;
    }

    /* The size of every frame is known now. */
    for (int i = 0; i < nc.nfuncs; i++) {
        NFunc *fn = nc.funcs[i];
        int frame = fn->local_area + fn->temp_slots * 16 + 32;
        frame = (frame + 15) & ~15;
        if (frame < 32) frame = 32;
        fn->frame = frame;
        x64_patch32(nc.code, fn->frame_patch, (uint32_t)frame);
    }

    /* The program needs the runtime library of AGMtMC. */
    static const char *needed[] = { "libagmtmc_rt.so" };
    ElfProgram ep;
    memset(&ep, 0, sizeof(ep));
    ep.data = nc.data;
    ep.ndata = nc.ndata;
    ep.needed = needed;
    ep.nneeded = 1;
    ep.runpath = AGMTMC_RUNTIME_PATH;

    /* The entry of the program calls the body of the program, the way
     * every other call is made: the stack is then in line, and every
     * function can leave it alone. */
    int stub = x64_label(nc.code);
    x64_bind(nc.code, stub);
    x64_call_label(nc.code, nc.mainfn->label);
    x64_call_symbol(nc.code, "agm_rt_exit");
    int entry = x64_label_offset(nc.code, stub);
    if (entry < 0) entry = 0;

    bool ok = elf_write_executable(out_path, nc.code, NULL, 0, 0, (size_t)entry,
                                   &ep, err, errlen);
    comp_free(&nc);
    return ok;
}
