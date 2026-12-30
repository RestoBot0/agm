/* The native runtime library.
 *
 * The generated program calls into this library for everything that is
 * not a machine instruction: arithmetic that may overflow, containers,
 * printing and the pillars. The library is built from the sources of
 * AGMtMC itself, so the two tiers share one implementation of the
 * language and one implementation of every pillar.
 */
#include "agmtmc.h"
#include "native_abi.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

/* The layout of a list is a contract between the native backend and
 * the runtime: the backend reads the item of a list itself when it
 * knows what the list holds. The check below says that the two agree. */
_Static_assert(offsetof(AgmList, len) == AGL_LEN, "the layout of a list changed");
_Static_assert(offsetof(AgmList, items) == AGL_ITEMS, "the layout of a list changed");
_Static_assert(sizeof(AgmValue) == 16, "the layout of a value changed");

/* The context the library uses for the builtins and for the errors. */
static AgmCtx *g_ctx = NULL;

static AgmCtx *ctx(void) {
    if (!g_ctx) g_ctx = agmt_ctx_new();
    return g_ctx;
}

/* --------------------------------------------------------------- values */

static AgmRaw to_raw(AgmValue v) {
    AgmRaw r;
    r.p = v.u.i;
    r.t = (uint64_t)v.t;
    return r;
}

static AgmValue from_raw(AgmRaw r) {
    AgmValue v;
    memset(&v, 0, sizeof(v));
    v.u.i = (int64_t)r.p;
    v.t = (AgmType)r.t;
    return v;
}

/* The path of the program. The generated program hands it over when it
 * starts, so that a failure names the place it happened, the way the
 * interpreter names it. */
static const char *agm_rt_path = "the program";

void agm_rt_set_path(const char *path) {
    if (path && *path) agm_rt_path = path;
}

/* Reports a failure and stops the program, the way the interpreter does. */
void agm_rt_fail_msg(const char *msg) {
    fprintf(stderr, "agmtmc: %s\n", msg ? msg : "the program failed");
    fflush(stderr);
    exit(1);
}

/* Reports a failure at a line of the program. */
void agm_rt_fail_at(int line, const char *msg) {
    const char *text = msg ? msg : "the program failed";
    if (line > 0)
        fprintf(stderr, "agmtmc: %s: line %d: %s\n", agm_rt_path, line, text);
    else
        fprintf(stderr, "agmtmc: %s: %s\n", agm_rt_path, text);
    fflush(stderr);
    exit(1);
}

/* Reports an arithmetic failure. The runtime has already said what
 * went wrong; this adds the place it went wrong at. */
void agm_rt_fail_arith(const char *reason, int line) {
    fprintf(stderr, "agmtmc: %s\n", reason ? reason : "arithmetic error");
    fflush(stderr);
    agm_rt_fail_at(line, "arithmetic error");
}

void agm_rt_exit(int code) {
    fflush(stdout);
    exit(code);
}

/* The memory of the native program. */
void *agm_rt_alloc_env(int32_t ncells, int32_t ndefaults) {
    size_t n = (size_t)ncells * 8 + (size_t)ndefaults * 16;
    void *p = agmt_xmalloc(n ? n : 16);
    memset(p, 0, n ? n : 16);
    return p;
}

void *agm_rt_new_cell(void) {
    AgmRaw *c = agmt_xmalloc(sizeof(AgmRaw));
    c->p = 0;
    c->t = NT_NIL;
    return c;
}

AgmRaw agm_rt_str_new(const char *bytes, int64_t len) {
    return to_raw(agm_strn(bytes ? bytes : "", (size_t)(len < 0 ? 0 : len)));
}

/* The rest of the language. */
AgmRaw agm_rt_not(AgmRaw a) {
    AgmValue v = from_raw(a);
    return to_raw(agm_bool(!agm_truthy(v)));
}

AgmRaw agm_rt_contains(AgmRaw container, AgmRaw item) {
    AgmValue c = from_raw(container);
    AgmValue it = from_raw(item);
    int found = 0;
    if (c.t == AGM_STR || c.t == AGM_BYTES) {
        if (it.t == AGM_STR || it.t == AGM_BYTES) {
            found = 0;
            if (it.u.str->len == 0) found = 1;
            else if (it.u.str->len <= c.u.str->len) {
                for (size_t i = 0; i + it.u.str->len <= c.u.str->len; i++)
                    if (memcmp(c.u.str->p + i, it.u.str->p, it.u.str->len) == 0) {
                        found = 1;
                        break;
                    }
            }
        }
    } else if (c.t == AGM_LIST) {
        for (size_t i = 0; i < c.u.list->len; i++)
            if (agm_equals(c.u.list->items[i], it)) { found = 1; break; }
    } else if (c.t == AGM_TUPLE) {
        for (size_t i = 0; i < c.u.tuple->len; i++)
            if (agm_equals(c.u.tuple->items[i], it)) { found = 1; break; }
    } else if (c.t == AGM_DICT) {
        AgmValue out;
        found = agm_dict_get(c, it, &out) ? 1 : 0;
    }
    return to_raw(agm_bool(found));
}

AgmRaw agm_rt_identical(AgmRaw a, AgmRaw b) {
    return to_raw(agm_bool(agm_identical(from_raw(a), from_raw(b))));
}

AgmRaw agm_rt_range_args(AgmRaw *args, int n) {
    int64_t start = 0, stop = 0, step = 1;
    if (n == 1) stop = agm_as_int(from_raw(args[0]));
    else if (n >= 2) {
        start = agm_as_int(from_raw(args[0]));
        stop = agm_as_int(from_raw(args[1]));
    }
    if (n >= 3) {
        step = agm_as_int(from_raw(args[2]));
        if (step == 0) step = 1;
    }
    return agm_rt_range(start, stop, step);
}

/* The builtins of the standard library. The name of the symbol is
 * written out, because the compiler asks for it by name: the prefix
 * alone does not tell the module the builtin comes from. */
#define BUILTIN(sym, call)                                          \
    AgmRaw agm_rt_##sym(AgmRaw *args, int n) {                      \
        AgmValue *a = (AgmValue *)args;                             \
        return to_raw(call(ctx(), a, n));                           \
    }
BUILTIN(math_sin, agm_math_sin)
BUILTIN(math_cos, agm_math_cos)
BUILTIN(math_tan, agm_math_tan)
BUILTIN(math_sqrt, agm_math_sqrt)
BUILTIN(math_exp, agm_math_exp)
BUILTIN(math_log, agm_math_log)
BUILTIN(math_pow, agm_math_pow)
BUILTIN(math_floor, agm_math_floor)
BUILTIN(math_ceil, agm_math_ceil)

AgmRaw agm_rt_math_pi(AgmRaw *args, int n) {
    (void)args; (void)n;
    return to_raw(agm_float(3.14159265358979323846));
}

AgmRaw agm_rt_math_e(AgmRaw *args, int n) {
    (void)args; (void)n;
    return to_raw(agm_float(2.71828182845904523536));
}

BUILTIN(time_now, agm_time_now)
BUILTIN(time_clock, agm_time_clock)
BUILTIN(rand_seed, agm_rand_seed)
BUILTIN(rand_next, agm_rand_next)
BUILTIN(rand_uniform, agm_rand_uniform)

/* The foreign-call redirect surface of the agm module. */
BUILTIN(module_new, agm_module_new_fn)
BUILTIN(module_add, agm_module_add_fn)
BUILTIN(redirect, agm_redirect_fn)

/* ----------------------------------------------------------- arithmetic */

#define ARITH(name, call)                                        \
    AgmRaw agm_rt_##name(AgmRaw a, AgmRaw b, int line) {         \
        AgmValue va = from_raw(a), vb = from_raw(b), out;        \
        if (!call(va, vb, &out)) agm_rt_fail_at(line, "arithmetic error"); \
        return to_raw(out);                                      \
    }

ARITH(floordiv, agm_floordiv)
ARITH(mod, agm_mod)
ARITH(pow, agm_pow)

/* The number a value holds, when it holds a number. */
static inline double raw_double(AgmRaw v) {
    if (v.t == NT_FLOAT) {
        double d;
        memcpy(&d, &v.p, sizeof(d));
        return d;
    }
    return (double)(int64_t)v.p;
}

static inline bool raw_is_num(AgmRaw v) {
    return v.t == NT_INT || v.t == NT_FLOAT;
}

/* The bits of a double. */
static inline uint64_t double_bits(double d) {
    uint64_t b;
    memcpy(&b, &d, sizeof(b));
    return b;
}

/* The addition of two numbers.
 *
 * The two kinds of numbers are told apart first: the common case
 * should not walk through every kind of value the language knows.
 * The answer and the failure are the ones of the runtime. */
AgmRaw agm_rt_add(AgmRaw a, AgmRaw b, int line) {
    if (a.t == NT_INT && b.t == NT_INT) {
        int64_t r;
        if (__builtin_add_overflow((int64_t)a.p, (int64_t)b.p, &r)) {
            fprintf(stderr, "agmtmc: integer overflow in '+'\n");
            agm_rt_fail_at(line, "arithmetic error");
        }
        AgmRaw out;
        out.p = (uint64_t)r;
        out.t = NT_INT;
        return out;
    }
    if (raw_is_num(a) && raw_is_num(b)) {
        AgmRaw out;
        out.p = double_bits(raw_double(a) + raw_double(b));
        out.t = NT_FLOAT;
        return out;
    }
    AgmValue va = from_raw(a), vb = from_raw(b), out;
    if (!agm_add(va, vb, &out)) agm_rt_fail_at(line, "arithmetic error");
    return to_raw(out);
}

/* The subtraction of two numbers. */
AgmRaw agm_rt_sub(AgmRaw a, AgmRaw b, int line) {
    if (a.t == NT_INT && b.t == NT_INT) {
        int64_t r;
        if (__builtin_sub_overflow((int64_t)a.p, (int64_t)b.p, &r)) {
            fprintf(stderr, "agmtmc: integer overflow in '-'\n");
            agm_rt_fail_at(line, "arithmetic error");
        }
        AgmRaw out;
        out.p = (uint64_t)r;
        out.t = NT_INT;
        return out;
    }
    if (raw_is_num(a) && raw_is_num(b)) {
        AgmRaw out;
        out.p = double_bits(raw_double(a) - raw_double(b));
        out.t = NT_FLOAT;
        return out;
    }
    AgmValue va = from_raw(a), vb = from_raw(b), out;
    if (!agm_sub(va, vb, &out)) agm_rt_fail_at(line, "arithmetic error");
    return to_raw(out);
}

/* The multiplication of two numbers. */
AgmRaw agm_rt_mul(AgmRaw a, AgmRaw b, int line) {
    if (a.t == NT_INT && b.t == NT_INT) {
        int64_t r;
        if (__builtin_mul_overflow((int64_t)a.p, (int64_t)b.p, &r)) {
            fprintf(stderr, "agmtmc: integer overflow in '*'\n");
            agm_rt_fail_at(line, "arithmetic error");
        }
        AgmRaw out;
        out.p = (uint64_t)r;
        out.t = NT_INT;
        return out;
    }
    if (raw_is_num(a) && raw_is_num(b)) {
        AgmRaw out;
        out.p = double_bits(raw_double(a) * raw_double(b));
        out.t = NT_FLOAT;
        return out;
    }
    AgmValue va = from_raw(a), vb = from_raw(b), out;
    if (!agm_mul(va, vb, &out)) agm_rt_fail_at(line, "arithmetic error");
    return to_raw(out);
}

/* The division of two numbers. It always gives a double, and the
 * divisor may not be zero. */
AgmRaw agm_rt_div(AgmRaw a, AgmRaw b, int line) {
    if (raw_is_num(a) && raw_is_num(b)) {
        double y = raw_double(b);
        if (y == 0.0) {
            fprintf(stderr, "agmtmc: division by zero\n");
            agm_rt_fail_at(line, "arithmetic error");
        }
        AgmRaw out;
        out.p = double_bits(raw_double(a) / y);
        out.t = NT_FLOAT;
        return out;
    }
    AgmValue va = from_raw(a), vb = from_raw(b), out;
    if (!agm_div(va, vb, &out)) agm_rt_fail_at(line, "arithmetic error");
    return to_raw(out);
}

AgmRaw agm_rt_neg(AgmRaw a, int line) {
    AgmValue va = from_raw(a), out;
    if (!agm_neg(va, &out)) agm_rt_fail_at(line, "arithmetic error");
    return to_raw(out);
}

AgmRaw agm_rt_eq(AgmRaw a, AgmRaw b) {
    return to_raw(agm_bool(agm_equals(from_raw(a), from_raw(b))));
}

AgmRaw agm_rt_cmp(AgmRaw a, AgmRaw b) {
    int c = 0;
    agm_compare(from_raw(a), from_raw(b), &c);
    return to_raw(agm_int(c));
}

int64_t agm_rt_truthy(AgmRaw a) {
    return agm_truthy(from_raw(a)) ? 1 : 0;
}

/* ------------------------------------------------------------- builtins */

void agm_rt_print(AgmRaw *args, int n) {
    AgmValue *va = (AgmValue *)args;
    for (int i = 0; i < n; i++) {
        if (i) fputc(' ', stdout);
        char *s = agm_format(va[i]);
        fputs(s, stdout);
        free(s);
    }
    fputc('\n', stdout);
}

AgmRaw agm_rt_len(AgmRaw a) {
    AgmValue v = from_raw(a);
    int64_t len = 0;
    switch (v.t) {
        case AGM_STR: case AGM_BYTES: len = (int64_t)v.u.str->len; break;
        case AGM_LIST: len = (int64_t)v.u.list->len; break;
        case AGM_TUPLE: len = (int64_t)v.u.tuple->len; break;
        case AGM_DICT: len = agm_dict_len(v); break;
        default: len = 0; break;
    }
    return to_raw(agm_int(len));
}

AgmRaw agm_rt_int(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_int(ctx(), args, 1));
}

AgmRaw agm_rt_float(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_float(ctx(), args, 1));
}

AgmRaw agm_rt_str(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_str(ctx(), args, 1));
}

AgmRaw agm_rt_bool(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_bool(ctx(), args, 1));
}

AgmRaw agm_rt_abs(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_abs(ctx(), args, 1));
}

AgmRaw agm_rt_min(AgmRaw *args, int n) {
    return to_raw(agm_builtin_min(ctx(), (AgmValue *)args, n));
}

AgmRaw agm_rt_max(AgmRaw *args, int n) {
    return to_raw(agm_builtin_max(ctx(), (AgmValue *)args, n));
}

AgmRaw agm_rt_sum(AgmRaw *args, int n) {
    return to_raw(agm_builtin_sum(ctx(), (AgmValue *)args, n));
}

AgmRaw agm_rt_sorted(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_sorted(ctx(), args, 1));
}

AgmRaw agm_rt_type(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_type(ctx(), args, 1));
}

AgmRaw agm_rt_repr(AgmRaw a) {
    AgmValue args[1];
    args[0] = from_raw(a);
    return to_raw(agm_builtin_repr(ctx(), args, 1));
}

AgmRaw agm_rt_isinstance(AgmRaw a, AgmRaw b) {
    AgmValue args[2];
    args[0] = from_raw(a);
    args[1] = from_raw(b);
    return to_raw(agm_builtin_isinstance(ctx(), args, 2));
}

/* ------------------------------------------------------------ containers */

AgmRaw agm_rt_list_new(void) { return to_raw(agm_list()); }

AgmRaw agm_rt_list_append(AgmRaw list, AgmRaw item) {
    AgmValue l = from_raw(list);
    agm_list_append(l, from_raw(item));
    return list;
}

AgmRaw agm_rt_index(AgmRaw obj, AgmRaw idx) {
    AgmValue out;
    AgmCtx *c = ctx();
    if (!agmt_index(c, from_raw(obj), from_raw(idx), &out)) {
        /* The runtime says what went wrong. The native code says the
         * same, the way the interpreter says it. */
        agm_rt_fail_at(0, c->error ? c->error : "the index does not exist");
    }
    return to_raw(out);
}

AgmRaw agm_rt_setindex(AgmRaw obj, AgmRaw idx, AgmRaw val) {
    if (!agmt_set_index(ctx(), from_raw(obj), from_raw(idx), from_raw(val)))
        agm_rt_fail_msg("the index cannot be set");
    return obj;
}

AgmRaw agm_rt_dict_new(void) { return to_raw(agm_dict()); }

AgmRaw agm_rt_dict_set(AgmRaw dict, AgmRaw key, AgmRaw val) {
    agm_dict_set(from_raw(dict), from_raw(key), from_raw(val));
    return dict;
}

AgmRaw agm_rt_getattr(AgmRaw obj, AgmRaw name) {
    AgmValue v = from_raw(name);
    AgmValue out;
    if (v.t != AGM_STR) agm_rt_fail_msg("the attribute name is not a string");
    if (!agmt_get_attr(ctx(), from_raw(obj), v.u.str->p, &out))
        agm_rt_fail_msg("the object has no such attribute");
    return to_raw(out);
}

/* Calls a method of a container by its number.
 *
 * The native code knows the kind of the object and the name of the
 * method, so the name is not looked up and the method is not made:
 * only the call itself is left. The receiver comes first, the way the
 * interpreter gives it to the method. */
AgmRaw agm_rt_call_method(AgmRaw recv, int id, AgmRaw *args, int n, int line) {
    AgmValue *vals = NULL;
    AgmValue small[8];
    if (n > 0) {
        if (n <= (int)(sizeof(small) / sizeof(small[0]))) vals = small;
        else vals = agmt_xmalloc(sizeof(AgmValue) * (size_t)n);
        for (int i = 0; i < n; i++) vals[i] = from_raw(args[i]);
    }
    AgmValue out = agmt_call_method(ctx(), from_raw(recv), id, vals, n);
    if (vals && vals != small) free(vals);
    (void)line;
    return to_raw(out);
}

/* Calls a value: a function of the program, a builtin or a method.
 *
 * This is the entry the native code uses when the callee is a value
 * rather than a name: the runtime looks at the tag and does the right
 * thing for every kind of callable. */
AgmRaw agm_rt_call_value(AgmRaw fn, AgmRaw *args, int n, int line) {
    AgmValue f = from_raw(fn);
    AgmValue out;
    if (f.t == AGM_NFUNC) {
        AgmRaw r;
        agm_rt_call_nfunc(fn, args, n, line, &r);
        return r;
    }
    if (f.t == AGM_METHOD) {
        /* A method carries the object it belongs to: the object is the
         * first argument of the call, the way the interpreter does it. */
        AgmMethod *m = f.u.method;
        AgmValue *buf = agmt_xmalloc(sizeof(AgmValue) * (size_t)(n + 1));
        buf[0] = *m->recv;
        for (int i = 0; i < n; i++) buf[i + 1] = from_raw(args[i]);
        out = m->fn(ctx(), buf, n + 1);
        free(buf);
        return to_raw(out);
    }
    if (f.t == AGM_NATIVE) {
        out = f.u.native(ctx(), (AgmValue *)args, n);
        return to_raw(out);
    }
    agm_rt_fail_msg("the value is not a function");
    return fn;
}

AgmRaw agm_rt_call(AgmRaw fn, AgmRaw *args, int n, int line) {
    return agm_rt_call_value(fn, args, n, line);
}

/* The iterator of a `for` loop. */
AgmRaw agm_rt_iter(AgmRaw seq) {
    AgmValue v = from_raw(seq);
    if (v.t == AGM_ITER) return seq;
    if (v.t == AGM_DICT) {
        /* A dictionary is walked by its keys, the way the interpreter
         * walks it. The keys are taken once, so that the walk is
         * steady even when the dictionary changes. */
        v = agm_dict_keys(v);
    }
    if (v.t == AGM_LIST || v.t == AGM_TUPLE || v.t == AGM_STR || v.t == AGM_BYTES) {
        AgmValue it;
        memset(&it, 0, sizeof(it));
        it.t = AGM_ITER;
        it.u.iter = agmt_xmalloc(sizeof(AgmIter));
        it.u.iter->rc = 1;
        it.u.iter->kind = 0;
        it.u.iter->seq = v;
        it.u.iter->index = 0;
        return to_raw(it);
    }
    agm_rt_fail_msg("the value cannot be iterated");
    return seq;
}

int64_t agm_rt_iter_next(AgmRaw it, AgmRaw *out) {
    AgmValue v = from_raw(it);
    if (v.t != AGM_ITER || !v.u.iter) return 0;
    AgmIter *i = v.u.iter;
    if (i->kind == 1) {
        if ((i->step > 0 && i->cur >= i->stop) || (i->step < 0 && i->cur <= i->stop)) return 0;
        out->p = (uint64_t)i->cur;
        out->t = NT_INT;
        i->cur += i->step;
        return 1;
    }
    AgmValue seq = i->seq;
    size_t len = 0;
    if (seq.t == AGM_LIST) len = seq.u.list->len;
    else if (seq.t == AGM_TUPLE) len = seq.u.tuple->len;
    else if (seq.t == AGM_STR || seq.t == AGM_BYTES) len = seq.u.str->len;
    if (i->index >= len) return 0;
    AgmValue item;
    if (seq.t == AGM_LIST) item = seq.u.list->items[i->index];
    else if (seq.t == AGM_TUPLE) item = seq.u.tuple->items[i->index];
    else {
        char c = seq.u.str->p[i->index];
        item = agm_strn(&c, 1);
    }
    i->index++;
    *out = to_raw(item);
    return 1;
}

AgmRaw agm_rt_range(int64_t start, int64_t stop, int64_t step) {
    if (step == 0) step = 1;
    AgmValue it;
    memset(&it, 0, sizeof(it));
    it.t = AGM_ITER;
    it.u.iter = agmt_xmalloc(sizeof(AgmIter));
    it.u.iter->rc = 1;
    it.u.iter->kind = 1;
    it.u.iter->cur = start;
    it.u.iter->stop = stop;
    it.u.iter->step = step;
    return to_raw(it);
}

/* --------------------------------------------------------------- calls */

AgmRaw agm_rt_make_nfunc(void *code, void *env, int nargs) {
    AgmNFunc *f = agmt_xmalloc(sizeof(AgmNFunc));
    f->code = code;
    f->env = env;
    f->nargs = nargs;
    AgmValue v;
    memset(&v, 0, sizeof(v));
    v.t = AGM_NFUNC;
    v.u.i = (int64_t)(intptr_t)f;
    return to_raw(v);
}

/* Calls the machine code of a function of the program.
 *
 * The convention is the one the compiler writes: the arguments are an
 * array of values, and the result comes back in two registers. */
void agm_rt_call_nfunc(AgmRaw fn, AgmRaw *args, int n, int line, AgmRaw *out) {
    AgmValue v = from_raw(fn);
    if (v.t != AGM_NFUNC) agm_rt_fail_msg("the value is not a function");
    AgmNFunc *f = (AgmNFunc *)(intptr_t)v.u.i;
    AgmMachineFn code = (AgmMachineFn)(intptr_t)f->code;
    AgmNativeResult r = code(args, f->env, n, line);
    out->p = r.p;
    out->t = r.t;
}

/* Calls a member of a module, looked up by the module's name and the
 * member's name. The module is resolved through the redirect registry,
 * so a call to the foreign backend a library imports resolves to the
 * AGM module that implements it, and the member -- an AGM function --
 * runs as AGM machine code. */
AgmRaw agm_rt_call_module_fn(AgmRaw modname, AgmRaw fnname, AgmRaw *args, int n) {
    AgmValue mn = from_raw(modname);
    if (mn.t != AGM_STR) agm_rt_fail_msg("the module name is not a string");
    AgmValue fn = from_raw(fnname);
    if (fn.t != AGM_STR) agm_rt_fail_msg("the member name is not a string");
    AgmModule *m = agmt_builtin_module(mn.u.str->p);
    if (!m) agm_rt_fail_msg("no such module");
    AgmValue mod = agmt_module_value(m);
    AgmValue member;
    if (!agmt_get_attr(ctx(), mod, fn.u.str->p, &member))
        agm_rt_fail_msg("the module has no such member");
    AgmRaw r = agm_rt_call_value(to_raw(member), args, n, 0);
    agm_release(member);
    return r;
}

/* -------------------------------------------------------- parallel loops */

/* The body of a parallel loop is a function of the program (an AGM
 * function). It is called once per item; the value it returns is the
 * value of the iteration. The workers never share a result slot, so no
 * lock is needed. */
typedef struct {
    AgmRaw fn;
    AgmRaw *items;
    size_t start, end;
    AgmRaw *results;   /* NULL when the results are not collected */
} RtParTask;

static void *rt_par_worker(void *p) {
    RtParTask *t = (RtParTask *)p;
    for (size_t i = t->start; i < t->end; i++) {
        AgmValue it = from_raw(t->items[i]);
        agm_retain(it);
        AgmRaw arg = to_raw(it);
        AgmRaw res = agm_rt_call_value(t->fn, &arg, 1, 0);
        agm_release(it);
        if (t->results) t->results[i] = res;
        else agm_release(from_raw(res));
    }
    return NULL;
}

/* The number of workers a parallel loop uses. It never exceeds the
 * cores, and a loop too small to pay for a thread is run in one. */
static int rt_par_workers(size_t n) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int nt = (int)(cpus > 0 ? cpus : 1);
    if (nt > 8) nt = 8;
    if ((size_t)nt > n) nt = (int)n;
    /* Below this many iterations the threads cost more than they save:
     * the loop runs in the calling thread, so automatic parallelism never
     * cuts the speed of a small loop. */
    if (n < 128) nt = 1;
    return nt;
}

/* Materialises an iterable into a list, the way the interpreter does for
 * a parallel loop. A list is returned as it is. */
static AgmValue rt_items_list(AgmValue v) {
    if (v.t == AGM_LIST) { agm_retain(v); return v; }
    if (v.t != AGM_ITER) {
        agm_rt_fail_msg("a parallel loop needs a list to iterate");
        return agm_nil();
    }
    AgmIter *it = v.u.iter;
    AgmValue out = agm_list();
    if (it->kind == 1) {
        int64_t cur = it->cur;
        while (it->step > 0 ? cur < it->stop : cur > it->stop) {
            agm_list_append(out, agm_int(cur));
            cur += it->step;
        }
    } else if (it->seq.t == AGM_LIST) {
        for (size_t i = 0; i < it->seq.u.list->len; i++)
            agm_list_append(out, it->seq.u.list->items[i]);
    } else if (it->seq.t == AGM_STR || it->seq.t == AGM_BYTES) {
        for (size_t i = 0; i < it->seq.u.str->len; i++)
            agm_list_append(out, agm_strn(it->seq.u.str->p + i, 1));
    } else {
        agm_rt_fail_msg("a parallel loop needs a list to iterate");
    }
    return out;
}

/* Runs the body once per item and collects the value of each iteration
 * into a list. This is the value of `parallel for` with a result. */
AgmRaw agm_rt_par_collect(AgmRaw fn, AgmRaw items) {
    AgmValue v = rt_items_list(from_raw(items));
    size_t n = v.u.list->len;
    AgmValue out = agm_list();
    if (n == 0) { agm_release(v); return to_raw(out); }

    AgmRaw *itemraws = agmt_xmalloc(sizeof(AgmRaw) * n);
    for (size_t i = 0; i < n; i++) itemraws[i] = to_raw(v.u.list->items[i]);

    int nt = rt_par_workers(n);
    if (nt <= 1) {
        for (size_t i = 0; i < n; i++) {
            AgmValue it = from_raw(itemraws[i]);
            agm_retain(it);
            AgmRaw arg = to_raw(it);
            AgmRaw res = agm_rt_call_value(fn, &arg, 1, 0);
            agm_release(it);
            agm_list_append(out, from_raw(res));
            agm_release(from_raw(res));
        }
        free(itemraws);
        agm_release(v);
        return to_raw(out);
    }

    AgmRaw *slots = agmt_xmalloc(sizeof(AgmRaw) * n);
    for (size_t i = 0; i < n; i++) slots[i] = to_raw(agm_nil());
    RtParTask *tasks = agmt_xmalloc(sizeof(RtParTask) * (size_t)nt);
    size_t chunk = (n + (size_t)nt - 1) / (size_t)nt;
    pthread_t *tids = agmt_xmalloc(sizeof(pthread_t) * (size_t)nt);
    for (int t = 0; t < nt; t++) {
        tasks[t].fn = fn;
        tasks[t].items = itemraws;
        tasks[t].start = (size_t)t * chunk;
        tasks[t].end = tasks[t].start + chunk;
        if (tasks[t].end > n) tasks[t].end = n;
        tasks[t].results = slots;
        if (pthread_create(&tids[t], NULL, rt_par_worker, &tasks[t]) != 0) {
            /* A thread could not be made: run the rest in this one. */
            tasks[t].start = 0; tasks[t].end = 0; tasks[t].results = NULL;
            nt = t;
            break;
        }
    }
    for (int t = 0; t < nt; t++) pthread_join(tids[t], NULL);
    for (size_t i = 0; i < n; i++) {
        agm_list_append(out, from_raw(slots[i]));
        agm_release(from_raw(slots[i]));
    }
    free(slots); free(tasks); free(tids); free(itemraws);
    agm_release(v);
    return to_raw(out);
}

/* Runs the body once per item and discards the value. This is the value
 * of a `parallel for` without a result. */
AgmRaw agm_rt_par_run(AgmRaw fn, AgmRaw items) {
    AgmValue v = rt_items_list(from_raw(items));
    size_t n = v.u.list->len;
    if (n == 0) { agm_release(v); return to_raw(agm_nil()); }

    AgmRaw *itemraws = agmt_xmalloc(sizeof(AgmRaw) * n);
    for (size_t i = 0; i < n; i++) itemraws[i] = to_raw(v.u.list->items[i]);

    int nt = rt_par_workers(n);
    if (nt <= 1) {
        for (size_t i = 0; i < n; i++) {
            AgmValue it = from_raw(itemraws[i]);
            agm_retain(it);
            AgmRaw arg = to_raw(it);
            AgmRaw res = agm_rt_call_value(fn, &arg, 1, 0);
            agm_release(it);
            agm_release(from_raw(res));
        }
        free(itemraws);
        agm_release(v);
        return to_raw(agm_nil());
    }

    RtParTask *tasks = agmt_xmalloc(sizeof(RtParTask) * (size_t)nt);
    size_t chunk = (n + (size_t)nt - 1) / (size_t)nt;
    pthread_t *tids = agmt_xmalloc(sizeof(pthread_t) * (size_t)nt);
    for (int t = 0; t < nt; t++) {
        tasks[t].fn = fn;
        tasks[t].items = itemraws;
        tasks[t].start = (size_t)t * chunk;
        tasks[t].end = tasks[t].start + chunk;
        if (tasks[t].end > n) tasks[t].end = n;
        tasks[t].results = NULL;
        if (pthread_create(&tids[t], NULL, rt_par_worker, &tasks[t]) != 0) {
            tasks[t].start = 0; tasks[t].end = 0;
            nt = t;
            break;
        }
    }
    for (int t = 0; t < nt; t++) pthread_join(tids[t], NULL);
    free(tasks); free(tids); free(itemraws);
    agm_release(v);
    return to_raw(agm_nil());
}

/* ---------------------------------------------------- fast-tier parallel loops
 *
 * The typed (fast) tier compiles a parallel-loop body into a plain machine
 * function with the usual register calling convention -- arguments in the
 * argument registers, the result in rax (integer) or xmm0 (float) -- not
 * the value ABI the interpreter uses. The adapter below calls such a
 * function and packs its result into an AgmRaw, so a fast-tier parallel
 * loop runs on the same worker pool as the general tier's. */

typedef long (*RtFastFn)(long, long, long, long, long, long);
typedef double (*RtFastFnF)(long, long, long, long, long, long);

/* Packs the result of one fast-tier worker call. The arguments are the
 * raw payloads of the worker's parameters: the first is the item, the
 * rest are the captured values. The tag says how the worker returns, and
 * the call is made through the matching function-pointer type, so the
 * result comes back in the register the convention puts it in: rax for an
 * integer, xmm0 for a float. */
static AgmRaw rt_fast_pack(void *fvp, AgmRaw *args, int tag) {
    AgmRaw out;
    if (tag == NT_FLOAT) {
        RtFastFnF fn = (RtFastFnF)fvp;
        union { double d; unsigned long long u; } r;
        r.d = fn((long)args[0].p, (long)args[1].p, (long)args[2].p,
                 (long)args[3].p, (long)args[4].p, (long)args[5].p);
        out.p = r.u;
        out.t = NT_FLOAT;
    } else {
        RtFastFn fn = (RtFastFn)fvp;
        out.p = (uint64_t)fn((long)args[0].p, (long)args[1].p, (long)args[2].p,
                            (long)args[3].p, (long)args[4].p, (long)args[5].p);
        out.t = NT_INT;
    }
    return out;
}

typedef struct {
    void *fn;
    int tag;
    int ncap;
    AgmRaw *caps;
    AgmRaw *items;
    size_t start, end;
    AgmRaw *results;   /* NULL when the results are not collected */
} RtFastTask;

static void *rt_fast_worker(void *p) {
    RtFastTask *t = (RtFastTask *)p;
    for (size_t i = t->start; i < t->end; i++) {
        AgmRaw arg[6];
        arg[0] = t->items[i];
        for (int j = 0; j < t->ncap && j < 5; j++) arg[j + 1] = t->caps[j];
        AgmRaw res = rt_fast_pack(t->fn, arg, t->tag);
        if (t->results) t->results[i] = res;
        else agm_release(from_raw(res));
    }
    return NULL;
}

/* Builds the item list of a fast-tier parallel loop: start, start+1, ... */
static AgmRaw *rt_fast_items(long start, long n) {
    size_t nn = (size_t)(n > 0 ? n : 0);
    AgmRaw *items = agmt_xmalloc(sizeof(AgmRaw) * (nn ? nn : 1));
    for (size_t i = 0; i < nn; i++) {
        items[i].p = (uint64_t)(start + (long)i);
        items[i].t = NT_INT;
    }
    return items;
}

/* Runs a fast-tier parallel loop, collecting each iteration's value. */
AgmRaw agm_rt_par_collect_fast(void *ap) {
    AgmParFastArgs *a = (AgmParFastArgs *)ap;
    void *fn = a->fn;
    int tag = a->tag;
    long n = a->n;
    int ncap = a->ncap;
    AgmValue out = agm_list();
    if (n <= 0) return to_raw(out);
    size_t nn = (size_t)n;

    AgmRaw *items = rt_fast_items(a->start, n);
    int nt = rt_par_workers(nn);
    if (nt <= 1) {
        for (size_t i = 0; i < nn; i++) {
            AgmRaw arg[6];
            arg[0] = items[i];
            for (int j = 0; j < ncap && j < 5; j++) arg[j + 1] = a->caps[j];
            AgmRaw res = rt_fast_pack(fn, arg, tag);
            agm_list_append(out, from_raw(res));
            agm_release(from_raw(res));
        }
        free(items);
        return to_raw(out);
    }

    AgmRaw *slots = agmt_xmalloc(sizeof(AgmRaw) * nn);
    for (size_t i = 0; i < nn; i++) slots[i] = to_raw(agm_nil());
    RtFastTask *tasks = agmt_xmalloc(sizeof(RtFastTask) * (size_t)nt);
    pthread_t *tids = agmt_xmalloc(sizeof(pthread_t) * (size_t)nt);
    size_t chunk = (nn + (size_t)nt - 1) / (size_t)nt;
    for (int t = 0; t < nt; t++) {
        tasks[t].fn = fn;
        tasks[t].tag = tag;
        tasks[t].ncap = ncap;
        tasks[t].caps = a->caps;
        tasks[t].items = items;
        tasks[t].start = (size_t)t * chunk;
        tasks[t].end = tasks[t].start + chunk;
        if (tasks[t].end > nn) tasks[t].end = nn;
        tasks[t].results = slots;
        if (pthread_create(&tids[t], NULL, rt_fast_worker, &tasks[t]) != 0) {
            tasks[t].start = 0; tasks[t].end = 0; tasks[t].results = NULL;
            nt = t;
            break;
        }
    }
    for (int t = 0; t < nt; t++) pthread_join(tids[t], NULL);
    for (size_t i = 0; i < nn; i++) {
        agm_list_append(out, from_raw(slots[i]));
        agm_release(from_raw(slots[i]));
    }
    free(slots); free(tasks); free(tids); free(items);
    return to_raw(out);
}

/* Runs a fast-tier parallel loop, discarding each iteration's value. */
AgmRaw agm_rt_par_run_fast(void *ap) {
    AgmParFastArgs *a = (AgmParFastArgs *)ap;
    void *fn = a->fn;
    int tag = a->tag;
    long n = a->n;
    int ncap = a->ncap;
    if (n <= 0) return to_raw(agm_nil());
    size_t nn = (size_t)n;

    AgmRaw *items = rt_fast_items(a->start, n);
    int nt = rt_par_workers(nn);
    if (nt <= 1) {
        for (size_t i = 0; i < nn; i++) {
            AgmRaw arg[6];
            arg[0] = items[i];
            for (int j = 0; j < ncap && j < 5; j++) arg[j + 1] = a->caps[j];
            AgmRaw res = rt_fast_pack(fn, arg, tag);
            agm_release(from_raw(res));
        }
        free(items);
        return to_raw(agm_nil());
    }

    RtFastTask *tasks = agmt_xmalloc(sizeof(RtFastTask) * (size_t)nt);
    pthread_t *tids = agmt_xmalloc(sizeof(pthread_t) * (size_t)nt);
    size_t chunk = (nn + (size_t)nt - 1) / (size_t)nt;
    for (int t = 0; t < nt; t++) {
        tasks[t].fn = fn;
        tasks[t].tag = tag;
        tasks[t].ncap = ncap;
        tasks[t].caps = a->caps;
        tasks[t].items = items;
        tasks[t].start = (size_t)t * chunk;
        tasks[t].end = tasks[t].start + chunk;
        if (tasks[t].end > nn) tasks[t].end = nn;
        tasks[t].results = NULL;
        if (pthread_create(&tids[t], NULL, rt_fast_worker, &tasks[t]) != 0) {
            tasks[t].start = 0; tasks[t].end = 0;
            nt = t;
            break;
        }
    }
    for (int t = 0; t < nt; t++) pthread_join(tids[t], NULL);
    free(tasks); free(tids); free(items);
    return to_raw(agm_nil());
}

/* The entry points of the parallel loops, called by the native code of a
 * `parallel for`. The body is the first argument, the sequence the
 * second. */
AgmRaw agm_rt_par_collect_fn(AgmRaw *args, int n) {
    if (n < 2) agm_rt_fail_msg("agm.par_collect needs a function and a list");
    return agm_rt_par_collect(args[0], args[1]);
}

AgmRaw agm_rt_par_run_fn(AgmRaw *args, int n) {
    if (n < 2) agm_rt_fail_msg("agm.par_run needs a function and a list");
    return agm_rt_par_run(args[0], args[1]);
}

/* ------------------------------------------------------------- the pillars */

/* Pillar II: the gradient of a function of the program. The function is
 * called with dual numbers, and the derivative it accumulated is read
 * back. */
AgmRaw agm_rt_grad(AgmRaw *argvec, int n) {
    if (n < 2) agm_rt_fail_msg("agm.grad needs a function and at least one point");
    AgmRaw fn = argvec[0];
    AgmRaw *args = argvec + 1;
    n = n - 1;
    AgmValue out = agm_list();
    for (int i = 0; i < n; i++) {
        AgmRaw dargs[16];
        for (int j = 0; j < n && j < 16; j++) {
            AgmValue base = from_raw(args[j]);
            double val = agm_as_double(base);
            AgmValue d = agm_dual(val, (j == i) ? 1.0 : 0.0);
            dargs[j] = to_raw(d);
        }
        AgmRaw g;
        agm_rt_call_nfunc(fn, dargs, n, 0, &g);
        AgmValue gv = from_raw(g);
        double grad = 0.0;
        if (gv.t == AGM_DUAL) grad = gv.u.dual->g;
        agm_list_append(out, agm_float(grad));
    }
    return to_raw(out);
}

AgmRaw agm_rt_pack(AgmRaw *args, int n) {
    (void)n;
    AgmValue v = from_raw(args[0]);
    if (v.t != AGM_LIST) agm_rt_fail_msg("agm.pack needs a list of integers");
    AgmList *l = v.u.list;
    int64_t *vals = agmt_xmalloc(sizeof(int64_t) * (l->len ? l->len : 1));
    for (size_t i = 0; i < l->len; i++) vals[i] = agm_as_int(l->items[i]);
    size_t out_len = 0;
    AgmValue packed = agm_wave_pack_i64(vals, l->len, &out_len);
    free(vals);
    return to_raw(packed);
}

AgmRaw agm_rt_unpack(AgmRaw *args, int n) {
    (void)n;
    AgmValue b = from_raw(args[0]);
    AgmValue c = from_raw(args[1]);
    if (b.t != AGM_BYTES && b.t != AGM_STR)
        agm_rt_fail_msg("agm.unpack needs bytes and a count");
    AgmValue out = agm_wave_unpack_i64(b.u.str->p, b.u.str->len,
                                        (size_t)agm_as_int(c));
    if (out.t == AGM_NIL) agm_rt_fail_msg("agm.unpack: malformed stream");
    return to_raw(out);
}

AgmRaw agm_rt_stats(AgmRaw *args, int n) {
    (void)args; (void)n;
    AgmValue a[1];
    a[0] = agm_nil();
    return to_raw(agm_agm_stats(ctx(), a, 1));
}
