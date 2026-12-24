/* AGMtMC command line driver. */
#include "agmtmc.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AGMTMC_VERSION "0.1.0"

static char *read_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    char *buf = agmt_xmalloc((size_t)n + 1);
    size_t got = fread(buf, 1, (size_t)n, f);
    buf[got] = 0;
    fclose(f);
    if (len_out) *len_out = got;
    return buf;
}

static void usage(void) {
    printf(
        "AGMtMC %s - AGM the Merged-Compilation language\n"
        "\n"
        "usage:\n"
        "  agmtmc run <file.agmt> [--entry NAME] [--stats]\n"
        "        run a program on the bytecode VM (instant start)\n"
        "  agmtmc build <file.agmt> -o <out>\n"
        "        compile a program ahead of time to a native binary\n"
        "  agmtmc check <file.agmt>\n"
        "        parse and compile without running\n"
        "  agmtmc dump <file.agmt>\n"
        "        print the bytecode of a compiled program\n"
        "  agmtmc repl\n"
        "        interactive session on the bytecode VM\n"
        "  agmtmc test <file.agmt>...\n"
        "        run test files; each prints 'ok' or 'FAIL'\n"
        "  agmtmc version\n",
        AGMTMC_VERSION);
}

/* --------------------------------------------------------------- run a file */

static int run_source(const char *path, const char *entry, bool check_only, bool stats) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) {
        fprintf(stderr, "agmtmc: cannot open %s\n", path);
        return 2;
    }
    char err[512];
    Program *prog = agmt_parse(src, path, err, sizeof(err));
    free(src);
    if (!prog) {
        fprintf(stderr, "agmtmc: %s: %s\n", path, err);
        return 2;
    }
    AgmCtx *ctx = agmt_ctx_new();
    Module *mod = agmt_xmalloc(sizeof(Module));
    memset(mod, 0, sizeof(*mod));
    if (entry && entry[0]) mod->entry_name = agmt_xstrdup(entry);
    if (!agmt_compile(prog, ctx, mod, err, sizeof(err))) {
        fprintf(stderr, "agmtmc: %s: %s\n", path, err);
        agmt_ctx_free(ctx);
        agmt_program_free(prog);
        agmt_module_dispose(mod);
        free(mod);
        return 2;
    }
    if (check_only) {
        printf("%s: compiles cleanly (%d top-level statements)\n", path, prog->nstmts);
        agmt_ctx_free(ctx);
        agmt_program_free(prog);
        agmt_module_dispose(mod);
        free(mod);
        return 0;
    }
    int rc = agmt_exec(ctx, mod);
    if (rc != 0 && ctx->error) {
        fprintf(stderr, "agmtmc: %s: %s\n", path, ctx->error);
    }
    if (stats) {
        fprintf(stderr, "agmtmc: %.6f s, %llu instructions, %llu calls\n",
                ctx->wall_seconds,
                (unsigned long long)atomic_load(&ctx->instr_count),
                (unsigned long long)atomic_load(&ctx->call_count));
    }
    agmt_ctx_free(ctx);
    agmt_program_free(prog);
    agmt_module_dispose(mod);
    free(mod);
    agmt_builtin_cleanup();
    return rc == 0 ? 0 : 1;
}

/* --------------------------------------------------------------------- dump */

/* Prints the bytecode of a compiled module. It is a debugging aid, and it
 * is also the quickest way to see what the compiler did with a program. */
static const char *op_name(OpCode op) {
    switch (op) {
        case OP_CONST: return "const";
        case OP_NIL: return "nil";
        case OP_TRUE: return "true";
        case OP_FALSE: return "false";
        case OP_LOAD_GLOBAL: return "load_global";
        case OP_STORE_GLOBAL: return "store_global";
        case OP_LOAD_GLOBAL_DEFAULT: return "load_global_default";
        case OP_LOAD_LOCAL: return "load_local";
        case OP_STORE_LOCAL: return "store_local";
        case OP_LOAD_UPVAL: return "load_upval";
        case OP_STORE_UPVAL: return "store_upval";
        case OP_POP: return "pop";
        case OP_DUP: return "dup";
        case OP_ADD: return "add";
        case OP_SUB: return "sub";
        case OP_MUL: return "mul";
        case OP_DIV: return "div";
        case OP_FLOORDIV: return "floordiv";
        case OP_MOD: return "mod";
        case OP_POW: return "pow";
        case OP_NEG: return "neg";
        case OP_NOT: return "not";
        case OP_EQ: return "eq";
        case OP_NE: return "ne";
        case OP_LT: return "lt";
        case OP_LE: return "le";
        case OP_GT: return "gt";
        case OP_GE: return "ge";
        case OP_IN: return "in";
        case OP_IS: return "is";
        case OP_IS_NOT: return "is_not";
        case OP_JUMP: return "jump";
        case OP_JUMP_IF_FALSE: return "jump_if_false";
        case OP_JUMP_IF_TRUE: return "jump_if_true";
        case OP_CALL: return "call";
        case OP_RETURN: return "return";
        case OP_BUILD_LIST: return "build_list";
        case OP_BUILD_DICT: return "build_dict";
        case OP_INDEX: return "index";
        case OP_SET_INDEX: return "set_index";
        case OP_GET_ATTR: return "get_attr";
        case OP_SET_ATTR: return "set_attr";
        case OP_GET_ITER: return "get_iter";
        case OP_FOR_ITER: return "for_iter";
        case OP_PRINT: return "print";
        case OP_IMPORT: return "import";
        case OP_MAKE_FUNC: return "make_func";
        case OP_ASSERT: return "assert";
        case OP_BREAK: return "break";
        case OP_CONTINUE: return "continue";
        case OP_LOOP_PUSH: return "loop_push";
        case OP_LOOP_POP: return "loop_pop";
        case OP_BUILD_TUPLE: return "build_tuple";
        case OP_PARFOR: return "par_for";
        case OP_BIN_CONST: return "bin_const";
        case OP_NOP: return "nop";
    }
    return "?";
}

static void dump_module(const Module *mod) {
    for (int f = 0; f < mod->nfuncs; f++) {
        const Func *fn = mod->funcs[f];
        printf("function %d: %s (locals=%d params=%d)\n", f,
               fn->name ? fn->name : "<module>", fn->nlocals, fn->nparams);
        for (int i = 0; i < fn->len; i++) {
            const Instr *in = &fn->code[i];
            printf("  %4d  %-20s a=%-4d b=%-4d", i, op_name(in->op), in->a, in->b);
            if (in->op == OP_CONST && mod->consts) {
                char *s = agm_format(mod->consts[in->a]);
                printf(" const=%s", s);
                free(s);
            } else if (in->op == OP_JUMP || in->op == OP_JUMP_IF_FALSE ||
                       in->op == OP_JUMP_IF_TRUE) {
                printf(" -> %d", in->a);
            } else if (in->op == OP_LOAD_GLOBAL || in->op == OP_STORE_GLOBAL ||
                       in->op == OP_LOAD_GLOBAL_DEFAULT) {
                int pool = mod->gslots[in->a];
                if (pool >= 0 && pool < mod->nnames) printf(" name=%s", mod->names[pool]);
            }
            printf("\n");
        }
    }
}

/* --------------------------------------------------------------------- repl */

static void repl(void) {
    printf("AGMtMC %s REPL - type an expression or a statement, blank line to quit.\n",
           AGMTMC_VERSION);
    /* The session keeps one module and one context, so that a name that
     * was defined in an earlier line is still defined in a later one. */
    AgmCtx *ctx = agmt_ctx_new();
    Module *mod = agmt_xmalloc(sizeof(Module));
    memset(mod, 0, sizeof(*mod));

    char line[4096];
    char *chunk = agmt_xmalloc(1);
    chunk[0] = 0;
    for (;;) {
        printf("%s", chunk[0] ? "... " : ">>> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n == 0 && chunk[0] == 0) break;

        size_t clen = strlen(chunk);
        char *merged = agmt_xmalloc(clen + n + 3);
        size_t k = 0;
        if (clen > 0) {
            memcpy(merged, chunk, clen);
            k = clen;
            merged[k++] = '\n';
        }
        memcpy(merged + k, line, n);
        k += n;
        merged[k++] = '\n';
        merged[k] = 0;
        free(chunk);
        chunk = merged;

        char err[512];
        Program *prog = agmt_parse(chunk, "<repl>", err, sizeof(err));
        if (!prog) {
            /* A block that is not finished yet is not an error: the reader
             * is asked for the next line. */
            if (strstr(err, "unexpected end of input")) continue;
            fprintf(stderr, "error: %s\n", err);
            free(chunk);
            chunk = agmt_xmalloc(1);
            chunk[0] = 0;
            continue;
        }
        if (!agmt_compile(prog, ctx, mod, err, sizeof(err))) {
            fprintf(stderr, "error: %s\n", err);
        } else {
            /* An expression on its own shows its value, the way a reader
             * is expected to. */
            bool show = prog->nstmts == 1 && prog->stmts[0] &&
                        prog->stmts[0]->kind == S_EXPR;
            AgmValue value = agm_nil();
            agmt_exec_value(ctx, mod, show ? &value : NULL);
            if (ctx->error) fprintf(stderr, "error: %s\n", ctx->error);
            else if (show) {
                char *text = agm_format(value);
                printf("%s\n", text);
                free(text);
                agm_release(value);
            }
        }
        agmt_program_free(prog);
        free(chunk);
        chunk = agmt_xmalloc(1);
        chunk[0] = 0;
    }
    free(chunk);
    agmt_ctx_free(ctx);
    agmt_module_dispose(mod);
    free(mod);
    agmt_builtin_cleanup();
}

/* --------------------------------------------------------------------- main */

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const char *cmd = argv[1];

    if (strcmp(cmd, "version") == 0 || strcmp(cmd, "--version") == 0) {
        printf("agmtmc %s\n", AGMTMC_VERSION);
        return 0;
    }
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        usage();
        return 0;
    }
    if (strcmp(cmd, "repl") == 0) {
        repl();
        return 0;
    }
    if (strcmp(cmd, "run") == 0) {
        if (argc < 3) { usage(); return 2; }
        const char *path = argv[2];
        const char *entry = NULL;
        bool stats = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--entry") == 0 && i + 1 < argc) entry = argv[++i];
            else if (strcmp(argv[i], "--stats") == 0) stats = true;
        }
        return run_source(path, entry, false, stats);
    }
    if (strcmp(cmd, "check") == 0) {
        if (argc < 3) { usage(); return 2; }
        return run_source(argv[2], NULL, true, false);
    }
    if (strcmp(cmd, "dump") == 0) {
        if (argc < 3) { usage(); return 2; }
        const char *path = argv[2];
        size_t len = 0;
        char *src = read_file(path, &len);
        if (!src) {
            fprintf(stderr, "agmtmc: cannot open %s\n", path);
            return 2;
        }
        char err[512];
        Program *prog = agmt_parse(src, path, err, sizeof(err));
        free(src);
        if (!prog) {
            fprintf(stderr, "agmtmc: %s: %s\n", path, err);
            return 2;
        }
        AgmCtx *ctx = agmt_ctx_new();
        Module *mod = agmt_xmalloc(sizeof(Module));
        memset(mod, 0, sizeof(*mod));
        if (!agmt_compile(prog, ctx, mod, err, sizeof(err))) {
            fprintf(stderr, "agmtmc: %s: %s\n", path, err);
            return 2;
        }
        dump_module(mod);
        agmt_ctx_free(ctx);
        agmt_program_free(prog);
        agmt_module_dispose(mod);
        free(mod);
        return 0;
    }
    if (strcmp(cmd, "test") == 0) {
        if (argc < 3) { usage(); return 2; }
        int failures = 0;
        for (int i = 2; i < argc; i++) {
            int rc = run_source(argv[i], NULL, false, false);
            if (rc != 0) {
                printf("FAIL %s\n", argv[i]);
                failures++;
            } else {
                printf("ok %s\n", argv[i]);
            }
        }
        return failures ? 1 : 0;
    }
    if (strcmp(cmd, "build") == 0) {
        if (argc < 3) { usage(); return 2; }
        const char *path = argv[2];
        const char *out = NULL;
        const char *entry = NULL;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
            else if (strcmp(argv[i], "--entry") == 0 && i + 1 < argc) entry = argv[++i];
        }
        if (!out) out = "a.out";
        char err[512];
        size_t len = 0;
        char *src = read_file(path, &len);
        if (!src) {
            fprintf(stderr, "agmtmc: cannot open %s\n", path);
            return 2;
        }
        Program *prog = agmt_parse(src, path, err, sizeof(err));
        free(src);
        if (!prog) {
            fprintf(stderr, "agmtmc: %s: %s\n", path, err);
            return 2;
        }
        AgmCtx *ctx = agmt_ctx_new();
        Module *mod = agmt_xmalloc(sizeof(Module));
        memset(mod, 0, sizeof(*mod));
        if (entry && entry[0]) mod->entry_name = agmt_xstrdup(entry);
        if (!agmt_compile(prog, ctx, mod, err, sizeof(err))) {
            fprintf(stderr, "agmtmc: %s: %s\n", path, err);
            return 2;
        }
        char cfile[1024];
        snprintf(cfile, sizeof(cfile), "%s.agmt.c", out);
        if (!agmt_aot_emit(prog, ctx, mod, cfile, err, sizeof(err))) {
            fprintf(stderr, "agmtmc: %s\n", err);
            return 2;
        }
        char cmdline[8192];
        /* Link the generated translation unit with the AGMtMC runtime.
         * Only the runtime pieces are listed: src/main.c is the driver for
         * the compiler itself and would clash with the generated main().
         * When the runtime archive has been built, it is used instead of
         * rebuilding the runtime from source. */
        char lib[1024];
#ifdef AGMTMC_ROOT_DIR
        snprintf(lib, sizeof(lib), "%s/lib/libagmtmc_rt.a", AGMTMC_ROOT_DIR);
#else
        /* Without the configured root the archive is looked for next to the
         * source directory, which is how the tree is laid out. */
        snprintf(lib, sizeof(lib), "%s/../lib/libagmtmc_rt.a",
                 AGMTMC_SRC_DIR[0] ? AGMTMC_SRC_DIR : ".");
#endif
        struct stat st;
        if (stat(lib, &st) == 0) {
            snprintf(cmdline, sizeof(cmdline),
                     "cc -O2 -std=c11 -D_GNU_SOURCE -I '%s' -o '%s' '%s' '%s' -lm -lpthread",
                     AGMTMC_SRC_DIR, out, cfile, lib);
        } else {
            snprintf(cmdline, sizeof(cmdline),
                     "cc -O2 -std=c11 -D_GNU_SOURCE -I '%s' -o '%s' '%s' "
                     "'%s'/value.c '%s'/arith.c '%s'/vm.c '%s'/contract.c '%s'/rls.c "
                     "'%s'/modules.c '%s'/ad.c '%s'/wave.c '%s'/ast.c '%s'/tier.c '%s'/rt_main.c "
                     "-lm -lpthread",
                     AGMTMC_SRC_DIR, out, cfile,
                     AGMTMC_SRC_DIR, AGMTMC_SRC_DIR, AGMTMC_SRC_DIR, AGMTMC_SRC_DIR,
                     AGMTMC_SRC_DIR, AGMTMC_SRC_DIR, AGMTMC_SRC_DIR, AGMTMC_SRC_DIR,
                     AGMTMC_SRC_DIR, AGMTMC_SRC_DIR, AGMTMC_SRC_DIR);
        }
        int rc = system(cmdline);
        unlink(cfile);
        if (rc != 0) {
            fprintf(stderr, "agmtmc: native compilation failed\n");
            return 2;
        }
        fprintf(stderr, "agmtmc: built %s\n", out);
        return 0;
    }
    usage();
    return 2;
}
