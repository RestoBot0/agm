/* AGMtMC standard modules: math, time, rand and the `agm` pillar module. */
#include "agmtmc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------- math */

static bool num_arg(AgmCtx *ctx, AgmValue *args, int n, double *out) {
    if (n < 1) {
        agmt_error(ctx, 0, "math function needs an argument");
        return false;
    }
    *out = agm_as_double(args[0]);
    return true;
}

/* Returns a float, or a dual when the argument carries an adjoint
 * (Pillar II: the backward fiber is lifted through the same operation). */
static AgmValue math_result(AgmValue arg, double value, double deriv) {
    if (arg.t == AGM_DUAL) {
        return agm_dual(value, deriv * arg.u.dual->g);
    }
    return agm_float(value);
}

AgmValue agm_math_sin(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    return math_result(args[0], sin(x), cos(x));
}

AgmValue agm_math_cos(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    return math_result(args[0], cos(x), -sin(x));
}

AgmValue agm_math_tan(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    double c = cos(x);
    if (c == 0.0) { agmt_error(ctx, 0, "tan of an undefined value"); return agm_nil(); }
    return math_result(args[0], sin(x) / c, 1.0 / (c * c));
}

AgmValue agm_math_sqrt(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    if (x < 0) { agmt_error(ctx, 0, "sqrt of a negative number"); return agm_nil(); }
    return math_result(args[0], sqrt(x), 0.5 / sqrt(x));
}

AgmValue agm_math_exp(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    return math_result(args[0], exp(x), exp(x));
}

AgmValue agm_math_log(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    if (x <= 0) { agmt_error(ctx, 0, "log of a non-positive number"); return agm_nil(); }
    return math_result(args[0], log(x), 1.0 / x);
}

AgmValue agm_math_pow(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 2) { agmt_error(ctx, 0, "pow needs two arguments"); return agm_nil(); }
    AgmValue r;
    if (!agm_pow(args[0], args[1], &r)) {
        agmt_error(ctx, 0, "pow failed");
        return agm_nil();
    }
    return r;
}

AgmValue agm_math_floor(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    if (args[0].t == AGM_DUAL) return agm_dual(floor(x), 0.0);
    return agm_int((int64_t)floor(x));
}

AgmValue agm_math_ceil(AgmCtx *ctx, AgmValue *args, int n) {
    double x;
    if (!num_arg(ctx, args, n, &x)) return agm_nil();
    if (args[0].t == AGM_DUAL) return agm_dual(ceil(x), 0.0);
    return agm_int((int64_t)ceil(x));
}

AgmValue agm_math_pi(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)args; (void)n;
    return agm_float(3.14159265358979323846);
}

AgmValue agm_math_e(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)args; (void)n;
    return agm_float(2.71828182845904523536);
}

/* ------------------------------------------------------------------- time */

AgmValue agm_time_now(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)args; (void)n;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return agm_float((double)ts.tv_sec + (double)ts.tv_nsec * 1e-9);
}

AgmValue agm_time_clock(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)args; (void)n;
    return agm_float(agmt_now_seconds());
}

/* ------------------------------------------------------------------- rand */

static uint64_t rand_state = 0x853c49e6748fea9bULL;

AgmValue agm_rand_seed(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx;
    if (n < 1) return agm_nil();
    rand_state = (uint64_t)agm_as_int(args[0]) * 6364136223846793005ULL + 1442695040888963407ULL;
    if (rand_state == 0) rand_state = 0x9e3779b97f4a7c15ULL;
    return agm_nil();
}

AgmValue agm_rand_next(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)args; (void)n;
    rand_state ^= rand_state >> 12;
    rand_state ^= rand_state << 25;
    rand_state ^= rand_state >> 27;
    uint64_t x = rand_state * 0x2545F4914F6CDD1DULL;
    return agm_int((int64_t)(x >> 33));
}

AgmValue agm_rand_uniform(AgmCtx *ctx, AgmValue *args, int n) {
    (void)ctx; (void)args; (void)n;
    rand_state ^= rand_state >> 12;
    rand_state ^= rand_state << 25;
    rand_state ^= rand_state >> 27;
    uint64_t x = rand_state * 0x2545F4914F6CDD1DULL;
    return agm_float((double)(x >> 11) / 9007199254740992.0);
}

/* -------------------------------------------------------------------- agm */

/* Pillar II: reverse-mode automatic differentiation. */
AgmValue agm_agm_grad(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 2) {
        agmt_error(ctx, 0, "agm.grad needs a function and at least one point");
        return agm_nil();
    }
    AgmValue fn = args[0];
    int m = n - 1;
    AgmValue out = agm_list();
    for (int i = 0; i < m; i++) {
        AgmValue dargs[16];
        for (int j = 0; j < m && j < 16; j++) {
            double v = agm_as_double(args[1 + j]);
            dargs[j] = agm_dual(v, (j == i) ? 1.0 : 0.0);
        }
        int ok = 0;
        AgmValue g = agm_grad_call(ctx, fn, dargs, m, &ok);
        if (!ok) return agm_nil();
        double grad = 0.0;
        if (g.t == AGM_DUAL) grad = g.u.dual->g;
        else if (g.t == AGM_FLOAT || g.t == AGM_INT) grad = 0.0;
        agm_release(g);
        agm_list_append(out, agm_float(grad));
        for (int j = 0; j < m && j < 16; j++) agm_release(dargs[j]);
    }
    return out;
}

/* Pillar IV: wavelet + range coder over a list of integers. */
AgmValue agm_agm_pack(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 1 || args[0].t != AGM_LIST) {
        agmt_error(ctx, 0, "agm.pack needs a list of integers");
        return agm_nil();
    }
    AgmList *l = args[0].u.list;
    int64_t *vals = agmt_xmalloc(sizeof(int64_t) * (l->len ? l->len : 1));
    for (size_t i = 0; i < l->len; i++) vals[i] = agm_as_int(l->items[i]);
    size_t out_len = 0;
    AgmValue packed = agm_wave_pack_i64(vals, l->len, &out_len);
    free(vals);
    return packed;
}

AgmValue agm_agm_unpack(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 2 || args[0].t != AGM_BYTES || args[1].t != AGM_INT) {
        agmt_error(ctx, 0, "agm.unpack needs bytes and a count");
        return agm_nil();
    }
    AgmValue out = agm_wave_unpack_i64(args[0].u.str->p, args[0].u.str->len,
                                        (size_t)agm_as_int(args[1]));
    if (out.t == AGM_NIL) {
        agmt_error(ctx, 0, "agm.unpack: malformed stream");
        return agm_nil();
    }
    return out;
}

/* Puts a key into a dictionary. The dictionary keeps its own reference to
 * the key and to the value, so the caller gives up its own. */
static void dict_put(AgmValue d, const char *key, AgmValue val) {
    AgmValue k = agm_str(key);
    agm_dict_set(d, k, val);
    agm_release(k);
    agm_release(val);
}

AgmValue agm_agm_stats(AgmCtx *ctx, AgmValue *args, int n) {
    (void)args; (void)n;
    AgmValue d = agm_dict();
    dict_put(d, "instructions",
             agm_int((int64_t)(atomic_load(&ctx->instr_count) + agmt_vm_instr_count())));
    dict_put(d, "calls",
             agm_int((int64_t)(atomic_load(&ctx->call_count) + agmt_vm_call_count())));
    dict_put(d, "seconds", agm_float(ctx->wall_seconds));
    dict_put(d, "contracts", agm_bool(ctx->check_contract));
    /* Pillar III: what the policy learner decided so far. */
    dict_put(d, "tier", agm_int(ctx->strategy));
    dict_put(d, "tier_name",
             agm_str(ctx->strategy == AGMT_TIER_SPECIALISED ? "specialised" : "generic"));
    dict_put(d, "policy_measurements", agm_int(ctx->policy_ticks));
    dict_put(d, "specialised_functions", agm_int(ctx->tier_specialised));
    dict_put(d, "generic_cost", agm_float(ctx->policy_cost[AGMT_TIER_GENERIC]));
    dict_put(d, "specialised_cost", agm_float(ctx->policy_cost[AGMT_TIER_SPECIALISED]));
    return d;
}

/* ------------------------------------------------------- the redirect */

/* The string an argument holds, when it holds one. */
static const char *str_arg(AgmCtx *ctx, AgmValue v, size_t *len) {
    if (v.t != AGM_STR && v.t != AGM_BYTES) {
        agmt_error(ctx, 0, "a string was expected");
        return NULL;
    }
    *len = v.u.str->len;
    return v.u.str->p;
}

/* agm.module(name): builds an empty AGM module. A library uses it to
 * assemble the AGM implementations of the foreign calls it makes. */
AgmValue agm_module_new_fn(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 1) {
        agmt_error(ctx, 0, "agm.module needs a name");
        return agm_nil();
    }
    size_t len;
    const char *name = str_arg(ctx, args[0], &len);
    if (!name) return agm_nil();
    AgmModule *m = agmt_module_new(name);
    return agmt_module_value(m);
}

/* agm.module_add(module, name, fn): adds an AGM function to a module
 * built by agm.module. The function is an AGM `def`, so the member runs
 * as AGM when the module is called. */
AgmValue agm_module_add_fn(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 3 || args[0].t != AGM_MODULE) {
        agmt_error(ctx, 0, "agm.module_add needs a module, a name and a function");
        return agm_nil();
    }
    size_t len;
    const char *name = str_arg(ctx, args[1], &len);
    if (!name) return agm_nil();
    if (args[2].t != AGM_FUNC && args[2].t != AGM_NFUNC) {
        agmt_error(ctx, 0, "agm.module_add needs an AGM function");
        return agm_nil();
    }
    agmt_module_add_func(args[0].u.mod, name, args[2]);
    return args[0];
}

/* agm.redirect(foreign, module): registers an AGM module as the
 * implementation of a foreign module name. After this, an `import` of
 * that name resolves to the AGM module, so the library's call to its
 * compiled backend runs as AGM instead. */
AgmValue agm_redirect_fn(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 2 || args[0].t != AGM_STR || args[1].t != AGM_MODULE) {
        agmt_error(ctx, 0, "agm.redirect needs a foreign name and a module");
        return agm_nil();
    }
    agmt_redirect_module(args[0].u.str->p, args[1].u.mod);
    return agm_bool(true);
}
