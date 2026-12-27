/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_OPT_OPT_H
#define PIR_OPT_OPT_H

#include <stdbool.h>

#include "analysis/alias.h"
#include "common/diag.h"
#include "ir/ir.h"

/* Run LIR optimization pipeline at opt_level (0, 1, 2, or 3). */
bool pir_opt_module(PirModule *mod, const PirTargetSpec *target, int opt_level, PirDiag *diag);

/* Internalize non-entry exported/hidden definitions when a real executable entry point exists. */
void pir_opt_internalize_whole_program(PirModule *mod);

/* Prune defined PIR_LINK_INTERNAL functions and globals unreachable from all external roots. */
void pir_opt_prune_dead_internal_funcs(PirModule *mod);

/* Individual LIR optimization passes */
void pir_opt_inline(PirModule *mod, const PirTargetSpec *target);
bool pir_opt_inline_ex(PirModule *mod, const PirTargetSpec *target, bool o3);
bool pir_opt_specialize_fn_ptrs(PirModule *mod, const PirTargetSpec *target, bool o3);
bool pir_opt_ipa_params(PirModule *mod, const PirTargetSpec *target);
void pir_opt_simplify_cfg(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool aggressive);
bool pir_opt_simplify_cfg_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool aggressive);
bool pir_opt_switch_tail_dup(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
bool pir_opt_loop_unroll_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                            uint32_t max_trips, uint32_t max_insts, bool allow_multiblock);
bool pir_opt_crc_loops(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
bool pir_opt_crc_loops_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool o3);
bool pir_opt_loop_unroll_partial(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
void pir_opt_edge_split(PirModule *mod, PirFunction *fn);
bool pir_opt_edge_split_ex(PirModule *mod, PirFunction *fn);
void pir_opt_mem2reg(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
bool pir_opt_mem2reg_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool o3);
void pir_opt_gvn(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool aggressive);
bool pir_opt_gvn_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                    bool aggressive, bool o3, bool lower_divrem);
bool pir_opt_gvn_full(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                      bool aggressive, bool o3, bool lower_divrem, bool reassoc_ptr64);
bool pir_opt_licm(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
bool pir_opt_licm_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                     bool allow_load_sr);
bool pir_opt_loop_unswitch(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
bool pir_opt_loop_unswitch_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool o3);
bool pir_opt_iv_sr_late(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
bool pir_opt_dse(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
void pir_opt_dce(PirModule *mod, PirFunction *fn);
bool pir_opt_dce_ex(PirModule *mod, PirFunction *fn);
bool pir_opt_loop_vec_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool o3);
bool pir_opt_slp_vec(PirModule *mod, PirFunction *fn, const PirTargetSpec *target);
bool pir_opt_loop_rotate(PirModule *mod, PirFunction *fn);

/* Centralized instruction effect flags (single source of truth for all opt passes) */
enum {
    PIR_EFF_NONE           = 0u,
    PIR_EFF_MAY_TRAP       = 1u << 0, /* Can trap, exit, unwind, or call weak-TLS thunk */
    PIR_EFF_MAY_READ_MEM   = 1u << 1, /* Reads memory */
    PIR_EFF_MAY_WRITE_MEM  = 1u << 2, /* Writes memory or mutates stack/va_list state */
    PIR_EFF_MEM_BARRIER    = 1u << 3, /* Volatile, atomic, fence, bulk mem, or opaque call */
    PIR_EFF_REAL_CALL      = 1u << 4, /* Real call or TLS thunk (clobbers regs/state) */
    PIR_EFF_CONTROL_FLOW   = 1u << 5, /* Block terminator */
    PIR_EFF_PURE_HOISTABLE = 1u << 6, /* Total, side-effect-free, speculatively hoistable */
    PIR_EFF_HAS_UB_FLAG    = 1u << 7  /* Carries [trap*]/[unsafe*]/[nonzero] semantics */
};

/* Recognized standard C library memory functions (external cc "c", exact signature) */
typedef enum {
    PIR_STDLIB_MEM_NONE = 0,
    PIR_STDLIB_MEM_MEMCPY,
    PIR_STDLIB_MEM_MEMMOVE,
    PIR_STDLIB_MEM_MEMSET,
    PIR_STDLIB_MEM_MEMCMP
} PirStdlibMemKind;

/* Shared optimizer predicates & utilities */
const char      *pir_mod_resolve_alias_name(const PirModule *mod, const char *name);
uint32_t         pir_mod_find_global_by_name(const PirModule *mod, const char *name,
                                             uint32_t hint_id, const char **canon_out);
uint32_t         pir_mod_find_global(const PirModule *mod, const PirOperand *sym_op);
uint16_t         pir_mod_global_addrspace(const PirModule *mod, const PirOperand *sym_op);
bool             pir_op_is_tls_sym(const PirModule *mod, const PirOperand *op);
uint32_t         pir_inst_effects(const PirModule *mod, const PirFunction *fn, const PirInst *ins);
PirStdlibMemKind pir_call_stdlib_mem_kind(const PirModule *mod, const PirInst *ins);
bool             pir_is_returns_twice_name(const char *name);
bool       pir_call_is_returns_twice(const PirModule *mod, const PirInst *ins);
bool       pir_fn_has_returns_twice(const PirModule *mod, const PirFunction *fn);
bool       pir_operand_is_proven_bool_i8(const PirFunction *fn, PirOperand op);
static inline uint64_t pir_imm_float_bits(const PirOperand *op) {
    if (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_F32) {
        return op->u.imm_float.has_f32_bits ? (uint64_t)op->u.imm_float.f32_bits
                                            : (op->u.imm_float.bits & UINT32_MAX);
    }
    return op->u.imm_float.bits;
}
bool       pir_operand_eq_exact(PirOperand a, PirOperand b);
bool       pir_op_const_int_op(const PirFunction *fn, PirOperand op, PirOperand *imm_out);
bool       pir_op_const_int(const PirFunction *fn, PirOperand op, uint64_t *out);
bool       pir_op_const_i64(const PirFunction *fn, PirOperand op, int64_t *out);
void       pir_init_materialize_inst(PirModule *mod, PirInst *dst, PirType ty, PirOperand op);
PirValueId pir_emit_materialize_op(PirModule *mod, PirFunction *fn,
                                   PirBlockId bid, PirInstIdVec *out_insts,
                                   PirValueId dst_val, const char *prefix,
                                   PirType ty, PirOperand op,
                                   uint32_t src_line, uint32_t loc_idx);
void       pir_dbg_value_set_undef(PirInst *ins, PirType ty);
PirValueId pir_val_alias_resolve(PirValueId *alias, uint32_t nvals, PirValueId v);
void       pir_ops_resolve_alias(PirValueId *alias, uint32_t nvals, PirOperand *ops, uint32_t n);
void       pir_fn_apply_val_alias(PirFunction *fn, PirValueId *alias, uint32_t nvals);
void       pir_inst_clear_spec_flags(PirInst *ins);
uint32_t   pir_mod_find_func(const PirModule *mod, const PirOperand *sym_op);
bool       pir_sig_matches_callee(const PirSigDef *sig, const PirFunction *callee);
uint32_t   pir_scalar_int_bits(PirType ty);
uint64_t   pir_mask_bits(uint32_t bits);
int64_t    pir_sext_bits(uint64_t v, uint32_t bits);

static inline int64_t pir_smin_bits(uint32_t bits) {
    return (bits >= 64u) ? INT64_MIN : -(INT64_C(1) << (bits - 1u));
}
static inline int64_t pir_smax_bits(uint32_t bits) {
    return (bits >= 64u) ? INT64_MAX : (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
}
static inline bool pir_safe_add_i64(int64_t a, int64_t b, int64_t *out) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) {
        return false;
    }
    *out = a + b;
    return true;
}
static inline bool pir_inst_is_ptr_bitcast(const PirInst *ins) {
    return ins->op == PIR_OP_BITCAST &&
           ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR &&
           ins->operand_count >= 1u &&
           ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
           ins->operands[0].type.u.scalar == PIR_SCALAR_PTR;
}
static inline void pir_ops_replace_val(PirOperand *ops, uint32_t n,
                                       PirValueId old_v, PirValueId new_v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val == old_v) {
            ops[i].u.val = new_v;
        }
    }
}
static inline void pir_block_replace_val(PirFunction *fn, PirBlockId bid,
                                         PirValueId old_v, PirValueId new_v) {
    const PirBlock *blk = &fn->blocks.data[bid];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        pir_ops_replace_val(ins->operands, ins->operand_count, old_v, new_v);
        uint32_t nt = pir_inst_target_count(ins);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBranchTarget *bt = pir_inst_target(ins, ti);
            pir_ops_replace_val(bt->args, bt->arg_count, old_v, new_v);
        }
    }
}
bool       pir_cmp_invert(PirOpcode op, PirOpcode *out);
bool       pir_cmp_swap(PirOpcode op, PirOpcode *out);
bool       pir_eval_int_cmp_u64(PirOpcode op, uint64_t a, uint64_t b, uint32_t bits, uint64_t *out);
bool       pir_cmp_const_range_bound(PirOpcode op, uint64_t cv, uint32_t bits,
                                     uint64_t *bound_out, bool *is_lo_out, bool *is_signed_out);
bool       pir_ops_contain_val(const PirOperand *ops, uint32_t n, PirValueId v);
bool       pir_inst_uses_val(const PirInst *ins, PirValueId v);
uint32_t  *pir_fn_build_use_counts(const PirFunction *fn);
void       pir_fn_sanitize_dbg_refs(PirFunction *fn);

static inline bool pir_inst_is_dbg(const PirInst *ins) {
    return ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE;
}
static inline bool pir_block_uses_val(const PirFunction *fn, const PirBlock *blk, PirValueId v) {
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        if (pir_inst_uses_val(ins, v)) return true;
    }
    return false;
}
static inline uint32_t pir_clamp_vec_align(uint32_t align, uint32_t elem_bytes) {
    return (align > 0u && align < elem_bytes) ? align : elem_bytes;
}
static inline PirType pir_ptr_idx_type(uint8_t ptr_bytes) {
    if (ptr_bytes <= 2u) return pir_type_scalar(PIR_SCALAR_I16);
    if (ptr_bytes == 4u) return pir_type_scalar(PIR_SCALAR_I32);
    return pir_type_scalar(PIR_SCALAR_I64);
}
uint32_t   pir_block_non_dbg_count(const PirFunction *fn, const PirBlock *blk);
uint32_t   pir_block_prev_non_dbg(const PirFunction *fn, const PirBlock *blk, uint32_t before);
uint64_t   pir_global_byte_size(const PirGlobal *g, uint8_t ptr_bytes);

PirValueId pir_emit_un(PirModule *mod, PirFunction *fn, PirBlockId bid,
                       PirOpcode op, PirType inst_ty, PirType res_ty,
                       PirOperand a, const char *name, uint32_t sline, uint32_t loc_idx);
PirValueId pir_emit_bin(PirModule *mod, PirFunction *fn, PirBlockId bid,
                        PirOpcode op, PirType inst_ty, PirType res_ty, uint32_t flags,
                        PirOperand a, PirOperand b, const char *name,
                        uint32_t sline, uint32_t loc_idx);
PirValueId pir_emit_select(PirModule *mod, PirFunction *fn, PirBlockId bid,
                           PirType ty, PirOperand cond, PirOperand tval, PirOperand fval,
                           const char *name, uint32_t sline, uint32_t loc_idx);
PirInst    pir_clone_inst_remapped(PirModule *mod, PirFunction *dst_fn,
                                   PirBlockId dst_bid, const PirInst *orig,
                                   PirValueId *val_map, uint32_t val_map_len,
                                   const PirBlockId *blk_map, uint32_t blk_map_len,
                                   const char *alloc_prefix);

/* Optional per-instruction callback for pir_fn_find_nonescaping_allocas.
 * Return true if the callback handled the instruction (skip default escape). */
typedef bool (*PirAllocaUseFilter)(const PirModule *mod, const PirFunction *fn,
                                   PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                   const PirInst *ins, const PirInstId *root_alloca,
                                   const uint32_t *use_count, bool *non_esc, void *user);

/* Classify non-escaping allocas in `fn` (aligned with pir_alias_decompose).
 * Returns heap-allocated bool[fn->insts.len]; optionally returns root_alloca[fn->values.len]. */
bool *pir_fn_find_nonescaping_allocas(const PirModule *mod, const PirFunction *fn,
                                      bool allow_store_dest,
                                      PirAllocaUseFilter filter, void *user,
                                      PirInstId **root_alloca_out);

const PirBranchTarget *pir_edge_get_unique_target(const PirFunction *fn,
                                                  PirBlockId from, PirBlockId to);
PirInstId pir_block_insert_inst_at(PirFunction *fn, PirBlockId bid,
                                   uint32_t pos, PirInst new_ins);

bool pir_opt_promote_const_alloca_dyn(PirModule *mod, PirFunction *fn,
                                      const PirTargetSpec *target);

#endif /* PIR_OPT_OPT_H */
