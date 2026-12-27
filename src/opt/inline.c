/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "opt/opt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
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
#define INLINE_MAX_INSTS_CONST_SPEC     2400u
#define INLINE_MAX_BLOCKS_CONST_SPEC    320u
#define INLINE_MAX_INSTS_CONST_SPEC_HI  1280u
#define INLINE_MAX_BLOCKS_CONST_SPEC_HI 160u
#define INLINE_MAX_INSTS_SINGLE_O3_INL 4800u
#define INLINE_MAX_BLOCKS_SINGLE_O3_INL 512u
#define INLINE_MAX_CALLER_INSTS          7500u
#define INLINE_MAX_ADDED_PER_CALLER      2400u
#define INLINE_MAX_CALLER_DISPATCHER_O3  20000u
#define INLINE_MAX_ADDED_DISPATCHER_O3   3600u
#define INLINE_MAX_CALLER_TINY_HARD      24000u
#define INLINE_TINY_MAX_INSTS            16u
#define INLINE_TINY_MAX_BLOCKS           2u

static uint32_t cfg_count_backedges(const PirCfg *cfg, const bool *must_cold) {
    uint32_t count = 0u;
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        if (must_cold && b < cfg->num_blocks && must_cold[b]) continue;
        for (uint32_t s = 0u; s < cfg->succs[b].len; ++s) {
            PirBlockId sb = cfg->succs[b].data[s];
            if (must_cold && sb < cfg->num_blocks && must_cold[sb]) continue;
            if (sb < cfg->num_blocks && cfg->rpo_num[sb] != PIR_INVALID_ID &&
                cfg->rpo_num[sb] <= cfg->rpo_num[b]) {
                count++;
            }
        }
    }
    return count;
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

typedef struct {
    uint32_t const_args;
    uint32_t null_ptr_args;
    uint32_t alloca_ptr_args;
    uint32_t dead_out_alloca_args;
} CallArgSpecInfo;

static bool op_is_const_null_ptr(const PirFunction *caller, PirOperand op) {
    PirType ty = (op.kind == PIR_OPER_VAL && op.u.val < caller->values.len)
                 ? caller->values.data[op.u.val].type : op.type;
    if (ty.kind != PIR_TYPE_SCALAR || ty.u.scalar != PIR_SCALAR_PTR) return false;
    for (int depth = 0; depth < 8; ++depth) {
        uint64_t v = 0u;
        if (pir_op_const_int(caller, op, &v)) return v == 0u;
        if (op.kind != PIR_OPER_VAL || op.u.val >= caller->values.len) return false;
        PirInstId did = caller->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= caller->insts.len) return false;
        const PirInst *d = &caller->insts.data[did];
        if ((d->op == PIR_OP_COPY || d->op == PIR_OP_BITCAST || d->op == PIR_OP_INTTOPTR) &&
            d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

static bool op_is_local_alloca_ptr(const PirFunction *caller, PirOperand op, uint8_t ptr_bytes) {
    PirPtrInfo pi = pir_alias_decompose(caller, op, ptr_bytes);
    return pi.kind == PIR_PTR_ALLOCA && pi.has_offset &&
           pi.obj_id < caller->insts.len &&
           caller->insts.data[pi.obj_id].op == PIR_OP_ALLOCA_PTR;
}

/* Compute entry alloca_ptr instructions in `caller` that are write-only dead out-parameters:
 * passed directly (offset 0) to exactly 1 non-invoke call and never loaded or escaped. */
static void compute_caller_dead_out_allocas(const PirFunction *caller,
                                            uint8_t **dead_out_io, uint32_t *cap_io) {
    uint32_t ninsts = caller->insts.len;
    uint32_t nvals  = caller->values.len;
    if (ninsts > *cap_io) {
        uint32_t ncap = (*cap_io > 0u) ? *cap_io : 64u;
        while (ncap < ninsts) ncap *= 2u;
        uint8_t *nd = (uint8_t *)realloc(*dead_out_io, (size_t)ncap * sizeof(uint8_t));
        if (!nd) abort();
        *dead_out_io = nd;
        *cap_io      = ncap;
    }
    uint8_t *dead_out = *dead_out_io;
    if (ninsts == 0u || nvals == 0u || caller->blocks.len == 0u) return;
    memset(dead_out, 0, (size_t)ninsts * sizeof(uint8_t));

    int32_t  *val_alloca = (int32_t *)malloc((size_t)nvals * sizeof(int32_t));
    uint8_t  *val_direct = (uint8_t *)calloc((size_t)nvals, sizeof(uint8_t));
    uint32_t *call_uses  = (uint32_t *)calloc((size_t)ninsts, sizeof(uint32_t));
    uint8_t  *read_esc   = (uint8_t *)calloc((size_t)ninsts, sizeof(uint8_t));
    if (!val_alloca || !val_direct || !call_uses || !read_esc) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_alloca[v] = -1;

    bool any_alloca = false;
    const PirBlock *entry = &caller->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        PirInstId iid = entry->insts.data[j];
        const PirInst *ins = &caller->insts.data[iid];
        if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals) {
            val_alloca[ins->results[0]] = (int32_t)iid;
            val_direct[ins->results[0]] = 1u;
            any_alloca = true;
        }
    }
    if (any_alloca) {
        for (uint32_t pass = 0u; pass < 4u; ++pass) {
            bool prop = false;
            for (uint32_t b = 0u; b < caller->blocks.len; ++b) {
                const PirBlock *blk = &caller->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &caller->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY ||
                         ins->op == PIR_OP_BITCAST) &&
                        ins->operand_count >= 1u && ins->results[0] < nvals &&
                        val_alloca[ins->results[0]] < 0 &&
                        ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals &&
                        val_alloca[ins->operands[0].u.val] >= 0) {
                        val_alloca[ins->results[0]] = val_alloca[ins->operands[0].u.val];
                        val_direct[ins->results[0]] = (ins->op == PIR_OP_COPY)
                                                      ? val_direct[ins->operands[0].u.val] : 0u;
                        prop = true;
                    }
                }
            }
            if (!prop) break;
        }

        for (uint32_t b = 0u; b < caller->blocks.len; ++b) {
            const PirBlock *blk = &caller->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &caller->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                        if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nvals) {
                            int32_t ai = val_alloca[bt->args[a].u.val];
                            if (ai >= 0) read_esc[ai] = 1u;
                        }
                    }
                }
                if (ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY || ins->op == PIR_OP_BITCAST) {
                    for (uint32_t k = 1u; k < ins->operand_count; ++k) {
                        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals) {
                            int32_t ai = val_alloca[ins->operands[k].u.val];
                            if (ai >= 0) read_esc[ai] = 1u;
                        }
                    }
                    continue;
                }
                if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                    if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                        int32_t ai = val_alloca[ins->operands[0].u.val];
                        if (ai >= 0) read_esc[ai] = 1u;
                    }
                    continue;
                }
                if (ins->op == PIR_OP_CALL && ins->unwind_lpad_id == 0u) {
                    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals) {
                            PirValueId v = ins->operands[k].u.val;
                            int32_t ai = val_alloca[v];
                            if (ai >= 0) {
                                if (k >= 1u && val_direct[v]) {
                                    call_uses[ai]++;
                                } else {
                                    read_esc[ai] = 1u;
                                }
                            }
                        }
                    }
                    continue;
                }
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals) {
                        int32_t ai = val_alloca[ins->operands[k].u.val];
                        if (ai >= 0) read_esc[ai] = 1u;
                    }
                }
            }
        }
        for (uint32_t j = 0u; j < entry->insts.len; ++j) {
            PirInstId iid = entry->insts.data[j];
            if (caller->insts.data[iid].op == PIR_OP_ALLOCA_PTR &&
                !read_esc[iid] && call_uses[iid] == 1u) {
                dead_out[iid] = 1u;
            }
        }
    }

    free(read_esc);
    free(call_uses);
    free(val_direct);
    free(val_alloca);
}

static CallArgSpecInfo analyze_call_args(const PirModule *mod, const PirFunction *caller,
                                         const PirInst *call_ins, uint8_t ptr_bytes,
                                         const uint8_t *dead_out_allocas, uint32_t dead_out_cap) {
    CallArgSpecInfo info = {0u, 0u, 0u, 0u};
    for (uint32_t k = 1u; k < call_ins->operand_count; ++k) {
        PirOperand arg = call_ins->operands[k];
        if (op_is_const_null_ptr(caller, arg)) {
            info.const_args++;
            info.null_ptr_args++;
        } else if (pir_op_const_int(caller, arg, NULL) ||
                   op_is_rodata_global_ptr(mod, caller, arg)) {
            info.const_args++;
        } else if (op_is_local_alloca_ptr(caller, arg, ptr_bytes)) {
            info.alloca_ptr_args++;
            if (dead_out_allocas) {
                PirPtrInfo pi = pir_alias_decompose(caller, arg, ptr_bytes);
                if (pi.kind == PIR_PTR_ALLOCA && pi.has_offset && pi.offset == 0 &&
                    pi.obj_id < dead_out_cap && dead_out_allocas[pi.obj_id]) {
                    info.dead_out_alloca_args++;
                }
            }
        }
    }
    return info;
}

static uint32_t inst_inline_cost(const PirFunction *callee, const PirInst *ins,
                                 const PirTargetSpec *target) {
    if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
        return 0u;
    }
    if (!target || target->caps.max_int_bits == 0u || target->caps.max_int_bits >= 64u) {
        return 1u;
    }
    bool is_mcu16 = (target->caps.max_int_bits <= 16u);
    /* On 8/16-bit MCUs, unlegalized >16-bit ops expand ~3x during legalization;
     * on 32-bit targets, unlegalized i64/i128 ops expand ~2x into (lo, hi) pairs. */
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv < callee->values.len && callee->values.data[rv].type.kind == PIR_TYPE_SCALAR) {
            PirScalarType st = callee->values.data[rv].type.u.scalar;
            if (is_mcu16) {
                if (st == PIR_SCALAR_I32 || st == PIR_SCALAR_I64 || st == PIR_SCALAR_I128 ||
                    st == PIR_SCALAR_F32 || st == PIR_SCALAR_F64) {
                    return 3u;
                }
            } else if (st == PIR_SCALAR_I64 || st == PIR_SCALAR_I128) {
                return 2u;
            }
        }
    }
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < callee->values.len) {
            const PirType *ot = &callee->values.data[ins->operands[k].u.val].type;
            if (ot->kind == PIR_TYPE_SCALAR) {
                PirScalarType st = ot->u.scalar;
                if (is_mcu16) {
                    if (st == PIR_SCALAR_I32 || st == PIR_SCALAR_I64 || st == PIR_SCALAR_I128 ||
                        st == PIR_SCALAR_F32 || st == PIR_SCALAR_F64) {
                        return 3u;
                    }
                } else if (st == PIR_SCALAR_I64 || st == PIR_SCALAR_I128) {
                    return 2u;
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
    bool     has_alloc_call;
    bool     has_fast_ret_no_alloc;
    bool     has_call_free_fast_path;
    bool     has_longjmp;
    bool     has_cold_longjmp_only;
    bool     has_tailcall;
    bool     has_backedge;
    bool     has_cfg;
    bool     has_param_branch;
    bool     has_param_switch;
    bool     has_param_null_check;
    bool     has_param_mem_size;
    bool     folded_switch;
    bool     folded_small_mem;
    bool     calls_only_small_helpers;
    uint32_t folded_br_count;
    uint32_t folded_mem_count;
    uint32_t backedge_count;
    uint32_t pruned_inst_pct;
    uint32_t call_count;
    uint32_t rpo_len;
    uint32_t hot_blocks;
    uint32_t inst_cost;       /* Hot-path instruction cost (excludes cold trap/noreturn blocks) */
    uint32_t total_inst_cost; /* Total instruction cost including cold blocks */
    uint64_t alloca_bytes;
    PirCfg   cfg;
} CalleeInlineInfo;

static bool inline_fn_is_heap_alloc_name(const char *name) {
    if (!name) return false;
    if (pir_sym_is_raw(name)) name++;
    return strcmp(name, "malloc") == 0 ||
           strcmp(name, "calloc") == 0 ||
           strcmp(name, "realloc") == 0 ||
           strcmp(name, "free") == 0 ||
           strcmp(name, "reallocarray") == 0 ||
           strcmp(name, "aligned_alloc") == 0 ||
           strcmp(name, "posix_memalign") == 0 ||
           strcmp(name, "valloc") == 0 ||
           strcmp(name, "pvalloc") == 0 ||
           strcmp(name, "_Znwm") == 0 ||
           strcmp(name, "_Znam") == 0 ||
           strcmp(name, "_ZdlPv") == 0 ||
           strcmp(name, "_ZdaPv") == 0;
}

static bool inline_fn_is_longjmp_name(const char *name) {
    if (!name) return false;
    if (pir_sym_is_raw(name)) name++;
    return strcmp(name, "longjmp") == 0 ||
           strcmp(name, "_longjmp") == 0 ||
           strcmp(name, "siglongjmp") == 0 ||
           strcmp(name, "_siglongjmp") == 0 ||
           strcmp(name, "__longjmp_chk") == 0;
}

static bool inline_fn_is_noreturn_name(const char *name) {
    if (!name) return false;
    if (inline_fn_is_longjmp_name(name)) return true;
    if (pir_sym_is_raw(name)) name++;
    return strcmp(name, "abort") == 0 ||
           strcmp(name, "exit") == 0 ||
           strcmp(name, "_exit") == 0 ||
           strcmp(name, "_Exit") == 0 ||
           strcmp(name, "quick_exit") == 0 ||
           strcmp(name, "thrd_exit") == 0 ||
           strcmp(name, "__assert_fail") == 0 ||
           strcmp(name, "__assert_rtn") == 0 ||
           strcmp(name, "__assert") == 0 ||
           strcmp(name, "__assert_func") == 0 ||
           strcmp(name, "_assert") == 0 ||
           strcmp(name, "_wassert") == 0 ||
           strcmp(name, "__stack_chk_fail") == 0 ||
           strcmp(name, "err") == 0 ||
           strcmp(name, "errx") == 0 ||
           strcmp(name, "verr") == 0 ||
           strcmp(name, "verrx") == 0 ||
           strcmp(name, "longjmperror") == 0;
}

static bool inline_fn_is_cold_error_name(const char *name) {
    if (!name) return false;
    if (inline_fn_is_noreturn_name(name)) return true;
    if (pir_sym_is_raw(name)) name++;
    return strcmp(name, "fprintf") == 0 ||
           strcmp(name, "vfprintf") == 0 ||
           strcmp(name, "perror") == 0;
}

static bool callee_op_traces_to_param(const PirFunction *callee, PirOperand op,
                                      bool allow_cmp, int depth) {
    if (depth > 6 || op.kind != PIR_OPER_VAL || op.u.val >= callee->values.len) return false;
    PirValueId v = op.u.val;
    for (uint32_t k = 0u; k < callee->param_count; ++k) {
        if (callee->params[k].val_id == v) return true;
    }
    PirInstId did = callee->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= callee->insts.len) return false;
    const PirInst *d = &callee->insts.data[did];
    if ((d->op == PIR_OP_COPY || d->op == PIR_OP_SEXT ||
         d->op == PIR_OP_ZEXT || d->op == PIR_OP_TRUNC ||
         d->op == PIR_OP_BITCAST || d->op == PIR_OP_PTRTOINT ||
         d->op == PIR_OP_INTTOPTR) && d->operand_count == 1u) {
        return callee_op_traces_to_param(callee, d->operands[0], allow_cmp, depth + 1);
    }
    if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB || d->op == PIR_OP_MUL ||
         d->op == PIR_OP_AND || d->op == PIR_OP_OR || d->op == PIR_OP_XOR ||
         d->op == PIR_OP_SHL || d->op == PIR_OP_SHR || d->op == PIR_OP_SAR) &&
        d->operand_count == 2u) {
        if (pir_op_const_int(callee, d->operands[1], NULL) &&
            callee_op_traces_to_param(callee, d->operands[0], allow_cmp, depth + 1)) {
            return true;
        }
        if (pir_op_const_int(callee, d->operands[0], NULL) &&
            callee_op_traces_to_param(callee, d->operands[1], allow_cmp, depth + 1)) {
            return true;
        }
        if (allow_cmp && (d->op == PIR_OP_AND || d->op == PIR_OP_OR || d->op == PIR_OP_XOR) &&
            callee_op_traces_to_param(callee, d->operands[0], true, depth + 1) &&
            callee_op_traces_to_param(callee, d->operands[1], true, depth + 1)) {
            return true;
        }
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        if (callee_op_traces_to_param(callee, d->operands[0], true, depth + 1) ||
            callee_op_traces_to_param(callee, d->operands[1], allow_cmp, depth + 1) ||
            callee_op_traces_to_param(callee, d->operands[2], allow_cmp, depth + 1)) {
            return true;
        }
    }
    if (allow_cmp && d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U && d->operand_count == 2u) {
        if ((pir_op_const_int(callee, d->operands[1], NULL) ||
             op_is_const_null_ptr(callee, d->operands[1])) &&
            callee_op_traces_to_param(callee, d->operands[0], false, depth + 1)) {
            return true;
        }
        if ((pir_op_const_int(callee, d->operands[0], NULL) ||
             op_is_const_null_ptr(callee, d->operands[0])) &&
            callee_op_traces_to_param(callee, d->operands[1], false, depth + 1)) {
            return true;
        }
    }
    return false;
}

static bool alloca_stores_ptr_param(const PirFunction *callee, PirInstId alloca_iid,
                                    uint8_t ptr_bytes) {
    for (uint32_t b = 0u; b < callee->blocks.len; ++b) {
        const PirBlock *blk = &callee->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *st = &callee->insts.data[blk->insts.data[j]];
            if (st->op != PIR_OP_STORE || st->operand_count != 2u) continue;
            if (st->operands[0].kind != PIR_OPER_VAL || st->operands[0].u.val >= callee->values.len) {
                continue;
            }
            PirType vty = callee->values.data[st->operands[0].u.val].type;
            if (vty.kind != PIR_TYPE_SCALAR || vty.u.scalar != PIR_SCALAR_PTR) continue;
            if (!callee_op_traces_to_param(callee, st->operands[0], false, 0)) continue;
            PirPtrInfo pi = pir_alias_decompose(callee, st->operands[1], ptr_bytes);
            if (pi.kind == PIR_PTR_ALLOCA && pi.obj_id == alloca_iid) {
                return true;
            }
        }
    }
    return false;
}

static bool callee_br_is_param_null_check(const PirFunction *callee, PirOperand cond,
                                          uint8_t ptr_bytes) {
    if (cond.kind != PIR_OPER_VAL || cond.u.val >= callee->values.len) return false;
    PirInstId cdid = callee->values.data[cond.u.val].def_inst;
    if (cdid == PIR_INVALID_ID || cdid >= callee->insts.len) return false;
    const PirInst *cmp = &callee->insts.data[cdid];
    if ((cmp->op != PIR_OP_CMP_EQ && cmp->op != PIR_OP_CMP_NE) || cmp->operand_count != 2u) {
        return false;
    }
    uint64_t cv = 0u;
    PirOperand other;
    if (op_is_const_null_ptr(callee, cmp->operands[1]) ||
        (pir_op_const_int(callee, cmp->operands[1], &cv) && cv == 0u)) {
        other = cmp->operands[0];
    } else if (op_is_const_null_ptr(callee, cmp->operands[0]) ||
               (pir_op_const_int(callee, cmp->operands[0], &cv) && cv == 0u)) {
        other = cmp->operands[1];
    } else {
        return false;
    }
    for (int depth = 0; depth < 4; ++depth) {
        if (other.kind != PIR_OPER_VAL || other.u.val >= callee->values.len) return false;
        PirType oty = callee->values.data[other.u.val].type;
        if (oty.kind == PIR_TYPE_SCALAR && oty.u.scalar == PIR_SCALAR_PTR) {
            if (callee_op_traces_to_param(callee, other, false, 0)) return true;
        }
        PirInstId odid = callee->values.data[other.u.val].def_inst;
        if (odid == PIR_INVALID_ID || odid >= callee->insts.len) return false;
        const PirInst *od = &callee->insts.data[odid];
        if ((od->op == PIR_OP_COPY || od->op == PIR_OP_BITCAST ||
             od->op == PIR_OP_PTRTOINT) && od->operand_count == 1u) {
            other = od->operands[0];
            continue;
        }
        if (od->op == PIR_OP_LOAD && od->operand_count >= 1u &&
            oty.kind == PIR_TYPE_SCALAR && oty.u.scalar == PIR_SCALAR_PTR) {
            PirPtrInfo lpi = pir_alias_decompose(callee, od->operands[0], ptr_bytes);
            if (lpi.kind == PIR_PTR_ALLOCA && lpi.obj_id < callee->insts.len &&
                callee->insts.data[lpi.obj_id].op == PIR_OP_ALLOCA_PTR &&
                alloca_stores_ptr_param(callee, lpi.obj_id, ptr_bytes)) {
                return true;
            }
        }
        break;
    }
    return false;
}

static bool eval_callee_const_int(const PirFunction *callee, PirOperand op,
                                  const bool *param_is_const, const uint64_t *param_const,
                                  uint32_t nparams, uint64_t *out, int depth) {
    if (depth > 6) return false;
    if (pir_op_const_int(callee, op, out)) return true;
    if (op.kind != PIR_OPER_VAL || op.u.val >= callee->values.len) return false;
    PirValueId v = op.u.val;
    for (uint32_t k = 0u; k < nparams; ++k) {
        if (callee->params[k].val_id == v) {
            if (!param_is_const[k]) return false;
            uint32_t bits = pir_scalar_int_bits(callee->params[k].type);
            *out = (bits > 0u && bits <= 64u) ? (param_const[k] & pir_mask_bits(bits)) : param_const[k];
            return true;
        }
    }
    PirInstId did = callee->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= callee->insts.len) return false;
    const PirInst *d = &callee->insts.data[did];
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return eval_callee_const_int(callee, d->operands[0], param_is_const, param_const,
                                     nparams, out, depth + 1);
    }
    if ((d->op == PIR_OP_BITCAST || d->op == PIR_OP_PTRTOINT || d->op == PIR_OP_INTTOPTR) &&
        d->operand_count == 1u) {
        uint64_t sv = 0u;
        if (!eval_callee_const_int(callee, d->operands[0], param_is_const, param_const,
                                   nparams, &sv, depth + 1)) {
            return false;
        }
        if (sv == 0u) {
            *out = 0u;
            return true;
        }
        return false;
    }
    if ((d->op == PIR_OP_SEXT || d->op == PIR_OP_ZEXT || d->op == PIR_OP_TRUNC) &&
        d->operand_count == 1u) {
        uint64_t sv = 0u;
        if (!eval_callee_const_int(callee, d->operands[0], param_is_const, param_const,
                                   nparams, &sv, depth + 1)) {
            return false;
        }
        uint32_t sbits = pir_scalar_int_bits(d->operands[0].type);
        uint32_t dbits = pir_scalar_int_bits(d->ty);
        if (sbits == 0u || dbits == 0u || sbits > 64u || dbits > 64u) return false;
        if (d->op == PIR_OP_SEXT) {
            *out = (uint64_t)pir_sext_bits(sv, sbits) & pir_mask_bits(dbits);
        } else {
            *out = (sv & pir_mask_bits(sbits)) & pir_mask_bits(dbits);
        }
        return true;
    }
    if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB || d->op == PIR_OP_MUL ||
         d->op == PIR_OP_AND || d->op == PIR_OP_OR || d->op == PIR_OP_XOR ||
         d->op == PIR_OP_SHL || d->op == PIR_OP_SHR || d->op == PIR_OP_SAR) &&
        d->operand_count == 2u && (d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
        uint32_t obits = pir_scalar_int_bits(d->ty);
        if (obits == 0u || obits > 64u) return false;
        uint64_t a = 0u, b = 0u;
        if (!eval_callee_const_int(callee, d->operands[0], param_is_const, param_const,
                                   nparams, &a, depth + 1) ||
            !eval_callee_const_int(callee, d->operands[1], param_is_const, param_const,
                                   nparams, &b, depth + 1)) {
            return false;
        }
        uint64_t mask = pir_mask_bits(obits);
        a &= mask; b &= mask;
        if (d->op == PIR_OP_ADD)      *out = (a + b) & mask;
        else if (d->op == PIR_OP_SUB) *out = (a - b) & mask;
        else if (d->op == PIR_OP_MUL) *out = (a * b) & mask;
        else if (d->op == PIR_OP_AND) *out = (a & b) & mask;
        else if (d->op == PIR_OP_OR)  *out = (a | b) & mask;
        else if (d->op == PIR_OP_XOR) *out = (a ^ b) & mask;
        else if (d->op == PIR_OP_SHL) {
            if (b >= (uint64_t)obits) return false;
            *out = (a << b) & mask;
        } else if (d->op == PIR_OP_SHR) {
            if (b >= (uint64_t)obits) return false;
            *out = (a >> b) & mask;
        } else {
            if (b >= (uint64_t)obits) return false;
            uint64_t ua = a;
            if (obits < 64u && (ua & (UINT64_C(1) << (obits - 1u))) != 0u) {
                ua |= ~mask;
            }
            uint64_t res = ua >> b;
            if (b > 0u && (ua & (UINT64_C(1) << 63u)) != 0u) {
                res |= (~UINT64_C(0) << (64u - b));
            }
            *out = res & mask;
        }
        return true;
    }
    if (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U && d->operand_count == 2u) {
        if ((d->op == PIR_OP_CMP_EQ || d->op == PIR_OP_CMP_NE) &&
            d->operands[0].type.kind == PIR_TYPE_SCALAR &&
            d->operands[0].type.u.scalar == PIR_SCALAR_PTR) {
            uint64_t a = 0u, b = 0u;
            if (!eval_callee_const_int(callee, d->operands[0], param_is_const, param_const,
                                       nparams, &a, depth + 1) ||
                !eval_callee_const_int(callee, d->operands[1], param_is_const, param_const,
                                       nparams, &b, depth + 1)) {
                return false;
            }
            *out = ((d->op == PIR_OP_CMP_EQ) ? (a == b) : (a != b)) ? 1u : 0u;
            return true;
        }
        uint32_t cbits = pir_scalar_int_bits(d->operands[0].type);
        if (cbits == 0u || cbits > 64u) return false;
        uint64_t a = 0u, b = 0u;
        if (!eval_callee_const_int(callee, d->operands[0], param_is_const, param_const,
                                   nparams, &a, depth + 1) ||
            !eval_callee_const_int(callee, d->operands[1], param_is_const, param_const,
                                   nparams, &b, depth + 1)) {
            return false;
        }
        uint64_t mask = pir_mask_bits(cbits);
        a &= mask; b &= mask;
        int64_t sa = pir_sext_bits(a, cbits), sb = pir_sext_bits(b, cbits);
        bool res = false;
        if (d->op == PIR_OP_CMP_EQ)      res = (a == b);
        else if (d->op == PIR_OP_CMP_NE) res = (a != b);
        else if (d->op == PIR_OP_CMP_LT_S) res = (sa < sb);
        else if (d->op == PIR_OP_CMP_LE_S) res = (sa <= sb);
        else if (d->op == PIR_OP_CMP_GT_S) res = (sa > sb);
        else if (d->op == PIR_OP_CMP_GE_S) res = (sa >= sb);
        else if (d->op == PIR_OP_CMP_LT_U) res = (a < b);
        else if (d->op == PIR_OP_CMP_LE_U) res = (a <= b);
        else if (d->op == PIR_OP_CMP_GT_U) res = (a > b);
        else if (d->op == PIR_OP_CMP_GE_U) res = (a >= b);
        *out = res ? 1u : 0u;
        return true;
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        uint64_t cv = 0u;
        if (eval_callee_const_int(callee, d->operands[0], param_is_const, param_const,
                                  nparams, &cv, depth + 1)) {
            return eval_callee_const_int(callee, d->operands[cv != 0u ? 1u : 2u],
                                         param_is_const, param_const,
                                         nparams, out, depth + 1);
        }
        return false;
    }
    return false;
}

static bool block_is_uncond_noreturn(const PirModule *mod, const PirFunction *fn,
                                     PirBlockId cb, const bool *is_noreturn) {
    const PirBlock *blk = &fn->blocks.data[cb];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_UNREACHABLE ||
            ins->op == PIR_OP_RESUME) {
            return true;
        }
        if (ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
            ins->unwind_lpad_id != 0u) {
            /* Control may transfer to a landing pad and return normally. */
            return false;
        }
        if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
            ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
            uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
            if (tcid < mod->funcs.len) {
                const PirFunction *tf = &mod->funcs.data[tcid];
                if ((tf->attrs & PIR_FATTR_NORETURN) != 0u ||
                    inline_fn_is_noreturn_name(tf->name) ||
                    (is_noreturn != NULL && is_noreturn[tcid])) {
                    return true;
                }
            }
        }
    }
    return false;
}

static bool block_can_normal_exit(const PirFunction *fn, PirBlockId cb) {
    const PirBlock *blk = &fn->blocks.data[cb];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
        if (op == PIR_OP_RET || op == PIR_OP_TAILCALL ||
            op == PIR_OP_TAILCALL_INDIRECT || op == PIR_OP_INVOKE ||
            op == PIR_OP_INVOKE_INDIRECT) {
            return true;
        }
    }
    return false;
}

/* Mark blocks that unconditionally terminate in trap/unreachable/resume/noreturn calls
 * or cannot reach any normal exit while reaching a noreturn/unreachable exit (including
 * cold error-handling DAGs and loops preceding abort/exit/__assert_fail). */
static bool cfg_mark_must_cold_blocks(const PirModule *mod, const PirFunction *fn,
                                      const PirCfg *cfg, const bool *is_noreturn,
                                      bool allow_entry_cold, bool *must_cold) {
    uint32_t nb = fn->blocks.len;
    memset(must_cold, 0, (size_t)nb * sizeof(bool));
    if (nb == 0u || cfg->rpo_len == 0u) return false;

    bool *uncond_nr = (bool *)calloc((size_t)nb, sizeof(bool));
    if (!uncond_nr) abort();
    bool any_nr = false;
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId cb = cfg->rpo[ri];
        if (cb >= nb) continue;
        if (block_is_uncond_noreturn(mod, fn, cb, is_noreturn)) {
            uncond_nr[cb] = true;
            any_nr = true;
        }
    }
    if (!any_nr) {
        free(uncond_nr);
        return false;
    }

    bool       *can_reach_nr  = (bool *)calloc((size_t)nb, sizeof(bool));
    bool       *can_reach_ret = (bool *)calloc((size_t)nb, sizeof(bool));
    PirBlockId *wl            = (PirBlockId *)malloc((size_t)nb * sizeof(PirBlockId));
    if (!can_reach_nr || !can_reach_ret || !wl) abort();

    uint32_t qh = 0u, qt = 0u;
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId cb = cfg->rpo[ri];
        if (cb < nb && uncond_nr[cb]) {
            can_reach_nr[cb] = true;
            wl[qt++] = cb;
        }
    }
    while (qh < qt) {
        PirBlockId u = wl[qh++];
        for (uint32_t p = 0u; p < cfg->preds[u].len; ++p) {
            PirBlockId pb = cfg->preds[u].data[p];
            if (pb < nb && cfg->rpo_num[pb] != PIR_INVALID_ID && !can_reach_nr[pb]) {
                can_reach_nr[pb] = true;
                wl[qt++] = pb;
            }
        }
    }

    qh = 0u;
    qt = 0u;
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId cb = cfg->rpo[ri];
        if (cb < nb && !uncond_nr[cb] && block_can_normal_exit(fn, cb)) {
            can_reach_ret[cb] = true;
            wl[qt++] = cb;
        }
    }
    while (qh < qt) {
        PirBlockId u = wl[qh++];
        for (uint32_t p = 0u; p < cfg->preds[u].len; ++p) {
            PirBlockId pb = cfg->preds[u].data[p];
            if (pb < nb && cfg->rpo_num[pb] != PIR_INVALID_ID &&
                !uncond_nr[pb] && !can_reach_ret[pb]) {
                can_reach_ret[pb] = true;
                wl[qt++] = pb;
            }
        }
    }

    bool any_cold = false;
    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId cb = cfg->rpo[ri];
        if (cb >= nb) continue;
        if (!allow_entry_cold && cb == 0u) continue;
        if (uncond_nr[cb] || (!can_reach_ret[cb] && can_reach_nr[cb])) {
            must_cold[cb] = true;
            any_cold = true;
        }
    }

    free(wl);
    free(can_reach_ret);
    free(can_reach_nr);
    free(uncond_nr);
    return any_cold;
}

/* Infer interprocedural noreturn status via monotone fixed-point over non-weak
 * functions whose every normal path from entry terminates in trap/unreachable/resume
 * or a non-unwound direct call/tailcall to a noreturn function. */
static bool *compute_noreturn_funcs(const PirModule *mod) {
    uint32_t nfuncs = mod->funcs.len;
    bool *is_nr = (bool *)calloc(nfuncs > 0u ? nfuncs : 1u, sizeof(bool));
    if (!is_nr) abort();

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if ((fn->attrs & PIR_FATTR_NORETURN) != 0u) {
            is_nr[fi] = true;
        } else if (fn->linkage != PIR_LINK_WEAK && !fn->is_weak_extern &&
                   inline_fn_is_noreturn_name(fn->name)) {
            is_nr[fi] = true;
        } else if (fn->is_defined && fn->linkage != PIR_LINK_WEAK &&
                   fn->naked_asm == NULL && fn->blocks.len > 0u &&
                   fn->blocks.len <= 512u) {
            bool can_return = false;
            for (uint32_t b = 0u; b < fn->blocks.len && !can_return; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
                    if (op == PIR_OP_RET || op == PIR_OP_TAILCALL ||
                        op == PIR_OP_TAILCALL_INDIRECT || op == PIR_OP_INVOKE ||
                        op == PIR_OP_INVOKE_INDIRECT || op == PIR_OP_RESUME) {
                        can_return = true;
                        break;
                    }
                }
            }
            if (!can_return) {
                is_nr[fi] = true;
            }
        }
    }

    bool    *must_nr     = NULL;
    uint32_t must_nr_cap = 0u;
    for (uint32_t iter = 0u; iter < 16u; ++iter) {
        bool fp_changed = false;
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            if (is_nr[fi]) continue;
            const PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || fn->linkage == PIR_LINK_WEAK ||
                fn->naked_asm != NULL || fn->blocks.len == 0u ||
                fn->blocks.len > 512u) {
                continue;
            }
            uint32_t nb = fn->blocks.len;
            if (block_is_uncond_noreturn(mod, fn, 0u, is_nr)) {
                is_nr[fi] = true;
                fp_changed = true;
                continue;
            }
            if (nb <= 1u) continue;

            bool any_nr_blk = false;
            for (uint32_t b = 1u; b < nb; ++b) {
                if (block_is_uncond_noreturn(mod, fn, b, is_nr)) {
                    any_nr_blk = true;
                    break;
                }
            }
            if (!any_nr_blk) continue;

            if (nb > must_nr_cap) {
                uint32_t ncap = (must_nr_cap > 0u) ? must_nr_cap : 64u;
                while (ncap < nb) ncap *= 2u;
                bool *nm = (bool *)realloc(must_nr, (size_t)ncap * sizeof(bool));
                if (!nm) abort();
                must_nr     = nm;
                must_nr_cap = ncap;
            }
            PirCfg cfg;
            pir_cfg_build(&cfg, fn);
            (void)cfg_mark_must_cold_blocks(mod, fn, &cfg, is_nr, true, must_nr);
            pir_cfg_destroy(&cfg);
            if (must_nr[0]) {
                is_nr[fi] = true;
                fp_changed = true;
            }
        }
        if (!fp_changed) break;
    }

    free(must_nr);
    return is_nr;
}

/* Identify functions that are longjmp/_longjmp/siglongjmp or noreturn error wrappers
 * that terminate via longjmp. */
static bool *compute_longjmp_noreturn_funcs(const PirModule *mod, const bool *is_noreturn) {
    uint32_t nfuncs = mod->funcs.len;
    bool *is_lj = (bool *)calloc(nfuncs > 0u ? nfuncs : 1u, sizeof(bool));
    if (!is_lj) abort();

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->linkage != PIR_LINK_WEAK && !fn->is_weak_extern &&
            inline_fn_is_longjmp_name(fn->name)) {
            is_lj[fi] = true;
        }
    }
    for (uint32_t iter = 0u; iter < 8u; ++iter) {
        bool fp_changed = false;
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            if (is_lj[fi] || !is_noreturn[fi]) continue;
            const PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || fn->linkage == PIR_LINK_WEAK ||
                fn->naked_asm != NULL || fn->blocks.len == 0u ||
                fn->blocks.len > 256u) {
                continue;
            }
            for (uint32_t bi = 0u; bi < fn->blocks.len && !is_lj[fi]; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                        ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
                        uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                        if (tcid < nfuncs && is_lj[tcid]) {
                            is_lj[fi] = true;
                            fp_changed = true;
                            break;
                        }
                    }
                }
            }
        }
        if (!fp_changed) break;
    }
    return is_lj;
}

static bool compute_callee_cold_blocks(const PirModule *mod, const PirFunction *callee,
                                       const PirCfg *ccfg, const bool *is_noreturn,
                                       bool *must_cold) {
    return cfg_mark_must_cold_blocks(mod, callee, ccfg, is_noreturn, false, must_cold);
}

static bool inline_call_is_small_const_mem(const PirModule *mod, const PirFunction *fn,
                                           const PirInst *ins, const PirTargetSpec *target) {
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE &&
        mk != PIR_STDLIB_MEM_MEMSET) {
        return false;
    }
    uint64_t max_bytes = (target && target->caps.max_int_bits > 0u &&
                          target->caps.max_int_bits <= 16u) ? 8u : 32u;
    uint64_t nb = 0u;
    return pir_op_const_int(fn, ins->operands[3], &nb) && nb <= max_bytes;
}

static bool inline_call_site_ok_unwind(const PirModule *mod, const PirInst *ins) {
    if (ins->unwind_lpad_id == 0u) return true;
    if (ins->op != PIR_OP_CALL || ins->operand_count < 1u ||
        ins->operands[0].kind != PIR_OPER_SYM) {
        return false;
    }
    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
    if (cid >= mod->funcs.len) return false;
    return (mod->funcs.data[cid].attrs & PIR_FATTR_NOUNWIND) != 0u;
}

static bool prune_callee_info_for_const_args(const PirModule *mod, const PirFunction *caller,
                                             const PirInst *call_ins, const PirFunction *callee,
                                             const CalleeInlineInfo *ci, const PirTargetSpec *target,
                                             const bool *is_noreturn, const bool *is_longjmp_nr,
                                             CalleeInlineInfo *out) {
    if ((!ci->has_param_branch && !ci->has_param_mem_size) ||
        callee->blocks.len == 0u || callee->blocks.len > 512u) {
        return false;
    }
    uint32_t nparams = callee->param_count;
    if (nparams == 0u || nparams > 32u || call_ins->operand_count != 1u + nparams) {
        return false;
    }
    bool     param_is_const[32];
    uint64_t param_const[32];
    bool any_const = false;
    for (uint32_t k = 0u; k < nparams; ++k) {
        uint64_t cv = 0u;
        if (op_is_const_null_ptr(caller, call_ins->operands[1u + k])) {
            param_is_const[k] = true;
            param_const[k]    = 0u;
            any_const         = true;
        } else if (pir_op_const_int(caller, call_ins->operands[1u + k], &cv)) {
            param_is_const[k] = true;
            param_const[k]    = cv;
            any_const         = true;
        } else {
            param_is_const[k] = false;
            param_const[k]    = 0u;
        }
    }
    if (!any_const) return false;

    uint32_t nb = callee->blocks.len;
    bool *must_cold = (bool *)malloc((size_t)nb * sizeof(bool));
    uint8_t *vis    = (uint8_t *)calloc((size_t)nb, 1u);
    PirBlockId *wl  = (PirBlockId *)malloc((size_t)nb * sizeof(PirBlockId));
    if (!must_cold || !vis || !wl) abort();
    (void)compute_callee_cold_blocks(mod, callee, &ci->cfg, is_noreturn, must_cold);

    uint32_t qh = 0u, qt = 0u;
    vis[0] = 1u;
    wl[qt++] = 0u;
    bool pruned_any_edge   = false;
    bool folded_switch     = false;
    uint32_t folded_br_cnt = 0u;
    uint32_t backedge_cnt  = 0u;

    while (qh < qt) {
        PirBlockId cb = wl[qh++];
        const PirBlock *blk = &callee->blocks.data[cb];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &callee->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint64_t tv = 0u;
        if (term->op == PIR_OP_SWITCH && term->operand_count >= 1u &&
            eval_callee_const_int(callee, term->operands[0], param_is_const, param_const,
                                  nparams, &tv, 0)) {
            uint32_t sbits = pir_scalar_int_bits(term->ty);
            uint64_t mask = (sbits > 0u && sbits <= 64u) ? pir_mask_bits(sbits) : UINT64_MAX;
            uint64_t sv = tv & mask;
            PirBlockId tgt = term->targets[0].target;
            for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
                const PirSwitchCase *sc = &term->switch_cases[k];
                uint64_t lo = sc->lo_lo & mask;
                uint64_t hi = sc->is_range ? (sc->hi_lo & mask) : lo;
                if (sv >= lo && sv <= hi) {
                    tgt = sc->target.target;
                    break;
                }
            }
            pruned_any_edge = true;
            folded_switch   = true;
            if (tgt < nb) {
                if (!must_cold[cb] && !must_cold[tgt] &&
                    ci->cfg.rpo_num[tgt] != PIR_INVALID_ID &&
                    ci->cfg.rpo_num[tgt] <= ci->cfg.rpo_num[cb]) {
                    backedge_cnt++;
                }
                if (!vis[tgt]) { vis[tgt] = 1u; wl[qt++] = tgt; }
            }
            continue;
        }
        if (term->op == PIR_OP_BR && term->operand_count >= 1u &&
            eval_callee_const_int(callee, term->operands[0], param_is_const, param_const,
                                  nparams, &tv, 0)) {
            PirBlockId tgt = term->targets[tv != 0u ? 0u : 1u].target;
            pruned_any_edge = true;
            if (!must_cold[cb]) folded_br_cnt++;
            if (tgt < nb) {
                if (!must_cold[cb] && !must_cold[tgt] &&
                    ci->cfg.rpo_num[tgt] != PIR_INVALID_ID &&
                    ci->cfg.rpo_num[tgt] <= ci->cfg.rpo_num[cb]) {
                    backedge_cnt++;
                }
                if (!vis[tgt]) { vis[tgt] = 1u; wl[qt++] = tgt; }
            }
            continue;
        }
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId tgt = pir_inst_target_const(term, ti)->target;
            if (tgt < nb) {
                if (!must_cold[cb] && !must_cold[tgt] &&
                    ci->cfg.rpo_num[tgt] != PIR_INVALID_ID &&
                    ci->cfg.rpo_num[tgt] <= ci->cfg.rpo_num[cb]) {
                    backedge_cnt++;
                }
                if (!vis[tgt]) { vis[tgt] = 1u; wl[qt++] = tgt; }
            }
        }
    }

    if (!pruned_any_edge && !ci->has_param_mem_size) {
        free(wl); free(vis); free(must_cold);
        return false;
    }

    uint32_t p_hot_blks       = 0u;
    uint32_t p_hot_insts      = 0u;
    uint32_t p_total_insts    = 0u;
    uint32_t p_calls          = 0u;
    uint32_t p_folded_mem_cnt = 0u;
    bool     p_has_call        = false;
    bool     p_has_alloc_call  = false;
    bool     p_has_longjmp     = false;
    bool     p_has_hot_longjmp = false;
    bool     p_has_tailcall    = false;
    bool     p_folded_mem      = false;
    for (uint32_t i = 0u; i < qt; ++i) {
        PirBlockId cb = wl[i];
        bool is_cold = must_cold[cb];
        if (!is_cold) p_hot_blks++;
        const PirBlock *blk = &callee->blocks.data[cb];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                p_has_tailcall = true;
            }
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
                uint32_t lcid = pir_mod_find_func(mod, &ins->operands[0]);
                if (lcid < mod->funcs.len &&
                    (inline_fn_is_longjmp_name(mod->funcs.data[lcid].name) ||
                     (is_longjmp_nr != NULL && is_longjmp_nr[lcid]))) {
                    p_has_longjmp = true;
                    if (!is_cold) p_has_hot_longjmp = true;
                }
            }
            uint32_t ic = inst_inline_cost(callee, ins, target);
            p_total_insts += ic;
            if (is_cold) continue;
            p_hot_insts += ic;
            if (ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                p_has_call = true;
                p_calls++;
            } else if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                       ins->operand_count >= 1u &&
                       ins->operands[0].kind == PIR_OPER_SYM) {
                uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                if (tcid < mod->funcs.len && !mod->funcs.data[tcid].is_defined &&
                    inline_fn_is_heap_alloc_name(mod->funcs.data[tcid].name)) {
                    p_has_alloc_call = true;
                }
                bool cold_call = (tcid < mod->funcs.len &&
                                  ((mod->funcs.data[tcid].attrs & PIR_FATTR_NORETURN) != 0u ||
                                   inline_fn_is_noreturn_name(mod->funcs.data[tcid].name) ||
                                   (is_noreturn != NULL && is_noreturn[tcid]) ||
                                   (cb != 0u &&
                                    ((mod->funcs.data[tcid].attrs & PIR_FATTR_NOINLINE) != 0u ||
                                     inline_fn_is_cold_error_name(mod->funcs.data[tcid].name)))));
                bool small_mem = false;
                if (!cold_call) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                    if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                        mk == PIR_STDLIB_MEM_MEMSET) {
                        uint64_t max_bytes = (target && target->caps.max_int_bits > 0u &&
                                              target->caps.max_int_bits <= 16u) ? 8u : 32u;
                        uint64_t mem_nb = 0u;
                        if (eval_callee_const_int(callee, ins->operands[3], param_is_const,
                                                  param_const, nparams, &mem_nb, 0) &&
                            mem_nb <= max_bytes) {
                            small_mem = true;
                            if (!pir_op_const_int(callee, ins->operands[3], NULL)) {
                                p_folded_mem = true;
                                p_folded_mem_cnt++;
                            }
                        }
                    }
                }
                if (!cold_call && !small_mem) {
                    p_has_call = true;
                    p_calls++;
                }
            }
        }
    }

    free(wl); free(vis); free(must_cold);
    if (!folded_switch && !p_folded_mem &&
        p_hot_insts >= ci->inst_cost && p_calls >= ci->call_count) {
        return false;
    }

    *out = *ci;
    out->has_cfg         = false; /* shallow view; caller still owns ci->cfg */
    out->rpo_len         = qt;
    out->hot_blocks      = (p_hot_blks > 0u) ? p_hot_blks : qt;
    out->inst_cost       = p_hot_insts;
    out->total_inst_cost = p_total_insts;
    out->call_count      = p_calls;
    out->has_call                = p_has_call;
    out->has_alloc_call          = p_has_alloc_call;
    out->has_longjmp             = p_has_longjmp;
    out->has_cold_longjmp_only   = p_has_longjmp && !p_has_hot_longjmp;
    out->has_fast_ret_no_alloc   = (ci->has_fast_ret_no_alloc && !pruned_any_edge &&
                                    (p_has_call || p_has_alloc_call));
    out->has_call_free_fast_path = (ci->has_call_free_fast_path && !pruned_any_edge &&
                                    (p_has_call || p_has_alloc_call));
    out->has_tailcall    = p_has_tailcall;
    out->backedge_count  = backedge_cnt;
    out->has_backedge    = (backedge_cnt > 0u);
    out->folded_switch   = folded_switch;
    out->folded_small_mem = p_folded_mem;
    out->folded_br_count  = folded_br_cnt;
    out->folded_mem_count = p_folded_mem_cnt;
    out->pruned_inst_pct = (ci->inst_cost > 0u && p_hot_insts < ci->inst_cost)
                           ? (((ci->inst_cost - p_hot_insts) * 100u) / ci->inst_cost)
                           : 0u;
    return true;
}

static void analyze_callee_inline_info(const PirModule *mod, const PirFunction *callee,
                                       const PirCfg *ext_cfg, const PirTargetSpec *target,
                                       PirFuncId memcpy_cid, const bool *is_noreturn,
                                       const bool *is_longjmp_nr,
                                       CalleeInlineInfo *out) {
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
    if (ccfg->rpo_len == 0u || ccfg->rpo_len > INLINE_MAX_BLOCKS_SINGLE_O3_INL * 2u) {
        if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
        return;
    }

    uint64_t alloca_bytes = 0u;
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool has_ptr_param = false;
    for (uint32_t k = 0u; k < callee->param_count; ++k) {
        if (callee->params[k].type.kind == PIR_TYPE_SCALAR &&
            callee->params[k].type.u.scalar == PIR_SCALAR_PTR) {
            has_ptr_param = true;
        }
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

    bool *must_cold = (bool *)malloc((size_t)callee->blocks.len * sizeof(bool));
    if (!must_cold) abort();
    (void)compute_callee_cold_blocks(mod, callee, ccfg, is_noreturn, must_cold);

    uint32_t total_insts          = 0u;
    uint32_t hot_insts            = 0u;
    uint32_t hot_blocks           = 0u;
    uint32_t n_rets               = 0u;
    uint32_t call_count           = 0u;
    bool     has_call             = false;
    bool     has_alloc_call       = false;
    bool     has_longjmp          = false;
    bool     has_hot_longjmp      = false;
    bool     has_tailcall         = false;
    bool     calls_only_small_helpers = true;
    bool     has_param_branch     = false;
    bool     has_param_switch     = false;
    bool     has_param_null_check = false;
    bool     has_param_mem_size   = false;
    uint32_t param_br_count       = 0u;
    for (uint32_t ri = 0u; ri < ccfg->rpo_len; ++ri) {
        PirBlockId cb = ccfg->rpo[ri];
        const PirBlock *blk = &callee->blocks.data[cb];
        bool is_cold_blk = must_cold[cb];
        if (!is_cold_blk) hot_blocks++;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            uint32_t ic = inst_inline_cost(callee, ins, target);
            total_insts += ic;
            if (!is_cold_blk) hot_insts += ic;
            if (total_insts > INLINE_MAX_INSTS_SINGLE_O3_INL * 2u) {
                free(must_cold);
                if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                return;
            }
            if (ins->op == PIR_OP_ALLOCA_DYN || ins->op == PIR_OP_STACKSAVE ||
                ins->op == PIR_OP_STACKRESTORE || ins->op == PIR_OP_VA_START) {
                free(must_cold);
                if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                return;
            }
            if (ins->op == PIR_OP_ALLOCA_PTR) {
                if (cb != 0u || ins->imm_u64 > 4096u || alloca_bytes > 4096u - ins->imm_u64) {
                    free(must_cold);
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
                ins->op == PIR_OP_RESUME) {
                free(must_cold);
                if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                return;
            }
            if (ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                if (callee->cabi_ret.kind != PIR_CABI_RET_NONE ||
                    pir_fn_ret_count(callee) > 2u ||
                    ins->unwind_lpad_id != 0u || pir_call_is_returns_twice(mod, ins)) {
                    free(must_cold);
                    if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                    return;
                }
                has_tailcall = true;
                if (!is_cold_blk) {
                    n_rets++;
                }
            }
            if (ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                if (ins->unwind_lpad_id != 0u || pir_call_is_returns_twice(mod, ins)) {
                    free(must_cold);
                    if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                    return;
                }
                if (!is_cold_blk) {
                    has_call = true;
                    calls_only_small_helpers = false;
                    call_count++;
                }
            }
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
                /* Never inline table-unwound callees (LSDA lpad IDs are per-function) or
                 * returns_twice functions (setjmp / shadow-stack invoke frames / vfork). */
                if (ins->unwind_lpad_id != 0u || pir_call_is_returns_twice(mod, ins)) {
                    free(must_cold);
                    if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
                    return;
                }
                /* Cold noreturn traps, non-entry explicit noinline slow paths, and small
                 * constant memcpy/memmove/memset (which lower to 1-4 inline loads/stores)
                 * do not add hot-path call overhead when evaluating callee leaf status. */
                uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                if (tcid < mod->funcs.len &&
                    (inline_fn_is_longjmp_name(mod->funcs.data[tcid].name) ||
                     (is_longjmp_nr != NULL && is_longjmp_nr[tcid]))) {
                    has_longjmp = true;
                    if (!is_cold_blk) has_hot_longjmp = true;
                }
                if (!is_cold_blk && tcid < mod->funcs.len &&
                    !mod->funcs.data[tcid].is_defined &&
                    inline_fn_is_heap_alloc_name(mod->funcs.data[tcid].name)) {
                    has_alloc_call = true;
                }
                bool cold_call = (is_cold_blk ||
                                  (tcid < mod->funcs.len &&
                                   ((mod->funcs.data[tcid].attrs & PIR_FATTR_NORETURN) != 0u ||
                                    inline_fn_is_noreturn_name(mod->funcs.data[tcid].name) ||
                                    (is_noreturn != NULL && is_noreturn[tcid]) ||
                                    (cb != 0u &&
                                     ((mod->funcs.data[tcid].attrs & PIR_FATTR_NOINLINE) != 0u ||
                                      inline_fn_is_cold_error_name(mod->funcs.data[tcid].name))))));
                bool small_mem = (!cold_call &&
                                  inline_call_is_small_const_mem(mod, callee, ins, target));
                if (!cold_call && !small_mem) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                    if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                         mk == PIR_STDLIB_MEM_MEMSET) &&
                        callee_op_traces_to_param(callee, ins->operands[3], false, 0)) {
                        has_param_mem_size = true;
                    }
                    has_call = true;
                    call_count++;
                    if (!(tcid < mod->funcs.len &&
                          &mod->funcs.data[tcid] != callee &&
                          mod->funcs.data[tcid].is_defined &&
                          mod->funcs.data[tcid].linkage == PIR_LINK_INTERNAL &&
                          mod->funcs.data[tcid].blocks.len <= 16u &&
                          mod->funcs.data[tcid].insts.len <= 120u)) {
                        calls_only_small_helpers = false;
                    }
                }
            }
            if (!is_cold_blk && ins->op == PIR_OP_SWITCH && ins->operand_count >= 1u &&
                callee_op_traces_to_param(callee, ins->operands[0], false, 0)) {
                has_param_switch = true;
                has_param_branch = true;
            } else if (!is_cold_blk && ins->op == PIR_OP_BR && ins->operand_count >= 1u) {
                if (callee_op_traces_to_param(callee, ins->operands[0], true, 0)) {
                    has_param_branch = true;
                    param_br_count++;
                }
                if (has_ptr_param && !has_param_null_check &&
                    callee_br_is_param_null_check(callee, ins->operands[0], ptr_bytes)) {
                    has_param_null_check = true;
                }
            }
            if (ins->op == PIR_OP_RET) {
                n_rets++;
            }
        }
    }
    if (n_rets == 0u) {
        free(must_cold);
        if (out->has_cfg) { pir_cfg_destroy(&out->cfg); out->has_cfg = false; }
        return;
    }

    uint32_t backedge_count = cfg_count_backedges(ccfg, must_cold);
    bool has_fast_ret_no_alloc = false;
    if ((has_call || has_alloc_call) && backedge_count == 0u &&
        hot_insts <= 64u && ccfg->rpo_len <= 32u) {
        uint32_t reach_clean_cost[32];
        for (uint32_t ri = 0u; ri < ccfg->rpo_len; ++ri) {
            reach_clean_cost[ri] = UINT32_MAX;
        }
        for (uint32_t ri = 0u; ri < ccfg->rpo_len; ++ri) {
            PirBlockId cb = ccfg->rpo[ri];
            if (cb >= callee->blocks.len || must_cold[cb]) continue;
            if (cb == 0u) {
                reach_clean_cost[ri] = 0u;
            }
            if (reach_clean_cost[ri] == UINT32_MAX) continue;
            const PirBlock *blk = &callee->blocks.data[cb];
            bool blk_clean = true;
            bool blk_ret   = false;
            uint32_t blk_cost = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                blk_cost += inst_inline_cost(callee, ins, target);
                if (ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT ||
                    ins->op == PIR_OP_TAILCALL) {
                    blk_clean = false;
                    break;
                }
                if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_SYM) {
                    uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                    bool is_cold_c = (tcid < mod->funcs.len &&
                                      ((mod->funcs.data[tcid].attrs & PIR_FATTR_NORETURN) != 0u ||
                                       inline_fn_is_noreturn_name(mod->funcs.data[tcid].name) ||
                                       (is_noreturn != NULL && is_noreturn[tcid])));
                    if (!is_cold_c && !inline_call_is_small_const_mem(mod, callee, ins, target)) {
                        blk_clean = false;
                        break;
                    }
                }
                if (ins->op == PIR_OP_RET) {
                    blk_ret = true;
                }
            }
            if (!blk_clean) {
                reach_clean_cost[ri] = UINT32_MAX;
                continue;
            }
            uint32_t next_cost = reach_clean_cost[ri] + blk_cost;
            if (blk_ret) {
                if (has_alloc_call || next_cost <= 24u) {
                    has_fast_ret_no_alloc = true;
                    break;
                }
                continue;
            }
            for (uint32_t s = 0u; s < ccfg->succs[cb].len; ++s) {
                PirBlockId sb = ccfg->succs[cb].data[s];
                if (sb < callee->blocks.len) {
                    uint32_t sri = ccfg->rpo_num[sb];
                    if (sri < ccfg->rpo_len && sri > ri && next_cost < reach_clean_cost[sri]) {
                        reach_clean_cost[sri] = next_cost;
                    }
                }
            }
        }
    }
    /* General call-free fast-path detection (supports small loops with cold/non-dominating
     * slow-path calls, e.g. refzero or allocator fallback): find shortest path from entry to
     * any normal return block using only call-free non-cold blocks. */
    bool has_call_free_fast_path = false;
    if ((has_call || has_alloc_call) &&
        hot_insts <= 96u && hot_blocks <= 16u && total_insts <= 160u &&
        call_count <= 2u && ccfg->rpo_len <= 64u) {
        uint32_t dist[64];
        bool     done[64];
        bool     blk_clean[64];
        bool     blk_ret[64];
        uint32_t blk_cost[64];
        uint32_t n_rpo = ccfg->rpo_len;
        for (uint32_t ri = 0u; ri < n_rpo; ++ri) {
            dist[ri]      = UINT32_MAX;
            done[ri]      = false;
            blk_clean[ri] = false;
            blk_ret[ri]   = false;
            blk_cost[ri]  = 0u;
            PirBlockId cb = ccfg->rpo[ri];
            if (cb >= callee->blocks.len || must_cold[cb]) continue;
            const PirBlock *blk = &callee->blocks.data[cb];
            bool clean = true;
            bool ret_b = false;
            uint32_t cost = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                cost += inst_inline_cost(callee, ins, target);
                if (ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT ||
                    ins->op == PIR_OP_TAILCALL) {
                    clean = false;
                    break;
                }
                if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_SYM) {
                    uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                    bool is_cold_c = (tcid < mod->funcs.len &&
                                      ((mod->funcs.data[tcid].attrs & PIR_FATTR_NORETURN) != 0u ||
                                       inline_fn_is_noreturn_name(mod->funcs.data[tcid].name) ||
                                       (is_noreturn != NULL && is_noreturn[tcid])));
                    if (!is_cold_c && !inline_call_is_small_const_mem(mod, callee, ins, target)) {
                        clean = false;
                        break;
                    }
                }
                if (ins->op == PIR_OP_RET) {
                    ret_b = true;
                }
            }
            blk_clean[ri] = clean;
            blk_ret[ri]   = ret_b;
            blk_cost[ri]  = cost;
        }
        uint32_t entry_ri = ccfg->rpo_num[0];
        if (entry_ri < n_rpo && blk_clean[entry_ri]) {
            dist[entry_ri] = blk_cost[entry_ri];
            for (uint32_t step = 0u; step < n_rpo; ++step) {
                uint32_t u = UINT32_MAX;
                uint32_t best = UINT32_MAX;
                for (uint32_t ri = 0u; ri < n_rpo; ++ri) {
                    if (!done[ri] && dist[ri] < best) {
                        best = dist[ri];
                        u = ri;
                    }
                }
                if (u == UINT32_MAX || best > 48u) break;
                done[u] = true;
                if (blk_ret[u]) {
                    has_call_free_fast_path = true;
                    break;
                }
                PirBlockId ucb = ccfg->rpo[u];
                for (uint32_t s = 0u; s < ccfg->succs[ucb].len; ++s) {
                    PirBlockId sb = ccfg->succs[ucb].data[s];
                    if (sb < callee->blocks.len) {
                        uint32_t sri = ccfg->rpo_num[sb];
                        if (sri < n_rpo && !done[sri] && blk_clean[sri]) {
                            uint32_t nd = best + blk_cost[sri];
                            if (nd < dist[sri]) {
                                dist[sri] = nd;
                            }
                        }
                    }
                }
            }
        }
    }
    free(must_cold);
    if (param_br_count >= 2u) {
        has_param_switch = true;
    }

    out->structurally_ok          = true;
    out->has_call                 = has_call;
    out->has_alloc_call           = has_alloc_call;
    out->has_fast_ret_no_alloc    = has_fast_ret_no_alloc;
    out->has_call_free_fast_path  = has_call_free_fast_path;
    out->has_longjmp              = has_longjmp;
    out->has_cold_longjmp_only    = has_longjmp && !has_hot_longjmp;
    out->has_tailcall             = has_tailcall;
    out->calls_only_small_helpers = has_call && calls_only_small_helpers;
    out->has_param_branch     = has_param_branch;
    out->has_param_switch     = has_param_switch;
    out->has_param_null_check = has_param_null_check;
    out->has_param_mem_size   = has_param_mem_size;
    out->call_count           = call_count;
    out->backedge_count       = backedge_count;
    out->has_backedge         = (backedge_count > 0u);
    out->rpo_len              = ccfg->rpo_len;
    out->hot_blocks           = (hot_blocks > 0u) ? hot_blocks : ccfg->rpo_len;
    out->inst_cost            = hot_insts;
    out->total_inst_cost      = total_insts;
    out->alloca_bytes         = alloca_bytes;
}

static bool inline_target_is_wide_regs(const PirTargetSpec *target) {
    return target != NULL && target->caps.alloc_gpr >= 12u;
}

#define INLINE_BLK_IN_LOOP         1u
#define INLINE_BLK_COLD            2u
#define INLINE_BLK_COLD_SWITCH_ARM 4u
#define INLINE_BLK_GUARD_ARM       8u

static bool analyze_caller_blocks(const PirModule *mod, const PirFunction *caller,
                                  const bool *is_noreturn,
                                  uint8_t **flags_io, uint32_t *cap_io,
                                  uint32_t *loop_count_out) {
    if (loop_count_out) *loop_count_out = 0u;
    bool has_direct_call = false;
    for (uint32_t bi = 0u; bi < caller->blocks.len && !has_direct_call; ++bi) {
        const PirBlock *blk = &caller->blocks.data[bi];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &caller->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                ins->operand_count >= 1u &&
                inline_call_site_ok_unwind(mod, ins)) {
                has_direct_call = true;
                break;
            }
        }
    }
    if (!has_direct_call) return false;

    uint32_t nb = caller->blocks.len;
    if (nb > *cap_io) {
        uint32_t ncap = (*cap_io > 0u) ? *cap_io : 64u;
        while (ncap < nb) ncap *= 2u;
        uint8_t *nf = (uint8_t *)realloc(*flags_io, (size_t)ncap * sizeof(uint8_t));
        if (!nf) abort();
        *flags_io = nf;
        *cap_io   = ncap;
    }
    uint8_t *bflags = *flags_io;
    memset(bflags, 0, (size_t)nb * sizeof(uint8_t));

    PirCfg cfg;
    pir_cfg_build(&cfg, caller);
    PirDom dom;
    pir_dom_build(&dom, &cfg);
    PirLoopInfo loops;
    pir_loops_build(&loops, &cfg, &dom);
    if (loop_count_out) *loop_count_out = loops.loops.len;

    /* Detect giant dispatch loops (>= 20 blocks containing a >= 10-case switch):
     * blocks inside individual switch case arms (not dominating the dispatch switch
     * and not inside a smaller non-dispatch inner loop) execute on only a small
     * fraction of loop iterations and should not trigger aggressive in-loop expansion. */
    bool *in_hot_loop   = (bool *)calloc(nb, sizeof(bool));
    bool *in_switch_arm = (bool *)calloc(nb, sizeof(bool));
    if (!in_hot_loop || !in_switch_arm) abort();

    for (uint32_t li = 0u; li < loops.loops.len; ++li) {
        const PirLoop *lp = &loops.loops.data[li];
        PirBlockId dispatch_sw = PIR_INVALID_ID;
        uint32_t   best_rpo    = UINT32_MAX;
        if (lp->blocks.len >= 20u) {
            for (uint32_t k = 0u; k < lp->blocks.len; ++k) {
                PirBlockId lb = lp->blocks.data[k];
                if (lb >= nb) continue;
                const PirBlock *lblk = &caller->blocks.data[lb];
                if (lblk->insts.len == 0u) continue;
                const PirInst *term = &caller->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
                if (term->op == PIR_OP_SWITCH && term->switch_case_count >= 10u) {
                    uint32_t r = (cfg.rpo_num[lb] != PIR_INVALID_ID) ? cfg.rpo_num[lb] : UINT32_MAX;
                    if (dispatch_sw == PIR_INVALID_ID || r < best_rpo) {
                        dispatch_sw = lb;
                        best_rpo    = r;
                    }
                }
            }
        }
        for (uint32_t k = 0u; k < lp->blocks.len; ++k) {
            PirBlockId lb = lp->blocks.data[k];
            if (lb >= nb) continue;
            bflags[lb] |= INLINE_BLK_IN_LOOP;
            if (dispatch_sw == PIR_INVALID_ID || pir_dom_dominates(&dom, lb, dispatch_sw)) {
                in_hot_loop[lb] = true;
            } else {
                in_switch_arm[lb] = true;
            }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (in_switch_arm[b] && !in_hot_loop[b]) {
            bflags[b] |= INLINE_BLK_COLD_SWITCH_ARM;
        }
    }
    free(in_switch_arm);
    free(in_hot_loop);

    /* Identify cold/error blocks: blocks ending in trap/unreachable or calling noreturn/error
     * routines, plus blocks whose every reachable successor unconditionally terminates cold. */
    bool *must_cold = (bool *)calloc(nb, sizeof(bool));
    if (!must_cold) abort();
    for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
        PirBlockId b = cfg.rpo[ri];
        if (b == 0u || b >= nb) continue;
        const PirBlock *blk = &caller->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &caller->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_UNREACHABLE) {
                must_cold[b] = true;
                bflags[b] |= INLINE_BLK_COLD;
                break;
            }
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
                uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                if (tcid < mod->funcs.len) {
                    const PirFunction *tf = &mod->funcs.data[tcid];
                    if ((tf->attrs & PIR_FATTR_NORETURN) != 0u ||
                        inline_fn_is_noreturn_name(tf->name) ||
                        (is_noreturn != NULL && is_noreturn[tcid])) {
                        must_cold[b] = true;
                        bflags[b] |= INLINE_BLK_COLD;
                        break;
                    }
                    if (inline_fn_is_cold_error_name(tf->name)) {
                        bflags[b] |= INLINE_BLK_COLD;
                    }
                }
            }
        }
    }

    for (uint32_t it = 0u; it < 16u; ++it) {
        bool prop = false;
        for (uint32_t ri = cfg.rpo_len; ri > 0u; --ri) {
            PirBlockId b = cfg.rpo[ri - 1u];
            if (b == 0u || b >= nb || must_cold[b]) continue;
            uint32_t ns = cfg.succs[b].len;
            if (ns == 0u) continue;
            bool all_cold = true;
            for (uint32_t s = 0u; s < ns; ++s) {
                PirBlockId sb = cfg.succs[b].data[s];
                if (sb >= nb || !must_cold[sb]) {
                    all_cold = false;
                    break;
                }
            }
            if (all_cold) {
                must_cold[b] = true;
                bflags[b] |= INLINE_BLK_COLD;
                prop = true;
            }
        }
        if (!prop) break;
    }

    /* Identify single-arm diamond guard blocks (e.g. `if (unlikely_grow) slow_path();`):
     * a block with 1 predecessor `p` and 1 successor `s` where `p` branches to `{b, s}`. */
    for (uint32_t b = 1u; b < nb; ++b) {
        if (cfg.preds[b].len == 1u && cfg.succs[b].len == 1u) {
            PirBlockId p = cfg.preds[b].data[0];
            PirBlockId s = cfg.succs[b].data[0];
            if (p < nb && p != b && s != b && cfg.succs[p].len == 2u) {
                PirBlockId s0 = cfg.succs[p].data[0];
                PirBlockId s1 = cfg.succs[p].data[1];
                if ((s0 == b && s1 == s) || (s1 == b && s0 == s)) {
                    bflags[b] |= INLINE_BLK_GUARD_ARM;
                }
            }
        }
    }

    free(must_cold);
    pir_loops_destroy(&loops);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return true;
}

/* Return true if the direct call at `blk->insts.data[call_pos]` is an explicit
 * `PIR_OP_TAILCALL` or a tail-position `PIR_OP_CALL` (immediately followed by `ret`
 * or a single-hop `jmp ret_blk` trampoline returning the exact call result(s), ignoring
 * dbg_* and no-op copy / identical-type bitcast). */
static bool call_site_is_tail_position(const PirFunction *caller,
                                       const PirBlock *blk,
                                       uint32_t call_pos) {
    if (call_pos >= blk->insts.len) return false;
    const PirInst *call = &caller->insts.data[blk->insts.data[call_pos]];
    if (call->op == PIR_OP_TAILCALL) return true;
    if (call->op != PIR_OP_CALL || call->unwind_lpad_id != 0u) return false;
    if (call_pos + 1u >= blk->insts.len) return false;

    uint32_t fn_rc = pir_fn_ret_count(caller);
    if (fn_rc > 16u || pir_inst_result_count(call) != fn_rc) return false;

    uint32_t term_pos = blk->insts.len - 1u;
    const PirInst *term = &caller->insts.data[blk->insts.data[term_pos]];
    PirValueId ret_vals[16];

    if (term->op == PIR_OP_RET) {
        if (term->operand_count != fn_rc) return false;
        for (uint32_t r = 0u; r < fn_rc; ++r) {
            if (term->operands[r].kind != PIR_OPER_VAL) return false;
            ret_vals[r] = term->operands[r].u.val;
        }
    } else if (term->op == PIR_OP_JMP) {
        PirBlockId dst = term->targets[0].target;
        if (dst >= caller->blocks.len) return false;
        const PirBlock *rblk = &caller->blocks.data[dst];
        if (rblk == blk || rblk->insts.len == 0u ||
            pir_block_non_dbg_count(caller, rblk) != 1u) {
            return false;
        }
        const PirInst *rterm = &caller->insts.data[rblk->insts.data[rblk->insts.len - 1u]];
        if (rterm->op != PIR_OP_RET || rterm->operand_count != fn_rc) return false;
        if (fn_rc == 0u) {
            if (rblk->params.len != 0u || term->targets[0].arg_count != 0u) return false;
        } else {
            for (uint32_t r = 0u; r < fn_rc; ++r) {
                if (rterm->operands[r].kind != PIR_OPER_VAL) return false;
                PirValueId rv = rterm->operands[r].u.val;
                uint32_t pi = UINT32_MAX;
                for (uint32_t k = 0u; k < rblk->params.len; ++k) {
                    if (rblk->params.data[k] == rv) {
                        pi = k;
                        break;
                    }
                }
                if (pi == UINT32_MAX || pi >= term->targets[0].arg_count ||
                    term->targets[0].args[pi].kind != PIR_OPER_VAL) {
                    return false;
                }
                ret_vals[r] = term->targets[0].args[pi].u.val;
            }
        }
    } else {
        return false;
    }

    for (uint32_t pos = term_pos; pos > call_pos + 1u; --pos) {
        const PirInst *mid = &caller->insts.data[blk->insts.data[pos - 1u]];
        if (pir_inst_is_dbg(mid)) continue;
        if (fn_rc > 0u &&
            (mid->op == PIR_OP_COPY ||
             (mid->op == PIR_OP_BITCAST && mid->operand_count == 1u &&
              pir_type_eq(mid->ty, mid->operands[0].type))) &&
            mid->results[0] != PIR_INVALID_ID && mid->results[1] == PIR_INVALID_ID &&
            mid->operand_count == 1u && mid->operands[0].kind == PIR_OPER_VAL) {
            bool matched = false;
            for (uint32_t r = 0u; r < fn_rc; ++r) {
                if (ret_vals[r] == mid->results[0]) {
                    ret_vals[r] = mid->operands[0].u.val;
                    matched = true;
                }
            }
            if (matched) continue;
        }
        return false;
    }

    for (uint32_t r = 0u; r < fn_rc; ++r) {
        PirValueId cr = pir_inst_result(call, r);
        if (cr == PIR_INVALID_ID || cr != ret_vals[r]) return false;
        if (cr >= caller->values.len ||
            !pir_type_eq(caller->values.data[cr].type, pir_fn_ret_type(caller, r))) {
            return false;
        }
    }
    return true;
}

static bool check_callee_inline_limits(const PirFunction *callee,
                                       const CalleeInlineInfo *info,
                                       const PirTargetSpec *target,
                                       uint32_t total_calls_to_callee,
                                       bool is_addr_taken,
                                       CallArgSpecInfo arg_info,
                                       bool o3_internal_boost,
                                       bool in_loop,
                                       bool in_cold,
                                       bool in_guard_arm,
                                       bool only_guard_arm_multi,
                                       bool is_tail_call,
                                       uint32_t caller_insts,
                                       uint32_t caller_blocks,
                                       uint32_t caller_loops) {
    if (!info->structurally_ok) return false;

    /* Never inline non-trivial callees into cold/error/trap blocks: doing so bloats the
     * hot caller's stack frame and I-cache footprint with zero hot-path benefit. */
    if (in_cold) {
        return !info->has_call && info->alloca_bytes == 0u &&
               info->total_inst_cost <= 8u && info->rpo_len <= 1u;
    }

    bool is_small_mcu = (target != NULL && target->caps.max_int_bits > 0u &&
                         target->caps.max_int_bits <= 16u);
    bool is_tight_regs = pir_target_is_tight_regs(target);
    uint32_t const_arg_cnt = arg_info.const_args;
    bool has_const_arg = (const_arg_cnt >= 1u);
    bool has_spec_arg  = (has_const_arg || arg_info.dead_out_alloca_args > 0u ||
                          arg_info.alloca_ptr_args >= 2u);
    bool single_internal = (callee->linkage == PIR_LINK_INTERNAL && total_calls_to_callee == 1u);
    bool single_internal_dead = (single_internal && !is_addr_taken);
    bool has_always_inline = ((callee->attrs & PIR_FATTR_ALWAYS_INLINE) != 0u);
    bool has_inline_attr = (((callee->attrs & PIR_FATTR_INLINE) != 0u) || has_always_inline);
    bool o3_wide = (o3_internal_boost && inline_target_is_wide_regs(target));
    uint32_t eff_blocks = (info->hot_blocks > 0u) ? info->hot_blocks : info->rpo_len;

    /* Constant NULL pointer args fold null-guards/optional code, local alloca pointer args
     * unlock mem2reg/SROA, dead write-only out-param allocas eliminate unused outputs, and
     * constant-folded switches/branches eliminate dispatch overhead and unlock downstream
     * GVN/LICM in the surviving arm; discount effective size accordingly on 32/64-bit.
     * Allow up to 80% discount (20% surviving floor) only with concrete branch-pruning
     * evidence (folded switch, >= 25% pruned CFG insts, or >= 2 NULL ptr args targeting
     * a callee with actual pointer-param NULL checks). */
    uint32_t eff_insts = info->inst_cost;
    if (!is_small_mcu && (arg_info.null_ptr_args > 0u || arg_info.alloca_ptr_args > 0u ||
                          arg_info.dead_out_alloca_args > 0u || info->folded_switch ||
                          info->folded_small_mem || info->pruned_inst_pct >= 25u ||
                          (o3_internal_boost &&
                           (info->pruned_inst_pct >= 10u || info->folded_br_count > 0u)))) {
        uint32_t null_b   = arg_info.null_ptr_args > 3u ? 3u : arg_info.null_ptr_args;
        uint32_t alloca_b = arg_info.alloca_ptr_args > 3u ? 3u : arg_info.alloca_ptr_args;
        uint32_t dead_b   = arg_info.dead_out_alloca_args > 3u ? 3u : arg_info.dead_out_alloca_args;
        bool proven_pruning = (info->folded_switch || info->folded_small_mem ||
                               info->pruned_inst_pct >= 25u ||
                               (arg_info.null_ptr_args >= 2u && info->has_param_null_check));
        uint32_t null_w   = (info->has_param_null_check && info->pruned_inst_pct == 0u) ? 22u : 15u;
        uint32_t disc_pct = null_b * null_w + alloca_b * 10u + dead_b * 20u;
        if (info->folded_switch) {
            disc_pct += 25u;
        } else if (info->pruned_inst_pct >= 50u) {
            disc_pct += 25u;
        } else if (info->pruned_inst_pct >= 25u) {
            disc_pct += 15u;
        } else if (o3_internal_boost && info->pruned_inst_pct >= 10u) {
            disc_pct += 10u;
        }
        if (info->folded_small_mem) {
            disc_pct += 20u;
        }
        uint32_t max_disc = proven_pruning ? 80u : 60u;
        if (disc_pct > max_disc) disc_pct = max_disc;
        eff_insts = (info->inst_cost * (100u - disc_pct) + 99u) / 100u;
        if (o3_internal_boost && (info->folded_mem_count > 0u || info->folded_br_count > 0u)) {
            uint32_t mem_b = (info->folded_mem_count > 2u ? 2u : info->folded_mem_count) * 12u;
            uint32_t br_b  = (info->folded_br_count > 3u ? 3u : info->folded_br_count) * 4u;
            uint32_t bonus = mem_b + br_b;
            uint32_t min_eff = (info->inst_cost + 4u) / 5u;
            if (min_eff < 1u && info->inst_cost > 0u) min_eff = 1u;
            if (eff_insts > min_eff + bonus) {
                eff_insts -= bonus;
            } else if (eff_insts > min_eff) {
                eff_insts = min_eff;
            }
        }
    }

    /* Explicit `always_inline`: honor at -O2/-O3 for non-recursive callees (still
     * obeying structural/safety guards in analyze_callee_inline_info and SCC recursion
     * guards in the caller loop). Bound duplication for huge bodies (> 1500 insts) to
     * <= 2 call sites by default, or up to 3200 insts / <= 10 hot-loop/specialized sites
     * at -O3 on wide-register targets (keeping MCU and tight-register targets conservative). */
    if (has_always_inline) {
        if (is_small_mcu) {
            return eff_blocks <= 64u && eff_insts <= 512u &&
                   info->rpo_len <= 128u && info->total_inst_cost <= 1024u;
        }
        if (eff_insts <= 1500u && info->total_inst_cost <= INLINE_MAX_INSTS_SINGLE_O3_INL &&
            eff_blocks <= 512u && info->rpo_len <= 1024u) {
            return true;
        }
        if (total_calls_to_callee <= 2u &&
            eff_insts <= INLINE_MAX_INSTS_SINGLE_O3_INL &&
            info->total_inst_cost <= INLINE_MAX_INSTS_SINGLE_O3_INL * 2u &&
            eff_blocks <= 768u && info->rpo_len <= 1024u) {
            return true;
        }
        if (o3_wide && !is_tight_regs && !in_guard_arm &&
            (in_loop || has_spec_arg) && total_calls_to_callee <= 10u &&
            eff_insts <= 3200u &&
            info->total_inst_cost <= INLINE_MAX_INSTS_SINGLE_O3_INL * 2u &&
            eff_blocks <= 640u && info->rpo_len <= 1024u) {
            return true;
        }
        return false;
    }

    /* Avoid inlining longjmp-bearing callees into loops unless the callee is tiny:
     * the cold exceptional exit bloats the hot loop frame, increases register pressure,
     * and inhibits loop optimizations. */
    if (info->has_longjmp && in_loop && !has_always_inline &&
        (eff_insts > 12u || info->total_inst_cost > 24u || eff_blocks > 3u)) {
        return false;
    }

    /* Preserve exported tail-call forwarding wrappers: a tail call to an externally visible
     * symbol (whose out-of-line copy must stay in the object anyway) outside a loop with no
     * constant/alloca specialization benefit has zero hot-path upside from inlining.
     * On targets without native tailcalls, still allow tiny leaf helpers (<= 24 insts)
     * since a non-native tail call pays full frame setup/teardown overhead. */
    if (is_tail_call && callee->linkage == PIR_LINK_EXPORT &&
        !has_always_inline && !in_loop &&
        arg_info.const_args == 0u && arg_info.null_ptr_args == 0u &&
        arg_info.alloca_ptr_args == 0u && arg_info.dead_out_alloca_args == 0u &&
        (info->has_call || eff_insts > 24u || eff_blocks > 4u ||
         (target != NULL && target->caps.has_tailcall))) {
        return false;
    }

    /* Tiny same-TU exported wrappers (<= 8 insts size-neutral at -O2; <= 16 insts at -O3)
     * and fast-path guarded exported helpers (<= 56 insts with a short call-free early return
     * at -O3) bypass the general exported non-leaf block while staying strictly bounded. */
    bool tiny_export_wrapper =
        (callee->linkage == PIR_LINK_EXPORT && !callee->is_weak_extern &&
         !in_guard_arm && !info->has_backedge &&
         info->alloca_bytes == 0u && info->call_count <= 1u &&
         ((eff_insts <= 8u && eff_blocks <= 3u &&
           info->rpo_len <= 4u && info->total_inst_cost <= 12u) ||
          (o3_internal_boost && !is_small_mcu &&
           eff_insts <= INLINE_TINY_MAX_INSTS && eff_blocks <= 4u &&
           info->rpo_len <= 8u && info->total_inst_cost <= 24u)));
    bool fast_path_o3_export =
        (o3_wide && !is_tight_regs && !is_small_mcu &&
         callee->linkage == PIR_LINK_EXPORT && !callee->is_weak_extern &&
         info->has_fast_ret_no_alloc && !info->has_backedge &&
         !in_guard_arm &&
         info->inst_cost <= 56u && eff_blocks <= 12u &&
         info->rpo_len <= 24u && info->total_inst_cost <= 96u &&
         info->call_count <= 2u && info->alloca_bytes <= 64u &&
         total_calls_to_callee <= 32u);
    /* Small/medium multi-callsite helpers at -O3 on wide-reg targets whose every call lies
     * on a cold/non-dominating slow path (proven call-free fast path from entry to return):
     * discount the non-leaf `has_call` penalty while enforcing strict size and fanout caps. */
    bool cold_call_fast_path_o3 =
        (o3_wide && !is_tight_regs && !is_small_mcu &&
         !callee->is_weak_extern &&
         info->has_call_free_fast_path &&
         !in_guard_arm &&
         info->inst_cost <= 96u && eff_blocks <= 16u &&
         info->rpo_len <= 48u && info->total_inst_cost <= 160u &&
         info->call_count <= 2u && info->alloca_bytes <= 64u &&
         info->backedge_count <= 2u &&
         total_calls_to_callee <=
             (in_loop ? (info->inst_cost <= 64u ? 128u : 64u)
                      : (info->inst_cost <= 64u ? 64u : 32u)));
    /* Small leaf helpers with a cold-only longjmp exit (e.g. OOM error jump) called outside
     * any loop from a small/medium caller at -O3: allow inlining while keeping the strict
     * `in_loop` rejection for `has_longjmp` callees intact. */
    bool small_cold_longjmp_nonloop_o3 =
        (o3_internal_boost && !is_small_mcu &&
         info->has_longjmp && info->has_cold_longjmp_only &&
         !in_loop && !info->has_call && !info->has_alloc_call &&
         info->inst_cost <= 64u && info->total_inst_cost <= 128u &&
         eff_blocks <= 16u && info->rpo_len <= 32u &&
         info->alloca_bytes <= 64u &&
         caller_insts <= 256u && total_calls_to_callee <= 8u);
    /* Single-callsite internal zero-growth inlining at -O3 on wide-register targets
     * (`alloc_gpr >= 16`): total binary size growth is zero or negative once DCE removes the
     * sole out-of-line copy, so allow loop-driver callers and callees with heap alloc calls
     * within strict combined caller+callee size caps. */
    bool o3_single_zero_growth =
        (o3_internal_boost && single_internal_dead &&
         !is_small_mcu && !is_tight_regs &&
         !(in_loop && in_guard_arm) &&
         target != NULL && target->caps.alloc_gpr >= 16u &&
         info->alloca_bytes <= (in_loop ? 512u : 1024u) &&
         info->inst_cost <= 2048u && eff_blocks <= 400u &&
         info->total_inst_cost <= 4096u &&
         caller_insts + info->inst_cost <= 4096u &&
         caller_blocks + eff_blocks <= 640u);

    /* Avoid duplicating non-tiny heap-allocator helpers (>= 20 insts calling realloc/malloc/
     * calloc/free) or non-inline non-leaf slow-path helpers called >= 3 times exclusively
     * from single-arm guard diamonds inside a hot caller. Tiny wrappers (<= 16 insts) and
     * small loop-free fast-path guarded alloc/grow wrappers (<= 64 insts with a call-free
     * early return before the cold alloc call) still inline into hot callers. */
    bool fast_path_alloc_ok =
        (info->has_fast_ret_no_alloc && !info->has_backedge &&
         info->inst_cost <= 64u && eff_blocks <= 12u &&
         info->call_count <= 2u && info->alloca_bytes <= 64u &&
         !in_guard_arm && !is_small_mcu &&
         (in_loop || has_inline_attr || single_internal_dead || fast_path_o3_export));
    if (info->has_alloc_call && info->inst_cost >= 20u &&
        !fast_path_alloc_ok && !cold_call_fast_path_o3 &&
        (!single_internal_dead || (in_loop && in_guard_arm))) {
        return false;
    }
    if (only_guard_arm_multi && !has_inline_attr && info->has_call && info->inst_cost >= 20u) {
        return false;
    }

    /* Loop-pressure guard: avoid merging a complex looping callee (containing non-trivial
     * calls, or a large multi-loop kernel) into an already large looping caller. Call
     * overhead is already amortized by the callee's own loop(s), whereas merging live
     * ranges across nested loops causes severe inner-loop register spilling.
     * Exempt zero-growth single-caller internal helpers called inside a loop with a caller
     * alloca pointer (unlocking SROA of caller stack state) within safe RA/size bounds. */
    bool zero_growth_loop_alloca =
        (single_internal_dead && in_loop && arg_info.alloca_ptr_args > 0u &&
         !is_small_mcu && !is_tight_regs && !in_guard_arm && !info->has_alloc_call &&
         info->alloca_bytes <= 256u &&
         eff_insts <= 400u && caller_insts + eff_insts <= 1500u);
    bool major_const_spec = (info->folded_switch || info->pruned_inst_pct >= 30u ||
                             arg_info.const_args >= 2u || arg_info.null_ptr_args >= 2u ||
                             arg_info.dead_out_alloca_args >= 1u);
    if (!has_always_inline && !major_const_spec && caller_loops >= 1u) {
        bool callee_loop_with_calls =
            (info->has_backedge && info->has_call &&
             (!has_inline_attr ? (eff_insts > 120u)
                               : (info->call_count >= 2u && eff_insts > 256u)));
        bool callee_heavy_multiloop =
            (!has_inline_attr && info->backedge_count >= 2u && eff_insts > 240u &&
             arg_info.alloca_ptr_args == 0u);
        bool o3_zero_growth_loop_exempt =
            (o3_single_zero_growth && (!in_loop || caller_loops <= 2u || caller_insts <= 1024u));
        bool o3_zero_growth_multi_exempt =
            (o3_single_zero_growth && !(in_loop && caller_loops >= 3u && caller_insts > 800u));
        if ((callee_loop_with_calls && !zero_growth_loop_alloca &&
             !o3_zero_growth_loop_exempt &&
             (caller_insts > 200u || (caller_loops >= 2u && caller_insts > 128u))) ||
            (callee_heavy_multiloop && !o3_zero_growth_multi_exempt &&
             caller_loops >= 2u && caller_insts > 200u)) {
            return false;
        }
    }

    /* 1. Single-caller non-address-taken internal functions: zero net module code growth
     * once dead internal functions are pruned. */
    if (single_internal_dead) {
        /* On 64-bit wide-register targets and non-tight-reg 32-bit targets (e.g. RV32,
         * Cortex-M4F/Thumb2), absorbing a single-caller non-cold static helper has zero
         * net module code growth; allow parser/dispatcher drivers at -O2/-O3 while still
         * respecting the loop-with-calls guard above and bounding combined size on 32-bit. */
        bool wide_regs     = inline_target_is_wide_regs(target);
        bool wide64_target = (wide_regs && !is_tight_regs && !is_small_mcu &&
                              target != NULL && target->ptr_bytes >= 8u);
        bool ok32_target   = (!is_tight_regs && !is_small_mcu &&
                              target != NULL && target->ptr_bytes == 4u &&
                              target->caps.alloc_gpr >= 10u);
        bool parser_zero_growth =
            (!in_guard_arm && !info->has_alloc_call &&
             info->alloca_bytes <= 256u &&
             !(caller_loops >= 2u && caller_insts > 400u && info->call_count >= 6u) &&
             ((wide64_target &&
               caller_insts + eff_insts <= 4000u &&
               caller_blocks + eff_blocks <= 512u) ||
              (ok32_target &&
               ((target->caps.alloc_gpr >= 12u &&
                 caller_insts + eff_insts <= 2400u &&
                 caller_blocks + eff_blocks <= 320u) ||
                (caller_insts + eff_insts <= 1600u &&
                 caller_blocks + eff_blocks <= 224u &&
                 (arg_info.alloca_ptr_args > 0u || !info->has_call || eff_insts <= 640u))))));
        /* Do not blindly absorb large call-heavy non-inline helpers into an already large
         * caller: doing so doubles frame size and register spills without removing call
         * overhead (since the callee itself makes >= 6 hot subcalls). */
        if (!has_inline_attr && !parser_zero_growth && !zero_growth_loop_alloca &&
            !o3_single_zero_growth &&
            caller_insts > 256u && info->call_count >= 6u && info->inst_cost > 120u) {
            return false;
        }
        uint32_t max_insts, max_blocks;
        bool reg_ok = (!target || target->caps.alloc_gpr >= 16u);
        bool large_loop_kernel_in_loop =
            (in_loop && (info->has_backedge || eff_blocks > 128u) &&
             (eff_insts > 512u || eff_blocks > 64u));
        bool small_caller_zero_growth =
            ((wide64_target || ok32_target) &&
             !in_guard_arm && !info->has_alloc_call &&
             ((caller_blocks <= 16u &&
               ((in_loop && caller_insts <= 200u) || caller_insts <= 96u)) ||
              (parser_zero_growth &&
               (!large_loop_kernel_in_loop ||
                (caller_loops <= 1u && caller_insts <= 600u) ||
                (ok32_target && !info->has_call &&
                 (arg_info.alloca_ptr_args > 0u || caller_insts <= 320u))))));
        if (is_small_mcu) {
            max_insts  = has_spec_arg ? INLINE_MAX_INSTS_SINGLE_CONST : INLINE_MAX_INSTS_SINGLE_CALL;
            max_blocks = has_spec_arg ? INLINE_MAX_BLOCKS_SINGLE_CONST : INLINE_MAX_BLOCKS_SINGLE_CALL;
        } else if (wide_regs && has_inline_attr) {
            max_insts  = INLINE_MAX_INSTS_SINGLE_O3_INL;
            max_blocks = INLINE_MAX_BLOCKS_SINGLE_O3_INL;
        } else if (has_inline_attr) {
            max_insts  = (o3_internal_boost || !is_tight_regs) ? 1200u : 640u;
            max_blocks = (o3_internal_boost || !is_tight_regs) ? 192u  : 96u;
        } else if (small_caller_zero_growth) {
            /* On wide-register 64-bit targets (and non-tight-reg 32-bit targets), absorbing
             * a single-caller static helper into a small driver/wrapper has zero net code
             * growth and no register-pressure clash with a large outer caller, eliminating
             * per-token/per-iteration frames. */
            if (wide64_target) {
                max_insts  = 2800u;
                max_blocks = 400u;
            } else if (target != NULL && target->caps.alloc_gpr >= 12u) {
                max_insts  = 1600u;
                max_blocks = 256u;
            } else {
                max_insts  = 1200u;
                max_blocks = 192u;
            }
        } else if (o3_single_zero_growth) {
            max_insts  = 2048u;
            max_blocks = 400u;
        } else if (o3_wide || o3_internal_boost || wide64_target || ok32_target) {
            if (large_loop_kernel_in_loop) {
                max_insts  = reg_ok ? 640u : 480u;
                max_blocks = reg_ok ? 128u : 96u;
            } else if (reg_ok && (has_spec_arg || in_loop)) {
                max_insts  = 1024u;
                max_blocks = 224u;
            } else if (has_spec_arg) {
                max_insts  = 896u;
                max_blocks = 224u;
            } else {
                max_insts  = reg_ok ? 640u : 480u;
                max_blocks = reg_ok ? 128u : 96u;
            }
        } else {
            if (large_loop_kernel_in_loop) {
                max_insts  = INLINE_MAX_INSTS_SINGLE_CALL;
                max_blocks = INLINE_MAX_BLOCKS_SINGLE_CALL;
            } else if (has_spec_arg) {
                max_insts  = INLINE_MAX_INSTS_SINGLE_CONST;
                max_blocks = INLINE_MAX_BLOCKS_SINGLE_CONST;
            } else if (in_loop && reg_ok) {
                max_insts  = 768u;
                max_blocks = 160u;
            } else {
                max_insts  = INLINE_MAX_INSTS_SINGLE_CALL;
                max_blocks = INLINE_MAX_BLOCKS_SINGLE_CALL;
            }
        }
        return eff_blocks <= max_blocks && eff_insts <= max_insts &&
               info->rpo_len <= max_blocks * 4u + 16u &&
               info->total_inst_cost <= max_insts * 4u + 64u;
    }

    /* 2. Explicit `inline` / `always_inline` internal helpers: honor programmer hint
     * cleanly at -O2/-O3 while bounding duplication when called at many sites. */
    if (has_inline_attr && callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken && !is_small_mcu) {
        if (o3_wide && const_arg_cnt >= 2u) {
            bool dup_ok = !(eff_insts > 800u && total_calls_to_callee > 8u) &&
                          !(eff_insts > 500u &&
                            (uint64_t)total_calls_to_callee * (uint64_t)eff_insts > 8000u);
            if (dup_ok &&
                ((total_calls_to_callee <= 32u &&
                  eff_blocks <= INLINE_MAX_BLOCKS_CONST_SPEC &&
                  eff_insts <= INLINE_MAX_INSTS_CONST_SPEC &&
                  info->rpo_len <= INLINE_MAX_BLOCKS_CONST_SPEC * 4u) ||
                 (total_calls_to_callee <= 48u &&
                  (info->folded_switch || info->pruned_inst_pct >= 20u || const_arg_cnt >= 3u) &&
                  eff_blocks <= INLINE_MAX_BLOCKS_CONST_SPEC_HI &&
                  eff_insts <= INLINE_MAX_INSTS_CONST_SPEC_HI &&
                  info->rpo_len <= INLINE_MAX_BLOCKS_CONST_SPEC_HI * 4u))) {
                return true;
            }
        }
        if (o3_wide && total_calls_to_callee <= 6u && (in_loop || const_arg_cnt >= 2u)) {
            if (eff_blocks > 480u || eff_insts > 3600u) return false;
            if (info->has_call && !in_loop && const_arg_cnt < 2u && info->call_count > 8u) {
                return false;
            }
            return true;
        }
        if (o3_wide && total_calls_to_callee <= 12u) {
            if (eff_blocks > 192u || eff_insts > 1200u) return false;
            if (info->has_call && !in_loop && eff_insts > 800u) return false;
            return true;
        }
        if (total_calls_to_callee > 12u) {
            bool straight_leaf_const = (!info->has_call && eff_blocks <= 2u &&
                                        has_const_arg && total_calls_to_callee <= 24u);
            uint32_t lim = (in_loop || straight_leaf_const || info->folded_switch)
                           ? (o3_internal_boost ? 256u : 192u)
                           : (o3_internal_boost ? 128u : 96u);
            if (eff_blocks > 32u || eff_insts > lim) return false;
            if (info->has_call && eff_insts > (in_loop ? 128u : 64u)) return false;
            return true;
        }
        /* -O2 or narrow 32-bit target, <= 12 call sites */
        /* Never prematurely duplicate a call-heavy wrapper (e.g. 8-12 unrolled subcalls
         * to a helper not yet simplified/inlined) across multiple callers: let the next
         * post-GVN inline round absorb its callees into one shared copy instead. */
        if (!o3_wide && total_calls_to_callee >= 2u && info->call_count >= 6u) {
            return false;
        }
        uint32_t max_b = (in_loop && total_calls_to_callee <= 6u) ? 64u : INLINE_MAX_BLOCKS_SINGLE_CALL;
        uint32_t max_i = (in_loop && total_calls_to_callee <= 6u) ? 480u : INLINE_MAX_INSTS_SINGLE_CALL;
        if (eff_blocks > max_b || eff_insts > max_i) return false;
        if (info->rpo_len > max_b * 4u + 16u || info->total_inst_cost > max_i * 4u + 64u) return false;
        if (info->has_call && eff_insts > (in_loop ? 192u : 96u)) return false;
        return true;
    }

    /* 3. Single intra-module call site of a non-weak exported helper at -O3 (e.g. Fortran
     * subroutines/functions) or address-taken single-caller internal helper. */
    bool allow_o3_single_export = (o3_internal_boost &&
                                   callee->linkage == PIR_LINK_EXPORT &&
                                   !callee->is_weak_extern &&
                                   total_calls_to_callee == 1u &&
                                   !is_addr_taken &&
                                   target && target->caps.alloc_gpr >= 10u &&
                                   (in_loop || !info->has_call || has_spec_arg));
    if (allow_o3_single_export) {
        uint32_t mb = in_loop ? 32u : 24u;
        uint32_t mi = in_loop ? 180u : 140u;
        return eff_blocks <= mb && eff_insts <= mi &&
               info->rpo_len <= mb * 4u + 16u && info->total_inst_cost <= mi * 4u + 64u;
    }

    /* 4. Multi-caller specialization of internal helpers passed >= 2 NULL pointers, >= 3
     * constant arguments, or a constant folding a switch at -O3: restricted to low call
     * counts and low subcall counts, or modestly higher call counts when hot/heavily pruned
     * with small surviving cost so heavy orchestrators do not explode module .text. */
    bool has_const_spec_args = (arg_info.null_ptr_args >= 2u ||
                                (arg_info.null_ptr_args >= 1u && const_arg_cnt >= 2u) ||
                                const_arg_cnt >= 3u);
    bool high_pruning_spec = (info->folded_switch || info->pruned_inst_pct >= 40u ||
                              (arg_info.null_ptr_args >= 2u && info->has_param_null_check));
    bool allow_o3_const_spec_int =
        (o3_wide && !is_tight_regs && !is_small_mcu &&
         callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken &&
         info->call_count <= 3u &&
         ((total_calls_to_callee <= (info->has_call ? 4u : 6u) && has_const_spec_args) ||
          (total_calls_to_callee <= (info->has_call ? 8u : 12u) &&
           has_const_spec_args && (in_loop || high_pruning_spec) &&
           eff_blocks <= 36u && eff_insts <= (info->has_call ? 128u : 220u)) ||
          (info->folded_switch &&
           total_calls_to_callee <= (info->has_call ? 6u : 12u))));
    if (allow_o3_const_spec_int) {
        if (eff_blocks > 48u || eff_insts > 320u) return false;
        if (info->rpo_len > 48u * 4u + 16u || info->total_inst_cost > 320u * 4u + 64u) return false;
        if (info->has_call && eff_insts > 200u) return false;
        return true;
    }

    /* 5. General & multi-caller helpers: scale budget by loop hotness, total call count,
     * and callee subcall count to avoid code-size bloat on large C libraries. */
    bool allow_o3_internal = (o3_internal_boost &&
                              callee->linkage == PIR_LINK_INTERNAL &&
                              !is_addr_taken &&
                              target && target->caps.alloc_gpr >= 10u);
    bool prefer_inline = single_internal || has_inline_attr;
    bool many_calls = (!prefer_inline && total_calls_to_callee >= 8u);

    uint32_t max_blocks;
    uint32_t max_insts;
    if (prefer_inline) {
        max_blocks = INLINE_MAX_BLOCKS_SINGLE_CALL;
        max_insts  = INLINE_MAX_INSTS_SINGLE_CALL;
    } else if (small_cold_longjmp_nonloop_o3) {
        max_blocks = 16u;
        max_insts  = 64u;
    } else if (in_loop) {
        if (allow_o3_internal || (o3_wide && info->folded_small_mem)) {
            max_blocks = 24u;
            max_insts  = 128u;
        } else if (cold_call_fast_path_o3) {
            max_blocks = 16u;
            max_insts  = 96u;
        } else {
            max_blocks = 16u;
            max_insts  = is_small_mcu ? INLINE_MAX_INSTS_GENERAL : 80u;
        }
    } else if (many_calls) {
        if (cold_call_fast_path_o3) {
            max_blocks = 16u;
            max_insts  = 96u;
        } else if (fast_path_o3_export) {
            max_blocks = 12u;
            max_insts  = 56u;
        } else if (!info->has_call && !is_small_mcu) {
            max_blocks = 12u;
            max_insts  = o3_internal_boost ? 64u : 56u;
        } else {
            max_blocks = 6u;
            max_insts  = 32u;
        }
    } else if (cold_call_fast_path_o3) {
        max_blocks = 16u;
        max_insts  = 96u;
    } else if (allow_o3_internal) {
        max_blocks = 16u;
        max_insts  = !info->has_call ? 96u : 72u;
    } else {
        max_blocks = 12u;
        max_insts  = is_small_mcu ? 48u : (!info->has_call ? 64u : (fast_path_o3_export ? 56u : 48u));
    }

    if (eff_blocks > max_blocks || eff_insts > max_insts) return false;
    if (info->rpo_len > max_blocks * 4u + 16u || info->total_inst_cost > max_insts * 4u + 64u) {
        return false;
    }

    if (!single_internal && info->has_call && !cold_call_fast_path_o3) {
        uint32_t max_nonleaf;
        if (has_inline_attr) {
            max_nonleaf = o3_internal_boost ? 160u : 96u;
        } else if (in_loop) {
            /* Inside a loop, allow small helpers and constant-dispatched VM opcode helpers
             * while rejecting heavy multi-call orchestrators. */
            if (o3_wide && info->folded_small_mem && info->call_count <= 4u) {
                max_nonleaf = 112u;
            } else if (o3_wide && has_const_arg && callee->linkage == PIR_LINK_INTERNAL &&
                !is_addr_taken && total_calls_to_callee <= 24u && info->call_count <= 12u) {
                max_nonleaf = 112u;
            } else if (info->call_count <= 3u) {
                bool small_hot_helper = (o3_wide && !is_tight_regs && !is_small_mcu &&
                                         callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken &&
                                         total_calls_to_callee <= 8u &&
                                         eff_blocks <= 16u && info->backedge_count <= 1u &&
                                         info->calls_only_small_helpers);
                if (small_hot_helper) {
                    max_nonleaf = 120u;
                } else {
                    max_nonleaf = (!is_small_mcu && arg_info.alloca_ptr_args >= 1u)
                                  ? (o3_internal_boost ? 112u : 72u)
                                  : (o3_internal_boost ? 80u : 48u);
                }
            } else {
                max_nonleaf = 24u;
            }
        } else if (fast_path_o3_export) {
            max_nonleaf = 56u;
        } else if (callee->linkage == PIR_LINK_EXPORT && !has_const_arg &&
                   arg_info.dead_out_alloca_args == 0u) {
            /* Do not duplicate cold non-leaf exported API wrappers outside loops without
             * constant/dead-out specialization: the callee must remain out-of-line anyway,
             * and inlining small exported dispatchers before their internal callees expand
             * causes catastrophic transitive code duplication. Allow tiny wrappers and
             * fast-path guarded helpers handled above. */
            if (tiny_export_wrapper) {
                max_nonleaf = INLINE_TINY_MAX_INSTS;
            } else {
                return false;
            }
        } else if (many_calls) {
            max_nonleaf = tiny_export_wrapper ? INLINE_TINY_MAX_INSTS
                                              : ((info->call_count <= 1u) ? 16u : 10u);
        } else if (info->call_count <= 3u) {
            bool low_fanout_o3_int = (o3_internal_boost && !is_small_mcu &&
                                      callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken &&
                                      total_calls_to_callee <= 4u && info->call_count <= 2u);
            max_nonleaf = (!is_small_mcu && arg_info.alloca_ptr_args >= 1u)
                          ? (o3_internal_boost ? 96u : 64u)
                          : (low_fanout_o3_int ? 56u : (o3_internal_boost ? 40u : 24u));
        } else {
            max_nonleaf = 12u;
        }
        if (eff_insts > max_nonleaf) return false;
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
    if (call_ins->op == PIR_OP_TAILCALL) {
        if (callee->cabi_ret.kind != PIR_CABI_RET_NONE) return false;
        uint32_t caller_rc = pir_fn_ret_count(caller);
        if (caller_rc != crc) return false;
        for (uint32_t r = 0u; r < crc; ++r) {
            if (!pir_type_eq(pir_fn_ret_type(caller, r), pir_fn_ret_type(callee, r))) {
                return false;
            }
        }
    } else {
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
    bool is_tailcall   = (caller->insts.data[call_iid].op == PIR_OP_TAILCALL);
    uint32_t ret_cnt   = is_tailcall ? pir_fn_ret_count(caller)
                                     : pir_inst_result_count(&caller->insts.data[call_iid]);
    PirValueId *ret_vids = (!is_tailcall && ret_cnt > 0u)
                           ? (PirValueId *)malloc(ret_cnt * sizeof(PirValueId)) : NULL;
    if (!is_tailcall && ret_cnt > 0u && !ret_vids) abort();
    if (!is_tailcall) {
        for (uint32_t r = 0u; r < ret_cnt; ++r) {
            ret_vids[r] = pir_inst_result(&caller->insts.data[call_iid], r);
        }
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

    /* 2. Create continuation block and split caller_bid right after call_pos (for non-tailcall). */
    PirBlockId cont_bid = PIR_INVALID_ID;
    if (!is_tailcall) {
        cont_bid = pir_fn_new_block(mod, caller, "inl_c", call_line);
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
        PIR_VEC_FREE(&kept_allocas);
    } else {
        caller->blocks.data[caller_bid].insts.len = call_pos;
    }
    for (uint32_t j = 0u; j < arg_consts.len; ++j) {
        PIR_VEC_PUSH(&caller->blocks.data[caller_bid].insts, arg_consts.data[j]);
    }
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
                if (is_tailcall) {
                    uint32_t rloc = (loc_map && ci->loc_idx > 0u && ci->loc_idx < callee_nlocs)
                                    ? loc_map[ci->loc_idx] : call_loc;
                    PirInst ret = pir_make_inst(PIR_OP_RET,
                                                ret_cnt > 0u ? caller->ret_type
                                                             : pir_type_scalar(PIR_SCALAR_VOID),
                                                call_line, rloc);
                    if (ret_cnt > 0u && ci->operand_count == ret_cnt) {
                        ret.operand_count = ret_cnt;
                        ret.operands      = pir_alloc_ops(mod, ret_cnt);
                        for (uint32_t r = 0u; r < ret_cnt; ++r) {
                            ret.operands[r] = remap_operand(ci->operands[r], val_map, callee_nvals);
                        }
                    }
                    pir_fn_append_inst(caller, &caller->blocks.data[nb].insts, ret);
                    continue;
                }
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

            if (ci->op == PIR_OP_TAILCALL || ci->op == PIR_OP_TAILCALL_INDIRECT) {
                PirInst ni = pir_clone_inst_remapped(mod, caller, nb, ci,
                                                     val_map, callee_nvals,
                                                     blk_map, callee_nblks, NULL);
                ni.op = (ci->op == PIR_OP_TAILCALL) ? PIR_OP_CALL : PIR_OP_CALL_INDIRECT;
                ni.ty = (ret_cnt > 0u) ? pir_fn_ret_type(callee, 0u)
                                       : pir_type_scalar(PIR_SCALAR_VOID);
                if (loc_map && ci->loc_idx > 0u && ci->loc_idx < callee_nlocs) {
                    ni.loc_idx = loc_map[ci->loc_idx];
                } else {
                    ni.loc_idx = call_loc;
                }
                ni.src_line = call_line;
                PirInstId new_iid = caller->insts.len;
                for (uint32_t r = 0u; r < ret_cnt; ++r) {
                    ni.results[r] = pir_fn_new_val(mod, caller, "iv",
                                                   pir_fn_ret_type(callee, r),
                                                   nb, new_iid, r);
                }
                PIR_VEC_PUSH(&caller->insts, ni);
                PIR_VEC_PUSH(&caller->blocks.data[nb].insts, new_iid);

                if (is_tailcall) {
                    PirInst ret = pir_make_inst(PIR_OP_RET,
                                                ret_cnt > 0u ? caller->ret_type
                                                             : pir_type_scalar(PIR_SCALAR_VOID),
                                                call_line, call_loc);
                    if (ret_cnt > 0u) {
                        ret.operand_count = ret_cnt;
                        ret.operands      = pir_alloc_ops(mod, ret_cnt);
                        for (uint32_t r = 0u; r < ret_cnt; ++r) {
                            ret.operands[r] = pir_op_val(ni.results[r],
                                                         pir_fn_ret_type(callee, r));
                        }
                    }
                    pir_fn_append_inst(caller, &caller->blocks.data[nb].insts, ret);
                } else {
                    PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                                call_line, call_loc);
                    jmp.targets[0].target = cont_bid;
                    if (ret_cnt > 0u) {
                        jmp.targets[0].args = pir_alloc_ops(mod, ret_cnt);
                        for (uint32_t r = 0u; r < ret_cnt; ++r) {
                            jmp.targets[0].args[r] = pir_op_val(ni.results[r],
                                                                pir_fn_ret_type(callee, r));
                        }
                        jmp.targets[0].arg_count = ret_cnt;
                    }
                    PirInstId jiid = caller->insts.len;
                    PIR_VEC_PUSH(&caller->insts, jmp);
                    PIR_VEC_PUSH(&caller->blocks.data[nb].insts, jiid);
                }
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
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                ins->operand_count >= 1u &&
                pir_mod_find_func(mod, &ins->operands[0]) == target_fi) {
                return true;
            }
        }
    }
    return false;
}

static uint32_t fn_live_inst_count(const PirFunction *fn) {
    uint32_t n = 0u;
    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
        n += fn->blocks.data[bi].insts.len;
    }
    return n;
}

/* Build bottom-up (post-order DFS) call-graph ordering so leaf helpers inline
 * into their callers before those callers are evaluated as callees. */
static uint32_t build_bottom_up_order(const PirModule *mod, const bool *is_noreturn,
                                      uint32_t *order) {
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
                if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                    ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs && cid != fi && mod->funcs.data[cid].is_defined &&
                        !(is_noreturn != NULL && is_noreturn[cid])) {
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
                if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                    ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs && cid != fi && mod->funcs.data[cid].is_defined &&
                        !(is_noreturn != NULL && is_noreturn[cid])) {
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
                                const bool *is_noreturn,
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
        analyze_callee_inline_info(mod, &snap, &scfg, target, memcpy_cid, is_noreturn, NULL, &sinfo);
        CallArgSpecInfo no_args = {0u, 0u, 0u, 0u};
        bool ok = check_callee_inline_limits(&snap, &sinfo, target, 2u, true, no_args,
                                             false, true, false, false, false, false,
                                             snap.insts.len, snap.blocks.len,
                                             sinfo.backedge_count);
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
                        inline_call_site_ok_unwind(mod, sins) &&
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
                if (ins->op != PIR_OP_CALL || ins->operand_count < 1u ||
                    !inline_call_site_ok_unwind(mod, ins)) {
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

/* Compute strongly connected components (Tarjan's algorithm, iterative) of the
 * module's direct call graph so both self-recursion and mutual-recursion cycles
 * (e.g. A -> B -> A) are detected deterministically in O(V + E). */
static void compute_call_graph_sccs(const PirModule *mod, const bool *is_noreturn,
                                    uint32_t *scc_id_out, bool *in_cycle_out) {
    uint32_t nfuncs = mod->funcs.len;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        scc_id_out[fi]   = fi;
        in_cycle_out[fi] = false;
    }
    if (nfuncs == 0u) return;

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
                if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL ||
                     ins->op == PIR_OP_INVOKE) && ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs && mod->funcs.data[cid].is_defined &&
                        !(is_noreturn != NULL && is_noreturn[cid])) {
                        if (cid == fi) {
                            in_cycle_out[fi] = true;
                        } else {
                            deg[fi]++;
                            total_edges++;
                        }
                    }
                }
            }
        }
    }

    uint32_t *off   = (uint32_t *)malloc(((size_t)nfuncs + 1u) * sizeof(uint32_t));
    uint32_t *cur   = (uint32_t *)malloc(((size_t)nfuncs + 1u) * sizeof(uint32_t));
    uint32_t *edges = (uint32_t *)malloc(((size_t)total_edges + 1u) * sizeof(uint32_t));
    uint32_t *disc  = (uint32_t *)malloc((size_t)nfuncs * sizeof(uint32_t));
    uint32_t *low   = (uint32_t *)malloc((size_t)nfuncs * sizeof(uint32_t));
    uint32_t *tstack = (uint32_t *)malloc((size_t)nfuncs * sizeof(uint32_t));
    bool     *on_stk = (bool *)calloc(nfuncs, sizeof(bool));
    uint32_t *dfs_u = (uint32_t *)malloc((size_t)nfuncs * sizeof(uint32_t));
    uint32_t *dfs_e = (uint32_t *)malloc((size_t)nfuncs * sizeof(uint32_t));
    if (!off || !cur || !edges || !disc || !low || !tstack || !on_stk || !dfs_u || !dfs_e) {
        abort();
    }

    uint32_t acc = 0u;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        off[fi]  = acc;
        cur[fi]  = acc;
        acc     += deg[fi];
        disc[fi] = PIR_INVALID_ID;
        low[fi]  = PIR_INVALID_ID;
    }
    off[nfuncs] = acc;

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL ||
                     ins->op == PIR_OP_INVOKE) && ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs && cid != fi && mod->funcs.data[cid].is_defined &&
                        !(is_noreturn != NULL && is_noreturn[cid])) {
                        edges[cur[fi]++] = cid;
                    }
                }
            }
        }
    }

    uint32_t timer = 0u;
    uint32_t tsp   = 0u;
    uint32_t next_scc = 0u;
    for (uint32_t root = 0u; root < nfuncs; ++root) {
        if (disc[root] != PIR_INVALID_ID || !mod->funcs.data[root].is_defined) continue;
        uint32_t dsp = 0u;
        disc[root] = low[root] = timer++;
        tstack[tsp++] = root;
        on_stk[root]  = true;
        dfs_u[dsp]    = root;
        dfs_e[dsp]    = off[root];
        dsp++;

        while (dsp > 0u) {
            uint32_t u = dfs_u[dsp - 1u];
            uint32_t e = dfs_e[dsp - 1u];
            if (e < off[u + 1u]) {
                dfs_e[dsp - 1u] = e + 1u;
                uint32_t v = edges[e];
                if (disc[v] == PIR_INVALID_ID) {
                    disc[v] = low[v] = timer++;
                    tstack[tsp++] = v;
                    on_stk[v]     = true;
                    dfs_u[dsp]    = v;
                    dfs_e[dsp]    = off[v];
                    dsp++;
                } else if (on_stk[v] && disc[v] < low[u]) {
                    low[u] = disc[v];
                }
            } else {
                dsp--;
                if (dsp > 0u) {
                    uint32_t p = dfs_u[dsp - 1u];
                    if (low[u] < low[p]) low[p] = low[u];
                }
                if (low[u] == disc[u]) {
                    uint32_t sid = next_scc++;
                    uint32_t cnt = 0u;
                    uint32_t start_tsp = tsp;
                    for (;;) {
                        uint32_t w = tstack[--tsp];
                        on_stk[w] = false;
                        scc_id_out[w] = sid;
                        cnt++;
                        if (w == u) break;
                    }
                    if (cnt > 1u) {
                        for (uint32_t k = tsp; k < start_tsp; ++k) {
                            in_cycle_out[tstack[k]] = true;
                        }
                    }
                }
            }
        }
    }

    free(dfs_e);
    free(dfs_u);
    free(on_stk);
    free(tstack);
    free(low);
    free(disc);
    free(edges);
    free(cur);
    free(off);
    free(deg);
}

#define INLINE_MAX_ANCESTORS 8u

typedef struct {
    uint8_t  flags;
    uint8_t  anc_len;
    uint32_t anc_scc[INLINE_MAX_ANCESTORS];
} InlineBlkMeta;

static bool inline_meta_has_scc(const InlineBlkMeta *m, uint32_t sid) {
    for (uint8_t k = 0u; k < m->anc_len; ++k) {
        if (m->anc_scc[k] == sid) return true;
    }
    return false;
}

/* Mark all functions reachable from external roots (non-internal or address-taken)
 * via direct calls so dead internal functions left over from prior inline rounds do
 * not inflate call_counts or waste compile time. */
static bool *compute_live_funcs(const PirModule *mod, const bool *is_addr_taken) {
    uint32_t nfuncs = mod->funcs.len;
    bool     *live  = (bool *)calloc(nfuncs > 0u ? nfuncs : 1u, sizeof(bool));
    uint32_t *queue = (uint32_t *)malloc((nfuncs > 0u ? nfuncs : 1u) * sizeof(uint32_t));
    if (!live || !queue) abort();

    uint32_t qh = 0u, qt = 0u;
    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        if (fn->linkage != PIR_LINK_INTERNAL || is_addr_taken[fi]) {
            live[fi] = true;
            queue[qt++] = fi;
        }
    }
    while (qh < qt) {
        uint32_t u = queue[qh++];
        const PirFunction *fn = &mod->funcs.data[u];
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL ||
                     ins->op == PIR_OP_INVOKE) && ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < nfuncs && !live[cid] && mod->funcs.data[cid].is_defined) {
                        live[cid] = true;
                        queue[qt++] = cid;
                    }
                }
            }
        }
    }
    free(queue);
    return live;
}

bool pir_opt_inline_ex(PirModule *mod, const PirTargetSpec *target, bool o3) {
    if (mod->funcs.len == 0u) return false;
    PirFuncId memcpy_cid = inline_find_or_declare_memcpy(mod, target);
    uint32_t next_inl_loc_id = seed_next_inl_loc_id(mod);
    uint32_t nfuncs = mod->funcs.len;
    bool changed = false;

    /* Count direct calls, const-spec template call sites, recursion cycles, and addr-taken fns. */
    uint32_t *call_counts         = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
    uint32_t *const_spec_calls    = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
    uint32_t *const_spec_max_args = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
    bool     *is_self_rec         = (bool *)calloc(nfuncs, sizeof(bool));
    uint32_t *scc_id              = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
    bool     *in_scc_cycle        = (bool *)calloc(nfuncs, sizeof(bool));
    bool     *is_addr_taken       = build_addr_taken_map(mod);
    bool     *is_live             = compute_live_funcs(mod, is_addr_taken);
    bool     *is_noreturn         = compute_noreturn_funcs(mod);
    bool     *is_longjmp_nr       = compute_longjmp_noreturn_funcs(mod, is_noreturn);
    bool     *inlined_mut         = (bool *)calloc(nfuncs, sizeof(bool));
    uint32_t *order               = (uint32_t *)malloc(nfuncs * sizeof(uint32_t));
    CalleeInlineInfo *cinfo       = (CalleeInlineInfo *)calloc(nfuncs, sizeof(CalleeInlineInfo));
    if (!call_counts || !const_spec_calls || !const_spec_max_args || !is_self_rec || !scc_id ||
        !in_scc_cycle || !is_addr_taken || !is_live || !is_noreturn || !is_longjmp_nr ||
        !inlined_mut || !order || !cinfo) {
        abort();
    }
    compute_call_graph_sccs(mod, is_noreturn, scc_id, in_scc_cycle);

    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool is_small_mcu_target = (target != NULL && target->caps.max_int_bits > 0u &&
                                target->caps.max_int_bits <= 16u);
    bool o3_wide_target = (o3 && inline_target_is_wide_regs(target));

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || !is_live[fi]) continue;
        uint32_t fn_live_insts = fn_live_inst_count(fn);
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
                        if (cid == fi) {
                            is_self_rec[fi] = true;
                        } else if (o3_wide_target &&
                                   (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                                   ins->sig_id == PIR_INVALID_ID &&
                                   inline_call_site_ok_unwind(mod, ins) &&
                                   mod->funcs.data[cid].is_defined &&
                                   ins->operand_count == 1u + mod->funcs.data[cid].param_count &&
                                   fn_live_insts < INLINE_MAX_CALLER_INSTS) {
                            CallArgSpecInfo ainfo = analyze_call_args(mod, fn, ins, ptr_bytes, NULL, 0u);
                            bool is_cs = (ainfo.const_args >= 2u ||
                                          ainfo.null_ptr_args >= 2u ||
                                          ((mod->funcs.data[cid].attrs &
                                            (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) != 0u &&
                                           ainfo.const_args >= 1u));
                            if (is_cs) {
                                const_spec_calls[cid]++;
                                if (ainfo.const_args > const_spec_max_args[cid]) {
                                    const_spec_max_args[cid] = ainfo.const_args;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    uint32_t order_len = build_bottom_up_order(mod, is_noreturn, order);
    uint8_t       *blk_flags      = NULL;
    uint32_t       blk_flags_cap  = 0u;
    InlineBlkMeta *blk_meta       = NULL;
    uint32_t       blk_meta_cap   = 0u;
    uint8_t       *dead_out_al    = NULL;
    uint32_t       dead_out_cap   = 0u;
    uint32_t      *caller_calls           = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
    uint32_t      *caller_non_guard_calls = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
    uint32_t      *caller_touched         = (uint32_t *)malloc(nfuncs * sizeof(uint32_t));
    if (!caller_calls || !caller_non_guard_calls || !caller_touched) abort();

    for (uint32_t oi = 0u; oi < order_len; ++oi) {
        uint32_t fi = order[oi];
        PirFunction *caller = &mod->funcs.data[fi];
        if (!caller->is_defined || !is_live[fi] || caller->blocks.len == 0u) continue;
        uint32_t caller_live_insts = fn_live_inst_count(caller);
        if (caller_live_insts >= INLINE_MAX_CALLER_TINY_HARD) continue;
        uint32_t caller_loops = 0u;
        if (!analyze_caller_blocks(mod, caller, is_noreturn, &blk_flags, &blk_flags_cap,
                                   &caller_loops)) {
            continue;
        }

        if (caller->blocks.len > blk_meta_cap) {
            uint32_t ncap = (blk_meta_cap > 0u) ? blk_meta_cap : 64u;
            while (ncap < caller->blocks.len) ncap *= 2u;
            InlineBlkMeta *nm = (InlineBlkMeta *)realloc(blk_meta, (size_t)ncap * sizeof(InlineBlkMeta));
            if (!nm) abort();
            blk_meta     = nm;
            blk_meta_cap = ncap;
        }
        uint32_t caller_touched_len = 0u;
        for (uint32_t bi = 0u; bi < caller->blocks.len; ++bi) {
            blk_meta[bi].flags   = blk_flags[bi];
            blk_meta[bi].anc_len = 0u;
            bool is_guard = ((blk_flags[bi] & INLINE_BLK_GUARD_ARM) != 0u);
            const PirBlock *cblk = &caller->blocks.data[bi];
            for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                const PirInst *cins = &caller->insts.data[cblk->insts.data[cj]];
                if ((cins->op == PIR_OP_CALL || cins->op == PIR_OP_TAILCALL) &&
                    cins->operand_count >= 1u &&
                    inline_call_site_ok_unwind(mod, cins)) {
                    uint32_t tcid = pir_mod_find_func(mod, &cins->operands[0]);
                    if (tcid < nfuncs) {
                        if (caller_calls[tcid] == 0u) {
                            caller_touched[caller_touched_len++] = tcid;
                        }
                        caller_calls[tcid]++;
                        if (!is_guard) caller_non_guard_calls[tcid]++;
                    }
                }
            }
        }

        /* Recognize a const-spec template or parameter-switch dispatcher before bottom-up
         * inlining bloats it past the inlining cap (so callers can inline & specialize it).
         * Only defer when call_counts[fi] is actually within the const-spec call cap so
         * high-fanout functions never deadlock on their own hot helpers. */
        uint32_t tmpl_max_insts  = 0u;
        uint32_t tmpl_max_blocks = 0u;
        bool caller_is_const_spec_tmpl = false;
        if (!in_scc_cycle[fi] &&
            caller->linkage == PIR_LINK_INTERNAL && !is_addr_taken[fi] &&
            (caller->attrs & PIR_FATTR_NOINLINE) == 0u &&
            call_counts[fi] > 0u) {
            bool caller_has_inl_attr = ((caller->attrs &
                                         (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) != 0u);
            uint32_t max_tmpl_calls  = caller_has_inl_attr ? 48u : 6u;
            if (o3_wide_target && const_spec_calls[fi] > 0u &&
                call_counts[fi] <= max_tmpl_calls) {
                bool high_fanout_inl = (caller_has_inl_attr && call_counts[fi] > 32u);
                if (!high_fanout_inl || const_spec_max_args[fi] >= 2u) {
                    tmpl_max_insts  = high_fanout_inl ? INLINE_MAX_INSTS_CONST_SPEC_HI
                                      : (caller_has_inl_attr ? INLINE_MAX_INSTS_CONST_SPEC
                                                             : INLINE_MAX_INSTS_SINGLE_CONST);
                    tmpl_max_blocks = high_fanout_inl ? INLINE_MAX_BLOCKS_CONST_SPEC_HI
                                      : (caller_has_inl_attr ? INLINE_MAX_BLOCKS_CONST_SPEC
                                                             : INLINE_MAX_BLOCKS_SINGLE_CONST);
                    if (caller->blocks.len <= tmpl_max_blocks * 2u &&
                        caller_live_insts <= tmpl_max_insts * 2u) {
                        if (!cinfo[fi].computed) {
                            analyze_callee_inline_info(mod, caller, NULL, target, memcpy_cid,
                                                       is_noreturn, is_longjmp_nr, &cinfo[fi]);
                        }
                        bool tmpl_dup_ok = !(cinfo[fi].inst_cost > 800u && call_counts[fi] > 8u) &&
                                           !(cinfo[fi].inst_cost > 500u &&
                                             (uint64_t)call_counts[fi] *
                                                 (uint64_t)cinfo[fi].inst_cost > 8000u);
                        if (cinfo[fi].structurally_ok && tmpl_dup_ok &&
                            cinfo[fi].hot_blocks <= tmpl_max_blocks &&
                            cinfo[fi].inst_cost <= tmpl_max_insts &&
                            (!high_fanout_inl ||
                             (cinfo[fi].rpo_len <= INLINE_MAX_BLOCKS_CONST_SPEC_HI * 4u &&
                              (const_spec_max_args[fi] >= 3u || cinfo[fi].has_param_branch)))) {
                            caller_is_const_spec_tmpl = true;
                        }
                    }
                }
            } else if (call_counts[fi] <= max_tmpl_calls &&
                       caller->blocks.len <= 256u && caller_live_insts <= 2048u) {
                if (!cinfo[fi].computed) {
                    analyze_callee_inline_info(mod, caller, NULL, target, memcpy_cid,
                                               is_noreturn, is_longjmp_nr, &cinfo[fi]);
                }
                if (cinfo[fi].structurally_ok && cinfo[fi].has_param_switch &&
                    cinfo[fi].hot_blocks <= INLINE_MAX_BLOCKS_SINGLE_CONST &&
                    cinfo[fi].inst_cost <= INLINE_MAX_INSTS_SINGLE_CONST) {
                    tmpl_max_insts  = INLINE_MAX_INSTS_SINGLE_CONST;
                    tmpl_max_blocks = INLINE_MAX_BLOCKS_SINGLE_CONST;
                    caller_is_const_spec_tmpl = true;
                }
            }
        }

        memset(inlined_mut, 0, nfuncs * sizeof(bool));
        bool dead_out_valid = false;
        uint32_t orig_caller_insts  = caller_live_insts;
        uint32_t orig_caller_blocks = caller->blocks.len;
        uint32_t disp_growth_cap    = (orig_caller_insts * 2u) / 3u;
        if (disp_growth_cap > INLINE_MAX_ADDED_DISPATCHER_O3) {
            disp_growth_cap = INLINE_MAX_ADDED_DISPATCHER_O3;
        }
        if (disp_growth_cap < 1200u) {
            disp_growth_cap = 1200u;
        }
        uint32_t added_insts = 0u;
        uint64_t added_alloca_bytes = 0u;
        for (uint32_t bi = 0u; bi < caller->blocks.len; ++bi) {
            if (caller_live_insts >= INLINE_MAX_CALLER_TINY_HARD) {
                break;
            }
            InlineBlkMeta cur_meta = (bi < blk_meta_cap) ? blk_meta[bi] : (InlineBlkMeta){0u, 0u, {0u}};
            bool in_loop = ((cur_meta.flags & INLINE_BLK_IN_LOOP) != 0u);
            bool in_cold = ((cur_meta.flags & INLINE_BLK_COLD) != 0u);
            bool in_cold_switch_arm = ((cur_meta.flags & INLINE_BLK_COLD_SWITCH_ARM) != 0u);
            bool in_guard_arm = ((cur_meta.flags & INLINE_BLK_GUARD_ARM) != 0u);

            for (uint32_t j = 0u; j < caller->blocks.data[bi].insts.len; ++j) {
                PirInstId iid = caller->blocks.data[bi].insts.data[j];
                const PirInst *ins = &caller->insts.data[iid];
                if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
                    ins->operand_count < 1u ||
                    !inline_call_site_ok_unwind(mod, ins)) continue;
                if (ins->op == PIR_OP_TAILCALL &&
                    j + 1u != caller->blocks.data[bi].insts.len) {
                    continue;
                }

                uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                if (cid == PIR_INVALID_ID || cid == fi || is_self_rec[cid] ||
                    is_noreturn[cid] || inlined_mut[cid]) {
                    continue;
                }
                if (cur_meta.anc_len >= INLINE_MAX_ANCESTORS ||
                    inline_meta_has_scc(&cur_meta, scc_id[cid])) {
                    continue;
                }

                const PirFunction *callee = &mod->funcs.data[cid];
                if (!cinfo[cid].computed) {
                    analyze_callee_inline_info(mod, callee, NULL, target, memcpy_cid,
                                               is_noreturn, is_longjmp_nr, &cinfo[cid]);
                }
                if (!cinfo[cid].structurally_ok) continue;
                if (!call_site_matches_callee(mod, caller, ins, callee, ptr_bytes)) continue;

                const CalleeInlineInfo *ci = &cinfo[cid];
                CallArgSpecInfo arg_info = analyze_call_args(mod, caller, ins, ptr_bytes, NULL, 0u);
                if (arg_info.alloca_ptr_args > 0u && !is_small_mcu_target) {
                    if (!dead_out_valid) {
                        compute_caller_dead_out_allocas(caller, &dead_out_al, &dead_out_cap);
                        dead_out_valid = true;
                    }
                    arg_info = analyze_call_args(mod, caller, ins, ptr_bytes,
                                                 dead_out_al, caller->insts.len);
                }
                CalleeInlineInfo pruned_ci;
                const CalleeInlineInfo *eval_ci = ci;
                if (arg_info.const_args > 0u && (ci->has_param_branch || ci->has_param_mem_size) &&
                    prune_callee_info_for_const_args(mod, caller, ins, callee, ci, target,
                                                     is_noreturn, is_longjmp_nr, &pruned_ci)) {
                    eval_ci = &pruned_ci;
                }

                /* Only inline explicit PIR_OP_TAILCALL when it cannot break O(1) tail-call
                 * cycles or inner tailcalls, and the callee is always_inline or a profitable
                 * internal specialization/inline/single-caller target. */
                if (ins->op == PIR_OP_TAILCALL) {
                    if (in_scc_cycle[cid] || eval_ci->has_tailcall) continue;
                    bool tc_profitable =
                        ((callee->attrs & PIR_FATTR_ALWAYS_INLINE) != 0u) ||
                        (callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken[cid] &&
                         ((callee->attrs & PIR_FATTR_INLINE) != 0u ||
                          arg_info.const_args > 0u ||
                          call_counts[cid] == 1u));
                    if (!tc_profitable) continue;
                }

                uint32_t callee_insts        = eval_ci->inst_cost;
                uint64_t callee_alloca_bytes = eval_ci->alloca_bytes;
                bool callee_has_call         = eval_ci->has_call;
                uint32_t const_arg_cnt       = arg_info.const_args;
                bool has_const_arg           = (const_arg_cnt >= 1u);
                bool const_simplifies_callee =
                    (eval_ci->folded_switch || eval_ci->folded_small_mem ||
                     eval_ci->folded_br_count > 0u || eval_ci->pruned_inst_pct >= 15u ||
                     (has_const_arg && (eval_ci->has_param_branch || eval_ci->has_param_mem_size)));
                bool is_o3_dispatcher_small =
                    (o3_wide_target && !in_cold &&
                     (!eval_ci->has_alloc_call || eval_ci->has_fast_ret_no_alloc ||
                      eval_ci->has_call_free_fast_path) &&
                     callee_alloca_bytes <= 64u &&
                     ((!eval_ci->has_backedge &&
                       callee_insts <= 48u && eval_ci->hot_blocks <= 10u &&
                       ci->rpo_len <= 32u && eval_ci->total_inst_cost <= 128u &&
                       eval_ci->call_count <= 2u) ||
                      ((!eval_ci->has_call || eval_ci->has_call_free_fast_path) &&
                       eval_ci->backedge_count <= 2u &&
                       callee_insts <= 80u && eval_ci->hot_blocks <= 16u &&
                       ci->rpo_len <= 48u && eval_ci->total_inst_cost <= 160u &&
                       eval_ci->call_count <= 2u) ||
                      (!eval_ci->has_backedge && const_simplifies_callee &&
                       callee_insts <= 80u && eval_ci->hot_blocks <= 16u &&
                       ci->rpo_len <= 64u && eval_ci->total_inst_cost <= 256u &&
                       eval_ci->call_count <= 4u)));
                bool site_in_loop            = in_loop;
                if (in_cold_switch_arm &&
                    (callee->attrs & (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) == 0u) {
                    bool small_sw_helper =
                        ((eval_ci->call_count <= 1u &&
                          callee_alloca_bytes <= (callee_has_call ? 32u : 0u) &&
                          callee_insts <= 40u && eval_ci->hot_blocks <= 6u) ||
                         (o3_wide_target && !in_cold && !eval_ci->has_backedge &&
                          !eval_ci->has_alloc_call &&
                          caller_live_insts <= 8000u && added_insts <= 1600u &&
                          caller_calls[cid] <= 4u &&
                          eval_ci->call_count <= 2u &&
                          callee_alloca_bytes <= 32u &&
                          callee_insts <= 80u && eval_ci->hot_blocks <= 12u) ||
                         (is_o3_dispatcher_small &&
                          caller_live_insts + callee_insts <= INLINE_MAX_CALLER_DISPATCHER_O3 &&
                          added_insts + callee_insts <= disp_growth_cap));
                    bool const_spec_sw_helper =
                        (o3_wide_target && !in_cold &&
                         ((callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken[cid]) ||
                          eval_ci->folded_small_mem) &&
                         has_const_arg && !eval_ci->has_alloc_call &&
                         callee_alloca_bytes <= 64u &&
                         eval_ci->hot_blocks <= 24u &&
                         eval_ci->call_count <= 12u &&
                         (callee_insts <= 112u ||
                          ((eval_ci->folded_switch || eval_ci->folded_small_mem ||
                            eval_ci->pruned_inst_pct >= 25u) &&
                           callee_insts <= 160u)));
                    if (!small_sw_helper && !const_spec_sw_helper && callee_insts > 24u) {
                        site_in_loop = false;
                    }
                }
                bool only_guard_arm_multi = (in_guard_arm &&
                                             caller_calls[cid] >= 3u &&
                                             caller_non_guard_calls[cid] == 0u);
                bool is_tail_call = call_site_is_tail_position(caller,
                                                               &caller->blocks.data[bi], j);
                bool ok = check_callee_inline_limits(callee, eval_ci, target,
                                                     call_counts[cid], is_addr_taken[cid],
                                                     arg_info, o3 && !is_self_rec[cid],
                                                     site_in_loop, in_cold,
                                                     in_guard_arm, only_guard_arm_multi,
                                                     is_tail_call,
                                                     caller_live_insts, caller->blocks.len,
                                                     caller_loops);
                if (ok && in_loop && eval_ci->has_longjmp &&
                    (callee->attrs & PIR_FATTR_ALWAYS_INLINE) == 0u &&
                    (callee_insts > 12u || eval_ci->total_inst_cost > 24u ||
                     eval_ci->hot_blocks > 3u)) {
                    ok = false;
                }
                if (ok && is_self_rec[fi] && callee_alloca_bytes > 0u) {
                    ok = false;
                }
                uint64_t max_added_alloca = in_scc_cycle[fi] ? 512u : 8192u;
                if (ok && added_alloca_bytes + callee_alloca_bytes > max_added_alloca) {
                    ok = false;
                }
                bool single_internal_dead = (callee->linkage == PIR_LINK_INTERNAL &&
                                             call_counts[cid] == 1u && !is_addr_taken[cid]);
                /* Bounded inlining for non-self-recursive callees inside a multi-function SCC
                 * (e.g. VM/runtime helpers linked via finalizer or callback cycles): reject
                 * direct 2-cycles, allow single-caller dead-after-inline shrinkage up to 512
                 * insts, and restrict multi-caller SCC helpers to small low-alloca bodies.
                 * `inline_meta_has_scc` already bounds SCC-internal depth to 1 per pass. */
                if (ok && in_scc_cycle[cid]) {
                    if (func_calls_target(mod, callee, fi)) {
                        ok = false;
                    } else if (single_internal_dead) {
                        uint64_t max_scc_al = in_scc_cycle[fi] ? 128u : 256u;
                        if (callee_insts > 512u || eval_ci->hot_blocks > 64u ||
                            callee_alloca_bytes > max_scc_al) {
                            ok = false;
                        }
                    } else if (callee_insts > 64u || eval_ci->hot_blocks > 12u ||
                               callee_alloca_bytes > 64u) {
                        ok = false;
                    }
                }
                bool callee_has_inl = ((callee->attrs &
                                        (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) != 0u);
                bool caller_has_inl = ((caller->attrs &
                                        (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) != 0u);
                bool is_non_inl_spec_barrier = (!caller_has_inl && callee_has_inl &&
                                                (callee_insts > 160u ||
                                                 (callee->attrs & PIR_FATTR_ALWAYS_INLINE) != 0u ||
                                                 const_arg_cnt >= 2u));
                bool small_cold_longjmp_nonloop_o3 =
                    (o3 && !is_small_mcu_target && !in_loop && !in_cold &&
                     eval_ci->has_longjmp && eval_ci->has_cold_longjmp_only &&
                     !callee_has_call && !eval_ci->has_alloc_call &&
                     callee_insts <= 64u && eval_ci->total_inst_cost <= 128u &&
                     eval_ci->hot_blocks <= 16u && ci->rpo_len <= 32u &&
                     callee_alloca_bytes <= 64u &&
                     caller_live_insts <= 256u && call_counts[cid] <= 8u);
                /* Defer bottom-up inlining of non-small helpers into const-spec template
                 * dispatchers so their callers inline & specialize them cleanly first;
                 * round 2 will then inline inner helpers into the specialized callers.
                 * Always permit tiny leaf helpers (<=16 insts, <=4 blocks) so callers near
                 * the template cap do not deadlock on 2-16 inst accessors/checks, and never
                 * defer a large explicit `inline` template into a non-inline static wrapper
                 * (which is a specialization barrier meant to absorb the template once). */
                if (ok && caller_is_const_spec_tmpl &&
                    !small_cold_longjmp_nonloop_o3 &&
                    !(is_non_inl_spec_barrier && callee_insts > 256u && call_counts[fi] > 1u)) {
                    bool tiny_leaf_ok = (!callee_has_call &&
                                         callee_insts <= 16u &&
                                         ci->rpo_len <= 4u &&
                                         caller_live_insts + callee_insts <= tmpl_max_insts + 64u);
                    bool small_leaf_ok = (!callee_has_call &&
                                          callee_insts <= (eval_ci->has_backedge ? 48u : 64u) &&
                                          ci->rpo_len <= 12u &&
                                          caller_live_insts + callee_insts <= (tmpl_max_insts * 3u) / 4u &&
                                          caller->blocks.len + ci->rpo_len <= (tmpl_max_blocks * 3u) / 4u);
                    if (!tiny_leaf_ok && !small_leaf_ok) {
                        ok = false;
                    }
                }
                bool is_always_inline = ((callee->attrs & PIR_FATTR_ALWAYS_INLINE) != 0u);
                /* If an always_inline caller has <= 2 call sites and fits within the large
                 * always_inline cap, avoid pulling a large callee into it if doing so would
                 * push the caller over the cap before its own parent can inline it. */
                if (ok && (caller->attrs & PIR_FATTR_ALWAYS_INLINE) != 0u &&
                    !is_self_rec[fi] && !in_scc_cycle[fi] &&
                    call_counts[fi] > 0u && call_counts[fi] <= 2u &&
                    caller_live_insts <= INLINE_MAX_INSTS_SINGLE_O3_INL &&
                    caller_live_insts + callee_insts > INLINE_MAX_INSTS_SINGLE_O3_INL &&
                    callee_insts > 256u) {
                    ok = false;
                }
                /* Avoid pulling a looping helper (e.g. cold normalize/shift) into a small
                 * reused/inline helper that would otherwise be inlined into its own callers.
                 * Check actual caller eligibility accurately so exported/non-leaf dispatchers
                 * (e.g. LZ4_decompress_safe) never deadlock on their own template callees,
                 * and non-inline static specialization barriers (e.g. ZSTD_compressBlock_opt0)
                 * absorb large explicit `inline` templates once rather than duplicating them
                 * across all their callers. */
                bool single_const_spec = (single_internal_dead && has_const_arg);
                bool caller_self_inlinable = false;
                if (!is_self_rec[fi] && call_counts[fi] > 0u &&
                    (caller->attrs & PIR_FATTR_NOINLINE) == 0u) {
                    if (caller_has_inl) {
                        uint32_t max_inl_c = (caller->linkage == PIR_LINK_INTERNAL)
                                             ? INLINE_MAX_INSTS_SINGLE_CALL : 160u;
                        caller_self_inlinable = (caller->blocks.len <= INLINE_MAX_BLOCKS_SINGLE_CALL &&
                                                 caller_live_insts <= max_inl_c);
                    } else if (caller->linkage == PIR_LINK_INTERNAL && call_counts[fi] == 1u &&
                               !is_addr_taken[fi]) {
                        caller_self_inlinable = (caller->blocks.len <= INLINE_MAX_BLOCKS_SINGLE_CALL &&
                                                 caller_live_insts <= INLINE_MAX_INSTS_SINGLE_CALL);
                    } else if (caller->linkage == PIR_LINK_INTERNAL && !is_addr_taken[fi]) {
                        /* Multi-caller non-inline internal caller: exported non-leaf
                         * callers are rejected by check_callee_inline_limits, so never
                         * mark them self-inlinable. */
                        caller_self_inlinable = (caller->blocks.len <= INLINE_MAX_BLOCKS_GENERAL &&
                                                 caller_live_insts <= INLINE_MAX_INSTS_GENERAL);
                    }
                }
                bool callee_is_small_inline_leaf =
                    (callee_has_inl &&
                     !callee_has_call &&
                     callee_insts <= 48u &&
                     eval_ci->hot_blocks <= 8u &&
                     ci->rpo_len <= 12u);
                bool single_dead_modest_loop =
                    (single_internal_dead && !in_guard_arm &&
                     callee_insts <= 250u && eval_ci->hot_blocks <= 32u &&
                     call_counts[fi] <= 4u);
                if (ok && callee_insts > 24u && !callee_is_small_inline_leaf &&
                    !is_non_inl_spec_barrier &&
                    !small_cold_longjmp_nonloop_o3 &&
                    !(is_always_inline && (caller->attrs & PIR_FATTR_ALWAYS_INLINE) == 0u &&
                      caller_live_insts > 64u) &&
                    caller_self_inlinable && eval_ci->has_backedge &&
                    ((caller_has_inl && !single_dead_modest_loop) ||
                     (call_counts[fi] > 1u && !single_const_spec && !single_internal_dead))) {
                    ok = false;
                }

                bool is_tiny_leaf = ((!callee_has_call && callee_alloca_bytes == 0u &&
                                      callee_insts <= INLINE_TINY_MAX_INSTS &&
                                      eval_ci->hot_blocks <= INLINE_TINY_MAX_BLOCKS &&
                                      ci->rpo_len <= 8u &&
                                      eval_ci->total_inst_cost <= 96u) ||
                                     (callee_alloca_bytes == 0u &&
                                      !eval_ci->has_backedge &&
                                      eval_ci->call_count <= 1u &&
                                      callee_insts <= 8u &&
                                      eval_ci->hot_blocks <= 3u &&
                                      ci->rpo_len <= 4u &&
                                      eval_ci->total_inst_cost <= 12u) ||
                                     ((callee->attrs &
                                       (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) != 0u &&
                                      callee_insts <= 48u && eval_ci->hot_blocks <= 8u &&
                                      ci->rpo_len <= 32u &&
                                      callee_alloca_bytes <= 64u));
                bool is_o3_explicit_inl =
                    (o3_wide_target &&
                     callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken[cid] &&
                     (callee->attrs & (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) != 0u);
                bool is_o3_wrapper_leaf_inl =
                    (o3 && !is_small_mcu_target &&
                     callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken[cid] &&
                     (callee->attrs & (PIR_FATTR_INLINE | PIR_FATTR_ALWAYS_INLINE)) != 0u &&
                     !callee_has_call && ci->rpo_len <= 2u &&
                     orig_caller_insts <= 128u && orig_caller_blocks <= 4u &&
                     call_counts[cid] <= 24u);
                bool is_o3_hot_explicit_inl =
                    (is_o3_explicit_inl &&
                     (site_in_loop || orig_caller_insts <= 512u || const_arg_cnt >= 2u));
                bool is_in_loop_hot_small =
                    (in_loop && callee_insts <= 160u &&
                     (ci->rpo_len <= 24u ||
                      (o3_wide_target && site_in_loop &&
                       eval_ci->has_call_free_fast_path &&
                       callee_insts <= 96u && eval_ci->hot_blocks <= 16u &&
                       ci->rpo_len <= 48u) ||
                      (site_in_loop &&
                       (eval_ci->folded_switch || eval_ci->folded_small_mem ||
                        eval_ci->pruned_inst_pct >= 25u) &&
                       eval_ci->hot_blocks <= 24u && ci->rpo_len <= 96u)));
                bool is_large_caller_loop_small =
                    (in_loop && !in_cold && !eval_ci->has_backedge &&
                     callee_insts <= 80u &&
                     eval_ci->hot_blocks <= 16u &&
                     ci->rpo_len <= 64u &&
                     callee_alloca_bytes <= 64u);
                bool is_small_const_int =
                    (o3_wide_target && callee_insts <= 160u &&
                     callee->linkage == PIR_LINK_INTERNAL && !is_addr_taken[cid] &&
                     (has_const_arg || eval_ci->folded_small_mem));
                uint32_t max_caller_blocks =
                    (is_in_loop_hot_small || is_large_caller_loop_small) ? 2048u : 1024u;

                bool disp_budget_ok =
                    (is_o3_dispatcher_small &&
                     caller->blocks.len + ci->rpo_len <= 3072u &&
                     caller_live_insts + callee_insts <= INLINE_MAX_CALLER_DISPATCHER_O3 &&
                     added_insts + callee_insts <= disp_growth_cap);
                bool budget_ok = disp_budget_ok ||
                                 (is_tiny_leaf
                                 ? (caller_live_insts + callee_insts <= INLINE_MAX_CALLER_TINY_HARD)
                                 : is_always_inline
                                 ? (caller->blocks.len + ci->rpo_len <= 3072u &&
                                    caller_live_insts + callee_insts <= INLINE_MAX_CALLER_TINY_HARD &&
                                    added_insts + callee_insts <= 18000u)
                                 : (caller->blocks.len + ci->rpo_len <= max_caller_blocks &&
                                    (is_o3_hot_explicit_inl
                                     ? (caller_live_insts + callee_insts <=
                                            (is_in_loop_hot_small ? 16000u : 14000u) &&
                                        added_insts + callee_insts <= 10000u)
                                     : is_in_loop_hot_small
                                     ? (caller_live_insts + callee_insts <= 16000u &&
                                        added_insts + callee_insts <= 7500u)
                                     : single_internal_dead
                                     ? (caller_live_insts + callee_insts <= 12000u &&
                                        added_insts + callee_insts <= 6000u)
                                     : (is_o3_explicit_inl || is_o3_wrapper_leaf_inl)
                                     ? (caller_live_insts + callee_insts <= 8000u &&
                                        added_insts + callee_insts <= 3600u)
                                     : is_small_const_int
                                     ? (caller_live_insts + callee_insts <= INLINE_MAX_CALLER_INSTS &&
                                        added_insts + callee_insts <= INLINE_MAX_ADDED_PER_CALLER)
                                     : is_large_caller_loop_small
                                     ? (caller_live_insts + callee_insts <= 8000u &&
                                        added_insts + callee_insts <= 1600u)
                                     : (caller_live_insts + callee_insts <= 5000u &&
                                        added_insts + callee_insts <= 1200u))));
                if (ok && budget_ok) {
                    bool mut_rec = func_calls_target(mod, callee, fi);
                    if (call_counts[cid] > 0u) call_counts[cid]--;
                    for (uint32_t ri = 0u; ri < ci->cfg.rpo_len; ++ri) {
                        const PirBlock *cblk = &callee->blocks.data[ci->cfg.rpo[ri]];
                        for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                            const PirInst *cins = &callee->insts.data[cblk->insts.data[cj]];
                            if ((cins->op == PIR_OP_CALL || cins->op == PIR_OP_TAILCALL) &&
                                cins->operand_count >= 1u) {
                                uint32_t tcid = pir_mod_find_func(mod, &cins->operands[0]);
                                if (tcid < nfuncs) call_counts[tcid]++;
                            }
                        }
                    }
                    bool inlined_tailcall     = (ins->op == PIR_OP_TAILCALL);
                    uint32_t inlined_backedges = eval_ci->backedge_count;
                    uint32_t prev_nblks     = caller->blocks.len;
                    uint32_t prev_bi_len    = caller->blocks.data[bi].insts.len;
                    uint32_t prev_entry_len = caller->blocks.data[0].insts.len;
                    inline_call_site(mod, caller, bi, j, callee, &ci->cfg, memcpy_cid, ptr_bytes,
                                     &next_inl_loc_id);
                    {
                        uint32_t new_sum = caller->blocks.data[bi].insts.len;
                        if (bi != 0u) new_sum += caller->blocks.data[0].insts.len;
                        for (uint32_t nb = prev_nblks; nb < caller->blocks.len; ++nb) {
                            new_sum += caller->blocks.data[nb].insts.len;
                        }
                        uint32_t old_sum = prev_bi_len + ((bi != 0u) ? prev_entry_len : 0u);
                        caller_live_insts = (caller_live_insts + new_sum >= old_sum)
                                            ? (caller_live_insts + new_sum - old_sum) : 0u;
                    }
                    /* Propagate caller block loop/cold flags & inline ancestry:
                     * for non-tailcall, prev_nblks is cont_bid (same depth/ancestry as bi)
                     * and prev_nblks+1..len-1 are cloned callee blocks (push scc_id[cid]);
                     * for tailcall, there is no cont_bid so all prev_nblks..len-1 are cloned. */
                    if (caller->blocks.len > blk_meta_cap) {
                        uint32_t ncap = (blk_meta_cap > 0u) ? blk_meta_cap : 64u;
                        while (ncap < caller->blocks.len) ncap *= 2u;
                        InlineBlkMeta *nm = (InlineBlkMeta *)realloc(
                            blk_meta, (size_t)ncap * sizeof(InlineBlkMeta));
                        if (!nm) abort();
                        blk_meta     = nm;
                        blk_meta_cap = ncap;
                    }
                    InlineBlkMeta child_meta = cur_meta;
                    if (child_meta.anc_len < INLINE_MAX_ANCESTORS) {
                        child_meta.anc_scc[child_meta.anc_len++] = scc_id[cid];
                    }
                    for (uint32_t nb = prev_nblks; nb < caller->blocks.len; ++nb) {
                        blk_meta[nb] = (!inlined_tailcall && nb == prev_nblks)
                                       ? cur_meta : child_meta;
                    }
                    caller_loops += inlined_backedges;
                    if (cinfo[fi].has_cfg) {
                        pir_cfg_destroy(&cinfo[fi].cfg);
                        cinfo[fi].has_cfg = false;
                    }
                    cinfo[fi].computed = false;
                    dead_out_valid = false;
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
        for (uint32_t ti = 0u; ti < caller_touched_len; ++ti) {
            uint32_t tcid = caller_touched[ti];
            caller_calls[tcid]           = 0u;
            caller_non_guard_calls[tcid] = 0u;
        }
    }

    free(caller_touched);
    free(caller_non_guard_calls);
    free(caller_calls);
    free(dead_out_al);
    free(blk_meta);
    free(blk_flags);

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        if (cinfo[fi].has_cfg) pir_cfg_destroy(&cinfo[fi].cfg);
    }
    free(cinfo);

    if (o3) {
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            if (is_live[fi] && is_self_rec[fi]) {
                if (self_inline_tiny_o3(mod, target, fi, memcpy_cid, is_noreturn,
                                        &next_inl_loc_id)) {
                    changed = true;
                }
            }
        }
    }

    free(order);
    free(inlined_mut);
    free(is_longjmp_nr);
    free(is_noreturn);
    free(is_live);
    free(is_addr_taken);
    free(in_scc_cycle);
    free(scc_id);
    free(is_self_rec);
    free(const_spec_max_args);
    free(const_spec_calls);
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

static bool is_ptr_to_ptr_bitcast_ins(const PirInst *ins) {
    return ins->op == PIR_OP_BITCAST &&
           ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR &&
           ins->operand_count >= 1u &&
           ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
           ins->operands[0].type.u.scalar == PIR_SCALAR_PTR;
}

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
        if ((d->op == PIR_OP_COPY || d->op == PIR_OP_ADDR || is_ptr_to_ptr_bitcast_ins(d)) &&
            d->operand_count == 1u) {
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
        fn->param_count == 0u || fn_live_inst_count(fn) > max_insts) {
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
    uint32_t closure_bound_mask;
    uint32_t const_bound_mask;
    uint32_t bound_fids[SPEC_MAX_TRACKED_PARAMS];
    uint64_t bound_cvals[SPEC_MAX_TRACKED_PARAMS];
    uint32_t clone_fi;
} SpecCloneEntry;

static bool is_ptr_sized_closure_type(PirType ty, uint8_t ptr_bytes) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    if (ty.u.scalar == PIR_SCALAR_PTR) return ty.addrspace == 0u;
    return pir_scalar_int_bits(ty) == (uint32_t)ptr_bytes * 8u;
}

static bool resolve_closure_stored_fn_sym(const PirModule *mod, const PirFunction *fn,
                                          PirOperand op, uint32_t *out_fid) {
    for (int depth = 0; depth < 8; ++depth) {
        PirOperand sym;
        uint32_t fid = PIR_INVALID_ID;
        if (resolve_const_sym_operand(mod, fn, op, true, &sym, &fid)) {
            if (out_fid) *out_fid = fid;
            return true;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op == PIR_OP_PTRTOINT || d->op == PIR_OP_COPY || d->op == PIR_OP_BITCAST) &&
            d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

/* Return parameter index pk (< SPEC_MAX_TRACKED_PARAMS) if `op` is loaded non-volatily
 * from offset 0 of pointer parameter pk (either load.ptr or inttoptr(load.iptr)). */
static uint32_t val_origin_closure_param_load(const PirFunction *fn, PirOperand op,
                                              uint8_t ptr_bytes) {
    bool allow_int_load = false;
    for (int depth = 0; depth < 8; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return UINT32_MAX;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return UINT32_MAX;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op == PIR_OP_COPY || is_ptr_to_ptr_bitcast_ins(d)) && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (!allow_int_load && d->op == PIR_OP_INTTOPTR && d->operand_count == 1u &&
            d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_PTR &&
            d->ty.addrspace == 0u) {
            allow_int_load = true;
            op = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_LOAD && (d->flags & PIR_FLAG_VOLATILE) == 0u &&
            d->operand_count >= 1u) {
            bool ty_ok = allow_int_load
                         ? (pir_scalar_int_bits(d->ty) == (uint32_t)ptr_bytes * 8u)
                         : (d->ty.kind == PIR_TYPE_SCALAR &&
                            d->ty.u.scalar == PIR_SCALAR_PTR && d->ty.addrspace == 0u);
            if (!ty_ok) return UINT32_MAX;
            PirPtrInfo pi = pir_alias_decompose(fn, d->operands[0], ptr_bytes);
            if ((pi.kind == PIR_PTR_PARAM || pi.kind == PIR_PTR_PARAM_NOALIAS) &&
                pi.obj_id < SPEC_MAX_TRACKED_PARAMS && pi.has_offset && pi.offset == 0) {
                return pi.obj_id;
            }
        }
        return UINT32_MAX;
    }
    return UINT32_MAX;
}

/* Return parameter index pk if `op` is a non-volatile load (ptr or ptr-sized int)
 * from offset 0 of parameter pk. */
static uint32_t val_is_offset0_param_load(const PirFunction *fn, PirOperand op,
                                          uint8_t ptr_bytes) {
    for (int depth = 0; depth < 4; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return UINT32_MAX;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return UINT32_MAX;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op == PIR_OP_COPY || is_ptr_to_ptr_bitcast_ins(d) || d->op == PIR_OP_PTRTOINT) &&
            d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_LOAD && (d->flags & PIR_FLAG_VOLATILE) == 0u &&
            d->operand_count >= 1u && is_ptr_sized_closure_type(d->ty, ptr_bytes)) {
            PirPtrInfo pi = pir_alias_decompose(fn, d->operands[0], ptr_bytes);
            if ((pi.kind == PIR_PTR_PARAM || pi.kind == PIR_PTR_PARAM_NOALIAS) &&
                pi.obj_id < SPEC_MAX_TRACKED_PARAMS && pi.has_offset && pi.offset == 0) {
                return pi.obj_id;
            }
        }
        return UINT32_MAX;
    }
    return UINT32_MAX;
}

/* Compute greatest fixed-point bitmask of ptr parameters per function that NEVER escape
 * and NEVER have offset [0, ptr_bytes) written inside the function or any transitive callee. */
static uint32_t *compute_closure_param_ro(const PirModule *mod, uint32_t nfuncs,
                                          uint8_t ptr_bytes) {
    uint32_t *ro = (uint32_t *)calloc(nfuncs > 0u ? nfuncs : 1u, sizeof(uint32_t));
    if (!ro) abort();

    const uint8_t NO_PARAM = 0xFFu;

    for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->blocks.len == 0u || fn->param_count == 0u ||
            fn->naked_asm != NULL) {
            continue;
        }
        uint32_t lim = fn->param_count < SPEC_MAX_TRACKED_PARAMS
                       ? fn->param_count : SPEC_MAX_TRACKED_PARAMS;
        uint32_t mask = 0u;
        for (uint32_t k = 0u; k < lim; ++k) {
            const PirParamDecl *pd = &fn->params[k];
            if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_PTR &&
                pd->type.addrspace == 0u &&
                (pd->abi_byval_size == 0u || pd->abi_byval_size >= (uint64_t)ptr_bytes) &&
                pd->val_id < fn->values.len) {
                mask |= (1u << k);
            }
        }
        if (mask == 0u) continue;

        uint32_t nvals = fn->values.len;
        uint8_t *root_p = (uint8_t *)malloc((nvals > 0u ? nvals : 1u) * sizeof(uint8_t));
        uint8_t *pdepth = (uint8_t *)calloc(nvals > 0u ? nvals : 1u, sizeof(uint8_t));
        if (!root_p || !pdepth) abort();
        memset(root_p, (int)NO_PARAM, nvals);
        for (uint32_t k = 0u; k < lim; ++k) {
            if ((mask & (1u << k)) != 0u) {
                root_p[fn->params[k].val_id] = (uint8_t)k;
            }
        }

        bool pchanged = true;
        for (uint32_t it = 0u; pchanged && it < 32u; ++it) {
            pchanged = false;
            for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_COPY || ins->op == PIR_OP_PTR_ADD ||
                         is_ptr_to_ptr_bitcast_ins(ins)) &&
                        ins->results[0] < nvals && ins->operand_count >= 1u &&
                        ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals) {
                        uint8_t sr = root_p[ins->operands[0].u.val];
                        PirValueId dst = ins->results[0];
                        if (sr != NO_PARAM && root_p[dst] != sr) {
                            root_p[dst] = sr;
                            uint8_t nd = pdepth[ins->operands[0].u.val];
                            pdepth[dst] = (nd < 255u) ? (uint8_t)(nd + 1u) : 255u;
                            pchanged = true;
                        }
                    }
                }
            }
        }
        for (uint32_t v = 0u; v < nvals; ++v) {
            if (root_p[v] < lim && pdepth[v] >= 32u) {
                mask &= ~(1u << root_p[v]);
            }
        }

        for (uint32_t bi = 0u; bi < fn->blocks.len && mask != 0u; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len && mask != 0u; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        PirOperand op = bt->args[ai];
                        if (op.kind == PIR_OPER_VAL && op.u.val < nvals &&
                            root_p[op.u.val] < lim) {
                            mask &= ~(1u << root_p[op.u.val]);
                        }
                    }
                }
                if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE ||
                    ins->op == PIR_OP_LOAD || ins->op == PIR_OP_COPY ||
                    is_ptr_to_ptr_bitcast_ins(ins)) {
                    continue;
                }
                if (ins->op == PIR_OP_PTR_ADD) {
                    if (ins->operand_count >= 2u && ins->operands[1].kind == PIR_OPER_VAL &&
                        ins->operands[1].u.val < nvals && root_p[ins->operands[1].u.val] < lim) {
                        mask &= ~(1u << root_p[ins->operands[1].u.val]);
                    }
                    continue;
                }
                if (ins->op == PIR_OP_STORE) {
                    if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals && root_p[ins->operands[0].u.val] < lim) {
                        mask &= ~(1u << root_p[ins->operands[0].u.val]);
                    }
                    if (ins->operand_count >= 2u && ins->operands[1].kind == PIR_OPER_VAL &&
                        ins->operands[1].u.val < nvals && root_p[ins->operands[1].u.val] < lim) {
                        uint8_t pk = root_p[ins->operands[1].u.val];
                        PirPtrInfo pi = pir_alias_decompose(fn, ins->operands[1], ptr_bytes);
                        uint32_t ssz = (pir_type_bits(ins->ty, ptr_bytes) + 7u) / 8u;
                        bool disjoint = (pi.has_offset && ssz > 0u &&
                                         (pi.offset >= (int64_t)ptr_bytes ||
                                          pi.offset + (int64_t)ssz <= 0));
                        if (!disjoint) {
                            mask &= ~(1u << pk);
                        }
                    }
                    continue;
                }
                if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                    if (mk == PIR_STDLIB_MEM_MEMCMP) {
                        continue;
                    }
                    if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                        ins->operand_count >= 3u) {
                        /* Only reading from src (operand 2) is safe; dst (operand 1) writes. */
                        for (uint32_t opi = 1u; opi < ins->operand_count; ++opi) {
                            if (opi == 2u) continue;
                            PirOperand aop = ins->operands[opi];
                            if (aop.kind == PIR_OPER_VAL && aop.u.val < nvals &&
                                root_p[aop.u.val] < lim) {
                                mask &= ~(1u << root_p[aop.u.val]);
                            }
                        }
                        continue;
                    }
                    if (ins->sig_id == PIR_INVALID_ID && ins->unwind_lpad_id == 0u &&
                        ins->operand_count >= 1u) {
                        uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                        if (cid < nfuncs && mod->funcs.data[cid].is_defined &&
                            mod->funcs.data[cid].linkage != PIR_LINK_WEAK &&
                            !mod->funcs.data[cid].is_weak_extern &&
                            ins->operand_count == 1u + mod->funcs.data[cid].param_count) {
                            const PirFunction *callee = &mod->funcs.data[cid];
                            uint32_t seen_non_byval = 0u;
                            for (uint32_t m = 0u; m < callee->param_count; ++m) {
                                PirOperand aop = ins->operands[1u + m];
                                if (aop.kind != PIR_OPER_VAL || aop.u.val >= nvals) continue;
                                uint8_t pk = root_p[aop.u.val];
                                if (pk >= lim) continue;
                                if (callee->params[m].abi_byval_size > 0u) continue;
                                if ((seen_non_byval & (1u << pk)) != 0u) {
                                    mask &= ~(1u << pk);
                                    continue;
                                }
                                seen_non_byval |= (1u << pk);
                                PirPtrInfo pi = pir_alias_decompose(fn, aop, ptr_bytes);
                                if (!(pi.has_offset && pi.offset == 0 &&
                                      m < SPEC_MAX_TRACKED_PARAMS)) {
                                    mask &= ~(1u << pk);
                                }
                            }
                            continue;
                        }
                    }
                }
                for (uint32_t opi = 0u; opi < ins->operand_count; ++opi) {
                    PirOperand aop = ins->operands[opi];
                    if (aop.kind == PIR_OPER_VAL && aop.u.val < nvals &&
                        root_p[aop.u.val] < lim) {
                        mask &= ~(1u << root_p[aop.u.val]);
                    }
                }
            }
        }

        ro[fi] = mask;
        free(pdepth);
        free(root_p);
    }

    /* Greatest fixed-point propagation across direct calls. */
    for (uint32_t iter = 0u; iter < 16u; ++iter) {
        bool fp_changed = false;
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            if (ro[fi] == 0u) continue;
            const PirFunction *fn = &mod->funcs.data[fi];
            for (uint32_t bi = 0u; bi < fn->blocks.len && ro[fi] != 0u; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len && ro[fi] != 0u; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
                        ins->sig_id != PIR_INVALID_ID || ins->unwind_lpad_id > 0u ||
                        ins->operand_count < 2u) {
                        continue;
                    }
                    if (pir_call_stdlib_mem_kind(mod, ins) != PIR_STDLIB_MEM_NONE) continue;
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid >= nfuncs || !mod->funcs.data[cid].is_defined) continue;
                    const PirFunction *callee = &mod->funcs.data[cid];
                    if (ins->operand_count != 1u + callee->param_count) continue;
                    for (uint32_t m = 0u; m < callee->param_count; ++m) {
                        if (callee->params[m].abi_byval_size > 0u) continue;
                        PirPtrInfo pi = pir_alias_decompose(fn, ins->operands[1u + m], ptr_bytes);
                        if ((pi.kind == PIR_PTR_PARAM || pi.kind == PIR_PTR_PARAM_NOALIAS) &&
                            pi.obj_id < SPEC_MAX_TRACKED_PARAMS &&
                            (ro[fi] & (1u << pi.obj_id)) != 0u) {
                            if (!(pi.has_offset && pi.offset == 0 &&
                                  m < SPEC_MAX_TRACKED_PARAMS &&
                                  (ro[cid] & (1u << m)) != 0u)) {
                                ro[fi] &= ~(1u << pi.obj_id);
                                fp_changed = true;
                            }
                        }
                    }
                }
            }
        }
        if (!fp_changed) break;
    }
    return ro;
}

typedef struct {
    const uint32_t       *closure_param_ro;
    uint32_t              nfuncs_ro;
    const SpecCloneEntry *clones;
    uint32_t              n_clones;
    uint8_t               ptr_bytes;
} ClosureCallerEscCtx;

static uint32_t spec_map_to_ro_fid(const ClosureCallerEscCtx *ctx, uint32_t cid) {
    if (cid < ctx->nfuncs_ro) return cid;
    for (uint32_t i = 0u; i < ctx->n_clones; ++i) {
        if (ctx->clones[i].clone_fi == cid) {
            uint32_t orig = ctx->clones[i].orig_fi;
            if (orig < ctx->nfuncs_ro) return orig;
        }
    }
    return PIR_INVALID_ID;
}

static bool closure_caller_alloca_filter(const PirModule *mod, const PirFunction *fn,
                                         PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                         const PirInst *ins, const PirInstId *root_alloca,
                                         const uint32_t *use_count, bool *non_esc, void *user) {
    (void)bid; (void)inst_pos; (void)iid; (void)use_count;
    const ClosureCallerEscCtx *ctx = (const ClosureCallerEscCtx *)user;
    if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
        ins->sig_id != PIR_INVALID_ID || ins->unwind_lpad_id > 0u ||
        ins->operand_count < 2u || ins->operands[0].kind != PIR_OPER_SYM) {
        return false;
    }
    if (pir_call_stdlib_mem_kind(mod, ins) != PIR_STDLIB_MEM_NONE) {
        return false;
    }
    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
    if (cid >= mod->funcs.len) return false;
    const PirFunction *callee = &mod->funcs.data[cid];
    if (!callee->is_defined || callee->linkage == PIR_LINK_WEAK || callee->is_weak_extern ||
        ins->operand_count != 1u + callee->param_count) {
        return false;
    }
    uint32_t ro_cid = spec_map_to_ro_fid(ctx, cid);
    if (ro_cid == PIR_INVALID_ID) return false;

    uint32_t nvals = fn->values.len;
    for (uint32_t m = 0u; m < callee->param_count; ++m) {
        PirOperand aop = ins->operands[1u + m];
        if (aop.kind != PIR_OPER_VAL || aop.u.val >= nvals) continue;
        PirInstId a = root_alloca[aop.u.val];
        if (a == PIR_INVALID_ID) continue;
        if (callee->params[m].abi_byval_size > 0u) continue;
        bool ok = (m < SPEC_MAX_TRACKED_PARAMS &&
                   (ctx->closure_param_ro[ro_cid] & (1u << m)) != 0u);
        if (ok) {
            PirPtrInfo pi = pir_alias_decompose(fn, aop, ctx->ptr_bytes);
            if (!(pi.kind == PIR_PTR_ALLOCA && pi.obj_id == a &&
                  pi.has_offset && pi.offset == 0)) {
                ok = false;
            }
        }
        if (ok) {
            for (uint32_t m2 = 0u; m2 < callee->param_count; ++m2) {
                if (m2 == m || callee->params[m2].abi_byval_size > 0u) continue;
                PirOperand aop2 = ins->operands[1u + m2];
                if (aop2.kind == PIR_OPER_VAL && aop2.u.val < nvals &&
                    root_alloca[aop2.u.val] == a) {
                    ok = false;
                    break;
                }
            }
        }
        if (!ok) {
            non_esc[a] = false;
        }
    }
    return true;
}

/* Find the defined function symbol stored into offset 0 of local `alloca_iid` reaching
 * `(bi, call_pos)`. Uses a same-block backward scan (following local closure copy stores)
 * and, when `is_non_esc` is true and `bi != 0`, a sound single-write entry-block fallback. */
static uint32_t find_alloca_closure_fn_sym(const PirModule *mod, const PirFunction *caller,
                                           PirBlockId bi, uint32_t call_pos,
                                           PirInstId alloca_iid, const bool *caller_non_esc,
                                           uint32_t caller_closure_mask,
                                           const uint32_t *caller_closure_fids,
                                           uint8_t ptr_bytes, uint32_t depth) {
    if (alloca_iid >= caller->insts.len ||
        caller->insts.data[alloca_iid].op != PIR_OP_ALLOCA_PTR ||
        caller->insts.data[alloca_iid].imm_u64 < (uint64_t)ptr_bytes) {
        return PIR_INVALID_ID;
    }
    bool is_non_esc = (caller_non_esc != NULL && caller_non_esc[alloca_iid]);
    const PirBlock *blk = &caller->blocks.data[bi];
    uint32_t p = call_pos;
    while (p > 0u) {
        --p;
        const PirInst *ins = &caller->insts.data[blk->insts.data[p]];
        if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
            uint32_t ssz = (pir_type_bits(ins->ty, ptr_bytes) + 7u) / 8u;
            PirPtrInfo dp = pir_alias_decompose(caller, ins->operands[1], ptr_bytes);
            if (dp.kind == PIR_PTR_ALLOCA && dp.obj_id == alloca_iid &&
                dp.has_offset && dp.offset == 0) {
                if ((ins->flags & PIR_FLAG_VOLATILE) != 0u ||
                    !is_ptr_sized_closure_type(ins->ty, ptr_bytes)) {
                    return PIR_INVALID_ID;
                }
                uint32_t tfid = PIR_INVALID_ID;
                if (resolve_closure_stored_fn_sym(mod, caller, ins->operands[0], &tfid)) {
                    return tfid;
                }
                if (caller_closure_mask != 0u) {
                    uint32_t lpk = val_is_offset0_param_load(caller, ins->operands[0], ptr_bytes);
                    if (lpk < SPEC_MAX_TRACKED_PARAMS &&
                        (caller_closure_mask & (1u << lpk)) != 0u) {
                        return caller_closure_fids[lpk];
                    }
                }
                if (depth < 3u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < caller->values.len) {
                    PirInstId ldid = caller->values.data[ins->operands[0].u.val].def_inst;
                    if (ldid != PIR_INVALID_ID && ldid < caller->insts.len &&
                        caller->values.data[ins->operands[0].u.val].def_block == bi) {
                        const PirInst *ld = &caller->insts.data[ldid];
                        if (ld->op == PIR_OP_LOAD && (ld->flags & PIR_FLAG_VOLATILE) == 0u &&
                            ld->operand_count >= 1u &&
                            is_ptr_sized_closure_type(ld->ty, ptr_bytes)) {
                            PirPtrInfo lp = pir_alias_decompose(caller, ld->operands[0], ptr_bytes);
                            if (lp.kind == PIR_PTR_ALLOCA && lp.has_offset && lp.offset == 0 &&
                                lp.obj_id != alloca_iid) {
                                for (uint32_t lp_pos = p; lp_pos > 0u; --lp_pos) {
                                    if (blk->insts.data[lp_pos - 1u] == ldid) {
                                        return find_alloca_closure_fn_sym(
                                            mod, caller, bi, lp_pos - 1u, lp.obj_id,
                                            caller_non_esc, caller_closure_mask,
                                            caller_closure_fids, ptr_bytes, depth + 1u);
                                    }
                                }
                            }
                        }
                    }
                }
                return PIR_INVALID_ID;
            }
            if (dp.kind == PIR_PTR_ALLOCA && dp.obj_id == alloca_iid) {
                if (dp.has_offset && ssz > 0u &&
                    (dp.offset >= (int64_t)ptr_bytes || dp.offset + (int64_t)ssz <= 0)) {
                    continue;
                }
                return PIR_INVALID_ID;
            }
            if (dp.kind == PIR_PTR_ALLOCA) continue;
            if (is_non_esc) continue;
            return PIR_INVALID_ID;
        }
        uint32_t eff = pir_inst_effects(mod, caller, ins);
        if ((eff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
            if (!is_non_esc) return PIR_INVALID_ID;
            if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                     mk == PIR_STDLIB_MEM_MEMSET) && ins->operand_count >= 2u) {
                    PirPtrInfo dp = pir_alias_decompose(caller, ins->operands[1], ptr_bytes);
                    if (dp.kind == PIR_PTR_ALLOCA && dp.obj_id == alloca_iid) {
                        return PIR_INVALID_ID;
                    }
                }
                continue;
            }
            return PIR_INVALID_ID;
        }
    }

    /* Entry-block fallback: sound iff `alloca_iid` is non-escaping and has EXACTLY ONE
     * overlapping write to [0, ptr_bytes) in the entire function, located in block 0. */
    if (bi == 0u || !is_non_esc) return PIR_INVALID_ID;
    uint32_t overlap_writes = 0u;
    uint32_t found_tfid = PIR_INVALID_ID;
    for (uint32_t sb = 0u; sb < caller->blocks.len; ++sb) {
        const PirBlock *sblk = &caller->blocks.data[sb];
        for (uint32_t sj = 0u; sj < sblk->insts.len; ++sj) {
            const PirInst *sins = &caller->insts.data[sblk->insts.data[sj]];
            if (sins->op == PIR_OP_STORE && sins->operand_count >= 2u) {
                PirPtrInfo dp = pir_alias_decompose(caller, sins->operands[1], ptr_bytes);
                if (dp.kind != PIR_PTR_ALLOCA || dp.obj_id != alloca_iid) continue;
                uint32_t ssz = (pir_type_bits(sins->ty, ptr_bytes) + 7u) / 8u;
                if (dp.has_offset && ssz > 0u &&
                    (dp.offset >= (int64_t)ptr_bytes || dp.offset + (int64_t)ssz <= 0)) {
                    continue;
                }
                overlap_writes++;
                if (overlap_writes > 1u || sb != 0u) return PIR_INVALID_ID;
                if (!dp.has_offset || dp.offset != 0 ||
                    (sins->flags & PIR_FLAG_VOLATILE) != 0u ||
                    !is_ptr_sized_closure_type(sins->ty, ptr_bytes)) {
                    return PIR_INVALID_ID;
                }
                if (!resolve_closure_stored_fn_sym(mod, caller, sins->operands[0], &found_tfid)) {
                    if (caller_closure_mask != 0u) {
                        uint32_t lpk = val_is_offset0_param_load(caller, sins->operands[0], ptr_bytes);
                        if (lpk < SPEC_MAX_TRACKED_PARAMS &&
                            (caller_closure_mask & (1u << lpk)) != 0u) {
                            found_tfid = caller_closure_fids[lpk];
                        }
                    }
                }
                if (found_tfid == PIR_INVALID_ID) return PIR_INVALID_ID;
            } else {
                uint32_t eff = pir_inst_effects(mod, caller, sins);
                if ((eff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) == 0u) continue;
                if (sins->op == PIR_OP_CALL || sins->op == PIR_OP_TAILCALL) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, sins);
                    if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                         mk == PIR_STDLIB_MEM_MEMSET) && sins->operand_count >= 2u) {
                        PirPtrInfo dp = pir_alias_decompose(caller, sins->operands[1], ptr_bytes);
                        if (dp.kind == PIR_PTR_ALLOCA && dp.obj_id == alloca_iid) {
                            return PIR_INVALID_ID;
                        }
                    }
                    continue;
                }
                return PIR_INVALID_ID;
            }
        }
    }
    return (overlap_writes == 1u) ? found_tfid : PIR_INVALID_ID;
}

static bool collapse_entry_invariant_block_params(PirFunction *fn);

/* Return true if `callee` invokes or forwards any tracked function-pointer or
 * closure parameter inside a natural loop. */
static bool fn_has_fnptr_use_in_loop(const PirModule *mod, const PirFunction *callee,
                                     uint32_t callee_pcalled, uint32_t callee_cpcalled,
                                     const uint32_t *param_called,
                                     const uint32_t *closure_param_called,
                                     uint32_t nfuncs, uint8_t ptr_bytes) {
    if (!callee->is_defined || callee->blocks.len <= 1u ||
        (callee_pcalled == 0u && callee_cpcalled == 0u)) {
        return false;
    }
    PirCfg cfg;
    PirDom dom;
    PirLoopInfo loops;
    pir_cfg_build(&cfg, callee);
    pir_dom_build(&dom, &cfg);
    pir_loops_build(&loops, &cfg, &dom);

    bool found = false;
    if (loops.loops.len > 0u) {
        bool *in_loop = (bool *)calloc(callee->blocks.len, sizeof(bool));
        if (!in_loop) abort();
        for (uint32_t li = 0u; li < loops.loops.len; ++li) {
            const PirLoop *lp = &loops.loops.data[li];
            for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                PirBlockId b = lp->blocks.data[bi];
                if (b < callee->blocks.len) in_loop[b] = true;
            }
        }
        for (uint32_t bi = 0u; bi < callee->blocks.len && !found; ++bi) {
            if (!in_loop[bi]) continue;
            const PirBlock *blk = &callee->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len && !found; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_TAILCALL_INDIRECT) &&
                    ins->operand_count >= 1u && ins->sig_id < mod->sigs.len) {
                    uint32_t pk = val_origin_param_idx(callee, ins->operands[0]);
                    if (pk < SPEC_MAX_TRACKED_PARAMS &&
                        (callee_pcalled & (1u << pk)) != 0u) {
                        found = true;
                        break;
                    }
                    if (callee_cpcalled != 0u) {
                        uint32_t cpk = val_origin_closure_param_load(callee, ins->operands[0],
                                                                     ptr_bytes);
                        if (cpk < SPEC_MAX_TRACKED_PARAMS &&
                            (callee_cpcalled & (1u << cpk)) != 0u) {
                            found = true;
                            break;
                        }
                    }
                } else if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                           ins->sig_id == PIR_INVALID_ID && ins->operand_count >= 2u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid >= nfuncs ||
                        (param_called[cid] == 0u && closure_param_called[cid] == 0u)) {
                        continue;
                    }
                    const PirFunction *sub = &mod->funcs.data[cid];
                    if (!sub->is_defined || ins->operand_count != 1u + sub->param_count) continue;
                    uint32_t lim = sub->param_count < SPEC_MAX_TRACKED_PARAMS
                                   ? sub->param_count : SPEC_MAX_TRACKED_PARAMS;
                    for (uint32_t k = 0u; k < lim; ++k) {
                        if ((param_called[cid] & (1u << k)) != 0u) {
                            uint32_t pk = val_origin_param_idx(callee, ins->operands[1u + k]);
                            if (pk < SPEC_MAX_TRACKED_PARAMS &&
                                (callee_pcalled & (1u << pk)) != 0u) {
                                found = true;
                                break;
                            }
                        }
                        if ((closure_param_called[cid] & (1u << k)) != 0u &&
                            callee_cpcalled != 0u) {
                            PirPtrInfo pi = pir_alias_decompose(callee, ins->operands[1u + k],
                                                                ptr_bytes);
                            if ((pi.kind == PIR_PTR_PARAM || pi.kind == PIR_PTR_PARAM_NOALIAS) &&
                                pi.obj_id < SPEC_MAX_TRACKED_PARAMS &&
                                pi.has_offset && pi.offset == 0 &&
                                (callee_cpcalled & (1u << pi.obj_id)) != 0u) {
                                found = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        free(in_loop);
    }

    pir_loops_destroy(&loops);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return found;
}

/* Return true if co-binding integer parameter `k` to `cval` preserves all
 * self-recursive calls inside `callee` (every self-call passes either param k
 * unchanged or the same constant `cval`). */
static bool fn_const_param_selfrec_ok(const PirModule *mod, uint32_t callee_fi,
                                      uint32_t k, uint32_t pbits, uint64_t cval) {
    const PirFunction *callee = &mod->funcs.data[callee_fi];
    PirValueId pv = callee->params[k].val_id;
    uint64_t mask = pir_mask_bits(pbits);
    for (uint32_t bi = 0u; bi < callee->blocks.len; ++bi) {
        const PirBlock *blk = &callee->blocks.data[bi];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
                ins->sig_id != PIR_INVALID_ID || ins->operand_count != 1u + callee->param_count) {
                continue;
            }
            if (pir_mod_find_func(mod, &ins->operands[0]) != callee_fi) continue;
            const PirOperand *rarg = &ins->operands[1u + k];
            if (rarg->kind == PIR_OPER_VAL && rarg->u.val == pv) continue;
            uint64_t raw = 0u;
            if (pir_op_const_int(callee, *rarg, &raw) && (raw & mask) == cval) continue;
            return false;
        }
    }
    return true;
}

bool pir_opt_specialize_fn_ptrs(PirModule *mod, const PirTargetSpec *target, bool o3) {
    if (!mod || mod->funcs.len == 0u) return false;
    if (target && target->caps.max_int_bits > 0u && target->caps.max_int_bits <= 16u) return false;

    bool has_indirect_call = false;
    for (uint32_t fi = 0u; fi < mod->funcs.len && !has_indirect_call; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL) continue;
        for (uint32_t bi = 0u; bi < fn->blocks.len && !has_indirect_call; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
                if (op == PIR_OP_CALL_INDIRECT || op == PIR_OP_TAILCALL_INDIRECT) {
                    has_indirect_call = true;
                    break;
                }
            }
        }
    }
    if (!has_indirect_call) return false;

    uint8_t  ptr_bytes       = target ? target->ptr_bytes : 8u;
    bool     wide_o3         = o3 && !pir_target_is_tight_regs(target) &&
                               (target == NULL || target->ptr_bytes >= 4u);
    uint32_t max_fn_insts    = o3 ? 1200u : 400u;
    uint32_t max_fn_insts_hi = wide_o3 ? 2400u : max_fn_insts;
    uint32_t max_clones      = o3 ? 16u : 6u;
    uint32_t max_total_insts = wide_o3 ? 6400u : (o3 ? 4000u : 1500u);
    uint32_t clones_cap      = max_clones + 16u;

    SpecCloneEntry *clones = (SpecCloneEntry *)calloc(clones_cap, sizeof(SpecCloneEntry));
    if (!clones) abort();
    uint32_t n_clones = 0u;
    uint32_t net_clones = 0u;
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

        uint32_t *direct_called         = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
        uint32_t *param_called          = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
        uint32_t *closure_param_ro      = compute_closure_param_ro(mod, nfuncs, ptr_bytes);
        uint32_t *closure_direct_called = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
        uint32_t *closure_param_called  = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
        if (!direct_called || !param_called || !closure_direct_called || !closure_param_called) {
            abort();
        }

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
                        } else if (closure_param_ro[fi] != 0u) {
                            uint32_t cpk = val_origin_closure_param_load(fn, ins->operands[0], ptr_bytes);
                            if (cpk < SPEC_MAX_TRACKED_PARAMS &&
                                (closure_param_ro[fi] & (1u << cpk)) != 0u) {
                                closure_direct_called[fi] |= (1u << cpk);
                                closure_param_called[fi]  |= (1u << cpk);
                            }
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
                        if (cid >= nfuncs ||
                            (param_called[cid] == 0u && closure_param_called[cid] == 0u)) {
                            continue;
                        }
                        const PirFunction *callee = &mod->funcs.data[cid];
                        if (!callee->is_defined || ins->operand_count != 1u + callee->param_count) {
                            continue;
                        }
                        uint32_t lim = callee->param_count < SPEC_MAX_TRACKED_PARAMS
                                       ? callee->param_count : SPEC_MAX_TRACKED_PARAMS;
                        for (uint32_t k = 0u; k < lim; ++k) {
                            if ((param_called[cid] & (1u << k)) != 0u) {
                                uint32_t pk = val_origin_param_idx(fn, ins->operands[1u + k]);
                                if (pk < SPEC_MAX_TRACKED_PARAMS &&
                                    (param_called[fi] & (1u << pk)) == 0u) {
                                    param_called[fi] |= (1u << pk);
                                    prop_changed = true;
                                }
                            }
                            if ((closure_param_called[cid] & (1u << k)) != 0u &&
                                closure_param_ro[fi] != 0u) {
                                PirPtrInfo pi = pir_alias_decompose(fn, ins->operands[1u + k],
                                                                    ptr_bytes);
                                uint32_t cpk = UINT32_MAX;
                                if ((pi.kind == PIR_PTR_PARAM || pi.kind == PIR_PTR_PARAM_NOALIAS) &&
                                    pi.obj_id < SPEC_MAX_TRACKED_PARAMS &&
                                    pi.has_offset && pi.offset == 0) {
                                    cpk = pi.obj_id;
                                } else if (pi.kind == PIR_PTR_ALLOCA && pi.has_offset &&
                                           pi.offset == 0 && pi.obj_id < fn->insts.len &&
                                           fn->insts.data[pi.obj_id].op == PIR_OP_ALLOCA_PTR) {
                                    for (uint32_t sp = j; sp > 0u; --sp) {
                                        const PirInst *sins = &fn->insts.data[blk->insts.data[sp - 1u]];
                                        if (sins->op == PIR_OP_STORE && sins->operand_count >= 2u) {
                                            PirPtrInfo sdp = pir_alias_decompose(fn, sins->operands[1],
                                                                                 ptr_bytes);
                                            if (sdp.kind == PIR_PTR_ALLOCA && sdp.obj_id == pi.obj_id) {
                                                if (sdp.has_offset && sdp.offset == 0 &&
                                                    (sins->flags & PIR_FLAG_VOLATILE) == 0u &&
                                                    is_ptr_sized_closure_type(sins->ty, ptr_bytes)) {
                                                    cpk = val_is_offset0_param_load(fn, sins->operands[0],
                                                                                    ptr_bytes);
                                                }
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (cpk < SPEC_MAX_TRACKED_PARAMS &&
                                    (closure_param_ro[fi] & (1u << cpk)) != 0u &&
                                    (closure_param_called[fi] & (1u << cpk)) == 0u) {
                                    closure_param_called[fi] |= (1u << cpk);
                                    prop_changed = true;
                                }
                            }
                        }
                    }
                }
            }
            if (!prop_changed) break;
        }

        bool     *is_addr_taken  = build_addr_taken_map(mod);
        bool     *is_live        = compute_live_funcs(mod, is_addr_taken);
        uint32_t *ext_call_count = (uint32_t *)calloc(nfuncs, sizeof(uint32_t));
        int8_t   *loop_fnptr_use = (int8_t *)calloc(nfuncs, sizeof(int8_t));
        if (!ext_call_count || !loop_fnptr_use) abort();
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            const PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || !is_live[fi] || fn->blocks.len == 0u ||
                fn->naked_asm != NULL) {
                continue;
            }
            for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL ||
                         ins->op == PIR_OP_INVOKE) && ins->operand_count >= 1u) {
                        uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                        if (cid < nfuncs && cid != fi) {
                            ext_call_count[cid]++;
                        }
                    }
                }
            }
        }

        bool any_specialized = false;
        for (uint32_t caller_fi = 0u; caller_fi < nfuncs; ++caller_fi) {
            if (!mod->funcs.data[caller_fi].is_defined ||
                !is_live[caller_fi] ||
                mod->funcs.data[caller_fi].blocks.len == 0u ||
                mod->funcs.data[caller_fi].naked_asm != NULL) {
                continue;
            }
            uint32_t caller_closure_mask = 0u;
            uint32_t caller_closure_fids[SPEC_MAX_TRACKED_PARAMS];
            memset(caller_closure_fids, 0, sizeof(caller_closure_fids));
            for (uint32_t ci = 0u; ci < n_clones; ++ci) {
                if (clones[ci].clone_fi == caller_fi && clones[ci].closure_bound_mask != 0u) {
                    caller_closure_mask = clones[ci].closure_bound_mask;
                    memcpy(caller_closure_fids, clones[ci].bound_fids, sizeof(caller_closure_fids));
                    break;
                }
            }
            bool *caller_non_esc = NULL;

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
                        (param_called[callee_fi] == 0u && closure_param_called[callee_fi] == 0u)) {
                        continue;
                    }
                    const PirFunction *callee = &mod->funcs.data[callee_fi];
                    if (ins->operand_count != 1u + callee->param_count) continue;
                    uint32_t callee_live = fn_live_inst_count(callee);
                    bool single_internal_dead =
                        (callee->linkage == PIR_LINK_INTERNAL &&
                         !is_addr_taken[callee_fi] &&
                         ext_call_count[callee_fi] == 1u);
                    uint32_t eff_max_insts = max_fn_insts;
                    if (single_internal_dead && eff_max_insts < 1200u) {
                        eff_max_insts = 1200u;
                    }
                    if (wide_o3 && callee_live > eff_max_insts &&
                        callee_live <= max_fn_insts_hi &&
                        ext_call_count[callee_fi] <= 4u) {
                        if (loop_fnptr_use[callee_fi] == 0) {
                            loop_fnptr_use[callee_fi] = fn_has_fnptr_use_in_loop(
                                mod, callee, param_called[callee_fi],
                                closure_param_called[callee_fi],
                                param_called, closure_param_called, nfuncs, ptr_bytes) ? 1 : -1;
                        }
                        if (loop_fnptr_use[callee_fi] > 0) {
                            eff_max_insts = max_fn_insts_hi;
                        }
                    }
                    if (!fn_can_clone_for_spec(mod, callee_fi, eff_max_insts)) continue;

                    uint32_t bound_mask         = 0u;
                    uint32_t closure_bound_mask = 0u;
                    uint32_t const_bound_mask   = 0u;
                    uint32_t bound_fids[SPEC_MAX_TRACKED_PARAMS];
                    uint64_t bound_cvals[SPEC_MAX_TRACKED_PARAMS];
                    memset(bound_fids, 0, sizeof(bound_fids));
                    memset(bound_cvals, 0, sizeof(bound_cvals));
                    uint32_t lim = callee->param_count < SPEC_MAX_TRACKED_PARAMS
                                   ? callee->param_count : SPEC_MAX_TRACKED_PARAMS;
                    for (uint32_t k = 0u; k < lim; ++k) {
                        const PirParamDecl *pd = &callee->params[k];
                        const PirOperand *arg = &ins->operands[1u + k];

                        if ((param_called[callee_fi] & (1u << k)) != 0u) {
                            if (pd->type.kind == PIR_TYPE_SCALAR &&
                                pd->type.u.scalar == PIR_SCALAR_PTR &&
                                pd->type.addrspace == 0u &&
                                pd->abi_kind == PIR_PARAM_NORMAL &&
                                pd->abi_byval_size == 0u && pd->abi_stack_align == 0u &&
                                !pd->abi_force_stack && pd->abi_group_words <= 1u &&
                                arg->call_abi == PIR_PARAM_NORMAL && arg->call_byval_size == 0u &&
                                arg->call_stack_align == 0u && !arg->call_force_stack &&
                                arg->call_group_words <= 1u) {
                                PirOperand sym;
                                uint32_t tfid = PIR_INVALID_ID;
                                if (resolve_const_sym_operand(mod, caller, *arg, true, &sym, &tfid)) {
                                    bool sig_ok = true;
                                    if ((direct_called[callee_fi] & (1u << k)) != 0u) {
                                        sig_ok = false;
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
                                    }
                                    if (sig_ok) {
                                        bound_mask |= (1u << k);
                                        bound_fids[k] = tfid;
                                        continue;
                                    }
                                }
                            }
                        }

                        /* Closure pointer parameter specialization (normal ptr or byval slot). */
                        if ((closure_param_called[callee_fi] & (1u << k)) != 0u &&
                            pd->type.kind == PIR_TYPE_SCALAR &&
                            pd->type.u.scalar == PIR_SCALAR_PTR &&
                            pd->type.addrspace == 0u &&
                            (pd->abi_byval_size == 0u || pd->abi_byval_size >= (uint64_t)ptr_bytes)) {
                            PirPtrInfo api = pir_alias_decompose(caller, *arg, ptr_bytes);
                            uint32_t tfid = PIR_INVALID_ID;
                            bool is_byval = (pd->abi_byval_size > 0u);
                            if ((api.kind == PIR_PTR_PARAM || api.kind == PIR_PTR_PARAM_NOALIAS) &&
                                api.obj_id < SPEC_MAX_TRACKED_PARAMS &&
                                api.has_offset && api.offset == 0 &&
                                (caller_closure_mask & (1u << api.obj_id)) != 0u) {
                                bool alias_dup = false;
                                if (!is_byval) {
                                    for (uint32_t m = 0u; m < callee->param_count; ++m) {
                                        if (m == k || callee->params[m].abi_byval_size > 0u) continue;
                                        PirPtrInfo mpi = pir_alias_decompose(caller, ins->operands[1u + m],
                                                                             ptr_bytes);
                                        if ((mpi.kind == PIR_PTR_PARAM ||
                                             mpi.kind == PIR_PTR_PARAM_NOALIAS) &&
                                            mpi.obj_id == api.obj_id) {
                                            alias_dup = true;
                                            break;
                                        }
                                    }
                                }
                                if (!alias_dup) {
                                    tfid = caller_closure_fids[api.obj_id];
                                }
                            } else if (api.kind == PIR_PTR_ALLOCA && api.has_offset &&
                                       api.offset == 0 && api.obj_id < caller->insts.len &&
                                       caller->insts.data[api.obj_id].op == PIR_OP_ALLOCA_PTR) {
                                if (!caller_non_esc) {
                                    ClosureCallerEscCtx ectx;
                                    ectx.closure_param_ro = closure_param_ro;
                                    ectx.nfuncs_ro        = nfuncs;
                                    ectx.clones           = clones;
                                    ectx.n_clones         = n_clones;
                                    ectx.ptr_bytes        = ptr_bytes;
                                    caller_non_esc = pir_fn_find_nonescaping_allocas(
                                        mod, caller, true, closure_caller_alloca_filter,
                                        &ectx, NULL);
                                }
                                bool esc_ok = is_byval || caller_non_esc[api.obj_id];
                                if (esc_ok && !is_byval) {
                                    for (uint32_t m = 0u; m < callee->param_count; ++m) {
                                        if (m == k || callee->params[m].abi_byval_size > 0u) continue;
                                        PirPtrInfo mpi = pir_alias_decompose(caller, ins->operands[1u + m],
                                                                             ptr_bytes);
                                        if (mpi.kind == PIR_PTR_ALLOCA && mpi.obj_id == api.obj_id) {
                                            esc_ok = false;
                                            break;
                                        }
                                    }
                                }
                                if (esc_ok) {
                                    tfid = find_alloca_closure_fn_sym(
                                        mod, caller, bi, j, api.obj_id, caller_non_esc,
                                        caller_closure_mask, caller_closure_fids, ptr_bytes, 0u);
                                }
                            }

                            if (tfid != PIR_INVALID_ID && tfid < mod->funcs.len) {
                                bool sig_ok = true;
                                if ((closure_direct_called[callee_fi] & (1u << k)) != 0u) {
                                    sig_ok = false;
                                    for (uint32_t cbi = 0u; cbi < callee->blocks.len && !sig_ok; ++cbi) {
                                        const PirBlock *cblk = &callee->blocks.data[cbi];
                                        for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                                            const PirInst *cins = &callee->insts.data[cblk->insts.data[cj]];
                                            if ((cins->op == PIR_OP_CALL_INDIRECT ||
                                                 cins->op == PIR_OP_TAILCALL_INDIRECT) &&
                                                cins->operand_count >= 1u &&
                                                cins->sig_id < mod->sigs.len &&
                                                val_origin_closure_param_load(callee, cins->operands[0],
                                                                              ptr_bytes) == k &&
                                                pir_sig_matches_callee(&mod->sigs.data[cins->sig_id],
                                                                       &mod->funcs.data[tfid])) {
                                                sig_ok = true;
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (sig_ok) {
                                    closure_bound_mask |= (1u << k);
                                    bound_fids[k] = tfid;
                                }
                            }
                        }
                    }
                    if (bound_mask == 0u && closure_bound_mask == 0u) continue;

                    /* On low-fanout call sites (<= 2 callers at -O2/-O3, or <= 4 small at -O3),
                     * co-specialize compile-time constant integer arguments alongside the bound
                     * function pointer (e.g. fixed element/secret size). */
                    if (ext_call_count[callee_fi] <= 2u ||
                        (o3 && ext_call_count[callee_fi] <= 4u && callee_live <= 256u)) {
                        for (uint32_t k = 0u; k < lim; ++k) {
                            if (((bound_mask | closure_bound_mask) & (1u << k)) != 0u) continue;
                            const PirParamDecl *pd = &callee->params[k];
                            const PirOperand *arg  = &ins->operands[1u + k];
                            uint32_t pbits = pir_scalar_int_bits(pd->type);
                            if (pbits == 0u || pbits > 64u) continue;
                            if (pd->abi_kind != PIR_PARAM_NORMAL || pd->abi_byval_size != 0u ||
                                pd->abi_stack_align != 0u || pd->abi_force_stack ||
                                pd->abi_group_words > 1u ||
                                arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u ||
                                arg->call_stack_align != 0u || arg->call_force_stack ||
                                arg->call_group_words > 1u) {
                                continue;
                            }
                            uint64_t raw = 0u;
                            if (!pir_op_const_int(caller, *arg, &raw)) continue;
                            uint64_t cval = raw & pir_mask_bits(pbits);
                            if (!fn_const_param_selfrec_ok(mod, callee_fi, k, pbits, cval)) {
                                continue;
                            }
                            const_bound_mask |= (1u << k);
                            bound_cvals[k] = cval;
                        }
                    }

                    /* Reuse an identical clone if already created. */
                    uint32_t clone_fi = PIR_INVALID_ID;
                    uint32_t any_mask = bound_mask | closure_bound_mask;
                    for (uint32_t ci = 0u; ci < n_clones; ++ci) {
                        if (clones[ci].orig_fi == callee_fi &&
                            clones[ci].bound_mask == bound_mask &&
                            clones[ci].closure_bound_mask == closure_bound_mask &&
                            clones[ci].const_bound_mask == const_bound_mask) {
                            bool same = true;
                            for (uint32_t k = 0u; k < SPEC_MAX_TRACKED_PARAMS; ++k) {
                                if ((any_mask & (1u << k)) != 0u &&
                                    clones[ci].bound_fids[k] != bound_fids[k]) {
                                    same = false;
                                    break;
                                }
                                if ((const_bound_mask & (1u << k)) != 0u &&
                                    clones[ci].bound_cvals[k] != bound_cvals[k]) {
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
                        if (n_clones >= clones_cap ||
                            (!single_internal_dead &&
                             (net_clones >= max_clones ||
                              total_cloned_insts + callee_live > max_total_insts))) {
                            continue;
                        }
                        uint32_t c_insts = callee_live;
                        const char *cname = make_unique_spec_name(mod, callee->name, &spec_seq);
                        clone_fi = clone_func_for_spec(mod, callee_fi, cname);
                        /* Re-fetch pointers after mod->funcs push! */
                        PirFunction *cfn = &mod->funcs.data[clone_fi];
                        PirValueId bound_av[SPEC_MAX_TRACKED_PARAMS];
                        PirValueId bound_cv[SPEC_MAX_TRACKED_PARAMS];
                        for (uint32_t k = 0u; k < SPEC_MAX_TRACKED_PARAMS; ++k) {
                            bound_av[k] = PIR_INVALID_ID;
                            bound_cv[k] = PIR_INVALID_ID;
                        }

                        if (bound_mask != 0u || const_bound_mask != 0u) {
                            uint32_t old_nvals = cfn->values.len;
                            PirValueId *alias = (PirValueId *)malloc((size_t)old_nvals * sizeof(PirValueId));
                            if (!alias) abort();
                            for (uint32_t v = 0u; v < old_nvals; ++v) alias[v] = PIR_INVALID_ID;
                            uint32_t ins_pos = 0u;
                            for (uint32_t k = 0u; k < lim; ++k) {
                                if ((bound_mask & (1u << k)) != 0u) {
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
                                } else if ((const_bound_mask & (1u << k)) != 0u) {
                                    PirType pty = cfn->params[k].type;
                                    PirValueId cv = pir_fn_new_val(mod, cfn, "spec_c",
                                                                   pty, 0u, PIR_INVALID_ID, 0u);
                                    PirInst ci_inst = pir_make_inst(PIR_OP_CONST, pty,
                                                                    cfn->src_line, 0u);
                                    ci_inst.operand_count = 1u;
                                    ci_inst.operands      = pir_alloc_ops(mod, 1u);
                                    ci_inst.operands[0]   = pir_op_imm_i(bound_cvals[k], false, pty);
                                    ci_inst.results[0]    = cv;
                                    pir_block_insert_inst_at(cfn, 0u, ins_pos++, ci_inst);
                                    PirValueId pv = cfn->params[k].val_id;
                                    if (pv < old_nvals) alias[pv] = cv;
                                    bound_cv[k] = cv;
                                }
                            }
                            pir_fn_apply_val_alias(cfn, alias, old_nvals);
                            free(alias);
                        }

                        /* For closure-bound params, keep the param intact (for env ptr at
                         * +ptr_bytes) and replace only offset-0 load.ptr / inttoptr(load.iptr)
                         * with `addr @fn_sym` in-place. */
                        if (closure_bound_mask != 0u) {
                            for (uint32_t cbi = 0u; cbi < cfn->blocks.len; ++cbi) {
                                const PirBlock *cblk = &cfn->blocks.data[cbi];
                                for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                                    PirInst *cins = &cfn->insts.data[cblk->insts.data[cj]];
                                    uint32_t cpk = UINT32_MAX;
                                    if (cins->op == PIR_OP_LOAD &&
                                        cins->results[0] != PIR_INVALID_ID &&
                                        (cins->flags & PIR_FLAG_VOLATILE) == 0u &&
                                        cins->ty.kind == PIR_TYPE_SCALAR &&
                                        cins->ty.u.scalar == PIR_SCALAR_PTR &&
                                        cins->ty.addrspace == 0u &&
                                        cins->operand_count >= 1u) {
                                        PirPtrInfo lpi = pir_alias_decompose(cfn, cins->operands[0],
                                                                             ptr_bytes);
                                        if ((lpi.kind == PIR_PTR_PARAM ||
                                             lpi.kind == PIR_PTR_PARAM_NOALIAS) &&
                                            lpi.obj_id < SPEC_MAX_TRACKED_PARAMS &&
                                            lpi.has_offset && lpi.offset == 0 &&
                                            (closure_bound_mask & (1u << lpi.obj_id)) != 0u) {
                                            cpk = lpi.obj_id;
                                        }
                                    } else if (cins->op == PIR_OP_INTTOPTR &&
                                               cins->results[0] != PIR_INVALID_ID &&
                                               cins->ty.kind == PIR_TYPE_SCALAR &&
                                               cins->ty.u.scalar == PIR_SCALAR_PTR &&
                                               cins->ty.addrspace == 0u &&
                                               cins->operand_count == 1u) {
                                        uint32_t lpk = val_is_offset0_param_load(
                                            cfn, cins->operands[0], ptr_bytes);
                                        if (lpk < SPEC_MAX_TRACKED_PARAMS &&
                                            (closure_bound_mask & (1u << lpk)) != 0u) {
                                            cpk = lpk;
                                        }
                                    }
                                    if (cpk != UINT32_MAX) {
                                        uint32_t tfid = bound_fids[cpk];
                                        cins->op            = PIR_OP_ADDR;
                                        cins->ty            = pir_type_scalar(PIR_SCALAR_PTR);
                                        cins->flags         = PIR_FLAG_NONE;
                                        cins->align         = 0u;
                                        cins->imm_u64       = 0u;
                                        cins->sig_id        = PIR_INVALID_ID;
                                        cins->operand_count = 1u;
                                        cins->operands      = pir_alloc_ops(mod, 1u);
                                        cins->operands[0]   = pir_op_sym_func(
                                            mod->funcs.data[tfid].name, tfid);
                                    }
                                }
                            }
                        }

                        /* Redirect self-recursive calls inside the clone that preserve the bound callbacks. */
                        bool *cfn_non_esc = NULL;
                        bool has_unmatched_self_rec = false;
                        for (uint32_t cbi = 0u; cbi < cfn->blocks.len; ++cbi) {
                            const PirBlock *cblk = &cfn->blocks.data[cbi];
                            for (uint32_t cj = 0u; cj < cblk->insts.len; ++cj) {
                                PirInst *cins = &cfn->insts.data[cblk->insts.data[cj]];
                                if (cins->op == PIR_OP_INVOKE && cins->operand_count >= 1u) {
                                    if (pir_mod_find_func(mod, &cins->operands[0]) == callee_fi) {
                                        has_unmatched_self_rec = true;
                                    }
                                    continue;
                                }
                                if (cins->op != PIR_OP_CALL && cins->op != PIR_OP_TAILCALL) {
                                    continue;
                                }
                                if (cins->operand_count < 1u ||
                                    pir_mod_find_func(mod, &cins->operands[0]) != callee_fi) {
                                    continue;
                                }
                                if (cins->sig_id != PIR_INVALID_ID ||
                                    cins->operand_count != 1u + cfn->param_count) {
                                    has_unmatched_self_rec = true;
                                    continue;
                                }
                                bool all_match = true;
                                for (uint32_t k = 0u; k < lim; ++k) {
                                    if ((bound_mask & (1u << k)) != 0u) {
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
                                    } else if ((closure_bound_mask & (1u << k)) != 0u) {
                                        PirPtrInfo rpi = pir_alias_decompose(
                                            cfn, cins->operands[1u + k], ptr_bytes);
                                        bool cmatch = false;
                                        if ((rpi.kind == PIR_PTR_PARAM ||
                                             rpi.kind == PIR_PTR_PARAM_NOALIAS) &&
                                            rpi.obj_id == k && rpi.has_offset && rpi.offset == 0) {
                                            cmatch = true;
                                        } else if (rpi.kind == PIR_PTR_ALLOCA &&
                                                   rpi.has_offset && rpi.offset == 0 &&
                                                   rpi.obj_id < cfn->insts.len &&
                                                   cfn->insts.data[rpi.obj_id].op == PIR_OP_ALLOCA_PTR) {
                                            bool rec_byval = (cfn->params[k].abi_byval_size > 0u);
                                            if (!cfn_non_esc) {
                                                ClosureCallerEscCtx cectx;
                                                cectx.closure_param_ro = closure_param_ro;
                                                cectx.nfuncs_ro        = nfuncs;
                                                cectx.clones           = clones;
                                                cectx.n_clones         = n_clones;
                                                cectx.ptr_bytes        = ptr_bytes;
                                                cfn_non_esc = pir_fn_find_nonescaping_allocas(
                                                    mod, cfn, true, closure_caller_alloca_filter,
                                                    &cectx, NULL);
                                            }
                                            bool rec_esc_ok = rec_byval || cfn_non_esc[rpi.obj_id];
                                            if (rec_esc_ok && !rec_byval) {
                                                for (uint32_t m = 0u; m < cfn->param_count; ++m) {
                                                    if (m == k || cfn->params[m].abi_byval_size > 0u) continue;
                                                    PirPtrInfo mpi = pir_alias_decompose(
                                                        cfn, cins->operands[1u + m], ptr_bytes);
                                                    if (mpi.kind == PIR_PTR_ALLOCA &&
                                                        mpi.obj_id == rpi.obj_id) {
                                                        rec_esc_ok = false;
                                                        break;
                                                    }
                                                }
                                            }
                                            if (rec_esc_ok) {
                                                uint32_t rtf = find_alloca_closure_fn_sym(
                                                    mod, cfn, cbi, cj, rpi.obj_id, cfn_non_esc,
                                                    closure_bound_mask, bound_fids, ptr_bytes, 0u);
                                                if (rtf == bound_fids[k]) cmatch = true;
                                            }
                                        }
                                        if (!cmatch) {
                                            all_match = false;
                                            break;
                                        }
                                    } else if ((const_bound_mask & (1u << k)) != 0u) {
                                        uint32_t pbits = pir_scalar_int_bits(cfn->params[k].type);
                                        uint64_t rraw = 0u;
                                        if (!(cins->operands[1u + k].kind == PIR_OPER_VAL &&
                                              cins->operands[1u + k].u.val == bound_cv[k]) &&
                                            !(pbits > 0u &&
                                              pir_op_const_int(cfn, cins->operands[1u + k], &rraw) &&
                                              (rraw & pir_mask_bits(pbits)) == bound_cvals[k])) {
                                            all_match = false;
                                            break;
                                        }
                                    }
                                }
                                if (all_match) {
                                    cins->operands[0] = pir_op_sym_func(cfn->name, clone_fi);
                                } else {
                                    has_unmatched_self_rec = true;
                                }
                            }
                        }
                        free(cfn_non_esc);

                        (void)devirtualize_func_indirect_calls(mod, cfn);

                        SpecCloneEntry *ce = &clones[n_clones++];
                        ce->orig_fi            = callee_fi;
                        ce->bound_mask         = bound_mask;
                        ce->closure_bound_mask = closure_bound_mask;
                        ce->const_bound_mask   = const_bound_mask;
                        memcpy(ce->bound_fids, bound_fids, sizeof(bound_fids));
                        memcpy(ce->bound_cvals, bound_cvals, sizeof(bound_cvals));
                        ce->clone_fi           = clone_fi;
                        if (!single_internal_dead || has_unmatched_self_rec) {
                            net_clones++;
                            total_cloned_insts += c_insts;
                        }
                    }

                    /* Redirect call site in caller to the specialized clone. */
                    PirFunction *mcaller = &mod->funcs.data[caller_fi];
                    PirInst *mins = &mcaller->insts.data[iid];
                    mins->operands[0] = pir_op_sym_func(mod->funcs.data[clone_fi].name, clone_fi);
                    any_specialized = true;
                    changed = true;
                }
            }
            free(caller_non_esc);
        }

        free(is_live);
        free(is_addr_taken);
        free(ext_call_count);
        free(loop_fnptr_use);
        free(direct_called);
        free(param_called);
        free(closure_param_ro);
        free(closure_direct_called);
        free(closure_param_called);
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
    bool       *param_can_null;
    bool       *param_has_null;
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
    free(st->param_can_null);
    free(st->param_has_null);
    free(st->param_no_drop);
    free(st->drop);
    memset(st, 0, sizeof(*st));
}

static bool arg_is_const_null_ptr(const PirFunction *caller, PirOperand arg) {
    if (op_is_const_null_ptr(caller, arg)) return true;
    if (arg.kind == PIR_OPER_IMM_INT && arg.u.imm_int.lo == 0u &&
        arg.u.imm_int.hi == 0u && !arg.u.imm_int.is_negative) {
        return true;
    }
    return false;
}

static bool ipa_params_uniform_pass(PirModule *mod) {
    uint32_t nfuncs = mod->funcs.len;
    if (nfuncs == 0u) return false;
    bool *is_addr_taken = build_addr_taken_map(mod);
    bool *is_live       = compute_live_funcs(mod, is_addr_taken);
    bool overall_changed = false;

    IpaFnState *states = (IpaFnState *)calloc(nfuncs, sizeof(IpaFnState));
    if (!states) abort();

    for (uint32_t round = 0u; round < 8u; ++round) {
        bool any_cand = false;
        /* 1. Identify candidate functions and analyze parameter uses in O(I). */
        for (uint32_t fi = 0u; fi < nfuncs; ++fi) {
            PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || !is_live[fi] || fn->blocks.len == 0u || fn->naked_asm != NULL ||
                fn->linkage != PIR_LINK_INTERNAL || fn->is_variadic ||
                fn->dbg_id != PIR_INVALID_ID ||
                (fn->attrs & PIR_FATTR_NAKED) != 0u ||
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
            st->cand           = true;
            st->sites_ok       = true;
            st->orig_np        = np;
            st->param_dead     = (bool *)calloc(np, sizeof(bool));
            st->param_can_c    = (bool *)calloc(np, sizeof(bool));
            st->param_has_c    = (bool *)calloc(np, sizeof(bool));
            st->param_cval     = (uint64_t *)calloc(np, sizeof(uint64_t));
            st->param_can_sym  = (bool *)calloc(np, sizeof(bool));
            st->param_has_sym  = (bool *)calloc(np, sizeof(bool));
            st->param_sym      = (PirOperand *)calloc(np, sizeof(PirOperand));
            st->param_can_null = (bool *)calloc(np, sizeof(bool));
            st->param_has_null = (bool *)calloc(np, sizeof(bool));
            st->param_no_drop  = (bool *)calloc(np, sizeof(bool));
            uint32_t *self_pass_uses = (uint32_t *)calloc(np, sizeof(uint32_t));
            if (!st->param_dead || !st->param_can_c || !st->param_has_c || !st->param_cval ||
                !st->param_can_sym || !st->param_has_sym || !st->param_sym ||
                !st->param_can_null || !st->param_has_null ||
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
                bool is_ptr0 = (!st->param_dead[k] &&
                                fn->params[k].type.kind == PIR_TYPE_SCALAR &&
                                fn->params[k].type.u.scalar == PIR_SCALAR_PTR &&
                                fn->params[k].type.addrspace == 0u);
                st->param_can_sym[k]  = is_ptr0;
                st->param_can_null[k] = is_ptr0;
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
                    if (!is_live[ci]) {
                        for (uint32_t k = 0u; k < np; ++k) {
                            const PirOperand *arg = &ins->operands[1u + k];
                            if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u ||
                                arg->call_stack_align != 0u || arg->call_force_stack ||
                                arg->call_group_words > 1u || pir_op_is_tls_sym(mod, arg)) {
                                st->param_no_drop[k]  = true;
                                st->param_can_c[k]    = false;
                                st->param_can_sym[k]  = false;
                                st->param_can_null[k] = false;
                            }
                        }
                        continue;
                    }
                    st->total_calls++;
                    if (ci != fi) st->non_self_calls++;

                    for (uint32_t k = 0u; k < np; ++k) {
                        const PirOperand *arg = &ins->operands[1u + k];
                        if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u ||
                            arg->call_stack_align != 0u || arg->call_force_stack ||
                            arg->call_group_words > 1u || pir_op_is_tls_sym(mod, arg)) {
                            st->param_no_drop[k]  = true;
                            st->param_can_c[k]    = false;
                            st->param_can_sym[k]  = false;
                            st->param_can_null[k] = false;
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
                        if (st->param_can_null[k]) {
                            if (arg_is_const_null_ptr(caller, *arg)) {
                                st->param_has_null[k] = true;
                            } else if (ci == fi && arg->kind == PIR_OPER_VAL &&
                                       arg->u.val == fn->params[k].val_id) {
                                /* Self-recursive pass-through preserves invariance. */
                            } else {
                                st->param_can_null[k] = false;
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
                bool do_null  = (st->non_self_calls > 0u && st->param_can_null[k] && st->param_has_null[k]);
                if (st->param_dead[k] || do_const || do_sym || do_null) {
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
                } else if (st->param_can_null[k] && st->param_has_null[k]) {
                    PirType pty = fn->params[k].type;
                    PirInst ci_inst = pir_make_inst(PIR_OP_CONST, pty, fn->src_line, 0u);
                    ci_inst.operand_count = 1u;
                    ci_inst.operands      = pir_alloc_ops(mod, 1u);
                    ci_inst.operands[0]   = pir_op_imm_i(0u, false, pty);
                    ci_inst.results[0]    = pv;
                    pir_block_insert_inst_at(fn, 0u, ins_pos++, ci_inst);
                    if (pv < fn->values.len) {
                        fn->values.data[pv].param_index = 0u;
                    }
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
    free(is_live);
    free(is_addr_taken);
    return overall_changed;
}

/* =========================================================================
 * IPA-CP Constant-Argument Cloning (__pir_cp_)
 * =========================================================================
 * Bounded, deterministic cloning of medium-sized internal functions whose
 * heterogeneous constant arguments (integers or NULL pointers) directly
 * control branches, switches, selects, divisions, remainders, or multiplies.
 * Clones retain the original signature with specialized constants aliased in
 * the entry block so the follow-up uniform IPA pass cleanly drops the dead
 * parameters and compacts matching call sites.
 */

#define CP_MAX_PARAMS           16u
#define CP_MAX_CLONES_PER_FN    3u
#define CP_MAX_CLONES_PER_FN_SW 4u
#define CP_MAX_TOTAL_CLONES     24u
#define CP_MAX_CLONED_INSTS     4096u
#define CP_MIN_FN_INSTS         20u
#define CP_MAX_FN_INSTS         800u
#define CP_MAX_FN_INSTS_SW      1024u
#define CP_MAX_FN_BLOCKS        128u
#define CP_MAX_FN_BLOCKS_SW     160u
#define CP_MAX_SIGS_PER_FN      32u

static uint32_t cp_popcount16(uint16_t x) {
    uint32_t c = 0u;
    while (x != 0u) {
        x = (uint16_t)(x & (uint16_t)(x - 1u));
        c++;
    }
    return c;
}

static const char *make_unique_cp_name(PirModule *mod, const char *base, uint32_t *seq_io) {
    if (!base) base = "fn";
    if (pir_sym_is_raw(base)) base++;
    char buf[256];
    for (;;) {
        uint32_t seq = (*seq_io)++;
        snprintf(buf, sizeof(buf), "%.180s__pir_cp_%u", base, seq);
        if (!mod_symbol_name_exists(mod, buf, true)) {
            return pir_arena_strdup(&mod->arena, buf);
        }
    }
}

/* Compute bitmask of normal-ABI integer/ptr parameters that directly control
 * control-flow (BR/SWITCH/SELECT) or expensive integer ops (DIV/REM/MUL).
 * Also outputs `switch_mask_out` for parameters directly driving a PIR_OP_SWITCH. */
static uint16_t compute_constprop_useful_params(const PirFunction *fn, uint16_t *switch_mask_out) {
    if (switch_mask_out) *switch_mask_out = 0u;
    uint32_t np = fn->param_count;
    if (np == 0u || np > CP_MAX_PARAMS || fn->values.len == 0u) return 0u;

    uint16_t elig_mask = 0u;
    for (uint32_t k = 0u; k < np; ++k) {
        const PirParamDecl *pd = &fn->params[k];
        if (pd->abi_kind != PIR_PARAM_NORMAL || pd->abi_byval_size != 0u ||
            pd->abi_stack_align != 0u || pd->abi_force_stack || pd->abi_group_words > 1u) {
            continue;
        }
        uint32_t pbits = pir_scalar_int_bits(pd->type);
        bool is_int = (pbits > 0u && pbits <= 64u);
        bool is_ptr = (pd->type.kind == PIR_TYPE_SCALAR &&
                       pd->type.u.scalar == PIR_SCALAR_PTR &&
                       pd->type.addrspace == 0u);
        if ((is_int || is_ptr) && pd->val_id < fn->values.len) {
            elig_mask |= (uint16_t)(1u << k);
        }
    }
    if (elig_mask == 0u) return 0u;

    uint32_t nvals = fn->values.len;
    uint16_t *raw_pmask = (uint16_t *)calloc(nvals, sizeof(uint16_t));
    uint16_t *cmp_pmask = (uint16_t *)calloc(nvals, sizeof(uint16_t));
    if (!raw_pmask || !cmp_pmask) abort();

    for (uint32_t k = 0u; k < np; ++k) {
        if ((elig_mask & (1u << k)) != 0u) {
            raw_pmask[fn->params[k].val_id] = (uint16_t)(1u << k);
        }
    }

    for (uint32_t pass = 0u; pass < 3u; ++pass) {
        bool prop = false;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                PirValueId rv = ins->results[0];
                if (rv == PIR_INVALID_ID || rv >= nvals) continue;

                uint16_t nr = raw_pmask[rv];
                uint16_t nc = cmp_pmask[rv];

                if ((ins->op == PIR_OP_COPY || ins->op == PIR_OP_TRUNC ||
                     ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT ||
                     ins->op == PIR_OP_BITCAST || ins->op == PIR_OP_PTRTOINT ||
                     ins->op == PIR_OP_INTTOPTR) &&
                    ins->operand_count == 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals) {
                    nr |= raw_pmask[ins->operands[0].u.val];
                    nc |= cmp_pmask[ins->operands[0].u.val];
                } else if ((ins->op == PIR_OP_AND || ins->op == PIR_OP_OR ||
                            ins->op == PIR_OP_XOR || ins->op == PIR_OP_ADD ||
                            ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL ||
                            ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR ||
                            ins->op == PIR_OP_SAR) &&
                           ins->operand_count == 2u) {
                    uint16_t r0 = (ins->operands[0].kind == PIR_OPER_VAL &&
                                   ins->operands[0].u.val < nvals)
                                  ? raw_pmask[ins->operands[0].u.val] : 0u;
                    uint16_t r1 = (ins->operands[1].kind == PIR_OPER_VAL &&
                                   ins->operands[1].u.val < nvals)
                                  ? raw_pmask[ins->operands[1].u.val] : 0u;
                    uint16_t c0 = (ins->operands[0].kind == PIR_OPER_VAL &&
                                   ins->operands[0].u.val < nvals)
                                  ? cmp_pmask[ins->operands[0].u.val] : 0u;
                    uint16_t c1 = (ins->operands[1].kind == PIR_OPER_VAL &&
                                   ins->operands[1].u.val < nvals)
                                  ? cmp_pmask[ins->operands[1].u.val] : 0u;
                    if (r0 != 0u && pir_op_const_int(fn, ins->operands[1], NULL)) nr |= r0;
                    if (r1 != 0u && pir_op_const_int(fn, ins->operands[0], NULL)) nr |= r1;
                    if (ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) {
                        if (c0 != 0u && (c1 != 0u || pir_op_const_int(fn, ins->operands[1], NULL))) {
                            nc |= (uint16_t)(c0 | c1);
                        }
                        if (c1 != 0u && pir_op_const_int(fn, ins->operands[0], NULL)) {
                            nc |= c1;
                        }
                    }
                } else if (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U &&
                           ins->operand_count == 2u) {
                    uint16_t r0 = (ins->operands[0].kind == PIR_OPER_VAL &&
                                   ins->operands[0].u.val < nvals)
                                  ? raw_pmask[ins->operands[0].u.val] : 0u;
                    uint16_t r1 = (ins->operands[1].kind == PIR_OPER_VAL &&
                                   ins->operands[1].u.val < nvals)
                                  ? raw_pmask[ins->operands[1].u.val] : 0u;
                    bool k0 = pir_op_const_int(fn, ins->operands[0], NULL) ||
                              op_is_const_null_ptr(fn, ins->operands[0]);
                    bool k1 = pir_op_const_int(fn, ins->operands[1], NULL) ||
                              op_is_const_null_ptr(fn, ins->operands[1]);
                    if (r0 != 0u && k1) nc |= r0;
                    if (r1 != 0u && k0) nc |= r1;
                }

                if (nr != raw_pmask[rv] || nc != cmp_pmask[rv]) {
                    raw_pmask[rv] = nr;
                    cmp_pmask[rv] = nc;
                    prop = true;
                }
            }
        }
        if (!prop) break;
    }

    uint16_t useful = 0u;
    uint16_t sw_useful = 0u;
    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[bi];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_BR || ins->op == PIR_OP_SWITCH || ins->op == PIR_OP_SELECT) &&
                ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL &&
                ins->operands[0].u.val < nvals) {
                PirValueId v = ins->operands[0].u.val;
                uint16_t m = (uint16_t)(raw_pmask[v] | cmp_pmask[v]);
                useful |= m;
                if (ins->op == PIR_OP_SWITCH) {
                    sw_useful |= m;
                }
            } else if ((ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_DIV_U ||
                        ins->op == PIR_OP_REM_S || ins->op == PIR_OP_REM_U ||
                        ins->op == PIR_OP_MUL) &&
                       ins->operand_count >= 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    useful |= raw_pmask[ins->operands[0].u.val];
                }
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    useful |= raw_pmask[ins->operands[1].u.val];
                }
            }
        }
    }

    free(cmp_pmask);
    free(raw_pmask);
    if (switch_mask_out) *switch_mask_out = (uint16_t)(sw_useful & elig_mask);
    return (uint16_t)(useful & elig_mask);
}

/* Estimate reachable instruction count of `callee` after folding constant-bound
 * switches and branches for signature `(mask, vals)`. */
static uint32_t cp_estimate_folded_insts(const PirFunction *callee,
                                         uint16_t mask, const uint64_t *vals,
                                         bool *folded_switch_out) {
    if (folded_switch_out) *folded_switch_out = false;
    uint32_t nb = callee->blocks.len;
    uint32_t np = callee->param_count;
    if (nb == 0u || nb > CP_MAX_FN_BLOCKS_SW || np == 0u || np > CP_MAX_PARAMS) {
        return callee->insts.len;
    }

    bool     param_is_const[CP_MAX_PARAMS];
    uint64_t param_const[CP_MAX_PARAMS];
    for (uint32_t k = 0u; k < np; ++k) {
        if ((mask & (1u << k)) != 0u &&
            !(callee->params[k].type.kind == PIR_TYPE_SCALAR &&
              callee->params[k].type.u.scalar == PIR_SCALAR_PTR)) {
            param_is_const[k] = true;
            param_const[k]    = vals[k];
        } else {
            param_is_const[k] = false;
            param_const[k]    = 0u;
        }
    }

    uint8_t    *vis = (uint8_t *)calloc((size_t)nb, 1u);
    PirBlockId *wl  = (PirBlockId *)malloc((size_t)nb * sizeof(PirBlockId));
    if (!vis || !wl) abort();

    uint32_t qh = 0u, qt = 0u;
    vis[0] = 1u;
    wl[qt++] = 0u;
    bool folded_sw = false;

    while (qh < qt) {
        PirBlockId cb = wl[qh++];
        const PirBlock *blk = &callee->blocks.data[cb];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &callee->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint64_t tv = 0u;
        if (term->op == PIR_OP_SWITCH && term->operand_count >= 1u &&
            eval_callee_const_int(callee, term->operands[0], param_is_const, param_const,
                                  np, &tv, 0)) {
            uint32_t sbits = pir_scalar_int_bits(term->ty);
            uint64_t smask = (sbits > 0u && sbits <= 64u) ? pir_mask_bits(sbits) : UINT64_MAX;
            uint64_t sv = tv & smask;
            PirBlockId tgt = term->targets[0].target;
            for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
                const PirSwitchCase *sc = &term->switch_cases[k];
                uint64_t lo = sc->lo_lo & smask;
                uint64_t hi = sc->is_range ? (sc->hi_lo & smask) : lo;
                if (sv >= lo && sv <= hi) {
                    tgt = sc->target.target;
                    break;
                }
            }
            folded_sw = true;
            if (tgt < nb && !vis[tgt]) { vis[tgt] = 1u; wl[qt++] = tgt; }
            continue;
        }
        if (term->op == PIR_OP_BR && term->operand_count >= 1u &&
            eval_callee_const_int(callee, term->operands[0], param_is_const, param_const,
                                  np, &tv, 0)) {
            PirBlockId tgt = term->targets[tv != 0u ? 0u : 1u].target;
            if (tgt < nb && !vis[tgt]) { vis[tgt] = 1u; wl[qt++] = tgt; }
            continue;
        }
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId tgt = pir_inst_target_const(term, ti)->target;
            if (tgt < nb && !vis[tgt]) { vis[tgt] = 1u; wl[qt++] = tgt; }
        }
    }

    uint32_t est = 0u;
    for (uint32_t i = 0u; i < qt; ++i) {
        est += callee->blocks.data[wl[i]].insts.len;
    }
    free(wl);
    free(vis);
    if (folded_switch_out) *folded_switch_out = folded_sw;
    return (est > 0u && est < callee->insts.len) ? est : callee->insts.len;
}

typedef struct {
    uint32_t callee_fi;
    uint16_t mask;
    uint64_t vals[CP_MAX_PARAMS];
    uint32_t total_count;
    uint32_t non_cold_count;
    uint32_t in_loop_count;
    uint32_t first_order;
    uint32_t fn_insts;
    uint32_t est_insts;
    bool     folds_switch;
    uint32_t clone_fi;
} CpSigEntry;

typedef struct {
    uint16_t    useful_mask;
    uint32_t    existing_clones;
    uint32_t    total_ext_calls;
    bool        has_self_rec;
    bool        has_non_normal_site;
    bool        all_params_normal_abi;
    uint32_t    sig_count;
    CpSigEntry *sigs;
} CpFnInfo;

static int cmp_cp_sig_priority(const void *pa, const void *pb) {
    const CpSigEntry *a = (const CpSigEntry *)pa;
    const CpSigEntry *b = (const CpSigEntry *)pb;
    bool a_loop = (a->in_loop_count > 0u);
    bool b_loop = (b->in_loop_count > 0u);
    if (a_loop != b_loop) return a_loop ? -1 : 1;
    if (a->folds_switch != b->folds_switch) return a->folds_switch ? -1 : 1;
    if (a->in_loop_count != b->in_loop_count) {
        return (a->in_loop_count > b->in_loop_count) ? -1 : 1;
    }
    if (a->total_count != b->total_count) {
        return (a->total_count > b->total_count) ? -1 : 1;
    }
    uint32_t apc = cp_popcount16(a->mask);
    uint32_t bpc = cp_popcount16(b->mask);
    if (apc != bpc) return (apc > bpc) ? -1 : 1;
    if (a->est_insts != b->est_insts) {
        return (a->est_insts < b->est_insts) ? -1 : 1;
    }
    if (a->fn_insts != b->fn_insts) {
        return (a->fn_insts < b->fn_insts) ? -1 : 1;
    }
    if (a->callee_fi != b->callee_fi) {
        return (a->callee_fi < b->callee_fi) ? -1 : 1;
    }
    if (a->first_order != b->first_order) {
        return (a->first_order < b->first_order) ? -1 : 1;
    }
    return 0;
}

static int cmp_cp_chosen_match_order(const void *pa, const void *pb) {
    const CpSigEntry *a = (const CpSigEntry *)pa;
    const CpSigEntry *b = (const CpSigEntry *)pb;
    if (a->callee_fi != b->callee_fi) {
        return (a->callee_fi < b->callee_fi) ? -1 : 1;
    }
    uint32_t apc = cp_popcount16(a->mask);
    uint32_t bpc = cp_popcount16(b->mask);
    if (apc != bpc) return (apc > bpc) ? -1 : 1;
    if (a->first_order != b->first_order) {
        return (a->first_order < b->first_order) ? -1 : 1;
    }
    return 0;
}

static bool cp_call_arg_matches_const(const PirModule *mod, const PirFunction *caller,
                                      const PirOperand *arg, PirType pty,
                                      uint64_t expected_val) {
    if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u ||
        arg->call_stack_align != 0u || arg->call_force_stack ||
        arg->call_group_words > 1u || pir_op_is_tls_sym(mod, arg)) {
        return false;
    }
    if (arg->kind == PIR_OPER_VAL &&
        (arg->u.val >= caller->values.len ||
         !pir_type_eq(caller->values.data[arg->u.val].type, pty))) {
        return false;
    }
    if (pty.kind == PIR_TYPE_SCALAR && pty.u.scalar == PIR_SCALAR_PTR) {
        return expected_val == 0u && arg_is_const_null_ptr(caller, *arg);
    }
    uint32_t pbits = pir_scalar_int_bits(pty);
    uint64_t raw = 0u;
    if (pbits == 0u || pbits > 64u || !pir_op_const_int(caller, *arg, &raw)) {
        return false;
    }
    return (raw & pir_mask_bits(pbits)) == expected_val;
}

static bool cp_ascii_ieq_n(const char *s, const char *lit, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        unsigned char a = (unsigned char)s[i];
        unsigned char b = (unsigned char)lit[i];
        if (a == '\0') return false;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

static bool cp_name_is_cold_error(const char *name) {
    if (!name) return false;
    if (inline_fn_is_cold_error_name(name)) return true;
    if (pir_sym_is_raw(name)) name++;
    size_t len = strlen(name);
    for (size_t i = 0u; i < len; ++i) {
        if ((i + 5u <= len && cp_ascii_ieq_n(name + i, "error", 5u)) ||
            (i + 5u <= len && cp_ascii_ieq_n(name + i, "fatal", 5u)) ||
            (i + 5u <= len && cp_ascii_ieq_n(name + i, "panic", 5u)) ||
            (i + 7u <= len && cp_ascii_ieq_n(name + i, "warning", 7u)) ||
            (i + 6u <= len && cp_ascii_ieq_n(name + i, "assert", 6u)) ||
            (i + 7u <= len && cp_ascii_ieq_n(name + i, "fprintf", 7u))) {
            return true;
        }
        if (i + 3u <= len && cp_ascii_ieq_n(name + i, "err", 3u)) {
            bool prev_bound = (i == 0u || name[i - 1u] == '_' ||
                               (name[i] == 'E' && name[i - 1u] >= 'a' && name[i - 1u] <= 'z'));
            bool next_bound = (i + 3u == len || name[i + 3u] == '_' ||
                               (name[i + 3u] >= 'A' && name[i + 3u] <= 'Z'));
            if (prev_bound && next_bound) {
                return true;
            }
        }
    }
    return false;
}

static bool cp_fn_is_cold_error(const PirModule *mod, const PirFunction *fn,
                                uint32_t fi, const bool *is_noreturn) {
    if ((fn->attrs & PIR_FATTR_NORETURN) != 0u || (is_noreturn != NULL && is_noreturn[fi])) {
        return true;
    }
    if (inline_fn_is_cold_error_name(fn->name)) {
        return true;
    }
    bool is_fp_or_vec_ret =
        (fn->ret_type.kind == PIR_TYPE_VECTOR) ||
        (fn->ret_type.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(fn->ret_type.u.scalar));
    if (!is_fp_or_vec_ret && cp_name_is_cold_error(fn->name)) {
        return true;
    }
    /* Skip functions whose entry block directly invokes a cold error/noreturn routine. */
    if (fn->blocks.len > 0u) {
        const PirBlock *eb = &fn->blocks.data[0];
        for (uint32_t j = 0u; j < eb->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[eb->insts.data[j]];
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
                uint32_t tcid = pir_mod_find_func(mod, &ins->operands[0]);
                if (tcid < mod->funcs.len) {
                    const PirFunction *tf = &mod->funcs.data[tcid];
                    if ((tf->attrs & PIR_FATTR_NORETURN) != 0u ||
                        (is_noreturn != NULL && is_noreturn[tcid]) ||
                        inline_fn_is_cold_error_name(tf->name)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool ipa_constprop_clone(PirModule *mod, const PirTargetSpec *target) {
    if (!mod || mod->funcs.len == 0u) return false;
    if (target && target->caps.max_int_bits > 0u && target->caps.max_int_bits <= 16u) {
        return false;
    }

    uint32_t orig_nfuncs = mod->funcs.len;
    uint32_t existing_cp_clones = 0u;
    uint32_t existing_cp_insts  = 0u;
    for (uint32_t fi = 0u; fi < orig_nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->name && strstr(fn->name, "__pir_cp_") != NULL) {
            existing_cp_clones++;
            existing_cp_insts += fn->insts.len;
        }
    }
    if (existing_cp_clones >= CP_MAX_TOTAL_CLONES ||
        existing_cp_insts >= CP_MAX_CLONED_INSTS) {
        return false;
    }

    bool *is_addr_taken = build_addr_taken_map(mod);
    bool *is_live       = compute_live_funcs(mod, is_addr_taken);
    bool *is_noreturn   = compute_noreturn_funcs(mod);
    CpFnInfo *cand_info = (CpFnInfo *)calloc(orig_nfuncs, sizeof(CpFnInfo));
    if (!cand_info) abort();

    /* 1. Identify candidate callees and compute profitable parameter masks. */
    bool any_cand = false;
    for (uint32_t fi = 0u; fi < orig_nfuncs; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || !is_live[fi] || fn->linkage != PIR_LINK_INTERNAL ||
            is_addr_taken[fi] || fn->cabi_ret.kind != PIR_CABI_RET_NONE ||
            fn->param_count == 0u || fn->param_count > CP_MAX_PARAMS ||
            fn->insts.len < CP_MIN_FN_INSTS || fn->insts.len > CP_MAX_FN_INSTS_SW ||
            fn->blocks.len == 0u || fn->blocks.len > CP_MAX_FN_BLOCKS_SW) {
            continue;
        }
        if (fn->name && strstr(fn->name, "__pir_cp_") != NULL) continue;
        if (cp_fn_is_cold_error(mod, fn, fi, is_noreturn)) continue;
        if (!fn_can_clone_for_spec(mod, fi, CP_MAX_FN_INSTS_SW)) continue;

        /* Count any pre-existing clones derived from this function across rounds. */
        uint32_t prev_clones = 0u;
        if (fn->name) {
            const char *base = pir_sym_is_raw(fn->name) ? (fn->name + 1) : fn->name;
            size_t blen = strlen(base);
            if (blen > 180u) blen = 180u;
            for (uint32_t ofi = 0u; ofi < orig_nfuncs; ++ofi) {
                const PirFunction *ofn = &mod->funcs.data[ofi];
                if (!ofn->is_defined || !ofn->name) continue;
                const char *oname = pir_sym_is_raw(ofn->name) ? (ofn->name + 1) : ofn->name;
                if (strncmp(oname, base, blen) == 0 &&
                    strncmp(oname + blen, "__pir_cp_", 9u) == 0) {
                    prev_clones++;
                }
            }
        }
        uint16_t sw_mask = 0u;
        uint16_t umask = compute_constprop_useful_params(fn, &sw_mask);
        if (umask == 0u) continue;
        if ((fn->insts.len > CP_MAX_FN_INSTS || fn->blocks.len > CP_MAX_FN_BLOCKS) &&
            sw_mask == 0u) {
            continue;
        }
        uint32_t max_fn_clones = (sw_mask != 0u) ? CP_MAX_CLONES_PER_FN_SW : CP_MAX_CLONES_PER_FN;
        if (prev_clones >= max_fn_clones) continue;

        bool all_normal = true;
        for (uint32_t k = 0u; k < fn->param_count; ++k) {
            const PirParamDecl *pd = &fn->params[k];
            if (pd->abi_kind != PIR_PARAM_NORMAL || pd->abi_byval_size != 0u ||
                pd->abi_stack_align != 0u || pd->abi_force_stack || pd->abi_group_words > 1u) {
                all_normal = false;
                break;
            }
        }

        cand_info[fi].useful_mask           = umask;
        cand_info[fi].existing_clones       = prev_clones;
        cand_info[fi].all_params_normal_abi = all_normal;
        any_cand = true;
    }

    if (!any_cand) {
        free(cand_info);
        free(is_noreturn);
        free(is_live);
        free(is_addr_taken);
        return false;
    }

    /* 2. Collect distinct constant-argument signatures in deterministic (caller, block, inst) order. */
    uint32_t next_order = 0u;
    uint32_t total_sig_entries = 0u;
    uint8_t *blk_flags = NULL;
    uint32_t blk_flags_cap = 0u;
    for (uint32_t caller_fi = 0u; caller_fi < orig_nfuncs; ++caller_fi) {
        const PirFunction *caller = &mod->funcs.data[caller_fi];
        if (!caller->is_defined || !is_live[caller_fi] || caller->blocks.len == 0u) continue;

        bool caller_has_cand_call = false;
        for (uint32_t bi = 0u; bi < caller->blocks.len && !caller_has_cand_call; ++bi) {
            const PirBlock *blk = &caller->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &caller->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL ||
                     ins->op == PIR_OP_INVOKE) && ins->operand_count >= 1u) {
                    uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                    if (cid < orig_nfuncs && cand_info[cid].useful_mask != 0u) {
                        caller_has_cand_call = true;
                        break;
                    }
                }
            }
        }
        if (!caller_has_cand_call) continue;

        bool has_bflags = false;
        if (caller->blocks.len > 1u && caller->blocks.len <= 2048u) {
            has_bflags = analyze_caller_blocks(mod, caller, is_noreturn,
                                               &blk_flags, &blk_flags_cap, NULL);
        }
        bool caller_is_cold_fn = cp_fn_is_cold_error(mod, caller, caller_fi, is_noreturn);

        for (uint32_t bi = 0u; bi < caller->blocks.len; ++bi) {
            const PirBlock *blk = &caller->blocks.data[bi];
            uint8_t bf = (has_bflags && bi < blk_flags_cap) ? blk_flags[bi] : 0u;
            bool site_in_cold = caller_is_cold_fn || ((bf & INLINE_BLK_COLD) != 0u);
            bool site_in_loop = (!site_in_cold && ((bf & INLINE_BLK_IN_LOOP) != 0u));
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &caller->insts.data[blk->insts.data[j]];
                if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL &&
                     ins->op != PIR_OP_INVOKE) || ins->operand_count < 1u) {
                    continue;
                }
                uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                if (cid >= orig_nfuncs || cand_info[cid].useful_mask == 0u) continue;

                CpFnInfo *cfi = &cand_info[cid];
                const PirFunction *callee = &mod->funcs.data[cid];
                if (caller_fi == cid) {
                    cfi->has_self_rec = true;
                    continue;
                }
                cfi->total_ext_calls++;
                if (ins->op == PIR_OP_INVOKE || ins->sig_id != PIR_INVALID_ID ||
                    ins->unwind_lpad_id > 0u || ins->operand_count != 1u + callee->param_count) {
                    cfi->has_non_normal_site = true;
                    continue;
                }

                uint16_t smask = 0u;
                uint64_t svals[CP_MAX_PARAMS];
                memset(svals, 0, sizeof(svals));
                for (uint32_t k = 0u; k < callee->param_count; ++k) {
                    const PirOperand *arg = &ins->operands[1u + k];
                    if (arg->call_abi != PIR_PARAM_NORMAL || arg->call_byval_size != 0u ||
                        arg->call_stack_align != 0u || arg->call_force_stack ||
                        arg->call_group_words > 1u || pir_op_is_tls_sym(mod, arg)) {
                        cfi->has_non_normal_site = true;
                        continue;
                    }
                    if ((cfi->useful_mask & (1u << k)) == 0u) continue;
                    PirType pty = callee->params[k].type;
                    if (arg->kind == PIR_OPER_VAL &&
                        (arg->u.val >= caller->values.len ||
                         !pir_type_eq(caller->values.data[arg->u.val].type, pty))) {
                        continue;
                    }
                    if (pty.kind == PIR_TYPE_SCALAR && pty.u.scalar == PIR_SCALAR_PTR) {
                        if (arg_is_const_null_ptr(caller, *arg)) {
                            smask |= (uint16_t)(1u << k);
                            svals[k] = 0u;
                        }
                    } else {
                        uint32_t pbits = pir_scalar_int_bits(pty);
                        uint64_t raw = 0u;
                        if (pbits > 0u && pbits <= 64u && pir_op_const_int(caller, *arg, &raw)) {
                            smask |= (uint16_t)(1u << k);
                            svals[k] = raw & pir_mask_bits(pbits);
                        }
                    }
                }
                if (smask == 0u) continue;

                uint32_t found = UINT32_MAX;
                for (uint32_t si = 0u; si < cfi->sig_count; ++si) {
                    if (cfi->sigs[si].mask == smask &&
                        memcmp(cfi->sigs[si].vals, svals, sizeof(svals)) == 0) {
                        found = si;
                        break;
                    }
                }
                if (found != UINT32_MAX) {
                    cfi->sigs[found].total_count++;
                    if (!site_in_cold) cfi->sigs[found].non_cold_count++;
                    if (site_in_loop) cfi->sigs[found].in_loop_count++;
                } else if (cfi->sig_count < CP_MAX_SIGS_PER_FN) {
                    if (!cfi->sigs) {
                        cfi->sigs = (CpSigEntry *)calloc(CP_MAX_SIGS_PER_FN, sizeof(CpSigEntry));
                        if (!cfi->sigs) abort();
                    }
                    CpSigEntry *se = &cfi->sigs[cfi->sig_count++];
                    se->callee_fi      = cid;
                    se->mask           = smask;
                    memcpy(se->vals, svals, sizeof(svals));
                    se->total_count    = 1u;
                    se->non_cold_count = site_in_cold ? 0u : 1u;
                    se->in_loop_count  = site_in_loop ? 1u : 0u;
                    se->first_order    = next_order++;
                    se->fn_insts       = callee->insts.len;
                    se->folds_switch   = false;
                    se->est_insts      = cp_estimate_folded_insts(callee, smask, svals,
                                                                  &se->folds_switch);
                    se->clone_fi       = PIR_INVALID_ID;
                    total_sig_entries++;
                }
            }
        }
    }
    free(blk_flags);

    /* 3. Flatten non-uniform signatures and rank globally in deterministic priority order. */
    CpSigEntry *all_sigs = NULL;
    uint32_t n_all_sigs = 0u;
    if (total_sig_entries > 0u) {
        all_sigs = (CpSigEntry *)malloc((size_t)total_sig_entries * sizeof(CpSigEntry));
        if (!all_sigs) abort();
        for (uint32_t cid = 0u; cid < orig_nfuncs; ++cid) {
            const CpFnInfo *cfi = &cand_info[cid];
            if (cfi->sig_count == 0u || cfi->total_ext_calls < 2u) continue;
            const PirFunction *callee = &mod->funcs.data[cid];
            bool oversized_non_sw = (callee->insts.len > CP_MAX_FN_INSTS ||
                                     callee->blocks.len > CP_MAX_FN_BLOCKS);
            for (uint32_t si = 0u; si < cfi->sig_count; ++si) {
                const CpSigEntry *se = &cfi->sigs[si];
                if (se->non_cold_count == 0u) continue;
                if (oversized_non_sw && (!se->folds_switch || se->est_insts > 512u)) {
                    continue;
                }
                if (se->total_count >= 1u && se->total_count < cfi->total_ext_calls) {
                    all_sigs[n_all_sigs++] = *se;
                }
            }
        }
    }

    if (n_all_sigs == 0u) {
        free(all_sigs);
        for (uint32_t fi = 0u; fi < orig_nfuncs; ++fi) free(cand_info[fi].sigs);
        free(cand_info);
        free(is_noreturn);
        free(is_live);
        free(is_addr_taken);
        return false;
    }

    qsort(all_sigs, (size_t)n_all_sigs, sizeof(CpSigEntry), cmp_cp_sig_priority);

    /* 4. Select winning clones under per-function and module-wide budgets. */
    uint32_t *remaining_ext = (uint32_t *)calloc(orig_nfuncs, sizeof(uint32_t));
    uint32_t *fn_clones     = (uint32_t *)calloc(orig_nfuncs, sizeof(uint32_t));
    CpSigEntry *chosen      = (CpSigEntry *)malloc((size_t)CP_MAX_TOTAL_CLONES * sizeof(CpSigEntry));
    if (!remaining_ext || !fn_clones || !chosen) abort();

    for (uint32_t fi = 0u; fi < orig_nfuncs; ++fi) {
        remaining_ext[fi] = cand_info[fi].total_ext_calls;
        fn_clones[fi]     = cand_info[fi].existing_clones;
    }

    uint32_t n_chosen           = 0u;
    uint32_t total_clones       = existing_cp_clones;
    uint32_t total_cloned_insts = existing_cp_insts;
    for (uint32_t i = 0u; i < n_all_sigs; ++i) {
        const CpSigEntry *se = &all_sigs[i];
        uint32_t cid = se->callee_fi;
        if (total_clones >= CP_MAX_TOTAL_CLONES) break;
        uint32_t max_c = se->folds_switch ? CP_MAX_CLONES_PER_FN_SW : CP_MAX_CLONES_PER_FN;
        if (fn_clones[cid] >= max_c) continue;
        if (total_cloned_insts + se->est_insts > CP_MAX_CLONED_INSTS) continue;

        /* If cloning previous signatures already left this signature as 100% of remaining
         * external calls on the original non-recursive normal-ABI function (and no
         * already-chosen clone would subsume this signature during redirection), let the
         * follow-up uniform IPA pass specialize the original function in-place instead. */
        if (cand_info[cid].all_params_normal_abi &&
            !cand_info[cid].has_non_normal_site &&
            !cand_info[cid].has_self_rec &&
            remaining_ext[cid] <= se->total_count) {
            bool subsumed = false;
            for (uint32_t cj = 0u; cj < n_chosen; ++cj) {
                if (chosen[cj].callee_fi != cid) continue;
                uint16_t cm = chosen[cj].mask;
                if ((cm & se->mask) != cm) continue;
                bool vals_eq = true;
                for (uint32_t k = 0u; k < CP_MAX_PARAMS; ++k) {
                    if ((cm & (1u << k)) != 0u && chosen[cj].vals[k] != se->vals[k]) {
                        vals_eq = false;
                        break;
                    }
                }
                if (vals_eq) {
                    subsumed = true;
                    break;
                }
            }
            if (!subsumed) {
                remaining_ext[cid] = 0u;
                continue;
            }
        }

        chosen[n_chosen++] = *se;
        fn_clones[cid]++;
        total_clones++;
        total_cloned_insts += se->est_insts;
        if (remaining_ext[cid] >= se->total_count) {
            remaining_ext[cid] -= se->total_count;
        } else {
            remaining_ext[cid] = 0u;
        }
    }

    free(fn_clones);
    free(remaining_ext);
    free(all_sigs);
    for (uint32_t fi = 0u; fi < orig_nfuncs; ++fi) free(cand_info[fi].sigs);
    free(cand_info);

    if (n_chosen == 0u) {
        free(chosen);
        free(is_noreturn);
        free(is_live);
        free(is_addr_taken);
        return false;
    }

    /* 5. Materialize clones and substitute specialized constants in each clone's entry block. */
    uint32_t cp_seq = 0u;
    bool *has_chosen_clone = (bool *)calloc(orig_nfuncs, sizeof(bool));
    if (!has_chosen_clone) abort();

    for (uint32_t ci = 0u; ci < n_chosen; ++ci) {
        uint32_t orig_fi = chosen[ci].callee_fi;
        const char *orig_name = mod->funcs.data[orig_fi].name;
        const char *cname = make_unique_cp_name(mod, orig_name, &cp_seq);
        uint32_t clone_fi = clone_func_for_spec(mod, orig_fi, cname);
        chosen[ci].clone_fi = clone_fi;
        has_chosen_clone[orig_fi] = true;

        /* Re-fetch pointer after mod->funcs push. */
        PirFunction *cfn = &mod->funcs.data[clone_fi];
        uint32_t old_nvals = cfn->values.len;
        PirValueId *alias = (PirValueId *)malloc(
            (size_t)(old_nvals > 0u ? old_nvals : 1u) * sizeof(PirValueId));
        if (!alias) abort();
        for (uint32_t v = 0u; v < old_nvals; ++v) alias[v] = PIR_INVALID_ID;

        uint32_t ins_pos = 0u;
        for (uint32_t k = 0u; k < cfn->param_count && k < CP_MAX_PARAMS; ++k) {
            if ((chosen[ci].mask & (1u << k)) == 0u) continue;
            PirType pty = cfn->params[k].type;
            PirOperand imm;
            if (pty.kind == PIR_TYPE_SCALAR && pty.u.scalar == PIR_SCALAR_PTR) {
                imm = pir_op_imm_i(0u, false, pty);
            } else {
                uint32_t pbits = pir_scalar_int_bits(pty);
                int64_t sval = pir_sext_bits(chosen[ci].vals[k], pbits);
                imm = (sval < 0)
                    ? pir_op_imm_i((uint64_t)(UINT64_C(0) - (uint64_t)sval), true, pty)
                    : pir_op_imm_i((uint64_t)sval, false, pty);
            }
            PirValueId cv = pir_fn_new_val(mod, cfn, "cp_c", pty, 0u, PIR_INVALID_ID, 0u);
            PirInst ci_inst = pir_make_inst(PIR_OP_CONST, pty, cfn->src_line, 0u);
            ci_inst.operand_count = 1u;
            ci_inst.operands      = pir_alloc_ops(mod, 1u);
            ci_inst.operands[0]   = imm;
            ci_inst.results[0]    = cv;
            pir_block_insert_inst_at(cfn, 0u, ins_pos++, ci_inst);
            PirValueId pv = cfn->params[k].val_id;
            if (pv < old_nvals) alias[pv] = cv;
        }
        pir_fn_apply_val_alias(cfn, alias, old_nvals);
        free(alias);
    }

    /* 6. Redirect matching live call sites across all functions (including new clones)
     *    matching the most-specialized clone first. */
    qsort(chosen, (size_t)n_chosen, sizeof(CpSigEntry), cmp_cp_chosen_match_order);

    uint32_t new_nfuncs = mod->funcs.len;
    for (uint32_t caller_fi = 0u; caller_fi < new_nfuncs; ++caller_fi) {
        if (caller_fi < orig_nfuncs && !is_live[caller_fi]) continue;
        PirFunction *caller = &mod->funcs.data[caller_fi];
        if (!caller->is_defined || caller->blocks.len == 0u || caller->naked_asm != NULL) continue;

        for (uint32_t bi = 0u; bi < caller->blocks.len; ++bi) {
            const PirBlock *blk = &caller->blocks.data[bi];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInst *ins = &caller->insts.data[blk->insts.data[j]];
                if ((ins->op != PIR_OP_CALL && ins->op != PIR_OP_TAILCALL) ||
                    ins->sig_id != PIR_INVALID_ID || ins->unwind_lpad_id > 0u ||
                    ins->operand_count < 2u) {
                    continue;
                }
                uint32_t cid = pir_mod_find_func(mod, &ins->operands[0]);
                if (cid >= orig_nfuncs || !has_chosen_clone[cid]) continue;
                const PirFunction *callee = &mod->funcs.data[cid];
                if (ins->operand_count != 1u + callee->param_count) continue;

                for (uint32_t ci = 0u; ci < n_chosen; ++ci) {
                    if (chosen[ci].callee_fi != cid) continue;
                    bool all_match = true;
                    for (uint32_t k = 0u; k < callee->param_count && k < CP_MAX_PARAMS; ++k) {
                        if ((chosen[ci].mask & (1u << k)) == 0u) continue;
                        if (!cp_call_arg_matches_const(mod, caller, &ins->operands[1u + k],
                                                       callee->params[k].type,
                                                       chosen[ci].vals[k])) {
                            all_match = false;
                            break;
                        }
                    }
                    if (all_match) {
                        uint32_t target_clone = chosen[ci].clone_fi;
                        ins->operands[0] = pir_op_sym_func(mod->funcs.data[target_clone].name,
                                                           target_clone);
                        break;
                    }
                }
            }
        }
    }

    free(has_chosen_clone);
    free(chosen);
    free(is_noreturn);
    free(is_live);
    free(is_addr_taken);
    return true;
}

bool pir_opt_ipa_params(PirModule *mod, const PirTargetSpec *target) {
    if (!mod || mod->funcs.len == 0u) return false;
    bool overall_changed = false;

    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (fn->is_defined && fn->blocks.len > 0u && fn->naked_asm == NULL) {
            if (collapse_entry_invariant_block_params(fn)) overall_changed = true;
        }
    }

    if (ipa_params_uniform_pass(mod)) {
        overall_changed = true;
    }

    if (ipa_constprop_clone(mod, target)) {
        overall_changed = true;
        /* Drop the now-dead specialized parameters from new clones (and propagate
         * any newly uniform constants left on the original functions). */
        (void)ipa_params_uniform_pass(mod);
    }

    return overall_changed;
}
