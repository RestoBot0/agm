/* AGMtMC compiler: AST -> bytecode.
 *
 * Scoping rules
 * -------------
 *  - Module level assignments live in globals.
 *  - Inside a function, the names assigned anywhere in the body are locals
 *    (pre-declared, so the decision does not depend on statement order).
 *  - A name that is not local is looked up in the enclosing function chain;
 *    if an enclosing function binds it, it becomes an *upvalue* (a shared
 *    heap cell) and assignments write through to that binding.
 *  - `global name` forces a name to the module level.
 *  - Builtins are globals the runtime pre-populates, so `print` works
 *    without an import and a user definition can shadow it.
 */
#include "agmtmc.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ local tables */

typedef struct {
    char **names;
    bool *captured;
    int n, cap;
} LocalTab;

static void lt_init(LocalTab *t) { memset(t, 0, sizeof(*t)); }

static void lt_free(LocalTab *t) {
    for (int i = 0; i < t->n; i++) free(t->names[i]);
    free(t->names);
    free(t->captured);
    memset(t, 0, sizeof(*t));
}

static int lt_find(LocalTab *t, const char *name) {
    for (int i = 0; i < t->n; i++)
        if (strcmp(t->names[i], name) == 0) return i;
    return -1;
}

/* A name that a parallel-loop body assigns, together with the local slot
 * it lives in. */
typedef struct {
    int slot;
    char *name;
} CopyIn;

static int lt_add(LocalTab *t, const char *name) {
    int i = lt_find(t, name);
    if (i >= 0) return i;
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 8;
        t->names = agmt_xrealloc(t->names, sizeof(char *) * (size_t)t->cap);
        t->captured = agmt_xrealloc(t->captured, sizeof(bool) * (size_t)t->cap);
    }
    t->names[t->n] = agmt_xstrdup(name);
    t->captured[t->n] = false;
    return t->n++;
}

/* ------------------------------------------------------------------ scopes */

typedef struct Scope {
    Compiler *cc;
    Func *fn;
    LocalTab locals;
    bool is_function;
    int loop_depth;
    int line;
    struct Scope *parent;     /* enclosing function scope (NULL at module level) */
    /* upvalues: how this function reaches a binding of an enclosing one */
    char **up_names;
    int *up_kind;             /* 0 = parent local slot, 1 = parent upvalue */
    int *up_idx;
    int nup, capup;
    /* names declared `global` inside this function */
    char **global_names;
    int nglobals, cglobals;
} Scope;

static void emit(Scope *sc, OpCode op, int a, int b) {
    Func *fn = sc->fn;
    if (fn->len == fn->cap) {
        fn->cap = fn->cap ? fn->cap * 2 : 64;
        fn->code = agmt_xrealloc(fn->code, sizeof(Instr) * (size_t)fn->cap);
    }
    Instr *in = &fn->code[fn->len++];
    memset(in, 0, sizeof(*in));
    in->op = op;
    in->a = a;
    in->b = b;
    in->line = sc->line;
}

static void emit_const(Scope *sc, AgmValue v) {
    Module *m = sc->cc->mod;
    for (int i = 0; i < m->nconsts; i++) {
        if (m->consts[i].t != v.t) continue;
        if (v.t == AGM_INT && m->consts[i].u.i == v.u.i) {
            agm_release(v);
            emit(sc, OP_CONST, i, 0);
            return;
        }
        if (v.t == AGM_FLOAT && m->consts[i].u.f == v.u.f) {
            agm_release(v);
            emit(sc, OP_CONST, i, 0);
            return;
        }
        if (v.t == AGM_STR && m->consts[i].u.str->len == v.u.str->len &&
            memcmp(m->consts[i].u.str->p, v.u.str->p, v.u.str->len) == 0) {
            agm_release(v);
            emit(sc, OP_CONST, i, 0);
            return;
        }
    }
    if (m->nconsts == m->cconsts) {
        m->cconsts = m->cconsts ? m->cconsts * 2 : 32;
        m->consts = agmt_xrealloc(m->consts, sizeof(AgmValue) * (size_t)m->cconsts);
    }
    /* The constant pool takes over the reference of the value. */
    m->consts[m->nconsts] = v;
    emit(sc, OP_CONST, m->nconsts++, 0);
}

static void cerror(Compiler *cc, int line, const char *msg) {
    if (cc->error[0]) return;
    snprintf(cc->error, sizeof(cc->error), "line %d: %s", line, msg);
    cc->error_line = line;
}

/* --------------------------------------------------- module name handling */

/* Interns a name in the module string pool and returns its pool index. */
static int pool_intern(Module *m, const char *name) {
    for (int i = 0; i < m->nnames; i++)
        if (strcmp(m->names[i], name) == 0) return i;
    if (m->nnames == m->cnames) {
        m->cnames = m->cnames ? m->cnames * 2 : 16;
        m->names = agmt_xrealloc(m->names, sizeof(char *) * (size_t)m->cnames);
        m->gmap = agmt_xrealloc(m->gmap, sizeof(int) * (size_t)m->cnames);
    }
    m->names[m->nnames] = agmt_xstrdup(name);
    m->gmap[m->nnames] = -1;
    return m->nnames++;
}

/* Returns the global slot for a name, creating it on first use. */
static int global_slot(Compiler *cc, const char *name) {
    Module *m = cc->mod;
    int idx = pool_intern(m, name);
    if (m->gmap[idx] < 0) {
        if (m->nglobals == m->cglobals) {
            m->cglobals = m->cglobals ? m->cglobals * 2 : 16;
            m->gslots = agmt_xrealloc(m->gslots, sizeof(int) * (size_t)m->cglobals);
        }
        m->gslots[m->nglobals] = idx;
        m->gmap[idx] = m->nglobals++;
    }
    return m->gmap[idx];
}

/* ----------------------------------------------------------- upvalue table */

static int scope_up_find(Scope *sc, const char *name) {
    for (int i = 0; i < sc->nup; i++)
        if (strcmp(sc->up_names[i], name) == 0) return i;
    return -1;
}

static void scope_up_add(Scope *sc, const char *name, int kind, int idx) {
    if (sc->nup == sc->capup) {
        sc->capup = sc->capup ? sc->capup * 2 : 4;
        sc->up_names = agmt_xrealloc(sc->up_names, sizeof(char *) * (size_t)sc->capup);
        sc->up_kind = agmt_xrealloc(sc->up_kind, sizeof(int) * (size_t)sc->capup);
        sc->up_idx = agmt_xrealloc(sc->up_idx, sizeof(int) * (size_t)sc->capup);
    }
    sc->up_names[sc->nup] = agmt_xstrdup(name);
    sc->up_kind[sc->nup] = kind;
    sc->up_idx[sc->nup] = idx;
    sc->nup++;
}

static bool scope_is_global(Scope *sc, const char *name) {
    for (int i = 0; i < sc->nglobals; i++)
        if (strcmp(sc->global_names[i], name) == 0) return true;
    return false;
}

static void scope_declare_global(Scope *sc, const char *name) {
    if (scope_is_global(sc, name)) return;
    if (sc->nglobals == sc->cglobals) {
        sc->cglobals = sc->cglobals ? sc->cglobals * 2 : 4;
        sc->global_names = agmt_xrealloc(sc->global_names, sizeof(char *) * (size_t)sc->cglobals);
    }
    sc->global_names[sc->nglobals++] = agmt_xstrdup(name);
}

/* Finds how the *direct parent* frame reaches the binding of `name`.
 *
 * Returns 1 and fills kind/idx on success:
 *   kind 0 -> the parent frame's local slot `idx`
 *   kind 1 -> the parent frame's own upvalue `idx`
 *
 * Intermediate scopes acquire an upvalue so that the chain stays one hop
 * long, exactly like a closure environment. */
static int resolve_upvalue(Scope *sc, const char *name, int *kind, int *idx) {
    Scope *p = sc->parent;
    if (!p) return 0;
    int slot = lt_find(&p->locals, name);
    if (slot >= 0) {
        p->locals.captured[slot] = true;    /* box it so writes are shared */
        *kind = 0;
        *idx = slot;
        return 1;
    }
    int ui = scope_up_find(p, name);
    if (ui < 0) {
        int k2 = 0, i2 = 0;
        if (!resolve_upvalue(p, name, &k2, &i2)) return 0;
        scope_up_add(p, name, k2, i2);
        ui = p->nup - 1;
    }
    *kind = 1;
    *idx = ui;
    return 1;
}

/* Makes `name` an upvalue of `sc`; returns its upvalue index or -1. */
static int make_upvalue(Scope *sc, const char *name) {
    int ui = scope_up_find(sc, name);
    if (ui >= 0) return ui;
    int kind = 0, idx = 0;
    if (!resolve_upvalue(sc, name, &kind, &idx)) return -1;
    scope_up_add(sc, name, kind, idx);
    return sc->nup - 1;
}

/* ------------------------------------------------------------- name access */

static void load_name(Scope *sc, const char *name) {
    if (sc->is_function) {
        if (scope_is_global(sc, name)) {
            emit(sc, OP_LOAD_GLOBAL, global_slot(sc->cc, name), 0);
            return;
        }
        int slot = lt_find(&sc->locals, name);
        if (slot >= 0) { emit(sc, OP_LOAD_LOCAL, slot, 0); return; }
        int ui = make_upvalue(sc, name);
        if (ui >= 0) { emit(sc, OP_LOAD_UPVAL, ui, 0); return; }
    }
    emit(sc, OP_LOAD_GLOBAL, global_slot(sc->cc, name), 0);
}

static void store_name(Scope *sc, const char *name) {
    if (sc->is_function) {
        if (scope_is_global(sc, name)) {
            emit(sc, OP_STORE_GLOBAL, global_slot(sc->cc, name), 0);
            return;
        }
        int slot = lt_find(&sc->locals, name);
        if (slot >= 0) {
            emit(sc, OP_STORE_LOCAL, slot, 0);
            return;
        }
        /* An assignment to a name that an enclosing function binds writes
         * through to that binding, which keeps closures intuitive. */
        int ui = make_upvalue(sc, name);
        if (ui >= 0) {
            emit(sc, OP_STORE_UPVAL, ui, 0);
            return;
        }
        slot = lt_add(&sc->locals, name);
        emit(sc, OP_STORE_LOCAL, slot, 0);
        return;
    }
    emit(sc, OP_STORE_GLOBAL, global_slot(sc->cc, name), 0);
}

/* ------------------------------------------------------------- expressions */

static void comp_expr(Scope *sc, Node *n);
static void comp_stmt(Scope *sc, Stmt *s);

static void comp_assign(Scope *sc, Node *target, Node *value) {
    if (target->kind == N_NAME) {
        comp_expr(sc, value);
        store_name(sc, target->name);
        return;
    }
    if (target->kind == N_INDEX) {
        comp_expr(sc, target->a);
        if (target->b) comp_expr(sc, target->b);
        else emit(sc, OP_NIL, 0, 0);
        comp_expr(sc, value);
        emit(sc, OP_SET_INDEX, 0, 0);
        return;
    }
    if (target->kind == N_ATTR) {
        comp_expr(sc, target->a);
        comp_expr(sc, value);
        emit(sc, OP_SET_ATTR, pool_intern(sc->cc->mod, target->name), 0);
        return;
    }
    cerror(sc->cc, target->line, "invalid assignment target");
}

static void emit_binop(Scope *sc, int op) {
    switch (op) {
        case 0: emit(sc, OP_ADD, 0, 0); break;
        case 1: emit(sc, OP_SUB, 0, 0); break;
        case 2: emit(sc, OP_MUL, 0, 0); break;
        case 3: emit(sc, OP_DIV, 0, 0); break;
        case 4: emit(sc, OP_FLOORDIV, 0, 0); break;
        case 5: emit(sc, OP_MOD, 0, 0); break;
        case 7: emit(sc, OP_POW, 0, 0); break;
        default: break;
    }
}

static void comp_augassign(Scope *sc, Node *target, Node *value, int op) {
    if (target->kind == N_NAME) {
        load_name(sc, target->name);
        comp_expr(sc, value);
        emit_binop(sc, op);
        store_name(sc, target->name);
        return;
    }
    if (target->kind == N_INDEX) {
        comp_expr(sc, target->a);
        if (target->b) comp_expr(sc, target->b); else emit(sc, OP_NIL, 0, 0);
        emit(sc, OP_INDEX, 0, 0);
        comp_expr(sc, value);
        emit_binop(sc, op);
        emit(sc, OP_SET_INDEX, 0, 0);
        return;
    }
    cerror(sc->cc, target->line, "invalid augmented assignment target");
}

static void comp_expr(Scope *sc, Node *n) {
    if (!n) return;
    sc->line = n->line;
    switch (n->kind) {
        case N_INT: emit_const(sc, agm_int(n->ival)); break;
        case N_FLOAT: emit_const(sc, agm_float(n->fval)); break;
        case N_STR: emit_const(sc, agm_strn(n->sval, strlen(n->sval))); break;
        case N_BOOL: emit(sc, n->ival ? OP_TRUE : OP_FALSE, 0, 0); break;
        case N_NONE: emit(sc, OP_NIL, 0, 0); break;
        case N_NAME: load_name(sc, n->name); break;
        case N_LIST:
            for (int i = 0; i < n->nkids; i++) comp_expr(sc, n->kids[i]);
            emit(sc, OP_BUILD_LIST, n->nkids, 0);
            break;
        case N_TUPLE:
            for (int i = 0; i < n->nkids; i++) comp_expr(sc, n->kids[i]);
            emit(sc, OP_BUILD_TUPLE, n->nkids, 0);
            break;
        case N_DICT:
            for (int i = 0; i + 1 < n->nkids; i += 2) {
                comp_expr(sc, n->kids[i]);
                comp_expr(sc, n->kids[i + 1]);
            }
            emit(sc, OP_BUILD_DICT, n->nkids / 2, 0);
            break;
        case N_CALL:
            comp_expr(sc, n->a);
            for (int i = 0; i < n->nkids; i++) comp_expr(sc, n->kids[i]);
            emit(sc, OP_CALL, n->nkids, 0);
            break;
        case N_ATTR:
            comp_expr(sc, n->a);
            emit(sc, OP_GET_ATTR, pool_intern(sc->cc->mod, n->name), 0);
            break;
        case N_INDEX:
            comp_expr(sc, n->a);
            if (n->b) comp_expr(sc, n->b);
            else emit(sc, OP_NIL, 0, 0);
            emit(sc, OP_INDEX, 0, 0);
            break;
        case N_UNOP:
            comp_expr(sc, n->a);
            emit(sc, n->op == 1 ? OP_NOT : OP_NEG, 0, 0);
            break;
        case N_BINOP:
            comp_expr(sc, n->a);
            comp_expr(sc, n->b);
            emit_binop(sc, n->op);
            break;
        case N_COMPARE:
            comp_expr(sc, n->a);
            comp_expr(sc, n->b);
            switch (n->op) {
                case 0: emit(sc, OP_LT, 0, 0); break;
                case 1: emit(sc, OP_LE, 0, 0); break;
                case 2: emit(sc, OP_GT, 0, 0); break;
                case 3: emit(sc, OP_GE, 0, 0); break;
                case 4: emit(sc, OP_EQ, 0, 0); break;
                case 5: emit(sc, OP_NE, 0, 0); break;
                case 6: emit(sc, OP_IN, 0, 0); break;
                case 7: emit(sc, OP_IN, 0, 0); emit(sc, OP_NOT, 0, 0); break;
                case 8: emit(sc, OP_IS, 0, 0); break;
                case 9: emit(sc, OP_IS_NOT, 0, 0); break;
                default: break;
            }
            break;
        case N_AND: {
            comp_expr(sc, n->a);
            int jf = sc->fn->len;
            emit(sc, OP_JUMP_IF_FALSE, 0, 0);
            comp_expr(sc, n->b);
            int je = sc->fn->len;
            emit(sc, OP_JUMP, 0, 0);
            sc->fn->code[jf].a = sc->fn->len;
            emit(sc, OP_FALSE, 0, 0);
            sc->fn->code[je].a = sc->fn->len;
            break;
        }
        case N_OR: {
            comp_expr(sc, n->a);
            int jt = sc->fn->len;
            emit(sc, OP_JUMP_IF_TRUE, 0, 0);
            comp_expr(sc, n->b);
            int je = sc->fn->len;
            emit(sc, OP_JUMP, 0, 0);
            sc->fn->code[jt].a = sc->fn->len;
            emit(sc, OP_TRUE, 0, 0);
            sc->fn->code[je].a = sc->fn->len;
            break;
        }
        case N_BOOLOP:
            break;
        case N_COND: {
            comp_expr(sc, n->c);
            int jf = sc->fn->len;
            emit(sc, OP_JUMP_IF_FALSE, 0, 0);
            comp_expr(sc, n->a);
            int je = sc->fn->len;
            emit(sc, OP_JUMP, 0, 0);
            sc->fn->code[jf].a = sc->fn->len;
            comp_expr(sc, n->b);
            sc->fn->code[je].a = sc->fn->len;
            break;
        }
    }
}

/* -------------------------------------------------------------- statements */

static void comp_block(Scope *sc, Stmt **body, int n) {
    for (int i = 0; i < n; i++) comp_stmt(sc, body[i]);
}

static int module_add_func(Module *m, Func *fn) {
    if (m->nfuncs == m->cfuncs) {
        m->cfuncs = m->cfuncs ? m->cfuncs * 2 : 16;
        m->funcs = agmt_xrealloc(m->funcs, sizeof(Func *) * (size_t)m->cfuncs);
    }
    int idx = m->nfuncs++;
    m->funcs[idx] = fn;
    return idx;
}

static void scope_free(Scope *sc) {
    lt_free(&sc->locals);
    for (int i = 0; i < sc->nup; i++) free(sc->up_names[i]);
    free(sc->up_names);
    free(sc->up_kind);
    free(sc->up_idx);
    for (int i = 0; i < sc->nglobals; i++) free(sc->global_names[i]);
    free(sc->global_names);
    memset(sc, 0, sizeof(*sc));
}

/* Name collector used to pre-declare locals. */
typedef struct {
    char **names;
    int n, cap;
} NameList;

static void nl_add(NameList *l, const char *name) {
    for (int i = 0; i < l->n; i++)
        if (strcmp(l->names[i], name) == 0) return;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->names = agmt_xrealloc(l->names, sizeof(char *) * (size_t)l->cap);
    }
    l->names[l->n++] = agmt_xstrdup(name);
}

static void nl_free(NameList *l) {
    for (int i = 0; i < l->n; i++) free(l->names[i]);
    free(l->names);
    memset(l, 0, sizeof(*l));
}

/* Collects the names a function body binds. Nested definitions and parallel
 * bodies own their own scopes, so the walk stops at their bodies. */
static void collect_locals(Stmt **body, int n, NameList *out, NameList *globals) {
    for (int i = 0; i < n; i++) {
        Stmt *s = body[i];
        if (!s) continue;
        switch (s->kind) {
            case S_ASSIGN:
                if (s->target && s->target->kind == N_NAME) nl_add(out, s->target->name);
                break;
            case S_AUGASSIGN:
                if (s->target && s->target->kind == N_NAME) nl_add(out, s->target->name);
                break;
            case S_FOR:
                if (s->target) nl_add(out, s->target->name);
                break;
            case S_DEF:
                nl_add(out, s->name);
                continue;   /* the nested function owns its own scope */
            case S_PARFOR:
                continue;   /* the body runs as its own function */
            case S_GLOBAL:
                if (s->name) nl_add(globals, s->name);
                break;
            default: break;
        }
        collect_locals(s->body, s->nbody, out, globals);
        collect_locals(s->orelse, s->norelse, out, globals);
    }
}

/* True when an enclosing function scope binds `name`.
 *
 * The search starts at `sc` itself: `sc` is the scope that holds the nested
 * definition, so a binding there is the one a closure writes through. The
 * module scope never binds anything (its names are globals), so the search
 * stops there on its own. */
static bool bound_in_ancestor(Scope *sc, const char *name) {
    for (Scope *p = sc; p; p = p->parent)
        if (p->is_function && lt_find(&p->locals, name) >= 0) return true;
    return false;
}

static void comp_def(Scope *sc, Stmt *s) {
    Compiler *cc = sc->cc;
    Module *m = cc->mod;

    Func *fn = agmt_xmalloc(sizeof(Func));
    memset(fn, 0, sizeof(*fn));
    fn->name = agmt_xstrdup(s->name);
    fn->contract_requires = agmt_node_clone(s->requires);
    fn->contract_ensures = agmt_node_clone(s->ensures);
    if (s->requires_src) fn->contract_requires_src = agmt_xstrdup(s->requires_src);
    if (s->ensures_src) fn->contract_ensures_src = agmt_xstrdup(s->ensures_src);

    int nparams = s->params ? s->params->nkids : 0;
    fn->nparams = nparams;

    Scope inner;
    memset(&inner, 0, sizeof(inner));
    inner.cc = cc;
    inner.fn = fn;
    lt_init(&inner.locals);
    inner.is_function = true;
    inner.parent = sc->is_function ? sc : NULL;
    inner.line = s->line;

    fn->param_names = agmt_xmalloc(sizeof(char *) * (size_t)(nparams ? nparams : 1));
    fn->def_idx = agmt_xmalloc(sizeof(int) * (size_t)(nparams ? nparams : 1));
    fn->nparam_names = nparams;
    int ndef = 0;
    for (int i = 0; i < nparams; i++) {
        Node *entry = s->params->kids[i];
        lt_add(&inner.locals, entry->kids[0]->name);
        fn->param_names[i] = agmt_xstrdup(entry->kids[0]->name);
        Node *pdef = entry->kids[2];
        if (pdef && pdef->kind != N_NONE) fn->def_idx[ndef++] = i;
    }
    fn->ndefaults = ndef;

    /* Pre-declare locals and globals so scoping does not depend on the order
     * of statements. A name that an enclosing function already binds stays
     * an upvalue, so an assignment inside a closure writes through to it. */
    NameList locals = {0}, globals = {0};
    collect_locals(s->body, s->nbody, &locals, &globals);
    for (int i = 0; i < globals.n; i++) scope_declare_global(&inner, globals.names[i]);
    for (int i = 0; i < locals.n; i++) {
        if (lt_find(&inner.locals, locals.names[i]) >= 0) continue;
        if (scope_is_global(&inner, locals.names[i])) continue;
        if (bound_in_ancestor(sc, locals.names[i])) continue;
        lt_add(&inner.locals, locals.names[i]);
    }
    nl_free(&locals);
    nl_free(&globals);

    comp_block(&inner, s->body, s->nbody);
    emit(&inner, OP_NIL, 0, 0);
    emit(&inner, OP_RETURN, 0, 0);

    fn->nlocals = inner.locals.n;
    fn->captured = agmt_xmalloc(sizeof(bool) * (size_t)(inner.locals.n ? inner.locals.n : 1));
    for (int i = 0; i < inner.locals.n; i++) fn->captured[i] = inner.locals.captured[i];

    fn->nupvals = inner.nup;
    if (inner.nup > 0) {
        fn->up_kind = agmt_xmalloc(sizeof(int) * (size_t)inner.nup);
        fn->up_idx = agmt_xmalloc(sizeof(int) * (size_t)inner.nup);
        fn->up_names = agmt_xmalloc(sizeof(char *) * (size_t)inner.nup);
        for (int i = 0; i < inner.nup; i++) {
            fn->up_kind[i] = inner.up_kind[i];
            fn->up_idx[i] = inner.up_idx[i];
            fn->up_names[i] = agmt_xstrdup(inner.up_names[i] ? inner.up_names[i] : "");
        }
    }

    scope_free(&inner);

    /* Default values are evaluated in the enclosing scope, pushed on the stack
     * and consumed by OP_MAKE_FUNC. */
    for (int i = 0; i < nparams; i++) {
        Node *pdef = s->params->kids[i]->kids[2];
        if (pdef && pdef->kind != N_NONE) comp_expr(sc, pdef);
    }
    int fidx = module_add_func(m, fn);
    emit(sc, OP_MAKE_FUNC, fidx, ndef);
    store_name(sc, s->name);
}

/* Compiles the body of a `parallel for` loop into a one-argument function.
 *
 * The body runs on its own thread with its own frame, so the names it
 * assigns are local to the iteration unless the body declares them
 * `global`. The value of the last expression of the body is the result of
 * the iteration. */
static int comp_parallel_body(Scope *sc, Stmt *s) {
    Func *body = agmt_xmalloc(sizeof(Func));
    memset(body, 0, sizeof(*body));
    Scope inner;
    memset(&inner, 0, sizeof(inner));
    inner.cc = sc->cc;
    inner.fn = body;
    lt_init(&inner.locals);
    inner.is_function = true;
    inner.line = s->line;
    lt_add(&inner.locals, s->target->name);

    NameList locals = {0}, globals = {0};
    CopyIn *copy_in = NULL;
    int ncopy = 0;
    collect_locals(s->body, s->nbody, &locals, &globals);
    for (int i = 0; i < globals.n; i++) scope_declare_global(&inner, globals.names[i]);
    for (int i = 0; i < locals.n; i++) {
        if (lt_find(&inner.locals, locals.names[i]) >= 0) continue;
        if (scope_is_global(&inner, locals.names[i])) continue;
        int slot = lt_add(&inner.locals, locals.names[i]);
        /* A name the body assigns starts out as a copy of the global of the
         * same name. The body can therefore read a value that was computed
         * before the loop without racing on it; writing to the global
         * itself needs an explicit `global` declaration. */
        copy_in = agmt_xrealloc(copy_in, sizeof(CopyIn) * (size_t)(ncopy + 1));
        copy_in[ncopy].slot = slot;
        copy_in[ncopy].name = agmt_xstrdup(locals.names[i]);
        ncopy++;
    }
    nl_free(&locals);
    nl_free(&globals);

    for (int i = 0; i < ncopy; i++) {
        /* A name that only the body binds has no global to copy, so the
         * copy-in reads None rather than failing. */
        emit(&inner, OP_LOAD_GLOBAL_DEFAULT, global_slot(sc->cc, copy_in[i].name), 0);
        emit(&inner, OP_STORE_LOCAL, copy_in[i].slot, 0);
        free(copy_in[i].name);
    }
    free(copy_in);

    for (int i = 0; i + 1 < s->nbody; i++) comp_stmt(&inner, s->body[i]);
    if (s->nbody == 0) {
        emit(&inner, OP_NIL, 0, 0);
    } else {
        Stmt *last = s->body[s->nbody - 1];
        if (last->kind == S_EXPR) {
            /* The value of the last expression is the result of the
             * iteration. */
            comp_expr(&inner, last->expr);
        } else {
            comp_stmt(&inner, last);
            emit(&inner, OP_NIL, 0, 0);
        }
    }
    emit(&inner, OP_RETURN, 0, 0);

    body->nlocals = inner.locals.n;
    body->nparams = 1;
    body->captured = agmt_xmalloc(sizeof(bool) * (size_t)(inner.locals.n ? inner.locals.n : 1));
    for (int i = 0; i < inner.locals.n; i++) body->captured[i] = false;
    scope_free(&inner);
    return module_add_func(sc->cc->mod, body);
}

static void comp_stmt(Scope *sc, Stmt *s) {
    if (!s) return;
    sc->line = s->line;
    switch (s->kind) {
        case S_EXPR:
            comp_expr(sc, s->expr);
            emit(sc, OP_POP, 0, 0);
            break;
        case S_ASSIGN:
            comp_assign(sc, s->target, s->expr);
            break;
        case S_AUGASSIGN:
            comp_augassign(sc, s->target, s->expr2, s->op);
            break;
        case S_GLOBAL:
            if (sc->is_function) scope_declare_global(sc, s->name);
            break;
        case S_IF: {
            comp_expr(sc, s->expr);
            int jf = sc->fn->len;
            emit(sc, OP_JUMP_IF_FALSE, 0, 0);
            comp_block(sc, s->body, s->nbody);
            if (s->norelse > 0) {
                int je = sc->fn->len;
                emit(sc, OP_JUMP, 0, 0);
                sc->fn->code[jf].a = sc->fn->len;
                comp_block(sc, s->orelse, s->norelse);
                sc->fn->code[je].a = sc->fn->len;
            } else {
                sc->fn->code[jf].a = sc->fn->len;
            }
            break;
        }
        case S_WHILE: {
            /* The loop record is pushed once, before the condition. */
            int lp = sc->fn->len;
            emit(sc, OP_LOOP_PUSH, 0, 0);
            int top = sc->fn->len;
            comp_expr(sc, s->expr);
            int jf = sc->fn->len;
            emit(sc, OP_JUMP_IF_FALSE, 0, 0);
            sc->loop_depth++;
            comp_block(sc, s->body, s->nbody);
            sc->loop_depth--;
            emit(sc, OP_JUMP, 0, 0);
            sc->fn->code[sc->fn->len - 1].a = top;
            int exit_lbl = sc->fn->len;
            emit(sc, OP_LOOP_POP, 0, 0);
            int after_lbl = sc->fn->len;
            sc->fn->code[jf].a = exit_lbl;
            sc->fn->code[lp].a = top;         /* continue target */
            sc->fn->code[lp].b = after_lbl;    /* break target */
            break;
        }
        case S_FOR: {
            /* The iterator lives on the operand stack for the whole loop.
             * The normal exit path drops it inside OP_FOR_ITER; the break
             * path drops it explicitly. */
            comp_expr(sc, s->expr);
            emit(sc, OP_GET_ITER, 0, 0);
            int lp = sc->fn->len;
            emit(sc, OP_LOOP_PUSH, 0, 0);
            int top = sc->fn->len;
            int jf = sc->fn->len;
            emit(sc, OP_FOR_ITER, 0, 0);
            store_name(sc, s->target->name);
            sc->loop_depth++;
            comp_block(sc, s->body, s->nbody);
            sc->loop_depth--;
            emit(sc, OP_JUMP, 0, 0);
            sc->fn->code[sc->fn->len - 1].a = top;
            int exit_lbl = sc->fn->len;
            emit(sc, OP_LOOP_POP, 0, 0);
            int jexit = sc->fn->len;
            emit(sc, OP_JUMP, 0, 0);
            int break_lbl = sc->fn->len;
            emit(sc, OP_POP, 0, 0);          /* break path drops the iterator */
            int after_lbl = sc->fn->len;
            sc->fn->code[jexit].a = after_lbl;
            sc->fn->code[jf].a = exit_lbl;
            sc->fn->code[lp].a = top;
            sc->fn->code[lp].b = break_lbl;
            break;
        }
        case S_PARFOR:
        case S_PARASSIGN: {
            int bidx = comp_parallel_body(sc, s);
            comp_expr(sc, s->expr);
            emit(sc, OP_PARFOR, bidx, 0);
            if (s->kind == S_PARASSIGN) store_name(sc, s->name);
            else emit(sc, OP_POP, 0, 0);
            break;
        }
        case S_RETURN:
            if (s->expr) comp_expr(sc, s->expr);
            else emit(sc, OP_NIL, 0, 0);
            emit(sc, OP_RETURN, 0, 0);
            break;
        case S_BREAK:
            emit(sc, OP_BREAK, 0, 0);
            break;
        case S_CONTINUE:
            emit(sc, OP_CONTINUE, 0, 0);
            break;
        case S_DEF:
            comp_def(sc, s);
            break;
        case S_IMPORT:
            emit(sc, OP_IMPORT, pool_intern(sc->cc->mod, s->name), 0);
            store_name(sc, s->name);
            break;
        case S_ASSERT:
            comp_expr(sc, s->expr);
            if (s->expr2) {
                comp_expr(sc, s->expr2);
                emit(sc, OP_ASSERT, 1, 0);
            } else {
                emit(sc, OP_ASSERT, 0, 0);
            }
            break;
        case S_PASS:
        default:
            break;
    }
}

/* ------------------------------------------------------------------ entry */

bool agmt_compile(Program *prog, AgmCtx *ctx, Module *mod, char *err, size_t errlen) {
    Compiler cc;
    memset(&cc, 0, sizeof(cc));
    cc.prog = prog;
    cc.mod = mod;
    cc.ctx = ctx;

    Scope top;
    memset(&top, 0, sizeof(top));
    top.cc = &cc;
    top.fn = agmt_xmalloc(sizeof(Func));
    memset(top.fn, 0, sizeof(Func));
    lt_init(&top.locals);
    top.is_function = false;
    top.line = 1;

    /* The value of the last expression of the program is the value of the
     * program. A reader shows it; a program that ignores it loses
     * nothing. */
    int nstmts = prog->nstmts;
    bool tail_value = false;
    if (nstmts > 0 && prog->stmts[nstmts - 1] &&
        prog->stmts[nstmts - 1]->kind == S_EXPR) {
        comp_block(&top, prog->stmts, nstmts - 1);
        Stmt *last = prog->stmts[nstmts - 1];
        top.line = last->line;
        comp_expr(&top, last->expr);
        tail_value = true;
    } else {
        comp_block(&top, prog->stmts, nstmts);
    }

    /* Optional named entry point: call it once the module body has run. */
    if (mod->entry_name && mod->entry_name[0]) {
        int slot = global_slot(&cc, mod->entry_name);
        emit(&top, OP_LOAD_GLOBAL, slot, 0);
        emit(&top, OP_CALL, 0, 0);
        emit(&top, OP_POP, 0, 0);
    }

    if (!tail_value) emit(&top, OP_NIL, 0, 0);
    emit(&top, OP_RETURN, 0, 0);

    top.fn->nlocals = 0;
    top.fn->captured = agmt_xmalloc(sizeof(bool));
    mod->entry = module_add_func(mod, top.fn);

    scope_free(&top);

    if (cc.error[0]) {
        snprintf(err, errlen, "%s", cc.error);
        return false;
    }
    return true;
}
