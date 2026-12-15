// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): CLI entry point.
module d_s0_main;

import d_s0_common;
import d_s0_lex;
import d_s0_ast;
import d_s0_parse_expr;
import d_s0_parse_decl;
import d_s0_types;
import d_s0_ctfe;
import d_s0_sema;
import d_s0_emit;

bool startsWithStr(const(char)* s, const(char)* prefix) {
    size_t n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

void addDefaultTargetVersions(const(char)* triple) {
    addVersion("all");
    addVersion("D_Version2");
    addVersion("D_LP64");
    addVersion("LittleEndian");
    addVersion("D_Exceptions");
    addVersion("D_TypeInfo");
    if (triple == null || triple[0] == 0) {
        addVersion("Posix");
        addVersion("OSX");
        addVersion("Darwin");
        addVersion("AArch64");
        return;
    }
    if (startsWithStr(triple, "aarch64") || startsWithStr(triple, "arm64")) {
        addVersion("AArch64");
    } else if (startsWithStr(triple, "x86_64")) {
        addVersion("X86_64");
    } else if (startsWithStr(triple, "riscv64")) {
        addVersion("RISCV64");
    }
    // Check OS substring
    size_t len = strlen(triple);
    for (size_t i = 0; i < len; i++) {
        if (strncmp(triple + i, "darwin", 6) == 0) {
            addVersion("Posix");
            addVersion("OSX");
            addVersion("Darwin");
            return;
        }
        if (strncmp(triple + i, "linux", 5) == 0) {
            addVersion("Posix");
            addVersion("linux");
            return;
        }
        if (strncmp(triple + i, "freebsd", 7) == 0) {
            addVersion("Posix");
            addVersion("FreeBSD");
            return;
        }
        if (strncmp(triple + i, "openbsd", 7) == 0) {
            addVersion("Posix");
            addVersion("OpenBSD");
            return;
        }
        if (strncmp(triple + i, "windows", 7) == 0) {
            addVersion("Windows");
            addVersion("Win64");
            return;
        }
    }
    addVersion("Posix");
}

int main(int argc, char** argv) {
    initStdStreams();
    spInit();
    astInit();
    g_ptr_size = 8;
    semaInit();

    const(char)* outPath = null;
    const(char)* targetStr = "aarch64-apple-darwin";
    const(char)*[512] inputFiles;
    int nInputs = 0;

    for (int i = 1; i < argc; i++) {
        const(char)* arg = argv[i];
        if (strcmp(arg, "-o") == 0 && i + 1 < argc) {
            i += 1;
            outPath = argv[i];
        } else if (startsWithStr(arg, "--target=")) {
            targetStr = arg + 9;
        } else if (startsWithStr(arg, "-I")) {
            if (arg[2] != 0) addImportPath(arg + 2);
            else if (i + 1 < argc) { i += 1; addImportPath(argv[i]); }
        } else if (startsWithStr(arg, "-J")) {
            if (arg[2] != 0) addStrImportPath(arg + 2);
            else if (i + 1 < argc) { i += 1; addStrImportPath(argv[i]); }
        } else if (startsWithStr(arg, "-version=")) {
            addVersion(arg + 9);
        } else if (strcmp(arg, "--parse-only") == 0) {
            g_parse_only = true;
        } else if (strcmp(arg, "--sema-only") == 0) {
            g_sema_only = true;
        } else if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
            g_verbose = true;
        } else if (arg[0] != '-') {
            if (nInputs < 512) {
                inputFiles[nInputs] = arg;
                nInputs += 1;
            }
        }
    }

    g_target_triple = spIntern(targetStr);
    addDefaultTargetVersions(targetStr);

    // Pre-load object.d if available on import paths
    loadModuleByName(spIntern("object"));

    for (int i = 0; i < nInputs; i++) {
        int ms = loadModuleFromFile(inputFiles[i], 0);
        if (ms <= 0) fatalFileLine(inputFiles[i], 0, "cannot load input module");
    }

    if (g_parse_only) {
        fprintf(g_stdout, "d_s0: parsed %d modules (%d AST nodes)\n", g_n_mods, g_n_nodes);
        fflush(g_stdout);
        return 0;
    }

    resolveAllModules();

    if (g_sema_only) {
        fprintf(g_stdout, "d_s0: sema ok: %d modules, %d symbols, %d types, %d tmpl insts, %d funcs, %d classes\n",
                g_n_mods, g_n_syms, g_n_types, g_n_tinsts, g_n_emit_funcs, g_n_emit_classes);
        fflush(g_stdout);
        return 0;
    }

    emitWholeProgram(outPath);
    return 0;
}
