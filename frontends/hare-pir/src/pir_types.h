/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef HARE_PIR_TYPES_H
#define HARE_PIR_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pir_writer.h"
#include "types.h"

/* Scalar PIR SSA value kinds */
enum pir_vkind {
	PK_VOID = 0,
	PK_I8,
	PK_I16,
	PK_I32,
	PK_I64,
	PK_F32,
	PK_F64,
	PK_PTR,
};

struct pir_agg_entry {
	const struct type *hare_type;
	char *pir_name; /* e.g. "__ht_0" */
};

struct pir_sig_entry {
	char *pir_name; /* e.g. "__hsig_0" */
	char *body;     /* "(...) -> ... cc \"c\" ..." */
};

struct pir_type_reg {
	struct pir_buf type_buf;
	struct pir_buf sig_buf;

	struct pir_agg_entry *aggs;
	size_t naggs, cap_aggs;

	struct pir_sig_entry *sigs;
	size_t nsigs, cap_sigs;

	int helper_id;
	bool ext_i32;
	bool has_valist_ret;
};

void pir_type_reg_init(struct pir_type_reg *reg);
void pir_type_reg_set_target(struct pir_type_reg *reg, const char *target_triple);
void pir_type_reg_free(struct pir_type_reg *reg);

/* Unwrap aliases, errors, and flexible constant types */
const struct type *hare_canon_type(const struct type *t);

/* Classification predicates on Hare types */
bool hare_type_is_zst(const struct type *t);
bool hare_type_is_agg(const struct type *t);
bool hare_type_is_valist(const struct type *t);
uint8_t hare_type_align(const struct type *t);
uint64_t hare_tagged_memb_offset(const struct type *memb);
uint64_t hare_nested_tagged_offset(const struct type *tu, const struct type *target);

/* Map a scalar Hare type to its PIR SSA kind & name */
enum pir_vkind hare_scalar_vkind(const struct type *t);
const char *pir_vkind_str(enum pir_vkind k);
bool pir_vkind_is_float(enum pir_vkind k);
bool pir_vkind_is_int(enum pir_vkind k);
unsigned pir_vkind_bits(enum pir_vkind k);

/* Optional C-ABI signext/zeroext attribute for sub-word integers */
const char *hare_abi_ext_attr(const struct pir_type_reg *reg, const struct type *t);

/* Ensure a PIR `type @...` exists for an aggregate Hare type; returns symbol name (without '@'). */
const char *pir_type_intern_agg(struct pir_type_reg *reg, const struct type *t);

/* Ensure wrapper `type @__hare_valist_ret = { va_list }` exists for valist retbuf returns. */
const char *pir_type_intern_valist_ret(struct pir_type_reg *reg);

/* Format a Hare type as a PIR field type (scalar, va_list, or @__ht_N). */
void pir_format_field_type(struct pir_type_reg *reg, struct pir_buf *b, const struct type *t);

/* Format a Hare function type's PIR signature body: "(...) -> ... cc \"c\" [signext|zeroext]" */
void pir_format_func_sig_body(struct pir_type_reg *reg, struct pir_buf *b,
                              const struct type *fntype);

/* Intern a PIR `sig @__hsig_N = ...` for a Hare function type; returns symbol name (without '@'). */
const char *pir_type_intern_sig(struct pir_type_reg *reg, const struct type *fntype);

/* Intern a PIR `sig @__hsig_N = <raw_body>`; returns symbol name (without '@'). */
const char *pir_type_intern_raw_sig(struct pir_type_reg *reg, const char *body);

#endif
