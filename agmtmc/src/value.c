/* AGMtMC runtime values: tagged, refcounted, with dual (AD) and native handles. */
#include "agmtmc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------- allocation */

void *agmt_xmalloc(size_t n) {
    void *p = calloc(1, n ? n : 1);
    if (!p) { fprintf(stderr, "agmtmc: out of memory\n"); exit(70); }
    return p;
}

void *agmt_xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "agmtmc: out of memory\n"); exit(70); }
    return q;
}

char *agmt_xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = agmt_xmalloc(n);
    memcpy(p, s, n);
    return p;
}

double agmt_now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---------------------------------------------------------------- values */

AgmValue agm_nil(void) { AgmValue v; memset(&v, 0, sizeof(v)); v.t = AGM_NIL; return v; }
AgmValue agm_bool(bool b) { AgmValue v; memset(&v, 0, sizeof(v)); v.t = AGM_BOOL; v.u.i = b ? 1 : 0; return v; }
AgmValue agm_int(int64_t i) { AgmValue v; memset(&v, 0, sizeof(v)); v.t = AGM_INT; v.u.i = i; return v; }
AgmValue agm_float(double f) { AgmValue v; memset(&v, 0, sizeof(v)); v.t = AGM_FLOAT; v.u.f = f; return v; }
AgmValue agm_dual(double val, double g) {
    AgmDual *d = agmt_xmalloc(sizeof(AgmDual));
    d->rc = 1;
    d->v = val;
    d->g = g;
    AgmValue v; memset(&v, 0, sizeof(v)); v.t = AGM_DUAL; v.u.dual = d; return v;
}

AgmValue agm_str_take(char *s, size_t n) {
    AgmStr *s2 = agmt_xmalloc(sizeof(AgmStr));
    s2->rc = 1; s2->len = n; s2->p = s;
    AgmValue v; memset(&v, 0, sizeof(v));
    v.t = AGM_STR;
    v.u.str = s2;
    return v;
}

AgmValue agm_strn(const char *s, size_t n) {
    char *p = agmt_xmalloc(n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return agm_str_take(p, n);
}

AgmValue agm_str(const char *s) { return agm_strn(s, strlen(s)); }

AgmValue agm_bytes(const char *s, size_t n) {
    AgmValue v = agm_strn(s, n);
    v.t = AGM_BYTES;
    return v;
}

AgmValue agm_list(void) {
    AgmList *l = agmt_xmalloc(sizeof(AgmList));
    l->rc = 1;
    AgmValue v; memset(&v, 0, sizeof(v));
    v.t = AGM_LIST;
    v.u.list = l;
    return v;
}

AgmValue agm_tuple(void) {
    AgmTuple *t = agmt_xmalloc(sizeof(AgmTuple));
    t->rc = 1;
    AgmValue v; memset(&v, 0, sizeof(v));
    v.t = AGM_TUPLE;
    v.u.tuple = t;
    return v;
}

/* ----------------------------------------------------------------- dicts */

typedef struct {
    uint64_t hash;
    AgmValue key;
    AgmValue val;
    int used;
} DictEntry;

typedef struct {
    DictEntry *entries;
    size_t cap, count;
} Dict;

static Dict *dict_new(void) {
    Dict *d = agmt_xmalloc(sizeof(Dict));
    d->cap = 16;
    d->entries = agmt_xmalloc(sizeof(DictEntry) * d->cap);
    d->count = 0;
    return d;
}

static void dict_free(Dict *d) {
    for (size_t i = 0; i < d->cap; i++) {
        if (d->entries[i].used) {
            agm_release(d->entries[i].key);
            agm_release(d->entries[i].val);
        }
    }
    free(d->entries);
    free(d);
}

static uint64_t hash_bytes(const void *p, size_t n, uint64_t seed) {
    const unsigned char *b = p;
    uint64_t h = seed;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t agm_hash(AgmValue v) {
    switch (v.t) {
        case AGM_BOOL: return hash_bytes(&v.u.i, sizeof(v.u.i), 0x9e3779b97f4a7c15ULL);
        case AGM_INT: {
            double d = (double)v.u.i;
            return hash_bytes(&d, sizeof(d), 0x9e3779b97f4a7c15ULL);
        }
        case AGM_FLOAT: return hash_bytes(&v.u.f, sizeof(v.u.f), 0x9e3779b97f4a7c15ULL);
        case AGM_STR:
        case AGM_BYTES: return hash_bytes(v.u.str->p, v.u.str->len, 0x9e3779b97f4a7c15ULL);
        case AGM_DUAL: return hash_bytes(&v.u.dual->v, sizeof(v.u.dual->v), 0x9e3779b97f4a7c15ULL);
        case AGM_NIL: return 0xdeadbeefULL;
        case AGM_FUNC: return (uint64_t)(uintptr_t)v.u.func;
        case AGM_ITER: return (uint64_t)(uintptr_t)v.u.iter;
        case AGM_MODULE: return (uint64_t)(uintptr_t)v.u.mod;
        case AGM_NATIVE: return (uint64_t)(uintptr_t)v.u.native;
        case AGM_METHOD: return (uint64_t)(uintptr_t)v.u.method;
        default: return (uint64_t)(uintptr_t)v.u.str;
    }
}

AgmValue agm_method(AgmNativeFn fn, AgmValue recv) {
    AgmMethod *m = agmt_xmalloc(sizeof(AgmMethod));
    m->fn = fn;
    m->recv = agmt_xmalloc(sizeof(AgmValue));
    *m->recv = recv;
    m->rc = 1;
    agm_retain(recv);
    AgmValue v;
    memset(&v, 0, sizeof(v));
    v.t = AGM_METHOD;
    v.u.method = m;
    return v;
}

AgmValue agm_dict(void) {
    AgmDictObj *o = agmt_xmalloc(sizeof(AgmDictObj));
    o->rc = 1;
    o->table = dict_new();
    AgmValue v; memset(&v, 0, sizeof(v));
    v.t = AGM_DICT;
    v.u.dict = o;
    return v;
}

static void dict_grow(Dict *d) {
    size_t ncap = d->cap * 2;
    DictEntry *ne = agmt_xmalloc(sizeof(DictEntry) * ncap);
    for (size_t i = 0; i < d->cap; i++) {
        if (!d->entries[i].used) continue;
        size_t j = d->entries[i].hash & (ncap - 1);
        while (ne[j].used) j = (j + 1) & (ncap - 1);
        ne[j] = d->entries[i];
    }
    free(d->entries);
    d->entries = ne;
    d->cap = ncap;
}

void agm_dict_set(AgmValue dv, AgmValue key, AgmValue val) {
    Dict *d = dv.u.dict->table;
    uint64_t h = agm_hash(key);
    size_t i = h & (d->cap - 1);
    while (d->entries[i].used) {
        if (d->entries[i].hash == h && agm_equals(d->entries[i].key, key)) {
            agm_release(d->entries[i].val);
            agm_retain(val);
            d->entries[i].val = val;
            return;
        }
        i = (i + 1) & (d->cap - 1);
    }
    if ((d->count + 1) * 10 >= d->cap * 7) {
        dict_grow(d);
        i = h & (d->cap - 1);
        while (d->entries[i].used) i = (i + 1) & (d->cap - 1);
    }
    d->entries[i].used = 1;
    d->entries[i].hash = h;
    agm_retain(key);
    agm_retain(val);
    d->entries[i].key = key;
    d->entries[i].val = val;
    d->count++;
}

bool agm_dict_get(AgmValue dv, AgmValue key, AgmValue *out) {
    Dict *d = dv.u.dict->table;
    uint64_t h = agm_hash(key);
    size_t i = h & (d->cap - 1);
    while (d->entries[i].used) {
        if (d->entries[i].hash == h && agm_equals(d->entries[i].key, key)) {
            if (out) *out = d->entries[i].val;
            return true;
        }
        i = (i + 1) & (d->cap - 1);
    }
    return false;
}

bool agm_dict_has(AgmValue dv, AgmValue key) { return agm_dict_get(dv, key, NULL); }

int64_t agm_dict_len(AgmValue dv) {
    Dict *d = dv.u.dict->table;
    return (int64_t)d->count;
}

AgmValue agm_dict_keys(AgmValue dv) {
    Dict *d = dv.u.dict->table;
    AgmValue out = agm_list();
    for (size_t i = 0; i < d->cap; i++)
        if (d->entries[i].used) agm_list_append(out, d->entries[i].key);
    return out;
}

AgmValue agm_dict_values(AgmValue dv) {
    Dict *d = dv.u.dict->table;
    AgmValue out = agm_list();
    for (size_t i = 0; i < d->cap; i++)
        if (d->entries[i].used) agm_list_append(out, d->entries[i].val);
    return out;
}

/* ------------------------------------------------------------ retain/free */

void agm_retain(AgmValue v) {
    switch (v.t) {
        case AGM_STR: case AGM_BYTES: atomic_fetch_add(&v.u.str->rc, 1); break;
        case AGM_LIST: atomic_fetch_add(&v.u.list->rc, 1); break;
        case AGM_TUPLE: atomic_fetch_add(&v.u.tuple->rc, 1); break;
        case AGM_DICT: atomic_fetch_add(&v.u.dict->rc, 1); break;
        case AGM_METHOD:
            atomic_fetch_add(&v.u.method->rc, 1);
            agm_retain(*v.u.method->recv);
            break;
        case AGM_FUNC:
            /* The captured cells and the default values belong to the
             * closure: they live as long as the closure does, and they
             * are released when it is destroyed. A reference to the
             * closure is not a reference to them. */
            atomic_fetch_add(&v.u.func->rc, 1);
            break;
        case AGM_ITER: atomic_fetch_add(&v.u.iter->rc, 1); break;
        case AGM_DUAL: atomic_fetch_add(&v.u.dual->rc, 1); break;
        default: break;
    }
}

AgmCell *agmt_cell_new(void) {
    AgmCell *c = agmt_xmalloc(sizeof(AgmCell));
    c->v = agm_nil();
    c->rc = 1;
    return c;
}

void agmt_cell_retain(AgmCell *c) { if (c) atomic_fetch_add(&c->rc, 1); }

void agmt_cell_release(AgmCell *c) {
    if (!c) return;
    if (atomic_fetch_sub(&c->rc, 1) == 1) {
        agm_release(c->v);
        free(c);
    }
}

void agm_release(AgmValue v) {
    switch (v.t) {
        case AGM_STR: case AGM_BYTES:
            if (atomic_fetch_sub(&v.u.str->rc, 1) == 1) { free(v.u.str->p); free(v.u.str); }
            break;
        case AGM_LIST:
            if (atomic_fetch_sub(&v.u.list->rc, 1) == 1) {
                for (size_t i = 0; i < v.u.list->len; i++) agm_release(v.u.list->items[i]);
                free(v.u.list->items);
                free(v.u.list);
            }
            break;
        case AGM_TUPLE:
            if (atomic_fetch_sub(&v.u.tuple->rc, 1) == 1) {
                for (size_t i = 0; i < v.u.tuple->len; i++) agm_release(v.u.tuple->items[i]);
                free(v.u.tuple->items);
                free(v.u.tuple);
            }
            break;
        case AGM_DICT:
            if (atomic_fetch_sub(&v.u.dict->rc, 1) == 1) { dict_free(v.u.dict->table); free(v.u.dict); }
            break;
        case AGM_DUAL:
            if (atomic_fetch_sub(&v.u.dual->rc, 1) == 1) free(v.u.dual);
            break;
        case AGM_METHOD:
            if (atomic_fetch_sub(&v.u.method->rc, 1) == 1) {
                agm_release(*v.u.method->recv);
                free(v.u.method->recv);
                free(v.u.method);
            }
            break;
        case AGM_FUNC:
            if (atomic_fetch_sub(&v.u.func->rc, 1) == 1) {
                for (int i = 0; i < v.u.func->nupvals; i++) agmt_cell_release(v.u.func->upvals[i]);
                free(v.u.func->upvals);
                for (int i = 0; i < v.u.func->ndefaults; i++) agm_release(v.u.func->defaults[i]);
                free(v.u.func->defaults);
                free(v.u.func->name);
                free(v.u.func);
            }
            break;
        case AGM_ITER:
            if (atomic_fetch_sub(&v.u.iter->rc, 1) == 1) {
                agm_release(v.u.iter->seq);
                free(v.u.iter);
            }
            break;
        default: break;
    }
}

/* ------------------------------------------------------------------ lists */

void agm_list_append(AgmValue list, AgmValue item) {
    AgmList *l = list.u.list;
    if (l->len == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->items = agmt_xrealloc(l->items, sizeof(AgmValue) * l->cap);
    }
    agm_retain(item);
    l->items[l->len++] = item;
}

int64_t agm_list_len(AgmValue list) { return (int64_t)list.u.list->len; }

AgmValue agm_list_get(AgmValue list, int64_t i) {
    AgmList *l = list.u.list;
    if (i < 0) i += l->len;
    if (i < 0 || i >= (int64_t)l->len) {
        fprintf(stderr, "agmtmc: list index out of range\n");
        exit(70);
    }
    return l->items[i];
}

void agm_list_set(AgmValue list, int64_t i, AgmValue v) {
    AgmList *l = list.u.list;
    if (i < 0) i += l->len;
    if (i < 0 || i >= (int64_t)l->len) {
        fprintf(stderr, "agmtmc: list index out of range\n");
        exit(70);
    }
    agm_retain(v);
    agm_release(l->items[i]);
    l->items[i] = v;
}

/* --------------------------------------------------------------- semantics */

const char *agm_typename(AgmValue v) {
    switch (v.t) {
        case AGM_NIL: return "NoneType";
        case AGM_BOOL: return "bool";
        case AGM_INT: return "int";
        case AGM_FLOAT: return "float";
        case AGM_STR: return "str";
        case AGM_BYTES: return "bytes";
        case AGM_LIST: return "list";
        case AGM_DICT: return "dict";
        case AGM_TUPLE: return "tuple";
        case AGM_DUAL: return "dual";
        case AGM_FUNC: return "function";
        case AGM_ITER: return "iterator";
        case AGM_MODULE: return "module";
        case AGM_NATIVE: return "builtin";
        case AGM_METHOD: return "method";
        case AGM_NFUNC: return "function";
    }
    return "object";
}

bool agm_truthy(AgmValue v) {
    switch (v.t) {
        case AGM_NIL: return false;
        case AGM_BOOL: return v.u.i != 0;
        case AGM_INT: return v.u.i != 0;
        case AGM_FLOAT: return v.u.f != 0.0;
        case AGM_STR: case AGM_BYTES: return v.u.str->len > 0;
        case AGM_LIST: return v.u.list->len > 0;
        case AGM_TUPLE: return v.u.tuple->len > 0;
        case AGM_DICT: return agm_dict_len(v) > 0;
        default: return true;
    }
}

double agm_as_double(AgmValue v) {
    switch (v.t) {
        case AGM_INT: return (double)v.u.i;
        case AGM_FLOAT: return v.u.f;
        case AGM_BOOL: return v.u.i ? 1.0 : 0.0;
        case AGM_DUAL: return v.u.dual->v;
        default: return 0.0;
    }
}

int64_t agm_as_int(AgmValue v) {
    switch (v.t) {
        case AGM_INT: return v.u.i;
        case AGM_FLOAT: return (int64_t)v.u.f;
        case AGM_BOOL: return v.u.i;
        case AGM_DUAL: return (int64_t)v.u.dual->v;
        default: return 0;
    }
}

/* The `is` operator asks whether two values are the *same* value.
 *
 * Scalars compare by content (there is only one None and one True), while
 * reference values compare by identity so that `a is b` stays meaningful
 * for lists, strings and functions. */
bool agm_identical(AgmValue a, AgmValue b) {
    if (a.t != b.t) return false;
    switch (a.t) {
        case AGM_NIL: return true;
        case AGM_BOOL: return a.u.i == b.u.i;
        case AGM_INT: return a.u.i == b.u.i;
        case AGM_FLOAT: return a.u.f == b.u.f;
        case AGM_DUAL: return a.u.dual->v == b.u.dual->v && a.u.dual->g == b.u.dual->g;
        case AGM_STR: case AGM_BYTES:
            return a.u.str == b.u.str ||
                   (a.u.str->len == b.u.str->len &&
                    memcmp(a.u.str->p, b.u.str->p, a.u.str->len) == 0);
        case AGM_LIST: return a.u.list == b.u.list;
        case AGM_TUPLE: return a.u.tuple == b.u.tuple;
        case AGM_DICT: return a.u.dict == b.u.dict;
        case AGM_FUNC: return a.u.func == b.u.func;
        case AGM_NFUNC: return a.u.i == b.u.i;
        case AGM_ITER: return a.u.iter == b.u.iter;
        case AGM_MODULE: return a.u.mod == b.u.mod;
        case AGM_NATIVE: return a.u.native == b.u.native;
        case AGM_METHOD: return a.u.method == b.u.method;
    }
    return false;
}

bool agm_equals(AgmValue a, AgmValue b) {
    if (a.t == AGM_INT && b.t == AGM_FLOAT) return (double)a.u.i == b.u.f;
    if (a.t == AGM_FLOAT && b.t == AGM_INT) return a.u.f == (double)b.u.i;
    if (a.t == AGM_BOOL && b.t == AGM_INT) return (a.u.i != 0) == (b.u.i != 0);
    if (a.t == AGM_INT && b.t == AGM_BOOL) return (a.u.i != 0) == (b.u.i != 0);
    if (a.t != b.t) return false;
    switch (a.t) {
        case AGM_NIL: return true;
        case AGM_BOOL: return a.u.i == b.u.i;
        case AGM_INT: return a.u.i == b.u.i;
        case AGM_FLOAT: return a.u.f == b.u.f;
        case AGM_STR: case AGM_BYTES:
            return a.u.str->len == b.u.str->len &&
                   memcmp(a.u.str->p, b.u.str->p, a.u.str->len) == 0;
        case AGM_LIST: {
            if (a.u.list->len != b.u.list->len) return false;
            for (size_t i = 0; i < a.u.list->len; i++)
                if (!agm_equals(a.u.list->items[i], b.u.list->items[i])) return false;
            return true;
        }
        case AGM_TUPLE: {
            if (a.u.tuple->len != b.u.tuple->len) return false;
            for (size_t i = 0; i < a.u.tuple->len; i++)
                if (!agm_equals(a.u.tuple->items[i], b.u.tuple->items[i])) return false;
            return true;
        }
        case AGM_DICT: return a.u.dict->table == b.u.dict->table;
        case AGM_DUAL: return a.u.dual->v == b.u.dual->v && a.u.dual->g == b.u.dual->g;
        case AGM_FUNC: return a.u.func == b.u.func;
        case AGM_NATIVE: return a.u.native == b.u.native;
        case AGM_METHOD: return a.u.method == b.u.method;
        case AGM_MODULE: return a.u.mod == b.u.mod;
        default: return false;
    }
}

static int cmp_values(AgmValue a, AgmValue b) {
    if ((a.t == AGM_INT || a.t == AGM_FLOAT || a.t == AGM_BOOL) &&
        (b.t == AGM_INT || b.t == AGM_FLOAT || b.t == AGM_BOOL)) {
        double x = agm_as_double(a), y = agm_as_double(b);
        return x < y ? -1 : (x > y ? 1 : 0);
    }
    if ((a.t == AGM_STR || a.t == AGM_BYTES) && (b.t == AGM_STR || b.t == AGM_BYTES)) {
        size_t n = a.u.str->len < b.u.str->len ? a.u.str->len : b.u.str->len;
        int c = memcmp(a.u.str->p, b.u.str->p, n);
        if (c) return c < 0 ? -1 : 1;
        if (a.u.str->len == b.u.str->len) return 0;
        return a.u.str->len < b.u.str->len ? -1 : 1;
    }
    if (a.t == AGM_LIST && b.t == AGM_LIST) {
        size_t n = a.u.list->len < b.u.list->len ? a.u.list->len : b.u.list->len;
        for (size_t i = 0; i < n; i++) {
            int c = cmp_values(a.u.list->items[i], b.u.list->items[i]);
            if (c) return c;
        }
        if (a.u.list->len == b.u.list->len) return 0;
        return a.u.list->len < b.u.list->len ? -1 : 1;
    }
    if (agm_equals(a, b)) return 0;
    return 1;
}

bool agm_compare(AgmValue a, AgmValue b, int *out) {
    *out = cmp_values(a, b);
    return true;
}

/* ----------------------------------------------------------------- format */

static void fmt_double(char *buf, size_t n, double f) {
    if (f != f) { snprintf(buf, n, "nan"); return; }
    if (f == (double)(int64_t)f && f < 1e15 && f > -1e15) {
        snprintf(buf, n, "%.1f", f);
        return;
    }
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, n, "%.*g", prec, f);
        double back = strtod(buf, NULL);
        if (back == f) return;
    }
}

char *agm_format(AgmValue v) {
    char buf[64];
    switch (v.t) {
        case AGM_NIL: return agmt_xstrdup("None");
        case AGM_BOOL: return agmt_xstrdup(v.u.i ? "True" : "False");
        case AGM_INT: snprintf(buf, sizeof(buf), "%lld", (long long)v.u.i); return agmt_xstrdup(buf);
        case AGM_FLOAT: fmt_double(buf, sizeof(buf), v.u.f); return agmt_xstrdup(buf);
        case AGM_STR: {
            char *out = agmt_xmalloc(v.u.str->len + 1);
            memcpy(out, v.u.str->p, v.u.str->len);
            out[v.u.str->len] = 0;
            return out;
        }
        case AGM_BYTES: return agmt_xstrdup("<bytes>");
        case AGM_DUAL: snprintf(buf, sizeof(buf), "dual(%g, %g)", v.u.dual->v, v.u.dual->g); return agmt_xstrdup(buf);
        default: break;
    }
    size_t cap = 64, len = 0;
    char *out = agmt_xmalloc(cap);
    out[0] = 0;
    if (v.t == AGM_LIST) {
        for (size_t i = 0; i < v.u.list->len; i++) {
            if (i) { out[len++] = ','; out[len++] = ' '; }
            char *s = agm_format(v.u.list->items[i]);
            size_t sl = strlen(s);
            while (len + sl + 2 >= cap) { cap *= 2; out = agmt_xrealloc(out, cap); }
            memcpy(out + len, s, sl); len += sl; free(s);
        }
    } else if (v.t == AGM_TUPLE) {
        for (size_t i = 0; i < v.u.tuple->len; i++) {
            if (i) { out[len++] = ','; out[len++] = ' '; }
            char *s = agm_format(v.u.tuple->items[i]);
            size_t sl = strlen(s);
            while (len + sl + 2 >= cap) { cap *= 2; out = agmt_xrealloc(out, cap); }
            memcpy(out + len, s, sl); len += sl; free(s);
        }
    } else if (v.t == AGM_DICT) {
        Dict *d = v.u.dict->table;
        int first = 1;
        for (size_t i = 0; i < d->cap; i++) {
            if (!d->entries[i].used) continue;
            char *ks = agm_format(d->entries[i].key);
            char *vs = agm_format(d->entries[i].val);
            size_t need = strlen(ks) + strlen(vs) + 8;
            while (len + need >= cap) { cap *= 2; out = agmt_xrealloc(out, cap); }
            if (!first) { out[len++] = ','; out[len++] = ' '; }
            first = 0;
            len += (size_t)snprintf(out + len, cap - len, "%s: %s", ks, vs);
            free(ks); free(vs);
        }
    } else {
        free(out);
        return agmt_xstrdup("<object>");
    }
    out[len] = 0;
    return out;
}

char *agm_repr(AgmValue v) {
    if (v.t == AGM_STR) {
        size_t n = v.u.str->len;
        char *out = agmt_xmalloc(n * 2 + 3);
        size_t k = 0;
        out[k++] = '\'';
        for (size_t i = 0; i < n; i++) {
            char c = v.u.str->p[i];
            if (c == '\'' || c == '\\') { out[k++] = '\\'; out[k++] = c; }
            else if (c == '\n') { out[k++] = '\\'; out[k++] = 'n'; }
            else out[k++] = c;
        }
        out[k++] = '\'';
        out[k] = 0;
        return out;
    }
    return agm_format(v);
}

char *agm_to_str(AgmValue v) { return agm_format(v); }
