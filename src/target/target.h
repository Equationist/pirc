/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_TARGET_TARGET_H
#define PIR_TARGET_TARGET_H

#include <stdbool.h>
#include <stdio.h>

#include "ir/ir.h"

bool        pir_target_from_triple(const char *triple, PirTargetSpec *out);
bool        pir_target_apply_caps(PirTargetSpec *spec, const char *profile);
const char *pir_arch_name(PirArch arch, bool is_big_endian, bool is_hf);
const char *pir_os_name(PirOs os);
const char *pir_target_obj_format_name(const PirTargetSpec *spec);
const char *pir_target_pal_name(const PirTargetSpec *spec);
void        pir_target_canonical_triple(const PirTargetSpec *spec, char *buf, size_t cap);
void        pir_target_print_info(const PirTargetSpec *spec, FILE *out);
void        pir_target_list_all(FILE *out);
const char *pir_target_elf_builtin_section_dir(const char *name);
bool        pir_target_is_elf_reserved_sym(const PirTargetSpec *target, const char *name);
bool        pir_target_section_is_nobits(const PirTargetSpec *target, const char *sec);
const char *pir_target_validate_section(const PirTargetSpec *target, const char *sec);
bool        pir_target_macho_seg_sec_key(const char *sec, char *buf, size_t cap);
uint32_t    pir_target_max_native_alloca_align(const PirTargetSpec *target);
uint32_t    pir_target_ptr_align(const PirTargetSpec *spec);
bool        pir_target_has_native_tls(const PirTargetSpec *target);
bool        pir_target_has_hw_cmov(const PirTargetSpec *target);
bool        pir_target_has_scaled_indexed_mem(const PirTargetSpec *target);
bool        pir_target_mem_disp_fits(const PirTargetSpec *target, int64_t off,
                                     uint32_t mem_bytes, bool is_fp,
                                     uint32_t align, uint16_t addrspace);
bool        pir_target_has_base_index_disp_mem(const PirTargetSpec *target);
bool        pir_target_imm_fits_op(const PirTargetSpec *target, PirOpcode op,
                                   uint32_t bits, int64_t sval, uint64_t uval);
bool        pir_target_ptr_add_imm_fits(const PirTargetSpec *target, int64_t off);
bool        pir_target_store_imm_fits(const PirTargetSpec *target, uint32_t bits, int64_t sval);
bool        pir_target_has_hw_mul32(const PirTargetSpec *target);
bool        pir_target_has_free_sub_zero_imm(const PirTargetSpec *target);
uint32_t    pir_target_unsigned_add_sub_imm_max(const PirTargetSpec *target);
bool        pir_target_uses_group_words(const PirTargetSpec *target);
bool        pir_target_prefer_ptr_iv_sr(const PirTargetSpec *target);
bool        pir_target_prefer_byte_ptr_iv_sr(const PirTargetSpec *target);
uint32_t    pir_target_max_stride2_vec_bytes(const PirTargetSpec *target);
bool        pir_target_is_wide_regs(const PirTargetSpec *target);
bool        pir_target_is_tight_regs(const PirTargetSpec *target);
uint32_t    pir_target_unswitch_inst_limit(const PirTargetSpec *target);
uint32_t    pir_target_unroll_body_limit(const PirTargetSpec *target);
uint32_t    pir_target_licm_gp_budget(const PirTargetSpec *target);
uint32_t    pir_target_licm_fp_budget(const PirTargetSpec *target);
uint32_t    pir_i128_align(const PirTargetSpec *target);
bool        pir_abi_ret_uses_hidden_sret(const PirTargetSpec *target, PirType ret_type);
bool        pir_target_cabi_f16_in_fp_reg(const PirTargetSpec *target);
uint64_t    pir_abi_align_up(uint64_t v, uint32_t al);

/* True for 16-bit MCU targets sharing 2-byte alignment and pir_abi_mcu16_*. */
static inline bool pir_arch_is_mcu16(PirArch arch) {
    return arch == PIR_ARCH_MSP430 || arch == PIR_ARCH_PIC18 ||
           arch == PIR_ARCH_PIC16  || arch == PIR_ARCH_I8051 ||
           arch == PIR_ARCH_Z80    || arch == PIR_ARCH_STM8  ||
           arch == PIR_ARCH_I8086  || arch == PIR_ARCH_PIC24 ||
           pir_arch_is_mos65(arch);
}

/* Unified switch case decoding & per-target jump-table planning. */
typedef struct {
    bool     use_jtable;
    bool     use_signed; /* true => sign-extend val & s64 keys; false => zero-extend & u64 keys */
    int64_t  min_val;    /* Base key subtracted from switch value */
    uint32_t span;       /* Entry count (max - min + 1) */
} PirSwitchPlan;

uint64_t      pir_switch_case_u64(const PirSwitchCase *sc, PirType ty);
int64_t       pir_switch_case_s64(const PirSwitchCase *sc, PirType ty);
bool          pir_branch_target_equal(const PirBranchTarget *a, const PirBranchTarget *b);
PirSwitchPlan pir_target_plan_switch(const PirTargetSpec *target, const PirInst *inst);
bool          pir_target_has_shared_jtable(const PirTargetSpec *target);

/* ARM ISA sub-architecture feature predicates (derived from arm_isa & arch). */
static inline PirArmIsa pir_arm_effective_isa(const PirTargetSpec *target) {
    if (!target) return PIR_ARM_ISA_DEFAULT;
    if (target->arm_isa != PIR_ARM_ISA_DEFAULT) return target->arm_isa;
    if (target->arch == PIR_ARCH_ARM32)  return PIR_ARM_ISA_V7A;
    if (target->arch == PIR_ARCH_THUMB2) return target->caps.has_hw_fp ? PIR_ARM_ISA_V7EM : PIR_ARM_ISA_V7M;
    if (target->arch == PIR_ARCH_THUMB1) return PIR_ARM_ISA_V6M;
    return PIR_ARM_ISA_DEFAULT;
}

static inline bool pir_arm_has_movw_movt(const PirTargetSpec *target) {
    PirArmIsa isa = pir_arm_effective_isa(target);
    return isa == PIR_ARM_ISA_V7A || isa == PIR_ARM_ISA_V7M || isa == PIR_ARM_ISA_V7EM ||
           isa == PIR_ARM_ISA_V8M_MAIN || isa == PIR_ARM_ISA_V8M_BASE;
}

static inline bool pir_arm_has_mls(const PirTargetSpec *target) {
    PirArmIsa isa = pir_arm_effective_isa(target);
    return isa == PIR_ARM_ISA_V7A || isa == PIR_ARM_ISA_V7M ||
           isa == PIR_ARM_ISA_V7EM || isa == PIR_ARM_ISA_V8M_MAIN;
}

static inline bool pir_arm_has_ubfx(const PirTargetSpec *target) {
    return pir_arm_has_mls(target);
}

static inline bool pir_arm_has_rbit(const PirTargetSpec *target) {
    return pir_arm_has_mls(target);
}

static inline bool pir_arm_has_usat(const PirTargetSpec *target) {
    PirArmIsa isa = pir_arm_effective_isa(target);
    return isa == PIR_ARM_ISA_V6 || isa == PIR_ARM_ISA_V7A || isa == PIR_ARM_ISA_V7M ||
           isa == PIR_ARM_ISA_V7EM || isa == PIR_ARM_ISA_V8M_MAIN;
}

static inline bool pir_arm_has_rev(const PirTargetSpec *target) {
    PirArmIsa isa = pir_arm_effective_isa(target);
    return isa == PIR_ARM_ISA_V6 || isa == PIR_ARM_ISA_V7A || isa == PIR_ARM_ISA_V7M ||
           isa == PIR_ARM_ISA_V7EM || isa == PIR_ARM_ISA_V8M_MAIN ||
           isa == PIR_ARM_ISA_V6M || isa == PIR_ARM_ISA_V8M_BASE;
}

static inline bool pir_arm_has_sxt_uxt(const PirTargetSpec *target) {
    return pir_arm_has_rev(target);
}

static inline bool pir_arm_has_ldrex(const PirTargetSpec *target) {
    return pir_arm_has_usat(target);
}

static inline bool pir_arm_has_ldrex_subword(const PirTargetSpec *target) {
    return pir_arm_has_mls(target);
}

/* Preferred auto-vectorization width (decoupled from hardware max_simd_bits). */
static inline uint16_t pir_target_prefer_vec_bits(const PirTargetSpec *target) {
    if (!target) return 0u;
    if (target->caps.prefer_vec_bits > 0u &&
        target->caps.prefer_vec_bits <= target->caps.max_simd_bits) {
        return target->caps.prefer_vec_bits;
    }
    return target->caps.max_simd_bits;
}

/* Native hardware strided vector load/store support (RVV vlse/vsse). */
static inline bool pir_target_has_hw_strided_vec_mem(const PirTargetSpec *target) {
    return target != NULL && target->arch == PIR_ARCH_RV64 && target->caps.max_simd_bits >= 128u;
}

static inline bool pir_arm_has_blx(const PirTargetSpec *target) {
    PirArmIsa isa = pir_arm_effective_isa(target);
    return isa == PIR_ARM_ISA_V5TE || isa == PIR_ARM_ISA_V6 || isa == PIR_ARM_ISA_V7A ||
           isa == PIR_ARM_ISA_V6M || isa == PIR_ARM_ISA_V7M || isa == PIR_ARM_ISA_V7EM ||
           isa == PIR_ARM_ISA_V8M_BASE || isa == PIR_ARM_ISA_V8M_MAIN;
}

static inline bool pir_arm_has_lda_stl(const PirTargetSpec *target) {
    PirArmIsa isa = pir_arm_effective_isa(target);
    return isa == PIR_ARM_ISA_V8M_MAIN || isa == PIR_ARM_ISA_V8M_BASE;
}

static inline bool pir_arm_has_unaligned(const PirTargetSpec *target) {
    return pir_arm_has_mls(target);
}

static inline bool pir_arm_has_ldrd(const PirTargetSpec *target) {
    PirArmIsa isa = pir_arm_effective_isa(target);
    return isa == PIR_ARM_ISA_V5TE || isa == PIR_ARM_ISA_V6 || isa == PIR_ARM_ISA_V7A ||
           isa == PIR_ARM_ISA_V7M || isa == PIR_ARM_ISA_V7EM || isa == PIR_ARM_ISA_V8M_MAIN;
}

#endif /* PIR_TARGET_TARGET_H */
