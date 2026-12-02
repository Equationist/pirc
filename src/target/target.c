/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "target/target.h"
#include "target/abi.h"
#include "lower/lower.h"

#include <stdlib.h>
#include <string.h>

static PirOs elf_os_from_triple(const char *triple) {
    if (strstr(triple, "freebsd") != NULL) return PIR_OS_FREEBSD;
    if (strstr(triple, "openbsd") != NULL) return PIR_OS_OPENBSD;
    if (strstr(triple, "linux") != NULL)   return PIR_OS_LINUX;
    return PIR_OS_BAREMETAL;
}

static void populate_target_abi_flags(PirTargetSpec *out) {
    if (out->arch == PIR_ARCH_ARM64) {
        out->caps.max_ret_regs = 4u;
    } else if (out->arch == PIR_ARCH_X86_64 ||
               out->arch == PIR_ARCH_RV64 ||
               out->arch == PIR_ARCH_RV32) {
        out->caps.max_ret_regs = 2u;
    } else {
        out->caps.max_ret_regs = 1u;
    }
    out->caps.has_trap_if       = (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64);
    out->caps.has_tailcall      = (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64);
    out->caps.has_hw_fabs_fsqrt = out->caps.has_hw_fp &&
                                  (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64 ||
                                   out->arch == PIR_ARCH_I386  || out->arch == PIR_ARCH_PPC64 ||
                                   out->arch == PIR_ARCH_RV64  || out->arch == PIR_ARCH_RV32 ||
                                   out->arch == PIR_ARCH_MIPS64 || out->arch == PIR_ARCH_MIPS32 ||
                                   out->arch == PIR_ARCH_S390X || out->arch == PIR_ARCH_SPARC64 ||
                                   out->arch == PIR_ARCH_M68K  ||
                                   out->arch == PIR_ARCH_THUMB2 || out->arch == PIR_ARCH_ARM32);
    out->caps.has_hw_fma        = (out->arch == PIR_ARCH_ARM64);
    out->caps.has_hw_round_fp   = (out->arch == PIR_ARCH_ARM64);
    out->caps.has_hw_fmin_fmax  = (out->arch == PIR_ARCH_ARM64);
    out->caps.has_hw_rot        = (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_X86_64 ||
                                   out->arch == PIR_ARCH_THUMB2);
    out->caps.has_hw_bitrev     = (out->arch == PIR_ARCH_ARM64);
    out->abi_supports_byval_size =
        (out->arch == PIR_ARCH_I386 || out->arch == PIR_ARCH_MSP430 ||
         out->arch == PIR_ARCH_PIC18 || out->arch == PIR_ARCH_PIC16 ||
         out->arch == PIR_ARCH_I8051 ||
         out->arch == PIR_ARCH_M68K || out->arch == PIR_ARCH_MIPS32 ||
         out->arch == PIR_ARCH_MIPS64 || out->arch == PIR_ARCH_PPC64 ||
         (out->arch == PIR_ARCH_X86_64 && out->os != PIR_OS_WINDOWS));
    out->abi_supports_sret_x8 =
        (out->arch == PIR_ARCH_ARM64 || out->arch == PIR_ARCH_SPARC32);
    out->abi_supports_sret_rax =
        (out->arch == PIR_ARCH_X86_64 || out->arch == PIR_ARCH_I386 ||
         out->arch == PIR_ARCH_MIPS32 || out->arch == PIR_ARCH_MIPS64);
    if (out->arch == PIR_ARCH_PPC64) {
        out->abi_max_multi_ret_regs = 8u;
    } else if (out->arch == PIR_ARCH_X86_64 || out->arch == PIR_ARCH_I386 ||
               out->arch == PIR_ARCH_RV32 || out->arch == PIR_ARCH_RV64 ||
               out->arch == PIR_ARCH_LOONGARCH64 || out->arch == PIR_ARCH_PPC32) {
        out->abi_max_multi_ret_regs = 2u;
    } else {
        out->abi_max_multi_ret_regs = 4u;
    }
    out->abi_multi_ret_pads_regs =
        (out->arch == PIR_ARCH_RV32 || out->arch == PIR_ARCH_RV64 ||
         out->arch == PIR_ARCH_LOONGARCH64);
    out->abi_multi_ret_allows_partial_fp = (out->arch == PIR_ARCH_X86_64);
    out->readonly_addrspace              = (out->arch == PIR_ARCH_AVR) ? 1u : 0u;
    out->forbids_func_reloc_offset       = (out->arch == PIR_ARCH_AVR);
}

static bool pir_target_from_triple_inner(const char *triple, PirTargetSpec *out) {
    if (!triple || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->triple = triple;
    out->caps.max_int_bits  = 64u;
    out->caps.has_mul_wide  = true;
    out->caps.has_add_carry = true;
    out->caps.has_ovf_ops   = true;
    out->caps.has_bitops    = true;
    out->caps.has_switch    = true;
    out->caps.has_hw_fp     = true;
    out->caps.has_hw_div    = true;

    if (strcmp(triple, "x86_64-unknown-linux-gnu") == 0 ||
        strcmp(triple, "x86_64-linux-gnu") == 0 ||
        strcmp(triple, "x86_64-unknown-freebsd") == 0 ||
        strcmp(triple, "amd64-unknown-freebsd") == 0 ||
        strcmp(triple, "x86_64-freebsd") == 0 ||
        strcmp(triple, "x86_64-unknown-openbsd") == 0 ||
        strcmp(triple, "amd64-unknown-openbsd") == 0 ||
        strcmp(triple, "x86_64-openbsd") == 0 ||
        strcmp(triple, "x86_64-apple-darwin") == 0) {
        out->arch           = PIR_ARCH_X86_64;
        out->os             = strstr(triple, "darwin") ? PIR_OS_MACOS : elf_os_from_triple(triple);
        out->ptr_bytes      = 8u;
        out->is_big_endian  = false;
        out->va_list_size   = 24u;
        out->va_list_align  = 8u;
        out->caps.max_simd_bits = 128u;
        return true;
    }
    if (strcmp(triple, "x86_64-pc-windows-msvc") == 0 ||
        strcmp(triple, "x86_64-w64-mingw32") == 0 ||
        strcmp(triple, "x86_64-pc-windows-gnu") == 0 ||
        strcmp(triple, "x86_64-windows-msvc") == 0 ||
        strcmp(triple, "x86_64-windows-gnu") == 0) {
        out->arch           = PIR_ARCH_X86_64;
        out->os             = PIR_OS_WINDOWS;
        out->ptr_bytes      = 8u;
        out->is_big_endian  = false;
        out->va_list_size   = 8u;
        out->va_list_align  = 8u;
        out->caps.max_simd_bits = 128u;
        return true;
    }
    if (strcmp(triple, "aarch64-pc-windows-msvc") == 0 ||
        strcmp(triple, "aarch64-w64-mingw32") == 0 ||
        strcmp(triple, "aarch64-pc-windows-gnu") == 0 ||
        strcmp(triple, "arm64-pc-windows-msvc") == 0 ||
        strcmp(triple, "aarch64-windows-msvc") == 0 ||
        strcmp(triple, "aarch64-windows-gnu") == 0) {
        out->arch           = PIR_ARCH_ARM64;
        out->os             = PIR_OS_WINDOWS;
        out->ptr_bytes      = 8u;
        out->is_big_endian  = false;
        out->va_list_size   = 8u;
        out->va_list_align  = 8u;
        out->caps.max_simd_bits = 128u;
        return true;
    }
    if (strcmp(triple, "aarch64-unknown-linux-gnu") == 0 ||
        strcmp(triple, "aarch64-linux-gnu") == 0 ||
        strcmp(triple, "aarch64-unknown-freebsd") == 0 ||
        strcmp(triple, "arm64-unknown-freebsd") == 0 ||
        strcmp(triple, "aarch64-freebsd") == 0 ||
        strcmp(triple, "aarch64-unknown-openbsd") == 0 ||
        strcmp(triple, "arm64-unknown-openbsd") == 0 ||
        strcmp(triple, "aarch64-openbsd") == 0) {
        out->arch           = PIR_ARCH_ARM64;
        out->os             = elf_os_from_triple(triple);
        out->ptr_bytes      = 8u;
        out->is_big_endian  = false;
        out->va_list_size   = 32u;
        out->va_list_align  = 8u;
        out->caps.max_simd_bits = 128u;
        return true;
    }
    if (strcmp(triple, "aarch64-apple-darwin") == 0 ||
        strcmp(triple, "arm64-apple-darwin") == 0) {
        out->arch           = PIR_ARCH_ARM64;
        out->os             = PIR_OS_MACOS;
        out->ptr_bytes      = 8u;
        out->is_big_endian  = false;
        out->va_list_size   = 8u;
        out->va_list_align  = 8u;
        out->caps.max_simd_bits = 128u;
        return true;
    }
    if (strcmp(triple, "riscv32-unknown-elf") == 0 ||
        strcmp(triple, "riscv32-unknown-linux-gnu") == 0 ||
        strcmp(triple, "riscv32-linux-gnu") == 0) {
        out->arch               = PIR_ARCH_RV32;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = false;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* RV32M mul + mulh/mulhu (32x32->64) */
        out->caps.has_add_carry = false; /* Flagless ISA */
        out->caps.has_ovf_ops   = false; /* Flagless ISA */
        out->caps.has_bitops    = false; /* Base RV32IMAFD (no Zbb) */
        out->caps.has_switch    = true;
        return true;
    }
    if (strcmp(triple, "riscv64-unknown-elf") == 0 ||
        strcmp(triple, "riscv64-unknown-linux-gnu") == 0 ||
        strcmp(triple, "riscv64-linux-gnu") == 0 ||
        strcmp(triple, "riscv64-unknown-freebsd") == 0 ||
        strcmp(triple, "riscv64-freebsd") == 0 ||
        strcmp(triple, "riscv64-unknown-openbsd") == 0 ||
        strcmp(triple, "riscv64-openbsd") == 0) {
        out->arch               = PIR_ARCH_RV64;
        out->os                 = elf_os_from_triple(triple);
        out->ptr_bytes          = 8u;
        out->is_big_endian      = false;
        out->va_list_size       = 8u;
        out->va_list_align      = 8u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 64u;
        out->caps.has_mul_wide  = true;  /* RV64M mul + mulh/mulhu (64x64->128) */
        out->caps.has_add_carry = false; /* Flagless ISA */
        out->caps.has_ovf_ops   = false; /* Flagless ISA */
        out->caps.has_bitops    = false; /* Base RV64IMAFD (no Zbb) */
        out->caps.has_switch    = true;
        return true;
    }
    if (strcmp(triple, "powerpc-unknown-elf") == 0 ||
        strcmp(triple, "powerpc-unknown-linux-gnu") == 0 ||
        strcmp(triple, "powerpc-linux-gnu") == 0 ||
        strcmp(triple, "ppc32-unknown-elf") == 0) {
        out->arch               = PIR_ARCH_PPC32;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = true;
        out->va_list_size       = 12u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* PPC32 mullw + mulhw/mulhwu (32x32->64) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        return true;
    }
    if (strcmp(triple, "powerpc64le-unknown-linux-gnu") == 0 ||
        strcmp(triple, "powerpc64le-linux-gnu") == 0 ||
        strcmp(triple, "powerpc64le-unknown-freebsd") == 0 ||
        strcmp(triple, "ppc64le-unknown-freebsd") == 0 ||
        strcmp(triple, "powerpc64le-unknown-openbsd") == 0 ||
        strcmp(triple, "ppc64le-unknown-openbsd") == 0 ||
        strcmp(triple, "powerpc64le-unknown-elf") == 0 ||
        strcmp(triple, "powerpc64le-none-elf") == 0 ||
        strcmp(triple, "ppc64le-unknown-linux-gnu") == 0 ||
        strcmp(triple, "ppc64le-unknown-elf") == 0 ||
        strcmp(triple, "powerpc64le") == 0 ||
        strcmp(triple, "ppc64le") == 0) {
        out->arch               = PIR_ARCH_PPC64;
        out->os                 = elf_os_from_triple(triple);
        out->ptr_bytes          = 8u;
        out->is_big_endian      = false;
        out->va_list_size       = 8u;
        out->va_list_align      = 8u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 64u;
        out->caps.has_mul_wide  = true;  /* PPC64 mulld + mulhd/mulhdu (64x64->128) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* POWER8 IEEE-754 hardware FPU (f0..f31) */
        out->caps.has_hw_div    = true;  /* POWER8 hardware divd/divdu/divw/divwu */
        return true;
    }
    if (strcmp(triple, "s390x-unknown-linux-gnu") == 0 ||
        strcmp(triple, "s390x-linux-gnu") == 0 ||
        strcmp(triple, "s390x-unknown-elf") == 0 ||
        strcmp(triple, "s390x-none-elf") == 0 ||
        strcmp(triple, "s390x") == 0) {
        out->arch               = PIR_ARCH_S390X;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 8u;
        out->is_big_endian      = true;
        out->va_list_size       = 32u;
        out->va_list_align      = 8u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 64u;
        out->caps.has_mul_wide  = true;  /* z13 mlgr (64x64->128) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* z13 IEEE-754 binary FP (%f0..%f15) */
        out->caps.has_hw_div    = true;  /* z13 dsgr/dlgr 64-bit hardware div/rem */
        return true;
    }
    if (strcmp(triple, "avr-unknown-elf") == 0 ||
        strcmp(triple, "avr-none-elf") == 0 ||
        strcmp(triple, "avr") == 0) {
        out->arch               = PIR_ARCH_AVR;
        out->os                 = PIR_OS_BAREMETAL;
        out->ptr_bytes          = 2u;
        out->is_big_endian      = false;
        out->va_list_size       = 2u;
        out->va_list_align      = 1u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 16u;
        out->caps.has_mul_wide  = true;  /* Hardware 8x8->16 mul builds 16x16->32 mul_wide */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = false; /* Soft-float legalization (f32->i32, f64->i64) */
        out->caps.has_hw_div    = false; /* Software 16-bit division helpers */
        return true;
    }
    if (strcmp(triple, "msp430-unknown-elf") == 0 ||
        strcmp(triple, "msp430-none-elf") == 0 ||
        strcmp(triple, "msp430") == 0) {
        out->arch               = PIR_ARCH_MSP430;
        out->os                 = PIR_OS_BAREMETAL;
        out->ptr_bytes          = 2u;
        out->is_big_endian      = false;
        out->va_list_size       = 2u;
        out->va_list_align      = 2u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 16u;
        out->caps.has_mul_wide  = false; /* Baseline MSP430 has no HW MPY; i32.c decomposes mul */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = false; /* Soft-float legalization (f32->i32, f64->i64) */
        out->caps.has_hw_div    = false; /* Software 16-bit division helpers */
        return true;
    }
    if (strcmp(triple, "pic18-unknown-elf") == 0 ||
        strcmp(triple, "pic18f-unknown-elf") == 0 ||
        strcmp(triple, "pic18-none-elf") == 0 ||
        strcmp(triple, "pic18") == 0) {
        out->arch               = PIR_ARCH_PIC18;
        out->os                 = PIR_OS_BAREMETAL;
        out->ptr_bytes          = 2u;
        out->is_big_endian      = false;
        out->va_list_size       = 2u;
        out->va_list_align      = 2u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 16u;
        out->caps.has_mul_wide  = true;  /* Single-cycle 8x8->16 MULWF builds 16x16->32 mul_wide */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = false; /* Soft-float legalization (f32->i32, f64->i64) */
        out->caps.has_hw_div    = false; /* Software 16-bit division helpers */
        return true;
    }
    if (strcmp(triple, "pic16-unknown-elf") == 0 ||
        strcmp(triple, "pic16f-unknown-elf") == 0 ||
        strcmp(triple, "pic16-none-elf") == 0 ||
        strcmp(triple, "pic16") == 0) {
        out->arch               = PIR_ARCH_PIC16;
        out->os                 = PIR_OS_BAREMETAL;
        out->ptr_bytes          = 2u;
        out->is_big_endian      = false;
        out->va_list_size       = 2u;
        out->va_list_align      = 2u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 16u;
        out->caps.has_mul_wide  = false; /* Enhanced Mid-Range PIC16F1xxx has no HW multiplier */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = false; /* Soft-float legalization (f32->i32, f64->i64) */
        out->caps.has_hw_div    = false; /* Software 16-bit division helpers */
        return true;
    }
    if (strcmp(triple, "i8051-unknown-elf") == 0 ||
        strcmp(triple, "mcs51-unknown-elf") == 0 ||
        strcmp(triple, "8051-unknown-elf") == 0 ||
        strcmp(triple, "i8051") == 0 ||
        strcmp(triple, "mcs51") == 0 ||
        strcmp(triple, "8051") == 0) {
        out->arch               = PIR_ARCH_I8051;
        out->os                 = PIR_OS_BAREMETAL;
        out->ptr_bytes          = 2u;
        out->is_big_endian      = false;
        out->va_list_size       = 2u;
        out->va_list_align      = 2u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 16u;
        out->caps.has_mul_wide  = true;  /* Hardware 8x8->16 MUL AB builds 16x16->32 mul_wide */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = false; /* Soft-float legalization (f32->i32, f64->i64) */
        out->caps.has_hw_div    = false; /* Software 16-bit division helpers (using 8-bit DIV AB fast path) */
        return true;
    }
    if (strcmp(triple, "m68k-unknown-elf") == 0 ||
        strcmp(triple, "m68k-none-elf") == 0 ||
        strcmp(triple, "m68k-unknown-linux-gnu") == 0 ||
        strcmp(triple, "m68k-linux-gnu") == 0 ||
        strcmp(triple, "m68k") == 0) {
        out->arch               = PIR_ARCH_M68K;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = true;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* M68020+ muls.l / mulu.l (32x32->64) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* M68040 IEEE-754 hardware FPU (%fp0..%fp7) */
        out->caps.has_hw_div    = true;  /* M68020+ divsl.l / divul.l (32/32->32q+32r) */
        return true;
    }
    if (strcmp(triple, "sparc-unknown-elf") == 0 ||
        strcmp(triple, "sparc-none-elf") == 0 ||
        strcmp(triple, "sparcv8-unknown-elf") == 0 ||
        strcmp(triple, "sparc-unknown-linux-gnu") == 0 ||
        strcmp(triple, "sparc-linux-gnu") == 0 ||
        strcmp(triple, "sparc") == 0) {
        out->arch               = PIR_ARCH_SPARC32;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = true;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* SPARCv8 smul/umul + rd %y (32x32->64) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* SPARCv8 IEEE-754 FPU (%f0..%f31) */
        out->caps.has_hw_div    = true;  /* SPARCv8 sdiv/udiv */
        return true;
    }
    if (strcmp(triple, "sparc64-unknown-elf") == 0 ||
        strcmp(triple, "sparc64-none-elf") == 0 ||
        strcmp(triple, "sparcv9-unknown-elf") == 0 ||
        strcmp(triple, "sparc64-unknown-linux-gnu") == 0 ||
        strcmp(triple, "sparc64-linux-gnu") == 0 ||
        strcmp(triple, "sparc64-unknown-freebsd") == 0 ||
        strcmp(triple, "sparc64-unknown-openbsd") == 0 ||
        strcmp(triple, "sparc64") == 0 ||
        strcmp(triple, "sparcv9") == 0) {
        out->arch               = PIR_ARCH_SPARC64;
        out->os                 = elf_os_from_triple(triple);
        out->ptr_bytes          = 8u;
        out->is_big_endian      = true;
        out->va_list_size       = 8u;
        out->va_list_align      = 8u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 64u;
        out->caps.has_mul_wide  = false; /* 64-bit mulx; 128-bit mul lowered via 32-bit halves */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* SPARCv9 IEEE-754 FPU (%f0..%f31) */
        out->caps.has_hw_div    = true;  /* SPARCv9 sdivx/udivx */
        return true;
    }
    if (strcmp(triple, "mips-unknown-elf") == 0 ||
        strcmp(triple, "mips-none-elf") == 0 ||
        strcmp(triple, "mipsel-unknown-elf") == 0 ||
        strcmp(triple, "mipsel-none-elf") == 0 ||
        strcmp(triple, "mips-unknown-linux-gnu") == 0 ||
        strcmp(triple, "mips-linux-gnu") == 0 ||
        strcmp(triple, "mipsel-unknown-linux-gnu") == 0 ||
        strcmp(triple, "mipsel-linux-gnu") == 0 ||
        strcmp(triple, "mips") == 0 ||
        strcmp(triple, "mipsel") == 0) {
        out->arch               = PIR_ARCH_MIPS32;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = (strstr(triple, "mipsel") == NULL);
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* MIPS32r2 mult/multu + mfhi/mflo (32x32->64) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* MIPS32r2 CP1 IEEE-754 FPU ($f0..$f30 even pairs) */
        out->caps.has_hw_div    = true;  /* MIPS32r2 div/divu */
        return true;
    }
    if (strcmp(triple, "mips64-unknown-elf") == 0 ||
        strcmp(triple, "mips64-none-elf") == 0 ||
        strcmp(triple, "mips64el-unknown-elf") == 0 ||
        strcmp(triple, "mips64el-none-elf") == 0 ||
        strcmp(triple, "mips64-unknown-linux-gnu") == 0 ||
        strcmp(triple, "mips64-linux-gnu") == 0 ||
        strcmp(triple, "mips64el-unknown-linux-gnu") == 0 ||
        strcmp(triple, "mips64el-linux-gnu") == 0 ||
        strcmp(triple, "mips64-unknown-freebsd") == 0 ||
        strcmp(triple, "mips64el-unknown-freebsd") == 0 ||
        strcmp(triple, "mips64") == 0 ||
        strcmp(triple, "mips64el") == 0) {
        out->arch               = PIR_ARCH_MIPS64;
        out->os                 = elf_os_from_triple(triple);
        out->ptr_bytes          = 8u;
        out->is_big_endian      = (strstr(triple, "mips64el") == NULL);
        out->va_list_size       = 8u;
        out->va_list_align      = 8u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 64u;
        out->caps.has_mul_wide  = true;  /* MIPS64r2 dmult/dmultu + mfhi/mflo (64x64->128) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* MIPS64r2 CP1 64-bit FPU ($f0..$f31, FR=1) */
        out->caps.has_hw_div    = true;  /* MIPS64r2 ddiv/ddivu */
        return true;
    }
    if (strcmp(triple, "loongarch64-unknown-elf") == 0 ||
        strcmp(triple, "loongarch64-none-elf") == 0 ||
        strcmp(triple, "loongarch64-unknown-linux-gnu") == 0 ||
        strcmp(triple, "loongarch64-linux-gnu") == 0 ||
        strcmp(triple, "loongarch64") == 0) {
        out->arch               = PIR_ARCH_LOONGARCH64;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 8u;
        out->is_big_endian      = false;
        out->va_list_size       = 8u;
        out->va_list_align      = 8u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 64u;
        out->caps.has_mul_wide  = true;  /* LoongArch64 mul.d + mulh.d/mulh.du (64x64->128) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* LoongArch64 LP64D IEEE-754 FPU ($f0..$f31) */
        out->caps.has_hw_div    = true;  /* LoongArch64 div.d/div.du/mod.d/mod.du */
        return true;
    }
    if (strcmp(triple, "thumbv7em-none-eabihf") == 0 ||
        strcmp(triple, "thumbv7em-unknown-eabihf") == 0 ||
        strcmp(triple, "armv7em-none-eabihf") == 0 ||
        strcmp(triple, "thumbv7-unknown-linux-gnueabihf") == 0 ||
        strcmp(triple, "thumbv7em-none-eabi") == 0 ||
        strcmp(triple, "thumbv7m-none-eabi") == 0) {
        bool is_hf = (strstr(triple, "eabihf") != NULL);
        out->arch               = PIR_ARCH_THUMB2;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = false;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* Thumb-2 umull / smull (32x32->64) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = true;  /* Thumb-2 clz, rbit, rev, rev16 */
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = is_hf; /* FPv5-D16 hard-float or soft-float */
        out->caps.has_hw_div    = true;  /* Thumb-2 sdiv / udiv */
        return true;
    }
    if (strcmp(triple, "thumbv6m-none-eabi") == 0 ||
        strcmp(triple, "thumbv6m-unknown-eabi") == 0 ||
        strcmp(triple, "armv6m-none-eabi") == 0 ||
        strcmp(triple, "armv6m-unknown-eabi") == 0 ||
        strcmp(triple, "cortex-m0") == 0) {
        out->arch               = PIR_ARCH_THUMB1;
        out->os                 = PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = false;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = false; /* ARMv6-M has 32x32->32 muls only */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false; /* ARMv6-M lacks clz / rbit */
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = false; /* Cortex-M0 / M0+ is soft-float */
        out->caps.has_hw_div    = false; /* ARMv6-M lacks sdiv / udiv */
        return true;
    }
    if (strcmp(triple, "xtensa-esp32-elf") == 0 ||
        strcmp(triple, "xtensa-unknown-elf") == 0 ||
        strcmp(triple, "xtensa-none-elf") == 0 ||
        strcmp(triple, "xtensa-unknown-linux-gnu") == 0 ||
        strcmp(triple, "xtensa") == 0) {
        out->arch               = PIR_ARCH_XTENSA;
        out->os                 = strstr(triple, "linux") ? PIR_OS_LINUX : PIR_OS_BAREMETAL;
        out->ptr_bytes          = 4u;
        out->is_big_endian      = false;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = false; /* dc232b / portable Xtensa has 32x32->32 mull */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = false;
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = false; /* Portable IEEE-754 soft-float */
        out->caps.has_hw_div    = true;  /* Xtensa quos / quou / rems / remu */
        return true;
    }
    if (strcmp(triple, "armv7-unknown-eabihf") == 0 ||
        strcmp(triple, "armv7-none-eabihf") == 0 ||
        strcmp(triple, "armv7-unknown-linux-gnueabihf") == 0 ||
        strcmp(triple, "armv7a-unknown-linux-gnueabihf") == 0 ||
        strcmp(triple, "arm-unknown-linux-gnueabihf") == 0 ||
        strcmp(triple, "armv7-unknown-freebsd") == 0 ||
        strcmp(triple, "armv7-unknown-freebsd-eabihf") == 0 ||
        strcmp(triple, "arm-unknown-freebsd") == 0 ||
        strcmp(triple, "armv7-unknown-openbsd") == 0 ||
        strcmp(triple, "arm-unknown-openbsd") == 0 ||
        strcmp(triple, "armv7-unknown-eabi") == 0 ||
        strcmp(triple, "armv7-none-eabi") == 0 ||
        strcmp(triple, "arm-unknown-eabi") == 0 ||
        strcmp(triple, "arm-none-eabi") == 0 ||
        strcmp(triple, "armv7-unknown-linux-gnueabi") == 0) {
        bool is_hf = (strstr(triple, "eabihf") != NULL ||
                      strstr(triple, "freebsd") != NULL ||
                      strstr(triple, "openbsd") != NULL);
        out->arch               = PIR_ARCH_ARM32;
        out->os                 = elf_os_from_triple(triple);
        out->ptr_bytes          = 4u;
        out->is_big_endian      = false;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* ARMv7-A umull / smull (32x32->64) */
        out->caps.has_add_carry = false;
        out->caps.has_ovf_ops   = false;
        out->caps.has_bitops    = true;  /* ARMv7-A clz, rbit, rev, rev16 */
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = is_hf; /* VFPv3-D16 hard-float or soft-float */
        out->caps.has_hw_div    = true;  /* ARMv7-A+idiv sdiv / udiv */
        return true;
    }
    if (strcmp(triple, "i386-unknown-elf") == 0 ||
        strcmp(triple, "i686-unknown-elf") == 0 ||
        strcmp(triple, "i386-unknown-linux-gnu") == 0 ||
        strcmp(triple, "i686-unknown-linux-gnu") == 0 ||
        strcmp(triple, "i386-linux-gnu") == 0 ||
        strcmp(triple, "i686-linux-gnu") == 0 ||
        strcmp(triple, "i386-unknown-freebsd") == 0 ||
        strcmp(triple, "i686-unknown-freebsd") == 0 ||
        strcmp(triple, "i386-unknown-openbsd") == 0 ||
        strcmp(triple, "i686-unknown-openbsd") == 0) {
        out->arch               = PIR_ARCH_I386;
        out->os                 = elf_os_from_triple(triple);
        out->ptr_bytes          = 4u;
        out->is_big_endian      = false;
        out->va_list_size       = 4u;
        out->va_list_align      = 4u;
        out->caps.max_simd_bits = 0u;    /* Scalarized SIMD; SSE2 used for scalar f32/f64 */
        out->caps.max_int_bits  = 32u;
        out->caps.has_mul_wide  = true;  /* x86 32-bit mul / imul -> eax:edx */
        out->caps.has_add_carry = true;  /* x86 add/adc/sub/sbb */
        out->caps.has_ovf_ops   = true;  /* x86 jo/jc overflow flags */
        out->caps.has_bitops    = true;  /* x86 bsr/bsf/bswap */
        out->caps.has_switch    = true;
        out->caps.has_hw_fp     = true;  /* SSE2 scalar FP + x87 st(0) C returns */
        out->caps.has_hw_div    = true;  /* x86 32-bit div / idiv */
        return true;
    }
    if (strcmp(triple, "wasm32-unknown-unknown") == 0) {
        out->arch           = PIR_ARCH_CUSTOM;
        out->os             = PIR_OS_BAREMETAL;
        out->ptr_bytes      = 4u;
        out->is_big_endian  = false;
        out->va_list_size   = 4u;
        out->va_list_align  = 4u;
        out->caps.max_simd_bits = 128u;
        return true;
    }
    return false;
}

bool pir_target_from_triple(const char *triple, PirTargetSpec *out) {
    if (!pir_target_from_triple_inner(triple, out)) return false;
    populate_target_abi_flags(out);
    return true;
}

bool pir_target_apply_caps(PirTargetSpec *spec, const char *profile) {
    if (!spec || !profile) {
        return false;
    }
    if (strcmp(profile, "default") == 0) {
        return true;
    }
    if (strcmp(profile, "scalar") == 0) {
        spec->caps.max_simd_bits = 0u;
        return true;
    }
    if (strcmp(profile, "avx2") == 0) {
        if (spec->caps.max_simd_bits > 0u) {
            spec->caps.max_simd_bits = 256u;
        }
        return true;
    }
    if (strcmp(profile, "minimal") == 0) {
        spec->caps.max_simd_bits = 0u;
        spec->caps.has_mul_wide  = false;
        spec->caps.has_add_carry = false;
        spec->caps.has_ovf_ops   = false;
        spec->caps.has_bitops    = false;
        spec->caps.has_switch    = false;
        return true;
    }
    return false;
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
    if (target->os == PIR_OS_WINDOWS) return strcmp(sec, ".bss") == 0;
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
    if (target->os == PIR_OS_WINDOWS) return NULL;
    if (target_is_elf_predefined_sec(sec)) {
        return "ELF predefined/reserved section name cannot be used as custom section";
    }
    for (const char *p = sec; *p; ++p) {
        if (*p == '\\' || *p == '"') return "ELF section name cannot contain backslash or quote";
    }
    return NULL;
}

bool pir_abi_is_pad_only_agg(const PirModule *mod, PirType ty) {
    return pir_agg_is_pad_only(mod, ty);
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
        if (pir_scalar_is_float(elem)) {
            *out_fp = lanes;
        } else {
            *out_gp = lanes;
        }
    } else if (bits <= max_bits) {
        *out_fp = 1u;
    } else {
        *out_fp = (uint32_t)((bits + max_bits - 1u) / max_bits);
    }
}

bool pir_abi_classify_param(const PirModule *mod, const PirTargetSpec *target,
                            const PirParamDecl *pd, PirAbiRegState *st,
                            PirAbiArgInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (target->arch == PIR_ARCH_X86_64 && target->os == PIR_OS_WINDOWS) {
        return pir_abi_win64_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_X86_64) {
        return pir_abi_sysv_x64_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_ARM64) {
        return pir_abi_aapcs64_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_RV32) {
        return pir_abi_rv32_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64) {
        return pir_abi_rv64_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_PPC32) {
        return pir_abi_ppc32_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_PPC64) {
        return pir_abi_ppc64_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_AVR) {
        return pir_abi_avr_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_MSP430) {
        return pir_abi_msp430_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_M68K) {
        return pir_abi_m68k_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_SPARC32) {
        return pir_abi_sparc32_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_SPARC64) {
        return pir_abi_sparc64_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_MIPS32) {
        return pir_abi_mips32_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_MIPS64) {
        return pir_abi_mips64_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_S390X) {
        return pir_abi_s390x_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_THUMB2 || target->arch == PIR_ARCH_THUMB1 ||
        target->arch == PIR_ARCH_ARM32) {
        return pir_abi_arm32_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_I386) {
        return pir_abi_i386_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_XTENSA) {
        return pir_abi_xtensa_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_PIC18 || target->arch == PIR_ARCH_PIC16) {
        return pir_abi_pic_param(mod, target, pd, st, out);
    }
    if (target->arch == PIR_ARCH_I8051) {
        return pir_abi_i8051_param(mod, target, pd, st, out);
    }
    return false;
}

bool pir_abi_classify_retbuf(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, PirAbiArgInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (target->arch == PIR_ARCH_X86_64 && target->os == PIR_OS_WINDOWS) {
        return pir_abi_win64_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_X86_64) {
        return pir_abi_sysv_x64_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_ARM64) {
        return pir_abi_aapcs64_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_RV32) {
        return pir_abi_rv32_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64) {
        return pir_abi_rv64_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_PPC32) {
        return pir_abi_ppc32_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_PPC64) {
        return pir_abi_ppc64_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_AVR) {
        return pir_abi_avr_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_MSP430) {
        return pir_abi_msp430_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_M68K) {
        return pir_abi_m68k_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_SPARC32) {
        return pir_abi_sparc32_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_SPARC64) {
        return pir_abi_sparc64_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_MIPS32) {
        return pir_abi_mips32_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_MIPS64) {
        return pir_abi_mips64_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_S390X) {
        return pir_abi_s390x_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_THUMB2 || target->arch == PIR_ARCH_THUMB1 ||
        target->arch == PIR_ARCH_ARM32) {
        return pir_abi_arm32_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_I386) {
        return pir_abi_i386_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_XTENSA) {
        return pir_abi_xtensa_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_PIC18 || target->arch == PIR_ARCH_PIC16) {
        return pir_abi_pic_retbuf(mod, target, agg_ty, out);
    }
    if (target->arch == PIR_ARCH_I8051) {
        return pir_abi_i8051_retbuf(mod, target, agg_ty, out);
    }
    return false;
}

uint32_t pir_target_max_native_alloca_align(const PirTargetSpec *target) {
    if (!target) return 16u;
    switch (target->arch) {
        case PIR_ARCH_AVR:      return 1u;
        case PIR_ARCH_MSP430:
        case PIR_ARCH_I8051:    return 2u;
        case PIR_ARCH_M68K:     return 4u;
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
        case PIR_ARCH_CUSTOM:
        case PIR_ARCH_UNKNOWN:
            return 16u;
    }
    return 16u;
}

uint32_t pir_i128_align(const PirTargetSpec *target) {
    if (!target) return 16u;
    if (target->arch == PIR_ARCH_AVR) return 1u;
    if (target->arch == PIR_ARCH_MSP430 || target->arch == PIR_ARCH_PIC18 ||
        target->arch == PIR_ARCH_PIC16  || target->arch == PIR_ARCH_I8051) {
        return 2u;
    }
    if (target->arch == PIR_ARCH_S390X) return 8u;
    return 16u;
}

bool pir_abi_ret_uses_hidden_sret(const PirTargetSpec *target, PirType ret_type) {
    if (!target) return false;
    if (ret_type.kind == PIR_TYPE_SCALAR && ret_type.u.scalar == PIR_SCALAR_I128) {
        if (target->arch == PIR_ARCH_X86_64 && target->os == PIR_OS_WINDOWS) return true;
        return target->ptr_bytes <= 4u || target->arch == PIR_ARCH_S390X;
    }
    if (ret_type.kind == PIR_TYPE_VECTOR) {
        uint16_t vbits = pir_vec_bits(ret_type.u.vec);
        uint16_t mbits = target->caps.max_simd_bits;
        if (vbits <= mbits) return false;
        if (target->arch == PIR_ARCH_ARM64) return false; /* ARM64 sret uses x8, not x0..x7 */
        if (target->arch == PIR_ARCH_X86_64 && target->os != PIR_OS_WINDOWS &&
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
    bool     allow_vec;
    bool     allow_union;
    bool     reject_packed;
} HfaCfg;

typedef struct {
    bool     valid;
    bool     has_base;
    PirType  base_ty;
    uint32_t count;
    uint32_t req_align;
    uint64_t offsets[PIR_ABI_MAX_REGS];
} HfaWalkState;

static bool hfa_is_leaf(const PirTargetSpec *target, const HfaCfg *cfg, PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        return ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64;
    }
    if (cfg->allow_vec && ty.kind == PIR_TYPE_VECTOR) {
        uint16_t b = pir_vec_bits(ty.u.vec);
        return (b == 64u || b == 128u) && b <= target->caps.max_simd_bits;
    }
    return false;
}

static bool hfa_leaf_compat(const HfaCfg *cfg, PirType a, PirType b) {
    if (pir_type_eq(a, b)) return true;
    if (cfg->allow_vec && a.kind == PIR_TYPE_VECTOR && b.kind == PIR_TYPE_VECTOR) {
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
        if (ly.align > w->req_align) w->req_align = ly.align;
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
        uint32_t u_align = 1u;
        for (uint32_t i = 0u; i < agg->field_count && w->valid; ++i) {
            PirType fty = agg->fields[i];
            if (hfa_is_zero_len_array(mod, fty)) { w->valid = false; return; }
            if (pir_abi_is_pad_only_agg(mod, fty)) continue;
            has_any = true;
            HfaWalkState mw;
            memset(&mw, 0, sizeof(mw));
            mw.valid     = true;
            mw.base_ty   = pir_type_scalar(PIR_SCALAR_VOID);
            mw.req_align = 1u;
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
            if (mw.req_align > u_align) u_align = mw.req_align;
            if (mw.count > max_cnt) max_cnt = mw.count;
        }
        if (!has_any || !u_has_base || (u_align > 1u && (base_off % u_align) != 0u)) {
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
        if (u_align > w->req_align) w->req_align = u_align;
        if (w->count + max_cnt > cfg->max_elems || w->count + max_cnt > PIR_ABI_MAX_REGS) {
            w->valid = false;
            return;
        }
        PirTypeLayout bl = pir_type_layout(mod, target, u_base);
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
        if (!pir_abi_is_pad_only_agg(mod, fty)) {
            hfa_walk_rec(mod, target, cfg, fty, base_off + foff, packed, depth + 1u, w);
        }
        pos = foff + fl.size;
    }
}

bool pir_abi_walk_hfa(const PirModule *mod, const PirTargetSpec *target,
                      PirType agg_ty, uint32_t max_elems,
                      bool allow_vec, bool allow_union, bool reject_packed,
                      PirAbiHfaInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) return false;

    HfaCfg cfg = { max_elems, allow_vec, allow_union, reject_packed };
    HfaWalkState w;
    memset(&w, 0, sizeof(w));
    w.valid     = true;
    w.base_ty   = pir_type_scalar(PIR_SCALAR_VOID);
    w.req_align = 1u;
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
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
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
    PirAbiRegState st0 = { 0u, 0u };
    out->abi_valid = pir_abi_classify_param(mod, target, &pd, &st0, &out->abi);

    out->is_empty = is_buf &&
                    (out->size == 0u ||
                     (out->abi_valid && out->abi.kind == PIR_ABI_DIRECT && out->abi.reg_count == 0u));

    out->is_indirect = out->abi_valid &&
                       out->abi.kind == PIR_ABI_INDIRECT &&
                       out->abi.stack_byval_size == 0u;
    if (target->arch == PIR_ARCH_RV32 && is_buf && !out->is_empty && out->size > 8u) {
        out->is_indirect = true;
    }
    if ((target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64 ||
         target->arch == PIR_ARCH_SPARC64 || target->arch == PIR_ARCH_THUMB2 ||
         target->arch == PIR_ARCH_THUMB1 || target->arch == PIR_ARCH_ARM32 ||
         target->arch == PIR_ARCH_XTENSA) &&
        is_buf && !out->is_empty && out->size > 16u) {
        out->is_indirect = true;
    }

    bool is_sysv_x64    = (target->arch == PIR_ARCH_X86_64 && target->os != PIR_OS_WINDOWS);
    bool is_aapcs64_lin = (target->arch == PIR_ARCH_ARM64  && target->os != PIR_OS_MACOS && target->os != PIR_OS_WINDOWS);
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

    /* f16 is always legalized to i16 and passed in GP registers, never FP save area. */
    bool is_hw_fp = (out->load_ty.kind == PIR_TYPE_SCALAR &&
                     (out->load_ty.u.scalar == PIR_SCALAR_F32 ||
                      out->load_ty.u.scalar == PIR_SCALAR_F64));
    out->is_hfa = (is_aapcs64_lin && is_buf && !out->is_indirect &&
                   out->abi_valid && out->abi.kind == PIR_ABI_DIRECT && out->abi.fp_used > 0u);
    out->is_fp  = out->is_hfa ||
                  (target->arch == PIR_ARCH_S390X && is_buf && !out->is_indirect &&
                   out->abi_valid && out->abi.kind == PIR_ABI_DIRECT && out->abi.fp_used > 0u) ||
                  (!is_buf && !out->is_indirect &&
                   (is_hw_fp || out->load_ty.kind == PIR_TYPE_VECTOR));

    bool is_win64_a64_v128 = (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_WINDOWS &&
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
            if (target->os == PIR_OS_MACOS && target->caps.max_simd_bits < 256u &&
                !is_buf && out->load_ty.kind == PIR_TYPE_VECTOR && out->size > 16u && mal > 16u) {
                mal = 16u;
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
    } else if ((target->arch == PIR_ARCH_RV64 || target->arch == PIR_ARCH_LOONGARCH64) && !out->is_indirect) {
        /* 64-bit RISC-V / LoongArch64 LP64D: 16B aligned variadic args (i128) align cursor to 16 bytes. */
        if (out->align >= 16u) out->mem_align = 16u;
    }

    out->align_gp16 = (is_aapcs64_lin && !out->is_fp && !out->is_indirect && out->nat_align >= 16u);
}
