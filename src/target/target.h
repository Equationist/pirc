/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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
uint32_t    pir_i128_align(const PirTargetSpec *target);
bool        pir_abi_ret_uses_hidden_sret(const PirTargetSpec *target, PirType ret_type);
uint64_t    pir_abi_align_up(uint64_t v, uint32_t al);

#endif /* PIR_TARGET_TARGET_H */
