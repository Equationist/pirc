/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "opt/opt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "common/symset.h"
#include "lower/lower.h"
#include "target/target.h"

/* =========================================================================
 * General PIR LIR Small-Function Inliner
 * =========================================================================
 * Inlines small defined direct callees (no weak linkage, no variadics, no
 * sret hidden return ABI, no dynamic stack allocation) into callers
 * using PIR's block-parameter SSA directly (no phi-node repair needed!).
 */

#define INLINE_MAX_INSTS_GENERAL      64u
#define INLINE_MAX_BLOCKS_GENERAL     14u
#define INLINE_MAX_INSTS_O3_INTERNAL  112u
#define INLINE_MAX_BLOCKS_O3_INTERNAL 20u
#define INLINE_MAX_INSTS_SINGLE_CALL  320u
#define INLINE_MAX_BLOCKS_SINGLE_CALL 48u
#define INLINE_MAX_INSTS_SINGLE_CONST  512u
#define INLINE_MAX_BLOCKS_SINGLE_CONST 96u
#define INLINE_MAX_INSTS_CONST_SPEC    2400u
#define INLINE_MAX_BLOCKS_CONST_SPEC   320u
#define INLINE_MAX_INSTS_SINGLE_O3_INL 4800u
#define INLINE_MAX_BLOCKS_SINGLE_O3_INL 512u
#define INLINE_MAX_CALLER_INSTS       6000u
#define INLINE_MAX_ADDED_PER_CALLER   1800u
#define INLINE_MAX_CALLER_TINY_HARD   24000u
#define INLINE_TINY_MAX_INSTS         16u
#define INLINE_TINY_MAX_BLOCKS        2u

static bool cfg_has_backedge(const PirCfg *cfg) {
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        for (uint32_t s = 0u; s < cfg->succs[b].len; ++s) {
            PirBlockId sb = cfg->succs[b].data[s];
            if (sb < cfg->num_blocks && cfg->rpo_num[sb] != PIR_INVALID_ID &&
                cfg->rpo_num[sb] <= cfg->rpo_num[b]) {
                return true;
            }
        }
    }
    return false;
}

static bool op_is_rodata_global_ptr(const PirModule *mod, const PirFunction *caller,
                                    PirOperand op) {
    for (int depth = 0; depth < 8; ++depth) {
        if (op.kind == PIR_OPER_SYM && !op.u.sym.is_func) {
            uint32_t gid = pir_mod_find_global(mod, &op);
            if (gid == PIR_INVALID_ID || gid >= mod->globals.len) return false;
            const PirGlobal *g = &mod->globals.data[gid];
            if (g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK ||
                g->addrspace != 0u) {
                return false;
            }
            if (g->seg == PIR_GSEG_RODATA) return true;
            /* An initialized internal .data global may become read-only after inlining. */
            return g->linkage == PIR_LINK_INTERNAL && g->seg == PIR_GSEG_DATA &&
                   !g->is_zeroinit && !g->section;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= caller->values.len) return false;
        PirInstId did = caller->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &caller->insts.data[did];
        if ((d->op == PIR_OP_ADDR || d->op == PIR_OP_COPY) && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
            pir_op_const_i64(caller, d->operands[1], NULL)) {
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

static uint32_t call_count_const_or_rodata_args(const PirModule *mod, const PirFunction *caller,
                                                const PirInst *call_ins) {
    uint32_t cnt = 0u;
    for (uint32_t k = 1u; k < call_ins->operand_count; ++k) {
        if (pir_op_const_int(caller, call_ins->operands[k], NULL) ||
            op_is_rodata_global_ptr(mod, caller, call_ins->operands[k])) {
            cnt++;
        }
    }
    return cnt;
}

static uint32_t inst_inline_cost(const PirFunction *callee, const PirInst *ins,
                                 const PirTargetSpec *target) {
    if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
        return 0u;
    }
    if (!target || target->caps.max_int_bits == 0u || target->caps.max_int_bits > 16u) {
        return 1u;
    }
    /* On 8/16-bit MCUs, unlegalized >16-bit integer/float ops expand ~3x during legalization. */
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv < callee->values.len && callee->values.data[rv].type.kind == PIR_TYPE_SCALAR) {
            PirScalarType st = callee->values.data[rv].type.u.scalar;
            if (st == PIR_SCALAR_I32 || st == PIR_SCALAR_I64 || st == PIR_SCALAR_I128 ||
                st == PIR_SCALAR_F32 || st == PIR_SCALAR_F64) {
                return 3u;
            }
        }
    }
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < callee->values.len) {
            const PirType *ot = &callee->values.data[ins->operands[k].u.val].type;
            if (ot->kind == PIR_TYPE_SCALAR) {
                PirScalarType st = ot->u.scalar;
                if (st == PIR_SCALAR_I32 || st == PIR_SCALAR_I64 || st == PIR_SCALAR_I128 ||
                    st == PIR_SCALAR_F32 || st == PIR_SCALAR_F64) {
                    return 3u;
                }
            }
        }
    }
    return 1u;
}

static bool mod_symbol_name_exists(const PirModule *mod, const char *name, bool check_funcs) {
    if (check_funcs) {
        for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
            if (mod->funcs.data[i].name && strcmp(mod->funcs.data[i].name, name) == 0) return true;
        }
    }
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        if (mod->aliases.data[i].name && strcmp(mod->aliases.data[i].name, name) == 0) return true;
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        if (mod->globals.data[i].name && strcmp(mod->globals.data[i].name, name) == 0) return true;
    }
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        if (mod->sigs.data[i].name && strcmp(mod->sigs.data[i].name, name) == 0) return true;
    }
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        if (mod->agg_types.data[i].name && strcmp(mod->agg_types.data[i].name, name) == 0) return true;
    }
    return false;
}

static PirFuncId inline_find_or_declare_memcpy(PirModule *mod, const PirTargetSpec *target) {
    if (!target || target->ptr_bytes < 4u) return PIR_INVALID_ID;
    uint32_t max_bal = pir_target_max_native_alloca_align(target);
    if (max_bal > 64u) max_bal = 64u;
    bool need_byval = false;
    for (uint32_t fi = 0u; fi < mod->funcs.len && !need_byval; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->linkage == PIR_LINK_WEAK ||
            (fn->attrs & PIR_FATTR_NOINLINE) != 0u) {
            continue;
        }
        for (uint32_t k = 0u; k < fn->param_count; ++k) {
            uint64_t bsz = fn->params[k].abi_byval_size;
            uint32_t bal = fn->params[k].abi_byval_align;
            uint32_t eff_bal = (bal == 0u) ? (uint32_t)target->ptr_bytes : bal;
            if (bsz > 0u && bsz <= 256u && eff_bal <= max_bal) {
                need_byval = true;
                break;
            }
        }
    }
    if (!need_byval) return PIR_INVALID_ID;

    /* Never collide with any existing module symbol namespace (aliases, globals, sigs, agg_types). */
    if (mod_symbol_name_exists(mod, "memcpy", false)) {
        return PIR_INVALID_ID;
    }
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_ty = pir_type_scalar(target->ptr_bytes >= 8u ? PIR_SCALAR_I64 : PIR_SCALAR_I32);
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->name || strcmp(fn->name, "memcpy") != 0) continue;
        if (fn->is_defined || fn->is_weak_extern || fn->linkage == PIR_LINK_INTERNAL ||
            fn->cc != PIR_CC_C || fn->is_variadic ||
            (fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u ||
            fn->cabi_ret.kind != PIR_CABI_RET_NONE || fn->param_count != 3u) {
            return PIR_INVALID_ID;
        }
        for (uint32_t k = 0u; k < 3u; ++k) {
            if (fn->params[k].abi_kind != PIR_PARAM_NORMAL ||
                fn->params[k].abi_byval_size > 0u ||
                fn->params[k].abi_stack_align != 0u ||
                fn->params[k].abi_force_stack ||
                fn->params[k].abi_group_words != 0u) {
                return PIR_INVALID_ID;
            }
        }
        uint32_t rc = pir_fn_ret_count(fn);
        if (!pir_type_eq(fn->params[0].type, ptr_ty) ||
            !pir_type_eq(fn->params[1].type, ptr_ty) ||
            !pir_type_eq(fn->params[2].type, idx_ty) ||
            (rc != 0u && !(rc == 1u && pir_type_eq(fn->ret_type, ptr_ty)))) {
            return PIR_INVALID_ID;
        }
        return fi;
    }
    PirType ptys[3] = { ptr_ty, ptr_ty, idx_ty };
    return pir_ensure_extern_func(mod, "memcpy", ptys, 3u, ptr_ty);
}

typedef struct {
    bool     computed;
    bool     structurally_ok;
    bool     has_call;
    bool     has_backedge;
    bool     has_cfg;
    uint32_t rpo_len;
    uint32_t inst_cost;
    uint64_t alloca_bytes;
    PirCfg   cfg;
} CalleeInlineInfo;

static void analyze_callee_inline_info(const PirModule *mod, const PirFunction *callee,
                                       const PirCfg *ext_cfg, const PirTargetSpec *target,
                                       PirFuncId memcpy_cid, CalleeInlineInfo *out) {
    memset(out, 0, sizeof(*out));
    out->computed = true;
    if (!callee->is_defined || callee->naked_asm != NULL) return;
    if (callee->linkage == PIR_LINK_WEAK) return;
    if ((callee->attrs & (PIR_FATTR_NOINLINE | PIR_FATTR_NAKED | PIR_FATTR_RETURNS_TWICE)) != 0u) return;
    if (callee->is_variadic) return;
    if (callee->cabi_ret.kind != PIR_CABI_RET_NONE) {
        /* Void-returning sret callees pass their return buffer explicitly as param 0
         * and store into it before ret. */
        if (pir_fn_ret_count(callee) != 0u || callee->param_count == 0u ||
            callee->params[0].type.kind != PIR_TYPE_SCALAR ||
            callee->params[0].type.u.scalar != PIR_SCALAR_PTR) {
            return;
        }
    }
    if (callee->blocks.len == 0u || callee->blocks.data[0].params.len != 0u) return;

    const PirCfg *ccfg = ext_cfg;
    if (!ccfg) {
        pir_cfg_build(&out->cfg, callee);
        out->has_cfg = true;
        ccfg = &out->cfg;
    }
    if (ccfg->rpo_len == 0u || ccfg->rpo_len > INLINE_MAX_BLOCKS_SINGLE_O3_INL) {
        if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
        return;
    }

    uint64_t alloca_bytes = 0u;
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    for (uint32_t k = 0u; k < callee->param_count; ++k) {
        if (callee->params[k].val_id == PIR_INVALID_ID ||
            callee->params[k].val_id >= callee->values.len) {
            if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
            return;
        }
        if (callee->params[k].abi_byval_size > 0u) {
            uint64_t bsz = callee->params[k].abi_byval_size;
            uint32_t bal = callee->params[k].abi_byval_align;
            uint32_t max_bal = pir_target_max_native_alloca_align(target);
            if (max_bal > 64u) max_bal = 64u;
            uint32_t eff_bal = (bal == 0u) ? (uint32_t)ptr_bytes : bal;
            if (memcpy_cid == PIR_INVALID_ID || ptr_bytes < 4u || bsz > 256u ||
                eff_bal > max_bal || (bal != 0u && (bal & (bal - 1u)) != 0u) ||
                callee->params[k].type.kind != PIR_TYPE_SCALAR ||
                callee->params[k].type.u.scalar != PIR_SCALAR_PTR ||
                callee->params[k].type.addrspace != 0u ||
                alloca_bytes > 4096u - bsz) {
                if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                return;
            }
            alloca_bytes += bsz;
        }
    }

    uint32_t n_insts = 0u;
    uint32_t n_rets  = 0u;
    bool has_call    = false;
    for (uint32_t ri = 0u; ri < ccfg->rpo_len; ++ri) {
        PirBlockId cb = ccfg->rpo[ri];
        const PirBlock *blk = &callee->blocks.data[cb];

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            n_insts += inst_inline_cost(callee, ins, target);
            if (n_insts > INLINE_MAX_INSTS_SINGLE_O3_INL) {
                if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                return;
            }
            if (ins->op == PIR_OP_ALLOCA_DYN || ins->op == PIR_OP_STACKSAVE ||
                ins->op == PIR_OP_STACKRESTORE || ins->op == PIR_OP_VA_START) {
                if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                return;
            }
            if (ins->op == PIR_OP_ALLOCA_PTR) {
                if (cb != 0u || ins->imm_u64 > 4096u || alloca_bytes > 4096u - ins->imm_u64) {
                    if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                    return;
                }
                alloca_bytes += ins->imm_u64;
            }
            /* Reject any HIR-only opcodes defensively */
            if (ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_FIELD_PTR ||
                ins->op == PIR_OP_ELEM_PTR || ins->op == PIR_OP_MEMCPY ||
                ins->op == PIR_OP_MEMMOVE || ins->op == PIR_OP_MEMSET ||
                ins->op == PIR_OP_VA_ARG || ins->op == PIR_OP_VA_ARG_BUF ||
                ins->op == PIR_OP_VA_COPY || ins->op == PIR_OP_VA_END ||
                ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
                ins->op == PIR_OP_RESUME ||
                ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                return;
            }
            if (ins->op == PIR_OP_CALL_INDIRECT) {
                has_call = true;
                if (pir_call_is_returns_twice(mod, ins)) {
                    if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                    return;
                }
            }
            if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_SYM) {
                /* Cold noreturn traps and non-entry explicit noinline slow paths do not
                 * add hot-path call overhead when evaluating callee leaf status. */
                uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                bool cold_call = (tcid < mod->funcs.len &&
                                  ((mod->funcs.data[tcid].attrs & PIR_FATTR_NORETURN) != 0u ||
                                   (cb != 0u &&
                                    (mod->funcs.data[tcid].attrs & PIR_FATTR_NOINLINE) != 0u)));
                if (!cold_call) {
                    has_call = true;
                }
                /* Never inline returns_twice functions (setjmp / shadow-stack invoke frames / vfork). */
                if (pir_call_is_returns_twice(mod, ins)) {
                    if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                    return;
                }
            }
            if (ins->op == PIR_OP_RET) {
                n_rets++;
            }
        }
    }

    if (n_rets == 0u) {
        if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
        return;
    }

    out->structurally_ok = true;
    out->has_call        = has_call;
    out->has_backedge    = cfg_has_backedge(ccfg);
    out->rpo_len         = ccfg->rpo_len;
    out->inst_cost       = n_insts;
    out->alloca_bytes    = alloca_bytes;
}

static bool check_callee_inline_limits(const PirFunction *callee,
                                       const CalleeInlineInfo *info,
                                       const PirTargetSpec *target,
                                       uint32_t total_calls_to_callee,
                                       bool is_addr_taken,
                                       uint32_t const_arg_cnt,
                                       bool o3_internal_boost) {
    if (!info->structurally_ok) return false;
    bool has_const_arg = (const_arg_cnt >= 1u);
    bool single_internal = (callee->linkage == PIR_LINK_INTERNAL && total_calls_to_callee == 1u);
    bool has_inline_attr = ((callee->attrs & PIR_FATTR_INLINE) != 0u);
    bool prefer_inline = single_internal || has_inline_attr;
    bool o3_wide = (o3_internal_boost && target && target->caps.alloc_gpr >= 16u);
    bool allow_single_o3_inline = (o3_wide && single_internal && !is_addr_taken && has_inline_attr);
    bool allow_multi_const_spec = (o3_wide && callee->linkage == PIR_LINK_INTERNAL &&
                                   !is_addr_taken && has_inline_attr && const_arg_cnt >= 2u);
    bool allow_o3_explicit_inline = (o3_wide && callee->linkage == PIR_LINK_INTERNAL &&
                                     !is_addr_taken && has_inline_attr);
    bool allow_large_single_const = (single_internal && !is_addr_taken && has_const_arg &&
                                     (!target || target->caps.max_int_bits == 0u ||
                                      target->caps.max_int_bits > 16u));
    bool allow_o3_internal = (o3_internal_boost &&
                              callee->linkage == PIR_LINK_INTERNAL &&
                              !is_addr_taken &&
                              target && target->caps.alloc_gpr >= 10u);
    /* At -O3, allow single intra-module call sites of non-weak exported helpers
     * (e.g. Fortran subroutines/functions) a moderate budget while keeping the export. */
    bool allow_o3_single_export = (o3_internal_boost &&
                                   callee->linkage == PIR_LINK_EXPORT &&
                                   !callee->is_weak_extern &&
                                   total_calls_to_callee == 1u &&
                                   !is_addr_taken &&
                                   target && target->caps.alloc_gpr >= 10u);
    uint32_t max_blocks = allow_single_o3_inline   ? INLINE_MAX_BLOCKS_SINGLE_O3_INL
                        : allow_multi_const_spec   ? INLINE_MAX_BLOCKS_CONST_SPEC
                        : allow_o3_explicit_inline ? 160u
                        : allow_large_single_const ? INLINE_MAX_BLOCKS_SINGLE_CONST
                        : prefer_inline            ? INLINE_MAX_BLOCKS_SINGLE_CALL
                        : allow_o3_internal        ? INLINE_MAX_BLOCKS_O3_INTERNAL
                        : allow_o3_single_export   ? 24u
                                                   : INLINE_MAX_BLOCKS_GENERAL;
    uint32_t max_insts  = allow_single_o3_inline   ? INLINE_MAX_INSTS_SINGLE_O3_INL
                        : allow_multi_const_spec   ? INLINE_MAX_INSTS_CONST_SPEC
                        : allow_o3_explicit_inline ? 960u
                        : allow_large_single_const ? INLINE_MAX_INSTS_SINGLE_CONST
                        : prefer_inline            ? INLINE_MAX_INSTS_SINGLE_CALL
                        : allow_o3_internal        ? INLINE_MAX_INSTS_O3_INTERNAL
                        : allow_o3_single_export   ? 140u
                                                   : INLINE_MAX_INSTS_GENERAL;
    if (info->rpo_len > max_blocks || info->inst_cost > max_insts) return false;
    /* Bound non-leaf multi-call callees to control register pressure across calls, while
     * allowing explicit `inline` helpers and multi-const-arg specializations room to fold. */
    if (!single_internal && !allow_o3_single_export && info->has_call && !allow_multi_const_spec) {
        uint32_t max_nonleaf = allow_o3_explicit_inline ? 640u
                             : has_inline_attr          ? (o3_internal_boost ? 160u : 96u)
                                                        : (has_const_arg ? 64u : 32u);
        if (info->inst_cost > max_nonleaf) return false;
    }
    return true;
}

typedef struct {
    const PirInst *call_ins;
    PirInstId      rbuf_alloca;
} InlineCabiRbufCtx;

static bool inline_cabi_rbuf_filter(const PirModule *mod, const PirFunction *fn,
                                    PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                    const PirInst *ins, const PirInstId *root_alloca,
                                    const uint32_t *use_count, bool *non_esc, void *user) {
    (void)bid; (void)inst_pos; (void)iid; (void)non_esc;
    const InlineCabiRbufCtx *rctx = (const InlineCabiRbufCtx *)user;
    uint32_t nvals = fn->values.len;
    if (ins == rctx->call_ins) {
        for (uint32_t k = 2u; k < ins->operand_count; ++k) {
            if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals &&
                root_alloca[ins->operands[k].u.val] == rctx->rbuf_alloca) {
                return false;
            }
        }
        return true;
    }
    if (ins->op != PIR_OP_CALL || ins->operand_count < 2u ||
        ins->operands[0].kind != PIR_OPER_SYM) {
        return false;
    }
    bool uses_rbuf = false;
    for (uint32_t k = 1u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals &&
            root_alloca[ins->operands[k].u.val] == rctx->rbuf_alloca) {
            uses_rbuf = true;
            break;
        }
    }
    if (!uses_rbuf) return false;
    /* Standard libc memory ops never capture pointer addresses (provided retval is unused). */
    if (pir_call_stdlib_mem_kind(mod, ins) != PIR_STDLIB_MEM_NONE) {
        uint32_t rc = pir_inst_result_count(ins);
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId rv = pir_inst_result(ins, r);
            if (rv != PIR_INVALID_ID && rv < nvals && use_count[rv] > 0u) {
                return false;
            }
        }
        return true;
    }
    /* Passing rbuf exclusively as byval args to direct calls copies bytes and never captures &rbuf. */
    if (ins->sig_id == PIR_INVALID_ID) {
        uint32_t dcid = pir_mod_find_func(mod, &ins->operands[0]);
        if (dcid < mod->funcs.len) {
            const PirFunction *dc = &mod->funcs.data[dcid];
            if (ins->operand_count == 1u + dc->param_count) {
                for (uint32_t k = 1u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL &&
                        ins->operands[k].u.val < nvals &&
                        root_alloca[ins->operands[k].u.val] == rctx->rbuf_alloca &&
                        dc->params[k - 1u].abi_byval_size == 0u) {
                        return false;
                    }
                }
                return true;
            }
        }
    }
    return false;
}

static bool call_site_matches_callee(const PirModule *mod, const PirFunction *caller,
                                     const PirInst *call_ins, const PirFunction *callee,
                                     uint8_t ptr_bytes) {
    if (call_ins->sig_id != PIR_INVALID_ID) return false;
    if (call_ins->operand_count != 1u + callee->param_count) return false;

    if (callee->cabi_ret.kind != PIR_CABI_RET_NONE) {
        /* Only inline sret callees when arg 0 is a fresh, non-escaping local
         * alloca.ptr that does not alias any other call argument (including derived
         * ptr_add/bitcast pointers). */
        const PirOperand *rbuf = &call_ins->operands[1];
        if (rbuf->kind != PIR_OPER_VAL || rbuf->u.val >= caller->values.len) return false;
        PirInstId rdef = caller->values.data[rbuf->u.val].def_inst;
        if (rdef == PIR_INVALID_ID || rdef >= caller->insts.len ||
            caller->insts.data[rdef].op != PIR_OP_ALLOCA_PTR) {
            return false;
        }
        InlineCabiRbufCtx rctx;
        rctx.call_ins    = call_ins;
        rctx.rbuf_alloca = rdef;
        bool *non_esc = pir_fn_find_nonescaping_allocas(mod, caller, true,
                                                        inline_cabi_rbuf_filter, &rctx, NULL);
        bool rbuf_ok = non_esc[rdef];
        free(non_esc);
        if (!rbuf_ok) return false;
        for (uint32_t k = 2u; k < call_ins->operand_count; ++k) {
            PirPtrInfo pi = pir_alias_decompose(caller, call_ins->operands[k], ptr_bytes);
            if (pi.kind == PIR_PTR_ALLOCA && pi.obj_id == rdef) {
                return false;
            }
        }
    }

    uint32_t crc    = pir_fn_ret_count(callee);
    uint32_t got_rc = pir_inst_result_count(call_ins);
    if (got_rc > 0u) {
        if (got_rc != crc) return false;
        for (uint32_t r = 0u; r < got_rc; ++r) {
            PirValueId rv = pir_inst_result(call_ins, r);
            if (rv == PIR_INVALID_ID || rv >= caller->values.len) return false;
            if (!pir_type_eq(caller->values.data[rv].type, pir_fn_ret_type(callee, r))) {
                return false;
            }
        }
    }

    for (uint32_t k = 0u; k < callee->param_count; ++k) {
        const PirOperand *arg = &call_ins->operands[1u + k];
        if (arg->kind == PIR_OPER_VAL) {
            if (arg->u.val >= caller->values.len) return false;
            if (!pir_type_eq(caller->values.data[arg->u.val].type, callee->params[k].type)) {
                return false;
            }
        } else if (callee->params[k].abi_byval_size > 0u) {
            /* byval parameters must receive a concrete pointer value to copy from. */
            return false;
        } else if (arg->kind == PIR_OPER_IMM_INT || arg->kind == PIR_OPER_IMM_FLOAT ||
                   arg->kind == PIR_OPER_SYM || arg->kind == PIR_OPER_UNDEF) {
            /* Materialized via PIR_OP_CONST in caller before entry jump */
        } else {
            return false;
        }
    }
    return true;
}

static PirOperand remap_operand(PirOperand op, const PirValueId *val_map, uint32_t callee_nvals) {
    if (op.kind == PIR_OPER_VAL && op.u.val < callee_nvals && val_map[op.u.val] != PIR_INVALID_ID) {
        op.u.val = val_map[op.u.val];
    }
    return op;
}

static uint32_t seed_next_inl_loc_id(const PirModule *mod) {
    uint32_t next_id = mod->dbg_recs.len;
    for (uint32_t i = 0u; i < mod->dbg_recs.len; ++i) {
        const char *s = mod->dbg_recs.data[i].id_name;
        if (!s || strncmp(s, "inl_loc_", 8u) != 0) continue;
        const char *p = s + 8u;
        if (*p < '0' || *p > '9') continue;
        uint64_t val = 0u;
        bool ok = true;
        while (*p) {
            if (*p < '0' || *p > '9') { ok = false; break; }
            val = val * 10u + (uint64_t)(*p - '0');
            if (val >= (uint64_t)UINT32_MAX - 1u) { ok = false; break; }
            p++;
        }
        if (ok && (uint32_t)val >= next_id) {
            next_id = (uint32_t)val + 1u;
        }
    }
    return next_id;
}

static PirDbgId clone_inlined_at_chain(PirModule *mod, PirDbgId orig_loc,
                                       PirDbgId tail_inlined_at, uint32_t *next_inl_loc_id) {
    PirDbgId chain[32];
    uint32_t depth = 0u;
    PirDbgId cur = orig_loc;
    while (cur != PIR_INVALID_ID && cur < mod->dbg_recs.len &&
           mod->dbg_recs.data[cur].kind == PIR_DBG_LOC && depth < 32u) {
        chain[depth++] = cur;
        cur = mod->dbg_recs.data[cur].u.loc.inlined_at;
    }
    PirDbgId parent = tail_inlined_at;
    for (uint32_t k = depth; k > 0u; --k) {
        PirDbgRec src = mod->dbg_recs.data[chain[k - 1u]];
        char name_buf[32];
        snprintf(name_buf, sizeof(name_buf), "inl_loc_%u", (*next_inl_loc_id)++);
        src.id_name          = pir_arena_strdup(&mod->arena, name_buf);
        src.u.loc.inlined_at = parent;
        parent = mod->dbg_recs.len;
        PIR_VEC_PUSH(&mod->dbg_recs, src);
    }
    return parent;
}

static void inline_call_site(PirModule *mod, PirFunction *caller,
                             PirBlockId caller_bid, uint32_t call_pos,
                             const PirFunction *callee, const PirCfg *ccfg,
                             PirFuncId memcpy_cid, uint8_t ptr_bytes,
                             uint32_t *next_inl_loc_id) {
    PirInstId call_iid = caller->blocks.data[caller_bid].insts.data[call_pos];
    uint32_t ret_cnt   = pir_inst_result_count(&caller->insts.data[call_iid]);
    PirValueId *ret_vids = ret_cnt > 0u ? (PirValueId *)malloc(ret_cnt * sizeof(PirValueId)) : NULL;
    if (ret_cnt > 0u && !ret_vids) abort();
    for (uint32_t r = 0u; r < ret_cnt; ++r) {
        ret_vids[r] = pir_inst_result(&caller->insts.data[call_iid], r);
    }
    uint32_t call_loc  = caller->insts.data[call_iid].loc_idx;
    uint32_t call_line = caller->insts.data[call_iid].src_line;
    const PirOperand *call_args = caller->insts.data[call_iid].operands + 1u;

    uint32_t callee_nvals = callee->values.len;
    uint32_t callee_nblks = callee->blocks.len;
    PirValueId *val_map = (PirValueId *)malloc(((size_t)callee_nvals + 1u) * sizeof(PirValueId));
    PirBlockId *blk_map = (PirBlockId *)malloc(((size_t)callee_nblks + 1u) * sizeof(PirBlockId));
    uint32_t   *loc_map = NULL;
    uint32_t    callee_nlocs = callee->locs.len;
    if (!val_map || !blk_map) abort();
    for (uint32_t v = 0u; v < callee_nvals; ++v) val_map[v] = PIR_INVALID_ID;
    for (uint32_t b = 0u; b < callee_nblks; ++b) blk_map[b] = PIR_INVALID_ID;

    /* Preserve inlined debug location chains when call site has a debug scope. */
    if (callee_nlocs > 1u && call_loc > 0u && call_loc < caller->locs.len) {
        const PirSourceLoc *cloc = &caller->locs.data[call_loc];
        PirDbgId cscope = (cloc->scope_id != PIR_INVALID_ID) ? cloc->scope_id : caller->dbg_id;
        if (cscope != PIR_INVALID_ID) {
            PirDbgId call_dloc = mod->dbg_recs.len;
            char name_buf[32];
            snprintf(name_buf, sizeof(name_buf), "inl_loc_%u", (*next_inl_loc_id)++);
            PirDbgRec lr;
            memset(&lr, 0, sizeof(lr));
            lr.id_name          = pir_arena_strdup(&mod->arena, name_buf);
            lr.kind             = PIR_DBG_LOC;
            lr.src_line         = call_line;
            lr.u.loc.file       = cloc->file_id;
            lr.u.loc.line       = cloc->line;
            lr.u.loc.col        = cloc->col;
            lr.u.loc.scope      = cscope;
            lr.u.loc.inlined_at = cloc->inlined_at;
            PIR_VEC_PUSH(&mod->dbg_recs, lr);

            loc_map = (uint32_t *)calloc(callee_nlocs, sizeof(uint32_t));
            if (!loc_map) abort();
            for (uint32_t li = 1u; li < callee_nlocs; ++li) {
                PirSourceLoc nsl = callee->locs.data[li];
                if (nsl.scope_id == PIR_INVALID_ID) nsl.scope_id = callee->dbg_id;
                nsl.inlined_at = clone_inlined_at_chain(mod, nsl.inlined_at, call_dloc, next_inl_loc_id);
                loc_map[li] = caller->locs.len;
                PIR_VEC_PUSH(&caller->locs, nsl);
            }
        }
    }

    /* 1. Map callee parameters; materialize immediate/symbol/undef args and copy byval params. */
    PirInstIdVec hoisted_allocas = {0};
    PirInstIdVec arg_consts = {0};
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_ty = pir_type_scalar(ptr_bytes >= 8u ? PIR_SCALAR_I64 : PIR_SCALAR_I32);
    for (uint32_t k = 0u; k < callee->param_count; ++k) {
        PirValueId pv = callee->params[k].val_id;
        PirOperand arg = call_args[k];
        if (callee->params[k].abi_byval_size > 0u) {
            uint64_t bsz = callee->params[k].abi_byval_size;
            uint32_t bal = callee->params[k].abi_byval_align;
            if (bal == 0u) bal = ptr_bytes;
            PirValueId tmp = pir_fn_new_val(mod, caller, "byv", ptr_ty, 0u, PIR_INVALID_ID, 0u);
            PirInst ai = pir_make_inst(PIR_OP_ALLOCA_PTR, ptr_ty, call_line, 0u);
            ai.imm_u64    = bsz;
            ai.align      = bal;
            ai.results[0] = tmp;
            PirInstId aiid = caller->insts.len;
            PIR_VEC_PUSH(&caller->insts, ai);
            caller->values.data[tmp].def_inst = aiid;
            PIR_VEC_PUSH(&hoisted_allocas, aiid);

            PirInst mc = pir_make_inst(PIR_OP_CALL, ptr_ty, call_line, call_loc);
            mc.flags         = PIR_FLAG_NOUNWIND;
            mc.operand_count = 4u;
            mc.operands      = pir_alloc_ops(mod, 4u);
            mc.operands[0]   = pir_op_sym_func(mod->funcs.data[memcpy_cid].name, memcpy_cid);
            mc.operands[1]   = pir_op_val(tmp, ptr_ty);
            mc.operands[2]   = pir_op_val(arg.u.val, ptr_ty);
            mc.operands[3]   = pir_op_imm_i(bsz, false, idx_ty);
            pir_fn_append_inst(caller, &arg_consts, mc);
            val_map[pv] = tmp;
        } else if (arg.kind == PIR_OPER_VAL) {
            val_map[pv] = arg.u.val;
        } else {
            val_map[pv] = pir_emit_materialize_op(mod, caller, caller_bid, &arg_consts,
                                                  PIR_INVALID_ID, "iv",
                                                  callee->params[k].type, arg,
                                                  call_line, call_loc);
        }
    }

    /* 2. Create continuation block and split caller_bid right after call_pos. */
    PirBlockId cont_bid = pir_fn_new_block(mod, caller, "inl_c", call_line);
    for (uint32_t r = 0u; r < ret_cnt; ++r) {
        if (ret_vids[r] != PIR_INVALID_ID) {
            uint32_t pslot = caller->blocks.data[cont_bid].params.len;
            PIR_VEC_PUSH(&caller->blocks.data[cont_bid].params, ret_vids[r]);
            caller->values.data[ret_vids[r]].def_block   = cont_bid;
            caller->values.data[ret_vids[r]].def_inst    = PIR_INVALID_ID;
            caller->values.data[ret_vids[r]].param_index = pslot;
        }
    }

    PirInstIdVec kept_allocas = {0};
    uint32_t orig_len = caller->blocks.data[caller_bid].insts.len;
    for (uint32_t j = call_pos + 1u; j < orig_len; ++j) {
        PirInstId miid = caller->blocks.data[caller_bid].insts.data[j];
        if (caller_bid == 0u && caller->insts.data[miid].op == PIR_OP_ALLOCA_PTR) {
            PIR_VEC_PUSH(&kept_allocas, miid);
            continue;
        }
        PIR_VEC_PUSH(&caller->blocks.data[cont_bid].insts, miid);
        PirInst *mi = &caller->insts.data[miid];
        uint32_t mrc = pir_inst_result_count(mi);
        for (uint32_t r = 0u; r < mrc; ++r) {
            PirValueId rv = pir_inst_result(mi, r);
            if (rv != PIR_INVALID_ID) caller->values.data[rv].def_block = cont_bid;
        }
    }
    caller->blocks.data[caller_bid].insts.len = call_pos;
    for (uint32_t j = 0u; j < kept_allocas.len; ++j) {
        PIR_VEC_PUSH(&caller->blocks.data[caller_bid].insts, kept_allocas.data[j]);
    }
    for (uint32_t j = 0u; j < arg_consts.len; ++j) {
        PIR_VEC_PUSH(&caller->blocks.data[caller_bid].insts, arg_consts.data[j]);
    }
    PIR_VEC_FREE(&kept_allocas);
    PIR_VEC_FREE(&arg_consts);

    /* 3. Pass 1: Allocate cloned blocks, block params, and instruction result ValueIds. */
    for (uint32_t ri = 0u; ri < ccfg->rpo_len; ++ri) {
        PirBlockId cb = ccfg->rpo[ri];
        const PirBlock *cblk = &callee->blocks.data[cb];
        PirBlockId nb = pir_fn_new_block(mod, caller, "inl_b", call_line);
        blk_map[cb] = nb;

        for (uint32_t pi = 0u; pi < cblk->params.len; ++pi) {
            PirValueId old_bp = cblk->params.data[pi];
            PirType bpty = callee->values.data[old_bp].type;
            PirValueId new_bp = pir_fn_new_val(mod, caller, "iv", bpty, nb, PIR_INVALID_ID, pi);
            PIR_VEC_PUSH(&caller->blocks.data[nb].params, new_bp);
            val_map[old_bp] = new_bp;
        }

        for (uint32_t j = 0u; j < cblk->insts.len; ++j) {
            const PirInst *ci = &callee->insts.data[cblk->insts.data[j]];
            if (ci->op == PIR_OP_RET) continue;
            uint32_t crc = pir_inst_result_count(ci);
            for (uint32_t r = 0u; r < crc; ++r) {
                PirValueId crv = pir_inst_result(ci, r);
                if (crv != PIR_INVALID_ID) {
                    PirType rty = callee->values.data[crv].type;
                    val_map[crv] = pir_fn_new_val(mod, caller, "iv", rty, nb, PIR_INVALID_ID, r);
                }
            }
        }
    }

    /* 4. Jump from caller_bid to cloned callee entry block. */
    {
        PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), call_line, call_loc);
        jmp.targets[0].target = blk_map[0];
        PirInstId jiid = caller->insts.len;
        PIR_VEC_PUSH(&caller->insts, jmp);
        PIR_VEC_PUSH(&caller->blocks.data[caller_bid].insts, jiid);
    }

    /* 5. Pass 2: Clone instructions, convert RET -> JMP cont_bid, hoist entry alloca.ptr. */
    for (uint32_t ri = 0u; ri < ccfg->rpo_len; ++ri) {
        PirBlockId cb = ccfg->rpo[ri];
        PirBlockId nb = blk_map[cb];
        const PirBlock *cblk = &callee->blocks.data[cb];

        for (uint32_t j = 0u; j < cblk->insts.len; ++j) {
            const PirInst *ci = &callee->insts.data[cblk->insts.data[j]];
            if (ci->op == PIR_OP_RET) {
                PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), call_line, call_loc);
                jmp.targets[0].target = cont_bid;
                if (ret_cnt > 0u && ci->operand_count == ret_cnt) {
                    jmp.targets[0].args = pir_alloc_ops(mod, ret_cnt);
                    for (uint32_t r = 0u; r < ret_cnt; ++r) {
                        jmp.targets[0].args[r] = remap_operand(ci->operands[r], val_map, callee_nvals);
                    }
                    jmp.targets[0].arg_count = ret_cnt;
                } else {
                    for (uint32_t r = 0u; r < ci->operand_count; ++r) {
                        PirOperand rop = remap_operand(ci->operands[r], val_map, callee_nvals);
                        if (pir_op_is_tls_sym(mod, &rop)) {
                            PirInst ai = pir_make_inst(PIR_OP_ADDR, pir_type_scalar(PIR_SCALAR_PTR), call_line, call_loc);
                            ai.operand_count = 1u;
                            ai.operands      = pir_alloc_ops(mod, 1u);
                            ai.operands[0]   = rop;
                            ai.results[0]    = pir_fn_new_val(mod, caller, "inl_tls",
                                                              pir_type_scalar(PIR_SCALAR_PTR),
                                                              nb, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(caller, &caller->blocks.data[nb].insts, ai);
                        }
                    }
                }
                PirInstId jiid = caller->insts.len;
                PIR_VEC_PUSH(&caller->insts, jmp);
                PIR_VEC_PUSH(&caller->blocks.data[nb].insts, jiid);
                continue;
            }

            PirInst ni = pir_clone_inst_remapped(mod, caller, nb, ci,
                                                 val_map, callee_nvals,
                                                 blk_map, callee_nblks, NULL);
            if (ci->op == PIR_OP_ALLOCA_PTR) {
                ni.loc_idx = 0u;
            } else if (loc_map && ci->loc_idx > 0u && ci->loc_idx < callee_nlocs) {
                ni.loc_idx = loc_map[ci->loc_idx];
            } else {
                ni.loc_idx = call_loc;
            }
            ni.src_line = call_line;

            uint32_t crc = pir_inst_result_count(ci);
            PirInstId new_iid = caller->insts.len;
            PIR_VEC_PUSH(&caller->insts, ni);

            if (ni.op == PIR_OP_ALLOCA_PTR) {
                PIR_VEC_PUSH(&hoisted_allocas, new_iid);
                if (ni.results[0] != PIR_INVALID_ID) {
                    caller->values.data[ni.results[0]].def_block = 0u;
                    caller->values.data[ni.results[0]].def_inst  = new_iid;
                }
            } else {
                PIR_VEC_PUSH(&caller->blocks.data[nb].insts, new_iid);
                for (uint32_t r = 0u; r < crc; ++r) {
                    PirValueId nrv = pir_inst_result(&ni, r);
                    if (nrv != PIR_INVALID_ID) {
                        caller->values.data[nrv].def_block = nb;
                        caller->values.data[nrv].def_inst  = new_iid;
                    }
                }
            }
        }
    }

    pir_fn_prepend_entry_insts(caller, &hoisted_allocas);
    free(ret_vids);
    free(loc_map);
    free(val_map);
    free(blk_map);
}

static bool func_calls_target(const PirModule *mod, const PirFunction *fn, uint32_t target_fi) {
    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[bi];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                pir_mod_find_func(mod, &ins->operands[0]) == target_fi) {
                return true;
            }
        }
    }
    return false;
}

/* Build bottom-up (post-order DFS) call-graph ordering so leaf helpers inline
 * into their callers before those callers are evaluated as callees. */
static uint32_t build_bottom_up_order(const PirModule *mod, uint32_t *order) {
    uint32_t nfuncs = mod->funcs.len;
    uint32_t *deg = (uint32_t *)calloc((size_t)nfuncs + 1u, sizeof(uint32_t));
    if (!deg) abort();

    uint32_t total_edges = 0u;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs && cid != fi && mod->funcs.data[cid].is_defined) {
                        deg[fi]++;
                        total_edges++;
                    }
                }
            }
        }
    }

    uint32_t *off   = (uint32_t *)malloc(((size_t)nfuncs + 1u) * sizeof(uint32_t));
    uint32_t *cur   = (uint32_t *)malloc(((size_t)nfuncs + 1u) * sizeof(uint32_t));
    uint32_t *edges = (uint32_t *)malloc(((size_t)total_edges + 1u) * sizeof(uint32_t));
    uint8_t  *state = (uint8_t *)calloc(nfuncs, sizeof(uint8_t));
    uint32_t *stk_f = (uint32_t *)malloc(((size_t)nfuncs + 1u) * sizeof(uint32_t));
    uint32_t *stk_e = (uint32_t *)malloc(((size_t)nfuncs + 1u) * sizeof(uint32_t));
    if (!off || !cur || !edges || !state || !stk_f || !stk_e) abort();

    uint32_t acc = 0u;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        off[fi] = acc;
        cur[fi] = acc;
        acc += deg[fi];
    }
    off[nfuncs] = acc;

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs && cid != fi && mod->funcs.data[cid].is_defined) {
                        edges[cur[fi]++] = cid;
                    }
                }
            }
        }
    }

    uint32_t order_len = 0u;
    for (uint32_t root = 0u; root < nfuncs; ++root) {
        if (state[root] != 0u || !mod->funcs.data[root].is_defined) continue;
        uint32_t sp = 0u;
        state[root] = 1u;
        stk_f[sp]   = root;
        stk_e[sp]   = off[root];
        sp++;
        while (sp > 0u) {
            uint32_t u = stk_f[sp - 1u];
            uint32_t e = stk_e[sp - 1u];
            if (e < off[u + 1u]) {
                stk_e[sp - 1u] = e + 1u;
                uint32_t v = edges[e];
                if (state[v] == 0u) {
                    state[v]  = 1u;
                    stk_f[sp] = v;
                    stk_e[sp] = off[v];
                    sp++;
                }
            } else {
                state[u] = 2u;
                order[order_len++] = u;
                sp--;
            }
        }
    }

    free(stk_e);
    free(stk_f);
    free(state);
    free(edges);
    free(cur);
    free(off);
    free(deg);
    return order_len;
}

static void snapshot_func_for_self_inline(const PirFunction *src, PirFunction *dst) {
    *dst = *src;
    dst->blocks.data = NULL; dst->blocks.len = 0u; dst->blocks.cap = 0u;
    dst->insts.data  = NULL; dst->insts.len  = 0u; dst->insts.cap  = 0u;
    dst->values.data = NULL; dst->values.len = 0u; dst->values.cap = 0u;

    if (src->blocks.len > 0u) {
        dst->blocks.data = (PirBlock *)malloc(src->blocks.len * sizeof(PirBlock));
        if (!dst->blocks.data) abort();
        dst->blocks.len = src->blocks.len;
        dst->blocks.cap = src->blocks.len;
        for (uint32_t b = 0u; b < src->blocks.len; ++b) {
            PirBlock *db = &dst->blocks.data[b];
            const PirBlock *sb = &src->blocks.data[b];
            *db = *sb;
            db->params.data = NULL; db->params.len = 0u; db->params.cap = 0u;
            db->insts.data  = NULL; db->insts.len  = 0u; db->insts.cap  = 0u;
            if (sb->params.len > 0u) {
                db->params.data = (PirValueId *)malloc(sb->params.len * sizeof(PirValueId));
                if (!db->params.data) abort();
                memcpy(db->params.data, sb->params.data, sb->params.len * sizeof(PirValueId));
                db->params.len = sb->params.len;
                db->params.cap = sb->params.len;
            }
            if (sb->insts.len > 0u) {
                db->insts.data = (PirInstId *)malloc(sb->insts.len * sizeof(PirInstId));
                if (!db->insts.data) abort();
                memcpy(db->insts.data, sb->insts.data, sb->insts.len * sizeof(PirInstId));
                db->insts.len = sb->insts.len;
                db->insts.cap = sb->insts.len;
            }
        }
    }
    if (src->insts.len > 0u) {
        dst->insts.data = (PirInst *)malloc(src->insts.len * sizeof(PirInst));
        if (!dst->insts.data) abort();
        memcpy(dst->insts.data, src->insts.data, src->insts.len * sizeof(PirInst));
        dst->insts.len = src->insts.len;
        dst->insts.cap = src->insts.len;
    }
    if (src->values.len > 0u) {
        dst->values.data = (PirValueDef *)malloc(src->values.len * sizeof(PirValueDef));
        if (!dst->values.data) abort();
        memcpy(dst->values.data, src->values.data, src->values.len * sizeof(PirValueDef));
        dst->values.len = src->values.len;
        dst->values.cap = src->values.len;
    }
}

static void free_func_snapshot(PirFunction *snap) {
    for (uint32_t b = 0u; b < snap->blocks.len; ++b) {
        free(snap->blocks.data[b].params.data);
        free(snap->blocks.data[b].insts.data);
    }
    free(snap->blocks.data);
    free(snap->insts.data);
    free(snap->values.data);
}

static bool self_inline_tiny_o3(PirModule *mod, const PirTargetSpec *target,
                                PirFuncId fi, PirFuncId memcpy_cid,
                                uint32_t *next_inl_loc_id) {
    PirFunction *fn = &mod->funcs.data[fi];
    if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL ||
        fn->linkage == PIR_LINK_WEAK || fn->is_variadic ||
        (fn->attrs & PIR_FATTR_NOINLINE) != 0u) {
        return false;
    }
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool changed = false;

    /* At -O3, allow up to 2 rounds of bounded self-inlining for tiny non-alloca recursive functions. */
    for (uint32_t round = 0u; round < 2u; ++round) {
        if (fn->insts.len > 60u || fn->blocks.len > 20u) break;

        PirFunction snap;
        snapshot_func_for_self_inline(fn, &snap);
        PirCfg scfg;
        pir_cfg_build(&scfg, &snap);

        CalleeInlineInfo sinfo;
        analyze_callee_inline_info(mod, &snap, &scfg, target, memcpy_cid, &sinfo);
        bool ok = check_callee_inline_limits(&snap, &sinfo, target, 2u, true, false, false);
        uint32_t snap_insts = sinfo.inst_cost;
        uint64_t snap_alloca_bytes = sinfo.alloca_bytes;
        bool has_loop = sinfo.has_backedge;
        uint32_t self_calls = 0u;
        if (ok && snap_alloca_bytes == 0u) {
            for (uint32_t ri = 0u; ri < scfg.rpo_len; ++ri) {
                const PirBlock *sb = &snap.blocks.data[scfg.rpo[ri]];
                for (uint32_t j = 0u; j < sb->insts.len; ++j) {
                    const PirInst *sins = &snap.insts.data[sb->insts.data[j]];
                    if (sins->op == PIR_OP_CALL && sins->operand_count >= 1u &&
                        sins->unwind_lpad_id == 0u &&
                        pir_mod_find_func(mod, &sins->operands[0]) == fi &&
                        call_site_matches_callee(mod, &snap, sins, &snap, ptr_bytes)) {
                        self_calls++;
                    }
                }
            }
        }
        bool eligible = ok && snap_alloca_bytes == 0u && self_calls >= 1u &&
            (has_loop
                ? (round == 0u && self_calls == 1u && snap_insts <= 20u && scfg.rpo_len <= 8u)
                : (round == 0u ? (self_calls <= 3u && snap_insts <= 28u && scfg.rpo_len <= 10u)
                               : (self_calls <= 4u && snap_insts <= 56u && scfg.rpo_len <= 20u)));
        if (!eligible) {
            pir_cfg_destroy(&scfg);
            free_func_snapshot(&snap);
            break;
        }

        uint32_t orig_ninsts = fn->insts.len;
        bool did_any = false;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            for (uint32_t j = 0u; j < fn->blocks.data[bi].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[bi].insts.data[j];
                if (iid >= orig_ninsts) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op != PIR_OP_CALL || ins->operand_count < 1u || ins->unwind_lpad_id > 0u) {
                    continue;
                }
                if (pir_mod_find_func(mod, &ins->operands[0]) != fi) continue;
                if (!call_site_matches_callee(mod, fn, ins, &snap, ptr_bytes)) continue;

                inline_call_site(mod, fn, bi, j, &snap, &scfg, memcpy_cid, ptr_bytes,
                                 next_inl_loc_id);
                did_any = true;
                changed = true;
                break;
            }
        }
        pir_cfg_destroy(&scfg);
        free_func_snapshot(&snap);
        if (!did_any) break;
    }
    return changed;
}

static void mark_addr_taken_by_name(const PirModule *mod, const PirSymMap *fn_map,
                                    const char *name, bool *is_addr_taken) {
    if (!name) return;
    const char *canon = pir_mod_resolve_alias_name(mod, name);
    uint32_t fi = 0u;
    if (pir_symmap_get(fn_map, canon, &fi)) {
        is_addr_taken[fi] = true;
    }
}

static bool *build_addr_taken_map(const PirModule *mod) {
    uint32_t nfuncs = mod->funcs.len;
    bool *is_addr_taken = (bool *)calloc(nfuncs, sizeof(bool));
    if (!is_addr_taken) abort();

    PirSymMap fn_map;
    pir_symmap_init(&fn_map, nfuncs);
    bool has_naked_asm = false;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->name) pir_symmap_put_if_absent(&fn_map, fn->name, fi);
        if (fn->is_defined && fn->naked_asm != NULL) has_naked_asm = true;
    }
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined && fn->name) pir_symmap_put_if_absent(&fn_map, fn->name, fi);
    }

    for (uint32_t ai = 0u; ai < mod->aliases.len; ++ai) {
        mark_addr_taken_by_name(mod, &fn_map, mod->aliases.data[ai].target, is_addr_taken);
    }
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        const PirGlobal *g = &mod->globals.data[gi];
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            const PirGlobalItem *it = &g->items[k];
            if (it->kind == PIR_GITEM_RELOC || it->kind == PIR_GITEM_REL32) {
                mark_addr_taken_by_name(mod, &fn_map, it->sym_name, is_addr_taken);
                if (it->kind == PIR_GITEM_REL32) {
                    mark_addr_taken_by_name(mod, &fn_map, it->rel_base, is_addr_taken);
                }
            }
        }
    }
    pir_symmap_destroy(&fn_map);

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                bool is_direct_call = (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL ||
                                       ins->op == PIR_OP_INVOKE);
                uint32_t start_op = is_direct_call ? 1u : 0u;
                for (uint32_t k = start_op; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_SYM && ins->operands[k].u.sym.is_func) {
                        uint32_t cid = pir_mod_find_func(mod, &ins->operands[k]);
                        if (cid < nfuncs) is_addr_taken[cid] = true;
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        if (bt->args[k].kind == PIR_OPER_SYM && bt->args[k].u.sym.is_func) {
                            uint32_t cid = pir_mod_find_func(mod, &bt->args[k]);
                            if (cid < nfuncs) is_addr_taken[cid] = true;
                        }
                    }
                }
            }
        }
    }
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (fn->section != NULL || fn->naked_asm != NULL ||
            (fn->attrs & PIR_FATTR_NAKED) != 0u ||
            (fn->name != NULL && strcmp(fn->name, "main") == 0)) {
            is_addr_taken[fi] = true;
            continue;
        }
        if (fn->name != NULL && (mod->module_asms.len > 0u || has_naked_asm)) {
            const char *asm_name = pir_sym_is_raw(fn->name) ? (fn->name + 1) : fn->name;
            if (asm_name[0] != '\0') {
                for (uint32_t ai = 0u; ai < mod->module_asms.len && !is_addr_taken[fi]; ++ai) {
                    if (mod->module_asms.data[ai] &&
                        strstr(mod->module_asms.data[ai], asm_name) != NULL) {
                        is_addr_taken[fi] = true;
                    }
                }
                if (has_naked_asm) {
                    for (uint32_t nfi = 0u; nfi < nfuncs && !is_addr_taken[fi]; ++nfi) {
                        const PirFunction *nf = &mod->funcs.data[nfi];
                        if (nf->is_defined && nf->naked_asm != NULL &&
                            strstr(nf->naked_asm, asm_name) != NULL) {
                            is_addr_taken[fi] = true;
                        }
                    }
                }
            }
        }
    }
    return is_addr_taken;
}

bool pir_opt_inline_ex(PirModule *mod, const PirTargetSpec *target, bool o3) {
    if (mod->funcs.len == 0u) return false;
    PirFuncId memcpy_cid = inline_find_or_declare_memcpy(mod, target);
    uint32_t next_inl_loc_id = seed_next_inl_loc_id(mod);
    uint32_t nfuncs = mod->funcs.len;
    bool changed = false;

    /* Count direct calls, detect self-recursion, and track address-taken functions. */
    uint32_t *call_counts   = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
    bool     *is_self_rec   = (bool *)calloc(nfuncs, sizeof(bool));
    bool     *is_addr_taken = build_addr_taken_map(mod);
    bool     *inlined_mut   = (bool *)calloc(nfuncs, sizeof(bool));
    uint32_t *order         = (uint32_t *)malloc(nfuncs * sizeof(uint32_t));
    CalleeInlineInfo *cinfo = (CalleeInlineInfo *)calloc(nfuncs, sizeof(CalleeInlineInfo));
    if (!call_counts || !is_self_rec || !is_addr_taken || !inlined_mut || !order || !cinfo) abort();

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                bool is_direct_call = (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL ||
                                       ins->op == PIR_OP_INVOKE);
                if (is_direct_call && ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs) {
                        call_counts[cid]++;
                        if (cid == fi) is_self_rec[fi] = true;
                    }
                }
            }
        }
    }

    uint32_t order_len = build_bottom_up_order(mod, order);
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;

    for (uint32_t oi = 0u; oi < order_len; ++oi) {
        uint32_t fi = order[oi];
        PirFunction *caller = &mod->funcs.data[fi];
        if (!caller->is_defined || caller->blocks.len == 0u) continue;
        if (caller->insts.len >= INLINE_MAX_CALLER_TINY_HARD) continue;

        memset(inlined_mut, 0, nfuncs * sizeof(bool));
        uint32_t added_insts = 0u;
        uint64_t added_alloca_bytes = 0u;
        for (uint32_t bi = 0u; bi < caller->blocks.len; ++bi) {
            if (caller->insts.len >= INLINE_MAX_CALLER_TINY_HARD) {
                break;
            }
            for (uint32_t j = 0u; j < caller->blocks.data[bi].insts.len; ++j) {
                PirInstId iid = caller->blocks.data[bi].insts.data[j];
                const PirInst *ins = &caller->insts.data[iid];
                if (ins->op != PIR_OP_CALL || ins->operand_count < 1u || ins->unwind_lpad_id > 0u) continue;

                uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                if (cid == PIR_INVALID_ID || cid == fi || is_self_rec[cid] || inlined_mut[cid]) {
                    continue;
                }

                const PirFunction *callee = &mod->funcs.data[cid];
                if (!cinfo[cid].computed) {
                    analyze_callee_inline_info(mod, callee, NULL, target, memcpy_cid, &cinfo[cid]);
                }
                if (!cinfo[cid].structurally_ok) continue;
                if (!call_site_matches_callee(mod, caller, ins, callee, ptr_bytes)) continue;

                const CalleeInlineInfo *ci = &cinfo[cid];
                uint32_t callee_insts        = ci->inst_cost;
                uint64_t callee_alloca_bytes = ci->alloca_bytes;
                bool callee_has_call         = ci->has_call;
                uint32_t const_arg_cnt = call_count_const_or_rodata_args(mod, caller, ins);
                bool has_const_arg = (const_arg_cnt >= 1u);
                bool ok = check_callee_inline_limits(callee, ci, target,
                                                     call_counts[cid], is_addr_taken[cid],
                                                     const_arg_cnt, o3 && !is_self_rec[cid]);
                if (ok && is_self_rec[fi] && callee_alloca_bytes > 0u) {
                    ok = false;
                }
                if (ok && added_alloca_bytes + callee_alloca_bytes > 8192u) {
                    ok = false;
                }
                /* Avoid pulling a looping helper (e.g. cold normalize/shift) into
                 * a small reused/inline helper, which would bloat the helper and block its
                 * own inlining — except when the caller is itself too large/self-recursive
                 * to be inlined, or the callee is a single-caller constant-arg specialization. */
                bool single_const_spec = (callee->linkage == PIR_LINK_INTERNAL &&
                                          call_counts[cid] == 1u && !is_addr_taken[cid] &&
                                          has_const_arg);
                bool caller_inlinable  = (!is_self_rec[fi] &&
                                          call_counts[fi] > 0u &&
                                          caller->blocks.len <= INLINE_MAX_BLOCKS_SINGLE_CALL &&
                                          caller->insts.len <= INLINE_MAX_INSTS_SINGLE_CALL);
                if (ok && callee_insts > 24u && caller_inlinable &&
                    ((caller->attrs & PIR_FATTR_INLINE) != 0u ||
                     (call_counts[fi] > 1u && !single_const_spec)) &&
                    ci->has_backedge) {
                    ok = false;
                }
                bool is_tiny_leaf = ((!callee_has_call && callee_alloca_bytes == 0u &&
                                      callee_insts <= INLINE_TINY_MAX_INSTS &&
                                      ci->rpo_len <= INLINE_TINY_MAX_BLOCKS) ||
                                     ((callee->attrs & PIR_FATTR_INLINE) != 0u &&
                                      callee_insts <= 48u && ci->rpo_len <= 8u &&
                                      callee_alloca_bytes <= 64u));
                bool is_o3_spec_into_wrapper =
                    (o3 && target && target->caps.alloc_gpr >= 16u &&
                     callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken[cid] &&
                     (callee->attrs & PIR_FATTR_INLINE) != 0u &&
                     (call_counts[cid] == 1u || const_arg_cnt >= 2u) &&
                     caller->insts.len <= 256u);
                bool is_o3_explicit_inl =
                    (o3 && target && target->caps.alloc_gpr >= 16u &&
                     callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken[cid] &&
                     (callee->attrs & PIR_FATTR_INLINE) != 0u);
                bool budget_ok = is_tiny_leaf
                                 ? (caller->insts.len + callee_insts <= INLINE_MAX_CALLER_TINY_HARD)
                                 : is_o3_spec_into_wrapper
                                 ? (caller->insts.len + callee_insts <= 8000u &&
                                    added_insts + callee_insts <= 5000u)
                                 : is_o3_explicit_inl
                                 ? (caller->insts.len + callee_insts <= 8000u &&
                                    added_insts + callee_insts <= 3600u)
                                 : (caller->insts.len + callee_insts <= INLINE_MAX_CALLER_INSTS &&
                                    added_insts + callee_insts <= INLINE_MAX_ADDED_PER_CALLER);
                if (ok && budget_ok) {
                    bool mut_rec = func_calls_target(mod, callee, fi);
                    if (call_counts[cid] > 0u) call_counts[cid]--;
                    for (uint32_t ri = 0u; ri < ci->cfg.rpo_len; ++ri) {
                        const PirBlock *cblk = &callee->blocks.data[ci->cfg.rpo[ri]];
                        for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                            const PirInst *cins = &callee->insts.data[cblk->insts.data[cj]];
                            if (cins->op == PIR_OP_CALL && cins->operand_count >= 1u) {
                                uint32_t tcid = pir_mod_find_func(mod, &cins->operands[0]);
                                if (tcid < nfuncs) call_counts[tcid]++;
                            }
                        }
                    }
                    inline_call_site(mod, caller, bi, j, callee, &ci->cfg, memcpy_cid, ptr_bytes,
                                     &next_inl_loc_id);
                    if (cinfo[fi].has_cfg) {
                        pir_cfg_destroy(&cinfo[fi].cfg);
                        cinfo[fi].has_cfg = false;
                    }
                    cinfo[fi].computed = false;
                    changed = true;
                    added_insts += callee_insts;
                    added_alloca_bytes += callee_alloca_bytes;
                    if (mut_rec) {
                        is_self_rec[fi] = true;
                        inlined_mut[cid] = true;
                    }
                    /* Remaining instructions of block bi moved to cont_bid (appended to blocks),
                     * which will be visited later in the outer block loop. */
                    break;
                }
            }
        }
    }

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        if (cinfo[fi].has_cfg) pir_cfg_destroy(&cinfo[fi].cfg);
    }
    free(cinfo);

    if (o3) {
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            if (is_self_rec[fi]) {
                if (self_inline_tiny_o3(mod, target, fi, memcpy_cid, &next_inl_loc_id)) {
                    changed = true;
                }
            }
        }
    }

    free(order);
    free(inlined_mut);
    free(is_addr_taken);
    free(is_self_rec);
    free(call_counts);
    return changed;
}

void pir_opt_inline(PirModule *mod, const PirTargetSpec *target) {
    (void)pir_opt_inline_ex(mod, target, false);
}

/* =========================================================================
 * Bounded Function-Pointer Specialization & Devirtualization
 * =========================================================================
 * Tracks pointer parameters that flow (directly or through internal/defined
 * call chains) to indirect calls (`call_indirect` / `tailcall_indirect`).
 * When a direct call site passes a known defined non-weak function symbol at
 * such a parameter position, clones the callee into a deduplicated internal
 * specialization with the callback bound to `addr @target`, devirtualizes the
 * indirect call(s) in the clone, and redirects the call site. The original
 * function remains intact for external callers and dynamic callbacks.
 */

#define SPEC_MAX_TRACKED_PARAMS 32u

static bool resolve_const_sym_operand(const PirModule *mod, const PirFunction *fn,
                                      PirOperand op, bool require_defined_func,
                                      PirOperand *out_sym, uint32_t *out_fid) {
    int64_t acc_off = 0;
    for (int depth = 0; depth < 8; ++depth) {
        if (op.kind == PIR_OPER_SYM) {
            if (pir_op_is_tls_sym(mod, &op)) return false;
            if (op.u.sym.offset < -(INT64_C(1) << 29) || op.u.sym.offset > (INT64_C(1) << 29)) {
                return false;
            }
            int64_t total_off = op.u.sym.offset + acc_off;
            if (total_off < -(INT64_C(1) << 29) || total_off > (INT64_C(1) << 29)) {
                return false;
            }
            if (op.u.sym.is_func) {
                if (total_off != 0) return false;
                uint32_t fid = pir_mod_find_func(mod, &op);
                if (fid >= mod->funcs.len) return false;
                const PirFunction *tf = &mod->funcs.data[fid];
                if (require_defined_func) {
                    if (!tf->is_defined || tf->linkage == PIR_LINK_WEAK || tf->is_weak_extern) {
                        return false;
                    }
                }
                if (out_sym) *out_sym = pir_op_sym_func(tf->name, fid);
                if (out_fid) *out_fid = fid;
                return true;
            }
            if (require_defined_func) return false;
            uint32_t gid = pir_mod_find_global(mod, &op);
            if (gid >= mod->globals.len) return false;
            const PirGlobal *g = &mod->globals.data[gid];
            if (g->addrspace != 0u || g->seg == PIR_GSEG_TLS) return false;
            if (out_sym) {
                PirOperand gs;
                memset(&gs, 0, sizeof(gs));
                gs.kind         = PIR_OPER_SYM;
                gs.type         = pir_type_scalar(PIR_SCALAR_PTR);
                gs.u.sym.name   = g->name;
                gs.u.sym.offset = total_off;
                gs.u.sym.is_func = false;
                gs.u.sym.id     = gid;
                *out_sym = gs;
            }
            if (out_fid) *out_fid = PIR_INVALID_ID;
            return true;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op == PIR_OP_COPY || d->op == PIR_OP_ADDR) && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (!require_defined_func && d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
            int64_t step = 0;
            if (pir_op_const_i64(fn, d->operands[1], &step) &&
                step >= -(INT64_C(1) << 29) && step <= (INT64_C(1) << 29)) {
                int64_t next_off = acc_off + step;
                if (next_off >= -(INT64_C(1) << 29) && next_off <= (INT64_C(1) << 29)) {
                    acc_off = next_off;
                    op = d->operands[0];
                    continue;
                }
            }
        }
        return false;
    }
    return false;
}

static bool devirtualize_func_indirect_calls(const PirModule *mod, PirFunction *fn) {
    bool changed = false;
    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[bi];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op != PIR_OP_CALL_INDIRECT && ins->op != PIR_OP_TAILCALL_INDIRECT) ||
                ins->operand_count < 1u || ins->sig_id >= mod->sigs.len) {
                continue;
            }
            PirOperand fn_sym;
            uint32_t fid = PIR_INVALID_ID;
            if (!resolve_const_sym_operand(mod, fn, ins->operands[0], false, &fn_sym, &fid)) {
                continue;
            }
            if (!fn_sym.u.sym.is_func || fn_sym.u.sym.offset != 0 || fid >= mod->funcs.len) {
                continue;
            }
            const PirSigDef *sig = &mod->sigs.data[ins->sig_id];
            const PirFunction *callee = &mod->funcs.data[fid];
            if (!pir_sig_matches_callee(sig, callee)) continue;
            ins->op          = (ins->op == PIR_OP_TAILCALL_INDIRECT)
                               ? PIR_OP_TAILCALL : PIR_OP_CALL;
            ins->operands[0] = fn_sym;
            ins->sig_id      = PIR_INVALID_ID;
            changed = true;
        }
    }
    return changed;
}

static uint32_t val_origin_param_idx(const PirFunction *fn, PirOperand op) {
    for (int depth = 0; depth < 8; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return UINT32_MAX;
        const PirValueDef *vd = &fn->values.data[op.u.val];
        if (vd->def_block == PIR_INVALID_ID && vd->def_inst == PIR_INVALID_ID &&
            vd->param_index < fn->param_count &&
            fn->params[vd->param_index].val_id == op.u.val) {
            return vd->param_index;
        }
        if (vd->def_inst == PIR_INVALID_ID) return UINT32_MAX;
        const PirInst *d = &fn->insts.data[vd->def_inst];
        if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        return UINT32_MAX;
    }
    return UINT32_MAX;
}

static const char *make_unique_spec_name(PirModule *mod, const char *base, uint32_t *seq_io) {
    if (!base) base = "fn";
    if (pir_sym_is_raw(base)) base++;
    char buf[256];
    for (;;) {
        uint32_t seq = (*seq_io)++;
        snprintf(buf, sizeof(buf), "%.180s__pir_spec_%u", base, seq);
        if (!mod_symbol_name_exists(mod, buf, true)) {
            return pir_arena_strdup(&mod->arena, buf);
        }
    }
}

static bool fn_can_clone_for_spec(const PirModule *mod, uint32_t fi, uint32_t max_insts) {
    const PirFunction *fn = &mod->funcs.data[fi];
    if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL ||
        fn->linkage == PIR_LINK_WEAK || fn->is_weak_extern ||
        fn->is_variadic || fn->dbg_id != PIR_INVALID_ID ||
        (fn->attrs & (PIR_FATTR_NOINLINE | PIR_FATTR_NAKED | PIR_FATTR_RETURNS_TWICE)) != 0u ||
        fn->param_count == 0u || fn->insts.len > max_insts) {
        return false;
    }
    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[bi];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->unwind_lpad_id > 0u ||
                ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
                ins->op == PIR_OP_RESUME || ins->op == PIR_OP_ALLOCA_DYN ||
                ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
                ins->op == PIR_OP_DBG_VALUE ||
                pir_call_is_returns_twice(mod, ins)) {
                return false;
            }
        }
    }
    return true;
}

static uint32_t clone_func_for_spec(PirModule *mod, uint32_t orig_fi, const char *new_name) {
    const PirFunction *src = &mod->funcs.data[orig_fi];
    PirFunction nf;
    memset(&nf, 0, sizeof(nf));
    nf.name           = new_name;
    nf.src_line       = src->src_line;
    nf.linkage        = PIR_LINK_INTERNAL;
    nf.is_weak_extern = false;
    nf.section        = NULL;
    nf.cc             = src->cc;
    nf.attrs          = src->attrs;
    nf.param_count    = src->param_count;
    nf.is_variadic    = src->is_variadic;
    nf.ret_type       = src->ret_type;
    nf.ret_count      = src->ret_count;
    nf.cabi_ret       = src->cabi_ret;
    nf.is_defined     = true;
    nf.naked_asm      = NULL;
    nf.dbg_id         = PIR_INVALID_ID;

    if (src->param_count > 0u && src->params) {
        nf.params = (PirParamDecl *)pir_arena_alloc(
            &mod->arena, (size_t)src->param_count * sizeof(PirParamDecl));
        memcpy(nf.params, src->params, (size_t)src->param_count * sizeof(PirParamDecl));
    }
    if (src->ret_count >= 2u && src->ret_types) {
        nf.ret_types = (PirType *)pir_arena_alloc(
            &mod->arena, (size_t)src->ret_count * sizeof(PirType));
        memcpy(nf.ret_types, src->ret_types, (size_t)src->ret_count * sizeof(PirType));
    }

    if (src->values.len > 0u) {
        nf.values.data = (PirValueDef *)malloc((size_t)src->values.len * sizeof(PirValueDef));
        if (!nf.values.data) abort();
        memcpy(nf.values.data, src->values.data, (size_t)src->values.len * sizeof(PirValueDef));
        nf.values.len = src->values.len;
        nf.values.cap = src->values.len;
    }

    if (src->blocks.len > 0u) {
        nf.blocks.data = (PirBlock *)calloc((size_t)src->blocks.len, sizeof(PirBlock));
        if (!nf.blocks.data) abort();
        nf.blocks.len = src->blocks.len;
        nf.blocks.cap = src->blocks.len;
        for (uint32_t b = 0u; b < src->blocks.len; ++b) {
            const PirBlock *sb = &src->blocks.data[b];
            PirBlock *db = &nf.blocks.data[b];
            db->label    = sb->label;
            db->src_line = sb->src_line;
            if (sb->params.len > 0u) {
                db->params.data = (PirValueId *)malloc((size_t)sb->params.len * sizeof(PirValueId));
                if (!db->params.data) abort();
                memcpy(db->params.data, sb->params.data, (size_t)sb->params.len * sizeof(PirValueId));
                db->params.len = sb->params.len;
                db->params.cap = sb->params.len;
            }
            if (sb->insts.len > 0u) {
                db->insts.data = (PirInstId *)malloc((size_t)sb->insts.len * sizeof(PirInstId));
                if (!db->insts.data) abort();
                memcpy(db->insts.data, sb->insts.data, (size_t)sb->insts.len * sizeof(PirInstId));
                db->insts.len = sb->insts.len;
                db->insts.cap = sb->insts.len;
            }
        }
    }

    if (src->insts.len > 0u) {
        nf.insts.data = (PirInst *)malloc((size_t)src->insts.len * sizeof(PirInst));
        if (!nf.insts.data) abort();
        nf.insts.len = src->insts.len;
        nf.insts.cap = src->insts.len;
        for (uint32_t i = 0u; i < src->insts.len; ++i) {
            PirInst ni = pir_clone_inst_remapped(mod, &nf, 0u, &src->insts.data[i],
                                                 NULL, 0u, NULL, 0u, NULL);
            ni.loc_idx = 0u;
            nf.insts.data[i] = ni;
        }
    }

    uint32_t new_fi = mod->funcs.len;
    PIR_VEC_PUSH(&mod->funcs, nf);
    return new_fi;
}

typedef struct {
    uint32_t orig_fi;
    uint32_t bound_mask;
    uint32_t bound_fids[SPEC_MAX_TRACKED_PARAMS];
    uint32_t clone_fi;
} SpecCloneEntry;

static bool collapse_entry_invariant_block_params(PirFunction *fn);

bool pir_opt_specialize_fn_ptrs(PirModule *mod, const PirTargetSpec *target, bool o3) {
    if (!mod || mod->funcs.len == 0u) return false;
    if (target && target->caps.max_int_bits > 0u && target->caps.max_int_bits <= 16u) return false;

    uint32_t max_fn_insts    = o3 ? 1200u : 400u;
    uint32_t max_clones      = o3 ? 16u : 6u;
    uint32_t max_total_insts = o3 ? 4000u : 1500u;

    SpecCloneEntry *clones = (SpecCloneEntry *)calloc(max_clones, sizeof(SpecCloneEntry));
    if (!clones) abort();
    uint32_t n_clones = 0u;
    uint32_t total_cloned_insts = 0u;
    uint32_t spec_seq = 0u;
    bool changed = false;

    for (uint32_t round = 0u; round < 4u; ++round) {
        uint32_t nfuncs = mod->funcs.len;
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            PirFunction *fn = &mod->funcs.data[fi];
            if (fn->is_defined && fn->blocks.len > 0u && fn->naked_asm == NULL) {
                if (collapse_entry_invariant_block_params(fn)) changed = true;
            }
        }

        uint32_t *direct_called = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
        uint32_t *param_called  = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
        if (!direct_called || !param_called) abort();

        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            const PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || fn->blocks.len == 0u || fn->param_count == 0u) continue;
            for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT) &&
                        ins->operand_count >= 1u && ins->sig_id < mod->sigs.len) {
                        uint32_t pk = val_origin_param_idx(fn, ins->operands[0]);
                        if (pk < SPEC_MAX_TRACKED_PARAMS) {
                            direct_called[fi] |= (1u << pk);
                            param_called[fi]  |= (1u << pk);
                        }
                    }
                }
            }
        }

        for (uint32_t iter = 0u; iter < 8u; ++iter) {
            bool prop_changed = false;
            for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
                const PirFunction *fn = &mod->funcs.data[fi];
                if (!fn->is_defined || fn->blocks.len == 0u || fn->param_count == 0u) continue;
                for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
                    const PirBlock *blk = &fn->blocks.data[bi];
                    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                        if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
                            ins->sig_id != PIR_INVALID_ID || ins->operand_count < 2u) {
                            continue;
                        }
                        uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                        if (cid >= nfuncs || param_called[cid] == 0u) continue;
                        const PirFunction *callee = &mod->funcs.data[cid];
                        if (!callee->is_defined || ins->operand_count != 1u + callee->param_count) {
                            continue;
                        }
                        uint32_t lim = callee->param_count < SPEC_MAX_TRACKED_PARAMS
                                       ? callee->param_count : SPEC_MAX_TRACKED_PARAMS;
                        for (uint32_t k = 0u; k < lim; ++k) {
                            if ((param_called[cid] & (1u << k)) == 0u) continue;
                            uint32_t pk = val_origin_param_idx(fn, ins->operands[1u + k]);
                            if (pk < SPEC_MAX_TRACKED_PARAMS && (param_called[fi] & (1u << pk)) == 0u) {
                                param_called[fi] |= (1u << pk);
                                prop_changed = true;
                            }
                        }
                    }
                }
            }
            if (!prop_changed) break;
        }

        bool any_specialized = false;
        for (uint32_t caller_fi = 0u; caller_fi < nfuncs; ++caller_fi) {
            if (!mod->funcs.data[caller_fi].is_defined ||
                mod->funcs.data[caller_fi].blocks.len == 0u ||
                mod->funcs.data[caller_fi].naked_asm != NULL) {
                continue;
            }
            uint32_t nblks = mod->funcs.data[caller_fi].blocks.len;
            for (uint32_t bi = 0u; bi < nblks; ++bi) {
                uint32_t ninsts = mod->funcs.data[caller_fi].blocks.data[bi].insts.len;
                for (uint32_t j = 0u; j < ninsts; ++j) {
                    const PirFunction *caller = &mod->funcs.data[caller_fi];
                    PirInstId iid = caller->blocks.data[bi].insts.data[j];
                    const PirInst *ins = &caller->insts.data[iid];
                    if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
                        ins->sig_id != PIR_INVALID_ID || ins->unwind_lpad_id > 0u ||
                        ins->operand_count < 2u) {
                        continue;
                    }
                    uint32_t callee_fi = pir_mod_find_func(mod, &ins->operands[0]);
                    if (callee_fi >= nfuncs || callee_fi == caller_fi ||
                        param_called[callee_fi] == 0u) {
                        continue;
                    }
                    const PirFunction *callee = &mod->funcs.data[callee_fi];
                    if (ins->operand_count != 1u + callee->param_count) continue;
                    if (!fn_can_clone_for_spec(mod, callee_fi, max_fn_insts)) continue;

                    uint32_t bound_mask = 0u;
                    uint32_t bound_fids[SPEC_MAX_TRACKED_PARAMS];
                    memset(bound_fids, 0, sizeof(bound_fids));
                    uint32_t lim = callee->param_count < SPEC_MAX_TRACKED_PARAMS
                                   ? callee->param_count : SPEC_MAX_TRACKED_PARAMS;
                    for (uint32_t k = 0u; k < lim; ++k) {
                        if ((param_called[callee_fi] & (1u << k)) == 0u) continue;
                        const PirParamDecl *pd = &callee->params[k];
                        if (pd->type.kind != PIR_TYPE_SCALAR ||
                            pd->type.u.scalar != PIR_SCALAR_PTR ||
                            pd->type.addrspace != 0u ||
                            pd->abi_kind != PIR_PARAM_NORMAL ||
                            pd->abi_byval_size != 0u || pd->abi_stack_align != 0u ||
                            pd->abi_force_stack || pd->abi_group_words > 1u) {
                            continue;
                        }
                        const PirOperand *arg = &ins->operands[1u + k];
                        if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u ||
                            arg->call_stack_align != 0u || arg->call_force_stack ||
                            arg->call_group_words > 1u) {
                            continue;
                        }
                        PirOperand sym;
                        uint32_t tfid = PIR_INVALID_ID;
                        if (!resolve_const_sym_operand(mod, caller, *arg, true, &sym, &tfid)) {
                            continue;
                        }
                        /* If callee calls this param directly, require at least one matching sig. */
                        if ((direct_called[callee_fi] & (1u << k)) != 0u) {
                            bool sig_ok = false;
                            for (uint32_t cbi = 0u; cbi < callee->blocks.len && !sig_ok; ++cbi) {
                                const PirBlock *cblk = &callee->blocks.data[cbi];
                                for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                                    const PirInst *cins = &callee->insts.data[cblk->insts.data[cj]];
                                    if ((cins->op == PIR_OP_CALL_INDIRECT ||
                                         cins->op == PIR_OP_TAILCALL_INDIRECT) &&
                                        cins->operand_count >= 1u &&
                                        cins->sig_id < mod->sigs.len &&
                                        val_origin_param_idx(callee, cins->operands[0]) == k &&
                                        pir_sig_matches_callee(&mod->sigs.data[cins->sig_id],
                                                               &mod->funcs.data[tfid])) {
                                        sig_ok = true;
                                        break;
                                    }
                                }
                            }
                            if (!sig_ok) continue;
                        }
                        bound_mask |= (1u << k);
                        bound_fids[k] = tfid;
                    }
                    if (bound_mask == 0u) continue;

                    /* Reuse an identical clone if already created. */
                    uint32_t clone_fi = PIR_INVALID_ID;
                    for (uint32_t ci = 0u; ci < n_clones; ++ci) {
                        if (clones[ci].orig_fi == callee_fi &&
                            clones[ci].bound_mask == bound_mask) {
                            bool same = true;
                            for (uint32_t k = 0u; k < SPEC_MAX_TRACKED_PARAMS; ++k) {
                                if ((bound_mask & (1u << k)) != 0u &&
                                    clones[ci].bound_fids[k] != bound_fids[k]) {
                                    same = false;
                                    break;
                                }
                            }
                            if (same) {
                                clone_fi = clones[ci].clone_fi;
                                break;
                            }
                        }
                    }

                    if (clone_fi == PIR_INVALID_ID) {
                        if (n_clones >= max_clones ||
                            total_cloned_insts + callee->insts.len > max_total_insts) {
                            continue;
                        }
                        uint32_t c_insts = callee->insts.len;
                        const char *cname = make_unique_spec_name(mod, callee->name, &spec_seq);
                        clone_fi = clone_func_for_spec(mod, callee_fi, cname);
                        /* Re-fetch pointers after mod->funcs push! */
                        PirFunction *cfn = &mod->funcs.data[clone_fi];
                        uint32_t old_nvals = cfn->values.len;
                        PirValueId *alias = (PirValueId *)malloc((size_t)old_nvals * sizeof(PirValueId));
                        PirValueId bound_av[SPEC_MAX_TRACKED_PARAMS];
                        if (!alias) abort();
                        for (uint32_t v = 0u; v < old_nvals; ++v) alias[v] = PIR_INVALID_ID;
                        for (uint32_t k = 0u; k < SPEC_MAX_TRACKED_PARAMS; ++k) {
                            bound_av[k] = PIR_INVALID_ID;
                        }

                        uint32_t ins_pos = 0u;
                        for (uint32_t k = 0u; k < lim; ++k) {
                            if ((bound_mask & (1u << k)) == 0u) continue;
                            uint32_t tfid = bound_fids[k];
                            PirValueId av = pir_fn_new_val(mod, cfn, "spec_fn",
                                                           pir_type_scalar(PIR_SCALAR_PTR),
                                                           0u, PIR_INVALID_ID, 0u);
                            PirInst ai = pir_make_inst(PIR_OP_ADDR, pir_type_scalar(PIR_SCALAR_PTR),
                                                       cfn->src_line, 0u);
                            ai.operand_count = 1u;
                            ai.operands      = pir_alloc_ops(mod, 1u);
                            ai.operands[0]   = pir_op_sym_func(mod->funcs.data[tfid].name, tfid);
                            ai.results[0]    = av;
                            pir_block_insert_inst_at(cfn, 0u, ins_pos++, ai);
                            PirValueId pv = cfn->params[k].val_id;
                            if (pv < old_nvals) alias[pv] = av;
                            bound_av[k] = av;
                        }
                        pir_fn_apply_val_alias(cfn, alias, old_nvals);
                        free(alias);

                        /* Redirect self-recursive calls inside the clone that preserve the bound callbacks. */
                        for (uint32_t cbi = 0u; cbi < cfn->blocks.len; ++cbi) {
                            const PirBlock *cblk = &cfn->blocks.data[cbi];
                            for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                                PirInst *cins = &cfn->insts.data[cblk->insts.data[cj]];
                                if ((cins->op != PIR_OP_CALL && cins->op != PIR_OP_TAILCALL) ||
                                    cins->sig_id != PIR_INVALID_ID ||
                                    cins->operand_count != 1u + cfn->param_count) {
                                    continue;
                                }
                                if (pir_mod_find_func(mod, &cins->operands[0]) != callee_fi) continue;
                                bool all_match = true;
                                for (uint32_t k = 0u; k < lim; ++k) {
                                    if ((bound_mask & (1u << k)) == 0u) continue;
                                    PirOperand sym;
                                    uint32_t rtf = PIR_INVALID_ID;
                                    if (!(cins->operands[1u + k].kind == PIR_OPER_VAL &&
                                          cins->operands[1u + k].u.val == bound_av[k]) &&
                                        !(resolve_const_sym_operand(mod, cfn, cins->operands[1u + k],
                                                                    true, &sym, &rtf) &&
                                          rtf == bound_fids[k])) {
                                        all_match = false;
                                        break;
                                    }
                                }
                                if (all_match) {
                                    cins->operands[0] = pir_op_sym_func(cfn->name, clone_fi);
                                }
                            }
                        }

                        (void)devirtualize_func_indirect_calls(mod, cfn);

                        SpecCloneEntry *ce = &clones[n_clones++];
                        ce->orig_fi    = callee_fi;
                        ce->bound_mask = bound_mask;
                        memcpy(ce->bound_fids, bound_fids, sizeof(bound_fids));
                        ce->clone_fi   = clone_fi;
                        total_cloned_insts += c_insts;
                    }

                    /* Redirect call site in caller to the specialized clone. */
                    PirFunction *mcaller = &mod->funcs.data[caller_fi];
                    PirInst *mins = &mcaller->insts.data[iid];
                    mins->operands[0] = pir_op_sym_func(mod->funcs.data[clone_fi].name, clone_fi);
                    any_specialized = true;
                    changed = true;
                }
            }
        }

        free(direct_called);
        free(param_called);
        if (!any_specialized) break;
    }

    free(clones);
    return changed;
}

/* =========================================================================
 * IPA Dead-Parameter & Invariant Constant-Argument Elimination
 * =========================================================================
 * For non-address-taken PIR_LINK_INTERNAL functions (all call sites visible):
 *  - Drops unused scalar/ptr parameters (e.g. unused static links %__sl) from
 *    both the function signature and all direct CALL/TAILCALL sites.
 *  - Replaces any scalar integer parameter whose non-recursive call sites all
 *    pass the same integer constant (and whose self-recursive call sites pass
 *    either that constant or the parameter unchanged) with a PIR_OP_CONST in
 *    the entry block, then drops the parameter.
 */
/* Collapse block parameters whose incoming edges all pass either the block param
 * itself or a single entry-defined / function-parameter value `root_v`, removing
 * the redundant block parameter immediately so IPA sees direct parameter uses. */
static bool collapse_entry_invariant_block_params(PirFunction *fn) {
    if (!fn->is_defined || fn->blocks.len <= 1u || fn->values.len == 0u) return false;
    bool has_any_params = false;
    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        if (fn->blocks.data[b].params.len > 0u) { has_any_params = true; break; }
    }
    if (!has_any_params) return false;

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    uint32_t nvals = fn->values.len;
    PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    if (!alias) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;

    bool any_collapsed = false;
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
            PirBlock *blk = &fn->blocks.data[b];
            uint32_t np = blk->params.len;
            if (np == 0u) continue;
            const PirBlockIdVec *preds = &cfg.preds[b];
            if (preds->len == 0u) continue;

            PirValueId *repl = (PirValueId *)malloc(np * sizeof(PirValueId));
            if (!repl) abort();
            uint32_t nrepl = 0u;
            for (uint32_t pi = 0u; pi < np; ++pi) {
                PirValueId bp = blk->params.data[pi];
                PirValueId root_v = PIR_INVALID_ID;
                bool ok = true;
                for (uint32_t pr = 0u; pr < preds->len && ok; ++pr) {
                    const PirBlock *sblk = &fn->blocks.data[preds->data[pr]];
                    if (sblk->insts.len == 0u) continue;
                    const PirInst *term = &fn->insts.data[sblk->insts.data[sblk->insts.len - 1u]];
                    uint32_t nt = pir_inst_target_count(term);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                        if (bt->target != b) continue;
                        if (pi >= bt->arg_count || bt->args[pi].kind != PIR_OPER_VAL) {
                            ok = false;
                            break;
                        }
                        PirValueId av = pir_val_alias_resolve(alias, nvals, bt->args[pi].u.val);
                        if (av == bp) continue;
                        if (root_v == PIR_INVALID_ID) root_v = av;
                        else if (root_v != av) { ok = false; break; }
                    }
                }
                bool root_is_entry_or_param = false;
                if (ok && root_v != PIR_INVALID_ID && root_v < nvals) {
                    const PirValueDef *rvd = &fn->values.data[root_v];
                    if (rvd->def_block == PIR_INVALID_ID && rvd->def_inst == PIR_INVALID_ID &&
                        rvd->param_index < fn->param_count &&
                        fn->params[rvd->param_index].val_id == root_v) {
                        root_is_entry_or_param = true;
                    } else if (rvd->def_block == 0u && rvd->def_inst < fn->insts.len) {
                        root_is_entry_or_param = true;
                    }
                }
                if (root_is_entry_or_param) {
                    repl[pi] = root_v;
                    nrepl++;
                } else {
                    repl[pi] = PIR_INVALID_ID;
                }
            }
            if (nrepl > 0u) {
                uint32_t out_p = 0u;
                for (uint32_t pi = 0u; pi < np; ++pi) {
                    PirValueId bp = blk->params.data[pi];
                    if (repl[pi] != PIR_INVALID_ID) {
                        alias[bp] = repl[pi];
                        fn->values.data[bp].def_block   = PIR_INVALID_ID;
                        fn->values.data[bp].def_inst    = PIR_INVALID_ID;
                        fn->values.data[bp].param_index = 0u;
                    } else {
                        blk->params.data[out_p] = bp;
                        fn->values.data[bp].param_index = out_p;
                        out_p++;
                    }
                }
                blk->params.len = out_p;

                /* Compact branch target arguments for all predecessor edges targeting b. */
                for (uint32_t pr = 0u; pr < preds->len; ++pr) {
                    const PirBlock *sblk = &fn->blocks.data[preds->data[pr]];
                    if (sblk->insts.len == 0u) continue;
                    PirInst *term = &fn->insts.data[sblk->insts.data[sblk->insts.len - 1u]];
                    uint32_t nt = pir_inst_target_count(term);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        PirBranchTarget *bt = pir_inst_target(term, ti);
                        if (bt->target != b || bt->arg_count != np) continue;
                        uint32_t oa = 0u;
                        for (uint32_t pi = 0u; pi < np; ++pi) {
                            if (repl[pi] == PIR_INVALID_ID) {
                                bt->args[oa++] = bt->args[pi];
                            }
                        }
                        bt->arg_count = oa;
                    }
                }
                any_collapsed = true;
                changed = true;
            }
            free(repl);
        }
    }

    if (any_collapsed) {
        pir_fn_apply_val_alias(fn, alias, nvals);
    }
    free(alias);
    pir_cfg_destroy(&cfg);
    return any_collapsed;
}

typedef struct {
    bool        cand;
    bool        sites_ok;
    bool        did_sym_prop;
    uint32_t    orig_np;
    uint32_t    total_calls;
    uint32_t    non_self_calls;
    uint32_t    drop_cnt;
    bool       *param_dead;
    bool       *param_can_c;
    bool       *param_has_c;
    uint64_t   *param_cval;
    bool       *param_can_sym;
    bool       *param_has_sym;
    PirOperand *param_sym;
    bool       *param_no_drop;
    bool       *drop;
} IpaFnState;

static void ipa_fn_state_free(IpaFnState *st) {
    free(st->param_dead);
    free(st->param_can_c);
    free(st->param_has_c);
    free(st->param_cval);
    free(st->param_can_sym);
    free(st->param_has_sym);
    free(st->param_sym);
    free(st->param_no_drop);
    free(st->drop);
    memset(st, 0, sizeof(*st));
}

bool pir_opt_ipa_params(PirModule *mod, const PirTargetSpec *target) {
    (void)target;
    if (!mod || mod->funcs.len == 0u) return false;
    uint32_t nfuncs = mod->funcs.len;
    bool *is_addr_taken = build_addr_taken_map(mod);
    bool overall_changed = false;

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->blocks.len > 0u && fn->naked_asm == NULL) {
            if (collapse_entry_invariant_block_params(fn)) overall_changed = true;
        }
    }

    IpaFnState *states = (IpaFnState *)calloc(nfuncs, sizeof(IpaFnState));
    if (!states) abort();

    for (uint32_t round = 0u; round < 8u; ++round) {
        bool any_cand = false;
        /* 1. Identify candidate functions and analyze parameter uses in O(I). */
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL ||
                fn->linkage != PIR_LINK_INTERNAL || fn->is_variadic ||
                fn->dbg_id != PIR_INVALID_ID ||
                (fn->attrs & PIR_FATTR_NOINLINE) != 0u ||
                fn->param_count == 0u || is_addr_taken[fi] ||
                fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
                continue;
            }
            uint32_t np = fn->param_count;
            bool abi_ok = true;
            for (uint32_t k = 0u; k < np; ++k) {
                const PirParamDecl *pd = &fn->params[k];
                if (pd->abi_kind != PIR_PARAM_NORMAL || pd->abi_byval_size != 0u ||
                    pd->abi_stack_align != 0u || pd->abi_force_stack || pd->abi_group_words > 1u) {
                    abi_ok = false;
                    break;
                }
            }
            if (!abi_ok) continue;

            IpaFnState *st = &states[fi];
            st->cand          = true;
            st->sites_ok      = true;
            st->orig_np       = np;
            st->param_dead    = (bool *)calloc(np, sizeof(bool));
            st->param_can_c   = (bool *)calloc(np, sizeof(bool));
            st->param_has_c   = (bool *)calloc(np, sizeof(bool));
            st->param_cval    = (uint64_t *)calloc(np, sizeof(uint64_t));
            st->param_can_sym = (bool *)calloc(np, sizeof(bool));
            st->param_has_sym = (bool *)calloc(np, sizeof(bool));
            st->param_sym     = (PirOperand *)calloc(np, sizeof(PirOperand));
            st->param_no_drop = (bool *)calloc(np, sizeof(bool));
            uint32_t *self_pass_uses = (uint32_t *)calloc(np, sizeof(uint32_t));
            if (!st->param_dead || !st->param_can_c || !st->param_has_c || !st->param_cval ||
                !st->param_can_sym || !st->param_has_sym || !st->param_sym ||
                !st->param_no_drop || !self_pass_uses) {
                abort();
            }

            uint32_t *uses = pir_fn_build_use_counts(fn);
            for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                        ins->operand_count == 1u + np &&
                        pir_mod_find_func(mod, &ins->operands[0]) == fi) {
                        for (uint32_t k = 0u; k < np; ++k) {
                            if (ins->operands[1u + k].kind == PIR_OPER_VAL &&
                                ins->operands[1u + k].u.val == fn->params[k].val_id) {
                                self_pass_uses[k]++;
                            }
                        }
                    }
                }
            }
            for (uint32_t k = 0u; k < np; ++k) {
                PirValueId pv = fn->params[k].val_id;
                st->param_dead[k] = (pv < fn->values.len && uses[pv] <= self_pass_uses[k]);
                uint32_t pbits = pir_scalar_int_bits(fn->params[k].type);
                st->param_can_c[k] = (!st->param_dead[k] && pbits > 0u && pbits <= 64u);
                st->param_can_sym[k] = (!st->param_dead[k] &&
                                        fn->params[k].type.kind == PIR_TYPE_SCALAR &&
                                        fn->params[k].type.u.scalar == PIR_SCALAR_PTR &&
                                        fn->params[k].type.addrspace == 0u);
            }
            free(self_pass_uses);
            free(uses);
            any_cand = true;
        }
        if (!any_cand) break;

        /* 2. Collect call-site summaries for ALL candidates in ONE O(I) scan. */
        for (uint32_t ci = 0u; ci < nfuncs; ++ci) {
            const PirFunction *caller = &mod->funcs.data[ci];
            if (!caller->is_defined) continue;
            for (uint32_t bi = 0u; bi < caller->blocks.len; ++bi) {
                const PirBlock *blk = &caller->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &caller->insts.data[blk->insts.data[j]];
                    if (ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL &&
                        ins->op != PIR_OP_INVOKE) {
                        continue;
                    }
                    if (ins->operand_count < 1u) continue;
                    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
                    if (fi >= nfuncs || !states[fi].cand || !states[fi].sites_ok) continue;

                    IpaFnState *st = &states[fi];
                    const PirFunction *fn = &mod->funcs.data[fi];
                    uint32_t np = st->orig_np;
                    if (ins->op == PIR_OP_INVOKE || ins->sig_id != PIR_INVALID_ID ||
                        ins->operand_count != 1u + np) {
                        st->sites_ok = false;
                        continue;
                    }
                    st->total_calls++;
                    if (ci != fi) st->non_self_calls++;

                    for (uint32_t k = 0u; k < np; ++k) {
                        const PirOperand *arg = &ins->operands[1u + k];
                        if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u ||
                            arg->call_stack_align != 0u || arg->call_force_stack ||
                            arg->call_group_words > 1u || pir_op_is_tls_sym(mod, arg)) {
                            st->param_no_drop[k] = true;
                            st->param_can_c[k]   = false;
                            st->param_can_sym[k] = false;
                            continue;
                        }
                        if (st->param_can_c[k]) {
                            uint32_t pbits = pir_scalar_int_bits(fn->params[k].type);
                            uint64_t raw = 0u;
                            if (pir_op_const_int(caller, *arg, &raw)) {
                                uint64_t masked = raw & pir_mask_bits(pbits);
                                if (!st->param_has_c[k]) {
                                    st->param_has_c[k] = true;
                                    st->param_cval[k]  = masked;
                                } else if (st->param_cval[k] != masked) {
                                    st->param_can_c[k] = false;
                                }
                            } else if (ci == fi && arg->kind == PIR_OPER_VAL &&
                                       arg->u.val == fn->params[k].val_id) {
                                /* Self-recursive pass-through preserves invariance. */
                            } else {
                                st->param_can_c[k] = false;
                            }
                        }
                        if (st->param_can_sym[k]) {
                            PirOperand sym;
                            if (resolve_const_sym_operand(mod, caller, *arg, false, &sym, NULL)) {
                                if (!st->param_has_sym[k]) {
                                    st->param_has_sym[k] = true;
                                    st->param_sym[k]     = sym;
                                } else if (st->param_sym[k].u.sym.is_func != sym.u.sym.is_func ||
                                           st->param_sym[k].u.sym.offset != sym.u.sym.offset ||
                                           strcmp(st->param_sym[k].u.sym.name, sym.u.sym.name) != 0) {
                                    st->param_can_sym[k] = false;
                                }
                            } else if (ci == fi && arg->kind == PIR_OPER_VAL &&
                                       arg->u.val == fn->params[k].val_id) {
                                /* Self-recursive pass-through preserves invariance. */
                            } else {
                                st->param_can_sym[k] = false;
                            }
                        }
                    }
                }
            }
        }

        /* 3. Materialize dropped parameters and compact signatures. */
        bool any_changed = false;
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            IpaFnState *st = &states[fi];
            if (!st->cand || !st->sites_ok || st->total_calls == 0u) continue;
            uint32_t np = st->orig_np;
            st->drop = (bool *)calloc(np, sizeof(bool));
            if (!st->drop) abort();
            for (uint32_t k = 0u; k < np; ++k) {
                if (st->param_no_drop[k]) continue;
                bool do_const = (st->non_self_calls > 0u && st->param_can_c[k] && st->param_has_c[k]);
                bool do_sym   = (st->non_self_calls > 0u && st->param_can_sym[k] && st->param_has_sym[k]);
                if (st->param_dead[k] || do_const || do_sym) {
                    st->drop[k] = true;
                    st->drop_cnt++;
                }
            }
            if (st->drop_cnt == 0u) continue;

            PirFunction *fn = &mod->funcs.data[fi];
            uint32_t ins_pos = 0u;
            for (uint32_t k = 0u; k < np; ++k) {
                if (!st->drop[k]) continue;
                PirValueId pv = fn->params[k].val_id;
                if (st->param_dead[k]) {
                    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
                        const PirBlock *blk = &fn->blocks.data[bi];
                        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                            if (ins->op == PIR_OP_DBG_VALUE && ins->operand_count >= 1u &&
                                ins->operands[0].kind == PIR_OPER_VAL &&
                                ins->operands[0].u.val == pv) {
                                pir_dbg_value_set_undef(ins, fn->params[k].type);
                            }
                        }
                    }
                    if (pv < fn->values.len) {
                        fn->values.data[pv].def_block   = PIR_INVALID_ID;
                        fn->values.data[pv].def_inst    = PIR_INVALID_ID;
                        fn->values.data[pv].param_index = 0u;
                    }
                } else if (st->param_can_sym[k] && st->param_has_sym[k]) {
                    PirInst ai = pir_make_inst(PIR_OP_ADDR, pir_type_scalar(PIR_SCALAR_PTR),
                                               fn->src_line, 0u);
                    ai.operand_count = 1u;
                    ai.operands      = pir_alloc_ops(mod, 1u);
                    ai.operands[0]   = st->param_sym[k];
                    ai.results[0]    = pv;
                    pir_block_insert_inst_at(fn, 0u, ins_pos++, ai);
                    if (pv < fn->values.len) {
                        fn->values.data[pv].param_index = 0u;
                    }
                    st->did_sym_prop = true;
                } else {
                    PirType pty = fn->params[k].type;
                    uint32_t pbits = pir_scalar_int_bits(pty);
                    int64_t sval = pir_sext_bits(st->param_cval[k], pbits);
                    PirOperand imm = (sval < 0)
                        ? pir_op_imm_i((uint64_t)(UINT64_C(0) - (uint64_t)sval), true, pty)
                        : pir_op_imm_i((uint64_t)sval, false, pty);
                    PirInst ci_inst = pir_make_inst(PIR_OP_CONST, pty, fn->src_line, 0u);
                    ci_inst.operand_count = 1u;
                    ci_inst.operands      = pir_alloc_ops(mod, 1u);
                    ci_inst.operands[0]   = imm;
                    ci_inst.results[0]    = pv;
                    pir_block_insert_inst_at(fn, 0u, ins_pos++, ci_inst);
                    if (pv < fn->values.len) {
                        fn->values.data[pv].param_index = 0u;
                    }
                }
            }

            uint32_t new_np = 0u;
            for (uint32_t k = 0u; k < np; ++k) {
                if (!st->drop[k]) {
                    fn->params[new_np] = fn->params[k];
                    PirValueId pv = fn->params[new_np].val_id;
                    if (pv < fn->values.len) {
                        fn->values.data[pv].param_index = new_np;
                    }
                    new_np++;
                }
            }
            fn->param_count = new_np;
            any_changed = true;
            overall_changed = true;
        }

        /* 4. Compact operands at ALL modified call sites in ONE O(I) scan. */
        if (any_changed) {
            for (uint32_t ci = 0u; ci < nfuncs; ++ci) {
                PirFunction *caller = &mod->funcs.data[ci];
                if (!caller->is_defined) continue;
                for (uint32_t bi = 0u; bi < caller->blocks.len; ++bi) {
                    const PirBlock *blk = &caller->blocks.data[bi];
                    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                        PirInst *ins = &caller->insts.data[blk->insts.data[j]];
                        if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
                            ins->operand_count < 1u) {
                            continue;
                        }
                        uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
                        if (fi >= nfuncs || states[fi].drop_cnt == 0u) continue;
                        uint32_t np = states[fi].orig_np;
                        if (ins->operand_count != 1u + np) continue;
                        uint32_t out_k = 1u;
                        for (uint32_t k = 0u; k < np; ++k) {
                            if (!states[fi].drop[k]) {
                                ins->operands[out_k++] = ins->operands[1u + k];
                            }
                        }
                        ins->operand_count = out_k;
                    }
                }
            }
            for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
                if (states[fi].did_sym_prop) {
                    (void)devirtualize_func_indirect_calls(mod, &mod->funcs.data[fi]);
                }
            }
        }

        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            if (states[fi].cand) ipa_fn_state_free(&states[fi]);
        }
        if (!any_changed) break;
    }

    free(states);
    free(is_addr_taken);
    return overall_changed;
}
