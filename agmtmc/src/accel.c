/* AGMtMC `native` module: the offloading surface for library code.
 *
 * Python libraries (NumPy, PyTorch and friends) are written in Python
 * for the control flow but reach into a compiled backend for the heavy
 * numeric work -- they call their C/C++/CUDA kernels to do the maths.
 * That compiled backend is exactly the layer this module replaces: the
 * library's Python code runs inside AGM unchanged, and when it reaches
 * the point where it would hand a buffer to C, it calls one of these
 * kernels instead. The kernel is written directly against the C
 * implementation of the operation and runs as machine code, so the
 * offloaded maths is native AGMtMC rather than a foreign acceleration
 * library.
 *
 * The kernels are plain C so the general tier and the native tier call
 * exactly the same arithmetic. The native tier reaches them through the
 * `agm_rt_*` entry points in native_rt.c; the interpreter reaches them
 * through the module, as it does every other module function.
 */
#include "agmtmc.h"

#include <math.h>
#include <string.h>

/* The number an item of a list holds, read straight from the item. The
 * kernels walk the items of a list in a tight loop; this reads the
 * value without the bounds and type checks that the checked accessor
 * does, so the loop is the arithmetic and nothing else. The caller has
 * established that the list holds numbers. */
static inline double item_num(AgmValue v) {
    return v.t == AGM_FLOAT ? v.u.f : (double)v.u.i;
}

/* The sum of a list of numbers. */
AgmValue agm_native_sum(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 1 || args[0].t != AGM_LIST) {
        agmt_error(ctx, 0, "native.sum needs one list of numbers");
        return agm_nil();
    }
    AgmList *l = args[0].u.list;
    const AgmValue *items = l->items;
    size_t len = l->len;
    /* The accumulation is a plain FP sum over the items; the loop is the
     * arithmetic the library would have handed to its own reduction
     * kernel, with nothing between the elements. */
    double acc = 0.0;
    for (size_t i = 0; i < len; i++) {
        AgmValue v = items[i];
        if (v.t != AGM_INT && v.t != AGM_FLOAT) {
            agmt_error(ctx, 0, "native.sum needs a list of numbers");
            return agm_nil();
        }
        acc += item_num(v);
    }
    return agm_float(acc);
}

/* The mean of a list of numbers. */
AgmValue agm_native_mean(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 1 || args[0].t != AGM_LIST) {
        agmt_error(ctx, 0, "native.mean needs one list of numbers");
        return agm_nil();
    }
    AgmList *l = args[0].u.list;
    if (l->len == 0) {
        agmt_error(ctx, 0, "native.mean of an empty list");
        return agm_nil();
    }
    const AgmValue *items = l->items;
    size_t len = l->len;
    double acc = 0.0;
    for (size_t i = 0; i < len; i++) {
        AgmValue v = items[i];
        if (v.t != AGM_INT && v.t != AGM_FLOAT) {
            agmt_error(ctx, 0, "native.mean needs a list of numbers");
            return agm_nil();
        }
        acc += item_num(v);
    }
    return agm_float(acc / (double)len);
}

/* The dot product of two lists of numbers. */
AgmValue agm_native_dot(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 2 || args[0].t != AGM_LIST || args[1].t != AGM_LIST) {
        agmt_error(ctx, 0, "native.dot needs two lists of numbers");
        return agm_nil();
    }
    AgmList *a = args[0].u.list, *b = args[1].u.list;
    if (a->len != b->len) {
        agmt_error(ctx, 0, "native.dot needs lists of the same length");
        return agm_nil();
    }
    const AgmValue *ai = a->items, *bi = b->items;
    size_t len = a->len;
    double acc = 0.0;
    for (size_t i = 0; i < len; i++) {
        AgmValue va = ai[i], vb = bi[i];
        if ((va.t != AGM_INT && va.t != AGM_FLOAT) ||
            (vb.t != AGM_INT && vb.t != AGM_FLOAT)) {
            agmt_error(ctx, 0, "native.dot needs a list of numbers");
            return agm_nil();
        }
        acc += item_num(va) * item_num(vb);
    }
    return agm_float(acc);
}

/* Scales a list of numbers by a constant: out[i] = list[i] * k.
 * The list is modified in place, the way a library in-place kernel does
 * it, so the caller keeps its buffer. */
AgmValue agm_native_scale(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 2 || args[0].t != AGM_LIST) {
        agmt_error(ctx, 0, "native.scale needs a list of numbers and a factor");
        return agm_nil();
    }
    AgmList *l = args[0].u.list;
    double k = agm_as_double(args[1]);
    AgmValue *items = l->items;
    size_t len = l->len;
    for (size_t i = 0; i < len; i++) {
        AgmValue v = items[i];
        if (v.t != AGM_INT && v.t != AGM_FLOAT) {
            agmt_error(ctx, 0, "native.scale needs a list of numbers");
            return agm_nil();
        }
        items[i] = agm_float(item_num(v) * k);
    }
    /* The result is the buffer that was passed in, modified in place. It
     * is returned by value and the caller owns the reference, so it is
     * retained before it leaves: the argument list is released after the
     * call, and that must not take the returned reference with it. */
    agm_retain(args[0]);
    return args[0];
}

/* Element-wise addition of two lists into the first: out[i] = a[i] + b[i]. */
AgmValue agm_native_scaled_add(AgmCtx *ctx, AgmValue *args, int n) {
    if (n < 2 || args[0].t != AGM_LIST || args[1].t != AGM_LIST) {
        agmt_error(ctx, 0, "native.scaled_add needs two lists of numbers");
        return agm_nil();
    }
    AgmList *a = args[0].u.list, *b = args[1].u.list;
    if (a->len != b->len) {
        agmt_error(ctx, 0, "native.scaled_add needs lists of the same length");
        return agm_nil();
    }
    AgmValue *ai = a->items;
    const AgmValue *bi = b->items;
    size_t len = a->len;
    for (size_t i = 0; i < len; i++) {
        AgmValue va = ai[i], vb = bi[i];
        if ((va.t != AGM_INT && va.t != AGM_FLOAT) ||
            (vb.t != AGM_INT && vb.t != AGM_FLOAT)) {
            agmt_error(ctx, 0, "native.scaled_add needs a list of numbers");
            return agm_nil();
        }
        ai[i] = agm_float(item_num(va) + item_num(vb));
    }
    agm_retain(args[0]);
    return args[0];
}
