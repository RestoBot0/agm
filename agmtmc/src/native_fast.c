/* The typed tier of the native backend.
 *
 * A program whose every value has one static type (int, float, bool, list
 * of int or of float) is compiled with its locals in registers and no
 * boxing. Anything else is refused, and the general backend takes it.
 * Refusing is always safe; guessing a type never is.
 */
#include "native.h"

#include "native_abi.h"
#include "native_elf.h"
#include "x64.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef AGMTMC_RUNTIME_PATH
#define AGMTMC_RUNTIME_PATH "."
#endif

#define MAXV 64
#define MAXF 64
#define MAXD 512
#define MAXS 1024
/* sum([]) is the integer 0 in the language; a float sum carries that case
 * as a NaN payload no arithmetic produces. */
#define SUM_EMPTY 0x7FF0DEAD00000001ULL

typedef enum { T_BOT, T_INT, T_FLOAT, T_BOOL, T_LIST, T_LISTI, T_LISTF,
               T_SUM, T_VOID } T;

typedef struct { const char *name; T t; int reg, off; long weight; bool owned, fused; int count; } Var;

typedef struct {
    const char *name;
    Stmt *def;                  /* NULL for the module */
    Stmt **body;
    int nbody, nparams, nv, live, label;
    Var v[MAXV];
    T ret;
} Fn;

typedef struct { int label, back, line, kind; const char *msg; } Stub;

typedef struct {
    Fn fn[MAXF];                /* fn[0] is the module */
    int nf, changed;
    Fn *cur;
    X64Asm *c;
    jmp_buf bail;
    const char *why;
    ElfData data[MAXD];
    char dname[MAXD][24];
    int nd;
    Stub stub[MAXS];
    int ns;
    int depth, maxdepth, npush, nslots;
    int brk, cont, epilogue;
    bool simd;
} C;

static void no(C *c, const char *why) { c->why = why; longjmp(c->bail, 1); }

static bool is_list(T t) { return t == T_LIST || t == T_LISTI || t == T_LISTF; }
static bool is_flt(T t) { return t == T_FLOAT || t == T_SUM; }
static bool is_num(T t) { return t == T_INT || is_flt(t); }

/* ---------------------------------------------------------------- lookup */

static int var_index(Fn *f, const char *name) {
    for (int i = 0; i < f->nv; i++)
        if (strcmp(f->v[i].name, name) == 0) return i;
    return -1;
}

static Var *var(C *c, const char *name) {
    int i = var_index(c->cur, name);
    if (i < 0) no(c, "a name that is not a local");
    return &c->cur->v[i];
}

static void add_var(C *c, Fn *f, const char *name) {
    if (var_index(f, name) >= 0) return;
    if (f->nv == MAXV) no(c, "too many locals");
    static const char *const RES[] = { "print", "len", "float", "int", "sum", "range" };
    for (int i = 0; i < 6; i++)
        if (strcmp(name, RES[i]) == 0) no(c, "a builtin name is rebound");
    for (int i = 1; i < c->nf; i++)
        if (strcmp(name, c->fn[i].name) == 0) no(c, "a function name is rebound");
    f->v[f->nv].name = name;
    f->v[f->nv].reg = -1;
    f->nv++;
}

static Fn *user_fn(C *c, const char *name) {
    for (int i = 1; i < c->nf; i++)
        if (strcmp(c->fn[i].name, name) == 0) return &c->fn[i];
    return NULL;
}

static void collect(C *c, Fn *f, Stmt **body, int n) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (s->kind == S_DEF) { if (f->def) no(c, "a nested function"); continue; }
        if ((s->kind == S_ASSIGN || s->kind == S_AUGASSIGN || s->kind == S_FOR) &&
            s->target && s->target->kind == N_NAME)
            add_var(c, f, s->target->name);
        collect(c, f, s->body, s->nbody);
        collect(c, f, s->orelse, s->norelse);
    }
}

/* ------------------------------------------------------------ reachability */

static void reach_stmts(C *c, Stmt **body, int n);

static int reach_expr(C *c, Node *n) {
    if (!n) return 0;
    int calls = 0;
    if (n->kind == N_CALL && n->a && n->a->kind == N_NAME) {
        Fn *f = user_fn(c, n->a->name);
        if (f) {
            calls = 1;
            if (!f->live) { f->live = 1; reach_stmts(c, f->body, f->nbody); }
        }
    }
    calls |= reach_expr(c, n->a) | reach_expr(c, n->b) | reach_expr(c, n->c);
    for (int i = 0; i < n->nkids; i++) calls |= reach_expr(c, n->kids[i]);
    return calls;
}

static void reach_stmts(C *c, Stmt **body, int n) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (s->kind == S_DEF) continue;
        reach_expr(c, s->expr);
        reach_expr(c, s->expr2);
        reach_expr(c, s->target);
        reach_stmts(c, s->body, s->nbody);
        reach_stmts(c, s->orelse, s->norelse);
    }
}

static int stmt_calls(C *c, Stmt *s) {
    int r = reach_expr(c, s->expr) | reach_expr(c, s->expr2) | reach_expr(c, s->target);
    for (int i = 0; i < s->nbody; i++) r |= stmt_calls(c, s->body[i]);
    for (int i = 0; i < s->norelse; i++) r |= stmt_calls(c, s->orelse[i]);
    return r;
}

/* ------------------------------------------------------------------- types */

static void set(C *c, T *slot, T t) {
    T a = *slot, j;
    if (t == T_BOT || t == a) return;
    if (a == T_BOT) j = t;
    else if (a == T_LIST && is_list(t)) j = t;
    else if (t == T_LIST && is_list(a)) return;
    else if (is_flt(a) && is_flt(t)) j = T_SUM;
    else { no(c, "a value with two types"); return; }
    if (j != a) { *slot = j; c->changed = 1; }
}

static T ty(C *c, Node *n);

/* A join into a scratch type: it must not look like progress to the fixpoint. */
static void merge(C *c, T *r, T t) {
    int was = c->changed;
    set(c, r, t);
    c->changed = was;
}

/* Lists are shared by reference: what one alias learns, all must. */
static void back(C *c, Node *src, T t) {
    if (src->kind == N_NAME) set(c, &var(c, src->name)->t, t);
    else if (src->kind == N_CALL && src->a->kind == N_NAME && user_fn(c, src->a->name))
        set(c, &user_fn(c, src->a->name)->ret, t);
}

static void flow(C *c, T *dst, Node *src) {
    set(c, dst, ty(c, src));
    if (is_list(*dst)) back(c, src, *dst);
}

static T elem(T l) { return l == T_LISTI ? T_INT : l == T_LISTF ? T_FLOAT : T_BOT; }

static void list_takes(C *c, Var *l, T v) {
    if (v == T_BOT) return;
    if (v != T_INT && v != T_FLOAT) no(c, "a list element that is not a number");
    set(c, &l->t, v == T_INT ? T_LISTI : T_LISTF);
}

static void testable(C *c, Node *n) {
    if (ty(c, n) == T_VOID) no(c, "testing no value");
}

static T ty_call(C *c, Node *n) {
    Node *f = n->a;
    if (f->kind == N_ATTR && f->a && f->a->kind == N_NAME &&
        strcmp(f->name, "append") == 0 && n->nkids == 1) {
        Var *l = var(c, f->a->name);
        if (l->t != T_BOT && !is_list(l->t)) no(c, "append on a non-list");
        list_takes(c, l, ty(c, n->kids[0]));
        return T_VOID;
    }
    /* the synthetic call of a rewritten parallel loop: the first argument
     * is the worker's name (a function, not a local), the next two are the
     * start and the count, and the rest are the captured values. The
     * worker's parameters take their types from the call: the loop variable
     * is always an integer, and each capture takes the type of its argument. */
    if (f->kind == N_NAME &&
        (strcmp(f->name, "__agm_par_collect") == 0 ||
         strcmp(f->name, "__agm_par_run") == 0)) {
        if (n->nkids < 3 || n->kids[0]->kind != N_NAME) no(c, "a parallel call");
        if (ty(c, n->kids[1]) != T_INT) no(c, "a non-integer start");
        if (ty(c, n->kids[2]) != T_INT) no(c, "a non-integer count");
        Fn *w = user_fn(c, n->kids[0]->name);
        if (w) {
            set(c, &w->v[0].t, T_INT);
            for (int i = 3; i < n->nkids; i++)
                flow(c, &w->v[i - 2].t, n->kids[i]);
        }
        T lt = T_LIST;
        if (w && w->ret == T_INT) lt = T_LISTI;
        else if (w && (w->ret == T_FLOAT || w->ret == T_SUM)) lt = T_LISTF;
        for (int i = 3; i < n->nkids; i++) (void)ty(c, n->kids[i]);
        return strcmp(f->name, "__agm_par_collect") == 0 ? lt : T_VOID;
    }
    if (f->kind != N_NAME) no(c, "a method or computed call");
    if (var_index(c->cur, f->name) >= 0) no(c, "a call through a variable");
    Fn *u = user_fn(c, f->name);
    if (u) {
        if (n->nkids != u->nparams) no(c, "an argument count that differs");
        for (int i = 0; i < n->nkids; i++) flow(c, &u->v[i].t, n->kids[i]);
        return u->ret;
    }
    if (strcmp(f->name, "print") == 0) {
        for (int i = 0; i < n->nkids; i++)
            if (n->kids[i]->kind != N_STR && ty(c, n->kids[i]) == T_VOID)
                no(c, "printing no value");
        return T_VOID;
    }
    if (n->nkids != 1) no(c, "an unsupported builtin");
    T a = ty(c, n->kids[0]);
    if (strcmp(f->name, "len") == 0 && (a == T_BOT || is_list(a))) return T_INT;
    if (strcmp(f->name, "float") == 0 && (a == T_BOT || is_num(a))) return T_FLOAT;
    if (strcmp(f->name, "int") == 0 && (a == T_BOT || a == T_INT)) return T_INT;
    if (strcmp(f->name, "sum") == 0) {
        if (a == T_LISTF) return T_SUM;
        if (a == T_BOT || a == T_LIST) return T_BOT;
    }
    no(c, "an unsupported builtin");
    return T_BOT;
}

static T ty(C *c, Node *n) {
    if (!n) no(c, "a missing expression");
    switch (n->kind) {
        case N_INT: return T_INT;
        case N_FLOAT: return T_FLOAT;
        case N_BOOL: return T_BOOL;
        case N_NAME: return var(c, n->name)->t;
        case N_BINOP: {
            T a = ty(c, n->a), b = ty(c, n->b);
            if (n->op < 0 || n->op > 5) no(c, "an unsupported operator");
            if ((a != T_BOT && !is_num(a)) || (b != T_BOT && !is_num(b)))
                no(c, "arithmetic on a non-number");
            if (a == T_BOT || b == T_BOT) return n->op == 3 ? T_FLOAT : T_BOT;
            if ((a == T_SUM && b != T_FLOAT) || (b == T_SUM && a != T_FLOAT))
                no(c, "a sum that may be an integer");
            if (n->op >= 4) {
                if (a != T_INT || b != T_INT) no(c, "float floor or remainder");
                return T_INT;
            }
            if (n->op == 3) return T_FLOAT;
            return (a == T_INT && b == T_INT) ? T_INT : T_FLOAT;
        }
        case N_UNOP: {
            T a = ty(c, n->a);
            if (n->op == 1) { if (a == T_VOID) no(c, "testing no value"); return T_BOOL; }
            if (a != T_BOT && a != T_INT && a != T_FLOAT) no(c, "a sign on a non-number");
            return a;
        }
        case N_COMPARE: {
            T a = ty(c, n->a), b = ty(c, n->b);
            if (n->op > 5) no(c, "an unsupported comparison");
            if (a == T_BOT || b == T_BOT) return T_BOOL;
            if (!((is_num(a) && is_num(b)) ||
                  (a == T_BOOL && b == T_BOOL && n->op >= 4)))
                no(c, "a comparison of unlike types");
            return T_BOOL;
        }
        case N_AND: case N_OR: {
            T a = ty(c, n->a), b = ty(c, n->b);
            if ((a != T_BOT && a != T_BOOL) || (b != T_BOT && b != T_BOOL))
                no(c, "and/or on non-booleans");
            return T_BOOL;
        }
        case N_COND: {
            T r = T_BOT;
            testable(c, n->c);
            merge(c, &r, ty(c, n->a));
            merge(c, &r, ty(c, n->b));
            if (is_list(r) || r == T_VOID) no(c, "a conditional of this type");
            return r;
        }
        case N_LIST: {
            T r = T_BOT;
            for (int i = 0; i < n->nkids; i++) merge(c, &r, ty(c, n->kids[i]));
            if (n->nkids == 0 || r == T_BOT) return T_LIST;
            if (r != T_INT && r != T_FLOAT) no(c, "a list of non-numbers");
            return r == T_INT ? T_LISTI : T_LISTF;
        }
        case N_INDEX: {
            if (n->a->kind != N_NAME) no(c, "indexing a computed value");
            T l = var(c, n->a->name)->t, i = ty(c, n->b);
            if (l != T_BOT && !is_list(l)) no(c, "indexing a non-list");
            if (i != T_BOT && i != T_INT) no(c, "a non-integer index");
            return elem(l);
        }
        case N_CALL: return ty_call(c, n);
        default: no(c, "an unsupported expression");
    }
    return T_BOT;
}

/* `x op= y` is `x = x op y`. */
static Node augmented(Stmt *s) {
    Node b;
    memset(&b, 0, sizeof(b));
    b.kind = N_BINOP;
    b.op = s->op;
    b.line = s->line;
    b.a = s->target;
    b.b = s->expr2;
    return b;
}

static Node *range_call(C *c, Stmt *s, int64_t *step) {
    Node *r = s->expr;
    if (!r || r->kind != N_CALL || r->a->kind != N_NAME || strcmp(r->a->name, "range") ||
        r->nkids < 1 || r->nkids > 3 || user_fn(c, "range") ||
        !s->target || s->target->kind != N_NAME)
        no(c, "a for loop that is not over range");
    *step = 1;
    if (r->nkids == 3) {
        Node *k = r->kids[2];
        if (k->kind == N_INT) *step = k->ival;
        else if (k->kind == N_UNOP && k->op == 0 && k->a->kind == N_INT) *step = -k->a->ival;
        else no(c, "a range step that is not a constant");
        if (*step == 0 || *step > INT32_MAX || *step < -INT32_MAX) no(c, "a range step");
    }
    return r;
}

static void infer(C *c, Stmt **body, int n) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        switch (s->kind) {
            case S_EXPR: if (s->expr && s->expr->kind != N_STR) ty(c, s->expr); break;
            case S_EXPRLIST: infer(c, s->body, s->nbody); break;
            case S_PASS: case S_BREAK: case S_CONTINUE: break;
            case S_DEF: if (c->cur->def) no(c, "a nested function"); break;
            case S_ASSIGN:
                if (s->target->kind == N_NAME) {
                    Var *v = var(c, s->target->name);
                    flow(c, &v->t, s->expr);
                    if (v->t == T_VOID) no(c, "assigning no value");
                } else if (s->target->kind == N_INDEX && s->target->a->kind == N_NAME) {
                    ty(c, s->target);
                    list_takes(c, var(c, s->target->a->name), ty(c, s->expr));
                } else no(c, "an assignment target");
                break;
            case S_AUGASSIGN: {
                if (s->target->kind != N_NAME) no(c, "an augmented target");
                Node b = augmented(s);
                set(c, &var(c, s->target->name)->t, ty(c, &b));
                break;
            }
            case S_IF: case S_WHILE: {
                if (ty(c, s->expr) == T_VOID) no(c, "testing no value");
                if (s->kind == S_WHILE && s->norelse) no(c, "a loop with else");
                infer(c, s->body, s->nbody);
                infer(c, s->orelse, s->norelse);
                break;
            }
            case S_ASSERT: testable(c, s->expr); break;
            case S_FOR: {
                int64_t step;
                Node *r = range_call(c, s, &step);
                if (s->norelse) no(c, "a loop with else");
                for (int k = 0; k < r->nkids; k++) {
                    T a = ty(c, r->kids[k]);
                    if (a != T_BOT && a != T_INT) no(c, "a non-integer range");
                }
                set(c, &var(c, s->target->name)->t, T_INT);
                infer(c, s->body, s->nbody);
                break;
            }
            case S_RETURN:
                if (!c->cur->def) no(c, "a return in the module");
                if (s->expr) flow(c, &c->cur->ret, s->expr);
                else set(c, &c->cur->ret, T_VOID);
                break;
            default: no(c, "an unsupported statement");
        }
    }
}

/* ----------------------------------------------------- definite assignment */

static void da_expr(C *c, Node *n, uint64_t have) {
    if (!n) return;
    if (n->kind == N_NAME) {
        int i = var_index(c->cur, n->name);
        if (i < 0 || !(have >> i & 1)) no(c, "a name that may be unassigned");
        return;
    }
    if (n->kind == N_CALL) {
        if (n->a->kind == N_ATTR) da_expr(c, n->a->a, have);
        /* the worker name of a rewritten parallel loop is a function, not
         * a local: it is not a value to have assigned */
        int skip = (n->a->kind == N_NAME &&
            (strcmp(n->a->name, "__agm_par_collect") == 0 ||
             strcmp(n->a->name, "__agm_par_run") == 0)) ? 1 : 0;
        for (int i = skip; i < n->nkids; i++) da_expr(c, n->kids[i], have);
        return;
    }
    da_expr(c, n->a, have);
    da_expr(c, n->b, have);
    da_expr(c, n->c, have);
    for (int i = 0; i < n->nkids; i++) da_expr(c, n->kids[i], have);
}

static uint64_t bit(C *c, const char *name) { return 1ULL << var_index(c->cur, name); }

/* Returns false when control cannot fall off the end of the block. */
static bool da(C *c, Stmt **body, int n, uint64_t *have) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        switch (s->kind) {
            case S_EXPR: case S_ASSERT: da_expr(c, s->expr, *have); break;
            case S_EXPRLIST: if (!da(c, s->body, s->nbody, have)) return false; break;
            case S_ASSIGN:
                da_expr(c, s->expr, *have);
                if (s->target->kind == N_NAME) *have |= bit(c, s->target->name);
                else da_expr(c, s->target, *have);
                break;
            case S_AUGASSIGN:
                da_expr(c, s->target, *have);
                da_expr(c, s->expr2, *have);
                break;
            case S_IF: {
                da_expr(c, s->expr, *have);
                uint64_t a = *have, b = *have;
                bool fa = da(c, s->body, s->nbody, &a);
                bool fb = da(c, s->orelse, s->norelse, &b);
                if (!fa && !fb) return false;
                *have = fa && fb ? (a & b) : fa ? a : b;
                break;
            }
            case S_WHILE: {
                da_expr(c, s->expr, *have);
                uint64_t a = *have;
                da(c, s->body, s->nbody, &a);
                break;
            }
            case S_FOR: {
                da_expr(c, s->expr, *have);
                uint64_t a = *have | bit(c, s->target->name);
                da(c, s->body, s->nbody, &a);
                break;
            }
            case S_RETURN: da_expr(c, s->expr, *have); return false;
            case S_BREAK: case S_CONTINUE: return false;
            default: break;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ escape */

static void esc_expr(C *c, Node *n) {
    if (!n) return;
    if (n->kind == N_NAME) {                        /* any other use: it escapes */
        int i = var_index(c->cur, n->name);
        if (i >= 0) c->cur->v[i].owned = false;
        return;
    }
    if (n->kind == N_INDEX) { esc_expr(c, n->b); return; }
    if (n->kind == N_CALL) {
        const char *f = n->a->kind == N_NAME ? n->a->name : NULL;
        bool borrows = f && !user_fn(c, f) &&
            (!strcmp(f, "len") || !strcmp(f, "sum") || !strcmp(f, "print"));
        for (int i = 0; i < n->nkids; i++)
            if (!borrows || n->kids[i]->kind != N_NAME) esc_expr(c, n->kids[i]);
        return;
    }
    esc_expr(c, n->a);
    esc_expr(c, n->b);
    esc_expr(c, n->c);
    for (int i = 0; i < n->nkids; i++) esc_expr(c, n->kids[i]);
}

static void escape(C *c, Stmt **body, int n) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (s->kind == S_DEF) continue;
        if (s->kind == S_ASSIGN && s->target->kind == N_NAME) {
            if (s->expr->kind != N_LIST) var(c, s->target->name)->owned = false;
        } else esc_expr(c, s->target);
        esc_expr(c, s->expr);
        esc_expr(c, s->expr2);
        escape(c, s->body, s->nbody);
        escape(c, s->orelse, s->norelse);
    }
}

static bool only_folds(Node *n, const char *v) {
    if (!n) return true;
    if (n->kind == N_NAME) return strcmp(n->name, v) != 0;
    if (n->kind == N_CALL) {
        Node *f = n->a;
        if (f->kind == N_NAME && !strcmp(f->name, "sum") && n->nkids == 1 &&
            n->kids[0]->kind == N_NAME && !strcmp(n->kids[0]->name, v)) return true;
        if (f->kind == N_ATTR && f->a->kind == N_NAME && !strcmp(f->a->name, v))
            return only_folds(n->kids[0], v);
    }
    if (!only_folds(n->a, v) || !only_folds(n->b, v) || !only_folds(n->c, v)) return false;
    for (int i = 0; i < n->nkids; i++)
        if (!only_folds(n->kids[i], v)) return false;
    return true;
}

static bool folds(Stmt **body, int n, const char *v) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (s->kind == S_DEF) continue;
        if (s->kind == S_ASSIGN && s->target->kind == N_NAME && !strcmp(s->target->name, v)) {
            if (s->expr->kind != N_LIST || s->expr->nkids) return false;
        } else if (!only_folds(s->target, v) || !only_folds(s->expr, v) ||
                   !only_folds(s->expr2, v)) return false;
        if (!folds(s->body, s->nbody, v) || !folds(s->orelse, s->norelse, v)) return false;
    }
    return true;
}

static Var *fused(C *c, Node *n) {
    if (n->kind != N_NAME) return NULL;
    Var *v = var(c, n->name);
    return v->fused ? v : NULL;
}

/* -------------------------------------------------------------- allocation */

static void weigh_expr(Fn *f, Node *n, long w) {
    if (!n) return;
    if (n->kind == N_NAME) {
        int i = var_index(f, n->name);
        if (i >= 0) f->v[i].weight += w;
    }
    weigh_expr(f, n->a, w);
    weigh_expr(f, n->b, w);
    weigh_expr(f, n->c, w);
    for (int i = 0; i < n->nkids; i++) weigh_expr(f, n->kids[i], w);
}

static void weigh(Fn *f, Stmt **body, int n, long w) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (s->kind == S_DEF) continue;
        long in = (s->kind == S_WHILE || s->kind == S_FOR) && w < 1000000 ? w * 10 : w;
        weigh_expr(f, s->expr, in);
        weigh_expr(f, s->expr2, in);
        weigh_expr(f, s->target, in);
        weigh(f, s->body, s->nbody, in);
        weigh(f, s->orelse, s->norelse, w);
    }
}

#define NCALLEE 5
static const int IREG[] = { X64_RBX, X64_R12, X64_R13, X64_R14, X64_R15,
                            X64_RSI, X64_RDI, X64_R8, X64_R9, X64_R10, X64_R11 };
#define NIREG 11

static void allocate(C *c, Fn *f) {
    int ni = 0, nx = 2;
    bool used[MAXV] = { false };
    for (;;) {
        int best = -1;
        for (int i = 0; i < f->nv; i++)
            if (!used[i] && (best < 0 || f->v[i].weight > f->v[best].weight)) best = i;
        if (best < 0) break;
        used[best] = true;
        Var *v = &f->v[best];
        if (v->fused) continue;
        if (is_flt(v->t)) { if (nx < 16) v->reg = nx++; }
        else if (ni < NIREG) v->reg = IREG[ni++];
    }
    c->npush = f->def ? (ni < NCALLEE ? ni : NCALLEE) : 0;
    for (int i = 0; i < f->nv; i++) f->v[i].off = -(8 * c->npush + 8 * (i + 1));
    c->nslots = f->nv;
    for (int i = 0; i < f->nv; i++)
        if (f->v[i].fused) f->v[i].count = -(8 * c->npush + 8 * (++c->nslots));
}

static bool caller_saved(const Var *v) {
    if (v->reg < 0) return false;
    if (is_flt(v->t)) return true;
    for (int i = NCALLEE; i < NIREG; i++)
        if (IREG[i] == v->reg) return true;
    return false;
}

/* ---------------------------------------------------------------- encoding */

static void rex(C *c, int w, int r, int b) {
    int v = 0x40 | (w ? 8 : 0) | (r >= 8 ? 4 : 0) | (b >= 8 ? 1 : 0);
    if (v != 0x40) x64_u8(c->c, (uint8_t)v);
}
static void rr(C *c, int reg, int rm) { x64_u8(c->c, (uint8_t)(0xc0 | (reg & 7) << 3 | (rm & 7))); }
static void mem(C *c, int reg, int base, int32_t d) {
    int b = base & 7, mod = (d == 0 && b != 5) ? 0 : (d >= -128 && d <= 127) ? 1 : 2;
    x64_u8(c->c, (uint8_t)(mod << 6 | (reg & 7) << 3 | b));
    if (b == 4) x64_u8(c->c, 0x24);
    if (mod == 1) x64_u8(c->c, (uint8_t)d);
    else if (mod == 2) x64_u32(c->c, (uint32_t)d);
}
static void opm(C *c, int op, int reg, int base, int32_t d) {
    rex(c, 1, reg, base); x64_u8(c->c, (uint8_t)op); mem(c, reg, base, d);
}
enum { A_ADD = 0, A_SUB = 5, A_CMP = 7 };
static void alu_i(C *c, int ext, int reg, int32_t imm) {
    rex(c, 1, 0, reg);
    bool s = imm >= -128 && imm <= 127;
    x64_u8(c->c, s ? 0x83 : 0x81);
    rr(c, ext, reg);
    if (s) x64_u8(c->c, (uint8_t)imm); else x64_u32(c->c, (uint32_t)imm);
}
static void mov_i(C *c, int reg, int64_t v) {
    if (v >= 0 && v <= 0xffffffffLL) x64_mov_r32_imm32(c->c, reg, (uint32_t)v);
    else x64_mov_r64_imm64(c->c, reg, (uint64_t)v);
}
static void mov_rr(C *c, int d, int s) { if (d != s) x64_mov_r64_r64(c->c, d, s); }
static void load(C *c, int reg, int off) { x64_mov_r64_mem(c->c, reg, X64_RBP, off); }
static void store(C *c, int off, int reg) { x64_mov_mem_r64(c->c, X64_RBP, off, reg); }
static void fload(C *c, int x, int off) { x64_movsd_xmm_mem(c->c, x, X64_RBP, off); }
static void fstore(C *c, int off, int x) { x64_movsd_mem_xmm(c->c, X64_RBP, off, x); }
static void movapd(C *c, int d, int s) {
    if (d == s) return;
    x64_u8(c->c, 0x66); rex(c, 0, d, s); x64_u8(c->c, 0x0f); x64_u8(c->c, 0x28); rr(c, d, s);
}
static void xorpd(C *c, int d) {
    x64_u8(c->c, 0x66); rex(c, 0, d, d); x64_u8(c->c, 0x0f); x64_u8(c->c, 0x57); rr(c, d, d);
}
static const char *data(C *c, const void *bytes, size_t len);

static void fconst(C *c, int x, double d) {
    uint64_t bits;
    memcpy(&bits, &d, 8);
    if (!bits) { xorpd(c, x); return; }
    const char *k = NULL;
    for (int i = 0; i < c->nd && !k; i++)
        if (c->data[i].align == 8 && memcmp(c->data[i].bytes, &bits, 8) == 0) k = c->data[i].name;
    if (!k) {
        k = data(c, &bits, 8);
        c->data[c->nd - 1].align = 8;
    }
    x64_u8(c->c, 0xf2); rex(c, 0, x, 0); x64_u8(c->c, 0x0f); x64_u8(c->c, 0x10);
    x64_u8(c->c, (uint8_t)(0x05 | (x & 7) << 3));   /* movsd x, [rip+k] */
    size_t at = x64_here(c->c);
    x64_u32(c->c, 0);
    x64_fixup_symbol(c->c, at, k, 0);
}
static void lbl(C *c, int l) { x64_bind(c->c, l); }
static int label(C *c) { return x64_label(c->c); }
static void jmp_(C *c, int l) { x64_jmp(c->c, l); }
static void jcc(C *c, int cc, int l) { x64_jcc(c->c, cc, l); }

/* --------------------------------------------------------- data and stubs */

static const char *data(C *c, const void *bytes, size_t len) {
    if (c->nd == MAXD) no(c, "too much data");
    snprintf(c->dname[c->nd], sizeof(c->dname[0]), "agmt.fast.%d", c->nd);
    uint8_t *copy = malloc(len + 1);
    if (!copy) abort();
    memcpy(copy, bytes, len);
    copy[len] = 0;
    ElfData *d = &c->data[c->nd];
    d->name = c->dname[c->nd];
    d->bytes = copy;
    d->len = len + 1;
    d->align = 1;
    d->writable = 0;
    x64_define_data(c->c, d->name, c->nd);
    c->nd++;
    return d->name;
}

enum { K_ARITH, K_INDEX, K_AT, K_NEG };

/* A cold path, written after the function it belongs to. */
static int stub(C *c, int kind, const char *msg, int line) {
    if (c->ns == MAXS) no(c, "too many checks");
    Stub *s = &c->stub[c->ns++];
    s->kind = kind; s->msg = msg; s->line = line;
    s->label = label(c);
    s->back = -1;
    return s->label;
}

static void emit_stubs(C *c) {
    for (int i = 0; i < c->ns; i++) {
        Stub *s = &c->stub[i];
        lbl(c, s->label);
        if (s->kind == K_NEG) {      /* negative: rcx += len(rdx), else fail */
            x64_test_r64(c->c, X64_RCX, X64_RCX);
            jcc(c, X64_NS, s->line);             /* line holds the fail label */
            opm(c, 0x03, X64_RCX, X64_RDX, 8);
            jcc(c, X64_S, s->line);
            jmp_(c, s->back);
            continue;
        }
        const char *m = data(c, s->msg, strlen(s->msg));
        if (s->kind == K_ARITH) {
            x64_lea_r64_rip_symbol(c->c, X64_RDI, m);
            mov_i(c, X64_RSI, s->line);
            x64_call_symbol(c->c, "agm_rt_fail_arith");
        } else if (s->kind == K_INDEX) {
            /* The interpreter names the list error with the path of the
             * program and no line, the way the general tier does. */
            mov_i(c, X64_RDI, 0);
            x64_lea_r64_rip_symbol(c->c, X64_RSI, m);
            x64_call_symbol(c->c, "agm_rt_fail_at");
        } else {
            mov_i(c, X64_RDI, s->line);
            x64_lea_r64_rip_symbol(c->c, X64_RSI, m);
            x64_call_symbol(c->c, "agm_rt_fail_at");
        }
    }
    c->ns = 0;
}

/* ------------------------------------------------------------------- moves */

static int temp(C *c, int n) {
    int first = c->depth;
    c->depth += n;
    if (c->depth > c->maxdepth) c->maxdepth = c->depth;
    return first;
}
static int toff(C *c, int i) { return -(8 * c->npush + 8 * (c->nslots + i + 1)); }

static void spill(C *c) {
    for (int i = 0; i < c->cur->nv; i++) {
        Var *v = &c->cur->v[i];
        if (!caller_saved(v)) continue;
        if (is_flt(v->t)) fstore(c, v->off, v->reg);
        else store(c, v->off, v->reg);
    }
}
static void reload(C *c) {
    for (int i = 0; i < c->cur->nv; i++) {
        Var *v = &c->cur->v[i];
        if (!caller_saved(v)) continue;
        if (is_flt(v->t)) fload(c, v->reg, v->off);
        else load(c, v->reg, v->off);
    }
}
static void rt(C *c, const char *sym) { x64_call_symbol(c->c, sym); }

static void get(C *c, int reg, Var *v) {
    if (v->reg >= 0) mov_rr(c, reg, v->reg);
    else load(c, reg, v->off);
}
static void fget(C *c, int x, Var *v) {
    if (v->reg >= 0) movapd(c, x, v->reg);
    else fload(c, x, v->off);
}
/* The result registers (rax or xmm0) into a variable or a slot. */
static void put(C *c, Var *v) {
    if (is_flt(v->t)) {
        if (v->reg >= 0) movapd(c, v->reg, 0);
        else fstore(c, v->off, 0);
    } else {
        if (v->reg >= 0) mov_rr(c, v->reg, X64_RAX);
        else store(c, v->off, X64_RAX);
    }
}
static void keep(C *c, T t, int off) {
    if (is_flt(t)) fstore(c, off, 0);
    else store(c, off, X64_RAX);
}

static bool imm32(Node *n) {
    return n->kind == N_INT && n->ival >= INT32_MIN && n->ival <= INT32_MAX;
}

/* ------------------------------------------------------------- expressions */

static void ev(C *c, Node *n);
static void evf(C *c, Node *n);
static void br(C *c, Node *n, int target, bool when);

/* Loads through rax at most; touches no vector register. */
static bool simple_int(C *c, Node *n) {
    if (n->kind == N_INT || n->kind == N_BOOL) return true;
    return n->kind == N_NAME && !is_flt(ty(c, n));
}
static void sint(C *c, int reg, Node *n) {
    if (n->kind == N_NAME) get(c, reg, var(c, n->name));
    else mov_i(c, reg, n->ival);
}
/* The register that already holds the operand, or -1. */
static int home(C *c, Node *n) {
    return n->kind == N_NAME ? var(c, n->name)->reg : -1;
}

/* A double operand that can be loaded without touching xmm0. */
static bool simple_flt(C *c, Node *n) {
    if (n->kind == N_FLOAT || n->kind == N_INT) return true;
    if (n->kind == N_NAME) { T t = ty(c, n); return t == T_FLOAT || t == T_INT; }
    return n->kind == N_INDEX && ty(c, n) == T_FLOAT && simple_int(c, n->b);
}

/* The index is in rcx: check it and leave the element's address in rdx. */
static void address(C *c, Var *l, int line) {
    get(c, X64_RDX, l);                            /* also the cold path's base */
    int neg = stub(c, K_NEG, "", line);
    int ni = c->ns - 1;
    c->stub[ni].line = stub(c, K_INDEX, "list index out of range", line);
    c->stub[ni].back = label(c);
    opm(c, 0x3b, X64_RCX, X64_RDX, 8);             /* unsigned: rcx >= len */
    jcc(c, X64_AE, neg);
    lbl(c, c->stub[ni].back);
    x64_mov_r64_mem(c->c, X64_RDX, X64_RDX, 24);
    rex(c, 1, 0, X64_RCX); x64_u8(c->c, 0xc1); rr(c, 4, X64_RCX); x64_u8(c->c, 4);
    x64_add_r64(c->c, X64_RDX, X64_RCX);
}

static void element(C *c, Node *n) {
    if (simple_int(c, n->b)) sint(c, X64_RCX, n->b);
    else { ev(c, n->b); mov_rr(c, X64_RCX, X64_RAX); }
    address(c, var(c, n->a->name), n->line);
}

/* Returns the register holding a simple double operand (xmm1 if loaded). */
static int sflt(C *c, int x, Node *n) {
    if (n->kind == N_FLOAT) fconst(c, x, n->fval);
    else if (n->kind == N_INT) fconst(c, x, (double)n->ival);
    else if (n->kind == N_INDEX) {
        element(c, n);
        x64_movsd_xmm_mem(c->c, x, X64_RDX, 0);
    } else {
        Var *v = var(c, n->name);
        if (v->t == T_FLOAT) {
            if (v->reg >= 0) return v->reg;
            fload(c, x, v->off);
        } else {
            get(c, X64_RAX, v);
            xorpd(c, x);
            x64_cvtsi2sd(c->c, x, X64_RAX);
        }
    }
    return x;
}

/* Two doubles: the left in *a, the right in *b. */
static void fpair(C *c, Node *l, Node *r, int *a, int *b) {
    if (simple_flt(c, r)) {
        int h = -1;
        if (l->kind == N_NAME && ty(c, l) == T_FLOAT) h = home(c, l);
        if (h < 0) { evf(c, l); h = 0; }
        *a = h;
        *b = sflt(c, 1, r);
    } else {
        int t = temp(c, 1);
        evf(c, l);
        fstore(c, toff(c, t), 0);
        evf(c, r);
        movapd(c, 1, 0);
        fload(c, 0, toff(c, t));
        c->depth = t;
        *a = 0;
        *b = 1;
    }
}

static void farith(C *c, int op, int d, int s) {
    if (op == 0) x64_addsd(c->c, d, s);
    else if (op == 1) x64_subsd(c->c, d, s);
    else if (op == 2) x64_mulsd(c->c, d, s);
    else x64_divsd(c->c, d, s);
}

static void zero_check(C *c, int x, int line) {
    x64_movq_r64_xmm(c->c, X64_RAX, x);
    x64_add_r64(c->c, X64_RAX, X64_RAX);           /* +0.0 and -0.0 */
    jcc(c, X64_E, stub(c, K_ARITH, "division by zero", line));
}

static void fbinop(C *c, Node *n) {
    Node *l = n->a, *r = n->b;
    int op = n->op, s;
    bool safe = op != 3 || (r->kind == N_FLOAT && r->fval != 0.0) ||
                (r->kind == N_INT && r->ival != 0);
    bool lpure = l->kind == N_FLOAT || l->kind == N_INT ||
                 (l->kind == N_NAME && simple_flt(c, l));
    /* 2x is x + x, exactly, and the add is the shorter of the two */
    if (op == 2) {
        Node *x = (l->kind == N_FLOAT && l->fval == 2.0) ? r :
                  (r->kind == N_FLOAT && r->fval == 2.0) ? l : NULL;
        if (x) { evf(c, x); x64_addsd(c->c, 0, 0); return; }
    }
    if (simple_flt(c, r)) {
        evf(c, l);
        s = sflt(c, 1, r);
    } else if (lpure) {
        evf(c, r);
        if (op == 0 || op == 2) s = sflt(c, 1, l);
        else {
            movapd(c, 1, 0);
            movapd(c, 0, sflt(c, 0, l));
            s = 1;
        }
    } else {
        int a, b;
        fpair(c, l, r, &a, &b);
        s = b;
    }
    if (!safe) zero_check(c, s, n->line);
    farith(c, op, 0, s);
}

static void jo(C *c, int op, int line) {
    static const char *const M[] = { "integer overflow in '+'",
        "integer overflow in '-'", "integer overflow in '*'" };
    jcc(c, X64_O, stub(c, K_ARITH, M[op], line));
}

static void iarith(C *c, int op, int d, int s, int line) {
    if (op == 0) x64_add_r64(c->c, d, s);
    else if (op == 1) x64_sub_r64(c->c, d, s);
    else x64_imul_r64(c->c, d, s);
    jo(c, op, line);
}

static void iarith_imm(C *c, int op, int d, int32_t v, int line) {
    if (op == 2) {
        rex(c, 1, d, d); x64_u8(c->c, 0x69); rr(c, d, d); x64_u32(c->c, (uint32_t)v);
    } else alu_i(c, op == 0 ? A_ADD : A_SUB, d, v);
    jo(c, op, line);
}

/* rax = left, rcx (or the returned register) = right. */
static int ipair(C *c, Node *l, Node *r) {
    if (simple_int(c, r)) {
        ev(c, l);
        int h = home(c, r);
        if (h >= 0) return h;
        if (r->kind == N_NAME) get(c, X64_RCX, var(c, r->name));
        else mov_i(c, X64_RCX, r->ival);
        return X64_RCX;
    }
    int t = temp(c, 1);
    ev(c, l);
    store(c, toff(c, t), X64_RAX);
    ev(c, r);
    mov_rr(c, X64_RCX, X64_RAX);
    load(c, X64_RAX, toff(c, t));
    c->depth = t;
    return X64_RCX;
}

static void ibinop(C *c, Node *n) {
    int op = n->op;
    if (op <= 2) {
        if (imm32(n->b)) {
            ev(c, n->a);
            iarith_imm(c, op, X64_RAX, (int32_t)n->b->ival, n->line);
        } else if (op != 1 && !simple_int(c, n->b)) {
            int t = temp(c, 1);
            ev(c, n->a);
            store(c, toff(c, t), X64_RAX);
            ev(c, n->b);
            if (op == 0) opm(c, 0x03, X64_RAX, X64_RBP, toff(c, t));
            else { rex(c, 1, X64_RAX, X64_RBP); x64_u8(c->c, 0x0f); x64_u8(c->c, 0xaf);
                   mem(c, X64_RAX, X64_RBP, toff(c, t)); }
            jo(c, op, n->line);
            c->depth = t;
        } else {
            int s = ipair(c, n->a, n->b);
            iarith(c, op, X64_RAX, s, n->line);
        }
        return;
    }
    mov_rr(c, X64_RCX, ipair(c, n->a, n->b));
    bool safe = n->b->kind == N_INT && n->b->ival != 0 && n->b->ival != -1;
    int done = label(c);
    if (!safe) {
        x64_test_r64(c->c, X64_RCX, X64_RCX);
        jcc(c, X64_E, stub(c, K_ARITH, "division by zero", n->line));
        int ordinary = label(c);
        alu_i(c, A_CMP, X64_RCX, -1);              /* idiv traps on MIN / -1 */
        jcc(c, X64_NE, ordinary);
        if (op == 4) {
            x64_neg_r64(c->c, X64_RAX);
            jcc(c, X64_O, stub(c, K_ARITH, "integer overflow in '//'", n->line));
        } else mov_i(c, X64_RAX, 0);
        jmp_(c, done);
        lbl(c, ordinary);
    }
    int exact = label(c);
    x64_cqo(c->c);
    x64_idiv_r64(c->c, X64_RCX);
    x64_test_r64(c->c, X64_RDX, X64_RDX);
    jcc(c, X64_E, exact);
    if (op == 4) {
        x64_xor_r64(c->c, X64_RDX, X64_RCX);       /* signs differ? */
        jcc(c, X64_NS, exact);
        alu_i(c, A_SUB, X64_RAX, 1);
    } else {
        mov_rr(c, X64_RAX, X64_RDX);
        x64_xor_r64(c->c, X64_RAX, X64_RCX);
        int same = label(c);
        jcc(c, X64_NS, same);
        x64_add_r64(c->c, X64_RDX, X64_RCX);
        lbl(c, same);
    }
    lbl(c, exact);
    if (op == 5) mov_rr(c, X64_RAX, X64_RDX);
    lbl(c, done);
}

/* A float function body can guard a call inline: the callee begins with
 * `if test: return value`, both free of calls. */
static bool cheap(Fn *f, Node *n) {
    if (!n) return false;
    switch (n->kind) {
        case N_INT: case N_FLOAT: case N_BOOL: return true;
        case N_NAME: { int i = var_index(f, n->name); return i >= 0 && i < f->nparams; }
        case N_BINOP: return n->op <= 2 && cheap(f, n->a) && cheap(f, n->b);
        case N_UNOP: return n->op == 1 && cheap(f, n->a);
        case N_COMPARE: case N_AND: case N_OR: return cheap(f, n->a) && cheap(f, n->b);
        default: return false;
    }
}

static const int AREG[] = { X64_RDI, X64_RSI, X64_RDX, X64_RCX, X64_R8, X64_R9 };

static void call_user(C *c, Fn *u, Node *n) {
    Stmt *g = u->nbody ? u->body[0] : NULL;
    bool guarded = g && g->kind == S_IF && !g->norelse && g->nbody == 1 &&
        g->body[0]->kind == S_RETURN && cheap(u, g->expr) && cheap(u, g->body[0]->expr);
    /* rdi is free when the caller keeps no integer variable in it */
    bool direct = n->nkids == 1 && !is_flt(u->v[0].t);
    for (int i = 0; i < c->cur->nv; i++)
        if (c->cur->v[i].reg == X64_RDI && !is_flt(c->cur->v[i].t)) direct = false;
    int base = temp(c, n->nkids);
    for (int i = 0; i < n->nkids; i++) {
        ev(c, n->kids[i]);
        if (direct) mov_rr(c, X64_RDI, X64_RAX);
        else keep(c, u->v[i].t, toff(c, base + i));
    }
    int done = label(c);
    if (guarded) {
        /* the parameters live in the argument slots while the guard runs */
        static Fn shadow;
        shadow = *u;
        shadow.nv = u->nparams;
        for (int i = 0; i < u->nparams; i++) {
            shadow.v[i].reg = direct ? X64_RDI : -1;
            shadow.v[i].off = toff(c, base + i);
        }
        Fn *caller = c->cur;
        int full = label(c);
        c->cur = &shadow;
        br(c, g->expr, full, false);
        ev(c, g->body[0]->expr);
        jmp_(c, done);
        c->cur = caller;
        lbl(c, full);
    }
    spill(c);
    if (!direct)
        for (int i = 0; i < n->nkids; i++) load(c, AREG[i], toff(c, base + i));
    x64_call_label(c->c, u->label);
    reload(c);
    lbl(c, done);
    c->depth = base;
}

static void append(C *c, Var *l, int value_off, T vt) {
    int slow = label(c), done = label(c);
    int tag = vt == T_INT ? NT_INT : NT_FLOAT;
    get(c, X64_RDX, l);
    x64_mov_r64_mem(c->c, X64_RCX, X64_RDX, 8);
    opm(c, 0x3b, X64_RCX, X64_RDX, 16);
    jcc(c, X64_AE, slow);
    x64_mov_r64_mem(c->c, X64_RAX, X64_RDX, 24);
    rex(c, 1, 0, X64_RCX); x64_u8(c->c, 0xc1); rr(c, 4, X64_RCX); x64_u8(c->c, 4);
    x64_add_r64(c->c, X64_RAX, X64_RCX);
    load(c, X64_RCX, value_off);
    x64_mov_mem_r64(c->c, X64_RAX, 0, X64_RCX);
    x64_mov_m64_imm32(c->c, X64_RAX, 8, (uint32_t)tag);
    opm(c, 0xff, 0, X64_RDX, 8);                   /* inc len */
    jmp_(c, done);
    lbl(c, slow);
    spill(c);
    get(c, X64_RAX, l);
    load(c, X64_RDX, value_off);
    mov_i(c, X64_RCX, tag);
    mov_rr(c, X64_RDI, X64_RAX);
    mov_i(c, X64_RSI, NT_LIST);
    rt(c, "agm_rt_list_append");
    reload(c);
    lbl(c, done);
}

static void print(C *c, Node *n) {
    int k = n->nkids, base = temp(c, 2 * k + 1);
    int first = toff(c, base + 2 * k);             /* the lowest address */
    for (int i = 0; i < k; i++) {
        Node *a = n->kids[i];
        int p = first + 16 * i;
        if (a->kind == N_STR) {
            const char *s = a->sval ? a->sval : "";
            const char *d = data(c, s, strlen(s));
            spill(c);
            x64_lea_r64_rip_symbol(c->c, X64_RDI, d);
            mov_i(c, X64_RSI, (int64_t)strlen(s));
            rt(c, "agm_rt_str_new");
            reload(c);
            store(c, p, X64_RAX);
            store(c, p + 8, X64_RDX);
            continue;
        }
        T t = ty(c, a);
        ev(c, a);
        keep(c, t, p);
        x64_mov_m64_imm32(c->c, X64_RBP, p + 8, t == T_INT ? NT_INT :
            t == T_BOOL ? NT_BOOL : is_list(t) ? NT_LIST : NT_FLOAT);
        if (t == T_SUM) {
            int real = label(c);
            x64_mov_r64_imm64(c->c, X64_RAX, SUM_EMPTY);
            opm(c, 0x39, X64_RAX, X64_RBP, p);
            jcc(c, X64_NE, real);
            x64_mov_m64_imm32(c->c, X64_RBP, p, 0);
            x64_mov_m64_imm32(c->c, X64_RBP, p + 8, NT_INT);
            lbl(c, real);
        }
    }
    spill(c);
    x64_lea_r64(c->c, X64_RDI, X64_RBP, first);
    mov_i(c, X64_RSI, k);
    rt(c, "agm_rt_print");
    reload(c);
    c->depth = base;
}

/* Emits the call of a rewritten parallel loop. The arguments are laid out
 * in the AgmParFastArgs shape on the stack and the runner is called with
 * their address; for a collected loop the list of results comes back in
 * rax, which the caller stores as the value of the assignment. */
static void emit_par_call(C *c, Node *n, int collect) {
    Fn *u = user_fn(c, n->kids[0]->name);
    if (!u) no(c, "a parallel worker that is not a function");
    if (collect && u->ret != T_INT && u->ret != T_FLOAT && u->ret != T_SUM)
        no(c, "a parallel loop that returns a value the runner cannot carry");
    int tag = (u->ret == T_INT) ? NT_INT : NT_FLOAT;
    int ncap = n->nkids - 3;
    if (ncap > 5) no(c, "a parallel loop with too many captured values");

    /* The arguments are laid out as an AgmParFastArgs on the stack. The
     * temp slots run downwards from the base, so the base pointer is the
     * lowest slot: the fields then climb back up through slots that are all
     * below the locals, and `spill` cannot reach them. */
    int nb = 5 + 2 * ncap;
    int base = temp(c, nb);
    int o = toff(c, base + nb - 1);
    x64_lea_r64_rip_label(c->c, X64_RAX, u->label);
    store(c, o, X64_RAX);                       /* fn */
    x64_mov_m64_imm32(c->c, X64_RBP, o + 8, (uint32_t)tag);
    ev(c, n->kids[1]);
    store(c, o + 16, X64_RAX);                  /* start */
    ev(c, n->kids[2]);
    store(c, o + 24, X64_RAX);                  /* count */
    x64_mov_m64_imm32(c->c, X64_RBP, o + 32, (uint32_t)ncap);
    for (int i = 0; i < ncap; i++) {
        Node *cap = n->kids[3 + i];
        T ct = ty(c, cap);
        int co = o + 40 + 16 * i;
        ev(c, cap);
        if (ct == T_FLOAT || ct == T_SUM) {
            x64_movsd_mem_xmm(c->c, X64_RBP, co, 0);
            x64_mov_m64_imm32(c->c, X64_RBP, co + 8, NT_FLOAT);
        } else {
            store(c, co, X64_RAX);
            x64_mov_m64_imm32(c->c, X64_RBP, co + 8,
                ct == T_BOOL ? NT_BOOL : is_list(ct) ? NT_LIST : NT_INT);
        }
    }
    spill(c);
    x64_lea_r64(c->c, X64_RDI, X64_RBP, o);
    rt(c, collect ? "agm_rt_par_collect_fast" : "agm_rt_par_run_fast");
    reload(c);
    c->depth = base;
}

static void ev_call(C *c, Node *n) {
    Node *f = n->a;
    if (f->kind == N_ATTR) {
        Var *l = var(c, f->a->name);
        T vt = ty(c, n->kids[0]);
        if (l->fused) {
            ev(c, n->kids[0]);
            x64_u8(c->c, 0xf2); x64_u8(c->c, 0x0f); x64_u8(c->c, 0x58);
            mem(c, 0, X64_RBP, l->off);                 /* addsd xmm0, total */
            fstore(c, l->off, 0);
            opm(c, 0x81, A_ADD, X64_RBP, l->count); x64_u32(c->c, 1);
            return;
        }
        int t = temp(c, 1);
        ev(c, n->kids[0]);
        keep(c, vt, toff(c, t));
        append(c, l, toff(c, t), vt);
        c->depth = t;
        return;
    }
    if (f->kind == N_NAME &&
        (strcmp(f->name, "__agm_par_collect") == 0 ||
         strcmp(f->name, "__agm_par_run") == 0)) {
        emit_par_call(c, n, strcmp(f->name, "__agm_par_collect") == 0);
        return;
    }
    Fn *u = user_fn(c, f->name);
    if (u) { call_user(c, u, n); return; }
    if (strcmp(f->name, "print") == 0) { print(c, n); return; }
    Node *a = n->kids[0];
    if (strcmp(f->name, "len") == 0) {
        ev(c, a);
        x64_mov_r64_mem(c->c, X64_RAX, X64_RAX, 8);
    } else if (strcmp(f->name, "float") == 0) {
        evf(c, a);
    } else if (strcmp(f->name, "int") == 0) {
        ev(c, a);
    } else {                                        /* sum of floats */
        int empty = label(c), loop = label(c), done = label(c);
        Var *v = fused(c, a);
        if (v) {
            fload(c, 0, v->off);
            opm(c, 0x81, A_CMP, X64_RBP, v->count); x64_u32(c->c, 0);
            jcc(c, X64_NE, done);
            x64_mov_r64_imm64(c->c, X64_RAX, SUM_EMPTY);
            x64_movq_xmm_r64(c->c, 0, X64_RAX);
            lbl(c, done);
            return;
        }
        ev(c, a);
        x64_mov_r64_mem(c->c, X64_RCX, X64_RAX, 8);
        x64_mov_r64_mem(c->c, X64_RDX, X64_RAX, 24);
        x64_test_r64(c->c, X64_RCX, X64_RCX);
        jcc(c, X64_E, empty);
        xorpd(c, 0);
        lbl(c, loop);
        x64_u8(c->c, 0xf2); x64_u8(c->c, 0x0f); x64_u8(c->c, 0x58);
        mem(c, 0, X64_RDX, 0);                      /* addsd xmm0, [rdx] */
        alu_i(c, A_ADD, X64_RDX, 16);
        alu_i(c, A_SUB, X64_RCX, 1);
        jcc(c, X64_NE, loop);
        jmp_(c, done);
        lbl(c, empty);
        x64_mov_r64_imm64(c->c, X64_RAX, SUM_EMPTY);
        x64_movq_xmm_r64(c->c, 0, X64_RAX);
        lbl(c, done);
    }
}

/* The value as a double in xmm0. */
static void evf(C *c, Node *n) {
    T t = ty(c, n);
    if (t == T_INT) {
        if (n->kind == N_INT) { fconst(c, 0, (double)n->ival); return; }
        ev(c, n);
        xorpd(c, 0);
        x64_cvtsi2sd(c->c, 0, X64_RAX);
        return;
    }
    ev(c, n);
    if (t == T_SUM) {
        int real = label(c);
        x64_movq_r64_xmm(c->c, X64_RCX, 0);
        x64_mov_r64_imm64(c->c, X64_RAX, SUM_EMPTY);
        x64_cmp_r64(c->c, X64_RCX, X64_RAX);
        jcc(c, X64_NE, real);
        xorpd(c, 0);
        lbl(c, real);
    }
}

/* The value in rax, or in xmm0 for a float. */
static void ev(C *c, Node *n) {
    T t = ty(c, n);
    if (t == T_BOT) no(c, "a type that stayed unknown");
    switch (n->kind) {
        case N_INT: case N_BOOL: mov_i(c, X64_RAX, n->ival); return;
        case N_FLOAT: fconst(c, 0, n->fval); return;
        case N_NAME:
            if (is_flt(t)) fget(c, 0, var(c, n->name));
            else get(c, X64_RAX, var(c, n->name));
            return;
        case N_BINOP:
            if (t == T_INT) ibinop(c, n);
            else fbinop(c, n);
            return;
        case N_UNOP:
            if (n->op == 1) break;
            ev(c, n->a);
            if (n->op == 0) {
                if (t == T_INT) {
                    x64_neg_r64(c->c, X64_RAX);
                    jcc(c, X64_O, stub(c, K_ARITH, "integer overflow in '-'", n->line));
                } else {
                    x64_movq_r64_xmm(c->c, X64_RAX, 0);
                    x64_mov_r64_imm64(c->c, X64_RCX, 1ULL << 63);
                    x64_xor_r64(c->c, X64_RAX, X64_RCX);
                    x64_movq_xmm_r64(c->c, 0, X64_RAX);
                }
            }
            return;
        case N_COND: {
            int other = label(c), end = label(c);
            br(c, n->c, other, false);
            ev(c, n->a);
            jmp_(c, end);
            lbl(c, other);
            ev(c, n->b);
            lbl(c, end);
            return;
        }
        case N_LIST: {
            int s = temp(c, 2);
            Var l = { "", t, -1, toff(c, s), 0, false, false, 0 };
            spill(c);
            rt(c, "agm_rt_list_new");
            reload(c);
            store(c, l.off, X64_RAX);
            for (int i = 0; i < n->nkids; i++) {
                T vt = ty(c, n->kids[i]);
                ev(c, n->kids[i]);
                keep(c, vt, toff(c, s + 1));
                append(c, &l, toff(c, s + 1), vt);
            }
            load(c, X64_RAX, l.off);
            c->depth = s;
            return;
        }
        case N_INDEX:
            element(c, n);
            if (t == T_FLOAT) x64_movsd_xmm_mem(c->c, 0, X64_RDX, 0);
            else x64_mov_r64_mem(c->c, X64_RAX, X64_RDX, 0);
            return;
        case N_CALL: ev_call(c, n); return;
        case N_COMPARE: case N_AND: case N_OR: break;
        default: no(c, "an unsupported expression");
    }
    int f = label(c), end = label(c);
    br(c, n, f, false);
    mov_i(c, X64_RAX, 1);
    jmp_(c, end);
    lbl(c, f);
    mov_i(c, X64_RAX, 0);
    lbl(c, end);
}

/* Jumps to target when the truth of n equals `when`. */
static void br(C *c, Node *n, int target, bool when) {
    if (n->kind == N_BOOL) {
        if ((n->ival != 0) == when) jmp_(c, target);
        return;
    }
    if (n->kind == N_UNOP && n->op == 1) { br(c, n->a, target, !when); return; }
    if (n->kind == N_AND || n->kind == N_OR) {
        if ((n->kind == N_OR) == when) {
            br(c, n->a, target, when);
            br(c, n->b, target, when);
        } else {
            int skip = label(c);
            br(c, n->a, skip, !when);
            br(c, n->b, target, when);
            lbl(c, skip);
        }
        return;
    }
    if (n->kind == N_COMPARE) {
        T ta = ty(c, n->a), tb = ty(c, n->b);
        int op = n->op;
        if (!is_flt(ta) && !is_flt(tb)) {
            static const int CC[] = { X64_L, X64_LE, X64_G, X64_GE, X64_E, X64_NE };
            int h = home(c, n->a);
            if (h >= 0 && imm32(n->b)) alu_i(c, A_CMP, h, (int32_t)n->b->ival);
            else if (h >= 0 && home(c, n->b) >= 0) x64_cmp_r64(c->c, h, home(c, n->b));
            else if (n->a->kind == N_NAME && imm32(n->b)) {
                opm(c, 0x81, A_CMP, X64_RBP, var(c, n->a->name)->off);
                x64_u32(c->c, (uint32_t)(int32_t)n->b->ival);
            }
            else if (imm32(n->b)) { ev(c, n->a); alu_i(c, A_CMP, X64_RAX, (int32_t)n->b->ival); }
            else { int s = ipair(c, n->a, n->b); x64_cmp_r64(c->c, X64_RAX, s); }
            jcc(c, when ? CC[op] : CC[op] ^ 1, target);
            return;
        }
        int a, b;
        fpair(c, n->a, n->b, &a, &b);
        if (op < 4) {
            /* reversed for < and <= so that a NaN is false */
            if (op < 2) x64_ucomisd(c->c, b, a);
            else x64_ucomisd(c->c, a, b);
            int cc = (op == 0 || op == 2) ? X64_A : X64_AE;
            jcc(c, when ? cc : cc ^ 1, target);
            return;
        }
        x64_ucomisd(c->c, a, b);
        if ((op == 4) == when) {                   /* jump if equal */
            int skip = label(c);
            jcc(c, X64_P, skip);
            jcc(c, X64_E, target);
            lbl(c, skip);
        } else {
            jcc(c, X64_NE, target);
            jcc(c, X64_P, target);
        }
        return;
    }
    T t = ty(c, n);
    int cc = when ? X64_NE : X64_E;
    if (is_flt(t)) {
        evf(c, n);
        x64_movq_r64_xmm(c->c, X64_RAX, 0);
        x64_add_r64(c->c, X64_RAX, X64_RAX);
    } else {
        ev(c, n);
        if (is_list(t)) x64_mov_r64_mem(c->c, X64_RAX, X64_RAX, 8);
        x64_test_r64(c->c, X64_RAX, X64_RAX);
    }
    jcc(c, cc, target);
}

/* -------------------------------------------------------------- statements */

static void block(C *c, Stmt **body, int n);

static void release(C *c, Var *v) {
    int none = label(c);
    get(c, X64_RAX, v);
    x64_test_r64(c->c, X64_RAX, X64_RAX);
    jcc(c, X64_E, none);
    spill(c);
    mov_rr(c, X64_RDI, X64_RAX);
    mov_i(c, X64_RSI, NT_LIST);
    rt(c, "agm_release");
    reload(c);
    lbl(c, none);
}

static bool mentions(Node *n, const char *name) {
    if (!n) return false;
    if (n->kind == N_NAME && strcmp(n->name, name) == 0) return true;
    for (int i = 0; i < n->nkids; i++)
        if (mentions(n->kids[i], name)) return true;
    return mentions(n->a, name) || mentions(n->b, name) || mentions(n->c, name);
}

static void assign(C *c, Var *v, Node *e) {
    if (v->fused) {
        x64_mov_m64_imm32(c->c, X64_RBP, v->off, 0);
        x64_mov_m64_imm32(c->c, X64_RBP, v->count, 0);
        return;
    }
    if (v->owned) {
        int t = temp(c, 1);
        ev(c, e);
        store(c, toff(c, t), X64_RAX);
        release(c, v);
        load(c, X64_RAX, toff(c, t));
        put(c, v);
        c->depth = t;
        return;
    }
    /* x = x + k, in place */
    if (v->reg >= 0 && v->t == T_INT && e->kind == N_BINOP && e->op <= 2 &&
        e->a->kind == N_NAME && var(c, e->a->name) == v) {
        if (imm32(e->b)) { iarith_imm(c, e->op, v->reg, (int32_t)e->b->ival, e->line); return; }
        if (home(c, e->b) >= 0) { iarith(c, e->op, v->reg, home(c, e->b), e->line); return; }
    }
    if (v->reg >= 0 && v->t == T_INT && e->kind == N_BINOP && e->op <= 1 &&
        e->a->kind == N_NAME && home(c, e->a) >= 0 && !mentions(e->b, v->name) &&
        (imm32(e->b) || home(c, e->b) >= 0)) {
        mov_rr(c, v->reg, home(c, e->a));
        if (imm32(e->b)) iarith_imm(c, e->op, v->reg, (int32_t)e->b->ival, e->line);
        else iarith(c, e->op, v->reg, home(c, e->b), e->line);
        return;
    }
    if (v->reg >= 0 && v->t == T_FLOAT && e->kind == N_BINOP && e->op == 0 &&
        e->a->kind == N_NAME && var(c, e->a->name) == v && ty(c, e->b) == T_FLOAT) {
        evf(c, e->b);
        x64_addsd(c->c, v->reg, 0);
        return;
    }
    if (v->reg >= 0 && v->t == T_FLOAT && e->kind == N_BINOP && e->op <= 2 &&
        e->a->kind == N_NAME && ty(c, e->a) == T_FLOAT && simple_flt(c, e->b) &&
        !mentions(e->b, v->name)) {
        fget(c, v->reg, var(c, e->a->name));
        farith(c, e->op, v->reg, sflt(c, 1, e->b));
        return;
    }
    ev(c, e);
    put(c, v);
}

static void align_loop(C *c) {
    size_t here = x64_here(c->c);
    while (here++ % 16) x64_u8(c->c, 0x90);
}

/* ------------------------------------------------------------ eight lanes */

/* `while v < n:` whose iterations are independent (but for integer sums) runs
 * eight at a time on AVX-512, inner loops and their breaks under a mask. Every
 * float operation is the scalar one, so the results are bit for bit the same. */
#define NPRIV 24
typedef struct {
    Stmt *loop;
    const char *v;              /* the induction variable */
    int nr;                     /* registers 10.. in use */
    struct { const char *name; uint64_t bits; int flt, reg, priv; } r[NPRIV];
    const char *red[8];
    int nred;
    const char *div[8];         /* invariant divisors, tested on entry */
    int ndiv, slot;
    bool ok;
} Vec;

enum { Z_OUT = 1, Z_ACT = 2, Z_CMP = 3, Z_LANES = 8, Z_V = 9, Z_FIRST = 10 };

static bool is_name(Node *n, const char *s) { return n && n->kind == N_NAME && !strcmp(n->name, s); }

static int vfind(Vec *x, const char *name, uint64_t bits, int flt) {
    for (int i = 0; i < x->nr; i++)
        if (x->r[i].flt == flt && (name ? x->r[i].name && !strcmp(x->r[i].name, name)
                                        : !x->r[i].name && x->r[i].bits == bits))
            return i;
    return -1;
}
static int vadd(Vec *x, const char *name, uint64_t bits, int flt, int priv) {
    int i = vfind(x, name, bits, flt);
    if (i >= 0) return i;
    if (x->nr == NPRIV - 2) { x->ok = false; return 0; }
    i = x->nr++;
    x->r[i].name = name; x->r[i].bits = bits; x->r[i].flt = flt;
    x->r[i].priv = priv; x->r[i].reg = Z_FIRST + i;
    return i;
}
static int vpriv(Vec *x, const char *name) {
    for (int i = 0; i < x->nr; i++)
        if (x->r[i].priv && !strcmp(x->r[i].name, name)) return i;
    return -1;
}
static uint64_t dbits(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }

/* Is `name` assigned anywhere in these statements? */
static bool assigns(Stmt **b, int n, const char *name) {
    for (int i = 0; i < n; i++) {
        if (b[i]->target && is_name(b[i]->target, name)) return true;
        if (assigns(b[i]->body, b[i]->nbody, name) ||
            assigns(b[i]->orelse, b[i]->norelse, name)) return true;
    }
    return false;
}
/* Is `name` mentioned outside the loop `skip`? */
static bool used_outside(Stmt **b, int n, Stmt *skip, const char *name) {
    for (int i = 0; i < n; i++) {
        Stmt *s = b[i];
        if (s == skip || s->kind == S_DEF) continue;
        if (mentions(s->expr, name) || mentions(s->expr2, name) || mentions(s->target, name) ||
            used_outside(s->body, s->nbody, skip, name) ||
            used_outside(s->orelse, s->norelse, skip, name)) return true;
    }
    return false;
}

/* Registers every leaf of an expression, as float or int. */
static void vscan(C *c, Vec *x, Node *n, int flt, uint32_t have, int depth) {
    if (depth > 6) { x->ok = false; return; }
    if (n->kind == N_INT) vadd(x, NULL, flt ? dbits((double)n->ival) : (uint64_t)n->ival, flt, 0);
    else if (n->kind == N_FLOAT && flt) vadd(x, NULL, dbits(n->fval), 1, 0);
    else if (n->kind == N_NAME) {
        T t = ty(c, n);
        if (t != T_INT && t != T_FLOAT) { x->ok = false; return; }
        if (is_name(n, x->v)) return;
        if (assigns(x->loop->body, x->loop->nbody, n->name)) {
            int p = vpriv(x, n->name);
            if (p < 0 || !(have >> p & 1)) x->ok = false;       /* carried over */
        } else vadd(x, n->name, 0, flt, 0);
    } else if (n->kind == N_BINOP && n->op <= 3 && flt && ty(c, n) == T_FLOAT) {
        vscan(c, x, n->a, 1, have, depth + 1);
        vscan(c, x, n->b, 1, have, depth + 1);
        if (n->op == 3) {
            Node *d = n->b;
            if ((d->kind == N_FLOAT && d->fval != 0) || (d->kind == N_INT && d->ival != 0)) return;
            if (d->kind == N_NAME && !is_name(d, x->v) &&
                !assigns(x->loop->body, x->loop->nbody, d->name) && x->ndiv < 8)
                x->div[x->ndiv++] = d->name;
            else x->ok = false;
        }
    } else x->ok = false;
}
static void vcond(C *c, Vec *x, Node *n, uint32_t have) {
    if (n->kind != N_COMPARE || n->op > 5) { x->ok = false; return; }
    T a = ty(c, n->a), b = ty(c, n->b);
    int flt = a == T_FLOAT || b == T_FLOAT;
    if ((a != T_INT && a != T_FLOAT) || (b != T_INT && b != T_FLOAT)) { x->ok = false; return; }
    vscan(c, x, n->a, flt, have, 1);
    vscan(c, x, n->b, flt, have, 1);
}
/* `k = k + 1` */
static bool is_step(Stmt *s, const char *k) {
    if (s->kind == S_AUGASSIGN)
        return is_name(s->target, k) && s->op == 0 && s->expr2->kind == N_INT && s->expr2->ival == 1;
    return s->kind == S_ASSIGN && is_name(s->target, k) && s->expr->kind == N_BINOP &&
        s->expr->op == 0 && is_name(s->expr->a, k) && s->expr->b->kind == N_INT &&
        s->expr->b->ival == 1;
}
/* `v < bound` with an invariant integer bound */
static const char *counted(C *c, Vec *x, Node *n) {
    if (n->kind != N_COMPARE || n->op != 0 || n->a->kind != N_NAME || ty(c, n->a) != T_INT ||
        ty(c, n->b) != T_INT) return NULL;
    if (!(n->b->kind == N_INT || (n->b->kind == N_NAME &&
          !assigns(x->loop->body, x->loop->nbody, n->b->name)))) return NULL;
    return n->a->name;
}

static uint32_t vassign(C *c, Vec *x, Stmt *s, uint32_t have) {
    if (s->kind != S_ASSIGN || s->target->kind != N_NAME) { x->ok = false; return have; }
    const char *name = s->target->name;
    T t = var(c, name)->t;
    if ((t != T_INT && t != T_FLOAT) || !strcmp(name, x->v) ||
        used_outside(c->cur->body, c->cur->nbody, x->loop, name)) { x->ok = false; return have; }
    if (t == T_INT && s->expr->kind != N_INT) { x->ok = false; return have; }
    vscan(c, x, s->expr, t == T_FLOAT, have, 1);
    int p = vadd(x, name, 0, t == T_FLOAT, 1);
    return have | 1u << p;
}

static bool vplan(C *c, Vec *x, Stmt *w) {
    x->loop = w;
    x->ok = true;
    if (w->nbody < 2 || w->norelse || !(x->v = counted(c, x, w->expr)) ||
        !is_step(w->body[w->nbody - 1], x->v)) return false;
    vcond(c, x, w->expr, 0);
    uint32_t have = 0;
    for (int i = 0; i < w->nbody - 1 && x->ok; i++) {
        Stmt *s = w->body[i];
        /* r = r + e, with r touched by nothing else in the loop */
        const char *r = s->target && s->target->kind == N_NAME ? s->target->name : NULL;
        Node *e = NULL;
        if (s->kind == S_AUGASSIGN && s->op == 0) e = s->expr2;
        else if (s->kind == S_ASSIGN && r && s->expr->kind == N_BINOP && s->expr->op == 0 &&
                 is_name(s->expr->a, r)) e = s->expr->b;
        if (e && r && var(c, r)->t == T_INT && strcmp(r, x->v) && vpriv(x, r) < 0) {
            int uses = 0;
            for (int k = 0; k < w->nbody; k++) {
                Stmt *o = w->body[k];
                if (o != s && (mentions(o->expr, r) || mentions(o->expr2, r) ||
                    mentions(o->target, r) || assigns(o->body, o->nbody, r) ||
                    used_outside(o->body, o->nbody, NULL, r))) uses++;
            }
            if (uses || mentions(e, r) || x->nred == 8 || ty(c, e) != T_INT ||
                (e->kind != N_NAME && e->kind != N_INT)) { x->ok = false; break; }
            x->red[x->nred++] = r;
            vscan(c, x, e, 0, have, 1);
        } else if (s->kind == S_WHILE) {
            const char *k = counted(c, x, s->expr);
            if (!k || s->norelse || s->nbody < 1 || vpriv(x, k) < 0 || !(have >> vpriv(x, k) & 1) ||
                !is_step(s->body[s->nbody - 1], k)) { x->ok = false; break; }
            vcond(c, x, s->expr, have);
            vadd(x, NULL, 1, 0, 0);
            uint32_t in = have;
            for (int j = 0; j < s->nbody - 1 && x->ok; j++) {
                Stmt *t = s->body[j];
                if (t->kind == S_IF && !t->norelse && t->nbody == 1 && t->body[0]->kind == S_BREAK)
                    vcond(c, x, t->expr, in);
                else if (t->target && is_name(t->target, k)) x->ok = false;
                else in = vassign(c, x, t, in);
            }
        } else have = vassign(c, x, s, have);
    }
    return x->ok;
}

/* EVEX, 512 bits, W1: register (rm >= 0) or [rbp+disp] */
static void z(C *c, int map, int pp, int op, int reg, int vvvv, int rm, int disp, int k, int zero) {
    int m = rm < 0;
    x64_u8(c->c, 0x62);
    x64_u8(c->c, (uint8_t)((!(reg & 8)) << 7 | (m || !(rm & 16)) << 6 |
                           (m || !(rm & 8)) << 5 | (!(reg & 16)) << 4 | map));
    x64_u8(c->c, (uint8_t)(0x80 | (~vvvv & 15) << 3 | 4 | pp));
    x64_u8(c->c, (uint8_t)(zero << 7 | 0x40 | (!(vvvv & 16)) << 3 | k));
    x64_u8(c->c, (uint8_t)op);
    if (m) { x64_u8(c->c, (uint8_t)(0x85 | (reg & 7) << 3)); x64_u32(c->c, (uint32_t)disp); }
    else rr(c, reg, rm);
}
static void kmov(C *c, int d, int s) { x64_u8(c->c, 0xc5); x64_u8(c->c, 0xf8); x64_u8(c->c, 0x90); rr(c, d, s); }
static void kandn(C *c, int d, int a, int b) {       /* d = ~a & b */
    x64_u8(c->c, 0xc5); x64_u8(c->c, (uint8_t)(0x84 | (~a & 15) << 3)); x64_u8(c->c, 0x42); rr(c, d, b);
}
static void kortest(C *c, int k) { x64_u8(c->c, 0xc5); x64_u8(c->c, 0xf8); x64_u8(c->c, 0x98); rr(c, k, k); }

/* The register holding n, computing into temporaries from t on. */
static int vev(C *c, Vec *x, Node *n, int flt, int t) {
    int i = -1;
    if (n->kind == N_INT) i = vfind(x, NULL, flt ? dbits((double)n->ival) : (uint64_t)n->ival, flt);
    else if (n->kind == N_FLOAT) i = vfind(x, NULL, dbits(n->fval), 1);
    else if (n->kind == N_NAME) {
        int isv = is_name(n, x->v), p = isv ? -1 : vpriv(x, n->name);
        if (isv || (p >= 0 && !x->r[p].flt)) {
            int src = isv ? Z_V : x->r[p].reg;
            if (!flt) return src;
            z(c, 1, 2, 0xe6, t, 0, src, 0, 0, 0);    /* vcvtqq2pd */
            return t;
        }
        i = p >= 0 ? p : vfind(x, n->name, 0, flt);
    } else {
        static const int OP[] = { 0x58, 0x5c, 0x59, 0x5e };
        int a = vev(c, x, n->a, 1, t), b = vev(c, x, n->b, 1, t + 1);
        z(c, 1, 1, OP[n->op], t, a, b, 0, 0, 0);
        return t;
    }
    return x->r[i].reg;
}
/* k = mask & (n) */
static void vtest(C *c, Vec *x, Node *n, int k, int mask) {
    static const int FP[] = { 0x11, 0x12, 0x1e, 0x1d, 0x00, 0x04 };
    static const int IP[] = { 1, 2, 6, 5, 0, 4 };
    int flt = ty(c, n->a) == T_FLOAT || ty(c, n->b) == T_FLOAT;
    int a = vev(c, x, n->a, flt, 0), b = vev(c, x, n->b, flt, 1);
    z(c, flt ? 1 : 3, 1, flt ? 0xc2 : 0x1f, k, a, b, 0, mask, 0);
    x64_u8(c->c, (uint8_t)(flt ? FP[n->op] : IP[n->op]));
}
static void vset(C *c, Vec *x, Stmt *s, int mask) {
    int p = vpriv(x, s->target->name);
    int r = vev(c, x, s->expr, x->r[p].flt, 0);
    z(c, 1, 1, 0x28, x->r[p].reg, 0, r, 0, mask, 0);  /* vmovapd{mask} */
}

static void vemit(C *c, Vec *x, int scalar, int done) {
    Stmt *w = x->loop;
    Var *v = var(c, x->v);
    int s0 = temp(c, 8), low = toff(c, s0 + 7);
    for (int i = 0; i < c->cur->nv; i++) {            /* every variable to memory */
        Var *a = &c->cur->v[i];
        if (a->reg < 0) continue;
        if (is_flt(a->t)) fstore(c, a->off, a->reg); else store(c, a->off, a->reg);
    }
    int bail = label(c), top = label(c), end = label(c), same = label(c);
    for (int i = 0; i < x->ndiv; i++) {
        Var *d = var(c, x->div[i]);
        load(c, X64_RAX, d->off);
        if (is_flt(d->t)) x64_add_r64(c->c, X64_RAX, X64_RAX);
        else x64_test_r64(c->c, X64_RAX, X64_RAX);
        jcc(c, X64_E, bail);
    }
    Node *bound = w->expr->b;
    if (bound->kind == N_NAME) load(c, X64_RDX, var(c, bound->name)->off);
    else mov_i(c, X64_RDX, bound->ival);
    mov_i(c, X64_RCX, 1LL << 60);                     /* no lane may overflow */
    x64_cmp_r64(c->c, X64_RDX, X64_RCX);
    jcc(c, X64_G, bail);
    load(c, X64_RAX, v->off);
    x64_cmp_r64(c->c, X64_RAX, X64_RDX);
    jcc(c, X64_GE, same);
    mov_i(c, X64_RCX, -(1LL << 60));
    x64_cmp_r64(c->c, X64_RAX, X64_RCX);
    jcc(c, X64_L, bail);
    for (int i = 0; i < 8; i++) x64_mov_m64_imm32(c->c, X64_RBP, low + 8 * i, (uint32_t)i);
    z(c, 1, 2, 0x6f, Z_LANES, 0, -1, low, 0, 0);
    for (int i = 0; i < x->nr; i++) {                  /* invariants, broadcast */
        if (x->r[i].priv) continue;
        if (!x->r[i].name) x64_mov_r64_imm64(c->c, X64_RAX, x->r[i].bits);
        else {
            Var *a = var(c, x->r[i].name);
            if (x->r[i].flt && a->t == T_INT) {
                load(c, X64_RAX, a->off);
                x64_cvtsi2sd(c->c, 0, X64_RAX);
                x64_movq_r64_xmm(c->c, X64_RAX, 0);
            } else load(c, X64_RAX, a->off);
        }
        z(c, 2, 1, 0x7c, x->r[i].reg, 0, X64_RAX, 0, 0, 0);
    }
    align_loop(c);
    lbl(c, top);
    load(c, X64_RAX, v->off);
    z(c, 2, 1, 0x7c, Z_V, 0, X64_RAX, 0, 0, 0);
    z(c, 1, 1, 0xd4, Z_V, Z_V, Z_LANES, 0, 0, 0);
    kmov(c, Z_OUT, 0);
    x64_u8(c->c, 0xc5); x64_u8(c->c, 0xf4); x64_u8(c->c, 0x46); rr(c, Z_OUT, 1); /* kxnorw k1 = all */
    vtest(c, x, w->expr, Z_OUT, Z_OUT);
    for (int i = 0; i < w->nbody - 1; i++) {
        Stmt *s = w->body[i];
        const char *name = s->target && s->target->kind == N_NAME ? s->target->name : NULL;
        bool red = false;
        for (int r = 0; r < x->nred; r++) red |= name && !strcmp(name, x->red[r]);
        if (red) {
            Node *e = s->kind == S_AUGASSIGN ? s->expr2 : s->expr->b;
            int r = vev(c, x, e, 0, 0);
            z(c, 1, 2, 0x6f, 1, 0, r, 0, Z_OUT, 1);   /* other lanes add zero */
            z(c, 1, 2, 0x7f, 1, 0, -1, low, 0, 0);
            Var *a = var(c, name);
            load(c, X64_RAX, a->off);
            for (int j = 0; j < 8; j++) {
                opm(c, 0x03, X64_RAX, X64_RBP, low + 8 * j);
                jo(c, 0, s->line);
            }
            store(c, a->off, X64_RAX);
        } else if (s->kind == S_WHILE) {
            int head = label(c), out = label(c);
            int one = x->r[vfind(x, NULL, 1, 0)].reg;
            kmov(c, Z_ACT, Z_OUT);
            align_loop(c);
            lbl(c, head);
            vtest(c, x, s->expr, Z_CMP, Z_ACT);
            kmov(c, Z_ACT, Z_CMP);
            kortest(c, Z_ACT);
            jcc(c, X64_E, out);
            for (int j = 0; j < s->nbody - 1; j++) {
                Stmt *t = s->body[j];
                if (t->kind == S_IF) {
                    vtest(c, x, t->expr, Z_CMP, Z_ACT);
                    kandn(c, Z_ACT, Z_CMP, Z_ACT);
                } else vset(c, x, t, Z_ACT);
            }
            int k = x->r[vpriv(x, s->expr->a->name)].reg;
            z(c, 1, 1, 0xd4, k, k, one, 0, Z_ACT, 0);
            jmp_(c, head);
            lbl(c, out);
        } else vset(c, x, s, Z_OUT);
    }
    load(c, X64_RAX, v->off);
    alu_i(c, A_ADD, X64_RAX, 8);
    store(c, v->off, X64_RAX);
    if (bound->kind == N_NAME) opm(c, 0x3b, X64_RAX, X64_RBP, var(c, bound->name)->off);
    else { mov_i(c, X64_RCX, bound->ival); x64_cmp_r64(c->c, X64_RAX, X64_RCX); }
    jcc(c, X64_L, top);
    if (bound->kind == N_NAME) load(c, X64_RAX, var(c, bound->name)->off);
    else mov_i(c, X64_RAX, bound->ival);
    store(c, v->off, X64_RAX);
    lbl(c, end);
    x64_u8(c->c, 0xc5); x64_u8(c->c, 0xf8); x64_u8(c->c, 0x77);   /* vzeroupper */
    lbl(c, same);
    for (int i = 0; i < c->cur->nv; i++) {
        Var *a = &c->cur->v[i];
        if (a->reg < 0) continue;
        if (is_flt(a->t)) fload(c, a->reg, a->off); else load(c, a->reg, a->off);
    }
    jmp_(c, done);
    lbl(c, bail);                                     /* registers are intact */
    jmp_(c, scalar);
}

static void stmt(C *c, Stmt *s) {
    int base = c->depth;
    switch (s->kind) {
        case S_EXPR:
            if (s->expr) {
                if (s->expr->kind == N_CALL && ty(c, s->expr) == T_VOID) ev_call(c, s->expr);
                else if (s->expr->kind != N_STR) ev(c, s->expr);
            }
            break;
        case S_EXPRLIST: block(c, s->body, s->nbody); break;
        case S_PASS: case S_DEF: break;
        case S_ASSIGN:
            if (s->target->kind == N_NAME) {
                assign(c, var(c, s->target->name), s->expr);
            } else {
                /* the interpreter's order: the index, then the value */
                T vt = ty(c, s->expr);
                int t = temp(c, 2);
                ev(c, s->target->b);
                store(c, toff(c, t), X64_RAX);
                ev(c, s->expr);
                keep(c, vt, toff(c, t + 1));
                load(c, X64_RCX, toff(c, t));
                address(c, var(c, s->target->a->name), s->line);
                load(c, X64_RAX, toff(c, t + 1));
                x64_mov_mem_r64(c->c, X64_RDX, 0, X64_RAX);
            }
            break;
        case S_AUGASSIGN: {
            Node b = augmented(s);
            assign(c, var(c, s->target->name), &b);
            break;
        }
        case S_IF: {
            if (!s->norelse && s->nbody == 1 &&
                (s->body[0]->kind == S_BREAK || s->body[0]->kind == S_CONTINUE)) {
                br(c, s->expr, s->body[0]->kind == S_BREAK ? c->brk : c->cont, true);
                break;
            }
            int other = label(c), end = label(c);
            br(c, s->expr, other, false);
            block(c, s->body, s->nbody);
            if (s->norelse) jmp_(c, end);
            lbl(c, other);
            block(c, s->orelse, s->norelse);
            lbl(c, end);
            break;
        }
        case S_WHILE: {
            int body = label(c), test = label(c), end = label(c);
            int ob = c->brk, oc = c->cont;
            c->brk = end; c->cont = test;
            Vec x;
            memset(&x, 0, sizeof(x));
            if (c->simd && vplan(c, &x, s)) {
                int scalar = label(c);
                if (getenv("AGMT_DUMP_TYPES")) fprintf(stderr, "vectorized line %d\n", s->line);
                vemit(c, &x, scalar, end);
                lbl(c, scalar);
            }
            jmp_(c, test);
            align_loop(c);
            lbl(c, body);
            block(c, s->body, s->nbody);
            lbl(c, test);
            br(c, s->expr, body, true);
            lbl(c, end);
            c->brk = ob; c->cont = oc;
            break;
        }
        case S_FOR: {
            int64_t step;
            Node *r = range_call(c, s, &step);
            int cur = temp(c, 2), stop = cur + 1;
            if (r->nkids == 1) x64_mov_m64_imm32(c->c, X64_RBP, toff(c, cur), 0);
            else { ev(c, r->kids[0]); store(c, toff(c, cur), X64_RAX); }
            ev(c, r->kids[r->nkids == 1 ? 0 : 1]);
            store(c, toff(c, stop), X64_RAX);
            int body = label(c), test = label(c), next = label(c), end = label(c);
            int ob = c->brk, oc = c->cont;
            c->brk = end; c->cont = next;
            jmp_(c, test);
            align_loop(c);
            lbl(c, body);
            load(c, X64_RAX, toff(c, cur));
            put(c, var(c, s->target->name));
            block(c, s->body, s->nbody);
            lbl(c, next);
            opm(c, 0x81, 0, X64_RBP, toff(c, cur));      /* add qword, step */
            x64_u32(c->c, (uint32_t)(int32_t)step);
            jcc(c, X64_O, end);
            lbl(c, test);
            load(c, X64_RAX, toff(c, cur));
            opm(c, 0x3b, X64_RAX, X64_RBP, toff(c, stop));
            jcc(c, step > 0 ? X64_L : X64_G, body);
            lbl(c, end);
            c->brk = ob; c->cont = oc;
            break;
        }
        case S_BREAK: jmp_(c, c->brk); break;
        case S_CONTINUE: jmp_(c, c->cont); break;
        case S_RETURN:
            if (s->expr) ev(c, s->expr);
            jmp_(c, c->epilogue);
            break;
        case S_ASSERT:
            br(c, s->expr, stub(c, K_AT, "assertion failed", s->line), false);
            break;
        default: no(c, "an unsupported statement");
    }
    c->depth = base;
}

static void block(C *c, Stmt **body, int n) {
    for (int i = 0; i < n; i++) stmt(c, body[i]);
}

#define UNFOLD 2
#define MAXOFF 3

/* k when n is self(p - k), else 0. */
static int self_step(Fn *f, Node *n) {
    if (!n || n->kind != N_CALL || n->a->kind != N_NAME || strcmp(n->a->name, f->name) ||
        n->nkids != 1) return 0;
    Node *a = n->kids[0];
    if (a->kind != N_BINOP || a->op != 1 || a->a->kind != N_NAME ||
        strcmp(a->a->name, f->v[0].name) || a->b->kind != N_INT) return 0;
    return a->b->ival >= 1 && a->b->ival <= MAXOFF ? (int)a->b->ival : 0;
}

/* Counts the self calls of a +,-,* tree; -1 if anything else is in it. */
static int self_calls(Fn *f, Node *n, unsigned *steps) {
    int k = self_step(f, n);
    if (k) { *steps |= 1u << k; return 1; }
    if (cheap(f, n)) return 0;
    if (n->kind != N_BINOP || n->op > 2) return -1;
    int a = self_calls(f, n->a, steps), b = self_calls(f, n->b, steps);
    return a < 0 || b < 0 ? -1 : a + b;
}

/* `if base: return x` then `return tree of self(p - k)`: no effects at all. */
static unsigned unfoldable(Fn *f) {
    unsigned steps = 0;
    if (!f->def || f->nparams != 1 || f->nv != 1 || f->nbody != 2 ||
        f->v[0].t != T_INT || f->ret != T_INT) return 0;
    Stmt *g = f->body[0], *r = f->body[1];
    if (g->kind != S_IF || g->norelse || g->nbody != 1 || g->body[0]->kind != S_RETURN ||
        !cheap(f, g->expr) || !cheap(f, g->body[0]->expr) ||
        r->kind != S_RETURN || !r->expr) return 0;
    return self_calls(f, r->expr, &steps) >= 2 ? steps : 0;
}

static void combine(C *c, Fn *f, Node *n, int at, int val) {
    int k = self_step(f, n);
    if (k) { load(c, X64_RAX, toff(c, val + at + k)); return; }
    if (cheap(f, n)) { ev(c, n); return; }
    int t = temp(c, 1);
    combine(c, f, n->a, at, val);
    store(c, toff(c, t), X64_RAX);
    combine(c, f, n->b, at, val);
    mov_rr(c, X64_RCX, X64_RAX);
    load(c, X64_RAX, toff(c, t));
    iarith(c, n->op, X64_RAX, X64_RCX, n->line);
    c->depth = t;
}

static void set_slot(C *c, int slot, int v) {
    x64_mov_m64_imm32(c->c, X64_RBP, toff(c, slot), (uint32_t)v);
}
static void test_slot(C *c, int slot, int v) {
    opm(c, 0x81, A_CMP, X64_RBP, toff(c, slot));
    x64_u32(c->c, (uint32_t)v);
}

/* state: 0 not needed, 1 needed, 2 base case, 3 expanded */
static void unfold(C *c, Fn *f, unsigned steps) {
    int top = UNFOLD;
    for (int k = 1; k <= MAXOFF; k++) if (steps >> k & 1) top = UNFOLD + k;
    int st = temp(c, top), arg = temp(c, top), val = temp(c, top);
    Stmt *g = f->body[0], *r = f->body[1];
    static Fn shadow[UNFOLD];
    for (int i = 0; i < UNFOLD; i++) {
        shadow[i] = *f;
        shadow[i].v[0].reg = -1;
        shadow[i].v[0].off = toff(c, arg + i);
    }
    for (int i = 0; i < top; i++) set_slot(c, st + i, i == 0);
    for (int at = 0; at < top; at++) {
        int skip = label(c);
        test_slot(c, st + at, 0);
        jcc(c, X64_E, skip);
        c->cur = f;
        get(c, X64_RAX, &f->v[0]);
        if (at) iarith_imm(c, 1, X64_RAX, at, r->line);
        store(c, toff(c, arg + at), X64_RAX);
        if (at < UNFOLD) {
            int open = label(c);
            c->cur = &shadow[at];
            br(c, g->expr, open, false);
            set_slot(c, st + at, 2);
            jmp_(c, skip);
            lbl(c, open);
            set_slot(c, st + at, 3);
            for (int k = 1; k <= MAXOFF; k++)
                if (steps >> k & 1) set_slot(c, st + at + k, 1);
        }
        lbl(c, skip);
    }
    for (int at = top - 1; at >= 0; at--) {
        int skip = label(c);
        test_slot(c, st + at, 0);
        jcc(c, X64_E, skip);
        if (at >= UNFOLD) {
            load(c, X64_RDI, toff(c, arg + at));
            x64_call_label(c->c, f->label);
        } else {
            int open = label(c), got = label(c);
            c->cur = &shadow[at];
            test_slot(c, st + at, 2);
            jcc(c, X64_NE, open);
            ev(c, g->body[0]->expr);
            jmp_(c, got);
            lbl(c, open);
            combine(c, f, r->expr, at, val);
            lbl(c, got);
        }
        store(c, toff(c, val + at), X64_RAX);
        lbl(c, skip);
    }
    c->cur = f;
    load(c, X64_RAX, toff(c, val));
    jmp_(c, c->epilogue);
}

static void function(C *c, Fn *f, const char *source) {
    c->cur = f;
    c->depth = c->maxdepth = 0;
    c->brk = c->cont = -1;
    c->epilogue = label(c);
    allocate(c, f);
    lbl(c, f->label);
    x64_push_r64(c->c, X64_RBP);
    x64_mov_r64_r64(c->c, X64_RBP, X64_RSP);
    if (!f->def) {
        x64_u8(c->c, 0x48); x64_u8(c->c, 0x83); x64_u8(c->c, 0xe4); x64_u8(c->c, 0xf0);
    }
    for (int i = 0; i < c->npush; i++) x64_push_r64(c->c, IREG[i]);
    x64_u8(c->c, 0x48); x64_u8(c->c, 0x81); x64_u8(c->c, 0xec);
    size_t patch;
    x64_reserve(c->c, 4, &patch);

    /* parameters: memory first, so that no argument register is lost */
    for (int i = 0; i < f->nparams; i++) {
        Var *v = &f->v[i];
        if (is_flt(v->t) && v->reg >= 0) x64_movq_xmm_r64(c->c, v->reg, AREG[i]);
        else if (v->reg < 0 || caller_saved(v)) store(c, v->off, AREG[i]);
    }
    for (int i = 0; i < f->nparams; i++) {
        Var *v = &f->v[i];
        if (!is_flt(v->t) && v->reg >= 0 && !caller_saved(v)) mov_rr(c, v->reg, AREG[i]);
    }
    for (int i = 0; i < f->nparams; i++) {
        Var *v = &f->v[i];
        if (!is_flt(v->t) && caller_saved(v)) load(c, v->reg, v->off);
    }

    if (!f->def && source) {
        const char *p = data(c, source, strlen(source));
        x64_lea_r64_rip_symbol(c->c, X64_RDI, p);
        rt(c, "agm_rt_set_path");
    }
    for (int i = 0; i < f->nv; i++) {
        if (!f->v[i].owned) continue;
        mov_i(c, X64_RAX, 0);
        put(c, &f->v[i]);
    }
    unsigned steps = unfoldable(f);
    if (steps) unfold(c, f, steps);
    else block(c, f->body, f->nbody);
    if (!f->def) {
        mov_i(c, X64_RDI, 0);
        rt(c, "agm_rt_exit");
    }
    lbl(c, c->epilogue);
    bool owns = false;
    for (int i = 0; i < f->nv; i++) owns |= f->v[i].owned;
    if (owns) {                                     /* keep the result */
        int t = temp(c, 2);
        store(c, toff(c, t), X64_RAX);
        fstore(c, toff(c, t + 1), 0);
        for (int i = 0; i < f->nv; i++)
            if (f->v[i].owned) release(c, &f->v[i]);
        load(c, X64_RAX, toff(c, t));
        fload(c, 0, toff(c, t + 1));
        c->depth = t;
    }
    x64_lea_r64(c->c, X64_RSP, X64_RBP, -8 * c->npush);
    for (int i = c->npush - 1; i >= 0; i--) x64_pop_r64(c->c, IREG[i]);
    x64_pop_r64(c->c, X64_RBP);
    x64_ret(c->c);
    emit_stubs(c);

    int frame = 8 * (c->nslots + c->maxdepth);
    while ((8 * c->npush + frame) % 16) frame += 8;
    x64_patch32(c->c, patch, (uint32_t)frame);
}

/* ----------------------------------------------------------- static output */

#define CODE_AT 0x7000000u
#define TAB_AT 0x8000000u
#define SLOT 1048576u
static const char *const STUB_SYMS[] = { "agm_rt_print", "agm_rt_str_new", "agm_rt_list_new",
    "agm_rt_list_append", "agm_release", "agm_rt_set_path", "agm_rt_exit", "agm_rt_fail_arith",
    "agm_rt_fail_msg", "agm_rt_fail_at", "agm_rt_par_collect_fast", "agm_rt_par_run_fast" };
#define NSYM ((int)(sizeof(STUB_SYMS) / sizeof(STUB_SYMS[0])))

/* Writes the code into a copy of the static host. 0: not possible here. */
static int write_static(C *c, const int *tramp, const char *out) {
    FILE *f = fopen(AGMTMC_RUNTIME_PATH "/agmstub", "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    uint8_t *img = malloc((size_t)size);
    int ok = img && fread(img, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    uint8_t *slot = NULL;
    for (long i = 0; ok && !slot && i + (long)SLOT <= size; i += 16)
        if (!memcmp(img + i, "AGMT-CODE-SLOT!!", 16)) slot = img + i;
    size_t len = 0;
    x64_data(c->c, &len);
    size_t at[MAXD], end = len;
    for (int i = 0; i < c->nd; i++) {
        size_t a = c->data[i].align > 1 ? (size_t)c->data[i].align : 1;
        end = (end + a - 1) / a * a;
        at[i] = end;
        end += c->data[i].len;
    }
    ok = slot && end <= SLOT;
    for (int i = 0; ok && i < x64_fixup_count(c->c); i++) {
        X64Fixup fx;
        if (!x64_fixup(c->c, i, &fx)) continue;
        long target = -1;
        if (fx.label >= 0) target = x64_label_offset(c->c, fx.label);
        else if (fx.data >= 0) target = (long)at[fx.data];
        else
            for (int k = 0; k < NSYM; k++)
                if (!strcmp(x64_symbol(c->c, fx.symbol), STUB_SYMS[k]))
                    target = x64_label_offset(c->c, tramp[k]);
        if (target < 0 || fx.width == 64) ok = 0;
        else x64_patch32(c->c, fx.at, (uint32_t)(target + fx.addend - (long)(fx.at + 4)));
    }
    if (ok) {
        const uint8_t *code = x64_data(c->c, &len);
        memcpy(slot, code, len);
        for (int i = 0; i < c->nd; i++) memcpy(slot + at[i], c->data[i].bytes, c->data[i].len);
        f = fopen(out, "wb");
        ok = f && fwrite(img, 1, (size_t)size, f) == (size_t)size;
        if (f) ok = !fclose(f) && ok;
        if (ok) ok = !chmod(out, 0755);
    }
    free(img);
    return ok;
}

/* ------------------------------------------------------- parallel rewrite
 *
 * The typed tier runs a parallel loop by lifting its body into a
 * synthetic function and handing it to the thread pool. The body becomes
 * a plain machine function -- the tier's usual register convention, with
 * the result in rax or xmm0 -- and the runner in the runtime library
 * spawns the workers and calls it through a small adapter. A loop the
 * tier cannot prove safe is left as it is; the tier then refuses it and
 * the general backend takes the program instead, so nothing is guessed.
 */

static Node *fnode(NodeKind k, int line) {
    Node *n = agmt_xmalloc(sizeof(Node));
    memset(n, 0, sizeof(*n));
    n->kind = k;
    n->line = line;
    return n;
}

static Stmt *fstmt(StmtKind k, int line) {
    Stmt *s = agmt_xmalloc(sizeof(Stmt));
    memset(s, 0, sizeof(*s));
    s->kind = k;
    s->line = line;
    return s;
}

/* A deep copy of a statement, so the rewrite can lift a parallel loop's
 * body into a synthetic function without disturbing the original tree. */
static Stmt *stmt_clone(Stmt *s) {
    Stmt *n = agmt_xmalloc(sizeof(Stmt));
    *n = *s;
    n->name = s->name ? agmt_xstrdup(s->name) : NULL;
    n->expr = s->expr ? agmt_node_clone(s->expr) : NULL;
    n->expr2 = s->expr2 ? agmt_node_clone(s->expr2) : NULL;
    n->target = s->target ? agmt_node_clone(s->target) : NULL;
    n->params = s->params ? agmt_node_clone(s->params) : NULL;
    n->ret_type = s->ret_type ? agmt_node_clone(s->ret_type) : NULL;
    n->requires = s->requires ? agmt_node_clone(s->requires) : NULL;
    n->ensures = s->ensures ? agmt_node_clone(s->ensures) : NULL;
    n->requires_src = s->requires_src ? agmt_xstrdup(s->requires_src) : NULL;
    n->ensures_src = s->ensures_src ? agmt_xstrdup(s->ensures_src) : NULL;
    if (s->body) {
        n->body = agmt_xmalloc(sizeof(Stmt *) * (size_t)(s->nbody ? s->nbody : 1));
        for (int i = 0; i < s->nbody; i++) n->body[i] = stmt_clone(s->body[i]);
    }
    if (s->orelse) {
        n->orelse = agmt_xmalloc(sizeof(Stmt *) * (size_t)(s->norelse ? s->norelse : 1));
        for (int i = 0; i < s->norelse; i++) n->orelse[i] = stmt_clone(s->orelse[i]);
    }
    return n;
}

static void fadd(Node *n, Node *k) {
    n->kids = agmt_xrealloc(n->kids, sizeof(Node *) * (size_t)(n->nkids + 1));
    n->kids[n->nkids++] = k;
}

/* A small ordered set of name strings. The names are copied, so the set
 * stays valid even after the statements that carried them are consumed. */
typedef struct { char **items; int n, cap; } NameSet;

static void ns_add(NameSet *s, const char *name) {
    for (int i = 0; i < s->n; i++)
        if (strcmp(s->items[i], name) == 0) return;
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->items = agmt_xrealloc(s->items, sizeof(char *) * (size_t)s->cap);
    }
    s->items[s->n++] = agmt_xstrdup(name);
}

static int ns_has(NameSet *s, const char *name) {
    for (int i = 0; i < s->n; i++)
        if (strcmp(s->items[i], name) == 0) return 1;
    return 0;
}

static void ns_free(NameSet *s) {
    for (int i = 0; i < s->n; i++) free(s->items[i]);
    free(s->items);
    s->items = NULL;
    s->n = s->cap = 0;
}

static int is_builtin_name(const char *name) {
    static const char *const B[] = { "print", "len", "float", "int", "sum", "range" };
    for (int i = 0; i < 6; i++)
        if (strcmp(name, B[i]) == 0) return 1;
    return 0;
}

/* The name of a synthetic parallel worker. */
static int is_synthetic_par(const char *name) {
    size_t n = strlen(name);
    if (n <= 9 || strncmp(name, "__agm_par", 9) != 0) return 0;
    for (size_t i = 9; i < n; i++)
        if (name[i] < '0' || name[i] > '9') return 0;
    return 1;
}

/* Collects the names the module binds: the variables assigned at module
 * scope and the functions defined there. It walks control flow but never
 * a nested def, whose names belong to that function alone. */
static void collect_module_names(Stmt **body, int n, NameSet *vars, NameSet *funcs) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_DEF) { ns_add(funcs, s->name); continue; }
        if (s->kind == S_ASSIGN && s->target && s->target->kind == N_NAME)
            ns_add(vars, s->target->name);
        if (s->kind == S_AUGASSIGN && s->target && s->target->kind == N_NAME)
            ns_add(vars, s->target->name);
        if ((s->kind == S_FOR || s->kind == S_PARFOR || s->kind == S_PARASSIGN) &&
            s->target && s->target->kind == N_NAME)
            ns_add(vars, s->target->name);
        collect_module_names(s->body, s->nbody, vars, funcs);
        collect_module_names(s->orelse, s->norelse, vars, funcs);
    }
}

static void name_refs(Node *n, NameSet *s, const char *loopvar) {
    if (!n) return;
    if (n->kind == N_NAME) {
        if (strcmp(n->name, loopvar) != 0) ns_add(s, n->name);
        return;
    }
    name_refs(n->a, s, loopvar);
    name_refs(n->b, s, loopvar);
    name_refs(n->c, s, loopvar);
    for (int i = 0; i < n->nkids; i++) name_refs(n->kids[i], s, loopvar);
}

static void body_names(Stmt **body, int n, NameSet *s, const char *loopvar) {
    for (int i = 0; i < n; i++) {
        Stmt *st = body[i];
        if (!st || st->kind == S_DEF) continue;
        name_refs(st->expr, s, loopvar);
        name_refs(st->expr2, s, loopvar);
        name_refs(st->target, s, loopvar);
        body_names(st->body, st->nbody, s, loopvar);
        body_names(st->orelse, st->norelse, s, loopvar);
    }
}

static int has_break_continue(Stmt **body, int n) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_BREAK || s->kind == S_CONTINUE) return 1;
        if (has_break_continue(s->body, s->nbody)) return 1;
        if (has_break_continue(s->orelse, s->norelse)) return 1;
    }
    return 0;
}

/* Reads the bounds of a `range(...)` the runner can walk (a step of one).
 * Writes the start and the count as expressions; returns 0 when the range
 * is not one the parallel runner handles. */
static int par_range(Node *r, Node **start, Node **count) {
    if (!r || r->kind != N_CALL || !r->a || r->a->kind != N_NAME ||
        strcmp(r->a->name, "range") || r->nkids < 1 || r->nkids > 3)
        return 0;
    if (r->nkids == 3) {
        Node *k = r->kids[2];
        int64_t step = (k->kind == N_INT) ? k->ival :
            (k->kind == N_UNOP && k->op == 0 && k->a->kind == N_INT ? -k->a->ival : 0);
        if (step != 1) return 0;
    }
    if (r->nkids == 1) {
        Node *z = fnode(N_INT, r->line); z->ival = 0;
        *start = z;
        *count = agmt_node_clone(r->kids[0]);
        return 1;
    }
    Node *a = agmt_node_clone(r->kids[0]);
    Node *b = agmt_node_clone(r->kids[1]);
    Node *diff = fnode(N_BINOP, r->line);
    diff->op = 1;                       /* subtraction */
    diff->a = b;
    diff->b = agmt_node_clone(r->kids[0]);
    *start = a;
    *count = diff;
    return 1;
}

/* Rewrites one eligible parallel loop into a synthetic function and the
 * call that runs it. Returns 1 when it rewrote the loop, 0 when the loop
 * is left alone (the tier will refuse it and the general backend takes it).
 * The replacement call is written to *out. */
static int rewrite_one_par(Stmt *s, NameSet *vars, NameSet *funcs,
                           Stmt ***defs, int *ndef, int *cdef, int parno,
                           Stmt **out) {
    if (s->kind != S_PARFOR && s->kind != S_PARASSIGN) return 0;
    if (!s->target || s->target->kind != N_NAME) return 0;
    const char *loopvar = s->target->name;

    Node *start, *count;
    if (!par_range(s->expr, &start, &count)) return 0;
    if (has_break_continue(s->body, s->nbody)) return 0;
    if (s->kind == S_PARASSIGN) {
        if (s->nbody <= 0) return 0;
        Stmt *last = s->body[s->nbody - 1];
        if (!last || last->kind != S_EXPR) return 0;
    }

    NameSet used = {0};
    body_names(s->body, s->nbody, &used, loopvar);

    /* every name the body uses is the loop variable, a module variable,
     * a function of the program, or a builtin; the module variables become
     * the captured parameters of the worker */
    NameSet caps = {0};
    for (int i = 0; i < used.n; i++) {
        const char *nm = used.items[i];
        if (is_builtin_name(nm) || ns_has(funcs, nm)) continue;
        if (!ns_has(vars, nm)) return 0;          /* not capturable */
        ns_add(&caps, nm);
    }
    if (caps.n > 5) return 0;                     /* the runner takes six args */

    char name[32];
    snprintf(name, sizeof(name), "__agm_par%d", parno);

    /* the synthetic body: def __agm_parN(loopvar, caps...): <body> */
    Stmt *def = fstmt(S_DEF, s->line);
    def->name = agmt_xstrdup(name);
    Node *params = fnode(N_LIST, s->line);
    Node *entry = fnode(N_TUPLE, s->line);
    Node *pn = fnode(N_NAME, s->line); pn->name = agmt_xstrdup(loopvar);
    fadd(entry, pn);
    fadd(entry, fnode(N_NONE, s->line));
    fadd(entry, fnode(N_NONE, s->line));
    fadd(params, entry);
    for (int i = 0; i < caps.n; i++) {
        Node *e = fnode(N_TUPLE, s->line);
        Node *q = fnode(N_NAME, s->line); q->name = agmt_xstrdup(caps.items[i]);
        fadd(e, q);
        fadd(e, fnode(N_NONE, s->line));
        fadd(e, fnode(N_NONE, s->line));
        fadd(params, e);
    }
    def->params = params;
    def->body = s->body;
    def->nbody = s->nbody;
    s->body = NULL;
    s->nbody = 0;
    if (s->kind == S_PARASSIGN) {
        Stmt *last = def->body[def->nbody - 1];
        if (last && last->kind == S_EXPR) last->kind = S_RETURN;
    }
    *defs = agmt_xrealloc(*defs, sizeof(Stmt *) * (size_t)(*cdef + 1));
    (*defs)[(*cdef)++] = def;
    *ndef = *cdef;

    /* the call: results = __agm_par_collect(__agm_parN, start, count, caps)
     * or __agm_par_run(__agm_parN, start, count, caps) */
    bool collect = (s->kind == S_PARASSIGN);
    Stmt *call = fstmt(collect ? S_ASSIGN : S_EXPR, s->line);
    Node *callee = fnode(N_CALL, s->line);
    Node *fref = fnode(N_NAME, s->line);
    fref->name = agmt_xstrdup(collect ? "__agm_par_collect" : "__agm_par_run");
    callee->a = fref;
    Node *wref = fnode(N_NAME, s->line); wref->name = agmt_xstrdup(name);
    fadd(callee, wref);
    fadd(callee, start);
    fadd(callee, count);
    for (int i = 0; i < caps.n; i++) {
        Node *r = fnode(N_NAME, s->line); r->name = agmt_xstrdup(caps.items[i]);
        fadd(callee, r);
    }
    if (collect) {
        call->target = fnode(N_NAME, s->line);
        call->target->name = agmt_xstrdup(s->name);
        call->expr = callee;
    } else {
        call->expr = callee;
    }
    *out = call;

    ns_free(&used);
    ns_free(&caps);
    return 1;
}

static void rewrite_par_body(Stmt **body, int n, NameSet *vars, NameSet *funcs,
                             Stmt ***defs, int *ndef, int *cdef, int *parno) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (!s || s->kind == S_DEF) continue;
        if (s->kind == S_PARFOR || s->kind == S_PARASSIGN) {
            Stmt *repl = NULL;
            if (rewrite_one_par(s, vars, funcs, defs, ndef, cdef, *parno, &repl)) {
                (*parno)++;
                agmt_stmt_free(s);          /* the loop is consumed by the rewrite */
                body[i] = repl;
                continue;
            }
        }
        rewrite_par_body(s->body, s->nbody, vars, funcs, defs, ndef, cdef, parno);
        rewrite_par_body(s->orelse, s->norelse, vars, funcs, defs, ndef, cdef, parno);
    }
}

static void rewrite_fast_parallel(Program *prog) {
    NameSet vars = {0}, funcs = {0};
    collect_module_names(prog->stmts, prog->nstmts, &vars, &funcs);
    Stmt **defs = NULL;
    int ndef = 0, cdef = 0, parno = 0;
    rewrite_par_body(prog->stmts, prog->nstmts, &vars, &funcs,
                     &defs, &ndef, &cdef, &parno);
    if (ndef) {
        prog->stmts = agmt_xrealloc(prog->stmts,
            sizeof(Stmt *) * (size_t)(prog->nstmts + ndef));
        for (int i = 0; i < ndef; i++) prog->stmts[prog->nstmts++] = defs[i];
        free(defs);
    }
    ns_free(&vars);
    ns_free(&funcs);
}

/* True when the program has a parallel loop anywhere in its tree. */
static int has_parallel(Stmt **body, int n) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        if (s->kind == S_PARFOR || s->kind == S_PARASSIGN) return 1;
        if (has_parallel(s->body, s->nbody)) return 1;
        if (has_parallel(s->orelse, s->norelse)) return 1;
    }
    return 0;
}

/* A deep copy of the whole statement list. The rewrite lifts a parallel
 * loop's body into a synthetic function and consumes the loop, so it runs
 * on a copy: if the tier then refuses the program, the original tree is
 * still whole for the general backend to take. */
static Stmt **clone_stmts(Stmt **body, int n) {
    Stmt **out = agmt_xmalloc(sizeof(Stmt *) * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++) out[i] = stmt_clone(body[i]);
    return out;
}

/* ------------------------------------------------------------------ driver */

static void analyse(C *c, Program *prog) {
    rewrite_fast_parallel(prog);
    Fn *m = &c->fn[0];
    m->name = "";
    m->body = prog->stmts;
    m->nbody = prog->nstmts;
    m->live = 1;
    c->nf = 1;
    int last_def = -1;
    for (int i = 0; i < prog->nstmts; i++) {
        Stmt *s = prog->stmts[i];
        if (s->kind != S_DEF) continue;
        last_def = i;
        if (c->nf == MAXF) no(c, "too many functions");
        if (user_fn(c, s->name)) no(c, "a function defined twice");
        if (s->requires || s->ensures) no(c, "a contract");
        Fn *f = &c->fn[c->nf++];
        f->name = s->name;
        f->def = s;
        f->body = s->body;
        f->nbody = s->nbody;
        f->nparams = s->params ? s->params->nkids : 0;
        if (f->nparams > 6) no(c, "more than six parameters");
    }
    for (int i = 1; i < c->nf; i++) {
        Fn *f = &c->fn[i];
        for (int p = 0; p < f->nparams; p++) {
            Node *e = f->def->params->kids[p], *d = e->kids[2];
            if (d && d->kind != N_NONE) no(c, "a default value");
            add_var(c, f, e->kids[0]->name);
        }
        if (f->nv != f->nparams) no(c, "a repeated parameter");
        collect(c, f, f->body, f->nbody);
    }
    collect(c, m, m->body, m->nbody);
    /* no call may run before every definition has */
    for (int i = 0; i < last_def; i++)
        if (prog->stmts[i]->kind != S_DEF && stmt_calls(c, prog->stmts[i]))
            no(c, "a call before a definition");
    for (int i = 1; i < c->nf; i++) c->fn[i].live = 0;
    reach_stmts(c, m->body, m->nbody);
    /* a synthetic parallel worker is reached through the runner, not a
     * direct call, so reachability never marks it; mark it and walk its
     * body so the functions it calls are reached too */
    for (int i = 1; i < c->nf; i++)
        if (is_synthetic_par(c->fn[i].name)) {
            c->fn[i].live = 1;
            reach_stmts(c, c->fn[i].body, c->fn[i].nbody);
        }

    do {
        c->changed = 0;
        for (int i = 0; i < c->nf; i++) {
            if (!c->fn[i].live) continue;
            c->cur = &c->fn[i];
            infer(c, c->cur->body, c->cur->nbody);
        }
    } while (c->changed);

    for (int i = 0; i < c->nf; i++) {
        Fn *f = &c->fn[i];
        if (!f->live) continue;
        c->cur = f;
        for (int k = 0; k < f->nv; k++)
            if (f->v[k].t == T_BOT || f->v[k].t == T_VOID)
                no(c, "a type that stayed unknown");
        uint64_t have = f->nparams ? (1ULL << f->nparams) - 1 : 0;
        bool falls = da(c, f->body, f->nbody, &have);
        if (f->def) {
            if (f->ret == T_BOT) f->ret = T_VOID;
            if (f->ret != T_VOID && falls) no(c, "a path without a return");
        }
        weigh(f, f->body, f->nbody, 1);
        for (int k = 0; k < f->nv; k++)
            f->v[k].owned = f->def && k >= f->nparams && is_list(f->v[k].t);
        escape(c, f->body, f->nbody);
        for (int k = f->nparams; k < f->nv; k++) {
            Var *v = &f->v[k];
            v->fused = v->t == T_LISTF && folds(f->body, f->nbody, v->name);
            if (v->fused) v->owned = false;
        }
    }
}

/* 1: built. 0: not in the typed subset. -1: the file could not be written. */
int agmt_native_fast(Program *prog, const char *out_path, char *err, size_t errlen) {
    C *c = calloc(1, sizeof(C));
    if (!c) return 0;
    c->c = x64_new();
    int result = 0;
    /* The parallel rewrite consumes the loops it lifts, so it runs on a
     * copy of the tree. If the tier then refuses the program, the original
     * is put back whole for the general backend to take. */
    Stmt **saved = NULL;
    int saved_n = 0, bailed = 0;
    if (has_parallel(prog->stmts, prog->nstmts)) {
        saved = prog->stmts;
        saved_n = prog->nstmts;
        prog->stmts = clone_stmts(saved, saved_n);
        prog->nstmts = saved_n;
    }
    if (setjmp(c->bail) == 0) {
        analyse(c, prog);
        c->simd = !getenv("AGMT_NO_SIMD") && __builtin_cpu_supports("avx512f") &&
                  __builtin_cpu_supports("avx512dq");
        for (int i = 0; i < c->nf; i++) c->fn[i].label = label(c);
        jmp_(c, c->fn[0].label);                    /* offset 0: where a host enters */
        for (int i = 0; i < c->nf; i++)
            if (c->fn[i].live) function(c, &c->fn[i], prog->source_path);

        if (!getenv("AGMT_NO_STATIC")) {
            /* one jump per runtime function, through the host's table */
            int tramp[NSYM];
            for (int k = 0; k < NSYM; k++) {
                tramp[k] = label(c);
                lbl(c, tramp[k]);
                uint32_t here = CODE_AT + (uint32_t)x64_here(c->c);
                x64_u8(c->c, 0xff); x64_u8(c->c, 0x25);
                x64_u32(c->c, TAB_AT + 8u * (uint32_t)k - (here + 6));
            }
            if (write_static(c, tramp, out_path)) { result = 1; goto out; }
        }

        static const char *needed[] = { "libagmtmc_rt.so" };
        ElfProgram ep;
        memset(&ep, 0, sizeof(ep));
        ep.data = c->data;
        ep.ndata = c->nd;
        ep.needed = needed;
        ep.nneeded = 1;
        ep.runpath = AGMTMC_RUNTIME_PATH;
        int entry = x64_label_offset(c->c, c->fn[0].label);
        result = elf_write_executable(out_path, c->c, NULL, 0, 0, (size_t)entry,
                                      &ep, err, errlen) ? 1 : -1;
    } else {
        bailed = 1;
        if (getenv("AGMT_DUMP_TYPES"))
            fprintf(stderr, "typed tier refused: %s\n", c->why);
    }
    if (bailed && saved) {
        for (int i = 0; i < prog->nstmts; i++) agmt_stmt_free(prog->stmts[i]);
        free(prog->stmts);
        prog->stmts = saved;
        prog->nstmts = saved_n;
    }
out:
    /* On success the caller frees the rewritten copy that is now
     * prog->stmts; the original tree it replaced is put back only on a
     * refusal, so it is released here when the tier took the program. */
    if (!bailed && saved) {
        for (int i = 0; i < saved_n; i++) agmt_stmt_free(saved[i]);
        free(saved);
    }
    for (int i = 0; i < c->nd; i++) free((void *)c->data[i].bytes);
    x64_free(c->c);
    free(c);
    return result;
}
