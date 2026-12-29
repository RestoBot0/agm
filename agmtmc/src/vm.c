/* AGMtMC virtual machine: stack based bytecode interpreter.
 *
 * The VM is the "interpreted" tier of AGMtMC: it starts instantly, supports
 * the full dynamic language, and is where the Four Mathematical Pillars meet
 * the program (contracts are checked here, dual numbers are produced here,
 * and the tiering policy measures call counts here).
 *
 * Scoping
 * -------
 *  - Globals live in a slot table owned by the Module.
 *  - Locals live in a frame; a local that is captured by a nested function
 *    is promoted to a heap cell so that every closure shares one value.
 *  - Closures carry an environment of cells.
 */
#include "agmtmc.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VM_MAX_DEPTH 400

typedef struct {
    int cont_pc;
    int break_pc;
} LoopRec;

/* Shared between a parent VM and any nested VM it spawns. */
typedef struct {
    AgmValue *vals;
    char *assigned;   /* 1 once the slot holds a value */
    int n, cap;
    Module *owner;    /* the module the slots belong to */
} Globals;

typedef struct {
    Func *fn;
    AgmValue *locals;    /* slots for non-captured locals */
    AgmCell **cells;     /* slots for captured locals */
    AgmCell **upvals;    /* closure environment */
    int nupvals;
    AgmValue *bind;      /* contract bindings */
    int nbind;
    int pc;
    int stack_base;
    int loop_base;
} VmFrame;

typedef struct {
    Module *mod;
    AgmCtx *ctx;
    Globals *globals;
    AgmValue *stack;
    int sp, csp;
    VmFrame *frames;
    int nframes, cframes;
    LoopRec *loops;
    int nloops, cloops;
    /* Pillar III: the measurement window. The policy learner sees one
     * measurement per window and picks the tier for the next one. */
    uint32_t countdown;      /* instructions left in the current window */
    uint64_t win_instr;
    uint64_t win_calls;
    uint64_t win_backjumps;
    uint64_t win_globals;
    uint64_t win_arith;
    double win_start;
    /* The counters of this machine. They are per thread, so that a
     * parallel loop does not fight over one shared cache line; the
     * machine adds them to the context when it is finished. */
    uint64_t instr_count;
    uint64_t call_count;
} Vm;

/* How many instructions one measurement window lasts. */
#define POLICY_WINDOW 200000u

/* The VM that the current thread is running. A `parallel for` loop gives
 * every worker its own machine, so the pointer has to be thread local. */
static _Thread_local Vm *tls_vm;

void agmt_error(AgmCtx *ctx, int line, const char *fmt, ...) {
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    /* Several workers of a parallel loop can fail at the same time, so
     * the first failure wins and the others are dropped. */
    pthread_mutex_lock(&ctx->err_lock);
    if (!ctx->error) {
        if (line > 0) {
            char tmp[460];
            snprintf(tmp, sizeof(tmp), "line %d: %s", line, buf);
            ctx->error = agmt_xstrdup(tmp);
        } else {
            ctx->error = agmt_xstrdup(buf);
        }
        ctx->error_line = line;
    }
    pthread_mutex_unlock(&ctx->err_lock);
}

/* ------------------------------------------------------------ stack helpers */

static void vpush(Vm *vm, AgmValue v) {
    if (vm->sp == vm->csp) {
        vm->csp = vm->csp ? vm->csp * 2 : 256;
        vm->stack = agmt_xrealloc(vm->stack, sizeof(AgmValue) * (size_t)vm->csp);
    }
    vm->stack[vm->sp++] = v;
}

static AgmValue vpop(Vm *vm) {
    if (vm->sp <= 0) return agm_nil();
    return vm->stack[--vm->sp];
}

static AgmValue vpeek(Vm *vm, int back) {
    int i = vm->sp - 1 - back;
    if (i < 0) return agm_nil();
    return vm->stack[i];
}

/* ----------------------------------------------------------------- globals */

static void globals_ensure(Globals *g, int n) {
    if (n <= g->cap) return;
    g->cap = n < 16 ? 16 : n * 2;
    g->vals = agmt_xrealloc(g->vals, sizeof(AgmValue) * (size_t)g->cap);
    g->assigned = agmt_xrealloc(g->assigned, (size_t)g->cap);
    for (int i = g->n; i < g->cap; i++) {
        g->vals[i] = agm_nil();
        g->assigned[i] = 0;
    }
    g->n = g->cap;
}

/* The name of a global slot, for the diagnostics. */
static const char *global_name(Module *mod, int slot) {
    if (!mod || slot < 0 || slot >= mod->nglobals) return "?";
    int pool = mod->gslots[slot];
    if (pool < 0 || pool >= mod->nnames) return "?";
    return mod->names[pool];
}

/* ------------------------------------------------------------------ modules */

struct AgmModule {
    char *name;
    AgmNativeEntry *entries;
    int n, cap;
};

AgmModule *agmt_module_new(const char *name) {
    AgmModule *m = agmt_xmalloc(sizeof(AgmModule));
    m->name = agmt_xstrdup(name);
    return m;
}

void agmt_module_free(AgmModule *m) {
    if (!m) return;
    for (int i = 0; i < m->n; i++) {
        free((char *)m->entries[i].name);
        if (m->entries[i].is_const) agm_release(m->entries[i].value);
        else if (m->entries[i].fn == NULL &&
                 (m->entries[i].value.t == AGM_FUNC || m->entries[i].value.t == AGM_NFUNC))
            agm_release(m->entries[i].value);
    }
    free(m->entries);
    free(m->name);
    free(m);
}

void agmt_module_add_func(AgmModule *m, const char *name, AgmValue fnval) {
    if (fnval.t != AGM_FUNC && fnval.t != AGM_NFUNC) return;
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 16;
        m->entries = agmt_xrealloc(m->entries, sizeof(AgmNativeEntry) * (size_t)m->cap);
    }
    m->entries[m->n].name = agmt_xstrdup(name);
    m->entries[m->n].fn = NULL;
    m->entries[m->n].is_const = false;
    m->entries[m->n].value = fnval;
    agm_retain(fnval);
    m->n++;
}

void agmt_module_add(AgmModule *m, const char *name, AgmNativeFn fn) {
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 16;
        m->entries = agmt_xrealloc(m->entries, sizeof(AgmNativeEntry) * (size_t)m->cap);
    }
    m->entries[m->n].name = agmt_xstrdup(name);
    m->entries[m->n].fn = fn;
    m->entries[m->n].is_const = false;
    memset(&m->entries[m->n].value, 0, sizeof(AgmValue));
    m->n++;
}

void agmt_module_add_const(AgmModule *m, const char *name, AgmValue value) {
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 16;
        m->entries = agmt_xrealloc(m->entries, sizeof(AgmNativeEntry) * (size_t)m->cap);
    }
    m->entries[m->n].name = agmt_xstrdup(name);
    m->entries[m->n].fn = NULL;
    m->entries[m->n].is_const = true;
    m->entries[m->n].value = value;
    agm_retain(value);
    m->n++;
}

AgmValue agmt_module_value(AgmModule *m) {
    AgmValue v;
    memset(&v, 0, sizeof(v));
    v.t = AGM_MODULE;
    v.u.mod = m;
    return v;
}

/* --------------------------------------------------------------- iterators */

static AgmValue iter_new_seq(AgmValue seq) {
    AgmIter *it = agmt_xmalloc(sizeof(AgmIter));
    memset(it, 0, sizeof(*it));
    it->kind = 0;
    it->seq = seq;
    agm_retain(seq);
    it->rc = 1;
    AgmValue v;
    memset(&v, 0, sizeof(v));
    v.t = AGM_ITER;
    v.u.iter = it;
    return v;
}

static AgmValue iter_new_range(int64_t start, int64_t stop, int64_t step) {
    AgmIter *it = agmt_xmalloc(sizeof(AgmIter));
    memset(it, 0, sizeof(*it));
    it->kind = 1;
    it->cur = start;
    it->stop = stop;
    it->step = step;
    it->rc = 1;
    AgmValue v;
    memset(&v, 0, sizeof(v));
    v.t = AGM_ITER;
    v.u.iter = it;
    return v;
}

static bool iter_next(AgmValue iv, AgmValue *out) {
    AgmIter *it = iv.u.iter;
    if (it->kind == 1) {
        if (it->step > 0 ? it->cur >= it->stop : it->cur <= it->stop) return false;
        *out = agm_int(it->cur);
        it->cur += it->step;
        return true;
    }
    if (it->seq.t == AGM_STR || it->seq.t == AGM_BYTES) {
        if (it->index >= it->seq.u.str->len) return false;
        *out = agm_strn(it->seq.u.str->p + it->index, 1);
        it->index++;
        return true;
    }
    if (it->seq.t == AGM_LIST) {
        if (it->index >= it->seq.u.list->len) return false;
        *out = it->seq.u.list->items[it->index++];
        agm_retain(*out);
        return true;
    }
    if (it->seq.t == AGM_TUPLE) {
        if (it->index >= it->seq.u.tuple->len) return false;
        *out = it->seq.u.tuple->items[it->index++];
        agm_retain(*out);
        return true;
    }
    if (it->seq.t == AGM_DICT) {
        AgmValue keys = agm_dict_keys(it->seq);
        if (it->index >= keys.u.list->len) { agm_release(keys); return false; }
        *out = keys.u.list->items[it->index++];
        agm_retain(*out);
        agm_release(keys);
        return true;
    }
    return false;
}

/* --------------------------------------------------------------- builtins */

static const AgmBuiltinEntry BUILTINS[] = {
    {"print", agm_builtin_print},
    {"len", agm_builtin_len},
    {"range", agm_builtin_range},
    {"int", agm_builtin_int},
    {"float", agm_builtin_float},
    {"str", agm_builtin_str},
    {"bool", agm_builtin_bool},
    {"abs", agm_builtin_abs},
    {"min", agm_builtin_min},
    {"max", agm_builtin_max},
    {"sum", agm_builtin_sum},
    {"sorted", agm_builtin_sorted},
    {"type", agm_builtin_type},
    {"isinstance", agm_builtin_isinstance},
    {"repr", agm_builtin_repr},
};

const AgmBuiltinEntry *agmt_builtin_table(int *count) {
    if (count) *count = (int)(sizeof(BUILTINS) / sizeof(BUILTINS[0]));
    return BUILTINS;
}

int agmt_builtin_index(const char *name) {
    for (int i = 0; i < (int)(sizeof(BUILTINS) / sizeof(BUILTINS[0])); i++)
        if (strcmp(BUILTINS[i].name, name) == 0) return i;
    return -1;
}

AgmValue agm_builtin_print(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    for (int i = 0; i < n; i++) {
        if (i) fputc(' ', stdout);
        char *s = agm_format(args[i]);
        fputs(s, stdout);
        free(s);
    }
    fputc('\n', stdout);
    return agm_nil();
}

AgmValue agm_builtin_len(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_int(0);
    switch (args[0].t) {
        case AGM_STR: case AGM_BYTES: return agm_int((int64_t)args[0].u.str->len);
        case AGM_LIST: return agm_int((int64_t)args[0].u.list->len);
        case AGM_TUPLE: return agm_int((int64_t)args[0].u.tuple->len);
        case AGM_DICT: return agm_int(agm_dict_len(args[0]));
        default: return agm_int(0);
    }
}

AgmValue agm_builtin_range(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    int64_t start = 0, stop = 0, step = 1;
    if (n == 1) stop = agm_as_int(args[0]);
    else if (n >= 2) { start = agm_as_int(args[0]); stop = agm_as_int(args[1]); }
    if (n >= 3) {
        step = agm_as_int(args[2]);
        if (step == 0) step = 1;
    }
    return iter_new_range(start, stop, step);
}

AgmValue agm_builtin_int(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_int(0);
    switch (args[0].t) {
        case AGM_STR: {
            char *end = NULL;
            long long v = strtoll(args[0].u.str->p, &end, 10);
            if (end == args[0].u.str->p) return agm_int(0);
            return agm_int((int64_t)v);
        }
        case AGM_FLOAT: return agm_int((int64_t)args[0].u.f);
        case AGM_BOOL: return agm_int(args[0].u.i);
        default: return agm_int(agm_as_int(args[0]));
    }
}

AgmValue agm_builtin_float(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_float(0.0);
    if (args[0].t == AGM_STR) return agm_float(strtod(args[0].u.str->p, NULL));
    return agm_float(agm_as_double(args[0]));
}

AgmValue agm_builtin_str(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_str("");
    char *s = agm_format(args[0]);
    AgmValue v = agm_str(s);
    free(s);
    return v;
}

AgmValue agm_builtin_bool(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_bool(false);
    return agm_bool(agm_truthy(args[0]));
}

AgmValue agm_builtin_abs(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_int(0);
    if (args[0].t == AGM_INT) {
        int64_t v = args[0].u.i;
        if (v == INT64_MIN) { agmt_error(ctx, 0, "integer overflow in 'abs'"); return agm_nil(); }
        return agm_int(v < 0 ? -v : v);
    }
    return agm_float(fabs(agm_as_double(args[0])));
}

/* `min` and `max` take either several values or a single list of values. */
static bool extremum(AgmValue *args, int n, bool want_max, AgmValue *out) {
    AgmValue best;
    bool have = false;
    if (n == 1 && args[0].t == AGM_LIST) {
        AgmList *l = args[0].u.list;
        for (size_t i = 0; i < l->len; i++) {
            if (!have) { best = l->items[i]; have = true; continue; }
            int c = 0;
            agm_compare(l->items[i], best, &c);
            if (want_max ? (c > 0) : (c < 0)) best = l->items[i];
        }
        if (!have) return false;
        *out = best;
        return true;
    }
    if (n < 1) return false;
    best = args[0];
    have = true;
    for (int i = 1; i < n; i++) {
        int c = 0;
        agm_compare(args[i], best, &c);
        if (want_max ? (c > 0) : (c < 0)) best = args[i];
    }
    *out = best;
    return true;
}

AgmValue agm_builtin_min(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    AgmValue out;
    if (!extremum(args, n, false, &out)) return agm_nil();
    return out;
}

AgmValue agm_builtin_max(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    AgmValue out;
    if (!extremum(args, n, true, &out)) return agm_nil();
    return out;
}

AgmValue agm_builtin_sum(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_int(0);
    AgmValue acc = agm_int(0);
    if (args[0].t == AGM_LIST) {
        AgmList *l = args[0].u.list;
        for (size_t i = 0; i < l->len; i++) {
            AgmValue r;
            if (!agm_add(acc, l->items[i], &r)) { agm_release(acc); return agm_nil(); }
            agm_release(acc);
            acc = r;
        }
        return acc;
    }
    for (int i = 0; i < n; i++) {
        AgmValue r;
        if (!agm_add(acc, args[i], &r)) { agm_release(acc); return agm_nil(); }
        agm_release(acc);
        acc = r;
    }
    return acc;
}

static int cmp_values_qsort(const void *a, const void *b) {
    const AgmValue *x = (const AgmValue *)a;
    const AgmValue *y = (const AgmValue *)b;
    int c = 0;
    agm_compare(*x, *y, &c);
    return c;
}

AgmValue agm_builtin_sorted(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1 || args[0].t != AGM_LIST) return agm_list();
    AgmValue out = agm_list();
    AgmList *l = args[0].u.list;
    for (size_t i = 0; i < l->len; i++) agm_list_append(out, l->items[i]);
    if (out.u.list->len > 1)
        qsort(out.u.list->items, out.u.list->len, sizeof(AgmValue), cmp_values_qsort);
    return out;
}

AgmValue agm_builtin_type(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_str("NoneType");
    return agm_str(agm_typename(args[0]));
}

AgmValue agm_builtin_isinstance(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 2 || args[1].t != AGM_STR) return agm_bool(false);
    const char *want = args[1].u.str->p;
    return agm_bool(strcmp(want, agm_typename(args[0])) == 0);
}

AgmValue agm_builtin_repr(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_str("None");
    char *s = agm_repr(args[0]);
    AgmValue v = agm_str(s);
    free(s);
    return v;
}

/* ------------------------------------------------------- builtin methods */

static AgmValue m_list_append(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n >= 2) agm_list_append(args[0], args[1]);
    return agm_nil();
}

static AgmValue m_list_pop(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    AgmList *l = args[0].u.list;
    if (l->len == 0) { agmt_error(ctx, 0, "pop from empty list"); return agm_nil(); }
    int64_t i = (n >= 2) ? agm_as_int(args[1]) : (int64_t)l->len - 1;
    if (i < 0) i += l->len;
    if (i < 0 || i >= (int64_t)l->len) { agmt_error(ctx, 0, "pop index out of range"); return agm_nil(); }
    AgmValue v = l->items[i];
    memmove(&l->items[i], &l->items[i + 1], sizeof(AgmValue) * (size_t)(l->len - (size_t)i - 1));
    l->len--;
    agm_retain(v);
    return v;
}

static AgmValue m_list_insert(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 3) return agm_nil();
    AgmList *l = args[0].u.list;
    int64_t i = agm_as_int(args[1]);
    if (i < 0) i += l->len;
    if (i < 0) i = 0;
    if (i > (int64_t)l->len) i = (int64_t)l->len;
    agm_list_append(args[0], args[2]);
    memmove(&l->items[i + 1], &l->items[i], sizeof(AgmValue) * (size_t)(l->len - (size_t)i - 1));
    l->items[i] = args[2];
    return agm_nil();
}

static AgmValue m_list_sort(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    AgmList *l = args[0].u.list;
    if (l->len > 1) qsort(l->items, l->len, sizeof(AgmValue), cmp_values_qsort);
    return agm_nil();
}

static AgmValue m_list_index(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    AgmList *l = args[0].u.list;
    for (size_t i = 0; i < l->len; i++)
        if (n >= 2 && agm_equals(l->items[i], args[1])) return agm_int((int64_t)i);
    return agm_int(-1);
}

static AgmValue m_list_count(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    AgmList *l = args[0].u.list;
    int64_t c = 0;
    for (size_t i = 0; i < l->len; i++)
        if (n >= 2 && agm_equals(l->items[i], args[1])) c++;
    return agm_int(c);
}

static AgmValue m_list_extend(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 2 || args[1].t != AGM_LIST) return agm_nil();
    AgmList *l = args[1].u.list;
    for (size_t i = 0; i < l->len; i++) agm_list_append(args[0], l->items[i]);
    return agm_nil();
}

static AgmValue m_list_reverse(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    AgmList *l = args[0].u.list;
    for (size_t i = 0; i < l->len / 2; i++) {
        AgmValue t = l->items[i];
        l->items[i] = l->items[l->len - 1 - i];
        l->items[l->len - 1 - i] = t;
    }
    return agm_nil();
}

static AgmValue m_str_upper(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    AgmStr *s = args[0].u.str;
    char *p = agmt_xmalloc(s->len + 1);
    for (size_t i = 0; i < s->len; i++) {
        char c = s->p[i];
        p[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    p[s->len] = 0;
    return agm_str_take(p, s->len);
}

static AgmValue m_str_lower(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    AgmStr *s = args[0].u.str;
    char *p = agmt_xmalloc(s->len + 1);
    for (size_t i = 0; i < s->len; i++) {
        char c = s->p[i];
        p[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    p[s->len] = 0;
    return agm_str_take(p, s->len);
}

static AgmValue m_str_strip(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    AgmStr *s = args[0].u.str;
    size_t a = 0, b = s->len;
    while (a < b && (s->p[a] == ' ' || s->p[a] == '\t' || s->p[a] == '\n' || s->p[a] == '\r')) a++;
    while (b > a && (s->p[b - 1] == ' ' || s->p[b - 1] == '\t' || s->p[b - 1] == '\n' || s->p[b - 1] == '\r')) b--;
    return agm_strn(s->p + a, b - a);
}

static AgmValue m_str_split(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    AgmStr *s = args[0].u.str;
    const char *sep = " ";
    size_t seplen = 1;
    if (n >= 2 && args[1].t == AGM_STR) { sep = args[1].u.str->p; seplen = args[1].u.str->len; }
    AgmValue out = agm_list();
    if (seplen == 0) {
        for (size_t i = 0; i < s->len; i++) agm_list_append(out, agm_strn(s->p + i, 1));
        return out;
    }
    size_t start = 0;
    for (size_t i = 0; i + seplen <= s->len;) {
        if (memcmp(s->p + i, sep, seplen) == 0) {
            agm_list_append(out, agm_strn(s->p + start, i - start));
            i += seplen;
            start = i;
        } else {
            i++;
        }
    }
    agm_list_append(out, agm_strn(s->p + start, s->len - start));
    return out;
}

static AgmValue m_str_join(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 2 || args[1].t != AGM_LIST) return agm_str("");
    AgmStr *sep = args[0].u.str;
    size_t total = 0;
    AgmList *l = args[1].u.list;
    for (size_t i = 0; i < l->len; i++) {
        if (l->items[i].t != AGM_STR) continue;
        total += l->items[i].u.str->len + (i ? sep->len : 0);
    }
    char *buf = agmt_xmalloc(total + 1);
    size_t k = 0;
    int first = 1;
    for (size_t i = 0; i < l->len; i++) {
        if (l->items[i].t != AGM_STR) continue;
        if (!first && sep->len) { memcpy(buf + k, sep->p, sep->len); k += sep->len; }
        first = 0;
        memcpy(buf + k, l->items[i].u.str->p, l->items[i].u.str->len);
        k += l->items[i].u.str->len;
    }
    buf[k] = 0;
    return agm_str_take(buf, k);
}

static AgmValue m_str_startswith(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 2 || args[1].t != AGM_STR) return agm_bool(false);
    AgmStr *s = args[0].u.str, *p = args[1].u.str;
    if (p->len > s->len) return agm_bool(false);
    return agm_bool(memcmp(s->p, p->p, p->len) == 0);
}

static AgmValue m_str_endswith(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 2 || args[1].t != AGM_STR) return agm_bool(false);
    AgmStr *s = args[0].u.str, *p = args[1].u.str;
    if (p->len > s->len) return agm_bool(false);
    return agm_bool(memcmp(s->p + s->len - p->len, p->p, p->len) == 0);
}

static AgmValue m_str_replace(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 3 || args[1].t != AGM_STR || args[2].t != AGM_STR) return args[0];
    AgmStr *s = args[0].u.str, *from = args[1].u.str, *to = args[2].u.str;
    if (from->len == 0) return args[0];
    size_t cap = s->len + 16, k = 0;
    char *buf = agmt_xmalloc(cap);
    for (size_t i = 0; i < s->len;) {
        if (i + from->len <= s->len && memcmp(s->p + i, from->p, from->len) == 0) {
            while (k + to->len + 1 >= cap) { cap *= 2; buf = agmt_xrealloc(buf, cap); }
            memcpy(buf + k, to->p, to->len);
            k += to->len;
            i += from->len;
        } else {
            if (k + 2 >= cap) { cap *= 2; buf = agmt_xrealloc(buf, cap); }
            buf[k++] = s->p[i++];
        }
    }
    buf[k] = 0;
    return agm_str_take(buf, k);
}

static AgmValue m_str_find(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 2 || args[1].t != AGM_STR) return agm_int(-1);
    AgmStr *s = args[0].u.str, *needle = args[1].u.str;
    if (needle->len == 0) return agm_int(0);
    for (size_t i = 0; i + needle->len <= s->len; i++) {
        if (memcmp(s->p + i, needle->p, needle->len) == 0) return agm_int((int64_t)i);
    }
    return agm_int(-1);
}

static AgmValue m_dict_get(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 2) return agm_nil();
    AgmValue out;
    if (agm_dict_get(args[0], args[1], &out)) return out;
    return n >= 3 ? args[2] : agm_nil();
}

static AgmValue m_dict_keys(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    return agm_dict_keys(args[0]);
}

static AgmValue m_dict_values(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    return agm_dict_values(args[0]);
}

static AgmValue m_dict_items(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)n;
    AgmValue out = agm_list();
    AgmValue keys = agm_dict_keys(args[0]);
    AgmValue vals = agm_dict_values(args[0]);
    for (size_t i = 0; i < keys.u.list->len; i++) {
        AgmValue pair = agm_tuple();
        pair.u.tuple->items = agmt_xmalloc(sizeof(AgmValue) * 2);
        pair.u.tuple->items[0] = keys.u.list->items[i];
        pair.u.tuple->items[1] = vals.u.list->items[i];
        agm_retain(pair.u.tuple->items[0]);
        agm_retain(pair.u.tuple->items[1]);
        pair.u.tuple->len = 2;
        agm_list_append(out, pair);
    }
    agm_release(keys);
    agm_release(vals);
    return out;
}

/* ---------------------------------------------------------- module tables */

static AgmModule *build_math_module(void) {
    AgmModule *m = agmt_module_new("math");
    agmt_module_add(m, "sin", agm_math_sin);
    agmt_module_add(m, "cos", agm_math_cos);
    agmt_module_add(m, "tan", agm_math_tan);
    agmt_module_add(m, "sqrt", agm_math_sqrt);
    agmt_module_add(m, "exp", agm_math_exp);
    agmt_module_add(m, "log", agm_math_log);
    agmt_module_add(m, "pow", agm_math_pow);
    agmt_module_add(m, "floor", agm_math_floor);
    agmt_module_add(m, "ceil", agm_math_ceil);
    agmt_module_add_const(m, "pi", agm_float(3.14159265358979323846));
    agmt_module_add_const(m, "e", agm_float(2.71828182845904523536));
    agmt_module_add_const(m, "tau", agm_float(6.28318530717958647692));
    return m;
}

static AgmModule *build_time_module(void) {
    AgmModule *m = agmt_module_new("time");
    agmt_module_add(m, "now", agm_time_now);
    agmt_module_add(m, "clock", agm_time_clock);
    return m;
}

static AgmModule *build_rand_module(void) {
    AgmModule *m = agmt_module_new("rand");
    agmt_module_add(m, "seed", agm_rand_seed);
    agmt_module_add(m, "next", agm_rand_next);
    agmt_module_add(m, "uniform", agm_rand_uniform);
    return m;
}

static AgmModule *build_agm_module(void) {
    AgmModule *m = agmt_module_new("agm");
    agmt_module_add(m, "grad", agm_agm_grad);
    agmt_module_add(m, "pack", agm_agm_pack);
    agmt_module_add(m, "unpack", agm_agm_unpack);
    agmt_module_add(m, "stats", agm_agm_stats);
    /* the foreign-call redirect surface */
    agmt_module_add(m, "module", agm_module_new_fn);
    agmt_module_add(m, "module_add", agm_module_add_fn);
    agmt_module_add(m, "redirect", agm_redirect_fn);
    return m;
}

/* The builtin modules are built once and shared by every import. */
static AgmModule *g_builtin_modules[4];
static const char *g_builtin_names[4] = {"math", "time", "rand", "agm"};

/* The foreign-call redirect registry. A foreign module name -- the name
 * a library imports for its compiled acceleration backend -- maps to the
 * AGM module that implements it. An `import` of a registered name
 * resolves to the AGM module, so the call runs as AGM. */
static AgmModule **g_redirects = NULL;
static const char **g_redirect_names = NULL;
static int g_nredirects = 0, g_credirects = 0;

void agmt_redirect_module(const char *foreign, AgmModule *m) {
    if (!foreign || !m) return;
    for (int i = 0; i < g_nredirects; i++) {
        if (strcmp(g_redirect_names[i], foreign) == 0) {
            g_redirects[i] = m;
            return;
        }
    }
    if (g_nredirects == g_credirects) {
        g_credirects = g_credirects ? g_credirects * 2 : 8;
        g_redirects = agmt_xrealloc(g_redirects, sizeof(AgmModule *) * (size_t)g_credirects);
        g_redirect_names = agmt_xrealloc(g_redirect_names, sizeof(char *) * (size_t)g_credirects);
    }
    g_redirect_names[g_nredirects] = agmt_xstrdup(foreign);
    g_redirects[g_nredirects] = m;
    g_nredirects++;
}

AgmModule *agmt_builtin_module(const char *name) {
    if (!name) return NULL;
    /* A redirected foreign module wins: the library's import of its
     * acceleration backend resolves to the AGM implementation. */
    for (int i = 0; i < g_nredirects; i++) {
        if (strcmp(g_redirect_names[i], name) == 0) return g_redirects[i];
    }
    for (int i = 0; i < 4; i++) {
        if (strcmp(name, g_builtin_names[i]) != 0) continue;
        if (!g_builtin_modules[i]) {
            switch (i) {
                case 0: g_builtin_modules[i] = build_math_module(); break;
                case 1: g_builtin_modules[i] = build_time_module(); break;
                case 2: g_builtin_modules[i] = build_rand_module(); break;
                case 3: g_builtin_modules[i] = build_agm_module(); break;
            }
        }
        return g_builtin_modules[i];
    }
    return NULL;
}

/* Frees the builtin modules. It runs when the program is over. */
void agmt_builtin_cleanup(void) {
    for (int i = 0; i < 4; i++) {
        if (!g_builtin_modules[i]) continue;
        agmt_module_free(g_builtin_modules[i]);
        g_builtin_modules[i] = NULL;
    }
}

/* --------------------------------------------------- attribute and index */

bool agmt_get_attr(AgmCtx *ctx, AgmValue obj, const char *name, AgmValue *out) {
    if (obj.t == AGM_MODULE) {
        for (int i = 0; i < obj.u.mod->n; i++) {
            if (strcmp(obj.u.mod->entries[i].name, name) == 0) {
                if (obj.u.mod->entries[i].is_const) {
                    *out = obj.u.mod->entries[i].value;
                    agm_retain(*out);
                    return true;
                }
                if (obj.u.mod->entries[i].fn == NULL) {
                    /* an AGM-implemented member: the value is the AGM
                     * function itself, so the call runs as AGM */
                    *out = obj.u.mod->entries[i].value;
                    agm_retain(*out);
                    return true;
                }
                memset(out, 0, sizeof(*out));
                out->t = AGM_NATIVE;
                out->u.native = obj.u.mod->entries[i].fn;
                return true;
            }
        }
        agmt_error(ctx, 0, "module '%s' has no member '%s'", obj.u.mod->name, name);
        return false;
    }
    if (obj.t == AGM_LIST) {
        if (strcmp(name, "append") == 0) { *out = agm_method(m_list_append, obj); return true; }
        if (strcmp(name, "pop") == 0) { *out = agm_method(m_list_pop, obj); return true; }
        if (strcmp(name, "insert") == 0) { *out = agm_method(m_list_insert, obj); return true; }
        if (strcmp(name, "sort") == 0) { *out = agm_method(m_list_sort, obj); return true; }
        if (strcmp(name, "index") == 0) { *out = agm_method(m_list_index, obj); return true; }
        if (strcmp(name, "count") == 0) { *out = agm_method(m_list_count, obj); return true; }
        if (strcmp(name, "extend") == 0) { *out = agm_method(m_list_extend, obj); return true; }
        if (strcmp(name, "reverse") == 0) { *out = agm_method(m_list_reverse, obj); return true; }
    } else if (obj.t == AGM_STR || obj.t == AGM_BYTES) {
        if (strcmp(name, "upper") == 0) { *out = agm_method(m_str_upper, obj); return true; }
        if (strcmp(name, "lower") == 0) { *out = agm_method(m_str_lower, obj); return true; }
        if (strcmp(name, "strip") == 0) { *out = agm_method(m_str_strip, obj); return true; }
        if (strcmp(name, "split") == 0) { *out = agm_method(m_str_split, obj); return true; }
        if (strcmp(name, "join") == 0) { *out = agm_method(m_str_join, obj); return true; }
        if (strcmp(name, "startswith") == 0) { *out = agm_method(m_str_startswith, obj); return true; }
        if (strcmp(name, "endswith") == 0) { *out = agm_method(m_str_endswith, obj); return true; }
        if (strcmp(name, "replace") == 0) { *out = agm_method(m_str_replace, obj); return true; }
        if (strcmp(name, "find") == 0) { *out = agm_method(m_str_find, obj); return true; }
    } else if (obj.t == AGM_DICT) {
        if (strcmp(name, "get") == 0) { *out = agm_method(m_dict_get, obj); return true; }
        if (strcmp(name, "keys") == 0) { *out = agm_method(m_dict_keys, obj); return true; }
        if (strcmp(name, "values") == 0) { *out = agm_method(m_dict_values, obj); return true; }
        if (strcmp(name, "items") == 0) { *out = agm_method(m_dict_items, obj); return true; }
    }
    agmt_error(ctx, 0, "'%s' object has no attribute '%s'", agm_typename(obj), name);
    return false;
}

bool agmt_set_attr(AgmCtx *ctx, AgmValue obj, const char *name, AgmValue val) {
    (void)val;
    agmt_error(ctx, 0, "cannot set attribute '%s' on a %s", name, agm_typename(obj));
    return false;
}

/* The methods of the containers, by their number.
 *
 * The native code knows the kind of the object a method belongs to and
 * the name of the method, so it can call the method without looking
 * the name up and without making the method. The numbers here are the
 * numbers the native code uses; the two lists must agree. */
enum {
    AGMT_M_LIST_APPEND = 0, AGMT_M_LIST_POP, AGMT_M_LIST_INSERT,
    AGMT_M_LIST_SORT, AGMT_M_LIST_INDEX, AGMT_M_LIST_COUNT,
    AGMT_M_LIST_EXTEND, AGMT_M_LIST_REVERSE,
    AGMT_M_STR_UPPER = 16, AGMT_M_STR_LOWER, AGMT_M_STR_STRIP,
    AGMT_M_STR_SPLIT, AGMT_M_STR_JOIN, AGMT_M_STR_STARTSWITH,
    AGMT_M_STR_ENDSWITH, AGMT_M_STR_REPLACE, AGMT_M_STR_FIND,
    AGMT_M_DICT_GET = 32, AGMT_M_DICT_KEYS, AGMT_M_DICT_VALUES,
    AGMT_M_DICT_ITEMS
};

/* The number of a method of a container, by its name. The answer is -1
 * when the container has no such method. */
int agmt_method_id(const char *kind, const char *name) {
    if (strcmp(kind, "list") == 0) {
        if (strcmp(name, "append") == 0) return AGMT_M_LIST_APPEND;
        if (strcmp(name, "pop") == 0) return AGMT_M_LIST_POP;
        if (strcmp(name, "insert") == 0) return AGMT_M_LIST_INSERT;
        if (strcmp(name, "sort") == 0) return AGMT_M_LIST_SORT;
        if (strcmp(name, "index") == 0) return AGMT_M_LIST_INDEX;
        if (strcmp(name, "count") == 0) return AGMT_M_LIST_COUNT;
        if (strcmp(name, "extend") == 0) return AGMT_M_LIST_EXTEND;
        if (strcmp(name, "reverse") == 0) return AGMT_M_LIST_REVERSE;
        return -1;
    }
    if (strcmp(kind, "str") == 0) {
        if (strcmp(name, "upper") == 0) return AGMT_M_STR_UPPER;
        if (strcmp(name, "lower") == 0) return AGMT_M_STR_LOWER;
        if (strcmp(name, "strip") == 0) return AGMT_M_STR_STRIP;
        if (strcmp(name, "split") == 0) return AGMT_M_STR_SPLIT;
        if (strcmp(name, "join") == 0) return AGMT_M_STR_JOIN;
        if (strcmp(name, "startswith") == 0) return AGMT_M_STR_STARTSWITH;
        if (strcmp(name, "endswith") == 0) return AGMT_M_STR_ENDSWITH;
        if (strcmp(name, "replace") == 0) return AGMT_M_STR_REPLACE;
        if (strcmp(name, "find") == 0) return AGMT_M_STR_FIND;
        return -1;
    }
    if (strcmp(kind, "dict") == 0) {
        if (strcmp(name, "get") == 0) return AGMT_M_DICT_GET;
        if (strcmp(name, "keys") == 0) return AGMT_M_DICT_KEYS;
        if (strcmp(name, "values") == 0) return AGMT_M_DICT_VALUES;
        if (strcmp(name, "items") == 0) return AGMT_M_DICT_ITEMS;
        return -1;
    }
    return -1;
}

/* Calls a method of a container by its number. The receiver comes
 * first, the way the interpreter gives it to the method. */
AgmValue agmt_call_method(AgmCtx *ctx, AgmValue recv, int id,
                           AgmValue *args, int n) {
    /* The receiver comes first in the array the method receives. */
    AgmValue small[8];
    AgmValue *buf = small;
    AgmValue *heap = NULL;
    if (n + 1 > (int)(sizeof(small) / sizeof(small[0]))) {
        heap = agmt_xmalloc(sizeof(AgmValue) * (size_t)(n + 1));
        buf = heap;
    }
    buf[0] = recv;
    for (int i = 0; i < n; i++) buf[i + 1] = args[i];
    AgmValue out;
    switch (id) {
        case AGMT_M_LIST_APPEND: out = m_list_append(ctx, buf, n + 1); break;
        case AGMT_M_LIST_POP: out = m_list_pop(ctx, buf, n + 1); break;
        case AGMT_M_LIST_INSERT: out = m_list_insert(ctx, buf, n + 1); break;
        case AGMT_M_LIST_SORT: out = m_list_sort(ctx, buf, n + 1); break;
        case AGMT_M_LIST_INDEX: out = m_list_index(ctx, buf, n + 1); break;
        case AGMT_M_LIST_COUNT: out = m_list_count(ctx, buf, n + 1); break;
        case AGMT_M_LIST_EXTEND: out = m_list_extend(ctx, buf, n + 1); break;
        case AGMT_M_LIST_REVERSE: out = m_list_reverse(ctx, buf, n + 1); break;
        case AGMT_M_STR_UPPER: out = m_str_upper(ctx, buf, n + 1); break;
        case AGMT_M_STR_LOWER: out = m_str_lower(ctx, buf, n + 1); break;
        case AGMT_M_STR_STRIP: out = m_str_strip(ctx, buf, n + 1); break;
        case AGMT_M_STR_SPLIT: out = m_str_split(ctx, buf, n + 1); break;
        case AGMT_M_STR_JOIN: out = m_str_join(ctx, buf, n + 1); break;
        case AGMT_M_STR_STARTSWITH: out = m_str_startswith(ctx, buf, n + 1); break;
        case AGMT_M_STR_ENDSWITH: out = m_str_endswith(ctx, buf, n + 1); break;
        case AGMT_M_STR_REPLACE: out = m_str_replace(ctx, buf, n + 1); break;
        case AGMT_M_STR_FIND: out = m_str_find(ctx, buf, n + 1); break;
        case AGMT_M_DICT_GET: out = m_dict_get(ctx, buf, n + 1); break;
        case AGMT_M_DICT_KEYS: out = m_dict_keys(ctx, buf, n + 1); break;
        case AGMT_M_DICT_VALUES: out = m_dict_values(ctx, buf, n + 1); break;
        case AGMT_M_DICT_ITEMS: out = m_dict_items(ctx, buf, n + 1); break;
        default:
            if (heap) free(heap);
            agmt_error(ctx, 0, "the object has no such method");
            return agm_nil();
    }
    if (heap) free(heap);
    return out;
}

bool agmt_index(AgmCtx *ctx, AgmValue obj, AgmValue idx, AgmValue *out) {
    switch (obj.t) {
        case AGM_LIST: {
            AgmList *l = obj.u.list;
            int64_t i = agm_as_int(idx);
            if (i < 0) i += l->len;
            if (i < 0 || i >= (int64_t)l->len) {
                agmt_error(ctx, 0, "list index out of range");
                return false;
            }
            *out = l->items[i];
            agm_retain(*out);
            return true;
        }
        case AGM_TUPLE: {
            AgmTuple *t = obj.u.tuple;
            int64_t i = agm_as_int(idx);
            if (i < 0) i += t->len;
            if (i < 0 || i >= (int64_t)t->len) {
                agmt_error(ctx, 0, "tuple index out of range");
                return false;
            }
            *out = t->items[i];
            agm_retain(*out);
            return true;
        }
        case AGM_STR: case AGM_BYTES: {
            AgmStr *s = obj.u.str;
            int64_t i = agm_as_int(idx);
            if (i < 0) i += s->len;
            if (i < 0 || i >= (int64_t)s->len) {
                agmt_error(ctx, 0, "string index out of range");
                return false;
            }
            *out = agm_strn(s->p + i, 1);
            return true;
        }
        case AGM_DICT: {
            AgmValue v;
            if (agm_dict_get(obj, idx, &v)) { *out = v; agm_retain(v); return true; }
            agmt_error(ctx, 0, "key not found");
            return false;
        }
        default:
            agmt_error(ctx, 0, "'%s' is not indexable", agm_typename(obj));
            return false;
    }
}

bool agmt_set_index(AgmCtx *ctx, AgmValue obj, AgmValue idx, AgmValue val) {
    switch (obj.t) {
        case AGM_LIST:
            agm_list_set(obj, agm_as_int(idx), val);
            return true;
        case AGM_DICT:
            agm_dict_set(obj, idx, val);
            return true;
        default:
            agmt_error(ctx, 0, "'%s' does not support item assignment", agm_typename(obj));
            return false;
    }
}

/* The number of instructions the machine of this thread has executed. A
 * program that asks for its statistics while it is still running sees
 * the count of the machine that is running it. */
uint64_t agmt_vm_instr_count(void) {
    return tls_vm ? tls_vm->instr_count : 0;
}

uint64_t agmt_vm_call_count(void) {
    return tls_vm ? tls_vm->call_count : 0;
}

/* -------------------------------------------------------------- execution */

/* Picks the instruction stream a call runs on. The specialised stream is
 * only used when the policy learner prefers it, and it is read atomically
 * because another thread may specialise the function while this one is
 * running it. */
static Instr *pick_stream(AgmCtx *ctx, Func *fn) {
    if (atomic_load(&ctx->strategy) == AGMT_TIER_SPECIALISED) {
        Instr *spec = atomic_load_explicit(&fn->code_spec, memory_order_acquire);
        if (spec) return spec;
    }
    return fn->code;
}

static int vm_run(Vm *vm, AgmValue fnval, AgmValue *args, int nargs, AgmValue *result);

static bool value_in(AgmValue container, AgmValue item) {
    switch (container.t) {
        case AGM_LIST:
            for (size_t i = 0; i < container.u.list->len; i++)
                if (agm_equals(container.u.list->items[i], item)) return true;
            return false;
        case AGM_TUPLE:
            for (size_t i = 0; i < container.u.tuple->len; i++)
                if (agm_equals(container.u.tuple->items[i], item)) return true;
            return false;
        case AGM_STR: case AGM_BYTES: {
            AgmStr *s = container.u.str;
            AgmStr *needle = item.t == AGM_STR ? item.u.str : NULL;
            if (!needle || needle->len == 0 || needle->len > s->len) return false;
            for (size_t i = 0; i + needle->len <= s->len; i++)
                if (memcmp(s->p + i, needle->p, needle->len) == 0) return true;
            return false;
        }
        case AGM_DICT: return agm_dict_has(container, item);
        default: return false;
    }
}

/* Wraps a bare function template in a closure value with no environment.
 * Used for the synthetic bodies of `parallel for` loops. */
static AgmValue closure_of(Func *f) {
    AgmValue v;
    memset(&v, 0, sizeof(v));
    v.t = AGM_FUNC;
    v.u.func = agmt_xmalloc(sizeof(AgmFunc));
    memset(v.u.func, 0, sizeof(AgmFunc));
    v.u.func->fn = f;
    v.u.func->name = agmt_xstrdup(f->name ? f->name : "");
    v.u.func->rc = 1;
    return v;
}

/* --------------------------------------------------------- parallel loops */

typedef struct {
    Vm *parent;
    Func *body;
    AgmValue *items;
    AgmValue *results;   /* one slot per iteration, written in place */
    size_t start, end;
} ParTask;

static void *par_worker(void *p) {
    ParTask *t = p;
    Vm child = *t->parent;
    child.stack = NULL; child.sp = 0; child.csp = 0;
    child.frames = NULL; child.nframes = 0; child.cframes = 0;
    child.loops = NULL; child.nloops = 0; child.cloops = 0;
    /* The counters of the worker are its own; they are added to the
     * context when the worker is finished. */
    child.instr_count = 0;
    child.call_count = 0;
    AgmValue body = closure_of(t->body);
    for (size_t i = t->start; i < t->end; i++) {
        AgmValue args[1];
        args[0] = t->items[i];
        /* The item belongs to the sequence, so the worker takes a
         * reference of its own before handing it to the machine. */
        agm_retain(args[0]);
        AgmValue res;
        vm_run(&child, body, args, 1, &res);
        agm_release(args[0]);
        /* Every iteration writes to its own slot, so the workers never
         * share a slot and never need a lock. */
        t->results[i] = res;
    }
    atomic_fetch_add(&t->parent->ctx->instr_count, child.instr_count);
    atomic_fetch_add(&t->parent->ctx->call_count, child.call_count);
    agm_release(body);
    free(child.stack);
    free(child.frames);
    free(child.loops);
    return NULL;
}

/* Runs the body of a `parallel for` loop once per item and collects the
 * value of each iteration into a list. */
static bool vm_par_for(Vm *vm, Func *body, AgmValue items, AgmValue *out_list) {
    size_t n = items.u.list->len;
    AgmValue results = agm_list();
    if (out_list) *out_list = results;
    if (n == 0) return true;

    AgmValue *slots = agmt_xmalloc(sizeof(AgmValue) * n);
    for (size_t i = 0; i < n; i++) {
        memset(&slots[i], 0, sizeof(AgmValue));
        slots[i].t = AGM_NIL;
    }

    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int nthreads = (int)(cpus > 0 ? cpus : 1);
    if (nthreads > 8) nthreads = 8;
    if ((size_t)nthreads > n) nthreads = (int)n;
    if (nthreads <= 1) {
        Vm child = *vm;
        child.stack = NULL; child.sp = 0; child.csp = 0;
        child.frames = NULL; child.nframes = 0; child.cframes = 0;
        child.loops = NULL; child.nloops = 0; child.cloops = 0;
        child.instr_count = 0;
        child.call_count = 0;
        AgmValue bodyv = closure_of(body);
        for (size_t i = 0; i < n; i++) {
            AgmValue args[1];
            args[0] = items.u.list->items[i];
            agm_retain(args[0]);
            AgmValue res;
            vm_run(&child, bodyv, args, 1, &res);
            agm_release(args[0]);
            slots[i] = res;
        }
        atomic_fetch_add(&vm->ctx->instr_count, child.instr_count);
        atomic_fetch_add(&vm->ctx->call_count, child.call_count);
        agm_release(bodyv);
        free(child.stack); free(child.frames); free(child.loops);
    } else {
        pthread_t *threads = agmt_xmalloc(sizeof(pthread_t) * (size_t)nthreads);
        ParTask *tasks = agmt_xmalloc(sizeof(ParTask) * (size_t)nthreads);
        size_t chunk = (n + (size_t)nthreads - 1) / (size_t)nthreads;
        int started = 0;
        for (int i = 0; i < nthreads; i++) {
            size_t st = (size_t)i * chunk;
            size_t e = st + chunk;
            if (st > n) st = n;
            if (e > n) e = n;
            tasks[i].parent = vm;
            tasks[i].body = body;
            tasks[i].items = items.u.list->items;
            tasks[i].results = slots;
            tasks[i].start = st;
            tasks[i].end = e;
            if (pthread_create(&threads[i], NULL, par_worker, &tasks[i]) != 0) break;
            started++;
        }
        AgmValue bodyv = closure_of(body);
        for (int i = started; i < nthreads; i++) {
            ParTask *t = &tasks[i];
            for (size_t k = t->start; k < t->end; k++) {
                AgmValue args[1];
                args[0] = items.u.list->items[k];
                agm_retain(args[0]);
                AgmValue res;
                vm_run(vm, bodyv, args, 1, &res);
                agm_release(args[0]);
                slots[k] = res;
            }
        }
        for (int i = 0; i < started; i++) pthread_join(threads[i], NULL);
        agm_release(bodyv);
        free(threads);
        free(tasks);
    }

    for (size_t i = 0; i < n; i++) agm_list_append(results, slots[i]);
    for (size_t i = 0; i < n; i++) agm_release(slots[i]);
    free(slots);
    return vm->ctx->error == NULL;
}

/* ----------------------------------------------------------------- frames */

static void frame_dispose(VmFrame *f) {
    if (!f->fn) return;
    if (f->locals) {
        for (int i = 0; i < f->fn->nlocals; i++) agm_release(f->locals[i]);
        free(f->locals);
        f->locals = NULL;
    }
    if (f->cells) {
        for (int i = 0; i < f->fn->nlocals; i++) agmt_cell_release(f->cells[i]);
        free(f->cells);
        f->cells = NULL;
    }
    if (f->upvals) {
        for (int i = 0; i < f->fn->nupvals; i++) agmt_cell_release(f->upvals[i]);
        free(f->upvals);
        f->upvals = NULL;
    }
    if (f->bind) {
        for (int i = 0; i < f->nbind; i++) agm_release(f->bind[i]);
        free(f->bind);
        f->bind = NULL;
    }
}

/* Pillar III: close the current measurement window, feed the measurement to
 * the policy learner and move the module to the tier it picked. */
static void policy_tick(Vm *vm) {
    AgmCtx *ctx = vm->ctx;
    double cost = agmt_now_seconds() - vm->win_start;
    if (cost <= 0.0) cost = 1e-9;

    double n = (double)(vm->win_instr ? vm->win_instr : 1);
    double features[4];
    features[0] = (double)vm->win_calls / n;            /* call density  */
    features[1] = (double)vm->win_backjumps / n;        /* loop density */
    features[2] = (double)vm->win_globals / n;          /* global reads */
    features[3] = (double)vm->win_arith / n;            /* arithmetic   */

    /* The filter and the tier switch belong to the whole program, so a
     * worker of a parallel loop has to take the lock before it touches
     * them. */
    pthread_mutex_lock(&ctx->lock);
    agmt_tier_policy(ctx, cost, features);
    agmt_tier_apply(ctx, vm->mod);
    pthread_mutex_unlock(&ctx->lock);

    vm->win_instr = 0;
    vm->win_calls = 0;
    vm->win_backjumps = 0;
    vm->win_globals = 0;
    vm->win_arith = 0;
    vm->win_start = agmt_now_seconds();
}

/* The main dispatch loop.
 *
 * `fnval` is a function value, not a bare function: the closure's
 * environment (and its defaults) are installed into the first frame, so a
 * function called from C keeps its captured bindings. */
static int vm_run(Vm *vm, AgmValue fnval, AgmValue *args, int nargs, AgmValue *result) {
    AgmCtx *ctx = vm->ctx;
    Module *mod = vm->mod;
    Vm *saved_vm = tls_vm;
    tls_vm = vm;

    Func *entry = fnval.u.func->fn;
    AgmCell **entry_up = fnval.u.func->upvals;
    int entry_nup = fnval.u.func->nupvals;

    if (vm->nframes == vm->cframes) {
        vm->cframes = vm->cframes ? vm->cframes * 2 : 64;
        vm->frames = agmt_xrealloc(vm->frames, sizeof(VmFrame) * (size_t)vm->cframes);
    }
    int fidx = vm->nframes++;
    VmFrame *fr = &vm->frames[fidx];
    memset(fr, 0, sizeof(*fr));
    fr->fn = entry;
    int fcur = fidx;   /* index of the frame that is currently executing */
    fr->locals = agmt_xmalloc(sizeof(AgmValue) * (size_t)(entry->nlocals ? entry->nlocals : 1));
    for (int i = 0; i < entry->nlocals; i++) fr->locals[i] = agm_nil();
    fr->cells = agmt_xmalloc(sizeof(AgmCell *) * (size_t)(entry->nlocals ? entry->nlocals : 1));
    for (int i = 0; i < entry->nlocals; i++) {
        fr->cells[i] = (entry->captured && entry->captured[i]) ? agmt_cell_new() : NULL;
    }
    if (entry_nup > 0) {
        fr->upvals = agmt_xmalloc(sizeof(AgmCell *) * (size_t)entry_nup);
        fr->nupvals = entry_nup;
        for (int i = 0; i < entry_nup; i++) {
            fr->upvals[i] = (entry_up && i < entry_nup) ? entry_up[i] : NULL;
            agmt_cell_retain(fr->upvals[i]);
        }
    }
    for (int i = 0; i < nargs && i < entry->nparams; i++) {
        if (fr->cells[i]) {
            agm_release(fr->cells[i]->v);
            fr->cells[i]->v = args[i];
            agm_retain(args[i]);
        } else {
            fr->locals[i] = args[i];
            agm_retain(fr->locals[i]);
        }
    }
    fr->pc = 0;
    fr->stack_base = vm->sp;
    fr->loop_base = vm->nloops;

    Func *fn = entry;
    Instr *code = pick_stream(ctx, entry);
    AgmValue *locals = fr->locals;
    int pc = 0;
    int rc = 0;

    vm->countdown = POLICY_WINDOW;
    vm->win_start = agmt_now_seconds();

    for (;;) {
        /* Pillar III: one measurement window. The tick is cheap - a
         * decrement and a compare - and it is what lets the policy learner
         * decide which tier to run the next window in. */
        if (--vm->countdown == 0) {
            policy_tick(vm);
            vm->countdown = POLICY_WINDOW;
        }
        Instr *in = &code[pc];
        vm->win_instr++;
        vm->instr_count++;
        switch (in->op) {
            case OP_CONST: {
                AgmValue v = mod->consts[in->a];
                agm_retain(v);
                vpush(vm, v);
                pc++;
                break;
            }
            case OP_NIL: vpush(vm, agm_nil()); pc++; break;
            case OP_TRUE: vpush(vm, agm_bool(true)); pc++; break;
            case OP_FALSE: vpush(vm, agm_bool(false)); pc++; break;
            case OP_POP: { AgmValue v = vpop(vm); agm_release(v); pc++; break; }
            case OP_DUP: { AgmValue v = vpeek(vm, 0); agm_retain(v); vpush(vm, v); pc++; break; }

            case OP_LOAD_GLOBAL: {
                vm->win_globals++;
                globals_ensure(vm->globals, mod->nglobals);
                if (!vm->globals->assigned[in->a]) {
                    agmt_error(ctx, in->line, "name '%s' is not defined",
                               global_name(mod, in->a));
                    rc = -1; goto done;
                }
                AgmValue v = vm->globals->vals[in->a];
                agm_retain(v);
                vpush(vm, v);
                pc++;
                break;
            }
            case OP_LOAD_GLOBAL_DEFAULT: {
                globals_ensure(vm->globals, mod->nglobals);
                AgmValue v = vm->globals->assigned[in->a]
                                 ? vm->globals->vals[in->a] : agm_nil();
                agm_retain(v);
                vpush(vm, v);
                pc++;
                break;
            }
            case OP_STORE_GLOBAL: {
                globals_ensure(vm->globals, mod->nglobals);
                vm->globals->assigned[in->a] = 1;
                AgmValue v = vpop(vm);
                agm_release(vm->globals->vals[in->a]);
                vm->globals->vals[in->a] = v;
                pc++;
                break;
            }
            case OP_LOAD_LOCAL: {
                AgmValue v;
                if (fr->cells && fr->cells[in->a]) {
                    v = fr->cells[in->a]->v;
                } else {
                    v = locals[in->a];
                }
                agm_retain(v);
                vpush(vm, v);
                pc++;
                break;
            }
            case OP_STORE_LOCAL: {
                AgmValue v = vpop(vm);
                if (fr->cells && fr->cells[in->a]) {
                    agm_release(fr->cells[in->a]->v);
                    fr->cells[in->a]->v = v;
                } else {
                    agm_release(locals[in->a]);
                    locals[in->a] = v;
                }
                pc++;
                break;
            }
            case OP_LOAD_UPVAL: {
                AgmCell *c = fr->upvals ? fr->upvals[in->a] : NULL;
                AgmValue v = c ? c->v : agm_nil();
                agm_retain(v);
                vpush(vm, v);
                pc++;
                break;
            }
            case OP_STORE_UPVAL: {
                AgmCell *c = fr->upvals ? fr->upvals[in->a] : NULL;
                AgmValue v = vpop(vm);
                if (c) {
                    agm_release(c->v);
                    c->v = v;
                } else {
                    agm_release(v);
                }
                pc++;
                break;
            }

            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_FLOORDIV: case OP_MOD: case OP_POW: {
                vm->win_arith++;
                AgmValue b = vpop(vm), a = vpop(vm);
                AgmValue r;
                bool ok = true;
                switch (in->op) {
                    case OP_ADD: ok = agm_add(a, b, &r); break;
                    case OP_SUB: ok = agm_sub(a, b, &r); break;
                    case OP_MUL: ok = agm_mul(a, b, &r); break;
                    case OP_DIV: ok = agm_div(a, b, &r); break;
                    case OP_FLOORDIV: ok = agm_floordiv(a, b, &r); break;
                    case OP_MOD: ok = agm_mod(a, b, &r); break;
                    default: ok = agm_pow(a, b, &r); break;
                }
                agm_release(a);
                agm_release(b);
                if (!ok) { agmt_error(ctx, in->line, "arithmetic error"); rc = -1; goto done; }
                vpush(vm, r);
                pc++;
                break;
            }
            case OP_BIN_CONST: {
                /* The specialised tier: the right operand of the operation
                 * is a constant that was folded into the instruction. The
                 * stack discipline is the same as the generic pair it
                 * replaces. */
                AgmValue a = vpop(vm);
                AgmValue c = mod->consts[in->a];   /* borrowed from the pool */
                if (in->b >= 8) {
                    int cmp = 0;
                    agm_compare(a, c, &cmp);
                    bool res;
                    if (in->b == 12) res = agm_equals(a, c);
                    else if (in->b == 13) res = !agm_equals(a, c);
                    else res = (in->b == 8) ? cmp < 0 : (in->b == 9) ? cmp <= 0 :
                               (in->b == 10) ? cmp > 0 : cmp >= 0;
                    agm_release(a);
                    vpush(vm, agm_bool(res));
                    pc++;
                    break;
                }
                AgmValue r;
                bool ok = true;
                switch (in->b) {
                    case 0: ok = agm_add(a, c, &r); break;
                    case 1: ok = agm_sub(a, c, &r); break;
                    case 2: ok = agm_mul(a, c, &r); break;
                    case 3: ok = agm_div(a, c, &r); break;
                    case 4: ok = agm_floordiv(a, c, &r); break;
                    case 5: ok = agm_mod(a, c, &r); break;
                    case 7: ok = agm_pow(a, c, &r); break;
                    default: ok = false; break;
                }
                agm_release(a);
                if (!ok) { agmt_error(ctx, in->line, "arithmetic error"); rc = -1; goto done; }
                vpush(vm, r);
                pc++;
                break;
            }
            case OP_NEG: {
                AgmValue a = vpop(vm);
                AgmValue r;
                bool ok = agm_neg(a, &r);
                agm_release(a);
                if (!ok) { agmt_error(ctx, in->line, "arithmetic error"); rc = -1; goto done; }
                vpush(vm, r);
                pc++;
                break;
            }
            case OP_NOT: {
                AgmValue a = vpop(vm);
                vpush(vm, agm_bool(!agm_truthy(a)));
                agm_release(a);
                pc++;
                break;
            }
            case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
                AgmValue b = vpop(vm), a = vpop(vm);
                bool res;
                if (in->op == OP_EQ) res = agm_equals(a, b);
                else if (in->op == OP_NE) res = !agm_equals(a, b);
                else {
                    int c = 0;
                    agm_compare(a, b, &c);
                    res = (in->op == OP_LT) ? c < 0 : (in->op == OP_LE) ? c <= 0 :
                           (in->op == OP_GT) ? c > 0 : c >= 0;
                }
                agm_release(a);
                agm_release(b);
                vpush(vm, agm_bool(res));
                pc++;
                break;
            }
            case OP_IS: case OP_IS_NOT: {
                AgmValue b = vpop(vm), a = vpop(vm);
                bool same = agm_identical(a, b);
                agm_release(a);
                agm_release(b);
                vpush(vm, agm_bool(in->op == OP_IS ? same : !same));
                pc++;
                break;
            }
            case OP_IN: {
                /* The container is pushed first, so it comes off the stack
                 * first as well. */
                AgmValue container = vpop(vm), item = vpop(vm);
                bool res = value_in(container, item);
                agm_release(item);
                agm_release(container);
                vpush(vm, agm_bool(res));
                pc++;
                break;
            }
            case OP_JUMP: {
                if (in->a <= pc) vm->win_backjumps++;
                pc = in->a;
                break;
            }
            case OP_JUMP_IF_FALSE: {
                AgmValue c = vpop(vm);
                bool t = agm_truthy(c);
                agm_release(c);
                pc = t ? pc + 1 : in->a;
                break;
            }
            case OP_JUMP_IF_TRUE: {
                AgmValue c = vpop(vm);
                bool t = agm_truthy(c);
                agm_release(c);
                pc = t ? in->a : pc + 1;
                break;
            }
            case OP_LOOP_PUSH: {
                if (vm->nloops == vm->cloops) {
                    vm->cloops = vm->cloops ? vm->cloops * 2 : 32;
                    vm->loops = agmt_xrealloc(vm->loops, sizeof(LoopRec) * (size_t)vm->cloops);
                }
                vm->loops[vm->nloops].cont_pc = in->a;
                vm->loops[vm->nloops].break_pc = in->b;
                vm->nloops++;
                pc++;
                break;
            }
            case OP_LOOP_POP: if (vm->nloops > 0) vm->nloops--; pc++; break;
            case OP_BREAK: {
                if (vm->nloops <= fr->loop_base) { agmt_error(ctx, in->line, "break outside loop"); rc = -1; goto done; }
                vm->nloops--;
                pc = vm->loops[vm->nloops].break_pc;
                break;
            }
            case OP_CONTINUE: {
                if (vm->nloops <= fr->loop_base) { agmt_error(ctx, in->line, "continue outside loop"); rc = -1; goto done; }
                pc = vm->loops[vm->nloops - 1].cont_pc;
                break;
            }

            case OP_BUILD_LIST: {
                AgmValue l = agm_list();
                for (int i = 0; i < in->a; i++) {
                    AgmValue v = vpop(vm);
                    agm_list_append(l, v);
                    agm_release(v);
                }
                size_t n = l.u.list->len;
                for (size_t i = 0; i < n / 2; i++) {
                    AgmValue t = l.u.list->items[i];
                    l.u.list->items[i] = l.u.list->items[n - 1 - i];
                    l.u.list->items[n - 1 - i] = t;
                }
                vpush(vm, l);
                pc++;
                break;
            }
            case OP_BUILD_TUPLE: {
                AgmValue l = agm_list();
                for (int i = 0; i < in->a; i++) {
                    AgmValue v = vpop(vm);
                    agm_list_append(l, v);
                    agm_release(v);
                }
                size_t n = l.u.list->len;
                AgmValue tup = agm_tuple();
                tup.u.tuple->items = agmt_xmalloc(sizeof(AgmValue) * (n ? n : 1));
                for (size_t i = 0; i < n; i++) {
                    tup.u.tuple->items[i] = l.u.list->items[n - 1 - i];
                    agm_retain(tup.u.tuple->items[i]);
                }
                tup.u.tuple->len = n;
                agm_release(l);
                vpush(vm, tup);
                pc++;
                break;
            }
            case OP_BUILD_DICT: {
                AgmValue d = agm_dict();
                AgmValue *pair = agmt_xmalloc(sizeof(AgmValue) * 2 * (size_t)(in->a ? in->a : 1));
                for (int i = 0; i < in->a; i++) {
                    AgmValue val = vpop(vm);
                    AgmValue key = vpop(vm);
                    pair[2 * i] = key;
                    pair[2 * i + 1] = val;
                }
                for (int i = in->a - 1; i >= 0; i--) {
                    agm_dict_set(d, pair[2 * i], pair[2 * i + 1]);
                    agm_release(pair[2 * i]);
                    agm_release(pair[2 * i + 1]);
                }
                free(pair);
                vpush(vm, d);
                pc++;
                break;
            }
            case OP_INDEX: {
                AgmValue idx = vpop(vm), obj = vpop(vm);
                AgmValue r;
                if (!agmt_index(ctx, obj, idx, &r)) {
                    agm_release(obj); agm_release(idx);
                    rc = -1; goto done;
                }
                agm_release(obj);
                agm_release(idx);
                vpush(vm, r);
                pc++;
                break;
            }
            case OP_SET_INDEX: {
                AgmValue val = vpop(vm), idx = vpop(vm), obj = vpop(vm);
                if (!agmt_set_index(ctx, obj, idx, val)) {
                    agm_release(obj); agm_release(idx); agm_release(val);
                    rc = -1; goto done;
                }
                agm_release(obj); agm_release(idx); agm_release(val);
                pc++;
                break;
            }
            case OP_GET_ATTR: {
                AgmValue obj = vpop(vm);
                AgmValue r;
                if (!agmt_get_attr(ctx, obj, mod->names[in->a], &r)) {
                    agm_release(obj);
                    rc = -1; goto done;
                }
                agm_release(obj);
                vpush(vm, r);
                pc++;
                break;
            }
            case OP_SET_ATTR: {
                AgmValue val = vpop(vm), obj = vpop(vm);
                bool ok = agmt_set_attr(ctx, obj, mod->names[in->a], val);
                agm_release(obj); agm_release(val);
                if (!ok) { rc = -1; goto done; }
                pc++;
                break;
            }
            case OP_GET_ITER: {
                AgmValue obj = vpop(vm);
                AgmValue it;
                if (obj.t == AGM_ITER) it = obj;
                else if (obj.t == AGM_LIST || obj.t == AGM_TUPLE || obj.t == AGM_STR ||
                         obj.t == AGM_BYTES || obj.t == AGM_DICT) {
                    it = iter_new_seq(obj);
                    agm_release(obj);
                } else {
                    agmt_error(ctx, in->line, "'%s' is not iterable", agm_typename(obj));
                    agm_release(obj);
                    rc = -1; goto done;
                }
                vpush(vm, it);
                pc++;
                break;
            }
            case OP_FOR_ITER: {
                AgmValue it = vpeek(vm, 0);
                AgmValue item;
                if (!iter_next(it, &item)) {
                    agm_release(vpop(vm));
                    pc = in->a;
                } else {
                    vpush(vm, item);
                    pc++;
                }
                break;
            }
            case OP_PARFOR: {
                AgmValue seq = vpop(vm);
                AgmValue items;
                if (seq.t == AGM_ITER) {
                    items = agm_list();
                    AgmValue item;
                    while (iter_next(seq, &item)) agm_list_append(items, item);
                    agm_release(seq);
                } else if (seq.t == AGM_LIST) {
                    /* The stack hands its reference over to the loop. */
                    items = seq;
                } else {
                    agmt_error(ctx, in->line, "parallel for needs a sequence");
                    agm_release(seq);
                    rc = -1; goto done;
                }
                AgmValue results;
                bool ok = vm_par_for(vm, mod->funcs[in->a], items, &results);
                agm_release(items);
                if (!ok) {
                    agm_release(results);
                    rc = -1; goto done;
                }
                vpush(vm, results);
                pc++;
                break;
            }
            case OP_MAKE_FUNC: {
                Func *f = mod->funcs[in->a];
                AgmValue fv;
                memset(&fv, 0, sizeof(fv));
                fv.t = AGM_FUNC;
                fv.u.func = agmt_xmalloc(sizeof(AgmFunc));
                memset(fv.u.func, 0, sizeof(AgmFunc));
                fv.u.func->fn = f;
                fv.u.func->name = agmt_xstrdup(f->name ? f->name : "");
                fv.u.func->rc = 1;
                fv.u.func->nupvals = f->nupvals;
                fv.u.func->upvals = NULL;
                fv.u.func->defaults = NULL;
                fv.u.func->ndefaults = 0;
                if (f->nupvals > 0) {
                    fv.u.func->upvals = agmt_xmalloc(sizeof(AgmCell *) * (size_t)f->nupvals);
                    for (int i = 0; i < f->nupvals; i++) fv.u.func->upvals[i] = NULL;
                    for (int i = 0; i < f->nupvals; i++) {
                        AgmCell *c = NULL;
                        if (f->up_kind[i] == 0) {
                            /* a local of the enclosing function */
                            int slot = f->up_idx[i];
                            if (fr->cells && slot < fr->fn->nlocals) c = fr->cells[slot];
                        } else {
                            int ui = f->up_idx[i];
                            if (fr->upvals && ui < fr->fn->nupvals) c = fr->upvals[ui];
                        }
                        if (!c) c = agmt_cell_new();
                        else agmt_cell_retain(c);
                        fv.u.func->upvals[i] = c;
                    }
                }
                /* Default values were evaluated in the enclosing scope and
                 * pushed in parameter order. They belong to this closure, so
                 * two closures of the same `def` may differ. */
                int ndef = in->b;
                if (ndef > 0) {
                    fv.u.func->defaults = agmt_xmalloc(sizeof(AgmValue) * (size_t)ndef);
                    fv.u.func->ndefaults = ndef;
                    for (int i = 0; i < ndef; i++) fv.u.func->defaults[i] = agm_nil();
                    for (int i = ndef - 1; i >= 0; i--) fv.u.func->defaults[i] = vpop(vm);
                }
                vpush(vm, fv);
                pc++;
                break;
            }
            case OP_IMPORT: {
                const char *mname = mod->names[in->a];
                AgmModule *m = agmt_builtin_module(mname);
                if (!m) {
                    agmt_error(ctx, in->line, "unknown module '%s'", mname);
                    rc = -1; goto done;
                }
                vpush(vm, agmt_module_value(m));
                pc++;
                break;
            }
            case OP_ASSERT: {
                bool has_msg = in->a != 0;
                AgmValue msg = agm_nil();
                if (has_msg) msg = vpop(vm);
                AgmValue cond = vpop(vm);
                bool ok = agm_truthy(cond);
                agm_release(cond);
                if (!ok) {
                    char *text = has_msg ? agm_format(msg) : agmt_xstrdup("assertion failed");
                    agmt_error(ctx, in->line, "%s", text);
                    free(text);
                    if (has_msg) agm_release(msg);
                    rc = -1; goto done;
                }
                if (has_msg) agm_release(msg);
                pc++;
                break;
            }
            case OP_CALL: {
                int nargs = in->a;
                AgmValue *argbuf = NULL;
                if (nargs > 0) {
                    argbuf = agmt_xmalloc(sizeof(AgmValue) * (size_t)nargs);
                    for (int i = nargs - 1; i >= 0; i--) argbuf[i] = vpop(vm);
                }
                AgmValue callee = vpop(vm);
                if (callee.t == AGM_NATIVE) {
                    AgmNativeFn fnp = callee.u.native;
                    AgmValue r = fnp(ctx, argbuf, nargs);
                    for (int i = 0; i < nargs; i++) agm_release(argbuf[i]);
                    free(argbuf);
                    if (ctx->error) { rc = -1; goto done; }
                    vpush(vm, r);
                    pc++;
                    break;
                }
                if (callee.t == AGM_METHOD) {
                    AgmNativeFn fnp = callee.u.method->fn;
                    AgmValue recv = *callee.u.method->recv;
                    AgmValue *buf = agmt_xmalloc(sizeof(AgmValue) * (size_t)(nargs + 1));
                    buf[0] = recv;
                    for (int i = 0; i < nargs; i++) buf[i + 1] = argbuf[i];
                    AgmValue r = fnp(ctx, buf, nargs + 1);
                    for (int i = 0; i < nargs; i++) agm_release(argbuf[i]);
                    free(argbuf);
                    free(buf);
                    agm_release(callee);
                    if (ctx->error) { rc = -1; goto done; }
                    vpush(vm, r);
                    pc++;
                    break;
                }
                if (callee.t != AGM_FUNC) {
                    agmt_error(ctx, in->line, "cannot call a %s", agm_typename(callee));
                    for (int i = 0; i < nargs; i++) agm_release(argbuf[i]);
                    free(argbuf);
                    agm_release(callee);
                    rc = -1; goto done;
                }
                Func *callee_fn = callee.u.func->fn;
                AgmFunc *closure = callee.u.func;
                AgmCell **caller_up = closure->upvals;
                int caller_nup = closure->nupvals;
                /* The closure stays alive until the callee frame is fully
                 * installed: its environment and its defaults are read from
                 * it while the frame is being built. */

                if (vm->nframes >= VM_MAX_DEPTH) {
                    agmt_error(ctx, in->line, "maximum call depth exceeded");
                    for (int i = 0; i < nargs; i++) agm_release(argbuf[i]);
                    free(argbuf);
                    rc = -1; goto done;
                }
                if (vm->nframes == vm->cframes) {
                    vm->cframes = vm->cframes ? vm->cframes * 2 : 64;
                    vm->frames = agmt_xrealloc(vm->frames, sizeof(VmFrame) * (size_t)vm->cframes);
                }
                /* remember where the caller resumes */
                vm->frames[fcur].pc = pc + 1;
                int nidx = vm->nframes++;
                VmFrame *nf = &vm->frames[nidx];
                memset(nf, 0, sizeof(*nf));
                nf->fn = callee_fn;
                nf->locals = agmt_xmalloc(sizeof(AgmValue) * (size_t)(callee_fn->nlocals ? callee_fn->nlocals : 1));
                for (int i = 0; i < callee_fn->nlocals; i++) nf->locals[i] = agm_nil();
                nf->cells = agmt_xmalloc(sizeof(AgmCell *) * (size_t)(callee_fn->nlocals ? callee_fn->nlocals : 1));
                for (int i = 0; i < callee_fn->nlocals; i++)
                    nf->cells[i] = (callee_fn->captured && callee_fn->captured[i]) ? agmt_cell_new() : NULL;
                if (callee_fn->nupvals > 0) {
                    nf->upvals = agmt_xmalloc(sizeof(AgmCell *) * (size_t)callee_fn->nupvals);
                    nf->nupvals = callee_fn->nupvals;
                    for (int i = 0; i < callee_fn->nupvals; i++) {
                        nf->upvals[i] = (caller_up && i < caller_nup) ? caller_up[i] : NULL;
                        agmt_cell_retain(nf->upvals[i]);
                    }
                }
                nf->bind = NULL;
                nf->nbind = 0;
                for (int i = 0; i < callee_fn->nparams; i++) {
                    AgmValue v = agm_nil();
                    if (i < nargs) {
                        v = argbuf[i];
                    } else {
                        /* The default for parameter i lives in the closure. */
                        for (int d = 0; d < closure->ndefaults; d++) {
                            if (callee_fn->def_idx[d] == i) { v = closure->defaults[d]; break; }
                        }
                    }
                    agm_retain(v);
                    if (nf->cells && nf->cells[i]) {
                        /* A captured parameter lives in its cell, so the
                         * closure sees the value that was passed in. */
                        agm_release(nf->cells[i]->v);
                        nf->cells[i]->v = v;
                        nf->locals[i] = agm_nil();
                    } else {
                        nf->locals[i] = v;
                    }
                }
                nf->pc = 0;
                nf->stack_base = vm->sp;
                nf->loop_base = vm->nloops;

                /* Rattle-style contracts: bind the arguments for later checks */
                if (ctx->check_contract &&
                    (callee_fn->contract_requires || callee_fn->contract_ensures)) {
                    nf->bind = agmt_xmalloc(sizeof(AgmValue) * (size_t)(callee_fn->nparams + 1));
                    for (int i = 0; i < callee_fn->nparams; i++) {
                        nf->bind[i] = (i < nargs) ? argbuf[i] : nf->locals[i];
                        agm_retain(nf->bind[i]);
                    }
                    nf->nbind = callee_fn->nparams;
                    if (callee_fn->contract_requires) {
                        AgmValue ok;
                        if (!agmt_contract_eval(ctx, callee_fn->contract_requires, callee_fn,
                                                nf->bind, nf->nbind, nf->upvals, nf->nupvals,
                                                agm_nil(), false, &ok)) {
                            for (int i = 0; i < nargs; i++) agm_release(argbuf[i]);
                            free(argbuf);
                            agm_release(callee);
                            rc = -1; goto done;
                        }
                        bool truth = agm_truthy(ok);
                        agm_release(ok);
                        if (!truth) {
                            agmt_error(ctx, in->line, "contract violation: 'requires' failed");
                            for (int i = 0; i < nargs; i++) agm_release(argbuf[i]);
                            free(argbuf);
                            agm_release(callee);
                            rc = -1; goto done;
                        }
                    }
                }

                for (int i = 0; i < nargs; i++) agm_release(argbuf[i]);
                free(argbuf);
                agm_release(callee);
                fcur = nidx;
                fr = nf;
                fn = callee_fn;
                code = pick_stream(ctx, callee_fn);
                locals = nf->locals;
                pc = 0;
                atomic_fetch_add(&callee_fn->calls, 1);
                vm->call_count++;
                vm->win_calls++;
                break;
            }
            case OP_RETURN: {
                AgmValue v = vpop(vm);
                /* check the post-condition before unwinding */
                if (fr->nbind > 0 && fr->fn->contract_ensures && ctx->check_contract) {
                    AgmValue ok;
                    if (!agmt_contract_eval(ctx, fr->fn->contract_ensures, fr->fn, fr->bind,
                                            fr->nbind, fr->upvals, fr->nupvals, v, true, &ok)) {
                        agm_release(v);
                        rc = -1; goto done;
                    }
                    bool truth = agm_truthy(ok);
                    agm_release(ok);
                    if (!truth) {
                        agmt_error(ctx, in->line, "contract violation: 'ensures' failed");
                        agm_release(v);
                        rc = -1; goto done;
                    }
                }
                for (int i = vm->sp - 1; i >= fr->stack_base; i--) agm_release(vm->stack[i]);
                vm->sp = fr->stack_base;
                Func *ret_fn = fr->fn;
                frame_dispose(fr);
                vm->nloops = fr->loop_base;
                vm->nframes--;
                if (vm->nframes == 0) {
                    if (result) *result = v;
                    else agm_release(v);
                    tls_vm = saved_vm;
                    return rc;
                }
                fcur = vm->nframes - 1;
                fr = &vm->frames[fcur];
                fn = fr->fn;
                code = pick_stream(ctx, fn);
                locals = fr->locals;
                pc = fr->pc;
                (void)ret_fn;
                vpush(vm, v);
                break;
            }
            case OP_NOP:
            default:
                pc++;
                break;
        }
    }
done:
    tls_vm = saved_vm;
    return rc;
}

/* Call a script function from C (used by agm.grad and by the AOT runtime). */
int agmt_call_function(AgmCtx *ctx, AgmValue fnval, AgmValue *args, int nargs, AgmValue *out) {
    if (fnval.t != AGM_FUNC) {
        agmt_error(ctx, 0, "expected a function value");
        return -1;
    }
    Vm *parent = tls_vm;
    if (!parent) {
        agmt_error(ctx, 0, "no active VM");
        return -1;
    }
    Vm child = *parent;
    child.stack = NULL; child.sp = 0; child.csp = 0;
    child.frames = NULL; child.nframes = 0; child.cframes = 0;
    child.loops = NULL; child.nloops = 0; child.cloops = 0;
    child.instr_count = 0;
    child.call_count = 0;
    /* The closure keeps its environment: the child VM only gets fresh
     * stacks, never a fresh set of captured bindings. */
    int rc = vm_run(&child, fnval, args, nargs, out);
    /* The child machine counted its own instructions; they belong to the
     * machine that made the call. */
    parent->instr_count += child.instr_count;
    parent->call_count += child.call_count;
    free(child.stack);
    free(child.frames);
    free(child.loops);
    return rc;
}

/* --------------------------------------------------------------- entry API */

AgmCtx *agmt_ctx_new(void) {
    AgmCtx *ctx = agmt_xmalloc(sizeof(AgmCtx));
    memset(ctx, 0, sizeof(*ctx));
    ctx->check_arith = true;
    ctx->check_contract = true;
    ctx->rls = agmt_rls_new(6, 0.98);
    pthread_mutex_init(&ctx->lock, NULL);
    pthread_mutex_init(&ctx->err_lock, NULL);
    return ctx;
}

void agmt_ctx_free(AgmCtx *ctx) {
    if (!ctx) return;
    agmt_rls_free(ctx->rls);
    Globals *g = ctx->globals_table;
    if (g) {
        for (int i = 0; i < g->n; i++) agm_release(g->vals[i]);
        free(g->vals);
        free(g->assigned);
        free(g);
    }
    free(ctx->error);
    pthread_mutex_destroy(&ctx->lock);
    pthread_mutex_destroy(&ctx->err_lock);
    free(ctx);
}

int agmt_exec(AgmCtx *ctx, Module *mod) {
    return agmt_exec_value(ctx, mod, NULL);
}

int agmt_exec_value(AgmCtx *ctx, Module *mod, AgmValue *out) {
    Vm vm;
    memset(&vm, 0, sizeof(vm));
    vm.mod = mod;
    vm.ctx = ctx;

    /* The globals belong to the context, so that a session that runs
     * several programs in a row keeps the names it defined. A different
     * module means a different set of slots, so the table starts again. */
    Globals *g = ctx->globals_table;
    if (g && g->owner != mod) {
        for (int i = 0; i < g->n; i++) agm_release(g->vals[i]);
        free(g->vals);
        free(g->assigned);
        g = NULL;
    }
    if (!g) {
        g = agmt_xmalloc(sizeof(Globals));
        memset(g, 0, sizeof(*g));
        g->owner = mod;
        ctx->globals_table = g;
    }
    globals_ensure(g, mod->nglobals ? mod->nglobals : 1);
    vm.globals = g;

    /* Pre-populate the builtin names so that `print` works without import. */
    for (int i = 0; i < mod->nglobals; i++) {
        const char *name = mod->names[mod->gslots[i]];
        int bi = agmt_builtin_index(name);
        if (bi >= 0) {
            AgmValue v;
            memset(&v, 0, sizeof(v));
            v.t = AGM_NATIVE;
            v.u.native = agmt_builtin_table(NULL)[bi].fn;
            g->vals[i] = v;
            g->assigned[i] = 1;
        }
    }

    double t0 = agmt_now_seconds();
    AgmValue entry = closure_of(mod->funcs[mod->entry]);
    int rc = vm_run(&vm, entry, NULL, 0, out);
    agm_release(entry);
    atomic_fetch_add(&ctx->instr_count, vm.instr_count);
    atomic_fetch_add(&ctx->call_count, vm.call_count);
    ctx->wall_seconds = agmt_now_seconds() - t0;

    for (int i = vm.sp - 1; i >= 0; i--) agm_release(vm.stack[i]);
    free(vm.stack);
    for (int i = 0; i < vm.nframes; i++) frame_dispose(&vm.frames[i]);
    free(vm.frames);
    free(vm.loops);
    return rc;
}

int agmt_run_module(AgmCtx *ctx, Module *mod, const char *entry) {
    if (entry && entry[0] && !mod->entry_name) mod->entry_name = agmt_xstrdup(entry);
    return agmt_exec(ctx, mod);
}

/* ---------------------------------------------------------- module disposal */

void agmt_func_dispose(Func *f) {
    if (!f) return;
    for (int i = 0; i < f->nconsts; i++) agm_release(f->consts[i]);
    free(f->consts);
    for (int i = 0; i < f->nnames; i++) free(f->names[i]);
    free(f->names);
    free(f->def_idx);
    for (int i = 0; i < f->nparam_names; i++) free(f->param_names[i]);
    free(f->param_names);
    free(f->captured);
    free(f->up_kind);
    free(f->up_idx);
    if (f->up_names) {
        for (int i = 0; i < f->nupvals; i++) free(f->up_names[i]);
        free(f->up_names);
    }
    agmt_node_free(f->contract_requires);
    agmt_node_free(f->contract_ensures);
    free(f->contract_requires_src);
    free(f->contract_ensures_src);
    free(f->name);
    free(f->code);
    free(atomic_load(&f->code_spec));
    free(f);
}

void agmt_module_dispose(Module *m) {
    if (!m) return;
    for (int i = 0; i < m->nfuncs; i++) agmt_func_dispose(m->funcs[i]);
    free(m->funcs);
    for (int i = 0; i < m->nconsts; i++) agm_release(m->consts[i]);
    free(m->consts);
    for (int i = 0; i < m->nnames; i++) free(m->names[i]);
    free(m->names);
    free(m->gmap);
    free(m->gslots);
    free(m->entry_name);
    memset(m, 0, sizeof(*m));
}
