/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "target/target.h"
#include "target/abi.h"
#include "lower/lower.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OS_BIT(o) (1u << (unsigned)(o))
#define OS_BARE   OS_BIT(PIR_OS_BAREMETAL)
#define OS_LIN    OS_BIT(PIR_OS_LINUX)
#define OS_MAC    OS_BIT(PIR_OS_MACOS)
#define OS_WIN    OS_BIT(PIR_OS_WINDOWS)
#define OS_UEFI   OS_BIT(PIR_OS_UEFI)
#define OS_FBSD   OS_BIT(PIR_OS_FREEBSD)
#define OS_OBSD   OS_BIT(PIR_OS_OPENBSD)
#define OS_NBSD   OS_BIT(PIR_OS_NETBSD)
#define OS_DFLY   OS_BIT(PIR_OS_DRAGONFLY)
#define OS_BSDS   (OS_FBSD | OS_OBSD | OS_NBSD)

typedef struct {
    PirArch  arch;
    uint32_t valid_os_mask;
    uint8_t  ptr_bytes;
    uint8_t  va_list_size;
    uint8_t  va_list_align;
    uint16_t max_simd_bits;
    uint8_t  max_int_bits;
    uint8_t  alloc_gpr;
    uint8_t  alloc_fpr;
    bool     is_big_endian;
    bool     allow_bare_shorthand;
    bool     has_mul_wide;
    bool     has_add_carry;
    bool     has_ovf_ops;
    bool     has_bitops;
    bool     has_switch;
    bool     has_hw_fp;
    bool     has_hw_div;
    const char *canon_arch;
    const char *rt_arch;
} PirArchDesc;

static const PirArchDesc ARCH_TABLE[] = {
    /* Tier-1 64-bit */
    { PIR_ARCH_X86_64, OS_LIN | OS_MAC | OS_WIN | OS_UEFI | OS_BSDS | OS_DFLY | OS_BARE,
      8u, 24u, 8u, 128u, 64u, 12u, 14u, false, false, true, true, true, true, true, true, true,
      "x86_64", "" },
    { PIR_ARCH_ARM64,  OS_LIN | OS_MAC | OS_WIN | OS_UEFI | OS_BSDS | OS_BARE,
      8u, 32u, 8u, 128u, 64u, 25u, 29u, false, false, true, true, true, true, true, true, true,
      "aarch64", "" },

    /* Unix / Workstation 64-bit */
    { PIR_ARCH_RV64,   OS_LIN | OS_BSDS | OS_BARE,
      8u, 8u, 8u, 0u, 64u, 23u, 29u, false, false, true, false, true, false, true, true, true,
      "riscv64", "runtime/pir_rt_rv64.c" },
    { PIR_ARCH_PPC64,  OS_LIN | OS_FBSD | OS_OBSD | OS_BARE,
      8u, 8u, 8u, 128u, 64u, 24u, 28u, false, true, true, false, false, true, true, true, true,
      "powerpc64le", "runtime/pir_rt_ppc64.c" },
    { PIR_ARCH_SPARC64, OS_LIN | OS_BSDS | OS_BARE,
      8u, 8u, 8u, 0u, 64u, 17u, 13u, true, true, false, false, false, false, true, true, true,
      "sparc64", "runtime/pir_rt_sparc64.c" },
    { PIR_ARCH_MIPS64, OS_LIN | OS_BSDS | OS_BARE,
      8u, 8u, 8u, 0u, 64u, 19u, 28u, true, true, true, false, false, true, true, true, true,
      "mips64", "runtime/pir_rt_mips64.c" },
    { PIR_ARCH_LOONGARCH64, OS_LIN | OS_OBSD | OS_BARE,
      8u, 8u, 8u, 128u, 64u, 21u, 25u, false, true, true, false, true, false, true, true, true,
      "loongarch64", "runtime/pir_rt_loongarch64.c" },
    { PIR_ARCH_S390X,  OS_LIN | OS_BARE,
      8u, 32u, 8u, 128u, 64u, 10u, 13u, true, true, true, false, false, true, true, true, true,
      "s390x", "runtime/pir_rt_s390x.c" },

    /* Unix / Embedded 32-bit */
    { PIR_ARCH_I386,   OS_LIN | OS_BSDS | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 4u, 5u, false, false, true, true, true, true, true, true, true,
      "i386", "runtime/pir_rt_i386.c" },
    { PIR_ARCH_ARM32,  OS_LIN | OS_BSDS | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 9u, 13u, false, false, true, false, false, true, true, true, true,
      "armv7", "runtime/pir_rt_arm32.c" },
    { PIR_ARCH_THUMB2, OS_LIN | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 10u, 13u, false, false, true, false, true, true, true, false, true,
      "thumbv7em", "runtime/pir_rt_thumb2.c" },
    { PIR_ARCH_RV32,   OS_LIN | OS_NBSD | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 23u, 29u, false, false, true, false, true, false, true, true, true,
      "riscv32", "runtime/pir_rt_rv32.c" },
    { PIR_ARCH_PPC32,  OS_LIN | OS_BSDS | OS_BARE,
      4u, 12u, 4u, 0u, 32u, 24u, 28u, true, false, true, false, false, true, true, true, true,
      "powerpc", "runtime/pir_rt_ppc32.c" },
    { PIR_ARCH_MIPS32, OS_LIN | OS_FBSD | OS_NBSD | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 19u, 13u, true, true, true, false, false, true, true, true, true,
      "mips", "runtime/pir_rt_mips32.c" },
    { PIR_ARCH_SPARC32, OS_LIN | OS_NBSD | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 17u, 13u, true, true, true, false, false, false, true, true, true,
      "sparc", "runtime/pir_rt_sparc32.c" },
    { PIR_ARCH_M68K,   OS_LIN | OS_NBSD | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 5u, 5u, true, true, true, false, false, false, true, true, true,
      "m68k", "runtime/pir_rt_m68k.pir" },
    { PIR_ARCH_XTENSA, OS_LIN | OS_BARE,
      4u, 4u, 4u, 0u, 32u, 9u, 0u, false, true, false, false, false, false, true, false, true,
      "xtensa", "runtime/pir_rt_xtensa.pir" },

    /* Bare-metal-only MCUs */
    { PIR_ARCH_RV32EC, OS_BARE,
      4u, 4u, 4u, 0u, 32u, 7u, 0u, false, true, false, false, false, false, true, false, false,
      "riscv32ec", "runtime/pir_rt_rv32ec.c" },
    { PIR_ARCH_THUMB1, OS_BARE,
      4u, 4u, 4u, 0u, 32u, 7u, 0u, false, true, false, false, true, false, true, false, false,
      "thumbv6m", "runtime/pir_rt_thumb1.c" },
    { PIR_ARCH_AVR,    OS_BARE,
      2u, 2u, 1u, 0u, 16u, 11u, 0u, false, true, true, false, false, false, true, false, false,
      "avr", "runtime/pir_rt_avr.c" },
    { PIR_ARCH_MSP430, OS_BARE,
      2u, 2u, 2u, 0u, 16u, 8u, 0u, false, true, false, false, false, false, true, false, false,
      "msp430", "runtime/pir_rt_msp430.c" },
    { PIR_ARCH_PIC18,  OS_BARE,
      2u, 2u, 2u, 0u, 16u, 8u, 0u, false, true, true, false, false, false, true, false, false,
      "pic18", "runtime/pir_rt_pic.pir" },
    { PIR_ARCH_PIC16,  OS_BARE,
      2u, 2u, 2u, 0u, 16u, 8u, 0u, false, true, false, false, false, false, true, false, false,
      "pic16", "runtime/pir_rt_pic.pir" },
    { PIR_ARCH_I8051,  OS_BARE,
      2u, 2u, 2u, 0u, 16u, 11u, 0u, false, true, true, false, false, false, true, false, false,
      "i8051", "runtime/pir_rt_i8051.pir" },
    { PIR_ARCH_Z80,    OS_BARE,
      2u, 2u, 2u, 0u, 16u, 10u, 0u, false, true, false, false, false, false, true, false, false,
      "z80", "runtime/pir_rt_z80.pir" },
    { PIR_ARCH_STM8,   OS_BARE,
      2u, 2u, 2u, 0u, 16u, 11u, 0u, true, true, true, false, false, false, true, false, true,
      "stm8", "runtime/pir_rt_stm8.pir" },
    { PIR_ARCH_MOS6502,  OS_BARE,
      2u, 2u, 2u, 0u, 16u, 11u, 0u, false, true, false, false, false, false, true, false, false,
      "mos6502", "runtime/pir_rt_mos65.pir" },
    { PIR_ARCH_MOS65C02, OS_BARE,
      2u, 2u, 2u, 0u, 16u, 11u, 0u, false, true, false, false, false, false, true, false, false,
      "mos65c02", "runtime/pir_rt_mos65.pir" },
    { PIR_ARCH_MOS65816, OS_BARE,
      2u, 2u, 2u, 0u, 16u, 11u, 0u, false, true, false, false, false, false, true, false, false,
      "mos65816", "runtime/pir_rt_mos65.pir" },
    { PIR_ARCH_I8086,    OS_BARE,
      2u, 2u, 2u, 0u, 16u, 4u, 0u, false, true, true, true, true, false, true, false, true,
      "i8086", "runtime/pir_rt_mcu16.pir" },
    { PIR_ARCH_PIC24,    OS_BARE,
      2u, 2u, 2u, 0u, 16u, 10u, 0u, false, true, true, false, false, true, true, false, true,
      "pic24", "runtime/pir_rt_mcu16.pir" },
};

static const PirArchDesc *find_arch_desc(PirArch arch) {
    for (size_t i = 0u; i < sizeof(ARCH_TABLE) / sizeof(ARCH_TABLE[0]); ++i) {
        if (ARCH_TABLE[i].arch == arch) return &ARCH_TABLE[i];
    }
    return NULL;
}

static bool has_versioned_prefix(const char *s, const char *prefix) {
    size_t n = strlen(prefix);
    if (strncmp(s, prefix, n) != 0) return false;
    if (s[n] == '\0') return true;
    /* Allow version suffixes like darwin24, freebsd14.1, netbsd10.0, openbsd7.6 */
    if (!isdigit((unsigned char)s[n])) return false;
    for (size_t i = n; s[i] != '\0'; ++i) {
        if (!isdigit((unsigned char)s[i]) && s[i] != '.') return false;
    }
    return true;
}

static bool match_arch_token(const char *tok, PirArch *arch_out, PirArmIsa *arm_isa_out,
                             PirRv32Isa *rv32_isa_out, int *endian_override) {
    *endian_override = 0;
    *arm_isa_out     = PIR_ARM_ISA_DEFAULT;
    *rv32_isa_out    = PIR_RV32_ISA_DEFAULT;
    if (strcmp(tok, "x86_64") == 0 || strcmp(tok, "amd64") == 0) {
        *arch_out = PIR_ARCH_X86_64; return true;
    }
    if (strcmp(tok, "aarch64") == 0 || strcmp(tok, "arm64") == 0) {
        *arch_out = PIR_ARCH_ARM64; return true;
    }
    if (strcmp(tok, "i386") == 0 || strcmp(tok, "i486") == 0 ||
        strcmp(tok, "i586") == 0 || strcmp(tok, "i686") == 0 ||
        strcmp(tok, "x86") == 0) {
        *arch_out = PIR_ARCH_I386; return true;
    }
    if (strcmp(tok, "riscv64") == 0) { *arch_out = PIR_ARCH_RV64; return true; }
    if (strcmp(tok, "riscv32ec") == 0 || strcmp(tok, "rv32ec") == 0 ||
        strcmp(tok, "riscv32e") == 0 || strcmp(tok, "rv32e") == 0) {
        *arch_out = PIR_ARCH_RV32EC; return true;
    }
    if (strcmp(tok, "riscv32imac") == 0 || strcmp(tok, "rv32imac") == 0) {
        *arch_out = PIR_ARCH_RV32; *rv32_isa_out = PIR_RV32_ISA_IMAC; return true;
    }
    if (strcmp(tok, "riscv32imafc") == 0 || strcmp(tok, "rv32imafc") == 0) {
        *arch_out = PIR_ARCH_RV32; *rv32_isa_out = PIR_RV32_ISA_IMAFC; return true;
    }
    if (strcmp(tok, "riscv32") == 0) { *arch_out = PIR_ARCH_RV32; return true; }
    if (strcmp(tok, "powerpc64le") == 0 || strcmp(tok, "ppc64le") == 0) {
        *arch_out = PIR_ARCH_PPC64; *endian_override = -1; return true;
    }
    if (strcmp(tok, "powerpc64") == 0 || strcmp(tok, "ppc64") == 0) {
        *arch_out = PIR_ARCH_PPC64; *endian_override = 1; return true;
    }
    if (strcmp(tok, "powerpc") == 0 || strcmp(tok, "ppc") == 0 || strcmp(tok, "ppc32") == 0) {
        *arch_out = PIR_ARCH_PPC32; return true;
    }
    if (strcmp(tok, "s390x") == 0) { *arch_out = PIR_ARCH_S390X; return true; }
    if (strcmp(tok, "loongarch64") == 0) { *arch_out = PIR_ARCH_LOONGARCH64; return true; }
    if (strcmp(tok, "sparc64") == 0 || strcmp(tok, "sparcv9") == 0) {
        *arch_out = PIR_ARCH_SPARC64; return true;
    }
    if (strcmp(tok, "sparc") == 0 || strcmp(tok, "sparcv8") == 0) {
        *arch_out = PIR_ARCH_SPARC32; return true;
    }
    if (strcmp(tok, "mips64") == 0) { *arch_out = PIR_ARCH_MIPS64; return true; }
    if (strcmp(tok, "mips64el") == 0) {
        *arch_out = PIR_ARCH_MIPS64; *endian_override = -1; return true;
    }
    if (strcmp(tok, "mips") == 0) { *arch_out = PIR_ARCH_MIPS32; return true; }
    if (strcmp(tok, "mipsel") == 0) {
        *arch_out = PIR_ARCH_MIPS32; *endian_override = -1; return true;
    }
    if (strcmp(tok, "m68k") == 0) { *arch_out = PIR_ARCH_M68K; return true; }
    if (strcmp(tok, "xtensa") == 0) { *arch_out = PIR_ARCH_XTENSA; return true; }
    if (strcmp(tok, "armv7") == 0 || strcmp(tok, "armv7a") == 0 || strcmp(tok, "arm") == 0) {
        *arch_out = PIR_ARCH_ARM32; *arm_isa_out = PIR_ARM_ISA_V7A; return true;
    }
    if (strcmp(tok, "armv6") == 0 || strcmp(tok, "armv6k") == 0 ||
        strcmp(tok, "armv6kz") == 0 || strcmp(tok, "armv6j") == 0) {
        *arch_out = PIR_ARCH_ARM32; *arm_isa_out = PIR_ARM_ISA_V6; return true;
    }
    if (strcmp(tok, "armv5te") == 0 || strcmp(tok, "armv5t") == 0) {
        *arch_out = PIR_ARCH_ARM32; *arm_isa_out = PIR_ARM_ISA_V5TE; return true;
    }
    if (strcmp(tok, "armv4t") == 0) {
        *arch_out = PIR_ARCH_ARM32; *arm_isa_out = PIR_ARM_ISA_V4T; return true;
    }
    if (strcmp(tok, "thumbv8m.main") == 0 || strcmp(tok, "armv8m.main") == 0) {
        *arch_out = PIR_ARCH_THUMB2; *arm_isa_out = PIR_ARM_ISA_V8M_MAIN; return true;
    }
    if (strcmp(tok, "thumbv7em") == 0 || strcmp(tok, "armv7em") == 0) {
        *arch_out = PIR_ARCH_THUMB2; *arm_isa_out = PIR_ARM_ISA_V7EM; return true;
    }
    if (strcmp(tok, "thumbv7m") == 0 || strcmp(tok, "thumbv7") == 0) {
        *arch_out = PIR_ARCH_THUMB2; *arm_isa_out = PIR_ARM_ISA_V7M; return true;
    }
    if (strcmp(tok, "thumbv8m.base") == 0 || strcmp(tok, "armv8m.base") == 0) {
        *arch_out = PIR_ARCH_THUMB1; *arm_isa_out = PIR_ARM_ISA_V8M_BASE; return true;
    }
    if (strcmp(tok, "thumbv6m") == 0 || strcmp(tok, "armv6m") == 0) {
        *arch_out = PIR_ARCH_THUMB1; *arm_isa_out = PIR_ARM_ISA_V6M; return true;
    }
    if (strcmp(tok, "avr") == 0) { *arch_out = PIR_ARCH_AVR; return true; }
    if (strcmp(tok, "msp430") == 0) { *arch_out = PIR_ARCH_MSP430; return true; }
    if (strcmp(tok, "pic18") == 0 || strcmp(tok, "pic18f") == 0) {
        *arch_out = PIR_ARCH_PIC18; return true;
    }
    if (strcmp(tok, "pic16") == 0 || strcmp(tok, "pic16f") == 0) {
        *arch_out = PIR_ARCH_PIC16; return true;
    }
    if (strcmp(tok, "i8051") == 0 || strcmp(tok, "mcs51") == 0 || strcmp(tok, "8051") == 0) {
        *arch_out = PIR_ARCH_I8051; return true;
    }
    if (strcmp(tok, "z80") == 0 || strcmp(tok, "zilog80") == 0 || strcmp(tok, "z80a") == 0) {
        *arch_out = PIR_ARCH_Z80; return true;
    }
    if (strcmp(tok, "stm8") == 0 || strcmp(tok, "stm8s") == 0 || strcmp(tok, "stm8l") == 0) {
        *arch_out = PIR_ARCH_STM8; return true;
    }
    if (strcmp(tok, "mos6502") == 0 || strcmp(tok, "6502") == 0 || strcmp(tok, "mos") == 0) {
        *arch_out = PIR_ARCH_MOS6502; return true;
    }
    if (strcmp(tok, "mos65c02") == 0 || strcmp(tok, "65c02") == 0 ||
        strcmp(tok, "w65c02") == 0 || strcmp(tok, "65c02s") == 0) {
        *arch_out = PIR_ARCH_MOS65C02; return true;
    }
    if (strcmp(tok, "mos65816") == 0 || strcmp(tok, "65816") == 0 ||
        strcmp(tok, "w65816") == 0 || strcmp(tok, "65c816") == 0) {
        *arch_out = PIR_ARCH_MOS65816; return true;
    }
    if (strcmp(tok, "i8086") == 0 || strcmp(tok, "8086") == 0 ||
        strcmp(tok, "ia16") == 0 || strcmp(tok, "i8088") == 0 || strcmp(tok, "8088") == 0) {
        *arch_out = PIR_ARCH_I8086; return true;
    }
    if (strcmp(tok, "pic24") == 0 || strcmp(tok, "pic24f") == 0 ||
        strcmp(tok, "pic24h") == 0 || strcmp(tok, "pic24e") == 0 ||
        strcmp(tok, "pic24ep") == 0 || strcmp(tok, "dspic") == 0 ||
        strcmp(tok, "dspic30") == 0 || strcmp(tok, "dspic30f") == 0 ||
        strcmp(tok, "dspic33") == 0 || strcmp(tok, "dspic33f") == 0 ||
        strcmp(tok, "dspic33e") == 0 || strcmp(tok, "pic30") == 0) {
        *arch_out = PIR_ARCH_PIC24; return true;
    }
    return false;
}

static bool match_hosted_os_token(const char *tok, PirOs *os_out) {
    if (strcmp(tok, "linux") == 0)                { *os_out = PIR_OS_LINUX; return true; }
    if (has_versioned_prefix(tok, "darwin") ||
        has_versioned_prefix(tok, "macos"))       { *os_out = PIR_OS_MACOS; return true; }
    if (strcmp(tok, "windows") == 0 ||
        strcmp(tok, "mingw32") == 0 ||
        strcmp(tok, "mingw64") == 0)              { *os_out = PIR_OS_WINDOWS; return true; }
    if (strcmp(tok, "uefi") == 0 ||
        strcmp(tok, "efi") == 0)                  { *os_out = PIR_OS_UEFI; return true; }
    if (has_versioned_prefix(tok, "freebsd"))     { *os_out = PIR_OS_FREEBSD; return true; }
    if (has_versioned_prefix(tok, "openbsd"))     { *os_out = PIR_OS_OPENBSD; return true; }
    if (has_versioned_prefix(tok, "netbsd"))      { *os_out = PIR_OS_NETBSD; return true; }
    if (has_versioned_prefix(tok, "dragonfly"))   { *os_out = PIR_OS_DRAGONFLY; return true; }
    return false;
}

static bool is_baremetal_token(const char *tok) {
    return strcmp(tok, "elf") == 0 ||
           strcmp(tok, "eabi") == 0 ||
           strcmp(tok, "eabihf") == 0 ||
           strcmp(tok, "freestanding") == 0 ||
           strcmp(tok, "none") == 0 ||
           strcmp(tok, "unknown") == 0;
}

static bool is_valid_env_for_os(PirOs os, const char *env) {
    if (os == PIR_OS_LINUX) {
        return strcmp(env, "gnu") == 0 || strcmp(env, "musl") == 0 ||
               strcmp(env, "gnueabi") == 0 || strcmp(env, "gnueabihf") == 0 ||
               strcmp(env, "musleabi") == 0 || strcmp(env, "musleabihf") == 0 ||
               strcmp(env, "gnuabi64") == 0 || strcmp(env, "muslabi64") == 0 ||
               strcmp(env, "android") == 0 || strcmp(env, "none") == 0;
    }
    if (os == PIR_OS_WINDOWS) {
        return strcmp(env, "msvc") == 0 || strcmp(env, "gnu") == 0 ||
               strcmp(env, "mingw32") == 0;
    }
    if (pir_os_is_bsd(os)) {
        return strcmp(env, "eabihf") == 0 || strcmp(env, "eabi") == 0 ||
               strcmp(env, "elf") == 0 || strcmp(env, "gnu") == 0;
    }
    if (os == PIR_OS_BAREMETAL) {
        return strcmp(env, "elf") == 0 || strcmp(env, "eabi") == 0 ||
               strcmp(env, "eabihf") == 0 || strcmp(env, "unknown") == 0 ||
               strcmp(env, "none") == 0;
    }
    return false;
}

static void populate_target_abi_flags(PirTargetSpec *out) {
    /* Multi-value return register count for native LIR cc "internal" returns.
     * Note: other backends remain at 1u until their isel handles arbitrary mixed
     * GP/FP/vec multi-returns cleanly (e.g. i386 only lowers GP pairs, mips64 lacks
     * vector multi-ret in isel_call, sparc64 packs C struct layout offsets, ppc64
     * overlaps FP/VSX return regs and omits MI_PPC_RET uses). */
    if (out->arch == PIR_ARCH_ARM64) {
        out->caps.max_ret_regs = 4u;
    } else if (out->arch == PIR_ARCH_X86_64 ||
               out->arch == PIR_ARCH_RV64 ||
               out->arch == PIR_ARCH_LOONGARCH64 ||
               out->arch == PIR_ARCH_RV32 ||
               out->arch == PIR_ARCH_RV32EC ||
               out->arch == PIR_ARCH_ARM32 ||
               out->arch == PIR_ARCH_THUMB1 ||
               out->arch == PIR_ARCH_THUMB2 ||
               out->arch == PIR_ARCH_I8086) {
        out->caps.max_ret_regs = 2u;
    } else {
        out->caps.max_ret_regs = 1u;
    }
    out->caps.has_trap_if       = (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64);
    out->caps.has_trap_arith    = true;
    out->caps.has_tailcall      = (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64);
    out->caps.has_hw_fabs_fsqrt = out->caps.has_hw_fp &&
                                  (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64 ||
                                   out->arch == PIR_ARCH_I386  || out->arch == PIR_ARCH_PPC64 ||
                                   out->arch == PIR_ARCH_RV64  || out->arch == PIR_ARCH_LOONGARCH64 ||
                                   out->arch == PIR_ARCH_RV32  ||
                                   out->arch == PIR_ARCH_MIPS64 || out->arch == PIR_ARCH_MIPS32 ||
                                   out->arch == PIR_ARCH_S390X || out->arch == PIR_ARCH_SPARC64 ||
                                   out->arch == PIR_ARCH_SPARC32 || out->arch == PIR_ARCH_M68K ||
                                   out->arch == PIR_ARCH_THUMB2 || out->arch == PIR_ARCH_ARM32);
    out->caps.has_hw_fma        = (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_RV64 ||
                                   out->arch == PIR_ARCH_PPC64 || out->arch == PIR_ARCH_PPC32 ||
                                   out->arch == PIR_ARCH_S390X ||
                                   (out->arch == PIR_ARCH_RV32 && out->caps.has_hw_fp) ||
                                   (out->arch == PIR_ARCH_THUMB2 && out->caps.has_hw_fp));
    out->caps.has_hw_vec_fma    = ((out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_PPC64 ||
                                    out->arch == PIR_ARCH_S390X) && out->caps.max_simd_bits > 0u);
    out->caps.has_hw_round_fp   = (out->arch == PIR_ARCH_ARM64);
    out->caps.has_hw_fmin_fmax  = (out->arch == PIR_ARCH_ARM64);
    out->caps.has_hw_rot        = (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64 ||
                                   out->arch == PIR_ARCH_LOONGARCH64 || out->arch == PIR_ARCH_S390X ||
                                   out->arch == PIR_ARCH_PPC64 || out->arch == PIR_ARCH_PPC32 ||
                                   out->arch == PIR_ARCH_MIPS64 || out->arch == PIR_ARCH_MIPS32 ||
                                   out->arch == PIR_ARCH_I386  || out->arch == PIR_ARCH_ARM32  ||
                                   out->arch == PIR_ARCH_THUMB2 || out->arch == PIR_ARCH_THUMB1 ||
                                   out->arch == PIR_ARCH_M68K  ||
                                   out->arch == PIR_ARCH_I8086 || out->arch == PIR_ARCH_PIC24);
    out->caps.has_hw_bitrev     = (out->arch == PIR_ARCH_ARM64);
    out->abi_supports_byval_size =
        (out->arch == PIR_ARCH_I386 || pir_arch_is_mcu16(out->arch) ||
         out->arch == PIR_ARCH_M68K || out->arch == PIR_ARCH_MIPS32 ||
         out->arch == PIR_ARCH_MIPS64 || out->arch == PIR_ARCH_PPC64 ||
         (out->arch == PIR_ARCH_X86_64 && !pir_os_is_win_abi(out->os)));
    out->abi_supports_sret_x8 =
        (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_SPARC32);
    out->abi_supports_sret_rax =
        (out->arch == PIR_ARCH_X86_64 || out->arch == PIR_ARCH_I386 ||
         out->arch == PIR_ARCH_MIPS32 || out->arch == PIR_ARCH_MIPS64);
    switch (out->arch) {
        case PIR_ARCH_PPC64:
        case PIR_ARCH_SPARC64:
            out->abi_max_multi_ret_regs = 8u;
            break;
        case PIR_ARCH_ARM64:
        case PIR_ARCH_ARM32:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1:
        case PIR_ARCH_XTENSA:
        case PIR_ARCH_AVR:
        case PIR_ARCH_MSP430:
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_I8051:
        case PIR_ARCH_Z80:
        case PIR_ARCH_STM8:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_PIC24:
            out->abi_max_multi_ret_regs = 4u;
            break;
        case PIR_ARCH_X86_64:
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64:
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_MIPS64:
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_M68K:
        case PIR_ARCH_I386:
        case PIR_ARCH_I8086:
            out->abi_max_multi_ret_regs = 2u;
            break;
        case PIR_ARCH_S390X:
        case PIR_ARCH_UNKNOWN:
            out->abi_max_multi_ret_regs = 1u;
            break;
    }
    out->readonly_addrspace              = (out->arch == PIR_ARCH_AVR) ? 1u : 0u;
    out->forbids_func_reloc_offset       = (out->arch == PIR_ARCH_AVR);
}

static bool target_has_hw_vec_fabs(PirArch arch, uint16_t max_simd_bits) {
    if (max_simd_bits < 128u) return false;
    return arch == PIR_ARCH_ARM64 || arch == PIR_ARCH_X86_64 ||
           arch == PIR_ARCH_PPC64 || arch == PIR_ARCH_S390X ||
           arch == PIR_ARCH_MIPS64 || arch == PIR_ARCH_RV64 ||
           arch == PIR_ARCH_LOONGARCH64;
}

static uint8_t target_addr_hoist_limit(PirArch arch, uint8_t alloc_gpr) {
    /* RISC targets with multi-instruction symbol materialization (auipc+addi,
     * pcalau12i+addi, lis+ori/addis+addi, sethi+or, lui+addiu, movw+movt, literal pool)
     * benefit from hoisting PIR_OP_ADDR across calls when loop GP pressure leaves headroom. */
    switch (arch) {
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_PPC64:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_SPARC64:
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_MIPS64:
        case PIR_ARCH_ARM32:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1: {
            if (alloc_gpr <= 3u) return 0u;
            uint8_t lim = (uint8_t)(alloc_gpr - 3u);
            return (lim > 10u) ? 10u : lim;
        }
        case PIR_ARCH_X86_64:
        case PIR_ARCH_ARM64:
        case PIR_ARCH_S390X:
        case PIR_ARCH_I386:
        case PIR_ARCH_M68K:
        case PIR_ARCH_XTENSA:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_AVR:
        case PIR_ARCH_MSP430:
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_I8051:
        case PIR_ARCH_Z80:
        case PIR_ARCH_STM8:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_I8086:
        case PIR_ARCH_PIC24:
        case PIR_ARCH_UNKNOWN:
            return 0u;
    }
    return 0u;
}

static bool target_has_hw_vec_i64_mul(PirArch arch, uint16_t max_simd_bits) {
    if (max_simd_bits < 128u) return false;
    /* Only targets with a native 64-bit integer SIMD multiply instruction:
     * x86-64 AVX-512 (vpmullq), RV64 RVV (vmul.vv SEW=64), LoongArch64 LSX (vmul.d),
     * MIPS64 MSA (mulv.d). ARM64 NEON, PPC64 VSX (POWER8), and S390X VX (z13)
     * lack native 64-bit integer vector multiply and scalarize/emulate it. */
    return (arch == PIR_ARCH_X86_64 && max_simd_bits >= 512u) ||
           arch == PIR_ARCH_RV64 ||
           arch == PIR_ARCH_LOONGARCH64 ||
           arch == PIR_ARCH_MIPS64;
}

static bool pir_target_from_triple_inner(const char *triple, PirTargetSpec *out) {
    if (!triple || !triple[0] || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->triple = triple;

    /* Special multi-segment shorthand */
    PirArch arch = PIR_ARCH_UNKNOWN;
    PirArmIsa arm_isa = PIR_ARM_ISA_DEFAULT;
    PirRv32Isa rv32_isa = PIR_RV32_ISA_DEFAULT;
    int endian_override = 0;
    PirOs os = PIR_OS_UNKNOWN;
    const char *env_tok = NULL;
    bool has_eabihf = false;
    bool has_soft_eabi = false;

    if (strcmp(triple, "cortex-m0") == 0) {
        arch    = PIR_ARCH_THUMB1;
        arm_isa = PIR_ARM_ISA_V6M;
        os      = PIR_OS_BAREMETAL;
    } else {
        /* Split triple on '-' into up to 4 segments */
        char buf[128];
        size_t tlen = strlen(triple);
        if (tlen >= sizeof(buf)) return false;
        memcpy(buf, triple, tlen + 1u);

        char *segs[5];
        int nsegs = 0;
        char *p = buf;
        while (nsegs < 5) {
            segs[nsegs++] = p;
            char *dash = strchr(p, '-');
            if (!dash) break;
            *dash = '\0';
            p = dash + 1;
        }
        if (nsegs > 4) return false;
        for (int i = 0; i < nsegs; ++i) {
            if (segs[i][0] == '\0') return false;
        }

        if (!match_arch_token(segs[0], &arch, &arm_isa, &rv32_isa, &endian_override)) {
            return false;
        }

        const PirArchDesc *desc_chk = find_arch_desc(arch);
        if (!desc_chk) return false;

        if (nsegs == 1) {
            if (!desc_chk->allow_bare_shorthand && rv32_isa == PIR_RV32_ISA_DEFAULT) return false;
            os = PIR_OS_BAREMETAL;
        } else {
            /* Locate hosted OS token in segs[1] or segs[2] */
            int os_idx = -1;
            if (match_hosted_os_token(segs[1], &os)) {
                os_idx = 1;
            } else if (nsegs >= 3 && match_hosted_os_token(segs[2], &os)) {
                os_idx = 2;
            } else if (nsegs == 2 && is_baremetal_token(segs[1])) {
                os = PIR_OS_BAREMETAL;
                os_idx = 1;
            } else if (nsegs == 3 && is_baremetal_token(segs[2])) {
                os = PIR_OS_BAREMETAL;
                os_idx = 2;
            } else if (nsegs == 4 && strcmp(segs[2], "none") == 0 && is_baremetal_token(segs[3])) {
                os = PIR_OS_BAREMETAL;
                os_idx = 2;
            } else {
                return false;
            }

            if (os_idx + 1 < nsegs) {
                if (os_idx + 2 < nsegs) return false;
                env_tok = segs[os_idx + 1];
                if (!is_valid_env_for_os(os, env_tok)) return false;
            }
            if (os == PIR_OS_BAREMETAL && strcmp(segs[os_idx], "eabihf") == 0) {
                has_eabihf = true;
            }
            if (env_tok && strstr(env_tok, "eabihf") != NULL) {
                has_eabihf = true;
            }
            if (env_tok && strcmp(env_tok, "eabi") == 0) {
                has_soft_eabi = true;
            }
            /* Reject baremetal "unknown-unknown" */
            if (os == PIR_OS_BAREMETAL &&
                strcmp(segs[os_idx], "unknown") == 0 &&
                (!env_tok || strcmp(env_tok, "unknown") == 0)) {
                return false;
            }
        }
    }

    const PirArchDesc *desc = find_arch_desc(arch);
    if (!desc) return false;
    uint32_t valid_os_mask = desc->valid_os_mask;
    if (arm_isa == PIR_ARM_ISA_V8M_MAIN || arm_isa == PIR_ARM_ISA_V8M_BASE ||
        rv32_isa == PIR_RV32_ISA_IMAC || rv32_isa == PIR_RV32_ISA_IMAFC) {
        valid_os_mask = OS_BARE;
    } else if (arm_isa == PIR_ARM_ISA_V5TE || arm_isa == PIR_ARM_ISA_V4T) {
        valid_os_mask = OS_LIN | OS_BARE;
    }
    if ((valid_os_mask & OS_BIT(os)) == 0u) return false;

    out->arch               = desc->arch;
    out->arm_isa            = arm_isa;
    out->rv32_isa           = rv32_isa;
    out->os                 = os;
    out->ptr_bytes          = desc->ptr_bytes;
    out->is_big_endian      = (endian_override > 0) ? true
                            : (endian_override < 0) ? false
                                                    : desc->is_big_endian;
    out->va_list_size       = desc->va_list_size;
    out->va_list_align      = desc->va_list_align;
    out->caps.max_simd_bits = desc->max_simd_bits;
    out->caps.max_int_bits  = desc->max_int_bits;
    out->caps.has_mul_wide  = desc->has_mul_wide;
    out->caps.has_add_carry = desc->has_add_carry;
    out->caps.has_ovf_ops   = desc->has_ovf_ops;
    out->caps.has_bitops    = desc->has_bitops;
    out->caps.has_switch    = desc->has_switch;
    out->caps.has_hw_fp     = desc->has_hw_fp;
    out->caps.has_hw_f64    = desc->has_hw_fp;
    out->caps.has_rvc       = (arch == PIR_ARCH_RV32EC);
    out->caps.has_hw_div    = desc->has_hw_div;

    /* Per-OS / per-ABI / per-ARM-ISA adjustments */
    if (arch == PIR_ARCH_X86_64 && pir_os_is_win_abi(os)) {
        out->va_list_size = 8u;
    } else if (arch == PIR_ARCH_ARM64 && (os == PIR_OS_MACOS || pir_os_is_win_abi(os))) {
        out->va_list_size = 8u;
    } else if (arch == PIR_ARCH_ARM32) {
        if (arm_isa == PIR_ARM_ISA_V4T || arm_isa == PIR_ARM_ISA_V5TE) {
            if (has_eabihf) return false;
            out->caps.has_hw_fp    = false;
            out->caps.has_hw_div   = false;
            out->caps.has_mul_wide = true;
            out->caps.has_bitops   = false;
        } else if (arm_isa == PIR_ARM_ISA_V6) {
            out->caps.has_hw_fp    = has_eabihf || (pir_os_is_bsd(os) && !has_soft_eabi);
            out->caps.has_hw_div   = false;
            out->caps.has_mul_wide = true;
            out->caps.has_bitops   = true;
        } else {
            out->caps.has_hw_fp = has_eabihf || (pir_os_is_bsd(os) && !has_soft_eabi);
        }
    } else if (arch == PIR_ARCH_THUMB2) {
        out->caps.has_hw_fp = has_eabihf;
        if (arm_isa == PIR_ARM_ISA_V8M_MAIN) {
            out->caps.has_hw_div   = true;
            out->caps.has_mul_wide = true;
            out->caps.has_bitops   = true;
        }
    } else if (arch == PIR_ARCH_THUMB1) {
        if (arm_isa == PIR_ARM_ISA_V8M_BASE) {
            if (has_eabihf) return false;
            out->caps.has_hw_fp    = false;
            out->caps.has_hw_f64   = false;
            out->caps.has_hw_div   = true;
            out->caps.has_mul_wide = false;
            out->caps.has_bitops   = false;
        }
    } else if (arch == PIR_ARCH_RV32) {
        if (rv32_isa == PIR_RV32_ISA_IMAC) {
            out->caps.has_hw_fp  = false;
            out->caps.has_hw_f64 = false;
            out->caps.has_rvc    = true;
        } else if (rv32_isa == PIR_RV32_ISA_IMAFC) {
            out->caps.has_hw_fp  = true;
            out->caps.has_hw_f64 = false;
            out->caps.has_rvc    = true;
        }
    }
    if (arch != PIR_ARCH_RV32 || rv32_isa != PIR_RV32_ISA_IMAFC) {
        out->caps.has_hw_f64 = out->caps.has_hw_fp;
    }

    out->caps.alloc_gpr = desc->alloc_gpr;
    out->caps.alloc_fpr = !out->caps.has_hw_fp ? 0u
                        : (arch == PIR_ARCH_THUMB2 ? 28u : desc->alloc_fpr);
    out->caps.has_fast_unaligned = (arch == PIR_ARCH_ARM64 || arch == PIR_ARCH_X86_64 ||
                                    (arch == PIR_ARCH_PPC64 && !out->is_big_endian) ||
                                    arch == PIR_ARCH_S390X || arch == PIR_ARCH_I386 ||
                                    ((arch == PIR_ARCH_ARM32 || arch == PIR_ARCH_THUMB2) &&
                                     pir_arm_has_unaligned(out)));
    out->caps.has_hw_popcnt64    = ((arch == PIR_ARCH_ARM64 || arch == PIR_ARCH_PPC64 ||
                                     arch == PIR_ARCH_S390X) && out->caps.has_bitops);
    out->caps.prefer_sext_i32    = (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64 ||
                                    arch == PIR_ARCH_MIPS64);
    out->caps.prefer_signed_i32_cmp = (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_LOONGARCH64 ||
                                       arch == PIR_ARCH_MIPS64 || arch == PIR_ARCH_SPARC64 ||
                                       arch == PIR_ARCH_PPC64 || arch == PIR_ARCH_S390X);
    out->caps.has_hw_vec_fabs       = target_has_hw_vec_fabs(arch, out->caps.max_simd_bits);
    out->caps.has_hw_vec_f32        = (out->caps.max_simd_bits >= 128u && arch != PIR_ARCH_S390X);
    out->caps.has_hw_vec_i64_mul    = target_has_hw_vec_i64_mul(arch, out->caps.max_simd_bits);
    out->caps.addr_hoist_limit      = target_addr_hoist_limit(arch, out->caps.alloc_gpr);

    return true;
}

const char *pir_arch_name(PirArch arch, bool is_big_endian, bool is_hf) {
    if (arch == PIR_ARCH_PPC64  && is_big_endian)  return "powerpc64";
    if (arch == PIR_ARCH_MIPS64 && !is_big_endian) return "mips64el";
    if (arch == PIR_ARCH_MIPS32 && !is_big_endian) return "mipsel";
    if (arch == PIR_ARCH_THUMB2 && !is_hf)         return "thumbv7m";
    const PirArchDesc *d = find_arch_desc(arch);
    return d ? d->canon_arch : "unknown";
}

static const char *pir_spec_arch_name(const PirTargetSpec *spec) {
    if (!spec) return "unknown";
    if (spec->arch == PIR_ARCH_RV32) {
        if (spec->rv32_isa == PIR_RV32_ISA_IMAC)  return "riscv32imac";
        if (spec->rv32_isa == PIR_RV32_ISA_IMAFC) return "riscv32imafc";
    }
    switch (spec->arm_isa) {
        case PIR_ARM_ISA_V4T:      return "armv4t";
        case PIR_ARM_ISA_V5TE:     return "armv5te";
        case PIR_ARM_ISA_V6:       return "armv6";
        case PIR_ARM_ISA_V7A:      return "armv7";
        case PIR_ARM_ISA_V6M:      return "thumbv6m";
        case PIR_ARM_ISA_V8M_BASE: return "thumbv8m.base";
        case PIR_ARM_ISA_V8M_MAIN: return "thumbv8m.main";
        case PIR_ARM_ISA_V7M:
        case PIR_ARM_ISA_V7EM:
        case PIR_ARM_ISA_DEFAULT:
            break;
    }
    return pir_arch_name(spec->arch, spec->is_big_endian, spec->caps.has_hw_fp);
}

const char *pir_os_name(PirOs os) {
    switch (os) {
    case PIR_OS_LINUX:     return "linux";
    case PIR_OS_MACOS:     return "macos";
    case PIR_OS_WINDOWS:   return "windows";
    case PIR_OS_FREEBSD:   return "freebsd";
    case PIR_OS_OPENBSD:   return "openbsd";
    case PIR_OS_NETBSD:    return "netbsd";
    case PIR_OS_DRAGONFLY: return "dragonfly";
    case PIR_OS_BAREMETAL: return "baremetal";
    case PIR_OS_UEFI:      return "uefi";
    case PIR_OS_UNKNOWN:   return "unknown";
    }
    return "unknown";
}

const char *pir_target_obj_format_name(const PirTargetSpec *spec) {
    if (!spec) return "elf";
    if (spec->os == PIR_OS_MACOS)     return "macho";
    if (pir_os_is_coff(spec->os))     return "coff";
    return "elf";
}

const char *pir_target_pal_name(const PirTargetSpec *spec) {
    if (!spec) return "baremetal";
    if (spec->os == PIR_OS_WINDOWS)   return "win32";
    if (spec->os == PIR_OS_UEFI)      return "uefi";
    if (spec->os == PIR_OS_BAREMETAL || spec->os == PIR_OS_UNKNOWN) return "baremetal";
    return "posix";
}

static const char *pir_target_abi_name(const PirTargetSpec *spec) {
    if (!spec) return "elf";
    if (spec->triple && strstr(spec->triple, "musl") != NULL) {
        if (spec->arch == PIR_ARCH_ARM32 || spec->arch == PIR_ARCH_THUMB2)
            return spec->caps.has_hw_fp ? "musleabihf" : "musleabi";
        return "musl";
    }
    if (spec->os == PIR_OS_LINUX) {
        if (spec->arch == PIR_ARCH_ARM32 || spec->arch == PIR_ARCH_THUMB2)
            return spec->caps.has_hw_fp ? "gnueabihf" : "gnueabi";
        return "gnu";
    }
    if (spec->os == PIR_OS_MACOS) return "darwin";
    if (spec->os == PIR_OS_WINDOWS) {
        if (spec->triple && (strstr(spec->triple, "gnu") != NULL ||
                             strstr(spec->triple, "mingw") != NULL))
            return "gnu";
        return "msvc";
    }
    if (spec->os == PIR_OS_UEFI) return "uefi";
    if (pir_os_is_bsd(spec->os)) return "bsd";
    if (spec->arch == PIR_ARCH_ARM32 || spec->arch == PIR_ARCH_THUMB2)
        return spec->caps.has_hw_fp ? "eabihf" : "eabi";
    if (spec->arch == PIR_ARCH_THUMB1) return "eabi";
    return "elf";
}

void pir_target_canonical_triple(const PirTargetSpec *spec, char *buf, size_t cap) {
    if (!spec || !buf || cap == 0u) return;
    const char *an = pir_spec_arch_name(spec);
    const char *abi = pir_target_abi_name(spec);
    if (spec->os == PIR_OS_MACOS) {
        snprintf(buf, cap, "%s-apple-darwin", an);
    } else if (spec->os == PIR_OS_WINDOWS) {
        snprintf(buf, cap, "%s-pc-windows-%s", an, abi);
    } else if (spec->os == PIR_OS_UEFI) {
        snprintf(buf, cap, "%s-unknown-uefi", an);
    } else if (spec->os == PIR_OS_LINUX) {
        snprintf(buf, cap, "%s-unknown-linux-%s", an, abi);
    } else if (pir_os_is_bsd(spec->os)) {
        if (spec->arch == PIR_ARCH_ARM32 && !spec->caps.has_hw_fp) {
            snprintf(buf, cap, "%s-unknown-%s-eabi", an, pir_os_name(spec->os));
        } else {
            snprintf(buf, cap, "%s-unknown-%s", an, pir_os_name(spec->os));
        }
    } else if (spec->arch == PIR_ARCH_THUMB2 || spec->arch == PIR_ARCH_THUMB1) {
        snprintf(buf, cap, "%s-none-%s", an, abi);
    } else if (spec->arch == PIR_ARCH_ARM32) {
        snprintf(buf, cap, "%s-none-%s", an, abi);
    } else {
        snprintf(buf, cap, "%s-unknown-elf", an);
    }
}

void pir_target_print_info(const PirTargetSpec *spec, FILE *out) {
    if (!spec || !out) return;
    char canon[128];
    pir_target_canonical_triple(spec, canon, sizeof(canon));
    const PirArchDesc *d = find_arch_desc(spec->arch);
    uint32_t ptr_align = pir_target_ptr_align(spec);
    uint32_t c_int_bytes = (spec->ptr_bytes == 2u) ? 2u : 4u;
    uint32_t c_long_bytes = (spec->ptr_bytes == 8u && !pir_os_is_win_abi(spec->os)) ? 8u : 4u;
    const char *sym_prefix = (spec->os == PIR_OS_MACOS) ? "_" : "";
    const char *pal = pir_target_pal_name(spec);
    const char *rt_pal = (spec->os == PIR_OS_WINDOWS) ? "runtime/pir_os_win32.c"
                       : (spec->os == PIR_OS_BAREMETAL || spec->os == PIR_OS_UEFI || spec->os == PIR_OS_UNKNOWN)
                         ? "runtime/pir_os_bare.c"
                         : "runtime/pir_os_posix.c";

    fprintf(out, "triple=%s\n", canon);
    fprintf(out, "input_triple=%s\n", spec->triple ? spec->triple : canon);
    fprintf(out, "arch=%s\n", pir_spec_arch_name(spec));
    fprintf(out, "os=%s\n", pir_os_name(spec->os));
    fprintf(out, "abi=%s\n", pir_target_abi_name(spec));
    fprintf(out, "obj_format=%s\n", pir_target_obj_format_name(spec));
    fprintf(out, "pal=%s\n", pal);
    fprintf(out, "ptr_bytes=%u\n", (unsigned)spec->ptr_bytes);
    fprintf(out, "ptr_align=%u\n", (unsigned)ptr_align);
    fprintf(out, "endian=%s\n", spec->is_big_endian ? "big" : "little");
    fprintf(out, "c_int_bytes=%u\n", (unsigned)c_int_bytes);
    fprintf(out, "c_long_bytes=%u\n", (unsigned)c_long_bytes);
    fprintf(out, "va_list_size=%u\n", (unsigned)spec->va_list_size);
    fprintf(out, "va_list_align=%u\n", (unsigned)spec->va_list_align);
    fprintf(out, "sym_prefix=%s\n", sym_prefix);
    fprintf(out, "max_int_bits=%u\n", (unsigned)spec->caps.max_int_bits);
    fprintf(out, "max_simd_bits=%u\n", (unsigned)spec->caps.max_simd_bits);
    fprintf(out, "has_hw_fp=%u\n", spec->caps.has_hw_fp ? 1u : 0u);
    fprintf(out, "has_hw_div=%u\n", spec->caps.has_hw_div ? 1u : 0u);
    fprintf(out, "has_hw_fma=%u\n", spec->caps.has_hw_fma ? 1u : 0u);
    fprintf(out, "has_hw_vec_fma=%u\n", spec->caps.has_hw_vec_fma ? 1u : 0u);
    fprintf(out, "has_bmi2=%u\n", spec->caps.has_bmi2 ? 1u : 0u);
    fprintf(out, "rt_pal=%s\n", rt_pal);
    fprintf(out, "rt_arch=%s\n", (d && d->rt_arch) ? d->rt_arch : "");
}

void pir_target_list_all(FILE *out) {
    if (!out) return;
    static const PirOs ALL_OSES[] = {
        PIR_OS_LINUX, PIR_OS_MACOS, PIR_OS_WINDOWS, PIR_OS_UEFI,
        PIR_OS_FREEBSD, PIR_OS_OPENBSD, PIR_OS_NETBSD, PIR_OS_DRAGONFLY,
        PIR_OS_BAREMETAL
    };
    for (size_t i = 0u; i < sizeof(ARCH_TABLE) / sizeof(ARCH_TABLE[0]); ++i) {
        const PirArchDesc *d = &ARCH_TABLE[i];
        int variants = (d->arch == PIR_ARCH_MIPS32 || d->arch == PIR_ARCH_MIPS64 ||
                        d->arch == PIR_ARCH_PPC64  ||
                        d->arch == PIR_ARCH_ARM32  || d->arch == PIR_ARCH_THUMB2) ? 2 : 1;
        for (int v = 0; v < variants; ++v) {
            for (size_t j = 0u; j < sizeof(ALL_OSES) / sizeof(ALL_OSES[0]); ++j) {
                PirOs os = ALL_OSES[j];
                if ((d->valid_os_mask & OS_BIT(os)) == 0u) continue;
                /* BSD ARM32 is always hard-float; Linux/baremetal ARM32 has both eabihf & eabi */
                if (d->arch == PIR_ARCH_ARM32 && pir_os_is_bsd(os) && v == 1) continue;
                /* Linux Thumb2 is gnueabihf only */
                if (d->arch == PIR_ARCH_THUMB2 && os == PIR_OS_LINUX && v == 1) continue;
                PirTargetSpec sp;
                memset(&sp, 0, sizeof(sp));
                sp.arch          = d->arch;
                sp.os            = os;
                sp.ptr_bytes     = d->ptr_bytes;
                if ((d->arch == PIR_ARCH_MIPS32 || d->arch == PIR_ARCH_MIPS64) && v == 1) {
                    sp.is_big_endian = false;
                } else if (d->arch == PIR_ARCH_PPC64 && v == 1) {
                    sp.is_big_endian = true;
                } else {
                    sp.is_big_endian = d->is_big_endian;
                }
                if (d->arch == PIR_ARCH_ARM32 || d->arch == PIR_ARCH_THUMB2) {
                    sp.caps.has_hw_fp = (v == 0);
                } else {
                    sp.caps.has_hw_fp = d->has_hw_fp;
                }
                char canon[128];
                pir_target_canonical_triple(&sp, canon, sizeof(canon));
                fprintf(out, "%s\n", canon);
            }
        }
    }
    /* Additional ARM ISA variants sharing existing ARM32 / Thumb-2 / Thumb-1 families */
    static const char *const EXTRA_ARM_TRIPLES[] = {
        "thumbv8m.main-none-eabihf",
        "thumbv8m.main-none-eabi",
        "thumbv8m.base-none-eabi",
        "armv6-unknown-linux-gnueabihf",
        "armv6-unknown-linux-gnueabi",
        "armv6-unknown-freebsd",
        "armv6-unknown-openbsd",
        "armv6-unknown-netbsd",
        "armv6-none-eabihf",
        "armv6-none-eabi",
        "armv5te-unknown-linux-gnueabi",
        "armv5te-none-eabi",
        "armv4t-unknown-linux-gnueabi",
        "armv4t-none-eabi",
        "riscv32imac-unknown-elf",
        "riscv32imafc-unknown-elf"
    };
    for (size_t i = 0u; i < sizeof(EXTRA_ARM_TRIPLES) / sizeof(EXTRA_ARM_TRIPLES[0]); ++i) {
        fprintf(out, "%s\n", EXTRA_ARM_TRIPLES[i]);
    }
}

bool pir_target_from_triple(const char *triple, PirTargetSpec *out) {
    if (!pir_target_from_triple_inner(triple, out)) return false;
    populate_target_abi_flags(out);
    return true;
}

static bool pir_target_apply_single_cap(PirTargetSpec *spec, const char *tok, size_t len) {
    if (len == 0u) return false;
#define CAP_EQ(lit) (len == sizeof(lit) - 1u && memcmp(tok, (lit), sizeof(lit) - 1u) == 0)
    if (CAP_EQ("default")) {
        return true;
    }
    if (CAP_EQ("scalar")) {
        spec->caps.max_simd_bits = 0u;
        spec->caps.has_hw_vec_fma = false;
        return true;
    }
    if (CAP_EQ("avx2")) {
        if (spec->arch == PIR_ARCH_X86_64 && spec->caps.max_simd_bits > 0u &&
            spec->caps.max_simd_bits < 256u) {
            spec->caps.max_simd_bits = 256u;
        }
        return true;
    }
    if (CAP_EQ("avx512") || CAP_EQ("x86-64-v4")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            if (spec->caps.max_simd_bits > 0u) {
                spec->caps.max_simd_bits = 512u;
                spec->caps.has_hw_vec_fma = true;
            }
            spec->caps.has_hw_fma = true;
            spec->caps.has_bmi2   = true;
        }
        return true;
    }
    if (CAP_EQ("x86-64-v3")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            if (spec->caps.max_simd_bits > 0u && spec->caps.max_simd_bits < 256u) {
                spec->caps.max_simd_bits = 256u;
            }
            if (spec->caps.max_simd_bits > 0u) {
                spec->caps.has_hw_vec_fma = true;
            }
            spec->caps.has_hw_fma = true;
            spec->caps.has_bmi2   = true;
        }
        return true;
    }
    if (CAP_EQ("fma")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_hw_fma = true;
            if (spec->caps.max_simd_bits > 0u) {
                spec->caps.has_hw_vec_fma = true;
            }
        }
        return true;
    }
    if (CAP_EQ("bmi2")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_bmi2 = true;
        }
        return true;
    }
    if (CAP_EQ("rvv")) {
        if (spec->arch == PIR_ARCH_RV64) {
            if (spec->caps.max_simd_bits < 128u) spec->caps.max_simd_bits = 128u;
            spec->caps.has_hw_vec_fma = true;
        }
        return true;
    }
    if (CAP_EQ("rvv256")) {
        if (spec->arch == PIR_ARCH_RV64) {
            if (spec->caps.max_simd_bits < 256u) spec->caps.max_simd_bits = 256u;
            spec->caps.has_hw_vec_fma = true;
        }
        return true;
    }
    if (CAP_EQ("rvv512")) {
        if (spec->arch == PIR_ARCH_RV64) {
            spec->caps.max_simd_bits = 512u;
            spec->caps.has_hw_vec_fma = true;
        }
        return true;
    }
    if (CAP_EQ("msa")) {
        if (spec->arch == PIR_ARCH_MIPS64) spec->caps.max_simd_bits = 128u;
        return true;
    }
    if (CAP_EQ("vsx")) {
        if (spec->arch == PIR_ARCH_PPC64) {
            spec->caps.max_simd_bits = 128u;
            spec->caps.has_hw_vec_fma = true;
        }
        return true;
    }
    if (CAP_EQ("vx")) {
        if (spec->arch == PIR_ARCH_S390X) {
            spec->caps.max_simd_bits = 128u;
            spec->caps.has_hw_vec_fma = true;
        }
        return true;
    }
    if (CAP_EQ("lsx")) {
        if (spec->arch == PIR_ARCH_LOONGARCH64) spec->caps.max_simd_bits = 128u;
        return true;
    }
    if (CAP_EQ("notraparith")) {
        spec->caps.has_trap_arith = false;
        return true;
    }
    if (CAP_EQ("minimal")) {
        spec->caps.max_simd_bits  = 0u;
        spec->caps.has_hw_vec_fma = false;
        spec->caps.has_hw_fma     = false;
        spec->caps.has_bmi2       = false;
        spec->caps.has_mul_wide   = false;
        spec->caps.has_add_carry  = false;
        spec->caps.has_ovf_ops    = false;
        spec->caps.has_trap_arith = false;
        spec->caps.has_bitops     = false;
        spec->caps.has_switch     = false;
        return true;
    }
#undef CAP_EQ
    return false;
}

bool pir_target_apply_caps(PirTargetSpec *spec, const char *profile) {
    if (!spec || !profile || !profile[0]) {
        return false;
    }
    const char *p = profile;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (!pir_target_apply_single_cap(spec, p, len)) {
            return false;
        }
        if (!comma) break;
        p = comma + 1;
        if (!*p) return false; /* trailing comma */
    }
    if (spec->caps.max_simd_bits == 0u) {
        spec->caps.has_hw_vec_fma = false;
    } else if (spec->arch == PIR_ARCH_X86_64 && spec->caps.has_hw_fma) {
        spec->caps.has_hw_vec_fma = true;
    }
    spec->caps.has_hw_popcnt64    = ((spec->arch == PIR_ARCH_ARM64 || spec->arch == PIR_ARCH_PPC64 ||
                                      spec->arch == PIR_ARCH_S390X) && spec->caps.has_bitops);
    spec->caps.has_hw_vec_fabs    = target_has_hw_vec_fabs(spec->arch, spec->caps.max_simd_bits);
    spec->caps.has_hw_vec_f32     = (spec->caps.max_simd_bits >= 128u && spec->arch != PIR_ARCH_S390X);
    spec->caps.has_hw_vec_i64_mul = target_has_hw_vec_i64_mul(spec->arch, spec->caps.max_simd_bits);
    return true;
}

const char *pir_target_elf_builtin_section_dir(const char *name) {
    if (!name) return NULL;
    static const struct { const char *name; const char *dir; } BUILTIN_SECS[] = {
        { ".text",           "\t.text\n" },
        { ".data",           "\t.data\n" },
        { ".rodata",         "\t.section .rodata,\"a\",@progbits\n" },
        { ".data.rel.ro",    "\t.section .data.rel.ro,\"aw\",@progbits\n" },
        { ".tdata",          "\t.section .tdata,\"awT\",@progbits\n" },
        { ".bss",            "\t.bss\n" },
        { ".tbss",           "\t.section .tbss,\"awT\",@nobits\n" },
        { ".eh_frame",       "\t.section .eh_frame,\"a\",@progbits\n" },
        { ".note.GNU-stack", "\t.section .note.GNU-stack,\"\",@progbits\n" },
    };
    for (size_t i = 0u; i < sizeof(BUILTIN_SECS) / sizeof(BUILTIN_SECS[0]); ++i) {
        if (strcmp(name, BUILTIN_SECS[i].name) == 0) {
            return BUILTIN_SECS[i].dir;
        }
    }
    return NULL;
}

static bool target_is_elf_predefined_sec(const char *name) {
    static const char *const PREDEF[] = {
        ".rodata.cst4", ".rodata.cst8", ".rodata.cst16", ".rodata.cst32",
        ".debug_line", ".debug_info", ".debug_abbrev", ".debug_str",
        ".debug_ranges", ".debug_aranges", ".debug_frame", ".debug_loc",
        ".debug_macinfo", ".debug_pubnames", ".debug_pubtypes",
        ".symtab", ".strtab", ".shstrtab", ".riscv.attributes"
    };
    for (size_t i = 0u; i < sizeof(PREDEF) / sizeof(PREDEF[0]); ++i) {
        if (strcmp(name, PREDEF[i]) == 0) return true;
    }
    return false;
}

bool pir_target_is_elf_reserved_sym(const PirTargetSpec *target, const char *name) {
    if (!name) return false;
    if (pir_target_elf_builtin_section_dir(name) != NULL) return true;
    if (target_is_elf_predefined_sec(name)) return true;
    if (strncmp(name, ".rela.", 6u) == 0 || strncmp(name, ".rel.", 5u) == 0) return true;
    (void)target;
    return false;
}

static bool target_is_macho_ident_start(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool target_is_macho_ident_char(unsigned char c, bool allow_plus) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' ||
           (allow_plus && c == '+');
}

static bool target_is_macho_section_type(const char *s, size_t len) {
    static const char *const TYPES[] = {
        "regular", "zerofill", "cstring_literals", "4byte_literals",
        "8byte_literals", "16byte_literals", "literal_pointers",
        "non_lazy_symbol_pointers", "lazy_symbol_pointers",
        "mod_init_funcs", "mod_term_funcs", "coalesced",
        "interposing",
        "thread_local_regular", "thread_local_zerofill", "thread_local_variables",
        "thread_local_variable_pointers", "thread_local_init_function_pointers"
    };
    for (size_t i = 0u; i < sizeof(TYPES) / sizeof(TYPES[0]); ++i) {
        if (strlen(TYPES[i]) == len && memcmp(s, TYPES[i], len) == 0) return true;
    }
    return false;
}

static bool target_is_macho_section_attr(const char *s, size_t len) {
    static const char *const ATTRS[] = {
        "pure_instructions", "no_toc", "strip_static_syms", "no_dead_strip",
        "live_support", "self_modifying_code", "debug", "some_instructions",
        "ext_reloc", "loc_reloc"
    };
    for (size_t i = 0u; i < sizeof(ATTRS) / sizeof(ATTRS[0]); ++i) {
        if (strlen(ATTRS[i]) == len && memcmp(s, ATTRS[i], len) == 0) return true;
    }
    return false;
}

bool pir_target_macho_seg_sec_key(const char *sec, char *buf, size_t cap) {
    if (!sec || !buf || cap == 0u) return false;
    const char *c1 = strchr(sec, ',');
    if (!c1) return false;
    const char *c2 = strchr(c1 + 1, ',');
    size_t len = c2 ? (size_t)(c2 - sec) : strlen(sec);
    if (len == 0u || len + 1u > cap) return false;
    memcpy(buf, sec, len);
    buf[len] = '\0';
    return true;
}

bool pir_target_section_is_nobits(const PirTargetSpec *target, const char *sec) {
    if (!target || !sec) return false;
    if (target->os == PIR_OS_MACOS) {
        const char *c1 = strchr(sec, ',');
        if (!c1) return false;
        size_t l0 = (size_t)(c1 - sec);
        const char *p1 = c1 + 1;
        const char *c2 = strchr(p1, ',');
        size_t l1 = c2 ? (size_t)(c2 - p1) : strlen(p1);
        if (l0 == 6u && memcmp(sec, "__DATA", 6u) == 0 &&
            ((l1 == 5u && memcmp(p1, "__bss", 5u) == 0) ||
             (l1 == 8u && memcmp(p1, "__common", 8u) == 0) ||
             (l1 == 12u && memcmp(p1, "__thread_bss", 12u) == 0))) {
            return true;
        }
        if (c2) {
            const char *p2 = c2 + 1;
            const char *c3 = strchr(p2, ',');
            size_t l2 = c3 ? (size_t)(c3 - p2) : strlen(p2);
            if ((l2 == 8u && memcmp(p2, "zerofill", 8u) == 0) ||
                (l2 == 21u && memcmp(p2, "thread_local_zerofill", 21u) == 0)) {
                return true;
            }
        }
        return false;
    }
    if (pir_os_is_coff(target->os)) return strcmp(sec, ".bss") == 0;
    return strcmp(sec, ".bss") == 0 || strcmp(sec, ".tbss") == 0;
}

const char *pir_target_validate_section(const PirTargetSpec *target, const char *sec) {
    if (!target || !sec) return NULL;
    if (target->os == PIR_OS_MACOS) {
        if (strchr(sec, ';') != NULL) return "invalid Mach-O section name";
        if (strchr(sec, ',') == NULL) return NULL;
        const char *f[4] = { NULL, NULL, NULL, NULL };
        size_t      fl[4] = { 0u, 0u, 0u, 0u };
        uint32_t    nf = 0u;
        const char *p = sec;
        for (;;) {
            if (nf >= 4u) return "Mach-O section has too many comma-separated fields";
            const char *c = strchr(p, ',');
            size_t len = c ? (size_t)(c - p) : strlen(p);
            if (len == 0u) return "Mach-O section has empty field";
            if (nf == 0u && !target_is_macho_ident_start((unsigned char)p[0])) {
                return "Mach-O segment name must start with an identifier character";
            }
            for (size_t k = 0u; k < len; ++k) {
                if (!target_is_macho_ident_char((unsigned char)p[k], nf == 3u)) {
                    return "Mach-O section contains invalid character";
                }
            }
            f[nf]  = p;
            fl[nf] = len;
            nf++;
            if (!c) break;
            p = c + 1;
        }
        if (fl[0] > 16u || fl[1] > 16u) return "Mach-O segment/section name exceeds 16 characters";
        if (nf >= 3u && !target_is_macho_section_type(f[2], fl[2])) return "unknown Mach-O section type";
        if (nf >= 4u) {
            const char *ap = f[3];
            const char *ae = f[3] + fl[3];
            while (ap < ae) {
                const char *plus = (const char *)memchr(ap, '+', (size_t)(ae - ap));
                size_t alen = plus ? (size_t)(plus - ap) : (size_t)(ae - ap);
                if (alen == 0u || !target_is_macho_section_attr(ap, alen)) {
                    return "unknown Mach-O section attribute";
                }
                if (!plus) break;
                ap = plus + 1;
                if (ap == ae) return "trailing '+' in Mach-O section attributes";
            }
        }
        return NULL;
    }
    if (pir_os_is_coff(target->os)) return NULL;
    if (target_is_elf_predefined_sec(sec)) {
        return "ELF predefined/reserved section name cannot be used as custom section";
    }
    for (const char *p = sec; *p; ++p) {
        if (*p == '\\' || *p == '"') return "ELF section name cannot contain backslash or quote";
    }
    return NULL;
}

bool pir_abi_retbuf_indirect(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, bool check_pad_only, uint32_t sret_gp_used,
                             PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || (check_pad_only && pir_agg_is_pad_only(mod, agg_ty))) {
        pir_abi_set_empty(out);
        return true;
    }
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = sret_gp_used;
    return true;
}

static bool pir_abi_is_forced_memory_rec(const PirModule *mod, PirType ty, uint8_t *seen) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) return false;
    uint32_t aid = ty.u.agg_id;
    if (seen[aid]) return false;
    seen[aid] = 1u;
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->abi_memory) return true;
    if (agg->kind == PIR_AGG_ARRAY) {
        return pir_abi_is_forced_memory_rec(mod, agg->elem_type, seen);
    }
    for (uint32_t i = 0u; i < agg->field_count; ++i) {
        if (pir_abi_is_forced_memory_rec(mod, agg->fields[i], seen)) return true;
    }
    return false;
}

bool pir_abi_is_forced_memory(const PirModule *mod, PirType ty) {
    if (!mod || ty.kind != PIR_TYPE_NAMED_AGG || mod->agg_types.len == 0u) return false;
    uint32_t n = mod->agg_types.len;
    uint8_t stack_seen[64];
    uint8_t *seen = (n <= 64u) ? stack_seen : (uint8_t *)calloc(n, sizeof(uint8_t));
    if (!seen) abort();
    if (seen == stack_seen) memset(stack_seen, 0, n * sizeof(uint8_t));
    bool r = pir_abi_is_forced_memory_rec(mod, ty, seen);
    if (seen != stack_seen) free(seen);
    return r;
}

static uint32_t pir_abi_natural_align_rec(const PirModule *mod, const PirTargetSpec *target,
                                          PirType ty, bool is_outer, uint32_t *cache) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) {
        return pir_type_layout(mod, target, ty).align;
    }
    uint32_t aid = ty.u.agg_id;
    if (!is_outer && cache && cache[aid] != 0u) {
        return cache[aid];
    }
    const PirAggDef *agg = &mod->agg_types.data[aid];
    uint32_t res = 1u;
    if (agg->kind == PIR_AGG_PACKED_STRUCT) {
        res = (!is_outer && agg->min_align > 1u) ? agg->min_align : 1u;
    } else if (agg->kind == PIR_AGG_LAYOUT) {
        res = (agg->min_align > 1u) ? agg->min_align : 1u;
    } else if (agg->kind == PIR_AGG_ARRAY) {
        uint32_t ea = pir_abi_natural_align_rec(mod, target, agg->elem_type, false, cache);
        if (!is_outer && agg->min_align > ea) ea = agg->min_align;
        res = ea;
    } else {
        uint32_t max_al = (!is_outer && agg->min_align > 1u) ? agg->min_align : 1u;
        for (uint32_t i = 0u; i < agg->field_count; ++i) {
            uint32_t fa = pir_abi_natural_align_rec(mod, target, agg->fields[i], false, cache);
            if (fa > max_al) max_al = fa;
        }
        res = max_al;
    }
    if (!is_outer && cache) cache[aid] = res;
    return res;
}

uint32_t pir_abi_natural_align(const PirModule *mod, const PirTargetSpec *target, PirType ty) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || !mod || mod->agg_types.len == 0u) {
        return pir_type_layout(mod, target, ty).align;
    }
    uint32_t stack_cache[64];
    uint32_t *cache = (mod->agg_types.len <= 64u)
                      ? stack_cache
                      : (uint32_t *)calloc(mod->agg_types.len, sizeof(uint32_t));
    if (!cache) abort();
    if (cache == stack_cache) memset(stack_cache, 0, mod->agg_types.len * sizeof(uint32_t));
    uint32_t r = pir_abi_natural_align_rec(mod, target, ty, true, cache);
    if (cache != stack_cache) free(cache);
    return r;
}

void pir_abi_vec_param_regs(const PirTargetSpec *target, PirVecType vt,
                            uint32_t *out_gp, uint32_t *out_fp) {
    *out_gp = 0u;
    *out_fp = 0u;
    uint16_t bits = pir_vec_bits(vt);
    if (bits == 0u) return;
    uint16_t max_bits = target->caps.max_simd_bits;
    if (max_bits == 0u) {
        uint32_t lanes = pir_vec_lanes(vt);
        PirScalarType elem = pir_vec_elem_scalar(vt);
        if (target->caps.has_hw_fp &&
            (elem == PIR_SCALAR_F32 || elem == PIR_SCALAR_F64)) {
            *out_fp = lanes;
        } else {
            *out_gp = lanes;
        }
    } else if (target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64 ||
               target->arch == PIR_ARCH_MIPS64) {
        /* LP64D (RV64/LoongArch64) & N64 (MIPS64): vectors pass in GP 64-bit chunks. */
        *out_gp = (uint32_t)((bits + 63u) / 64u);
    } else if (bits <= max_bits) {
        *out_fp = 1u;
    } else {
        *out_fp = (uint32_t)((bits + max_bits - 1u) / max_bits);
    }
}

typedef bool (*PirAbiParamFn)(const PirModule *mod, const PirTargetSpec *target,
                              const PirParamDecl *pd, PirAbiRegState *st,
                              PirAbiArgInfo *out);
typedef bool (*PirAbiRetbufFn)(const PirModule *mod, const PirTargetSpec *target,
                               PirType agg_ty, PirAbiArgInfo *out);

typedef struct {
    PirAbiParamFn  param;
    PirAbiRetbufFn retbuf;
} PirAbiOps;

static bool pir_abi_lookup_ops(const PirTargetSpec *target, PirAbiOps *ops) {
    if (!target) return false;
    switch (target->arch) {
        case PIR_ARCH_X86_64:
            if (pir_os_is_win_abi(target->os)) {
                ops->param  = pir_abi_win64_param;
                ops->retbuf = pir_abi_win64_retbuf;
            } else {
                ops->param  = pir_abi_sysv_x64_param;
                ops->retbuf = pir_abi_sysv_x64_retbuf;
            }
            return true;
        case PIR_ARCH_ARM64:       ops->param = pir_abi_aapcs64_param; ops->retbuf = pir_abi_aapcs64_retbuf; return true;
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:      ops->param = pir_abi_rv32_param;    ops->retbuf = pir_abi_rv32_retbuf;    return true;
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64: ops->param = pir_abi_rv64_param;    ops->retbuf = pir_abi_rv64_retbuf;    return true;
        case PIR_ARCH_PPC32:       ops->param = pir_abi_ppc32_param;   ops->retbuf = pir_abi_ppc32_retbuf;   return true;
        case PIR_ARCH_PPC64:       ops->param = pir_abi_ppc64_param;   ops->retbuf = pir_abi_ppc64_retbuf;   return true;
        case PIR_ARCH_AVR:         ops->param = pir_abi_avr_param;     ops->retbuf = pir_abi_avr_retbuf;     return true;
        case PIR_ARCH_M68K:        ops->param = pir_abi_m68k_param;    ops->retbuf = pir_abi_m68k_retbuf;    return true;
        case PIR_ARCH_SPARC32:     ops->param = pir_abi_sparc32_param; ops->retbuf = pir_abi_sparc32_retbuf; return true;
        case PIR_ARCH_SPARC64:     ops->param = pir_abi_sparc64_param; ops->retbuf = pir_abi_sparc64_retbuf; return true;
        case PIR_ARCH_MIPS32:      ops->param = pir_abi_mips32_param;  ops->retbuf = pir_abi_mips32_retbuf;  return true;
        case PIR_ARCH_MIPS64:      ops->param = pir_abi_mips64_param;  ops->retbuf = pir_abi_mips64_retbuf;  return true;
        case PIR_ARCH_S390X:       ops->param = pir_abi_s390x_param;   ops->retbuf = pir_abi_s390x_retbuf;   return true;
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1:
        case PIR_ARCH_ARM32:       ops->param = pir_abi_arm32_param;   ops->retbuf = pir_abi_arm32_retbuf;   return true;
        case PIR_ARCH_I386:        ops->param = pir_abi_i386_param;    ops->retbuf = pir_abi_i386_retbuf;    return true;
        case PIR_ARCH_XTENSA:      ops->param = pir_abi_xtensa_param;  ops->retbuf = pir_abi_xtensa_retbuf;  return true;
        case PIR_ARCH_MSP430:
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_I8051:
        case PIR_ARCH_Z80:
        case PIR_ARCH_STM8:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_I8086:
        case PIR_ARCH_PIC24:       ops->param = pir_abi_mcu16_param;   ops->retbuf = pir_abi_mcu16_retbuf;   return true;
        case PIR_ARCH_UNKNOWN:
            return false;
    }
    return false;
}

bool pir_abi_classify_param(const PirModule *mod, const PirTargetSpec *target,
                            const PirParamDecl *pd, PirAbiRegState *st,
                            PirAbiArgInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    PirAbiOps ops;
    if (!pir_abi_lookup_ops(target, &ops)) return false;
    return ops.param(mod, target, pd, st, out);
}

bool pir_abi_classify_retbuf(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, PirAbiArgInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    PirAbiOps ops;
    if (!pir_abi_lookup_ops(target, &ops)) return false;
    return ops.retbuf(mod, target, agg_ty, out);
}

void pir_abi_set_hidden_sret_cabi(const PirTargetSpec *target, uint64_t size,
                                  uint32_t align, PirCabiRetInfo *out) {
    memset(out, 0, sizeof(*out));
    if (!target) return;
    if (target->arch == PIR_ARCH_ARM64) {
        out->kind = PIR_CABI_RET_SRET_X8;
    } else if (target->arch == PIR_ARCH_SPARC32) {
        out->kind      = PIR_CABI_RET_SRET_X8; /* SPARC32: [%sp+64] + unimp <size> + jmp %i7+12 */
        out->agg_size  = size;
        out->agg_align = align;
    } else if (target->arch == PIR_ARCH_X86_64 || target->arch == PIR_ARCH_I386 ||
               target->arch == PIR_ARCH_MIPS32 || target->arch == PIR_ARCH_MIPS64) {
        out->kind = PIR_CABI_RET_SRET_RAX;
    }
}

uint32_t pir_target_max_native_alloca_align(const PirTargetSpec *target) {
    if (!target) return 16u;
    switch (target->arch) {
        case PIR_ARCH_AVR:      return 1u;
        case PIR_ARCH_MSP430:
        case PIR_ARCH_I8051:
        case PIR_ARCH_Z80:
        case PIR_ARCH_STM8:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_I8086:
        case PIR_ARCH_PIC24:    return 2u;
        case PIR_ARCH_M68K:
        case PIR_ARCH_RV32EC:   return 4u;
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1:
        case PIR_ARCH_ARM32:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_S390X:    return 8u;
        case PIR_ARCH_X86_64:
        case PIR_ARCH_I386:
        case PIR_ARCH_ARM64:
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_PPC64:
        case PIR_ARCH_SPARC64:
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_MIPS64:
        case PIR_ARCH_XTENSA:
        case PIR_ARCH_UNKNOWN:
            return 16u;
    }
    return 16u;
}

uint32_t pir_target_ptr_align(const PirTargetSpec *spec) {
    if (!spec) return 8u;
    if (spec->arch == PIR_ARCH_AVR) return 1u;
    return spec->ptr_bytes > 0u ? (uint32_t)spec->ptr_bytes : 8u;
}

bool pir_target_has_native_tls(const PirTargetSpec *target) {
    if (!target) return true;
    if (target->os == PIR_OS_UEFI) return false;
    switch (target->arch) {
        case PIR_ARCH_AVR:
        case PIR_ARCH_MSP430:
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_I8051:
        case PIR_ARCH_Z80:
        case PIR_ARCH_STM8:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_I8086:
        case PIR_ARCH_PIC24:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1:
            /* Cortex-M (ARMv6-M / ARMv7-M / ARMv7E-M / ARMv8-M) has no CP15 TPIDRURO,
             * even for uClinux/Linux targets (e.g. thumbv7em-unknown-linux-gnueabihf). */
            return false;
        case PIR_ARCH_M68K:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_SPARC64:
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_MIPS64:
        case PIR_ARCH_PPC64:
        case PIR_ARCH_S390X:
        case PIR_ARCH_LOONGARCH64:
        case PIR_ARCH_XTENSA:
            return target->os != PIR_OS_BAREMETAL;
        case PIR_ARCH_ARM32:
            if (target->arm_isa == PIR_ARM_ISA_V4T ||
                target->arm_isa == PIR_ARM_ISA_V5TE ||
                target->arm_isa == PIR_ARM_ISA_V6) {
                return false;
            }
            return true;
        case PIR_ARCH_X86_64:
        case PIR_ARCH_ARM64:
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_RV64:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_I386:
        case PIR_ARCH_UNKNOWN:
            return true;
    }
    return true;
}

bool pir_target_has_hw_cmov(const PirTargetSpec *target) {
    if (!target) return true;
    switch (target->arch) {
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_I8086:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_M68K:
        case PIR_ARCH_THUMB1:
            return false;
        case PIR_ARCH_X86_64:
        case PIR_ARCH_ARM64:
        case PIR_ARCH_PPC64:
        case PIR_ARCH_S390X:
        case PIR_ARCH_I386:
        case PIR_ARCH_SPARC64:
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_MIPS64:
        case PIR_ARCH_ARM32:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_XTENSA:
        case PIR_ARCH_AVR:
        case PIR_ARCH_MSP430:
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_I8051:
        case PIR_ARCH_Z80:
        case PIR_ARCH_STM8:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_PIC24:
        case PIR_ARCH_UNKNOWN:
            return true;
    }
    return true;
}

bool pir_target_has_scaled_indexed_mem(const PirTargetSpec *target) {
    if (!target) return true;
    switch (target->arch) {
        case PIR_ARCH_ARM64:
        case PIR_ARCH_X86_64:
        case PIR_ARCH_I386:
        case PIR_ARCH_ARM32:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_M68K:
            return true;
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_PPC64:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_SPARC64:
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_MIPS64:
        case PIR_ARCH_S390X:
        case PIR_ARCH_XTENSA:
        case PIR_ARCH_THUMB1:
        case PIR_ARCH_AVR:
        case PIR_ARCH_MSP430:
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_I8051:
        case PIR_ARCH_Z80:
        case PIR_ARCH_STM8:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_I8086:
        case PIR_ARCH_PIC24:
        case PIR_ARCH_UNKNOWN:
            return false;
    }
    return false;
}

bool pir_target_prefer_ptr_iv_sr(const PirTargetSpec *target) {
    if (!target || target->ptr_bytes < 4u || target->caps.alloc_gpr < 9u) {
        return false;
    }
    return !pir_target_has_scaled_indexed_mem(target) || target->arch == PIR_ARCH_THUMB2;
}

bool pir_target_is_wide_regs(const PirTargetSpec *target) {
    if (!target || target->caps.alloc_gpr == 0u) return true;
    return (target->ptr_bytes == 8u && target->caps.alloc_gpr >= 12u) ||
           target->caps.alloc_gpr >= 16u;
}

bool pir_target_is_tight_regs(const PirTargetSpec *target) {
    return target != NULL && target->caps.alloc_gpr > 0u && target->caps.alloc_gpr < 10u;
}

uint32_t pir_target_unswitch_inst_limit(const PirTargetSpec *target) {
    if (pir_target_is_wide_regs(target)) return 48u;
    if (pir_target_is_tight_regs(target)) return 16u;
    return 28u;
}

uint32_t pir_target_unroll_body_limit(const PirTargetSpec *target) {
    if (pir_target_is_wide_regs(target)) return 32u;
    if (pir_target_is_tight_regs(target)) return 12u;
    return 20u;
}

uint32_t pir_target_licm_gp_budget(const PirTargetSpec *target) {
    if (!target || target->caps.alloc_gpr == 0u) return 16u;
    return (target->caps.alloc_gpr > 4u) ? (uint32_t)(target->caps.alloc_gpr - 4u) : 1u;
}

uint32_t pir_target_licm_fp_budget(const PirTargetSpec *target) {
    if (!target || target->caps.alloc_fpr == 0u) return pir_target_licm_gp_budget(target);
    return (target->caps.alloc_fpr > 4u) ? (uint32_t)(target->caps.alloc_fpr - 4u) : 1u;
}

uint32_t pir_i128_align(const PirTargetSpec *target) {
    if (!target) return 16u;
    if (target->arch == PIR_ARCH_AVR) return 1u;
    if (pir_arch_is_mcu16(target->arch)) {
        return 2u;
    }
    if (target->arch == PIR_ARCH_S390X) return 8u;
    return 16u;
}

bool pir_abi_ret_uses_hidden_sret(const PirTargetSpec *target, PirType ret_type) {
    if (!target) return false;
    if (ret_type.kind == PIR_TYPE_SCALAR && ret_type.u.scalar == PIR_SCALAR_I128) {
        if (target->arch == PIR_ARCH_X86_64 && pir_os_is_win_abi(target->os)) return true;
        return target->ptr_bytes <= 4u || target->arch == PIR_ARCH_S390X;
    }
    if (ret_type.kind == PIR_TYPE_VECTOR) {
        uint16_t vbits = pir_vec_bits(ret_type.u.vec);
        uint16_t mbits = target->caps.max_simd_bits;
        if ((target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64 ||
             target->arch == PIR_ARCH_MIPS64) && vbits > 128u) {
            return true; /* LP64D / N64 C ABI returns vectors > 16B via hidden sret */
        }
        if (vbits <= mbits) return false;
        if (target->arch == PIR_ARCH_ARM64) return false; /* ARM64 sret uses x8, not x0..x7 */
        if (target->arch == PIR_ARCH_X86_64 && !pir_os_is_win_abi(target->os) &&
            mbits == 128u && vbits == 256u) {
            return false; /* SysV x64 without AVX returns 256-bit vectors in (xmm0, xmm1) */
        }
        return true;
    }
    return false;
}

uint64_t pir_abi_align_up(uint64_t v, uint32_t al) {
    if (al <= 1u) return v;
    uint64_t m = (uint64_t)al - 1u;
    return (v + m) & ~m;
}

typedef struct {
    uint32_t max_elems;
    uint16_t min_vec_bits;
    bool     allow_union;
    bool     reject_packed;
} HfaCfg;

typedef struct {
    bool     valid;
    bool     has_base;
    PirType  base_ty;
    uint32_t count;
    uint64_t offsets[PIR_ABI_MAX_REGS];
} HfaWalkState;

static bool hfa_is_leaf(const PirTargetSpec *target, const HfaCfg *cfg, PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        return ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64 ||
               (target->arch == PIR_ARCH_ARM64 && ty.u.scalar == PIR_SCALAR_F16 &&
                pir_target_cabi_f16_in_fp_reg(target));
    }
    if (cfg->min_vec_bits > 0u && ty.kind == PIR_TYPE_VECTOR) {
        uint16_t b = pir_vec_bits(ty.u.vec);
        return (b == 64u || b == 128u) && b >= cfg->min_vec_bits && b <= target->caps.max_simd_bits;
    }
    return false;
}

static bool hfa_leaf_compat(const HfaCfg *cfg, PirType a, PirType b) {
    if (pir_type_eq(a, b)) return true;
    if (cfg->min_vec_bits > 0u && a.kind == PIR_TYPE_VECTOR && b.kind == PIR_TYPE_VECTOR) {
        return pir_vec_bits(a.u.vec) == pir_vec_bits(b.u.vec);
    }
    return false;
}

static bool hfa_is_zero_len_array(const PirModule *mod, PirType ty) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) return false;
    const PirAggDef *agg = &mod->agg_types.data[ty.u.agg_id];
    return agg->kind == PIR_AGG_ARRAY && agg->array_len == 0u;
}

static void hfa_walk_rec(const PirModule *mod, const PirTargetSpec *target,
                         const HfaCfg *cfg, PirType ty, uint64_t base_off,
                         bool in_packed, uint32_t depth, HfaWalkState *w) {
    if (!w->valid) return;
    if (depth > 256u) { w->valid = false; return; }
    if (ty.kind != PIR_TYPE_NAMED_AGG) {
        if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) return;
        if ((cfg->reject_packed && in_packed) || !hfa_is_leaf(target, cfg, ty)) {
            w->valid = false;
            return;
        }
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        if (ly.align > 1u && (base_off % ly.align) != 0u) {
            w->valid = false;
            return;
        }
        if (!w->has_base) {
            w->has_base = true;
            w->base_ty  = ty;
        } else if (!hfa_leaf_compat(cfg, w->base_ty, ty)) {
            w->valid = false;
            return;
        }
        if (w->count >= cfg->max_elems || w->count >= PIR_ABI_MAX_REGS) {
            w->valid = false;
            return;
        }
        w->offsets[w->count++] = base_off;
        return;
    }

    uint32_t aid = ty.u.agg_id;
    if (aid >= mod->agg_types.len) { w->valid = false; return; }
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->kind == PIR_AGG_ARRAY) {
        PirTypeLayout al = pir_type_layout(mod, target, ty);
        PirTypeLayout el = pir_type_layout(mod, target, agg->elem_type);
        if (agg->array_len == 0u || el.size == 0u || agg->array_len > (uint64_t)cfg->max_elems) {
            w->valid = false;
            return;
        }
        uint64_t stride = (al.stride > 0u) ? al.stride : el.size;
        for (uint64_t i = 0u; i < agg->array_len && w->valid; ++i) {
            hfa_walk_rec(mod, target, cfg, agg->elem_type, base_off + i * stride,
                         in_packed, depth + 1u, w);
        }
        return;
    }
    if (agg->kind == PIR_AGG_UNION) {
        if (!cfg->allow_union || agg->field_count == 0u) {
            w->valid = false;
            return;
        }
        uint32_t max_cnt = 0u;
        bool has_any = false;
        PirType u_base = pir_type_scalar(PIR_SCALAR_VOID);
        bool u_has_base = false;
        for (uint32_t i = 0u; i < agg->field_count && w->valid; ++i) {
            PirType fty = agg->fields[i];
            if (hfa_is_zero_len_array(mod, fty)) { w->valid = false; return; }
            if (pir_agg_is_pad_only(mod, fty)) continue;
            has_any = true;
            HfaWalkState mw;
            memset(&mw, 0, sizeof(mw));
            mw.valid   = true;
            mw.base_ty = pir_type_scalar(PIR_SCALAR_VOID);
            hfa_walk_rec(mod, target, cfg, fty, 0u, in_packed, depth + 1u, &mw);
            if (!mw.valid || !mw.has_base || mw.count < 1u || mw.count > cfg->max_elems) {
                w->valid = false;
                return;
            }
            PirTypeLayout ml = pir_type_layout(mod, target, fty);
            PirTypeLayout bl = pir_type_layout(mod, target, mw.base_ty);
            if (ml.size != bl.size * (uint64_t)mw.count) {
                w->valid = false;
                return;
            }
            for (uint32_t k = 0u; k < mw.count; ++k) {
                if (mw.offsets[k] != (uint64_t)k * bl.size) {
                    w->valid = false;
                    return;
                }
            }
            if (!u_has_base) {
                u_has_base = true;
                u_base     = mw.base_ty;
            } else if (!hfa_leaf_compat(cfg, u_base, mw.base_ty)) {
                w->valid = false;
                return;
            }
            if (mw.count > max_cnt) max_cnt = mw.count;
        }
        if (!has_any || !u_has_base) {
            w->valid = false;
            return;
        }
        PirTypeLayout bl = pir_type_layout(mod, target, u_base);
        if (bl.align > 1u && (base_off % bl.align) != 0u) {
            w->valid = false;
            return;
        }
        if (!w->has_base) {
            w->has_base = true;
            w->base_ty  = u_base;
        } else if (!hfa_leaf_compat(cfg, w->base_ty, u_base)) {
            w->valid = false;
            return;
        }
        if (w->count + max_cnt > cfg->max_elems || w->count + max_cnt > PIR_ABI_MAX_REGS) {
            w->valid = false;
            return;
        }
        for (uint32_t k = 0u; k < max_cnt; ++k) {
            w->offsets[w->count++] = base_off + (uint64_t)k * bl.size;
        }
        return;
    }

    bool packed = in_packed || (agg->kind == PIR_AGG_PACKED_STRUCT);
    if (cfg->reject_packed && packed) {
        w->valid = false;
        return;
    }
    uint64_t pos = 0u;
    for (uint32_t i = 0u; i < agg->field_count && w->valid; ++i) {
        PirType fty = agg->fields[i];
        PirTypeLayout fl = pir_type_layout(mod, target, fty);
        uint64_t foff = (agg->kind == PIR_AGG_LAYOUT)
                        ? (agg->field_offsets ? agg->field_offsets[i] : 0u)
                        : (packed ? pos : pir_abi_align_up(pos, fl.align));
        if (hfa_is_zero_len_array(mod, fty)) {
            w->valid = false;
            return;
        }
        if (!pir_agg_is_pad_only(mod, fty)) {
            hfa_walk_rec(mod, target, cfg, fty, base_off + foff, packed, depth + 1u, w);
        }
        pos = foff + fl.size;
    }
}

bool pir_abi_walk_hfa(const PirModule *mod, const PirTargetSpec *target,
                      PirType agg_ty, uint32_t max_elems,
                      uint16_t min_vec_bits, bool allow_union, bool reject_packed,
                      PirAbiHfaInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_agg_is_pad_only(mod, agg_ty)) return false;

    HfaCfg cfg = { max_elems, min_vec_bits, allow_union, reject_packed };
    HfaWalkState w;
    memset(&w, 0, sizeof(w));
    w.valid   = true;
    w.base_ty = pir_type_scalar(PIR_SCALAR_VOID);
    hfa_walk_rec(mod, target, &cfg, agg_ty, 0u, false, 0u, &w);
    if (!w.valid || !w.has_base || w.count < 1u || w.count > max_elems) return false;

    PirTypeLayout bl = pir_type_layout(mod, target, w.base_ty);
    if (bl.size == 0u || ly.size != bl.size * (uint64_t)w.count) return false;
    for (uint32_t k = 0u; k < w.count; ++k) {
        if (w.offsets[k] != (uint64_t)k * bl.size) return false;
    }
    if (out) {
        out->base_ty = w.base_ty;
        out->count   = w.count;
        for (uint32_t k = 0u; k < w.count; ++k) out->offsets[k] = w.offsets[k];
    }
    return true;
}

bool pir_abi_mcu16_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = 2u;
        return true;
    }

    PirType ty = pd->type;
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I128:
                out->kind    = PIR_ABI_INDIRECT;
                out->gp_used = (st->gp_used < 4u) ? 1u : 0u;
                if (st->gp_used < 4u) st->gp_used++;
                return true;

            case PIR_SCALAR_I64:
            case PIR_SCALAR_F64:
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = ty;
                if (st->gp_used < 4u) {
                    uint32_t take = (4u - st->gp_used >= 4u) ? 4u : (4u - st->gp_used);
                    out->gp_used = take;
                    st->gp_used += take;
                }
                return true;

            case PIR_SCALAR_I32:
            case PIR_SCALAR_F32:
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = ty;
                if (st->gp_used < 4u) {
                    uint32_t take = (4u - st->gp_used >= 2u) ? 2u : (4u - st->gp_used);
                    out->gp_used = take;
                    st->gp_used += take;
                }
                return true;

            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_F16:
            case PIR_SCALAR_VALIST:
            case PIR_SCALAR_VOID:
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = ty;
                if (st->gp_used < 4u) {
                    out->gp_used = 1u;
                    st->gp_used++;
                }
                return true;
        }
    }

    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = (st->gp_used < 4u) ? 1u : 0u;
    if (st->gp_used < 4u) st->gp_used++;
    return true;
}

bool pir_abi_mcu16_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out) {
    return pir_abi_retbuf_indirect(mod, target, agg_ty, false, 1u, out);
}

bool pir_target_cabi_f16_in_fp_reg(const PirTargetSpec *target) {
    return target != NULL && target->caps.has_hw_fp &&
           (target->arch == PIR_ARCH_X86_64 || target->arch == PIR_ARCH_ARM64);
}

void pir_abi_plan_va_arg(const PirModule *mod, const PirTargetSpec *target,
                         PirType arg_ty, bool is_buf, PirVaArgPlan *out) {
    memset(out, 0, sizeof(*out));
    out->arg_ty      = arg_ty;
    out->is_buf      = is_buf;
    out->promote_f32 = (!is_buf && arg_ty.kind == PIR_TYPE_SCALAR &&
                        arg_ty.u.scalar == PIR_SCALAR_F32);
    out->load_ty     = out->promote_f32 ? pir_type_scalar(PIR_SCALAR_F64) : arg_ty;
    PirTypeLayout ly = pir_type_layout(mod, target, out->load_ty);
    out->size        = ly.size;
    out->align       = ly.align;
    out->nat_align   = pir_abi_natural_align(mod, target, out->load_ty);

    PirParamDecl pd;
    memset(&pd, 0, sizeof(pd));
    if (is_buf) {
        pd.abi_kind = PIR_PARAM_BYVAL;
        pd.abi_type = arg_ty;
        pd.type     = pir_type_scalar(PIR_SCALAR_PTR);
    } else {
        pd.abi_kind = PIR_PARAM_NORMAL;
        pd.type     = out->load_ty;
    }
    PirAbiRegState st0 = { 0u, 0u, 0u, true, true };
    out->abi_valid = pir_abi_classify_param(mod, target, &pd, &st0, &out->abi);

    out->is_empty = is_buf &&
                    (out->size == 0u ||
                     (out->abi_valid && out->abi.kind == PIR_ABI_DIRECT && out->abi.reg_count == 0u));

    out->is_indirect = out->abi_valid &&
                       out->abi.kind == PIR_ABI_INDIRECT &&
                       out->abi.stack_byval_size == 0u;
    if (pir_arch_is_rv32(target->arch) && is_buf && !out->is_empty && out->size > 8u) {
        out->is_indirect = true;
    }
    if ((target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64 ||
         target->arch == PIR_ARCH_SPARC64 || target->arch == PIR_ARCH_THUMB2 ||
         target->arch == PIR_ARCH_THUMB1 || target->arch == PIR_ARCH_ARM32 ||
         target->arch == PIR_ARCH_XTENSA ||
         (target->arch == PIR_ARCH_ARM64 && pir_os_is_win_abi(target->os))) &&
        is_buf && !out->is_empty && out->size > 16u) {
        out->is_indirect = true;
    }

    bool is_sysv_x64    = (target->arch == PIR_ARCH_X86_64 && !pir_os_is_win_abi(target->os));
    bool is_aapcs64_lin = (target->arch == PIR_ARCH_ARM64  && target->os != PIR_OS_MACOS && !pir_os_is_win_abi(target->os));
    bool is_darwin_a64  = (target->arch == PIR_ARCH_ARM64  && target->os == PIR_OS_MACOS);

    if (is_sysv_x64) {
        if (is_buf) {
            out->force_mem = !(out->abi_valid && out->abi.kind == PIR_ABI_DIRECT &&
                               out->abi.reg_count > 0u && out->size <= 16u &&
                               (out->abi.gp_used > 0u || out->abi.fp_used > 0u));
        } else {
            /* SysV AMD64 §3.5.7: 256-bit vectors always come from overflow_arg_area. */
            out->force_mem = (out->load_ty.kind == PIR_TYPE_VECTOR && out->size > 16u);
        }
    }

    if (target->arch == PIR_ARCH_S390X && !out->is_indirect &&
        target->caps.max_simd_bits > 0u &&
        ((!is_buf && out->load_ty.kind == PIR_TYPE_VECTOR) ||
         (is_buf && out->abi_valid && out->abi.kind == PIR_ABI_DIRECT &&
          out->abi.reg_count == 1u && out->abi.regs[0].kind == PIR_TYPE_VECTOR))) {
        /* SystemZ z13 Vector ABI: variadic <=16B vector & single-vector struct args
         * always live in 8B-aligned overflow_arg_area. */
        out->force_mem = true;
    }

    /* Targets where cc "c" passes _Float16 in FP/SSE regs (x86-64, ARM64) also save
     * variadic f16 in the FP save area; other targets legalize f16 to i16 in GP regs. */
    bool is_hw_fp = (out->load_ty.kind == PIR_TYPE_SCALAR &&
                     (out->load_ty.u.scalar == PIR_SCALAR_F32 ||
                      out->load_ty.u.scalar == PIR_SCALAR_F64 ||
                      (out->load_ty.u.scalar == PIR_SCALAR_F16 &&
                       pir_target_cabi_f16_in_fp_reg(target))));
    out->is_hfa = (is_aapcs64_lin && is_buf && !out->is_indirect &&
                   out->abi_valid && out->abi.kind == PIR_ABI_DIRECT && out->abi.fp_used > 0u);
    out->is_fp  = out->is_hfa ||
                  (target->arch == PIR_ARCH_S390X && is_buf && !out->is_indirect &&
                   out->abi_valid && out->abi.kind == PIR_ABI_DIRECT && out->abi.fp_used > 0u) ||
                  (!is_buf && !out->is_indirect && !out->force_mem &&
                   (is_hw_fp || out->load_ty.kind == PIR_TYPE_VECTOR));

    bool is_win64_a64_v128 = (target->arch == PIR_ARCH_ARM64 && pir_os_is_win_abi(target->os) &&
                              out->load_ty.kind == PIR_TYPE_VECTOR &&
                              pir_vec_bits(out->load_ty.u.vec) == 128u);
    out->split_vec = (!is_buf && out->load_ty.kind == PIR_TYPE_VECTOR &&
                      pir_vec_bits(out->load_ty.u.vec) > target->caps.max_simd_bits &&
                      !out->is_indirect && !out->force_mem && !is_win64_a64_v128);

    uint64_t slot_sz = (target->ptr_bytes == 2u) ? 2u : (target->ptr_bytes == 4u) ? 4u : 8u;
    if (target->arch == PIR_ARCH_AVR && is_buf && !out->is_indirect) {
        /* AVR stacks variadic structs byte-packed without rounding odd sizes up to 2B. */
        out->mem_step = (out->size > 0u) ? out->size : 1u;
    } else {
        out->mem_step = out->is_indirect
                        ? slot_sz
                        : pir_abi_align_up(out->size > 0u ? out->size : slot_sz, (uint32_t)slot_sz);
    }

    out->mem_align = (target->arch == PIR_ARCH_AVR) ? 1u : slot_sz;
    if (is_sysv_x64) {
        if (is_buf && out->abi_valid && out->abi.kind == PIR_ABI_INDIRECT &&
            out->abi.stack_byval_align > 0u) {
            out->mem_align = (out->abi.stack_byval_align > 8u) ? out->abi.stack_byval_align : 8u;
        } else if (out->align > 8u) {
            uint64_t mal = (is_buf && out->align < 16u) ? 16u : out->align;
            uint32_t mac_cap = (target->caps.max_simd_bits >= 256u)
                               ? (uint32_t)(target->caps.max_simd_bits / 8u) : 16u;
            if (target->os == PIR_OS_MACOS && target->caps.max_simd_bits < out->size * 8u &&
                !is_buf && out->load_ty.kind == PIR_TYPE_VECTOR && out->size > 16u && mal > mac_cap) {
                mal = mac_cap;
            }
            out->mem_align = mal;
        }
    } else if (is_aapcs64_lin && !out->is_indirect) {
        uint32_t stk_al = out->nat_align;
        if (stk_al > 8u) out->mem_align = (stk_al > 16u) ? 16u : stk_al;
    } else if (is_darwin_a64 && !out->is_indirect) {
        if (out->align > 8u) out->mem_align = (out->align > 16u) ? 16u : out->align;
    } else if ((target->arch == PIR_ARCH_THUMB2 || target->arch == PIR_ARCH_THUMB1 ||
                target->arch == PIR_ARCH_ARM32 || target->arch == PIR_ARCH_XTENSA) && !out->is_indirect) {
        /* AAPCS32 §5.5: variadic arg alignment uses natural (not over-aligned _Alignas) alignment. */
        if (out->nat_align >= 8u) out->mem_align = 8u;
    } else if ((target->arch == PIR_ARCH_RV32 || target->arch == PIR_ARCH_PPC32 ||
                target->arch == PIR_ARCH_MIPS32) && !out->is_indirect) {
        /* 32-bit RISC-V ILP32D, SysV PPC32 & MIPS32 O32: 8B aligned variadic args align cursor to 8 bytes. */
        if (out->align >= 8u) out->mem_align = 8u;
    } else if ((target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64 ||
                target->arch == PIR_ARCH_SPARC64) && !out->is_indirect) {
        /* 64-bit RISC-V / LoongArch64 LP64D & SPARC64: 16B aligned variadic args align cursor to 16 bytes. */
        if (out->align >= 16u) out->mem_align = 16u;
    } else if ((target->arch == PIR_ARCH_PPC64 || target->arch == PIR_ARCH_MIPS64) && !out->is_indirect &&
               !is_buf && out->load_ty.kind == PIR_TYPE_VECTOR) {
        /* PPC64 ELFv2 & MIPS64 N64: 16B variadic vectors align cursor to 16 bytes (i128 stays 8B per cabi.c). */
        if (out->align >= 16u) out->mem_align = 16u;
    }

    out->align_gp16 = (is_aapcs64_lin && !out->is_fp && !out->is_indirect && !out->is_empty && out->nat_align >= 16u);
}

bool pir_abi_keeps_ext_attr(const PirTargetSpec *target, PirScalarType sc) {
    if (!target) return false;
    if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
        return true;
    }
    if (sc == PIR_SCALAR_I32) {
        switch (target->arch) {
            case PIR_ARCH_PPC64:
            case PIR_ARCH_S390X:
            case PIR_ARCH_SPARC64:
            case PIR_ARCH_MIPS64:
            case PIR_ARCH_RV64:
            case PIR_ARCH_LOONGARCH64:
                return true;
            case PIR_ARCH_UNKNOWN:
            case PIR_ARCH_X86_64:
            case PIR_ARCH_ARM64:
            case PIR_ARCH_RV32:
            case PIR_ARCH_RV32EC:
            case PIR_ARCH_PPC32:
            case PIR_ARCH_AVR:
            case PIR_ARCH_MSP430:
            case PIR_ARCH_M68K:
            case PIR_ARCH_SPARC32:
            case PIR_ARCH_MIPS32:
            case PIR_ARCH_THUMB2:
            case PIR_ARCH_THUMB1:
            case PIR_ARCH_ARM32:
            case PIR_ARCH_I386:
            case PIR_ARCH_XTENSA:
            case PIR_ARCH_PIC18:
            case PIR_ARCH_PIC16:
            case PIR_ARCH_I8051:
            case PIR_ARCH_Z80:
            case PIR_ARCH_STM8:
            case PIR_ARCH_MOS6502:
            case PIR_ARCH_MOS65C02:
            case PIR_ARCH_MOS65816:
            case PIR_ARCH_I8086:
            case PIR_ARCH_PIC24:
                return false;
        }
    }
    return false;
}

/* =========================================================================
 * Unified Switch Case Decoding & Per-Target Jump-Table Planning
 * ========================================================================= */

uint64_t pir_switch_case_u64(const PirSwitchCase *sc, PirType ty) {
    uint64_t uv = sc->lo_neg ? (UINT64_C(0) - sc->lo_lo) : sc->lo_lo;
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I8)  return uv & 0xFFu;
        if (ty.u.scalar == PIR_SCALAR_I16) return uv & 0xFFFFu;
        if (ty.u.scalar == PIR_SCALAR_I32) return uv & 0xFFFFFFFFu;
    }
    return uv;
}

int64_t pir_switch_case_s64(const PirSwitchCase *sc, PirType ty) {
    uint64_t uv = pir_switch_case_u64(sc, ty);
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I8)  return (int64_t)(int8_t)uv;
        if (ty.u.scalar == PIR_SCALAR_I16) return (int64_t)(int16_t)uv;
        if (ty.u.scalar == PIR_SCALAR_I32) return (int64_t)(int32_t)uv;
    }
    return (int64_t)uv;
}

static bool sw_operand_equal(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind || !pir_type_eq(a->type, b->type)) return false;
    switch (a->kind) {
        case PIR_OPER_VAL:
            return a->u.val == b->u.val;
        case PIR_OPER_IMM_INT:
            return a->u.imm_int.lo == b->u.imm_int.lo &&
                   a->u.imm_int.hi == b->u.imm_int.hi &&
                   a->u.imm_int.is_negative == b->u.imm_int.is_negative;
        case PIR_OPER_IMM_FLOAT:
            return a->u.imm_float.bits == b->u.imm_float.bits;
        case PIR_OPER_SYM:
            return a->u.sym.id == b->u.sym.id &&
                   a->u.sym.is_func == b->u.sym.is_func &&
                   a->u.sym.offset == b->u.sym.offset &&
                   ((a->u.sym.name == b->u.sym.name) ||
                    (a->u.sym.name && b->u.sym.name && strcmp(a->u.sym.name, b->u.sym.name) == 0));
        case PIR_OPER_INVOKE_RET:
            return a->u.invoke_ret.has_index == b->u.invoke_ret.has_index &&
                   a->u.invoke_ret.index == b->u.invoke_ret.index;
        case PIR_OPER_INVOKE_EXN:
        case PIR_OPER_UNDEF:
            return true;
    }
    return false;
}

bool pir_branch_target_equal(const PirBranchTarget *a, const PirBranchTarget *b) {
    if (a->target != b->target || a->arg_count != b->arg_count) return false;
    for (uint32_t i = 0u; i < a->arg_count; ++i) {
        if (!sw_operand_equal(&a->args[i], &b->args[i])) return false;
    }
    return true;
}

typedef struct {
    uint64_t               key;
    const PirBranchTarget *bt;
} SwKeyTarget;

static int cmp_sw_key_target(const void *a, const void *b) {
    uint64_t ka = ((const SwKeyTarget *)a)->key;
    uint64_t kb = ((const SwKeyTarget *)b)->key;
    return (ka < kb) ? -1 : (ka > kb ? 1 : 0);
}

static PirSwitchPlan eval_jtable_bounds(const PirInst *inst, bool allow_unsigned,
                                        uint32_t non_def_nc, uint32_t max_span,
                                        uint32_t max_density_mul, uint32_t density_add) {
    PirSwitchPlan plan;
    memset(&plan, 0, sizeof(plan));
    if (non_def_nc < 4u || max_span == 0u) return plan;

    uint64_t u_min = 0u, u_max = 0u;
    int64_t  s_min = 0,  s_max = 0;
    bool first = true;
    for (uint32_t i = 0u; i < inst->switch_case_count; ++i) {
        if (pir_branch_target_equal(&inst->switch_cases[i].target, &inst->targets[0])) continue;
        uint64_t uv = pir_switch_case_u64(&inst->switch_cases[i], inst->ty);
        int64_t  sv = pir_switch_case_s64(&inst->switch_cases[i], inst->ty);
        if (first || uv < u_min) u_min = uv;
        if (first || uv > u_max) u_max = uv;
        if (first || sv < s_min) s_min = sv;
        if (first || sv > s_max) s_max = sv;
        first = false;
    }
    if (first) return plan;

    uint64_t u_diff = u_max - u_min;
    uint64_t s_diff = (uint64_t)s_max - (uint64_t)s_min;
    uint64_t max_lim = (uint64_t)non_def_nc * (uint64_t)max_density_mul + (uint64_t)density_add;
    bool u_ok = allow_unsigned && (u_diff < (uint64_t)max_span) && ((u_diff + 1u) <= max_lim);
    bool s_ok = (s_diff < (uint64_t)max_span) && ((s_diff + 1u) <= max_lim);

    if (u_ok && (!s_ok || u_diff <= s_diff)) {
        plan.use_jtable = true;
        plan.use_signed = false;
        plan.min_val    = (int64_t)u_min;
        plan.span       = (uint32_t)(u_diff + 1u);
    } else if (s_ok) {
        plan.use_jtable = true;
        plan.use_signed = true;
        plan.min_val    = s_min;
        plan.span       = (uint32_t)(s_diff + 1u);
    }
    return plan;
}

PirSwitchPlan pir_target_plan_switch(const PirTargetSpec *target, const PirInst *inst) {
    PirSwitchPlan empty;
    memset(&empty, 0, sizeof(empty));
    if (!target || !inst || inst->op != PIR_OP_SWITCH || !target->caps.has_switch) return empty;

    uint32_t nc = inst->switch_case_count;
    if (nc < 4u) return empty;

    /* Reject range cases and collect non-default cases to count coalesced ranges. */
    bool any_edge_args = (inst->targets[0].arg_count > 0u);
    SwKeyTarget *kts = (SwKeyTarget *)malloc((size_t)nc * sizeof(SwKeyTarget));
    if (!kts) abort();
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < nc; ++i) {
        if (inst->switch_cases[i].is_range) {
            free(kts);
            return empty;
        }
        if (inst->switch_cases[i].target.arg_count > 0u) any_edge_args = true;
        if (pir_branch_target_equal(&inst->switch_cases[i].target, &inst->targets[0])) continue;
        kts[n].key = pir_switch_case_u64(&inst->switch_cases[i], inst->ty);
        kts[n].bt  = &inst->switch_cases[i].target;
        n++;
    }
    if (n < 4u) {
        free(kts);
        return empty;
    }

    /* Count coalesced contiguous same-target intervals: <=3 intervals always beat a jump table. */
    qsort(kts, n, sizeof(SwKeyTarget), cmp_sw_key_target);
    uint32_t nr = 1u;
    uint64_t prev_key = kts[0].key;
    const PirBranchTarget *prev_bt = kts[0].bt;
    for (uint32_t i = 1u; i < n; ++i) {
        if (kts[i].key == prev_key) continue;
        if (prev_key != UINT64_MAX && kts[i].key == prev_key + 1u &&
            pir_branch_target_equal(kts[i].bt, prev_bt)) {
            prev_key = kts[i].key;
            continue;
        }
        nr++;
        prev_key = kts[i].key;
        prev_bt  = kts[i].bt;
    }
    free(kts);
    if (nr < 4u) return empty;

    bool is_i64 = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I64);
    bool allow_unsigned = false;
    bool allow_i64      = false;
    bool allow_eargs    = true;
    uint32_t max_span   = 256u;
    uint32_t mul        = (n >= 6u) ? 10u : 4u;
    uint32_t add        = 0u;
    uint32_t large_span = 0u;

    switch (target->arch) {
        case PIR_ARCH_ARM64:
        case PIR_ARCH_X86_64:
            allow_unsigned = true;
            allow_i64      = true;
            break;
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64:
            allow_unsigned = false;
            allow_i64      = true;
            if (n < 6u) { mul = 6u; add = 8u; }
            break;
        case PIR_ARCH_PPC64:
            allow_unsigned = false;
            allow_i64      = true;
            allow_eargs    = false;
            break;
        case PIR_ARCH_S390X:
        case PIR_ARCH_SPARC64:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_M68K:
            allow_unsigned = true;
            allow_i64      = false;
            large_span     = 1025u;
            break;
        case PIR_ARCH_I386:
        case PIR_ARCH_ARM32:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1:
        case PIR_ARCH_XTENSA:
            allow_unsigned = false;
            allow_i64      = false;
            break;
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_MIPS32:
            allow_unsigned = false;
            allow_i64      = false;
            max_span       = 128u;
            mul            = 128u;
            break;
        case PIR_ARCH_MIPS64:
            allow_unsigned = false;
            allow_i64      = true;
            max_span       = 128u;
            mul            = 128u;
            break;
        case PIR_ARCH_AVR:
            allow_unsigned = false;
            allow_i64      = false;
            max_span       = 128u;
            mul            = 3u;
            break;
        case PIR_ARCH_MSP430:
            allow_unsigned = false;
            allow_i64      = false;
            max_span       = 256u;
            mul            = 4u;
            add            = 2u;
            break;
        case PIR_ARCH_PIC18:
        case PIR_ARCH_PIC16:
            allow_unsigned = true;
            allow_i64      = false;
            max_span       = 128u;
            mul            = 4u;
            add            = 2u;
            break;
        case PIR_ARCH_I8051:
            /* 8051 JMP @A+DPTR over 3-byte LJMP entries supports up to 85 entries (85*3 = 255). */
            allow_unsigned = true;
            allow_i64      = false;
            max_span       = 85u;
            mul            = 4u;
            add            = 2u;
            break;
        case PIR_ARCH_Z80:
            /* Z80 indexed 16-bit jump table in .rodata (HL = table[idx*2]; JP (HL)). */
            allow_unsigned = true;
            allow_i64      = false;
            max_span       = 128u;
            mul            = 4u;
            add            = 2u;
            break;
        case PIR_ARCH_STM8:
            /* STM8 indexed 16-bit jump table in Flash .rodata (SLLW X; LDW X, (tbl, X); JP (X)). */
            allow_unsigned = true;
            allow_i64      = false;
            max_span       = 128u;
            mul            = 4u;
            add            = 2u;
            break;
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
            /* 6502/65C02 indexed 16-bit jump table via 8-bit X (idx*2 <= 254 -> max 128 entries). */
            allow_unsigned = true;
            allow_i64      = false;
            max_span       = 128u;
            mul            = 4u;
            add            = 2u;
            break;
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_I8086:
        case PIR_ARCH_PIC24:
            /* 65816/i8086/PIC24 native 16-bit indexed jump table supports up to 256 entries. */
            allow_unsigned = true;
            allow_i64      = false;
            max_span       = 256u;
            mul            = 4u;
            add            = 2u;
            break;
        case PIR_ARCH_UNKNOWN:
            return empty;
    }

    if (is_i64 && !allow_i64) return empty;
    if (any_edge_args && !allow_eargs) return empty;

    PirSwitchPlan plan = eval_jtable_bounds(inst, allow_unsigned, n, max_span, mul, add);
    if (!plan.use_jtable && large_span > max_span) {
        plan = eval_jtable_bounds(inst, allow_unsigned, n, large_span, 2u, 16u);
    }
    return plan;
}

bool pir_target_has_shared_jtable(const PirTargetSpec *target) {
    if (!target) return false;
    switch (target->arch) {
        /* Backends emitting out-of-line labeled jump tables once per MJTable
         * in BOTH assembly and direct object emission (safe to share jtable_id
         * across multiple MI_*_SWITCH_TBL sites in the same MFunc). */
        case PIR_ARCH_ARM64:
        case PIR_ARCH_X86_64:
        case PIR_ARCH_RV64:
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_LOONGARCH64:
        case PIR_ARCH_PPC64:
        case PIR_ARCH_PPC32:
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_MIPS64:
        case PIR_ARCH_S390X:
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_SPARC64:
        case PIR_ARCH_M68K:
        case PIR_ARCH_I386:
        case PIR_ARCH_AVR:
        case PIR_ARCH_STM8:
        case PIR_ARCH_Z80:
        case PIR_ARCH_I8086:
        case PIR_ARCH_PIC18:
            return true;
        /* Backends emitting inline jump tables immediately after the dispatch
         * branch instruction (cannot share a single jtable_id label). */
        case PIR_ARCH_ARM32:
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1:
        case PIR_ARCH_XTENSA:
        case PIR_ARCH_MSP430:
        case PIR_ARCH_MOS6502:
        case PIR_ARCH_MOS65C02:
        case PIR_ARCH_MOS65816:
        case PIR_ARCH_I8051:
        case PIR_ARCH_PIC16:
        case PIR_ARCH_PIC24:
        case PIR_ARCH_UNKNOWN:
            return false;
    }
    return false;
}
