/* Pillar III: the tiered runtime and its policy learner.
 *
 * AGMtMC runs in two tiers. Tier 0 is the generic bytecode interpreter: it
 * understands every instruction and makes no assumption about the program.
 * Tier 1 is a specialised stream in which the constant operands of binary
 * operations have been folded into the operation itself, which removes the
 * constant push and the second dispatch from every such operation.
 *
 * Which tier pays off depends on the workload, and the workload changes
 * while a program runs. The runtime therefore measures the cost of each
 * window of execution and feeds the measurements to a recursive-least-
 * squares filter - the same filter the AGM image codecs use to track a
 * slowly changing signal. The filter predicts the cost of both tiers for
 * the workload it is looking at, and the runtime runs the cheaper one.
 */
#include "agmtmc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------- specialisation */

/* Operator identifiers shared by the generic and the specialised streams.
 * The arithmetic ids match the ones the compiler uses. */
#define BIN_ADD      0
#define BIN_SUB      1
#define BIN_MUL      2
#define BIN_DIV      3
#define BIN_FLOORDIV 4
#define BIN_MOD      5
#define BIN_POW      7
#define BIN_LT       8
#define BIN_LE       9
#define BIN_GT      10
#define BIN_GE      11
#define BIN_EQ      12
#define BIN_NE      13

/* Returns the operator id of a fusable binary operation, or -1. */
static int fusable_op(OpCode op) {
    switch (op) {
        case OP_ADD: return BIN_ADD;
        case OP_SUB: return BIN_SUB;
        case OP_MUL: return BIN_MUL;
        case OP_DIV: return BIN_DIV;
        case OP_FLOORDIV: return BIN_FLOORDIV;
        case OP_MOD: return BIN_MOD;
        case OP_POW: return BIN_POW;
        case OP_LT: return BIN_LT;
        case OP_LE: return BIN_LE;
        case OP_GT: return BIN_GT;
        case OP_GE: return BIN_GE;
        case OP_EQ: return BIN_EQ;
        case OP_NE: return BIN_NE;
        default: return -1;
    }
}

/* Marks every instruction that some jump can reach. A pair of instructions
 * may only be fused when the second one is not such a target, otherwise a
 * jump would skip the folded operation. */
static void mark_targets(const Instr *code, int len, unsigned char *is_target) {
    for (int i = 0; i < len; i++) {
        int t = -1;
        switch (code[i].op) {
            case OP_JUMP:
            case OP_JUMP_IF_FALSE:
            case OP_JUMP_IF_TRUE:
            case OP_FOR_ITER:
                t = code[i].a;
                break;
            case OP_LOOP_PUSH:
                t = code[i].a;
                if (code[i].b >= 0 && code[i].b < len) is_target[code[i].b] = 1;
                break;
            default:
                break;
        }
        if (t >= 0 && t < len) is_target[t] = 1;
    }
}

/* Builds the specialised stream of a function.
 *
 * The specialised stream has exactly the same length and the same
 * program-counter mapping as the original, so a call can run on it
 * instead of the generic one: a saved program counter still points at
 * the same logical step. */
void agmt_tier_specialise(Module *mod, Func *fn) {
    if (!fn || fn->len <= 0 || fn->specialised) return;

    unsigned char *is_target = agmt_xmalloc((size_t)fn->len);
    memset(is_target, 0, (size_t)fn->len);
    mark_targets(fn->code, fn->len, is_target);

    Instr *spec = agmt_xmalloc(sizeof(Instr) * (size_t)fn->len);
    memcpy(spec, fn->code, sizeof(Instr) * (size_t)fn->len);

    int folded = 0;
    for (int i = 0; i + 1 < fn->len; i++) {
        if (fn->code[i].op != OP_CONST) continue;
        if (is_target[i + 1]) continue;
        AgmValue c = mod->consts[fn->code[i].a];
        if (c.t != AGM_INT && c.t != AGM_FLOAT) continue;
        int op = fusable_op(fn->code[i + 1].op);
        if (op < 0) continue;
        spec[i].op = OP_BIN_CONST;
        spec[i].a = fn->code[i].a;   /* constant index */
        spec[i].b = op;              /* operator */
        spec[i].s = NULL;
        spec[i + 1].op = OP_NOP;
        spec[i + 1].a = 0;
        spec[i + 1].b = 0;
        spec[i + 1].s = NULL;
        folded++;
    }
    free(is_target);

    /* The generic stream stays where it is: a call that already picked it
     * keeps running on it, and a call that starts later picks the
     * specialised one. The store is released, so that a thread which
     * sees the pointer also sees the whole stream. */
    atomic_store_explicit(&fn->code_spec, spec, memory_order_release);
    fn->specialised = 1;
    fn->folded_ops = folded;   /* how many operations were folded */
}

/* --------------------------------------------------------------- policy */

/* The policy learner works on a six-dimensional feature vector:
 * a bias term, the tier that produced the measurement, and four workload
 * descriptors that stay inside [0, 1]. */
#define POLICY_FEATURES 6

static void policy_vector(int strategy, const double features[4], double x[POLICY_FEATURES]) {
    x[0] = 1.0;
    x[1] = (double)strategy;
    x[2] = features[0];
    x[3] = features[1];
    x[4] = features[2];
    x[5] = features[3];
}

/* Records one measurement and chooses the tier for the next window.
 *
 * The learner is a recursive-least-squares filter over the feature vector
 * above, so it fits a linear cost model to the measurements it has seen.
 * A small amount of exploration keeps the model honest about the tier it
 * is not currently running. */
int agmt_tier_policy(AgmCtx *ctx, double cost, const double features[4]) {
    double x[POLICY_FEATURES];
    policy_vector(ctx->strategy, features, x);
    agmt_rls_update(ctx->rls, x, cost);
    ctx->policy_ticks++;
    ctx->policy_cost[ctx->strategy] += cost;

    double xa[POLICY_FEATURES], xb[POLICY_FEATURES];
    policy_vector(AGMT_TIER_GENERIC, features, xa);
    policy_vector(AGMT_TIER_SPECIALISED, features, xb);
    double pa = agmt_rls_predict(ctx->rls, xa);
    double pb = agmt_rls_predict(ctx->rls, xb);

    int next = (pb < pa) ? AGMT_TIER_SPECIALISED : AGMT_TIER_GENERIC;

    /* The first two windows measure both tiers, so that the filter has a
     * measurement of each before it starts choosing between them. */
    if (ctx->policy_ticks == 2) {
        ctx->strategy = AGMT_TIER_SPECIALISED;
        return ctx->strategy;
    }

    /* Exploration: every fourth decision tries the other tier, so that the
     * filter keeps receiving measurements for it. */
    if ((ctx->policy_ticks % 4) == 0) next = (next == AGMT_TIER_GENERIC)
                                            ? AGMT_TIER_SPECIALISED : AGMT_TIER_GENERIC;
    ctx->strategy = next;
    return next;
}

/* Switches the hot functions of a module over to the specialised stream. */
void agmt_tier_apply(AgmCtx *ctx, Module *mod) {
    if (!mod) return;
    if (ctx->strategy != AGMT_TIER_SPECIALISED) return;
    for (int i = 0; i < mod->nfuncs; i++) {
        Func *fn = mod->funcs[i];
        if (!fn || fn->specialised) continue;
        if (fn->calls < AGMT_TIER_HOT_CALLS) continue;
        agmt_tier_specialise(mod, fn);
        ctx->tier_specialised++;
    }
}
