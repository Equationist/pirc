/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pirboot CLI driver: compiles a source file using a declarative .pml language
 * specification straight into PIR v1.0.0 HIR.
 */

#include "boot/boot.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static uint32_t ptr_bytes_for_target(const char *triple) {
    if (!triple || !triple[0]) return 8;
    const char *dash = strchr(triple, '-');
    size_t len = dash ? (size_t)(dash - triple) : strlen(triple);
    char arch[32];
    if (len == 0 || len >= sizeof(arch)) return 8;
    memcpy(arch, triple, len);
    arch[len] = '\0';

    /* Aligned with ARCH_TABLE / match_arch_token in src/target/target.c. */
    static const char *const PTR2_ARCHS[] = {
        "avr", "msp430", "pic18", "pic18f", "pic16", "pic16f",
        "i8051", "mcs51", "8051"
    };
    static const char *const PTR4_ARCHS[] = {
        "wasm32",
        "i386", "i486", "i586", "i686", "x86",
        "riscv32", "powerpc", "ppc", "ppc32",
        "arm", "armv7", "armv7a", "armv7em", "armv6m",
        "thumbv7", "thumbv7m", "thumbv7em", "thumbv6m",
        "mips", "mipsel", "sparc", "sparcv8", "m68k", "xtensa"
    };
    for (size_t i = 0; i < sizeof(PTR2_ARCHS) / sizeof(PTR2_ARCHS[0]); i++) {
        if (strcmp(arch, PTR2_ARCHS[i]) == 0) return 2;
    }
    for (size_t i = 0; i < sizeof(PTR4_ARCHS) / sizeof(PTR4_ARCHS[0]); i++) {
        if (strcmp(arch, PTR4_ARCHS[i]) == 0) return 4;
    }
    return 8;
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage: pirboot <spec.pml> <source> [<source2> ...] [options]\n"
            "Options:\n"
            "  -o <file>           Write PIR v1.0.0 HIR output to <file> (default: stdout)\n"
            "  -I <dir>            Add preprocessor include search directory\n"
            "  -D <name>[=<val>]   Predefine a preprocessor macro\n"
            "  --target=<triple>   Emit PIR target triple (e.g. aarch64-apple-darwin)\n"
            "  --dump-tokens       Dump lexed source tokens and exit\n"
            "  --dump-ast          Dump raw parsed AST (before rewrites) and exit\n"
            "  --dump-ir           Dump lowered Core IL AST (after rewrites) and exit\n"
            "  -h, --help          Show this help\n");
}

int main(int argc, char **argv) {
    const char *pml_path = NULL;
    const char *src_paths[128];
    uint32_t n_src_paths = 0;
    const char *out_path = NULL;
    const char *target_triple = NULL;
    PreprocOpts pp_opts;
    memset(&pp_opts, 0, sizeof(pp_opts));
    bool dump_tokens = false;
    bool dump_ast = false;
    bool dump_ir = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "-I") == 0 && i + 1 < argc) {
            if (pp_opts.n_include_dirs < 32) pp_opts.include_dirs[pp_opts.n_include_dirs++] = argv[++i];
            else i++;
        } else if (strncmp(argv[i], "-I", 2) == 0 && argv[i][2] != '\0') {
            if (pp_opts.n_include_dirs < 32) pp_opts.include_dirs[pp_opts.n_include_dirs++] = argv[i] + 2;
        } else if (strcmp(argv[i], "-D") == 0 && i + 1 < argc) {
            if (pp_opts.n_defines < 64) pp_opts.defines[pp_opts.n_defines++] = argv[++i];
            else i++;
        } else if (strncmp(argv[i], "-D", 2) == 0 && argv[i][2] != '\0') {
            if (pp_opts.n_defines < 64) pp_opts.defines[pp_opts.n_defines++] = argv[i] + 2;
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
        } else if (n_src_paths < 128) {
            src_paths[n_src_paths++] = argv[i];
        } else {
            fprintf(stderr, "pirboot: too many source files (>128)\n");
            return 1;
        }
    }

    if (!pml_path || n_src_paths == 0) {
        print_usage(stderr);
        return 1;
    }

    PmlSpec spec;
    memset(&spec, 0, sizeof(spec));
    if (!pml_load_file(&spec, pml_path, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    Node *ast = NULL;
    TypeNameSet shared_types;
    memset(&shared_types, 0, sizeof(shared_types));

    if (n_src_paths == 1) {
        char *raw_src = boot_read_file(src_paths[0], stderr);
        if (!raw_src) {
            pml_spec_destroy(&spec);
            return 1;
        }
        char *src = boot_preprocess_source(&spec, raw_src, src_paths[0], &pp_opts, stderr);
        free(raw_src);
        if (!src) {
            pml_spec_destroy(&spec);
            return 1;
        }

        TokenStream ts;
        memset(&ts, 0, sizeof(ts));
        if (!boot_lex_source(&spec, src, src_paths[0], &ts, stderr)) {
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

        ast = boot_parse_source_with_types(&spec, &ts, src_paths[0], &shared_types, stderr);
        free(shared_types.names);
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
    } else {
        /* Multi-file compilation: parse + structural rewrite each unit, then merge Modules */
        Node **all_decls = NULL;
        uint32_t total_decls = 0;
        uint32_t cap_decls = 0;

        for (uint32_t fi = 0; fi < n_src_paths; fi++) {
            char *raw_src = boot_read_file(src_paths[fi], stderr);
            if (!raw_src) {
                free(all_decls);
                free(shared_types.names);
                pml_spec_destroy(&spec);
                return 1;
            }
            char *src = boot_preprocess_source(&spec, raw_src, src_paths[fi], &pp_opts, stderr);
            free(raw_src);
            if (!src) {
                free(all_decls);
                free(shared_types.names);
                pml_spec_destroy(&spec);
                return 1;
            }
            TokenStream ts;
            memset(&ts, 0, sizeof(ts));
            if (!boot_lex_source(&spec, src, src_paths[fi], &ts, stderr)) {
                free(src);
                free(all_decls);
                free(shared_types.names);
                pml_spec_destroy(&spec);
                return 1;
            }
            free(src);

            if (dump_tokens) {
                printf("=== %s ===\n", src_paths[fi]);
                for (uint32_t i = 0; i < ts.ntoks; i++) {
                    const Token *t = &ts.toks[i];
                    printf("%u:%u kind=%d text='%s'\n", t->line, t->col, (int)t->kind, t->text ? t->text : "");
                }
                continue;
            }

            Node *unit = boot_parse_source_with_types(&spec, &ts, src_paths[fi], &shared_types, stderr);
            if (!unit) {
                free(all_decls);
                free(shared_types.names);
                pml_spec_destroy(&spec);
                return 1;
            }
            if (dump_ast) {
                printf("=== %s ===\n", src_paths[fi]);
                node_dump(unit, stdout, 0);
                continue;
            }
            if (!boot_rewrite_structural(&spec, &unit, stderr)) {
                free(all_decls);
                free(shared_types.names);
                pml_spec_destroy(&spec);
                return 1;
            }
            if (unit->kind == NODE_MODULE && unit->nkids > 0 && unit->kids[0] &&
                unit->kids[0]->kind == NODE_LIST) {
                Node *dl = unit->kids[0];
                if (total_decls + dl->nkids > cap_decls) {
                    cap_decls = (total_decls + dl->nkids) * 2 + 16;
                    all_decls = (Node **)realloc(all_decls, sizeof(Node *) * cap_decls);
                    if (!all_decls) abort();
                }
                for (uint32_t k = 0; k < dl->nkids; k++) {
                    all_decls[total_decls++] = dl->kids[k];
                }
            } else if (unit->kind != NODE_NONE) {
                if (total_decls + 1 > cap_decls) {
                    cap_decls = (total_decls + 1) * 2 + 16;
                    all_decls = (Node **)realloc(all_decls, sizeof(Node *) * cap_decls);
                    if (!all_decls) abort();
                }
                all_decls[total_decls++] = unit;
            }
        }
        free(shared_types.names);
        if (dump_tokens || dump_ast) {
            free(all_decls);
            pml_spec_destroy(&spec);
            return 0;
        }
        Node *merged_list = node_new(&spec.arena, NODE_LIST, total_decls);
        if (total_decls > 0) memcpy(merged_list->kids, all_decls, sizeof(Node *) * total_decls);
        free(all_decls);
        ast = node_new(&spec.arena, NODE_MODULE, 1);
        ast->kids[0] = merged_list;
    }

    /* Resolve & merge Namespaces across all compilation units */
    if (!boot_resolve_namespaces(&spec, &ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    /* Collect top-level types/decls and desugar lexical With blocks before hoisting */
    SemaCtx sema;
    sema_init(&sema, &spec, ptr_bytes_for_target(target_triple));
    if (!sema_collect_decls(&sema, ast, stderr) ||
        !boot_desugar_with(&spec, &sema, &ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    /* Hoist lambdas & nested block decls (synthesizing lexical display frames when needed) */
    if (!boot_hoist_nested(&spec, &ast, stderr)) {
        pml_spec_destroy(&spec);
        return 1;
    }

    /* Re-collect all declarations (including hoisted nested funcs, frames, and displays) */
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

    /* Hoist any lambdas or nested decls produced by Phase 2 rewrites */
    if (!boot_hoist_nested(&spec, &ast, stderr)) {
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
