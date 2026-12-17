/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_TARGET_ABI_H
#define PIR_TARGET_ABI_H

#include <stdbool.h>
#include <stdint.h>

#include "ir/ir.h"
#include "target/target.h"

#define PIR_ABI_MAX_REGS 8u

typedef enum {
    PIR_ABI_DIRECT = 0,     /* Passed/returned in 1..4 machine scalar/vec regs */
    PIR_ABI_INDIRECT        /* Passed/returned via pointer (caller copy or sret) */
} PirAbiClassKind;

typedef struct {
    PirAbiClassKind kind;
    PirType         regs[PIR_ABI_MAX_REGS];
    uint64_t        reg_offsets[PIR_ABI_MAX_REGS]; /* Explicit byte offset per reg when has_reg_offsets is true */
    bool            has_reg_offsets;
    uint32_t        reg_count;
    uint32_t        gp_used;
    uint32_t        fp_used;
    uint32_t        vec_used;
    uint32_t        pad_gp_before; /* Dummy i64 GP pads (e.g. odd-reg or all-or-nothing spill) */
    uint32_t        pad_fp_before; /* Dummy f64 FP pads (all-or-nothing HFA/HVA spill) */
    uint32_t        stack_align;   /* Stack slot alignment override when spilled (0 = default) */
    uint64_t        stack_byval_size;  /* SysV x64 MEMORY-class inline stack byval size */
    uint32_t        stack_byval_align; /* SysV x64 MEMORY-class inline stack byval alignment */
    bool            force_stack;   /* Force argument onto stack without consuming remaining regs */
} PirAbiArgInfo;

typedef struct {
    uint32_t gp_used;
    uint32_t fp_used;
    uint32_t vec_used;
    bool     is_variadic; /* Callee is variadic (e.g. AAPCS32 Base Standard for all params) */
    bool     is_va_anon;  /* Current param is an anonymous variadic argument after '...' */
} PirAbiRegState;

/* Unified variadic argument plan derived directly from pir_abi_classify_param */
typedef struct {
    PirType       arg_ty;      /* Original va_arg / va_arg_buf type */
    PirType       load_ty;     /* Promoted load type (f32 -> f64 for scalar va_arg) */
    uint64_t      size;        /* Size of load_ty in bytes */
    uint32_t      align;       /* Effective alignment of load_ty in bytes */
    uint32_t      nat_align;   /* Natural alignment of load_ty (ignoring outer _Alignas) */
    PirAbiArgInfo abi;         /* Fresh-state pir_abi_classify_param result */
    bool          abi_valid;   /* Whether pir_abi_classify_param succeeded */
    bool          is_buf;      /* True for va_arg_buf (aggregate), false for scalar/vector */
    bool          promote_f32; /* True when scalar f32 promotes to f64 */
    bool          is_empty;    /* Zero-size or pad-only aggregate (no advance, no copy) */
    bool          is_indirect; /* Passed via hidden pointer (caller copy) */
    bool          is_hfa;      /* AAPCS64 HFA/HVA composite in FP reg save area */
    bool          is_fp;       /* Uses FP reg save area */
    bool          force_mem;   /* Always passed in overflow/stack area, never reg save area */
    bool          split_vec;   /* Oversized vector split into piece-wise va_args */
    uint64_t      mem_step;    /* Overflow/stack cursor advance in bytes */
    uint64_t      mem_align;   /* Overflow/stack alignment (<= slot_sz means no dynamic align) */
    bool          align_gp16;  /* Linux AAPCS64: round __gr_offs up to 16 bytes */
} PirVaArgPlan;

/* Shared aggregate/vector ABI helper queries */
bool     pir_abi_is_pad_only_agg(const PirModule *mod, PirType ty);
bool     pir_abi_is_forced_memory(const PirModule *mod, PirType ty);
uint32_t pir_abi_natural_align(const PirModule *mod, const PirTargetSpec *target, PirType ty);
void     pir_abi_vec_param_regs(const PirTargetSpec *target, PirVecType vt,
                                uint32_t *out_gp, uint32_t *out_fp);

typedef struct {
    PirType  base_ty;
    uint32_t count;
    uint64_t offsets[PIR_ABI_MAX_REGS];
} PirAbiHfaInfo;

bool     pir_abi_walk_hfa(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, uint32_t max_elems,
                          uint16_t min_vec_bits, bool allow_union, bool reject_packed,
                          PirAbiHfaInfo *out);

/* Shared hidden-sret cabi_ret metadata helper (cabi.c, simd.c, wide_int.c) */
void     pir_abi_set_hidden_sret_cabi(const PirTargetSpec *target, uint64_t size,
                                      uint32_t align, PirCabiRetInfo *out);

/* True when the target's C ABI requires caller/callee signext/zeroext on scalar `sc`. */
bool     pir_abi_keeps_ext_attr(const PirTargetSpec *target, PirScalarType sc);

/* Shared RISC-V ILP32D / LP64D hardware-FP struct flattening helper */
bool     pir_abi_riscv_try_fp_struct(const PirModule *mod, const PirTargetSpec *target,
                                     PirType agg_ty, uint32_t max_int_bytes,
                                     uint32_t avail_gp, uint32_t avail_fp,
                                     PirAbiArgInfo *out);

/* Shared 16-bit MCU ABI classifier (MSP430, PIC18/PIC16, i8051) */
bool     pir_abi_mcu16_param(const PirModule *mod, const PirTargetSpec *target,
                             const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool     pir_abi_mcu16_retbuf(const PirModule *mod, const PirTargetSpec *target,
                              PirType agg_ty, PirAbiArgInfo *out);

/* Classify a C ABI parameter (normal, byval, or i128) and update reg state. */
bool pir_abi_classify_param(const PirModule *mod, const PirTargetSpec *target,
                            const PirParamDecl *pd, PirAbiRegState *st,
                            PirAbiArgInfo *out);

/* Classify a C ABI retbuf(@T) return aggregate. */
bool pir_abi_classify_retbuf(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, PirAbiArgInfo *out);

/* Build a unified variadic argument lowering plan from the target's C ABI classifier. */
void pir_abi_plan_va_arg(const PirModule *mod, const PirTargetSpec *target,
                         PirType arg_ty, bool is_buf, PirVaArgPlan *out);

/* Target-specific classifiers */
bool pir_abi_sysv_x64_param(const PirModule *mod, const PirTargetSpec *target,
                            const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_sysv_x64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_aapcs64_param(const PirModule *mod, const PirTargetSpec *target,
                           const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_aapcs64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                            PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_win64_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_win64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_rv32_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_rv32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_rv64_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_rv64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_ppc32_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_ppc32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_ppc64_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_ppc64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_avr_param(const PirModule *mod, const PirTargetSpec *target,
                       const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_avr_retbuf(const PirModule *mod, const PirTargetSpec *target,
                        PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_msp430_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_msp430_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_m68k_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_m68k_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_sparc32_param(const PirModule *mod, const PirTargetSpec *target,
                           const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_sparc32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                            PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_sparc64_param(const PirModule *mod, const PirTargetSpec *target,
                           const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_sparc64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                            PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_mips32_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_mips32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_mips64_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_mips64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_s390x_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_s390x_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_arm32_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_arm32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_i386_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_i386_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_xtensa_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_xtensa_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_pic_param(const PirModule *mod, const PirTargetSpec *target,
                       const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_pic_retbuf(const PirModule *mod, const PirTargetSpec *target,
                        PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_i8051_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_i8051_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_z80_param(const PirModule *mod, const PirTargetSpec *target,
                       const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_z80_retbuf(const PirModule *mod, const PirTargetSpec *target,
                        PirType agg_ty, PirAbiArgInfo *out);
bool pir_abi_stm8_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_stm8_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out);

bool pir_abi_wasm32_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out);
bool pir_abi_wasm32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out);

#endif /* PIR_TARGET_ABI_H */
