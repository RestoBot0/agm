/* AGMtMC contracts: Rattle-style `requires` / `ensures` evaluation.
 *
 * A contract is an ordinary expression written by the programmer. It is
 * evaluated against the bound arguments (and, for `ensures`, the returned
 * value under the name `ret`). The same evaluator is used by the interpreter
 * and by the ahead-of-time backend, so a contract means the same thing in
 * both tiers.
 */
#include "agmtmc.h"

#include <string.h>

static bool eval_node(AgmCtx *ctx, Node *n, Func *fn, AgmValue *bind, int nbind,
                      AgmCell **upvals, int nupvals,
                      AgmValue extra, bool has_extra, AgmValue *out);

static bool lookup_name(Func *fn, AgmValue *bind, int nbind, AgmCell **upvals,
                        int nupvals, const char *name,
                        AgmValue extra, bool has_extra, AgmValue *out) {
    if (fn) {
        for (int i = 0; i < fn->nparam_names && i < nbind; i++) {
            if (fn->param_names[i] && strcmp(fn->param_names[i], name) == 0) {
                *out = bind[i];
                return true;
            }
        }
        /* A contract may also mention a captured variable. */
        if (fn->up_names) {
            for (int i = 0; i < fn->nupvals && i < nupvals; i++) {
                if (fn->up_names[i] && strcmp(fn->up_names[i], name) == 0) {
                    if (!upvals || !upvals[i]) return false;
                    *out = upvals[i]->v;
                    return true;
                }
            }
        }
    }
    if (strcmp(name, "ret") == 0) {
        if (has_extra) { *out = extra; return true; }
        return false;
    }
    return false;
}

static bool eval_node(AgmCtx *ctx, Node *n, Func *fn, AgmValue *bind, int nbind,
                      AgmCell **upvals, int nupvals,
                      AgmValue extra, bool has_extra, AgmValue *out) {
    if (!n) return false;
    switch (n->kind) {
        case N_INT: *out = agm_int(n->ival); return true;
        case N_FLOAT: *out = agm_float(n->fval); return true;
        case N_STR: *out = agm_strn(n->sval, strlen(n->sval)); return true;
        case N_BOOL: *out = agm_bool(n->ival != 0); return true;
        case N_NONE: *out = agm_nil(); return true;
        case N_NAME: {
            AgmValue v;
            if (!lookup_name(fn, bind, nbind, upvals, nupvals, n->name, extra, has_extra, &v)) {
                agmt_error(ctx, n->line, "unknown name '%s' in contract", n->name);
                return false;
            }
            agm_retain(v);
            *out = v;
            return true;
        }
        case N_UNOP: {
            AgmValue a;
            if (!eval_node(ctx, n->a, fn, bind, nbind, upvals, nupvals, extra, has_extra, &a)) return false;
            bool ok;
            if (n->op == 1) {
                *out = agm_bool(!agm_truthy(a));
                ok = true;
            } else {
                ok = agm_neg(a, out);
            }
            agm_release(a);
            if (!ok) agmt_error(ctx, n->line, "contract arithmetic error");
            return ok;
        }
        case N_BINOP: {
            AgmValue a, b;
            if (!eval_node(ctx, n->a, fn, bind, nbind, upvals, nupvals, extra, has_extra, &a)) return false;
            if (!eval_node(ctx, n->b, fn, bind, nbind, upvals, nupvals, extra, has_extra, &b)) {
                agm_release(a);
                return false;
            }
            bool ok = true;
            switch (n->op) {
                case 0: ok = agm_add(a, b, out); break;
                case 1: ok = agm_sub(a, b, out); break;
                case 2: ok = agm_mul(a, b, out); break;
                case 3: ok = agm_div(a, b, out); break;
                case 4: ok = agm_floordiv(a, b, out); break;
                case 5: ok = agm_mod(a, b, out); break;
                case 7: ok = agm_pow(a, b, out); break;
                default: ok = false; break;
            }
            agm_release(a);
            agm_release(b);
            if (!ok) agmt_error(ctx, n->line, "contract arithmetic error");
            return ok;
        }
        case N_COMPARE: {
            AgmValue a, b;
            if (!eval_node(ctx, n->a, fn, bind, nbind, upvals, nupvals, extra, has_extra, &a)) return false;
            if (!eval_node(ctx, n->b, fn, bind, nbind, upvals, nupvals, extra, has_extra, &b)) {
                agm_release(a);
                return false;
            }
            bool res = false;
            if (n->op == 4) res = agm_equals(a, b);
            else if (n->op == 5) res = !agm_equals(a, b);
            else {
                int c = 0;
                agm_compare(a, b, &c);
                switch (n->op) {
                    case 0: res = c < 0; break;
                    case 1: res = c <= 0; break;
                    case 2: res = c > 0; break;
                    case 3: res = c >= 0; break;
                    default: break;
                }
            }
            agm_release(a);
            agm_release(b);
            *out = agm_bool(res);
            return true;
        }
        case N_AND: {
            AgmValue a, b;
            if (!eval_node(ctx, n->a, fn, bind, nbind, upvals, nupvals, extra, has_extra, &a)) return false;
            bool ta = agm_truthy(a);
            agm_release(a);
            if (!ta) { *out = agm_bool(false); return true; }
            if (!eval_node(ctx, n->b, fn, bind, nbind, upvals, nupvals, extra, has_extra, &b)) return false;
            bool tb = agm_truthy(b);
            agm_release(b);
            *out = agm_bool(tb);
            return true;
        }
        case N_OR: {
            AgmValue a, b;
            if (!eval_node(ctx, n->a, fn, bind, nbind, upvals, nupvals, extra, has_extra, &a)) return false;
            bool ta = agm_truthy(a);
            agm_release(a);
            if (ta) { *out = agm_bool(true); return true; }
            if (!eval_node(ctx, n->b, fn, bind, nbind, upvals, nupvals, extra, has_extra, &b)) return false;
            bool tb = agm_truthy(b);
            agm_release(b);
            *out = agm_bool(tb);
            return true;
        }
        default:
            agmt_error(ctx, n->line, "unsupported expression in contract");
            return false;
    }
}

bool agmt_contract_eval(AgmCtx *ctx, Node *expr, Func *fn, AgmValue *bind, int nbind,
                        AgmCell **upvals, int nupvals,
                        AgmValue extra, bool has_extra, AgmValue *out) {
    return eval_node(ctx, expr, fn, bind, nbind, upvals, nupvals, extra, has_extra, out);
}
