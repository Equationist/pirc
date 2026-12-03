/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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
    return "powerpc64le-unknown-linux-gnu";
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
            "Usage: pirc [options] <input.pir>\n"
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
            "  --caps=<profile>    Override backend caps (default|scalar|avx2|minimal)\n"
            "  --unwind=<model>    Select exception unwind model (shadow_stack|table)\n"
            "  -O0 | -O1 | -O2     Set LIR optimization level (default: -O0)\n");
}

static bool assemble_to_obj(const char *asm_path, const char *obj_path,
                            const PirTargetSpec *target) {
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "pirc: fork failed while invoking assembler\n");
        return false;
    }
    if (pid == 0) {
        if (target && target->os == PIR_OS_MACOS && target->arch == PIR_ARCH_X86_64) {
            execlp("cc", "cc", "-arch", "x86_64", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->os == PIR_OS_MACOS && target->arch == PIR_ARCH_ARM64) {
            execlp("cc", "cc", "-arch", "arm64", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_RV32) {
            const char *rv_cc = getenv("PIRC_RV32_CC");
            if (!rv_cc || !rv_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    rv_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    rv_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    rv_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(rv_cc, rv_cc, target_flag, "-march=rv32imafd", "-mabi=ilp32d",
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_RV64) {
            const char *rv_cc = getenv("PIRC_RV64_CC");
            if (!rv_cc || !rv_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    rv_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    rv_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    rv_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(rv_cc, rv_cc, target_flag, "-march=rv64imafd", "-mabi=lp64d",
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_PPC32) {
            const char *ppc_cc = getenv("PIRC_PPC32_CC");
            if (!ppc_cc || !ppc_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    ppc_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    ppc_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    ppc_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(ppc_cc, ppc_cc, target_flag,
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_PPC64) {
            const char *ppc_cc = getenv("PIRC_PPC64_CC");
            if (!ppc_cc || !ppc_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    ppc_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    ppc_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    ppc_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s",
                     pir_os_is_bsd(target->os)
                     ? target->triple : "powerpc64le-unknown-linux-gnu");
            execlp(ppc_cc, ppc_cc, target_flag, "-mcpu=pwr8",
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_AVR) {
            const char *avr_cc = getenv("PIRC_AVR_CC");
            if (!avr_cc || !avr_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    avr_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    avr_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    avr_cc = "clang";
            }
            execlp(avr_cc, avr_cc, "--target=avr", "-mmcu=atmega1280",
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_MSP430) {
            const char *msp_cc = getenv("PIRC_MSP430_CC");
            if (!msp_cc || !msp_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    msp_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    msp_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    msp_cc = "clang";
            }
            execlp(msp_cc, msp_cc, "--target=msp430-unknown-elf",
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_THUMB1) {
            const char *t1_cc = getenv("PIRC_THUMB1_CC");
            if (!t1_cc || !t1_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    t1_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    t1_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    t1_cc = "clang";
            }
            execlp(t1_cc, t1_cc, "--target=thumbv6m-none-eabi", "-mcpu=cortex-m0", "-mthumb",
                   "-mfloat-abi=soft", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_THUMB2) {
            const char *t2_cc = getenv("PIRC_THUMB2_CC");
            if (!t2_cc || !t2_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    t2_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    t2_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    t2_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            if (target->caps.has_hw_fp) {
                execlp(t2_cc, t2_cc, target_flag, "-mcpu=cortex-m7", "-mfpu=fpv5-d16",
                       "-mfloat-abi=hard", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
            } else {
                execlp(t2_cc, t2_cc, target_flag, "-mcpu=cortex-m3", "-mfloat-abi=soft",
                       "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
            }
        } else if (target && target->arch == PIR_ARCH_ARM32) {
            const char *arm_cc = getenv("PIRC_ARM32_CC");
            if (!arm_cc || !arm_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    arm_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    arm_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    arm_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            if (target->caps.has_hw_fp) {
                if (pir_os_is_bsd(target->os)) {
                    execlp(arm_cc, arm_cc, target_flag, "-march=armv7-a", "-mfpu=vfpv3-d16",
                           "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
                } else {
                    execlp(arm_cc, arm_cc, target_flag, "-march=armv7-a", "-mfpu=vfpv3-d16",
                           "-mfloat-abi=hard", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
                }
            } else {
                execlp(arm_cc, arm_cc, target_flag, "-march=armv7-a", "-mfloat-abi=soft",
                       "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
            }
        } else if (target && target->arch == PIR_ARCH_I386) {
            const char *i386_cc = getenv("PIRC_I386_CC");
            if (!i386_cc || !i386_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    i386_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    i386_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    i386_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(i386_cc, i386_cc, target_flag, "-march=pentium4",
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_M68K) {
            const char *m68k_as = getenv("PIRC_M68K_AS");
            if (m68k_as && m68k_as[0]) {
                execlp(m68k_as, m68k_as, "-m68040", "-o", obj_path, asm_path, (char *)NULL);
            } else {
                const char *m68k_cc = getenv("PIRC_M68K_CC");
                if (!m68k_cc || !m68k_cc[0]) m68k_cc = "m68k-elf-as";
                execlp(m68k_cc, m68k_cc, "-m68040", "-o", obj_path, asm_path, (char *)NULL);
            }
        } else if (target && (target->arch == PIR_ARCH_SPARC32 || target->arch == PIR_ARCH_SPARC64)) {
            const char *sp_cc = getenv(target->arch == PIR_ARCH_SPARC64 ? "PIRC_SPARC64_CC" : "PIRC_SPARC32_CC");
            if (!sp_cc || !sp_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    sp_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    sp_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    sp_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            const char *cpu_flag = (target->arch == PIR_ARCH_SPARC64) ? "-mcpu=v9" : "-mcpu=v8";
            execlp(sp_cc, sp_cc, target_flag, cpu_flag,
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_MIPS32) {
            const char *mips_cc = getenv("PIRC_MIPS32_CC");
            if (!mips_cc || !mips_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    mips_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    mips_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    mips_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(mips_cc, mips_cc, target_flag, "-mcpu=mips32r2", "-mabi=32",
                   "-mno-abicalls", "-fno-pic", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_MIPS64) {
            const char *mips_cc = getenv("PIRC_MIPS64_CC");
            if (!mips_cc || !mips_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    mips_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    mips_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    mips_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(mips_cc, mips_cc, target_flag, "-mcpu=mips64r2", "-mabi=64", "-mhard-float",
                   "-mno-abicalls", "-fno-pic", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_S390X) {
            const char *s390_cc = getenv("PIRC_S390X_CC");
            if (!s390_cc || !s390_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    s390_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    s390_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    s390_cc = "clang";
            }
            execlp(s390_cc, s390_cc, "--target=s390x-unknown-linux-gnu", "-march=z13",
                   "-fno-pic", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->arch == PIR_ARCH_LOONGARCH64) {
            const char *la_cc = getenv("PIRC_LOONGARCH64_CC");
            if (!la_cc || !la_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    la_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    la_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    la_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(la_cc, la_cc, target_flag, "-mabi=lp64d", "-fno-pic",
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
#if defined(__linux__) && defined(__aarch64__)
        } else if (target && target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_ARM64) {
            execlp("cc", "cc", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
#elif defined(__linux__) && defined(__x86_64__)
        } else if (target && target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_X86_64) {
            execlp("cc", "cc", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
#elif defined(__linux__) && defined(__riscv) && (__riscv_xlen == 64)
        } else if (target && target->os == PIR_OS_LINUX && target->arch == PIR_ARCH_RV64) {
            execlp("cc", "cc", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
        } else if (target && pir_os_is_bsd(target->os)) {
            execlp("cc", "cc", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
#endif
        } else if (target && (target->os == PIR_OS_WINDOWS || pir_os_is_bsd(target->os) ||
                              target->os == PIR_OS_BAREMETAL)) {
            const char *cross_cc = getenv(target->os == PIR_OS_WINDOWS ? "PIRC_WIN_CC" : "PIRC_BSD_CC");
            if (!cross_cc || !cross_cc[0]) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    cross_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    cross_cc = "/usr/local/opt/llvm/bin/clang";
                else
                    cross_cc = "clang";
            }
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(cross_cc, cross_cc, target_flag,
                   "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else if (target && target->triple) {
            const char *cross_cc = "cc";
#if defined(__APPLE__)
            if (target->os != PIR_OS_MACOS) {
                if (access("/opt/homebrew/opt/llvm/bin/clang", X_OK) == 0)
                    cross_cc = "/opt/homebrew/opt/llvm/bin/clang";
                else if (access("/usr/local/opt/llvm/bin/clang", X_OK) == 0)
                    cross_cc = "/usr/local/opt/llvm/bin/clang";
            }
#endif
            char target_flag[128];
            snprintf(target_flag, sizeof(target_flag), "--target=%s", target->triple);
            execlp(cross_cc, cross_cc, target_flag, "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        } else {
            execlp("cc", "cc", "-x", "assembler", "-c", asm_path, "-o", obj_path, (char *)NULL);
        }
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
    const char *input_path      = NULL;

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
            target_override = arg + 9;
        } else if (strcmp(arg, "--target") == 0) {
            if (i + 1 >= argc) {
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
            if (input_path) {
                fprintf(stderr, "pirc: multiple input files specified ('%s' and '%s')\n",
                        input_path, arg);
                return 1;
            }
            input_path = arg;
        }
    }

    if (do_version) {
        printf("pirc 1.0.0 (PIR Specification v1.0.0)\n");
        return 0;
    }

    if (do_list_tgts) {
        pir_target_list_all(stdout);
        return 0;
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

    if (!input_path) {
        print_usage();
        return 1;
    }

    size_t src_len = 0u;
    char *src = read_entire_file(input_path, &src_len);
    if (!src) {
        return 1;
    }

    PirModule mod;
    pir_module_init(&mod);
    PirDiag diag;
    pir_diag_init(&diag, input_path);

    int rc = 0;
    if (!pir_parse_module(src, src_len, input_path, &mod, &diag)) {
        rc = 1;
        goto cleanup;
    }

    PirTargetSpec tspec;
    const PirTargetSpec *target_ptr = NULL;
    if (target_override) {
        mod.target_triple = pir_arena_strdup(&mod.arena, target_override);
    }
    const char *triple = mod.target_triple;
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
            } else if (strcmp(unwind_model, "table") == 0) {
                if (tspec.arch != PIR_ARCH_ARM64 && tspec.arch != PIR_ARCH_X86_64) {
                    fprintf(stderr, "pirc: '--unwind=table' is supported on aarch64 and x86_64 targets\n");
                    rc = 1;
                    goto cleanup;
                }
                tspec.caps.unwind_model = PIR_UNWIND_TABLE;
            } else {
                fprintf(stderr, "pirc: unknown unwind model '%s' (expected shadow_stack or table)\n",
                        unwind_model);
                rc = 1;
                goto cleanup;
            }
        }
        /* ARM64 (NEON) supports up to 128-bit SIMD; x86-64 supports 128-bit (SSE2) or 256-bit (--caps=avx2). */
        if ((do_emit_asm || do_emit_obj) && tspec.arch != PIR_ARCH_X86_64 &&
            tspec.caps.max_simd_bits > 128u) {
            tspec.caps.max_simd_bits = 128u;
        }
        target_ptr = &tspec;
    } else {
        if (target_override || (do_print && triple)) {
            fprintf(stderr, "pirc: invalid or unsupported target triple '%s'\n",
                    triple ? triple : "(null)");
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
        if (!mod.target_triple) mod.target_triple = pir_arena_strdup(&mod.arena, triple);
        if (!pir_lower_module_ex(&mod, target_ptr, opt_level, &diag)) {
            rc = 1;
            goto cleanup;
        }
        if (opt_level > 0 && !pir_opt_module(&mod, target_ptr, opt_level, &diag)) {
            rc = 1;
            goto cleanup;
        }
    }

    if (do_print || do_emit_lir) {
        FILE *out = stdout;
        if (output_path) {
            out = fopen(output_path, "wb");
            if (!out) {
                fprintf(stderr, "pirc: cannot open output '%s'\n", output_path);
                rc = 1;
                goto cleanup;
            }
        }
        pir_print_module(&mod, out);
        bool ok = (ferror(out) == 0);
        if (output_path && fclose(out) != 0) ok = false;
        if (!ok) {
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
            if (!output_path) {
                fprintf(stderr, "pirc: '-c' requires '-o <out.o>'\n");
                rc = 1;
                goto cleanup;
            }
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
                char tmp_asm[] = "/tmp/pirc_obj_XXXXXX";
                int tmp_fd = mkstemp(tmp_asm);
                if (tmp_fd < 0) {
                    fprintf(stderr, "pirc: cannot create temporary assembly file\n");
                    rc = 1;
                    goto cleanup;
                }
                FILE *af = fdopen(tmp_fd, "wb");
                if (!af) {
                    fprintf(stderr, "pirc: cannot open temporary assembly '%s'\n", tmp_asm);
                    close(tmp_fd);
                    remove(tmp_asm);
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
                if (rc != 0) goto cleanup;
            }
        } else {
            FILE *out = stdout;
            if (output_path) {
                out = fopen(output_path, "wb");
                if (!out) {
                    fprintf(stderr, "pirc: cannot open output '%s'\n", output_path);
                    rc = 1;
                    goto cleanup;
                }
            }
            bool ok = pir_backend_emit_asm(&mod, target_ptr, out, &diag);
            if (ferror(out)) ok = false;
            if (output_path && fclose(out) != 0) ok = false;
            if (!ok) {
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
    return rc;
}
