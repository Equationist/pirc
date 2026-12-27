/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "target/target.h"
#include "target/abi.h"
#include "lower/lower.h"
#include "opt/opt.h"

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

/* Core ISA / backend capability flags on PirArchDesc.cap_flags */
enum {
    CAP_BE         = 1u << 0,
    CAP_BARE       = 1u << 1,
    CAP_MUL_WIDE   = 1u << 2,
    CAP_ADD_CARRY  = 1u << 3,
    CAP_OVF_OPS    = 1u << 4,
    CAP_BITOPS     = 1u << 5,
    CAP_HW_FP      = 1u << 6,
    CAP_HW_DIV     = 1u << 7,
    CAP_TRAP_IF    = 1u << 8,
    CAP_TAILCALL   = 1u << 9,
    CAP_FABS_FSQRT = 1u << 10,
    CAP_FMA        = 1u << 11,
    CAP_VEC_FMA    = 1u << 12,
    CAP_ROUND_FP   = 1u << 13,
    CAP_FMIN_FMAX  = 1u << 14,
    CAP_ROT        = 1u << 15,
    CAP_BITREV     = 1u << 16,
    CAP_FAST_UNAL  = 1u << 17,
    CAP_POPCNT64   = 1u << 18,
    CAP_VEC_FABS   = 1u << 19,
    CAP_NO_VEC_F32 = 1u << 20,
    CAP_NO_CMOV    = 1u << 21,
    CAP_NO_MUL32   = 1u << 22
};

/* ABI / optimizer / lowering property flags on PirArchDesc.opt_flags */
enum {
    OPT_BYVAL_SIZE        = 1u << 0,
    OPT_SRET_X8           = 1u << 1,
    OPT_SRET_RAX          = 1u << 2,
    OPT_SEXT_I32          = 1u << 3,
    OPT_SIGNED_I32_CMP    = 1u << 4,
    OPT_ADDR_HOIST        = 1u << 5,
    OPT_SCALED_MEM        = 1u << 6,
    OPT_BASE_IDX_DISP     = 1u << 7,
    OPT_FREE_SUB0         = 1u << 8,
    OPT_EXT_I32           = 1u << 9,
    OPT_SHARED_JTABLE     = 1u << 10,
    OPT_GROUP_WORDS       = 1u << 11,
    OPT_BYTE_PTR_IV_SR    = 1u << 12,
    OPT_NO_FUNC_RELOC_OFF = 1u << 13
};

enum {
    SWF_UNSIGNED = 1u << 0,
    SWF_I64      = 1u << 1,
    SWF_NO_EARGS = 1u << 2
};

typedef enum {
    TLS_NONE = 0,
    TLS_NON_BARE,
    TLS_ALWAYS
} PirTlsMode;

typedef enum {
    STORE_IMM_NONE = 0,
    STORE_IMM_ZERO,
    STORE_IMM_I16,
    STORE_IMM_I32
} PirStoreImmMode;

typedef enum {
    MEM_DISP_NONE = 0,
    MEM_DISP_RANGE,
    MEM_DISP_ARM64,
    MEM_DISP_THUMB2,
    MEM_DISP_ARM32,
    MEM_DISP_SCALED,
    MEM_DISP_AVR
} PirMemDispKind;

typedef struct {
    PirMemDispKind kind;
    int32_t        min_off;
    int32_t        max_off;
} PirMemDispCfg;

typedef struct {
    uint16_t max_span;
    uint16_t large_span;
    uint8_t  mul_small;
    uint8_t  mul_large;
    uint8_t  add_small;
    uint8_t  add_large;
    uint8_t  flags;
} PirSwitchCfg;

typedef bool (*PirAbiParamFn)(const PirModule *mod, const PirTargetSpec *target,
                              const PirParamDecl *pd, PirAbiRegState *st,
                              PirAbiArgInfo *out);
typedef bool (*PirAbiRetbufFn)(const PirModule *mod, const PirTargetSpec *target,
                               PirType agg_ty, PirAbiArgInfo *out);

typedef struct {
    PirAbiParamFn  param;
    PirAbiRetbufFn retbuf;
} PirAbiOps;

typedef struct {
    PirArch         arch;
    uint32_t        valid_os_mask;
    uint8_t         ptr_bytes;
    uint8_t         va_list_size;
    uint8_t         va_list_align;
    uint16_t        max_simd_bits;
    uint8_t         max_int_bits;
    uint8_t         alloc_gpr;
    uint8_t         alloc_fpr;
    uint8_t         max_ret_regs;
    uint8_t         abi_max_multi_ret_regs;
    uint8_t         max_alloca_align;
    uint8_t         readonly_addrspace;
    uint16_t        vec_i64_mul_min_bits;
    uint16_t        unsigned_add_sub_imm_max;
    uint8_t         max_stride2_vec_bytes; /* 0 = no cap beyond max_simd_bits/8 */
    PirTlsMode      tls_mode;
    PirStoreImmMode store_imm_mode;
    uint32_t        cap_flags;
    uint32_t        opt_flags;
    PirMemDispCfg   mem_disp;
    int32_t         ptr_add_imm_min;
    int32_t         ptr_add_imm_max;
    PirSwitchCfg    sw_cfg;
    PirAbiParamFn   abi_param;
    PirAbiRetbufFn  abi_retbuf;
    const char     *canon_arch;
    const char     *rt_arch;
} PirArchDesc;

#define MDISP_NONE            { MEM_DISP_NONE,   0,            0 }
#define MDISP_RANGE(lo, hi)   { MEM_DISP_RANGE,  (lo),         (hi) }
#define MDISP_ARM64           { MEM_DISP_ARM64,  0,            0 }
#define MDISP_THUMB2          { MEM_DISP_THUMB2, 0,            0 }
#define MDISP_ARM32           { MEM_DISP_ARM32,  0,            0 }
#define MDISP_SCALED(hi)      { MEM_DISP_SCALED, 0,            (hi) }
#define MDISP_AVR             { MEM_DISP_AVR,    0,            0 }

#define SWCFG_U64        { 256u, 1024u,   4u,   3u, 0u, 0u, SWF_UNSIGNED | SWF_I64 }
#define SWCFG_RV64       { 256u, 1024u,   6u,   3u, 8u, 0u, SWF_I64 }
#define SWCFG_PPC64      { 256u, 1024u,   4u,   3u, 0u, 0u, SWF_I64 | SWF_NO_EARGS }
#define SWCFG_LARGE_U32  { 256u, 1025u,   4u,   3u, 0u, 0u, SWF_UNSIGNED }
#define SWCFG_STD32      { 256u,  512u,   4u,   3u, 0u, 0u, 0u }
#define SWCFG_THUMB2     { 256u,  512u,   4u,  10u, 0u, 0u, 0u }
#define SWCFG_RISC32     { 128u,  512u, 128u, 128u, 0u, 0u, 0u }
#define SWCFG_MIPS64     { 128u, 1024u, 128u, 128u, 0u, 0u, SWF_I64 }
#define SWCFG_AVR        { 128u,    0u,   3u,   3u, 0u, 0u, 0u }
#define SWCFG_MSP430     { 256u,    0u,   4u,   4u, 2u, 2u, 0u }
#define SWCFG_MCU_U128   { 128u,    0u,   4u,   4u, 2u, 2u, SWF_UNSIGNED }
#define SWCFG_MCU_U85    {  85u,    0u,   4u,   4u, 2u, 2u, SWF_UNSIGNED }
#define SWCFG_MCU_U256   { 256u,    0u,   4u,   4u, 2u, 2u, SWF_UNSIGNED }

static const PirArchDesc ARCH_TABLE[] = {
    [PIR_ARCH_X86_64] = {
        .arch = PIR_ARCH_X86_64,
        .valid_os_mask = OS_LIN | OS_MAC | OS_WIN | OS_UEFI | OS_BSDS | OS_DFLY | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 24u, .va_list_align = 8u,
        .max_simd_bits = 128u, .max_int_bits = 64u, .alloc_gpr = 12u, .alloc_fpr = 14u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .vec_i64_mul_min_bits = 512u, .max_stride2_vec_bytes = 32u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_I32,
        .cap_flags = CAP_MUL_WIDE | CAP_ADD_CARRY | CAP_OVF_OPS | CAP_BITOPS |
                     CAP_HW_FP | CAP_HW_DIV | CAP_TRAP_IF | CAP_TAILCALL |
                     CAP_FABS_FSQRT | CAP_ROT | CAP_FAST_UNAL | CAP_VEC_FABS,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SRET_RAX | OPT_SCALED_MEM |
                     OPT_BASE_IDX_DISP | OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-(1 << 28), 1 << 28),
        .ptr_add_imm_min = INT32_MIN, .ptr_add_imm_max = INT32_MAX,
        .sw_cfg = SWCFG_U64,
        .abi_param = pir_abi_sysv_x64_param, .abi_retbuf = pir_abi_sysv_x64_retbuf,
        .canon_arch = "x86_64", .rt_arch = ""
    },
    [PIR_ARCH_ARM64] = {
        .arch = PIR_ARCH_ARM64,
        .valid_os_mask = OS_LIN | OS_MAC | OS_WIN | OS_UEFI | OS_BSDS | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 32u, .va_list_align = 8u,
        .max_simd_bits = 128u, .max_int_bits = 64u, .alloc_gpr = 25u, .alloc_fpr = 29u,
        .max_ret_regs = 4u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 16u,
        .unsigned_add_sub_imm_max = 4095u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_MUL_WIDE | CAP_ADD_CARRY | CAP_OVF_OPS | CAP_BITOPS |
                     CAP_HW_FP | CAP_HW_DIV | CAP_TRAP_IF | CAP_TAILCALL |
                     CAP_FABS_FSQRT | CAP_FMA | CAP_VEC_FMA | CAP_ROUND_FP |
                     CAP_FMIN_FMAX | CAP_ROT | CAP_BITREV | CAP_FAST_UNAL |
                     CAP_POPCNT64 | CAP_VEC_FABS,
        .opt_flags = OPT_SRET_X8 | OPT_SCALED_MEM | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_ARM64,
        .ptr_add_imm_min = -256, .ptr_add_imm_max = 32760,
        .sw_cfg = SWCFG_U64,
        .abi_param = pir_abi_aapcs64_param, .abi_retbuf = pir_abi_aapcs64_retbuf,
        .canon_arch = "aarch64", .rt_arch = ""
    },
    [PIR_ARCH_RV64] = {
        .arch = PIR_ARCH_RV64,
        .valid_os_mask = OS_LIN | OS_BSDS | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 8u, .va_list_align = 8u,
        .max_simd_bits = 0u, .max_int_bits = 64u, .alloc_gpr = 23u, .alloc_fpr = 29u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .vec_i64_mul_min_bits = 128u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_MUL_WIDE | CAP_OVF_OPS | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_FMA | CAP_VEC_FABS | CAP_NO_CMOV,
        .opt_flags = OPT_SEXT_I32 | OPT_SIGNED_I32_CMP | OPT_ADDR_HOIST |
                     OPT_FREE_SUB0 | OPT_EXT_I32 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-2048, 2047),
        .ptr_add_imm_min = -2048, .ptr_add_imm_max = 2047,
        .sw_cfg = SWCFG_RV64,
        .abi_param = pir_abi_riscv_param, .abi_retbuf = pir_abi_riscv_retbuf,
        .canon_arch = "riscv64", .rt_arch = "runtime/pir_rt_rv64.c"
    },
    [PIR_ARCH_PPC64] = {
        .arch = PIR_ARCH_PPC64,
        .valid_os_mask = OS_LIN | OS_FBSD | OS_OBSD | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 8u, .va_list_align = 8u,
        .max_simd_bits = 128u, .max_int_bits = 64u, .alloc_gpr = 24u, .alloc_fpr = 28u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 8u, .max_alloca_align = 16u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BARE | CAP_MUL_WIDE | CAP_BITOPS | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_FMA | CAP_VEC_FMA | CAP_ROT |
                     CAP_FAST_UNAL | CAP_POPCNT64 | CAP_VEC_FABS,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SIGNED_I32_CMP | OPT_ADDR_HOIST |
                     OPT_FREE_SUB0 | OPT_EXT_I32 | OPT_SHARED_JTABLE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_RANGE(-32768, 32767),
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_PPC64,
        .abi_param = pir_abi_ppc64_param, .abi_retbuf = pir_abi_ppc64_retbuf,
        .canon_arch = "powerpc64le", .rt_arch = "runtime/pir_rt_ppc64.c"
    },
    [PIR_ARCH_SPARC64] = {
        .arch = PIR_ARCH_SPARC64,
        .valid_os_mask = OS_LIN | OS_BSDS | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 8u, .va_list_align = 8u,
        .max_simd_bits = 0u, .max_int_bits = 64u, .alloc_gpr = 17u, .alloc_fpr = 13u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 8u, .max_alloca_align = 16u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_BE | CAP_BARE | CAP_HW_FP | CAP_HW_DIV | CAP_FABS_FSQRT,
        .opt_flags = OPT_SIGNED_I32_CMP | OPT_ADDR_HOIST | OPT_FREE_SUB0 |
                     OPT_EXT_I32 | OPT_SHARED_JTABLE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_RANGE(-4096, 4091),
        .ptr_add_imm_min = -4096, .ptr_add_imm_max = 4095,
        .sw_cfg = SWCFG_LARGE_U32,
        .abi_param = pir_abi_sparc64_param, .abi_retbuf = pir_abi_sparc64_retbuf,
        .canon_arch = "sparc64", .rt_arch = "runtime/pir_rt_sparc64.c"
    },
    [PIR_ARCH_MIPS64] = {
        .arch = PIR_ARCH_MIPS64,
        .valid_os_mask = OS_LIN | OS_BSDS | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 8u, .va_list_align = 8u,
        .max_simd_bits = 0u, .max_int_bits = 64u, .alloc_gpr = 19u, .alloc_fpr = 28u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .vec_i64_mul_min_bits = 128u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_BE | CAP_BARE | CAP_MUL_WIDE | CAP_BITOPS | CAP_HW_FP |
                     CAP_HW_DIV | CAP_FABS_FSQRT | CAP_ROT | CAP_VEC_FABS,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SRET_RAX | OPT_SEXT_I32 | OPT_SIGNED_I32_CMP |
                     OPT_ADDR_HOIST | OPT_FREE_SUB0 | OPT_EXT_I32 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-32768, 32767),
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MIPS64,
        .abi_param = pir_abi_mips64_param, .abi_retbuf = pir_abi_mips64_retbuf,
        .canon_arch = "mips64", .rt_arch = "runtime/pir_rt_mips64.c"
    },
    [PIR_ARCH_LOONGARCH64] = {
        .arch = PIR_ARCH_LOONGARCH64,
        .valid_os_mask = OS_LIN | OS_OBSD | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 8u, .va_list_align = 8u,
        .max_simd_bits = 128u, .max_int_bits = 64u, .alloc_gpr = 21u, .alloc_fpr = 25u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .vec_i64_mul_min_bits = 128u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_BARE | CAP_MUL_WIDE | CAP_OVF_OPS | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_ROT | CAP_VEC_FABS | CAP_NO_CMOV,
        .opt_flags = OPT_SEXT_I32 | OPT_SIGNED_I32_CMP | OPT_ADDR_HOIST |
                     OPT_FREE_SUB0 | OPT_EXT_I32 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-2048, 2047),
        .ptr_add_imm_min = -2048, .ptr_add_imm_max = 2047,
        .sw_cfg = SWCFG_RV64,
        .abi_param = pir_abi_riscv_param, .abi_retbuf = pir_abi_riscv_retbuf,
        .canon_arch = "loongarch64", .rt_arch = "runtime/pir_rt_loongarch64.c"
    },
    [PIR_ARCH_S390X] = {
        .arch = PIR_ARCH_S390X,
        .valid_os_mask = OS_LIN | OS_BARE,
        .ptr_bytes = 8u, .va_list_size = 32u, .va_list_align = 8u,
        .max_simd_bits = 128u, .max_int_bits = 64u, .alloc_gpr = 10u, .alloc_fpr = 13u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 1u, .max_alloca_align = 8u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BE | CAP_BARE | CAP_MUL_WIDE | CAP_BITOPS | CAP_HW_FP |
                     CAP_HW_DIV | CAP_FABS_FSQRT | CAP_FMA | CAP_VEC_FMA | CAP_ROT |
                     CAP_FAST_UNAL | CAP_POPCNT64 | CAP_VEC_FABS | CAP_NO_VEC_F32,
        .opt_flags = OPT_SIGNED_I32_CMP | OPT_FREE_SUB0 | OPT_EXT_I32 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-524288, 524287),
        .ptr_add_imm_min = -524288, .ptr_add_imm_max = 524287,
        .sw_cfg = SWCFG_LARGE_U32,
        .abi_param = pir_abi_s390x_param, .abi_retbuf = pir_abi_s390x_retbuf,
        .canon_arch = "s390x", .rt_arch = "runtime/pir_rt_s390x.c"
    },
    [PIR_ARCH_I386] = {
        .arch = PIR_ARCH_I386,
        .valid_os_mask = OS_LIN | OS_BSDS | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 4u, .alloc_fpr = 5u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_I32,
        .cap_flags = CAP_MUL_WIDE | CAP_ADD_CARRY | CAP_OVF_OPS | CAP_BITOPS |
                     CAP_HW_FP | CAP_HW_DIV | CAP_FABS_FSQRT | CAP_ROT | CAP_FAST_UNAL,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SRET_RAX | OPT_SCALED_MEM |
                     OPT_BASE_IDX_DISP | OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-(1 << 28), 1 << 28),
        .ptr_add_imm_min = INT32_MIN, .ptr_add_imm_max = INT32_MAX,
        .sw_cfg = SWCFG_STD32,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "i386", .rt_arch = "runtime/pir_rt_i386.c"
    },
    [PIR_ARCH_ARM32] = {
        .arch = PIR_ARCH_ARM32,
        .valid_os_mask = OS_LIN | OS_BSDS | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 9u, .alloc_fpr = 13u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 8u,
        .unsigned_add_sub_imm_max = 4095u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_MUL_WIDE | CAP_BITOPS | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_ROT | CAP_FAST_UNAL,
        .opt_flags = OPT_ADDR_HOIST | OPT_SCALED_MEM | OPT_FREE_SUB0 | OPT_GROUP_WORDS,
        .mem_disp = MDISP_ARM32,
        .ptr_add_imm_min = -4095, .ptr_add_imm_max = 4095,
        .sw_cfg = SWCFG_STD32,
        .abi_param = pir_abi_arm32_param, .abi_retbuf = pir_abi_arm32_retbuf,
        .canon_arch = "armv7", .rt_arch = "runtime/pir_rt_arm32.c"
    },
    [PIR_ARCH_THUMB2] = {
        .arch = PIR_ARCH_THUMB2,
        .valid_os_mask = OS_LIN | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 10u, .alloc_fpr = 13u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 8u,
        .unsigned_add_sub_imm_max = 4095u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_MUL_WIDE | CAP_OVF_OPS | CAP_BITOPS | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_FMA | CAP_ROT | CAP_FAST_UNAL,
        .opt_flags = OPT_ADDR_HOIST | OPT_SCALED_MEM | OPT_FREE_SUB0 |
                     OPT_GROUP_WORDS | OPT_BYTE_PTR_IV_SR,
        .mem_disp = MDISP_THUMB2,
        .ptr_add_imm_min = -255, .ptr_add_imm_max = 4095,
        .sw_cfg = SWCFG_THUMB2,
        .abi_param = pir_abi_arm32_param, .abi_retbuf = pir_abi_arm32_retbuf,
        .canon_arch = "thumbv7em", .rt_arch = "runtime/pir_rt_thumb2.c"
    },
    [PIR_ARCH_RV32] = {
        .arch = PIR_ARCH_RV32,
        .valid_os_mask = OS_LIN | OS_NBSD | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 23u, .alloc_fpr = 29u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_MUL_WIDE | CAP_OVF_OPS | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_FMA | CAP_NO_CMOV,
        .opt_flags = OPT_ADDR_HOIST | OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-2048, 2047),
        .ptr_add_imm_min = -2048, .ptr_add_imm_max = 2047,
        .sw_cfg = SWCFG_RISC32,
        .abi_param = pir_abi_riscv_param, .abi_retbuf = pir_abi_riscv_retbuf,
        .canon_arch = "riscv32", .rt_arch = "runtime/pir_rt_rv32.c"
    },
    [PIR_ARCH_PPC32] = {
        .arch = PIR_ARCH_PPC32,
        .valid_os_mask = OS_LIN | OS_BSDS | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 12u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 24u, .alloc_fpr = 28u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BE | CAP_MUL_WIDE | CAP_BITOPS | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FMA | CAP_ROT | CAP_NO_CMOV,
        .opt_flags = OPT_ADDR_HOIST | OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-32768, 32767),
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_RISC32,
        .abi_param = pir_abi_ppc32_param, .abi_retbuf = pir_abi_ppc32_retbuf,
        .canon_arch = "powerpc", .rt_arch = "runtime/pir_rt_ppc32.c"
    },
    [PIR_ARCH_MIPS32] = {
        .arch = PIR_ARCH_MIPS32,
        .valid_os_mask = OS_LIN | OS_FBSD | OS_NBSD | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 19u, .alloc_fpr = 13u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 16u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_BE | CAP_BARE | CAP_MUL_WIDE | CAP_BITOPS | CAP_HW_FP |
                     CAP_HW_DIV | CAP_FABS_FSQRT | CAP_ROT,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SRET_RAX | OPT_ADDR_HOIST |
                     OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-32768, 32767),
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_RISC32,
        .abi_param = pir_abi_mips32_param, .abi_retbuf = pir_abi_mips32_retbuf,
        .canon_arch = "mips", .rt_arch = "runtime/pir_rt_mips32.c"
    },
    [PIR_ARCH_SPARC32] = {
        .arch = PIR_ARCH_SPARC32,
        .valid_os_mask = OS_LIN | OS_NBSD | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 17u, .alloc_fpr = 13u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 8u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_BE | CAP_BARE | CAP_MUL_WIDE | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_NO_CMOV,
        .opt_flags = OPT_SRET_X8 | OPT_ADDR_HOIST | OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-4096, 4091),
        .ptr_add_imm_min = -4096, .ptr_add_imm_max = 4095,
        .sw_cfg = SWCFG_LARGE_U32,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "sparc", .rt_arch = "runtime/pir_rt_sparc32.c"
    },
    [PIR_ARCH_M68K] = {
        .arch = PIR_ARCH_M68K,
        .valid_os_mask = OS_LIN | OS_NBSD | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 5u, .alloc_fpr = 5u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 4u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_I32,
        .cap_flags = CAP_BE | CAP_BARE | CAP_MUL_WIDE | CAP_HW_FP | CAP_HW_DIV |
                     CAP_FABS_FSQRT | CAP_ROT | CAP_NO_CMOV,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SCALED_MEM | OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-32768, 32767),
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_LARGE_U32,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "m68k", .rt_arch = "runtime/pir_rt_m68k.pir"
    },
    [PIR_ARCH_XTENSA] = {
        .arch = PIR_ARCH_XTENSA,
        .valid_os_mask = OS_LIN | OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 9u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 16u,
        .tls_mode = TLS_NON_BARE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BARE | CAP_HW_DIV,
        .opt_flags = OPT_FREE_SUB0,
        .mem_disp = MDISP_SCALED(255),
        .ptr_add_imm_min = -128, .ptr_add_imm_max = 1020,
        .sw_cfg = SWCFG_STD32,
        .abi_param = pir_abi_xtensa_param, .abi_retbuf = pir_abi_xtensa_retbuf,
        .canon_arch = "xtensa", .rt_arch = "runtime/pir_rt_xtensa.pir"
    },
    [PIR_ARCH_RV32EC] = {
        .arch = PIR_ARCH_RV32EC,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 7u, .alloc_fpr = 0u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 4u,
        .tls_mode = TLS_ALWAYS, .store_imm_mode = STORE_IMM_ZERO,
        .cap_flags = CAP_BARE | CAP_NO_CMOV | CAP_NO_MUL32,
        .opt_flags = OPT_FREE_SUB0 | OPT_SHARED_JTABLE,
        .mem_disp = MDISP_RANGE(-2048, 2047),
        .ptr_add_imm_min = -2048, .ptr_add_imm_max = 2047,
        .sw_cfg = SWCFG_RISC32,
        .abi_param = pir_abi_riscv_param, .abi_retbuf = pir_abi_riscv_retbuf,
        .canon_arch = "riscv32ec", .rt_arch = "runtime/pir_rt_rv32ec.c"
    },
    [PIR_ARCH_THUMB1] = {
        .arch = PIR_ARCH_THUMB1,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 4u, .va_list_size = 4u, .va_list_align = 4u,
        .max_simd_bits = 0u, .max_int_bits = 32u, .alloc_gpr = 7u, .alloc_fpr = 0u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 8u,
        .unsigned_add_sub_imm_max = 255u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BARE | CAP_OVF_OPS | CAP_ROT | CAP_NO_CMOV,
        .opt_flags = OPT_ADDR_HOIST | OPT_FREE_SUB0 | OPT_GROUP_WORDS,
        .mem_disp = MDISP_SCALED(31),
        .ptr_add_imm_min = 0, .ptr_add_imm_max = 124,
        .sw_cfg = SWCFG_STD32,
        .abi_param = pir_abi_arm32_param, .abi_retbuf = pir_abi_arm32_retbuf,
        .canon_arch = "thumbv6m", .rt_arch = "runtime/pir_rt_thumb1.c"
    },
    [PIR_ARCH_AVR] = {
        .arch = PIR_ARCH_AVR,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 1u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 11u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 1u,
        .readonly_addrspace = 1u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BARE | CAP_MUL_WIDE,
        .opt_flags = OPT_SHARED_JTABLE | OPT_GROUP_WORDS | OPT_NO_FUNC_RELOC_OFF,
        .mem_disp = MDISP_AVR,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_AVR,
        .abi_param = pir_abi_avr_param, .abi_retbuf = pir_abi_avr_retbuf,
        .canon_arch = "avr", .rt_arch = "runtime/pir_rt_avr.c"
    },
    [PIR_ARCH_MSP430] = {
        .arch = PIR_ARCH_MSP430,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 8u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_RANGE(-32768, 32767),
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MSP430,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "msp430", .rt_arch = "runtime/pir_rt_msp430.c"
    },
    [PIR_ARCH_PIC18] = {
        .arch = PIR_ARCH_PIC18,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 8u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 8u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BARE | CAP_MUL_WIDE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SHARED_JTABLE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U128,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "pic18", .rt_arch = "runtime/pir_rt_pic.pir"
    },
    [PIR_ARCH_PIC16] = {
        .arch = PIR_ARCH_PIC16,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 8u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 8u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_NONE,
        .cap_flags = CAP_BARE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U128,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "pic16", .rt_arch = "runtime/pir_rt_pic.pir"
    },
    [PIR_ARCH_I8051] = {
        .arch = PIR_ARCH_I8051,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 11u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE | CAP_MUL_WIDE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U85,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "i8051", .rt_arch = "runtime/pir_rt_i8051.pir"
    },
    [PIR_ARCH_Z80] = {
        .arch = PIR_ARCH_Z80,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 10u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SHARED_JTABLE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U128,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "z80", .rt_arch = "runtime/pir_rt_z80.pir"
    },
    [PIR_ARCH_STM8] = {
        .arch = PIR_ARCH_STM8,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 11u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BE | CAP_BARE | CAP_MUL_WIDE | CAP_HW_DIV,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SHARED_JTABLE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U128,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "stm8", .rt_arch = "runtime/pir_rt_stm8.pir"
    },
    [PIR_ARCH_MOS6502] = {
        .arch = PIR_ARCH_MOS6502,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 11u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U128,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "mos6502", .rt_arch = "runtime/pir_rt_mos65.pir"
    },
    [PIR_ARCH_MOS65C02] = {
        .arch = PIR_ARCH_MOS65C02,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 11u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U128,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "mos65c02", .rt_arch = "runtime/pir_rt_mos65.pir"
    },
    [PIR_ARCH_MOS65816] = {
        .arch = PIR_ARCH_MOS65816,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 11u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE,
        .opt_flags = OPT_BYVAL_SIZE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U256,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "mos65816", .rt_arch = "runtime/pir_rt_mos65.pir"
    },
    [PIR_ARCH_I8086] = {
        .arch = PIR_ARCH_I8086,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 4u, .alloc_fpr = 0u,
        .max_ret_regs = 2u, .abi_max_multi_ret_regs = 2u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE | CAP_MUL_WIDE | CAP_ADD_CARRY | CAP_OVF_OPS |
                     CAP_HW_DIV | CAP_ROT | CAP_NO_CMOV,
        .opt_flags = OPT_BYVAL_SIZE | OPT_SHARED_JTABLE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U256,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "i8086", .rt_arch = "runtime/pir_rt_mcu16.pir"
    },
    [PIR_ARCH_PIC24] = {
        .arch = PIR_ARCH_PIC24,
        .valid_os_mask = OS_BARE,
        .ptr_bytes = 2u, .va_list_size = 2u, .va_list_align = 2u,
        .max_simd_bits = 0u, .max_int_bits = 16u, .alloc_gpr = 10u, .alloc_fpr = 0u,
        .max_ret_regs = 1u, .abi_max_multi_ret_regs = 4u, .max_alloca_align = 2u,
        .tls_mode = TLS_NONE, .store_imm_mode = STORE_IMM_I16,
        .cap_flags = CAP_BARE | CAP_MUL_WIDE | CAP_BITOPS | CAP_HW_DIV | CAP_ROT,
        .opt_flags = OPT_BYVAL_SIZE | OPT_GROUP_WORDS,
        .mem_disp = MDISP_NONE,
        .ptr_add_imm_min = -32768, .ptr_add_imm_max = 32767,
        .sw_cfg = SWCFG_MCU_U256,
        .abi_param = pir_abi_simple_param, .abi_retbuf = pir_abi_simple_retbuf,
        .canon_arch = "pic24", .rt_arch = "runtime/pir_rt_mcu16.pir"
    },
};

static const PirArchDesc *find_arch_desc(PirArch arch) {
    size_t idx = (size_t)arch;
    if (arch == PIR_ARCH_UNKNOWN || idx >= sizeof(ARCH_TABLE) / sizeof(ARCH_TABLE[0])) {
        return NULL;
    }
    return ARCH_TABLE[idx].arch == arch ? &ARCH_TABLE[idx] : NULL;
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

typedef struct {
    const char *tok;
    PirArch     arch;
    PirArmIsa   arm_isa;
    PirRv32Isa  rv32_isa;
    int8_t      endian_override;
} ArchTokenEntry;

static const ArchTokenEntry ARCH_TOKENS[] = {
    { "x86_64",        PIR_ARCH_X86_64,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "amd64",         PIR_ARCH_X86_64,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "aarch64",       PIR_ARCH_ARM64,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "arm64",         PIR_ARCH_ARM64,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "i386",          PIR_ARCH_I386,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "i486",          PIR_ARCH_I386,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "i586",          PIR_ARCH_I386,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "i686",          PIR_ARCH_I386,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "x86",           PIR_ARCH_I386,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "riscv64",       PIR_ARCH_RV64,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "riscv32ec",     PIR_ARCH_RV32EC,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "rv32ec",        PIR_ARCH_RV32EC,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "riscv32e",      PIR_ARCH_RV32EC,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "rv32e",         PIR_ARCH_RV32EC,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "riscv32imac",   PIR_ARCH_RV32,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_IMAC,     0 },
    { "rv32imac",      PIR_ARCH_RV32,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_IMAC,     0 },
    { "riscv32imafc",  PIR_ARCH_RV32,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_IMAFC,    0 },
    { "rv32imafc",     PIR_ARCH_RV32,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_IMAFC,    0 },
    { "riscv32",       PIR_ARCH_RV32,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "powerpc64le",   PIR_ARCH_PPC64,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT, -1 },
    { "ppc64le",       PIR_ARCH_PPC64,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT, -1 },
    { "powerpc64",     PIR_ARCH_PPC64,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  1 },
    { "ppc64",         PIR_ARCH_PPC64,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  1 },
    { "powerpc",       PIR_ARCH_PPC32,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "ppc",           PIR_ARCH_PPC32,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "ppc32",         PIR_ARCH_PPC32,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "s390x",         PIR_ARCH_S390X,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "loongarch64",   PIR_ARCH_LOONGARCH64, PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "sparc64",       PIR_ARCH_SPARC64,     PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "sparcv9",       PIR_ARCH_SPARC64,     PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "sparc",         PIR_ARCH_SPARC32,     PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "sparcv8",       PIR_ARCH_SPARC32,     PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mips64",        PIR_ARCH_MIPS64,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mips64el",      PIR_ARCH_MIPS64,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT, -1 },
    { "mips",          PIR_ARCH_MIPS32,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mipsel",        PIR_ARCH_MIPS32,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT, -1 },
    { "m68k",          PIR_ARCH_M68K,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "xtensa",        PIR_ARCH_XTENSA,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "armv7",         PIR_ARCH_ARM32,       PIR_ARM_ISA_V7A,      PIR_RV32_ISA_DEFAULT,  0 },
    { "armv7a",        PIR_ARCH_ARM32,       PIR_ARM_ISA_V7A,      PIR_RV32_ISA_DEFAULT,  0 },
    { "arm",           PIR_ARCH_ARM32,       PIR_ARM_ISA_V7A,      PIR_RV32_ISA_DEFAULT,  0 },
    { "armv6",         PIR_ARCH_ARM32,       PIR_ARM_ISA_V6,       PIR_RV32_ISA_DEFAULT,  0 },
    { "armv6k",        PIR_ARCH_ARM32,       PIR_ARM_ISA_V6,       PIR_RV32_ISA_DEFAULT,  0 },
    { "armv6kz",       PIR_ARCH_ARM32,       PIR_ARM_ISA_V6,       PIR_RV32_ISA_DEFAULT,  0 },
    { "armv6j",        PIR_ARCH_ARM32,       PIR_ARM_ISA_V6,       PIR_RV32_ISA_DEFAULT,  0 },
    { "armv5te",       PIR_ARCH_ARM32,       PIR_ARM_ISA_V5TE,     PIR_RV32_ISA_DEFAULT,  0 },
    { "armv5t",        PIR_ARCH_ARM32,       PIR_ARM_ISA_V5TE,     PIR_RV32_ISA_DEFAULT,  0 },
    { "armv4t",        PIR_ARCH_ARM32,       PIR_ARM_ISA_V4T,      PIR_RV32_ISA_DEFAULT,  0 },
    { "thumbv8m.main", PIR_ARCH_THUMB2,      PIR_ARM_ISA_V8M_MAIN, PIR_RV32_ISA_DEFAULT,  0 },
    { "armv8m.main",   PIR_ARCH_THUMB2,      PIR_ARM_ISA_V8M_MAIN, PIR_RV32_ISA_DEFAULT,  0 },
    { "thumbv7em",     PIR_ARCH_THUMB2,      PIR_ARM_ISA_V7EM,     PIR_RV32_ISA_DEFAULT,  0 },
    { "armv7em",       PIR_ARCH_THUMB2,      PIR_ARM_ISA_V7EM,     PIR_RV32_ISA_DEFAULT,  0 },
    { "thumbv7m",      PIR_ARCH_THUMB2,      PIR_ARM_ISA_V7M,      PIR_RV32_ISA_DEFAULT,  0 },
    { "thumbv7",       PIR_ARCH_THUMB2,      PIR_ARM_ISA_V7M,      PIR_RV32_ISA_DEFAULT,  0 },
    { "thumbv8m.base", PIR_ARCH_THUMB1,      PIR_ARM_ISA_V8M_BASE, PIR_RV32_ISA_DEFAULT,  0 },
    { "armv8m.base",   PIR_ARCH_THUMB1,      PIR_ARM_ISA_V8M_BASE, PIR_RV32_ISA_DEFAULT,  0 },
    { "thumbv6m",      PIR_ARCH_THUMB1,      PIR_ARM_ISA_V6M,      PIR_RV32_ISA_DEFAULT,  0 },
    { "armv6m",        PIR_ARCH_THUMB1,      PIR_ARM_ISA_V6M,      PIR_RV32_ISA_DEFAULT,  0 },
    { "avr",           PIR_ARCH_AVR,         PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "msp430",        PIR_ARCH_MSP430,      PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic18",         PIR_ARCH_PIC18,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic18f",        PIR_ARCH_PIC18,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic16",         PIR_ARCH_PIC16,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic16f",        PIR_ARCH_PIC16,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "i8051",         PIR_ARCH_I8051,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mcs51",         PIR_ARCH_I8051,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "8051",          PIR_ARCH_I8051,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "z80",           PIR_ARCH_Z80,         PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "zilog80",       PIR_ARCH_Z80,         PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "z80a",          PIR_ARCH_Z80,         PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "stm8",          PIR_ARCH_STM8,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "stm8s",         PIR_ARCH_STM8,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "stm8l",         PIR_ARCH_STM8,        PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mos6502",       PIR_ARCH_MOS6502,     PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "6502",          PIR_ARCH_MOS6502,     PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mos",           PIR_ARCH_MOS6502,     PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mos65c02",      PIR_ARCH_MOS65C02,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "65c02",         PIR_ARCH_MOS65C02,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "w65c02",        PIR_ARCH_MOS65C02,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "65c02s",        PIR_ARCH_MOS65C02,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "mos65816",      PIR_ARCH_MOS65816,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "65816",         PIR_ARCH_MOS65816,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "w65816",        PIR_ARCH_MOS65816,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "65c816",        PIR_ARCH_MOS65816,    PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "i8086",         PIR_ARCH_I8086,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "8086",          PIR_ARCH_I8086,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "ia16",          PIR_ARCH_I8086,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "i8088",         PIR_ARCH_I8086,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "8088",          PIR_ARCH_I8086,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic24",         PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic24f",        PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic24h",        PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic24e",        PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic24ep",       PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "dspic",         PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "dspic30",       PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "dspic30f",      PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "dspic33",       PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "dspic33f",      PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "dspic33e",      PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
    { "pic30",         PIR_ARCH_PIC24,       PIR_ARM_ISA_DEFAULT,  PIR_RV32_ISA_DEFAULT,  0 },
};

static bool match_arch_token(const char *tok, PirArch *arch_out, PirArmIsa *arm_isa_out,
                             PirRv32Isa *rv32_isa_out, int *endian_override) {
    *endian_override = 0;
    *arm_isa_out     = PIR_ARM_ISA_DEFAULT;
    *rv32_isa_out    = PIR_RV32_ISA_DEFAULT;
    for (size_t i = 0u; i < sizeof(ARCH_TOKENS) / sizeof(ARCH_TOKENS[0]); ++i) {
        if (strcmp(tok, ARCH_TOKENS[i].tok) == 0) {
            *arch_out        = ARCH_TOKENS[i].arch;
            *arm_isa_out     = ARCH_TOKENS[i].arm_isa;
            *rv32_isa_out    = ARCH_TOKENS[i].rv32_isa;
            *endian_override = (int)ARCH_TOKENS[i].endian_override;
            return true;
        }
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

static void refresh_derived_caps(PirTargetSpec *spec) {
    const PirArchDesc *d = find_arch_desc(spec->arch);
    if (spec->caps.max_simd_bits == 0u) {
        spec->caps.prefer_vec_bits = 0u;
        spec->caps.has_hw_vec_fma  = false;
    } else {
        if (spec->caps.prefer_vec_bits == 0u ||
            spec->caps.prefer_vec_bits > spec->caps.max_simd_bits) {
            spec->caps.prefer_vec_bits = spec->caps.max_simd_bits;
        }
        if (spec->arch == PIR_ARCH_X86_64 && spec->caps.has_hw_fma) {
            spec->caps.has_hw_vec_fma = true;
        }
    }
    if (!spec->caps.has_bitops) {
        spec->caps.has_hw_popcnt64 = false;
    } else if (d != NULL && (d->cap_flags & CAP_POPCNT64) != 0u) {
        spec->caps.has_hw_popcnt64 = true;
    }
    spec->caps.has_hw_vec_fabs    = (d != NULL && (d->cap_flags & CAP_VEC_FABS) != 0u &&
                                     spec->caps.max_simd_bits >= 128u);
    spec->caps.has_hw_vec_f32     = (spec->caps.max_simd_bits >= 128u &&
                                     (d == NULL || (d->cap_flags & CAP_NO_VEC_F32) == 0u));
    spec->caps.has_hw_vec_i64_mul = (d != NULL && d->vec_i64_mul_min_bits > 0u &&
                                     spec->caps.max_simd_bits >= d->vec_i64_mul_min_bits) ||
                                    (spec->arch == PIR_ARCH_X86_64 &&
                                     spec->caps.max_simd_bits >= 128u &&
                                     spec->caps.has_avx512_vl);
    if (spec->arch == PIR_ARCH_X86_64) {
        bool avx512_vl = (spec->caps.max_simd_bits >= 512u && spec->caps.has_avx512_vl);
        spec->caps.alloc_fpr = !spec->caps.has_hw_fp ? 0u
                             : avx512_vl             ? 30u
                             : (d != NULL ? d->alloc_fpr : 14u);
    }
}

static void populate_target_abi_flags(PirTargetSpec *out, const PirArchDesc *d) {
    out->caps.max_ret_regs        = d->max_ret_regs;
    out->caps.has_trap_if         = (d->cap_flags & CAP_TRAP_IF) != 0u;
    out->caps.has_trap_arith      = true;
    out->caps.has_tailcall        = (d->cap_flags & CAP_TAILCALL) != 0u;
    out->caps.has_hw_fabs_fsqrt   = out->caps.has_hw_fp && (d->cap_flags & CAP_FABS_FSQRT) != 0u;
    out->caps.has_hw_fma          = out->caps.has_hw_fp && (d->cap_flags & CAP_FMA) != 0u;
    out->caps.has_hw_vec_fma      = (d->cap_flags & CAP_VEC_FMA) != 0u &&
                                    out->caps.max_simd_bits > 0u;
    out->caps.has_hw_round_fp     = (d->cap_flags & CAP_ROUND_FP) != 0u;
    out->caps.has_hw_fmin_fmax    = (d->cap_flags & CAP_FMIN_FMAX) != 0u;
    out->caps.has_hw_rot          = (d->cap_flags & CAP_ROT) != 0u;
    out->caps.has_hw_bitrev       = (d->cap_flags & CAP_BITREV) != 0u;

    out->abi_supports_byval_size  = (d->opt_flags & OPT_BYVAL_SIZE) != 0u &&
                                    !(out->arch == PIR_ARCH_X86_64 && pir_os_is_win_abi(out->os));
    out->abi_supports_sret_x8     = (d->opt_flags & OPT_SRET_X8) != 0u;
    out->abi_supports_sret_rax    = (d->opt_flags & OPT_SRET_RAX) != 0u;
    out->abi_max_multi_ret_regs   = d->abi_max_multi_ret_regs;
    out->readonly_addrspace       = d->readonly_addrspace;
    out->forbids_func_reloc_offset = (d->opt_flags & OPT_NO_FUNC_RELOC_OFF) != 0u;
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
            if ((desc_chk->cap_flags & CAP_BARE) == 0u && rv32_isa == PIR_RV32_ISA_DEFAULT) {
                return false;
            }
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
                                                    : ((desc->cap_flags & CAP_BE) != 0u);
    out->va_list_size       = desc->va_list_size;
    out->va_list_align      = desc->va_list_align;
    out->caps.max_simd_bits   = desc->max_simd_bits;
    out->caps.prefer_vec_bits = desc->max_simd_bits;
    out->caps.max_int_bits    = desc->max_int_bits;
    out->caps.has_mul_wide  = (desc->cap_flags & CAP_MUL_WIDE) != 0u;
    out->caps.has_add_carry = (desc->cap_flags & CAP_ADD_CARRY) != 0u;
    out->caps.has_ovf_ops   = (desc->cap_flags & CAP_OVF_OPS) != 0u;
    out->caps.has_bitops    = (desc->cap_flags & CAP_BITOPS) != 0u;
    out->caps.has_switch    = true;
    out->caps.has_hw_fp     = (desc->cap_flags & CAP_HW_FP) != 0u;
    out->caps.has_hw_f64    = out->caps.has_hw_fp;
    out->caps.has_rvc       = (arch == PIR_ARCH_RV32EC);
    out->caps.has_hw_div    = (desc->cap_flags & CAP_HW_DIV) != 0u;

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

    bool fast_unaligned = (desc->cap_flags & CAP_FAST_UNAL) != 0u;
    if (arch == PIR_ARCH_PPC64 && out->is_big_endian) fast_unaligned = false;
    if ((arch == PIR_ARCH_ARM32 || arch == PIR_ARCH_THUMB2) && !pir_arm_has_unaligned(out)) {
        fast_unaligned = false;
    }
    out->caps.has_fast_unaligned    = fast_unaligned;
    out->caps.prefer_sext_i32       = (desc->opt_flags & OPT_SEXT_I32) != 0u;
    out->caps.prefer_signed_i32_cmp = (desc->opt_flags & OPT_SIGNED_I32_CMP) != 0u;
    if ((desc->opt_flags & OPT_ADDR_HOIST) != 0u && out->caps.alloc_gpr > 3u) {
        uint8_t lim = (uint8_t)(out->caps.alloc_gpr - 3u);
        out->caps.addr_hoist_limit = (lim > 10u) ? 10u : lim;
    }

    populate_target_abi_flags(out, desc);
    refresh_derived_caps(out);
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
    } else if (spec->arch == PIR_ARCH_THUMB2 || spec->arch == PIR_ARCH_THUMB1 ||
               spec->arch == PIR_ARCH_ARM32) {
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
    fprintf(out, "prefer_vec_bits=%u\n", (unsigned)pir_target_prefer_vec_bits(spec));
    fprintf(out, "has_hw_fp=%u\n", spec->caps.has_hw_fp ? 1u : 0u);
    fprintf(out, "has_hw_div=%u\n", spec->caps.has_hw_div ? 1u : 0u);
    fprintf(out, "has_hw_fma=%u\n", spec->caps.has_hw_fma ? 1u : 0u);
    fprintf(out, "has_hw_vec_fma=%u\n", spec->caps.has_hw_vec_fma ? 1u : 0u);
    fprintf(out, "has_bmi2=%u\n", spec->caps.has_bmi2 ? 1u : 0u);
    fprintf(out, "has_sse4_1=%u\n", spec->caps.has_sse4_1 ? 1u : 0u);
    fprintf(out, "has_sse4_2=%u\n", spec->caps.has_sse4_2 ? 1u : 0u);
    fprintf(out, "has_bmi1=%u\n", spec->caps.has_bmi1 ? 1u : 0u);
    fprintf(out, "has_lzcnt=%u\n", spec->caps.has_lzcnt ? 1u : 0u);
    fprintf(out, "has_movbe=%u\n", spec->caps.has_movbe ? 1u : 0u);
    fprintf(out, "has_f16c=%u\n", spec->caps.has_f16c ? 1u : 0u);
    fprintf(out, "has_pclmul=%u\n", spec->caps.has_pclmul ? 1u : 0u);
    fprintf(out, "has_avx_vnni=%u\n", spec->caps.has_avx_vnni ? 1u : 0u);
    fprintf(out, "has_avx512_vl=%u\n", spec->caps.has_avx512_vl ? 1u : 0u);
    fprintf(out, "has_avx512_vpopcntdq=%u\n", spec->caps.has_avx512_vpopcntdq ? 1u : 0u);
    fprintf(out, "has_hw_popcnt64=%u\n", spec->caps.has_hw_popcnt64 ? 1u : 0u);
    fprintf(out, "has_hw_round_fp=%u\n", spec->caps.has_hw_round_fp ? 1u : 0u);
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
    for (size_t i = 1u; i < sizeof(ARCH_TABLE) / sizeof(ARCH_TABLE[0]); ++i) {
        const PirArchDesc *d = &ARCH_TABLE[i];
        if (d->arch == PIR_ARCH_UNKNOWN) continue;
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
                sp.arch      = d->arch;
                sp.os        = os;
                sp.ptr_bytes = d->ptr_bytes;
                if ((d->arch == PIR_ARCH_MIPS32 || d->arch == PIR_ARCH_MIPS64) && v == 1) {
                    sp.is_big_endian = false;
                } else if (d->arch == PIR_ARCH_PPC64 && v == 1) {
                    sp.is_big_endian = true;
                } else {
                    sp.is_big_endian = (d->cap_flags & CAP_BE) != 0u;
                }
                if (d->arch == PIR_ARCH_ARM32 || d->arch == PIR_ARCH_THUMB2) {
                    sp.caps.has_hw_fp = (v == 0);
                } else {
                    sp.caps.has_hw_fp = (d->cap_flags & CAP_HW_FP) != 0u;
                }
                char canon[128];
                pir_target_canonical_triple(&sp, canon, sizeof(canon));
                fprintf(out, "%s\n", canon);
            }
        }
    }
    /* Additional ARM & RV32 ISA variants sharing existing families */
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
    return pir_target_from_triple_inner(triple, out);
}

static void pir_target_reset_x64_ext_caps(PirTargetSpec *spec) {
    spec->caps.has_sse4_1           = false;
    spec->caps.has_sse4_2           = false;
    spec->caps.has_bmi1             = false;
    spec->caps.has_bmi2             = false;
    spec->caps.has_lzcnt            = false;
    spec->caps.has_movbe            = false;
    spec->caps.has_f16c             = false;
    spec->caps.has_pclmul           = false;
    spec->caps.has_avx_vnni         = false;
    spec->caps.has_avx512_vl        = false;
    spec->caps.has_avx512_vpopcntdq = false;
    if (spec->arch == PIR_ARCH_X86_64) {
        spec->caps.has_hw_popcnt64 = false;
        spec->caps.has_hw_round_fp = false;
        spec->caps.has_hw_fma      = false;
        spec->caps.has_hw_vec_fma  = false;
    }
}

static void pir_target_apply_x64_v2(PirTargetSpec *spec) {
    if (spec->arch != PIR_ARCH_X86_64) return;
    spec->caps.has_sse4_1      = true;
    spec->caps.has_sse4_2      = true;
    spec->caps.has_hw_popcnt64 = true;
    spec->caps.has_hw_round_fp = true;
}

static void pir_target_apply_x64_v3(PirTargetSpec *spec) {
    if (spec->arch != PIR_ARCH_X86_64) return;
    pir_target_apply_x64_v2(spec);
    if (spec->caps.max_simd_bits > 0u && spec->caps.max_simd_bits < 256u) {
        spec->caps.max_simd_bits = 256u;
    }
    if (spec->caps.prefer_vec_bits > 0u && spec->caps.prefer_vec_bits < 256u &&
        spec->caps.max_simd_bits >= 256u) {
        spec->caps.prefer_vec_bits = 256u;
    }
    spec->caps.has_hw_fma = true;
    if (spec->caps.max_simd_bits >= 128u) {
        spec->caps.has_hw_vec_fma = true;
    }
    spec->caps.has_bmi1  = true;
    spec->caps.has_bmi2  = true;
    spec->caps.has_lzcnt = true;
    spec->caps.has_movbe = true;
    spec->caps.has_f16c  = true;
}

static void pir_target_apply_x64_v4(PirTargetSpec *spec) {
    if (spec->arch != PIR_ARCH_X86_64) return;
    pir_target_apply_x64_v3(spec);
    if (spec->caps.max_simd_bits > 0u) {
        spec->caps.max_simd_bits   = 512u;
        spec->caps.prefer_vec_bits = 256u;
        spec->caps.has_hw_vec_fma  = true;
        spec->caps.has_avx512_vl   = true;
    }
}

#if defined(__x86_64__)
typedef struct {
    bool sse4_1;
    bool sse4_2;
    bool popcnt;
    bool bmi1;
    bool bmi2;
    bool lzcnt;
    bool movbe;
    bool f16c;
    bool pclmul;
    bool fma;
    bool avx;
    bool avx2;
    bool avx512f;
    bool avx512dq;
    bool avx512bw;
    bool avx512vl;
    bool avx512_vnni;
    bool avx512_vpopcntdq;
    bool avx_vnni;
} PirX64HostFeatures;

static void pir_x64_apply_detected_features(PirTargetSpec *spec,
                                            const PirX64HostFeatures *f) {
    if (f->sse4_1) {
        spec->caps.has_sse4_1      = true;
        spec->caps.has_hw_round_fp = true;
    }
    if (f->sse4_2) spec->caps.has_sse4_2      = true;
    if (f->popcnt) spec->caps.has_hw_popcnt64 = true;
    if (f->bmi1)   spec->caps.has_bmi1        = true;
    if (f->bmi2)   spec->caps.has_bmi2        = true;
    if (f->lzcnt)  spec->caps.has_lzcnt       = true;
    if (f->movbe)  spec->caps.has_movbe       = true;
    if (f->pclmul) spec->caps.has_pclmul      = true;
    if (f->avx) {
        if (f->fma) {
            spec->caps.has_hw_fma = true;
            if (spec->caps.max_simd_bits >= 128u) {
                spec->caps.has_hw_vec_fma = true;
            }
        }
        if (f->f16c) {
            spec->caps.has_f16c = true;
        }
        if (f->avx2) {
            if (spec->caps.max_simd_bits > 0u && spec->caps.max_simd_bits < 256u) {
                spec->caps.max_simd_bits = 256u;
            }
            if (spec->caps.prefer_vec_bits > 0u && spec->caps.prefer_vec_bits < 256u &&
                spec->caps.max_simd_bits >= 256u) {
                spec->caps.prefer_vec_bits = 256u;
            }
            if (f->avx_vnni) {
                spec->caps.has_avx_vnni = true;
            }
        }
        if (f->avx512f && f->avx512dq && f->avx512bw && f->avx512vl) {
            if (spec->caps.max_simd_bits > 0u) {
                spec->caps.max_simd_bits   = 512u;
                spec->caps.prefer_vec_bits = 256u;
                spec->caps.has_avx512_vl   = true;
            }
            if (f->avx512_vnni) {
                spec->caps.has_avx_vnni = true;
            }
            if (f->avx512_vpopcntdq) {
                spec->caps.has_avx512_vpopcntdq = true;
            }
        }
    }
}

#if !defined(__CC_PIR__)
static void pir_x64_cpuid(uint32_t leaf, uint32_t subleaf,
                          uint32_t *eax, uint32_t *ebx,
                          uint32_t *ecx, uint32_t *edx) {
    uint32_t a = leaf;
    uint32_t b = 0u;
    uint32_t c = subleaf;
    uint32_t d = 0u;
    __asm__ volatile(
        "cpuid"
        : "+a"(a), "=b"(b), "+c"(c), "=d"(d)
    );
    *eax = a;
    *ebx = b;
    *ecx = c;
    *edx = d;
}

static uint64_t pir_x64_xgetbv0(void) {
    uint32_t lo = 0u;
    uint32_t hi = 0u;
    __asm__ volatile(
        ".byte 0x0f, 0x01, 0xd0" /* xgetbv */
        : "=a"(lo), "=d"(hi)
        : "c"(0u)
    );
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void pir_x64_detect_cpuid(PirX64HostFeatures *f) {
    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    pir_x64_cpuid(0u, 0u, &eax, &ebx, &ecx, &edx);
    uint32_t max_leaf = eax;

    bool osxsave  = false;
    bool has_fma  = false;
    bool has_avx  = false;
    bool has_f16c = false;
    if (max_leaf >= 1u) {
        pir_x64_cpuid(1u, 0u, &eax, &ebx, &ecx, &edx);
        f->pclmul = (ecx & (1u << 1))  != 0u;
        has_fma   = (ecx & (1u << 12)) != 0u;
        f->sse4_1 = (ecx & (1u << 19)) != 0u;
        f->sse4_2 = (ecx & (1u << 20)) != 0u;
        f->movbe  = (ecx & (1u << 22)) != 0u;
        f->popcnt = (ecx & (1u << 23)) != 0u;
        osxsave   = (ecx & (1u << 27)) != 0u;
        has_avx   = (ecx & (1u << 28)) != 0u;
        has_f16c  = (ecx & (1u << 29)) != 0u;
    }

    pir_x64_cpuid(0x80000000u, 0u, &eax, &ebx, &ecx, &edx);
    if (eax >= 0x80000001u) {
        pir_x64_cpuid(0x80000001u, 0u, &eax, &ebx, &ecx, &edx);
        f->lzcnt = (ecx & (1u << 5)) != 0u;
    }

    uint64_t xcr0  = osxsave ? pir_x64_xgetbv0() : 0u;
    bool os_avx    = osxsave && ((xcr0 & UINT64_C(0x6))  == UINT64_C(0x6));
    bool os_avx512 = osxsave && ((xcr0 & UINT64_C(0xE6)) == UINT64_C(0xE6));

    if (os_avx && has_avx) {
        f->avx  = true;
        f->fma  = has_fma;
        f->f16c = has_f16c;
    }

    if (max_leaf >= 7u) {
        pir_x64_cpuid(7u, 0u, &eax, &ebx, &ecx, &edx);
        uint32_t max_subleaf7 = eax;
        f->bmi1 = (ebx & (1u << 3)) != 0u;
        f->bmi2 = (ebx & (1u << 8)) != 0u;
        if (os_avx && has_avx) {
            f->avx2 = (ebx & (1u << 5)) != 0u;
        }
        if (os_avx512 && has_avx) {
            f->avx512f          = (ebx & (1u << 16)) != 0u;
            f->avx512dq         = (ebx & (1u << 17)) != 0u;
            f->avx512bw         = (ebx & (1u << 30)) != 0u;
            f->avx512vl         = (ebx & (1u << 31)) != 0u;
            f->avx512_vnni      = (ecx & (1u << 11)) != 0u;
            f->avx512_vpopcntdq = (ecx & (1u << 14)) != 0u;
        }
        if (max_subleaf7 >= 1u && os_avx && has_avx) {
            pir_x64_cpuid(7u, 1u, &eax, &ebx, &ecx, &edx);
            f->avx_vnni = (eax & (1u << 4)) != 0u;
        }
    }
}
#else
static bool pir_x64_tok_eq(const char *tok, size_t len, const char *lit) {
    size_t l = strlen(lit);
    return len == l && memcmp(tok, lit, l) == 0;
}

static bool pir_x64_detect_proc_cpuinfo(PirX64HostFeatures *f) {
    FILE *fp = fopen("/proc/cpuinfo", "r");
    if (!fp) return false;
    bool found = false;
    char buf[4096];
    while (fgets(buf, (int)sizeof(buf), fp) != NULL) {
        if (strncmp(buf, "flags", 5u) != 0) {
            while (strchr(buf, '\n') == NULL && fgets(buf, (int)sizeof(buf), fp) != NULL) {
            }
            continue;
        }
        const char *p = buf + 5;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p != ':') {
            while (strchr(buf, '\n') == NULL && fgets(buf, (int)sizeof(buf), fp) != NULL) {
            }
            continue;
        }
        ++p;
        found = true;
        for (;;) {
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
            if (*p == '\0') {
                if (strchr(buf, '\n') != NULL) break;
                if (fgets(buf, (int)sizeof(buf), fp) == NULL) break;
                p = buf;
                continue;
            }
            const char *start = p;
            while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
            size_t tlen = (size_t)(p - start);
            if (pir_x64_tok_eq(start, tlen, "sse4_1"))                f->sse4_1 = true;
            else if (pir_x64_tok_eq(start, tlen, "sse4_2"))           f->sse4_2 = true;
            else if (pir_x64_tok_eq(start, tlen, "popcnt"))           f->popcnt = true;
            else if (pir_x64_tok_eq(start, tlen, "bmi1"))             f->bmi1 = true;
            else if (pir_x64_tok_eq(start, tlen, "bmi2"))             f->bmi2 = true;
            else if (pir_x64_tok_eq(start, tlen, "abm") ||
                     pir_x64_tok_eq(start, tlen, "lzcnt"))            f->lzcnt = true;
            else if (pir_x64_tok_eq(start, tlen, "movbe"))            f->movbe = true;
            else if (pir_x64_tok_eq(start, tlen, "f16c"))             f->f16c = true;
            else if (pir_x64_tok_eq(start, tlen, "pclmulqdq"))        f->pclmul = true;
            else if (pir_x64_tok_eq(start, tlen, "fma"))              f->fma = true;
            else if (pir_x64_tok_eq(start, tlen, "avx"))              f->avx = true;
            else if (pir_x64_tok_eq(start, tlen, "avx2"))             f->avx2 = true;
            else if (pir_x64_tok_eq(start, tlen, "avx512f"))          f->avx512f = true;
            else if (pir_x64_tok_eq(start, tlen, "avx512dq"))         f->avx512dq = true;
            else if (pir_x64_tok_eq(start, tlen, "avx512bw"))         f->avx512bw = true;
            else if (pir_x64_tok_eq(start, tlen, "avx512vl"))         f->avx512vl = true;
            else if (pir_x64_tok_eq(start, tlen, "avx512_vnni"))      f->avx512_vnni = true;
            else if (pir_x64_tok_eq(start, tlen, "avx512_vpopcntdq")) f->avx512_vpopcntdq = true;
            else if (pir_x64_tok_eq(start, tlen, "avx_vnni"))         f->avx_vnni = true;
        }
        break;
    }
    fclose(fp);
    return found;
}
#endif
#endif

static void pir_target_apply_native_caps(PirTargetSpec *spec) {
    if (spec->arch == PIR_ARCH_X86_64) {
#if defined(__x86_64__)
        PirX64HostFeatures f;
        memset(&f, 0, sizeof(f));
#if !defined(__CC_PIR__)
        pir_x64_detect_cpuid(&f);
        pir_x64_apply_detected_features(spec, &f);
#else
        if (pir_x64_detect_proc_cpuinfo(&f)) {
            pir_x64_apply_detected_features(spec, &f);
        }
#endif
#endif
    }
}

static bool pir_target_apply_single_cap(PirTargetSpec *spec, const char *tok, size_t len) {
    if (len == 0u) return false;
#define CAP_EQ(lit) (len == sizeof(lit) - 1u && memcmp(tok, (lit), sizeof(lit) - 1u) == 0)
    if (CAP_EQ("default")) {
        pir_target_reset_x64_ext_caps(spec);
        if (spec->arch == PIR_ARCH_X86_64) {
            const PirArchDesc *d = find_arch_desc(spec->arch);
            if (d) {
                spec->caps.max_simd_bits   = d->max_simd_bits;
                spec->caps.prefer_vec_bits = d->max_simd_bits;
            }
        }
        return true;
    }
    if (CAP_EQ("native")) {
        pir_target_apply_native_caps(spec);
        return true;
    }
    if (CAP_EQ("scalar")) {
        spec->caps.max_simd_bits   = 0u;
        spec->caps.prefer_vec_bits = 0u;
        spec->caps.has_hw_vec_fma  = false;
        pir_target_reset_x64_ext_caps(spec);
        return true;
    }
    if (CAP_EQ("avx2")) {
        if (spec->arch == PIR_ARCH_X86_64 && spec->caps.max_simd_bits > 0u) {
            if (spec->caps.max_simd_bits < 256u) {
                spec->caps.max_simd_bits = 256u;
            }
            if (spec->caps.prefer_vec_bits < 256u) {
                spec->caps.prefer_vec_bits = 256u;
            }
        }
        return true;
    }
    if (CAP_EQ("x86-64-v2")) {
        pir_target_apply_x64_v2(spec);
        return true;
    }
    if (CAP_EQ("x86-64-v3")) {
        pir_target_apply_x64_v3(spec);
        return true;
    }
    if (CAP_EQ("x86-64-v4")) {
        pir_target_apply_x64_v4(spec);
        return true;
    }
    if (CAP_EQ("avx512")) {
        pir_target_apply_x64_v4(spec);
        if (spec->arch == PIR_ARCH_X86_64 && spec->caps.max_simd_bits >= 512u) {
            spec->caps.prefer_vec_bits = 512u;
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
    if (CAP_EQ("popcnt")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_hw_popcnt64 = true;
        }
        return true;
    }
    if (CAP_EQ("sse4.1")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_sse4_1      = true;
            spec->caps.has_hw_round_fp = true;
        }
        return true;
    }
    if (CAP_EQ("sse4.2")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_sse4_1      = true;
            spec->caps.has_sse4_2      = true;
            spec->caps.has_hw_popcnt64 = true;
            spec->caps.has_hw_round_fp = true;
        }
        return true;
    }
    if (CAP_EQ("bmi1")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_bmi1 = true;
        }
        return true;
    }
    if (CAP_EQ("bmi2")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_bmi2 = true;
        }
        return true;
    }
    if (CAP_EQ("lzcnt")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_lzcnt = true;
        }
        return true;
    }
    if (CAP_EQ("movbe")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_movbe = true;
        }
        return true;
    }
    if (CAP_EQ("f16c")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_f16c = true;
        }
        return true;
    }
    if (CAP_EQ("pclmul")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_pclmul = true;
        }
        return true;
    }
    if (CAP_EQ("avxvnni")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_avx_vnni = true;
        }
        return true;
    }
    if (CAP_EQ("avx512vl")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_avx512_vl = true;
        }
        return true;
    }
    if (CAP_EQ("avx512vnni")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_avx_vnni  = true;
            spec->caps.has_avx512_vl = true;
        }
        return true;
    }
    if (CAP_EQ("avx512vpopcntdq")) {
        if (spec->arch == PIR_ARCH_X86_64) {
            spec->caps.has_avx512_vpopcntdq = true;
        }
        return true;
    }
    if (CAP_EQ("rvv")) {
        if (spec->arch == PIR_ARCH_RV64) {
            if (spec->caps.max_simd_bits < 128u) spec->caps.max_simd_bits = 128u;
            if (spec->caps.prefer_vec_bits < 128u) spec->caps.prefer_vec_bits = 128u;
            spec->caps.has_hw_vec_fma = true;
        }
        return true;
    }
    if (CAP_EQ("rvv256")) {
        if (spec->arch == PIR_ARCH_RV64) {
            if (spec->caps.max_simd_bits < 256u) spec->caps.max_simd_bits = 256u;
            if (spec->caps.prefer_vec_bits < 256u) spec->caps.prefer_vec_bits = 256u;
            spec->caps.has_hw_vec_fma = true;
        }
        return true;
    }
    if (CAP_EQ("rvv512")) {
        if (spec->arch == PIR_ARCH_RV64) {
            spec->caps.max_simd_bits   = 512u;
            spec->caps.prefer_vec_bits = 512u;
            spec->caps.has_hw_vec_fma  = true;
        }
        return true;
    }
    if (CAP_EQ("msa")) {
        if (spec->arch == PIR_ARCH_MIPS64) {
            spec->caps.max_simd_bits   = 128u;
            spec->caps.prefer_vec_bits = 128u;
        }
        return true;
    }
    if (CAP_EQ("vsx")) {
        if (spec->arch == PIR_ARCH_PPC64) {
            spec->caps.max_simd_bits   = 128u;
            spec->caps.prefer_vec_bits = 128u;
            spec->caps.has_hw_vec_fma  = true;
        }
        return true;
    }
    if (CAP_EQ("vx")) {
        if (spec->arch == PIR_ARCH_S390X) {
            spec->caps.max_simd_bits   = 128u;
            spec->caps.prefer_vec_bits = 128u;
            spec->caps.has_hw_vec_fma  = true;
        }
        return true;
    }
    if (CAP_EQ("lsx")) {
        if (spec->arch == PIR_ARCH_LOONGARCH64) {
            spec->caps.max_simd_bits   = 128u;
            spec->caps.prefer_vec_bits = 128u;
        }
        return true;
    }
    if (CAP_EQ("notraparith")) {
        spec->caps.has_trap_arith = false;
        return true;
    }
    if (CAP_EQ("minimal")) {
        spec->caps.max_simd_bits   = 0u;
        spec->caps.prefer_vec_bits = 0u;
        spec->caps.has_hw_vec_fma = false;
        spec->caps.has_hw_fma     = false;
        spec->caps.has_bmi2       = false;
        spec->caps.has_mul_wide   = false;
        spec->caps.has_add_carry  = false;
        spec->caps.has_ovf_ops    = false;
        spec->caps.has_trap_arith = false;
        spec->caps.has_bitops     = false;
        spec->caps.has_switch     = false;
        pir_target_reset_x64_ext_caps(spec);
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
    refresh_derived_caps(spec);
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

static bool pir_abi_lookup_ops(const PirTargetSpec *target, PirAbiOps *ops) {
    if (!target) return false;
    if (target->arch == PIR_ARCH_X86_64 && pir_os_is_win_abi(target->os)) {
        ops->param  = pir_abi_win64_param;
        ops->retbuf = pir_abi_win64_retbuf;
        return true;
    }
    const PirArchDesc *d = find_arch_desc(target->arch);
    if (!d || !d->abi_param || !d->abi_retbuf) return false;
    ops->param  = d->abi_param;
    ops->retbuf = d->abi_retbuf;
    return true;
}

bool pir_abi_classify_param(const PirModule *mod, const PirTargetSpec *target,
                            const PirParamDecl *pd, PirAbiRegState *st,
                            PirAbiArgInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    PirAbiOps ops;
    if (!pir_abi_lookup_ops(target, &ops)) return false;
    return ops.param(mod, target, pd, st, out);
}

bool pir_abi_classify_retbuf_ex(const PirModule *mod, const PirTargetSpec *target,
                                PirType agg_ty, bool is_variadic, PirAbiArgInfo *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!target) return false;
    if (is_variadic && (target->arch == PIR_ARCH_THUMB2 ||
                        target->arch == PIR_ARCH_THUMB1 ||
                        target->arch == PIR_ARCH_ARM32)) {
        return pir_abi_arm32_retbuf_ex(mod, target, agg_ty, true, out);
    }
    PirAbiOps ops;
    if (!pir_abi_lookup_ops(target, &ops)) return false;
    return ops.retbuf(mod, target, agg_ty, out);
}

bool pir_abi_classify_retbuf(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, PirAbiArgInfo *out) {
    return pir_abi_classify_retbuf_ex(mod, target, agg_ty, false, out);
}

void pir_abi_set_hidden_sret_cabi(const PirTargetSpec *target, uint64_t size,
                                  uint32_t align, PirCabiRetInfo *out) {
    memset(out, 0, sizeof(*out));
    if (!target) return;
    if (target->abi_supports_sret_x8) {
        out->kind = PIR_CABI_RET_SRET_X8;
        if (target->arch == PIR_ARCH_SPARC32) {
            out->agg_size  = size;
            out->agg_align = align;
        }
    } else if (target->abi_supports_sret_rax) {
        out->kind = PIR_CABI_RET_SRET_RAX;
    }
}

uint32_t pir_target_max_native_alloca_align(const PirTargetSpec *target) {
    if (!target) return 16u;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d ? (uint32_t)d->max_alloca_align : 16u;
}

uint32_t pir_target_ptr_align(const PirTargetSpec *spec) {
    if (!spec) return 8u;
    if (spec->arch == PIR_ARCH_AVR) return 1u;
    return spec->ptr_bytes > 0u ? (uint32_t)spec->ptr_bytes : 8u;
}

bool pir_target_has_native_tls(const PirTargetSpec *target) {
    if (!target) return true;
    if (target->os == PIR_OS_UEFI) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    if (!d) return true;
    if (target->arch == PIR_ARCH_ARM32 &&
        (target->arm_isa == PIR_ARM_ISA_V4T ||
         target->arm_isa == PIR_ARM_ISA_V5TE ||
         target->arm_isa == PIR_ARM_ISA_V6)) {
        return false;
    }
    switch (d->tls_mode) {
        case TLS_NONE:     return false;
        case TLS_NON_BARE: return target->os != PIR_OS_BAREMETAL;
        case TLS_ALWAYS:   return true;
    }
    return true;
}

bool pir_target_has_hw_cmov(const PirTargetSpec *target) {
    if (!target) return true;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d == NULL || (d->cap_flags & CAP_NO_CMOV) == 0u;
}

bool pir_target_has_scaled_indexed_mem(const PirTargetSpec *target) {
    if (!target) return true;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d != NULL && (d->opt_flags & OPT_SCALED_MEM) != 0u;
}

bool pir_target_mem_disp_fits(const PirTargetSpec *target, int64_t off,
                              uint32_t mem_bytes, bool is_fp,
                              uint32_t align, uint16_t addrspace) {
    if (mem_bytes == 0u) return false;
    if (!target) return off >= -256 && off <= 255;
    if ((target->arch == PIR_ARCH_THUMB2 || target->arch == PIR_ARCH_ARM32) &&
        is_fp && align > 0u && align < 4u) {
        return false;
    }
    if (mem_bytes > 1u && align > 0u && align < mem_bytes &&
        !target->caps.has_fast_unaligned) {
        return false;
    }
    const PirArchDesc *d = find_arch_desc(target->arch);
    if (!d) return target->ptr_bytes >= 4u && off >= -256 && off <= 255;
    switch (d->mem_disp.kind) {
        case MEM_DISP_RANGE:
            return off >= (int64_t)d->mem_disp.min_off &&
                   off <= (int64_t)d->mem_disp.max_off;
        case MEM_DISP_ARM64:
            return (off >= -256 && off <= 255) ||
                   (off >= 0 && (off % (int64_t)mem_bytes) == 0 &&
                    (off / (int64_t)mem_bytes) <= 4095);
        case MEM_DISP_THUMB2:
            if (is_fp) return off >= -1020 && off <= 1020 && (off & 3) == 0;
            return off >= -255 && off <= 4095;
        case MEM_DISP_ARM32:
            if (is_fp) return off >= -1020 && off <= 1020 && (off & 3) == 0;
            if (mem_bytes == 2u) return off >= -255 && off <= 255;
            return off >= -4095 && off <= 4095;
        case MEM_DISP_SCALED:
            return !is_fp && off >= 0 && (off % (int64_t)mem_bytes) == 0 &&
                   (off / (int64_t)mem_bytes) <= (int64_t)d->mem_disp.max_off;
        case MEM_DISP_AVR: {
            if (is_fp || addrspace != 0u || mem_bytes > 64u) return false;
            int64_t hi = (int64_t)(64u - mem_bytes);
            return off >= 0 && off <= hi;
        }
        case MEM_DISP_NONE:
            return target->ptr_bytes >= 4u && off >= -256 && off <= 255;
    }
    return false;
}

bool pir_target_has_base_index_disp_mem(const PirTargetSpec *target) {
    if (!target) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d != NULL && (d->opt_flags & OPT_BASE_IDX_DISP) != 0u;
}

static bool target_t2_is_mod_imm(uint32_t v) {
    if (v <= 0xFFu) return true;
    if ((v & 0xFF00FF00u) == 0u && (v & 0xFFu) == ((v >> 16u) & 0xFFu)) return true;
    if ((v & 0x00FF00FFu) == 0u && ((v >> 8u) & 0xFFu) == ((v >> 24u) & 0xFFu)) return true;
    uint32_t b = v & 0xFFu;
    if (v == (b | (b << 8u) | (b << 16u) | (b << 24u))) return true;
    uint32_t clz = 0u;
    for (uint32_t bit = 31u; bit > 0u; --bit) {
        if ((v & (UINT32_C(1) << bit)) != 0u) break;
        clz++;
    }
    return clz <= 23u && (v & ~(UINT32_C(0xFF000000) >> clz)) == 0u;
}

static bool target_arm32_is_imm12(uint32_t v) {
    for (uint32_t rot = 0u; rot < 32u; rot += 2u) {
        uint32_t r = (rot == 0u) ? v : ((v << rot) | (v >> (32u - rot)));
        if (r <= 0xFFu) return true;
    }
    return false;
}

bool pir_target_imm_fits_op(const PirTargetSpec *target, PirOpcode op,
                            uint32_t bits, int64_t sval, uint64_t uval) {
    if (bits == 0u || bits > 64u) return false;
    uint64_t full_mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t m = uval & full_mask;
    PirArch arch = target ? target->arch : PIR_ARCH_ARM64;
    if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
        (target && target->caps.has_hw_rot && (op == PIR_OP_ROTL || op == PIR_OP_ROTR))) {
        return m < (uint64_t)bits;
    }
    bool is_add  = (op == PIR_OP_ADD || op == PIR_OP_ADD_OVF_S || op == PIR_OP_ADD_OVF_U);
    bool is_sub  = (op == PIR_OP_SUB || op == PIR_OP_SUB_OVF_S || op == PIR_OP_SUB_OVF_U);
    bool is_cmp  = (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U);
    bool is_ucmp = (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_LE_U ||
                    op == PIR_OP_CMP_GT_U || op == PIR_OP_CMP_GE_U);
    bool is_log  = (op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR);
    int64_t sv   = sval;

    switch (arch) {
        case PIR_ARCH_X86_64:
            if (is_add || is_sub || op == PIR_OP_MUL || op == PIR_OP_MUL_OVF_S || is_log || is_cmp) {
                return bits <= 32u || (sv >= INT32_MIN && sv <= INT32_MAX);
            }
            return false;
        case PIR_ARCH_I386:
            if (op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL || is_log || is_cmp) {
                return bits <= 32u || (sv >= INT32_MIN && sv <= INT32_MAX);
            }
            return false;
        case PIR_ARCH_PPC32:
        case PIR_ARCH_PPC64:
            if (is_add || op == PIR_OP_MUL) return sv >= -32768 && sv <= 32767;
            if (is_sub) return sv >= -32767 && sv <= 32768;
            if (op == PIR_OP_AND || op == PIR_OP_OR) return m <= 65535u;
            if (op == PIR_OP_XOR) return m <= 65535u || m == full_mask;
            if (is_cmp) return is_ucmp ? (m <= 65535u) : (sv >= -32768 && sv <= 32767);
            return false;
        case PIR_ARCH_MIPS32:
        case PIR_ARCH_MIPS64:
            if (is_add) return sv >= -32768 && sv <= 32767;
            if (is_sub) return sv >= -32767 && sv <= 32768;
            if (is_log) return m <= 65535u;
            if (is_cmp) return sv >= -32768 && sv <= 32767;
            return false;
        case PIR_ARCH_S390X:
            if (is_add || is_sub || op == PIR_OP_MUL) return sv >= INT32_MIN && sv <= INT32_MAX;
            if (op == PIR_OP_OR || op == PIR_OP_XOR) return m <= 0xFFFFFFFFULL;
            if (op == PIR_OP_AND) return bits <= 32u || (m >> 32u) == 0u || (m >> 32u) == 0xFFFFFFFFULL;
            if (is_cmp) return is_ucmp ? (m <= 0xFFFFFFFFULL) : (sv >= INT32_MIN && sv <= INT32_MAX);
            return false;
        case PIR_ARCH_SPARC32:
        case PIR_ARCH_SPARC64:
            if (is_add || is_sub || is_log || is_cmp) {
                return (bits < 32u && is_log) ? (m <= 4095u) : (sv >= -4096 && sv <= 4095);
            }
            return false;
        case PIR_ARCH_M68K:
            return (is_add || is_sub || is_log || is_cmp) && bits <= 32u;
        case PIR_ARCH_XTENSA:
            if (is_add) return (sv >= -128 && sv <= 127) || ((sv & 255) == 0 && sv >= -32768 && sv <= 32512);
            if (is_sub) return (sv >= -127 && sv <= 128) || ((sv & 255) == 0 && sv >= -32512 && sv <= 32768);
            if (op == PIR_OP_AND) return m >= 1u && m <= 65535u && (m & (m + 1u)) == 0u;
            if (is_cmp) return m == 0u;
            return false;
        case PIR_ARCH_MSP430:
        case PIR_ARCH_AVR:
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
            return (is_add || is_sub || is_log || is_cmp) && bits <= 16u;
        case PIR_ARCH_RV32:
        case PIR_ARCH_RV32EC:
        case PIR_ARCH_RV64:
        case PIR_ARCH_LOONGARCH64:
            if (is_add) return sv >= -2048 && sv <= 2047;
            if (is_sub) return sv >= -2047 && sv <= 2048;
            if (is_log) {
                if (arch == PIR_ARCH_LOONGARCH64) return m <= 4095u;
                return (bits < 32u) ? (m <= 2047u) : (sv >= -2048 && sv <= 2047);
            }
            if (is_cmp) return m == 0u;
            return false;
        case PIR_ARCH_THUMB2: {
            uint32_t v = (uint32_t)m;
            if (is_add || is_sub) return m <= 4095u || target_t2_is_mod_imm(v);
            if (is_cmp) return target_t2_is_mod_imm(v) || (bits == 32u && target_t2_is_mod_imm(0u - v));
            if (op == PIR_OP_AND) {
                return target_t2_is_mod_imm(v) || target_t2_is_mod_imm(~v) ||
                       v == 0xFFFFu || (v > 0u && (v & (v + 1u)) == 0u);
            }
            if (op == PIR_OP_OR)  return target_t2_is_mod_imm(v) || target_t2_is_mod_imm(~v);
            if (op == PIR_OP_XOR) return target_t2_is_mod_imm(v) || (bits == 32u && v == 0xFFFFFFFFu);
            return false;
        }
        case PIR_ARCH_ARM32: {
            uint32_t v = (uint32_t)m;
            if (is_add || is_sub || is_cmp) {
                return target_arm32_is_imm12(v) || (bits == 32u && target_arm32_is_imm12(0u - v));
            }
            if (op == PIR_OP_AND || op == PIR_OP_OR) {
                return target_arm32_is_imm12(v) || target_arm32_is_imm12(~v);
            }
            if (op == PIR_OP_XOR) return target_arm32_is_imm12(v) || (bits == 32u && v == 0xFFFFFFFFu);
            return false;
        }
        case PIR_ARCH_THUMB1:
            if (is_add || is_sub || is_cmp) return m <= 255u;
            if (op == PIR_OP_AND) return m == 0xFFu || m == 0xFFFFu;
            if (op == PIR_OP_XOR) return bits == 32u && (uint32_t)m == 0xFFFFFFFFu;
            return false;
        case PIR_ARCH_ARM64:
        case PIR_ARCH_UNKNOWN:
            if (is_add || is_sub || is_cmp) return m <= 4095u;
            if (is_log) {
                uint32_t wbits = (bits <= 32u) ? 32u : 64u;
                uint64_t full = (wbits == 64u) ? UINT64_MAX : ((UINT64_C(1) << wbits) - 1u);
                uint64_t v = m & full;
                if (v == 0u || v == full) return false;
                uint64_t sum = v + (v & (0u - v));
                return (sum & (sum - 1u)) == 0u;
            }
            return false;
    }
    return false;
}

bool pir_target_ptr_add_imm_fits(const PirTargetSpec *target, int64_t off) {
    const PirArchDesc *d = target ? find_arch_desc(target->arch) : NULL;
    if (!d) return off >= -256 && off <= 32760;
    return off >= (int64_t)d->ptr_add_imm_min && off <= (int64_t)d->ptr_add_imm_max;
}

bool pir_target_store_imm_fits(const PirTargetSpec *target, uint32_t bits, int64_t sval) {
    if (!target || bits == 0u) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    if (!d) return false;
    switch (d->store_imm_mode) {
        case STORE_IMM_NONE: return false;
        case STORE_IMM_ZERO: return sval == 0;
        case STORE_IMM_I16:  return bits <= 16u;
        case STORE_IMM_I32:  return bits <= 32u || (sval >= INT32_MIN && sval <= INT32_MAX);
    }
    return false;
}

bool pir_target_has_hw_mul32(const PirTargetSpec *target) {
    if (!target) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    if (d && (d->cap_flags & CAP_NO_MUL32) != 0u) return false;
    return target->caps.max_int_bits == 0u || target->caps.max_int_bits >= 32u;
}

bool pir_target_has_free_sub_zero_imm(const PirTargetSpec *target) {
    if (!target) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d != NULL && (d->opt_flags & OPT_FREE_SUB0) != 0u;
}

uint32_t pir_target_unsigned_add_sub_imm_max(const PirTargetSpec *target) {
    if (!target) return 0u;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d ? (uint32_t)d->unsigned_add_sub_imm_max : 0u;
}

bool pir_target_uses_group_words(const PirTargetSpec *target) {
    if (!target) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d != NULL && (d->opt_flags & OPT_GROUP_WORDS) != 0u;
}

bool pir_target_prefer_byte_ptr_iv_sr(const PirTargetSpec *target) {
    if (!target) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d != NULL && (d->opt_flags & OPT_BYTE_PTR_IV_SR) != 0u;
}

uint32_t pir_target_max_stride2_vec_bytes(const PirTargetSpec *target) {
    if (!target) return 0u;
    uint32_t max_bytes = (uint32_t)(pir_target_prefer_vec_bits(target) / 8u);
    const PirArchDesc *d = find_arch_desc(target->arch);
    if (d && d->max_stride2_vec_bytes > 0u && max_bytes > (uint32_t)d->max_stride2_vec_bytes) {
        return (uint32_t)d->max_stride2_vec_bytes;
    }
    return max_bytes;
}

bool pir_target_prefer_ptr_iv_sr(const PirTargetSpec *target) {
    if (!target || target->ptr_bytes < 4u || target->caps.alloc_gpr < 9u) {
        return false;
    }
    return !pir_target_has_scaled_indexed_mem(target) || pir_target_prefer_byte_ptr_iv_sr(target);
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
        uint64_t foff = pir_abi_agg_field_offset(agg, i, pos, fl.align, packed);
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
        const PirArchDesc *d = find_arch_desc(target->arch);
        return d != NULL && (d->opt_flags & OPT_EXT_I32) != 0u;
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
            return pir_imm_float_bits(a) == pir_imm_float_bits(b);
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
    const PirArchDesc *d = find_arch_desc(target->arch);
    if (!d) return empty;

    uint32_t nc = inst->switch_case_count;
    if (nc < 4u) return empty;

    /* Reject range cases and collect non-default cases to count coalesced ranges. */
    bool any_edge_args = (inst->targets[0].arg_count > 0u);
    SwKeyTarget stack_kts[32];
    SwKeyTarget *kts = (nc <= 32u)
                       ? stack_kts
                       : (SwKeyTarget *)malloc((size_t)nc * sizeof(SwKeyTarget));
    if (!kts) abort();
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < nc; ++i) {
        if (inst->switch_cases[i].is_range) {
            if (kts != stack_kts) free(kts);
            return empty;
        }
        if (inst->switch_cases[i].target.arg_count > 0u) any_edge_args = true;
        if (pir_branch_target_equal(&inst->switch_cases[i].target, &inst->targets[0])) continue;
        kts[n].key = pir_switch_case_u64(&inst->switch_cases[i], inst->ty);
        kts[n].bt  = &inst->switch_cases[i].target;
        n++;
    }
    if (n < 4u) {
        if (kts != stack_kts) free(kts);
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
    if (kts != stack_kts) free(kts);
    if (nr < 4u) return empty;

    const PirSwitchCfg *sc = &d->sw_cfg;
    bool is_i64         = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I64);
    bool allow_unsigned = (sc->flags & SWF_UNSIGNED) != 0u;
    bool allow_i64      = (sc->flags & SWF_I64) != 0u;
    bool allow_eargs    = (sc->flags & SWF_NO_EARGS) == 0u;
    if (is_i64 && !allow_i64) return empty;
    if (any_edge_args && !allow_eargs) return empty;

    uint32_t mul = (n >= 6u) ? (uint32_t)sc->mul_large : (uint32_t)sc->mul_small;
    uint32_t add = (n >= 6u) ? (uint32_t)sc->add_large : (uint32_t)sc->add_small;
    PirSwitchPlan plan = eval_jtable_bounds(inst, allow_unsigned, n, sc->max_span, mul, add);
    if (!plan.use_jtable && sc->large_span > sc->max_span) {
        /* Medium-large opcode tables (e.g. PCRE2/SQLite/Lua/Duktape dispatchers):
         *  - Always allow tight density (span <= 2*n + 16) up to large_span.
         *  - On 64-bit targets: allow up to 512 entries when n >= 24 with span <= 5*n
         *    (20% density), and up to large_span when n >= 32 with span <= 4*n.
         *  - On 32-bit targets: allow up to large_span (e.g. 512) when n >= 20 with
         *    span <= 4*n (25% density) to accelerate parsers/VMs without ROM bloat. */
        plan = eval_jtable_bounds(inst, allow_unsigned, n, sc->large_span, 2u, 16u);
        if (!plan.use_jtable) {
            if (target->ptr_bytes >= 8u) {
                if (n >= 24u) {
                    uint32_t med_span = (sc->large_span < 512u) ? (uint32_t)sc->large_span : 512u;
                    if (med_span > sc->max_span) {
                        plan = eval_jtable_bounds(inst, allow_unsigned, n, med_span, 5u, 0u);
                    }
                }
                if (!plan.use_jtable && n >= 32u) {
                    plan = eval_jtable_bounds(inst, allow_unsigned, n, sc->large_span, 4u, 0u);
                }
            } else if (target->ptr_bytes >= 4u && n >= 20u) {
                plan = eval_jtable_bounds(inst, allow_unsigned, n, sc->large_span, 4u, 0u);
            }
        }
    }
    return plan;
}

bool pir_target_has_shared_jtable(const PirTargetSpec *target) {
    if (!target) return false;
    const PirArchDesc *d = find_arch_desc(target->arch);
    return d != NULL && (d->opt_flags & OPT_SHARED_JTABLE) != 0u;
}
