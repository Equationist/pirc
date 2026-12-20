/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pl1boot CLI driver — Stage-0 PL/I -> PIR v1.0.0 bootstrap compiler.
 */
#include "pl1boot.h"

#include <stdlib.h>
#include <string.h>

static bool is_32bit_target(const char *triple) {
    if (!triple) return false;
    return strncmp(triple, "i386", 4) == 0 ||
           strncmp(triple, "armv", 4) == 0 ||
           strncmp(triple, "thumb", 5) == 0 ||
           strncmp(triple, "riscv32", 7) == 0 ||
           strncmp(triple, "mips-", 5) == 0 ||
           strncmp(triple, "mipsel-", 7) == 0 ||
           strncmp(triple, "powerpc-", 8) == 0 ||
           strncmp(triple, "sparc-", 6) == 0 ||
           strncmp(triple, "m68k", 4) == 0 ||
           strncmp(triple, "xtensa", 6) == 0;
}

int main(int argc, char **argv) {
    Pl1Compiler cc;
    memset(&cc, 0, sizeof(cc));
    arena_init(&cc.arena);
    cc.target = "aarch64-apple-darwin";
    cc.ptr_bytes = 8;
    cc.word_bytes = 4;

    const char *in_path = NULL;
    const char *out_path = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(arg, "-I") == 0 && i + 1 < argc) {
            if (cc.incs.count < 64) cc.incs.dirs[cc.incs.count++] = argv[++i];
        } else if (strncmp(arg, "-I", 2) == 0 && arg[2] != '\0') {
            if (cc.incs.count < 64) cc.incs.dirs[cc.incs.count++] = arg + 2;
        } else if (strncmp(arg, "--target=", 9) == 0) {
            cc.target = arg + 9;
        } else if (strcmp(arg, "--define-globals") == 0) {
            cc.define_globals = true;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            fprintf(stderr, "Usage: pl1boot [--target=<triple>] [-I <dir>] [--define-globals] [-o <out.pir>] <src.pl1>\n");
            arena_free(&cc.arena);
            return 0;
        } else if (arg[0] == '-') {
            fprintf(stderr, "pl1boot: unknown option '%s'\n", arg);
            arena_free(&cc.arena);
            return 1;
        } else {
            in_path = arg;
        }
    }

    if (!in_path) {
        fprintf(stderr, "pl1boot: no input file specified\n");
        arena_free(&cc.arena);
        return 1;
    }

    if (is_32bit_target(cc.target)) {
        cc.ptr_bytes = 4;
    }

    TokenList toks;
    if (!pl1_lex_file(&cc.arena, in_path, &cc.incs, &toks)) {
        free(toks.data);
        arena_free(&cc.arena);
        return 1;
    }

    Stmt *root = pl1_parse_unit(&cc, &toks);
    free(toks.data);
    if (!root || cc.error_count > 0) {
        fprintf(stderr, "pl1boot: %d parse error(s) in %s\n", cc.error_count, in_path);
        arena_free(&cc.arena);
        return 1;
    }

    if (!pl1_sema_unit(&cc, root) || cc.error_count > 0) {
        fprintf(stderr, "pl1boot: %d semantic error(s) in %s\n", cc.error_count, in_path);
        arena_free(&cc.arena);
        return 1;
    }

    FILE *out = stdout;
    if (out_path && strcmp(out_path, "-") != 0) {
        out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "pl1boot: cannot open output '%s'\n", out_path);
            arena_free(&cc.arena);
            return 1;
        }
    }

    bool ok = pl1_emit_pir(&cc, root, out);
    if (out != stdout) fclose(out);
    arena_free(&cc.arena);
    return ok ? 0 : 1;
}
