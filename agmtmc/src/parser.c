/* AGMtMC parser: recursive descent producing the AST. */
#include "agmtmc.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- helpers */

static Node *node_new(NodeKind kind, int line) {
    Node *n = agmt_xmalloc(sizeof(Node));
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->line = line;
    return n;
}

static void node_add(Node *n, Node *kid) {
    n->kids = agmt_xrealloc(n->kids, sizeof(Node *) * (size_t)(n->nkids + 1));
    n->kids[n->nkids++] = kid;
}

static Stmt *stmt_new(StmtKind kind, int line) {
    Stmt *s = agmt_xmalloc(sizeof(Stmt));
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->line = line;
    return s;
}

void agmt_stmt_free(Stmt *s) {
    if (!s) return;
    for (int i = 0; i < s->nbody; i++) agmt_stmt_free(s->body[i]);
    for (int i = 0; i < s->norelse; i++) agmt_stmt_free(s->orelse[i]);
    agmt_node_free(s->expr);
    agmt_node_free(s->expr2);
    agmt_node_free(s->target);
    agmt_node_free(s->params);
    agmt_node_free(s->ret_type);
    agmt_node_free(s->requires);
    agmt_node_free(s->ensures);
    free(s->requires_src);
    free(s->ensures_src);
    free(s->name);
    free(s->body);
    free(s->orelse);
    free(s);
}

void agmt_program_free(Program *p) {
    if (!p) return;
    for (int i = 0; i < p->nstmts; i++) agmt_stmt_free(p->stmts[i]);
    free(p->stmts);
    free(p->source_path);
    free(p);
}

/* ------------------------------------------------------------ token access */

static Token *peek(Parser *ps) {
    if (!ps->has_ahead) {
        ps->ahead = agmt_lex_next(ps);
        ps->has_ahead = 1;
    }
    return &ps->ahead;
}

static Token advance(Parser *ps) {
    Token consumed;
    if (ps->has_ahead) {
        consumed = ps->ahead;
        ps->has_ahead = 0;
    } else {
        consumed = agmt_lex_next(ps);
    }
    ps->last_end = consumed.end;
    return consumed;
}

static bool tok_is_op(Parser *ps, const char *op) {
    Token *t = peek(ps);
    return t->kind == T_OP && strcmp(t->text, op) == 0;
}

static bool tok_is_kw(Parser *ps, const char *kw) {
    Token *t = peek(ps);
    return t->kind == T_KEYWORD && strcmp(t->text, kw) == 0;
}

static bool accept_op(Parser *ps, const char *op) {
    if (tok_is_op(ps, op)) { advance(ps); return true; }
    return false;
}

static bool accept_kw(Parser *ps, const char *kw) {
    if (tok_is_kw(ps, kw)) { advance(ps); return true; }
    return false;
}

static void perror_at(Parser *ps, int line, const char *fmt, ...) {
    if (ps->error[0]) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ps->error, sizeof(ps->error), fmt, ap);
    va_end(ap);
    ps->error_line = line;
}

static bool expect_op(Parser *ps, const char *op) {
    if (accept_op(ps, op)) return true;
    Token *t = peek(ps);
    perror_at(ps, t->line, "expected '%s' but found '%s'", op, t->text ? t->text : "?");
    return false;
}

/* --------------------------------------------------------------- expressions */

/* Copies the source text of a token span. Line breaks and the indentation
 * that follows them collapse into a single space so that the result can be
 * parsed again on its own. */
static char *span_text(const char *src, size_t start, size_t end) {
    if (end < start) end = start;
    if (end > strlen(src)) end = strlen(src);
    char *out = agmt_xmalloc(end - start + 1);
    size_t j = 0;
    for (size_t i = start; i < end; i++) {
        char c = src[i];
        if (c == '\n') {
            while (i + 1 < end && (src[i + 1] == ' ' || src[i + 1] == '\t')) i++;
            out[j++] = ' ';
            continue;
        }
        out[j++] = c;
    }
    out[j] = 0;
    return out;
}

static Node *parse_expr(Parser *ps);

static Node *parse_type(Parser *ps) {
    Token *t = peek(ps);
    if (t->kind != T_IDENT) return NULL;
    advance(ps);
    Node *n = node_new(N_NAME, t->line);
    n->name = agmt_xstrdup(t->text);
    if (tok_is_op(ps, "[")) {
        advance(ps);
        while (!tok_is_op(ps, "]") && peek(ps)->kind != T_EOF) advance(ps);
        accept_op(ps, "]");
    }
    return n;
}

static Node *parse_atom(Parser *ps) {
    Token t = advance(ps);
    switch (t.kind) {
        case T_NUMBER: {
            Node *n = node_new(t.is_float ? N_FLOAT : N_INT, t.line);
            if (t.is_float) n->fval = t.fval;
            else n->ival = t.ival;
            return n;
        }
        case T_STRING: {
            Node *n = node_new(N_STR, t.line);
            n->sval = agmt_xstrdup(t.text ? t.text : "");
            n->ival = (int64_t)(t.text ? strlen(t.text) : 0);
            return n;
        }
        case T_IDENT: {
            Node *n = node_new(N_NAME, t.line);
            n->name = agmt_xstrdup(t.text);
            return n;
        }
        case T_KEYWORD: {
            if (strcmp(t.text, "True") == 0 || strcmp(t.text, "False") == 0) {
                Node *n = node_new(N_BOOL, t.line);
                n->ival = strcmp(t.text, "True") == 0 ? 1 : 0;
                    return n;
            }
            if (strcmp(t.text, "None") == 0) {
                Node *n = node_new(N_NONE, t.line);
                    return n;
            }
            if (strcmp(t.text, "not") == 0) {
                Node *n = node_new(N_UNOP, t.line);
                n->op = 1; /* not */
                n->a = parse_expr(ps);
                    return n;
            }
            perror_at(ps, t.line, "unexpected keyword '%s'", t.text);
            return node_new(N_NONE, t.line);
        }
        case T_OP: {
            if (strcmp(t.text, "(") == 0) {
                ps->paren_depth++;
                Node *first = parse_expr(ps);
                if (tok_is_op(ps, ",")) {
                    Node *tup = node_new(N_TUPLE, t.line);
                    node_add(tup, first);
                    while (accept_op(ps, ",")) {
                        if (tok_is_op(ps, ")")) break;
                        node_add(tup, parse_expr(ps));
                    }
                    expect_op(ps, ")");
                    ps->paren_depth--;
                    return tup;
                }
                expect_op(ps, ")");
                ps->paren_depth--;
                return first;
            }
            if (strcmp(t.text, "[") == 0) {
                ps->paren_depth++;
                Node *lst = node_new(N_LIST, t.line);
                while (!tok_is_op(ps, "]")) {
                    node_add(lst, parse_expr(ps));
                    if (!accept_op(ps, ",")) break;
                }
                expect_op(ps, "]");
                ps->paren_depth--;
                return lst;
            }
            if (strcmp(t.text, "{") == 0) {
                ps->paren_depth++;
                Node *d = node_new(N_DICT, t.line);
                while (!tok_is_op(ps, "}")) {
                    Node *k = parse_expr(ps);
                    expect_op(ps, ":");
                    Node *v = parse_expr(ps);
                    node_add(d, k);
                    node_add(d, v);
                    if (!accept_op(ps, ",")) break;
                }
                expect_op(ps, "}");
                ps->paren_depth--;
                return d;
            }
            perror_at(ps, t.line, "unexpected token '%s'", t.text);
            return node_new(N_NONE, t.line);
        }
        default:
            perror_at(ps, t.line, "unexpected token");
            return node_new(N_NONE, t.line);
    }
}

/* The lexer marks float literals by leaving ival==0 and text==NULL; keep a
 * dedicated flag instead by re-lexing: numbers carry a "is float" hint in the
 * unused `len` field. */
static Node *parse_postfix(Parser *ps) {
    Node *n = parse_atom(ps);
    for (;;) {
        if (tok_is_op(ps, "(")) {
            int line = peek(ps)->line;
            advance(ps);
            ps->paren_depth++;
            Node *call = node_new(N_CALL, line);
            call->a = n;
            while (!tok_is_op(ps, ")")) {
                node_add(call, parse_expr(ps));
                if (!accept_op(ps, ",")) break;
            }
            expect_op(ps, ")");
            ps->paren_depth--;
            n = call;
            continue;
        }
        if (tok_is_op(ps, "[")) {
            int line = peek(ps)->line;
            advance(ps);
            ps->paren_depth++;
            Node *idx = node_new(N_INDEX, line);
            idx->a = n;
            if (!tok_is_op(ps, "]")) idx->b = parse_expr(ps);
            expect_op(ps, "]");
            ps->paren_depth--;
            n = idx;
            continue;
        }
        if (tok_is_op(ps, ".")) {
            int line = peek(ps)->line;
            advance(ps);
            Token *t = peek(ps);
            if (t->kind != T_IDENT && t->kind != T_KEYWORD) {
                perror_at(ps, t->line, "expected attribute name");
                return n;
            }
            advance(ps);
            Node *attr = node_new(N_ATTR, line);
            attr->a = n;
            attr->name = agmt_xstrdup(t->text);
                n = attr;
            continue;
        }
        break;
    }
    return n;
}

static Node *parse_unary(Parser *ps) {
    Token *t = peek(ps);
    if (t->kind == T_OP && (strcmp(t->text, "-") == 0 || strcmp(t->text, "+") == 0)) {
        advance(ps);
        Node *n = node_new(N_UNOP, t->line);
        n->op = strcmp(t->text, "-") == 0 ? 0 : 2;
        n->a = parse_unary(ps);
        return n;
    }
    if (t->kind == T_KEYWORD && strcmp(t->text, "not") == 0) {
        advance(ps);
        Node *n = node_new(N_UNOP, t->line);
        n->op = 1;
        n->a = parse_unary(ps);
        return n;
    }
    return parse_postfix(ps);
}

static Node *parse_power(Parser *ps) {
    Node *base = parse_unary(ps);
    if (tok_is_op(ps, "**")) {
        int line = peek(ps)->line;
        advance(ps);
        Node *n = node_new(N_BINOP, line);
        n->op = 7; /* POW */
        n->a = base;
        n->b = parse_power(ps); /* right associative */
        return n;
    }
    return base;
}

static Node *parse_mul(Parser *ps) {
    Node *left = parse_power(ps);
    for (;;) {
        Token *t = peek(ps);
        if (t->kind != T_OP) break;
        int op;
        if (strcmp(t->text, "*") == 0) op = 2;
        else if (strcmp(t->text, "/") == 0) op = 3;
        else if (strcmp(t->text, "//") == 0) op = 4;
        else if (strcmp(t->text, "%") == 0) op = 5;
        else break;
        advance(ps);
        Node *n = node_new(N_BINOP, t->line);
        n->op = op;
        n->a = left;
        n->b = parse_power(ps);
        left = n;
    }
    return left;
}

static Node *parse_add(Parser *ps) {
    Node *left = parse_mul(ps);
    for (;;) {
        Token *t = peek(ps);
        if (t->kind != T_OP) break;
        int op;
        if (strcmp(t->text, "+") == 0) op = 0;
        else if (strcmp(t->text, "-") == 0) op = 1;
        else break;
        advance(ps);
        Node *n = node_new(N_BINOP, t->line);
        n->op = op;
        n->a = left;
        n->b = parse_mul(ps);
        left = n;
    }
    return left;
}

static Node *parse_compare(Parser *ps) {
    Node *left = parse_add(ps);
    for (;;) {
        Token *t = peek(ps);
        int op = -1;
        if (t->kind == T_OP) {
            if (strcmp(t->text, "<") == 0) op = 0;
            else if (strcmp(t->text, "<=") == 0) op = 1;
            else if (strcmp(t->text, ">") == 0) op = 2;
            else if (strcmp(t->text, ">=") == 0) op = 3;
            else if (strcmp(t->text, "==") == 0) op = 4;
            else if (strcmp(t->text, "!=") == 0) op = 5;
        } else if (t->kind == T_KEYWORD && strcmp(t->text, "in") == 0) {
            op = 6;
        } else if (t->kind == T_KEYWORD && strcmp(t->text, "is") == 0) {
            advance(ps);
            bool negate = false;
            if (tok_is_kw(ps, "not")) { advance(ps); negate = true; }
            Node *n = node_new(N_COMPARE, t->line);
            n->op = negate ? 9 : 8;   /* IS / IS_NOT */
            n->a = left;
            n->b = parse_add(ps);
            left = n;
            continue;
        } else if (t->kind == T_KEYWORD && strcmp(t->text, "not") == 0) {
            /* "not in" */
            Token *nx = peek(ps);
            (void)nx;
            advance(ps);
            if (!tok_is_kw(ps, "in")) {
                perror_at(ps, t->line, "expected 'in' after 'not'");
                return left;
            }
            advance(ps);
            Node *n = node_new(N_COMPARE, t->line);
            n->op = 7; /* not in */
            n->a = left;
            n->b = parse_add(ps);
            left = n;
            continue;
        }
        if (op < 0) break;
        advance(ps);
        Node *n = node_new(N_COMPARE, t->line);
        n->op = op;
        n->a = left;
        n->b = parse_add(ps);
        left = n;
    }
    return left;
}

static Node *parse_and(Parser *ps) {
    Node *left = parse_compare(ps);
    while (tok_is_kw(ps, "and")) {
        int line = peek(ps)->line;
        advance(ps);
        Node *n = node_new(N_AND, line);
        n->a = left;
        n->b = parse_compare(ps);
        left = n;
    }
    return left;
}

static Node *parse_or(Parser *ps) {
    Node *left = parse_and(ps);
    while (tok_is_kw(ps, "or")) {
        int line = peek(ps)->line;
        advance(ps);
        Node *n = node_new(N_OR, line);
        n->a = left;
        n->b = parse_and(ps);
        left = n;
    }
    return left;
}

static Node *parse_expr(Parser *ps) {
    /* Conditional expression: `value if condition else other`.
     * It binds looser than every binary operator, so `a + b if c else d`
     * means `(a + b) if c else d`. */
    Node *value = parse_or(ps);
    if (tok_is_kw(ps, "if")) {
        int line = peek(ps)->line;
        advance(ps);
        Node *cond = parse_or(ps);
        if (!tok_is_kw(ps, "else")) {
            perror_at(ps, peek(ps)->line, "conditional expression needs 'else'");
            return value;
        }
        advance(ps);
        Node *other = parse_expr(ps);
        Node *n = node_new(N_COND, line);
        n->a = value;
        n->b = other;
        n->c = cond;
        return n;
    }
    return value;
}

/* --------------------------------------------------------------- statements */

static bool parse_statement(Parser *ps, Stmt **out);
static bool parse_if_chain(Parser *ps, Stmt *s, int line);
static bool parse_block(Parser *ps, Stmt ***out, int *nout);

/* Parses the header of a `for` loop: the variable, the sequence and the
 * indented body. `par` is true for `parallel for`. */
static bool parse_for_header(Parser *ps, Stmt *s, bool par) {
    if (par) {
        if (!tok_is_kw(ps, "for")) {
            perror_at(ps, peek(ps)->line, "expected 'for' after 'parallel'");
            return false;
        }
        advance(ps);
    }
    Token *name = peek(ps);
    if (name->kind != T_IDENT) {
        perror_at(ps, name->line, "expected loop variable");
        return false;
    }
    advance(ps);
    s->target = node_new(N_NAME, name->line);
    s->target->name = agmt_xstrdup(name->text);
    if (!accept_kw(ps, "in")) {
        perror_at(ps, peek(ps)->line, "expected 'in'");
        return false;
    }
    s->expr = parse_expr(ps);
    if (!expect_op(ps, ":")) return false;
    if (!parse_block(ps, &s->body, &s->nbody)) return false;
    return true;
}

static bool at_block_end(Parser *ps) {
    Token *t = peek(ps);
    return t->kind == T_DEDENT || t->kind == T_EOF;
}

/* Parse an indented block after the ':' has been consumed. */
static bool parse_block(Parser *ps, Stmt ***out, int *nout) {
    Token *t = peek(ps);
    if (t->kind != T_NEWLINE) {
        if (t->kind == T_EOF) perror_at(ps, t->line, "unexpected end of input");
        else perror_at(ps, t->line, "expected newline after ':'");
        return false;
    }
    advance(ps);
    t = peek(ps);
    if (t->kind != T_INDENT) {
        /* The end of the input means the block is not finished yet. A
         * reader can use that to wait for the next line. */
        if (t->kind == T_EOF) perror_at(ps, t->line, "unexpected end of input");
        else perror_at(ps, t->line, "expected an indented block");
        return false;
    }
    advance(ps);
    Stmt **list = NULL;
    int n = 0;
    while (!at_block_end(ps)) {
        Stmt *s = NULL;
        if (!parse_statement(ps, &s)) {
            for (int i = 0; i < n; i++) agmt_stmt_free(list[i]);
            free(list);
            return false;
        }
        if (s) {
            list = agmt_xrealloc(list, sizeof(Stmt *) * (size_t)(n + 1));
            list[n++] = s;
        }
    }
    if (peek(ps)->kind == T_DEDENT) advance(ps);
    *out = list;
    *nout = n;
    return true;
}

static bool parse_simple_stmt(Parser *ps, Stmt **out) {
    Token *t = peek(ps);
    int line = t->line;

    if (t->kind == T_KEYWORD) {
        if (strcmp(t->text, "return") == 0) {
            advance(ps);
            Stmt *s = stmt_new(S_RETURN, line);
            if (!tok_is_op(ps, "\n") && peek(ps)->kind != T_NEWLINE)
                s->expr = parse_expr(ps);
            *out = s;
            return true;
        }
        if (strcmp(t->text, "break") == 0) {
            advance(ps);
            *out = stmt_new(S_BREAK, line);
            return true;
        }
        if (strcmp(t->text, "continue") == 0) {
            advance(ps);
            *out = stmt_new(S_CONTINUE, line);
            return true;
        }
        if (strcmp(t->text, "pass") == 0) {
            advance(ps);
            *out = stmt_new(S_PASS, line);
            return true;
        }
        if (strcmp(t->text, "import") == 0) {
            advance(ps);
            Token *m = peek(ps);
            if (m->kind != T_IDENT) {
                perror_at(ps, m->line, "expected module name");
                return false;
            }
            advance(ps);
            Stmt *s = stmt_new(S_IMPORT, line);
            s->name = agmt_xstrdup(m->text);
            *out = s;
            return true;
        }
        if (strcmp(t->text, "global") == 0) {
            advance(ps);
            Token *g = peek(ps);
            if (g->kind != T_IDENT) {
                perror_at(ps, g->line, "expected a variable name after 'global'");
                return false;
            }
            advance(ps);
            Stmt *s = stmt_new(S_GLOBAL, line);
            s->name = agmt_xstrdup(g->text);
            *out = s;
            return true;
        }
        if (strcmp(t->text, "assert") == 0) {
            advance(ps);
            Stmt *s = stmt_new(S_ASSERT, line);
            s->expr = parse_expr(ps);
            if (tok_is_op(ps, ",")) {
                advance(ps);
                s->expr2 = parse_expr(ps);
            }
            *out = s;
            return true;
        }
    }

    Node *lhs = parse_expr(ps);

    /* annotated assignment: NAME ':' type ['=' expr] */
    if (lhs->kind == N_NAME && tok_is_op(ps, ":")) {
        advance(ps);
        Node *ty = parse_type(ps);
        Stmt *s = stmt_new(S_ASSIGN, line);
        s->target = lhs;
        s->ret_type = ty;
        if (accept_op(ps, "=")) s->expr = parse_expr(ps);
        *out = s;
        return true;
    }

    /* augmented assignment */
    static const struct { const char *op; int code; } AUGS[] = {
        {"+=", 0}, {"-=", 1}, {"*=", 2}, {"/=", 3}, {"%=", 5}, {"**=", 7}, {NULL, 0}};
    for (int i = 0; AUGS[i].op; i++) {
        if (tok_is_op(ps, AUGS[i].op)) {
            advance(ps);
            Stmt *s = stmt_new(S_AUGASSIGN, line);
            s->target = lhs;
            s->expr2 = parse_expr(ps);
            s->op = AUGS[i].code;
            *out = s;
            return true;
        }
    }

    if (tok_is_op(ps, "=")) {
        advance(ps);
        if (tok_is_kw(ps, "parallel")) {
            /* `results = parallel for x in seq:` keeps the value of every
             * iteration in a list. */
            advance(ps);
            Stmt *s = stmt_new(S_PARASSIGN, line);
            if (lhs->kind != N_NAME) {
                perror_at(ps, line, "a parallel loop must be assigned to a name");
                return false;
            }
            s->name = agmt_xstrdup(lhs->name);
            agmt_node_free(lhs);
            if (!parse_for_header(ps, s, true)) return false;
            *out = s;
            return true;
        }
        Stmt *s = stmt_new(S_ASSIGN, line);
        s->target = lhs;
        s->expr = parse_expr(ps);
        while (accept_op(ps, ",")) { /* chained assignment not supported yet */ }
        *out = s;
        return true;
    }

    Stmt *s = stmt_new(S_EXPR, line);
    s->expr = lhs;
    *out = s;
    return true;
}

static bool parse_statement_inner(Parser *ps, Stmt **out) {
    *out = NULL;
    Token *t = peek(ps);

    if (t->kind == T_KEYWORD) {
        if (strcmp(t->text, "if") == 0) {
            int line = t->line;
            advance(ps);
            Stmt *s = stmt_new(S_IF, line);
            *out = s;
            if (!parse_if_chain(ps, s, line)) return false;
            *out = s;
            return true;
        }
        if (strcmp(t->text, "while") == 0) {
            int line = t->line;
            advance(ps);
            Stmt *s = stmt_new(S_WHILE, line);
            *out = s;
            s->expr = parse_expr(ps);
            if (!expect_op(ps, ":")) return false;
            if (!parse_block(ps, &s->body, &s->nbody)) return false;
            *out = s;
            return true;
        }
        if (strcmp(t->text, "for") == 0 || strcmp(t->text, "parallel") == 0) {
            bool par = strcmp(t->text, "parallel") == 0;
            int line = t->line;
            advance(ps);
            Stmt *s = stmt_new(par ? S_PARFOR : S_FOR, line);
            *out = s;
            if (!parse_for_header(ps, s, par)) return false;
            *out = s;
            return true;
        }
        if (strcmp(t->text, "def") == 0) {
            int line = t->line;
            advance(ps);
            Stmt *s = stmt_new(S_DEF, line);
            *out = s;
            Token *name = peek(ps);
            if (name->kind != T_IDENT) {
                perror_at(ps, name->line, "expected function name");
                return false;
            }
            advance(ps);
            s->name = agmt_xstrdup(name->text);
            if (!expect_op(ps, "(")) return false;
            ps->paren_depth++;
            Node *params = node_new(N_LIST, line);
            /* The list belongs to the statement from now on, so that a
             * failed parameter list is freed with the statement. */
            s->params = params;
            while (!tok_is_op(ps, ")")) {
                Token *p = peek(ps);
                if (p->kind != T_IDENT) {
                    perror_at(ps, p->line, "expected parameter name");
                    return false;
                }
                advance(ps);
                Node *pn = node_new(N_NAME, p->line);
                pn->name = agmt_xstrdup(p->text);
                Node *ty = NULL;
                if (tok_is_op(ps, ":")) {
                    advance(ps);
                    Node *parsed = parse_type(ps);
                    ty = parsed ? parsed : node_new(N_NONE, p->line);
                } else {
                    ty = node_new(N_NONE, p->line);
                }
                Node *def = NULL;
                if (tok_is_op(ps, "=")) {
                    advance(ps);
                    def = parse_expr(ps);
                } else {
                    def = node_new(N_NONE, p->line);
                }
                Node *entry = node_new(N_TUPLE, p->line);
                node_add(entry, pn);
                node_add(entry, ty);
                node_add(entry, def);
                node_add(params, entry);
                if (!accept_op(ps, ",")) break;
            }
            expect_op(ps, ")");
            ps->paren_depth--;
            s->params = params;
            if (accept_op(ps, "->")) s->ret_type = parse_type(ps);
            if (!expect_op(ps, ":")) return false;

            /* contracts may precede the body */
            Token *ct = peek(ps);
            if (ct->kind == T_NEWLINE) {
                advance(ps);
                ct = peek(ps);
            }
            if (ct->kind == T_INDENT) {
                /* peek inside the block for contracts */
                advance(ps);
                for (;;) {
                    Token *kt = peek(ps);
                    if (kt->kind == T_KEYWORD &&
                        (strcmp(kt->text, "requires") == 0 || strcmp(kt->text, "ensures") == 0)) {
                        bool is_req = strcmp(kt->text, "requires") == 0;
                        advance(ps);
                        /* Remember where the condition starts so that an
                         * ahead-of-time build can re-create the contract. */
                        size_t expr_start = peek(ps)->start;
                        Node *cond = parse_expr(ps);
                        size_t expr_end = ps->last_end;
                        char *text = span_text(ps->src, expr_start, expr_end);
                        /* Several `requires` clauses are one clause that
                         * combines them with `and`, and the same holds
                         * for `ensures`. */
                        if (is_req) {
                            if (s->requires) {
                                Node *both = node_new(N_AND, t->line);
                                both->a = s->requires;
                                both->b = cond;
                                s->requires = both;
                                char *joined = agmt_xmalloc(strlen(s->requires_src) +
                                                             strlen(text) + 6);
                                sprintf(joined, "%s and %s", s->requires_src, text);
                                free(s->requires_src);
                                free(text);
                                s->requires_src = joined;
                            } else {
                                s->requires = cond;
                                s->requires_src = text;
                            }
                        } else {
                            if (s->ensures) {
                                Node *both = node_new(N_AND, t->line);
                                both->a = s->ensures;
                                both->b = cond;
                                s->ensures = both;
                                char *joined = agmt_xmalloc(strlen(s->ensures_src) +
                                                             strlen(text) + 6);
                                sprintf(joined, "%s and %s", s->ensures_src, text);
                                free(s->ensures_src);
                                free(text);
                                s->ensures_src = joined;
                            } else {
                                s->ensures = cond;
                                s->ensures_src = text;
                            }
                        }
                        if (peek(ps)->kind == T_NEWLINE) advance(ps);
                        continue;
                    }
                    break;
                }
                Stmt **body = NULL;
                int nbody = 0;
                while (!at_block_end(ps)) {
                    Stmt *st = NULL;
                    if (!parse_statement(ps, &st)) return false;
                    if (st) {
                        body = agmt_xrealloc(body, sizeof(Stmt *) * (size_t)(nbody + 1));
                        body[nbody++] = st;
                    }
                }
                if (peek(ps)->kind == T_DEDENT) advance(ps);
                s->body = body;
                s->nbody = nbody;
            } else {
                if (ct->kind == T_EOF) perror_at(ps, ct->line, "unexpected end of input");
                else perror_at(ps, ct->line, "expected an indented function body");
                return false;
            }
            *out = s;
            return true;
        }
    }

    /* simple statement */
    if (!parse_simple_stmt(ps, out)) return false;
    if (peek(ps)->kind == T_NEWLINE) advance(ps);
    return true;
}

/* Parses "cond ':' block [elif ...] [else ...]" into an S_IF statement. */
static bool parse_if_chain(Parser *ps, Stmt *s, int line) {
    s->expr = parse_expr(ps);
    if (!expect_op(ps, ":")) return false;
    if (!parse_block(ps, &s->body, &s->nbody)) return false;
    if (tok_is_kw(ps, "elif")) {
        advance(ps);
        Stmt *nested = stmt_new(S_IF, line);
        if (!parse_if_chain(ps, nested, line)) {
            agmt_stmt_free(nested);
            return false;
        }
        s->orelse = agmt_xmalloc(sizeof(Stmt *));
        s->orelse[0] = nested;
        s->norelse = 1;
    } else if (tok_is_kw(ps, "else")) {
        advance(ps);
        if (!expect_op(ps, ":")) return false;
        if (!parse_block(ps, &s->orelse, &s->norelse)) return false;
    }
    return true;
}

/* A statement that could not be parsed is freed here, so that a partial
 * parse - the kind a reader asks for more input after - does not leave
 * the tree it built behind. */
static bool parse_statement(Parser *ps, Stmt **out) {
    Stmt *s = NULL;
    if (!parse_statement_inner(ps, &s)) {
        agmt_stmt_free(s);
        return false;
    }
    *out = s;
    return true;
}

/* ------------------------------------------------------------------- entry */

/* Frees every token text the lexer allocated. */
void agmt_parser_free_texts(Parser *ps) {
    if (!ps) return;
    for (int i = 0; i < ps->ntexts; i++) free(ps->texts[i]);
    free(ps->texts);
    ps->texts = NULL;
    ps->ntexts = 0;
    ps->ctexts = 0;
}

Program *agmt_parse(const char *src, const char *path, char *err, size_t errlen) {
    Parser ps;
    memset(&ps, 0, sizeof(ps));
    ps.src = src;
    ps.len = strlen(src);
    ps.line = 1;
    ps.indent_stack[0] = 0;
    ps.indent_depth = 1;
    ps.at_line_start = 1;
    ps.prog = agmt_xmalloc(sizeof(Program));
    memset(ps.prog, 0, sizeof(Program));
    ps.prog->source_path = agmt_xstrdup(path ? path : "<stdin>");

    for (;;) {
        Token *t = peek(&ps);
        if (t->kind == T_EOF) break;
        if (t->kind == T_NEWLINE || t->kind == T_DEDENT) { advance(&ps); continue; }
        Stmt *s = NULL;
        if (!parse_statement(&ps, &s)) {
            snprintf(err, errlen, "%s", ps.error[0] ? ps.error : "parse error");
            if (ps.error_line) {
                char tmp[512];
                snprintf(tmp, sizeof(tmp), "%s", err);
                snprintf(err, errlen, "line %d: %s", ps.error_line, tmp);
            }
            agmt_program_free(ps.prog);
            agmt_parser_free_texts(&ps);
            return NULL;
        }
        if (s) {
            ps.prog->stmts = agmt_xrealloc(ps.prog->stmts, sizeof(Stmt *) * (size_t)(ps.prog->nstmts + 1));
            ps.prog->stmts[ps.prog->nstmts++] = s;
        }
    }
    agmt_parser_free_texts(&ps);
    return ps.prog;
}

/* Parses a single expression. Ahead-of-time builds use this to re-create a
 * contract that was stored as source text instead of as an AST. */
Node *agmt_parse_expression(const char *src, char *err, size_t errlen) {
    Parser ps;
    memset(&ps, 0, sizeof(ps));
    ps.src = src;
    ps.len = strlen(src);
    ps.line = 1;
    ps.indent_stack[0] = 0;
    ps.indent_depth = 1;
    ps.at_line_start = 1;
    ps.prog = agmt_xmalloc(sizeof(Program));
    memset(ps.prog, 0, sizeof(Program));

    Node *e = NULL;
    Token *t = peek(&ps);
    if (t->kind != T_EOF) {
        e = parse_expr(&ps);
        if (ps.error[0]) {
            snprintf(err, errlen, "%s", ps.error);
            e = NULL;
        }
    }
    agmt_program_free(ps.prog);
    agmt_parser_free_texts(&ps);
    return e;
}
