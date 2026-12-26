/* AGMtMC arithmetic: int (checked), float, and dual (AD) values. */
#include "agmtmc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool is_num(AgmValue v) {
    return v.t == AGM_INT || v.t == AGM_FLOAT || v.t == AGM_BOOL;
}

static bool is_dual(AgmValue v) { return v.t == AGM_DUAL; }

/* --------------------------------------------------------------- addition */

static bool str_concat(AgmValue a, AgmValue b, AgmValue *out) {
    size_t la = a.u.str->len, lb = b.u.str->len;
    char *p = agmt_xmalloc(la + lb + 1);
    memcpy(p, a.u.str->p, la);
    memcpy(p + la, b.u.str->p, lb);
    p[la + lb] = 0;
    *out = agm_str_take(p, la + lb);
    return true;
}

bool agm_add(AgmValue a, AgmValue b, AgmValue *out) {
    if (is_dual(a) || is_dual(b)) {
        double av = agm_as_double(a), bv = agm_as_double(b);
        double ag = is_dual(a) ? a.u.dual->g : 0.0;
        double bg = is_dual(b) ? b.u.dual->g : 0.0;
        *out = agm_dual(av + bv, ag + bg);
        return true;
    }
    if (a.t == AGM_STR && b.t == AGM_STR) return str_concat(a, b, out);
    if (a.t == AGM_LIST && b.t == AGM_LIST) {
        AgmValue l = agm_list();
        for (size_t i = 0; i < a.u.list->len; i++) agm_list_append(l, a.u.list->items[i]);
        for (size_t i = 0; i < b.u.list->len; i++) agm_list_append(l, b.u.list->items[i]);
        *out = l;
        return true;
    }
    if (!is_num(a) || !is_num(b)) {
        fprintf(stderr, "agmtmc: unsupported operand types for '+': %s and %s\n",
                agm_typename(a), agm_typename(b));
        return false;
    }
    if (a.t == AGM_INT && b.t == AGM_INT) {
        int64_t r;
        if (__builtin_add_overflow(a.u.i, b.u.i, &r)) {
            fprintf(stderr, "agmtmc: integer overflow in '+'\n");
            return false;
        }
        *out = agm_int(r);
        return true;
    }
    *out = agm_float(agm_as_double(a) + agm_as_double(b));
    return true;
}

bool agm_sub(AgmValue a, AgmValue b, AgmValue *out) {
    if (is_dual(a) || is_dual(b)) {
        double av = agm_as_double(a), bv = agm_as_double(b);
        double ag = is_dual(a) ? a.u.dual->g : 0.0;
        double bg = is_dual(b) ? b.u.dual->g : 0.0;
        *out = agm_dual(av - bv, ag - bg);
        return true;
    }
    if (!is_num(a) || !is_num(b)) {
        fprintf(stderr, "agmtmc: unsupported operand types for '-': %s and %s\n",
                agm_typename(a), agm_typename(b));
        return false;
    }
    if (a.t == AGM_INT && b.t == AGM_INT) {
        int64_t r;
        if (__builtin_sub_overflow(a.u.i, b.u.i, &r)) {
            fprintf(stderr, "agmtmc: integer overflow in '-'\n");
            return false;
        }
        *out = agm_int(r);
        return true;
    }
    *out = agm_float(agm_as_double(a) - agm_as_double(b));
    return true;
}

/* Repetition of a list: `xs * n` and `n * xs` build a list with n copies
 * of xs. The count may not be negative. */
static bool list_repeat(AgmValue a, AgmValue b, AgmValue *out) {
    AgmValue list = a.t == AGM_LIST ? a : b;
    AgmValue count = a.t == AGM_LIST ? b : a;
    if (count.t != AGM_INT) {
        fprintf(stderr, "agmtmc: unsupported operand types for '*': %s and %s\n",
                agm_typename(a), agm_typename(b));
        return false;
    }
    int64_t n = count.u.i;
    if (n < 0) {
        fprintf(stderr, "agmtmc: a list cannot be repeated a negative number of times\n");
        return false;
    }
    size_t len = list.u.list->len;
    AgmValue r = agm_list();
    for (int64_t k = 0; k < n; k++) {
        for (size_t i = 0; i < len; i++) agm_list_append(r, list.u.list->items[i]);
    }
    *out = r;
    return true;
}

bool agm_mul(AgmValue a, AgmValue b, AgmValue *out) {
    if (a.t == AGM_LIST || b.t == AGM_LIST) {
        if (a.t == AGM_LIST && b.t == AGM_LIST) {
            fprintf(stderr, "agmtmc: two lists cannot be multiplied; "
                            "'*' repeats a list, use a loop for an element-wise product\n");
            return false;
        }
        return list_repeat(a, b, out);
    }
    if (is_dual(a) || is_dual(b)) {
        double av = agm_as_double(a), bv = agm_as_double(b);
        double ag = is_dual(a) ? a.u.dual->g : 0.0;
        double bg = is_dual(b) ? b.u.dual->g : 0.0;
        *out = agm_dual(av * bv, ag * bv + av * bg);
        return true;
    }
    if (!is_num(a) || !is_num(b)) {
        fprintf(stderr, "agmtmc: unsupported operand types for '*': %s and %s\n",
                agm_typename(a), agm_typename(b));
        return false;
    }
    if (a.t == AGM_INT && b.t == AGM_INT) {
        int64_t r;
        if (__builtin_mul_overflow(a.u.i, b.u.i, &r)) {
            fprintf(stderr, "agmtmc: integer overflow in '*'\n");
            return false;
        }
        *out = agm_int(r);
        return true;
    }
    *out = agm_float(agm_as_double(a) * agm_as_double(b));
    return true;
}

bool agm_div(AgmValue a, AgmValue b, AgmValue *out) {
    if (is_dual(a) || is_dual(b)) {
        double av = agm_as_double(a), bv = agm_as_double(b);
        double ag = is_dual(a) ? a.u.dual->g : 0.0;
        double bg = is_dual(b) ? b.u.dual->g : 0.0;
        if (bv == 0.0) { fprintf(stderr, "agmtmc: division by zero\n"); return false; }
        *out = agm_dual(av / bv, (ag * bv - av * bg) / (bv * bv));
        return true;
    }
    if (!is_num(a) || !is_num(b)) {
        fprintf(stderr, "agmtmc: unsupported operand types for '/': %s and %s\n",
                agm_typename(a), agm_typename(b));
        return false;
    }
    double db = agm_as_double(b);
    if (db == 0.0) { fprintf(stderr, "agmtmc: division by zero\n"); return false; }
    *out = agm_float(agm_as_double(a) / db);
    return true;
}

bool agm_floordiv(AgmValue a, AgmValue b, AgmValue *out) {
    if (is_dual(a) || is_dual(b)) {
        double av = agm_as_double(a), bv = agm_as_double(b);
        double ag = is_dual(a) ? a.u.dual->g : 0.0;
        double bg = is_dual(b) ? b.u.dual->g : 0.0;
        if (bv == 0.0) { fprintf(stderr, "agmtmc: division by zero\n"); return false; }
        *out = agm_dual(floor(av / bv), (ag * bv - av * bg) / (bv * bv));
        return true;
    }
    if (!is_num(a) || !is_num(b)) {
        fprintf(stderr, "agmtmc: unsupported operand types for '//'\n");
        return false;
    }
    if (a.t == AGM_INT && b.t == AGM_INT) {
        if (b.u.i == 0) { fprintf(stderr, "agmtmc: division by zero\n"); return false; }
        int64_t q = a.u.i / b.u.i, r = a.u.i % b.u.i;
        if ((r != 0) && ((r < 0) != (b.u.i < 0))) q--;
        *out = agm_int(q);
        return true;
    }
    double db = agm_as_double(b);
    if (db == 0.0) { fprintf(stderr, "agmtmc: division by zero\n"); return false; }
    *out = agm_float(floor(agm_as_double(a) / db));
    return true;
}

bool agm_mod(AgmValue a, AgmValue b, AgmValue *out) {
    if (is_dual(a) || is_dual(b)) {
        double av = agm_as_double(a), bv = agm_as_double(b);
        double ag = is_dual(a) ? a.u.dual->g : 0.0;
        *out = agm_dual(fmod(av, bv), ag);
        return true;
    }
    if (!is_num(a) || !is_num(b)) {
        fprintf(stderr, "agmtmc: unsupported operand types for '%%'\n");
        return false;
    }
    if (a.t == AGM_INT && b.t == AGM_INT) {
        if (b.u.i == 0) { fprintf(stderr, "agmtmc: division by zero\n"); return false; }
        int64_t r = a.u.i % b.u.i;
        if (r != 0 && ((r < 0) != (b.u.i < 0))) r += b.u.i;
        *out = agm_int(r);
        return true;
    }
    double db = agm_as_double(b);
    if (db == 0.0) { fprintf(stderr, "agmtmc: division by zero\n"); return false; }
    double r = fmod(agm_as_double(a), db);
    if (r != 0.0 && ((r < 0.0) != (db < 0.0))) r += db;
    *out = agm_float(r);
    return true;
}

bool agm_pow(AgmValue a, AgmValue b, AgmValue *out) {
    if (is_dual(a) || is_dual(b)) {
        double av = agm_as_double(a), bv = agm_as_double(b);
        double ag = is_dual(a) ? a.u.dual->g : 0.0;
        double bg = is_dual(b) ? b.u.dual->g : 0.0;
        /* d/dx (x^y) with y constant, or (x^y)' with x constant (chain rule) */
        double val = pow(av, bv);
        double d = (bv == 0.0) ? 0.0 : bv * pow(av, bv - 1.0);
        *out = agm_dual(val, d * ag + val * log(av) * bg);
        return true;
    }
    if (!is_num(a) || !is_num(b)) {
        fprintf(stderr, "agmtmc: unsupported operand types for '**'\n");
        return false;
    }
    if (a.t == AGM_INT && b.t == AGM_INT) {
        int64_t e = b.u.i;
        if (e < 0) {
            *out = agm_float(pow((double)a.u.i, (double)e));
            return true;
        }
        if (e > 62) { fprintf(stderr, "agmtmc: integer exponent too large\n"); return false; }
        int64_t r = 1, base = a.u.i;
        while (e > 0) {
            if (e & 1) {
                if (__builtin_mul_overflow(r, base, &r)) {
                    fprintf(stderr, "agmtmc: integer overflow in '**'\n");
                    return false;
                }
            }
            e >>= 1;
            if (e) {
                if (__builtin_mul_overflow(base, base, &base)) {
                    fprintf(stderr, "agmtmc: integer overflow in '**'\n");
                    return false;
                }
            }
        }
        *out = agm_int(r);
        return true;
    }
    *out = agm_float(pow(agm_as_double(a), agm_as_double(b)));
    return true;
}

bool agm_neg(AgmValue a, AgmValue *out) {
    if (is_dual(a)) {
        *out = agm_dual(-a.u.dual->v, -a.u.dual->g);
        return true;
    }
    if (a.t == AGM_INT) {
        if (a.u.i == INT64_MIN) { fprintf(stderr, "agmtmc: integer overflow in '-'\n"); return false; }
        *out = agm_int(-a.u.i);
        return true;
    }
    if (a.t == AGM_FLOAT) { *out = agm_float(-a.u.f); return true; }
    fprintf(stderr, "agmtmc: unsupported operand type for unary '-': %s\n", agm_typename(a));
    return false;
}
