/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "boot/boot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_file_all(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1u, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);
    return buf;
}

static const char *default_host_triple(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return "aarch64-apple-darwin";
#elif defined(__APPLE__) && defined(__x86_64__)
    return "x86_64-apple-darwin";
#elif defined(__linux__) && defined(__aarch64__)
    return "aarch64-unknown-linux-gnu";
#elif defined(__linux__) && defined(__x86_64__)
    return "x86_64-unknown-linux-gnu";
#elif defined(_WIN32) && defined(__aarch64__)
    return "aarch64-pc-windows-msvc";
#elif defined(_WIN32)
    return "x86_64-pc-windows-msvc";
#else
    return "x86_64-unknown-linux-gnu";
#endif
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: pirboot <spec.pbl> [options] <source> [source2 ...]\n"
            "Options:\n"
            "  -o <file>           Write emitted PIR to <file> (default: stdout)\n"
            "  -D <NAME[=VAL]>     Define preprocessor / compile-time symbol\n"
            "  -I <dir>            Add module/unit search directory\n"
            "  --target=<triple>   Set PIR target triple (default: %s)\n"
            "  --start=<rule>      Override grammar start rule\n"
            "  --dump-tokens       Dump lexed tokens and exit\n"
            "  --dump-ast          Dump parsed AST and exit\n"
            "  -h, --help          Show this help\n",
            default_host_triple());
}

int main(int argc, char **argv) {
    const char *spec_path   = NULL;
    const char *out_path    = NULL;
    const char *target      = default_host_triple();
    const char *start_rule  = NULL;
    bool        dump_tokens = false;
    bool        dump_ast    = false;

    PIR_VEC(const char *) raw_defines = {0};
    PIR_VEC(const char *) inc_dirs    = {0};
    PIR_VEC(const char *) src_paths   = {0};

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage();
            PIR_VEC_FREE(&raw_defines);
            PIR_VEC_FREE(&inc_dirs);
            PIR_VEC_FREE(&src_paths);
            return 0;
        } else if (strcmp(arg, "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(arg, "-D") == 0 && i + 1 < argc) {
            PIR_VEC_PUSH(&raw_defines, argv[++i]);
        } else if (strncmp(arg, "-D", 2) == 0 && arg[2] != '\0') {
            PIR_VEC_PUSH(&raw_defines, arg + 2);
        } else if (strcmp(arg, "-I") == 0 && i + 1 < argc) {
            PIR_VEC_PUSH(&inc_dirs, argv[++i]);
        } else if (strncmp(arg, "-I", 2) == 0 && arg[2] != '\0') {
            PIR_VEC_PUSH(&inc_dirs, arg + 2);
        } else if (strncmp(arg, "--target=", 9) == 0) {
            target = arg + 9;
        } else if (strncmp(arg, "--start=", 8) == 0) {
            start_rule = arg + 8;
        } else if (strcmp(arg, "--dump-tokens") == 0) {
            dump_tokens = true;
        } else if (strcmp(arg, "--dump-ast") == 0) {
            dump_ast = true;
        } else if (arg[0] == '-') {
            fprintf(stderr, "pirboot: unknown option '%s'\n", arg);
            PIR_VEC_FREE(&raw_defines);
            PIR_VEC_FREE(&inc_dirs);
            PIR_VEC_FREE(&src_paths);
            return 1;
        } else if (!spec_path) {
            spec_path = arg;
        } else {
            PIR_VEC_PUSH(&src_paths, arg);
        }
    }

    if (!spec_path || src_paths.len == 0u) {
        print_usage();
        PIR_VEC_FREE(&raw_defines);
        PIR_VEC_FREE(&inc_dirs);
        PIR_VEC_FREE(&src_paths);
        return 1;
    }
    const char *src_path = src_paths.data[0];

    char *spec_src = read_file_all(spec_path);
    if (!spec_src) {
        fprintf(stderr, "pirboot: cannot read spec '%s'\n", spec_path);
        PIR_VEC_FREE(&raw_defines);
        PIR_VEC_FREE(&inc_dirs);
        PIR_VEC_FREE(&src_paths);
        return 1;
    }

    char err[1024] = {0};
    BootSpec spec;
    if (!boot_spec_parse(&spec, spec_path, spec_src, err, sizeof(err))) {
        fprintf(stderr, "pirboot: spec error: %s\n", err);
        free(spec_src);
        PIR_VEC_FREE(&raw_defines);
        PIR_VEC_FREE(&inc_dirs);
        PIR_VEC_FREE(&src_paths);
        return 1;
    }
    free(spec_src);

    char *src = read_file_all(src_path);
    if (!src) {
        fprintf(stderr, "pirboot: cannot read source '%s'\n", src_path);
        boot_spec_destroy(&spec);
        PIR_VEC_FREE(&raw_defines);
        PIR_VEC_FREE(&inc_dirs);
        PIR_VEC_FREE(&src_paths);
        return 1;
    }

    BootEvalCtx ctx;
    boot_eval_init(&ctx, &spec);
    boot_eval_set_target(&ctx, target);
    ctx.source_file = pir_arena_strdup(&ctx.arena, src_path);
    for (uint32_t i = 0u; i < src_paths.len; ++i) {
        boot_eval_add_input_file(&ctx, src_paths.data[i]);
    }
    PIR_VEC_FREE(&src_paths);

    /* Add source directory as default search path, then user -I paths */
    const char *sl = strrchr(src_path, '/');
    if (sl) {
        char *dir = pir_arena_strndup(&ctx.arena, src_path, (size_t)(sl - src_path));
        boot_eval_add_search_path(&ctx, dir);
    } else {
        boot_eval_add_search_path(&ctx, ".");
    }
    for (uint32_t i = 0u; i < inc_dirs.len; ++i) {
        boot_eval_add_search_path(&ctx, inc_dirs.data[i]);
    }
    for (uint32_t i = 0u; i < raw_defines.len; ++i) {
        const char *d = raw_defines.data[i];
        const char *eq = strchr(d, '=');
        if (eq) {
            char *k = pir_arena_strndup(&ctx.arena, d, (size_t)(eq - d));
            boot_eval_add_define(&ctx, k, eq + 1);
        } else {
            boot_eval_add_define(&ctx, d, NULL);
        }
    }
    PIR_VEC_FREE(&raw_defines);
    PIR_VEC_FREE(&inc_dirs);

    SrcTokenStream ts;
    if (!boot_lex_source(&spec, ctx.defines.data, ctx.defines.len,
                         src_path, 0u, src, &ctx.arena, &ts, err, sizeof(err))) {
        fprintf(stderr, "pirboot: lex error: %s\n", err);
        free(src);
        boot_eval_destroy(&ctx);
        boot_spec_destroy(&spec);
        return 1;
    }
    free(src);

    if (dump_tokens) {
        for (uint32_t i = 0u; i < ts.len; ++i) {
            printf("%u:%u [%u] '%s'\n", ts.tokens[i].line, ts.tokens[i].col,
                   ts.tokens[i].kind, ts.tokens[i].text);
        }
        boot_token_stream_free(&ts);
        boot_eval_destroy(&ctx);
        boot_spec_destroy(&spec);
        return 0;
    }

    BootVal ast = boot_val_nil();
    if (!boot_parse_tokens(&ctx, &ts, start_rule, &ast, err, sizeof(err))) {
        fprintf(stderr, "pirboot: %s\n", err);
        boot_token_stream_free(&ts);
        boot_eval_destroy(&ctx);
        boot_spec_destroy(&spec);
        return 1;
    }
    boot_token_stream_free(&ts);

    if (dump_ast) {
        boot_dump_val(&ast, stdout, 0);
        fputc('\n', stdout);
        boot_eval_destroy(&ctx);
        boot_spec_destroy(&spec);
        return 0;
    }

    if (!boot_run_pipeline(&ctx, ast, err, sizeof(err))) {
        fprintf(stderr, "pirboot: lowering error: %s\n", err);
        boot_eval_destroy(&ctx);
        boot_spec_destroy(&spec);
        return 1;
    }

    FILE *out = stdout;
    if (out_path) {
        out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "pirboot: cannot open output '%s'\n", out_path);
            boot_eval_destroy(&ctx);
            boot_spec_destroy(&spec);
            return 1;
        }
    }
    pir_emit_write_module(&ctx.emitter, out);
    if (out_path) fclose(out);

    boot_eval_destroy(&ctx);
    boot_spec_destroy(&spec);
    return 0;
}
