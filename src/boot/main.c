/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * pirboot CLI driver: compiles a source file using a declarative .pml language
 * specification straight into PIR v1.0.0 HIR.
 */

#include "boot/boot.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static char *read_entire_file(const char *path, FILE *err) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(err, "pirboot: cannot open '%s': %s\n", path, strerror(errno));
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        fprintf(err, "pirboot: cannot read '%s'\n", path);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) abort();
    size_t nr = fread(buf, 1, (size_t)sz, f);
    buf[nr] = '\0';
    fclose(f);
    return buf;
}

static uint32_t ptr_bytes_for_target(const char *triple) {
    if (!triple || !triple[0]) return 8;
    if (strstr(triple, "avr") || strstr(triple, "msp430") || strstr(triple, "pic18") ||
        strstr(triple, "pic16") || strstr(triple, "i8051")) {
        return 2;
    }
    if (strstr(triple, "i386") || strstr(triple, "i686") || strstr(triple, "riscv32") ||
        strstr(triple, "ppc32") || strstr(triple, "powerpc-") || strstr(triple, "arm-") ||
        strstr(triple, "armv") || strstr(triple, "thumb") || strstr(triple, "mips-") ||
        strstr(triple, "mipsel-") || strstr(triple, "sparc-") || strstr(triple, "m68k") ||
        strstr(triple, "xtensa")) {
        return 4;
    }
    return 8;
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage: pirboot <spec.pml> <source> [options]\n"
            "Options:\n"
            "  -o <file>           Write PIR v1.0.0 HIR output to <file> (default: stdout)\n"
            "  --target=<triple>   Emit PIR target triple (e.g. aarch64-apple-darwin)\n"
            "  --dump-tokens       Dump lexed source tokens and exit\n"
            "  --dump-ast          Dump raw parsed AST (before rewrites) and exit\n"
            "  --dump-ir           Dump lowered Core IL AST (after rewrites) and exit\n"
            "  -h, --help          Show this help\n");
}

int main(int argc, char **argv) {
    const char *pml_path = NULL;
    const char *src_path = NULL;
    const char *out_path = NULL;
    const char *target_triple = NULL;
    bool dump_tokens = false;
    bool dump_ast = false;
    bool dump_ir = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target_triple = argv[i] + 9;
        } else if (strcmp(argv[i], "--dump-tokens") == 0) {
            dump_tokens = true;
        } else if (strcmp(argv[i], "--dump-ast") == 0) {
            dump_ast = true;
        } else if (strcmp(argv[i], "--dump-ir") == 0) {
            dump_ir = true;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "pirboot: unknown option '%s'\n", argv[i]);
            return 1;
        } else if (!pml_path) {
            pml_path = argv[i];
        } else if (!src_path) {
            src_path = argv[i];
        } else {
            fprintf(stderr, "pirboot: unexpected argument '%s'\n", argv[i]);
            return 1;
        }
    }

    if (!pml_path || !src_path) {
        print_usage(stderr);
        return 1;
    }

    PmlSpec spec;
    if (!pml_load_file(&spec, pml_path, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    char *src = read_entire_file(src_path, stderr);
    if (!src) {
        pml_spec_destroy(&spec);
        return 1;
    }

    TokenStream ts;
    memset(&ts, 0, sizeof(ts));
    if (!boot_lex_source(&spec, src, src_path, &ts, stderr)) {
        free(src);
        pml_spec_destroy(&spec);
        return 1;
    }
    free(src);

    if (dump_tokens) {
        for (uint32_t i = 0; i < ts.ntoks; i++) {
            const Token *t = &ts.toks[i];
            printf("%u:%u kind=%d text='%s'\n", t->line, t->col, (int)t->kind, t->text ? t->text : "");
        }
        pml_spec_destroy(&spec);
        return 0;
    }

    Node *ast = boot_parse_source(&spec, &ts, src_path, stderr);
    if (!ast) {
        pml_spec_destroy(&spec);
        return 1;
    }

    if (dump_ast) {
        node_dump(ast, stdout, 0);
        pml_spec_destroy(&spec);
        return 0;
    }

    /* Phase 1: Pure structural rewrites (fixed point) */
    if (!boot_rewrite_structural(&spec, &ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    /* Collect top-level declarations for type resolution & type-aware rewrites */
    SemaCtx sema;
    sema_init(&sema, &spec, ptr_bytes_for_target(target_triple));
    if (!sema_collect_decls(&sema, ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    /* Phase 2: Type-aware rewrites (`when e : TypePat`) */
    if (!boot_rewrite_typed(&spec, &sema, &ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    /* Verify zero @Sugar nodes remain */
    if (!boot_verify_no_sugar(ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    if (dump_ir) {
        node_dump(ast, stdout, 0);
        pml_spec_destroy(&spec);
        return 0;
    }

    if (!sema_check_module(&sema, ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    FILE *out = stdout;
    if (out_path) {
        out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "pirboot: cannot open output '%s': %s\n", out_path, strerror(errno));
            pml_spec_destroy(&spec);
            return 1;
        }
    }

    bool ok = boot_emit_pir(&spec, &sema, ast, target_triple, out, stderr);

    if (out_path) fclose(out);
    pml_spec_destroy(&spec);
    return ok ? 0 : 1;
}
