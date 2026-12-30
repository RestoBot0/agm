/* The native ABI.
 *
 * The native backend of AGMtMC writes machine code. This file is the
 * contract between that code and the runtime library: the shape of a
 * value, and the entry points the generated program may call.
 *
 * A value in machine code is sixteen bytes: the payload comes first and
 * the tag follows at offset eight. The layout is the layout of the value
 * the interpreter uses, so the two tiers share every runtime service.
 */
#ifndef AGMTMC_NATIVE_ABI_H
#define AGMTMC_NATIVE_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A value in machine code. The payload comes first, the tag follows. */
typedef struct {
    uint64_t p;   /* the payload: an integer, the bits of a double, a pointer */
    uint64_t t;   /* the tag */
} AgmRaw;

/* The arguments of a parallel loop in the typed (fast) tier.
 *
 * The fast tier compiles the body of a parallel loop into a plain machine
 * function -- integer and pointer arguments in the usual registers, the
 * result in rax (integer) or xmm0 (float) -- rather than the value ABI the
 * interpreter uses. This struct is the bridge: the generated code fills it
 * in on its stack and hands its address to the runner, which spawns the
 * worker threads and calls the function through a small adapter that packs
 * the result back into an AgmRaw. */
typedef struct {
    void *fn;       /* the worker's code address */
    int   tag;      /* NT_INT or NT_FLOAT: how the worker returns its value */
    long  start;    /* the first item of the loop */
    long  n;        /* the number of items */
    int   ncap;     /* the number of captured values */
    AgmRaw caps[1]; /* the captured values, in order (a flexible array) */
} AgmParFastArgs;

/* The layout of a list.
 *
 * The native backend reads the item of a list itself when it knows
 * what the list holds: it needs the count of the items and the place
 * they are kept in. The offsets below are the ones it uses, and the
 * runtime checks that its own lists are laid out that way. */
#define AGL_LEN    8      /* the count of the items */
#define AGL_ITEMS  24     /* the address of the items */

/* The tags. They are the tags of the runtime, in the same order. */
#define NT_NIL    0
#define NT_BOOL   1
#define NT_INT    2
#define NT_FLOAT  3
#define NT_STR    4
#define NT_BYTES  5
#define NT_LIST   6
#define NT_DICT   7
#define NT_TUPLE  8
#define NT_DUAL   9
#define NT_FUNC   10
#define NT_ITER   11
#define NT_MODULE 12
#define NT_NATIVE 13
#define NT_METHOD 14
#define NT_NFUNC  15

/* A function of the program itself: the address of its machine code and
 * the environment it captured. */
typedef struct {
    void *code;   /* the machine code */
    void *env;    /* the captured cells, or NULL */
    int nargs;    /* how many arguments it takes */
} AgmNFunc;

/* The machine code of a function of the program.
 *
 * The arguments come as an array of values, the environment as a
 * pointer, the number of arguments the caller gave as a number, and
 * the line of the call in the caller. The result comes back in two
 * registers: the payload and the tag. This is the shape of the value
 * the interpreter uses, so the two tiers share every runtime service.
 *
 * The line of the call travels with the call, because a contract that
 * does not hold is reported at the place the call was made, the way
 * the interpreter reports it. */
typedef struct {
    uint64_t p;
    uint64_t t;
} AgmNativeResult;

typedef AgmNativeResult (*AgmMachineFn)(AgmRaw *args, void *env, int nargs, int line);

/* ----------------------------------------------------------- arithmetic */
/* The arithmetic carries the line of the operation, so that a failure
 * names the place it happened, the way the interpreter names it. */
AgmRaw agm_rt_add(AgmRaw a, AgmRaw b, int line);
AgmRaw agm_rt_sub(AgmRaw a, AgmRaw b, int line);
AgmRaw agm_rt_mul(AgmRaw a, AgmRaw b, int line);
AgmRaw agm_rt_div(AgmRaw a, AgmRaw b, int line);
AgmRaw agm_rt_floordiv(AgmRaw a, AgmRaw b, int line);
AgmRaw agm_rt_mod(AgmRaw a, AgmRaw b, int line);
AgmRaw agm_rt_pow(AgmRaw a, AgmRaw b, int line);
AgmRaw agm_rt_neg(AgmRaw a, int line);
AgmRaw agm_rt_eq(AgmRaw a, AgmRaw b);
AgmRaw agm_rt_cmp(AgmRaw a, AgmRaw b);
int64_t agm_rt_truthy(AgmRaw a);

/* ------------------------------------------------------------- builtins */
void agm_rt_print(AgmRaw *args, int n);
AgmRaw agm_rt_len(AgmRaw a);
AgmRaw agm_rt_int(AgmRaw a);
AgmRaw agm_rt_float(AgmRaw a);
AgmRaw agm_rt_str(AgmRaw a);
AgmRaw agm_rt_bool(AgmRaw a);
AgmRaw agm_rt_abs(AgmRaw a);
AgmRaw agm_rt_min(AgmRaw *args, int n);
AgmRaw agm_rt_max(AgmRaw *args, int n);
AgmRaw agm_rt_sum(AgmRaw *args, int n);
AgmRaw agm_rt_sorted(AgmRaw a);
AgmRaw agm_rt_type(AgmRaw a);
AgmRaw agm_rt_repr(AgmRaw a);
AgmRaw agm_rt_isinstance(AgmRaw a, AgmRaw b);

/* ------------------------------------------------------------ containers */
AgmRaw agm_rt_list_new(void);
AgmRaw agm_rt_list_append(AgmRaw list, AgmRaw item);
AgmRaw agm_rt_index(AgmRaw obj, AgmRaw idx);
AgmRaw agm_rt_setindex(AgmRaw obj, AgmRaw idx, AgmRaw val);
AgmRaw agm_rt_dict_new(void);
AgmRaw agm_rt_dict_set(AgmRaw dict, AgmRaw key, AgmRaw val);
AgmRaw agm_rt_getattr(AgmRaw obj, AgmRaw name);
/* A method of a container, called by its number. The number is the one
 * the runtime gives to the method, so the name is not looked up and the
 * method is not made. */
AgmRaw agm_rt_call_method(AgmRaw recv, int id, AgmRaw *args, int n, int line);
AgmRaw agm_rt_iter(AgmRaw seq);
int64_t agm_rt_iter_next(AgmRaw it, AgmRaw *out);
AgmRaw agm_rt_range(int64_t start, int64_t stop, int64_t step);

/* --------------------------------------------------------------- calls */
AgmRaw agm_rt_make_nfunc(void *code, void *env, int nargs);
void agm_rt_call_nfunc(AgmRaw fn, AgmRaw *args, int n, int line, AgmRaw *out);
AgmRaw agm_rt_call_value(AgmRaw fn, AgmRaw *args, int n, int line);
AgmRaw agm_rt_call(AgmRaw fn, AgmRaw *args, int n, int line);

/* ------------------------------------------------------------- the pillars */
AgmRaw agm_rt_grad(AgmRaw *args, int n);
AgmRaw agm_rt_pack(AgmRaw *args, int n);
AgmRaw agm_rt_unpack(AgmRaw *args, int n);
AgmRaw agm_rt_stats(AgmRaw *args, int n);

/* --------------------------------------------------------------- errors */
/* The path of the program, so that a failure names the place it
 * happened, the way the interpreter names it. The generated program
 * hands it over when it starts. */
void agm_rt_set_path(const char *path);
/* A failure without a place. */
void agm_rt_fail_msg(const char *msg);
/* A failure at a line of the program. */
void agm_rt_fail_at(int line, const char *msg);
/* An arithmetic failure: the runtime has already said what went wrong,
 * and this adds the place it went wrong at. */
void agm_rt_fail_arith(const char *reason, int line);
void agm_rt_exit(int code);

/* ------------------------------------------------------------ the memory */
void *agm_rt_alloc_env(int32_t ncells, int32_t ndefaults);
void *agm_rt_new_cell(void);
AgmRaw agm_rt_str_new(const char *bytes, int64_t len);

/* ------------------------------------------------------------- the rest */
AgmRaw agm_rt_not(AgmRaw a);
AgmRaw agm_rt_contains(AgmRaw container, AgmRaw item);
AgmRaw agm_rt_identical(AgmRaw a, AgmRaw b);
AgmRaw agm_rt_range_args(AgmRaw *args, int n);
AgmRaw agm_rt_math_sin(AgmRaw *args, int n);
AgmRaw agm_rt_math_cos(AgmRaw *args, int n);
AgmRaw agm_rt_math_tan(AgmRaw *args, int n);
AgmRaw agm_rt_math_sqrt(AgmRaw *args, int n);
AgmRaw agm_rt_math_exp(AgmRaw *args, int n);
AgmRaw agm_rt_math_log(AgmRaw *args, int n);
AgmRaw agm_rt_math_pow(AgmRaw *args, int n);
AgmRaw agm_rt_math_floor(AgmRaw *args, int n);
AgmRaw agm_rt_math_ceil(AgmRaw *args, int n);
AgmRaw agm_rt_math_pi(AgmRaw *args, int n);
AgmRaw agm_rt_math_e(AgmRaw *args, int n);
AgmRaw agm_rt_time_now(AgmRaw *args, int n);
AgmRaw agm_rt_time_clock(AgmRaw *args, int n);
AgmRaw agm_rt_rand_seed(AgmRaw *args, int n);
AgmRaw agm_rt_rand_next(AgmRaw *args, int n);
AgmRaw agm_rt_rand_uniform(AgmRaw *args, int n);

#ifdef __cplusplus
}
#endif

#endif /* AGMTMC_NATIVE_ABI_H */
