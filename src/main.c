/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "backend/backend.h"
#include "common/diag.h"
#include "interp/interp.h"
#include "ir/ir.h"
#include "ir/parser.h"
#include "ir/printer.h"
#include "ir/verify.h"
#include "ld/ld.h"
#include "lower/lower.h"
#include "opt/opt.h"
#include "target/target.h"

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "pirc: cannot open '%s'\n", path);
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) == 0 && S_ISDIR(st.st_mode)) {
        fprintf(stderr, "pirc: '%s' is a directory\n", path);
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) == 0) {
        long sz = ftell(fp);
        if (sz >= 0) {
            rewind(fp);
            char *buf = (char *)malloc((size_t)sz + 1u);
            if (!buf) {
                fclose(fp);
                return NULL;
            }
            size_t nread = fread(buf, 1u, (size_t)sz, fp);
            bool failed = (ferror(fp) != 0);
            fclose(fp);
            if (failed) {
                fprintf(stderr, "pirc: read error on '%s'\n", path);
                free(buf);
                return NULL;
            }
            buf[nread] = '\0';
            *out_len = nread;
            return buf;
        }
    }
    /* Streaming fallback for non-seekable streams (e.g., /dev/stdin, pipes, FIFOs). */
    size_t cap = 4096u;
    size_t len = 0u;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    for (;;) {
        if (len + 4096u + 1u > cap) {
            if (cap > SIZE_MAX / 2u) {
                fprintf(stderr, "pirc: input '%s' too large\n", path);
                free(buf);
                fclose(fp);
                return NULL;
            }
            cap *= 2u;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) {
                free(buf);
                fclose(fp);
                return NULL;
            }
            buf = nb;
        }
        size_t got = fread(buf + len, 1u, 4096u, fp);
        len += got;
        if (got < 4096u) {
            if (ferror(fp)) {
                fprintf(stderr, "pirc: read error on '%s'\n", path);
                free(buf);
                fclose(fp);
                return NULL;
            }
            break;
        }
    }
    fclose(fp);
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static const char *host_default_triple(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return "aarch64-apple-darwin";
#elif defined(__APPLE__) && defined(__x86_64__)
    return "x86_64-apple-darwin";
#elif defined(__FreeBSD__) && defined(__aarch64__)
    return "aarch64-unknown-freebsd";
#elif defined(__FreeBSD__) && defined(__x86_64__)
    return "x86_64-unknown-freebsd";
#elif defined(__OpenBSD__) && defined(__aarch64__)
    return "aarch64-unknown-openbsd";
#elif defined(__OpenBSD__) && defined(__x86_64__)
    return "x86_64-unknown-openbsd";
#elif defined(__NetBSD__) && defined(__aarch64__)
    return "aarch64-unknown-netbsd";
#elif defined(__NetBSD__) && defined(__x86_64__)
    return "x86_64-unknown-netbsd";
#elif defined(__DragonFly__)
    return "x86_64-unknown-dragonfly";
#elif defined(__aarch64__)
    return "aarch64-unknown-linux-gnu";
#elif defined(__riscv) && (__riscv_xlen == 64)
    return "riscv64-unknown-linux-gnu";
#elif defined(__powerpc64__) && defined(__LITTLE_ENDIAN__)
#if defined(__FreeBSD__)
    return "powerpc64le-unknown-freebsd";
#elif defined(__OpenBSD__)
    return "powerpc64le-unknown-openbsd";
#else
    return "powerpc64le-unknown-linux-gnu";
#endif
#elif defined(__powerpc64__) && defined(__BIG_ENDIAN__)
#if defined(__FreeBSD__)
    return "powerpc64-unknown-freebsd";
#elif defined(__OpenBSD__)
    return "powerpc64-unknown-openbsd";
#else
    return "powerpc64-unknown-linux-gnu";
#endif
#elif defined(__s390x__)
    return "s390x-unknown-linux-gnu";
#elif defined(__loongarch64)
    return "loongarch64-unknown-linux-gnu";
#else
    return "x86_64-unknown-linux-gnu";
#endif
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: pirc [options] <input.pir> [input2.pir ...]\n"
            "       pirc link [pirld-options] <inputs...> -o <output>\n"
            "  --version           Print version\n"
            "  --print-target-info Print canonical key=value metadata for --target (or host)\n"
            "  --list-targets      List all supported canonical Arch x OS target triples\n"
            "  --verify-hir        Parse and verify as HIR\n"
            "  --verify-lir        Parse and verify as LIR\n"
            "  --verify-only       Parse and verify (HIR by default, or LIR with --lir)\n"
            "  --lir               Select LIR verification mode\n"
            "  --print|--emit-hir  Print canonical HIR to stdout\n"
            "  --emit-lir          Lower HIR -> LIR, verify LIR, and print canonical LIR\n"
            "  --dump-layout       Print computed target layout for named aggregate types\n"
            "  --interp            Lower to LIR, verify LIR, and execute @main in sanitizer\n"
            "  -S | --emit-asm     Lower, optimize, and emit target assembly\n"
            "  -c                  Lower, optimize, and emit native object file (.o)\n"
            "  --direct-obj        Require direct in-process object emission for -c\n"
            "  --use-external-as   Force external assembler for -c instead of direct emitter\n"
            "  -o <file>           Output file path for -S / --emit-asm / -c\n"
            "  --target=<triple>   Override target triple (also: --target <triple>)\n"
            "  --caps=<profile>    Override backend caps (comma-separated: default|scalar|avx2|avx512|fma|bmi2|x86-64-v3|x86-64-v4|rvv|rvv256|rvv512|msa|vsx|vx|lsx|notraparith|minimal)\n"
            "  --unwind=<model>    Select exception unwind model (shadow_stack|table)\n"
            "  -O0 | -O1 | -O2 | -O3  Set LIR optimization level (default: -O0)\n");
}

static const char *resolve_cross_cc(const char *env_var, const char *fallback) {
    if (env_var) {
        const char *cc = getenv(env_var);
        if (cc && cc[0]) return cc;
    }
    if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0) {
        return "/opt/homebrew/opt/llvm/bin/clang";
    }
    if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0) {
        return "/usr/local/opt/llvm/bin/clang";
    }
    return fallback;
}

static void exec_asm_cc(const char *cc, const char *triple,
                        const char *const *extra, size_t n_extra,
                        const char *asm_path, const char *obj_path) {
    char target_flag[128];
    const char *argv[16];
    size_t n = 0u;
    argv[n++] = cc;
    if (triple) {
        snprintf(target_flag, sizeof(target_flag), "--target=%s", triple);
        argv[n++] = target_flag;
    }
    for (size_t i = 0u; i < n_extra && n + 7u < sizeof(argv) / sizeof(argv[0]); ++i) {
        if (extra[i]) argv[n++] = extra[i];
    }
    argv[n++] = "-x";
    argv[n++] = "assembler";
    argv[n++] = "-c";
    argv[n++] = asm_path;
    argv[n++] = "-o";
    argv[n++] = obj_path;
    argv[n]   = NULL;
    execvp(cc, (char *const *)argv);
}

typedef struct {
    PirArch     arch;
    const char *env_var;
    const char *fixed_triple; /* NULL -> use target->triple */
    const char *extra[5];
} CrossAsmDesc;

static const CrossAsmDesc CROSS_ASM_TABLE[] = {
    { PIR_ARCH_RV32,        "PIRC_RV32_CC",        NULL,
      { "-march=rv32imafd", "-mabi=ilp32d", NULL, NULL, NULL } },
    { PIR_ARCH_RV32EC,      "PIRC_RV32EC_CC",      "riscv32-unknown-elf",
      { "-march=rv32ec", "-mabi=ilp32e", NULL, NULL, NULL } },
    { PIR_ARCH_RV64,        "PIRC_RV64_CC",        NULL,
      { "-march=rv64imafd", "-mabi=lp64d", NULL, NULL, NULL } },
    { PIR_ARCH_PPC32,       "PIRC_PPC32_CC",       NULL,
      { NULL, NULL, NULL, NULL, NULL } },
    { PIR_ARCH_AVR,         "PIRC_AVR_CC",         "avr",
      { "-mmcu=atmega1280", NULL, NULL, NULL, NULL } },
    { PIR_ARCH_MSP430,      "PIRC_MSP430_CC",      "msp430-unknown-elf",
      { NULL, NULL, NULL, NULL, NULL } },
    { PIR_ARCH_I386,        "PIRC_I386_CC",        NULL,
      { "-march=pentium4", NULL, NULL, NULL, NULL } },
    { PIR_ARCH_I8086,       "PIRC_I8086_CC",       "i386-unknown-elf",
      { NULL, NULL, NULL, NULL, NULL } },
    { PIR_ARCH_SPARC32,     "PIRC_SPARC32_CC",     NULL,
      { "-mcpu=v8", NULL, NULL, NULL, NULL } },
    { PIR_ARCH_SPARC64,     "PIRC_SPARC64_CC",     NULL,
      { "-mcpu=v9", NULL, NULL, NULL, NULL } },
    { PIR_ARCH_MIPS32,      "PIRC_MIPS32_CC",      NULL,
      { "-mcpu=mips32r2", "-mabi=32", "-mno-abicalls", "-fno-pic", NULL } },
    { PIR_ARCH_MIPS64,      "PIRC_MIPS64_CC",      NULL,
      { "-mcpu=mips64r2", "-mabi=64", "-mhard-float", "-mno-abicalls", "-fno-pic" } },
    { PIR_ARCH_S390X,       "PIRC_S390X_CC",       "s390x-unknown-linux-gnu",
      { "-march=z13", "-fno-pic", NULL, NULL, NULL } },
    { PIR_ARCH_LOONGARCH64, "PIRC_LOONGARCH64_CC", NULL,
      { "-mabi=lp64d", "-mlsx", "-fno-pic", NULL, NULL } },
};

static bool is_native_host_target(const PirTargetSpec *target) {
    if (!target) return false;
#if defined(__linux__) && defined(__aarch64__)
    return target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_ARM64;
#elif defined(__linux__) && defined(__x86_64__)
    return target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_X86_64;
#elif defined(__linux__) && defined(__riscv) && (__riscv_xlen == 64)
    return target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_RV64;
#elif defined(__linux__) && defined(__powerpc64__) && defined(__LITTLE_ENDIAN__)
    return target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_PPC64 && !target->is_big_endian;
#elif defined(__linux__) && defined(__powerpc64__) && defined(__BIG_ENDIAN__)
    return target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_PPC64 && target->is_big_endian;
#elif defined(__FreeBSD__) && defined(__powerpc64__) && defined(__LITTLE_ENDIAN__)
    return target->os == PIR_OS_FREEBSD && target->arch == PIR_ARCH_PPC64 && !target->is_big_endian;
#elif defined(__FreeBSD__) && defined(__powerpc64__) && defined(__BIG_ENDIAN__)
    return target->os == PIR_OS_FREEBSD && target->arch == PIR_ARCH_PPC64 && target->is_big_endian;
#elif defined(__OpenBSD__) && defined(__powerpc64__) && defined(__LITTLE_ENDIAN__)
    return target->os == PIR_OS_OPENBSD && target->arch == PIR_ARCH_PPC64 && !target->is_big_endian;
#elif defined(__OpenBSD__) && defined(__powerpc64__) && defined(__BIG_ENDIAN__)
    return target->os == PIR_OS_OPENBSD && target->arch == PIR_ARCH_PPC64 && target->is_big_endian;
#elif defined(__linux__) && defined(__s390x__)
    return target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_S390X;
#elif defined(__linux__) && defined(__loongarch64)
    return target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_LOONGARCH64;
#elif defined(__FreeBSD__) && defined(__aarch64__)
    return target->os == PIR_OS_FREEBSD && target->arch == PIR_ARCH_ARM64;
#elif defined(__FreeBSD__) && defined(__x86_64__)
    return target->os == PIR_OS_FREEBSD && target->arch == PIR_ARCH_X86_64;
#elif defined(__OpenBSD__) && defined(__aarch64__)
    return target->os == PIR_OS_OPENBSD && target->arch == PIR_ARCH_ARM64;
#elif defined(__OpenBSD__) && defined(__x86_64__)
    return target->os == PIR_OS_OPENBSD && target->arch == PIR_ARCH_X86_64;
#elif defined(__NetBSD__) && defined(__aarch64__)
    return target->os == PIR_OS_NETBSD && target->arch == PIR_ARCH_ARM64;
#elif defined(__NetBSD__) && defined(__x86_64__)
    return target->os == PIR_OS_NETBSD && target->arch == PIR_ARCH_X86_64;
#elif defined(__DragonFly__) && defined(__x86_64__)
    return target->os == PIR_OS_DRAGONFLY && target->arch == PIR_ARCH_X86_64;
#else
    return false;
#endif
}

static bool assemble_to_obj(const char *asm_path, const char *obj_path,
                            const PirTargetSpec *target) {
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "pirc: fork failed while invoking assembler\n");
        return false;
    }
    if (pid == 0) {
#if defined(__APPLE__)
        if (target && target->os == PIR_OS_MACOS &&
            (target->arch == PIR_ARCH_X86_64 || target->arch == PIR_ARCH_ARM64)) {
            const char *extra[2] = { "-arch",
                                     (target->arch == PIR_ARCH_X86_64) ? "x86_64" : "arm64" };
            exec_asm_cc("cc", NULL, extra, 2u, asm_path, obj_path);
            _exit(127);
        }
#endif
        if (target && is_native_host_target(target)) {
            const char *native_extra[1] = { NULL };
            size_t n_native = 0u;
            if (target->arch == PIR_ARCH_S390X) {
                native_extra[0] = "-march=z13";
                n_native = 1u;
            } else if (target->arch == PIR_ARCH_LOONGARCH64) {
                native_extra[0] = "-mlsx";
                n_native = 1u;
            } else if (target->arch == PIR_ARCH_PPC64) {
                native_extra[0] = "-mcpu=pwr8";
                n_native = 1u;
            }
            exec_asm_cc("cc", NULL, n_native > 0u ? native_extra : NULL,
                        n_native, asm_path, obj_path);
            _exit(127);
        }
        if (target) {
            for (size_t i = 0u; i < sizeof(CROSS_ASM_TABLE) / sizeof(CROSS_ASM_TABLE[0]); ++i) {
                const CrossAsmDesc *d = &CROSS_ASM_TABLE[i];
                if (d->arch == target->arch) {
                    const char *cc = resolve_cross_cc(d->env_var, "clang");
                    exec_asm_cc(cc, d->fixed_triple ? d->fixed_triple : target->triple,
                                d->extra, 5u, asm_path, obj_path);
                    _exit(127);
                }
            }
            if (target->arch == PIR_ARCH_PPC64) {
                const char *cc = resolve_cross_cc("PIRC_PPC64_CC", "clang");
                const char *tr = target->is_big_endian
                                 ? (pir_os_is_bsd(target->os) ? target->triple : "powerpc64-unknown-freebsd")
                                 : (pir_os_is_bsd(target->os) ? target->triple : "powerpc64le-unknown-linux-gnu");
                const char *extra[1] = { "-mcpu=pwr8" };
                exec_asm_cc(cc, tr, extra, 1u, asm_path, obj_path);
                _exit(127);
            }
            if (target->arch == PIR_ARCH_THUMB1) {
                const char *cc = resolve_cross_cc("PIRC_THUMB1_CC", "clang");
                if (target->arm_isa == PIR_ARM_ISA_V8M_BASE) {
                    const char *extra[3] = { "-march=armv8-m.base", "-mthumb", "-mfloat-abi=soft" };
                    exec_asm_cc(cc, "thumbv8m.base-none-eabi", extra, 3u, asm_path, obj_path);
                } else {
                    const char *extra[3] = { "-mcpu=cortex-m0", "-mthumb", "-mfloat-abi=soft" };
                    exec_asm_cc(cc, "thumbv6m-none-eabi", extra, 3u, asm_path, obj_path);
                }
                _exit(127);
            }
            if (target->arch == PIR_ARCH_THUMB2) {
                const char *cc = resolve_cross_cc("PIRC_THUMB2_CC", "clang");
                if (target->arm_isa == PIR_ARM_ISA_V8M_MAIN) {
                    const char *extra_hf[3] = { "-march=armv8-m.main", "-mfpu=fpv5-d16", "-mfloat-abi=hard" };
                    const char *extra_sf[2] = { "-march=armv8-m.main", "-mfloat-abi=soft" };
                    exec_asm_cc(cc,
                                target->caps.has_hw_fp ? "thumbv8m.main-none-eabihf" : "thumbv8m.main-none-eabi",
                                target->caps.has_hw_fp ? extra_hf : extra_sf,
                                target->caps.has_hw_fp ? 3u : 2u, asm_path, obj_path);
                } else {
                    const char *extra_hf[3] = { "-mcpu=cortex-m7", "-mfpu=fpv5-d16", "-mfloat-abi=hard" };
                    const char *extra_sf[2] = { "-mcpu=cortex-m3", "-mfloat-abi=soft" };
                    exec_asm_cc(cc, target->triple,
                                target->caps.has_hw_fp ? extra_hf : extra_sf,
                                target->caps.has_hw_fp ? 3u : 2u, asm_path, obj_path);
                }
                _exit(127);
            }
            if (target->arch == PIR_ARCH_ARM32) {
                const char *cc = resolve_cross_cc("PIRC_ARM32_CC", "clang");
                if (target->arm_isa == PIR_ARM_ISA_V4T) {
                    const char *extra_sf[2] = { "-march=armv4t", "-mfloat-abi=soft" };
                    exec_asm_cc(cc, target->triple, extra_sf, 2u, asm_path, obj_path);
                } else if (target->arm_isa == PIR_ARM_ISA_V5TE) {
                    const char *extra_sf[2] = { "-march=armv5te", "-mfloat-abi=soft" };
                    exec_asm_cc(cc, target->triple, extra_sf, 2u, asm_path, obj_path);
                } else if (target->arm_isa == PIR_ARM_ISA_V6) {
                    const char *extra_bsd[2] = { "-march=armv6", "-mfpu=vfp" };
                    const char *extra_hf[3]  = { "-march=armv6", "-mfpu=vfp", "-mfloat-abi=hard" };
                    const char *extra_sf[2]  = { "-march=armv6", "-mfloat-abi=soft" };
                    if (target->caps.has_hw_fp) {
                        bool is_bsd = pir_os_is_bsd(target->os);
                        exec_asm_cc(cc, target->triple,
                                    is_bsd ? extra_bsd : extra_hf, is_bsd ? 2u : 3u,
                                    asm_path, obj_path);
                    } else {
                        exec_asm_cc(cc, target->triple, extra_sf, 2u, asm_path, obj_path);
                    }
                } else {
                    const char *extra_bsd[2] = { "-march=armv7-a", "-mfpu=vfpv3-d16" };
                    const char *extra_hf[3]  = { "-march=armv7-a", "-mfpu=vfpv3-d16", "-mfloat-abi=hard" };
                    const char *extra_sf[2]  = { "-march=armv7-a", "-mfloat-abi=soft" };
                    if (target->caps.has_hw_fp) {
                        bool is_bsd = pir_os_is_bsd(target->os);
                        exec_asm_cc(cc, target->triple,
                                    is_bsd ? extra_bsd : extra_hf, is_bsd ? 2u : 3u,
                                    asm_path, obj_path);
                    } else {
                        exec_asm_cc(cc, target->triple, extra_sf, 2u, asm_path, obj_path);
                    }
                }
                _exit(127);
            }
            if (target->arch == PIR_ARCH_M68K) {
                const char *m68k_as = getenv("PIRC_M68K_AS");
                if (!m68k_as || !m68k_as[0]) m68k_as = getenv("PIRC_M68K_CC");
                if (!m68k_as || !m68k_as[0]) m68k_as = "m68k-elf-as";
                execlp(m68k_as, m68k_as, "-m68040", "-o", obj_path, asm_path, (char *)NULL);
                _exit(127);
            }
            if (pir_os_is_coff(target->os) || pir_os_is_bsd(target->os) ||
                target->os == PIR_OS_BAREMETAL) {
                const char *cc = resolve_cross_cc(
                    pir_os_is_coff(target->os) ? "PIRC_WIN_CC" : "PIRC_BSD_CC", "clang");
                const char *asm_triple = target->triple;
                if (target->os == PIR_OS_UEFI) {
                    asm_triple = (target->arch == PIR_ARCH_ARM64)
                                 ? "aarch64-pc-windows-msvc"
                                 : "x86_64-pc-windows-msvc";
                }
                exec_asm_cc(cc, asm_triple, NULL, 0u, asm_path, obj_path);
                _exit(127);
            }
            if (target->triple) {
                const char *cc = "cc";
#if defined(__APPLE__)
                if (target->os != PIR_OS_MACOS) {
                    cc = resolve_cross_cc(NULL, "cc");
                }
#endif
                exec_asm_cc(cc, target->triple, NULL, 0u, asm_path, obj_path);
                _exit(127);
            }
        }
        exec_asm_cc("cc", NULL, NULL, 0u, asm_path, obj_path);
        _exit(127);
    }
    int status = 0;
    pid_t wr;
    do {
        wr = waitpid(pid, &status, 0);
    } while (wr < 0 && errno == EINTR);
    if (wr < 0) {
        return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static FILE *open_output_file(const char *output_path) {
    if (!output_path) return stdout;
    FILE *out = fopen(output_path, "wb");
    if (!out) {
        fprintf(stderr, "pirc: cannot open output '%s'\n", output_path);
    }
    return out;
}

static bool close_output_file(FILE *out, const char *output_path, bool ok) {
    if (ferror(out)) ok = false;
    if (output_path && fclose(out) != 0) ok = false;
    return ok;
}

static void dump_module_layout(const PirModule *mod, const PirTargetSpec *target) {
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        const PirAggDef *a = &mod->agg_types.data[i];
        if (!a->name) continue;
        PirTypeLayout ly = pir_type_layout(mod, target, pir_type_agg(i));
        printf("@%s size=%" PRIu64 " align=%u", a->name, ly.size, ly.align);
        if (a->kind == PIR_AGG_ARRAY) {
            printf(" stride=%" PRIu64 "\n", ly.stride);
        } else {
            printf(" offsets=");
            for (uint32_t f = 0u; f < a->field_count; ++f) {
                if (f > 0u) putchar(',');
                printf("%" PRIu64, pir_field_offset(mod, target, i, f));
            }
            putchar('\n');
        }
    }
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "link") == 0) {
        return pir_ld_main_argv(argc - 1, argv + 1);
    }

    bool do_version     = false;
    bool do_print_tinfo = false;
    bool do_list_tgts   = false;
    bool do_verify      = false;
    bool do_verify_only = false;
    bool want_hir       = false;
    bool want_lir       = false;
    bool do_print       = false;
    bool do_emit_lir    = false;
    bool do_dump_layout = false;
    bool do_interp      = false;
    bool do_emit_asm      = false;
    bool do_emit_obj      = false;
    bool force_direct_obj = false;
    bool use_external_as  = false;
    int  opt_level      = 0;
    PirVerifyMode mode  = PIR_VERIFY_HIR;
    const char *target_override = NULL;
    const char *caps_profile    = NULL;
    const char *unwind_model    = NULL;
    const char *output_path     = NULL;
    PIR_VEC(const char *) input_paths = {0};

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--version") == 0) {
            do_version = true;
        } else if (strcmp(arg, "--print-target-info") == 0) {
            do_print_tinfo = true;
        } else if (strcmp(arg, "--list-targets") == 0) {
            do_list_tgts = true;
        } else if (strcmp(arg, "-O0") == 0) {
            opt_level = 0;
        } else if (strcmp(arg, "-O1") == 0) {
            opt_level = 1;
        } else if (strcmp(arg, "-O2") == 0) {
            opt_level = 2;
        } else if (strcmp(arg, "-O3") == 0) {
            opt_level = 3;
        } else if (strcmp(arg, "-S") == 0 || strcmp(arg, "--emit-asm") == 0) {
            do_emit_asm = true;
            do_verify   = true;
            want_hir    = true;
        } else if (strcmp(arg, "-c") == 0) {
            do_emit_obj = true;
            do_verify   = true;
            want_hir    = true;
        } else if (strcmp(arg, "--direct-obj") == 0) {
            force_direct_obj = true;
        } else if (strcmp(arg, "--use-external-as") == 0) {
            use_external_as = true;
        } else if (strcmp(arg, "-o") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "pirc: '-o' requires an output file path\n");
                return 1;
            }
            output_path = argv[++i];
        } else if (strcmp(arg, "--verify-hir") == 0) {
            do_verify = true;
            want_hir  = true;
        } else if (strcmp(arg, "--verify-lir") == 0) {
            do_verify = true;
            want_lir  = true;
        } else if (strcmp(arg, "--verify-only") == 0) {
            do_verify      = true;
            do_verify_only = true;
        } else if (strcmp(arg, "--lir") == 0) {
            want_lir = true;
        } else if (strcmp(arg, "--print") == 0 || strcmp(arg, "--emit-hir") == 0) {
            do_print = true;
        } else if (strcmp(arg, "--emit-lir") == 0) {
            do_emit_lir = true;
            do_verify   = true;
            want_hir    = true;
        } else if (strcmp(arg, "--dump-layout") == 0) {
            do_dump_layout = true;
            do_verify      = true;
            want_hir       = true;
        } else if (strcmp(arg, "--interp") == 0) {
            do_interp = true;
            do_verify = true;
            want_hir  = true;
        } else if (strncmp(arg, "--target=", 9u) == 0) {
            if (arg[9] == '\0') {
                fprintf(stderr, "pirc: '--target=' requires a triple argument\n");
                return 1;
            }
            target_override = arg + 9;
        } else if (strcmp(arg, "--target") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "pirc: '--target' requires a triple argument\n");
                return 1;
            }
            target_override = argv[++i];
        } else if (strncmp(arg, "--caps=", 7u) == 0) {
            caps_profile = arg + 7;
        } else if (strcmp(arg, "--caps") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "pirc: '--caps' requires a profile argument\n");
                return 1;
            }
            caps_profile = argv[++i];
        } else if (strncmp(arg, "--unwind=", 9u) == 0) {
            unwind_model = arg + 9;
        } else if (strcmp(arg, "--unwind") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "pirc: '--unwind' requires a model argument (shadow_stack|table)\n");
                return 1;
            }
            unwind_model = argv[++i];
        } else if (arg[0] == '-') {
            fprintf(stderr, "pirc: unknown option '%s'\n", arg);
            print_usage();
            return 1;
        } else {
            PIR_VEC_PUSH(&input_paths, arg);
        }
    }

    if (do_version) {
        printf("pirc 1.2.0 (PIR Specification v1.0.0)\n");
        return 0;
    }

    if (do_list_tgts) {
        pir_target_list_all(stdout);
        return 0;
    }

    if (target_override && strcmp(target_override, "generic") != 0) {
        PirTargetSpec chk_spec;
        if (!pir_target_from_triple(target_override, &chk_spec)) {
            fprintf(stderr, "pirc: invalid or unsupported target triple '%s'\n", target_override);
            return 1;
        }
    }

    if (unwind_model) {
        if (strcmp(unwind_model, "shadow_stack") != 0 &&
            strcmp(unwind_model, "table") != 0) {
            fprintf(stderr, "pirc: unknown unwind model '%s' (expected shadow_stack or table)\n",
                    unwind_model);
            return 1;
        }
    }

    if (force_direct_obj && use_external_as) {
        fprintf(stderr, "pirc: conflicting options '--direct-obj' and '--use-external-as'\n");
        return 1;
    }

    if (do_print_tinfo) {
        const char *tstr = target_override ? target_override : host_default_triple();
        PirTargetSpec tspec;
        if (!pir_target_from_triple(tstr, &tspec)) {
            fprintf(stderr, "pirc: unsupported target triple '%s'\n", tstr);
            return 1;
        }
        if (caps_profile && !pir_target_apply_caps(&tspec, caps_profile)) {
            fprintf(stderr, "pirc: unknown caps profile '%s'\n", caps_profile);
            return 1;
        }
        pir_target_print_info(&tspec, stdout);
        return 0;
    }

    if (do_emit_asm && do_emit_obj) {
        fprintf(stderr, "pirc: conflicting options '-S' and '-c'\n");
        return 1;
    }
    int n_actions = (do_verify_only ? 1 : 0) + (do_print ? 1 : 0) +
                    (do_emit_lir ? 1 : 0) + (do_dump_layout ? 1 : 0) +
                    (do_interp ? 1 : 0) + (do_emit_asm ? 1 : 0) +
                    (do_emit_obj ? 1 : 0);
    if (n_actions > 1) {
        fprintf(stderr, "pirc: conflicting output/execution action flags\n");
        return 1;
    }
    if (do_emit_obj && !output_path) {
        fprintf(stderr, "pirc: '-c' requires '-o <out.o>'\n");
        return 1;
    }
    if (want_hir && want_lir) {
        fprintf(stderr, "pirc: conflicting HIR and LIR verification/lowering modes\n");
        return 1;
    }
    mode = want_lir ? PIR_VERIFY_LIR : PIR_VERIFY_HIR;

    if (input_paths.len == 0u) {
        PIR_VEC_FREE(&input_paths);
        print_usage();
        return 1;
    }

    const char *input_path = input_paths.data[0];
    size_t src_len = 0u;
    char *src = read_entire_file(input_path, &src_len);
    if (!src) {
        PIR_VEC_FREE(&input_paths);
        return 1;
    }

    PirModule mod;
    pir_module_init(&mod);
    PirDiag diag;
    pir_diag_init(&diag, input_path);

    int rc = 0;
    if (!pir_parse_module_with_target(src, src_len, input_path, target_override, &mod, &diag)) {
        rc = 1;
        goto cleanup;
    }

    /* Multi-TU PIR LTO merging: parse and merge TUs 1..N-1 into `mod`. */
    for (uint32_t tu = 1u; tu < input_paths.len; ++tu) {
        const char *tu_path = input_paths.data[tu];
        size_t tu_len = 0u;
        char *tu_src = read_entire_file(tu_path, &tu_len);
        if (!tu_src) {
            rc = 1;
            goto cleanup;
        }
        PirModule src_mod;
        pir_module_init(&src_mod);
        PirDiag tu_diag;
        pir_diag_init(&tu_diag, tu_path);
        bool ok_tu = pir_parse_module_with_target(tu_src, tu_len, tu_path, target_override,
                                                  &src_mod, &tu_diag);
        free(tu_src);
        if (ok_tu) {
            ok_tu = pir_module_merge(&mod, &src_mod, tu, &tu_diag);
        }
        pir_module_destroy(&src_mod);
        if (!ok_tu) {
            rc = 1;
            goto cleanup;
        }
    }

    PirTargetSpec tspec;
    const PirTargetSpec *target_ptr = NULL;
    const char *triple = mod.target_triple;
    if (triple && strcmp(triple, "generic") == 0) {
        triple = NULL;
    }
    if (!triple && (do_emit_lir || do_interp || do_emit_asm || do_emit_obj ||
                    do_dump_layout || want_lir)) {
        triple = host_default_triple();
    }
    if (triple && pir_target_from_triple(triple, &tspec)) {
        if (caps_profile && !pir_target_apply_caps(&tspec, caps_profile)) {
            fprintf(stderr, "pirc: unknown caps profile '%s'\n", caps_profile);
            rc = 1;
            goto cleanup;
        }
        if (unwind_model) {
            if (strcmp(unwind_model, "shadow_stack") == 0) {
                tspec.caps.unwind_model = PIR_UNWIND_SHADOW_STACK;
            } else {
                if (tspec.arch != PIR_ARCH_ARM64 && tspec.arch != PIR_ARCH_X86_64) {
                    fprintf(stderr, "pirc: '--unwind=table' is supported on aarch64 and x86_64 targets\n");
                    rc = 1;
                    goto cleanup;
                }
                tspec.caps.unwind_model = PIR_UNWIND_TABLE;
            }
        }
        target_ptr = &tspec;
    } else {
        if (triple && (target_override || do_print)) {
            fprintf(stderr, "pirc: invalid or unsupported target triple '%s'\n", triple);
            rc = 1;
            goto cleanup;
        }
        if (caps_profile) {
            PirTargetSpec dummy;
            memset(&dummy, 0, sizeof(dummy));
            if (!pir_target_apply_caps(&dummy, caps_profile)) {
                fprintf(stderr, "pirc: unknown caps profile '%s'\n", caps_profile);
                rc = 1;
                goto cleanup;
            }
        }
    }

    if (do_verify || !do_print) {
        if (!pir_verify_module(&mod, mode, target_ptr, &diag)) {
            rc = 1;
            goto cleanup;
        }
    }

    if (do_dump_layout) {
        if (!target_ptr) {
            rc = 1;
            goto cleanup;
        }
        dump_module_layout(&mod, target_ptr);
    }

    if (do_emit_lir || do_interp || do_emit_asm || do_emit_obj) {
        if (!target_ptr) { rc = 1; goto cleanup; }
        if (!mod.target_triple || strcmp(mod.target_triple, "generic") == 0) {
            mod.target_triple = pir_arena_strdup(&mod.arena, triple);
        }
        /* Merged HIR extern-global types were verified above; clear before LIR lowering. */
        for (uint32_t gi = 0u; gi < mod.globals.len; ++gi) {
            mod.globals.data[gi].has_extern_type = false;
        }
        bool defer_ovf = (opt_level > 0) &&
                         (!target_ptr->caps.has_ovf_ops || !target_ptr->caps.has_mul_wide);
        PirTargetSpec lower_tspec = *target_ptr;
        if (defer_ovf) {
            lower_tspec.caps.has_ovf_ops = true;
            pir_legalize_set_defer_ovf(true);
        }
        bool lowered_ok = pir_lower_module_ex(&mod, &lower_tspec, opt_level, &diag);
        if (defer_ovf) {
            pir_legalize_set_defer_ovf(false);
        }
        if (!lowered_ok) {
            rc = 1;
            goto cleanup;
        }
        if (opt_level > 0 && !pir_opt_module(&mod, target_ptr, opt_level, &diag)) {
            rc = 1;
            goto cleanup;
        }
    }

    if (do_print || do_emit_lir) {
        FILE *out = open_output_file(output_path);
        if (!out) {
            rc = 1;
            goto cleanup;
        }
        pir_print_module(&mod, out);
        if (!close_output_file(out, output_path, true)) {
            rc = 1;
            goto cleanup;
        }
    }

    if (do_emit_asm || do_emit_obj) {
        /* Prune dead internal functions only before native codegen at -O2 so
         * --emit-lir/--interp still retain internal helpers for inspection/tests. */
        if (opt_level >= 2) {
            pir_opt_prune_dead_internal_funcs(&mod);
        }
        /* Lower non-jump-table switches into coalesced ranges / 2-way BST for all targets. */
        pir_lower_non_jt_switches(&mod, target_ptr);
        /* Always split critical edges before register allocation (even at -O0). */
        for (uint32_t fi = 0u; fi < mod.funcs.len; ++fi) {
            if (mod.funcs.data[fi].is_defined) {
                pir_opt_edge_split(&mod, &mod.funcs.data[fi]);
            }
        }
#ifdef PIR_VERIFY_ALL
        if (!pir_verify_module(&mod, PIR_VERIFY_LIR, target_ptr, &diag)) {
            rc = 1;
            goto cleanup;
        }
#endif
        if (do_emit_obj) {
            if (!use_external_as && pir_backend_can_emit_obj_direct(&mod, target_ptr)) {
                if (!pir_backend_emit_obj(&mod, target_ptr, output_path, &diag)) {
                    rc = 1;
                    goto cleanup;
                }
            } else if (force_direct_obj) {
                fprintf(stderr, "pirc: direct object emission not supported for this module/target '%s'\n",
                        target_ptr->triple);
                rc = 1;
                goto cleanup;
            } else {
                const char *tmpdir = getenv("TMPDIR");
                if (!tmpdir || tmpdir[0] == '\0') tmpdir = "/tmp";
                size_t dlen = strlen(tmpdir);
                while (dlen > 1u && tmpdir[dlen - 1u] == '/') dlen--;
                const char *suffix = (dlen == 1u && tmpdir[0] == '/')
                                     ? "pirc_obj_XXXXXX"
                                     : "/pirc_obj_XXXXXX";
                size_t slen = strlen(suffix);
                char *tmp_asm = (char *)malloc(dlen + slen + 1u);
                if (!tmp_asm) {
                    fprintf(stderr, "pirc: out of memory allocating temporary assembly path\n");
                    rc = 1;
                    goto cleanup;
                }
                memcpy(tmp_asm, tmpdir, dlen);
                memcpy(tmp_asm + dlen, suffix, slen + 1u);
                int tmp_fd = mkstemp(tmp_asm);
                if (tmp_fd < 0) {
                    fprintf(stderr, "pirc: cannot create temporary assembly file in '%.*s'\n",
                            (int)dlen, tmpdir);
                    free(tmp_asm);
                    rc = 1;
                    goto cleanup;
                }
                FILE *af = fdopen(tmp_fd, "wb");
                if (!af) {
                    fprintf(stderr, "pirc: cannot open temporary assembly '%s'\n", tmp_asm);
                    close(tmp_fd);
                    remove(tmp_asm);
                    free(tmp_asm);
                    rc = 1;
                    goto cleanup;
                }
                bool ok = pir_backend_emit_asm(&mod, target_ptr, af, &diag);
                if (ferror(af)) ok = false;
                if (fclose(af) != 0) ok = false;
                if (!ok || !assemble_to_obj(tmp_asm, output_path, target_ptr)) {
                    rc = 1;
                }
                remove(tmp_asm);
                free(tmp_asm);
                if (rc != 0) goto cleanup;
            }
        } else {
            FILE *out = open_output_file(output_path);
            if (!out) {
                rc = 1;
                goto cleanup;
            }
            bool ok = pir_backend_emit_asm(&mod, target_ptr, out, &diag);
            if (!close_output_file(out, output_path, ok)) {
                rc = 1;
                goto cleanup;
            }
        }
    }

    if (do_interp) {
        int exit_code = 0;
        PirInterpStatus st = pir_interp_run(&mod, target_ptr, &exit_code);
        switch (st) {
            case PIR_INTERP_OK:   rc = exit_code; break;
            case PIR_INTERP_TRAP: rc = 132; break;
            case PIR_INTERP_UB:   rc = 134; break;
            case PIR_INTERP_ERR:  rc = 1;   break;
        }
    }

cleanup:
    pir_module_destroy(&mod);
    free(src);
    PIR_VEC_FREE(&input_paths);
    return rc;
}
