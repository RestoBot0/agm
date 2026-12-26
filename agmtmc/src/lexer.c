/* AGMtMC lexer: indentation-sensitive, Python-like layout.
 *
 * The lexer measures the indentation of a logical line *before* it discards
 * the leading whitespace, then emits INDENT/DEDENT tokens as the indentation
 * stack changes. Blank lines and comment-only lines never produce tokens.
 */
#include "agmtmc.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char *KEYWORDS[] = {
    "def", "return", "if", "elif", "else", "while", "for", "in", "break",
    "continue", "import", "and", "or", "not", "True", "False", "None",
    "requires", "ensures", "assert", "parallel", "pass", "global", "is", NULL,
};

static int is_keyword(const char *s) {
    for (int i = 0; KEYWORDS[i]; i++)
        if (strcmp(KEYWORDS[i], s) == 0) return 1;
    return 0;
}

/* Longest-first operator table. */
static const char *OPERATORS[] = {
    "//=", "**=", "...",
    "**", "//", "<=", ">=", "==", "!=", "+=", "-=", "*=", "/=", "%=", "->",
    "+", "-", "*", "/", "%", "<", ">", "=", "(", ")", "[", "]", "{", "}",
    ",", ":", ".", ";",
    NULL,
};

/* Remembers a text the lexer allocated, so that the parser can free it
 * when it is done. */
static void keep_text(Parser *ps, char *text) {
    if (!text) return;
    if (ps->ntexts == ps->ctexts) {
        ps->ctexts = ps->ctexts ? ps->ctexts * 2 : 32;
        ps->texts = agmt_xrealloc(ps->texts, sizeof(char *) * (size_t)ps->ctexts);
    }
    ps->texts[ps->ntexts++] = text;
}

static Token tok_make(Parser *ps, TokKind kind) {
    Token t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.line = ps->line;
    t.start = ps->pos;
    t.end = ps->pos;
    return t;
}

/* Same, but for a token whose text began at `start`. */
static Token tok_make_at(Parser *ps, TokKind kind, size_t start) {
    Token t = tok_make(ps, kind);
    t.start = start;
    t.end = ps->pos;
    return t;
}

/* Skips spaces, comments and line continuations that trail real content. */
static void skip_blanks(Parser *ps) {
    for (;;) {
        char c = ps->src[ps->pos];
        if (c == ' ' || c == '\t' || c == '\r') { ps->pos++; continue; }
        if (c == '#') {
            while (ps->pos < ps->len && ps->src[ps->pos] != '\n') ps->pos++;
            continue;
        }
        if (c == '\\' && ps->pos + 1 < ps->len && ps->src[ps->pos + 1] == '\n') {
            ps->pos += 2; ps->line++; continue;
        }
        break;
    }
}

static Token lex_number(Parser *ps) {
    size_t tok_start = ps->pos;
    const char *start = ps->src + ps->pos;
    size_t n = 0;
    bool is_float = false;
    while (ps->pos < ps->len) {
        char c = ps->src[ps->pos];
        if (isdigit((unsigned char)c)) { ps->pos++; n++; continue; }
        if (c == '_') { ps->pos++; continue; }
        if (c == '.' && ps->pos + 1 < ps->len && isdigit((unsigned char)ps->src[ps->pos + 1])) {
            is_float = true; ps->pos++; n++; continue;
        }
        if ((c == 'e' || c == 'E') && ps->pos + 1 < ps->len &&
            (isdigit((unsigned char)ps->src[ps->pos + 1]) || ps->src[ps->pos + 1] == '-' ||
             ps->src[ps->pos + 1] == '+')) {
            is_float = true; ps->pos += 2; n += 2; continue;
        }
        break;
    }
    /* The token text is the whole run of characters, separators included;
     * the separators are removed afterwards. */
    char buf[128];
    size_t len = (ps->pos - tok_start) < sizeof(buf) - 1 ? (ps->pos - tok_start) : sizeof(buf) - 1;
    memcpy(buf, start, len);
    buf[len] = 0;
    char clean[128];
    size_t j = 0;
    for (size_t i = 0; i < len; i++)
        if (buf[i] != '_') clean[j++] = buf[i];
    clean[j] = 0;

    Token t = tok_make_at(ps, T_NUMBER, tok_start);
    if (is_float) { t.fval = strtod(clean, NULL); t.is_float = 1; }
    else { t.ival = strtoll(clean, NULL, 10); }
    return t;
}

static Token lex_string(Parser *ps) {
    size_t tok_start = ps->pos;
    char quote = ps->src[ps->pos++];
    size_t cap = 32, len = 0;
    char *buf = malloc(cap);
    while (ps->pos < ps->len) {
        char c = ps->src[ps->pos];
        if (c == quote) { ps->pos++; break; }
        if (c == '\n') { break; }
        if (c == '\\' && ps->pos + 1 < ps->len) {
            ps->pos++;
            char e = ps->src[ps->pos++];
            char out;
            switch (e) {
                case 'n': out = '\n'; break;
                case 't': out = '\t'; break;
                case 'r': out = '\r'; break;
                case '0': out = '\0'; break;
                case '\\': out = '\\'; break;
                case '"': out = '"'; break;
                case '\'': out = '\''; break;
                default: out = e; break;
            }
            if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
            buf[len++] = out;
            continue;
        }
        if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
        buf[len++] = c;
        ps->pos++;
    }
    if (len + 1 > cap) { cap = len + 1; buf = realloc(buf, cap); }
    buf[len] = 0;
    Token t = tok_make_at(ps, T_STRING, tok_start);
    keep_text(ps, buf);
    t.text = buf;
    t.len = len;
    return t;
}

/* Measures the indentation of the logical line that starts at ps->pos.
 * Returns the column, or -1 when the line holds nothing but blanks. */
static int measure_indent(Parser *ps) {
    int col = 0;
    for (;;) {
        char c = ps->src[ps->pos];
        if (c == ' ') { col++; ps->pos++; continue; }
        if (c == '\t') { col += 8 - (col % 8); ps->pos++; continue; }
        if (c == '\r') { ps->pos++; continue; }
        break;
    }
    if (ps->pos >= ps->len) return -1;
    char c = ps->src[ps->pos];
    if (c == '\n') return -1;         /* blank line */
    if (c == '#') return -1;          /* comment-only line */
    return col;
}

/* Consumes the remainder of a blank or comment-only line. */
static void skip_empty_line(Parser *ps) {
    while (ps->pos < ps->len && ps->src[ps->pos] != '\n') ps->pos++;
    if (ps->pos < ps->len) { ps->pos++; ps->line++; }
    ps->at_line_start = 1;
    ps->col_valid = 0;
}

Token agmt_lex_next(Parser *ps) {
    for (;;) {
        if (ps->paren_depth > 0) {
            /* inside brackets whitespace and newlines are insignificant */
            while (ps->pos < ps->len && isspace((unsigned char)ps->src[ps->pos])) {
                if (ps->src[ps->pos] == '\n') ps->line++;
                ps->pos++;
            }
            ps->at_line_start = 0;
            break;
        }

        if (ps->at_line_start) {
            /* A line that closes several nested blocks hands out one DEDENT
             * per level, exactly like Python's tokenizer. */
            if (ps->pending_dedents > 0) {
                ps->pending_dedents--;
                ps->indent_depth--;
                return tok_make(ps, T_DEDENT);
            }
            if (!ps->col_valid) {
                int measured = measure_indent(ps);
                if (measured < 0) {
                    if (ps->pos >= ps->len) { ps->at_line_start = 0; break; }
                    skip_empty_line(ps);
                    continue;
                }
                ps->line_col = measured;
                ps->col_valid = 1;
            }
            int col = ps->line_col;
            ps->at_line_start = 0;
            int top = ps->indent_stack[ps->indent_depth - 1];
            if (col > top) {
                ps->indent_stack[ps->indent_depth++] = col;
                ps->col_valid = 0;
                return tok_make(ps, T_INDENT);
            }
            if (col < top) {
                int depth = ps->indent_depth;
                while (depth > 1 && ps->indent_stack[depth - 1] > col) depth--;
                if (ps->indent_stack[depth - 1] != col) {
                    snprintf(ps->error, sizeof(ps->error), "inconsistent indentation");
                    ps->error_line = ps->line;
                    return tok_make(ps, T_UNKNOWN);
                }
                ps->pending_dedents = (ps->indent_depth - depth) - 1;
                ps->indent_depth--;
                ps->at_line_start = 1;   /* more dedents may still follow */
                return tok_make(ps, T_DEDENT);
            }
            ps->col_valid = 0;
            break;
        }

        skip_blanks(ps);
        if (ps->pos >= ps->len) break;
        if (ps->src[ps->pos] == '\n') {
            /* a trailing comment may have left us at the newline */
            Token t = tok_make(ps, T_NEWLINE);
            ps->pos++; ps->line++;
            ps->at_line_start = 1;
            return t;
        }
        if (ps->src[ps->pos] == '#') {
            skip_empty_line(ps);
            continue;
        }
        break;
    }

    if (ps->pos >= ps->len) return tok_make(ps, T_EOF);

    char c = ps->src[ps->pos];

    if (c == '\n') {
        Token t = tok_make(ps, T_NEWLINE);
        ps->pos++; ps->line++;
        ps->at_line_start = 1;
        return t;
    }
    if (isdigit((unsigned char)c) ||
        (c == '.' && ps->pos + 1 < ps->len && isdigit((unsigned char)ps->src[ps->pos + 1])))
        return lex_number(ps);
    if (c == '"' || c == '\'') return lex_string(ps);
    if (isalpha((unsigned char)c) || c == '_') {
        size_t start = ps->pos;
        while (ps->pos < ps->len &&
               (isalnum((unsigned char)ps->src[ps->pos]) || ps->src[ps->pos] == '_'))
            ps->pos++;
        size_t n = ps->pos - start;
        char *name = malloc(n + 1);
        memcpy(name, ps->src + start, n);
        name[n] = 0;
        Token t = tok_make_at(ps, is_keyword(name) ? T_KEYWORD : T_IDENT, start);
        keep_text(ps, name);
        t.text = name;
        return t;
    }
    for (int i = 0; OPERATORS[i]; i++) {
        size_t n = strlen(OPERATORS[i]);
        if (ps->pos + n <= ps->len && memcmp(ps->src + ps->pos, OPERATORS[i], n) == 0) {
            size_t op_start = ps->pos;
            ps->pos += n;
            Token t = tok_make_at(ps, T_OP, op_start);
            t.text = agmt_xstrdup(OPERATORS[i]);
            keep_text(ps, t.text);
            t.len = strlen(t.text);
            return t;
        }
    }
    ps->pos++;
    snprintf(ps->error, sizeof(ps->error), "unexpected character '%c'", c);
    ps->error_line = ps->line;
    Token t = tok_make(ps, T_UNKNOWN);
    t.text = agmt_xstrdup("?");
    keep_text(ps, t.text);
    return t;
}
