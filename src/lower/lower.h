/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_LOWER_LOWER_H
#define PIR_LOWER_LOWER_H

#include <stdbool.h>
#include <stdint.h>

#include "common/diag.h"
#include "ir/ir.h"

typedef struct {
    uint64_t size;
    uint32_t align;
    uint64_t stride;   /* For arrays: element stride */
    bool     overflow; /* True if size/offset calculation overflowed 64 bits */
} PirTypeLayout;

/* Master HIR -> LIR lowering pipeline (verify-after-every-pass in PIR_VERIFY_ALL) */
bool pir_lower_module_ex(PirModule *mod, const PirTargetSpec *target, int opt_level, PirDiag *diag);

/* Individual M3/M4 lowering passes (strict order per PIR.md §6.2) */
bool pir_lower_iptr(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_lower_exceptions(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_lower_varargs(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_lower_cabi(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_lower_aggregates(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_lower_multiret(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_lower_universal_ops(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_legalize_f16(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
uint16_t pir_f64_to_f16_bits(uint64_t f64_bits);
uint64_t pir_gitem_float_bits(const PirGlobalItem *gi, PirScalarType fsc);
bool pir_legalize_i128(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_legalize_soft_float(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_legalize_i64(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_legalize_i32(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_legalize_simd(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
bool pir_legalize_optional_ops(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);
void pir_legalize_set_defer_ovf(bool defer);
bool pir_legalize_overflow_ops(PirModule *mod, const PirTargetSpec *target,
                               PirDiag *diag, bool *changed_out);
void pir_lower_non_jt_switches(PirModule *mod, const PirTargetSpec *target);

/* Layout & aggregate property queries (single source of truth across verifier, lowering, ABI) */
void          pir_layout_cache_ensure(PirModule *mod);
void          pir_layout_cache_invalidate(PirModule *mod);
PirTypeLayout pir_type_layout(const PirModule *mod, const PirTargetSpec *target, PirType ty);
uint64_t      pir_field_offset(const PirModule *mod, const PirTargetSpec *target,
                               PirTypeId agg_id, uint32_t field_idx);
bool          pir_agg_is_pad_only_cached(const PirModule *mod, PirType ty, int8_t *cache);
bool          pir_agg_is_pad_only(const PirModule *mod, PirType ty);

/* Canonical aggregate global initializer walker shared by verifier, printer, and lowering */
typedef struct {
    bool emit_implicit_zeros;
    void (*on_depth_exceeded)(void *ctx);
    void (*on_gap)(uint64_t bytes, void *ctx);
    void (*on_zero)(PirType ty, const PirGlobalItem *item, uint64_t byte_size, void *ctx);
    void (*on_scalar)(PirScalarType sc, const PirGlobalItem *item, uint64_t byte_size, void *ctx);
    void (*on_i8_string)(uint64_t array_len, uint64_t byte_size, const PirGlobalItem *item, void *ctx);
    void (*on_union_reloc)(const PirGlobalItem *item, void *ctx);
} PirAggInitVisitor;

uint32_t pir_agg_init_walk(const PirModule *mod, const PirTargetSpec *target,
                           PirType ty, const PirGlobalItem *items, uint32_t item_count,
                           int8_t *pad_cache, const PirAggInitVisitor *vis, void *ctx);

/* Shared IR builder helpers for lowering & optimization passes */
PirValueId pir_fn_new_val(PirModule *mod, PirFunction *fn, const char *prefix,
                          PirType ty, PirBlockId def_block, PirInstId def_inst, uint32_t slot);
PirBlockId pir_fn_new_block(PirModule *mod, PirFunction *fn, const char *prefix,
                            uint32_t src_line);
PirInstId  pir_fn_append_inst(PirFunction *fn, PirInstIdVec *out_list, PirInst inst);
PirValueId pir_fn_emit_entry_alloca(PirModule *mod, PirFunction *fn, const char *prefix,
                                    uint64_t bytes, uint32_t align,
                                    uint32_t src_line, uint32_t loc_idx,
                                    PirInstIdVec *entry_out);
void       pir_fn_prepend_entry_insts(PirFunction *fn, PirInstIdVec *entry_insts);
PirInst    pir_make_inst(PirOpcode op, PirType ty, uint32_t src_line, uint32_t loc_idx);
PirOperand pir_op_val(PirValueId id, PirType ty);
PirOperand pir_op_imm_i(uint64_t val, bool is_neg, PirType ty);
PirOperand pir_op_imm_f(uint64_t bits, PirType ty);
PirOperand pir_op_sym_func(const char *name, PirFuncId id);
void       pir_op_strip_call_meta(PirOperand *op);
PirOperand *pir_alloc_ops(PirModule *mod, uint32_t n);
PirFuncId  pir_ensure_extern_func(PirModule *mod, const char *name,
                                  const PirType *param_tys, uint32_t param_count,
                                  PirType ret_ty);
PirFuncId  pir_ensure_verified_extern_func(PirModule *mod, const char *name,
                                           const PirType *param_tys, uint32_t param_count,
                                           PirType ret_ty, uint32_t src_line,
                                           const char *pass_ctx, PirDiag *diag);
void       pir_fn_replace_val_uses(PirFunction *fn, PirValueId old_v, PirValueId new_v);
PirValueId pir_emit_ptr_add_const(PirModule *mod, PirFunction *fn, PirBlockId b,
                                  PirInstIdVec *out, PirValueId base, uint64_t off,
                                  const PirTargetSpec *target, uint32_t ln, uint32_t lc);
PirValueId pir_emit_align_ptr(PirModule *mod, PirFunction *fn, PirBlockId b,
                              PirInstIdVec *out, PirValueId ptr_val, uint64_t align,
                              const PirTargetSpec *target, uint32_t ln, uint32_t lc);
PirValueId pir_emit_align_ptr_into(PirModule *mod, PirFunction *fn, PirBlockId b,
                                   PirInstIdVec *out, PirValueId ptr_val, uint64_t align,
                                   const PirTargetSpec *target, uint32_t ln, uint32_t lc,
                                   PirValueId preset_res);

/* Shared lowering IR builders & CFG helpers */
typedef struct {
    PirValueId from;
    PirValueId to;
} PirAliasPair;

PirValueId pir_lower_emit_bin(PirModule *mod, PirFunction *fn, PirBlockId b,
                              PirInstIdVec *out, PirOpcode op, PirType ty, uint32_t flags,
                              PirOperand lhs, PirOperand rhs, uint32_t ln, uint32_t lc,
                              PirValueId preset_res);
PirValueId pir_lower_emit_un(PirModule *mod, PirFunction *fn, PirBlockId b,
                             PirInstIdVec *out, PirOpcode op, PirType ty,
                             PirOperand src, uint32_t ln, uint32_t lc,
                             PirValueId preset_res);
PirValueId pir_lower_emit_sel(PirModule *mod, PirFunction *fn, PirBlockId b,
                              PirInstIdVec *out, PirType ty, PirOperand cond,
                              PirOperand tv, PirOperand fv, uint32_t ln, uint32_t lc,
                              PirValueId preset_res);
PirValueId pir_lower_emit_load(PirModule *mod, PirFunction *fn, PirBlockId b,
                               PirInstIdVec *out, PirType ty, PirValueId ptr_v,
                               uint32_t align, uint32_t flags,
                               uint32_t ln, uint32_t lc, PirValueId preset_res);
void       pir_lower_emit_store(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                                PirType ty, PirOperand val, PirValueId ptr_v,
                                uint32_t align, uint32_t flags,
                                uint32_t ln, uint32_t lc);
void       pir_lower_emit_memop(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                                PirOpcode op, uint32_t align, PirOperand dst, PirOperand src,
                                uint64_t len, PirType idx_ty, uint32_t ln, uint32_t lc);
PirValueId pir_lower_emit_ptr_add_val(PirModule *mod, PirFunction *fn, PirBlockId b,
                                      PirInstIdVec *out, PirOperand base, PirOperand off,
                                      PirType idx_ty, uint32_t flags,
                                      uint32_t ln, uint32_t lc);
void       pir_lower_emit_jmp(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                              PirBlockId dst_blk, const PirOperand *arg,
                              uint32_t ln, uint32_t lc);
void       pir_lower_emit_jmp_target(PirFunction *fn, PirInstIdVec *out,
                                     PirBranchTarget target, uint32_t ln, uint32_t lc);
void       pir_lower_emit_br(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                             PirOperand cond, PirBlockId t_blk, PirBlockId f_blk,
                             uint32_t ln, uint32_t lc);
void       pir_lower_emit_br_targets(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                                     PirOperand cond, PirBranchTarget t_bt, PirBranchTarget f_bt,
                                     uint32_t ln, uint32_t lc);
PirValueId pir_lower_ensure_val(PirModule *mod, PirFunction *fn, PirBlockId b,
                                PirInstIdVec *out, PirOperand op, PirType ty,
                                uint32_t ln, uint32_t lc);
PirType    pir_lower_resolve_ptr_type(const PirModule *mod, const PirFunction *fn, PirOperand op);
PirValueId pir_lower_ptr_op_to_val(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                   PirInstIdVec *out, PirOperand op, uint32_t ln, uint32_t lc);

typedef struct {
    uint64_t lo_bits;
    uint64_t hi_bits;
    uint64_t imin_u;
    uint64_t imax_u;
    bool     use_le;
} PirFpToIntBounds;

void       pir_fp_to_int_bounds(PirScalarType dst_int, bool is_signed, bool is_f32,
                                bool is_trap, PirFpToIntBounds *out);
void       pir_lower_emit_schoolbook_mul_u(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                           PirInstIdVec *out, PirType ty, uint32_t bits,
                                           PirOperand a, PirOperand b,
                                           PirValueId rlo_preset, PirValueId rhi_preset,
                                           PirValueId *out_lo, PirValueId *out_hi,
                                           uint32_t ln, uint32_t lc);
void       pir_vec_split_spec(PirVecType v, uint16_t max_bits,
                              PirType *out_piece_ty, uint32_t *out_count);
void       pir_lower_emit_trap_if(PirModule *mod, PirFunction *fn, PirBlockId b,
                                  PirInstIdVec *out, PirValueId cond_i8,
                                  uint32_t ln, uint32_t lc);
void       pir_lower_apply_alias_pairs(PirFunction *fn, const PirAliasPair *pairs, uint32_t count);
PirBlockId pir_lower_split_block_tail(PirModule *mod, PirFunction *fn, PirBlockId b,
                                      uint32_t tail_start, const char *prefix, uint32_t ln);
bool       pir_ptr_add_const_offset(const PirInst *pa, int64_t *out_off);
PirValueId pir_lower_emit_vec_lane_build(PirModule *mod, PirFunction *fn, PirBlockId b,
                                         PirInstIdVec *out, PirType vty, PirType ety,
                                         PirValueId cur_v, PirValueId lane_v,
                                         uint32_t lane, uint32_t total_lanes,
                                         PirValueId final_dst, uint32_t ln, uint32_t lc);
uint32_t   pir_lower_clamp_offset_align(uint32_t base_al, uint64_t off, uint32_t want_al);

static inline void pir_inst_vec_reserve(PirInstIdVec *v, uint32_t min_cap) {
    if (min_cap <= v->cap) return;
    PirInstId *nd = (PirInstId *)realloc(v->data, (size_t)min_cap * sizeof(PirInstId));
    if (!nd) abort();
    v->data = nd;
    v->cap  = min_cap;
}

#endif /* PIR_LOWER_LOWER_H */
