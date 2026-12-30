/* AGMtMC — shared declarations.
 *
 * AGMtMC ("AGM the Merged-Compilation language") is a dynamic-by-default
 * language with optional type annotations that runs either on a bytecode VM
 * (instant start) or compiles ahead of time to native code through a portable
 * C backend (peak speed).
 */
#ifndef AGMTMC_H
#define AGMTMC_H

#include <stdarg.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ------------------------------------------------------------------ values */

typedef enum {
    AGM_NIL = 0,
    AGM_BOOL,
    AGM_INT,
    AGM_FLOAT,
    AGM_STR,
    AGM_BYTES,
    AGM_LIST,
    AGM_DICT,
    AGM_TUPLE,
    AGM_DUAL,
    AGM_FUNC,
    AGM_ITER,
    AGM_MODULE,
    AGM_NATIVE, /* C function pointer exposed to scripts */
    AGM_METHOD, /* bound builtin method */
    AGM_NFUNC,  /* a function of the program, in the native backend */
} AgmType;

typedef struct AgmValue AgmValue;
typedef struct AgmFunc AgmFunc;
typedef struct AgmIter AgmIter;
typedef struct AgmModule AgmModule;
typedef struct AgmCtx AgmCtx;
typedef struct AgmStr AgmStr;
typedef struct AgmList AgmList;
typedef struct AgmTuple AgmTuple;
typedef struct AgmDictObj AgmDictObj;
typedef struct AgmDual AgmDual;

typedef AgmValue (*AgmNativeFn)(AgmCtx *ctx, AgmValue *args, int nargs);

/* The reference counts are atomic: a `parallel for` loop shares the
 * module's globals between its worker threads, so two threads may hold a
 * reference to the same object at the same time. */
typedef struct AgmMethod {
    AgmNativeFn fn;
    AgmValue *recv;   /* heap copy of the receiver */
    atomic_int rc;
} AgmMethod;

struct AgmStr { atomic_size_t rc; size_t len; char *p; };
struct AgmList { atomic_size_t rc; size_t len, cap; AgmValue *items; };
struct AgmTuple { atomic_size_t rc; size_t len; AgmValue *items; };
struct AgmDictObj { atomic_size_t rc; void *table; };

/* A dual number: a value and the derivative that was accumulated for it.
 * It lives on the heap, so that a value stays small enough to sit in a
 * single register of the native backend. */
typedef struct AgmDual {
    atomic_size_t rc;
    double v, g;
} AgmDual;

/* The layout of a value is chosen by the native backend: the payload
 * comes first, so that a float payload sits at offset zero and can be
 * used by the floating-point instructions directly, and the tag follows
 * at offset eight. A value is therefore sixteen bytes, and one of them
 * fits in a single vector register. */
struct AgmValue {
    union {
        int64_t i;
        double f;
        AgmStr *str;      /* str / bytes */
        AgmList *list;
        AgmTuple *tuple;
        AgmDictObj *dict;
        AgmDual *dual;
        AgmFunc *func;
        AgmIter *iter;
        AgmModule *mod;
        AgmNativeFn native;
        AgmMethod *method;
    } u;
    AgmType t;
};

/* ------------------------------------------------------------------- AST */

typedef enum {
    N_INT, N_FLOAT, N_STR, N_BOOL, N_NONE, N_NAME, N_LIST, N_DICT, N_TUPLE,
    N_CALL, N_ATTR, N_INDEX, N_BINOP, N_UNOP, N_COMPARE, N_BOOLOP, N_AND, N_OR,
    N_COND,
} NodeKind;

typedef struct Node Node;
struct Node {
    NodeKind kind;
    int line;
    /* literals */
    int64_t ival;
    double fval;
    char *sval;
    /* names / attributes */
    char *name;
    /* operators */
    int op;
    /* children */
    Node **kids;
    int nkids;
    Node *a, *b, *c;
};

typedef enum {
    S_EXPR, S_ASSIGN, S_AUGASSIGN, S_IF, S_WHILE, S_FOR, S_PARFOR, S_RETURN,
    S_BREAK, S_CONTINUE, S_DEF, S_IMPORT, S_ASSERT, S_PASS, S_EXPRLIST,
    S_GLOBAL, S_PARASSIGN,
} StmtKind;

typedef struct Stmt Stmt;
struct Stmt {
    StmtKind kind;
    int line;
    int op;          /* S_AUGASSIGN operator token */
    Node *expr;      /* S_EXPR / condition / return value */
    Node *expr2;     /* aug-assign value */
    Node *target;    /* assignment target */
    Stmt **body;     /* block */
    int nbody;
    Stmt **orelse;   /* else branch */
    int norelse;
    Stmt **orelse2;  /* elif chain (nested as S_IF inside orelse) */
    char *name;      /* def name / import name */
    Node *params;    /* def parameter list (N_LIST of N_NAME / N_TUPLE default) */
    Node *ret_type;  /* annotation */
    Node *requires;  /* contract */
    Node *ensures;   /* contract */
    char *requires_src; /* contract source text, kept for ahead-of-time builds */
    char *ensures_src;
};

typedef struct Program {
    Stmt **stmts;
    int nstmts;
    char *source_path;
} Program;

/* ----------------------------------------------------------------- lexer */

typedef enum {
    T_EOF, T_NEWLINE, T_INDENT, T_DEDENT, T_NUMBER, T_STRING, T_IDENT,
    T_KEYWORD, T_OP, T_UNKNOWN,
} TokKind;

typedef struct {
    TokKind kind;
    int line;
    int is_float;
    int64_t ival;
    double fval;
    char *text;   /* identifier / keyword / operator / string payload */
    size_t len;   /* string payload length */
    size_t start; /* byte offset of the token in the source */
    size_t end;   /* byte offset just past the token */
} Token;

/* ---------------------------------------------------------------- parser */

typedef struct {
    const char *src;
    size_t pos, len;
    int line;
    int indent_stack[64];
    int indent_depth;
    int pending_dedents;  /* DEDENT tokens still to hand out */
    int col_valid;        /* line_col holds the measured indentation */
    int line_col;
    int paren_depth;
    int at_line_start;
    size_t last_end;   /* byte offset just past the last consumed token */
    Token cur;
    Token ahead;
    int has_ahead;
    char error[512];
    int error_line;
    Program *prog;
    /* Every text the lexer allocated. The parser frees them all when it
     * is done, so that a token nobody looked at does not leak. */
    char **texts;
    int ntexts, ctexts;
} Parser;

/* Frees the token texts a parser collected. */
void agmt_parser_free_texts(Parser *ps);

Program *agmt_parse(const char *src, const char *path, char *err, size_t errlen);
Node *agmt_parse_expression(const char *src, char *err, size_t errlen);
void agmt_program_free(Program *p);
void agmt_node_free(Node *n);
void agmt_stmt_free(Stmt *s);
Node *agmt_node_clone(const Node *n);
char *agmt_ast_encode(const Node *n, size_t *out_len);
Node *agmt_ast_decode(const char *data, size_t len);

/* ------------------------------------------------------------------ lexer */

Token agmt_lex_next(Parser *ps); /* token stream with INDENT/DEDENT handling */

/* ------------------------------------------------------------------- VM */

typedef enum {
    OP_CONST, OP_NIL, OP_TRUE, OP_FALSE,
    OP_LOAD_GLOBAL, OP_STORE_GLOBAL, OP_LOAD_LOCAL, OP_STORE_LOCAL,
    OP_LOAD_UPVAL, OP_STORE_UPVAL,
    OP_POP, OP_DUP,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_FLOORDIV, OP_MOD, OP_POW,
    OP_NEG, OP_NOT,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_IN, OP_IS, OP_IS_NOT,
    OP_JUMP, OP_JUMP_IF_FALSE, OP_JUMP_IF_TRUE,
    OP_CALL, OP_RETURN,
    OP_BUILD_LIST, OP_BUILD_DICT, OP_INDEX, OP_SET_INDEX,
    OP_GET_ATTR, OP_SET_ATTR,
    OP_GET_ITER, OP_FOR_ITER,
    OP_PRINT, OP_IMPORT, OP_MAKE_FUNC, OP_ASSERT,
    OP_BREAK, OP_CONTINUE, OP_LOOP_PUSH, OP_LOOP_POP,
    OP_BUILD_TUPLE, OP_PARFOR,
    OP_BIN_CONST,   /* specialised tier: x <op> constant */
    OP_NOP,
    /* Reads a global, or None when the global has no value yet. The copy-in
     * of a parallel body uses it: a name that only the body binds starts as
     * None instead of failing. */
    OP_LOAD_GLOBAL_DEFAULT,
} OpCode;

typedef struct {
    OpCode op;
    int a;        /* int operand / jump target / arg count */
    int b;
    int64_t i;    /* constant index */
    double f;
    char *s;      /* name / string constant */
    int line;
} Instr;

typedef struct {
    Instr *code;
    int len, cap;
    char *name;        /* source-level name, for named entry points */
    AgmValue *consts;
    int nconsts, cconsts;
    char **names;      /* global name table */
    int nnames, cnames;
    int nlocals;
    int nparams;
    int ndefaults;        /* number of parameters that carry a default */
    int *def_idx;         /* parameter index of each default value */
    char **param_names;   /* parameter names, for contract evaluation */
    int nparam_names;
    bool *captured;       /* per-local flag: the slot lives in a cell */
    int nupvals;          /* closure environment size */
    int *up_kind;         /* 0 = parent local slot, 1 = parent upvalue */
    int *up_idx;
    char **up_names;      /* name of every captured variable */
    Node *contract_requires;
    Node *contract_ensures;
    char *contract_requires_src; /* source text of the contracts */
    char *contract_ensures_src;
    atomic_int calls;  /* invocation counter (drives specialisation) */
    int specialised;   /* 1 once the RLS filter prefers the fast shape */
    /* Pillar I: inline caches (monomorphic call/lookup targets) */
    void *ic_target;
    int ic_valid;
    /* How many operations the specialised stream folds. */
    int folded_ops;
    /* Pillar III: the specialised stream. It has the same length and the
     * same program-counter mapping as `code`, so a call can run on it
     * instead of the generic one. The pointer is atomic because the
     * policy learner may specialise a function while another thread is
     * running it; the stream that a call already picked stays valid. */
    _Atomic(Instr *) code_spec;
} Func;

/* A heap cell holds a captured variable so that every closure that shares
 * it observes the same value. */
typedef struct AgmCell {
    AgmValue v;
    atomic_int rc;
} AgmCell;

struct AgmFunc {
    Func *fn;
    char *name;
    atomic_size_t rc;
    AgmCell **upvals;     /* closure environment */
    int nupvals;
    /* Default values belong to the closure, not to the function template:
     * two closures of the same `def` may carry different defaults. The
     * entry i corresponds to parameter fn->def_idx[i]. */
    AgmValue *defaults;
    int ndefaults;
};

typedef struct {
    Func **funcs;
    int nfuncs, cfuncs;
    AgmValue *consts;
    int nconsts, cconsts;
    char **names;         /* identifier pool */
    int nnames, cnames;
    int *gmap;            /* pool index -> global slot (-1 when not a global) */
    int *gslots;          /* global slot -> pool index */
    int nglobals, cglobals;
    int entry;
    char *entry_name;     /* optional named entry point */
} Module;

struct AgmIter {
    int kind;        /* 0 = sequence, 1 = range */
    AgmValue seq;
    int64_t cur, stop, step;
    size_t index;
    atomic_size_t rc;
};

typedef struct {
    int64_t *ids;
    double  *costs;
    int n, cap;
    double theta[16];
    int ntheta;
    double p[16][16];
    double lambda;
} AgmRls;

typedef enum {
    FRAME_CALL, FRAME_NATIVE,
} FrameKind;

typedef struct {
    FrameKind kind;
    Func *fn;
    AgmValue *locals;
    AgmValue *stack;
    int sp;
    int csp;
    int base;
    int pc;
    AgmValue *ret;
} Frame;

struct AgmCtx {
    Module *mod;
    Frame *frames;
    int nframes, cframes;
    AgmValue *globals;
    int nglobals;
    /* runtime flags */
    bool ad_safe;       /* values may be duals: keep arithmetic generic */
    bool check_arith;   /* detect integer overflow */
    bool check_contract;/* enforce requires/ensures at runtime */
    int  specialize;    /* 0 = generic dispatch, 1 = specialised dispatch */
    /* Pillar III: RLS filter over execution strategies */
    AgmRls *rls;
    atomic_int strategy;     /* tier the runtime is currently running */
    int policy_ticks;        /* number of measurements the filter has seen */
    double policy_cost[2];   /* measured cost, per tier */
    int tier_specialised;    /* functions moved to the specialised tier */
    /* A `parallel for` loop lets several threads drive the policy
     * learner at the same time, so the filter and the tier switch are
     * guarded. The error slot has its own lock, so that a failure in one
     * worker does not block the others. */
    pthread_mutex_t lock;
    pthread_mutex_t err_lock;
    /* statistics */
    atomic_ullong instr_count;
    atomic_ullong call_count;
    double   wall_seconds;
    /* native function registry (used by AOT builds and by grad) */
    AgmNativeFn *native_fns;
    char **native_names;
    int nnative, cnative;
    void *vm;             /* active VM state (opaque, thread local) */
    /* The globals of the module. They live in the context, so that a
     * session that runs several programs in a row - the reader, for
     * instance - keeps the names it defined. */
    void *globals_table;
    char *error;
    int error_line;
};

AgmRls *agmt_rls_new(int ntheta, double lambda);
void agmt_rls_update(AgmRls *rls, const double *x, double y);
double agmt_rls_predict(AgmRls *rls, const double *x);
void agmt_rls_free(AgmRls *rls);

/* ---------------------------------------------------------------- values */

AgmValue agm_nil(void);
AgmValue agm_bool(bool b);
AgmValue agm_int(int64_t v);
AgmValue agm_float(double v);
AgmValue agm_dual(double v, double g);
AgmValue agm_str(const char *s);
AgmValue agm_strn(const char *s, size_t n);
AgmValue agm_bytes(const char *s, size_t n);
AgmValue agm_list(void);
AgmValue agm_dict(void);
AgmValue agm_tuple(void);

AgmValue agm_str_take(char *s, size_t n); /* takes ownership of a malloc'd buffer */

void agm_retain(AgmValue v);
void agm_release(AgmValue v);
AgmValue agm_method(AgmNativeFn fn, AgmValue recv);
AgmCell *agmt_cell_new(void);
void agmt_cell_retain(AgmCell *c);
void agmt_cell_retain_t(AgmCell *c, const char *tag);
void agmt_cell_release(AgmCell *c);
bool agm_truthy(AgmValue v);
bool agm_equals(AgmValue a, AgmValue b);
bool agm_identical(AgmValue a, AgmValue b);   /* the `is` operator */
uint64_t agm_hash(AgmValue v);
const char *agm_typename(AgmValue v);
char *agm_repr(AgmValue v);   /* malloc'd */
char *agm_to_str(AgmValue v);  /* malloc'd */
double agm_as_double(AgmValue v);
int64_t agm_as_int(AgmValue v);

void agm_list_append(AgmValue list, AgmValue item);
AgmValue agm_list_get(AgmValue list, int64_t i);
void agm_list_set(AgmValue list, int64_t i, AgmValue v);
int64_t agm_list_len(AgmValue list);
void agm_dict_set(AgmValue dict, AgmValue key, AgmValue val);
bool agm_dict_get(AgmValue dict, AgmValue key, AgmValue *out);
bool agm_dict_has(AgmValue dict, AgmValue key);
int64_t agm_dict_len(AgmValue dict);
AgmValue agm_dict_keys(AgmValue dict);
AgmValue agm_dict_values(AgmValue dict);

/* arithmetic with overflow detection */
bool agm_add(AgmValue a, AgmValue b, AgmValue *out);
bool agm_sub(AgmValue a, AgmValue b, AgmValue *out);
bool agm_mul(AgmValue a, AgmValue b, AgmValue *out);
bool agm_div(AgmValue a, AgmValue b, AgmValue *out);
bool agm_mod(AgmValue a, AgmValue b, AgmValue *out);
bool agm_floordiv(AgmValue a, AgmValue b, AgmValue *out);
bool agm_pow(AgmValue a, AgmValue b, AgmValue *out);
bool agm_neg(AgmValue a, AgmValue *out);
bool agm_compare(AgmValue a, AgmValue b, int *out); /* -1,0,1 */

char *agm_format(AgmValue v);  /* str() representation */

/* --------------------------------------------------------------- builtins */

AgmValue agm_builtin_print(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_len(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_range(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_int(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_float(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_str(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_bool(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_abs(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_min(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_max(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_sum(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_sorted(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_type(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_isinstance(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_builtin_repr(AgmCtx *ctx, AgmValue *args, int n);

/* ---------------------------------------------------------------- modules */

typedef struct {
    const char *name;
    AgmNativeFn fn;       /* the C native fn, or NULL */
    bool is_const;        /* true: value is a constant */
    AgmValue value;       /* the constant, or the AGM function for an AGM entry */
} AgmNativeEntry;

AgmModule *agmt_module_new(const char *name);
void agmt_module_free(AgmModule *m);
void agmt_module_add(AgmModule *m, const char *name, AgmNativeFn fn);
void agmt_module_add_const(AgmModule *m, const char *name, AgmValue value);
/* Adds an AGM function value (a `def` of the program) as a member. The
 * member runs as AGM -- the native tier compiles it to machine code --
 * which is what makes a redirected foreign call execute as AGM. */
void agmt_module_add_func(AgmModule *m, const char *name, AgmValue fnval);
AgmValue agmt_module_value(AgmModule *m);

/* The foreign-call redirect. A library reaches its compiled acceleration
 * backend (C, C++, CUDA) by importing a module and calling its members.
 * A foreign module name registered here maps to the AGM module that
 * implements it, so the `import` of that name resolves to the AGM module
 * and the call runs as AGM instead of leaving the language. The
 * mechanism is general: any foreign call a library makes can be
 * redirected to an AGM implementation the caller provides. */
void agmt_redirect_module(const char *foreign, AgmModule *m);

/* --------------------------------------------------------- builtin table */
typedef struct {
    const char *name;
    AgmNativeFn fn;
} AgmBuiltinEntry;

const AgmBuiltinEntry *agmt_builtin_table(int *count);
int agmt_builtin_index(const char *name);   /* -1 when not a builtin */

/* math module */
AgmValue agm_math_sin(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_cos(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_tan(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_sqrt(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_exp(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_log(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_pow(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_floor(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_ceil(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_pi(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_math_e(AgmCtx *ctx, AgmValue *args, int n);

/* time module */
AgmValue agm_time_now(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_time_clock(AgmCtx *ctx, AgmValue *args, int n);

/* rand module (deterministic, seedable) */
AgmValue agm_rand_seed(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_rand_next(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_rand_uniform(AgmCtx *ctx, AgmValue *args, int n);

/* agm module: Pillar II (AD) and Pillar IV (wavelet/range coding) */
AgmValue agm_agm_grad(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_agm_pack(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_agm_unpack(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_agm_stats(AgmCtx *ctx, AgmValue *args, int n);

/* The foreign-call redirect: the surface a library uses to replace its
 * compiled acceleration backend with AGM implementations. A library's
 * Python control flow runs unchanged as AGM; only its calls into the
 * foreign backend are redirected to AGM `def` functions it registers
 * here, so no C/CUDA code is involved. */
AgmValue agm_module_new_fn(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_module_add_fn(AgmCtx *ctx, AgmValue *args, int n);
AgmValue agm_redirect_fn(AgmCtx *ctx, AgmValue *args, int n);

/* Pillar IV: reversible integer wavelet + adaptive range coder */
AgmValue agm_wave_pack_i64(const int64_t *vals, size_t n, size_t *out_len);
AgmValue agm_wave_unpack_i64(const char *data, size_t len, size_t n);
size_t agm_wave_packed_size(size_t n);

/* Pillar III: tiered execution and the policy learner */
#define AGMT_TIER_GENERIC     0
#define AGMT_TIER_SPECIALISED 1
#define AGMT_TIER_HOT_CALLS   64

void agmt_tier_specialise(Module *mod, Func *fn);
int  agmt_tier_policy(AgmCtx *ctx, double cost, const double features[4]);
void agmt_tier_apply(AgmCtx *ctx, Module *mod);

/* Pillar II: automatic differentiation */
AgmValue agm_grad_call(AgmCtx *ctx, AgmValue fn, AgmValue *args, int nargs, int *ok);
int agmt_call_function(AgmCtx *ctx, AgmValue fnval, AgmValue *args, int nargs, AgmValue *out);

/* attribute / index operations shared by the VM and the AOT runtime */
bool agmt_get_attr(AgmCtx *ctx, AgmValue obj, const char *name, AgmValue *out);
/* The number of a method of a container, by the kind of the container
 * and the name of the method. The answer is -1 when there is no such
 * method. */
int agmt_method_id(const char *kind, const char *name);
/* Calls a method of a container by its number. */
AgmValue agmt_call_method(AgmCtx *ctx, AgmValue recv, int id, AgmValue *args, int n);
bool agmt_set_attr(AgmCtx *ctx, AgmValue obj, const char *name, AgmValue val);
bool agmt_index(AgmCtx *ctx, AgmValue obj, AgmValue idx, AgmValue *out);
bool agmt_set_index(AgmCtx *ctx, AgmValue obj, AgmValue idx, AgmValue val);

/* contract evaluation over the AST */
bool agmt_contract_eval(AgmCtx *ctx, Node *expr, Func *fn, AgmValue *bind, int nbind,
                        AgmCell **upvals, int nupvals,
                        AgmValue extra, bool has_extra, AgmValue *out);

/* module helpers shared by the VM */
AgmModule *agmt_builtin_module(const char *name);
/* Frees the builtin modules. It runs when the program is over. */
void agmt_builtin_cleanup(void);

/* ------------------------------------------------------------- contracts */

bool agmt_contract_check(AgmCtx *ctx, Node *expr, AgmValue *bindings, int nbind,
                         AgmValue *result, char *msg, size_t msglen);

/* --------------------------------------------------------------- compile */

typedef struct {
    Program *prog;
    Module *mod;
    AgmCtx *ctx;
    Func *cur;
    char error[512];
    int error_line;
} Compiler;

bool agmt_compile(Program *prog, AgmCtx *ctx, Module *mod, char *err, size_t errlen);
void agmt_module_dispose(Module *m);
void agmt_func_dispose(Func *f);

/* ------------------------------------------------------------------- VM */

AgmCtx *agmt_ctx_new(void);
void agmt_ctx_free(AgmCtx *ctx);
int agmt_run_module(AgmCtx *ctx, Module *mod, const char *entry);
void agmt_error(AgmCtx *ctx, int line, const char *fmt, ...);
int agmt_exec(AgmCtx *ctx, Module *mod);
/* The same, but it also hands back the value of the program. */
int agmt_exec_value(AgmCtx *ctx, Module *mod, AgmValue *out);

/* The counters of the machine that this thread is running. */
uint64_t agmt_vm_instr_count(void);
uint64_t agmt_vm_call_count(void);

/* --------------------------------------------------------------- AOT/C */

bool agmt_aot_emit(Program *prog, AgmCtx *ctx, Module *mod, const char *out_c,
                    char *err, size_t errlen);
int agmt_rt_main(const unsigned char *blob, unsigned long len);
bool agmt_run_function_dual(AgmCtx *ctx, AgmValue fn, AgmValue *args, int nargs);

/* utility */
void *agmt_xmalloc(size_t n);
void *agmt_xrealloc(void *p, size_t n);
char *agmt_xstrdup(const char *s);
double agmt_now_seconds(void);

#endif /* AGMTMC_H */
