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
uint32_t    pir_i128_align(const PirTargetSpec *target);
bool        pir_abi_ret_uses_hidden_sret(const PirTargetSpec *target, PirType ret_type);
bool        pir_target_cabi_f16_in_fp_reg(const PirTargetSpec *target);
uint64_t    pir_abi_align_up(uint64_t v, uint32_t al);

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

#endif /* PIR_TARGET_TARGET_H */
