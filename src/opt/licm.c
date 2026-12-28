/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/alias.h"
#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
#include "lower/lower.h"
#include "target/target.h"

static bool op_is_invariant(const PirFunction *fn, const PirLoop *lp, PirOperand op) {
    if (op.kind != PIR_OPER_VAL) return true;
    if (op.u.val >= fn->values.len) return false;
    PirBlockId db = fn->values.data[op.u.val].def_block;
    if (db == PIR_INVALID_ID) return true; /* Function parameter */
    if (db >= lp->num_blocks) return true;
    return !lp->in_loop[db];
}

static bool licm_op_is_hoist_inv(const PirModule *mod, const PirFunction *fn,
                                 const PirLoop *lp, PirOperand op, uint32_t depth) {
    if (op_is_invariant(fn, lp, op)) return true;
    if (depth >= 4u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *dins = &fn->insts.data[did];
    if ((pir_inst_effects(mod, fn, dins) & PIR_EFF_PURE_HOISTABLE) == 0u) return false;
    if (dins->op == PIR_OP_CONST) {
        return dins->operand_count == 1u && dins->operands[0].kind != PIR_OPER_VAL;
    }
    if (dins->op == PIR_OP_ADDR) {
        return dins->operand_count == 1u && dins->operands[0].kind == PIR_OPER_SYM &&
               !pir_op_is_tls_sym(mod, &dins->operands[0]);
    }
    int64_t off = 0;
    if (pir_ptr_add_const_offset(dins, &off)) {
        return licm_op_is_hoist_inv(mod, fn, lp, dins->operands[0], depth + 1u);
    }
    return false;
}

static bool licm_all_ops_hoist_inv(const PirModule *mod, const PirFunction *fn,
                                   const PirLoop *lp, const PirInst *ins) {
    if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
        !op_is_invariant(fn, lp, ins->operands[0])) {
        return false;
    }
    for (uint32_t i = 0u; i < ins->operand_count; ++i) {
        if (!licm_op_is_hoist_inv(mod, fn, lp, ins->operands[i], 0u)) return false;
    }
    return true;
}

static bool licm_is_pure_internal_call(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->unwind_lpad_id != 0u) return false;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
    if (ins->operand_count < 1u || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    if (ins->sig_id < mod->sigs.len &&
        (mod->sigs.data[ins->sig_id].attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *cf = &mod->funcs.data[fi];
    if (!cf->is_defined || cf->is_weak_extern || cf->linkage == PIR_LINK_WEAK ||
        cf->naked_asm != NULL || cf->is_variadic ||
        cf->cabi_ret.kind != PIR_CABI_RET_NONE ||
        cf->blocks.len == 0u || cf->blocks.len > 16u || cf->insts.len > 128u) {
        return false;
    }
    if (cf->linkage != PIR_LINK_INTERNAL && cf->linkage != PIR_LINK_HIDDEN) {
        return false;
    }
    if ((cf->attrs & (PIR_FATTR_NOUNWIND | PIR_FATTR_READONLY)) !=
        (PIR_FATTR_NOUNWIND | PIR_FATTR_READONLY) ||
        (cf->attrs & (PIR_FATTR_RETURNS_TWICE | PIR_FATTR_NORETURN)) != 0u) {
        return false;
    }
    for (uint32_t b = 0u; b < cf->blocks.len; ++b) {
        const PirBlock *blk = &cf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ci = &cf->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ci)) continue;
            if (ci->op == PIR_OP_RET || ci->op == PIR_OP_JMP ||
                ci->op == PIR_OP_BR || ci->op == PIR_OP_SWITCH) {
                uint32_t nt = pir_inst_target_count(ci);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBlockId dst = pir_inst_target_const(ci, ti)->target;
                    if (dst <= b || dst >= cf->blocks.len) return false;
                }
                continue;
            }
            uint32_t ceff = pir_inst_effects(mod, cf, ci);
            if ((ceff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                (ceff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM |
                         PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
                return false;
            }
        }
    }
    return true;
}

static bool licm_is_pure_hoistable(const PirModule *mod, const PirFunction *fn,
                                   const PirInst *ins) {
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    if ((eff & PIR_EFF_PURE_HOISTABLE) != 0u) return true;
    /* Flagless SHL/SHR/SAR mask the shift count and are 100% total/trap-free;
     * hoist_inst() always strips PIR_FLAG_UNSAFE via pir_inst_clear_spec_flags(). */
    if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) &&
        (ins->flags & ~(uint32_t)PIR_FLAG_UNSAFE) == 0u &&
        (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) == 0u) {
        return true;
    }
    if (ins->op == PIR_OP_CALL && licm_is_pure_internal_call(mod, ins)) {
        return true;
    }
    return false;
}

static bool licm_call_is_noreturn(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins) return false;
    if (ins->op != PIR_OP_CALL && ins->op != PIR_OP_CALL_INDIRECT &&
        ins->op != PIR_OP_INVOKE && ins->op != PIR_OP_INVOKE_INDIRECT &&
        ins->op != PIR_OP_TAILCALL && ins->op != PIR_OP_TAILCALL_INDIRECT) {
        return false;
    }
    uint32_t cattrs = 0u;
    if (ins->sig_id < mod->sigs.len) {
        cattrs = mod->sigs.data[ins->sig_id].attrs;
    } else if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_TAILCALL) &&
               ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
        uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
        if (fi != PIR_INVALID_ID && fi < mod->funcs.len) {
            cattrs = mod->funcs.data[fi].attrs;
        }
    }
    return (cattrs & PIR_FATTR_NORETURN) != 0u;
}

static bool licm_inst_halts_loop(const PirModule *mod, const PirLoop *lp, const PirInst *ins) {
    if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_UNREACHABLE ||
        ins->op == PIR_OP_RET || ins->op == PIR_OP_RESUME ||
        ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT) {
        return true;
    }
    if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT) &&
        ins->unwind_lpad_id == 0u && licm_call_is_noreturn(mod, ins)) {
        return true;
    }
    if ((ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT) &&
        licm_call_is_noreturn(mod, ins)) {
        PirBlockId uw = ins->targets[1].target;
        if (uw >= lp->num_blocks || !lp->in_loop[uw]) {
            return true;
        }
    }
    return false;
}

static bool licm_call_is_inline_memop(const PirModule *mod, const PirFunction *fn,
                                      const PirTargetSpec *target, const PirInst *ins) {
    if (!target || !target->caps.has_fast_unaligned) {
        return false;
    }
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE && mk != PIR_STDLIB_MEM_MEMSET) {
        return false;
    }
    uint64_t nbytes = 0u;
    uint64_t max_b = (mk == PIR_STDLIB_MEM_MEMMOVE) ? 128u : 256u;
    if (!pir_op_const_int(fn, ins->operands[3], &nbytes) || nbytes > max_b) {
        return false;
    }
    if (mk == PIR_STDLIB_MEM_MEMSET && !pir_op_const_int(fn, ins->operands[2], NULL)) {
        return false;
    }
    return true;
}

static uint32_t loop_scan_effects(const PirModule *mod, const PirFunction *fn,
                                  const PirTargetSpec *target, const PirCfg *cfg,
                                  const PirLoop *lp) {
    bool any_halts = false;
    if (cfg != NULL) {
        for (uint32_t bi = 0u; bi < lp->blocks.len && !any_halts; ++bi) {
            const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (licm_inst_halts_loop(mod, lp, &fn->insts.data[blk->insts.data[j]])) {
                    any_halts = true;
                    break;
                }
            }
        }
    }

    uint32_t nb = fn->blocks.len;
    bool stack_halts[256];
    bool stack_reach[256];
    PirBlockId stack_stk[256];
    bool *halts = NULL;
    bool *reaches_latch = NULL;
    PirBlockId *stk = NULL;

    if (any_halts && cfg != NULL && nb > 0u) {
        if (nb <= 256u) {
            halts = stack_halts;
            reaches_latch = stack_reach;
            stk = stack_stk;
            memset(halts, 0, nb * sizeof(bool));
            memset(reaches_latch, 0, nb * sizeof(bool));
        } else {
            halts = (bool *)calloc(nb, sizeof(bool));
            reaches_latch = (bool *)calloc(nb, sizeof(bool));
            stk = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
            if (!halts || !reaches_latch || !stk) abort();
        }
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (licm_inst_halts_loop(mod, lp, &fn->insts.data[blk->insts.data[j]])) {
                    halts[b] = true;
                    break;
                }
            }
        }
        uint32_t top = 0u;
        PirBlockId hdr = lp->header;
        for (uint32_t pi = 0u; pi < cfg->preds[hdr].len; ++pi) {
            PirBlockId u = cfg->preds[hdr].data[pi];
            if (u < nb && u < lp->num_blocks && lp->in_loop[u] &&
                cfg->reachable[u] && !halts[u] && !reaches_latch[u]) {
                reaches_latch[u] = true;
                stk[top++] = u;
            }
        }
        while (top > 0u) {
            PirBlockId cur = stk[--top];
            for (uint32_t pi = 0u; pi < cfg->preds[cur].len; ++pi) {
                PirBlockId p = cfg->preds[cur].data[pi];
                if (p < nb && p < lp->num_blocks && lp->in_loop[p] &&
                    cfg->reachable[p] && !halts[p] && !reaches_latch[p]) {
                    reaches_latch[p] = true;
                    stk[top++] = p;
                }
            }
        }
    }

    uint32_t eff = PIR_EFF_NONE;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        bool blk_reaches_latch = (!reaches_latch || (b < nb && reaches_latch[b]));
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t ie = pir_inst_effects(mod, fn, ins);
            if ((ie & PIR_EFF_REAL_CALL) != 0u &&
                (!blk_reaches_latch || licm_call_is_inline_memop(mod, fn, target, ins))) {
                ie &= ~(uint32_t)PIR_EFF_REAL_CALL;
            }
            eff |= ie;
        }
    }

    if (halts && halts != stack_halts) free(halts);
    if (reaches_latch && reaches_latch != stack_reach) free(reaches_latch);
    if (stk && stk != stack_stk) free(stk);
    return eff;
}

static bool alloca_init_dominates(const PirModule *mod, const PirFunction *fn, const PirDom *dom,
                                  PirBlockId target_blk, PirInstId alloca_id,
                                  uint64_t load_off, uint32_t load_sz, uint8_t ptr_bytes) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == target_blk || !pir_dom_dominates(dom, b, target_blk)) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *st = &fn->insts.data[blk->insts.data[j]];
            if (st->op == PIR_OP_STORE && st->operand_count == 2u) {
                uint32_t ssz = pir_type_bits(st->ty, ptr_bytes) / 8u;
                if (ssz < load_sz) continue;
                PirPtrInfo spi = pir_alias_decompose(fn, st->operands[1], ptr_bytes);
                if (spi.kind == PIR_PTR_ALLOCA && spi.obj_id == alloca_id &&
                    spi.has_offset && spi.offset >= 0 &&
                    (uint64_t)spi.offset <= load_off &&
                    load_off - (uint64_t)spi.offset <= (uint64_t)(ssz - load_sz)) {
                    return true;
                }
            } else if ((st->op == PIR_OP_MEMSET || st->op == PIR_OP_MEMCPY ||
                        st->op == PIR_OP_MEMMOVE) && st->operand_count == 3u) {
                uint64_t mlen = 0u;
                if (pir_op_const_int(fn, st->operands[2], &mlen) && mlen >= (uint64_t)load_sz) {
                    PirPtrInfo spi = pir_alias_decompose(fn, st->operands[0], ptr_bytes);
                    if (spi.kind == PIR_PTR_ALLOCA && spi.obj_id == alloca_id &&
                        spi.has_offset && spi.offset >= 0 &&
                        (uint64_t)spi.offset <= load_off &&
                        load_off - (uint64_t)spi.offset <= mlen - (uint64_t)load_sz) {
                        return true;
                    }
                }
            } else if (st->op == PIR_OP_CALL &&
                       (pir_inst_effects(mod, fn, st) & PIR_EFF_MAY_WRITE_MEM) != 0u) {
                for (uint32_t k = 1u; k < st->operand_count; ++k) {
                    PirPtrInfo spi = pir_alias_decompose(fn, st->operands[k], ptr_bytes);
                    if (spi.kind == PIR_PTR_ALLOCA && spi.obj_id == alloca_id &&
                        (!spi.has_offset || (spi.offset >= 0 && (uint64_t)spi.offset <= load_off))) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

typedef struct {
    const PirFunction *fn;
    bool              *non_esc;
    uint32_t           cap;
    PirInstId         *root_alloca;
    uint32_t           val_cap;
} LicmNonEsc;

static bool licm_ptr_unknown_not_truncated(const PirFunction *fn, const PirPtrInfo *u) {
    if (!fn || u->kind != PIR_PTR_UNKNOWN || u->obj_id == PIR_INVALID_ID ||
        u->obj_id >= fn->values.len) {
        return true;
    }
    PirInstId did = fn->values.data[u->obj_id].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return true;
    const PirInst *d = &fn->insts.data[did];
    return d->op != PIR_OP_PTR_ADD && d->op != PIR_OP_COPY &&
           d->op != PIR_OP_ALLOCA_PTR && d->op != PIR_OP_ALLOCA_DYN &&
           !pir_inst_is_ptr_bitcast(d);
}

static bool licm_is_stdlib_nocapture_call(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->sig_id != PIR_INVALID_ID ||
        ins->operand_count < 2u || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0 ||
        !ins->operands[0].u.sym.name) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *callee = &mod->funcs.data[fi];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || !callee->name ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    const char *nm = callee->name;
    return strcmp(nm, "strlen") == 0 || strcmp(nm, "strnlen") == 0 ||
           strcmp(nm, "strcmp") == 0 || strcmp(nm, "strncmp") == 0 ||
           strcmp(nm, "bcmp") == 0;
}

static bool licm_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                        uint32_t param_idx, uint32_t depth);

static bool licm_call_arg_nocapture(const PirModule *mod, const PirInst *ins,
                                    uint32_t arg_op_idx, bool ret_unused, uint32_t depth) {
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk == PIR_STDLIB_MEM_MEMCMP) {
        return arg_op_idx == 1u || arg_op_idx == 2u;
    }
    if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
        if (arg_op_idx == 2u) return true;
        return arg_op_idx == 1u && ret_unused;
    }
    if (mk == PIR_STDLIB_MEM_MEMSET) {
        return arg_op_idx == 1u && ret_unused;
    }
    if (licm_is_stdlib_nocapture_call(mod, ins)) {
        return true;
    }
    if (ins->sig_id != PIR_INVALID_ID || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *sub = &mod->funcs.data[fi];
    if ((sub->attrs & PIR_FATTR_READONLY) != 0u &&
        (sub->attrs & PIR_FATTR_RETURNS_TWICE) == 0u &&
        (ret_unused || pir_fn_ret_count(sub) == 0u)) {
        return true;
    }
    if (arg_op_idx == 0u) return false;
    return licm_callee_param_nocapture(mod, sub, arg_op_idx - 1u, depth);
}

static bool licm_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                        uint32_t param_idx, uint32_t depth) {
    if (!mod || !callee || depth >= 4u) return false;
    if (!callee->is_defined || callee->is_weak_extern || callee->linkage == PIR_LINK_WEAK ||
        callee->naked_asm != NULL || callee->is_variadic ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    if (callee->blocks.len == 0u || callee->insts.len > 1024u || callee->values.len == 0u) {
        return false;
    }
    if (param_idx >= callee->param_count) return false;
    if (callee->params[param_idx].abi_kind != PIR_PARAM_NORMAL ||
        callee->params[param_idx].type.kind != PIR_TYPE_SCALAR ||
        callee->params[param_idx].type.u.scalar != PIR_SCALAR_PTR) {
        return false;
    }
    PirValueId pv = callee->params[param_idx].val_id;
    if (pv == PIR_INVALID_ID || pv >= callee->values.len) return false;

    uint32_t nvals = callee->values.len;
    uint8_t stack_taint[256];
    uint8_t *taint = (nvals <= 256u) ? stack_taint : (uint8_t *)calloc(nvals, sizeof(uint8_t));
    if (!taint) abort();
    if (nvals <= 256u) memset(stack_taint, 0, nvals);
    taint[pv] = 1u;

    bool chg = true;
    for (uint32_t it = 0u; it < 12u && chg; ++it) {
        chg = false;
        for (uint32_t b = 0u; b < callee->blocks.len; ++b) {
            const PirBlock *blk = &callee->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    !taint[ins->results[0]]) {
                    if (((ins->op == PIR_OP_COPY || ins->op == PIR_OP_PTR_ADD) &&
                         ins->operand_count >= 1u) ||
                        pir_inst_is_ptr_bitcast(ins)) {
                        if (ins->operands[0].kind == PIR_OPER_VAL &&
                            ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
                        if ((ins->operands[1].kind == PIR_OPER_VAL &&
                             ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) ||
                            (ins->operands[2].kind == PIR_OPER_VAL &&
                             ins->operands[2].u.val < nvals && taint[ins->operands[2].u.val])) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    } else if (ins->op == PIR_OP_CALL) {
                        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                        if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                             mk == PIR_STDLIB_MEM_MEMSET) &&
                            ins->operand_count >= 2u &&
                            ins->operands[1].kind == PIR_OPER_VAL &&
                            ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    if (bt->target >= callee->blocks.len) continue;
                    const PirBlock *tb = &callee->blocks.data[bt->target];
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL &&
                            bt->args[ai].u.val < nvals && taint[bt->args[ai].u.val]) {
                            if (ai < tb->params.len && tb->params.data[ai] < nvals &&
                                !taint[tb->params.data[ai]]) {
                                taint[tb->params.data[ai]] = 1u;
                                chg = true;
                            }
                        }
                    }
                }
            }
        }
    }
    if (chg) {
        if (taint != stack_taint) free(taint);
        return false;
    }

    bool ok = true;
    for (uint32_t b = 0u; b < callee->blocks.len && ok; ++b) {
        const PirBlock *blk = &callee->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins) || ins->op == PIR_OP_LOAD) continue;
            if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                }
                continue;
            }
            if ((ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE) &&
                ins->operand_count == 3u) {
                if (ins->operands[2].kind == PIR_OPER_VAL &&
                    ins->operands[2].u.val < nvals && taint[ins->operands[2].u.val]) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_MEMSET && ins->operand_count == 3u) {
                if ((ins->operands[1].kind == PIR_OPER_VAL &&
                     ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) ||
                    (ins->operands[2].kind == PIR_OPER_VAL &&
                     ins->operands[2].u.val < nvals && taint[ins->operands[2].u.val])) {
                    ok = false;
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                ins->operand_count == 2u) {
                int64_t cv = 0;
                if ((pir_op_const_i64(callee, ins->operands[0], &cv) && cv == 0) ||
                    (pir_op_const_i64(callee, ins->operands[1], &cv) && cv == 0)) {
                    continue;
                }
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                    continue;
                }
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                    mk == PIR_STDLIB_MEM_MEMSET) {
                    if (ins->operand_count >= 4u &&
                        ins->operands[3].kind == PIR_OPER_VAL &&
                        ins->operands[3].u.val < nvals && taint[ins->operands[3].u.val]) {
                        ok = false;
                    }
                    if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count >= 3u &&
                        ins->operands[2].kind == PIR_OPER_VAL &&
                        ins->operands[2].u.val < nvals && taint[ins->operands[2].u.val]) {
                        ok = false;
                    }
                    continue;
                }
                for (uint32_t k = 1u; k < ins->operand_count && ok; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL &&
                        ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                        if (!licm_call_arg_nocapture(mod, ins, k, false, depth + 1u)) {
                            ok = false;
                        }
                    }
                }
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (taint != stack_taint) free(taint);
    return ok;
}

static bool licm_nocapture_call_filter(const PirModule *mod, const PirFunction *fn,
                                       PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                       const PirInst *ins, const PirInstId *root_alloca,
                                       const uint32_t *use_count, bool *non_esc, void *user) {
    (void)bid;
    (void)inst_pos;
    (void)iid;
    (void)user;
    uint32_t nvals = fn->values.len;
    if ((ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE) && ins->operand_count == 3u) {
        if (ins->operands[2].kind == PIR_OPER_VAL && ins->operands[2].u.val < nvals) {
            PirInstId a2 = root_alloca[ins->operands[2].u.val];
            if (a2 != PIR_INVALID_ID) non_esc[a2] = false;
        }
        return true;
    }
    if (ins->op == PIR_OP_MEMSET && ins->operand_count == 3u) {
        for (uint32_t k = 1u; k < 3u; ++k) {
            if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals) {
                PirInstId ak = root_alloca[ins->operands[k].u.val];
                if (ak != PIR_INVALID_ID) non_esc[ak] = false;
            }
        }
        return true;
    }
    if (ins->op != PIR_OP_CALL) return false;
    bool ret_unused = true;
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv != PIR_INVALID_ID && rv < nvals && use_count[rv] > 0u) {
            ret_unused = false;
            break;
        }
    }
    if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
        ins->operands[0].u.val < nvals) {
        PirInstId a0 = root_alloca[ins->operands[0].u.val];
        if (a0 != PIR_INVALID_ID) non_esc[a0] = false;
    }
    for (uint32_t k = 1u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nvals) continue;
        PirInstId a = root_alloca[ins->operands[k].u.val];
        if (a == PIR_INVALID_ID || !non_esc[a]) continue;
        if (!licm_call_arg_nocapture(mod, ins, k, ret_unused, 0u)) {
            non_esc[a] = false;
        }
    }
    return true;
}

static bool licm_op_may_point_to_alloca(const PirFunction *fn, const LicmNonEsc *non_esc,
                                        PirOperand op, PirInstId alloca_id, uint8_t ptr_bytes) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirValueId v = op.u.val;
    if (non_esc && non_esc->root_alloca && v < non_esc->val_cap) {
        return non_esc->root_alloca[v] == alloca_id;
    }
    PirPtrInfo pi = pir_alias_decompose(fn, op, ptr_bytes);
    if (pi.kind == PIR_PTR_ALLOCA && pi.obj_id == alloca_id) return true;
    if (!licm_ptr_unknown_not_truncated(fn, &pi)) return true;
    return false;
}

static bool licm_inst_ignores_alloca(const PirModule *mod, const PirFunction *fn,
                                     const LicmNonEsc *non_esc, const PirInst *ins,
                                     PirInstId alloca_id, uint8_t ptr_bytes,
                                     bool *has_local_unwind_out) {
    if (ins->op == PIR_OP_STACKRESTORE || ins->op == PIR_OP_FENCE ||
        ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
        ins->op == PIR_OP_RESUME ||
        ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) &&
         (ins->flags & PIR_FLAG_VOLATILE) != 0u) ||
        pir_call_is_returns_twice(mod, ins)) {
        return false;
    }
    if (ins->unwind_lpad_id != 0u && has_local_unwind_out) {
        *has_local_unwind_out = true;
    }
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (licm_op_may_point_to_alloca(fn, non_esc, ins->operands[k], alloca_id, ptr_bytes)) {
            return false;
        }
    }
    return true;
}

static bool licm_loop_calls_ignore_alloca(const PirModule *mod, const PirFunction *fn,
                                          const PirLoop *lp, const LicmNonEsc *non_esc,
                                          PirInstId alloca_id, uint8_t ptr_bytes,
                                          bool *has_local_unwind_out) {
    if (has_local_unwind_out) *has_local_unwind_out = false;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) &&
                (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
                continue;
            }
            if (ins->op == PIR_OP_STACKRESTORE ||
                (pir_inst_effects(mod, fn, ins) &
                 (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                if (!licm_inst_ignores_alloca(mod, fn, non_esc, ins, alloca_id,
                                              ptr_bytes, has_local_unwind_out)) {
                    return false;
                }
            }
        }
    }
    return true;
}

static PirAliasResult licm_alias_query_info(const PirModule *mod,
                                            const LicmNonEsc *non_esc,
                                            PirOperand p1, const PirPtrInfo *a, uint32_t sz1,
                                            PirOperand p2, const PirPtrInfo *b, uint32_t sz2,
                                            uint8_t ptr_bytes) {
    PirAliasResult ar = pir_alias_query_cached(mod, p1, a, sz1, p2, b, sz2, ptr_bytes);
    if (ar != PIR_ALIAS_MAY || !non_esc || !non_esc->non_esc) return ar;
    if (a->kind == PIR_PTR_ALLOCA && a->obj_id < non_esc->cap && non_esc->non_esc[a->obj_id] &&
        !(b->kind == PIR_PTR_ALLOCA && b->obj_id == a->obj_id) &&
        licm_ptr_unknown_not_truncated(non_esc->fn, b)) {
        return PIR_ALIAS_NO;
    }
    if (b->kind == PIR_PTR_ALLOCA && b->obj_id < non_esc->cap && non_esc->non_esc[b->obj_id] &&
        !(a->kind == PIR_PTR_ALLOCA && a->obj_id == b->obj_id) &&
        licm_ptr_unknown_not_truncated(non_esc->fn, a)) {
        return PIR_ALIAS_NO;
    }
    return ar;
}

static inline uint8_t licm_inst_tbaa(const PirInst *ins) {
    if (!ins || (ins->flags & PIR_FLAG_VOLATILE) != 0u) return (uint8_t)PIR_TBAA_ANY;
    return ins->tbaa;
}

static bool licm_ptrs_proven_overlap(const PirModule *mod,
                                     PirOperand p1, const PirPtrInfo *a,
                                     PirOperand p2, const PirPtrInfo *b) {
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL && p1.u.val == p2.u.val) {
        return true;
    }
    if (a->has_offset && b->has_offset &&
        pir_alias_compare_bases(mod, a, b) == PIR_BASE_SAME) {
        return true;
    }
    return false;
}

static PirAliasResult licm_alias_query_tbaa(const PirModule *mod, const PirFunction *fn,
                                            const LicmNonEsc *non_esc,
                                            PirOperand p1, uint32_t sz1, uint8_t tbaa1,
                                            PirOperand p2, uint32_t sz2, uint8_t tbaa2,
                                            uint8_t ptr_bytes) {
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL && p1.u.val == p2.u.val) {
        return (sz1 == sz2) ? PIR_ALIAS_MUST : PIR_ALIAS_MAY;
    }
    PirPtrInfo a = pir_alias_decompose(fn, p1, ptr_bytes);
    PirPtrInfo b = pir_alias_decompose(fn, p2, ptr_bytes);
    PirAliasResult ar = licm_alias_query_info(mod, non_esc, p1, &a, sz1, p2, &b, sz2, ptr_bytes);
    if (ar == PIR_ALIAS_MAY && (!a.has_offset || !b.has_offset)) {
        PirAliasResult r2 = pir_alias_query_mod(mod, fn, p1, sz1, p2, sz2, ptr_bytes);
        if (r2 != PIR_ALIAS_MAY) return r2;
    }
    if (ar == PIR_ALIAS_MAY && pir_tbaa_noalias(tbaa1, tbaa2) &&
        !licm_ptrs_proven_overlap(mod, p1, &a, p2, &b)) {
        return PIR_ALIAS_NO;
    }
    return ar;
}

static bool licm_blk_has_call_barrier_or_stackrestore(const PirModule *mod, const PirFunction *fn,
                                                      PirBlockId b, uint32_t start_j) {
    const PirBlock *blk = &fn->blocks.data[b];
    for (uint32_t j = start_j; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->op == PIR_OP_STACKRESTORE ||
            (pir_inst_effects(mod, fn, ins) & (PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u) {
            return true;
        }
    }
    return false;
}

static bool licm_no_call_between_dom_and_loop(const PirModule *mod, const PirFunction *fn,
                                              const PirCfg *cfg, const PirLoop *lp,
                                              PirBlockId dom_blk, uint32_t dom_inst_idx) {
    if (licm_blk_has_call_barrier_or_stackrestore(mod, fn, dom_blk, dom_inst_idx + 1u)) {
        return false;
    }
    uint32_t nb = fn->blocks.len;
    bool *vis = (bool *)calloc(nb, sizeof(bool));
    PirBlockId *stk = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!vis || !stk) abort();
    uint32_t top = 0u;
    vis[dom_blk] = true;

    /* Reverse-DFS from outside-loop reachable predecessors of lp->header, stopping at dom_blk. */
    PirBlockId h = lp->header;
    for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
        PirBlockId p = cfg->preds[h].data[pi];
        if (p >= nb || !cfg->reachable[p]) continue;
        if (p < lp->num_blocks && lp->in_loop[p]) continue;
        if (!vis[p]) {
            vis[p] = true;
            stk[top++] = p;
        }
    }

    bool safe = true;
    while (top > 0u && safe) {
        PirBlockId cur = stk[--top];
        if (licm_blk_has_call_barrier_or_stackrestore(mod, fn, cur, 0u)) {
            safe = false;
            break;
        }
        for (uint32_t pi = 0u; pi < cfg->preds[cur].len; ++pi) {
            PirBlockId p = cfg->preds[cur].data[pi];
            if (p >= nb || !cfg->reachable[p]) continue;
            if (!vis[p]) {
                vis[p] = true;
                stk[top++] = p;
            }
        }
    }
    free(stk);
    free(vis);
    return safe;
}

static bool licm_bounded_u64_max(const PirFunction *fn, PirOperand op,
                                 uint32_t depth, uint64_t *out_max) {
    if (depth > 8u) return false;
    PirType op_ty = (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len)
                    ? fn->values.data[op.u.val].type
                    : op.type;
    uint32_t bits = pir_scalar_int_bits(op_ty);
    if (bits == 0u || bits > 64u) return false;
    uint64_t mask = pir_mask_bits(bits);

    uint64_t cval = 0u;
    if (pir_op_const_int(fn, op, &cval)) {
        *out_max = cval & mask;
        return true;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) {
        if (bits == 8u) {
            *out_max = mask;
            return true;
        }
        return false;
    }
    const PirInst *ins = &fn->insts.data[did];
    if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u) {
        return licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, out_max);
    }
    if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u) {
        PirType sty = (ins->operands[0].kind == PIR_OPER_VAL &&
                       ins->operands[0].u.val < fn->values.len)
                      ? fn->values.data[ins->operands[0].u.val].type
                      : ins->operands[0].type;
        uint32_t sbits = pir_scalar_int_bits(sty);
        if (sbits == 0u || sbits >= bits) return false;
        uint64_t smax = pir_mask_bits(sbits);
        uint64_t inner = 0u;
        if (licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &inner) && inner < smax) {
            smax = inner;
        }
        *out_max = smax;
        return true;
    }
    if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u) {
        PirType sty = (ins->operands[0].kind == PIR_OPER_VAL &&
                       ins->operands[0].u.val < fn->values.len)
                      ? fn->values.data[ins->operands[0].u.val].type
                      : ins->operands[0].type;
        uint32_t sbits = pir_scalar_int_bits(sty);
        if (sbits == 0u || sbits >= bits) return false;
        uint64_t inner = 0u;
        /* Sign extension is non-negative and value-preserving iff sign bit of source is 0. */
        if (licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &inner) &&
            inner < (UINT64_C(1) << (sbits - 1u))) {
            *out_max = inner;
            return true;
        }
        return false;
    }
    if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
        uint64_t a_max = 0u, b_max = 0u;
        bool a_ok = licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &a_max);
        bool b_ok = licm_bounded_u64_max(fn, ins->operands[1], depth + 1u, &b_max);
        if (a_ok && b_ok) {
            *out_max = (a_max < b_max) ? a_max : b_max;
            return true;
        }
        if (a_ok) { *out_max = a_max; return true; }
        if (b_ok) { *out_max = b_max; return true; }
        return false;
    }
    if (ins->op == PIR_OP_SHR && ins->operand_count == 2u) {
        uint64_t sh = 0u;
        if (!pir_op_const_int(fn, ins->operands[1], &sh)) return false;
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u) {
            sh &= (uint64_t)(bits - 1u);
        }
        if (sh == 0u || sh >= bits) return false;
        uint64_t inner = mask;
        if (!licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &inner)) {
            inner = mask;
        }
        *out_max = (inner & mask) >> sh;
        return true;
    }
    if (ins->op == PIR_OP_REM_U && ins->operand_count == 2u) {
        uint64_t d = 0u;
        if (pir_op_const_int(fn, ins->operands[1], &d)) {
            d &= mask;
            if (d > 0u) {
                *out_max = d - 1u;
                return true;
            }
        }
        return false;
    }
    if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_OR) && ins->operand_count == 2u) {
        uint64_t a_max = 0u, b_max = 0u;
        if (licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &a_max) &&
            licm_bounded_u64_max(fn, ins->operands[1], depth + 1u, &b_max) &&
            a_max <= mask - b_max) {
            *out_max = a_max + b_max;
            return true;
        }
        return false;
    }
    if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
        uint64_t t_max = 0u, f_max = 0u;
        if (licm_bounded_u64_max(fn, ins->operands[1], depth + 1u, &t_max) &&
            licm_bounded_u64_max(fn, ins->operands[2], depth + 1u, &f_max)) {
            *out_max = (t_max > f_max) ? t_max : f_max;
            return true;
        }
        return false;
    }
    if (bits == 8u) {
        *out_max = mask;
        return true;
    }
    return false;
}

static bool licm_bounded_global_ptr_in_bounds(const PirFunction *fn, const PirTargetSpec *target,
                                              PirOperand ptr, const char *expected_global,
                                              uint64_t gsz, uint32_t ga,
                                              uint32_t sz, uint32_t req_align) {
    if (req_align > 1u && ga < req_align) return false;

    uint32_t ptr_bits = (uint32_t)target->ptr_bytes * 8u;
    if (ptr_bits == 0u || ptr_bits > 64u) return false;
    uint64_t ptr_mask = pir_mask_bits(ptr_bits);

    /* Peel copies/bitcasts and any outer non-negative constant ptr_add (e.g. struct field). */
    uint64_t extra_off = 0u;
    PirOperand cur = ptr;
    const PirInst *pa = NULL;
    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *ins = &fn->insts.data[did];
        if ((ins->op == PIR_OP_COPY || ins->op == PIR_OP_BITCAST) && ins->operand_count >= 1u) {
            cur = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
            uint32_t obits = pir_scalar_int_bits(ins->ty);
            if (obits != ptr_bits) return false;
            uint64_t c_u64 = 0u;
            if (pir_op_const_int(fn, ins->operands[1], &c_u64)) {
                int64_t c_s64 = pir_sext_bits(c_u64, obits);
                if (c_s64 < 0 || (uint64_t)c_s64 > gsz - extra_off) return false;
                extra_off += (uint64_t)c_s64;
                cur = ins->operands[0];
                continue;
            }
            pa = ins;
            break;
        }
        return false;
    }
    if (!pa) return false;

    PirPtrInfo bpi = pir_alias_decompose(fn, pa->operands[0], target->ptr_bytes);
    if (bpi.kind != PIR_PTR_GLOBAL || !bpi.has_offset || bpi.offset < 0 || !bpi.global_name) {
        return false;
    }
    if (expected_global && strcmp(bpi.global_name, expected_global) != 0) {
        return false;
    }
    uint64_t base_off = (uint64_t)bpi.offset;
    if (base_off > gsz || extra_off > gsz - base_off) return false;
    uint64_t const_off = base_off + extra_off;
    if (req_align > 1u && (const_off % req_align) != 0u) return false;

    /* Analyze variable byte offset: idx, shl(idx, k), or mul(idx, const_stride). */
    PirOperand off_op = pa->operands[1];
    uint64_t max_byte_off = 0u;
    uint64_t stride_align = 1u;
    bool matched_scaled = false;

    if (off_op.kind == PIR_OPER_VAL && off_op.u.val < fn->values.len) {
        PirInstId oid = fn->values.data[off_op.u.val].def_inst;
        if (oid != PIR_INVALID_ID && oid < fn->insts.len) {
            const PirInst *oins = &fn->insts.data[oid];
            if (oins->op == PIR_OP_SHL && oins->operand_count == 2u &&
                pir_type_eq(oins->ty, pa->ty)) {
                uint64_t sh = 0u;
                if (pir_op_const_int(fn, oins->operands[1], &sh)) {
                    if ((oins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u) {
                        sh &= (uint64_t)(ptr_bits - 1u);
                    }
                    if (sh >= 1u && sh <= 4u && sh < ptr_bits) {
                        uint64_t max_idx = 0u;
                        if (!licm_bounded_u64_max(fn, oins->operands[0], 0u, &max_idx)) {
                            return false;
                        }
                        if (max_idx > (ptr_mask >> sh)) return false;
                        max_byte_off   = max_idx << sh;
                        stride_align   = UINT64_C(1) << sh;
                        matched_scaled = true;
                    }
                }
            } else if (oins->op == PIR_OP_MUL && oins->operand_count == 2u &&
                       pir_type_eq(oins->ty, pa->ty)) {
                uint64_t sc = 0u;
                PirOperand idx_op;
                bool has_sc = false;
                if (pir_op_const_int(fn, oins->operands[1], &sc)) {
                    sc &= ptr_mask;
                    idx_op = oins->operands[0];
                    has_sc = true;
                } else if (pir_op_const_int(fn, oins->operands[0], &sc)) {
                    sc &= ptr_mask;
                    idx_op = oins->operands[1];
                    has_sc = true;
                }
                if (has_sc && sc > 1u && sc <= 65536u) {
                    uint64_t max_idx = 0u;
                    if (!licm_bounded_u64_max(fn, idx_op, 0u, &max_idx)) {
                        return false;
                    }
                    if (max_idx > ptr_mask / sc) return false;
                    max_byte_off   = max_idx * sc;
                    stride_align   = sc;
                    matched_scaled = true;
                }
            }
        }
    }

    if (!matched_scaled) {
        if (!licm_bounded_u64_max(fn, off_op, 0u, &max_byte_off)) {
            return false;
        }
        stride_align = 1u;
    }

    if (req_align > 1u && (stride_align % req_align) != 0u) return false;
    return max_byte_off <= gsz - const_off &&
           (uint64_t)sz <= gsz - const_off - max_byte_off;
}

static bool licm_ptr_is_deref_safe(const PirModule *mod, const PirFunction *fn,
                                   const PirTargetSpec *target, const PirCfg *cfg,
                                   const PirDom *dom, const PirLoop *lp,
                                   PirBlockId at_blk, PirOperand ptr,
                                   uint32_t sz, uint32_t align) {
    uint32_t req_align = (align > 0u) ? align : sz;
    PirPtrInfo pi = pir_alias_decompose(fn, ptr, target->ptr_bytes);
    if (pi.kind == PIR_PTR_GLOBAL && pi.global_name) {
        uint32_t gi = pir_mod_find_global_by_name(mod, pi.global_name, pi.obj_id, NULL);
        if (gi < mod->globals.len) {
            const PirGlobal *g = &mod->globals.data[gi];
            if (g->linkage != PIR_LINK_EXTERN && !g->is_weak_extern &&
                g->seg != PIR_GSEG_TLS) {
                PirTypeLayout gly;
                memset(&gly, 0, sizeof(gly));
                gly.align = 1u;
                if (g->has_type) gly = pir_type_layout(mod, target, g->type);
                uint64_t gsz = g->flat_size > 0u ? g->flat_size : gly.size;
                uint32_t ga  = g->align ? g->align : gly.align;
                if (gsz > 0u) {
                    if (pi.has_offset && pi.offset >= 0 &&
                        (uint64_t)pi.offset <= gsz &&
                        (uint64_t)sz <= gsz - (uint64_t)pi.offset &&
                        (req_align <= 1u ||
                         (ga >= req_align && ((uint64_t)pi.offset % req_align) == 0u))) {
                        return true;
                    }
                    if (!pi.has_offset &&
                        licm_bounded_global_ptr_in_bounds(fn, target, ptr, pi.global_name,
                                                          gsz, ga, sz, req_align)) {
                        return true;
                    }
                }
            }
        }
    }
    if (pi.kind == PIR_PTR_ALLOCA && pi.has_offset && pi.offset >= 0 &&
        pi.obj_id < fn->insts.len && fn->insts.data[pi.obj_id].op == PIR_OP_ALLOCA_PTR) {
        const PirInst *al = &fn->insts.data[pi.obj_id];
        uint32_t al_align = al->align ? al->align : 1u;
        if ((uint64_t)pi.offset <= al->imm_u64 &&
            (uint64_t)sz <= al->imm_u64 - (uint64_t)pi.offset &&
            (req_align <= 1u ||
             (al_align >= req_align && ((uint64_t)pi.offset % req_align) == 0u)) &&
            alloca_init_dominates(mod, fn, dom, at_blk, pi.obj_id,
                                  (uint64_t)pi.offset, sz, target->ptr_bytes)) {
            return true;
        }
    }
    /* A pointer already non-volatile loaded or stored in a strictly dominating block with
     * >= size and compatible alignment is proven dereferenceable and initialized if no call
     * or stackrestore can occur between that access and the loop entry. Likewise, if
     * dominating accesses on the SAME base bracket [pi.offset, pi.offset + sz) within a
     * single 4 KiB span with compatible alignment, the interior field is provably
     * dereferenceable (e.g. struct fields like self->block_mask_ between sibling fields). */
    if (cfg && lp && at_blk > 0u && at_blk < dom->num_blocks) {
        bool pi_can_base = pi.has_offset &&
                           (pi.kind != PIR_PTR_UNKNOWN || pi.obj_id != PIR_INVALID_ID);
        bool has_lo = false, has_hi = false;
        bool span_align_ok = (req_align <= 1u);
        int64_t best_lo = 0, best_hi_end = 0;

        /* Unconditional non-volatile loads/stores in lp->header's trap-free, call-free,
         * barrier-free prefix execute on every loop entry and can prove exact or
         * same-base bracketed dereferenceability (e.g. struct fields between siblings). */
        if (at_blk == lp->header) {
            const PirBlock *hblk = &fn->blocks.data[at_blk];
            for (uint32_t j = 0u; j < hblk->insts.len; ++j) {
                const PirInst *q = &fn->insts.data[hblk->insts.data[j]];
                if (q->op == PIR_OP_STACKRESTORE ||
                    (pir_inst_effects(mod, fn, q) &
                     (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u) {
                    break;
                }
                if ((q->op != PIR_OP_LOAD && q->op != PIR_OP_STORE) ||
                    (q->flags & PIR_FLAG_VOLATILE) != 0u) {
                    continue;
                }
                uint32_t qsz = pir_type_bits(q->ty, target->ptr_bytes) / 8u;
                if (qsz == 0u) continue;
                PirOperand qptr = (q->op == PIR_OP_LOAD) ? q->operands[0] : q->operands[1];
                uint32_t q_align = (q->align > 0u) ? q->align : qsz;
                bool exact_align_ok = (req_align <= 1u ||
                                       (q_align >= req_align && (q_align % req_align) == 0u));
                if (qsz >= sz && exact_align_ok && pir_operand_eq_exact(ptr, qptr)) {
                    return true;
                }
                if (pi_can_base) {
                    PirPtrInfo qi = pir_alias_decompose(fn, qptr, target->ptr_bytes);
                    if (qi.has_offset &&
                        pir_alias_compare_bases(mod, &pi, &qi) == PIR_BASE_SAME) {
                        if (qsz >= sz && exact_align_ok && pi.offset == qi.offset) {
                            return true;
                        }
                        if (!span_align_ok && q_align >= req_align &&
                            (q_align % req_align) == 0u) {
                            uint64_t diff = (pi.offset >= qi.offset)
                                          ? ((uint64_t)pi.offset - (uint64_t)qi.offset)
                                          : ((uint64_t)qi.offset - (uint64_t)pi.offset);
                            if ((diff % (uint64_t)req_align) == 0u) {
                                span_align_ok = true;
                            }
                        }
                        if (qi.offset <= pi.offset) {
                            if (!has_lo || qi.offset > best_lo) {
                                best_lo = qi.offset;
                                has_lo  = true;
                            }
                        }
                        if (qi.offset <= INT64_MAX - (int64_t)qsz &&
                            pi.offset <= INT64_MAX - (int64_t)sz) {
                            int64_t q_end = qi.offset + (int64_t)qsz;
                            if (q_end >= pi.offset + (int64_t)sz) {
                                if (!has_hi || q_end < best_hi_end) {
                                    best_hi_end = q_end;
                                    has_hi      = true;
                                }
                            }
                        }
                        if (has_lo && has_hi && span_align_ok &&
                            (uint64_t)best_hi_end - (uint64_t)best_lo <= 4096u) {
                            return true;
                        }
                    }
                }
            }
        }

        PirBlockId d = dom->idom[at_blk];
        for (uint32_t steps = 0u; d != PIR_INVALID_ID && d < fn->blocks.len && d != at_blk &&
             steps < fn->blocks.len; ++steps) {
            const PirBlock *dblk = &fn->blocks.data[d];
            for (uint32_t j = 0u; j < dblk->insts.len; ++j) {
                const PirInst *q = &fn->insts.data[dblk->insts.data[j]];
                if ((q->op != PIR_OP_LOAD && q->op != PIR_OP_STORE) ||
                    (q->flags & PIR_FLAG_VOLATILE) != 0u) {
                    continue;
                }
                uint32_t qsz = pir_type_bits(q->ty, target->ptr_bytes) / 8u;
                if (qsz == 0u) continue;
                PirOperand qptr = (q->op == PIR_OP_LOAD) ? q->operands[0] : q->operands[1];
                bool exact_align_ok = (align <= 1u || (q->align >= align && (q->align % align) == 0u));
                if (qsz >= sz && exact_align_ok && pir_operand_eq_exact(ptr, qptr)) {
                    if (licm_no_call_between_dom_and_loop(mod, fn, cfg, lp, d, j)) {
                        return true;
                    }
                    continue;
                }
                if (pi_can_base) {
                    PirPtrInfo qi = pir_alias_decompose(fn, qptr, target->ptr_bytes);
                    if (qi.has_offset &&
                        pir_alias_compare_bases(mod, &pi, &qi) == PIR_BASE_SAME &&
                        licm_no_call_between_dom_and_loop(mod, fn, cfg, lp, d, j)) {
                        if (qsz >= sz && exact_align_ok && pi.offset == qi.offset) {
                            return true;
                        }
                        if (!span_align_ok && q->align >= req_align &&
                            (q->align % req_align) == 0u) {
                            uint64_t diff = (pi.offset >= qi.offset)
                                          ? ((uint64_t)pi.offset - (uint64_t)qi.offset)
                                          : ((uint64_t)qi.offset - (uint64_t)pi.offset);
                            if ((diff % (uint64_t)req_align) == 0u) {
                                span_align_ok = true;
                            }
                        }
                        if (qi.offset <= pi.offset) {
                            if (!has_lo || qi.offset > best_lo) {
                                best_lo = qi.offset;
                                has_lo  = true;
                            }
                        }
                        if (qi.offset <= INT64_MAX - (int64_t)qsz &&
                            pi.offset <= INT64_MAX - (int64_t)sz) {
                            int64_t q_end = qi.offset + (int64_t)qsz;
                            if (q_end >= pi.offset + (int64_t)sz) {
                                if (!has_hi || q_end < best_hi_end) {
                                    best_hi_end = q_end;
                                    has_hi      = true;
                                }
                            }
                        }
                        if (has_lo && has_hi && span_align_ok &&
                            (uint64_t)best_hi_end - (uint64_t)best_lo <= 4096u) {
                            return true;
                        }
                    }
                }
            }
            if (d == 0u || dom->idom[d] == d) break;
            d = dom->idom[d];
        }
    }
    return false;
}

static bool licm_mem_inst_folds_disp(const PirTargetSpec *target, const PirInst *u, int64_t off) {
    uint8_t ptr_b = target ? target->ptr_bytes : 8u;
    uint32_t mem_bytes = pir_type_bits(u->ty, ptr_b) / 8u;
    bool is_fp = pir_type_is_float(u->ty) || u->ty.kind == PIR_TYPE_VECTOR;
    uint16_t as = (u->op == PIR_OP_STORE && u->operand_count >= 2u)
                  ? u->operands[1].type.addrspace
                  : (u->operand_count >= 1u ? u->operands[0].type.addrspace : 0u);
    return pir_target_mem_disp_fits(target, off, mem_bytes, is_fp, u->align, as);
}

/* True if `rv` (result of `ptr_add(base, off)`) is only consumed by memory accesses
 * (or foldable ptr_add chains) where `off` folds into the target addressing mode for free. */
static bool licm_val_uses_fold_disp(const PirFunction *fn, const PirTargetSpec *target,
                                    PirValueId rv, int64_t off, bool allow_var_ptr_add) {
    if (rv == PIR_INVALID_ID || rv >= fn->values.len) return false;
    if (off < -(INT64_C(1) << 28) || off > (INT64_C(1) << 28)) return false;
    bool has_bid = pir_target_has_base_index_disp_mem(target);
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (u->op == PIR_OP_DBG_DECLARE || u->op == PIR_OP_DBG_VALUE) continue;
            uint32_t nt = pir_inst_target_count(u);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(u, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val == rv) {
                        return false;
                    }
                }
            }
            for (uint32_t k = 0u; k < u->operand_count; ++k) {
                if (u->operands[k].kind != PIR_OPER_VAL || u->operands[k].u.val != rv) continue;
                if (u->op == PIR_OP_LOAD && k == 0u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) return false;
                } else if (u->op == PIR_OP_STORE && k == 1u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) return false;
                } else if (u->op == PIR_OP_PTR_ADD && k == 0u && u->operand_count == 2u) {
                    int64_t off2 = 0;
                    if (pir_ptr_add_const_offset(u, &off2)) {
                        if ((off2 > 0 && off > INT64_MAX - off2) ||
                            (off2 < 0 && off < INT64_MIN - off2)) {
                            return false;
                        }
                        int64_t sum = off + off2;
                        if (sum < -2048 || sum > 2047) {
                            if (!has_bid || sum < -(INT64_C(1) << 28) || sum > (INT64_C(1) << 28)) {
                                return false;
                            }
                        }
                    } else if (!allow_var_ptr_add || !has_bid) {
                        return false;
                    }
                } else {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool licm_is_free_disp_ptr_add(const PirFunction *fn, const PirTargetSpec *target,
                                      const PirInst *ins) {
    int64_t off = 0;
    if (!pir_ptr_add_const_offset(ins, &off)) return false;
    return licm_val_uses_fold_disp(fn, target, ins->results[0], off, true);
}

/* Precompute for every ValueId defined by a constant-offset ptr_add whether all uses
 * fold its displacement for free (matching licm_val_uses_fold_disp(..., true)).
 * Values: 0 = no, 1 = yes, 2 = mutated/unknown (fall back to licm_is_free_disp_ptr_add). */
static uint8_t *licm_build_pa_all_fold(const PirFunction *fn, const PirTargetSpec *target,
                                       uint32_t *cap_out) {
    uint32_t nv = fn->values.len;
    *cap_out = nv;
    if (nv == 0u) return NULL;
    uint8_t *fold = (uint8_t *)calloc(nv, sizeof(uint8_t));
    int64_t *offs = (int64_t *)malloc(nv * sizeof(int64_t));
    if (!fold || !offs) abort();

    bool any_pa = false;
    for (uint32_t v = 0u; v < nv; ++v) {
        PirInstId did = fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) continue;
        int64_t off = 0;
        if (pir_ptr_add_const_offset(&fn->insts.data[did], &off) &&
            off >= -(INT64_C(1) << 28) && off <= (INT64_C(1) << 28)) {
            fold[v] = 1u;
            offs[v] = off;
            any_pa  = true;
        }
    }
    if (!any_pa) {
        free(offs);
        return fold;
    }

    bool has_bid = pir_target_has_base_index_disp_mem(target);
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(u)) continue;
            uint32_t nt = pir_inst_target_count(u);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(u, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        fold[bt->args[a].u.val] = 0u;
                    }
                }
            }
            for (uint32_t k = 0u; k < u->operand_count; ++k) {
                if (u->operands[k].kind != PIR_OPER_VAL) continue;
                PirValueId rv = u->operands[k].u.val;
                if (rv >= nv || fold[rv] == 0u) continue;
                int64_t off = offs[rv];
                if (u->op == PIR_OP_LOAD && k == 0u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) fold[rv] = 0u;
                } else if (u->op == PIR_OP_STORE && k == 1u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) fold[rv] = 0u;
                } else if (u->op == PIR_OP_PTR_ADD && k == 0u && u->operand_count == 2u) {
                    int64_t off2 = 0;
                    if (pir_ptr_add_const_offset(u, &off2)) {
                        int64_t sum = 0;
                        if (!pir_safe_add_i64(off, off2, &sum)) {
                            fold[rv] = 0u;
                        } else if (sum < -2048 || sum > 2047) {
                            if (!has_bid || sum < -(INT64_C(1) << 28) || sum > (INT64_C(1) << 28)) {
                                fold[rv] = 0u;
                            }
                        }
                    } else if (!has_bid) {
                        fold[rv] = 0u;
                    }
                } else {
                    fold[rv] = 0u;
                }
            }
        }
    }
    free(offs);
    return fold;
}

typedef struct {
    PirOperand ptr;
    PirPtrInfo info;
    uint32_t   size;
    uint8_t    tbaa;
} LicmLoopStore;

typedef struct {
    LicmLoopStore *data;
    uint32_t       len;
    uint32_t       cap;
    bool           built;
} LicmLoopStoreList;

static void licm_collect_loop_stores(const PirFunction *fn, const PirTargetSpec *target,
                                     const PirLoop *lp, LicmLoopStoreList *stores) {
    stores->len = 0u;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *st = &fn->insts.data[blk->insts.data[j]];
            if (st->op == PIR_OP_STORE) {
                LicmLoopStore ls;
                ls.ptr  = st->operands[1];
                ls.info = pir_alias_decompose(fn, st->operands[1], target->ptr_bytes);
                ls.size = pir_type_bits(st->ty, target->ptr_bytes) / 8u;
                ls.tbaa = licm_inst_tbaa(st);
                PIR_VEC_PUSH(stores, ls);
            }
        }
    }
    stores->built = true;
}

/* True if `op` is loop-invariant or a loop-internal `ptr_add(inv_base, const_imm)`. */
static bool licm_op_is_inv_or_inv_const_pa(const PirFunction *fn, const PirLoop *lp,
                                           PirOperand op, const PirInst **out_pa) {
    if (out_pa) *out_pa = NULL;
    if (op_is_invariant(fn, lp, op)) return true;
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *pa = &fn->insts.data[did];
    int64_t off = 0;
    if (pir_ptr_add_const_offset(pa, &off) && op_is_invariant(fn, lp, pa->operands[0])) {
        if (out_pa) *out_pa = pa;
        return true;
    }
    return false;
}

static bool load_is_safe_to_hoist(const PirModule *mod, const PirFunction *fn,
                                  const PirTargetSpec *target, const PirCfg *cfg,
                                  const PirDom *dom, const PirLoop *lp,
                                  PirBlockId b, uint32_t inst_idx,
                                  const PirInst *ins, bool has_barrier,
                                  const LicmNonEsc *non_esc, LicmLoopStoreList *stores) {
    if (ins->op != PIR_OP_LOAD || (ins->flags & PIR_FLAG_VOLATILE)) return false;
    if (!licm_op_is_hoist_inv(mod, fn, lp, ins->operands[0], 0u)) return false;

    uint32_t lsz = pir_type_bits(ins->ty, target->ptr_bytes) / 8u;
    if (lsz == 0u) return false;

    PirPtrInfo linfo = pir_alias_decompose(fn, ins->operands[0], target->ptr_bytes);
    if (has_barrier) {
        bool l_non_esc = (linfo.kind == PIR_PTR_ALLOCA && non_esc && non_esc->non_esc &&
                          linfo.obj_id < non_esc->cap && non_esc->non_esc[linfo.obj_id]);
        if (!l_non_esc ||
            !licm_loop_calls_ignore_alloca(mod, fn, lp, non_esc, linfo.obj_id,
                                           target->ptr_bytes, NULL)) {
            return false;
        }
    }

    if (!stores->built) {
        licm_collect_loop_stores(fn, target, lp, stores);
    }

    /* Verify no store inside the loop may alias this load. */
    if (stores->len > 0u) {
        uint8_t ltbaa = licm_inst_tbaa(ins);
        for (uint32_t si = 0u; si < stores->len; ++si) {
            const LicmLoopStore *ls = &stores->data[si];
            PirAliasResult ar = licm_alias_query_info(mod, non_esc, ins->operands[0], &linfo, lsz,
                                                      ls->ptr, &ls->info, ls->size,
                                                      target->ptr_bytes);
            if (ar == PIR_ALIAS_MAY && (!linfo.has_offset || !ls->info.has_offset)) {
                PirAliasResult r2 = pir_alias_query_mod(mod, fn, ins->operands[0], lsz,
                                                        ls->ptr, ls->size, target->ptr_bytes);
                if (r2 != PIR_ALIAS_MAY) ar = r2;
            }
            if (ar == PIR_ALIAS_MAY && pir_tbaa_noalias(ltbaa, ls->tbaa) &&
                !licm_ptrs_proven_overlap(mod, ins->operands[0], &linfo, ls->ptr, &ls->info)) {
                ar = PIR_ALIAS_NO;
            }
            if (ar != PIR_ALIAS_NO) {
                return false;
            }
        }
    }

    /* Dereference safety: a header load is guaranteed to execute on loop entry only if
     * no preceding instruction in the header can trap, diverge, or exit. Otherwise, only
     * provably dereferenceable loads (known stack allocas, defined globals, or already
     * accessed along every dominating path without intervening calls) are safe to speculate. */
    if (b == lp->header) {
        const PirBlock *hblk = &fn->blocks.data[b];
        bool preceded_by_hazard = false;
        for (uint32_t k = 0u; k < inst_idx; ++k) {
            const PirInst *pre_ins = &fn->insts.data[hblk->insts.data[k]];
            uint32_t peff = pir_inst_effects(mod, fn, pre_ins);
            if ((peff & PIR_EFF_MAY_TRAP) != 0u ||
                ((peff & PIR_EFF_REAL_CALL) != 0u && !licm_is_pure_hoistable(mod, fn, pre_ins))) {
                preceded_by_hazard = true;
                break;
            }
        }
        if (!preceded_by_hazard) return true;
    }
    return licm_ptr_is_deref_safe(mod, fn, target, cfg, dom, lp, lp->header,
                                  ins->operands[0], lsz, ins->align);
}

static bool licm_has_trap_flag(uint32_t flags) {
    return (flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u;
}

/* True when `ins` is a non-trapping integer negation `sub(0, x)` whose only
 * non-debug use in `fn` is a same-block `ptr_add(base, neg)` (offset operand)
 * or `add(a, neg)` / `add(neg, a)`. Hoisting it breaks backend `sub` fusion
 * while adding a loop-wide GP register. */
static bool licm_is_free_neg_for_add(const PirFunction *fn, PirBlockId b, const PirInst *ins) {
    if (!fn || !ins) return false;
    if (ins->op != PIR_OP_SUB || ins->operand_count != 2u ||
        ins->ty.kind != PIR_TYPE_SCALAR || pir_scalar_is_float(ins->ty.u.scalar) ||
        ins->results[0] == PIR_INVALID_ID || ins->operands[1].kind != PIR_OPER_VAL ||
        licm_has_trap_flag(ins->flags)) {
        return false;
    }
    uint32_t bits = pir_scalar_int_bits(ins->ty);
    if (bits == 0u) return false;
    uint64_t zc = 0u;
    if (!pir_op_const_int(fn, ins->operands[0], &zc) || (zc & pir_mask_bits(bits)) != 0u) {
        return false;
    }
    PirValueId rv = ins->results[0];
    uint32_t use_count = 0u;
    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[bi];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(u)) continue;
            uint32_t nt = pir_inst_target_count(u);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(u, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val == rv) {
                        return false;
                    }
                }
            }
            for (uint32_t k = 0u; k < u->operand_count; ++k) {
                if (u->operands[k].kind != PIR_OPER_VAL || u->operands[k].u.val != rv) continue;
                if (bi != b || use_count > 0u) return false;
                bool ok_use = (u->op == PIR_OP_PTR_ADD && u->operand_count == 2u && k == 1u) ||
                              (u->op == PIR_OP_ADD && u->operand_count == 2u &&
                               (k == 0u || k == 1u));
                if (!ok_use) return false;
                use_count++;
            }
        }
    }
    return use_count == 1u;
}

static PirInstId licm_insert_before_term(PirFunction *fn, PirBlockId blk_id, PirInst new_ins) {
    uint32_t len = fn->blocks.data[blk_id].insts.len;
    uint32_t pos = (len > 0u) ? (len - 1u) : 0u;
    return pir_block_insert_inst_at(fn, blk_id, pos, new_ins);
}

/* Clone an un-hoisted loop-internal pure CONST, non-TLS ADDR, or const ptr_add chain into
 * `pre` before its terminator so a hoisted consumer has valid SSA dominance while leaving
 * the original in-loop definition intact for any remaining in-loop rematerialized uses. */
static PirOperand licm_materialize_in_preheader(PirModule *mod, PirFunction *fn,
                                                const PirLoop *lp, PirBlockId pre,
                                                PirOperand op, uint32_t depth,
                                                uint8_t *pa_all_fold, uint32_t pa_fold_cap) {
    if (op_is_invariant(fn, lp, op) || depth >= 4u) return op;
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return op;
    PirValueId orig_v = op.u.val;
    PirInstId did = fn->values.data[orig_v].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return op;

    PirInst copy = fn->insts.data[did];
    PirType vty  = fn->values.data[orig_v].type;
    PirOperand *ops = pir_alloc_ops(mod, copy.operand_count);
    for (uint32_t k = 0u; k < copy.operand_count; ++k) {
        ops[k] = copy.operands[k];
    }
    for (uint32_t k = 0u; k < copy.operand_count; ++k) {
        if (!op_is_invariant(fn, lp, ops[k])) {
            ops[k] = licm_materialize_in_preheader(mod, fn, lp, pre, ops[k], depth + 1u,
                                                   pa_all_fold, pa_fold_cap);
        }
    }
    copy.operands = ops;
    pir_inst_clear_spec_flags(&copy);
    PirValueId nv = pir_fn_new_val(mod, fn, "lhoist_m", vty, pre, PIR_INVALID_ID, 0u);
    copy.results[0] = nv;
    licm_insert_before_term(fn, pre, copy);
    if (pa_all_fold && orig_v < pa_fold_cap && copy.op == PIR_OP_PTR_ADD) {
        pa_all_fold[orig_v] = 2u;
    }
    return pir_op_val(nv, vty);
}

static void licm_remove_inst_at(PirFunction *fn, PirBlockId blk_id, uint32_t pos) {
    PirInstIdVec *list = &fn->blocks.data[blk_id].insts;
    if (pos >= list->len) return;
    PirInstId iid = list->data[pos];
    const PirInst *ins = &fn->insts.data[iid];
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv != PIR_INVALID_ID && rv < fn->values.len) {
            fn->values.data[rv].def_inst  = PIR_INVALID_ID;
            fn->values.data[rv].def_block = PIR_INVALID_ID;
        }
    }
    for (uint32_t k = pos; k + 1u < list->len; ++k) {
        list->data[k] = list->data[k + 1u];
    }
    list->len--;
}

static void licm_append_edge_arg(PirModule *mod, PirBranchTarget *bt, PirOperand arg) {
    uint32_t old_n = bt->arg_count;
    PirOperand *na = pir_alloc_ops(mod, old_n + 1u);
    for (uint32_t k = 0u; k < old_n; ++k) {
        na[k] = bt->args[k];
    }
    na[old_n]     = arg;
    bt->args      = na;
    bt->arg_count = old_n + 1u;
}

static void licm_append_all_edge_args(PirModule *mod, PirInst *term, PirBlockId hdr, PirOperand arg) {
    uint32_t nt = pir_inst_target_count(term);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        PirBranchTarget *bt = pir_inst_target(term, ti);
        if (bt->target == hdr) {
            licm_append_edge_arg(mod, bt, arg);
        }
    }
}

static bool licm_match_add_inv_var(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                                   const PirInst *add_ins, PirType idx_ty,
                                   PirOperand *inv_out, PirOperand *var_out) {
    if (add_ins->op != PIR_OP_ADD || add_ins->operand_count != 2u) return false;
    if (!pir_type_eq(add_ins->ty, idx_ty) || licm_has_trap_flag(add_ins->flags)) return false;

    PirOperand o0 = add_ins->operands[0];
    PirOperand o1 = add_ins->operands[1];
    bool inv0 = op_is_invariant(fn, lp, o0);
    bool inv1 = op_is_invariant(fn, lp, o1);
    if (inv0 == inv1) return false;

    PirOperand inv_op = inv0 ? o0 : o1;
    PirOperand var_op = inv0 ? o1 : o0;
    if (inv_op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &inv_op)) return false;
    if (var_op.kind != PIR_OPER_VAL) return false;
    if (!pir_type_eq(inv_op.type, idx_ty) || !pir_type_eq(var_op.type, idx_ty)) return false;

    uint64_t cv = 0u;
    if (pir_op_const_int(fn, inv_op, &cv) && cv == 0u) return false;

    *inv_out = inv_op;
    *var_out = var_op;
    return true;
}

/* Count distinct GP/pointer or FP/vector values live into lp (defined outside lp and
 * used inside lp) plus matching header block parameters, to cap hoisting pressure. */
static uint32_t licm_count_loop_pressure(const PirFunction *fn, const PirLoop *lp, bool count_fp) {
    uint32_t nv = fn->values.len;
    bool *seen = (bool *)calloc(nv > 0u ? nv : 1u, sizeof(bool));
    if (!seen) abort();
    uint32_t cnt = 0u;
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    for (uint32_t p = 0u; p < hblk->params.len; ++p) {
        PirValueId pv = hblk->params.data[p];
        if (pv >= nv || seen[pv]) continue;
        bool is_fp = pir_type_is_float(fn->values.data[pv].type) ||
                     fn->values.data[pv].type.kind == PIR_TYPE_VECTOR;
        if (is_fp == count_fp) {
            seen[pv] = true;
            cnt++;
        }
    }
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                PirValueId v = ins->operands[k].u.val;
                if (v >= nv || seen[v]) continue;
                bool is_fp = pir_type_is_float(fn->values.data[v].type) ||
                             fn->values.data[v].type.kind == PIR_TYPE_VECTOR;
                if (is_fp != count_fp) continue;
                if (op_is_invariant(fn, lp, ins->operands[k])) {
                    seen[v] = true;
                    cnt++;
                }
            }
        }
    }
    free(seen);
    return cnt;
}

static uint32_t licm_count_loop_gp_pressure(const PirFunction *fn, const PirLoop *lp) {
    return licm_count_loop_pressure(fn, lp, false);
}

/* True if `lp` contains another ptr_add with the same invariant `base_op` (e.g. unrolled
 * accesses a[v+1], a[v+2], a[v+3], a[v+4]), so sharing an in-loop base+var*scale saves N-1 regs. */
static bool licm_loop_has_sibling_base_ptr_add(const PirFunction *fn, const PirLoop *lp,
                                               PirInstId self_iid, PirOperand base_op) {
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId oiid = blk->insts.data[j];
            if (oiid == self_iid) continue;
            const PirInst *o = &fn->insts.data[oiid];
            if (o->op == PIR_OP_PTR_ADD && o->operand_count == 2u &&
                pir_operand_eq_exact(o->operands[0], base_op)) {
                return true;
            }
        }
    }
    return false;
}

/* Loop-Invariant Base Splitting:
 * Split ptr_add(base, (inv + var) [<< k | * inv_S]) into:
 *   - When `inv` is a constant whose scaled byte displacement folds for free into target
 *     load/store addressing modes (always on x86/non-scaled-index RISC, or when multiple
 *     offsets share `base` / GP pressure is high on scaled-index RISC like ARM64/Thumb-2):
 *       in-loop: base_var = ptr_add(base, var [<< k | * S])
 *       in-loop: res      = ptr_add(base_var, const_disp)
 *     so GVN CSEs `base_var` across unrolled accesses and ZERO extra base pointers stay
 *     live across the loop!
 *   - Otherwise:
 *       preheader: inv_base = ptr_add(base, inv [<< k | * inv_S])
 *       in-loop:   res      = ptr_add(inv_base, var [<< k | * inv_S]) */
static bool licm_try_split_inv_base(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                    const PirCfg *cfg, PirLoop *lp, PirBlockId b,
                                    uint32_t *j_io, uint32_t *split_count_io,
                                    LicmNonEsc *non_esc, bool *rebuilt_needed) {
    bool tight_gp = (target && target->caps.alloc_gpr > 0u && target->caps.alloc_gpr <= 10u);
    PirInstId iid = fn->blocks.data[b].insts.data[*j_io];
    const PirInst *ins = &fn->insts.data[iid];
    if (ins->op != PIR_OP_PTR_ADD || ins->operand_count != 2u) return false;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;

    uint32_t pbits = pir_scalar_int_bits(ins->ty);
    if (!target || pbits == 0u || pbits != (uint32_t)target->ptr_bytes * 8u) return false;

    PirOperand base_op = ins->operands[0];
    PirOperand off_op  = ins->operands[1];
    if (base_op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &base_op)) return false;
    if (!op_is_invariant(fn, lp, base_op)) return false;
    if (off_op.kind != PIR_OPER_VAL || op_is_invariant(fn, lp, off_op)) return false;
    if (off_op.u.val >= fn->values.len) return false;

    PirInstId def_id = fn->values.data[off_op.u.val].def_inst;
    if (def_id == PIR_INVALID_ID || def_id >= fn->insts.len) return false;
    const PirInst *def = &fn->insts.data[def_id];
    if (!pir_type_eq(def->ty, ins->ty) || licm_has_trap_flag(def->flags)) return false;

    enum { SPLIT_NONE = 0, SPLIT_SHL = 1, SPLIT_MUL = 2 } skind = SPLIT_NONE;
    PirOperand inv_op;
    PirOperand var_op;
    PirOperand scale_op;
    memset(&inv_op, 0, sizeof(inv_op));
    memset(&var_op, 0, sizeof(var_op));
    memset(&scale_op, 0, sizeof(scale_op));
    uint32_t shift_k = 0u;
    bool matched = false;

    if (licm_match_add_inv_var(mod, fn, lp, def, ins->ty, &inv_op, &var_op)) {
        skind   = SPLIT_NONE;
        matched = true;
    } else if (def->op == PIR_OP_SHL && def->operand_count == 2u) {
        uint64_t sh = 0u;
        if (def->operands[0].kind == PIR_OPER_VAL &&
            pir_op_const_int(fn, def->operands[1], &sh) && sh >= 1u && sh <= 3u &&
            def->operands[0].u.val < fn->values.len) {
            PirInstId aid = fn->values.data[def->operands[0].u.val].def_inst;
            if (aid != PIR_INVALID_ID && aid < fn->insts.len &&
                licm_match_add_inv_var(mod, fn, lp, &fn->insts.data[aid], ins->ty, &inv_op, &var_op)) {
                skind   = SPLIT_SHL;
                shift_k = (uint32_t)sh;
                matched = true;
            }
        }
    } else if (def->op == PIR_OP_MUL && def->operand_count == 2u) {
        for (int side = 0; side < 2 && !matched; ++side) {
            PirOperand sop = def->operands[side];
            PirOperand aop = def->operands[1 - side];
            if (!op_is_invariant(fn, lp, sop) || sop.kind == PIR_OPER_UNDEF ||
                pir_op_is_tls_sym(mod, &sop) || !pir_type_eq(sop.type, ins->ty)) {
                continue;
            }
            uint64_t sc = 0u;
            if (pir_op_const_int(fn, sop, &sc) && (sc == 0u || sc == 1u)) continue;
            if (aop.kind != PIR_OPER_VAL || aop.u.val >= fn->values.len) continue;
            PirInstId aid = fn->values.data[aop.u.val].def_inst;
            if (aid != PIR_INVALID_ID && aid < fn->insts.len &&
                licm_match_add_inv_var(mod, fn, lp, &fn->insts.data[aid], ins->ty, &inv_op, &var_op)) {
                skind    = SPLIT_MUL;
                scale_op = sop;
                matched  = true;
            }
        }
    }
    if (!matched) return false;

    PirType  idx_ty   = ins->ty;
    PirType  ptr_ty   = fn->values.data[ins->results[0]].type;
    uint32_t src_line = ins->src_line;
    uint32_t loc_idx  = ins->loc_idx;

    /* Check if the invariant part is a small constant displacement that folds for free. */
    uint64_t inv_u = 0u;
    bool has_const_disp = false;
    int64_t const_disp = 0;
    if (pir_op_const_int(fn, inv_op, &inv_u)) {
        int64_t inv_s = pir_sext_bits(inv_u, pbits);
        if (skind == SPLIT_NONE) {
            const_disp = inv_s;
            has_const_disp = true;
        } else if (skind == SPLIT_SHL) {
            if (inv_s >= -(INT64_C(1) << 24) && inv_s <= (INT64_C(1) << 24)) {
                const_disp = inv_s * (INT64_C(1) << shift_k);
                has_const_disp = true;
            }
        } else if (skind == SPLIT_MUL) {
            uint64_t sc_u = 0u;
            if (pir_op_const_int(fn, scale_op, &sc_u)) {
                int64_t sc_s = pir_sext_bits(sc_u, pbits);
                if (inv_s >= -32768 && inv_s <= 32767 && sc_s >= -32768 && sc_s <= 32767) {
                    const_disp = inv_s * sc_s;
                    has_const_disp = true;
                }
            }
        }
    }

    bool keep_disp_in_loop = false;
    if (has_const_disp && const_disp != 0 &&
        licm_val_uses_fold_disp(fn, target, ins->results[0], const_disp, false)) {
        bool has_bid = pir_target_has_base_index_disp_mem(target);
        if (has_bid || !pir_target_has_scaled_indexed_mem(target)) {
            keep_disp_in_loop = true;
        } else if (licm_loop_has_sibling_base_ptr_add(fn, lp, iid, base_op)) {
            keep_disp_in_loop = true;
        } else {
            uint32_t gpr_lim = (target->caps.alloc_gpr > 4u)
                               ? (uint32_t)(target->caps.alloc_gpr - 4u) : 2u;
            if (licm_count_loop_gp_pressure(fn, lp) >= gpr_lim) {
                keep_disp_in_loop = true;
            }
        }
    }

    if (keep_disp_in_loop) {
        /* Emit in-loop: base_var = ptr_add(base, var [<< k | * S]); res = ptr_add(base_var, const_disp). */
        PirOperand var_off_op = var_op;
        if (skind == SPLIT_SHL) {
            PirValueId vsh_v = pir_fn_new_val(mod, fn, "var_sh", idx_ty, b, PIR_INVALID_ID, 0u);
            PirInst vsh = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
            vsh.operand_count = 2u;
            vsh.operands      = pir_alloc_ops(mod, 2u);
            vsh.operands[0]   = var_op;
            vsh.operands[1]   = pir_op_imm_i(shift_k, false, idx_ty);
            vsh.results[0]    = vsh_v;
            pir_block_insert_inst_at(fn, b, *j_io, vsh);
            (*j_io)++;
            var_off_op = pir_op_val(vsh_v, idx_ty);
        } else if (skind == SPLIT_MUL) {
            PirValueId vml_v = pir_fn_new_val(mod, fn, "var_ml", idx_ty, b, PIR_INVALID_ID, 0u);
            PirInst vml = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
            vml.operand_count = 2u;
            vml.operands      = pir_alloc_ops(mod, 2u);
            vml.operands[0]   = var_op;
            vml.operands[1]   = scale_op;
            vml.results[0]    = vml_v;
            pir_block_insert_inst_at(fn, b, *j_io, vml);
            (*j_io)++;
            var_off_op = pir_op_val(vml_v, idx_ty);
        }

        PirValueId bv_v = pir_fn_new_val(mod, fn, "var_bp", ptr_ty, b, PIR_INVALID_ID, 0u);
        PirInst bv_pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, src_line, loc_idx);
        bv_pa.flags         = PIR_FLAG_NONE;
        bv_pa.operand_count = 2u;
        bv_pa.operands      = pir_alloc_ops(mod, 2u);
        bv_pa.operands[0]   = base_op;
        bv_pa.operands[1]   = var_off_op;
        bv_pa.results[0]    = bv_v;
        pir_block_insert_inst_at(fn, b, *j_io, bv_pa);
        (*j_io)++;

        uint64_t disp_mag = (const_disp < 0)
                            ? (UINT64_C(0) - (uint64_t)const_disp)
                            : (uint64_t)const_disp;
        PirInst *mut_ins = &fn->insts.data[iid];
        mut_ins->operands[0] = pir_op_val(bv_v, ptr_ty);
        mut_ins->operands[1] = pir_op_imm_i(disp_mag, const_disp < 0, idx_ty);
        mut_ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;

        if (non_esc && non_esc->non_esc) {
            PirPtrInfo bpi = pir_alias_decompose(fn, base_op, target->ptr_bytes);
            if (bpi.kind == PIR_PTR_ALLOCA && bpi.obj_id < non_esc->cap &&
                non_esc->non_esc[bpi.obj_id]) {
                PirPtrInfo npi = pir_alias_decompose(fn, pir_op_val(mut_ins->results[0], ptr_ty),
                                                     target->ptr_bytes);
                if (npi.kind != PIR_PTR_ALLOCA || npi.obj_id != bpi.obj_id) {
                    non_esc->non_esc[bpi.obj_id] = false;
                }
            }
        }
        return true;
    }

    if (tight_gp && *split_count_io >= 2u) return false;
    if (tight_gp &&
        licm_count_loop_gp_pressure(fn, lp) >=
            (uint32_t)(target->caps.alloc_gpr > 2u ? target->caps.alloc_gpr - 2u : 1u)) {
        return false;
    }

    uint32_t prev_nblks = fn->blocks.len;
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;
    (*split_count_io)++;

    /* Emit inv_off and inv_base in preheader. */
    PirOperand inv_off_op = inv_op;
    if (skind == SPLIT_SHL) {
        PirValueId sh_v = pir_fn_new_val(mod, fn, "inv_sh", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst sh = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
        sh.operand_count = 2u;
        sh.operands      = pir_alloc_ops(mod, 2u);
        sh.operands[0]   = inv_op;
        sh.operands[1]   = pir_op_imm_i(shift_k, false, idx_ty);
        sh.results[0]    = sh_v;
        licm_insert_before_term(fn, pre, sh);
        inv_off_op = pir_op_val(sh_v, idx_ty);
    } else if (skind == SPLIT_MUL) {
        PirValueId ml_v = pir_fn_new_val(mod, fn, "inv_ml", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst ml = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
        ml.operand_count = 2u;
        ml.operands      = pir_alloc_ops(mod, 2u);
        ml.operands[0]   = inv_op;
        ml.operands[1]   = scale_op;
        ml.results[0]    = ml_v;
        licm_insert_before_term(fn, pre, ml);
        inv_off_op = pir_op_val(ml_v, idx_ty);
    }

    PirValueId inv_base_v = pir_fn_new_val(mod, fn, "inv_bp", ptr_ty, pre, PIR_INVALID_ID, 0u);
    PirInst iba = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, src_line, loc_idx);
    iba.flags         = PIR_FLAG_NONE;
    iba.operand_count = 2u;
    iba.operands      = pir_alloc_ops(mod, 2u);
    iba.operands[0]   = base_op;
    iba.operands[1]   = inv_off_op;
    iba.results[0]    = inv_base_v;
    licm_insert_before_term(fn, pre, iba);

    /* Emit var_off right before the ptr_add inside the loop. */
    PirOperand var_off_op = var_op;
    if (skind == SPLIT_SHL) {
        PirValueId vsh_v = pir_fn_new_val(mod, fn, "var_sh", idx_ty, b, PIR_INVALID_ID, 0u);
        PirInst vsh = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
        vsh.operand_count = 2u;
        vsh.operands      = pir_alloc_ops(mod, 2u);
        vsh.operands[0]   = var_op;
        vsh.operands[1]   = pir_op_imm_i(shift_k, false, idx_ty);
        vsh.results[0]    = vsh_v;
        pir_block_insert_inst_at(fn, b, *j_io, vsh);
        (*j_io)++;
        var_off_op = pir_op_val(vsh_v, idx_ty);
    } else if (skind == SPLIT_MUL) {
        PirValueId vml_v = pir_fn_new_val(mod, fn, "var_ml", idx_ty, b, PIR_INVALID_ID, 0u);
        PirInst vml = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
        vml.operand_count = 2u;
        vml.operands      = pir_alloc_ops(mod, 2u);
        vml.operands[0]   = var_op;
        vml.operands[1]   = scale_op;
        vml.results[0]    = vml_v;
        pir_block_insert_inst_at(fn, b, *j_io, vml);
        (*j_io)++;
        var_off_op = pir_op_val(vml_v, idx_ty);
    }

    PirInst *mut_ins = &fn->insts.data[iid];
    mut_ins->operands[0] = pir_op_val(inv_base_v, ptr_ty);
    mut_ins->operands[1] = var_off_op;
    mut_ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;

    if (non_esc && non_esc->non_esc) {
        PirPtrInfo bpi = pir_alias_decompose(fn, base_op, target->ptr_bytes);
        if (bpi.kind == PIR_PTR_ALLOCA && bpi.obj_id < non_esc->cap &&
            non_esc->non_esc[bpi.obj_id]) {
            PirPtrInfo npi = pir_alias_decompose(fn, pir_op_val(mut_ins->results[0], ptr_ty),
                                                 target->ptr_bytes);
            if (npi.kind != PIR_PTR_ALLOCA || npi.obj_id != bpi.obj_id) {
                non_esc->non_esc[bpi.obj_id] = false;
            }
        }
    }

    if (fn->blocks.len != prev_nblks) {
        *rebuilt_needed = true;
    }
    return true;
}

/* Clean up dead pure non-trapping instructions inside lp after pointer strength reduction
 * so Rule 4c immediately observes exact remaining uses of the integer IV. */
static void licm_cleanup_dead_loop_insts(const PirModule *mod, PirFunction *fn, const PirLoop *lp) {
    uint32_t nvals = fn->values.len;
    uint32_t *uses = pir_fn_build_use_counts(fn);
    bool any_removed = false;
    bool progress = true;
    while (progress) {
        progress = false;
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            uint32_t j = 0u;
            while (j + 1u < fn->blocks.data[b].insts.len) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                uint32_t eff = pir_inst_effects(mod, fn, ins);
                if ((eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                            PIR_EFF_REAL_CALL | PIR_EFF_CONTROL_FLOW)) == 0u &&
                    !pir_inst_is_dbg(ins)) {
                    uint32_t rc = pir_inst_result_count(ins);
                    bool any_used = false;
                    for (uint32_t r = 0u; r < rc; ++r) {
                        PirValueId rv = pir_inst_result(ins, r);
                        if (rv < nvals && uses[rv] > 0u) {
                            any_used = true;
                            break;
                        }
                    }
                    if (rc > 0u && !any_used) {
                        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                            if (ins->operands[k].kind == PIR_OPER_VAL &&
                                ins->operands[k].u.val < nvals &&
                                uses[ins->operands[k].u.val] > 0u) {
                                uses[ins->operands[k].u.val]--;
                            }
                        }
                        licm_remove_inst_at(fn, b, j);
                        any_removed = true;
                        progress = true;
                        continue;
                    }
                }
                j++;
            }
        }
    }
    free(uses);
    if (any_removed) {
        pir_fn_sanitize_dbg_refs(fn);
    }
}

static PirOperand licm_resolve_preheader_init(const PirFunction *fn, const PirCfg *cfg,
                                              PirBlockId pre, PirOperand op) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        const PirValueDef *vd = &fn->values.data[op.u.val];
        if (vd->def_inst == PIR_INVALID_ID && vd->def_block == pre &&
            pre < cfg->num_blocks && cfg->preds[pre].len == 1u) {
            PirBlockId p = cfg->preds[pre].data[0];
            const PirBlock *pb = &fn->blocks.data[p];
            if (pb->insts.len > 0u) {
                const PirInst *pt = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
                const PirBranchTarget *edge = NULL;
                if (pt->op == PIR_OP_JMP && pt->targets[0].target == pre) {
                    edge = &pt->targets[0];
                } else if (pt->op == PIR_OP_BR) {
                    bool m0 = (pt->targets[0].target == pre);
                    bool m1 = (pt->targets[1].target == pre);
                    if (m0 != m1) edge = m0 ? &pt->targets[0] : &pt->targets[1];
                }
                if (edge && vd->param_index < edge->arg_count) {
                    return edge->args[vd->param_index];
                }
            }
        }
    }
    return op;
}

static bool licm_limit_proven_at_least(const PirFunction *fn, const PirCfg *cfg,
                                       PirBlockId out_blk, uint32_t out_side, bool out_is_br,
                                       PirOperand inv_limit, PirType iv_ty, uint32_t iv_bits,
                                       bool need_signed_pos, uint64_t min_val) {
    if (min_val < 1u || min_val > 64u) return false;
    uint64_t mask = pir_mask_bits(iv_bits);
    uint64_t lc = 0u;
    if (pir_op_const_int(fn, inv_limit, &lc)) {
        if (need_signed_pos) return pir_sext_bits(lc, iv_bits) >= (int64_t)min_val;
        return (lc & mask) >= min_val;
    }

    /* Check guard BR either directly at out_blk (when out_blk is BR -> header) or
     * walking up single-predecessor blocks from out_blk. */
    PirBlockId cur = out_blk;
    for (uint32_t hop = 0u; hop < 4u; ++hop) {
        PirBlockId gblk = PIR_INVALID_ID;
        uint32_t taken_side = 0u;
        if (hop == 0u && out_is_br) {
            gblk = out_blk;
            taken_side = out_side;
        } else {
            if (cur >= cfg->num_blocks || cfg->preds[cur].len != 1u) break;
            PirBlockId pred = cfg->preds[cur].data[0];
            const PirBlock *pb = &fn->blocks.data[pred];
            if (pb->insts.len == 0u) break;
            const PirInst *pt = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
            if (pt->op == PIR_OP_JMP && pt->targets[0].target == cur) {
                cur = pred;
                continue;
            }
            if (pt->op == PIR_OP_BR) {
                bool m0 = (pt->targets[0].target == cur);
                bool m1 = (pt->targets[1].target == cur);
                if (m0 != m1) {
                    gblk = pred;
                    taken_side = m0 ? 0u : 1u;
                }
            }
            if (gblk == PIR_INVALID_ID) break;
            cur = pred;
        }

        const PirBlock *gb = &fn->blocks.data[gblk];
        const PirInst *gt = &fn->insts.data[gb->insts.data[gb->insts.len - 1u]];
        if (gt->op == PIR_OP_BR && gt->operand_count == 1u &&
            gt->operands[0].kind == PIR_OPER_VAL && gt->operands[0].u.val < fn->values.len) {
            PirInstId cid = fn->values.data[gt->operands[0].u.val].def_inst;
            if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                const PirInst *gc = &fn->insts.data[cid];
                if (gc->operand_count == 2u && pir_type_eq(gc->ty, iv_ty)) {
                    PirOpcode gop = gc->op;
                    bool ok_cmp = true;
                    if (taken_side == 1u) ok_cmp = pir_cmp_invert(gop, &gop);
                    if (ok_cmp) {
                        uint64_t kv = 0u;
                        bool matched = false;
                        if (pir_operand_eq_exact(gc->operands[0], inv_limit) &&
                            pir_op_const_int(fn, gc->operands[1], &kv)) {
                            matched = true;
                        } else if (pir_operand_eq_exact(gc->operands[1], inv_limit) &&
                                   pir_op_const_int(fn, gc->operands[0], &kv) &&
                                   pir_cmp_swap(gop, &gop)) {
                            matched = true;
                        }
                        if (matched) {
                            int64_t sK  = pir_sext_bits(kv, iv_bits);
                            uint64_t uK = kv & mask;
                            if (need_signed_pos) {
                                if ((gop == PIR_OP_CMP_GT_S && sK >= (int64_t)min_val - 1) ||
                                    (gop == PIR_OP_CMP_GE_S && sK >= (int64_t)min_val) ||
                                    (gop == PIR_OP_CMP_EQ   && sK >= (int64_t)min_val)) {
                                    return true;
                                }
                            } else {
                                if ((min_val == 1u && gop == PIR_OP_CMP_NE && uK == 0u) ||
                                    (gop == PIR_OP_CMP_GT_U && uK >= min_val - 1u) ||
                                    (gop == PIR_OP_CMP_GE_U && uK >= min_val) ||
                                    (gop == PIR_OP_CMP_GT_S && sK >= (int64_t)min_val - 1) ||
                                    (gop == PIR_OP_CMP_GE_S && sK >= (int64_t)min_val) ||
                                    (gop == PIR_OP_CMP_EQ   && uK >= min_val)) {
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (hop == 0u && out_is_br) {
            /* Also allow checking pred of out_blk on next hop if out_blk wasn't the limit guard. */
            continue;
        }
    }
    return false;
}

static void licm_remove_inst_by_id(PirFunction *fn, PirBlockId blk_id, PirInstId iid) {
    if (blk_id == PIR_INVALID_ID || blk_id >= fn->blocks.len) return;
    const PirInstIdVec *bl = &fn->blocks.data[blk_id].insts;
    for (uint32_t k = 0u; k < bl->len; ++k) {
        if (bl->data[k] == iid) {
            licm_remove_inst_at(fn, blk_id, k);
            return;
        }
    }
}

/* Compute exact non-wrapping trip count T >= 1 for a rotated latch test
 * `norm_op((init + (k+1)*step + c_off) mod 2^iv_bits, limit)` where both init and limit
 * are constants. Returns true iff exact T in [1, 2^iv_bits - 1] is proven with zero wraparound. */
static bool licm_compute_const_trip_count(PirOpcode norm_op, uint64_t init_u, uint64_t lim_u,
                                          uint64_t step, uint64_t c_off, uint32_t iv_bits,
                                          uint64_t *trips_out) {
    if (step == 0u || iv_bits == 0u || iv_bits > 64u) return false;
    uint64_t mask = pir_mask_bits(iv_bits);
    uint64_t init = init_u & mask;
    uint64_t lim  = lim_u  & mask;
    if (step > mask || c_off > mask - step) return false;
    uint64_t first_delta = step + c_off;

    if (norm_op == PIR_OP_CMP_LT_U || norm_op == PIR_OP_CMP_LE_U) {
        uint64_t lim_excl = lim;
        if (norm_op == PIR_OP_CMP_LE_U) {
            if (lim == mask) return false; /* Would never exit */
            lim_excl = lim + 1u;
        }
        if (init > mask - first_delta) return false;
        uint64_t v0 = init + first_delta;
        if (v0 >= lim_excl) {
            *trips_out = 1u;
            return true;
        }
        uint64_t dist = lim_excl - v0;
        uint64_t k_exit = 1u + (dist - 1u) / step;
        if (k_exit > (mask - v0) / step) return false;
        if (k_exit >= mask) return false;
        *trips_out = k_exit + 1u;
        return true;
    }

    if (norm_op == PIR_OP_CMP_LT_S || norm_op == PIR_OP_CMP_LE_S) {
        int64_t smax = pir_smax_bits(iv_bits);
        int64_t is = pir_sext_bits(init, iv_bits);
        int64_t ls = pir_sext_bits(lim, iv_bits);
        int64_t lim_excl = ls;
        if (norm_op == PIR_OP_CMP_LE_S) {
            if (ls == smax) return false;
            lim_excl = ls + 1;
        }
        if (first_delta > (uint64_t)smax) return false;
        if (is > smax - (int64_t)first_delta) return false;
        int64_t v0 = is + (int64_t)first_delta;
        if (v0 >= lim_excl) {
            *trips_out = 1u;
            return true;
        }
        uint64_t dist = (uint64_t)lim_excl - (uint64_t)v0;
        uint64_t k_exit = 1u + (dist - 1u) / step;
        uint64_t headroom = (uint64_t)smax - (uint64_t)v0;
        if (k_exit > headroom / step) return false;
        if (k_exit >= mask) return false;
        *trips_out = k_exit + 1u;
        return true;
    }

    if (norm_op == PIR_OP_CMP_NE) {
        if (init > mask - first_delta) return false;
        uint64_t v0 = init + first_delta;
        if (v0 == lim) {
            *trips_out = 1u;
            return true;
        }
        if (v0 < lim && ((lim - v0) % step) == 0u) {
            uint64_t k_exit = (lim - v0) / step;
            if (k_exit >= mask) return false;
            *trips_out = k_exit + 1u;
            return true;
        }
        return false;
    }

    return false;
}

static bool licm_loop_is_single_exit_at_latch(const PirCfg *cfg, const PirLoop *lp,
                                              PirBlockId latch_blk) {
    uint32_t exit_edges = 0u;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
            PirBlockId dst = cfg->succs[b].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst]) continue;
            if (b != latch_blk) return false;
            exit_edges++;
        }
    }
    return exit_edges == 1u;
}

static uint32_t licm_count_outside_val_uses(const PirFunction *fn, const PirLoop *lp,
                                            PirBlockId latch_blk, uint32_t latch_side,
                                            PirValueId v) {
    uint32_t cnt = 0u;
    /* Count uses on latch_blk's non-latch exit edge. */
    const PirBlock *lblk = &fn->blocks.data[latch_blk];
    if (lblk->insts.len > 0u) {
        const PirInst *lt = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(lt);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            if (ti == latch_side) continue;
            const PirBranchTarget *bt = pir_inst_target_const(lt, ti);
            for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val == v) cnt++;
            }
        }
    }
    /* Count uses in all blocks strictly outside lp. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b < lp->num_blocks && lp->in_loop[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == v) cnt++;
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val == v) cnt++;
                }
            }
        }
    }
    return cnt;
}

static void licm_replace_outside_val_uses(PirFunction *fn, const PirLoop *lp,
                                          PirBlockId latch_blk, uint32_t latch_side,
                                          PirValueId old_v, PirValueId new_v) {
    const PirBlock *lblk = &fn->blocks.data[latch_blk];
    if (lblk->insts.len > 0u) {
        PirInst *lt = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(lt);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            if (ti == latch_side) continue;
            PirBranchTarget *bt = pir_inst_target(lt, ti);
            pir_ops_replace_val(bt->args, bt->arg_count, old_v, new_v);
        }
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b < lp->num_blocks && lp->in_loop[b]) continue;
        pir_block_replace_val(fn, b, old_v, new_v);
    }
}

static void licm_remove_edge_arg(PirBranchTarget *bt, uint32_t pidx) {
    if (!bt || pidx >= bt->arg_count) return;
    for (uint32_t k = pidx; k + 1u < bt->arg_count; ++k) {
        bt->args[k] = bt->args[k + 1u];
    }
    bt->arg_count--;
}

static void licm_remove_header_param(PirFunction *fn, PirBlockId h, uint32_t pidx,
                                     PirBlockId out_blk, uint32_t out_side,
                                     PirBlockId latch_blk, uint32_t latch_side) {
    PirBlock *hblk = &fn->blocks.data[h];
    if (pidx >= hblk->params.len) return;
    PirValueId rem_v = hblk->params.data[pidx];
    if (rem_v < fn->values.len) {
        fn->values.data[rem_v].def_block = PIR_INVALID_ID;
        fn->values.data[rem_v].def_inst  = PIR_INVALID_ID;
    }
    for (uint32_t k = pidx; k + 1u < hblk->params.len; ++k) {
        PirValueId pv = hblk->params.data[k + 1u];
        hblk->params.data[k] = pv;
        if (pv < fn->values.len) {
            fn->values.data[pv].param_index = k;
        }
    }
    hblk->params.len--;

    PirInstId out_tid   = fn->blocks.data[out_blk].insts.data[fn->blocks.data[out_blk].insts.len - 1u];
    PirInstId latch_tid = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
    licm_remove_edge_arg(pir_inst_target(&fn->insts.data[out_tid], out_side), pidx);
    licm_remove_edge_arg(pir_inst_target(&fn->insts.data[latch_tid], latch_side), pidx);
}

/* Prove that `shl.i32(iv, shift_k)` cannot wrap signed (for sext) or unsigned (for zext)
 * when executed in `pa_blk`: either an unconditionally-executed `mul.i32[unsafe_s/u](iv, C)`
 * with C >= 2^shift_k executes in `h` or `pa_blk`, OR a constant loop exit bound proves
 * `0 <= iv <= (MAX >> shift_k)`. */
static bool licm_i32_iv_shl_no_wrap(const PirFunction *fn, PirBlockId h, PirBlockId pa_blk,
                                    PirBlockId latch_blk, uint32_t latch_side,
                                    PirValueId iv, int64_t step_signed,
                                    bool init_is_const, uint64_t init_const,
                                    bool is_zext, uint32_t shift_k) {
    if (shift_k == 0u || shift_k > 4u) return false;
    uint64_t min_factor = UINT64_C(1) << shift_k;
    uint32_t req_flag   = is_zext ? PIR_FLAG_UNSAFE_U : PIR_FLAG_UNSAFE_S;

    /* Proof 1: an unconditionally-executed mul.i32[unsafe_s/u](iv, C) with C >= 2^shift_k
     * in the loop header or pa_blk guarantees |iv << shift_k| <= |iv * C| <= MAX. */
    PirBlockId chk_blks[2] = { h, pa_blk };
    uint32_t nchk = (pa_blk == h) ? 1u : 2u;
    for (uint32_t bi = 0u; bi < nchk; ++bi) {
        const PirBlock *blk = &fn->blocks.data[chk_blks[bi]];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_MUL || ins->operand_count != 2u ||
                pir_scalar_int_bits(ins->ty) != 32u ||
                (ins->flags & req_flag) == 0u) {
                continue;
            }
            for (int side = 0; side < 2; ++side) {
                uint64_t c = 0u;
                if (ins->operands[side].kind == PIR_OPER_VAL &&
                    ins->operands[side].u.val == iv &&
                    pir_op_const_int(fn, ins->operands[1 - side], &c)) {
                    c &= UINT64_C(0xFFFFFFFF);
                    if (is_zext) {
                        if (c >= min_factor && c <= 65536u) return true;
                    } else {
                        int64_t sc = pir_sext_bits(c, 32u);
                        if (sc >= (int64_t)min_factor && sc <= 65536) return true;
                    }
                }
            }
        }
    }

    /* Proof 2: non-negative constant init + constant upper bound in latch/header compare
     * (ascending loops only). */
    if (step_signed < 0 || !init_is_const) return false;
    if (!is_zext && pir_sext_bits(init_const, 32u) < 0) return false;
    PirBlockId test_blks[2] = { h, latch_blk };
    uint32_t ntest = (latch_blk == h) ? 1u : 2u;
    for (uint32_t ti = 0u; ti < ntest; ++ti) {
        PirBlockId tb = test_blks[ti];
        const PirBlock *blk = &fn->blocks.data[tb];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL ||
            term->operands[0].u.val >= fn->values.len) {
            continue;
        }
        PirInstId cid = fn->values.data[term->operands[0].u.val].def_inst;
        if (cid == PIR_INVALID_ID || cid >= fn->insts.len) continue;
        const PirInst *cmp = &fn->insts.data[cid];
        if (cmp->operand_count != 2u || pir_scalar_int_bits(cmp->ty) != 32u) continue;
        PirOpcode cop = cmp->op;
        if (tb == latch_blk && latch_side == 1u) {
            if (!pir_cmp_invert(cop, &cop)) continue;
        } else if (tb == h && tb != latch_blk) {
            /* Top-tested header: keep only if side 0 enters loop and side 1 exits. */
            if (term->targets[0].target == term->targets[1].target) continue;
            if (term->targets[0].target == pa_blk) {
                /* side 0 continues */
            } else if (term->targets[1].target == pa_blk) {
                if (!pir_cmp_invert(cop, &cop)) continue;
            } else {
                continue;
            }
        }
        uint64_t lim = 0u;
        bool matched = false;
        if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == iv &&
            pir_op_const_int(fn, cmp->operands[1], &lim)) {
            matched = true;
        } else if (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val == iv &&
                   pir_op_const_int(fn, cmp->operands[0], &lim)) {
            if (pir_cmp_swap(cop, &cop)) matched = true;
        }
        if (!matched) continue;
        lim &= UINT64_C(0xFFFFFFFF);
        if (!is_zext) {
            int64_t slim = pir_sext_bits(lim, 32u);
            int64_t max_ok = (int64_t)((uint32_t)INT32_MAX >> shift_k);
            if (cop == PIR_OP_CMP_LT_S && slim >= 0 && slim <= max_ok) return true;
            if (cop == PIR_OP_CMP_LE_S && slim >= 0 && slim <= max_ok) return true;
            if (cop == PIR_OP_CMP_LT_U && lim <= (uint64_t)max_ok) return true;
            if (cop == PIR_OP_CMP_LE_U && lim <= (uint64_t)max_ok) return true;
        } else {
            uint64_t max_ok = (uint64_t)(UINT32_MAX >> shift_k);
            if ((cop == PIR_OP_CMP_LT_U || cop == PIR_OP_CMP_LE_U) && lim <= max_ok) return true;
        }
    }
    return false;
}

/* Match `a` as an i32 scaled IV: iv, add/sub(iv, small_k), mul.i32[unsafe_s/u](iv, c),
 * add.i32[unsafe_s](iv, iv), or provably non-wrapping shl.i32(iv, k).
 * Outputs scale_mul (1..16), scale_sh (0..4), and iv_delta (-16..16). */
static bool licm_match_i32_scaled_iv(const PirFunction *fn, PirBlockId h, PirBlockId pa_blk,
                                     PirBlockId latch_blk, uint32_t latch_side,
                                     PirOperand a, PirValueId iv, int64_t step_signed,
                                     bool init_is_const, uint64_t init_const,
                                     bool is_zext, uint32_t *scale_mul_out,
                                     uint32_t *scale_sh_out, int64_t *iv_delta_out) {
    if (a.kind != PIR_OPER_VAL || a.u.val >= fn->values.len) return false;
    *iv_delta_out = 0;
    if (a.u.val == iv) {
        *scale_mul_out = 1u;
        *scale_sh_out  = 0u;
        return true;
    }
    PirInstId did = fn->values.data[a.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if (pir_scalar_int_bits(d->ty) != 32u || licm_has_trap_flag(d->flags)) return false;

    uint32_t req_flag = is_zext ? PIR_FLAG_UNSAFE_U : PIR_FLAG_UNSAFE_S;
    if (d->op == PIR_OP_MUL && d->operand_count == 2u && (d->flags & req_flag) != 0u) {
        for (int side = 0; side < 2; ++side) {
            uint64_t c = 0u;
            if (d->operands[side].kind == PIR_OPER_VAL && d->operands[side].u.val == iv &&
                pir_op_const_int(fn, d->operands[1 - side], &c)) {
                c &= UINT64_C(0xFFFFFFFF);
                if (c >= 2u && c <= 16u) {
                    *scale_mul_out = (uint32_t)c;
                    *scale_sh_out  = 0u;
                    return true;
                }
            }
        }
    } else if (!is_zext && d->op == PIR_OP_ADD && d->operand_count == 2u &&
               (d->flags & PIR_FLAG_UNSAFE_S) != 0u &&
               d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv &&
               d->operands[1].kind == PIR_OPER_VAL && d->operands[1].u.val == iv) {
        *scale_mul_out = 1u;
        *scale_sh_out  = 1u;
        return true;
    } else if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u) {
        int64_t delta = 0;
        bool matched_d = false;
        uint64_t c = 0u;
        if (d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv &&
            pir_op_const_int(fn, d->operands[1], &c)) {
            int64_t sc = pir_sext_bits(c & UINT64_C(0xFFFFFFFF), 32u);
            delta = (d->op == PIR_OP_SUB) ? -sc : sc;
            matched_d = true;
        } else if (d->op == PIR_OP_ADD &&
                   d->operands[1].kind == PIR_OPER_VAL && d->operands[1].u.val == iv &&
                   pir_op_const_int(fn, d->operands[0], &c)) {
            delta = pir_sext_bits(c & UINT64_C(0xFFFFFFFF), 32u);
            matched_d = true;
        }
        /* No-wrap holds if flagged [unsafe_s/u] or strictly between 0 and step_signed (unrolled lane). */
        if (matched_d && delta != 0 && delta >= -16 && delta <= 16 &&
            ((d->flags & req_flag) != 0u ||
             (step_signed > 0 && delta > 0 && delta < step_signed) ||
             (step_signed < 0 && delta < 0 && delta > step_signed))) {
            *scale_mul_out = 1u;
            *scale_sh_out  = 0u;
            *iv_delta_out  = delta;
            return true;
        }
    } else if (d->op == PIR_OP_SHL && d->operand_count == 2u &&
               d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv) {
        uint64_t sh = 0u;
        if (pir_op_const_int(fn, d->operands[1], &sh) && sh >= 1u && sh <= 4u &&
            licm_i32_iv_shl_no_wrap(fn, h, pa_blk, latch_blk, latch_side, iv, step_signed,
                                    init_is_const, init_const, is_zext, (uint32_t)sh)) {
            *scale_mul_out = 1u;
            *scale_sh_out  = (uint32_t)sh;
            return true;
        }
    }
    return false;
}

/* Match `a` (of type idx_ty) as an affine-scaled IV:
 * - ptr-width IV: iv, add/sub(iv, -16..16), add/sub(iv, inv_delta),
 *   shl(iv, 1..4), mul(iv, 2..16), add(iv, iv)
 * - narrow i32 IV: sext/zext(scaled_i32_iv), add/sub(sext/zext(iv), -16..16 or inv_delta),
 *   shl(sext/zext(iv), 1..4), mul(sext/zext(iv), 2..16). */
static bool licm_match_scaled_iv(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                                 PirBlockId h, PirBlockId pa_blk,
                                 PirBlockId latch_blk, uint32_t latch_side,
                                 PirOperand a, PirValueId iv, PirType idx_ty,
                                 int64_t step_signed,
                                 bool is_narrow_i32, bool narrow_has_s, bool narrow_has_u,
                                 bool init_is_const, uint64_t init_const,
                                 uint32_t *scale_mul_out, uint32_t *scale_sh_out,
                                 int64_t *iv_delta_out, bool *init_zext_out,
                                 bool *has_inv_delta_out, PirOperand *inv_delta_out,
                                 bool *inv_delta_neg_out) {
    if (a.kind != PIR_OPER_VAL || a.u.val >= fn->values.len) return false;
    *iv_delta_out      = 0;
    *has_inv_delta_out = false;
    memset(inv_delta_out, 0, sizeof(*inv_delta_out));
    *inv_delta_neg_out = false;
    uint32_t idx_bits = pir_scalar_int_bits(idx_ty);
    if (!is_narrow_i32) {
        if (a.u.val == iv) {
            *scale_mul_out = 1u;
            *scale_sh_out  = 0u;
            *init_zext_out = false;
            return true;
        }
        PirInstId did = fn->values.data[a.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if (!pir_type_eq(d->ty, idx_ty) || licm_has_trap_flag(d->flags)) return false;
        if (d->op == PIR_OP_SHL && d->operand_count == 2u &&
            d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv) {
            uint64_t sh = 0u;
            if (pir_op_const_int(fn, d->operands[1], &sh) && sh >= 1u && sh <= 4u) {
                *scale_mul_out = 1u;
                *scale_sh_out  = (uint32_t)sh;
                *init_zext_out = false;
                return true;
            }
        } else if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
            for (int side = 0; side < 2; ++side) {
                uint64_t c = 0u;
                if (d->operands[side].kind == PIR_OPER_VAL && d->operands[side].u.val == iv &&
                    pir_op_const_int(fn, d->operands[1 - side], &c) && c >= 2u && c <= 16u) {
                    *scale_mul_out = (uint32_t)c;
                    *scale_sh_out  = 0u;
                    *init_zext_out = false;
                    return true;
                }
            }
        } else if (d->op == PIR_OP_ADD && d->operand_count == 2u &&
                   d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv &&
                   d->operands[1].kind == PIR_OPER_VAL && d->operands[1].u.val == iv) {
            *scale_mul_out = 1u;
            *scale_sh_out  = 1u;
            *init_zext_out = false;
            return true;
        } else if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u) {
            for (int side = 0; side < 2; ++side) {
                if (d->op == PIR_OP_SUB && side == 1) break;
                if (d->operands[side].kind != PIR_OPER_VAL || d->operands[side].u.val != iv) {
                    continue;
                }
                PirOperand other = d->operands[1 - side];
                uint64_t c = 0u;
                if (pir_op_const_int(fn, other, &c)) {
                    uint64_t cm = c & pir_mask_bits(idx_bits);
                    int64_t sc = pir_sext_bits(cm, idx_bits);
                    int64_t delta = (d->op == PIR_OP_SUB) ? -sc : sc;
                    if (delta == 0) {
                        *scale_mul_out = 1u;
                        *scale_sh_out  = 0u;
                        *init_zext_out = false;
                        return true;
                    }
                    if (delta >= -16 && delta <= 16) {
                        *scale_mul_out = 1u;
                        *scale_sh_out  = 0u;
                        *iv_delta_out  = delta;
                        *init_zext_out = false;
                        return true;
                    }
                    *scale_mul_out     = 1u;
                    *scale_sh_out      = 0u;
                    *init_zext_out     = false;
                    *has_inv_delta_out = true;
                    *inv_delta_out     = pir_op_imm_i(cm, false, idx_ty);
                    *inv_delta_neg_out = (d->op == PIR_OP_SUB);
                    return true;
                }
                if (op_is_invariant(fn, lp, other) && other.kind != PIR_OPER_UNDEF &&
                    !pir_op_is_tls_sym(mod, &other) && pir_type_eq(other.type, idx_ty)) {
                    *scale_mul_out     = 1u;
                    *scale_sh_out      = 0u;
                    *init_zext_out     = false;
                    *has_inv_delta_out = true;
                    *inv_delta_out     = other;
                    *inv_delta_neg_out = (d->op == PIR_OP_SUB);
                    return true;
                }
            }
        }
        return false;
    }

    PirInstId did = fn->values.data[a.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if (!pir_type_eq(d->ty, idx_ty) || licm_has_trap_flag(d->flags)) return false;

    if ((d->op == PIR_OP_SEXT || d->op == PIR_OP_ZEXT) && d->operand_count == 1u) {
        bool iz = (d->op == PIR_OP_ZEXT);
        if (iz ? !narrow_has_u : !narrow_has_s) return false;
        if (licm_match_i32_scaled_iv(fn, h, pa_blk, latch_blk, latch_side,
                                     d->operands[0], iv, step_signed, init_is_const, init_const,
                                     iz, scale_mul_out, scale_sh_out, iv_delta_out)) {
            *init_zext_out = iz;
            return true;
        }
        return false;
    }

    /* Also handle outer shl.i64 / mul.i64 / add.i64 / sub.i64 wrapping sext/zext.i64(iv). */
    if (d->op == PIR_OP_SHL && d->operand_count == 2u &&
        d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < fn->values.len) {
        uint64_t sh = 0u;
        if (pir_op_const_int(fn, d->operands[1], &sh) && sh >= 1u && sh <= 4u) {
            PirInstId eid = fn->values.data[d->operands[0].u.val].def_inst;
            if (eid != PIR_INVALID_ID && eid < fn->insts.len) {
                const PirInst *e = &fn->insts.data[eid];
                if ((e->op == PIR_OP_SEXT || e->op == PIR_OP_ZEXT) && e->operand_count == 1u &&
                    pir_type_eq(e->ty, idx_ty) &&
                    e->operands[0].kind == PIR_OPER_VAL && e->operands[0].u.val == iv) {
                    bool iz = (e->op == PIR_OP_ZEXT);
                    if (iz ? narrow_has_u : narrow_has_s) {
                        *scale_mul_out = 1u;
                        *scale_sh_out  = (uint32_t)sh;
                        *init_zext_out = iz;
                        return true;
                    }
                }
            }
        }
    } else if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
        for (int side = 0; side < 2; ++side) {
            uint64_t c = 0u;
            if (d->operands[side].kind == PIR_OPER_VAL &&
                d->operands[side].u.val < fn->values.len &&
                pir_op_const_int(fn, d->operands[1 - side], &c) && c >= 2u && c <= 16u) {
                PirInstId eid = fn->values.data[d->operands[side].u.val].def_inst;
                if (eid != PIR_INVALID_ID && eid < fn->insts.len) {
                    const PirInst *e = &fn->insts.data[eid];
                    if ((e->op == PIR_OP_SEXT || e->op == PIR_OP_ZEXT) && e->operand_count == 1u &&
                        pir_type_eq(e->ty, idx_ty) &&
                        e->operands[0].kind == PIR_OPER_VAL && e->operands[0].u.val == iv) {
                        bool iz = (e->op == PIR_OP_ZEXT);
                        if (iz ? narrow_has_u : narrow_has_s) {
                            *scale_mul_out = (uint32_t)c;
                            *scale_sh_out  = 0u;
                            *init_zext_out = iz;
                            return true;
                        }
                    }
                }
            }
        }
    } else if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u) {
        for (int side = 0; side < 2; ++side) {
            if (d->op == PIR_OP_SUB && side == 1) break;
            if (d->operands[side].kind != PIR_OPER_VAL ||
                d->operands[side].u.val >= fn->values.len) {
                continue;
            }
            PirInstId eid = fn->values.data[d->operands[side].u.val].def_inst;
            if (eid == PIR_INVALID_ID || eid >= fn->insts.len) continue;
            const PirInst *e = &fn->insts.data[eid];
            if ((e->op != PIR_OP_SEXT && e->op != PIR_OP_ZEXT) || e->operand_count != 1u ||
                !pir_type_eq(e->ty, idx_ty) ||
                e->operands[0].kind != PIR_OPER_VAL || e->operands[0].u.val != iv) {
                continue;
            }
            bool iz = (e->op == PIR_OP_ZEXT);
            if (!(iz ? narrow_has_u : narrow_has_s)) continue;

            PirOperand other = d->operands[1 - side];
            uint64_t c = 0u;
            if (pir_op_const_int(fn, other, &c)) {
                uint64_t cm = c & pir_mask_bits(idx_bits);
                int64_t sc = pir_sext_bits(cm, idx_bits);
                int64_t delta = (d->op == PIR_OP_SUB) ? -sc : sc;
                if (delta == 0) {
                    *scale_mul_out = 1u;
                    *scale_sh_out  = 0u;
                    *init_zext_out = iz;
                    return true;
                }
                if (delta >= -16 && delta <= 16) {
                    *scale_mul_out = 1u;
                    *scale_sh_out  = 0u;
                    *iv_delta_out  = delta;
                    *init_zext_out = iz;
                    return true;
                }
                *scale_mul_out     = 1u;
                *scale_sh_out      = 0u;
                *init_zext_out     = iz;
                *has_inv_delta_out = true;
                *inv_delta_out     = pir_op_imm_i(cm, false, idx_ty);
                *inv_delta_neg_out = (d->op == PIR_OP_SUB);
                return true;
            }
            if (op_is_invariant(fn, lp, other) && other.kind != PIR_OPER_UNDEF &&
                !pir_op_is_tls_sym(mod, &other) && pir_type_eq(other.type, idx_ty)) {
                *scale_mul_out     = 1u;
                *scale_sh_out      = 0u;
                *init_zext_out     = iz;
                *has_inv_delta_out = true;
                *inv_delta_out     = other;
                *inv_delta_neg_out = (d->op == PIR_OP_SUB);
                return true;
            }
        }
    }
    return false;
}

static bool licm_match_mul_iv(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                              PirBlockId h, PirBlockId pa_blk, PirBlockId latch_blk,
                              uint32_t latch_side, const PirInst *mul_ins, PirValueId iv,
                              PirType idx_ty, int64_t step_signed,
                              bool is_narrow_i32, bool narrow_has_s,
                              bool narrow_has_u, bool init_is_const, uint64_t init_const,
                              PirOperand *stride_out, uint32_t *scale_mul_out,
                              uint32_t *scale_sh_out, int64_t *iv_delta_out,
                              bool *init_zext_out, PirOpcode *stride_ext_out,
                              bool *has_inv_delta_out, PirOperand *inv_delta_out,
                              bool *inv_delta_neg_out) {
    if (!pir_type_eq(mul_ins->ty, idx_ty) || licm_has_trap_flag(mul_ins->flags)) return false;
    *has_inv_delta_out = false;
    memset(inv_delta_out, 0, sizeof(*inv_delta_out));
    *inv_delta_neg_out = false;

    /* Pattern 1: mul(scaled_iv, inv_stride) in idx_ty (including unhoisted PIR_OP_CONST). */
    if (mul_ins->op == PIR_OP_MUL && mul_ins->operand_count == 2u) {
        for (int side = 0; side < 2; ++side) {
            PirOperand a = mul_ins->operands[side];
            PirOperand s = mul_ins->operands[1 - side];
            uint64_t sc = 0u;
            bool s_is_const = pir_op_const_int(fn, s, &sc);
            if (s_is_const) {
                if (sc == 0u) continue;
                s = pir_op_imm_i(sc, false, idx_ty);
            } else if (!op_is_invariant(fn, lp, s) || s.kind == PIR_OPER_UNDEF ||
                       pir_op_is_tls_sym(mod, &s) || !pir_type_eq(s.type, idx_ty)) {
                continue;
            }
            uint32_t sm = 1u, ss = 0u;
            int64_t idelta = 0;
            bool iz = false;
            bool has_id = false;
            PirOperand id_op;
            bool id_neg = false;
            if (licm_match_scaled_iv(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                     a, iv, idx_ty, step_signed,
                                     is_narrow_i32, narrow_has_s, narrow_has_u,
                                     init_is_const, init_const, &sm, &ss, &idelta, &iz,
                                     &has_id, &id_op, &id_neg)) {
                if (idelta != 0 && !s_is_const) {
                    has_id = true;
                    id_neg = (idelta < 0);
                    id_op  = pir_op_imm_i((uint64_t)(id_neg ? -idelta : idelta), false, idx_ty);
                    idelta = 0;
                }
                *stride_out        = s;
                *scale_mul_out     = sm;
                *scale_sh_out      = ss;
                *iv_delta_out      = idelta;
                *init_zext_out     = iz;
                *stride_ext_out    = PIR_OP_UNREACHABLE;
                *has_inv_delta_out = has_id;
                *inv_delta_out     = id_op;
                *inv_delta_neg_out = id_neg;
                return true;
            }
        }
        return false;
    }

    /* Pattern 2 (narrow i32 IV): sext/zext.i64(mul.i32[unsafe_s/u](scaled_i32_iv, inv_stride32)). */
    if (is_narrow_i32 && (mul_ins->op == PIR_OP_SEXT || mul_ins->op == PIR_OP_ZEXT) &&
        mul_ins->operand_count == 1u &&
        mul_ins->operands[0].kind == PIR_OPER_VAL &&
        mul_ins->operands[0].u.val < fn->values.len) {
        bool iz = (mul_ins->op == PIR_OP_ZEXT);
        if (iz ? !narrow_has_u : !narrow_has_s) return false;
        PirInstId mid = fn->values.data[mul_ins->operands[0].u.val].def_inst;
        if (mid == PIR_INVALID_ID || mid >= fn->insts.len) return false;
        const PirInst *m32 = &fn->insts.data[mid];
        uint32_t req_flag = iz ? PIR_FLAG_UNSAFE_U : PIR_FLAG_UNSAFE_S;
        if (m32->op != PIR_OP_MUL || m32->operand_count != 2u ||
            pir_scalar_int_bits(m32->ty) != 32u || (m32->flags & req_flag) == 0u) {
            return false;
        }
        PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
        for (int side = 0; side < 2; ++side) {
            PirOperand a = m32->operands[side];
            PirOperand s = m32->operands[1 - side];
            uint64_t sc = 0u;
            bool s_is_const = pir_op_const_int(fn, s, &sc);
            if (s_is_const) {
                if ((sc & UINT64_C(0xFFFFFFFF)) == 0u) continue;
                s = pir_op_imm_i(sc & UINT64_C(0xFFFFFFFF), false, i32_ty);
            } else if (!op_is_invariant(fn, lp, s) || s.kind == PIR_OPER_UNDEF ||
                       pir_op_is_tls_sym(mod, &s) || !pir_type_eq(s.type, i32_ty)) {
                continue;
            }
            uint32_t sm = 1u, ss = 0u;
            int64_t idelta = 0;
            if (licm_match_i32_scaled_iv(fn, h, pa_blk, latch_blk, latch_side,
                                         a, iv, step_signed, init_is_const, init_const,
                                         iz, &sm, &ss, &idelta)) {
                bool has_id = false;
                PirOperand id_op;
                memset(&id_op, 0, sizeof(id_op));
                bool id_neg = false;
                if (idelta != 0 && !s_is_const) {
                    has_id = true;
                    id_neg = (idelta < 0);
                    id_op  = pir_op_imm_i((uint64_t)(id_neg ? -idelta : idelta), false, idx_ty);
                    idelta = 0;
                }
                *stride_out        = s;
                *scale_mul_out     = sm;
                *scale_sh_out      = ss;
                *iv_delta_out      = idelta;
                *init_zext_out     = iz;
                *stride_ext_out    = iz ? PIR_OP_ZEXT : PIR_OP_SEXT;
                *has_inv_delta_out = has_id;
                *inv_delta_out     = id_op;
                *inv_delta_neg_out = id_neg;
                return true;
            }
        }
    }
    return false;
}

static PirOperand licm_peel_copy_op(const PirFunction *fn, PirOperand op);

typedef enum {
    LICM_AFF_ADD_INV = 0,
    LICM_AFF_SUB_INV,
    LICM_AFF_RSUB_INV,
    LICM_AFF_NEG,
    LICM_AFF_MUL_INV,
    LICM_AFF_SHL_CONST,
    LICM_AFF_SHL_INV
} LicmAffStepKind;

typedef struct {
    LicmAffStepKind kind;
    PirOperand      op;
    PirOpcode       ext_op;
    uint32_t        sh;
} LicmAffStep;

enum { LICM_AFF_MAX_STEPS = 8u };

typedef struct {
    LicmAffStep steps[LICM_AFF_MAX_STEPS];
    uint32_t    n_steps;
    bool        init_is_zext;
    bool        has_mul;
    bool        has_rev;
    bool        has_nonconst_offset;
} LicmAffineExpr;

static bool licm_aff_push_step(LicmAffineExpr *e, LicmAffStep st) {
    if (e->n_steps >= LICM_AFF_MAX_STEPS) return false;
    e->steps[e->n_steps++] = st;
    return true;
}

static bool licm_affine_expr_eq(const LicmAffineExpr *a, const LicmAffineExpr *b) {
    if (a->n_steps != b->n_steps || a->init_is_zext != b->init_is_zext) return false;
    for (uint32_t i = 0u; i < a->n_steps; ++i) {
        const LicmAffStep *sa = &a->steps[i];
        const LicmAffStep *sb = &b->steps[i];
        if (sa->kind != sb->kind || sa->ext_op != sb->ext_op || sa->sh != sb->sh) return false;
        if (sa->kind != LICM_AFF_NEG && sa->kind != LICM_AFF_SHL_CONST) {
            if (!pir_operand_eq_exact(sa->op, sb->op)) return false;
        }
    }
    return true;
}

static bool licm_aff_check_inv_op(const PirModule *mod, const PirFunction *fn,
                                  const PirLoop *lp, PirOperand op, PirType want_ty,
                                  bool *is_const_out, uint64_t *const_val_out,
                                  PirOperand *norm_op_out) {
    op = licm_peel_copy_op(fn, op);
    uint64_t c = 0u;
    if (pir_op_const_int(fn, op, &c)) {
        uint32_t wbits = pir_scalar_int_bits(want_ty);
        c &= pir_mask_bits(wbits);
        *is_const_out  = true;
        *const_val_out = c;
        *norm_op_out   = pir_op_imm_i(c, false, want_ty);
        return true;
    }
    if (op_is_invariant(fn, lp, op) && op.kind != PIR_OPER_UNDEF &&
        !pir_op_is_tls_sym(mod, &op) && pir_type_eq(op.type, want_ty)) {
        *is_const_out  = false;
        *const_val_out = 0u;
        *norm_op_out   = op;
        return true;
    }
    return false;
}

/* Recursively match an i32 affine expression of `iv` under sext/zext (bounded depth <= 4).
 * Every arithmetic op along the chain must be proven non-wrapping in the matching signedness
 * so that evaluating the lifted expression in 64-bit idx_ty produces exact results even when
 * the expression sits inside a conditional block. */
static bool licm_match_affine_i32(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                                  PirBlockId h, PirBlockId pa_blk, PirBlockId latch_blk,
                                  uint32_t latch_side, PirOperand a, PirValueId iv,
                                  int64_t step_signed, bool init_is_const, uint64_t init_const,
                                  bool is_zext, uint32_t depth, LicmAffineExpr *out) {
    a = licm_peel_copy_op(fn, a);
    if (a.kind != PIR_OPER_VAL || a.u.val >= fn->values.len) return false;
    if (op_is_invariant(fn, lp, a)) return false;
    if (a.u.val == iv) {
        memset(out, 0, sizeof(*out));
        out->init_is_zext = is_zext;
        return true;
    }
    if (depth >= 4u) return false;
    PirInstId did = fn->values.data[a.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if (pir_scalar_int_bits(d->ty) != 32u || licm_has_trap_flag(d->flags)) return false;

    uint32_t req_flag = is_zext ? PIR_FLAG_UNSAFE_U : PIR_FLAG_UNSAFE_S;
    bool has_nowrap   = ((d->flags & req_flag) != 0u);
    PirType i32_ty    = pir_type_scalar(PIR_SCALAR_I32);
    PirOpcode ext_op  = is_zext ? PIR_OP_ZEXT : PIR_OP_SEXT;

    if (d->op == PIR_OP_ADD && d->operand_count == 2u) {
        PirOperand o0 = licm_peel_copy_op(fn, d->operands[0]);
        PirOperand o1 = licm_peel_copy_op(fn, d->operands[1]);
        if (has_nowrap && o0.kind == PIR_OPER_VAL && o1.kind == PIR_OPER_VAL &&
            o0.u.val == o1.u.val && !op_is_invariant(fn, lp, o0)) {
            if (licm_match_affine_i32(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      o0, iv, step_signed, init_is_const, init_const,
                                      is_zext, depth + 1u, out)) {
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_SHL_CONST;
                st.ext_op = PIR_OP_UNREACHABLE;
                st.sh     = 1u;
                return licm_aff_push_step(out, st);
            }
            return false;
        }
        for (int side = 0; side < 2; ++side) {
            PirOperand var_op = licm_peel_copy_op(fn, d->operands[side]);
            if (op_is_invariant(fn, lp, var_op)) continue;
            bool is_c = false;
            uint64_t cv = 0u;
            PirOperand norm;
            if (!licm_aff_check_inv_op(mod, fn, lp, d->operands[1 - side], i32_ty,
                                       &is_c, &cv, &norm)) {
                continue;
            }
            bool nowrap_ok = has_nowrap;
            if (!nowrap_ok && is_c && var_op.kind == PIR_OPER_VAL && var_op.u.val == iv) {
                int64_t delta = pir_sext_bits(cv, 32u);
                if ((step_signed > 0 && delta > 0 && delta < step_signed) ||
                    (step_signed < 0 && delta < 0 && delta > step_signed)) {
                    nowrap_ok = true;
                }
            }
            if (!nowrap_ok) continue;
            if (licm_match_affine_i32(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      var_op, iv, step_signed, init_is_const, init_const,
                                      is_zext, depth + 1u, out)) {
                if (is_c && cv == 0u) return true;
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_ADD_INV;
                st.op     = norm;
                st.ext_op = ext_op;
                if (!is_c) out->has_nonconst_offset = true;
                return licm_aff_push_step(out, st);
            }
        }
        return false;
    }

    if (d->op == PIR_OP_SUB && d->operand_count == 2u) {
        PirOperand lhs = licm_peel_copy_op(fn, d->operands[0]);
        PirOperand rhs = licm_peel_copy_op(fn, d->operands[1]);
        bool is_c = false;
        uint64_t cv = 0u;
        PirOperand norm;
        /* Case 1: sub(affine, inv) */
        if (!op_is_invariant(fn, lp, lhs) &&
            licm_aff_check_inv_op(mod, fn, lp, rhs, i32_ty, &is_c, &cv, &norm)) {
            bool nowrap_ok = has_nowrap;
            if (!nowrap_ok && is_c && lhs.kind == PIR_OPER_VAL && lhs.u.val == iv) {
                int64_t delta = -pir_sext_bits(cv, 32u);
                if ((step_signed > 0 && delta > 0 && delta < step_signed) ||
                    (step_signed < 0 && delta < 0 && delta > step_signed)) {
                    nowrap_ok = true;
                }
            }
            if (nowrap_ok &&
                licm_match_affine_i32(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      lhs, iv, step_signed, init_is_const, init_const,
                                      is_zext, depth + 1u, out)) {
                if (is_c && cv == 0u) return true;
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_SUB_INV;
                st.op     = norm;
                st.ext_op = ext_op;
                if (!is_c) out->has_nonconst_offset = true;
                return licm_aff_push_step(out, st);
            }
        }
        /* Case 2 (reverse-index): sub(inv, affine) */
        if (has_nowrap && !op_is_invariant(fn, lp, rhs) &&
            licm_aff_check_inv_op(mod, fn, lp, lhs, i32_ty, &is_c, &cv, &norm)) {
            if (licm_match_affine_i32(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      rhs, iv, step_signed, init_is_const, init_const,
                                      is_zext, depth + 1u, out)) {
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_RSUB_INV;
                st.op     = norm;
                st.ext_op = ext_op;
                out->has_rev = true;
                return licm_aff_push_step(out, st);
            }
        }
        return false;
    }

    if (d->op == PIR_OP_NEG && d->operand_count == 1u && !is_zext && has_nowrap) {
        PirOperand arg = licm_peel_copy_op(fn, d->operands[0]);
        if (!op_is_invariant(fn, lp, arg) &&
            licm_match_affine_i32(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                  arg, iv, step_signed, init_is_const, init_const,
                                  is_zext, depth + 1u, out)) {
            LicmAffStep st;
            memset(&st, 0, sizeof(st));
            st.kind   = LICM_AFF_NEG;
            st.ext_op = PIR_OP_UNREACHABLE;
            out->has_rev = true;
            return licm_aff_push_step(out, st);
        }
        return false;
    }

    if (d->op == PIR_OP_MUL && d->operand_count == 2u && has_nowrap) {
        for (int side = 0; side < 2; ++side) {
            PirOperand var_op = licm_peel_copy_op(fn, d->operands[side]);
            if (op_is_invariant(fn, lp, var_op)) continue;
            bool is_c = false;
            uint64_t cv = 0u;
            PirOperand norm;
            if (!licm_aff_check_inv_op(mod, fn, lp, d->operands[1 - side], i32_ty,
                                       &is_c, &cv, &norm)) {
                continue;
            }
            if (is_c && cv == 0u) continue;
            if (licm_match_affine_i32(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      var_op, iv, step_signed, init_is_const, init_const,
                                      is_zext, depth + 1u, out)) {
                if (is_c && cv == 1u) return true;
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_MUL_INV;
                st.op     = norm;
                st.ext_op = ext_op;
                out->has_mul = true;
                return licm_aff_push_step(out, st);
            }
        }
        return false;
    }

    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        PirOperand base = licm_peel_copy_op(fn, d->operands[0]);
        uint64_t sh = 0u;
        if (base.kind == PIR_OPER_VAL && base.u.val == iv &&
            pir_op_const_int(fn, d->operands[1], &sh) && sh >= 1u && sh <= 4u &&
            licm_i32_iv_shl_no_wrap(fn, h, pa_blk, latch_blk, latch_side, iv, step_signed,
                                    init_is_const, init_const, is_zext, (uint32_t)sh)) {
            memset(out, 0, sizeof(*out));
            out->init_is_zext = is_zext;
            LicmAffStep st;
            memset(&st, 0, sizeof(st));
            st.kind   = LICM_AFF_SHL_CONST;
            st.ext_op = PIR_OP_UNREACHABLE;
            st.sh     = (uint32_t)sh;
            return licm_aff_push_step(out, st);
        }
    }
    return false;
}

/* Recursively match an idx_ty affine expression of `iv` (bounded depth <= 4 in idx_ty,
 * plus optional sext/zext transition into i32 for narrow i32 IVs). */
static bool licm_match_affine_idx(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                                  PirBlockId h, PirBlockId pa_blk, PirBlockId latch_blk,
                                  uint32_t latch_side, PirOperand a, PirValueId iv,
                                  PirType idx_ty, uint32_t idx_bits, int64_t step_signed,
                                  bool is_narrow_i32, bool narrow_has_s, bool narrow_has_u,
                                  bool init_is_const, uint64_t init_const,
                                  uint32_t depth, LicmAffineExpr *out) {
    a = licm_peel_copy_op(fn, a);
    if (a.kind != PIR_OPER_VAL || a.u.val >= fn->values.len) return false;
    if (op_is_invariant(fn, lp, a)) return false;
    if (!is_narrow_i32 && a.u.val == iv) {
        memset(out, 0, sizeof(*out));
        return true;
    }
    if (depth >= 4u) return false;
    PirInstId did = fn->values.data[a.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if (!pir_type_eq(d->ty, idx_ty) || licm_has_trap_flag(d->flags)) return false;

    if (is_narrow_i32 && (d->op == PIR_OP_SEXT || d->op == PIR_OP_ZEXT) &&
        d->operand_count == 1u) {
        bool iz = (d->op == PIR_OP_ZEXT);
        if (iz ? !narrow_has_u : !narrow_has_s) return false;
        return licm_match_affine_i32(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                     d->operands[0], iv, step_signed, init_is_const, init_const,
                                     iz, 0u, out);
    }

    if (d->op == PIR_OP_ADD && d->operand_count == 2u) {
        PirOperand o0 = licm_peel_copy_op(fn, d->operands[0]);
        PirOperand o1 = licm_peel_copy_op(fn, d->operands[1]);
        if (o0.kind == PIR_OPER_VAL && o1.kind == PIR_OPER_VAL &&
            o0.u.val == o1.u.val && !op_is_invariant(fn, lp, o0)) {
            if (licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      o0, iv, idx_ty, idx_bits, step_signed,
                                      is_narrow_i32, narrow_has_s, narrow_has_u,
                                      init_is_const, init_const, depth + 1u, out)) {
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_SHL_CONST;
                st.ext_op = PIR_OP_UNREACHABLE;
                st.sh     = 1u;
                return licm_aff_push_step(out, st);
            }
            return false;
        }
        for (int side = 0; side < 2; ++side) {
            PirOperand var_op = licm_peel_copy_op(fn, d->operands[side]);
            if (op_is_invariant(fn, lp, var_op)) continue;
            bool is_c = false;
            uint64_t cv = 0u;
            PirOperand norm;
            if (!licm_aff_check_inv_op(mod, fn, lp, d->operands[1 - side], idx_ty,
                                       &is_c, &cv, &norm)) {
                continue;
            }
            if (licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      var_op, iv, idx_ty, idx_bits, step_signed,
                                      is_narrow_i32, narrow_has_s, narrow_has_u,
                                      init_is_const, init_const, depth + 1u, out)) {
                if (is_c && cv == 0u) return true;
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_ADD_INV;
                st.op     = norm;
                st.ext_op = PIR_OP_UNREACHABLE;
                if (!is_c) out->has_nonconst_offset = true;
                return licm_aff_push_step(out, st);
            }
        }
        return false;
    }

    if (d->op == PIR_OP_SUB && d->operand_count == 2u) {
        PirOperand lhs = licm_peel_copy_op(fn, d->operands[0]);
        PirOperand rhs = licm_peel_copy_op(fn, d->operands[1]);
        bool is_c = false;
        uint64_t cv = 0u;
        PirOperand norm;
        if (!op_is_invariant(fn, lp, lhs) &&
            licm_aff_check_inv_op(mod, fn, lp, rhs, idx_ty, &is_c, &cv, &norm)) {
            if (licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      lhs, iv, idx_ty, idx_bits, step_signed,
                                      is_narrow_i32, narrow_has_s, narrow_has_u,
                                      init_is_const, init_const, depth + 1u, out)) {
                if (is_c && cv == 0u) return true;
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_SUB_INV;
                st.op     = norm;
                st.ext_op = PIR_OP_UNREACHABLE;
                if (!is_c) out->has_nonconst_offset = true;
                return licm_aff_push_step(out, st);
            }
        }
        if (!op_is_invariant(fn, lp, rhs) &&
            licm_aff_check_inv_op(mod, fn, lp, lhs, idx_ty, &is_c, &cv, &norm)) {
            if (licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      rhs, iv, idx_ty, idx_bits, step_signed,
                                      is_narrow_i32, narrow_has_s, narrow_has_u,
                                      init_is_const, init_const, depth + 1u, out)) {
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_RSUB_INV;
                st.op     = norm;
                st.ext_op = PIR_OP_UNREACHABLE;
                out->has_rev = true;
                return licm_aff_push_step(out, st);
            }
        }
        return false;
    }

    if (d->op == PIR_OP_NEG && d->operand_count == 1u) {
        PirOperand arg = licm_peel_copy_op(fn, d->operands[0]);
        if (!op_is_invariant(fn, lp, arg) &&
            licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                  arg, iv, idx_ty, idx_bits, step_signed,
                                  is_narrow_i32, narrow_has_s, narrow_has_u,
                                  init_is_const, init_const, depth + 1u, out)) {
            LicmAffStep st;
            memset(&st, 0, sizeof(st));
            st.kind   = LICM_AFF_NEG;
            st.ext_op = PIR_OP_UNREACHABLE;
            out->has_rev = true;
            return licm_aff_push_step(out, st);
        }
        return false;
    }

    if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
        for (int side = 0; side < 2; ++side) {
            PirOperand var_op = licm_peel_copy_op(fn, d->operands[side]);
            if (op_is_invariant(fn, lp, var_op)) continue;
            bool is_c = false;
            uint64_t cv = 0u;
            PirOperand norm;
            if (!licm_aff_check_inv_op(mod, fn, lp, d->operands[1 - side], idx_ty,
                                       &is_c, &cv, &norm)) {
                continue;
            }
            if (is_c && cv == 0u) continue;
            if (licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                      var_op, iv, idx_ty, idx_bits, step_signed,
                                      is_narrow_i32, narrow_has_s, narrow_has_u,
                                      init_is_const, init_const, depth + 1u, out)) {
                if (is_c && cv == 1u) return true;
                LicmAffStep st;
                memset(&st, 0, sizeof(st));
                st.kind   = LICM_AFF_MUL_INV;
                st.op     = norm;
                st.ext_op = PIR_OP_UNREACHABLE;
                out->has_mul = true;
                return licm_aff_push_step(out, st);
            }
        }
        return false;
    }

    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        PirOperand var_op = licm_peel_copy_op(fn, d->operands[0]);
        if (!op_is_invariant(fn, lp, var_op)) {
            bool is_c = false;
            uint64_t cv = 0u;
            PirOperand norm;
            if (licm_aff_check_inv_op(mod, fn, lp, d->operands[1], idx_ty,
                                      &is_c, &cv, &norm)) {
                if (is_c) {
                    if (cv < (uint64_t)idx_bits &&
                        licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                              var_op, iv, idx_ty, idx_bits, step_signed,
                                              is_narrow_i32, narrow_has_s, narrow_has_u,
                                              init_is_const, init_const, depth + 1u, out)) {
                        if (cv == 0u) return true;
                        LicmAffStep st;
                        memset(&st, 0, sizeof(st));
                        st.kind   = LICM_AFF_SHL_CONST;
                        st.ext_op = PIR_OP_UNREACHABLE;
                        st.sh     = (uint32_t)cv;
                        return licm_aff_push_step(out, st);
                    }
                } else {
                    if (licm_match_affine_idx(mod, fn, lp, h, pa_blk, latch_blk, latch_side,
                                              var_op, iv, idx_ty, idx_bits, step_signed,
                                              is_narrow_i32, narrow_has_s, narrow_has_u,
                                              init_is_const, init_const, depth + 1u, out)) {
                        LicmAffStep st;
                        memset(&st, 0, sizeof(st));
                        st.kind   = LICM_AFF_SHL_INV;
                        st.op     = norm;
                        st.ext_op = PIR_OP_UNREACHABLE;
                        out->has_mul = true;
                        return licm_aff_push_step(out, st);
                    }
                }
            }
        }
    }
    return false;
}

static bool licm_affine_step_valid(const PirFunction *fn, const LicmAffineExpr *e,
                                   uint64_t step_const, uint32_t idx_bits) {
    uint64_t mask = pir_mask_bits(idx_bits);
    uint64_t cm   = step_const & mask;
    uint32_t sh   = 0u;
    for (uint32_t i = 0u; i < e->n_steps; ++i) {
        const LicmAffStep *st = &e->steps[i];
        switch (st->kind) {
            case LICM_AFF_ADD_INV:
            case LICM_AFF_SUB_INV:
            case LICM_AFF_RSUB_INV:
            case LICM_AFF_NEG:
            case LICM_AFF_SHL_INV:
                break;
            case LICM_AFF_SHL_CONST:
                if (st->sh >= idx_bits || sh + st->sh >= idx_bits) return false;
                sh += st->sh;
                break;
            case LICM_AFF_MUL_INV: {
                uint64_t c = 0u;
                if (pir_op_const_int(fn, st->op, &c)) {
                    if (st->ext_op == PIR_OP_ZEXT) {
                        c &= UINT64_C(0xFFFFFFFF);
                    } else if (st->ext_op == PIR_OP_SEXT) {
                        c = (uint64_t)pir_sext_bits(c, 32u);
                    }
                    cm = (cm * (c & mask)) & mask;
                    if (cm == 0u) return false;
                }
                break;
            }
        }
    }
    return ((cm << sh) & mask) != 0u;
}

static PirOperand licm_aff_ext_op_in_pre(PirModule *mod, PirFunction *fn, PirBlockId pre,
                                         PirOperand op, PirOpcode ext_op, PirType idx_ty,
                                         uint32_t idx_bits, uint32_t src_line, uint32_t loc_idx) {
    uint64_t mask = pir_mask_bits(idx_bits);
    if (ext_op == PIR_OP_UNREACHABLE) {
        if (op.kind == PIR_OPER_IMM_INT) {
            uint64_t c = 0u;
            if (pir_op_const_int(fn, op, &c)) {
                return pir_op_imm_i(c & mask, false, idx_ty);
            }
            op.type = idx_ty;
        }
        return op;
    }
    uint64_t c = 0u;
    if (pir_op_const_int(fn, op, &c)) {
        uint64_t ex = (ext_op == PIR_OP_ZEXT)
                    ? (c & UINT64_C(0xFFFFFFFF))
                    : (uint64_t)pir_sext_bits(c, 32u);
        return pir_op_imm_i(ex & mask, false, idx_ty);
    }
    PirValueId xv = pir_fn_new_val(mod, fn, "ivax", idx_ty, pre, PIR_INVALID_ID, 0u);
    PirInst xi = pir_make_inst(ext_op, idx_ty, src_line, loc_idx);
    xi.operand_count = 1u;
    xi.operands      = pir_alloc_ops(mod, 1u);
    xi.operands[0]   = op;
    xi.results[0]    = xv;
    licm_insert_before_term(fn, pre, xi);
    return pir_op_val(xv, idx_ty);
}

static PirOperand licm_emit_affine_init(PirModule *mod, PirFunction *fn, PirBlockId pre,
                                        const LicmAffineExpr *e, PirOperand orig_init_op,
                                        bool init_is_const, uint64_t init_const,
                                        bool is_narrow_i32, PirType idx_ty, uint32_t idx_bits,
                                        uint32_t src_line, uint32_t loc_idx,
                                        bool *is_zero_out) {
    uint64_t mask = pir_mask_bits(idx_bits);
    bool cur_is_const = init_is_const;
    uint64_t cur_c = 0u;
    PirOperand cur;
    if (init_is_const) {
        uint64_t idx0 = init_const;
        if (is_narrow_i32) {
            idx0 = e->init_is_zext
                 ? (init_const & UINT64_C(0xFFFFFFFF))
                 : (uint64_t)pir_sext_bits(init_const, 32u);
        }
        cur_c = idx0 & mask;
        cur   = pir_op_imm_i(cur_c, false, idx_ty);
    } else if (is_narrow_i32) {
        PirOpcode eop = e->init_is_zext ? PIR_OP_ZEXT : PIR_OP_SEXT;
        PirValueId xv = pir_fn_new_val(mod, fn, "ivx", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst xi = pir_make_inst(eop, idx_ty, src_line, loc_idx);
        xi.operand_count = 1u;
        xi.operands      = pir_alloc_ops(mod, 1u);
        xi.operands[0]   = orig_init_op;
        xi.results[0]    = xv;
        licm_insert_before_term(fn, pre, xi);
        cur = pir_op_val(xv, idx_ty);
    } else {
        cur = orig_init_op;
        if (cur.kind == PIR_OPER_IMM_INT) cur.type = idx_ty;
    }

    for (uint32_t i = 0u; i < e->n_steps; ++i) {
        const LicmAffStep *st = &e->steps[i];
        PirOperand eop;
        memset(&eop, 0, sizeof(eop));
        bool op_is_const = false;
        uint64_t op_c = 0u;
        if (st->kind != LICM_AFF_NEG && st->kind != LICM_AFF_SHL_CONST) {
            eop = licm_aff_ext_op_in_pre(mod, fn, pre, st->op, st->ext_op, idx_ty, idx_bits,
                                         src_line, loc_idx);
            if (pir_op_const_int(fn, eop, &op_c)) {
                op_c &= mask;
                op_is_const = true;
            }
        }
        switch (st->kind) {
            case LICM_AFF_ADD_INV:
                if (cur_is_const && op_is_const) {
                    cur_c = (cur_c + op_c) & mask;
                    cur   = pir_op_imm_i(cur_c, false, idx_ty);
                } else if (cur_is_const && cur_c == 0u) {
                    cur = eop;
                    cur_is_const = false;
                } else if (op_is_const && op_c == 0u) {
                    /* no-op */
                } else {
                    PirValueId rv = pir_fn_new_val(mod, fn, "iva", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ri = pir_make_inst(PIR_OP_ADD, idx_ty, src_line, loc_idx);
                    ri.operand_count = 2u;
                    ri.operands      = pir_alloc_ops(mod, 2u);
                    ri.operands[0]   = cur;
                    ri.operands[1]   = eop;
                    ri.results[0]    = rv;
                    licm_insert_before_term(fn, pre, ri);
                    cur = pir_op_val(rv, idx_ty);
                    cur_is_const = false;
                }
                break;

            case LICM_AFF_SUB_INV:
                if (cur_is_const && op_is_const) {
                    cur_c = (cur_c - op_c) & mask;
                    cur   = pir_op_imm_i(cur_c, false, idx_ty);
                } else if (op_is_const && op_c == 0u) {
                    /* no-op */
                } else {
                    PirValueId rv = pir_fn_new_val(mod, fn, "ivsb", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ri = pir_make_inst(PIR_OP_SUB, idx_ty, src_line, loc_idx);
                    ri.operand_count = 2u;
                    ri.operands      = pir_alloc_ops(mod, 2u);
                    ri.operands[0]   = cur;
                    ri.operands[1]   = eop;
                    ri.results[0]    = rv;
                    licm_insert_before_term(fn, pre, ri);
                    cur = pir_op_val(rv, idx_ty);
                    cur_is_const = false;
                }
                break;

            case LICM_AFF_RSUB_INV:
                if (cur_is_const && op_is_const) {
                    cur_c = (op_c - cur_c) & mask;
                    cur   = pir_op_imm_i(cur_c, false, idx_ty);
                } else {
                    PirValueId rv = pir_fn_new_val(mod, fn, "ivrs", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ri = pir_make_inst(PIR_OP_SUB, idx_ty, src_line, loc_idx);
                    ri.operand_count = 2u;
                    ri.operands      = pir_alloc_ops(mod, 2u);
                    ri.operands[0]   = eop;
                    ri.operands[1]   = cur;
                    ri.results[0]    = rv;
                    licm_insert_before_term(fn, pre, ri);
                    cur = pir_op_val(rv, idx_ty);
                    cur_is_const = false;
                }
                break;

            case LICM_AFF_NEG:
                if (cur_is_const) {
                    cur_c = (UINT64_C(0) - cur_c) & mask;
                    cur   = pir_op_imm_i(cur_c, false, idx_ty);
                } else {
                    PirValueId rv = pir_fn_new_val(mod, fn, "ivng", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ri = pir_make_inst(PIR_OP_SUB, idx_ty, src_line, loc_idx);
                    ri.operand_count = 2u;
                    ri.operands      = pir_alloc_ops(mod, 2u);
                    ri.operands[0]   = pir_op_imm_i(0u, false, idx_ty);
                    ri.operands[1]   = cur;
                    ri.results[0]    = rv;
                    licm_insert_before_term(fn, pre, ri);
                    cur = pir_op_val(rv, idx_ty);
                    cur_is_const = false;
                }
                break;

            case LICM_AFF_MUL_INV:
                if (cur_is_const && op_is_const) {
                    cur_c = (cur_c * op_c) & mask;
                    cur   = pir_op_imm_i(cur_c, false, idx_ty);
                } else if (cur_is_const && cur_c == 0u) {
                    /* 0 * eop == 0 */
                } else if (cur_is_const && cur_c == 1u) {
                    cur = eop;
                    cur_is_const = false;
                } else if (op_is_const && op_c == 1u) {
                    /* cur * 1 == cur */
                } else {
                    PirValueId rv = pir_fn_new_val(mod, fn, "ivm", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ri = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
                    ri.operand_count = 2u;
                    ri.operands      = pir_alloc_ops(mod, 2u);
                    ri.operands[0]   = cur;
                    ri.operands[1]   = eop;
                    ri.results[0]    = rv;
                    licm_insert_before_term(fn, pre, ri);
                    cur = pir_op_val(rv, idx_ty);
                    cur_is_const = false;
                }
                break;

            case LICM_AFF_SHL_CONST:
                if (cur_is_const) {
                    cur_c = (cur_c << st->sh) & mask;
                    cur   = pir_op_imm_i(cur_c, false, idx_ty);
                } else if (st->sh > 0u) {
                    PirValueId rv = pir_fn_new_val(mod, fn, "ivs", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ri = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
                    ri.operand_count = 2u;
                    ri.operands      = pir_alloc_ops(mod, 2u);
                    ri.operands[0]   = cur;
                    ri.operands[1]   = pir_op_imm_i((uint64_t)st->sh, false, idx_ty);
                    ri.results[0]    = rv;
                    licm_insert_before_term(fn, pre, ri);
                    cur = pir_op_val(rv, idx_ty);
                }
                break;

            case LICM_AFF_SHL_INV:
                if (cur_is_const && cur_c == 0u) {
                    /* 0 << eop == 0 */
                } else {
                    PirValueId rv = pir_fn_new_val(mod, fn, "ivsv", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ri = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
                    ri.operand_count = 2u;
                    ri.operands      = pir_alloc_ops(mod, 2u);
                    ri.operands[0]   = cur;
                    ri.operands[1]   = eop;
                    ri.results[0]    = rv;
                    licm_insert_before_term(fn, pre, ri);
                    cur = pir_op_val(rv, idx_ty);
                    cur_is_const = false;
                }
                break;
        }
    }

    *is_zero_out = (cur_is_const && cur_c == 0u);
    return cur;
}

static PirOperand licm_emit_affine_step(PirModule *mod, PirFunction *fn, PirBlockId pre,
                                        const LicmAffineExpr *e, uint64_t step_const,
                                        bool step_is_neg, PirType idx_ty, uint32_t idx_bits,
                                        uint32_t src_line, uint32_t loc_idx) {
    uint64_t mask     = pir_mask_bits(idx_bits);
    uint64_t cm       = step_const & mask;
    uint32_t total_sh = 0u;
    bool     neg      = step_is_neg;
    bool     has_sym  = false;
    PirOperand sym_cur;
    memset(&sym_cur, 0, sizeof(sym_cur));

    for (uint32_t i = 0u; i < e->n_steps; ++i) {
        const LicmAffStep *st = &e->steps[i];
        switch (st->kind) {
            case LICM_AFF_ADD_INV:
            case LICM_AFF_SUB_INV:
                break;

            case LICM_AFF_RSUB_INV:
            case LICM_AFF_NEG:
                neg = !neg;
                break;

            case LICM_AFF_SHL_CONST:
                total_sh += st->sh;
                break;

            case LICM_AFF_MUL_INV: {
                PirOperand eop = licm_aff_ext_op_in_pre(mod, fn, pre, st->op, st->ext_op,
                                                        idx_ty, idx_bits, src_line, loc_idx);
                uint64_t c = 0u;
                if (pir_op_const_int(fn, eop, &c)) {
                    cm = (cm * (c & mask)) & mask;
                } else if (!has_sym) {
                    sym_cur = eop;
                    has_sym = true;
                } else {
                    PirValueId mv = pir_fn_new_val(mod, fn, "ivsm", idx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst mi = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
                    mi.operand_count = 2u;
                    mi.operands      = pir_alloc_ops(mod, 2u);
                    mi.operands[0]   = sym_cur;
                    mi.operands[1]   = eop;
                    mi.results[0]    = mv;
                    licm_insert_before_term(fn, pre, mi);
                    sym_cur = pir_op_val(mv, idx_ty);
                }
                break;
            }

            case LICM_AFF_SHL_INV: {
                PirOperand eop = licm_aff_ext_op_in_pre(mod, fn, pre, st->op, st->ext_op,
                                                        idx_ty, idx_bits, src_line, loc_idx);
                PirOperand lhs = has_sym ? sym_cur : pir_op_imm_i(1u, false, idx_ty);
                PirValueId sv = pir_fn_new_val(mod, fn, "ivst", idx_ty, pre, PIR_INVALID_ID, 0u);
                PirInst si = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
                si.operand_count = 2u;
                si.operands      = pir_alloc_ops(mod, 2u);
                si.operands[0]   = lhs;
                si.operands[1]   = eop;
                si.results[0]    = sv;
                licm_insert_before_term(fn, pre, si);
                sym_cur = pir_op_val(sv, idx_ty);
                has_sym = true;
                break;
            }
        }
    }

    if (!has_sym) {
        uint64_t sb = (cm << total_sh);
        if (neg) sb = (UINT64_C(0) - sb);
        sb &= mask;
        int64_t sbs = pir_sext_bits(sb, idx_bits);
        return (sbs < 0 && sbs != INT64_MIN)
             ? pir_op_imm_i((uint64_t)(-sbs), true, idx_ty)
             : pir_op_imm_i(sb, false, idx_ty);
    }

    if (cm == ((UINT64_C(0) - 1u) & mask)) {
        cm  = 1u;
        neg = !neg;
    }
    while (cm > 1u && (cm & 1u) == 0u && total_sh + 1u < idx_bits) {
        cm >>= 1u;
        total_sh++;
    }
    if (cm != 1u) {
        PirValueId mv = pir_fn_new_val(mod, fn, "ivsm", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst mi = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
        mi.operand_count = 2u;
        mi.operands      = pir_alloc_ops(mod, 2u);
        mi.operands[0]   = sym_cur;
        mi.operands[1]   = pir_op_imm_i(cm, false, idx_ty);
        mi.results[0]    = mv;
        licm_insert_before_term(fn, pre, mi);
        sym_cur = pir_op_val(mv, idx_ty);
    }
    if (total_sh > 0u && total_sh < idx_bits) {
        PirValueId sv = pir_fn_new_val(mod, fn, "ivst", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst si = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
        si.operand_count = 2u;
        si.operands      = pir_alloc_ops(mod, 2u);
        si.operands[0]   = sym_cur;
        si.operands[1]   = pir_op_imm_i((uint64_t)total_sh, false, idx_ty);
        si.results[0]    = sv;
        licm_insert_before_term(fn, pre, si);
        sym_cur = pir_op_val(sv, idx_ty);
    }
    if (neg) {
        PirValueId nv = pir_fn_new_val(mod, fn, "ivsn", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst ni = pir_make_inst(PIR_OP_SUB, idx_ty, src_line, loc_idx);
        ni.operand_count = 2u;
        ni.operands      = pir_alloc_ops(mod, 2u);
        ni.operands[0]   = pir_op_imm_i(0u, false, idx_ty);
        ni.operands[1]   = sym_cur;
        ni.results[0]    = nv;
        licm_insert_before_term(fn, pre, ni);
        sym_cur = pir_op_val(nv, idx_ty);
    }
    return sym_cur;
}

static bool licm_check_rule_4b_mem_use(const PirFunction *fn, const PirLoop *lp,
                                       PirBlockId latch_blk, PirValueId v,
                                       bool no_scaled_idx, bool allow_hdr_byte,
                                       bool allow_pair_latch_mem) {
    uint32_t total_uses = 0u;
    bool has_fp_mem = false;
    bool has_any_mem = false;
    bool single_latch_int_mem = false;
    bool all_latch_mem = true;
    bool all_hdr_mem_or_cpa = true;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val != v) continue;
                total_uses++;
                bool is_mem = (ins->op == PIR_OP_LOAD && k == 0u) ||
                              (ins->op == PIR_OP_STORE && k == 1u);
                bool is_cpa = (ins->op == PIR_OP_PTR_ADD && k == 0u &&
                               ins->operand_count == 2u &&
                               pir_op_const_int(fn, ins->operands[1], NULL));
                if (!is_mem && !is_cpa) all_hdr_mem_or_cpa = false;
                if (!is_mem || b != latch_blk) all_latch_mem = false;
                if (b < lp->num_blocks && lp->in_loop[b]) {
                    if (is_mem) {
                        if (pir_type_is_float(ins->ty)) {
                            has_fp_mem = true;
                        } else if (b == latch_blk) {
                            single_latch_int_mem = true;
                        }
                        if (no_scaled_idx) has_any_mem = true;
                    } else if (no_scaled_idx && is_cpa) {
                        has_any_mem = true;
                    }
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val == v) {
                        total_uses++;
                        all_hdr_mem_or_cpa = false;
                        all_latch_mem = false;
                    }
                }
            }
        }
    }
    if (has_fp_mem || has_any_mem) return true;
    if (allow_hdr_byte && total_uses >= 1u && total_uses <= 3u && all_hdr_mem_or_cpa) return true;
    if (allow_pair_latch_mem && total_uses >= 1u && total_uses <= 2u && all_latch_mem) return true;
    return (total_uses == 1u && single_latch_int_mem);
}

typedef struct {
    PirInstId  pa_iid;
    PirBlockId pa_blk;
    PirOperand inv_base;
    PirOperand inv_stride;
    PirOperand inv_off;
    PirOperand inv_delta;
    uint32_t   shift_k;
    uint32_t   scale_mul;
    uint32_t   scale_sh;
    int64_t    const_byte_off;
    bool       init_is_zext;
    PirOpcode  stride_ext_op;
    bool       is_rule_4a;
    bool       is_affine_expr;
    LicmAffineExpr affine;
    PirOperand base_off;
    bool       has_base_off;
    bool       has_inv_off;
    bool       has_inv_delta;
    bool       inv_delta_neg;
    PirType    ptr_ty;
    uint32_t   src_line;
    uint32_t   loc_idx;
    uint32_t   group_id;
} IvPtrCand;

typedef struct {
    PirOperand inv_base;
    PirOperand base_off;
    PirOperand inv_stride;
    PirOperand inv_off;
    PirOperand inv_delta;
    uint32_t   shift_k;
    uint32_t   scale_mul;
    uint32_t   scale_sh;
    bool       init_is_zext;
    PirOpcode  stride_ext_op;
    bool       is_rule_4a;
    bool       is_affine_expr;
    LicmAffineExpr affine;
    bool       has_base_off;
    bool       has_inv_off;
    bool       has_inv_delta;
    bool       inv_delta_neg;
    PirType    ptr_ty;
    uint32_t   src_line;
    uint32_t   loc_idx;
    bool       enabled;
} IvPtrGroup;

static bool licm_sole_use_is_inv_ptr_add(const PirModule *mod, const PirFunction *fn,
                                         const PirLoop *lp, PirValueId v, PirType idx_ty,
                                         const uint32_t *use_counts) {
    if (v >= fn->values.len || use_counts[v] != 1u) return false;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (u->op == PIR_OP_PTR_ADD && u->operand_count == 2u &&
                u->results[0] != PIR_INVALID_ID && u->results[1] == PIR_INVALID_ID &&
                pir_type_eq(u->ty, idx_ty) &&
                u->operands[0].kind == PIR_OPER_VAL && u->operands[0].u.val == v &&
                u->operands[1].kind == PIR_OPER_VAL &&
                !pir_op_const_int(fn, u->operands[1], NULL) &&
                op_is_invariant(fn, lp, u->operands[1]) &&
                !pir_op_is_tls_sym(mod, &u->operands[1]) &&
                pir_type_eq(u->operands[1].type, idx_ty)) {
                return true;
            }
        }
    }
    return false;
}

static bool licm_arm64_iv_only_cands_and_latch(const PirFunction *fn, const PirLoop *lp,
                                               PirValueId iv, PirValueId iv_next_val,
                                               PirBlockId latch_blk, PirOpcode latch_op,
                                               uint32_t out_edges,
                                               const IvPtrCand *cands, uint32_t ncands,
                                               const IvPtrGroup *groups,
                                               const uint32_t *val_uses, uint32_t val_uses_len) {
    if (out_edges != 1u || latch_op != PIR_OP_BR) return false;
    if (iv >= val_uses_len || iv_next_val >= val_uses_len) return false;

    const PirBlock *lblk = &fn->blocks.data[latch_blk];
    if (lblk->insts.len == 0u) return false;
    const PirInst *lt = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
    if (lt->op != PIR_OP_BR || lt->operand_count != 1u ||
        lt->operands[0].kind != PIR_OPER_VAL || lt->operands[0].u.val >= fn->values.len) {
        return false;
    }
    PirInstId cmp_id = fn->values.data[lt->operands[0].u.val].def_inst;
    if (cmp_id == PIR_INVALID_ID || cmp_id >= fn->insts.len) return false;
    const PirInst *cmp = &fn->insts.data[cmp_id];
    if (cmp->operand_count != 2u) return false;

    uint32_t latch_iv_uses   = 0u;
    uint32_t latch_next_uses = 1u; /* latch backedge arg */
    bool cmp_matches_iv = false;
    for (uint32_t side = 0u; side < 2u; ++side) {
        if (cmp->operands[side].kind != PIR_OPER_VAL) continue;
        PirValueId cv = cmp->operands[side].u.val;
        if (cv == iv_next_val) {
            latch_next_uses++;
            cmp_matches_iv = true;
            break;
        }
        if (cv == iv) {
            latch_iv_uses++;
            cmp_matches_iv = true;
            break;
        }
        if (cv < val_uses_len && val_uses[cv] == 1u) {
            PirBlockId cb = fn->values.data[cv].def_block;
            PirInstId cid = fn->values.data[cv].def_inst;
            if (cb < lp->num_blocks && lp->in_loop[cb] &&
                cid != PIR_INVALID_ID && cid < fn->insts.len) {
                const PirInst *ca = &fn->insts.data[cid];
                if (ca->op == PIR_OP_ADD && ca->operand_count == 2u) {
                    if ((ca->operands[0].kind == PIR_OPER_VAL && ca->operands[0].u.val == iv_next_val &&
                         pir_op_const_int(fn, ca->operands[1], NULL)) ||
                        (ca->operands[1].kind == PIR_OPER_VAL && ca->operands[1].u.val == iv_next_val &&
                         pir_op_const_int(fn, ca->operands[0], NULL))) {
                        latch_next_uses++;
                        cmp_matches_iv = true;
                        break;
                    }
                    if ((ca->operands[0].kind == PIR_OPER_VAL && ca->operands[0].u.val == iv &&
                         pir_op_const_int(fn, ca->operands[1], NULL)) ||
                        (ca->operands[1].kind == PIR_OPER_VAL && ca->operands[1].u.val == iv &&
                         pir_op_const_int(fn, ca->operands[0], NULL))) {
                        latch_iv_uses++;
                        cmp_matches_iv = true;
                        break;
                    }
                }
            }
        }
    }
    if (!cmp_matches_iv || val_uses[iv_next_val] != latch_next_uses) return false;

    /* Count unique intermediate shift/ext values whose uses are 100% covered by enabled cands. */
    PirValueId sh_vals[16];
    uint32_t   sh_cnts[16];
    uint32_t   n_sh = 0u;
    PirValueId ext_vals[16];
    uint32_t   ext_cnts[16];
    uint32_t   n_ext = 0u;
    uint32_t   iv_cand_uses = 0u;

    for (uint32_t ci = 0u; ci < ncands; ++ci) {
        if (!groups[cands[ci].group_id].enabled) continue;
        const PirInst *pa = &fn->insts.data[cands[ci].pa_iid];
        if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u ||
            pa->operands[1].kind != PIR_OPER_VAL || pa->operands[1].u.val >= val_uses_len) {
            return false;
        }
        PirValueId ov = pa->operands[1].u.val;
        if (ov == iv) {
            iv_cand_uses++;
            continue;
        }
        PirInstId odid = fn->values.data[ov].def_inst;
        if (odid == PIR_INVALID_ID || odid >= fn->insts.len) return false;
        const PirInst *od = &fn->insts.data[odid];
        if ((od->op == PIR_OP_SEXT || od->op == PIR_OP_ZEXT) && od->operand_count == 1u &&
            od->operands[0].kind == PIR_OPER_VAL && od->operands[0].u.val == iv) {
            uint32_t found = UINT32_MAX;
            for (uint32_t e = 0u; e < n_ext; ++e) {
                if (ext_vals[e] == ov) { found = e; break; }
            }
            if (found != UINT32_MAX) {
                ext_cnts[found]++;
            } else {
                if (n_ext >= 16u) return false;
                ext_vals[n_ext] = ov;
                ext_cnts[n_ext] = 1u;
                n_ext++;
            }
        } else if (od->op == PIR_OP_SHL && od->operand_count == 2u) {
            uint32_t found = UINT32_MAX;
            for (uint32_t s = 0u; s < n_sh; ++s) {
                if (sh_vals[s] == ov) { found = s; break; }
            }
            if (found != UINT32_MAX) {
                sh_cnts[found]++;
            } else {
                if (n_sh >= 16u) return false;
                sh_vals[n_sh] = ov;
                sh_cnts[n_sh] = 1u;
                n_sh++;
            }
        } else {
            return false;
        }
    }

    for (uint32_t s = 0u; s < n_sh; ++s) {
        PirValueId sv = sh_vals[s];
        if (sh_cnts[s] != val_uses[sv]) return false;
        const PirInst *sd = &fn->insts.data[fn->values.data[sv].def_inst];
        if (sd->operands[0].kind != PIR_OPER_VAL || sd->operands[0].u.val >= val_uses_len) {
            return false;
        }
        PirValueId base_v = sd->operands[0].u.val;
        if (base_v == iv) {
            iv_cand_uses++;
        } else {
            PirInstId bdid = fn->values.data[base_v].def_inst;
            if (bdid == PIR_INVALID_ID || bdid >= fn->insts.len) return false;
            const PirInst *bd = &fn->insts.data[bdid];
            if ((bd->op != PIR_OP_SEXT && bd->op != PIR_OP_ZEXT) || bd->operand_count != 1u ||
                bd->operands[0].kind != PIR_OPER_VAL || bd->operands[0].u.val != iv) {
                return false;
            }
            uint32_t found = UINT32_MAX;
            for (uint32_t e = 0u; e < n_ext; ++e) {
                if (ext_vals[e] == base_v) { found = e; break; }
            }
            if (found != UINT32_MAX) {
                ext_cnts[found]++;
            } else {
                if (n_ext >= 16u) return false;
                ext_vals[n_ext] = base_v;
                ext_cnts[n_ext] = 1u;
                n_ext++;
            }
        }
    }

    for (uint32_t e = 0u; e < n_ext; ++e) {
        if (ext_cnts[e] != val_uses[ext_vals[e]]) return false;
        iv_cand_uses++;
    }

    return (iv_cand_uses + 1u + latch_iv_uses) == val_uses[iv];
}

/* Affine Loop-Pointer IV Strength Reduction (Rules 4a, 4b, 4c). */
static bool licm_try_iv_sr(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                           const PirCfg *cfg, PirLoopInfo *li, uint32_t loop_idx,
                           bool has_call, bool allow_narrow_i32, bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[loop_idx];
    PirBlockId h = lp->header;
    if (!target || h == 0u || h >= fn->blocks.len) return false;
    if (fn->blocks.data[h].params.len == 0u) return false;

    /* Scan EVERY block in fn (including unreachable blocks) to ensure exact edge inventory to h. */
    uint32_t out_edges  = 0u;
    uint32_t back_edges = 0u;
    PirBlockId out_blk   = PIR_INVALID_ID;
    uint32_t   out_side  = 0u;
    PirOpcode  out_op    = PIR_OP_JMP;
    PirBlockId latch_blk = PIR_INVALID_ID;
    uint32_t   latch_side = 0u;
    PirOpcode  latch_op   = PIR_OP_JMP;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        bool in_lp = (b < lp->num_blocks && lp->in_loop[b]);

        uint32_t nt = pir_inst_target_count(term);
        if (term->op == PIR_OP_JMP || term->op == PIR_OP_BR) {
            uint32_t matches = 0u;
            uint32_t mside   = 0u;
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                if (pir_inst_target_const(term, ti)->target == h) {
                    matches++;
                    mside = ti;
                }
            }
            if (matches > 1u) return false;
            if (matches == 1u) {
                if (!cfg->reachable[b]) return false;
                if (in_lp) {
                    back_edges++;
                    latch_blk  = b;
                    latch_side = mside;
                    latch_op   = term->op;
                } else {
                    out_edges++;
                    out_blk  = b;
                    out_side = mside;
                    out_op   = term->op;
                }
            }
        } else {
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                if (pir_inst_target_const(term, ti)->target == h) return false;
            }
        }
    }

    if (back_edges != 1u || out_edges == 0u) return false;

    bool is_innermost = pir_loop_is_innermost(li, loop_idx);

    bool prefer_byte_sr = pir_target_prefer_byte_ptr_iv_sr(target);
    /* Defer pointer-IV strength reduction (Rule 4b) on SIMD-capable 64-bit targets
     * until pir_opt_iv_sr_late (allow_narrow_i32 == true), so loop_vec/slp_vec still
     * see canonical ptr_add(base, shl(iv, k)) indexed addresses first. */
    bool defer_for_vec = (!allow_narrow_i32 && target->ptr_bytes == 8u &&
                          target->caps.max_simd_bits >= 128u);
    bool prefer_ptr_sr = (!defer_for_vec && pir_target_prefer_ptr_iv_sr(target));
    bool no_scaled_idx = (prefer_ptr_sr && !pir_target_has_scaled_indexed_mem(target));
    bool is_top_tested = (h != latch_blk &&
                          fn->blocks.data[h].insts.len > 0u &&
                          fn->insts.data[fn->blocks.data[h].insts.data[fn->blocks.data[h].insts.len - 1u]].op == PIR_OP_BR &&
                          latch_op == PIR_OP_JMP);

    bool any_changed = false;
    uint32_t orig_nparams = fn->blocks.data[h].params.len;
    uint32_t ptr_bits = (uint32_t)target->ptr_bytes * 8u;
    uint32_t *val_uses = NULL;
    uint32_t  val_uses_len = 0u;

    for (uint32_t pidx = 0u; pidx < orig_nparams; ++pidx) {
        PirValueId iv = fn->blocks.data[h].params.data[pidx];
        PirType iv_ty = fn->values.data[iv].type;
        uint32_t iv_bits = pir_scalar_int_bits(iv_ty);
        bool is_narrow_i32 = (allow_narrow_i32 && ptr_bits == 64u && iv_bits == 32u);
        if (iv_bits == 0u || (iv_bits != ptr_bits && !is_narrow_i32)) continue;
        PirType idx_ty = is_narrow_i32 ? pir_type_scalar(PIR_SCALAR_I64) : iv_ty;
        uint32_t idx_bits = is_narrow_i32 ? 64u : iv_bits;

        PirInstId latch_term_id = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
        const PirBranchTarget *latch_bt = &fn->insts.data[latch_term_id].targets[latch_side];
        if (pidx >= latch_bt->arg_count) continue;
        PirOperand iv_back_op = latch_bt->args[pidx];
        if (iv_back_op.kind != PIR_OPER_VAL || iv_back_op.u.val >= fn->values.len) continue;

        PirValueId iv_next_val = iv_back_op.u.val;
        PirBlockId iv_next_blk = fn->values.data[iv_next_val].def_block;
        if (iv_next_blk >= lp->num_blocks || !lp->in_loop[iv_next_blk]) continue;
        PirInstId iv_next_id = fn->values.data[iv_next_val].def_inst;
        if (iv_next_id == PIR_INVALID_ID || iv_next_id >= fn->insts.len) continue;
        const PirInst *iv_next_ins = &fn->insts.data[iv_next_id];
        if ((iv_next_ins->op != PIR_OP_ADD && iv_next_ins->op != PIR_OP_SUB) ||
            iv_next_ins->operand_count != 2u) {
            continue;
        }
        if (!pir_type_eq(iv_next_ins->ty, iv_ty) || licm_has_trap_flag(iv_next_ins->flags)) continue;
        uint64_t iv_mask = pir_mask_bits(iv_bits);
        int64_t step_signed = 0;
        bool step_ok = false;
        if (iv_next_ins->op == PIR_OP_ADD) {
            uint64_t su = 0u;
            if (iv_next_ins->operands[0].kind == PIR_OPER_VAL &&
                iv_next_ins->operands[0].u.val == iv &&
                pir_op_const_int(fn, iv_next_ins->operands[1], &su)) {
                step_signed = pir_sext_bits(su & iv_mask, iv_bits);
                step_ok = true;
            } else if (iv_next_ins->operands[1].kind == PIR_OPER_VAL &&
                       iv_next_ins->operands[1].u.val == iv &&
                       pir_op_const_int(fn, iv_next_ins->operands[0], &su)) {
                step_signed = pir_sext_bits(su & iv_mask, iv_bits);
                step_ok = true;
            }
        } else { /* PIR_OP_SUB */
            uint64_t su = 0u;
            if (iv_next_ins->operands[0].kind == PIR_OPER_VAL &&
                iv_next_ins->operands[0].u.val == iv &&
                pir_op_const_int(fn, iv_next_ins->operands[1], &su)) {
                int64_t ss = pir_sext_bits(su & iv_mask, iv_bits);
                if (ss != INT64_MIN) {
                    step_signed = -ss;
                    step_ok = true;
                }
            }
        }
        if (!step_ok || step_signed == 0 || step_signed < -16 || step_signed > 16) continue;
        bool step_is_neg = (step_signed < 0);
        uint64_t step_const = step_is_neg ? (uint64_t)(-step_signed) : (uint64_t)step_signed;

        /* Pre-probe constant IV init (when single outside entry) for non-wrapping proofs. */
        bool probe_init_const = false;
        uint64_t probe_init_val = 0u;
        if (out_edges == 1u && out_blk != PIR_INVALID_ID) {
            PirInstId ot_id = fn->blocks.data[out_blk].insts.data[fn->blocks.data[out_blk].insts.len - 1u];
            const PirBranchTarget *obt = pir_inst_target_const(&fn->insts.data[ot_id], out_side);
            if (pidx < obt->arg_count) {
                PirOperand ri = (out_op == PIR_OP_JMP)
                              ? licm_resolve_preheader_init(fn, cfg, out_blk, obt->args[pidx])
                              : obt->args[pidx];
                if (pir_op_const_int(fn, ri, &probe_init_val)) {
                    probe_init_val &= iv_mask;
                    probe_init_const = true;
                }
            }
        }

        /* For i32 IV extended via sext/zext.i64 on 64-bit targets, prove ext.i64(iv + step)
         * == ext.i64(iv) + step from [unsafe_s]/[unsafe_u] flags OR from an ordered loop guard
         * (e.g. top-tested `iv < limit` / `iv > limit` with |step|==1, or constant-bounded latch). */
        bool narrow_has_s = !is_narrow_i32 || ((iv_next_ins->flags & PIR_FLAG_UNSAFE_S) != 0u);
        bool narrow_has_u = !is_narrow_i32 || ((iv_next_ins->flags & PIR_FLAG_UNSAFE_U) != 0u);
        if (is_narrow_i32 && (!narrow_has_s || !narrow_has_u)) {
            if (is_top_tested && step_const == 1u) {
                const PirBlock *hblk = &fn->blocks.data[h];
                const PirInst *ht = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
                if (ht->op == PIR_OP_BR && ht->operands[0].kind == PIR_OPER_VAL &&
                    ht->operands[0].u.val < fn->values.len) {
                    PirInstId cid = fn->values.data[ht->operands[0].u.val].def_inst;
                    if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                        const PirInst *cmp = &fn->insts.data[cid];
                        bool t0_in = (ht->targets[0].target < lp->num_blocks &&
                                      lp->in_loop[ht->targets[0].target]);
                        bool t1_in = (ht->targets[1].target < lp->num_blocks &&
                                      lp->in_loop[ht->targets[1].target]);
                        if (cmp->operand_count == 2u && pir_type_eq(cmp->ty, iv_ty) &&
                            t0_in != t1_in) {
                            PirOpcode cop = cmp->op;
                            if (t1_in && !pir_cmp_invert(cop, &cop)) cop = PIR_OP_UNREACHABLE;
                            bool lhs_iv = (cmp->operands[0].kind == PIR_OPER_VAL &&
                                           cmp->operands[0].u.val == iv);
                            bool rhs_iv = (cmp->operands[1].kind == PIR_OPER_VAL &&
                                           cmp->operands[1].u.val == iv);
                            PirOperand other_op = lhs_iv ? cmp->operands[1] : cmp->operands[0];
                            if (rhs_iv && !lhs_iv) {
                                if (!pir_cmp_swap(cop, &cop)) cop = PIR_OP_UNREACHABLE;
                                lhs_iv = true;
                            }
                            if (lhs_iv) {
                                if (!step_is_neg) {
                                    if (cop == PIR_OP_CMP_LT_S) narrow_has_s = true;
                                    if (cop == PIR_OP_CMP_LT_U) narrow_has_u = true;
                                } else {
                                    if (cop == PIR_OP_CMP_GT_S) narrow_has_s = true;
                                    if (cop == PIR_OP_CMP_GT_U) narrow_has_u = true;
                                    uint64_t clim_t = 0u;
                                    if (pir_op_const_int(fn, other_op, &clim_t)) {
                                        clim_t &= UINT64_C(0xFFFFFFFF);
                                        if (cop == PIR_OP_CMP_GE_S &&
                                            pir_sext_bits(clim_t, 32u) > (int64_t)INT32_MIN) {
                                            narrow_has_s = true;
                                        }
                                        if (cop == PIR_OP_CMP_GE_U && clim_t >= 1u) {
                                            narrow_has_u = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (h == latch_blk && latch_op == PIR_OP_BR && probe_init_const) {
                const PirInst *lt = &fn->insts.data[latch_term_id];
                if (lt->operands[0].kind == PIR_OPER_VAL && lt->operands[0].u.val < fn->values.len) {
                    PirInstId cid = fn->values.data[lt->operands[0].u.val].def_inst;
                    if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                        const PirInst *cmp = &fn->insts.data[cid];
                        if (cmp->operand_count == 2u && pir_type_eq(cmp->ty, iv_ty)) {
                            PirOpcode cop = cmp->op;
                            if (latch_side == 1u && !pir_cmp_invert(cop, &cop)) {
                                cop = PIR_OP_UNREACHABLE;
                            }
                            uint64_t clim = 0u;
                            bool matched_lim = false;
                            if (cmp->operands[0].kind == PIR_OPER_VAL &&
                                cmp->operands[0].u.val == iv_next_val &&
                                pir_op_const_int(fn, cmp->operands[1], &clim)) {
                                matched_lim = true;
                            } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
                                       cmp->operands[1].u.val == iv_next_val &&
                                       pir_op_const_int(fn, cmp->operands[0], &clim) &&
                                       pir_cmp_swap(cop, &cop)) {
                                matched_lim = true;
                            }
                            if (matched_lim) {
                                clim &= UINT64_C(0xFFFFFFFF);
                                if (!step_is_neg) {
                                    if (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S) {
                                        int64_t sinit = pir_sext_bits(probe_init_val, 32u);
                                        int64_t slim  = pir_sext_bits(clim, 32u);
                                        int64_t max_l = (int64_t)INT32_MAX - (int64_t)step_const +
                                                        ((cop == PIR_OP_CMP_LT_S) ? 1 : 0);
                                        if (sinit >= 0 && slim <= max_l) narrow_has_s = true;
                                    } else if (cop == PIR_OP_CMP_LT_U || cop == PIR_OP_CMP_LE_U) {
                                        uint64_t max_l = (uint64_t)UINT32_MAX - step_const +
                                                         ((cop == PIR_OP_CMP_LT_U) ? 1u : 0u);
                                        if (probe_init_val <= clim && clim <= max_l) narrow_has_u = true;
                                    }
                                } else {
                                    if (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S) {
                                        int64_t sinit = pir_sext_bits(probe_init_val, 32u);
                                        int64_t slim  = pir_sext_bits(clim, 32u);
                                        int64_t min_l = (int64_t)INT32_MIN + (int64_t)step_const -
                                                        ((cop == PIR_OP_CMP_GT_S) ? 1 : 0);
                                        if (sinit >= slim && slim >= min_l) narrow_has_s = true;
                                    } else if (cop == PIR_OP_CMP_GT_U || cop == PIR_OP_CMP_GE_U) {
                                        uint64_t min_l = step_const -
                                                         ((cop == PIR_OP_CMP_GT_U) ? 1u : 0u);
                                        if (probe_init_val >= clim && clim >= min_l) narrow_has_u = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (is_narrow_i32 && !narrow_has_s && !narrow_has_u) continue;

        /* Collect Rule 4a and Rule 4b pointer candidates driven by iv. */
        if (!val_uses) {
            val_uses     = pir_fn_build_use_counts(fn);
            val_uses_len = fn->values.len;
        }
        PIR_VEC(IvPtrCand)  cands  = {0};
        PIR_VEC(IvPtrGroup) groups = {0};
        uint32_t n_4a_groups = 0u;
        uint32_t n_4b_groups = 0u;

        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
                PirInstId pa_iid = blk->insts.data[j];
                const PirInst *pa = &fn->insts.data[pa_iid];
                if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) continue;
                if (pa->results[0] == PIR_INVALID_ID || pa->results[1] != PIR_INVALID_ID) continue;
                if (!pir_type_eq(pa->ty, idx_ty)) continue;

                PirOperand eff_base;
                PirOperand base_off;
                bool has_base_off = false;
                PirValueId off_v = PIR_INVALID_ID;
                memset(&base_off, 0, sizeof(base_off));

                const PirInst *base_pa_def = NULL;
                if ((pa->operands[0].kind == PIR_OPER_VAL || pa->operands[0].kind == PIR_OPER_SYM) &&
                    licm_op_is_inv_or_inv_const_pa(fn, lp, pa->operands[0], &base_pa_def) &&
                    !pir_op_is_tls_sym(mod, base_pa_def ? &base_pa_def->operands[0] : &pa->operands[0]) &&
                    pa->operands[1].kind == PIR_OPER_VAL &&
                    pa->operands[1].u.val < fn->values.len) {
                    /* If sole user is ptr_add(pa, inv_col), fold into the outer ptr_add instead. */
                    if (licm_sole_use_is_inv_ptr_add(mod, fn, lp, pa->results[0], idx_ty, val_uses)) {
                        continue;
                    }
                    if (base_pa_def != NULL) {
                        if (!pir_type_eq(base_pa_def->ty, idx_ty)) continue;
                        eff_base     = base_pa_def->operands[0];
                        if (eff_base.kind != PIR_OPER_VAL && eff_base.kind != PIR_OPER_SYM) continue;
                        base_off     = base_pa_def->operands[1];
                        has_base_off = true;
                    } else {
                        eff_base = pa->operands[0];
                    }
                    off_v = pa->operands[1].u.val;
                } else if (pa->operands[0].kind == PIR_OPER_VAL &&
                           pa->operands[0].u.val < fn->values.len &&
                           val_uses[pa->operands[0].u.val] == 1u &&
                           pa->operands[1].kind == PIR_OPER_VAL &&
                           !pir_op_const_int(fn, pa->operands[1], NULL) &&
                           op_is_invariant(fn, lp, pa->operands[1]) &&
                           !pir_op_is_tls_sym(mod, &pa->operands[1]) &&
                           pir_type_eq(pa->operands[1].type, idx_ty)) {
                    /* Match ptr_add(ptr_add(inv_base, mul_iv), inv_col) where inv_col is a
                     * non-constant loop-invariant offset and the inner ptr_add has a single use. */
                    PirInstId inner_id = fn->values.data[pa->operands[0].u.val].def_inst;
                    if (inner_id == PIR_INVALID_ID || inner_id >= fn->insts.len) continue;
                    const PirInst *ipa = &fn->insts.data[inner_id];
                    if (ipa->op != PIR_OP_PTR_ADD || ipa->operand_count != 2u ||
                        !pir_type_eq(ipa->ty, idx_ty) ||
                        ipa->operands[0].kind != PIR_OPER_VAL ||
                        !op_is_invariant(fn, lp, ipa->operands[0]) ||
                        pir_op_is_tls_sym(mod, &ipa->operands[0]) ||
                        ipa->operands[1].kind != PIR_OPER_VAL ||
                        ipa->operands[1].u.val >= fn->values.len) {
                        continue;
                    }
                    eff_base     = ipa->operands[0];
                    base_off     = pa->operands[1];
                    has_base_off = true;
                    off_v        = ipa->operands[1].u.val;
                } else {
                    continue;
                }

                IvPtrCand cand;
                memset(&cand, 0, sizeof(cand));
                cand.pa_iid        = pa_iid;
                cand.pa_blk        = b;
                cand.inv_base      = eff_base;
                cand.base_off      = base_off;
                cand.has_base_off  = has_base_off;
                cand.scale_mul     = 1u;
                cand.stride_ext_op = PIR_OP_UNREACHABLE;
                cand.ptr_ty        = fn->values.data[pa->results[0]].type;
                cand.src_line      = pa->src_line;
                cand.loc_idx       = pa->loc_idx;

                bool matched = false;

                /* Rule 4a: mul(iv_or_sext, inv_stride) [+ inv_off] [<< k] */
                PirInstId def_id = fn->values.data[off_v].def_inst;
                if (def_id != PIR_INVALID_ID && def_id < fn->insts.len) {
                    const PirInst *def = &fn->insts.data[def_id];
                    if (pir_type_eq(def->ty, idx_ty) && !licm_has_trap_flag(def->flags)) {
                        /* Unwrap optional outer shl(..., k) with 1 <= k <= 3. */
                        const PirInst *core = def;
                        uint32_t sh_k = 0u;
                        bool sh_ok = true;
                        if (def->op == PIR_OP_SHL && def->operand_count == 2u) {
                            uint64_t sh = 0u;
                            if (def->operands[0].kind == PIR_OPER_VAL &&
                                def->operands[0].u.val < fn->values.len &&
                                pir_op_const_int(fn, def->operands[1], &sh) &&
                                sh >= 1u && sh <= 3u) {
                                PirInstId cid = fn->values.data[def->operands[0].u.val].def_inst;
                                if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                                    core = &fn->insts.data[cid];
                                    sh_k = (uint32_t)sh;
                                } else {
                                    sh_ok = false;
                                }
                            } else {
                                sh_ok = false;
                            }
                        }

                        if (sh_ok && pir_type_eq(core->ty, idx_ty) && !licm_has_trap_flag(core->flags)) {
                            PirOperand stride_op;
                            PirOperand inv_delta_op;
                            memset(&inv_delta_op, 0, sizeof(inv_delta_op));
                            uint32_t scale_mul = 1u, scale_sh = 0u;
                            int64_t iv_delta = 0;
                            bool init_zext = false;
                            bool has_inv_delta = false;
                            bool inv_delta_neg = false;
                            PirOpcode stride_ext_op = PIR_OP_UNREACHABLE;
                            if (licm_match_mul_iv(mod, fn, lp, h, b, latch_blk, latch_side,
                                                  core, iv, idx_ty, step_signed, is_narrow_i32,
                                                  narrow_has_s, narrow_has_u,
                                                  probe_init_const, probe_init_val,
                                                  &stride_op, &scale_mul, &scale_sh,
                                                  &iv_delta, &init_zext, &stride_ext_op,
                                                  &has_inv_delta, &inv_delta_op, &inv_delta_neg)) {
                                int64_t cbo = 0;
                                bool cbo_ok = true;
                                if (iv_delta != 0) {
                                    uint64_t sc_u = 0u;
                                    if (pir_op_const_int(fn, stride_op, &sc_u)) {
                                        uint32_t sbits = (stride_ext_op != PIR_OP_UNREACHABLE) ? 32u : idx_bits;
                                        int64_t sc_s = (stride_ext_op == PIR_OP_ZEXT)
                                                     ? (int64_t)(sc_u & UINT64_C(0xFFFFFFFF))
                                                     : pir_sext_bits(sc_u & pir_mask_bits(sbits), sbits);
                                        if (sc_s >= -2048 && sc_s <= 2048) {
                                            cbo = (iv_delta * sc_s) * (int64_t)(UINT64_C(1) << sh_k);
                                            if (cbo < -2048 || cbo > 2048) cbo_ok = false;
                                        } else {
                                            cbo_ok = false;
                                        }
                                    } else {
                                        cbo_ok = false;
                                    }
                                }
                                if (cbo_ok) {
                                    cand.is_rule_4a     = true;
                                    cand.inv_stride     = stride_op;
                                    cand.shift_k        = sh_k;
                                    cand.scale_mul      = scale_mul;
                                    cand.scale_sh       = scale_sh;
                                    cand.const_byte_off = cbo;
                                    cand.init_is_zext   = init_zext;
                                    cand.stride_ext_op  = stride_ext_op;
                                    cand.has_inv_off    = false;
                                    cand.has_inv_delta  = has_inv_delta;
                                    cand.inv_delta      = inv_delta_op;
                                    cand.inv_delta_neg  = inv_delta_neg;
                                    matched = true;
                                }
                            } else if ((core->op == PIR_OP_ADD || core->op == PIR_OP_SUB) &&
                                       core->operand_count == 2u) {
                                for (int side = 0; side < 2 && !matched; ++side) {
                                    if (core->op == PIR_OP_SUB && side == 1) break;
                                    PirOperand mop = core->operands[side];
                                    PirOperand iop = core->operands[1 - side];
                                    uint64_t iop_c = 0u;
                                    bool iop_is_const = pir_op_const_int(fn, iop, &iop_c);
                                    if (core->op == PIR_OP_SUB && !iop_is_const) continue;
                                    if (!iop_is_const &&
                                        (!op_is_invariant(fn, lp, iop) || iop.kind == PIR_OPER_UNDEF ||
                                         pir_op_is_tls_sym(mod, &iop) || !pir_type_eq(iop.type, idx_ty))) {
                                        continue;
                                    }
                                    if (mop.kind != PIR_OPER_VAL || mop.u.val >= fn->values.len) continue;
                                    PirInstId mid = fn->values.data[mop.u.val].def_inst;
                                    if (mid != PIR_INVALID_ID && mid < fn->insts.len &&
                                        licm_match_mul_iv(mod, fn, lp, h, b, latch_blk, latch_side,
                                                          &fn->insts.data[mid],
                                                          iv, idx_ty, step_signed, is_narrow_i32,
                                                          narrow_has_s, narrow_has_u,
                                                          probe_init_const, probe_init_val,
                                                          &stride_op, &scale_mul, &scale_sh,
                                                          &iv_delta, &init_zext, &stride_ext_op,
                                                          &has_inv_delta, &inv_delta_op, &inv_delta_neg)) {
                                        int64_t cbo = 0;
                                        bool cbo_ok = true;
                                        if (iv_delta != 0) {
                                            uint64_t sc_u = 0u;
                                            if (pir_op_const_int(fn, stride_op, &sc_u)) {
                                                uint32_t sbits = (stride_ext_op != PIR_OP_UNREACHABLE) ? 32u : idx_bits;
                                                int64_t sc_s = (stride_ext_op == PIR_OP_ZEXT)
                                                             ? (int64_t)(sc_u & UINT64_C(0xFFFFFFFF))
                                                             : pir_sext_bits(sc_u & pir_mask_bits(sbits), sbits);
                                                if (sc_s >= -2048 && sc_s <= 2048) {
                                                    cbo = (iv_delta * sc_s) * (int64_t)(UINT64_C(1) << sh_k);
                                                } else {
                                                    cbo_ok = false;
                                                }
                                            } else {
                                                cbo_ok = false;
                                            }
                                        }
                                        if (!cbo_ok) continue;
                                        bool folded_const_off = false;
                                        if (iop_is_const) {
                                            int64_t io_s = pir_sext_bits(iop_c & pir_mask_bits(idx_bits), idx_bits);
                                            if (core->op == PIR_OP_SUB) io_s = -io_s;
                                            if (io_s >= -2048 && io_s <= 2048) {
                                                int64_t tot = cbo + io_s * (int64_t)(UINT64_C(1) << sh_k);
                                                if (tot >= -2048 && tot <= 2048) {
                                                    cbo = tot;
                                                    folded_const_off = true;
                                                }
                                            }
                                        }
                                        if (core->op == PIR_OP_SUB && !folded_const_off) continue;
                                        if (cbo < -2048 || cbo > 2048) continue;
                                        cand.is_rule_4a     = true;
                                        cand.inv_stride     = stride_op;
                                        cand.inv_off        = iop;
                                        cand.has_inv_off    = !folded_const_off;
                                        cand.shift_k        = sh_k;
                                        cand.scale_mul      = scale_mul;
                                        cand.scale_sh       = scale_sh;
                                        cand.const_byte_off = cbo;
                                        cand.init_is_zext   = init_zext;
                                        cand.stride_ext_op  = stride_ext_op;
                                        cand.has_inv_delta  = has_inv_delta;
                                        cand.inv_delta      = inv_delta_op;
                                        cand.inv_delta_neg  = inv_delta_neg;
                                        matched = true;
                                    }
                                }
                                /* Unit-stride with loop-invariant index offset:
                                 * ptr_add(row_ptr, [shl(]add/sub(iv, inv_first)[, sh_k)]). */
                                if (!matched && core->results[0] != PIR_INVALID_ID &&
                                    licm_match_scaled_iv(mod, fn, lp, h, b, latch_blk, latch_side,
                                                         pir_op_val(core->results[0], idx_ty),
                                                         iv, idx_ty, step_signed, is_narrow_i32,
                                                         narrow_has_s, narrow_has_u,
                                                         probe_init_const, probe_init_val,
                                                         &scale_mul, &scale_sh, &iv_delta,
                                                         &init_zext, &has_inv_delta,
                                                         &inv_delta_op, &inv_delta_neg) &&
                                    has_inv_delta && iv_delta == 0) {
                                    cand.is_rule_4a     = true;
                                    cand.inv_stride     = pir_op_imm_i(1u, false, idx_ty);
                                    cand.shift_k        = sh_k;
                                    cand.scale_mul      = scale_mul;
                                    cand.scale_sh       = scale_sh;
                                    cand.const_byte_off = 0;
                                    cand.init_is_zext   = init_zext;
                                    cand.stride_ext_op  = PIR_OP_UNREACHABLE;
                                    cand.has_inv_off    = false;
                                    cand.has_inv_delta  = true;
                                    cand.inv_delta      = inv_delta_op;
                                    cand.inv_delta_neg  = inv_delta_neg;
                                    matched = true;
                                }
                            }
                            /* Generalized nested-affine & reverse-index matcher (depth <= 4):
                             * handles multi-dimensional array indexing like mul(add(mul(sub(iv,1),s1),j),s2)+i,
                             * reverse-index sub(inv, affine(iv)), and invariant shifts shl(affine(iv), inv_k).
                             * Peel an optional small trailing constant offset into const_byte_off so sibling
                             * accesses (e.g. A[n-i] and A[n-i-1]) share a single pointer IV register. */
                            if (!matched && core->results[0] != PIR_INVALID_ID) {
                                LicmAffineExpr aff;
                                int64_t aff_cbo = 0;
                                bool aff_ok = false;

                                if ((core->op == PIR_OP_ADD || core->op == PIR_OP_SUB) &&
                                    core->operand_count == 2u) {
                                    for (int side = 0; side < 2 && !aff_ok; ++side) {
                                        if (core->op == PIR_OP_SUB && side == 1) break;
                                        uint64_t tc = 0u;
                                        if (pir_op_const_int(fn, core->operands[1 - side], &tc)) {
                                            int64_t tcs = pir_sext_bits(tc & pir_mask_bits(idx_bits), idx_bits);
                                            if (core->op == PIR_OP_SUB) tcs = -tcs;
                                            if (tcs >= -2048 && tcs <= 2048) {
                                                int64_t cbo_try = tcs * (int64_t)(UINT64_C(1) << sh_k);
                                                if (cbo_try >= -2048 && cbo_try <= 2048 &&
                                                    licm_match_affine_idx(mod, fn, lp, h, b, latch_blk,
                                                                          latch_side, core->operands[side],
                                                                          iv, idx_ty, idx_bits, step_signed,
                                                                          is_narrow_i32, narrow_has_s,
                                                                          narrow_has_u, probe_init_const,
                                                                          probe_init_val, 0u, &aff)) {
                                                    aff_cbo = cbo_try;
                                                    aff_ok  = true;
                                                }
                                            }
                                        }
                                    }
                                } else if (is_narrow_i32 &&
                                           (core->op == PIR_OP_SEXT || core->op == PIR_OP_ZEXT) &&
                                           core->operand_count == 1u &&
                                           core->operands[0].kind == PIR_OPER_VAL &&
                                           core->operands[0].u.val < fn->values.len) {
                                    bool iz_try = (core->op == PIR_OP_ZEXT);
                                    if (iz_try ? narrow_has_u : narrow_has_s) {
                                        PirInstId inner_id = fn->values.data[core->operands[0].u.val].def_inst;
                                        if (inner_id != PIR_INVALID_ID && inner_id < fn->insts.len) {
                                            const PirInst *in32 = &fn->insts.data[inner_id];
                                            uint32_t rfl = iz_try ? PIR_FLAG_UNSAFE_U : PIR_FLAG_UNSAFE_S;
                                            if ((in32->op == PIR_OP_ADD || in32->op == PIR_OP_SUB) &&
                                                in32->operand_count == 2u &&
                                                pir_scalar_int_bits(in32->ty) == 32u &&
                                                (in32->flags & rfl) != 0u &&
                                                !licm_has_trap_flag(in32->flags)) {
                                                for (int side = 0; side < 2 && !aff_ok; ++side) {
                                                    if (in32->op == PIR_OP_SUB && side == 1) break;
                                                    uint64_t tc = 0u;
                                                    if (pir_op_const_int(fn, in32->operands[1 - side], &tc)) {
                                                        int64_t tcs = iz_try
                                                                    ? (int64_t)(tc & UINT64_C(0xFFFFFFFF))
                                                                    : pir_sext_bits(tc, 32u);
                                                        if (in32->op == PIR_OP_SUB) tcs = -tcs;
                                                        if (tcs >= -2048 && tcs <= 2048) {
                                                            int64_t cbo_try = tcs * (int64_t)(UINT64_C(1) << sh_k);
                                                            if (cbo_try >= -2048 && cbo_try <= 2048 &&
                                                                licm_match_affine_i32(mod, fn, lp, h, b, latch_blk,
                                                                                      latch_side,
                                                                                      in32->operands[side],
                                                                                      iv, step_signed,
                                                                                      probe_init_const,
                                                                                      probe_init_val, iz_try,
                                                                                      0u, &aff)) {
                                                                aff_cbo = cbo_try;
                                                                aff_ok  = true;
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }

                                if (!aff_ok) {
                                    aff_cbo = 0;
                                    aff_ok = licm_match_affine_idx(mod, fn, lp, h, b, latch_blk,
                                                                   latch_side,
                                                                   pir_op_val(core->results[0], idx_ty),
                                                                   iv, idx_ty, idx_bits, step_signed,
                                                                   is_narrow_i32, narrow_has_s,
                                                                   narrow_has_u, probe_init_const,
                                                                   probe_init_val, 0u, &aff);
                                }
                                if (aff_ok && sh_k > 0u) {
                                    LicmAffStep sh_st;
                                    memset(&sh_st, 0, sizeof(sh_st));
                                    sh_st.kind   = LICM_AFF_SHL_CONST;
                                    sh_st.ext_op = PIR_OP_UNREACHABLE;
                                    sh_st.sh     = sh_k;
                                    if (!licm_aff_push_step(&aff, sh_st)) aff_ok = false;
                                }
                                bool aff_profitable = aff_ok &&
                                    (aff.has_mul ||
                                     (!defer_for_vec && (aff.has_rev || aff.has_nonconst_offset)));
                                if (aff_profitable &&
                                    licm_affine_step_valid(fn, &aff, step_const, idx_bits)) {
                                    cand.is_rule_4a     = true;
                                    cand.is_affine_expr = true;
                                    cand.affine         = aff;
                                    cand.const_byte_off = aff_cbo;
                                    cand.init_is_zext   = aff.init_is_zext;
                                    cand.stride_ext_op  = PIR_OP_UNREACHABLE;
                                    matched = true;
                                }
                            }
                        }
                    }
                }

                /* Rule 4b (targets preferring pointer IV SR: Thumb-2, late ARM64 post-index,
                 * & arches without native scaled-indexed loads/stores, call-free loop):
                 * ptr_add(inv_base, shl(iv_or_ext, 1..3)) or ptr_add(inv_base, iv_or_ext) used by
                 * load/store, plus header byte-stride ptr_add(inv_base, iv) in outer loops on
                 * Thumb-2 (and any duplicate ptr_add(inv_base, iv) reusing that IV). */
                bool arm64_strict_4b = (target->arch == PIR_ARCH_ARM64);
                bool allow_narrow_4b = (is_narrow_i32 && allow_narrow_i32 && arm64_strict_4b);
                bool matches_existing_4b = false;
                if (!matched && !is_narrow_i32 && !has_base_off && off_v == iv) {
                    for (uint32_t gi = 0u; gi < groups.len; ++gi) {
                        const IvPtrGroup *gr = &groups.data[gi];
                        if (!gr->is_rule_4a && gr->shift_k == 0u &&
                            !gr->has_base_off && !gr->has_inv_off &&
                            pir_type_eq(gr->ptr_ty, cand.ptr_ty) &&
                            pir_operand_eq_exact(gr->inv_base, cand.inv_base)) {
                            matches_existing_4b = true;
                            break;
                        }
                    }
                }
                bool allow_hdr_byte = (prefer_byte_sr && !arm64_strict_4b && !has_call &&
                                       b == h && off_v == iv);
                if (!matched && (!is_narrow_i32 || allow_narrow_4b) && !has_base_off &&
                    prefer_ptr_sr &&
                    (is_innermost || allow_hdr_byte || matches_existing_4b) && !has_call &&
                    (matches_existing_4b ||
                     licm_check_rule_4b_mem_use(fn, lp, latch_blk, pa->results[0],
                                                no_scaled_idx, allow_hdr_byte,
                                                arm64_strict_4b))) {
                    if (!is_narrow_i32 && off_v == iv) {
                        cand.is_rule_4a = false;
                        cand.shift_k    = 0u;
                        matched = true;
                    } else if (def_id != PIR_INVALID_ID && def_id < fn->insts.len) {
                        const PirInst *def = &fn->insts.data[def_id];
                        uint64_t sh = 0u;
                        if (!is_narrow_i32 && def->op == PIR_OP_SHL && def->operand_count == 2u &&
                            pir_type_eq(def->ty, iv_ty) && !licm_has_trap_flag(def->flags) &&
                            def->operands[0].kind == PIR_OPER_VAL && def->operands[0].u.val == iv &&
                            pir_op_const_int(fn, def->operands[1], &sh) && sh >= 1u && sh <= 3u) {
                            cand.is_rule_4a = false;
                            cand.shift_k    = (uint32_t)sh;
                            matched = true;
                        } else if (allow_narrow_4b &&
                                   ((def->op == PIR_OP_SEXT && narrow_has_s) ||
                                    (def->op == PIR_OP_ZEXT && narrow_has_u)) &&
                                   def->operand_count == 1u && pir_type_eq(def->ty, idx_ty) &&
                                   def->operands[0].kind == PIR_OPER_VAL &&
                                   def->operands[0].u.val == iv) {
                            cand.is_rule_4a   = false;
                            cand.shift_k      = 0u;
                            cand.init_is_zext = (def->op == PIR_OP_ZEXT);
                            matched = true;
                        } else if (allow_narrow_4b && def->op == PIR_OP_SHL &&
                                   def->operand_count == 2u && pir_type_eq(def->ty, idx_ty) &&
                                   !licm_has_trap_flag(def->flags) &&
                                   def->operands[0].kind == PIR_OPER_VAL &&
                                   def->operands[0].u.val < fn->values.len &&
                                   pir_op_const_int(fn, def->operands[1], &sh) &&
                                   sh >= 1u && sh <= 3u) {
                            PirInstId edid = fn->values.data[def->operands[0].u.val].def_inst;
                            if (edid != PIR_INVALID_ID && edid < fn->insts.len) {
                                const PirInst *edef = &fn->insts.data[edid];
                                if (((edef->op == PIR_OP_SEXT && narrow_has_s) ||
                                     (edef->op == PIR_OP_ZEXT && narrow_has_u)) &&
                                    edef->operand_count == 1u && pir_type_eq(edef->ty, idx_ty) &&
                                    edef->operands[0].kind == PIR_OPER_VAL &&
                                    edef->operands[0].u.val == iv) {
                                    cand.is_rule_4a   = false;
                                    cand.shift_k      = (uint32_t)sh;
                                    cand.init_is_zext = (edef->op == PIR_OP_ZEXT);
                                    matched = true;
                                }
                            }
                        }
                    }
                }

                if (!matched) continue;

                /* Deduplicate into groups by (base, base_off, kind, affine/stride, scale, off, inv_delta, shift_k, ptr_ty). */
                uint32_t gid = PIR_INVALID_ID;
                for (uint32_t gi = 0u; gi < groups.len; ++gi) {
                    const IvPtrGroup *gr = &groups.data[gi];
                    if (gr->is_rule_4a != cand.is_rule_4a ||
                        gr->is_affine_expr != cand.is_affine_expr ||
                        gr->has_base_off != cand.has_base_off ||
                        !pir_type_eq(gr->ptr_ty, cand.ptr_ty) ||
                        !pir_operand_eq_exact(gr->inv_base, cand.inv_base) ||
                        (gr->has_base_off && !pir_operand_eq_exact(gr->base_off, cand.base_off))) {
                        continue;
                    }
                    if (gr->is_affine_expr) {
                        if (licm_affine_expr_eq(&gr->affine, &cand.affine)) {
                            gid = gi;
                            break;
                        }
                    } else if (gr->shift_k == cand.shift_k &&
                               gr->scale_mul == cand.scale_mul &&
                               gr->scale_sh == cand.scale_sh &&
                               gr->init_is_zext == cand.init_is_zext &&
                               gr->stride_ext_op == cand.stride_ext_op &&
                               gr->has_inv_off == cand.has_inv_off &&
                               gr->has_inv_delta == cand.has_inv_delta &&
                               (!gr->has_inv_delta ||
                                (gr->inv_delta_neg == cand.inv_delta_neg &&
                                 pir_operand_eq_exact(gr->inv_delta, cand.inv_delta))) &&
                               (!gr->is_rule_4a || pir_operand_eq_exact(gr->inv_stride, cand.inv_stride)) &&
                               (!gr->has_inv_off || pir_operand_eq_exact(gr->inv_off, cand.inv_off))) {
                        gid = gi;
                        break;
                    }
                }
                if (gid == PIR_INVALID_ID) {
                    IvPtrGroup gr;
                    memset(&gr, 0, sizeof(gr));
                    gr.inv_base       = cand.inv_base;
                    gr.base_off       = cand.base_off;
                    gr.inv_stride     = cand.inv_stride;
                    gr.inv_off        = cand.inv_off;
                    gr.inv_delta      = cand.inv_delta;
                    gr.shift_k        = cand.shift_k;
                    gr.scale_mul      = cand.is_rule_4a ? cand.scale_mul : 1u;
                    gr.scale_sh       = cand.is_rule_4a ? cand.scale_sh : 0u;
                    gr.init_is_zext   = cand.init_is_zext;
                    gr.stride_ext_op  = cand.is_rule_4a ? cand.stride_ext_op : PIR_OP_UNREACHABLE;
                    gr.is_rule_4a     = cand.is_rule_4a;
                    gr.is_affine_expr = cand.is_affine_expr;
                    gr.affine         = cand.affine;
                    gr.has_base_off   = cand.has_base_off;
                    gr.has_inv_off    = cand.has_inv_off;
                    gr.has_inv_delta  = cand.has_inv_delta;
                    gr.inv_delta_neg  = cand.inv_delta_neg;
                    gr.ptr_ty         = cand.ptr_ty;
                    gr.src_line       = cand.src_line;
                    gr.loc_idx        = cand.loc_idx;
                    gr.enabled        = true;
                    gid = groups.len;
                    PIR_VEC_PUSH(&groups, gr);
                    if (gr.is_rule_4a) n_4a_groups++;
                    else               n_4b_groups++;
                }
                cand.group_id = gid;
                PIR_VEC_PUSH(&cands, cand);
            }
        }

        /* Enforce Rule 4a/4b group caps (4 supports 4-array FFT butterflies; ARM64 post-index
         * Rule 4b caps at 3 pointers and requires forward IV to have no other arithmetic uses)
         * and loop_rotate 8-param budget. */
        bool arm64_strict_4b = (target->arch == PIR_ARCH_ARM64);
        uint32_t max_4b_total = arm64_strict_4b ? 3u : 4u;
        bool allow_4b = (n_4b_groups > 0u && n_4a_groups + n_4b_groups <= max_4b_total);
        if (allow_4b && arm64_strict_4b && n_4a_groups == 0u) {
            if (!is_innermost ||
                !licm_arm64_iv_only_cands_and_latch(fn, lp, iv, iv_next_val,
                                                    latch_blk, latch_op, out_edges,
                                                    cands.data, cands.len, groups.data,
                                                    val_uses, val_uses_len)) {
                allow_4b = false;
            }
        } else if (allow_4b && arm64_strict_4b && n_4a_groups > 0u) {
            /* Mixed 4a+4b on ARM64: keep 4a only so scaled indexed mem isn't degraded. */
            allow_4b = false;
        }
        uint32_t enabled_4a = 0u;
        uint32_t enabled_total = 0u;
        uint32_t cur_nparams = fn->blocks.data[h].params.len;
        for (uint32_t gi = 0u; gi < groups.len; ++gi) {
            bool keep = false;
            if (groups.data[gi].is_rule_4a) {
                if (enabled_4a < 4u) {
                    keep = true;
                    enabled_4a++;
                }
            } else if (allow_4b) {
                keep = true;
            }
            if (keep && is_top_tested && cur_nparams + enabled_total + 1u > 8u) {
                keep = false;
            }
            groups.data[gi].enabled = keep;
            if (keep) enabled_total++;
        }

        if (enabled_total > 0u) {
            /* Need a dedicated single-successor JMP preheader to emit p_init / p_step. */
            if (out_edges != 1u || out_op != PIR_OP_JMP) {
                uint32_t prev_nblks = fn->blocks.len;
                PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
                PIR_VEC_FREE(&groups);
                PIR_VEC_FREE(&cands);
                free(val_uses);
                if (pre != PIR_INVALID_ID && fn->blocks.len != prev_nblks) {
                    *rebuilt_needed = true;
                    return true;
                }
                return any_changed;
            }

            PirBlockId pre = out_blk;
            PirInstId pre_term_id = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
            PirOperand orig_init_op = fn->insts.data[pre_term_id].targets[0].args[pidx];
            if (orig_init_op.kind == PIR_OPER_UNDEF) {
                PIR_VEC_FREE(&groups);
                PIR_VEC_FREE(&cands);
                continue;
            }
            PirOperand resolved_init = licm_resolve_preheader_init(fn, cfg, pre, orig_init_op);
            uint64_t init_const = 0u;
            bool init_is_const = pir_op_const_int(fn, resolved_init, &init_const);
            init_const &= iv_mask;
            bool init_is_zero = (init_is_const && init_const == 0u);

            for (uint32_t gi = 0u; gi < groups.len; ++gi) {
                if (!groups.data[gi].enabled) continue;
                const IvPtrGroup gr = groups.data[gi];

                /* 1. Compute eff_stride (extending 32-bit stride if needed) and p_init in preheader. */
                PirOperand eff_stride = gr.inv_stride;
                if (gr.is_rule_4a &&
                    (gr.stride_ext_op == PIR_OP_SEXT || gr.stride_ext_op == PIR_OP_ZEXT)) {
                    uint64_t sc_imm = 0u;
                    if (pir_op_const_int(fn, eff_stride, &sc_imm)) {
                        uint64_t ex = (gr.stride_ext_op == PIR_OP_ZEXT)
                                    ? (sc_imm & UINT64_C(0xFFFFFFFF))
                                    : (uint64_t)pir_sext_bits(sc_imm, 32u);
                        eff_stride = pir_op_imm_i(ex, false, idx_ty);
                    } else {
                        PirValueId sx_s = pir_fn_new_val(mod, fn, "ivsx", idx_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst sxs = pir_make_inst(gr.stride_ext_op, idx_ty, gr.src_line, gr.loc_idx);
                        sxs.operand_count = 1u;
                        sxs.operands      = pir_alloc_ops(mod, 1u);
                        sxs.operands[0]   = eff_stride;
                        sxs.results[0]    = sx_s;
                        licm_insert_before_term(fn, pre, sxs);
                        eff_stride = pir_op_val(sx_s, idx_ty);
                    }
                }
                PirOperand p_init_op = gr.inv_base;
                if (p_init_op.kind == PIR_OPER_SYM) {
                    PirValueId av = pir_fn_new_val(mod, fn, "ivba", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ai = pir_make_inst(PIR_OP_ADDR, gr.ptr_ty, gr.src_line, gr.loc_idx);
                    ai.operand_count = 1u;
                    ai.operands      = pir_alloc_ops(mod, 1u);
                    ai.operands[0]   = p_init_op;
                    ai.results[0]    = av;
                    licm_insert_before_term(fn, pre, ai);
                    p_init_op = pir_op_val(av, gr.ptr_ty);
                }
                if (gr.has_base_off) {
                    PirValueId pb_v = pir_fn_new_val(mod, fn, "ivpb", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst pb = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                    pb.operand_count = 2u;
                    pb.operands      = pir_alloc_ops(mod, 2u);
                    pb.operands[0]   = p_init_op;
                    pb.operands[1]   = gr.base_off;
                    pb.results[0]    = pb_v;
                    licm_insert_before_term(fn, pre, pb);
                    p_init_op = pir_op_val(pb_v, gr.ptr_ty);
                }
                if (gr.is_affine_expr) {
                    bool init_off_zero = false;
                    PirOperand byte_op = licm_emit_affine_init(mod, fn, pre, &gr.affine,
                                                               orig_init_op, init_is_const,
                                                               init_const, is_narrow_i32,
                                                               idx_ty, idx_bits,
                                                               gr.src_line, gr.loc_idx,
                                                               &init_off_zero);
                    if (!init_off_zero) {
                        PirValueId pi_v = pir_fn_new_val(mod, fn, "ivp0", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst pi = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                        pi.operand_count = 2u;
                        pi.operands      = pir_alloc_ops(mod, 2u);
                        pi.operands[0]   = p_init_op;
                        pi.operands[1]   = byte_op;
                        pi.results[0]    = pi_v;
                        licm_insert_before_term(fn, pre, pi);
                        p_init_op = pir_op_val(pi_v, gr.ptr_ty);
                    }
                } else if (gr.is_rule_4a) {
                    uint64_t eff_sc_imm = 0u;
                    bool eff_stride_const = pir_op_const_int(fn, eff_stride, &eff_sc_imm);
                    uint64_t inv_d_imm = 0u;
                    bool inv_d_const = gr.has_inv_delta &&
                                       pir_op_const_int(fn, gr.inv_delta, &inv_d_imm);
                    if (!init_is_zero || gr.has_inv_off || gr.has_inv_delta) {
                        if (init_is_const && eff_stride_const && !gr.has_inv_off &&
                            (!gr.has_inv_delta || inv_d_const)) {
                            uint64_t idx0 = init_const;
                            if (is_narrow_i32) {
                                idx0 = gr.init_is_zext
                                     ? (init_const & UINT64_C(0xFFFFFFFF))
                                     : (uint64_t)pir_sext_bits(init_const, 32u);
                            }
                            if (gr.has_inv_delta) {
                                uint64_t d0 = inv_d_imm & pir_mask_bits(idx_bits);
                                idx0 = gr.inv_delta_neg ? (idx0 - d0) : (idx0 + d0);
                                idx0 &= pir_mask_bits(idx_bits);
                            }
                            uint64_t sm_u = (gr.scale_mul > 0u) ? (uint64_t)gr.scale_mul : 1u;
                            uint64_t bo = (((idx0 * sm_u) << gr.scale_sh) * eff_sc_imm) << gr.shift_k;
                            bo &= pir_mask_bits(idx_bits);
                            if (bo != 0u) {
                                PirValueId pi_v = pir_fn_new_val(mod, fn, "ivp0", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                                PirInst pi = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                                pi.operand_count = 2u;
                                pi.operands      = pir_alloc_ops(mod, 2u);
                                pi.operands[0]   = p_init_op;
                                pi.operands[1]   = pir_op_imm_i(bo, false, idx_ty);
                                pi.results[0]    = pi_v;
                                licm_insert_before_term(fn, pre, pi);
                                p_init_op = pir_op_val(pi_v, gr.ptr_ty);
                            }
                        } else {
                            PirOperand elem_op;
                            if (init_is_zero && !gr.has_inv_delta) {
                                elem_op = gr.inv_off;
                            } else {
                                PirOperand init_idx_op = orig_init_op;
                                if (init_is_zero) {
                                    init_idx_op = pir_op_imm_i(0u, false, idx_ty);
                                } else if (is_narrow_i32) {
                                    if (init_is_const) {
                                        uint64_t ex_imm = gr.init_is_zext
                                                        ? (init_const & UINT64_C(0xFFFFFFFF))
                                                        : (uint64_t)pir_sext_bits(init_const, 32u);
                                        init_idx_op = pir_op_imm_i(ex_imm, false, idx_ty);
                                    } else {
                                        PirOpcode eop = gr.init_is_zext ? PIR_OP_ZEXT : PIR_OP_SEXT;
                                        PirValueId sx_v = pir_fn_new_val(mod, fn, "ivx", idx_ty, pre, PIR_INVALID_ID, 0u);
                                        PirInst sx = pir_make_inst(eop, idx_ty, gr.src_line, gr.loc_idx);
                                        sx.operand_count = 1u;
                                        sx.operands      = pir_alloc_ops(mod, 1u);
                                        sx.operands[0]   = orig_init_op;
                                        sx.results[0]    = sx_v;
                                        licm_insert_before_term(fn, pre, sx);
                                        init_idx_op = pir_op_val(sx_v, idx_ty);
                                    }
                                } else if (init_idx_op.kind == PIR_OPER_IMM_INT) {
                                    init_idx_op.type = idx_ty;
                                }
                                if (gr.has_inv_delta) {
                                    if (init_is_const && inv_d_const) {
                                        uint64_t idx0 = init_const;
                                        if (is_narrow_i32) {
                                            idx0 = gr.init_is_zext
                                                 ? (init_const & UINT64_C(0xFFFFFFFF))
                                                 : (uint64_t)pir_sext_bits(init_const, 32u);
                                        }
                                        uint64_t d0 = inv_d_imm & pir_mask_bits(idx_bits);
                                        idx0 = (gr.inv_delta_neg ? (idx0 - d0) : (idx0 + d0)) &
                                               pir_mask_bits(idx_bits);
                                        init_idx_op = pir_op_imm_i(idx0, false, idx_ty);
                                    } else if (init_is_zero && !gr.inv_delta_neg) {
                                        init_idx_op = gr.inv_delta;
                                    } else {
                                        PirValueId id_v = pir_fn_new_val(mod, fn, "ivid", idx_ty, pre, PIR_INVALID_ID, 0u);
                                        PirInst idi = pir_make_inst(gr.inv_delta_neg ? PIR_OP_SUB : PIR_OP_ADD,
                                                                    idx_ty, gr.src_line, gr.loc_idx);
                                        idi.operand_count = 2u;
                                        idi.operands      = pir_alloc_ops(mod, 2u);
                                        idi.operands[0]   = init_idx_op;
                                        idi.operands[1]   = gr.inv_delta;
                                        idi.results[0]    = id_v;
                                        licm_insert_before_term(fn, pre, idi);
                                        init_idx_op = pir_op_val(id_v, idx_ty);
                                    }
                                }
                                if (gr.scale_mul > 1u) {
                                    PirValueId sm0 = pir_fn_new_val(mod, fn, "ivim", idx_ty, pre, PIR_INVALID_ID, 0u);
                                    PirInst mi0 = pir_make_inst(PIR_OP_MUL, idx_ty, gr.src_line, gr.loc_idx);
                                    mi0.operand_count = 2u;
                                    mi0.operands      = pir_alloc_ops(mod, 2u);
                                    mi0.operands[0]   = init_idx_op;
                                    mi0.operands[1]   = pir_op_imm_i((uint64_t)gr.scale_mul, false, idx_ty);
                                    mi0.results[0]    = sm0;
                                    licm_insert_before_term(fn, pre, mi0);
                                    init_idx_op = pir_op_val(sm0, idx_ty);
                                }
                                if (gr.scale_sh > 0u) {
                                    PirValueId ss0 = pir_fn_new_val(mod, fn, "ivis", idx_ty, pre, PIR_INVALID_ID, 0u);
                                    PirInst si0 = pir_make_inst(PIR_OP_SHL, idx_ty, gr.src_line, gr.loc_idx);
                                    si0.operand_count = 2u;
                                    si0.operands      = pir_alloc_ops(mod, 2u);
                                    si0.operands[0]   = init_idx_op;
                                    si0.operands[1]   = pir_op_imm_i((uint64_t)gr.scale_sh, false, idx_ty);
                                    si0.results[0]    = ss0;
                                    licm_insert_before_term(fn, pre, si0);
                                    init_idx_op = pir_op_val(ss0, idx_ty);
                                }
                                if (eff_stride_const && (eff_sc_imm & pir_mask_bits(idx_bits)) == 1u) {
                                    elem_op = init_idx_op;
                                } else {
                                    PirValueId m_v = pir_fn_new_val(mod, fn, "ivm", idx_ty, pre, PIR_INVALID_ID, 0u);
                                    PirInst ml = pir_make_inst(PIR_OP_MUL, idx_ty, gr.src_line, gr.loc_idx);
                                    ml.operand_count = 2u;
                                    ml.operands      = pir_alloc_ops(mod, 2u);
                                    ml.operands[0]   = init_idx_op;
                                    ml.operands[1]   = eff_stride;
                                    ml.results[0]    = m_v;
                                    licm_insert_before_term(fn, pre, ml);
                                    elem_op = pir_op_val(m_v, idx_ty);
                                }
                                if (gr.has_inv_off) {
                                    PirValueId a_v = pir_fn_new_val(mod, fn, "iva", idx_ty, pre, PIR_INVALID_ID, 0u);
                                    PirInst ad = pir_make_inst(PIR_OP_ADD, idx_ty, gr.src_line, gr.loc_idx);
                                    ad.operand_count = 2u;
                                    ad.operands      = pir_alloc_ops(mod, 2u);
                                    ad.operands[0]   = elem_op;
                                    ad.operands[1]   = gr.inv_off;
                                    ad.results[0]    = a_v;
                                    licm_insert_before_term(fn, pre, ad);
                                    elem_op = pir_op_val(a_v, idx_ty);
                                }
                            }
                            PirOperand byte_op = elem_op;
                            if (gr.shift_k > 0u) {
                                PirValueId s_v = pir_fn_new_val(mod, fn, "ivs", idx_ty, pre, PIR_INVALID_ID, 0u);
                                PirInst sh = pir_make_inst(PIR_OP_SHL, idx_ty, gr.src_line, gr.loc_idx);
                                sh.operand_count = 2u;
                                sh.operands      = pir_alloc_ops(mod, 2u);
                                sh.operands[0]   = elem_op;
                                sh.operands[1]   = pir_op_imm_i(gr.shift_k, false, idx_ty);
                                sh.results[0]    = s_v;
                                licm_insert_before_term(fn, pre, sh);
                                byte_op = pir_op_val(s_v, idx_ty);
                            }
                            PirValueId pi_v = pir_fn_new_val(mod, fn, "ivp0", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst pi = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                            pi.operand_count = 2u;
                            pi.operands      = pir_alloc_ops(mod, 2u);
                            pi.operands[0]   = p_init_op;
                            pi.operands[1]   = byte_op;
                            pi.results[0]    = pi_v;
                            licm_insert_before_term(fn, pre, pi);
                            p_init_op = pir_op_val(pi_v, gr.ptr_ty);
                        }
                    }
                } else {
                    if (!init_is_zero) {
                        PirOperand byte_op = orig_init_op;
                        if (init_is_const) {
                            uint64_t idx0 = init_const;
                            if (is_narrow_i32) {
                                idx0 = gr.init_is_zext
                                     ? (init_const & UINT64_C(0xFFFFFFFF))
                                     : (uint64_t)pir_sext_bits(init_const, 32u);
                            }
                            uint64_t bo = (idx0 << gr.shift_k) & pir_mask_bits(idx_bits);
                            byte_op = pir_op_imm_i(bo, false, idx_ty);
                        } else {
                            if (is_narrow_i32) {
                                PirOpcode eop = gr.init_is_zext ? PIR_OP_ZEXT : PIR_OP_SEXT;
                                PirValueId sx_v = pir_fn_new_val(mod, fn, "ivx", idx_ty, pre, PIR_INVALID_ID, 0u);
                                PirInst sx = pir_make_inst(eop, idx_ty, gr.src_line, gr.loc_idx);
                                sx.operand_count = 1u;
                                sx.operands      = pir_alloc_ops(mod, 1u);
                                sx.operands[0]   = orig_init_op;
                                sx.results[0]    = sx_v;
                                licm_insert_before_term(fn, pre, sx);
                                byte_op = pir_op_val(sx_v, idx_ty);
                            }
                            if (gr.shift_k > 0u) {
                                PirValueId s_v = pir_fn_new_val(mod, fn, "ivs", idx_ty, pre, PIR_INVALID_ID, 0u);
                                PirInst sh = pir_make_inst(PIR_OP_SHL, idx_ty, gr.src_line, gr.loc_idx);
                                sh.operand_count = 2u;
                                sh.operands      = pir_alloc_ops(mod, 2u);
                                sh.operands[0]   = byte_op;
                                sh.operands[1]   = pir_op_imm_i(gr.shift_k, false, idx_ty);
                                sh.results[0]    = s_v;
                                licm_insert_before_term(fn, pre, sh);
                                byte_op = pir_op_val(s_v, idx_ty);
                            }
                        }
                        PirValueId pi_v = pir_fn_new_val(mod, fn, "ivp0", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst pi = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                        pi.operand_count = 2u;
                        pi.operands      = pir_alloc_ops(mod, 2u);
                        pi.operands[0]   = p_init_op;
                        pi.operands[1]   = byte_op;
                        pi.results[0]    = pi_v;
                        licm_insert_before_term(fn, pre, pi);
                        p_init_op = pir_op_val(pi_v, gr.ptr_ty);
                    }
                }

                /* 2. Compute p_step (fold constant strides directly into an immediate!). */
                PirOperand p_step_op;
                if (gr.is_affine_expr) {
                    p_step_op = licm_emit_affine_step(mod, fn, pre, &gr.affine, step_const,
                                                      step_is_neg, idx_ty, idx_bits,
                                                      gr.src_line, gr.loc_idx);
                } else if (gr.is_rule_4a) {
                    uint64_t eff_sc_imm = 0u;
                    uint64_t eff_mult = step_const * (uint64_t)(gr.scale_mul > 0u ? gr.scale_mul : 1u);
                    uint32_t total_sh = gr.shift_k + gr.scale_sh;
                    if (pir_op_const_int(fn, eff_stride, &eff_sc_imm)) {
                        uint64_t sb = ((eff_sc_imm * eff_mult) << total_sh);
                        if (step_is_neg) sb = (UINT64_C(0) - sb);
                        sb &= pir_mask_bits(idx_bits);
                        int64_t sbs = pir_sext_bits(sb, idx_bits);
                        p_step_op = (sbs < 0 && sbs != INT64_MIN)
                                  ? pir_op_imm_i((uint64_t)(-sbs), true, idx_ty)
                                  : pir_op_imm_i(sb, false, idx_ty);
                    } else {
                        PirOperand cur_s = eff_stride;
                        while (eff_mult > 1u && (eff_mult & 1u) == 0u) {
                            eff_mult >>= 1u;
                            total_sh++;
                        }
                        if (eff_mult > 1u) {
                            PirValueId sm_v = pir_fn_new_val(mod, fn, "ivsm", idx_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst sm = pir_make_inst(PIR_OP_MUL, idx_ty, gr.src_line, gr.loc_idx);
                            sm.operand_count = 2u;
                            sm.operands      = pir_alloc_ops(mod, 2u);
                            sm.operands[0]   = cur_s;
                            sm.operands[1]   = pir_op_imm_i(eff_mult, false, idx_ty);
                            sm.results[0]    = sm_v;
                            licm_insert_before_term(fn, pre, sm);
                            cur_s = pir_op_val(sm_v, idx_ty);
                        }
                        if (total_sh > 0u && total_sh < idx_bits) {
                            PirValueId ss_v = pir_fn_new_val(mod, fn, "ivst", idx_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst ss = pir_make_inst(PIR_OP_SHL, idx_ty, gr.src_line, gr.loc_idx);
                            ss.operand_count = 2u;
                            ss.operands      = pir_alloc_ops(mod, 2u);
                            ss.operands[0]   = cur_s;
                            ss.operands[1]   = pir_op_imm_i(total_sh, false, idx_ty);
                            ss.results[0]    = ss_v;
                            licm_insert_before_term(fn, pre, ss);
                            cur_s = pir_op_val(ss_v, idx_ty);
                        }
                        if (step_is_neg) {
                            PirValueId ng_v = pir_fn_new_val(mod, fn, "ivsn", idx_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst ng = pir_make_inst(PIR_OP_SUB, idx_ty, gr.src_line, gr.loc_idx);
                            ng.operand_count = 2u;
                            ng.operands      = pir_alloc_ops(mod, 2u);
                            ng.operands[0]   = pir_op_imm_i(0u, false, idx_ty);
                            ng.operands[1]   = cur_s;
                            ng.results[0]    = ng_v;
                            licm_insert_before_term(fn, pre, ng);
                            cur_s = pir_op_val(ng_v, idx_ty);
                        }
                        p_step_op = cur_s;
                    }
                } else {
                    uint64_t step_bytes = (step_const << gr.shift_k);
                    if (step_is_neg) step_bytes = (UINT64_C(0) - step_bytes);
                    step_bytes &= pir_mask_bits(idx_bits);
                    int64_t sbs = pir_sext_bits(step_bytes, idx_bits);
                    p_step_op = (sbs < 0 && sbs != INT64_MIN)
                              ? pir_op_imm_i((uint64_t)(-sbs), true, idx_ty)
                              : pir_op_imm_i(step_bytes, false, idx_ty);
                }

                /* 3. Add pointer block parameter p to header h. */
                uint32_t new_pidx = fn->blocks.data[h].params.len;
                PirValueId p_val = pir_fn_new_val(mod, fn, "ivp", gr.ptr_ty, h, PIR_INVALID_ID, new_pidx);
                PIR_VEC_PUSH(&fn->blocks.data[h].params, p_val);

                /* 4. Emit p_next = ptr_add(p, p_step) right before latch terminator. */
                PirValueId pn_val = pir_fn_new_val(mod, fn, "ivpn", gr.ptr_ty, latch_blk, PIR_INVALID_ID, 0u);
                PirInst pn = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                pn.operand_count = 2u;
                pn.operands      = pir_alloc_ops(mod, 2u);
                pn.operands[0]   = pir_op_val(p_val, gr.ptr_ty);
                pn.operands[1]   = p_step_op;
                pn.results[0]    = pn_val;
                licm_insert_before_term(fn, latch_blk, pn);

                /* 5. Append matching args to preheader edge and back-edge. */
                PirInstId cur_pre_tid   = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
                PirInstId cur_latch_tid = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
                licm_append_edge_arg(mod, &fn->insts.data[cur_pre_tid].targets[0], p_init_op);
                licm_append_edge_arg(mod, &fn->insts.data[cur_latch_tid].targets[latch_side],
                                     pir_op_val(pn_val, gr.ptr_ty));

                /* 6. Replace all candidate ptr_adds in this group with p_val (or ptr_add(p_val, cbo)). */
                for (uint32_t ci = 0u; ci < cands.len; ++ci) {
                    if (cands.data[ci].group_id != gi) continue;
                    PirInstId pa_iid = cands.data[ci].pa_iid;
                    PirBlockId pa_blk = cands.data[ci].pa_blk;
                    int64_t cbo = cands.data[ci].const_byte_off;
                    if (cbo == 0) {
                        PirValueId old_v = fn->insts.data[pa_iid].results[0];
                        pir_fn_replace_val_uses(fn, old_v, p_val);
                        const PirInstIdVec *bl = &fn->blocks.data[pa_blk].insts;
                        for (uint32_t k = 0u; k < bl->len; ++k) {
                            if (bl->data[k] == pa_iid) {
                                licm_remove_inst_at(fn, pa_blk, k);
                                break;
                            }
                        }
                    } else {
                        PirInst *pa_mut = &fn->insts.data[pa_iid];
                        pa_mut->operands[0] = pir_op_val(p_val, gr.ptr_ty);
                        pa_mut->operands[1] = (cbo < 0)
                            ? pir_op_imm_i((uint64_t)(-cbo), true, idx_ty)
                            : pir_op_imm_i((uint64_t)cbo, false, idx_ty);
                    }
                }
                any_changed = true;
            }

            /* Remove now-dead pure indexing arithmetic inside lp so Rule 4c sees exact IV uses. */
            licm_cleanup_dead_loop_insts(mod, fn, lp);
            free(val_uses);
            val_uses     = NULL;
            val_uses_len = 0u;
        }

        PIR_VEC_FREE(&groups);
        PIR_VEC_FREE(&cands);

        /* Rule 4c: Pointer-End LFTR & Generalized Multi-Step Countdown IV.
         * During early LICM, keep original Thumb-2 step==1 countdown so loop_vec/loop_unroll
         * still see canonical ascending IVs. During pir_opt_iv_sr_late (allow_narrow_i32 == true),
         * generalize across ALL targets and arbitrary positive step_const (including i+c < limit
         * patterns like inet_chksum), preferring exact pointer-end LFTR when a stepping pointer
         * IV exists with provably non-wrapping end offset, and falling back to countdown IV. */
        bool run_rule_4c = (!step_is_neg) && (out_edges == 1u && latch_op == PIR_OP_BR) &&
                           (allow_narrow_i32 || (!defer_for_vec && prefer_byte_sr && step_const == 1u));
        if (run_rule_4c) {
            PirInstId out_tid = fn->blocks.data[out_blk].insts.data[fn->blocks.data[out_blk].insts.len - 1u];
            if (pidx >= fn->insts.data[out_tid].targets[out_side].arg_count) continue;
            PirOperand init_op = fn->insts.data[out_tid].targets[out_side].args[pidx];
            PirOperand rinit   = (out_op == PIR_OP_JMP)
                                     ? licm_resolve_preheader_init(fn, cfg, out_blk, init_op)
                                     : init_op;
            uint64_t ic = 0u;
            bool init_is_const = pir_op_const_int(fn, rinit, &ic);
            ic &= iv_mask;
            if (!init_is_const) continue;
            if (!allow_narrow_i32 && ic != 0u) continue;

            PirInstId lt_id = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
            const PirInst *lt = &fn->insts.data[lt_id];
            if (lt->operand_count != 1u || lt->operands[0].kind != PIR_OPER_VAL ||
                lt->operands[0].u.val >= fn->values.len) {
                continue;
            }
            PirValueId cond_val = lt->operands[0].u.val;
            PirInstId cmp_id = fn->values.data[cond_val].def_inst;
            if (cmp_id == PIR_INVALID_ID || cmp_id >= fn->insts.len) continue;
            const PirInst *cmp = &fn->insts.data[cmp_id];
            if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, iv_ty)) continue;

            /* Normalize cmp with latch_side so norm_op(lhs, inv_limit) is true iff loop continues. */
            PirOpcode norm_op = cmp->op;
            if (latch_side == 1u) {
                if (!pir_cmp_invert(norm_op, &norm_op)) continue;
            }

            /* Match lhs against:
             *  - iv_next (c_off = 0)
             *  - add(iv_next, c_off) with 1 <= c_off <= 64 (Pattern B1)
             *  - add(iv, step_const + c_off) with 1 <= c_off <= 64 (Pattern B2, e.g. inet_chksum) */
            PirOperand inv_limit;
            memset(&inv_limit, 0, sizeof(inv_limit));
            PirValueId cmp_add_val = PIR_INVALID_ID;
            PirInstId  cmp_add_id  = PIR_INVALID_ID;
            uint64_t   c_off       = 0u;
            bool       cmp_from_iv = false;
            bool       cmp_ok      = false;

            for (int side = 0; side < 2 && !cmp_ok; ++side) {
                PirOperand cand_lhs = cmp->operands[side];
                PirOperand cand_rhs = cmp->operands[1 - side];
                PirOpcode  cand_op  = norm_op;
                if (side == 1 && !pir_cmp_swap(cand_op, &cand_op)) continue;
                if (cand_lhs.kind != PIR_OPER_VAL || cand_lhs.u.val >= fn->values.len) continue;

                if (cand_lhs.u.val == iv_next_val) {
                    norm_op     = cand_op;
                    inv_limit   = cand_rhs;
                    c_off       = 0u;
                    cmp_add_val = PIR_INVALID_ID;
                    cmp_add_id  = PIR_INVALID_ID;
                    cmp_from_iv = false;
                    cmp_ok      = true;
                } else if (allow_narrow_i32) {
                    PirValueId lv = cand_lhs.u.val;
                    PirBlockId lb = fn->values.data[lv].def_block;
                    PirInstId  lid = fn->values.data[lv].def_inst;
                    if (lb < lp->num_blocks && lp->in_loop[lb] &&
                        lid != PIR_INVALID_ID && lid < fn->insts.len) {
                        const PirInst *la = &fn->insts.data[lid];
                        if (la->op == PIR_OP_ADD && la->operand_count == 2u &&
                            pir_type_eq(la->ty, iv_ty) && !licm_has_trap_flag(la->flags)) {
                            uint64_t kc = 0u;
                            PirValueId base_v = PIR_INVALID_ID;
                            if (la->operands[0].kind == PIR_OPER_VAL &&
                                pir_op_const_int(fn, la->operands[1], &kc)) {
                                base_v = la->operands[0].u.val;
                            } else if (la->operands[1].kind == PIR_OPER_VAL &&
                                       pir_op_const_int(fn, la->operands[0], &kc)) {
                                base_v = la->operands[1].u.val;
                            }
                            kc &= iv_mask;
                            if (base_v == iv_next_val && kc >= 1u && kc <= 64u) {
                                norm_op     = cand_op;
                                inv_limit   = cand_rhs;
                                c_off       = kc;
                                cmp_add_val = lv;
                                cmp_add_id  = lid;
                                cmp_from_iv = false;
                                cmp_ok      = true;
                            } else if (base_v == iv && kc > step_const &&
                                       kc - step_const <= 64u) {
                                norm_op     = cand_op;
                                inv_limit   = cand_rhs;
                                c_off       = kc - step_const;
                                cmp_add_val = lv;
                                cmp_add_id  = lid;
                                cmp_from_iv = true;
                                cmp_ok      = true;
                            }
                        }
                    }
                }
            }
            if (!cmp_ok) continue;

            if (!op_is_invariant(fn, lp, inv_limit) || inv_limit.kind == PIR_OPER_UNDEF ||
                pir_op_is_tls_sym(mod, &inv_limit) ||
                !(inv_limit.kind == PIR_OPER_IMM_INT || pir_type_eq(inv_limit.type, iv_ty))) {
                continue;
            }
            if (inv_limit.kind == PIR_OPER_IMM_INT) {
                inv_limit.type = iv_ty;
            }

            /* Verify exact use counts across the function. */
            if (!val_uses) {
                val_uses     = pir_fn_build_use_counts(fn);
                val_uses_len = fn->values.len;
            }
            uint32_t exp_iv_uses   = cmp_from_iv ? 2u : 1u;
            uint32_t exp_next_uses = cmp_from_iv ? 1u : 2u;
            if (iv >= val_uses_len || val_uses[iv] != exp_iv_uses) continue;
            if (cond_val >= val_uses_len || val_uses[cond_val] != 1u) continue;
            if (cmp_add_val != PIR_INVALID_ID &&
                (cmp_add_val >= val_uses_len || val_uses[cmp_add_val] != 1u)) {
                continue;
            }
            if (iv_next_val >= val_uses_len || val_uses[iv_next_val] < exp_next_uses) continue;

            bool has_outside_next_uses = false;
            if (val_uses[iv_next_val] > exp_next_uses) {
                if (!allow_narrow_i32 || !licm_loop_is_single_exit_at_latch(cfg, lp, latch_blk)) {
                    continue;
                }
                uint32_t out_u = licm_count_outside_val_uses(fn, lp, latch_blk, latch_side, iv_next_val);
                if (val_uses[iv_next_val] != exp_next_uses + out_u) continue;
                has_outside_next_uses = (out_u > 0u);
            }

            /* Determine exact trip count (constant or overflow-free symbolic). */
            enum {
                TRIP_NONE = 0,
                TRIP_CONST,
                TRIP_EQ_LIMIT,
                TRIP_LIMIT_SHR,
                TRIP_LIMIT_SUB1_SHR_ADD1
            } trip_kind = TRIP_NONE;
            uint64_t const_trips = 0u;
            uint32_t step_lg = 0u;
            if ((step_const & (step_const - 1u)) == 0u) {
                while ((step_const >> step_lg) > 1u) step_lg++;
            }

            uint64_t lim_c = 0u;
            bool lim_is_const = pir_op_const_int(fn, inv_limit, &lim_c);
            if (lim_is_const && allow_narrow_i32) {
                if (licm_compute_const_trip_count(norm_op, ic, lim_c, step_const, c_off,
                                                  iv_bits, &const_trips)) {
                    trip_kind = TRIP_CONST;
                }
            }
            if (trip_kind == TRIP_NONE && ic == 0u) {
                bool need_signed_pos = (norm_op == PIR_OP_CMP_LT_S);
                if (step_const == 1u && c_off == 0u &&
                    (norm_op == PIR_OP_CMP_LT_S || norm_op == PIR_OP_CMP_LT_U ||
                     norm_op == PIR_OP_CMP_NE)) {
                    if (licm_limit_proven_at_least(fn, cfg, out_blk, out_side,
                                                   (out_op == PIR_OP_BR), inv_limit,
                                                   iv_ty, iv_bits, need_signed_pos, 1u)) {
                        trip_kind = TRIP_EQ_LIMIT;
                    }
                } else if (allow_narrow_i32 && step_const >= 2u &&
                           (step_const & (step_const - 1u)) == 0u &&
                           (norm_op == PIR_OP_CMP_LT_S || norm_op == PIR_OP_CMP_LT_U)) {
                    if (c_off == step_const - 1u &&
                        licm_limit_proven_at_least(fn, cfg, out_blk, out_side,
                                                   (out_op == PIR_OP_BR), inv_limit,
                                                   iv_ty, iv_bits, need_signed_pos, step_const)) {
                        trip_kind = TRIP_LIMIT_SHR;
                    } else if (c_off == 0u &&
                               ((norm_op == PIR_OP_CMP_LT_S &&
                                 (fn->insts.data[iv_next_id].flags & PIR_FLAG_UNSAFE_S) != 0u) ||
                                (norm_op == PIR_OP_CMP_LT_U &&
                                 (fn->insts.data[iv_next_id].flags & PIR_FLAG_UNSAFE_U) != 0u)) &&
                               licm_limit_proven_at_least(fn, cfg, out_blk, out_side,
                                                          (out_op == PIR_OP_BR), inv_limit,
                                                          iv_ty, iv_bits, need_signed_pos, 1u)) {
                        trip_kind = TRIP_LIMIT_SUB1_SHR_ADD1;
                    }
                }
            }
            if (trip_kind == TRIP_NONE) continue;
            if (has_outside_next_uses && trip_kind != TRIP_CONST) continue;

            /* Prefer Pointer-End LFTR (late pass, >= 32-bit ptrs) when header already has a
             * stepping pointer IV `p_next = ptr_add(p, step_bytes)` with exact non-wrapping
             * end offset `T * step_bytes < 2^ptr_bits`: eliminates `iv` completely! */
            enum {
                PEND_NONE = 0,
                PEND_CONST,
                PEND_LIMIT_DIRECT,
                PEND_LIMIT_AND_MASK,
                PEND_ZEXT_LIMIT_SHL,
                PEND_ZEXT_SHR_SHL
            } pend_mode = PEND_NONE;
            PirValueId lftr_pn_val = PIR_INVALID_ID;
            PirType    lftr_ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
            PirOperand lftr_p_init;
            memset(&lftr_p_init, 0, sizeof(lftr_p_init));
            uint64_t   lftr_end_const = 0u;
            uint32_t   lftr_step_sh   = 0u;
            uint64_t   ptr_mask       = pir_mask_bits(ptr_bits);

            if (allow_narrow_i32 && target->ptr_bytes >= 4u) {
                const PirBranchTarget *out_bt_ro   = &fn->insts.data[out_tid].targets[out_side];
                const PirBranchTarget *latch_bt_ro = &fn->insts.data[lt_id].targets[latch_side];
                uint32_t cur_np = fn->blocks.data[h].params.len;
                for (uint32_t qidx = 0u; qidx < cur_np; ++qidx) {
                    if (qidx == pidx) continue;
                    if (qidx >= out_bt_ro->arg_count || qidx >= latch_bt_ro->arg_count) continue;
                    PirValueId qv = fn->blocks.data[h].params.data[qidx];
                    if (qv >= fn->values.len) continue;
                    PirType qty = fn->values.data[qv].type;
                    if (qty.kind != PIR_TYPE_SCALAR || qty.u.scalar != PIR_SCALAR_PTR ||
                        qty.addrspace != 0u) {
                        continue;
                    }
                    PirOperand p_in = out_bt_ro->args[qidx];
                    if (p_in.kind != PIR_OPER_VAL || p_in.u.val >= fn->values.len ||
                        !pir_type_eq(fn->values.data[p_in.u.val].type, qty)) {
                        continue;
                    }
                    PirOperand p_bk = latch_bt_ro->args[qidx];
                    if (p_bk.kind != PIR_OPER_VAL || p_bk.u.val >= fn->values.len) continue;
                    PirValueId qn = p_bk.u.val;
                    PirBlockId qn_blk = fn->values.data[qn].def_block;
                    if (qn_blk != latch_blk && qn_blk != h) continue;
                    PirInstId qn_id = fn->values.data[qn].def_inst;
                    if (qn_id == PIR_INVALID_ID || qn_id >= fn->insts.len) continue;
                    const PirInst *qni = &fn->insts.data[qn_id];
                    if (qni->op != PIR_OP_PTR_ADD || qni->operand_count != 2u ||
                        pir_scalar_int_bits(qni->ty) != ptr_bits) {
                        continue;
                    }
                    if (qni->operands[0].kind != PIR_OPER_VAL || qni->operands[0].u.val != qv) {
                        continue;
                    }
                    uint64_t sb = 0u;
                    if (!pir_op_const_int(fn, qni->operands[1], &sb)) continue;
                    sb &= ptr_mask;
                    if (sb < 1u || sb > 1024u) continue;

                    uint32_t sb_sh = 0u;
                    bool sb_pow2 = ((sb & (sb - 1u)) == 0u);
                    if (sb_pow2) {
                        while ((sb >> sb_sh) > 1u) sb_sh++;
                    }

                    if (trip_kind == TRIP_CONST && const_trips <= ptr_mask / sb) {
                        pend_mode      = PEND_CONST;
                        lftr_end_const = const_trips * sb;
                    } else if (trip_kind == TRIP_EQ_LIMIT) {
                        if (sb == 1u && iv_bits == ptr_bits) {
                            pend_mode = PEND_LIMIT_DIRECT;
                        } else if (sb_pow2 && is_narrow_i32 && ptr_bits == 64u) {
                            pend_mode    = PEND_ZEXT_LIMIT_SHL;
                            lftr_step_sh = sb_sh;
                        }
                    } else if (trip_kind == TRIP_LIMIT_SHR) {
                        if (sb == step_const && iv_bits == ptr_bits) {
                            pend_mode = PEND_LIMIT_AND_MASK;
                        } else if (sb_pow2 && is_narrow_i32 && ptr_bits == 64u) {
                            pend_mode    = PEND_ZEXT_SHR_SHL;
                            lftr_step_sh = sb_sh;
                        }
                    }
                    if (pend_mode != PEND_NONE) {
                        lftr_pn_val = qn;
                        lftr_ptr_ty = qty;
                        lftr_p_init = p_in;
                        break;
                    }
                }
            }

            bool need_preheader = (pend_mode != PEND_NONE) ||
                                  (trip_kind == TRIP_LIMIT_SHR) ||
                                  (trip_kind == TRIP_LIMIT_SUB1_SHR_ADD1) ||
                                  has_outside_next_uses;
            if (need_preheader && out_op != PIR_OP_JMP) {
                uint32_t prev_nblks = fn->blocks.len;
                PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
                free(val_uses);
                if (pre != PIR_INVALID_ID && fn->blocks.len != prev_nblks) {
                    *rebuilt_needed = true;
                    return true;
                }
                return any_changed;
            }

            uint32_t cmp_line = cmp->src_line;
            uint32_t cmp_loc  = cmp->loc_idx;
            PirBlockId cmp_blk     = fn->values.data[cond_val].def_block;
            PirBlockId cmp_add_blk = (cmp_add_val != PIR_INVALID_ID)
                                     ? fn->values.data[cmp_add_val].def_block
                                     : PIR_INVALID_ID;

            /* If iv_next has outside-loop uses and trip count is constant, replace those
             * outside uses with the exact constant exit value (init + T * step) mod 2^bits. */
            if (has_outside_next_uses) {
                uint64_t iv_exit = (ic + const_trips * step_const) & iv_mask;
                PirValueId ev = pir_fn_new_val(mod, fn, "ivexit", iv_ty, out_blk, PIR_INVALID_ID, 0u);
                PirInst ce = pir_make_inst(PIR_OP_CONST, iv_ty, cmp_line, cmp_loc);
                ce.operand_count = 1u;
                ce.operands      = pir_alloc_ops(mod, 1u);
                ce.operands[0]   = pir_op_imm_i(iv_exit, false, iv_ty);
                ce.results[0]    = ev;
                licm_insert_before_term(fn, out_blk, ce);
                licm_replace_outside_val_uses(fn, lp, latch_blk, latch_side, iv_next_val, ev);
            }

            if (pend_mode != PEND_NONE) {
                PirBlockId pre = out_blk;
                PirType pidx_ty = pir_ptr_idx_type(target->ptr_bytes);
                PirOperand end_off_op;
                memset(&end_off_op, 0, sizeof(end_off_op));

                if (pend_mode == PEND_CONST) {
                    end_off_op = pir_op_imm_i(lftr_end_const, false, pidx_ty);
                } else if (pend_mode == PEND_LIMIT_DIRECT) {
                    end_off_op = inv_limit;
                } else if (pend_mode == PEND_LIMIT_AND_MASK) {
                    uint64_t amask = (~(step_const - 1u)) & iv_mask;
                    PirValueId av = pir_fn_new_val(mod, fn, "lftr_m", pidx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst ai = pir_make_inst(PIR_OP_AND, pidx_ty, cmp_line, cmp_loc);
                    ai.operand_count = 2u;
                    ai.operands      = pir_alloc_ops(mod, 2u);
                    ai.operands[0]   = inv_limit;
                    ai.operands[1]   = pir_op_imm_i(amask, false, pidx_ty);
                    ai.results[0]    = av;
                    licm_insert_before_term(fn, pre, ai);
                    end_off_op = pir_op_val(av, pidx_ty);
                } else if (pend_mode == PEND_ZEXT_LIMIT_SHL) {
                    PirValueId sv = pir_fn_new_val(mod, fn, "lftr_x", pidx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst zx = pir_make_inst(PIR_OP_ZEXT, pidx_ty, cmp_line, cmp_loc);
                    zx.operand_count = 1u;
                    zx.operands      = pir_alloc_ops(mod, 1u);
                    zx.operands[0]   = inv_limit;
                    zx.results[0]    = sv;
                    licm_insert_before_term(fn, pre, zx);
                    end_off_op = pir_op_val(sv, pidx_ty);
                    if (lftr_step_sh > 0u) {
                        PirValueId shv = pir_fn_new_val(mod, fn, "lftr_s", pidx_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst sh = pir_make_inst(PIR_OP_SHL, pidx_ty, cmp_line, cmp_loc);
                        sh.operand_count = 2u;
                        sh.operands      = pir_alloc_ops(mod, 2u);
                        sh.operands[0]   = end_off_op;
                        sh.operands[1]   = pir_op_imm_i(lftr_step_sh, false, pidx_ty);
                        sh.results[0]    = shv;
                        licm_insert_before_term(fn, pre, sh);
                        end_off_op = pir_op_val(shv, pidx_ty);
                    }
                } else { /* PEND_ZEXT_SHR_SHL */
                    PirValueId rv = pir_fn_new_val(mod, fn, "lftr_r", iv_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst sr = pir_make_inst(PIR_OP_SHR, iv_ty, cmp_line, cmp_loc);
                    sr.operand_count = 2u;
                    sr.operands      = pir_alloc_ops(mod, 2u);
                    sr.operands[0]   = inv_limit;
                    sr.operands[1]   = pir_op_imm_i(step_lg, false, iv_ty);
                    sr.results[0]    = rv;
                    licm_insert_before_term(fn, pre, sr);

                    PirValueId sv = pir_fn_new_val(mod, fn, "lftr_x", pidx_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst zx = pir_make_inst(PIR_OP_ZEXT, pidx_ty, cmp_line, cmp_loc);
                    zx.operand_count = 1u;
                    zx.operands      = pir_alloc_ops(mod, 1u);
                    zx.operands[0]   = pir_op_val(rv, iv_ty);
                    zx.results[0]    = sv;
                    licm_insert_before_term(fn, pre, zx);
                    end_off_op = pir_op_val(sv, pidx_ty);
                    if (lftr_step_sh > 0u) {
                        PirValueId shv = pir_fn_new_val(mod, fn, "lftr_s", pidx_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst sh = pir_make_inst(PIR_OP_SHL, pidx_ty, cmp_line, cmp_loc);
                        sh.operand_count = 2u;
                        sh.operands      = pir_alloc_ops(mod, 2u);
                        sh.operands[0]   = end_off_op;
                        sh.operands[1]   = pir_op_imm_i(lftr_step_sh, false, pidx_ty);
                        sh.results[0]    = shv;
                        licm_insert_before_term(fn, pre, sh);
                        end_off_op = pir_op_val(shv, pidx_ty);
                    }
                }

                PirValueId pend_v = pir_fn_new_val(mod, fn, "lftr_end", lftr_ptr_ty, pre, PIR_INVALID_ID, 0u);
                PirInst pe = pir_make_inst(PIR_OP_PTR_ADD, pidx_ty, cmp_line, cmp_loc);
                pe.flags         = PIR_FLAG_NONE;
                pe.operand_count = 2u;
                pe.operands      = pir_alloc_ops(mod, 2u);
                pe.operands[0]   = lftr_p_init;
                pe.operands[1]   = end_off_op;
                pe.results[0]    = pend_v;
                licm_insert_before_term(fn, pre, pe);

                PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
                PirValueId nc_v = pir_fn_new_val(mod, fn, "lftr_c", i8_ty, latch_blk, PIR_INVALID_ID, 0u);
                PirInst nc = pir_make_inst((latch_side == 0u) ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ,
                                           lftr_ptr_ty, cmp_line, cmp_loc);
                nc.flags         = PIR_FLAG_NONE;
                nc.operand_count = 2u;
                nc.operands      = pir_alloc_ops(mod, 2u);
                nc.operands[0]   = pir_op_val(lftr_pn_val, lftr_ptr_ty);
                nc.operands[1]   = pir_op_val(pend_v, lftr_ptr_ty);
                nc.results[0]    = nc_v;
                licm_insert_before_term(fn, latch_blk, nc);

                PirInstId cur_lt_id = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
                fn->insts.data[cur_lt_id].operands[0] = pir_op_val(nc_v, i8_ty);

                licm_remove_inst_by_id(fn, cmp_blk, cmp_id);
                if (cmp_add_id != PIR_INVALID_ID) {
                    licm_remove_inst_by_id(fn, cmp_add_blk, cmp_add_id);
                }
                licm_remove_inst_by_id(fn, iv_next_blk, iv_next_id);
                licm_remove_header_param(fn, h, pidx, out_blk, out_side, latch_blk, latch_side);
                pir_fn_sanitize_dbg_refs(fn);
                free(val_uses);
                return true;
            }

            /* Generalized Countdown IV: rem = T -> 0 with sub 1 + cmp_ne/eq 0. */
            PirOperand init_cnt_op;
            memset(&init_cnt_op, 0, sizeof(init_cnt_op));
            if (trip_kind == TRIP_CONST) {
                init_cnt_op = pir_op_imm_i(const_trips, false, iv_ty);
            } else if (trip_kind == TRIP_EQ_LIMIT) {
                init_cnt_op = inv_limit;
            } else if (trip_kind == TRIP_LIMIT_SHR) {
                PirValueId rv = pir_fn_new_val(mod, fn, "cnt_s", iv_ty, out_blk, PIR_INVALID_ID, 0u);
                PirInst sr = pir_make_inst(PIR_OP_SHR, iv_ty, cmp_line, cmp_loc);
                sr.operand_count = 2u;
                sr.operands      = pir_alloc_ops(mod, 2u);
                sr.operands[0]   = inv_limit;
                sr.operands[1]   = pir_op_imm_i(step_lg, false, iv_ty);
                sr.results[0]    = rv;
                licm_insert_before_term(fn, out_blk, sr);
                init_cnt_op = pir_op_val(rv, iv_ty);
            } else { /* TRIP_LIMIT_SUB1_SHR_ADD1 */
                PirValueId d1 = pir_fn_new_val(mod, fn, "cnt_d", iv_ty, out_blk, PIR_INVALID_ID, 0u);
                PirInst sd = pir_make_inst(PIR_OP_SUB, iv_ty, cmp_line, cmp_loc);
                sd.operand_count = 2u;
                sd.operands      = pir_alloc_ops(mod, 2u);
                sd.operands[0]   = inv_limit;
                sd.operands[1]   = pir_op_imm_i(1u, false, iv_ty);
                sd.results[0]    = d1;
                licm_insert_before_term(fn, out_blk, sd);

                PirValueId rv = pir_fn_new_val(mod, fn, "cnt_s", iv_ty, out_blk, PIR_INVALID_ID, 0u);
                PirInst sr = pir_make_inst(PIR_OP_SHR, iv_ty, cmp_line, cmp_loc);
                sr.operand_count = 2u;
                sr.operands      = pir_alloc_ops(mod, 2u);
                sr.operands[0]   = pir_op_val(d1, iv_ty);
                sr.operands[1]   = pir_op_imm_i(step_lg, false, iv_ty);
                sr.results[0]    = rv;
                licm_insert_before_term(fn, out_blk, sr);

                PirValueId av = pir_fn_new_val(mod, fn, "cnt_a", iv_ty, out_blk, PIR_INVALID_ID, 0u);
                PirInst sa = pir_make_inst(PIR_OP_ADD, iv_ty, cmp_line, cmp_loc);
                sa.operand_count = 2u;
                sa.operands      = pir_alloc_ops(mod, 2u);
                sa.operands[0]   = pir_op_val(rv, iv_ty);
                sa.operands[1]   = pir_op_imm_i(1u, false, iv_ty);
                sa.results[0]    = av;
                licm_insert_before_term(fn, out_blk, sa);
                init_cnt_op = pir_op_val(av, iv_ty);
            }

            PirInstId cur_out_tid = fn->blocks.data[out_blk].insts.data[fn->blocks.data[out_blk].insts.len - 1u];
            fn->insts.data[cur_out_tid].targets[out_side].args[pidx] = init_cnt_op;

            PirInst *mut_step = &fn->insts.data[iv_next_id];
            mut_step->op          = PIR_OP_SUB;
            mut_step->flags       = PIR_FLAG_NONE;
            mut_step->operands[0] = pir_op_val(iv, iv_ty);
            mut_step->operands[1] = pir_op_imm_i(1u, false, iv_ty);

            /* Emit fresh cmp right before latch terminator so dominance holds even if old cmp
             * originally appeared before iv_next (Pattern B2). */
            PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
            PirValueId nc_v = pir_fn_new_val(mod, fn, "cnt_c", i8_ty, latch_blk, PIR_INVALID_ID, 0u);
            PirInst nc = pir_make_inst((latch_side == 0u) ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ,
                                       iv_ty, cmp_line, cmp_loc);
            nc.flags         = PIR_FLAG_NONE;
            nc.operand_count = 2u;
            nc.operands      = pir_alloc_ops(mod, 2u);
            nc.operands[0]   = pir_op_val(iv_next_val, iv_ty);
            nc.operands[1]   = pir_op_imm_i(0u, false, iv_ty);
            nc.results[0]    = nc_v;
            licm_insert_before_term(fn, latch_blk, nc);

            PirInstId cur_lt_id = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
            fn->insts.data[cur_lt_id].operands[0] = pir_op_val(nc_v, i8_ty);

            licm_remove_inst_by_id(fn, cmp_blk, cmp_id);
            if (cmp_add_id != PIR_INVALID_ID) {
                licm_remove_inst_by_id(fn, cmp_add_blk, cmp_add_id);
            }
            pir_fn_sanitize_dbg_refs(fn);

            free(val_uses);
            val_uses     = NULL;
            val_uses_len = 0u;
            any_changed = true;
        }
    }

    free(val_uses);
    return any_changed;
}

static bool licm_find_single_latch(const PirCfg *cfg, const PirLoop *lp, PirBlockId *latch_out) {
    PirBlockId found = PIR_INVALID_ID;
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        PirBlockId p = cfg->preds[lp->header].data[pi];
        if (p < lp->num_blocks && lp->in_loop[p]) {
            if (found != PIR_INVALID_ID) return false;
            found = p;
        }
    }
    if (found == PIR_INVALID_ID) return false;
    *latch_out = found;
    return true;
}

static bool licm_get_header_edge_arg(const PirFunction *fn, PirBlockId pred, PirBlockId hdr,
                                     uint32_t pidx, PirOperand *out) {
    const PirBlock *pblk = &fn->blocks.data[pred];
    if (pblk->insts.len == 0u) return false;
    const PirInst *term = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
    bool found = false;
    PirOperand val;
    memset(&val, 0, sizeof(val));

    if (term->op != PIR_OP_JMP && term->op != PIR_OP_BR && term->op != PIR_OP_SWITCH) {
        return false;
    }
    uint32_t nt = pir_inst_target_count(term);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        const PirBranchTarget *bt = pir_inst_target_const(term, ti);
        if (bt->target != hdr) continue;
        if (pidx >= bt->arg_count) return false;
        if (!found) {
            val = bt->args[pidx];
            found = true;
        } else if (!pir_operand_eq_exact(val, bt->args[pidx])) {
            return false;
        }
    }

    if (!found) return false;
    *out = val;
    return true;
}

static bool licm_block_prefix_trap_free(const PirModule *mod, const PirFunction *fn,
                                        PirBlockId b, uint32_t limit) {
    const PirBlock *blk = &fn->blocks.data[b];
    if (limit > blk->insts.len) limit = blk->insts.len;
    for (uint32_t k = 0u; k < limit; ++k) {
        if ((pir_inst_effects(mod, fn, &fn->insts.data[blk->insts.data[k]]) &
             (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
            return false;
        }
    }
    return true;
}

/* Determine which in-loop successor(s) of lp->header can execute on iteration 0 when entering
 * from pre. Returns true iff iteration 0 is guaranteed to stay inside lp (never exiting at header),
 * setting *t0_out (always valid) and optionally *t1_out (PIR_INVALID_ID if single target). */
static bool licm_header_entry_targets_iter0(const PirFunction *fn, const PirLoop *lp,
                                            PirBlockId pre,
                                            PirBlockId *t0_out, PirBlockId *t1_out) {
    *t0_out = PIR_INVALID_ID;
    *t1_out = PIR_INVALID_ID;
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    if (hblk->insts.len == 0u) return false;
    const PirInst *term = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
    if (term->op == PIR_OP_JMP) {
        PirBlockId dst = term->targets[0].target;
        if (dst < lp->num_blocks && lp->in_loop[dst]) {
            *t0_out = dst;
            return true;
        }
        return false;
    }
    if (term->op != PIR_OP_BR || term->operand_count < 1u) return false;
    PirBlockId bt0 = term->targets[0].target;
    PirBlockId bt1 = term->targets[1].target;
    bool t_in = bt0 < lp->num_blocks && lp->in_loop[bt0];
    bool f_in = bt1 < lp->num_blocks && lp->in_loop[bt1];
    if (t_in && f_in) {
        *t0_out = bt0;
        *t1_out = (bt1 != bt0) ? bt1 : PIR_INVALID_ID;
        return true;
    }
    if (!t_in && !f_in) return false;
    if (term->operands[0].kind != PIR_OPER_VAL || term->operands[0].u.val >= fn->values.len) return false;
    PirInstId cid = fn->values.data[term->operands[0].u.val].def_inst;
    if (cid == PIR_INVALID_ID || fn->values.data[term->operands[0].u.val].def_block != lp->header) return false;
    const PirInst *cmp = &fn->insts.data[cid];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u) return false;
    uint32_t bits = pir_scalar_int_bits(cmp->ty);
    if (bits == 0u) return false;

    /* Resolve both operands at preheader entry (header params -> preheader edge arg). */
    uint64_t vals[2] = {0u, 0u};
    for (int side = 0; side < 2; ++side) {
        PirOperand op = cmp->operands[side];
        if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len &&
            fn->values.data[op.u.val].def_inst == PIR_INVALID_ID &&
            fn->values.data[op.u.val].def_block == lp->header) {
            if (!licm_get_header_edge_arg(fn, pre, lp->header, fn->values.data[op.u.val].param_index, &op)) {
                return false;
            }
        }
        uint64_t cv = 0u;
        if (!pir_op_const_int(fn, op, &cv)) return false;
        vals[side] = cv & pir_mask_bits(bits);
    }
    uint64_t cond_true = 0u;
    if (!pir_eval_int_cmp_u64(cmp->op, vals[0], vals[1], bits, &cond_true)) return false;
    if (cond_true ? t_in : f_in) {
        *t0_out = cond_true ? bt0 : bt1;
        return true;
    }
    return false;
}

static bool licm_path_reaches_store_dfs(const PirModule *mod, const PirFunction *fn,
                                        const PirCfg *cfg, const PirLoop *lp,
                                        PirBlockId cur, PirBlockId sb, uint32_t sj,
                                        const bool *in_child, uint8_t *color) {
    if (cur == sb) {
        if (color[cur] == 2u) return true;
        if (!licm_block_prefix_trap_free(mod, fn, sb, sj)) return false;
        color[cur] = 2u;
        return true;
    }
    if (cur >= lp->num_blocks || !lp->in_loop[cur] || cur == lp->header || in_child[cur]) {
        return false;
    }
    if (color[cur] == 1u) return false; /* Cycle avoiding sb */
    if (color[cur] == 2u) return true;
    color[cur] = 1u;

    const PirBlock *blk = &fn->blocks.data[cur];
    if (!licm_block_prefix_trap_free(mod, fn, cur, blk->insts.len)) return false;
    if (cfg->succs[cur].len == 0u) return false;

    for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
        PirBlockId dst = cfg->succs[cur].data[si];
        if (!licm_path_reaches_store_dfs(mod, fn, cfg, lp, dst, sb, sj, in_child, color)) {
            return false;
        }
    }
    color[cur] = 2u;
    return true;
}

/* Return true iff instruction sj in block sb is guaranteed to execute on iteration 0 when
 * entering lp->header from pre, with no intervening loop exits, traps, or inner loops. */
static bool licm_store_guaranteed_on_entry(const PirModule *mod, const PirFunction *fn,
                                           const PirCfg *cfg, const PirLoop *lp,
                                           PirBlockId pre, PirBlockId sb, uint32_t sj,
                                           const bool *in_child) {
    if (sb == lp->header) {
        return licm_block_prefix_trap_free(mod, fn, lp->header, sj);
    }
    if (lp->blocks.len > 512u) return false;
    if (!licm_block_prefix_trap_free(mod, fn, lp->header, fn->blocks.data[lp->header].insts.len)) {
        return false;
    }
    PirBlockId t0 = PIR_INVALID_ID, t1 = PIR_INVALID_ID;
    if (!licm_header_entry_targets_iter0(fn, lp, pre, &t0, &t1)) return false;

    uint8_t *color = (uint8_t *)calloc(fn->blocks.len > 0u ? fn->blocks.len : 1u, sizeof(uint8_t));
    if (!color) abort();
    bool ok = licm_path_reaches_store_dfs(mod, fn, cfg, lp, t0, sb, sj, in_child, color);
    if (ok && t1 != PIR_INVALID_ID) {
        ok = licm_path_reaches_store_dfs(mod, fn, cfg, lp, t1, sb, sj, in_child, color);
    }
    free(color);
    return ok;
}

/* Mark every block in lp reachable from cfg->succs[sb] without passing through lp->header.
 * Any non-child block b != sb with !after_st[b] is guaranteed not to follow sb in the same
 * loop iteration, so a MUST-alias load in b reads the iteration-entry header value. */
static void licm_mark_blocks_after_in_loop(const PirCfg *cfg, const PirLoop *lp,
                                           PirBlockId sb, bool *after_st, uint32_t nb) {
    memset(after_st, 0, nb * sizeof(bool));
    PirBlockId stack_buf[256];
    PirBlockId *stk = (nb <= 256u) ? stack_buf : (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!stk) abort();
    uint32_t top = 0u;
    for (uint32_t si = 0u; si < cfg->succs[sb].len; ++si) {
        PirBlockId nxt = cfg->succs[sb].data[si];
        if (nxt != lp->header && nxt < nb && nxt < lp->num_blocks &&
            lp->in_loop[nxt] && !after_st[nxt]) {
            after_st[nxt] = true;
            stk[top++] = nxt;
        }
    }
    while (top > 0u) {
        PirBlockId cur = stk[--top];
        for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
            PirBlockId nxt = cfg->succs[cur].data[si];
            if (nxt != lp->header && nxt < nb && nxt < lp->num_blocks &&
                lp->in_loop[nxt] && !after_st[nxt]) {
                after_st[nxt] = true;
                stk[top++] = nxt;
            }
        }
    }
    if (stk != stack_buf) free(stk);
}

static bool licm_loop_has_writing_call(const PirModule *mod, const PirFunction *fn,
                                       const PirLoop *lp) {
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t ie = pir_inst_effects(mod, fn, ins);
            if ((ie & PIR_EFF_REAL_CALL) != 0u &&
                (ie & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
                return true;
            }
        }
    }
    return false;
}

/* Loop-carried store-to-load forwarding (Case A: alias-free, keeps store in loop, e.g. matmult-int)
 * and full invariant memory scalar promotion (Case B: sinks store to unique exit, e.g. xgboost). */
static bool licm_try_promote_inv_mem(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                     const PirCfg *cfg, const PirDom *dom, PirLoopInfo *li,
                                     uint32_t lidx, bool has_barrier, bool has_call,
                                     const LicmNonEsc *non_esc, bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[lidx];
    bool has_writing_call = has_call && licm_loop_has_writing_call(mod, fn, lp);
    bool only_non_esc = (has_barrier || has_writing_call);
    if (only_non_esc && (!non_esc || !non_esc->non_esc)) return false;
    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;
    /* Refuse to add a header block parameter if lp->header has any unreachable predecessor,
     * since pir_loop_ensure_preheader skips unreachable preds and we only update pre + latch. */
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        if (!cfg->reachable[cfg->preds[lp->header].data[pi]]) return false;
    }
    {
        const PirBlock *lblk_chk = &fn->blocks.data[latch];
        if (lblk_chk->insts.len == 0u) return false;
        PirOpcode lop = fn->insts.data[lblk_chk->insts.data[lblk_chk->insts.len - 1u]].op;
        if (lop != PIR_OP_JMP && lop != PIR_OP_BR && lop != PIR_OP_SWITCH) return false;
    }

    /* Check if header has a unique exit block (for Case B store sinking).
     * When unique_exit also has outside predecessors (e.g. a zero-trip bypass edge),
     * we can still sink if lp exits exclusively from lp->header via a single edge by
     * splitting a dedicated exit block between lp->header and unique_exit. */
    PirBlockId unique_exit = PIR_INVALID_ID;
    bool can_sink_exit = true;
    bool needs_exit_split = false;
    for (uint32_t bi = 0u; bi < lp->blocks.len && can_sink_exit; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
            PirBlockId dst = cfg->succs[b].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst]) continue;
            if (b != lp->header) {
                can_sink_exit = false;
                break;
            }
            if (unique_exit == PIR_INVALID_ID) {
                unique_exit = dst;
            } else if (unique_exit != dst) {
                can_sink_exit = false;
                break;
            }
        }
    }
    if (unique_exit == PIR_INVALID_ID) can_sink_exit = false;
    if (can_sink_exit) {
        for (uint32_t pi = 0u; pi < cfg->preds[unique_exit].len; ++pi) {
            PirBlockId p = cfg->preds[unique_exit].data[pi];
            if (p >= lp->num_blocks || !lp->in_loop[p]) {
                needs_exit_split = true;
                break;
            }
        }
        if (needs_exit_split) {
            const PirBlock *hblk_ex = &fn->blocks.data[lp->header];
            if (hblk_ex->insts.len == 0u) {
                can_sink_exit = false;
            } else {
                const PirInst *ht = &fn->insts.data[hblk_ex->insts.data[hblk_ex->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(ht);
                uint32_t hits = 0u;
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    if (pir_inst_target_const(ht, ti)->target == unique_exit) hits++;
                }
                if (hits != 1u) can_sink_exit = false;
            }
        }
    }

    /* Mark blocks inside any inner cycle (natural or irreducible): a block b inside lp
     * that can reach itself inside lp without passing through lp->header may execute
     * multiple times per outer iteration, so invariant-memory promotion must skip it. */
    bool *in_child = (bool *)calloc(fn->blocks.len, sizeof(bool));
    bool *vis_cyc  = (bool *)malloc(fn->blocks.len * sizeof(bool));
    PirBlockId *stk_cyc = (PirBlockId *)malloc(fn->blocks.len * sizeof(PirBlockId));
    if (!in_child || !vis_cyc || !stk_cyc) abort();
    for (uint32_t ci = 0u; ci < li->loops.len; ++ci) {
        if (ci == lidx) continue;
        const PirLoop *cl = &li->loops.data[ci];
        if (cl->header < lp->num_blocks && lp->in_loop[cl->header] && cl->blocks.len < lp->blocks.len) {
            for (uint32_t bi = 0u; bi < cl->blocks.len; ++bi) {
                in_child[cl->blocks.data[bi]] = true;
            }
        }
    }
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId start = lp->blocks.data[bi];
        if (start == lp->header || in_child[start]) continue;
        memset(vis_cyc, 0, fn->blocks.len * sizeof(bool));
        uint32_t top = 0u;
        for (uint32_t si = 0u; si < cfg->succs[start].len; ++si) {
            PirBlockId nxt = cfg->succs[start].data[si];
            if (nxt == start) { in_child[start] = true; break; }
            if (nxt != lp->header && nxt < lp->num_blocks && lp->in_loop[nxt] && !vis_cyc[nxt]) {
                vis_cyc[nxt] = true;
                stk_cyc[top++] = nxt;
            }
        }
        while (top > 0u && !in_child[start]) {
            PirBlockId cur = stk_cyc[--top];
            for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
                PirBlockId nxt = cfg->succs[cur].data[si];
                if (nxt == start) { in_child[start] = true; break; }
                if (nxt != lp->header && nxt < lp->num_blocks && lp->in_loop[nxt] && !vis_cyc[nxt]) {
                    vis_cyc[nxt] = true;
                    stk_cyc[top++] = nxt;
                }
            }
        }
    }
    free(vis_cyc);
    free(stk_cyc);

    /* Cap loop-carried memory promotions to the target's allocatable register budget
     * per register class so small-register targets (x86_64/i386/MCUs) avoid spill storms. */
    uint32_t gp_budget = (target->caps.alloc_gpr == 0u) ? 16u
                       : (target->caps.alloc_gpr > 4u)  ? (uint32_t)(target->caps.alloc_gpr - 4u)
                                                        : 1u;
    uint32_t fp_budget = (target->caps.alloc_fpr == 0u) ? gp_budget
                       : (target->caps.alloc_fpr > 4u)  ? (uint32_t)(target->caps.alloc_fpr - 4u)
                                                        : 1u;
    uint32_t hdr_gp_params = 0u, hdr_fp_params = 0u;
    {
        const PirBlock *hblk_cnt = &fn->blocks.data[lp->header];
        for (uint32_t pk = 0u; pk < hblk_cnt->params.len; ++pk) {
            PirValueId pv = hblk_cnt->params.data[pk];
            if (pv < fn->values.len && pir_type_is_float(fn->values.data[pv].type) &&
                target->caps.alloc_fpr > 0u) {
                hdr_fp_params++;
            } else {
                hdr_gp_params++;
            }
        }
    }

    bool *after_st = (bool *)calloc(fn->blocks.len > 0u ? fn->blocks.len : 1u, sizeof(bool));
    if (!after_st) abort();

    bool promoted = false;
    for (uint32_t bi = 0u; bi < lp->blocks.len && !promoted; ++bi) {
        PirBlockId sb = lp->blocks.data[bi];
        if (in_child[sb]) continue;
        /* Store must execute unconditionally on every backedge iteration. */
        if (!pir_dom_dominates(dom, sb, latch)) continue;
        licm_mark_blocks_after_in_loop(cfg, lp, sb, after_st, fn->blocks.len);
        const PirBlock *sblk = &fn->blocks.data[sb];

        for (uint32_t sj = 0u; sj < sblk->insts.len && !promoted; ++sj) {
            PirInstId st_id = sblk->insts.data[sj];
            const PirInst *st = &fn->insts.data[st_id];
            if (st->op != PIR_OP_STORE || (st->flags & PIR_FLAG_VOLATILE) != 0u) continue;
            if (st->ty.kind != PIR_TYPE_SCALAR || st->operand_count < 2u) continue;
            bool uses_fp = pir_type_is_float(st->ty) && target->caps.alloc_fpr > 0u;
            if (uses_fp ? (hdr_fp_params >= fp_budget) : (hdr_gp_params >= gp_budget)) continue;
            PirOperand ptr = st->operands[1];
            if (!licm_op_is_hoist_inv(mod, fn, lp, ptr, 0u)) continue;
            uint32_t ssz = pir_type_bits(st->ty, target->ptr_bytes) / 8u;
            if (ssz == 0u) continue;

            PirPtrInfo pinfo = pir_alias_decompose(fn, ptr, target->ptr_bytes);
            bool ptr_non_esc = (pinfo.kind == PIR_PTR_ALLOCA && non_esc && non_esc->non_esc &&
                                pinfo.obj_id < non_esc->cap && non_esc->non_esc[pinfo.obj_id]);
            bool has_local_unwind = false;
            if (only_non_esc) {
                if (!ptr_non_esc ||
                    !licm_loop_calls_ignore_alloca(mod, fn, lp, non_esc, pinfo.obj_id,
                                                   target->ptr_bytes, &has_local_unwind)) {
                    continue;
                }
            }
            bool ptr_non_esc_writable = false;
            if (ptr_non_esc && pinfo.has_offset && pinfo.offset >= 0 &&
                pinfo.obj_id < fn->insts.len &&
                fn->insts.data[pinfo.obj_id].op == PIR_OP_ALLOCA_PTR) {
                const PirInst *al = &fn->insts.data[pinfo.obj_id];
                uint32_t al_align = al->align ? al->align : 1u;
                uint32_t req_align = (st->align > 0u) ? st->align : ssz;
                if ((uint64_t)pinfo.offset <= al->imm_u64 &&
                    (uint64_t)ssz <= al->imm_u64 - (uint64_t)pinfo.offset &&
                    (req_align <= 1u ||
                     (al_align >= req_align && ((uint64_t)pinfo.offset % req_align) == 0u))) {
                    ptr_non_esc_writable = true;
                }
            }

            uint8_t st_tbaa = licm_inst_tbaa(st);

            /* Verify NO other store in lp may alias ptr. */
            bool other_store_aliases = false;
            for (uint32_t bi2 = 0u; bi2 < lp->blocks.len && !other_store_aliases; ++bi2) {
                const PirBlock *b2 = &fn->blocks.data[lp->blocks.data[bi2]];
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    PirInstId iid2 = b2->insts.data[j2];
                    if (iid2 == st_id) continue;
                    const PirInst *i2 = &fn->insts.data[iid2];
                    if (i2->op == PIR_OP_STORE) {
                        uint32_t s2 = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                        if (licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                  i2->operands[1], s2, licm_inst_tbaa(i2),
                                                  target->ptr_bytes) != PIR_ALIAS_NO) {
                            other_store_aliases = true;
                            break;
                        }
                    }
                }
            }
            if (other_store_aliases) continue;

            /* Collect all MUST-alias loads of same type occurring before st on every path,
             * and check whether any other load may alias ptr (blocks Case B store sinking).
             * Never sink a store to a potentially-escaping pointer across a call (even a
             * readonly call may read the modified memory). */
            bool can_sink_this = can_sink_exit && !has_local_unwind &&
                                 (!has_call || ptr_non_esc);
            uint32_t must_load_count = 0u;
            bool bad_load = false;
            for (uint32_t bi2 = 0u; bi2 < lp->blocks.len && !bad_load; ++bi2) {
                PirBlockId b2id = lp->blocks.data[bi2];
                const PirBlock *b2 = &fn->blocks.data[b2id];
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    const PirInst *i2 = &fn->insts.data[b2->insts.data[j2]];
                    if (i2->op != PIR_OP_LOAD) continue;
                    uint32_t lsz = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                    PirAliasResult ar = licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                              i2->operands[0], lsz, licm_inst_tbaa(i2),
                                                              target->ptr_bytes);
                    if (ar == PIR_ALIAS_NO) continue;
                    if (ar == PIR_ALIAS_MUST && pir_type_eq(i2->ty, st->ty) &&
                        (i2->flags & PIR_FLAG_VOLATILE) == 0u && !in_child[b2id]) {
                        /* Load must happen strictly before st in the same iteration. */
                        bool before_st = (b2id == sb) ? (j2 < sj) : !after_st[b2id];
                        if (before_st) {
                            must_load_count++;
                            continue;
                        }
                    }
                    if (ar == PIR_ALIAS_MAY || ar == PIR_ALIAS_MUST) {
                        can_sink_this = false;
                        if (ar == PIR_ALIAS_MUST && b2id == sb && j2 > sj) {
                            /* Load after store in same iteration: skip for simplicity. */
                            bad_load = true;
                            break;
                        }
                    }
                }
            }
            if (bad_load || must_load_count == 0u) continue;

            /* Ensure preheader exists. */
            uint32_t prev_nblks = fn->blocks.len;
            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
            if (pre == PIR_INVALID_ID) continue;
            if (fn->blocks.len != prev_nblks) {
                *rebuilt_needed = true;
                free(after_st);
                free(in_child);
                return true;
            }
            {
                bool all_preds_accounted = true;
                for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
                    PirBlockId p = cfg->preds[lp->header].data[pi];
                    if (!cfg->reachable[p] || (p != pre && p != latch)) {
                        all_preds_accounted = false;
                        break;
                    }
                }
                if (!all_preds_accounted) continue;
            }

            /* Try to forward an existing store in preheader to ptr (zero speculation & saves a load!). */
            PirOperand init_op;
            memset(&init_op, 0, sizeof(init_op));
            bool has_init = false;
            uint32_t pre_st_align = 0u;
            {
                const PirBlock *pblk = &fn->blocks.data[pre];
                for (uint32_t pj = pblk->insts.len; pj > 0u; --pj) {
                    const PirInst *pi = &fn->insts.data[pblk->insts.data[pj - 1u]];
                    if (pi->op == PIR_OP_STORE) {
                        if ((pi->flags & PIR_FLAG_VOLATILE) != 0u) break;
                        uint32_t psz = pir_type_bits(pi->ty, target->ptr_bytes) / 8u;
                        if (psz == 0u) break;
                        PirAliasResult ar = licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                                  pi->operands[1], psz, licm_inst_tbaa(pi),
                                                                  target->ptr_bytes);
                        if (ar == PIR_ALIAS_MUST && pir_type_eq(pi->ty, st->ty)) {
                            init_op = pi->operands[0];
                            pre_st_align = pi->align ? pi->align : 1u;
                            has_init = true;
                            break;
                        }
                        if (ar != PIR_ALIAS_NO) break;
                    } else if ((pir_inst_effects(mod, fn, pi) &
                                (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
                        break;
                    }
                }
            }
            bool st_guaranteed = licm_store_guaranteed_on_entry(mod, fn, cfg, lp, pre, sb, sj, in_child);

            if (!has_init) {
                bool deref_safe = st_guaranteed ||
                                  licm_ptr_is_deref_safe(mod, fn, target, cfg, dom, lp, lp->header,
                                                         ptr, ssz, st->align);
                if (!deref_safe) continue;
                /* If st is not guaranteed to execute on entry and ptr was not written in preheader,
                 * only sink the store to unique_exit when ptr is a writable, non-escaping,
                 * in-bounds, aligned local stack alloca (storing back the loaded value on 0 trips
                 * is race-free and fault-free). */
                if (!st_guaranteed && !ptr_non_esc_writable) can_sink_this = false;
            }

            /* Materialize any un-hoisted loop-internal CONST/ADDR/const-ptr_add chain for ptr
             * in the preheader so preheader load & sunk exit store have SSA-valid dominance. */
            PirOperand pre_ptr = op_is_invariant(fn, lp, ptr)
                               ? ptr
                               : licm_materialize_in_preheader(mod, fn, lp, pre, ptr, 0u, NULL, 0u);
            st = &fn->insts.data[st_id];

            /* Otherwise emit a preheader load. */
            if (!has_init) {
                PirType load_ty = st->ty;
                PirValueId lv = pir_fn_new_val(mod, fn, "lprom_init", load_ty, pre, PIR_INVALID_ID, 0u);
                PirInst lins = pir_make_inst(PIR_OP_LOAD, load_ty, st->src_line, st->loc_idx);
                lins.align         = st->align;
                lins.tbaa          = st_tbaa;
                lins.operand_count = 1u;
                lins.operands      = pir_alloc_ops(mod, 1u);
                lins.operands[0]   = pre_ptr;
                lins.results[0]    = lv;
                licm_insert_before_term(fn, pre, lins);
                init_op = pir_op_val(lv, load_ty);
                has_init = true;
            }
            if (!has_init) continue;

            /* Re-fetch st after potential vector realloc. */
            st = &fn->insts.data[st_id];
            PirType sty     = st->ty;
            uint32_t salign = st->align;
            uint32_t sline  = st->src_line;
            uint32_t sloc   = st->loc_idx;
            PirOperand stored_val = st->operands[0];

            /* Add loop-carried block parameter on lp->header. */
            PirBlock *hblk = &fn->blocks.data[lp->header];
            uint32_t pidx = hblk->params.len;
            PirValueId acc_v = pir_fn_new_val(mod, fn, "lprom", sty, lp->header, PIR_INVALID_ID, pidx);
            PIR_VEC_PUSH(&hblk->params, acc_v);

            /* Wire preheader -> header edge with init_op, latch -> header edge with stored_val. */
            PirBlock *pblk = &fn->blocks.data[pre];
            PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            licm_append_all_edge_args(mod, pterm, lp->header, init_op);
            PirBlock *lblk = &fn->blocks.data[latch];
            PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
            licm_append_all_edge_args(mod, lterm, lp->header, stored_val);

            /* Replace all qualifying MUST-alias loads with acc_v. */
            uint32_t nvals_now = fn->values.len;
            PirValueId *alias = (PirValueId *)malloc(nvals_now * sizeof(PirValueId));
            if (!alias) abort();
            for (uint32_t v = 0u; v < nvals_now; ++v) alias[v] = PIR_INVALID_ID;

            for (uint32_t bi2 = 0u; bi2 < lp->blocks.len; ++bi2) {
                PirBlockId b2id = lp->blocks.data[bi2];
                PirBlock *b2 = &fn->blocks.data[b2id];
                uint32_t out = 0u;
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    PirInstId iid2 = b2->insts.data[j2];
                    const PirInst *i2 = &fn->insts.data[iid2];
                    if (i2->op == PIR_OP_LOAD && (i2->flags & PIR_FLAG_VOLATILE) == 0u &&
                        pir_type_eq(i2->ty, sty) && !in_child[b2id]) {
                        uint32_t lsz = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                        bool before_st = (b2id == sb) ? (j2 < sj) : !after_st[b2id];
                        if (before_st &&
                            licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                  i2->operands[0], lsz, licm_inst_tbaa(i2),
                                                  target->ptr_bytes) == PIR_ALIAS_MUST) {
                            alias[i2->results[0]] = acc_v;
                            continue;
                        }
                    }
                    b2->insts.data[out++] = iid2;
                }
                b2->insts.len = out;
            }
            pir_fn_apply_val_alias(fn, alias, nvals_now);
            free(alias);

            /* Case B: if no other load in lp may alias ptr AND exit is unique and all exits
             * happen from header (where acc_v holds the pre-store value if sb != header, or
             * the post-store operand holds the latest value if sb == header), sink store! */
            if (can_sink_this) {
                bool exit_val_known = true;
                for (uint32_t pi = 0u; pi < cfg->preds[unique_exit].len; ++pi) {
                    PirBlockId ep = cfg->preds[unique_exit].data[pi];
                    if (ep < lp->num_blocks && lp->in_loop[ep] && ep != lp->header) {
                        exit_val_known = false;
                        break;
                    }
                }
                /* Unless ptr is a provably non-escaping local alloca, do not sink the store
                 * past any trapping/call instruction in lp (store must be visible on trap). */
                if (exit_val_known) {
                    if (!ptr_non_esc) {
                        for (uint32_t bi2 = 0u; bi2 < lp->blocks.len && exit_val_known; ++bi2) {
                            PirBlockId b2id = lp->blocks.data[bi2];
                            const PirBlock *b2 = &fn->blocks.data[b2id];
                            for (uint32_t k = 0u; k < b2->insts.len; ++k) {
                                PirInstId ki = b2->insts.data[k];
                                if (ki == st_id) continue;
                                if ((pir_inst_effects(mod, fn, &fn->insts.data[ki]) &
                                     (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
                                    exit_val_known = false;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (exit_val_known) {
                    /* Re-read stored operand after pir_fn_apply_val_alias in case it referenced
                     * a replaced load. If the store lives in lp->header, it executes BEFORE
                     * the header's exit branch, so unique_exit must receive the stored value
                     * rather than the pre-store header parameter acc_v. */
                    PirOperand exit_val = (sb == lp->header)
                                        ? fn->insts.data[st_id].operands[0]
                                        : pir_op_val(acc_v, sty);
                    /* Remove st_id from sb and insert store(exit_val, ptr) at start of sink block. */
                    PirBlock *sblk_mut = &fn->blocks.data[sb];
                    for (uint32_t k = 0u; k < sblk_mut->insts.len; ++k) {
                        if (sblk_mut->insts.data[k] == st_id) {
                            licm_remove_inst_at(fn, sb, k);
                            break;
                        }
                    }
                    uint32_t exit_align = salign;
                    if (!st_guaranteed && pre_st_align > 0u) {
                        uint32_t eff_salign = salign ? salign : 1u;
                        if (pre_st_align < eff_salign) exit_align = pre_st_align;
                    }
                    PirInst exit_st = pir_make_inst(PIR_OP_STORE, sty, sline, sloc);
                    exit_st.align         = exit_align;
                    exit_st.tbaa          = st_tbaa;
                    exit_st.operand_count = 2u;
                    exit_st.operands      = pir_alloc_ops(mod, 2u);
                    exit_st.operands[0]   = exit_val;
                    exit_st.operands[1]   = pre_ptr;
                    if (!needs_exit_split) {
                        pir_block_insert_inst_at(fn, unique_exit, 0u, exit_st);
                    } else {
                        PirBlockId sink_blk = pir_fn_new_block(mod, fn, "licm_exit",
                                                               fn->blocks.data[unique_exit].src_line);
                        PirBlock *hblk_mut = &fn->blocks.data[lp->header];
                        PirInst *hterm = &fn->insts.data[hblk_mut->insts.data[hblk_mut->insts.len - 1u]];
                        uint32_t nt = pir_inst_target_count(hterm);
                        PirInst sjmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                                     hterm->src_line, hterm->loc_idx);
                        sjmp.targets[0].target = unique_exit;
                        for (uint32_t ti = 0u; ti < nt; ++ti) {
                            PirBranchTarget *bt = pir_inst_target(hterm, ti);
                            if (bt->target == unique_exit) {
                                sjmp.targets[0].arg_count = bt->arg_count;
                                sjmp.targets[0].args      = bt->args;
                                bt->target    = sink_blk;
                                bt->arg_count = 0u;
                                bt->args      = NULL;
                                break;
                            }
                        }
                        pir_fn_append_inst(fn, &fn->blocks.data[sink_blk].insts, exit_st);
                        pir_fn_append_inst(fn, &fn->blocks.data[sink_blk].insts, sjmp);
                        *rebuilt_needed = true;
                    }
                }
            }

            promoted = true;
        }
    }

    free(after_st);
    free(in_child);
    return promoted;
}

static uint32_t licm_ssa_lp_idx(const PirLoop *lp, PirBlockId b) {
    for (uint32_t k = 0u; k < lp->blocks.len; ++k) {
        if (lp->blocks.data[k] == b) return k;
    }
    return UINT32_MAX;
}

/* Generalized loop-local SSA scalar promotion for loop-invariant addresses with
 * multiple stores, conditional updates (e.g. struct fields written inside an `if`),
 * or multiple loop exits.
 * - Case A (always safe when all other stores in lp are NoAlias via TBAA/AA):
 *   carries the address value across the loop in SSA block parameters and eliminates
 *   all MUST-alias reloads while keeping stores in place when MAY-alias loads, traps,
 *   or tight register budgets prevent store sinking.
 * - Case B (when alias-free & trap-free): sinks all stores out of the loop to exit
 *   edges, tracking an exact 1-bit `dirty` flag (only when dirtiness at an exit is
 *   dynamic) so zero speculative stores are ever emitted on non-writing paths. */
static bool licm_try_promote_ssa_inv_mem(PirModule *mod, PirFunction *fn,
                                         const PirTargetSpec *target,
                                         const PirCfg *cfg, const PirDom *dom,
                                         PirLoopInfo *li, uint32_t lidx,
                                         bool has_barrier, bool has_call,
                                         const LicmNonEsc *non_esc,
                                         bool *rebuilt_needed) {
    enum { SSA_MAX_BLKS = 48u, SSA_MAX_TRIED = 32u };

    PirLoop *lp = &li->loops.data[lidx];
    if (!target || lp->blocks.len == 0u || lp->blocks.len > SSA_MAX_BLKS) return false;

    bool has_writing_call = has_call && licm_loop_has_writing_call(mod, fn, lp);
    bool only_non_esc = (has_barrier || has_writing_call);
    if (only_non_esc && (!non_esc || !non_esc->non_esc)) return false;

    PirBlockId h = lp->header;
    if (lp->blocks.data[0] != h) return false;

    uint32_t nlb = lp->blocks.len;

    /* Collect all in-loop latches of lp (supports both single-latch loops and multi-latch
     * FSM switch loops where each state arm branches directly back to h). */
    uint32_t latch_idxs[SSA_MAX_BLKS];
    uint32_t n_latches = 0u;
    for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
        PirBlockId p = cfg->preds[h].data[pi];
        if (!cfg->reachable[p]) return false;
        if (p < lp->num_blocks && lp->in_loop[p]) {
            uint32_t l_idx = licm_ssa_lp_idx(lp, p);
            if (l_idx == UINT32_MAX || n_latches >= SSA_MAX_BLKS) return false;
            const PirBlock *lblk_chk = &fn->blocks.data[p];
            if (lblk_chk->insts.len == 0u) return false;
            PirOpcode lop = fn->insts.data[lblk_chk->insts.data[lblk_chk->insts.len - 1u]].op;
            if (lop != PIR_OP_JMP && lop != PIR_OP_BR && lop != PIR_OP_SWITCH) return false;
            latch_idxs[n_latches++] = l_idx;
        }
    }
    if (n_latches == 0u) return false;

    /* Identify blocks belonging to any inner cycle (natural child loop or inner cycle
     * not passing through h). For outer loops, we allow promoting a field `ptr` whenever
     * NO store inside any inner cycle aliases `ptr`, and every non-header backedge inside
     * `lp` is a natural backedge dominated by its target. */
    bool in_child[SSA_MAX_BLKS];
    memset(in_child, 0, sizeof(in_child));
    if (!pir_loop_is_innermost(li, lidx)) {
        for (uint32_t ci = 0u; ci < li->loops.len; ++ci) {
            if (ci == lidx) continue;
            const PirLoop *cl = &li->loops.data[ci];
            if (cl->header < lp->num_blocks && lp->in_loop[cl->header] &&
                cl->blocks.len < lp->blocks.len) {
                for (uint32_t cbi = 0u; cbi < cl->blocks.len; ++cbi) {
                    uint32_t idx_c = licm_ssa_lp_idx(lp, cl->blocks.data[cbi]);
                    if (idx_c != UINT32_MAX) in_child[idx_c] = true;
                }
            }
        }
        bool vis_cyc[SSA_MAX_BLKS];
        uint32_t stk_cyc[SSA_MAX_BLKS];
        for (uint32_t start_k = 1u; start_k < nlb; ++start_k) {
            if (in_child[start_k]) continue;
            PirBlockId start_b = lp->blocks.data[start_k];
            memset(vis_cyc, 0, sizeof(vis_cyc));
            uint32_t top = 0u;
            for (uint32_t si = 0u; si < cfg->succs[start_b].len; ++si) {
                PirBlockId nxt = cfg->succs[start_b].data[si];
                if (nxt == start_b) { in_child[start_k] = true; break; }
                if (nxt != h && nxt < lp->num_blocks && lp->in_loop[nxt]) {
                    uint32_t nk = licm_ssa_lp_idx(lp, nxt);
                    if (nk != UINT32_MAX && !vis_cyc[nk]) {
                        vis_cyc[nk] = true;
                        stk_cyc[top++] = nk;
                    }
                }
            }
            while (top > 0u && !in_child[start_k]) {
                uint32_t cur_k = stk_cyc[--top];
                PirBlockId cur_b = lp->blocks.data[cur_k];
                for (uint32_t si = 0u; si < cfg->succs[cur_b].len; ++si) {
                    PirBlockId nxt = cfg->succs[cur_b].data[si];
                    if (nxt == start_b) { in_child[start_k] = true; break; }
                    if (nxt != h && nxt < lp->num_blocks && lp->in_loop[nxt]) {
                        uint32_t nk = licm_ssa_lp_idx(lp, nxt);
                        if (nk != UINT32_MAX && !vis_cyc[nk]) {
                            vis_cyc[nk] = true;
                            stk_cyc[top++] = nk;
                        }
                    }
                }
            }
        }
    }

    /* Require all predecessors of every block in lp to be reachable, every non-header block
     * to have at least one forward predecessor in RPO order, and any non-header backedge
     * p -> bk (rpo_num[p] >= rpo_num[bk]) to be a natural inner-loop backedge dominated by bk. */
    for (uint32_t k = 0u; k < nlb; ++k) {
        PirBlockId bk = lp->blocks.data[k];
        if (cfg->preds[bk].len == 0u) return false;
        uint32_t n_fwd = 0u;
        for (uint32_t pi = 0u; pi < cfg->preds[bk].len; ++pi) {
            PirBlockId p = cfg->preds[bk].data[pi];
            if (!cfg->reachable[p]) return false;
            if (bk != h) {
                if (p >= lp->num_blocks || !lp->in_loop[p]) return false;
                if (cfg->rpo_num[p] < cfg->rpo_num[bk]) {
                    n_fwd++;
                } else {
                    uint32_t pk_idx = licm_ssa_lp_idx(lp, p);
                    if (pk_idx == UINT32_MAX || !in_child[k] || !in_child[pk_idx] ||
                        !pir_dom_dominates(dom, bk, p)) {
                        return false;
                    }
                }
            }
        }
        if (bk != h && n_fwd == 0u) return false;
    }

    uint32_t gp_budget = (target->caps.alloc_gpr == 0u) ? 16u
                       : (target->caps.alloc_gpr > 4u)  ? (uint32_t)(target->caps.alloc_gpr - 4u)
                                                        : 1u;
    uint32_t fp_budget = (target->caps.alloc_fpr == 0u) ? gp_budget
                       : (target->caps.alloc_fpr > 4u)  ? (uint32_t)(target->caps.alloc_fpr - 4u)
                                                        : 1u;
    uint32_t hdr_gp_params = 0u, hdr_fp_params = 0u;
    {
        const PirBlock *hblk_cnt = &fn->blocks.data[h];
        for (uint32_t pk = 0u; pk < hblk_cnt->params.len; ++pk) {
            PirValueId pv = hblk_cnt->params.data[pk];
            if (pv < fn->values.len && pir_type_is_float(fn->values.data[pv].type) &&
                target->caps.alloc_fpr > 0u) {
                hdr_fp_params++;
            } else {
                hdr_gp_params++;
            }
        }
    }

    PirOperand tried_ptrs[SSA_MAX_TRIED];
    uint32_t n_tried = 0u;

    for (uint32_t bi = 0u; bi < nlb; ++bi) {
        if (in_child[bi]) continue;
        PirBlockId sb = lp->blocks.data[bi];
        const PirBlock *sblk = &fn->blocks.data[sb];

        for (uint32_t sj = 0u; sj < sblk->insts.len; ++sj) {
            PirInstId st_id = sblk->insts.data[sj];
            const PirInst *st = &fn->insts.data[st_id];
            if (st->op != PIR_OP_STORE || (st->flags & PIR_FLAG_VOLATILE) != 0u) continue;
            if (st->ty.kind != PIR_TYPE_SCALAR || st->operand_count < 2u) continue;
            if (st->operands[0].kind == PIR_OPER_UNDEF ||
                pir_op_is_tls_sym(mod, &st->operands[0])) {
                continue;
            }
            bool uses_fp = pir_type_is_float(st->ty) && target->caps.alloc_fpr > 0u;
            if (uses_fp ? (hdr_fp_params >= fp_budget) : (hdr_gp_params >= gp_budget)) continue;

            PirOperand ptr = st->operands[1];
            if (!licm_op_is_hoist_inv(mod, fn, lp, ptr, 0u)) continue;
            uint32_t ssz = pir_type_bits(st->ty, target->ptr_bytes) / 8u;
            if (ssz == 0u) continue;

            bool already_tried = false;
            for (uint32_t t = 0u; t < n_tried; ++t) {
                if (pir_operand_eq_exact(tried_ptrs[t], ptr)) {
                    already_tried = true;
                    break;
                }
            }
            if (already_tried) continue;
            if (n_tried < SSA_MAX_TRIED) tried_ptrs[n_tried++] = ptr;

            PirPtrInfo pinfo = pir_alias_decompose(fn, ptr, target->ptr_bytes);
            bool ptr_non_esc = (pinfo.kind == PIR_PTR_ALLOCA && non_esc && non_esc->non_esc &&
                                pinfo.obj_id < non_esc->cap && non_esc->non_esc[pinfo.obj_id]);
            bool has_local_unwind = false;
            if (only_non_esc) {
                if (!ptr_non_esc ||
                    !licm_loop_calls_ignore_alloca(mod, fn, lp, non_esc, pinfo.obj_id,
                                                   target->ptr_bytes, &has_local_unwind)) {
                    continue;
                }
            }

            PirType sty     = st->ty;
            uint8_t st_tbaa = licm_inst_tbaa(st);
            uint32_t sline  = st->src_line;
            uint32_t sloc   = st->loc_idx;

            /* Full-loop TBAA/AA audit: every other store must be NoAlias, no store inside
             * any inner child cycle may alias ptr, and every MUST-alias store/load must
             * share exact scalar type and address space. */
            uint32_t n_must_stores = 0u;
            uint32_t n_must_loads  = 0u;
            uint32_t min_st_align  = 0u;
            bool has_bad_store     = false;
            bool has_other_may_ld  = false;
            bool has_trap_or_call  = false;
            bool hdr_access_guar   = false;
            bool hdr_had_hazard    = false;
            bool blk_has_store[SSA_MAX_BLKS];
            memset(blk_has_store, 0, sizeof(blk_has_store));

            for (uint32_t k2 = 0u; k2 < nlb && !has_bad_store; ++k2) {
                const PirBlock *b2 = &fn->blocks.data[lp->blocks.data[k2]];
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    const PirInst *i2 = &fn->insts.data[b2->insts.data[j2]];
                    uint32_t i2_eff = pir_inst_effects(mod, fn, i2);
                    if ((i2_eff & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
                        has_trap_or_call = true;
                    }
                    if (i2->op == PIR_OP_STORE) {
                        uint32_t s2 = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                        PirAliasResult ar = (s2 > 0u && i2->operand_count >= 2u)
                            ? licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                    i2->operands[1], s2, licm_inst_tbaa(i2),
                                                    target->ptr_bytes)
                            : PIR_ALIAS_MAY;
                        if (ar == PIR_ALIAS_NO) continue;
                        if (in_child[k2]) {
                            has_bad_store = true;
                            break;
                        }
                        if (ar == PIR_ALIAS_MUST && pir_type_eq(i2->ty, sty) &&
                            (i2->flags & PIR_FLAG_VOLATILE) == 0u &&
                            i2->operands[0].kind != PIR_OPER_UNDEF &&
                            !pir_op_is_tls_sym(mod, &i2->operands[0]) &&
                            i2->operands[1].type.addrspace == ptr.type.addrspace) {
                            n_must_stores++;
                            blk_has_store[k2] = true;
                            uint32_t ea = (i2->align > 0u) ? i2->align : ssz;
                            if (min_st_align == 0u || ea < min_st_align) min_st_align = ea;
                        } else {
                            has_bad_store = true;
                            break;
                        }
                    } else if (i2->op == PIR_OP_LOAD) {
                        uint32_t lsz = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                        PirAliasResult ar = (lsz > 0u && i2->operand_count >= 1u)
                            ? licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                    i2->operands[0], lsz, licm_inst_tbaa(i2),
                                                    target->ptr_bytes)
                            : PIR_ALIAS_MAY;
                        if (ar == PIR_ALIAS_NO) continue;
                        if (ar == PIR_ALIAS_MUST && pir_type_eq(i2->ty, sty) &&
                            (i2->flags & PIR_FLAG_VOLATILE) == 0u &&
                            i2->results[0] != PIR_INVALID_ID &&
                            i2->operands[0].type.addrspace == ptr.type.addrspace) {
                            n_must_loads++;
                            uint32_t ea = (i2->align > 0u) ? i2->align : ssz;
                            if (min_st_align == 0u || ea < min_st_align) min_st_align = ea;
                            if (k2 == 0u && !hdr_had_hazard) hdr_access_guar = true;
                        } else {
                            has_other_may_ld = true;
                        }
                    }
                    if (k2 == 0u && !hdr_had_hazard &&
                        ((i2_eff & PIR_EFF_MAY_TRAP) != 0u ||
                         ((i2_eff & PIR_EFF_REAL_CALL) != 0u &&
                          !licm_is_pure_hoistable(mod, fn, i2)))) {
                        hdr_had_hazard = true;
                    }
                }
            }
            if (has_bad_store || n_must_stores == 0u || n_must_loads == 0u) continue;

            /* Inspect loop exit edges to decide Case B (store sinking) eligibility. */
            uint32_t n_exit_edges = 0u;
            bool exits_ok = true;
            bool blk_exits[SSA_MAX_BLKS];
            memset(blk_exits, 0, sizeof(blk_exits));
            for (uint32_t k2 = 0u; k2 < nlb; ++k2) {
                const PirBlock *b2 = &fn->blocks.data[lp->blocks.data[k2]];
                if (b2->insts.len == 0u) { exits_ok = false; break; }
                const PirInst *t2 = &fn->insts.data[b2->insts.data[b2->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(t2);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBlockId dst = pir_inst_target_const(t2, ti)->target;
                    if (dst >= lp->num_blocks || !lp->in_loop[dst]) {
                        if (t2->op != PIR_OP_JMP && t2->op != PIR_OP_BR) exits_ok = false;
                        blk_exits[k2] = true;
                        n_exit_edges++;
                    }
                }
            }
            bool can_sink = exits_ok && n_exit_edges >= 1u && n_exit_edges <= 4u &&
                            !has_other_may_ld && !has_local_unwind &&
                            (!has_trap_or_call || ptr_non_esc);

            /* 2-pass exact abstract dirty analysis (0 = clean, 1 = definitely written,
             * 2 = dynamically written) so we only allocate a 1-bit `dirty` flag when an
             * exit edge is genuinely dynamic (never emits a speculative store!). */
            uint8_t in_d[SSA_MAX_BLKS];
            uint8_t out_d[SSA_MAX_BLKS];
            memset(in_d, 0, sizeof(in_d));
            memset(out_d, 0, sizeof(out_d));
            bool need_dyn_dirty = false;
            bool uncond_wb = false;
            if (can_sink) {
                uint8_t hdr_d = 0u;
                for (int pass = 0; pass < 2; ++pass) {
                    for (uint32_t k2 = 0u; k2 < nlb; ++k2) {
                        if (k2 == 0u) {
                            in_d[k2] = hdr_d;
                        } else {
                            PirBlockId bk = lp->blocks.data[k2];
                            bool has_0 = false, has_1 = false, has_2 = false;
                            for (uint32_t pi = 0u; pi < cfg->preds[bk].len; ++pi) {
                                PirBlockId p = cfg->preds[bk].data[pi];
                                if (cfg->rpo_num[p] >= cfg->rpo_num[bk]) continue;
                                uint32_t pidx = licm_ssa_lp_idx(lp, p);
                                if (pidx == UINT32_MAX) { has_2 = true; break; }
                                if (out_d[pidx] == 0u) has_0 = true;
                                else if (out_d[pidx] == 1u) has_1 = true;
                                else has_2 = true;
                            }
                            in_d[k2] = (has_2 || (has_0 && has_1)) ? 2u : (has_1 ? 1u : 0u);
                        }
                        out_d[k2] = blk_has_store[k2] ? 1u : in_d[k2];
                    }
                    if (pass == 0) {
                        bool any_latch_dirty = false;
                        for (uint32_t lki = 0u; lki < n_latches; ++lki) {
                            if (out_d[latch_idxs[lki]] != 0u) {
                                any_latch_dirty = true;
                                break;
                            }
                        }
                        if (any_latch_dirty) hdr_d = 2u;
                        else break;
                    }
                }
                for (uint32_t k2 = 0u; k2 < nlb; ++k2) {
                    if (blk_exits[k2] && out_d[k2] == 2u) {
                        need_dyn_dirty = true;
                        break;
                    }
                }
                if (need_dyn_dirty &&
                    ptr_non_esc && pinfo.kind == PIR_PTR_ALLOCA &&
                    pinfo.has_offset && pinfo.offset >= 0 &&
                    pinfo.obj_id < fn->insts.len &&
                    fn->insts.data[pinfo.obj_id].op == PIR_OP_ALLOCA_PTR) {
                    const PirInst *al = &fn->insts.data[pinfo.obj_id];
                    uint32_t al_align = al->align ? al->align : 1u;
                    uint32_t chk_align = (min_st_align > 0u) ? min_st_align : ssz;
                    if ((uint64_t)pinfo.offset <= al->imm_u64 &&
                        (uint64_t)ssz <= al->imm_u64 - (uint64_t)pinfo.offset &&
                        (chk_align <= 1u ||
                         (al_align >= chk_align && ((uint64_t)pinfo.offset % chk_align) == 0u)) &&
                        alloca_init_dominates(mod, fn, dom, h, pinfo.obj_id,
                                              (uint64_t)pinfo.offset, ssz, target->ptr_bytes)) {
                        need_dyn_dirty = false;
                        uncond_wb = true;
                    }
                }
                if (need_dyn_dirty &&
                    (pir_target_is_tight_regs(target) ||
                     hdr_gp_params + (uses_fp ? 1u : 2u) > gp_budget)) {
                    /* Tight register budget: fall back to Case A (zero extra dirty reg). */
                    can_sink       = false;
                    need_dyn_dirty = false;
                }
            }

            /* Ensure dedicated preheader before checking preheader store forwarding. */
            uint32_t prev_nblks = fn->blocks.len;
            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
            if (pre == PIR_INVALID_ID) continue;
            if (fn->blocks.len != prev_nblks) {
                *rebuilt_needed = true;
                return true;
            }
            {
                bool all_preds_ok = true;
                for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
                    PirBlockId p = cfg->preds[h].data[pi];
                    if (!cfg->reachable[p] ||
                        (p != pre && (p >= lp->num_blocks || !lp->in_loop[p]))) {
                        all_preds_ok = false;
                        break;
                    }
                }
                const PirBlock *pblk_chk = &fn->blocks.data[pre];
                if (!all_preds_ok || pblk_chk->insts.len == 0u ||
                    fn->insts.data[pblk_chk->insts.data[pblk_chk->insts.len - 1u]].op != PIR_OP_JMP) {
                    continue;
                }
            }

            /* Try forwarding an existing store to ptr in preheader (zero speculation). */
            PirOperand init_op;
            memset(&init_op, 0, sizeof(init_op));
            bool has_init = false;
            {
                const PirBlock *pblk = &fn->blocks.data[pre];
                for (uint32_t pj = pblk->insts.len; pj > 0u; --pj) {
                    const PirInst *pi_ins = &fn->insts.data[pblk->insts.data[pj - 1u]];
                    if (pi_ins->op == PIR_OP_STORE) {
                        if ((pi_ins->flags & PIR_FLAG_VOLATILE) != 0u) break;
                        uint32_t psz = pir_type_bits(pi_ins->ty, target->ptr_bytes) / 8u;
                        if (psz == 0u) break;
                        PirAliasResult ar = licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                                  pi_ins->operands[1], psz,
                                                                  licm_inst_tbaa(pi_ins),
                                                                  target->ptr_bytes);
                        if (ar == PIR_ALIAS_MUST && pir_type_eq(pi_ins->ty, sty) &&
                            pi_ins->operands[0].kind != PIR_OPER_UNDEF &&
                            !pir_op_is_tls_sym(mod, &pi_ins->operands[0])) {
                            init_op  = pi_ins->operands[0];
                            if (init_op.kind == PIR_OPER_IMM_INT ||
                                init_op.kind == PIR_OPER_IMM_FLOAT) {
                                init_op.type = sty;
                            }
                            has_init = true;
                            break;
                        }
                        if (ar != PIR_ALIAS_NO) break;
                    } else if ((pir_inst_effects(mod, fn, pi_ins) &
                                (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
                        break;
                    }
                }
            }

            uint32_t eff_align = (min_st_align > 0u) ? min_st_align : ((ssz > 0u) ? ssz : 1u);
            if (!has_init && !hdr_access_guar &&
                !licm_ptr_is_deref_safe(mod, fn, target, cfg, dom, lp, h,
                                        ptr, ssz, eff_align)) {
                continue;
            }

            /* === Commit loop-local SSA promotion for `ptr` === */
            PirOperand pre_ptr = op_is_invariant(fn, lp, ptr)
                               ? ptr
                               : licm_materialize_in_preheader(mod, fn, lp, pre, ptr, 0u, NULL, 0u);
            if (!has_init) {
                PirValueId lv = pir_fn_new_val(mod, fn, "lprom_init", sty, pre, PIR_INVALID_ID, 0u);
                PirInst lins = pir_make_inst(PIR_OP_LOAD, sty, sline, sloc);
                lins.align         = eff_align;
                lins.tbaa          = st_tbaa;
                lins.operand_count = 1u;
                lins.operands      = pir_alloc_ops(mod, 1u);
                lins.operands[0]   = pre_ptr;
                lins.results[0]    = lv;
                licm_insert_before_term(fn, pre, lins);
                init_op = pir_op_val(lv, sty);
            }

            uint32_t orig_nvals  = fn->values.len;
            uint32_t orig_ninsts = fn->insts.len;
            PirValueId *alias = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) *
                                                     sizeof(PirValueId));
            bool *rm_inst = (bool *)calloc(orig_ninsts > 0u ? orig_ninsts : 1u, sizeof(bool));
            if (!alias || !rm_inst) abort();
            for (uint32_t v = 0u; v < orig_nvals; ++v) alias[v] = PIR_INVALID_ID;

            PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
            uint32_t acc_pidx = fn->blocks.data[h].params.len;
            PirValueId acc_v = pir_fn_new_val(mod, fn, "lprom", sty, h, PIR_INVALID_ID, acc_pidx);
            PIR_VEC_PUSH(&fn->blocks.data[h].params, acc_v);

            PirValueId dirty_v = PIR_INVALID_ID;
            if (can_sink && need_dyn_dirty) {
                uint32_t dpidx = fn->blocks.data[h].params.len;
                dirty_v = pir_fn_new_val(mod, fn, "lprom_d", i8_ty, h, PIR_INVALID_ID, dpidx);
                PIR_VEC_PUSH(&fn->blocks.data[h].params, dirty_v);
            }

            PirOperand out_val[SSA_MAX_BLKS];
            PirOperand out_dirty[SSA_MAX_BLKS];
            memset(out_val, 0, sizeof(out_val));
            memset(out_dirty, 0, sizeof(out_dirty));

            for (uint32_t k2 = 0u; k2 < nlb; ++k2) {
                PirBlockId bk = lp->blocks.data[k2];
                PirOperand cur_val;
                PirOperand cur_dirty = pir_op_imm_i(0u, false, i8_ty);

                if (k2 == 0u) {
                    cur_val = pir_op_val(acc_v, sty);
                    if (can_sink && need_dyn_dirty) {
                        cur_dirty = pir_op_val(dirty_v, i8_ty);
                    } else if (can_sink && uncond_wb && in_d[0] != 0u) {
                        cur_dirty = pir_op_imm_i(1u, false, i8_ty);
                    }
                } else {
                    uint32_t first_pidx = UINT32_MAX;
                    for (uint32_t pi = 0u; pi < cfg->preds[bk].len; ++pi) {
                        PirBlockId p = cfg->preds[bk].data[pi];
                        if (cfg->rpo_num[p] < cfg->rpo_num[bk]) {
                            first_pidx = licm_ssa_lp_idx(lp, p);
                            break;
                        }
                    }
                    PirOperand first_v = out_val[first_pidx];
                    bool same_v = true;
                    for (uint32_t pi = 0u; pi < cfg->preds[bk].len; ++pi) {
                        PirBlockId p = cfg->preds[bk].data[pi];
                        if (cfg->rpo_num[p] >= cfg->rpo_num[bk]) continue;
                        uint32_t pidx = licm_ssa_lp_idx(lp, p);
                        if (!pir_operand_eq_exact(first_v, out_val[pidx])) {
                            same_v = false;
                            break;
                        }
                    }
                    if (same_v) {
                        cur_val = first_v;
                    } else {
                        uint32_t bp_idx = fn->blocks.data[bk].params.len;
                        PirValueId bp_v = pir_fn_new_val(mod, fn, "lprom_m", sty, bk,
                                                         PIR_INVALID_ID, bp_idx);
                        PIR_VEC_PUSH(&fn->blocks.data[bk].params, bp_v);
                        for (uint32_t pi = 0u; pi < cfg->preds[bk].len; ++pi) {
                            PirBlockId p = cfg->preds[bk].data[pi];
                            PirOperand edge_v = (cfg->rpo_num[p] < cfg->rpo_num[bk])
                                              ? out_val[licm_ssa_lp_idx(lp, p)]
                                              : pir_op_val(bp_v, sty);
                            PirInstId ptid = fn->blocks.data[p].insts.data[
                                fn->blocks.data[p].insts.len - 1u];
                            licm_append_all_edge_args(mod, &fn->insts.data[ptid], bk, edge_v);
                        }
                        cur_val = pir_op_val(bp_v, sty);
                    }

                    if (can_sink && need_dyn_dirty) {
                        PirOperand first_d = out_dirty[first_pidx];
                        bool same_d = true;
                        for (uint32_t pi = 0u; pi < cfg->preds[bk].len; ++pi) {
                            PirBlockId p = cfg->preds[bk].data[pi];
                            if (cfg->rpo_num[p] >= cfg->rpo_num[bk]) continue;
                            uint32_t pidx = licm_ssa_lp_idx(lp, p);
                            if (!pir_operand_eq_exact(first_d, out_dirty[pidx])) {
                                same_d = false;
                                break;
                            }
                        }
                        if (same_d) {
                            cur_dirty = first_d;
                        } else {
                            uint32_t bp_idx = fn->blocks.data[bk].params.len;
                            PirValueId bp_d = pir_fn_new_val(mod, fn, "lprom_dm", i8_ty, bk,
                                                             PIR_INVALID_ID, bp_idx);
                            PIR_VEC_PUSH(&fn->blocks.data[bk].params, bp_d);
                            for (uint32_t pi = 0u; pi < cfg->preds[bk].len; ++pi) {
                                PirBlockId p = cfg->preds[bk].data[pi];
                                PirOperand edge_d = (cfg->rpo_num[p] < cfg->rpo_num[bk])
                                                  ? out_dirty[licm_ssa_lp_idx(lp, p)]
                                                  : pir_op_val(bp_d, i8_ty);
                                PirInstId ptid = fn->blocks.data[p].insts.data[
                                    fn->blocks.data[p].insts.len - 1u];
                                licm_append_all_edge_args(mod, &fn->insts.data[ptid], bk, edge_d);
                            }
                            cur_dirty = pir_op_val(bp_d, i8_ty);
                        }
                    } else if (can_sink) {
                        cur_dirty = (in_d[k2] == 1u || (uncond_wb && in_d[k2] != 0u))
                                  ? pir_op_imm_i(1u, false, i8_ty)
                                  : pir_op_imm_i(0u, false, i8_ty);
                    }
                }

                uint32_t blen = fn->blocks.data[bk].insts.len;
                for (uint32_t j2 = 0u; j2 < blen; ++j2) {
                    PirInstId iid2 = fn->blocks.data[bk].insts.data[j2];
                    if (iid2 >= orig_ninsts) continue;
                    PirInst *i2 = &fn->insts.data[iid2];
                    if (i2->op == PIR_OP_LOAD && (i2->flags & PIR_FLAG_VOLATILE) == 0u &&
                        pir_type_eq(i2->ty, sty) && i2->results[0] != PIR_INVALID_ID &&
                        i2->operands[0].type.addrspace == ptr.type.addrspace &&
                        licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                              i2->operands[0], ssz, licm_inst_tbaa(i2),
                                              target->ptr_bytes) == PIR_ALIAS_MUST) {
                        if (cur_val.kind == PIR_OPER_VAL) {
                            if (i2->results[0] < orig_nvals) {
                                alias[i2->results[0]] = cur_val.u.val;
                            }
                            rm_inst[iid2] = true;
                        } else {
                            pir_init_materialize_inst(mod, i2, sty, cur_val);
                            i2->tbaa = 0u;
                        }
                    } else if (i2->op == PIR_OP_STORE && (i2->flags & PIR_FLAG_VOLATILE) == 0u &&
                               pir_type_eq(i2->ty, sty) &&
                               i2->operands[1].type.addrspace == ptr.type.addrspace &&
                               licm_alias_query_tbaa(mod, fn, non_esc, ptr, ssz, st_tbaa,
                                                     i2->operands[1], ssz, licm_inst_tbaa(i2),
                                                     target->ptr_bytes) == PIR_ALIAS_MUST) {
                        PirOperand sv = i2->operands[0];
                        pir_ops_resolve_alias(alias, orig_nvals, &sv, 1u);
                        if (sv.kind == PIR_OPER_IMM_INT || sv.kind == PIR_OPER_IMM_FLOAT) {
                            sv.type = sty;
                        }
                        cur_val   = sv;
                        cur_dirty = pir_op_imm_i(1u, false, i8_ty);
                        if (can_sink) rm_inst[iid2] = true;
                    }
                }
                out_val[k2]   = cur_val;
                out_dirty[k2] = cur_dirty;
            }

            /* Wire pre -> h and all latch -> h edge arguments. */
            {
                PirInstId pre_tid = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
                licm_append_all_edge_args(mod, &fn->insts.data[pre_tid], h, init_op);
                if (can_sink && need_dyn_dirty) {
                    licm_append_all_edge_args(mod, &fn->insts.data[pre_tid], h,
                                              pir_op_imm_i(0u, false, i8_ty));
                }
                for (uint32_t lki = 0u; lki < n_latches; ++lki) {
                    uint32_t l_idx = latch_idxs[lki];
                    PirBlockId lb = lp->blocks.data[l_idx];
                    PirInstId latch_tid = fn->blocks.data[lb].insts.data[fn->blocks.data[lb].insts.len - 1u];
                    licm_append_all_edge_args(mod, &fn->insts.data[latch_tid], h, out_val[l_idx]);
                    if (can_sink && need_dyn_dirty) {
                        licm_append_all_edge_args(mod, &fn->insts.data[latch_tid], h,
                                                  out_dirty[l_idx]);
                    }
                }
            }

            pir_fn_apply_val_alias(fn, alias, orig_nvals);
            for (uint32_t k2 = 0u; k2 < nlb; ++k2) {
                pir_ops_resolve_alias(alias, orig_nvals, &out_val[k2], 1u);
            }

            /* Compact out removed loads (and removed stores in Case B). */
            for (uint32_t k2 = 0u; k2 < nlb; ++k2) {
                PirBlock *b2 = &fn->blocks.data[lp->blocks.data[k2]];
                uint32_t out_n = 0u;
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    PirInstId iid2 = b2->insts.data[j2];
                    if (iid2 < orig_ninsts && rm_inst[iid2]) continue;
                    b2->insts.data[out_n++] = iid2;
                }
                b2->insts.len = out_n;
            }

            /* Case B: emit sound writeback blocks along each exiting edge. */
            if (can_sink) {
                for (uint32_t k2 = 0u; k2 < nlb; ++k2) {
                    if (!blk_exits[k2]) continue;
                    uint64_t dc = 0u;
                    bool d_is_const = pir_op_const_int(fn, out_dirty[k2], &dc);
                    if (d_is_const && dc == 0u) continue;

                    PirBlockId bk = lp->blocks.data[k2];
                    PirInstId b_tid = fn->blocks.data[bk].insts.data[fn->blocks.data[bk].insts.len - 1u];
                    uint32_t nt = pir_inst_target_count(&fn->insts.data[b_tid]);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        const PirBranchTarget *bt_ro = pir_inst_target_const(&fn->insts.data[b_tid], ti);
                        PirBlockId orig_tgt = bt_ro->target;
                        if (orig_tgt < lp->num_blocks && lp->in_loop[orig_tgt]) continue;

                        uint32_t orig_argc   = bt_ro->arg_count;
                        PirOperand *orig_args = bt_ro->args;
                        uint32_t t_line      = fn->insts.data[b_tid].src_line;
                        uint32_t t_loc       = fn->insts.data[b_tid].loc_idx;

                        PirInst wb_st = pir_make_inst(PIR_OP_STORE, sty, sline, sloc);
                        wb_st.align         = eff_align;
                        wb_st.tbaa          = st_tbaa;
                        wb_st.operand_count = 2u;
                        wb_st.operands      = pir_alloc_ops(mod, 2u);
                        wb_st.operands[0]   = out_val[k2];
                        wb_st.operands[1]   = pre_ptr;

                        PirBlockId wb_blk = pir_fn_new_block(mod, fn, "lprom_wb",
                                                             fn->blocks.data[orig_tgt].src_line);
                        PirInst wb_jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                                       t_line, t_loc);
                        wb_jmp.targets[0].target    = orig_tgt;
                        wb_jmp.targets[0].arg_count = orig_argc;
                        if (orig_argc > 0u && orig_args) {
                            wb_jmp.targets[0].args = pir_alloc_ops(mod, orig_argc);
                            memcpy(wb_jmp.targets[0].args, orig_args,
                                   (size_t)orig_argc * sizeof(PirOperand));
                        }
                        pir_fn_append_inst(fn, &fn->blocks.data[wb_blk].insts, wb_st);
                        pir_fn_append_inst(fn, &fn->blocks.data[wb_blk].insts, wb_jmp);

                        PirBlockId redir_blk = wb_blk;
                        if (!d_is_const) {
                            PirBlockId chk_blk = pir_fn_new_block(mod, fn, "lprom_chk",
                                                                  fn->blocks.data[orig_tgt].src_line);
                            PirInst chk_br = pir_make_inst(PIR_OP_BR,
                                                           pir_type_scalar(PIR_SCALAR_VOID),
                                                           t_line, t_loc);
                            chk_br.operand_count      = 1u;
                            chk_br.operands           = pir_alloc_ops(mod, 1u);
                            chk_br.operands[0]        = out_dirty[k2];
                            chk_br.targets[0].target    = wb_blk;
                            chk_br.targets[0].arg_count = 0u;
                            chk_br.targets[0].args      = NULL;
                            chk_br.targets[1].target    = orig_tgt;
                            chk_br.targets[1].arg_count = orig_argc;
                            chk_br.targets[1].args      = orig_args;
                            pir_fn_append_inst(fn, &fn->blocks.data[chk_blk].insts, chk_br);
                            redir_blk = chk_blk;
                        }

                        PirBranchTarget *bt_mut = pir_inst_target(&fn->insts.data[b_tid], ti);
                        bt_mut->target    = redir_blk;
                        bt_mut->arg_count = 0u;
                        bt_mut->args      = NULL;
                        *rebuilt_needed   = true;
                    }
                }
            }

            free(rm_inst);
            free(alias);
            pir_fn_sanitize_dbg_refs(fn);
            return true;
        }
    }

    return false;
}

static bool licm_safe_mul_i64(int64_t a, int64_t b, int64_t *out) {
    if (a == 0 || b == 0) {
        *out = 0;
        return true;
    }
    if ((a == INT64_MIN && b == -1) || (b == INT64_MIN && a == -1)) {
        return false;
    }
    if (a > 0) {
        if (b > 0) {
            if (a > INT64_MAX / b) return false;
        } else {
            if (b < INT64_MIN / a) return false;
        }
    } else {
        if (b > 0) {
            if (a < INT64_MIN / b) return false;
        } else {
            if (b < INT64_MAX / a) return false;
        }
    }
    *out = a * b;
    return true;
}

static PirOperand licm_imm_i64(int64_t v, PirType ty) {
    uint64_t mag = (v < 0) ? (UINT64_C(0) - (uint64_t)v) : (uint64_t)v;
    return pir_op_imm_i(mag, v < 0, ty);
}

typedef struct {
    bool       is_ptr_iv;
    uint32_t   iv_pidx;
    PirValueId iv_val;
    PirType    iv_ty;
    bool       is_narrow_i32;
    int64_t    iv_step;
    PirOperand base_ptr;
    bool       has_base_inv_off;
    PirOperand base_inv_off;
    PirOperand inv_term;
    bool       has_inv_term;
    int64_t    inv_term_coeff;
    int64_t    iv_coeff;
    int64_t    const_off;
    int64_t    delta_iter;
} LicmLcAddr;

static bool licm_lc_peel_int_affine(const PirModule *mod, const PirFunction *fn,
                                    const PirLoop *lp, PirOperand op,
                                    PirValueId iv, bool is_narrow_i32, bool in_narrow_i32,
                                    bool iv_nonneg, int64_t iv_min,
                                    PirType cur_ty,
                                    int64_t *iv_coeff_out, int64_t *const_out,
                                    bool *has_inv_out, PirOperand *inv_out,
                                    int64_t *inv_coeff_out, uint32_t depth) {
    if (depth > 8u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;

    if (op.u.val == iv) {
        if (is_narrow_i32 != in_narrow_i32) return false;
        *iv_coeff_out  = 1;
        *const_out     = 0;
        *has_inv_out   = false;
        *inv_coeff_out = 0;
        memset(inv_out, 0, sizeof(*inv_out));
        return true;
    }

    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *ins = &fn->insts.data[did];
    if (licm_has_trap_flag(ins->flags)) return false;

    if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u) {
        return licm_lc_peel_int_affine(mod, fn, lp, ins->operands[0], iv,
                                       is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                       iv_coeff_out, const_out, has_inv_out,
                                       inv_out, inv_coeff_out, depth + 1u);
    }

    if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
        is_narrow_i32 && !in_narrow_i32 &&
        cur_ty.kind == PIR_TYPE_SCALAR && cur_ty.u.scalar == PIR_SCALAR_I64 &&
        pir_scalar_int_bits(ins->operands[0].type) == 32u) {
        return licm_lc_peel_int_affine(mod, fn, lp, ins->operands[0], iv,
                                       true, true, iv_nonneg, iv_min,
                                       pir_type_scalar(PIR_SCALAR_I32),
                                       iv_coeff_out, const_out, has_inv_out,
                                       inv_out, inv_coeff_out, depth + 1u);
    }

    /* Handle zext.i64 of a narrow i32 affine expression when the i32 value is provably
     * non-negative on every iteration (so zext.i64 == sext.i64 identically). */
    if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u &&
        is_narrow_i32 && !in_narrow_i32 &&
        cur_ty.kind == PIR_TYPE_SCALAR && cur_ty.u.scalar == PIR_SCALAR_I64 &&
        pir_scalar_int_bits(ins->operands[0].type) == 32u) {
        int64_t ic = 0, kc = 0, inc = 0;
        bool hi = false;
        PirOperand io;
        memset(&io, 0, sizeof(io));
        if (!licm_lc_peel_int_affine(mod, fn, lp, ins->operands[0], iv,
                                     true, true, iv_nonneg, iv_min,
                                     pir_type_scalar(PIR_SCALAR_I32),
                                     &ic, &kc, &hi, &io, &inc, depth + 1u)) {
            return false;
        }
        bool nonneg_ok = false;
        uint64_t umax = 0u;
        if (licm_bounded_u64_max(fn, ins->operands[0], 0u, &umax) &&
            umax <= UINT64_C(0x7FFFFFFF)) {
            nonneg_ok = true;
        } else if (iv_nonneg && ic > 0) {
            int64_t min_prod = 0, min_val = 0;
            if (licm_safe_mul_i64(ic, iv_min, &min_prod) &&
                pir_safe_add_i64(min_prod, kc, &min_val) && min_val >= 0) {
                if (!hi) {
                    nonneg_ok = true;
                } else if (inc > 0 && licm_bounded_u64_max(fn, io, 0u, &umax) &&
                           umax <= UINT64_C(0x7FFFFFFF)) {
                    nonneg_ok = true;
                }
            }
        }
        if (!nonneg_ok) return false;
        *iv_coeff_out  = ic;
        *const_out     = kc;
        *has_inv_out   = hi;
        *inv_out       = io;
        *inv_coeff_out = inc;
        return true;
    }

    if (!pir_type_eq(ins->ty, cur_ty)) return false;
    uint32_t cur_bits = pir_scalar_int_bits(cur_ty);
    if (cur_bits == 0u || cur_bits > 64u) return false;

    if (in_narrow_i32 && (ins->flags & PIR_FLAG_UNSAFE_S) == 0u) {
        return false;
    }

    if (ins->op == PIR_OP_ADD && ins->operand_count == 2u) {
        for (int side = 0; side < 2; ++side) {
            PirOperand c_op = ins->operands[side];
            PirOperand v_op = ins->operands[1 - side];
            uint64_t cu = 0u;
            if (pir_op_const_int(fn, c_op, &cu)) {
                int64_t cs = pir_sext_bits(cu, cur_bits);
                if (!licm_lc_peel_int_affine(mod, fn, lp, v_op, iv,
                                             is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                             iv_coeff_out, const_out, has_inv_out,
                                             inv_out, inv_coeff_out, depth + 1u)) {
                    continue;
                }
                return pir_safe_add_i64(*const_out, cs, const_out);
            }
        }
        for (int side = 0; side < 2; ++side) {
            PirOperand i_op = ins->operands[side];
            PirOperand v_op = ins->operands[1 - side];
            if (op_is_invariant(fn, lp, i_op) && i_op.kind != PIR_OPER_UNDEF &&
                !pir_op_is_tls_sym(mod, &i_op) && pir_type_eq(i_op.type, cur_ty)) {
                if (!licm_lc_peel_int_affine(mod, fn, lp, v_op, iv,
                                             is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                             iv_coeff_out, const_out, has_inv_out,
                                             inv_out, inv_coeff_out, depth + 1u)) {
                    continue;
                }
                if (*has_inv_out) return false;
                *has_inv_out   = true;
                *inv_out       = i_op;
                *inv_coeff_out = 1;
                return true;
            }
        }
        return false;
    }

    if (ins->op == PIR_OP_SUB && ins->operand_count == 2u) {
        uint64_t cu = 0u;
        if (pir_op_const_int(fn, ins->operands[1], &cu)) {
            int64_t cs = pir_sext_bits(cu, cur_bits);
            if (cs == INT64_MIN) return false;
            if (!licm_lc_peel_int_affine(mod, fn, lp, ins->operands[0], iv,
                                         is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                         iv_coeff_out, const_out, has_inv_out,
                                         inv_out, inv_coeff_out, depth + 1u)) {
                return false;
            }
            return pir_safe_add_i64(*const_out, -cs, const_out);
        }
        if (pir_op_const_int(fn, ins->operands[0], &cu)) {
            int64_t cs = pir_sext_bits(cu, cur_bits);
            if (!licm_lc_peel_int_affine(mod, fn, lp, ins->operands[1], iv,
                                         is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                         iv_coeff_out, const_out, has_inv_out,
                                         inv_out, inv_coeff_out, depth + 1u)) {
                return false;
            }
            if (*iv_coeff_out == INT64_MIN || *const_out == INT64_MIN ||
                (*has_inv_out && *inv_coeff_out == INT64_MIN)) {
                return false;
            }
            *iv_coeff_out = -(*iv_coeff_out);
            *const_out    = -(*const_out);
            if (*has_inv_out) *inv_coeff_out = -(*inv_coeff_out);
            return pir_safe_add_i64(*const_out, cs, const_out);
        }
        if (op_is_invariant(fn, lp, ins->operands[0]) &&
            ins->operands[0].kind != PIR_OPER_UNDEF &&
            !pir_op_is_tls_sym(mod, &ins->operands[0]) &&
            pir_type_eq(ins->operands[0].type, cur_ty)) {
            if (!licm_lc_peel_int_affine(mod, fn, lp, ins->operands[1], iv,
                                         is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                         iv_coeff_out, const_out, has_inv_out,
                                         inv_out, inv_coeff_out, depth + 1u)) {
                return false;
            }
            if (*has_inv_out || *iv_coeff_out == INT64_MIN || *const_out == INT64_MIN) {
                return false;
            }
            *iv_coeff_out  = -(*iv_coeff_out);
            *const_out     = -(*const_out);
            *has_inv_out   = true;
            *inv_out       = ins->operands[0];
            *inv_coeff_out = 1;
            return true;
        }
        if (op_is_invariant(fn, lp, ins->operands[1]) &&
            ins->operands[1].kind != PIR_OPER_UNDEF &&
            !pir_op_is_tls_sym(mod, &ins->operands[1]) &&
            pir_type_eq(ins->operands[1].type, cur_ty)) {
            if (!licm_lc_peel_int_affine(mod, fn, lp, ins->operands[0], iv,
                                         is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                         iv_coeff_out, const_out, has_inv_out,
                                         inv_out, inv_coeff_out, depth + 1u)) {
                return false;
            }
            if (*has_inv_out) return false;
            *has_inv_out   = true;
            *inv_out       = ins->operands[1];
            *inv_coeff_out = -1;
            return true;
        }
        return false;
    }

    if (ins->op == PIR_OP_SHL && ins->operand_count == 2u && !in_narrow_i32) {
        uint64_t sh = 0u;
        if (!pir_op_const_int(fn, ins->operands[1], &sh) || sh < 1u || sh > 4u) return false;
        int64_t mult = INT64_C(1) << (uint32_t)sh;
        if (!licm_lc_peel_int_affine(mod, fn, lp, ins->operands[0], iv,
                                     is_narrow_i32, false, iv_nonneg, iv_min, cur_ty,
                                     iv_coeff_out, const_out, has_inv_out,
                                     inv_out, inv_coeff_out, depth + 1u)) {
            return false;
        }
        if (!licm_safe_mul_i64(*iv_coeff_out, mult, iv_coeff_out) ||
            !licm_safe_mul_i64(*const_out, mult, const_out)) {
            return false;
        }
        if (*has_inv_out && !licm_safe_mul_i64(*inv_coeff_out, mult, inv_coeff_out)) {
            return false;
        }
        return true;
    }

    if (ins->op == PIR_OP_MUL && ins->operand_count == 2u) {
        for (int side = 0; side < 2; ++side) {
            uint64_t cu = 0u;
            if (!pir_op_const_int(fn, ins->operands[side], &cu)) continue;
            int64_t mult = pir_sext_bits(cu, cur_bits);
            if (mult == 0 || mult < -65536 || mult > 65536) continue;
            if (!licm_lc_peel_int_affine(mod, fn, lp, ins->operands[1 - side], iv,
                                         is_narrow_i32, in_narrow_i32, iv_nonneg, iv_min, cur_ty,
                                         iv_coeff_out, const_out, has_inv_out,
                                         inv_out, inv_coeff_out, depth + 1u)) {
                continue;
            }
            if (!licm_safe_mul_i64(*iv_coeff_out, mult, iv_coeff_out) ||
                !licm_safe_mul_i64(*const_out, mult, const_out)) {
                return false;
            }
            if (*has_inv_out && !licm_safe_mul_i64(*inv_coeff_out, mult, inv_coeff_out)) {
                return false;
            }
            return true;
        }
        return false;
    }

    return false;
}

static bool licm_lc_decompose_ptr(const PirModule *mod, const PirFunction *fn,
                                  const PirCfg *cfg, const PirLoop *lp, PirOperand ptr_op,
                                  uint8_t ptr_bytes, PirBlockId latch,
                                  LicmLcAddr *out) {
    memset(out, 0, sizeof(*out));
    uint32_t ptr_bits = (uint32_t)ptr_bytes * 8u;
    if (ptr_bits != 32u && ptr_bits != 64u) return false;
    PirType idx_ty = pir_ptr_idx_type(ptr_bytes);

    /* Peel outer constant ptr_adds, 1 loop-invariant non-constant ptr_add (2-level
     * e.g. ptr_add(ptr_add(base, j*1600), i*8)), copies, and ptr bitcasts. */
    int64_t outer_off = 0;
    PirOperand cur = ptr_op;
    const PirInst *var_pa = NULL;
    bool has_base_inv_off = false;
    PirOperand base_inv_off;
    memset(&base_inv_off, 0, sizeof(base_inv_off));

    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) return false;
        const PirValueDef *vd = &fn->values.data[cur.u.val];
        if (vd->def_inst == PIR_INVALID_ID) {
            /* Check if cur is a stepping pointer IV header param. */
            if (vd->def_block == lp->header &&
                vd->type.kind == PIR_TYPE_SCALAR && vd->type.u.scalar == PIR_SCALAR_PTR) {
                PirOperand back_op;
                if (!licm_get_header_edge_arg(fn, latch, lp->header, vd->param_index, &back_op)) {
                    return false;
                }
                if (back_op.kind != PIR_OPER_VAL || back_op.u.val >= fn->values.len) return false;
                PirInstId bid = fn->values.data[back_op.u.val].def_inst;
                if (bid == PIR_INVALID_ID || bid >= fn->insts.len) return false;
                const PirInst *bi = &fn->insts.data[bid];
                if (bi->op != PIR_OP_PTR_ADD || bi->operand_count != 2u ||
                    !pir_type_eq(bi->ty, idx_ty) ||
                    bi->operands[0].kind != PIR_OPER_VAL || bi->operands[0].u.val != cur.u.val) {
                    return false;
                }
                uint64_t su = 0u;
                if (!pir_op_const_int(fn, bi->operands[1], &su)) return false;
                int64_t ss = pir_sext_bits(su, ptr_bits);
                if (ss == 0 || ss < -65536 || ss > 65536) return false;

                out->is_ptr_iv        = true;
                out->iv_pidx          = vd->param_index;
                out->iv_val           = cur.u.val;
                out->iv_ty            = vd->type;
                out->iv_step          = ss;
                out->has_base_inv_off = has_base_inv_off;
                out->base_inv_off     = base_inv_off;
                out->const_off        = outer_off;
                out->delta_iter       = ss;
                return true;
            }
            return false;
        }
        if (vd->def_inst >= fn->insts.len) return false;
        const PirInst *ins = &fn->insts.data[vd->def_inst];
        if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) || pir_inst_is_ptr_bitcast(ins)) {
            cur = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
            pir_type_eq(ins->ty, idx_ty)) {
            uint64_t cu = 0u;
            if (pir_op_const_int(fn, ins->operands[1], &cu)) {
                int64_t cs = pir_sext_bits(cu, ptr_bits);
                if (!pir_safe_add_i64(outer_off, cs, &outer_off)) return false;
                cur = ins->operands[0];
                continue;
            }
            if (!has_base_inv_off &&
                ins->operands[0].kind == PIR_OPER_VAL &&
                !op_is_invariant(fn, lp, ins->operands[0]) &&
                ins->operands[1].kind != PIR_OPER_UNDEF &&
                op_is_invariant(fn, lp, ins->operands[1]) &&
                !pir_op_is_tls_sym(mod, &ins->operands[1]) &&
                pir_type_eq(ins->operands[1].type, idx_ty)) {
                has_base_inv_off = true;
                base_inv_off     = ins->operands[1];
                cur              = ins->operands[0];
                continue;
            }
            var_pa = ins;
            break;
        }
        return false;
    }
    if (!var_pa) return false;

    /* Peel constant ptr_adds (and at most 1 loop-invariant non-constant ptr_add if none
     * was peeled above) on var_pa's base pointer to canonicalize base across split/unsplit forms. */
    PirOperand base_cur = var_pa->operands[0];
    int64_t base_off = 0;
    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        if (base_cur.kind != PIR_OPER_VAL || base_cur.u.val >= fn->values.len) break;
        PirInstId bdid = fn->values.data[base_cur.u.val].def_inst;
        if (bdid == PIR_INVALID_ID || bdid >= fn->insts.len) break;
        const PirInst *bi = &fn->insts.data[bdid];
        if ((bi->op == PIR_OP_COPY && bi->operand_count >= 1u) || pir_inst_is_ptr_bitcast(bi)) {
            base_cur = bi->operands[0];
            continue;
        }
        if (bi->op == PIR_OP_PTR_ADD && bi->operand_count == 2u && pir_type_eq(bi->ty, idx_ty)) {
            uint64_t cu = 0u;
            if (pir_op_const_int(fn, bi->operands[1], &cu)) {
                int64_t cs = pir_sext_bits(cu, ptr_bits);
                if (!pir_safe_add_i64(base_off, cs, &base_off)) return false;
                base_cur = bi->operands[0];
                continue;
            }
            if (!has_base_inv_off &&
                bi->operands[0].kind == PIR_OPER_VAL &&
                bi->operands[0].u.val < fn->values.len &&
                op_is_invariant(fn, lp, bi->operands[0]) &&
                !pir_op_is_tls_sym(mod, &bi->operands[0]) &&
                bi->operands[1].kind != PIR_OPER_UNDEF &&
                op_is_invariant(fn, lp, bi->operands[1]) &&
                !pir_op_is_tls_sym(mod, &bi->operands[1]) &&
                pir_type_eq(bi->operands[1].type, idx_ty)) {
                has_base_inv_off = true;
                base_inv_off     = bi->operands[1];
                base_cur         = bi->operands[0];
                continue;
            }
        }
        break;
    }
    if (base_cur.kind != PIR_OPER_VAL || base_cur.u.val >= fn->values.len ||
        !op_is_invariant(fn, lp, base_cur) || pir_op_is_tls_sym(mod, &base_cur)) {
        return false;
    }

    int64_t combined_base_off = 0;
    if (!pir_safe_add_i64(outer_off, base_off, &combined_base_off)) return false;

    /* Try each integer IV header param on lp->header. */
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    for (uint32_t pidx = 0u; pidx < hblk->params.len; ++pidx) {
        PirValueId iv = hblk->params.data[pidx];
        if (iv >= fn->values.len) continue;
        PirType iv_ty = fn->values.data[iv].type;
        uint32_t iv_bits = pir_scalar_int_bits(iv_ty);
        bool is_narrow_i32 = (ptr_bits == 64u && iv_bits == 32u);
        if (iv_bits == 0u || (iv_bits != ptr_bits && !is_narrow_i32)) continue;

        PirOperand back_op;
        if (!licm_get_header_edge_arg(fn, latch, lp->header, pidx, &back_op)) continue;
        if (back_op.kind != PIR_OPER_VAL || back_op.u.val >= fn->values.len) continue;
        PirInstId nid = fn->values.data[back_op.u.val].def_inst;
        if (nid == PIR_INVALID_ID || nid >= fn->insts.len) continue;
        const PirInst *ni = &fn->insts.data[nid];
        if (!pir_type_eq(ni->ty, iv_ty) || licm_has_trap_flag(ni->flags)) continue;
        if (is_narrow_i32 && (ni->flags & PIR_FLAG_UNSAFE_S) == 0u) continue;

        int64_t iv_step = 0;
        bool step_ok = false;
        if (ni->op == PIR_OP_ADD && ni->operand_count == 2u) {
            uint64_t su = 0u;
            if (ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == iv &&
                pir_op_const_int(fn, ni->operands[1], &su)) {
                iv_step = pir_sext_bits(su, iv_bits);
                step_ok = true;
            } else if (ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val == iv &&
                       pir_op_const_int(fn, ni->operands[0], &su)) {
                iv_step = pir_sext_bits(su, iv_bits);
                step_ok = true;
            }
        } else if (ni->op == PIR_OP_SUB && ni->operand_count == 2u) {
            uint64_t su = 0u;
            if (ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == iv &&
                pir_op_const_int(fn, ni->operands[1], &su)) {
                int64_t ss = pir_sext_bits(su, iv_bits);
                if (ss != INT64_MIN) {
                    iv_step = -ss;
                    step_ok = true;
                }
            }
        }
        if (!step_ok || iv_step == 0 || iv_step < -16 || iv_step > 16) continue;

        /* Determine whether a narrow i32 IV is provably non-negative on every iteration
         * (all non-loop entry values >= 0, iv_step > 0, and latch step carries [unsafe_s]). */
        bool iv_nonneg = false;
        int64_t iv_min = 0;
        if (is_narrow_i32 && iv_step > 0 && cfg) {
            bool all_ok = true;
            bool saw_pred = false;
            for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
                PirBlockId pb = cfg->preds[lp->header].data[pi];
                if (pb >= fn->blocks.len || !cfg->reachable[pb]) continue;
                if (pb < lp->num_blocks && lp->in_loop[pb]) continue;
                PirOperand init_op;
                if (!licm_get_header_edge_arg(fn, pb, lp->header, pidx, &init_op)) {
                    all_ok = false;
                    break;
                }
                PirOperand rinit = licm_resolve_preheader_init(fn, cfg, pb, init_op);
                uint64_t iu = 0u;
                int64_t pmin = 0;
                if (pir_op_const_int(fn, rinit, &iu)) {
                    pmin = pir_sext_bits(iu, 32u);
                    if (pmin < 0) {
                        all_ok = false;
                        break;
                    }
                } else if (licm_bounded_u64_max(fn, rinit, 0u, &iu) &&
                           iu <= UINT64_C(0x7FFFFFFF)) {
                    pmin = 0;
                } else {
                    all_ok = false;
                    break;
                }
                if (!saw_pred || pmin < iv_min) iv_min = pmin;
                saw_pred = true;
            }
            if (all_ok && saw_pred && iv_min >= 0) {
                iv_nonneg = true;
            }
        }

        int64_t iv_coeff = 0, expr_const = 0, inv_coeff = 0;
        bool has_inv = false;
        PirOperand inv_term;
        memset(&inv_term, 0, sizeof(inv_term));
        if (!licm_lc_peel_int_affine(mod, fn, lp, var_pa->operands[1], iv,
                                     is_narrow_i32, false, iv_nonneg, iv_min, idx_ty,
                                     &iv_coeff, &expr_const, &has_inv, &inv_term,
                                     &inv_coeff, 0u)) {
            continue;
        }
        if (iv_coeff == 0) continue;

        int64_t total_const = 0;
        int64_t delta_iter  = 0;
        if (!pir_safe_add_i64(combined_base_off, expr_const, &total_const)) continue;
        if (!licm_safe_mul_i64(iv_step, iv_coeff, &delta_iter) || delta_iter == 0) continue;

        out->is_ptr_iv        = false;
        out->iv_pidx          = pidx;
        out->iv_val           = iv;
        out->iv_ty            = iv_ty;
        out->is_narrow_i32    = is_narrow_i32;
        out->iv_step          = iv_step;
        out->base_ptr         = base_cur;
        out->has_base_inv_off = has_base_inv_off;
        out->base_inv_off     = base_inv_off;
        out->inv_term         = inv_term;
        out->has_inv_term     = has_inv;
        out->inv_term_coeff   = inv_coeff;
        out->iv_coeff         = iv_coeff;
        out->const_off        = total_const;
        out->delta_iter       = delta_iter;
        return true;
    }

    return false;
}

static bool licm_lc_segment_alias_free(const PirModule *mod, const PirFunction *fn,
                                       const LicmNonEsc *non_esc,
                                       PirBlockId blk_id, uint32_t start_j, uint32_t end_j,
                                       PirOperand ref_ptr, uint32_t ref_sz, uint8_t ref_tbaa,
                                       uint8_t ptr_bytes) {
    const PirBlock *blk = &fn->blocks.data[blk_id];
    if (end_j > blk->insts.len) end_j = blk->insts.len;
    PirPtrInfo ref_info = pir_alias_decompose(fn, ref_ptr, ptr_bytes);
    bool ref_non_esc = (ref_info.kind == PIR_PTR_ALLOCA && non_esc && non_esc->non_esc &&
                        ref_info.obj_id < non_esc->cap && non_esc->non_esc[ref_info.obj_id]);
    for (uint32_t j = start_j; j < end_j; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->op == PIR_OP_STORE) {
            if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) return false;
            uint32_t sz2 = pir_type_bits(ins->ty, ptr_bytes) / 8u;
            if (sz2 == 0u) return false;
            if (licm_alias_query_tbaa(mod, fn, non_esc, ref_ptr, ref_sz, ref_tbaa,
                                      ins->operands[1], sz2, licm_inst_tbaa(ins),
                                      ptr_bytes) != PIR_ALIAS_NO) {
                return false;
            }
        } else if ((pir_inst_effects(mod, fn, ins) &
                    (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
            if (!ref_non_esc ||
                !licm_inst_ignores_alloca(mod, fn, non_esc, ins, ref_info.obj_id,
                                          ptr_bytes, NULL)) {
                return false;
            }
        }
    }
    return true;
}

static PirOperand licm_lc_emit_scaled_idx(PirModule *mod, PirFunction *fn, PirBlockId pre,
                                          PirOperand op, int64_t coeff, PirType idx_ty,
                                          uint32_t line, uint32_t loc) {
    if (op.kind == PIR_OPER_IMM_INT) {
        uint64_t raw = op.u.imm_int.is_negative ? (UINT64_C(0) - op.u.imm_int.lo) : op.u.imm_int.lo;
        uint32_t obits = pir_scalar_int_bits(op.type);
        int64_t sv = (obits > 0u && obits < 64u) ? pir_sext_bits(raw, obits) : (int64_t)raw;
        op = licm_imm_i64(sv, idx_ty);
    } else if (!pir_type_eq(op.type, idx_ty)) {
        PirValueId sxv = pir_fn_new_val(mod, fn, "lcsr_x", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst sx = pir_make_inst(PIR_OP_SEXT, idx_ty, line, loc);
        sx.operand_count = 1u;
        sx.operands      = pir_alloc_ops(mod, 1u);
        sx.operands[0]   = op;
        sx.results[0]    = sxv;
        licm_insert_before_term(fn, pre, sx);
        op = pir_op_val(sxv, idx_ty);
    }
    if (coeff == 1) return op;
    if (coeff == -1) {
        PirValueId nv = pir_fn_new_val(mod, fn, "lcsr_n", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst ng = pir_make_inst(PIR_OP_SUB, idx_ty, line, loc);
        ng.operand_count = 2u;
        ng.operands      = pir_alloc_ops(mod, 2u);
        ng.operands[0]   = pir_op_imm_i(0u, false, idx_ty);
        ng.operands[1]   = op;
        ng.results[0]    = nv;
        licm_insert_before_term(fn, pre, ng);
        return pir_op_val(nv, idx_ty);
    }
    bool neg = (coeff < 0);
    uint64_t abs_c = neg ? (UINT64_C(0) - (uint64_t)coeff) : (uint64_t)coeff;
    PirOperand res = op;
    if ((abs_c & (abs_c - 1u)) == 0u) {
        uint32_t sh = 0u;
        while ((abs_c >> sh) > 1u) sh++;
        PirValueId sv = pir_fn_new_val(mod, fn, "lcsr_s", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst si = pir_make_inst(PIR_OP_SHL, idx_ty, line, loc);
        si.operand_count = 2u;
        si.operands      = pir_alloc_ops(mod, 2u);
        si.operands[0]   = op;
        si.operands[1]   = pir_op_imm_i(sh, false, idx_ty);
        si.results[0]    = sv;
        licm_insert_before_term(fn, pre, si);
        res = pir_op_val(sv, idx_ty);
        if (neg) {
            PirValueId nv = pir_fn_new_val(mod, fn, "lcsr_n", idx_ty, pre, PIR_INVALID_ID, 0u);
            PirInst ng = pir_make_inst(PIR_OP_SUB, idx_ty, line, loc);
            ng.operand_count = 2u;
            ng.operands      = pir_alloc_ops(mod, 2u);
            ng.operands[0]   = pir_op_imm_i(0u, false, idx_ty);
            ng.operands[1]   = res;
            ng.results[0]    = nv;
            licm_insert_before_term(fn, pre, ng);
            res = pir_op_val(nv, idx_ty);
        }
        return res;
    }
    PirValueId mv = pir_fn_new_val(mod, fn, "lcsr_m", idx_ty, pre, PIR_INVALID_ID, 0u);
    PirInst mi = pir_make_inst(PIR_OP_MUL, idx_ty, line, loc);
    mi.operand_count = 2u;
    mi.operands      = pir_alloc_ops(mod, 2u);
    mi.operands[0]   = op;
    mi.operands[1]   = licm_imm_i64(coeff, idx_ty);
    mi.results[0]    = mv;
    licm_insert_before_term(fn, pre, mi);
    return pir_op_val(mv, idx_ty);
}

/* Materialize `p_load_at_init` in `pre` and either forward from a dominating preheader
 * store or emit the preheader initial load. Shared by store-to-load and read-to-read SR. */
static PirOperand licm_lc_materialize_init_val(PirModule *mod, PirFunction *fn,
                                               const PirCfg *cfg, const LicmNonEsc *non_esc,
                                               PirBlockId pre, const LicmLcAddr *ld_a,
                                               PirOperand iv_init_op, PirType ptr_ty,
                                               PirType idx_ty, PirType sty,
                                               uint32_t ssz, uint32_t ld_align,
                                               uint8_t ld_tbaa,
                                               uint32_t ld_line, uint32_t ld_loc,
                                               uint8_t ptr_bytes) {
    uint32_t pre_orig_insts = fn->blocks.data[pre].insts.len - 1u;

    PirOperand p_init;
    memset(&p_init, 0, sizeof(p_init));
    if (ld_a->is_ptr_iv) {
        p_init = iv_init_op;
        if (ld_a->has_base_inv_off) {
            PirValueId pbv = pir_fn_new_val(mod, fn, "lcsr_pb", ptr_ty, pre, PIR_INVALID_ID, 0u);
            PirInst pbi = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ld_line, ld_loc);
            pbi.operand_count = 2u;
            pbi.operands      = pir_alloc_ops(mod, 2u);
            pbi.operands[0]   = p_init;
            pbi.operands[1]   = ld_a->base_inv_off;
            pbi.results[0]    = pbv;
            licm_insert_before_term(fn, pre, pbi);
            p_init = pir_op_val(pbv, ptr_ty);
        }
        if (ld_a->const_off != 0) {
            PirValueId pv = pir_fn_new_val(mod, fn, "lcsr_p0", ptr_ty, pre, PIR_INVALID_ID, 0u);
            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ld_line, ld_loc);
            pa.operand_count = 2u;
            pa.operands      = pir_alloc_ops(mod, 2u);
            pa.operands[0]   = p_init;
            pa.operands[1]   = licm_imm_i64(ld_a->const_off, idx_ty);
            pa.results[0]    = pv;
            licm_insert_before_term(fn, pre, pa);
            p_init = pir_op_val(pv, ptr_ty);
        }
    } else {
        PirOperand base_p = ld_a->base_ptr;
        if (ld_a->has_base_inv_off) {
            PirValueId pbv = pir_fn_new_val(mod, fn, "lcsr_pb", ptr_ty, pre, PIR_INVALID_ID, 0u);
            PirInst pbi = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ld_line, ld_loc);
            pbi.operand_count = 2u;
            pbi.operands      = pir_alloc_ops(mod, 2u);
            pbi.operands[0]   = base_p;
            pbi.operands[1]   = ld_a->base_inv_off;
            pbi.results[0]    = pbv;
            licm_insert_before_term(fn, pre, pbi);
            base_p = pir_op_val(pbv, ptr_ty);
        }
        PirOperand rinit = licm_resolve_preheader_init(fn, cfg, pre, iv_init_op);
        uint64_t iu = 0u;
        bool has_dyn_off = false;
        PirOperand dyn_off;
        memset(&dyn_off, 0, sizeof(dyn_off));
        int64_t total_const = ld_a->const_off;

        if (pir_op_const_int(fn, rinit, &iu)) {
            uint32_t ibits = pir_scalar_int_bits(ld_a->iv_ty);
            int64_t is = pir_sext_bits(iu, ibits);
            int64_t prod = 0;
            if (licm_safe_mul_i64(is, ld_a->iv_coeff, &prod) &&
                pir_safe_add_i64(total_const, prod, &total_const)) {
                /* folded into total_const */
            } else {
                dyn_off = licm_lc_emit_scaled_idx(mod, fn, pre, iv_init_op,
                                                  ld_a->iv_coeff, idx_ty,
                                                  ld_line, ld_loc);
                has_dyn_off = true;
            }
        } else {
            dyn_off = licm_lc_emit_scaled_idx(mod, fn, pre, iv_init_op,
                                              ld_a->iv_coeff, idx_ty,
                                              ld_line, ld_loc);
            has_dyn_off = true;
        }

        if (ld_a->has_inv_term) {
            PirOperand it = licm_lc_emit_scaled_idx(mod, fn, pre, ld_a->inv_term,
                                                    ld_a->inv_term_coeff, idx_ty,
                                                    ld_line, ld_loc);
            if (has_dyn_off) {
                PirValueId av = pir_fn_new_val(mod, fn, "lcsr_a", idx_ty, pre, PIR_INVALID_ID, 0u);
                PirInst ad = pir_make_inst(PIR_OP_ADD, idx_ty, ld_line, ld_loc);
                ad.operand_count = 2u;
                ad.operands      = pir_alloc_ops(mod, 2u);
                ad.operands[0]   = dyn_off;
                ad.operands[1]   = it;
                ad.results[0]    = av;
                licm_insert_before_term(fn, pre, ad);
                dyn_off = pir_op_val(av, idx_ty);
            } else {
                dyn_off     = it;
                has_dyn_off = true;
            }
        }

        if (has_dyn_off) {
            if (total_const != 0) {
                PirValueId av = pir_fn_new_val(mod, fn, "lcsr_o", idx_ty, pre, PIR_INVALID_ID, 0u);
                PirInst ad = pir_make_inst(PIR_OP_ADD, idx_ty, ld_line, ld_loc);
                ad.operand_count = 2u;
                ad.operands      = pir_alloc_ops(mod, 2u);
                ad.operands[0]   = dyn_off;
                ad.operands[1]   = licm_imm_i64(total_const, idx_ty);
                ad.results[0]    = av;
                licm_insert_before_term(fn, pre, ad);
                dyn_off = pir_op_val(av, idx_ty);
            }
            PirValueId pv = pir_fn_new_val(mod, fn, "lcsr_p0", ptr_ty, pre, PIR_INVALID_ID, 0u);
            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ld_line, ld_loc);
            pa.operand_count = 2u;
            pa.operands      = pir_alloc_ops(mod, 2u);
            pa.operands[0]   = base_p;
            pa.operands[1]   = dyn_off;
            pa.results[0]    = pv;
            licm_insert_before_term(fn, pre, pa);
            p_init = pir_op_val(pv, ptr_ty);
        } else if (total_const != 0) {
            PirValueId pv = pir_fn_new_val(mod, fn, "lcsr_p0", ptr_ty, pre, PIR_INVALID_ID, 0u);
            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ld_line, ld_loc);
            pa.operand_count = 2u;
            pa.operands      = pir_alloc_ops(mod, 2u);
            pa.operands[0]   = base_p;
            pa.operands[1]   = licm_imm_i64(total_const, idx_ty);
            pa.results[0]    = pv;
            licm_insert_before_term(fn, pre, pa);
            p_init = pir_op_val(pv, ptr_ty);
        } else {
            p_init = base_p;
        }
    }

    PirOperand init_val;
    memset(&init_val, 0, sizeof(init_val));
    bool has_init_val = false;
    {
        const PirBlock *pblk_ro = &fn->blocks.data[pre];
        for (uint32_t pj = pre_orig_insts; pj > 0u; --pj) {
            const PirInst *pi = &fn->insts.data[pblk_ro->insts.data[pj - 1u]];
            if (pi->op == PIR_OP_STORE) {
                if ((pi->flags & PIR_FLAG_VOLATILE) != 0u) break;
                uint32_t psz = pir_type_bits(pi->ty, ptr_bytes) / 8u;
                if (psz == 0u) break;
                PirAliasResult ar = licm_alias_query_tbaa(mod, fn, non_esc, p_init, ssz, ld_tbaa,
                                                          pi->operands[1], psz, licm_inst_tbaa(pi),
                                                          ptr_bytes);
                if (ar == PIR_ALIAS_MUST && pir_type_eq(pi->ty, sty) &&
                    pi->operands[0].kind != PIR_OPER_UNDEF &&
                    !pir_op_is_tls_sym(mod, &pi->operands[0])) {
                    init_val     = pi->operands[0];
                    has_init_val = true;
                    break;
                }
                if (ar != PIR_ALIAS_NO) break;
            } else if ((pir_inst_effects(mod, fn, pi) &
                        (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
                break;
            }
        }
    }

    if (!has_init_val) {
        PirValueId lv = pir_fn_new_val(mod, fn, "lcsr_init", sty, pre, PIR_INVALID_ID, 0u);
        PirInst lins = pir_make_inst(PIR_OP_LOAD, sty, ld_line, ld_loc);
        lins.align         = ld_align;
        lins.tbaa          = ld_tbaa;
        lins.operand_count = 1u;
        lins.operands      = pir_alloc_ops(mod, 1u);
        lins.operands[0]   = p_init;
        lins.results[0]    = lv;
        licm_insert_before_term(fn, pre, lins);
        init_val = pir_op_val(lv, sty);
    }
    return init_val;
}

/* Loop-Carried Store-to-Load Scalar Replacement (e.g. fishpack trix.f DO 103 & DO 106):
 * In a single-latch 1-block rotated or 2-block loop, when a non-volatile load `ld = load p_load`
 * reads the exact address written by `st = store val, p_store` on the previous iteration
 * (`off(p_store) - off(p_load) == delta_iter`), carry `val` in a header scalar block parameter
 * initialized from `load p_load_at_init` (or forwarded store) in the preheader. */
static bool licm_try_loop_carried_sr(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                     const PirCfg *cfg, const PirDom *dom, PirLoopInfo *li,
                                     uint32_t lidx, bool has_barrier, bool has_call,
                                     const LicmNonEsc *non_esc, bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[lidx];
    if (!target) return false;
    bool only_non_esc = (has_barrier || has_call);
    if (only_non_esc && (!non_esc || !non_esc->non_esc)) return false;
    if (lp->blocks.len == 0u || lp->blocks.len > 2u) return false;

    PirBlockId h = lp->header;
    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;

    /* For a 2-block loop, require clean h -> latch -> h structure with no inner self-cycle. */
    if (lp->blocks.len == 2u) {
        if (latch == h) return false;
        for (uint32_t si = 0u; si < cfg->succs[h].len; ++si) {
            PirBlockId dst = cfg->succs[h].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst] && dst != latch) return false;
        }
        for (uint32_t si = 0u; si < cfg->succs[latch].len; ++si) {
            PirBlockId dst = cfg->succs[latch].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst] && dst != h) return false;
        }
    }

    for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
        if (!cfg->reachable[cfg->preds[h].data[pi]]) return false;
    }
    {
        const PirBlock *lblk_chk = &fn->blocks.data[latch];
        if (lblk_chk->insts.len == 0u) return false;
        PirOpcode lop = fn->insts.data[lblk_chk->insts.data[lblk_chk->insts.len - 1u]].op;
        if (lop != PIR_OP_JMP && lop != PIR_OP_BR && lop != PIR_OP_SWITCH) return false;
    }

    uint32_t gp_budget = (target->caps.alloc_gpr == 0u) ? 16u
                       : (target->caps.alloc_gpr > 4u)  ? (uint32_t)(target->caps.alloc_gpr - 4u)
                                                        : 1u;
    uint32_t fp_budget = (target->caps.alloc_fpr == 0u) ? gp_budget
                       : (target->caps.alloc_fpr > 4u)  ? (uint32_t)(target->caps.alloc_fpr - 4u)
                                                        : 1u;
    uint32_t hdr_gp_params = 0u, hdr_fp_params = 0u;
    {
        const PirBlock *hblk_cnt = &fn->blocks.data[h];
        for (uint32_t pk = 0u; pk < hblk_cnt->params.len; ++pk) {
            PirValueId pv = hblk_cnt->params.data[pk];
            if (pv < fn->values.len && pir_type_is_float(fn->values.data[pv].type) &&
                target->caps.alloc_fpr > 0u) {
                hdr_fp_params++;
            } else {
                hdr_gp_params++;
            }
        }
    }

    uint8_t ptr_bytes = target->ptr_bytes;
    PirType idx_ty = pir_ptr_idx_type(ptr_bytes);

    for (uint32_t sbi = 0u; sbi < lp->blocks.len; ++sbi) {
        PirBlockId sb = lp->blocks.data[sbi];
        if (!pir_dom_dominates(dom, sb, latch)) continue;
        const PirBlock *sblk = &fn->blocks.data[sb];

        for (uint32_t sj = 0u; sj < sblk->insts.len; ++sj) {
            PirInstId st_id = sblk->insts.data[sj];
            const PirInst *st = &fn->insts.data[st_id];
            if (st->op != PIR_OP_STORE || (st->flags & PIR_FLAG_VOLATILE) != 0u) continue;
            if (st->ty.kind != PIR_TYPE_SCALAR || st->operand_count < 2u) continue;
            if (st->operands[0].kind == PIR_OPER_UNDEF ||
                pir_op_is_tls_sym(mod, &st->operands[0])) {
                continue;
            }
            bool uses_fp = pir_type_is_float(st->ty) && target->caps.alloc_fpr > 0u;
            if (uses_fp ? (hdr_fp_params >= fp_budget) : (hdr_gp_params >= gp_budget)) continue;
            uint32_t ssz = pir_type_bits(st->ty, ptr_bytes) / 8u;
            if (ssz == 0u) continue;
            if (only_non_esc) {
                PirPtrInfo spi = pir_alias_decompose(fn, st->operands[1], ptr_bytes);
                if (spi.kind != PIR_PTR_ALLOCA || spi.obj_id >= non_esc->cap ||
                    !non_esc->non_esc[spi.obj_id]) {
                    continue;
                }
            }

            LicmLcAddr st_a;
            if (!licm_lc_decompose_ptr(mod, fn, cfg, lp, st->operands[1], ptr_bytes, latch, &st_a)) {
                continue;
            }

            /* Check Segment A: no aliasing write between st and latch end. */
            uint8_t st_tbaa = licm_inst_tbaa(st);
            if (!licm_lc_segment_alias_free(mod, fn, non_esc, sb, sj + 1u, sblk->insts.len,
                                            st->operands[1], ssz, st_tbaa, ptr_bytes)) {
                continue;
            }
            if (sb == h && h != latch &&
                !licm_lc_segment_alias_free(mod, fn, non_esc, latch, 0u,
                                            fn->blocks.data[latch].insts.len,
                                            st->operands[1], ssz, st_tbaa, ptr_bytes)) {
                continue;
            }

            /* Search for a matching load ld executing strictly before st in the iteration. */
            for (uint32_t lbi = 0u; lbi < lp->blocks.len; ++lbi) {
                PirBlockId lb = lp->blocks.data[lbi];
                if (!((lb == sb) || (lb == h && sb == latch && h != latch))) continue;
                const PirBlock *lblk = &fn->blocks.data[lb];
                uint32_t lj_limit = (lb == sb) ? sj : lblk->insts.len;

                for (uint32_t lj = 0u; lj < lj_limit; ++lj) {
                    PirInstId ld_id = lblk->insts.data[lj];
                    const PirInst *ld = &fn->insts.data[ld_id];
                    if (ld->op != PIR_OP_LOAD || (ld->flags & PIR_FLAG_VOLATILE) != 0u) continue;
                    if (ld->operand_count < 1u || ld->results[0] == PIR_INVALID_ID) continue;
                    if (!pir_type_eq(ld->ty, st->ty)) continue;
                    if (ld->operands[0].type.addrspace != st->operands[1].type.addrspace) continue;

                    LicmLcAddr ld_a;
                    if (!licm_lc_decompose_ptr(mod, fn, cfg, lp, ld->operands[0], ptr_bytes, latch, &ld_a)) {
                        continue;
                    }
                    if (ld_a.is_ptr_iv != st_a.is_ptr_iv ||
                        ld_a.iv_pidx != st_a.iv_pidx ||
                        ld_a.delta_iter != st_a.delta_iter ||
                        ld_a.has_base_inv_off != st_a.has_base_inv_off) {
                        continue;
                    }
                    if (ld_a.has_base_inv_off &&
                        !pir_operand_eq_exact(ld_a.base_inv_off, st_a.base_inv_off)) {
                        continue;
                    }
                    if (!ld_a.is_ptr_iv) {
                        if (!pir_operand_eq_exact(ld_a.base_ptr, st_a.base_ptr) ||
                            ld_a.iv_coeff != st_a.iv_coeff ||
                            ld_a.has_inv_term != st_a.has_inv_term) {
                            continue;
                        }
                        if (ld_a.has_inv_term &&
                            (ld_a.inv_term_coeff != st_a.inv_term_coeff ||
                             !pir_operand_eq_exact(ld_a.inv_term, st_a.inv_term))) {
                            continue;
                        }
                    }

                    /* Exact recurrence identity: p_load(k + 1) == p_store(k)
                     * iff ld_a.const_off + delta_iter == st_a.const_off. */
                    int64_t expected_st_off = 0;
                    if (!pir_safe_add_i64(ld_a.const_off, st_a.delta_iter, &expected_st_off) ||
                        expected_st_off != st_a.const_off) {
                        continue;
                    }

                    /* Check Segment B: no aliasing write between header entry and ld. */
                    uint8_t ld_tbaa = licm_inst_tbaa(ld);
                    if (lb == h) {
                        if (!licm_lc_segment_alias_free(mod, fn, non_esc, h, 0u, lj,
                                                        ld->operands[0], ssz, ld_tbaa, ptr_bytes)) {
                            continue;
                        }
                    } else {
                        if (!licm_lc_segment_alias_free(mod, fn, non_esc, h, 0u,
                                                        fn->blocks.data[h].insts.len,
                                                        ld->operands[0], ssz, ld_tbaa, ptr_bytes) ||
                            !licm_lc_segment_alias_free(mod, fn, non_esc, latch, 0u, lj,
                                                        ld->operands[0], ssz, ld_tbaa, ptr_bytes)) {
                            continue;
                        }
                    }

                    /* Ensure dedicated preheader before checking iter-0 execution guarantee. */
                    uint32_t prev_nblks = fn->blocks.len;
                    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
                    if (pre == PIR_INVALID_ID) continue;
                    if (fn->blocks.len != prev_nblks) {
                        *rebuilt_needed = true;
                        return true;
                    }
                    {
                        bool preds_ok = true;
                        for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
                            PirBlockId p = cfg->preds[h].data[pi];
                            if (!cfg->reachable[p] || (p != pre && p != latch)) {
                                preds_ok = false;
                                break;
                            }
                        }
                        if (!preds_ok) continue;
                        const PirBlock *pblk_chk = &fn->blocks.data[pre];
                        if (pblk_chk->insts.len == 0u ||
                            fn->insts.data[pblk_chk->insts.data[pblk_chk->insts.len - 1u]].op != PIR_OP_JMP) {
                            continue;
                        }
                    }

                    /* Zero-trip fault safety: pre-loading p_load_at_init in pre is only sound
                     * when ld is guaranteed to execute on iteration 0 (e.g. rotated 1-block loop). */
                    bool *in_child = (bool *)calloc(fn->blocks.len, sizeof(bool));
                    if (!in_child) abort();
                    bool ld_guaranteed = licm_store_guaranteed_on_entry(mod, fn, cfg, lp, pre,
                                                                        lb, lj, in_child);
                    free(in_child);
                    if (!ld_guaranteed) continue;

                    PirOperand iv_init_op;
                    if (!licm_get_header_edge_arg(fn, pre, h, ld_a.iv_pidx, &iv_init_op) ||
                        iv_init_op.kind == PIR_OPER_UNDEF ||
                        pir_op_is_tls_sym(mod, &iv_init_op)) {
                        continue;
                    }
                    if (ld->operands[0].kind != PIR_OPER_VAL ||
                        ld->operands[0].u.val >= fn->values.len) {
                        continue;
                    }
                    PirType ptr_ty = fn->values.data[ld->operands[0].u.val].type;
                    if (ld_a.is_ptr_iv) {
                        if (iv_init_op.kind != PIR_OPER_VAL ||
                            iv_init_op.u.val >= fn->values.len ||
                            !pir_type_eq(fn->values.data[iv_init_op.u.val].type, ptr_ty)) {
                            continue;
                        }
                    } else {
                        if (!pir_type_eq(fn->values.data[ld_a.base_ptr.u.val].type, ptr_ty)) {
                            continue;
                        }
                        if (iv_init_op.kind == PIR_OPER_IMM_INT) {
                            iv_init_op.type = ld_a.iv_ty;
                        }
                    }

                    /* Capture metadata before mutating fn->insts / fn->values. */
                    PirType    sty      = st->ty;
                    uint32_t   ld_align = ld->align;
                    uint32_t   ld_line  = ld->src_line;
                    uint32_t   ld_loc   = ld->loc_idx;
                    PirValueId ld_res   = ld->results[0];

                    PirOperand init_val = licm_lc_materialize_init_val(
                        mod, fn, cfg, non_esc, pre, &ld_a, iv_init_op, ptr_ty, idx_ty,
                        sty, ssz, ld_align, ld_tbaa, ld_line, ld_loc, ptr_bytes);

                    /* Re-fetch stored value after potential fn->insts realloc. */
                    PirOperand stored_val = fn->insts.data[st_id].operands[0];

                    /* Add loop-carried scalar parameter on h. */
                    uint32_t new_pidx = fn->blocks.data[h].params.len;
                    PirValueId prev_val = pir_fn_new_val(mod, fn, "lcsr", sty, h, PIR_INVALID_ID, new_pidx);
                    PIR_VEC_PUSH(&fn->blocks.data[h].params, prev_val);

                    /* Wire pre -> h with init_val and latch -> h with stored_val. */
                    PirInstId pre_tid   = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
                    PirInstId latch_tid = fn->blocks.data[latch].insts.data[fn->blocks.data[latch].insts.len - 1u];
                    licm_append_all_edge_args(mod, &fn->insts.data[pre_tid], h, init_val);
                    licm_append_all_edge_args(mod, &fn->insts.data[latch_tid], h, stored_val);

                    /* Replace all uses of ld_res with prev_val and delete ld. */
                    pir_fn_replace_val_uses(fn, ld_res, prev_val);
                    licm_remove_inst_by_id(fn, lb, ld_id);
                    licm_cleanup_dead_loop_insts(mod, fn, lp);
                    pir_fn_sanitize_dbg_refs(fn);
                    return true;
                }
            }
        }
    }

    return false;
}

static bool licm_lcsr_clone_forbidden(const PirModule *mod, const PirInst *ins) {
    if (ins->unwind_lpad_id != 0u) return true;
    if (pir_call_is_returns_twice(mod, ins)) return true;
    if (ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_ALLOCA_PTR ||
        ins->op == PIR_OP_ALLOCA_DYN ||
        ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
        ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
        ins->op == PIR_OP_RESUME ||
        ins->op == PIR_OP_VA_START || ins->op == PIR_OP_VA_ARG ||
        ins->op == PIR_OP_VA_ARG_BUF || ins->op == PIR_OP_VA_COPY ||
        ins->op == PIR_OP_VA_END ||
        ins->op == PIR_OP_DBG_DECLARE) {
        return true;
    }
    return false;
}

static bool licm_lcsr_has_prefix(const char *lbl) {
    return lbl != NULL && strncmp(lbl, "lcsr_", 5u) == 0;
}

static bool licm_lcsr_same_base(const LicmLcAddr *a, const LicmLcAddr *b) {
    if (!pir_operand_eq_exact(a->base_ptr, b->base_ptr)) return false;
    if (a->has_base_inv_off != b->has_base_inv_off) return false;
    if (a->has_base_inv_off && !pir_operand_eq_exact(a->base_inv_off, b->base_inv_off)) return false;
    if (a->has_inv_term != b->has_inv_term) return false;
    if (a->has_inv_term &&
        (a->inv_term_coeff != b->inv_term_coeff || !pir_operand_eq_exact(a->inv_term, b->inv_term))) {
        return false;
    }
    return true;
}

static PirValueId licm_lcsr_emit_bin_app(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                         PirOpcode op, PirType op_ty, PirType res_ty,
                                         PirOperand lhs, PirOperand rhs,
                                         const char *name, uint32_t line, uint32_t loc) {
    PirValueId rv = pir_fn_new_val(mod, fn, name, res_ty, blk, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, op_ty, line, loc);
    ins.operand_count = 2u;
    ins.operands      = pir_alloc_ops(mod, 2u);
    ins.operands[0]   = lhs;
    ins.operands[1]   = rhs;
    ins.results[0]    = rv;
    pir_fn_append_inst(fn, &fn->blocks.data[blk].insts, ins);
    return rv;
}

static PirValueId licm_lcsr_emit_un_app(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                        PirOpcode op, PirType ty, PirOperand src,
                                        const char *name, uint32_t line, uint32_t loc) {
    PirValueId rv = pir_fn_new_val(mod, fn, name, ty, blk, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, ty, line, loc);
    ins.operand_count = 1u;
    ins.operands      = pir_alloc_ops(mod, 1u);
    ins.operands[0]   = src;
    ins.results[0]    = rv;
    pir_fn_append_inst(fn, &fn->blocks.data[blk].insts, ins);
    return rv;
}

static PirOperand licm_lcsr_widen_to_idx_app(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                             PirOperand op, uint32_t src_bits, uint32_t idx_bits,
                                             bool is_signed, PirType idx_ty,
                                             uint32_t line, uint32_t loc) {
    if (src_bits == idx_bits) {
        if (op.kind == PIR_OPER_IMM_INT) op.type = idx_ty;
        return op;
    }
    uint64_t cu = 0u;
    if (pir_op_const_int(fn, op, &cu)) {
        cu &= pir_mask_bits(src_bits);
        if (is_signed) {
            return licm_imm_i64(pir_sext_bits(cu, src_bits), idx_ty);
        }
        return pir_op_imm_i(cu, false, idx_ty);
    }
    PirValueId rv = licm_lcsr_emit_un_app(mod, fn, blk,
                                          is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT,
                                          idx_ty, op, "lcsr_w", line, loc);
    return pir_op_val(rv, idx_ty);
}

static PirOperand licm_lcsr_emit_scaled_app(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                            PirOperand op, int64_t coeff, PirType idx_ty,
                                            uint32_t line, uint32_t loc) {
    if (op.kind == PIR_OPER_IMM_INT) {
        uint64_t raw = op.u.imm_int.is_negative ? (UINT64_C(0) - op.u.imm_int.lo) : op.u.imm_int.lo;
        uint32_t obits = pir_scalar_int_bits(op.type);
        int64_t sv = (obits > 0u && obits < 64u) ? pir_sext_bits(raw, obits) : (int64_t)raw;
        op = licm_imm_i64(sv, idx_ty);
    } else if (!pir_type_eq(op.type, idx_ty)) {
        PirValueId sxv = licm_lcsr_emit_un_app(mod, fn, blk, PIR_OP_SEXT, idx_ty, op,
                                               "lcsr_x", line, loc);
        op = pir_op_val(sxv, idx_ty);
    }
    uint64_t cu = 0u;
    if (pir_op_const_int(fn, op, &cu)) {
        uint32_t ibits = pir_scalar_int_bits(idx_ty);
        int64_t sv = pir_sext_bits(cu, ibits);
        int64_t prod = 0;
        if (licm_safe_mul_i64(sv, coeff, &prod)) {
            return licm_imm_i64(prod, idx_ty);
        }
    }
    if (coeff == 1) return op;
    if (coeff == -1) {
        PirValueId nv = licm_lcsr_emit_bin_app(mod, fn, blk, PIR_OP_SUB, idx_ty, idx_ty,
                                               pir_op_imm_i(0u, false, idx_ty), op,
                                               "lcsr_n", line, loc);
        return pir_op_val(nv, idx_ty);
    }
    bool neg = (coeff < 0);
    uint64_t abs_c = neg ? (UINT64_C(0) - (uint64_t)coeff) : (uint64_t)coeff;
    if ((abs_c & (abs_c - 1u)) == 0u) {
        uint32_t sh = 0u;
        while ((abs_c >> sh) > 1u) sh++;
        PirValueId sv = licm_lcsr_emit_bin_app(mod, fn, blk, PIR_OP_SHL, idx_ty, idx_ty,
                                               op, pir_op_imm_i(sh, false, idx_ty),
                                               "lcsr_s", line, loc);
        PirOperand res = pir_op_val(sv, idx_ty);
        if (neg) {
            PirValueId nv = licm_lcsr_emit_bin_app(mod, fn, blk, PIR_OP_SUB, idx_ty, idx_ty,
                                                   pir_op_imm_i(0u, false, idx_ty), res,
                                                   "lcsr_n", line, loc);
            res = pir_op_val(nv, idx_ty);
        }
        return res;
    }
    PirValueId mv = licm_lcsr_emit_bin_app(mod, fn, blk, PIR_OP_MUL, idx_ty, idx_ty,
                                           op, licm_imm_i64(coeff, idx_ty),
                                           "lcsr_m", line, loc);
    return pir_op_val(mv, idx_ty);
}

static PirOperand licm_lcsr_emit_p0_app(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                        const LicmLcAddr *addr, PirOperand v0_idx,
                                        PirType ptr_ty, PirType idx_ty,
                                        uint32_t line, uint32_t loc) {
    PirOperand base_p = addr->base_ptr;
    if (addr->has_base_inv_off) {
        PirValueId pbv = licm_lcsr_emit_bin_app(mod, fn, blk, PIR_OP_PTR_ADD, idx_ty, ptr_ty,
                                                base_p, addr->base_inv_off,
                                                "lcsr_pb", line, loc);
        base_p = pir_op_val(pbv, ptr_ty);
    }
    PirOperand off = licm_lcsr_emit_scaled_app(mod, fn, blk, v0_idx, addr->iv_coeff,
                                               idx_ty, line, loc);
    if (addr->has_inv_term) {
        PirOperand it = licm_lcsr_emit_scaled_app(mod, fn, blk, addr->inv_term,
                                                  addr->inv_term_coeff, idx_ty, line, loc);
        uint64_t o_u = 0u, it_u = 0u;
        if (pir_op_const_int(fn, off, &o_u) && o_u == 0u) {
            off = it;
        } else if (pir_op_const_int(fn, it, &it_u) && it_u == 0u) {
            /* keep off */
        } else {
            PirValueId av = licm_lcsr_emit_bin_app(mod, fn, blk, PIR_OP_ADD, idx_ty, idx_ty,
                                                   off, it, "lcsr_ia", line, loc);
            off = pir_op_val(av, idx_ty);
        }
    }
    uint64_t o_u = 0u;
    if (pir_op_const_int(fn, off, &o_u) && o_u == 0u) {
        return base_p;
    }
    PirValueId pv = licm_lcsr_emit_bin_app(mod, fn, blk, PIR_OP_PTR_ADD, idx_ty, ptr_ty,
                                           base_p, off, "lcsr_p0", line, loc);
    return pir_op_val(pv, ptr_ty);
}

typedef struct {
    PirInstId  st_id;
    PirBlockId sb;
    uint32_t   sj;
    PirType    sty;
    PirType    ptr_ty;
    uint32_t   ssz;
    LicmLcAddr st_a;
    uint32_t   n_loads;
    PirInstId  ld_ids[4];
    PirBlockId ld_blks[4];
    uint32_t   ld_js[4];
    uint32_t   ld_align;
    uint32_t   ld_line;
    uint32_t   ld_loc;
    LicmLcAddr ld_a;
    bool       has_sr;
} LicmLcsrStore;

/* Runtime-Guarded Multi-Store Loop-Carried SR (e.g. PolyBench adi forward sweeps):
 * When a small innermost 1- or 2-block loop has 2..3 affine stores on a shared IV whose
 * loop-carried SR candidates fail ONLY because distinct base pointers are PIR_ALIAS_MAY,
 * version the loop behind a single wrap-safe span disjointness check `(a-b) >=_u Lb &&
 * (b-a) >=_u La`, applying loop-carried SR to every matched recurrence in the fast clone
 * while keeping the original loop intact on the alias fallback path. */
static bool licm_try_loop_carried_sr_versioned(PirModule *mod, PirFunction *fn,
                                               const PirTargetSpec *target,
                                               const PirCfg *cfg, const PirDom *dom,
                                               PirLoopInfo *li, uint32_t lidx,
                                               bool has_barrier, bool has_call,
                                               const LicmNonEsc *non_esc,
                                               bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[lidx];
    if (!target || has_barrier || has_call) return false;
    if (target->ptr_bytes != 4u && target->ptr_bytes != 8u) return false;
    if (fn->blocks.len >= 256u) return false;
    if (!pir_loop_is_innermost(li, lidx)) return false;
    if (lp->blocks.len == 0u || lp->blocks.len > 2u) return false;

    PirBlockId h = lp->header;
    if (h == 0u || h >= fn->blocks.len || !cfg->reachable[h]) return false;
    if (licm_lcsr_has_prefix(fn->blocks.data[h].label)) return false;

    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;

    /* Never re-version a loop already behind an lcsr_ guard/preheader. */
    for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
        PirBlockId pb = cfg->preds[h].data[pi];
        if (pb >= fn->blocks.len || !cfg->reachable[pb]) return false;
        if (pb < lp->num_blocks && lp->in_loop[pb]) continue;
        if (licm_lcsr_has_prefix(fn->blocks.data[pb].label)) return false;
        if (cfg->preds[pb].len == 1u) {
            PirBlockId gpb = cfg->preds[pb].data[0];
            if (gpb < fn->blocks.len && licm_lcsr_has_prefix(fn->blocks.data[gpb].label)) {
                return false;
            }
        }
    }

    if (lp->blocks.len == 2u) {
        if (latch == h) return false;
        for (uint32_t si = 0u; si < cfg->succs[h].len; ++si) {
            PirBlockId dst = cfg->succs[h].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst] && dst != latch) return false;
        }
        for (uint32_t si = 0u; si < cfg->succs[latch].len; ++si) {
            PirBlockId dst = cfg->succs[latch].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst] && dst != h) return false;
        }
        for (uint32_t pi = 0u; pi < cfg->preds[latch].len; ++pi) {
            PirBlockId pb = cfg->preds[latch].data[pi];
            if (pb < fn->blocks.len && cfg->reachable[pb] &&
                (pb >= lp->num_blocks || !lp->in_loop[pb])) {
                return false;
            }
        }
    }

    {
        const PirBlock *lblk_chk = &fn->blocks.data[latch];
        if (lblk_chk->insts.len == 0u) return false;
        PirOpcode lop = fn->insts.data[lblk_chk->insts.data[lblk_chk->insts.len - 1u]].op;
        if (lop != PIR_OP_JMP && lop != PIR_OP_BR) return false;
    }

    /* Validate loop size (<= 48 insts), forbidden ops, and collect ALL stores in lp. */
    uint8_t ptr_bytes = target->ptr_bytes;
    uint32_t ptr_bits = (uint32_t)ptr_bytes * 8u;
    PirType idx_ty    = pir_ptr_idx_type(ptr_bytes);
    PirType i8_ty     = pir_type_scalar(PIR_SCALAR_I8);

    uint32_t loop_insts = 0u;
    bool has_fp_fdiv = false;
    LicmLcsrStore stores[3];
    uint32_t n_stores = 0u;

    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) return false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (licm_lcsr_clone_forbidden(mod, ins)) return false;
            if (!pir_inst_is_dbg(ins)) loop_insts++;
            if (ins->op == PIR_OP_FDIV) has_fp_fdiv = true;

            if (ins->op == PIR_OP_STORE) {
                if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) return false;
                if (ins->ty.kind != PIR_TYPE_SCALAR || ins->operand_count < 2u) return false;
                if (ins->operands[0].kind == PIR_OPER_UNDEF ||
                    pir_op_is_tls_sym(mod, &ins->operands[0])) {
                    return false;
                }
                if (ins->operands[1].kind != PIR_OPER_VAL ||
                    ins->operands[1].u.val >= fn->values.len) {
                    return false;
                }
                PirType pty = fn->values.data[ins->operands[1].u.val].type;
                if (pty.addrspace != 0u) return false;
                uint32_t ssz = pir_type_bits(ins->ty, ptr_bytes) / 8u;
                if (ssz == 0u || !pir_dom_dominates(dom, b, latch)) return false;
                if (n_stores >= 3u) return false;

                LicmLcsrStore *st_rec = &stores[n_stores];
                memset(st_rec, 0, sizeof(*st_rec));
                if (!licm_lc_decompose_ptr(mod, fn, cfg, lp, ins->operands[1],
                                           ptr_bytes, latch, &st_rec->st_a) ||
                    st_rec->st_a.is_ptr_iv) {
                    return false;
                }
                if (st_rec->st_a.base_ptr.kind != PIR_OPER_VAL ||
                    st_rec->st_a.base_ptr.u.val >= fn->values.len ||
                    !pir_type_eq(fn->values.data[st_rec->st_a.base_ptr.u.val].type, pty)) {
                    return false;
                }
                if (n_stores > 0u && st_rec->st_a.iv_pidx != stores[0].st_a.iv_pidx) {
                    return false;
                }
                st_rec->st_id  = iid;
                st_rec->sb     = b;
                st_rec->sj     = j;
                st_rec->sty    = ins->ty;
                st_rec->ptr_ty = pty;
                st_rec->ssz    = ssz;
                n_stores++;
            } else if ((pir_inst_effects(mod, fn, ins) &
                        (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                return false;
            }
        }
    }
    if (loop_insts == 0u || loop_insts > 48u || n_stores < 2u) return false;

    uint32_t iv_pidx = stores[0].st_a.iv_pidx;
    PirValueId iv    = stores[0].st_a.iv_val;
    PirType iv_ty    = stores[0].st_a.iv_ty;
    uint32_t iv_bits = pir_scalar_int_bits(iv_ty);
    int64_t iv_step  = stores[0].st_a.iv_step;
    if (iv_bits != 32u && iv_bits != 64u) return false;

    PirOperand iv_back_op;
    if (!licm_get_header_edge_arg(fn, latch, h, iv_pidx, &iv_back_op) ||
        iv_back_op.kind != PIR_OPER_VAL || iv_back_op.u.val >= fn->values.len) {
        return false;
    }
    PirValueId iv_next_val = iv_back_op.u.val;

    /* Match the loop exit branch on iv or iv_next against a loop-invariant limit. */
    PirBlockId exit_br_blk = PIR_INVALID_ID;
    uint32_t   exit_cont_side = 0u;
    if (lp->blocks.len == 1u) {
        const PirInst *lt = &fn->insts.data[fn->blocks.data[latch].insts.data[fn->blocks.data[latch].insts.len - 1u]];
        if (lt->op != PIR_OP_BR) return false;
        bool t0_in = (lt->targets[0].target == h);
        bool t1_in = (lt->targets[1].target == h);
        if (t0_in == t1_in) return false;
        exit_br_blk    = latch;
        exit_cont_side = t0_in ? 0u : 1u;
    } else {
        const PirInst *lt = &fn->insts.data[fn->blocks.data[latch].insts.data[fn->blocks.data[latch].insts.len - 1u]];
        const PirInst *ht = &fn->insts.data[fn->blocks.data[h].insts.data[fn->blocks.data[h].insts.len - 1u]];
        if (lt->op == PIR_OP_BR) {
            bool t0_in = (lt->targets[0].target == h);
            bool t1_in = (lt->targets[1].target == h);
            if (t0_in != t1_in && ht->op == PIR_OP_JMP && ht->targets[0].target == latch) {
                exit_br_blk    = latch;
                exit_cont_side = t0_in ? 0u : 1u;
            }
        }
        if (exit_br_blk == PIR_INVALID_ID && ht->op == PIR_OP_BR &&
            lt->op == PIR_OP_JMP && lt->targets[0].target == h) {
            bool t0_in = (ht->targets[0].target == latch);
            bool t1_in = (ht->targets[1].target == latch);
            if (t0_in != t1_in) {
                exit_br_blk    = h;
                exit_cont_side = t0_in ? 0u : 1u;
            }
        }
        if (exit_br_blk == PIR_INVALID_ID) return false;
    }

    const PirInst *exit_br = &fn->insts.data[fn->blocks.data[exit_br_blk].insts.data[fn->blocks.data[exit_br_blk].insts.len - 1u]];
    if (exit_br->operand_count != 1u || exit_br->operands[0].kind != PIR_OPER_VAL ||
        exit_br->operands[0].u.val >= fn->values.len) {
        return false;
    }
    PirInstId cmp_id = fn->values.data[exit_br->operands[0].u.val].def_inst;
    if (cmp_id == PIR_INVALID_ID || cmp_id >= fn->insts.len) return false;
    const PirInst *cmp = &fn->insts.data[cmp_id];
    if (cmp->operand_count != 2u || cmp->flags != PIR_FLAG_NONE || !pir_type_eq(cmp->ty, iv_ty)) {
        return false;
    }

    PirOpcode norm_cop = cmp->op;
    if (exit_cont_side == 1u && !pir_cmp_invert(norm_cop, &norm_cop)) return false;

    bool is_top_exit = (exit_br_blk == h && h != latch);
    PirValueId want_cmp_v = is_top_exit ? iv : iv_next_val;
    PirOperand lim_op;
    memset(&lim_op, 0, sizeof(lim_op));
    if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == want_cmp_v) {
        lim_op = cmp->operands[1];
    } else if (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val == want_cmp_v &&
               pir_cmp_swap(norm_cop, &norm_cop)) {
        lim_op = cmp->operands[0];
    } else {
        return false;
    }
    if (!op_is_invariant(fn, lp, lim_op) || lim_op.kind == PIR_OPER_UNDEF ||
        pir_op_is_tls_sym(mod, &lim_op)) {
        return false;
    }
    if (lim_op.kind == PIR_OPER_VAL) {
        if (lim_op.u.val >= fn->values.len || !pir_type_eq(fn->values.data[lim_op.u.val].type, iv_ty)) {
            return false;
        }
    } else if (lim_op.kind == PIR_OPER_IMM_INT) {
        lim_op.type = iv_ty;
    } else {
        return false;
    }

    bool cmp_is_signed = false;
    bool cmp_is_strict = false;
    if (iv_step > 0) {
        if (norm_cop == PIR_OP_CMP_LT_S) {
            cmp_is_signed = true;  cmp_is_strict = true;
        } else if (norm_cop == PIR_OP_CMP_LE_S) {
            cmp_is_signed = true;  cmp_is_strict = false;
        } else if (norm_cop == PIR_OP_CMP_LT_U) {
            cmp_is_signed = false; cmp_is_strict = true;
        } else if (norm_cop == PIR_OP_CMP_LE_U) {
            cmp_is_signed = false; cmp_is_strict = false;
        } else if (norm_cop == PIR_OP_CMP_NE && iv_step == 1) {
            cmp_is_signed = true;  cmp_is_strict = true;
        } else {
            return false;
        }
    } else {
        if (norm_cop == PIR_OP_CMP_GT_S) {
            cmp_is_signed = true;  cmp_is_strict = true;
        } else if (norm_cop == PIR_OP_CMP_GE_S) {
            cmp_is_signed = true;  cmp_is_strict = false;
        } else if (norm_cop == PIR_OP_CMP_GT_U) {
            cmp_is_signed = false; cmp_is_strict = true;
        } else if (norm_cop == PIR_OP_CMP_GE_U) {
            cmp_is_signed = false; cmp_is_strict = false;
        } else if (norm_cop == PIR_OP_CMP_NE && iv_step == -1) {
            cmp_is_signed = true;  cmp_is_strict = true;
        } else {
            return false;
        }
    }
    if (stores[0].st_a.is_narrow_i32 && !cmp_is_signed) return false;

    /* Match loop-carried loads for each store and record cross-store runtime alias pairs. */
    uint32_t gp_budget = (target->caps.alloc_gpr == 0u) ? 16u
                       : (target->caps.alloc_gpr > 4u)  ? (uint32_t)(target->caps.alloc_gpr - 4u)
                                                        : 1u;
    uint32_t fp_budget = (target->caps.alloc_fpr == 0u) ? gp_budget
                       : (target->caps.alloc_fpr > 4u)  ? (uint32_t)(target->caps.alloc_fpr - 4u)
                                                        : 1u;
    uint32_t hdr_gp_params = 0u, hdr_fp_params = 0u;
    {
        const PirBlock *hblk_cnt = &fn->blocks.data[h];
        for (uint32_t pk = 0u; pk < hblk_cnt->params.len; ++pk) {
            PirValueId pv = hblk_cnt->params.data[pk];
            if (pv < fn->values.len && pir_type_is_float(fn->values.data[pv].type) &&
                target->caps.alloc_fpr > 0u) {
                hdr_fp_params++;
            } else {
                hdr_gp_params++;
            }
        }
    }

    bool need_rt_pair[3][3];
    memset(need_rt_pair, 0, sizeof(need_rt_pair));
    uint32_t n_sr_stores = 0u;
    uint32_t new_gp = 0u, new_fp = 0u;

    for (uint32_t k = 0u; k < n_stores; ++k) {
        LicmLcsrStore *sr = &stores[k];
        bool uses_fp = pir_type_is_float(sr->sty) && target->caps.alloc_fpr > 0u;
        if (uses_fp ? (hdr_fp_params + new_fp >= fp_budget)
                    : (hdr_gp_params + new_gp >= gp_budget)) {
            continue;
        }

        /* Collect all matching recurrence loads executing strictly before st_k. */
        bool seg_conflict_same_base = false;
        bool cand_rt[3][3];
        memset(cand_rt, 0, sizeof(cand_rt));

        /* Segment A: check other stores strictly after st_k up to latch end. */
        for (uint32_t m = 0u; m < n_stores && !seg_conflict_same_base; ++m) {
            if (m == k) continue;
            bool in_seg_a = (stores[m].sb == sr->sb && stores[m].sj > sr->sj) ||
                            (sr->sb == h && h != latch && stores[m].sb == latch);
            if (!in_seg_a) continue;
            const PirInst *sr_st = &fn->insts.data[sr->st_id];
            const PirInst *m_st  = &fn->insts.data[stores[m].st_id];
            PirAliasResult ar = licm_alias_query_tbaa(mod, fn, non_esc,
                                                      sr_st->operands[1], sr->ssz, licm_inst_tbaa(sr_st),
                                                      m_st->operands[1], stores[m].ssz, licm_inst_tbaa(m_st),
                                                      ptr_bytes);
            if (ar != PIR_ALIAS_NO) {
                if (licm_lcsr_same_base(&sr->st_a, &stores[m].st_a)) {
                    seg_conflict_same_base = true;
                } else {
                    uint32_t lo_i = (k < m) ? k : m;
                    uint32_t hi_i = (k < m) ? m : k;
                    cand_rt[lo_i][hi_i] = true;
                }
            }
        }
        if (seg_conflict_same_base) continue;

        for (uint32_t lbi = 0u; lbi < lp->blocks.len; ++lbi) {
            PirBlockId lb = lp->blocks.data[lbi];
            if (!((lb == sr->sb) || (lb == h && sr->sb == latch && h != latch))) continue;
            const PirBlock *lblk = &fn->blocks.data[lb];
            uint32_t lj_limit = (lb == sr->sb) ? sr->sj : lblk->insts.len;

            for (uint32_t lj = 0u; lj < lj_limit; ++lj) {
                PirInstId ld_id = lblk->insts.data[lj];
                const PirInst *ld = &fn->insts.data[ld_id];
                if (ld->op != PIR_OP_LOAD || (ld->flags & PIR_FLAG_VOLATILE) != 0u) continue;
                if (ld->operand_count < 1u || ld->results[0] == PIR_INVALID_ID) continue;
                if (!pir_type_eq(ld->ty, sr->sty)) continue;
                if (ld->operands[0].type.addrspace != sr->ptr_ty.addrspace) continue;

                LicmLcAddr ld_a;
                if (!licm_lc_decompose_ptr(mod, fn, cfg, lp, ld->operands[0],
                                           ptr_bytes, latch, &ld_a) ||
                    ld_a.is_ptr_iv) {
                    continue;
                }
                if (ld_a.iv_pidx != sr->st_a.iv_pidx ||
                    ld_a.delta_iter != sr->st_a.delta_iter ||
                    ld_a.iv_coeff != sr->st_a.iv_coeff ||
                    !licm_lcsr_same_base(&ld_a, &sr->st_a)) {
                    continue;
                }
                int64_t expected_st_off = 0;
                if (!pir_safe_add_i64(ld_a.const_off, sr->st_a.delta_iter, &expected_st_off) ||
                    expected_st_off != sr->st_a.const_off) {
                    continue;
                }

                /* Iter-0 fault safety on the fast path (where c_ord guarantees >= 1 iter):
                 * require trap-free prefix from h entry up to ld. */
                bool trap_free = (lb == h)
                    ? licm_block_prefix_trap_free(mod, fn, h, lj)
                    : (licm_block_prefix_trap_free(mod, fn, h, fn->blocks.data[h].insts.len) &&
                       licm_block_prefix_trap_free(mod, fn, latch, lj));
                if (!trap_free) continue;

                /* Segment B: check other stores strictly before ld from header entry. */
                bool ld_blocked = false;
                bool ld_rt[3][3];
                memset(ld_rt, 0, sizeof(ld_rt));
                for (uint32_t m = 0u; m < n_stores && !ld_blocked; ++m) {
                    bool in_seg_b = (lb == h)
                        ? (stores[m].sb == h && stores[m].sj < lj)
                        : (stores[m].sb == h || (stores[m].sb == latch && stores[m].sj < lj));
                    if (!in_seg_b) continue;
                    if (m == k) {
                        ld_blocked = true;
                        break;
                    }
                    const PirInst *m_st = &fn->insts.data[stores[m].st_id];
                    PirAliasResult ar = licm_alias_query_tbaa(mod, fn, non_esc,
                                                              ld->operands[0], sr->ssz, licm_inst_tbaa(ld),
                                                              m_st->operands[1], stores[m].ssz, licm_inst_tbaa(m_st),
                                                              ptr_bytes);
                    if (ar != PIR_ALIAS_NO) {
                        if (licm_lcsr_same_base(&sr->st_a, &stores[m].st_a)) {
                            ld_blocked = true;
                        } else {
                            uint32_t lo_i = (k < m) ? k : m;
                            uint32_t hi_i = (k < m) ? m : k;
                            ld_rt[lo_i][hi_i] = true;
                        }
                    }
                }
                if (ld_blocked) continue;
                if (sr->n_loads >= 4u) continue;

                if (sr->n_loads == 0u) {
                    sr->ld_a     = ld_a;
                    sr->ld_align = ld->align;
                    sr->ld_line  = ld->src_line;
                    sr->ld_loc   = ld->loc_idx;
                }
                sr->ld_ids[sr->n_loads]  = ld_id;
                sr->ld_blks[sr->n_loads] = lb;
                sr->ld_js[sr->n_loads]   = lj;
                sr->n_loads++;
                for (uint32_t a = 0u; a < 3u; ++a) {
                    for (uint32_t b2 = 0u; b2 < 3u; ++b2) {
                        if (ld_rt[a][b2]) cand_rt[a][b2] = true;
                    }
                }
            }
        }

        if (sr->n_loads > 0u) {
            sr->has_sr = true;
            n_sr_stores++;
            if (uses_fp) new_fp++;
            else         new_gp++;
            for (uint32_t a = 0u; a < 3u; ++a) {
                for (uint32_t b2 = 0u; b2 < 3u; ++b2) {
                    if (cand_rt[a][b2]) need_rt_pair[a][b2] = true;
                }
            }
        }
    }

    uint32_t n_rt_pairs = 0u;
    for (uint32_t a = 0u; a < n_stores; ++a) {
        for (uint32_t b2 = a + 1u; b2 < n_stores; ++b2) {
            if (need_rt_pair[a][b2]) n_rt_pairs++;
        }
    }
    if (n_rt_pairs == 0u) return false;
    if (n_sr_stores < 2u && !(n_sr_stores == 1u && has_fp_fdiv)) return false;

    /* Compute overflow-safe trip bound cap max_safe_d across all stores. */
    uint64_t half_addr = (ptr_bits == 64u) ? (UINT64_C(1) << 62) : (UINT64_C(1) << 30);
    uint64_t max_safe_d = UINT64_MAX;
    for (uint32_t k = 0u; k < n_stores; ++k) {
        uint64_t abs_c = (stores[k].st_a.iv_coeff < 0)
                       ? (UINT64_C(0) - (uint64_t)stores[k].st_a.iv_coeff)
                       : (uint64_t)stores[k].st_a.iv_coeff;
        if (abs_c == 0u) return false;
        int64_t min_o = stores[k].st_a.const_off;
        int64_t max_o = stores[k].st_a.const_off;
        if (stores[k].has_sr) {
            if (stores[k].ld_a.const_off < min_o) min_o = stores[k].ld_a.const_off;
            if (stores[k].ld_a.const_off > max_o) max_o = stores[k].ld_a.const_off;
        }
        uint64_t extra = (uint64_t)(max_o - min_o) + (uint64_t)stores[k].ssz;
        if (extra >= half_addr) return false;
        uint64_t cap_k = (half_addr - extra) / abs_c;
        if (cap_k < max_safe_d) max_safe_d = cap_k;
    }
    if (max_safe_d == 0u) return false;

    /* Check bare live-out values defined inside lp and used outside lp (LCSSA). */
    uint32_t orig_nblks = fn->blocks.len;
    uint32_t orig_nvals = fn->values.len;
    bool *in_lp_val  = (bool *)calloc(orig_nvals > 0u ? orig_nvals : 1u, sizeof(bool));
    bool *lo_use_blk = (bool *)calloc(orig_nblks > 0u ? orig_nblks : 1u, sizeof(bool));
    if (!in_lp_val || !lo_use_blk) abort();

    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            if (blk->params.data[p] < orig_nvals) in_lp_val[blk->params.data[p]] = true;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv < orig_nvals) in_lp_val[rv] = true;
            }
        }
    }

    PirValueId live_outs[16];
    uint32_t n_lo = 0u;
    bool too_many_lo = false;
    for (uint32_t ob = 0u; ob < orig_nblks && !too_many_lo; ++ob) {
        if (ob < lp->num_blocks && lp->in_loop[ob]) continue;
        const PirBlock *oblk = &fn->blocks.data[ob];
        for (uint32_t j = 0u; j < oblk->insts.len && !too_many_lo; ++j) {
            const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind == PIR_OPER_VAL &&
                    ins->operands[oi].u.val < orig_nvals &&
                    in_lp_val[ins->operands[oi].u.val]) {
                    PirValueId lv = ins->operands[oi].u.val;
                    lo_use_blk[ob] = true;
                    bool dup = false;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (live_outs[q] == lv) { dup = true; break; }
                    }
                    if (!dup) {
                        if (n_lo >= 16u) { too_many_lo = true; break; }
                        live_outs[n_lo++] = lv;
                    }
                }
            }
            if (too_many_lo) break;
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && !too_many_lo; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL &&
                        bt->args[ai].u.val < orig_nvals &&
                        in_lp_val[bt->args[ai].u.val]) {
                        PirValueId lv = bt->args[ai].u.val;
                        lo_use_blk[ob] = true;
                        bool dup = false;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (live_outs[q] == lv) { dup = true; break; }
                        }
                        if (!dup) {
                            if (n_lo >= 16u) { too_many_lo = true; break; }
                            live_outs[n_lo++] = lv;
                        }
                    }
                }
            }
        }
    }

    PirBlockId lcssa_exit = PIR_INVALID_ID;
    if (too_many_lo) {
        free(lo_use_blk);
        free(in_lp_val);
        return false;
    }
    if (n_lo > 0u) {
        for (uint32_t bi = 0u; bi < lp->blocks.len && lcssa_exit == PIR_INVALID_ID; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            const PirBlock *blk = &fn->blocks.data[b];
            const PirInst *bt_ins = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(bt_ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId eb = pir_inst_target_const(bt_ins, ti)->target;
                if (eb == 0u || eb >= orig_nblks || (eb < lp->num_blocks && lp->in_loop[eb]) ||
                    !cfg->reachable[eb]) {
                    continue;
                }
                bool eb_ok = true;
                for (uint32_t ob = 0u; ob < orig_nblks && eb_ok; ++ob) {
                    if (lo_use_blk[ob] && cfg->reachable[ob] && !pir_dom_dominates(dom, eb, ob)) {
                        eb_ok = false;
                    }
                }
                if (!eb_ok) continue;
                for (uint32_t pb = 0u; pb < orig_nblks && eb_ok; ++pb) {
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t pnt = pir_inst_target_count(pt);
                    bool targets_eb = false;
                    for (uint32_t pti = 0u; pti < pnt; ++pti) {
                        if (pir_inst_target_const(pt, pti)->target == eb) {
                            targets_eb = true;
                            break;
                        }
                    }
                    if (!targets_eb) continue;
                    if (pb >= lp->num_blocks || !lp->in_loop[pb]) {
                        eb_ok = false;
                        break;
                    }
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirBlockId db = fn->values.data[live_outs[q]].def_block;
                        if (db == PIR_INVALID_ID || db >= dom->num_blocks ||
                            !pir_dom_dominates(dom, db, pb)) {
                            eb_ok = false;
                            break;
                        }
                    }
                }
                if (eb_ok) {
                    lcssa_exit = eb;
                    break;
                }
            }
        }
        if (lcssa_exit == PIR_INVALID_ID) {
            free(lo_use_blk);
            free(in_lp_val);
            return false;
        }
    }
    free(lo_use_blk);
    free(in_lp_val);

    /* Ensure dedicated JMP preheader before committing any mutation. */
    uint32_t prev_nblks = fn->blocks.len;
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;
    if (fn->blocks.len != prev_nblks) {
        *rebuilt_needed = true;
        return true;
    }
    {
        for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
            PirBlockId pb = cfg->preds[h].data[pi];
            if (!cfg->reachable[pb] || (pb != pre && pb != latch)) return false;
        }
        const PirBlock *pblk_chk = &fn->blocks.data[pre];
        if (pblk_chk->insts.len == 0u) return false;
        const PirInst *pterm_chk = &fn->insts.data[pblk_chk->insts.data[pblk_chk->insts.len - 1u]];
        if (pterm_chk->op != PIR_OP_JMP || pterm_chk->targets[0].target != h) return false;
        if (iv_pidx >= pterm_chk->targets[0].arg_count) return false;
    }

    PirInstId pre_tid = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
    PirOperand iv_init_op = fn->insts.data[pre_tid].targets[0].args[iv_pidx];
    if (iv_init_op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &iv_init_op)) return false;
    if (iv_init_op.kind == PIR_OPER_IMM_INT) {
        iv_init_op.type = iv_ty;
    } else if (iv_init_op.kind != PIR_OPER_VAL || iv_init_op.u.val >= fn->values.len ||
               !pir_type_eq(fn->values.data[iv_init_op.u.val].type, iv_ty)) {
        return false;
    }

    /* === Commit Runtime-Guarded Versioning & Multi-Store Loop-Carried SR === */

    /* 1. Materialize LCSSA params on lcssa_exit if needed. */
    if (n_lo > 0u) {
        PirValueId lcssa_params[16];
        for (uint32_t q = 0u; q < n_lo; ++q) {
            PirValueId lv = live_outs[q];
            PirType vty   = fn->values.data[lv].type;
            uint32_t pidx = fn->blocks.data[lcssa_exit].params.len;
            PirValueId pv = pir_fn_new_val(mod, fn, "lcssa", vty, lcssa_exit, PIR_INVALID_ID, pidx);
            PIR_VEC_PUSH(&fn->blocks.data[lcssa_exit].params, pv);
            lcssa_params[q] = pv;
        }
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            PirInstId tid = fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u];
            PirInst *t = &fn->insts.data[tid];
            uint32_t nt = pir_inst_target_count(t);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(t, ti);
                if (bt->target == lcssa_exit) {
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirValueId lv = live_outs[q];
                        licm_append_edge_arg(mod, bt, pir_op_val(lv, fn->values.data[lv].type));
                    }
                }
            }
        }
        for (uint32_t ob = 0u; ob < orig_nblks; ++ob) {
            if (ob < lp->num_blocks && lp->in_loop[ob]) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind != PIR_OPER_VAL) continue;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (ins->operands[oi].u.val == live_outs[q]) {
                            ins->operands[oi].u.val = lcssa_params[q];
                            break;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (bt->args[ai].u.val == live_outs[q]) {
                                bt->args[ai].u.val = lcssa_params[q];
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    /* 2. Snapshot preheader init args before mutating blocks/insts. */
    uint32_t init_argc = fn->insts.data[pre_tid].targets[0].arg_count;
    PirOperand init_args_stack[32];
    PirOperand *init_args = (init_argc <= 32u)
        ? init_args_stack
        : (PirOperand *)malloc((size_t)init_argc * sizeof(PirOperand));
    if (init_argc > 32u && !init_args) abort();
    if (init_argc > 0u && fn->insts.data[pre_tid].targets[0].args) {
        memcpy(init_args, fn->insts.data[pre_tid].targets[0].args,
               (size_t)init_argc * sizeof(PirOperand));
    }

    uint32_t h_line = fn->blocks.data[h].src_line;
    uint32_t h_loc  = fn->insts.data[pre_tid].loc_idx;

    PirBlockId orig_blks[2];
    uint32_t orig_lens[2];
    uint32_t n_lp_blks = lp->blocks.len;
    orig_blks[0] = h;
    orig_lens[0] = fn->blocks.data[h].insts.len;
    if (n_lp_blks == 2u) {
        orig_blks[1] = latch;
        orig_lens[1] = fn->blocks.data[latch].insts.len;
    }

    uint32_t cur_nblks = fn->blocks.len;
    uint32_t cur_nvals = fn->values.len;

    /* 3. Create guard, fast_pre, slow_pre, and cloned loop blocks. */
    PirBlockId guard_blk = pir_fn_new_block(mod, fn, "lcsr_guard", h_line);
    PirBlockId fast_pre  = pir_fn_new_block(mod, fn, "lcsr_fpre",  h_line);
    PirBlockId slow_pre  = pir_fn_new_block(mod, fn, "lcsr_spre",  h_line);
    PirBlockId clone_blks[2];
    clone_blks[0] = pir_fn_new_block(mod, fn, "lcsr_fhdr", fn->blocks.data[orig_blks[0]].src_line);
    if (n_lp_blks == 2u) {
        clone_blks[1] = pir_fn_new_block(mod, fn, "lcsr_fblk", fn->blocks.data[orig_blks[1]].src_line);
    }

    /* 4. Redirect preheader to guard_blk (0 args). */
    {
        PirInst *pterm = &fn->insts.data[pre_tid];
        pterm->targets[0].target    = guard_blk;
        pterm->targets[0].args      = NULL;
        pterm->targets[0].arg_count = 0u;
    }

    /* 5. Populate guard_blk: range_ok + non-wrap + pairwise span disjointness. */
    PirOpcode ord_op = PIR_OP_CMP_LT_S;
    if (iv_step > 0) {
        if (cmp_is_signed) ord_op = cmp_is_strict ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LE_S;
        else               ord_op = cmp_is_strict ? PIR_OP_CMP_LT_U : PIR_OP_CMP_LE_U;
    } else {
        if (cmp_is_signed) ord_op = cmp_is_strict ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GE_S;
        else               ord_op = cmp_is_strict ? PIR_OP_CMP_GT_U : PIR_OP_CMP_GE_U;
    }
    PirValueId ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, ord_op, iv_ty, i8_ty,
                                             iv_init_op, lim_op, "lcsr_ord", h_line, h_loc);

    /* Ensure iv_next cannot wrap iv_bits on the exiting iteration. */
    int64_t step_abs_s = (iv_step < 0) ? -iv_step : iv_step;
    if (!(step_abs_s == 1 && cmp_is_strict)) {
        PirValueId nw_v = PIR_INVALID_ID;
        if (iv_step > 0) {
            if (cmp_is_signed) {
                int64_t max_s = (iv_bits == 32u) ? (int64_t)INT32_MAX : INT64_MAX;
                int64_t lim_b = max_s - step_abs_s + (cmp_is_strict ? 1 : 0);
                nw_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_LE_S, iv_ty, i8_ty,
                                              lim_op, licm_imm_i64(lim_b, iv_ty),
                                              "lcsr_nw", h_line, h_loc);
            } else {
                uint64_t max_u = pir_mask_bits(iv_bits);
                uint64_t lim_b = max_u - (uint64_t)step_abs_s + (cmp_is_strict ? 1u : 0u);
                nw_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_LE_U, iv_ty, i8_ty,
                                              lim_op, pir_op_imm_i(lim_b, false, iv_ty),
                                              "lcsr_nw", h_line, h_loc);
            }
        } else {
            if (cmp_is_signed) {
                int64_t min_s = (iv_bits == 32u) ? (int64_t)INT32_MIN : INT64_MIN;
                int64_t lim_b = min_s + step_abs_s - (cmp_is_strict ? 1 : 0);
                nw_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GE_S, iv_ty, i8_ty,
                                              lim_op, licm_imm_i64(lim_b, iv_ty),
                                              "lcsr_nw", h_line, h_loc);
            } else {
                uint64_t lim_b = (uint64_t)step_abs_s - (cmp_is_strict ? 1u : 0u);
                nw_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GE_U, iv_ty, i8_ty,
                                              lim_op, pir_op_imm_i(lim_b, false, iv_ty),
                                              "lcsr_nw", h_line, h_loc);
            }
        }
        ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                      pir_op_val(ok_v, i8_ty), pir_op_val(nw_v, i8_ty),
                                      "lcsr_ok1", h_line, h_loc);
    }

    PirOperand v0_idx  = licm_lcsr_widen_to_idx_app(mod, fn, guard_blk, iv_init_op,
                                                    iv_bits, ptr_bits, cmp_is_signed,
                                                    idx_ty, h_line, h_loc);
    PirOperand lim_idx = licm_lcsr_widen_to_idx_app(mod, fn, guard_blk, lim_op,
                                                    iv_bits, ptr_bits, cmp_is_signed,
                                                    idx_ty, h_line, h_loc);
    PirValueId diff_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_SUB, idx_ty, idx_ty,
                                               (iv_step > 0) ? lim_idx : v0_idx,
                                               (iv_step > 0) ? v0_idx  : lim_idx,
                                               "lcsr_df", h_line, h_loc);
    PirOperand d_op = pir_op_val(diff_v, idx_ty);
    if (cmp_is_strict) {
        PirValueId dm1 = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_SUB, idx_ty, idx_ty,
                                                d_op, pir_op_imm_i(1u, false, idx_ty),
                                                "lcsr_d", h_line, h_loc);
        d_op = pir_op_val(dm1, idx_ty);
    }
    PirValueId sz_ok = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_LE_U, idx_ty, i8_ty,
                                              d_op, pir_op_imm_i(max_safe_d, false, idx_ty),
                                              "lcsr_sz", h_line, h_loc);
    ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                  pir_op_val(ok_v, i8_ty), pir_op_val(sz_ok, i8_ty),
                                  "lcsr_ok2", h_line, h_loc);

    /* Compute P0, lo, and span for each store family in guard_blk. */
    PirOperand p0_ops[3];
    PirOperand lo_ops[3];
    PirOperand lo_ints[3];
    PirOperand span_ops[3];
    memset(p0_ops,   0, sizeof(p0_ops));
    memset(lo_ops,   0, sizeof(lo_ops));
    memset(lo_ints,  0, sizeof(lo_ints));
    memset(span_ops, 0, sizeof(span_ops));

    for (uint32_t k = 0u; k < n_stores; ++k) {
        bool store_needed = stores[k].has_sr;
        for (uint32_t m = 0u; m < n_stores && !store_needed; ++m) {
            if (m != k) {
                uint32_t lo_i = (k < m) ? k : m;
                uint32_t hi_i = (k < m) ? m : k;
                if (need_rt_pair[lo_i][hi_i]) store_needed = true;
            }
        }
        if (!store_needed) continue;

        p0_ops[k] = licm_lcsr_emit_p0_app(mod, fn, guard_blk, &stores[k].st_a, v0_idx,
                                          stores[k].ptr_ty, idx_ty, h_line, h_loc);
        uint64_t abs_c = (stores[k].st_a.iv_coeff < 0)
                       ? (UINT64_C(0) - (uint64_t)stores[k].st_a.iv_coeff)
                       : (uint64_t)stores[k].st_a.iv_coeff;
        int64_t min_o = stores[k].st_a.const_off;
        int64_t max_o = stores[k].st_a.const_off;
        if (stores[k].has_sr) {
            if (stores[k].ld_a.const_off < min_o) min_o = stores[k].ld_a.const_off;
            if (stores[k].ld_a.const_off > max_o) max_o = stores[k].ld_a.const_off;
        }
        uint64_t extra = (uint64_t)(max_o - min_o) + (uint64_t)stores[k].ssz;
        PirOperand d_sc = licm_lcsr_emit_scaled_app(mod, fn, guard_blk, d_op, (int64_t)abs_c,
                                                    idx_ty, h_line, h_loc);
        PirValueId sp_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_ADD, idx_ty, idx_ty,
                                                 d_sc, pir_op_imm_i(extra, false, idx_ty),
                                                 "lcsr_sp", h_line, h_loc);
        span_ops[k] = pir_op_val(sp_v, idx_ty);

        if (stores[k].st_a.delta_iter > 0) {
            if (min_o == 0) {
                lo_ops[k] = p0_ops[k];
            } else {
                PirValueId lv = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_PTR_ADD,
                                                       idx_ty, stores[k].ptr_ty,
                                                       p0_ops[k], licm_imm_i64(min_o, idx_ty),
                                                       "lcsr_lo", h_line, h_loc);
                lo_ops[k] = pir_op_val(lv, stores[k].ptr_ty);
            }
        } else {
            PirValueId ndv = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_SUB, idx_ty, idx_ty,
                                                    pir_op_imm_i(0u, false, idx_ty), d_sc,
                                                    "lcsr_nd", h_line, h_loc);
            PirOperand lo_off = pir_op_val(ndv, idx_ty);
            if (min_o != 0) {
                PirValueId av = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_ADD,
                                                       idx_ty, idx_ty,
                                                       lo_off, licm_imm_i64(min_o, idx_ty),
                                                       "lcsr_la", h_line, h_loc);
                lo_off = pir_op_val(av, idx_ty);
            }
            PirValueId lv = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_PTR_ADD,
                                                   idx_ty, stores[k].ptr_ty,
                                                   p0_ops[k], lo_off,
                                                   "lcsr_lo", h_line, h_loc);
            lo_ops[k] = pir_op_val(lv, stores[k].ptr_ty);
        }
        PirValueId pi_v = licm_lcsr_emit_un_app(mod, fn, guard_blk, PIR_OP_PTRTOINT, idx_ty,
                                                lo_ops[k], "lcsr_pi", h_line, h_loc);
        lo_ints[k] = pir_op_val(pi_v, idx_ty);
    }

    for (uint32_t a = 0u; a < n_stores; ++a) {
        for (uint32_t b2 = a + 1u; b2 < n_stores; ++b2) {
            if (!need_rt_pair[a][b2]) continue;
            PirValueId d1 = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_SUB, idx_ty, idx_ty,
                                                   lo_ints[a], lo_ints[b2], "lcsr_d1", h_line, h_loc);
            PirValueId d2 = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_SUB, idx_ty, idx_ty,
                                                   lo_ints[b2], lo_ints[a], "lcsr_d2", h_line, h_loc);
            PirValueId c1 = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GE_U, idx_ty, i8_ty,
                                                   pir_op_val(d1, idx_ty), span_ops[b2],
                                                   "lcsr_c1", h_line, h_loc);
            PirValueId c2 = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GE_U, idx_ty, i8_ty,
                                                   pir_op_val(d2, idx_ty), span_ops[a],
                                                   "lcsr_c2", h_line, h_loc);
            PirValueId pok = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                                    pir_op_val(c1, i8_ty), pir_op_val(c2, i8_ty),
                                                    "lcsr_pk", h_line, h_loc);
            ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                          pir_op_val(ok_v, i8_ty), pir_op_val(pok, i8_ty),
                                          "lcsr_ok", h_line, h_loc);
        }
    }

    {
        PirInst gbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), h_line, h_loc);
        gbr.operand_count      = 1u;
        gbr.operands           = pir_alloc_ops(mod, 1u);
        gbr.operands[0]        = pir_op_val(ok_v, i8_ty);
        gbr.targets[0].target  = fast_pre;
        gbr.targets[1].target  = slow_pre;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_blk].insts, gbr);
    }

    /* 6. Populate slow_pre -> JMP orig_hdr(init_args). */
    {
        PirInst sj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), h_line, h_loc);
        sj.targets[0].target    = h;
        sj.targets[0].arg_count = init_argc;
        if (init_argc > 0u) {
            sj.targets[0].args = pir_alloc_ops(mod, init_argc);
            memcpy(sj.targets[0].args, init_args, (size_t)init_argc * sizeof(PirOperand));
        }
        pir_fn_append_inst(fn, &fn->blocks.data[slow_pre].insts, sj);
    }

    /* 7. Clone orig_blks into clone_blks with exact val_map/blk_map remapping. */
    PirBlockId *blk_map = (PirBlockId *)malloc((cur_nblks > 0u ? cur_nblks : 1u) * sizeof(PirBlockId));
    PirValueId *val_map = (PirValueId *)malloc((cur_nvals > 0u ? cur_nvals : 1u) * sizeof(PirValueId));
    if (!blk_map || !val_map) abort();
    for (uint32_t bi = 0u; bi < cur_nblks; ++bi) blk_map[bi] = PIR_INVALID_ID;
    for (uint32_t m = 0u; m < n_lp_blks; ++m) blk_map[orig_blks[m]] = clone_blks[m];
    for (uint32_t vi = 0u; vi < cur_nvals; ++vi) val_map[vi] = PIR_INVALID_ID;

    for (uint32_t m = 0u; m < n_lp_blks; ++m) {
        PirBlockId ob = orig_blks[m];
        PirBlockId db = clone_blks[m];
        uint32_t np = fn->blocks.data[ob].params.len;
        for (uint32_t p = 0u; p < np; ++p) {
            PirValueId old_p = fn->blocks.data[ob].params.data[p];
            PirType pty = fn->values.data[old_p].type;
            PirValueId new_p = pir_fn_new_val(mod, fn, "lcsr_fp", pty, db, PIR_INVALID_ID, p);
            PIR_VEC_PUSH(&fn->blocks.data[db].params, new_p);
            if (old_p < cur_nvals) val_map[old_p] = new_p;
        }
    }

    for (uint32_t m = 0u; m < n_lp_blks; ++m) {
        PirBlockId ob = orig_blks[m];
        PirBlockId db = clone_blks[m];
        for (uint32_t j = 0u; j < orig_lens[m]; ++j) {
            PirInstId oiid = fn->blocks.data[ob].insts.data[j];
            const PirInst *orig = &fn->insts.data[oiid];
            uint32_t rc = pir_inst_result_count(orig);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId old_rv = pir_inst_result(orig, r);
                if (old_rv != PIR_INVALID_ID && old_rv < cur_nvals) {
                    PirType rty = fn->values.data[old_rv].type;
                    PirValueId nrv = pir_fn_new_val(mod, fn, "lcsr_fv", rty, db, PIR_INVALID_ID, r);
                    val_map[old_rv] = nrv;
                }
            }
        }
    }

    PirInstId  cloned_st_ids[3];
    PirInstId  cloned_ld_ids[3][4];
    PirBlockId cloned_ld_blks[3][4];
    for (uint32_t k = 0u; k < 3u; ++k) {
        cloned_st_ids[k] = PIR_INVALID_ID;
        for (uint32_t q = 0u; q < 4u; ++q) {
            cloned_ld_ids[k][q]  = PIR_INVALID_ID;
            cloned_ld_blks[k][q] = PIR_INVALID_ID;
        }
    }

    for (uint32_t m = 0u; m < n_lp_blks; ++m) {
        PirBlockId ob = orig_blks[m];
        PirBlockId db = clone_blks[m];
        for (uint32_t j = 0u; j < orig_lens[m]; ++j) {
            PirInstId oiid = fn->blocks.data[ob].insts.data[j];
            PirInst orig = fn->insts.data[oiid];
            PirInst ni = pir_clone_inst_remapped(mod, fn, db, &orig,
                                                 val_map, cur_nvals,
                                                 blk_map, cur_nblks, NULL);
            PirInstId ciid = pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ni);
            for (uint32_t k = 0u; k < n_stores; ++k) {
                if (stores[k].st_id == oiid) cloned_st_ids[k] = ciid;
                for (uint32_t q = 0u; q < stores[k].n_loads; ++q) {
                    if (stores[k].ld_ids[q] == oiid) {
                        cloned_ld_ids[k][q]  = ciid;
                        cloned_ld_blks[k][q] = db;
                    }
                }
            }
        }
    }

    free(val_map);
    free(blk_map);

    /* 8. Populate fast_pre and apply loop-carried SR to ALL matched stores in clone_blks. */
    PirBlockId fast_hdr   = clone_blks[0];
    PirBlockId fast_latch = (n_lp_blks == 2u) ? clone_blks[1] : clone_blks[0];
    {
        PirInst fj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), h_line, h_loc);
        fj.targets[0].target    = fast_hdr;
        fj.targets[0].arg_count = init_argc;
        if (init_argc > 0u) {
            fj.targets[0].args = pir_alloc_ops(mod, init_argc);
            memcpy(fj.targets[0].args, init_args, (size_t)init_argc * sizeof(PirOperand));
        }
        pir_fn_append_inst(fn, &fn->blocks.data[fast_pre].insts, fj);
    }
    if (init_args != init_args_stack) free(init_args);

    for (uint32_t k = 0u; k < n_stores; ++k) {
        if (!stores[k].has_sr || cloned_st_ids[k] == PIR_INVALID_ID) continue;

        /* Pre-load p_load_at_init in fast_pre (reusing lo_ops[k] or p0_ops[k] from guard_blk). */
        PirOperand p_init_ld;
        if (stores[k].st_a.delta_iter > 0) {
            p_init_ld = lo_ops[k];
        } else if (stores[k].ld_a.const_off == 0) {
            p_init_ld = p0_ops[k];
        } else {
            PirValueId pv = pir_fn_new_val(mod, fn, "lcsr_pl", stores[k].ptr_ty,
                                           fast_pre, PIR_INVALID_ID, 0u);
            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty,
                                       stores[k].ld_line, stores[k].ld_loc);
            pa.operand_count = 2u;
            pa.operands      = pir_alloc_ops(mod, 2u);
            pa.operands[0]   = p0_ops[k];
            pa.operands[1]   = licm_imm_i64(stores[k].ld_a.const_off, idx_ty);
            pa.results[0]    = pv;
            licm_insert_before_term(fn, fast_pre, pa);
            p_init_ld = pir_op_val(pv, stores[k].ptr_ty);
        }

        PirValueId lv = pir_fn_new_val(mod, fn, "lcsr_init", stores[k].sty,
                                       fast_pre, PIR_INVALID_ID, 0u);
        PirInst lins = pir_make_inst(PIR_OP_LOAD, stores[k].sty,
                                     stores[k].ld_line, stores[k].ld_loc);
        lins.align         = stores[k].ld_align;
        lins.operand_count = 1u;
        lins.operands      = pir_alloc_ops(mod, 1u);
        lins.operands[0]   = p_init_ld;
        lins.results[0]    = lv;
        licm_insert_before_term(fn, fast_pre, lins);
        PirOperand init_val = pir_op_val(lv, stores[k].sty);

        PirOperand stored_val = fn->insts.data[cloned_st_ids[k]].operands[0];

        uint32_t new_pidx = fn->blocks.data[fast_hdr].params.len;
        PirValueId prev_val = pir_fn_new_val(mod, fn, "lcsr", stores[k].sty,
                                             fast_hdr, PIR_INVALID_ID, new_pidx);
        PIR_VEC_PUSH(&fn->blocks.data[fast_hdr].params, prev_val);

        PirInstId fp_tid = fn->blocks.data[fast_pre].insts.data[fn->blocks.data[fast_pre].insts.len - 1u];
        PirInstId fl_tid = fn->blocks.data[fast_latch].insts.data[fn->blocks.data[fast_latch].insts.len - 1u];
        licm_append_all_edge_args(mod, &fn->insts.data[fp_tid], fast_hdr, init_val);
        licm_append_all_edge_args(mod, &fn->insts.data[fl_tid], fast_hdr, stored_val);

        for (uint32_t q = 0u; q < stores[k].n_loads; ++q) {
            PirInstId cld = cloned_ld_ids[k][q];
            PirBlockId cblk = cloned_ld_blks[k][q];
            if (cld == PIR_INVALID_ID || cblk == PIR_INVALID_ID) continue;
            PirValueId cld_res = fn->insts.data[cld].results[0];
            pir_fn_replace_val_uses(fn, cld_res, prev_val);
            licm_remove_inst_by_id(fn, cblk, cld);
        }
    }

    /* Sweep now-dead pure address arithmetic inside clone_blks. */
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        uint32_t *uc = pir_fn_build_use_counts(fn);
        bool dead_rm = false;
        for (uint32_t m = 0u; m < n_lp_blks; ++m) {
            PirBlockId db = clone_blks[m];
            uint32_t j = 0u;
            while (j + 1u < fn->blocks.data[db].insts.len) {
                PirInstId iid = fn->blocks.data[db].insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) != 0u &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID &&
                    ins->results[0] < fn->values.len && uc[ins->results[0]] == 0u) {
                    licm_remove_inst_at(fn, db, j);
                    dead_rm = true;
                    continue;
                }
                j++;
            }
        }
        free(uc);
        if (!dead_rm) break;
    }

    pir_fn_sanitize_dbg_refs(fn);
    *rebuilt_needed = true;
    return true;
}

/* Loop-Carried Read-to-Read Scalar Replacement (sliding-window / FIR / stencil recurrences,
 * e.g. opus NSQ_del_dec): in a single-latch 1-block rotated or 2-block loop, when two
 * non-volatile scalar loads `src = load p_src(k)` (dominating latch) and `dst = load p_dst(k)`
 * satisfy `p_dst(k + 1) == p_src(k)` with no aliasing store intervening from `src` to `dst`
 * around the backedge and `dst` is guaranteed to execute on iteration 0, pre-load `p_dst(0)`
 * in the preheader and carry `src` across the backedge in a header block parameter. */
static bool licm_try_loop_carried_load_sr(PirModule *mod, PirFunction *fn,
                                          const PirTargetSpec *target,
                                          const PirCfg *cfg, const PirDom *dom,
                                          PirLoopInfo *li, uint32_t lidx,
                                          bool has_barrier, bool has_call,
                                          const LicmNonEsc *non_esc, bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[lidx];
    if (!target) return false;
    bool only_non_esc = (has_barrier || has_call);
    if (only_non_esc && (!non_esc || !non_esc->non_esc)) return false;
    if (lp->blocks.len == 0u || lp->blocks.len > 2u) return false;

    PirBlockId h = lp->header;
    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;

    if (lp->blocks.len == 2u) {
        if (latch == h) return false;
        for (uint32_t si = 0u; si < cfg->succs[h].len; ++si) {
            PirBlockId dst = cfg->succs[h].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst] && dst != latch) return false;
        }
        for (uint32_t si = 0u; si < cfg->succs[latch].len; ++si) {
            PirBlockId dst = cfg->succs[latch].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst] && dst != h) return false;
        }
    }

    for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
        if (!cfg->reachable[cfg->preds[h].data[pi]]) return false;
    }
    {
        const PirBlock *lblk_chk = &fn->blocks.data[latch];
        if (lblk_chk->insts.len == 0u) return false;
        PirOpcode lop = fn->insts.data[lblk_chk->insts.data[lblk_chk->insts.len - 1u]].op;
        if (lop != PIR_OP_JMP && lop != PIR_OP_BR && lop != PIR_OP_SWITCH) return false;
    }

    /* Leave 1 extra scratch register compared to store-to-load SR to avoid spilling. */
    uint32_t gp_budget = (target->caps.alloc_gpr == 0u) ? 16u
                       : (target->caps.alloc_gpr > 5u)  ? (uint32_t)(target->caps.alloc_gpr - 5u)
                                                        : 1u;
    uint32_t fp_budget = (target->caps.alloc_fpr == 0u) ? gp_budget
                       : (target->caps.alloc_fpr > 5u)  ? (uint32_t)(target->caps.alloc_fpr - 5u)
                                                        : 1u;
    uint32_t hdr_gp_params = 0u, hdr_fp_params = 0u, lcrr_cnt = 0u;
    {
        const PirBlock *hblk_cnt = &fn->blocks.data[h];
        for (uint32_t pk = 0u; pk < hblk_cnt->params.len; ++pk) {
            PirValueId pv = hblk_cnt->params.data[pk];
            if (pv < fn->values.len) {
                if (fn->values.data[pv].name &&
                    strncmp(fn->values.data[pv].name, "lcrr_", 5u) == 0) {
                    lcrr_cnt++;
                }
                if (pir_type_is_float(fn->values.data[pv].type) &&
                    target->caps.alloc_fpr > 0u) {
                    hdr_fp_params++;
                } else {
                    hdr_gp_params++;
                }
            } else {
                hdr_gp_params++;
            }
        }
    }
    if (lcrr_cnt >= 2u) return false;

    uint8_t ptr_bytes = target->ptr_bytes;
    PirType idx_ty = pir_ptr_idx_type(ptr_bytes);

    for (uint32_t sbi = 0u; sbi < lp->blocks.len; ++sbi) {
        PirBlockId sb = lp->blocks.data[sbi];
        if (!pir_dom_dominates(dom, sb, latch)) continue;
        const PirBlock *sblk = &fn->blocks.data[sb];

        for (uint32_t sj = 0u; sj < sblk->insts.len; ++sj) {
            PirInstId src_id = sblk->insts.data[sj];
            const PirInst *src = &fn->insts.data[src_id];
            if (src->op != PIR_OP_LOAD || (src->flags & PIR_FLAG_VOLATILE) != 0u) continue;
            if (src->ty.kind != PIR_TYPE_SCALAR || src->operand_count < 1u ||
                src->results[0] == PIR_INVALID_ID) {
                continue;
            }
            bool uses_fp = pir_type_is_float(src->ty) && target->caps.alloc_fpr > 0u;
            /* Avoid starving low-GPR targets or building deep shift-register chains;
             * also skip subword i8/i16 loads so sext/zext load fusion (lh/ldrsh/movsx) stays intact. */
            if (uses_fp) {
                if (target->caps.alloc_fpr < 16u || hdr_fp_params >= 6u || hdr_fp_params >= fp_budget) {
                    continue;
                }
            } else {
                if (target->caps.alloc_gpr < 16u || hdr_gp_params >= 6u || hdr_gp_params >= gp_budget) {
                    continue;
                }
            }
            uint32_t ssz = pir_type_bits(src->ty, ptr_bytes) / 8u;
            if (ssz < 4u) continue;
            if (only_non_esc) {
                PirPtrInfo spi = pir_alias_decompose(fn, src->operands[0], ptr_bytes);
                if (spi.kind != PIR_PTR_ALLOCA || spi.obj_id >= non_esc->cap ||
                    !non_esc->non_esc[spi.obj_id]) {
                    continue;
                }
            }

            LicmLcAddr src_a;
            if (!licm_lc_decompose_ptr(mod, fn, cfg, lp, src->operands[0], ptr_bytes, latch, &src_a)) {
                continue;
            }

            /* Check Segment A: no aliasing write between src and latch end. */
            uint8_t src_tbaa = licm_inst_tbaa(src);
            if (!licm_lc_segment_alias_free(mod, fn, non_esc, sb, sj + 1u, sblk->insts.len,
                                            src->operands[0], ssz, src_tbaa, ptr_bytes)) {
                continue;
            }
            if (sb == h && h != latch &&
                !licm_lc_segment_alias_free(mod, fn, non_esc, latch, 0u,
                                            fn->blocks.data[latch].insts.len,
                                            src->operands[0], ssz, src_tbaa, ptr_bytes)) {
                continue;
            }

            for (uint32_t lbi = 0u; lbi < lp->blocks.len; ++lbi) {
                PirBlockId lb = lp->blocks.data[lbi];
                const PirBlock *lblk = &fn->blocks.data[lb];

                for (uint32_t lj = 0u; lj < lblk->insts.len; ++lj) {
                    PirInstId ld_id = lblk->insts.data[lj];
                    if (ld_id == src_id) continue;
                    const PirInst *ld = &fn->insts.data[ld_id];
                    if (ld->op != PIR_OP_LOAD || (ld->flags & PIR_FLAG_VOLATILE) != 0u) continue;
                    if (ld->operand_count < 1u || ld->results[0] == PIR_INVALID_ID) continue;
                    if (!pir_type_eq(ld->ty, src->ty)) continue;
                    if (ld->operands[0].type.addrspace != src->operands[0].type.addrspace) continue;

                    LicmLcAddr ld_a;
                    if (!licm_lc_decompose_ptr(mod, fn, cfg, lp, ld->operands[0], ptr_bytes, latch, &ld_a)) {
                        continue;
                    }
                    if (ld_a.is_ptr_iv != src_a.is_ptr_iv ||
                        ld_a.iv_pidx != src_a.iv_pidx ||
                        ld_a.delta_iter != src_a.delta_iter ||
                        ld_a.has_base_inv_off != src_a.has_base_inv_off) {
                        continue;
                    }
                    if (ld_a.has_base_inv_off &&
                        !pir_operand_eq_exact(ld_a.base_inv_off, src_a.base_inv_off)) {
                        continue;
                    }
                    if (!ld_a.is_ptr_iv) {
                        if (!pir_operand_eq_exact(ld_a.base_ptr, src_a.base_ptr) ||
                            ld_a.iv_coeff != src_a.iv_coeff ||
                            ld_a.has_inv_term != src_a.has_inv_term) {
                            continue;
                        }
                        if (ld_a.has_inv_term &&
                            (ld_a.inv_term_coeff != src_a.inv_term_coeff ||
                             !pir_operand_eq_exact(ld_a.inv_term, src_a.inv_term))) {
                            continue;
                        }
                    }

                    /* Exact sliding-window recurrence: p_dst(k + 1) == p_src(k)
                     * iff ld_a.const_off + delta_iter == src_a.const_off. */
                    int64_t expected_src_off = 0;
                    if (!pir_safe_add_i64(ld_a.const_off, src_a.delta_iter, &expected_src_off) ||
                        expected_src_off != src_a.const_off) {
                        continue;
                    }

                    /* Check Segment B: no aliasing write between header entry and ld. */
                    uint8_t ld_tbaa = licm_inst_tbaa(ld);
                    if (lb == h) {
                        if (!licm_lc_segment_alias_free(mod, fn, non_esc, h, 0u, lj,
                                                        ld->operands[0], ssz, ld_tbaa, ptr_bytes)) {
                            continue;
                        }
                    } else {
                        if (!licm_lc_segment_alias_free(mod, fn, non_esc, h, 0u,
                                                        fn->blocks.data[h].insts.len,
                                                        ld->operands[0], ssz, ld_tbaa, ptr_bytes) ||
                            !licm_lc_segment_alias_free(mod, fn, non_esc, latch, 0u, lj,
                                                        ld->operands[0], ssz, ld_tbaa, ptr_bytes)) {
                            continue;
                        }
                    }

                    uint32_t prev_nblks = fn->blocks.len;
                    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
                    if (pre == PIR_INVALID_ID) continue;
                    if (fn->blocks.len != prev_nblks) {
                        *rebuilt_needed = true;
                        return true;
                    }
                    {
                        bool preds_ok = true;
                        for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
                            PirBlockId p = cfg->preds[h].data[pi];
                            if (!cfg->reachable[p] || (p != pre && p != latch)) {
                                preds_ok = false;
                                break;
                            }
                        }
                        if (!preds_ok) continue;
                        const PirBlock *pblk_chk = &fn->blocks.data[pre];
                        if (pblk_chk->insts.len == 0u ||
                            fn->insts.data[pblk_chk->insts.data[pblk_chk->insts.len - 1u]].op != PIR_OP_JMP) {
                            continue;
                        }
                    }

                    /* Zero-trip fault safety: pre-loading p_dst(0) in pre is only sound when
                     * ld is guaranteed to execute on iteration 0 (e.g. rotated 1-block loop). */
                    bool *in_child = (bool *)calloc(fn->blocks.len, sizeof(bool));
                    if (!in_child) abort();
                    bool ld_guaranteed = licm_store_guaranteed_on_entry(mod, fn, cfg, lp, pre,
                                                                        lb, lj, in_child);
                    free(in_child);
                    if (!ld_guaranteed) continue;

                    PirOperand iv_init_op;
                    if (!licm_get_header_edge_arg(fn, pre, h, ld_a.iv_pidx, &iv_init_op) ||
                        iv_init_op.kind == PIR_OPER_UNDEF ||
                        pir_op_is_tls_sym(mod, &iv_init_op)) {
                        continue;
                    }
                    if (ld->operands[0].kind != PIR_OPER_VAL ||
                        ld->operands[0].u.val >= fn->values.len) {
                        continue;
                    }
                    PirType ptr_ty = fn->values.data[ld->operands[0].u.val].type;
                    if (ld_a.is_ptr_iv) {
                        if (iv_init_op.kind != PIR_OPER_VAL ||
                            iv_init_op.u.val >= fn->values.len ||
                            !pir_type_eq(fn->values.data[iv_init_op.u.val].type, ptr_ty)) {
                            continue;
                        }
                    } else {
                        if (!pir_type_eq(fn->values.data[ld_a.base_ptr.u.val].type, ptr_ty)) {
                            continue;
                        }
                        if (iv_init_op.kind == PIR_OPER_IMM_INT) {
                            iv_init_op.type = ld_a.iv_ty;
                        }
                    }

                    /* Capture metadata before mutating fn->insts / fn->values. */
                    PirType    sty      = src->ty;
                    uint32_t   ld_align = ld->align;
                    uint32_t   ld_line  = ld->src_line;
                    uint32_t   ld_loc   = ld->loc_idx;
                    PirValueId ld_res   = ld->results[0];
                    PirValueId src_res  = src->results[0];

                    PirOperand init_val = licm_lc_materialize_init_val(
                        mod, fn, cfg, non_esc, pre, &ld_a, iv_init_op, ptr_ty, idx_ty,
                        sty, ssz, ld_align, ld_tbaa, ld_line, ld_loc, ptr_bytes);

                    /* Add loop-carried scalar parameter on h. */
                    uint32_t new_pidx = fn->blocks.data[h].params.len;
                    PirValueId prev_val = pir_fn_new_val(mod, fn, "lcrr", sty, h, PIR_INVALID_ID, new_pidx);
                    PIR_VEC_PUSH(&fn->blocks.data[h].params, prev_val);

                    /* Wire pre -> h with init_val and latch -> h with src_res. */
                    PirInstId pre_tid   = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
                    PirInstId latch_tid = fn->blocks.data[latch].insts.data[fn->blocks.data[latch].insts.len - 1u];
                    licm_append_all_edge_args(mod, &fn->insts.data[pre_tid], h, init_val);
                    licm_append_all_edge_args(mod, &fn->insts.data[latch_tid], h, pir_op_val(src_res, sty));

                    /* Replace all uses of ld_res with prev_val and delete ld. */
                    pir_fn_replace_val_uses(fn, ld_res, prev_val);
                    licm_remove_inst_by_id(fn, lb, ld_id);
                    licm_cleanup_dead_loop_insts(mod, fn, lp);
                    pir_fn_sanitize_dbg_refs(fn);
                    return true;
                }
            }
        }
    }

    return false;
}

/* Sink pure preheader computations (and readonly loads when lp has no writes)
 * whose uses are all dominated by lp's unique exit to reduce live-range pressure
 * across the inner loop. */
static bool licm_try_sink_past_inner_loop(const PirModule *mod, PirFunction *fn,
                                          const PirTargetSpec *target,
                                          const PirCfg *cfg, const PirDom *dom,
                                          const PirLoop *lp, const LicmNonEsc *non_esc) {
    /* Find single preheader block jumping directly into lp->header. */
    PirBlockId pre = PIR_INVALID_ID;
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        PirBlockId p = cfg->preds[lp->header].data[pi];
        if (p < lp->num_blocks && lp->in_loop[p]) continue;
        if (pre != PIR_INVALID_ID) return false;
        pre = p;
    }
    if (pre == PIR_INVALID_ID || cfg->succs[pre].len != 1u) return false;

    /* Find unique exit block whose only preds are in lp. */
    PirBlockId exit_b = PIR_INVALID_ID;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
            PirBlockId dst = cfg->succs[b].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst]) continue;
            if (exit_b == PIR_INVALID_ID) exit_b = dst;
            else if (exit_b != dst) return false;
        }
    }
    if (exit_b == PIR_INVALID_ID) return false;
    for (uint32_t pi = 0u; pi < cfg->preds[exit_b].len; ++pi) {
        PirBlockId p = cfg->preds[exit_b].data[pi];
        if (p >= lp->num_blocks || !lp->in_loop[p]) return false;
    }

    /* Check whether lp has any memory writes / calls (determines if loads can sink). */
    uint32_t leff = loop_scan_effects(mod, fn, target, cfg, lp);
    bool lp_readonly = ((leff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) == 0u);

    /* Walk preheader backwards so sinking a load allows sinking its address calculation too. */
    bool sank_any = false;
    PirBlock *pblk = &fn->blocks.data[pre];
    for (uint32_t k = pblk->insts.len; k > 1u; --k) {
        uint32_t idx = k - 2u;
        PirInstId iid = pblk->insts.data[idx];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) continue;
        uint32_t ieff = pir_inst_effects(mod, fn, ins);
        bool ok_op = false;
        if ((ieff & PIR_EFF_PURE_HOISTABLE) != 0u &&
            ins->op != PIR_OP_CONST && ins->op != PIR_OP_ADDR) {
            ok_op = true;
        } else if (lp_readonly && ins->op == PIR_OP_LOAD &&
                   (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                   (ieff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) == 0u) {
            uint32_t lsz = pir_type_bits(ins->ty, target->ptr_bytes) / 8u;
            bool clobbered_in_pre = (lsz == 0u);
            /* Must not sink a load past any aliasing store, memory write, call, or barrier
             * occurring later in the preheader block itself. */
            for (uint32_t m = idx + 1u; m < pblk->insts.len && !clobbered_in_pre; ++m) {
                const PirInst *mi = &fn->insts.data[pblk->insts.data[m]];
                if (mi->op == PIR_OP_STORE && (mi->flags & PIR_FLAG_VOLATILE) == 0u) {
                    uint32_t msz = pir_type_bits(mi->ty, target->ptr_bytes) / 8u;
                    if (msz == 0u ||
                        licm_alias_query_tbaa(mod, fn, non_esc,
                                              ins->operands[0], lsz, licm_inst_tbaa(ins),
                                              mi->operands[1], msz, licm_inst_tbaa(mi),
                                              target->ptr_bytes) != PIR_ALIAS_NO) {
                        clobbered_in_pre = true;
                    }
                } else if ((pir_inst_effects(mod, fn, mi) &
                            (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                    clobbered_in_pre = true;
                }
            }
            if (!clobbered_in_pre) ok_op = true;
        }
        if (!ok_op) continue;

        /* Verify every use of ins->results[0] is strictly outside lp AND dominated by exit_b. */
        PirValueId rv = ins->results[0];
        bool has_use = false;
        bool all_in_exit_dom = true;
        for (uint32_t b = 0u; b < fn->blocks.len && all_in_exit_dom; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && all_in_exit_dom; ++j) {
                const PirInst *ui = &fn->insts.data[blk->insts.data[j]];
                if (ui->op == PIR_OP_DBG_DECLARE || ui->op == PIR_OP_DBG_VALUE) continue;
                if (pir_inst_uses_val(ui, rv)) {
                    has_use = true;
                    if ((b < lp->num_blocks && lp->in_loop[b]) || !pir_dom_dominates(dom, exit_b, b)) {
                        all_in_exit_dom = false;
                    }
                }
            }
        }
        if (!has_use || !all_in_exit_dom) continue;

        /* Move iid from pre[idx] to exit_b[0]. */
        licm_remove_inst_at(fn, pre, idx);
        PirBlock *eblk = &fn->blocks.data[exit_b];
        PIR_VEC_PUSH(&eblk->insts, iid);
        for (uint32_t m = eblk->insts.len - 1u; m > 0u; --m) {
            eblk->insts.data[m] = eblk->insts.data[m - 1u];
        }
        eblk->insts.data[0] = iid;
        fn->values.data[rv].def_inst  = iid;
        fn->values.data[rv].def_block = exit_b;
        sank_any = true;
    }
    if (sank_any) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return sank_any;
}

/* Move an instruction out of a loop block into the preheader just before its terminator. */
static PirOperand licm_make_float_one(PirType ty) {
    PirOperand op;
    memset(&op, 0, sizeof(op));
    op.kind = PIR_OPER_IMM_FLOAT;
    op.type = ty;
    op.u.imm_float.raw_val = 1.0;
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F32) {
        op.u.imm_float.bits         = UINT64_C(0x3F800000);
        op.u.imm_float.f32_bits     = 0x3F800000u;
        op.u.imm_float.has_f32_bits = true;
    } else {
        op.u.imm_float.bits = UINT64_C(0x3FF0000000000000);
    }
    return op;
}

static bool licm_is_float_pm_one(const PirFunction *fn, PirOperand op, PirScalarType sk) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && fn->insts.data[did].op == PIR_OP_CONST &&
            fn->insts.data[did].operand_count == 1u) {
            op = fn->insts.data[did].operands[0];
        }
    }
    if (op.kind != PIR_OPER_IMM_FLOAT) return false;
    op.type = pir_type_scalar(sk);
    uint64_t b = pir_imm_float_bits(&op);
    if (sk == PIR_SCALAR_F32) {
        return (b & 0x7FFFFFFFu) == 0x3F800000u;
    }
    return (b & UINT64_C(0x7FFFFFFFFFFFFFFF)) == UINT64_C(0x3FF0000000000000);
}

/* Under [fast], convert loop-body `fdiv [fast] %x, %d` with loop-invariant `%d`
 * into `%inv = fdiv [fast] 1.0, %d` hoisted to the loop preheader plus `fmul [fast] %x, %inv`. */
static bool licm_try_hoist_fast_fdiv_recip(PirModule *mod, PirFunction *fn,
                                           const PirTargetSpec *target, const PirCfg *cfg,
                                           PirLoop *lp, PirBlockId b, uint32_t j,
                                           bool b_dom_latches, bool *rebuilt_needed) {
    if (!b_dom_latches) return false;
    PirInstId iid = fn->blocks.data[b].insts.data[j];
    const PirInst *ins = &fn->insts.data[iid];
    if (ins->op != PIR_OP_FDIV || ins->operand_count != 2u ||
        (ins->flags & PIR_FLAG_FAST) == 0u) {
        return false;
    }
    bool is_scalar_fp = (ins->ty.kind == PIR_TYPE_SCALAR &&
                         (ins->ty.u.scalar == PIR_SCALAR_F32 ||
                          ins->ty.u.scalar == PIR_SCALAR_F64));
    bool is_vec_fp = (ins->ty.kind == PIR_TYPE_VECTOR && pir_type_is_float(ins->ty) &&
                      (!target || pir_vec_bits(ins->ty.u.vec) <= target->caps.max_simd_bits));
    if (!is_scalar_fp && !is_vec_fp) return false;

    PirOperand num = ins->operands[0];
    PirOperand den = ins->operands[1];
    if (den.kind != PIR_OPER_VAL || !op_is_invariant(fn, lp, den)) return false;
    if (op_is_invariant(fn, lp, num)) return false;
    if (is_scalar_fp) {
        if (licm_is_float_pm_one(fn, num, ins->ty.u.scalar)) return false;
        /* Skip constant divisors (handled directly by GVN reciprocal folding). */
        PirInstId ddid = (den.u.val < fn->values.len) ? fn->values.data[den.u.val].def_inst : PIR_INVALID_ID;
        if (ddid != PIR_INVALID_ID && fn->insts.data[ddid].op == PIR_OP_CONST) return false;
    }

    PirType  fty = ins->ty;
    uint32_t flg = ins->flags;
    uint32_t ln  = ins->src_line;
    uint32_t lc  = ins->loc_idx;

    uint32_t prev_nblks = fn->blocks.len;
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;

    /* Reuse an already-hoisted reciprocal in `pre` for the same `(fty, den)`. */
    PirValueId inv_v = PIR_INVALID_ID;
    const PirBlock *pblk = &fn->blocks.data[pre];
    for (uint32_t pi = 0u; pi + 1u < pblk->insts.len; ++pi) {
        const PirInst *pins = &fn->insts.data[pblk->insts.data[pi]];
        if (pins->op == PIR_OP_FDIV && (pins->flags & PIR_FLAG_FAST) != 0u &&
            pir_type_eq(pins->ty, fty) && pins->operand_count == 2u &&
            pins->results[0] != PIR_INVALID_ID &&
            pir_operand_eq_exact(pins->operands[1], den)) {
            if (is_scalar_fp) {
                PirOperand one_op = licm_make_float_one(fty);
                if (pir_operand_eq_exact(pins->operands[0], one_op)) {
                    inv_v = pins->results[0];
                    break;
                }
            } else if (pins->operands[0].kind == PIR_OPER_VAL &&
                       pins->operands[0].u.val < fn->values.len) {
                PirInstId sid = fn->values.data[pins->operands[0].u.val].def_inst;
                if (sid != PIR_INVALID_ID && fn->insts.data[sid].op == PIR_OP_SPLAT &&
                    fn->insts.data[sid].operand_count == 1u) {
                    PirType st = pir_type_scalar(pir_vec_elem_scalar(fty.u.vec));
                    PirOperand one_s = licm_make_float_one(st);
                    if (pir_operand_eq_exact(fn->insts.data[sid].operands[0], one_s)) {
                        inv_v = pins->results[0];
                        break;
                    }
                }
            }
        }
    }

    if (inv_v == PIR_INVALID_ID) {
        PirOperand one_op;
        if (is_scalar_fp) {
            one_op = licm_make_float_one(fty);
        } else {
            PirType st = pir_type_scalar(pir_vec_elem_scalar(fty.u.vec));
            PirValueId sv = pir_fn_new_val(mod, fn, "lrcp_one", fty, pre, PIR_INVALID_ID, 0u);
            PirInst sp = pir_make_inst(PIR_OP_SPLAT, fty, ln, lc);
            sp.operand_count = 1u;
            sp.operands      = pir_alloc_ops(mod, 1u);
            sp.operands[0]   = licm_make_float_one(st);
            sp.results[0]    = sv;
            licm_insert_before_term(fn, pre, sp);
            one_op = pir_op_val(sv, fty);
        }
        inv_v = pir_fn_new_val(mod, fn, "lrcp", fty, pre, PIR_INVALID_ID, 0u);
        PirInst ri = pir_make_inst(PIR_OP_FDIV, fty, ln, lc);
        ri.flags         = flg;
        ri.operand_count = 2u;
        ri.operands      = pir_alloc_ops(mod, 2u);
        ri.operands[0]   = one_op;
        ri.operands[1]   = den;
        ri.results[0]    = inv_v;
        licm_insert_before_term(fn, pre, ri);
    }

    PirInst *cur = &fn->insts.data[iid];
    cur->op          = PIR_OP_FMUL;
    cur->operands[1] = pir_op_val(inv_v, fty);
    if (fn->blocks.len != prev_nblks) {
        *rebuilt_needed = true;
    }
    return true;
}

static void hoist_inst(PirFunction *fn, PirBlockId from_b, uint32_t idx, PirBlockId pre) {
    PirInstIdVec *src = &fn->blocks.data[from_b].insts;
    PirInstId iid = src->data[idx];
    for (uint32_t k = idx; k + 1u < src->len; ++k) {
        src->data[k] = src->data[k + 1u];
    }
    src->len--;

    /* Insert before preheader's terminator. */
    PirInstIdVec *dst = &fn->blocks.data[pre].insts;
    PIR_VEC_PUSH(dst, iid);
    if (dst->len >= 2u) {
        PirInstId term = dst->data[dst->len - 2u];
        dst->data[dst->len - 2u] = iid;
        dst->data[dst->len - 1u] = term;
    }

    PirInst *ins = &fn->insts.data[iid];
    pir_inst_clear_spec_flags(ins);
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv != PIR_INVALID_ID) fn->values.data[rv].def_block = pre;
    }
}

/* Return true iff block b dominates every reachable in-loop latch of lp. */
static bool licm_block_dominates_latches(const PirCfg *cfg, const PirDom *dom,
                                         const PirLoop *lp, PirBlockId b) {
    bool has_latch = false;
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        PirBlockId p = cfg->preds[lp->header].data[pi];
        if (p < lp->num_blocks && lp->in_loop[p] && cfg->reachable[p]) {
            has_latch = true;
            if (!pir_dom_dominates(dom, b, p)) return false;
        }
    }
    return has_latch;
}

/* =========================================================================
 * Dual Loop-Invariant Upper/Lower-Bound Exit Hoisting
 *
 * When a loop tests two loop-invariant bounds on the same value in succession
 * (either via chained conditional branches `b1 -> b2` sharing the exact same
 * exit target & block args with no side effects in `b2`, or via a combined
 * `and.i8(c1, c2)` / `or.i8(c1, c2)`), hoist `min(lim1, lim2)` (or `max`)
 * as LIR-legal `cmp` + `select` into the preheader and fold both tests into
 * a single compare.
 * ========================================================================= */

typedef struct {
    PirOperand x;
    PirOperand lim;
    PirType    ty;
    bool       is_upper;  /* true: x < lim or x <= lim; false: x > lim or x >= lim */
    bool       is_strict; /* true: < / >; false: <= / >= */
    bool       is_signed;
} LicmBoundCmp;

static PirOperand licm_peel_copy_op(const PirFunction *fn, PirOperand op) {
    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) break;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_COPY && d->operand_count >= 1u) {
            op = d->operands[0];
            continue;
        }
        break;
    }
    return op;
}

static bool licm_bound_lim_is_preheader_safe(const PirModule *mod, const PirFunction *fn,
                                             const PirDom *dom, const PirLoop *lp,
                                             PirType ty, PirOperand op, PirOperand *norm_out) {
    uint32_t bits = pir_scalar_int_bits(ty);
    if (bits > 0u && bits <= 64u) {
        uint64_t cv = 0u;
        if (pir_op_const_int(fn, op, &cv)) {
            *norm_out = pir_op_imm_i(cv & pir_mask_bits(bits), false, ty);
            return true;
        }
    }
    if (op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &op)) return false;
    if (!op_is_invariant(fn, lp, op)) return false;
    if (op.kind == PIR_OPER_VAL) {
        if (op.u.val >= fn->values.len) return false;
        PirBlockId db = fn->values.data[op.u.val].def_block;
        if (db != PIR_INVALID_ID &&
            (db >= dom->num_blocks || !pir_dom_dominates(dom, db, lp->header))) {
            return false;
        }
        if (!pir_type_eq(fn->values.data[op.u.val].type, ty)) return false;
    }
    *norm_out = op;
    norm_out->type = ty;
    return true;
}

static bool licm_cmp_negate(PirOpcode op, PirOpcode *out) {
    if (op == PIR_OP_CMP_LT_S) { *out = PIR_OP_CMP_GE_S; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = PIR_OP_CMP_GT_S; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = PIR_OP_CMP_LE_S; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = PIR_OP_CMP_LT_S; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = PIR_OP_CMP_GE_U; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = PIR_OP_CMP_GT_U; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = PIR_OP_CMP_LE_U; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = PIR_OP_CMP_LT_U; return true; }
    return false;
}

static bool licm_parse_bound_cmp(const PirModule *mod, const PirFunction *fn,
                                 const PirDom *dom, const PirLoop *lp,
                                 PirOperand cond_op, bool want_true,
                                 LicmBoundCmp *out) {
    cond_op = licm_peel_copy_op(fn, cond_op);
    if (cond_op.kind != PIR_OPER_VAL || cond_op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[cond_op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *cmp = &fn->insts.data[did];
    if (cmp->operand_count != 2u || cmp->flags != PIR_FLAG_NONE ||
        cmp->ty.kind != PIR_TYPE_SCALAR) {
        return false;
    }
    PirScalarType sk = cmp->ty.u.scalar;
    uint32_t ibits = pir_scalar_int_bits(cmp->ty);
    bool ty_ok = (sk == PIR_SCALAR_PTR) || (ibits >= 8u && ibits <= 64u);
    if (!ty_ok) return false;

    PirOpcode eff = cmp->op;
    if (!want_true && !licm_cmp_negate(cmp->op, &eff)) return false;
    if (eff != PIR_OP_CMP_LT_S && eff != PIR_OP_CMP_LE_S &&
        eff != PIR_OP_CMP_GT_S && eff != PIR_OP_CMP_GE_S &&
        eff != PIR_OP_CMP_LT_U && eff != PIR_OP_CMP_LE_U &&
        eff != PIR_OP_CMP_GT_U && eff != PIR_OP_CMP_GE_U) {
        return false;
    }

    PirOperand norm0, norm1;
    bool inv0 = licm_bound_lim_is_preheader_safe(mod, fn, dom, lp, cmp->ty, cmp->operands[0], &norm0);
    bool inv1 = licm_bound_lim_is_preheader_safe(mod, fn, dom, lp, cmp->ty, cmp->operands[1], &norm1);
    if (inv0 == inv1) return false;

    PirOperand x_op, lim_op;
    PirOpcode op_on_x = eff;
    if (!inv0 && inv1) {
        x_op   = licm_peel_copy_op(fn, cmp->operands[0]);
        lim_op = norm1;
    } else {
        x_op   = licm_peel_copy_op(fn, cmp->operands[1]);
        lim_op = norm0;
        if (!pir_cmp_swap(eff, &op_on_x)) return false;
    }
    if (x_op.kind != PIR_OPER_VAL || x_op.u.val >= fn->values.len) return false;
    if (op_is_invariant(fn, lp, x_op)) return false;
    x_op.type = cmp->ty;

    memset(out, 0, sizeof(*out));
    out->x   = x_op;
    out->lim = lim_op;
    out->ty  = cmp->ty;
    if (op_on_x == PIR_OP_CMP_LT_S) {
        out->is_upper = true;  out->is_strict = true;  out->is_signed = true;
    } else if (op_on_x == PIR_OP_CMP_LE_S) {
        out->is_upper = true;  out->is_strict = false; out->is_signed = true;
    } else if (op_on_x == PIR_OP_CMP_GT_S) {
        out->is_upper = false; out->is_strict = true;  out->is_signed = true;
    } else if (op_on_x == PIR_OP_CMP_GE_S) {
        out->is_upper = false; out->is_strict = false; out->is_signed = true;
    } else if (op_on_x == PIR_OP_CMP_LT_U) {
        out->is_upper = true;  out->is_strict = true;  out->is_signed = false;
    } else if (op_on_x == PIR_OP_CMP_LE_U) {
        out->is_upper = true;  out->is_strict = false; out->is_signed = false;
    } else if (op_on_x == PIR_OP_CMP_GT_U) {
        out->is_upper = false; out->is_strict = true;  out->is_signed = false;
    } else if (op_on_x == PIR_OP_CMP_GE_U) {
        out->is_upper = false; out->is_strict = false; out->is_signed = false;
    } else {
        return false;
    }
    return true;
}

static bool licm_try_shift_const_strictness(const PirFunction *fn, LicmBoundCmp *b,
                                            bool target_strict) {
    if (b->is_strict == target_strict) return true;
    uint32_t bits = pir_scalar_int_bits(b->ty);
    if (bits == 0u || bits > 64u) return false;
    uint64_t cu = 0u;
    if (!pir_op_const_int(fn, b->lim, &cu)) return false;
    uint64_t mask = pir_mask_bits(bits);
    cu &= mask;
    /* Upper bound: (x <= C) <-> (x < C + 1) when C < MAX; (x < C) <-> (x <= C - 1) when C > MIN.
     * Lower bound: (x >= C) <-> (x > C - 1) when C > MIN; (x > C) <-> (x >= C + 1) when C < MAX. */
    bool add_one = (b->is_upper && !b->is_strict && target_strict) ||
                   (!b->is_upper && b->is_strict && !target_strict);
    if (b->is_signed) {
        int64_t cs   = pir_sext_bits(cu, bits);
        int64_t smin = (bits == 64u) ? INT64_MIN : -(int64_t)(UINT64_C(1) << (bits - 1u));
        int64_t smax = (bits == 64u) ? INT64_MAX : (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
        if (add_one) {
            if (cs >= smax) return false;
            cs += 1;
        } else {
            if (cs <= smin) return false;
            cs -= 1;
        }
        b->lim       = pir_op_imm_i((uint64_t)cs & mask, false, b->ty);
        b->is_strict = target_strict;
        return true;
    }
    if (add_one) {
        if (cu >= mask) return false;
        cu += 1u;
    } else {
        if (cu == 0u) return false;
        cu -= 1u;
    }
    b->lim       = pir_op_imm_i(cu & mask, false, b->ty);
    b->is_strict = target_strict;
    return true;
}

static bool licm_normalize_bound_pair(const PirFunction *fn,
                                      LicmBoundCmp *b1, LicmBoundCmp *b2) {
    if (!pir_operand_eq_exact(b1->x, b2->x) || !pir_type_eq(b1->ty, b2->ty) ||
        b1->is_upper != b2->is_upper || b1->is_signed != b2->is_signed) {
        return false;
    }
    if (b1->is_strict != b2->is_strict) {
        if (!licm_try_shift_const_strictness(fn, b2, b1->is_strict) &&
            !licm_try_shift_const_strictness(fn, b1, b2->is_strict)) {
            return false;
        }
    }
    return b1->is_strict == b2->is_strict;
}

static PirOpcode licm_bound_cmp_opcode(const LicmBoundCmp *b) {
    if (b->is_upper) {
        if (b->is_strict) return b->is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U;
        return b->is_signed ? PIR_OP_CMP_LE_S : PIR_OP_CMP_LE_U;
    }
    if (b->is_strict) return b->is_signed ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U;
    return b->is_signed ? PIR_OP_CMP_GE_S : PIR_OP_CMP_GE_U;
}

static PirOperand licm_emit_preheader_bound_minmax(PirModule *mod, PirFunction *fn,
                                                   PirBlockId pre, const LicmBoundCmp *b1,
                                                   const LicmBoundCmp *b2,
                                                   uint32_t sline, uint32_t sloc) {
    if (pir_operand_eq_exact(b1->lim, b2->lim)) {
        return b1->lim;
    }
    uint32_t bits = pir_scalar_int_bits(b1->ty);
    if (bits > 0u && bits <= 64u) {
        uint64_t u1 = 0u, u2 = 0u;
        if (pir_op_const_int(fn, b1->lim, &u1) && pir_op_const_int(fn, b2->lim, &u2)) {
            uint64_t mask = pir_mask_bits(bits);
            u1 &= mask;
            u2 &= mask;
            bool take1;
            if (b1->is_signed) {
                int64_t s1 = pir_sext_bits(u1, bits);
                int64_t s2 = pir_sext_bits(u2, bits);
                take1 = b1->is_upper ? (s1 < s2) : (s1 > s2);
            } else {
                take1 = b1->is_upper ? (u1 < u2) : (u1 > u2);
            }
            return pir_op_imm_i(take1 ? u1 : u2, false, b1->ty);
        }
    }
    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
    PirOpcode cmp_op = b1->is_upper
                       ? (b1->is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U)
                       : (b1->is_signed ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U);
    PirValueId vc = pir_fn_new_val(mod, fn, "lbound_c", i8_ty, pre, PIR_INVALID_ID, 0u);
    PirInst ci = pir_make_inst(cmp_op, b1->ty, sline, sloc);
    ci.operand_count = 2u;
    ci.operands      = pir_alloc_ops(mod, 2u);
    ci.operands[0]   = b1->lim;
    ci.operands[1]   = b2->lim;
    ci.results[0]    = vc;
    licm_insert_before_term(fn, pre, ci);

    PirValueId vl = pir_fn_new_val(mod, fn, "lbound_m", b1->ty, pre, PIR_INVALID_ID, 0u);
    PirInst si = pir_make_inst(PIR_OP_SELECT, b1->ty, sline, sloc);
    si.operand_count = 3u;
    si.operands      = pir_alloc_ops(mod, 3u);
    si.operands[0]   = pir_op_val(vc, i8_ty);
    si.operands[1]   = b1->lim;
    si.operands[2]   = b2->lim;
    si.results[0]    = vl;
    licm_insert_before_term(fn, pre, si);
    return pir_op_val(vl, b1->ty);
}

static bool licm_branch_targets_eq(const PirBranchTarget *a, const PirBranchTarget *b) {
    if (a->target != b->target || a->arg_count != b->arg_count) return false;
    for (uint32_t k = 0u; k < a->arg_count; ++k) {
        if (!pir_operand_eq_exact(a->args[k], b->args[k])) return false;
    }
    return true;
}

static bool licm_try_hoist_dual_bound_exit(PirModule *mod, PirFunction *fn,
                                           const PirCfg *cfg, const PirDom *dom,
                                           PirLoop *lp, bool *rebuilt_needed) {
    /* Shape 1: Chained conditional branches `b1 -> b2` inside `lp` where `b2` has `b1` as its
     * sole predecessor, has 0 params and no side effects, and both branches share an identical
     * exit target and identical PHI/block-parameter arguments. */
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b1 = lp->blocks.data[bi];
        const PirBlock *blk1 = &fn->blocks.data[b1];
        if (blk1->insts.len == 0u) continue;
        PirInstId t1_id = blk1->insts.data[blk1->insts.len - 1u];
        const PirInst *t1 = &fn->insts.data[t1_id];
        if (t1->op != PIR_OP_BR || t1->operand_count != 1u ||
            t1->targets[0].target == t1->targets[1].target) {
            continue;
        }

        for (uint32_t cont1_idx = 0u; cont1_idx < 2u; ++cont1_idx) {
            uint32_t exit1_idx = 1u - cont1_idx;
            PirBlockId b2 = t1->targets[cont1_idx].target;
            if (b2 == b1 || b2 == lp->header || b2 >= fn->blocks.len ||
                b2 >= lp->num_blocks || !lp->in_loop[b2]) {
                continue;
            }
            if (t1->targets[cont1_idx].arg_count != 0u ||
                fn->blocks.data[b2].params.len != 0u ||
                cfg->preds[b2].len != 1u || cfg->preds[b2].data[0] != b1) {
                continue;
            }
            const PirBlock *blk2 = &fn->blocks.data[b2];
            if (blk2->insts.len == 0u) continue;
            PirInstId t2_id = blk2->insts.data[blk2->insts.len - 1u];
            const PirInst *t2 = &fn->insts.data[t2_id];
            if (t2->op != PIR_OP_BR || t2->operand_count != 1u ||
                t2->targets[0].target == t2->targets[1].target) {
                continue;
            }

            /* Ensure every non-terminator instruction in b2 is pure and side-effect-free. */
            bool b2_pure = true;
            for (uint32_t k = 0u; k + 1u < blk2->insts.len; ++k) {
                const PirInst *mi = &fn->insts.data[blk2->insts.data[k]];
                if (pir_inst_is_dbg(mi)) continue;
                if ((pir_inst_effects(mod, fn, mi) & PIR_EFF_PURE_HOISTABLE) == 0u) {
                    b2_pure = false;
                    break;
                }
            }
            if (!b2_pure) continue;

            /* Find matching exit edge on b2 with identical target & PHI args. */
            uint32_t exit2_idx = 2u;
            if (licm_branch_targets_eq(&t2->targets[0], &t1->targets[exit1_idx])) {
                exit2_idx = 0u;
            } else if (licm_branch_targets_eq(&t2->targets[1], &t1->targets[exit1_idx])) {
                exit2_idx = 1u;
            } else {
                continue;
            }
            uint32_t cont2_idx = 1u - exit2_idx;

            LicmBoundCmp bnd1, bnd2;
            if (!licm_parse_bound_cmp(mod, fn, dom, lp, t1->operands[0], cont1_idx == 0u, &bnd1) ||
                !licm_parse_bound_cmp(mod, fn, dom, lp, t2->operands[0], cont2_idx == 0u, &bnd2)) {
                continue;
            }
            if (!licm_normalize_bound_pair(fn, &bnd1, &bnd2)) continue;

            uint32_t prev_nblks = fn->blocks.len;
            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
            if (pre == PIR_INVALID_ID) continue;
            if (fn->blocks.len != prev_nblks) {
                *rebuilt_needed = true;
                return true;
            }

            uint32_t sline = fn->insts.data[t1_id].src_line;
            uint32_t sloc  = fn->insts.data[t1_id].loc_idx;
            PirOperand comb_lim = licm_emit_preheader_bound_minmax(mod, fn, pre, &bnd1, &bnd2,
                                                                   sline, sloc);
            PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
            PirValueId vcomb = pir_fn_new_val(mod, fn, "lbound_k", i8_ty, b1, PIR_INVALID_ID, 0u);
            PirInst cnew = pir_make_inst(licm_bound_cmp_opcode(&bnd1), bnd1.ty, sline, sloc);
            cnew.operand_count = 2u;
            cnew.operands      = pir_alloc_ops(mod, 2u);
            cnew.operands[0]   = bnd1.x;
            cnew.operands[1]   = comb_lim;
            cnew.results[0]    = vcomb;
            licm_insert_before_term(fn, b1, cnew);

            /* Update b1's branch to test the hoisted min/max bound, and collapse b2 -> cont2. */
            PirInst *t1_mut = &fn->insts.data[t1_id];
            t1_mut->operands[0] = pir_op_val(vcomb, i8_ty);
            if (cont1_idx == 1u) {
                PirBranchTarget tmp = t1_mut->targets[0];
                t1_mut->targets[0]  = t1_mut->targets[1];
                t1_mut->targets[1]  = tmp;
            }

            PirInst *t2_mut = &fn->insts.data[t2_id];
            PirBranchTarget keep = t2_mut->targets[cont2_idx];
            t2_mut->op            = PIR_OP_JMP;
            t2_mut->flags         = PIR_FLAG_NONE;
            t2_mut->operand_count = 0u;
            t2_mut->operands      = NULL;
            t2_mut->targets[0]    = keep;
            memset(&t2_mut->targets[1], 0, sizeof(t2_mut->targets[1]));

            licm_cleanup_dead_loop_insts(mod, fn, lp);
            pir_fn_sanitize_dbg_refs(fn);
            *rebuilt_needed = true;
            return true;
        }
    }

    /* Shape 2: Single-block combined `and.i8(c1, c2)` or `or.i8(c1, c2)` on two loop-invariant
     * bounds of the same value. */
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op != PIR_OP_AND && ins->op != PIR_OP_OR) ||
                ins->operand_count != 2u || ins->flags != PIR_FLAG_NONE ||
                ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I8 ||
                ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) {
                continue;
            }
            bool is_and = (ins->op == PIR_OP_AND);
            LicmBoundCmp bnd1, bnd2;
            if (!licm_parse_bound_cmp(mod, fn, dom, lp, ins->operands[0], is_and, &bnd1) ||
                !licm_parse_bound_cmp(mod, fn, dom, lp, ins->operands[1], is_and, &bnd2)) {
                continue;
            }
            if (!licm_normalize_bound_pair(fn, &bnd1, &bnd2)) continue;

            uint32_t prev_nblks = fn->blocks.len;
            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
            if (pre == PIR_INVALID_ID) continue;
            if (fn->blocks.len != prev_nblks) {
                *rebuilt_needed = true;
                return true;
            }

            uint32_t sline = fn->insts.data[iid].src_line;
            uint32_t sloc  = fn->insts.data[iid].loc_idx;
            PirOperand comb_lim = licm_emit_preheader_bound_minmax(mod, fn, pre, &bnd1, &bnd2,
                                                                   sline, sloc);
            PirOpcode new_op = licm_bound_cmp_opcode(&bnd1);
            if (!is_and && !licm_cmp_negate(new_op, &new_op)) continue;

            PirInst *mut = &fn->insts.data[iid];
            mut->op            = new_op;
            mut->ty            = bnd1.ty;
            mut->flags         = PIR_FLAG_NONE;
            mut->operands      = pir_alloc_ops(mod, 2u);
            mut->operands[0]   = bnd1.x;
            mut->operands[1]   = comb_lim;
            mut->operand_count = 2u;

            licm_cleanup_dead_loop_insts(mod, fn, lp);
            pir_fn_sanitize_dbg_refs(fn);
            return true;
        }
    }

    return false;
}

/* Cheap 1-cycle GP ops that should not be hoisted out of cold (non-latch-dominating)
 * loop blocks when GP register pressure approaches the target's LICM GP budget. */
static bool licm_is_cheap_cold_gp_op(const PirInst *ins) {
    if (ins->ty.kind == PIR_TYPE_VECTOR || pir_type_is_float(ins->ty)) return false;
    if (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U) return true;
    return ins->op == PIR_OP_ADD     || ins->op == PIR_OP_SUB    ||
           ins->op == PIR_OP_NEG     || ins->op == PIR_OP_NOT    ||
           ins->op == PIR_OP_AND     || ins->op == PIR_OP_OR     ||
           ins->op == PIR_OP_XOR     || ins->op == PIR_OP_SHL    ||
           ins->op == PIR_OP_SHR     || ins->op == PIR_OP_SAR    ||
           ins->op == PIR_OP_ZEXT    || ins->op == PIR_OP_SEXT   ||
           ins->op == PIR_OP_TRUNC   || ins->op == PIR_OP_COPY   ||
           ins->op == PIR_OP_SELECT  || ins->op == PIR_OP_PTR_ADD ||
           ins->op == PIR_OP_CONST   || ins->op == PIR_OP_ADDR;
}

/* Return true if hoisting `ins` (a GP-class instruction) adds net live-in GP register
 * pressure across `lp` (i.e. none of its GP value operands become dead inside `lp`). */
static bool licm_hoist_increases_gp_pressure(const PirFunction *fn, const PirLoop *lp,
                                             PirInstId self_iid, const PirInst *ins) {
    uint32_t freed_ops = 0u;
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind != PIR_OPER_VAL) continue;
        if (!op_is_invariant(fn, lp, ins->operands[k])) continue;
        PirValueId v = ins->operands[k].u.val;
        if (v >= fn->values.len) continue;
        if (pir_type_is_float(fn->values.data[v].type) ||
            fn->values.data[v].type.kind == PIR_TYPE_VECTOR) {
            continue;
        }
        bool dup = false;
        for (uint32_t prev = 0u; prev < k; ++prev) {
            if (ins->operands[prev].kind == PIR_OPER_VAL &&
                ins->operands[prev].u.val == v) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        bool used_elsewhere = false;
        for (uint32_t bi = 0u; bi < lp->blocks.len && !used_elsewhere; ++bi) {
            const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
            for (uint32_t j = 0u; j < blk->insts.len && !used_elsewhere; ++j) {
                PirInstId oiid = blk->insts.data[j];
                if (oiid == self_iid) continue;
                const PirInst *oi = &fn->insts.data[oiid];
                if (pir_inst_is_dbg(oi)) continue;
                if (pir_inst_uses_val(oi, v)) {
                    used_elsewhere = true;
                }
            }
        }
        if (!used_elsewhere) {
            freed_ops++;
            break;
        }
    }
    return freed_ops == 0u;
}

static bool licm_const_only_used_in_cold(const PirFunction *fn, const PirCfg *cfg,
                                         const PirDom *dom, const PirLoop *lp, PirValueId v) {
    if (v == PIR_INVALID_ID) return false;
    bool has_cold_use = false;
    for (uint32_t ub = 0u; ub < fn->blocks.len; ++ub) {
        const PirBlock *blk = &fn->blocks.data[ub];
        bool used_here = false;
        for (uint32_t j = 0u; j < blk->insts.len && !used_here; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(u)) continue;
            if (pir_inst_uses_val(u, v)) used_here = true;
        }
        if (!used_here) continue;
        if (ub >= lp->num_blocks || !lp->in_loop[ub]) return false;
        if (licm_block_dominates_latches(cfg, dom, lp, ub)) return false;
        has_cold_use = true;
    }
    return has_cold_use;
}

static bool licm_block_is_trap_exit(const PirModule *mod, const PirFunction *fn, PirBlockId b) {
    PirBlockId cur = b;
    for (uint32_t hop = 0u; hop < 4u && cur < fn->blocks.len; ++hop) {
        const PirBlock *blk = &fn->blocks.data[cur];
        if (blk->insts.len == 0u) return false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_UNREACHABLE) return true;
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                 ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT) &&
                ins->unwind_lpad_id == 0u && licm_call_is_noreturn(mod, ins)) {
                return true;
            }
        }
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op == PIR_OP_JMP && term->targets[0].target != cur) {
            cur = term->targets[0].target;
            continue;
        }
        break;
    }
    return false;
}

static bool licm_block_behind_mid_loop_exit(const PirModule *mod, const PirFunction *fn,
                                            const PirCfg *cfg, const PirDom *dom,
                                            const PirLoop *lp, PirBlockId b) {
    if (b == lp->header || lp->blocks.len <= 2u) return false;
    PirBlockId cur = dom->idom[b];
    uint32_t steps = 0u;
    while (cur != PIR_INVALID_ID && cur != lp->header && steps < lp->blocks.len) {
        if (cur >= lp->num_blocks || !lp->in_loop[cur]) break;
        for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
            PirBlockId dst = cfg->succs[cur].data[si];
            if (dst >= lp->num_blocks || !lp->in_loop[dst]) {
                if (licm_block_is_trap_exit(mod, fn, dst)) continue;
                return true;
            }
        }
        if (dom->idom[cur] == cur) break;
        cur = dom->idom[cur];
        steps++;
    }
    return false;
}

/* True if a non-latch-dominating loop block is a cold/error/exit-only arm
 * (contains a call/trap/halt or has no in-loop successor). */
static bool licm_block_is_cold_arm(const PirModule *mod, const PirFunction *fn,
                                   const PirCfg *cfg, const PirLoop *lp, PirBlockId b) {
    const PirBlock *blk = &fn->blocks.data[b];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (licm_inst_halts_loop(mod, lp, ins)) return true;
        uint32_t ie = pir_inst_effects(mod, fn, ins);
        if ((ie & PIR_EFF_MAY_TRAP) != 0u ||
            ((ie & PIR_EFF_REAL_CALL) != 0u && !licm_is_pure_hoistable(mod, fn, ins))) {
            return true;
        }
    }
    for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
        PirBlockId dst = cfg->succs[b].data[si];
        if (dst < lp->num_blocks && lp->in_loop[dst]) return false;
    }
    return true;
}

/* Return true if block b inside loop lidx dominates a child loop header (e.g. a
 * rotated inner loop's preheader behind a zero-trip guard) or lies inside a child loop,
 * and b itself contains no halting, trapping, or impure call instructions. */
static bool licm_block_hosts_child_loop_entry(const PirModule *mod, const PirFunction *fn,
                                              const PirDom *dom, const PirLoopInfo *li,
                                              uint32_t lidx, PirBlockId b) {
    const PirLoop *lp = &li->loops.data[lidx];
    const PirBlock *blk = &fn->blocks.data[b];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (licm_inst_halts_loop(mod, lp, ins)) return false;
        uint32_t ie = pir_inst_effects(mod, fn, ins);
        if ((ie & PIR_EFF_MAY_TRAP) != 0u) return false;
        if ((ie & PIR_EFF_REAL_CALL) != 0u && !licm_is_pure_hoistable(mod, fn, ins)) {
            return false;
        }
    }
    for (uint32_t ci = 0u; ci < li->loops.len; ++ci) {
        if (ci == lidx) continue;
        const PirLoop *cl = &li->loops.data[ci];
        if (cl->header < lp->num_blocks && lp->in_loop[cl->header] &&
            cl->blocks.len < lp->blocks.len) {
            if ((b < cl->num_blocks && cl->in_loop[b]) ||
                pir_dom_dominates(dom, b, cl->header)) {
                return true;
            }
        }
    }
    return false;
}

/* Sort loop indices innermost-first (smallest block count first, stable). */
static uint32_t *licm_sort_loops_innermost(const PirLoopInfo *li) {
    uint32_t nl = li->loops.len;
    if (nl == 0u) return NULL;
    uint32_t *order = (uint32_t *)malloc(nl * sizeof(uint32_t));
    if (!order) abort();
    for (uint32_t i = 0u; i < nl; ++i) order[i] = i;
    for (uint32_t i = 1u; i < nl; ++i) {
        uint32_t key = order[i];
        uint32_t ksz = li->loops.data[key].blocks.len;
        uint32_t k = i;
        while (k > 0u && li->loops.data[order[k - 1u]].blocks.len > ksz) {
            order[k] = order[k - 1u];
            k--;
        }
        order[k] = key;
    }
    return order;
}

static bool licm_widen_is_signed_or_eq_cmp(PirOpcode op) {
    return op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
           op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S ||
           op == PIR_OP_CMP_EQ   || op == PIR_OP_CMP_NE;
}

typedef struct {
    PirInstId  iid;
    PirBlockId blk;
    PirValueId old_val;
    PirValueId new_val;
} LicmWidenDerived;

static bool licm_widen_val_in_set(PirValueId v, PirValueId iv, PirValueId iv_next,
                                  const LicmWidenDerived *der, uint32_t n_der,
                                  int32_t *which_out) {
    if (v == iv) {
        if (which_out) *which_out = -2;
        return true;
    }
    if (v == iv_next) {
        if (which_out) *which_out = -1;
        return true;
    }
    for (uint32_t i = 0u; i < n_der; ++i) {
        if (v == der[i].old_val) {
            if (which_out) *which_out = (int32_t)i;
            return true;
        }
    }
    return false;
}

/* Widen i32 loop induction variables (and their [unsafe_s] derived +/- const indices)
 * to i64 on 64-bit targets when every in-loop use is sext.i64 or signed/equality compare
 * against a loop-invariant bound (zero non-widenable i32 uses, zero outside uses).
 * Eliminates per-iteration movsxd/sxtw/sext.w across all 64-bit architectures. */
static bool licm_widen_i32_ivs(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!target || target->ptr_bytes != 8u || target->caps.max_int_bits < 64u) return false;
    if (fn->blocks.len == 0u) return false;

    PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    bool overall_changed = false;

    for (uint32_t round = 0u; round < 32u; ++round) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }
        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        uint32_t nl = li.loops.len;
        if (nl == 0u) {
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
            pir_cfg_destroy(&cfg);
            break;
        }

        uint32_t *order = licm_sort_loops_innermost(&li);
        bool changed = false;

        for (uint32_t oi = 0u; oi < nl && !changed; ++oi) {
            PirLoop *lp = &li.loops.data[order[oi]];
            PirBlockId h = lp->header;
            if (h == 0u || h >= fn->blocks.len || !cfg.reachable[h]) continue;
            if (fn->blocks.data[h].params.len == 0u) continue;

            /* Inventory ALL edges in fn targeting h. */
            uint32_t out_edges = 0u, back_edges = 0u;
            PirBlockId out_blk = PIR_INVALID_ID, latch_blk = PIR_INVALID_ID;
            uint32_t out_side = 0u, latch_side = 0u;
            PirOpcode out_op = PIR_OP_JMP, latch_op = PIR_OP_JMP;
            bool cfg_ok = true;

            for (uint32_t b = 0u; b < fn->blocks.len && cfg_ok; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                if (blk->insts.len == 0u) continue;
                const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
                bool in_lp = (b < lp->num_blocks && lp->in_loop[b]);
                uint32_t nt = pir_inst_target_count(term);
                if (term->op == PIR_OP_JMP || term->op == PIR_OP_BR) {
                    uint32_t matches = 0u, mside = 0u;
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        if (pir_inst_target_const(term, ti)->target == h) {
                            matches++;
                            mside = ti;
                        }
                    }
                    if (matches > 1u) { cfg_ok = false; break; }
                    if (matches == 1u) {
                        if (!cfg.reachable[b]) { cfg_ok = false; break; }
                        if (in_lp) {
                            back_edges++;
                            latch_blk  = b;
                            latch_side = mside;
                            latch_op   = term->op;
                        } else {
                            out_edges++;
                            out_blk  = b;
                            out_side = mside;
                            out_op   = term->op;
                        }
                    }
                } else {
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        if (pir_inst_target_const(term, ti)->target == h) {
                            cfg_ok = false;
                            break;
                        }
                    }
                }
            }
            if (!cfg_ok || back_edges != 1u || out_edges == 0u) continue;

            bool is_top_tested = (h != latch_blk &&
                                  fn->blocks.data[h].insts.len > 0u &&
                                  fn->insts.data[fn->blocks.data[h].insts.data[fn->blocks.data[h].insts.len - 1u]].op == PIR_OP_BR &&
                                  latch_op == PIR_OP_JMP);

            uint32_t nparams = fn->blocks.data[h].params.len;
            for (uint32_t pidx = 0u; pidx < nparams && !changed; ++pidx) {
                PirValueId iv = fn->blocks.data[h].params.data[pidx];
                if (iv >= fn->values.len) continue;
                if (pir_scalar_int_bits(fn->values.data[iv].type) != 32u) continue;

                PirInstId latch_tid = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
                const PirBranchTarget *latch_bt = pir_inst_target_const(&fn->insts.data[latch_tid], latch_side);
                if (pidx >= latch_bt->arg_count) continue;
                PirOperand back_op = latch_bt->args[pidx];
                if (back_op.kind != PIR_OPER_VAL || back_op.u.val >= fn->values.len) continue;

                PirValueId iv_next_val = back_op.u.val;
                if (iv_next_val == iv) continue;
                PirBlockId iv_next_blk = fn->values.data[iv_next_val].def_block;
                if (iv_next_blk == PIR_INVALID_ID || iv_next_blk >= lp->num_blocks ||
                    !lp->in_loop[iv_next_blk]) {
                    continue;
                }
                PirInstId iv_next_id = fn->values.data[iv_next_val].def_inst;
                if (iv_next_id == PIR_INVALID_ID || iv_next_id >= fn->insts.len) continue;
                const PirInst *ni = &fn->insts.data[iv_next_id];
                if ((ni->op != PIR_OP_ADD && ni->op != PIR_OP_SUB) ||
                    ni->operand_count != 2u || !pir_type_eq(ni->ty, i32_ty) ||
                    licm_has_trap_flag(ni->flags)) {
                    continue;
                }

                int64_t step = 0;
                bool step_ok = false;
                if (ni->op == PIR_OP_ADD) {
                    uint64_t su = 0u;
                    if (ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == iv &&
                        pir_op_const_int(fn, ni->operands[1], &su)) {
                        step = pir_sext_bits(su & UINT64_C(0xFFFFFFFF), 32u);
                        step_ok = true;
                    } else if (ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val == iv &&
                               pir_op_const_int(fn, ni->operands[0], &su)) {
                        step = pir_sext_bits(su & UINT64_C(0xFFFFFFFF), 32u);
                        step_ok = true;
                    }
                } else {
                    uint64_t su = 0u;
                    if (ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == iv &&
                        pir_op_const_int(fn, ni->operands[1], &su)) {
                        int64_t ss = pir_sext_bits(su & UINT64_C(0xFFFFFFFF), 32u);
                        if (ss != INT64_MIN) {
                            step = -ss;
                            step_ok = true;
                        }
                    }
                }
                if (!step_ok || step == 0 || step < -16 || step > 16) continue;

                /* Prove signed no-wrap on iv + step. */
                bool has_nsw = ((ni->flags & PIR_FLAG_UNSAFE_S) != 0u);
                if (!has_nsw && (step == 1 || step == -1)) {
                    if (is_top_tested) {
                        const PirBlock *hblk = &fn->blocks.data[h];
                        const PirInst *ht = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
                        if (ht->op == PIR_OP_BR && ht->operands[0].kind == PIR_OPER_VAL &&
                            ht->operands[0].u.val < fn->values.len) {
                            PirInstId cid = fn->values.data[ht->operands[0].u.val].def_inst;
                            if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                                const PirInst *cmp = &fn->insts.data[cid];
                                bool t0_in = (ht->targets[0].target < lp->num_blocks &&
                                              lp->in_loop[ht->targets[0].target]);
                                bool t1_in = (ht->targets[1].target < lp->num_blocks &&
                                              lp->in_loop[ht->targets[1].target]);
                                if (cmp->operand_count == 2u && pir_type_eq(cmp->ty, i32_ty) &&
                                    t0_in != t1_in) {
                                    PirOpcode cop = cmp->op;
                                    if (t1_in && !pir_cmp_invert(cop, &cop)) cop = PIR_OP_UNREACHABLE;
                                    bool lhs_iv = (cmp->operands[0].kind == PIR_OPER_VAL &&
                                                   cmp->operands[0].u.val == iv);
                                    bool rhs_iv = (cmp->operands[1].kind == PIR_OPER_VAL &&
                                                   cmp->operands[1].u.val == iv);
                                    PirOperand oop = lhs_iv ? cmp->operands[1] : cmp->operands[0];
                                    if (rhs_iv && !lhs_iv) {
                                        if (!pir_cmp_swap(cop, &cop)) cop = PIR_OP_UNREACHABLE;
                                        lhs_iv = true;
                                    }
                                    if (lhs_iv) {
                                        uint64_t cu = 0u;
                                        if (step == 1) {
                                            if (cop == PIR_OP_CMP_LT_S) {
                                                has_nsw = true;
                                            } else if (cop == PIR_OP_CMP_LE_S &&
                                                       pir_op_const_int(fn, oop, &cu) &&
                                                       pir_sext_bits(cu & UINT64_C(0xFFFFFFFF), 32u) < (int64_t)INT32_MAX) {
                                                has_nsw = true;
                                            }
                                        } else {
                                            if (cop == PIR_OP_CMP_GT_S) {
                                                has_nsw = true;
                                            } else if (cop == PIR_OP_CMP_GE_S &&
                                                       pir_op_const_int(fn, oop, &cu) &&
                                                       pir_sext_bits(cu & UINT64_C(0xFFFFFFFF), 32u) > (int64_t)INT32_MIN) {
                                                has_nsw = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } else if (h == latch_blk && latch_op == PIR_OP_BR && out_edges == 1u) {
                        PirInstId ot_id = fn->blocks.data[out_blk].insts.data[fn->blocks.data[out_blk].insts.len - 1u];
                        const PirBranchTarget *obt = pir_inst_target_const(&fn->insts.data[ot_id], out_side);
                        uint64_t init_u = 0u;
                        if (pidx < obt->arg_count) {
                            PirOperand ri = (out_op == PIR_OP_JMP)
                                ? licm_resolve_preheader_init(fn, &cfg, out_blk, obt->args[pidx])
                                : obt->args[pidx];
                            if (pir_op_const_int(fn, ri, &init_u)) {
                                int64_t sinit = pir_sext_bits(init_u & UINT64_C(0xFFFFFFFF), 32u);
                                const PirInst *lt = &fn->insts.data[latch_tid];
                                if (lt->operands[0].kind == PIR_OPER_VAL &&
                                    lt->operands[0].u.val < fn->values.len) {
                                    PirInstId cid = fn->values.data[lt->operands[0].u.val].def_inst;
                                    if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                                        const PirInst *cmp = &fn->insts.data[cid];
                                        if (cmp->operand_count == 2u && pir_type_eq(cmp->ty, i32_ty)) {
                                            PirOpcode cop = cmp->op;
                                            if (latch_side == 1u && !pir_cmp_invert(cop, &cop)) {
                                                cop = PIR_OP_UNREACHABLE;
                                            }
                                            uint64_t clim = 0u;
                                            bool mlim = false;
                                            if (cmp->operands[0].kind == PIR_OPER_VAL &&
                                                cmp->operands[0].u.val == iv_next_val &&
                                                pir_op_const_int(fn, cmp->operands[1], &clim)) {
                                                mlim = true;
                                            } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
                                                       cmp->operands[1].u.val == iv_next_val &&
                                                       pir_op_const_int(fn, cmp->operands[0], &clim) &&
                                                       pir_cmp_swap(cop, &cop)) {
                                                mlim = true;
                                            }
                                            if (mlim) {
                                                int64_t slim = pir_sext_bits(clim & UINT64_C(0xFFFFFFFF), 32u);
                                                if (step == 1) {
                                                    if ((cop == PIR_OP_CMP_LT_S && sinit < slim) ||
                                                        (cop == PIR_OP_CMP_LE_S && sinit <= slim && slim < (int64_t)INT32_MAX)) {
                                                        has_nsw = true;
                                                    }
                                                } else {
                                                    if ((cop == PIR_OP_CMP_GT_S && sinit > slim) ||
                                                        (cop == PIR_OP_CMP_GE_S && sinit >= slim && slim > (int64_t)INT32_MIN)) {
                                                        has_nsw = true;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!has_nsw) continue;

                /* Verify all outside entry args at pidx are valid i32 / IMM_INT. */
                bool entry_args_ok = true;
                for (uint32_t pi = 0u; pi < cfg.preds[h].len && entry_args_ok; ++pi) {
                    PirBlockId pb = cfg.preds[h].data[pi];
                    if (pb < lp->num_blocks && lp->in_loop[pb]) continue;
                    PirOperand eop;
                    if (!licm_get_header_edge_arg(fn, pb, h, pidx, &eop) ||
                        eop.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &eop)) {
                        entry_args_ok = false;
                        break;
                    }
                    if (eop.kind == PIR_OPER_VAL) {
                        if (eop.u.val >= fn->values.len ||
                            !pir_type_eq(fn->values.data[eop.u.val].type, i32_ty)) {
                            entry_args_ok = false;
                        }
                    } else if (eop.kind != PIR_OPER_IMM_INT) {
                        entry_args_ok = false;
                    }
                }
                if (!entry_args_ok) continue;

                /* Pass 1: inspect ALL uses of iv and iv_next_val across fn, collecting
                 * derived [unsafe_s] add/sub(iv/iv_next, const) ops inside lp. */
                LicmWidenDerived derived[16];
                uint32_t n_derived = 0u;
                uint32_t sext_uses = 0u;
                bool uses_ok = true;

                for (uint32_t b = 0u; b < fn->blocks.len && uses_ok; ++b) {
                    bool in_lp = (b < lp->num_blocks && lp->in_loop[b]);
                    const PirBlock *blk = &fn->blocks.data[b];
                    for (uint32_t j = 0u; j < blk->insts.len && uses_ok; ++j) {
                        PirInstId iid = blk->insts.data[j];
                        const PirInst *ins = &fn->insts.data[iid];
                        if (pir_inst_is_dbg(ins)) continue;

                        bool uses_iv_or_next = false;
                        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                            if (ins->operands[k].kind == PIR_OPER_VAL &&
                                (ins->operands[k].u.val == iv || ins->operands[k].u.val == iv_next_val)) {
                                uses_iv_or_next = true;
                                break;
                            }
                        }
                        if (uses_iv_or_next) {
                            if (!in_lp) {
                                uses_ok = false;
                                break;
                            }
                            if (iid == iv_next_id) {
                                /* IV step itself */
                            } else if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
                                       pir_type_eq(ins->ty, i64_ty) && !licm_has_trap_flag(ins->flags) &&
                                       ins->results[0] != PIR_INVALID_ID) {
                                sext_uses++;
                            } else if (licm_widen_is_signed_or_eq_cmp(ins->op) &&
                                       ins->operand_count == 2u && pir_type_eq(ins->ty, i32_ty) &&
                                       ins->flags == PIR_FLAG_NONE) {
                                for (uint32_t k = 0u; k < 2u; ++k) {
                                    PirOperand o = ins->operands[k];
                                    if (o.kind == PIR_OPER_VAL &&
                                        (o.u.val == iv || o.u.val == iv_next_val)) {
                                        continue;
                                    }
                                    if (!op_is_invariant(fn, lp, o) || o.kind == PIR_OPER_UNDEF ||
                                        pir_op_is_tls_sym(mod, &o)) {
                                        uses_ok = false;
                                        break;
                                    }
                                    if (o.kind == PIR_OPER_VAL) {
                                        if (o.u.val >= fn->values.len ||
                                            !pir_type_eq(fn->values.data[o.u.val].type, i32_ty)) {
                                            uses_ok = false;
                                            break;
                                        }
                                        PirBlockId db = fn->values.data[o.u.val].def_block;
                                        if (db != PIR_INVALID_ID &&
                                            (db >= dom.num_blocks || !pir_dom_dominates(&dom, db, h))) {
                                            uses_ok = false;
                                            break;
                                        }
                                    } else if (o.kind != PIR_OPER_IMM_INT) {
                                        uses_ok = false;
                                        break;
                                    }
                                }
                            } else if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) &&
                                       ins->operand_count == 2u && pir_type_eq(ins->ty, i32_ty) &&
                                       (ins->flags & PIR_FLAG_UNSAFE_S) != 0u &&
                                       !licm_has_trap_flag(ins->flags) &&
                                       ins->results[0] != PIR_INVALID_ID &&
                                       ins->results[1] == PIR_INVALID_ID) {
                                bool d_ok = true;
                                for (uint32_t k = 0u; k < 2u; ++k) {
                                    PirOperand o = ins->operands[k];
                                    if (o.kind == PIR_OPER_VAL &&
                                        (o.u.val == iv || o.u.val == iv_next_val)) {
                                        continue;
                                    }
                                    if (!pir_op_const_int(fn, o, NULL)) {
                                        d_ok = false;
                                        break;
                                    }
                                }
                                if (!d_ok || n_derived >= 16u) {
                                    uses_ok = false;
                                    break;
                                }
                                derived[n_derived].iid     = iid;
                                derived[n_derived].blk     = b;
                                derived[n_derived].old_val = ins->results[0];
                                derived[n_derived].new_val = PIR_INVALID_ID;
                                n_derived++;
                            } else {
                                uses_ok = false;
                                break;
                            }
                        }

                        uint32_t nt = pir_inst_target_count(ins);
                        for (uint32_t ti = 0u; ti < nt && uses_ok; ++ti) {
                            const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                            for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                                if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                                PirValueId av = bt->args[ai].u.val;
                                if (av == iv) {
                                    uses_ok = false;
                                    break;
                                }
                                if (av == iv_next_val) {
                                    if (!(b == latch_blk && ti == latch_side && ai == pidx)) {
                                        uses_ok = false;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                if (!uses_ok) continue;

                /* Pass 2: verify ALL uses of every derived op across fn. */
                for (uint32_t di = 0u; di < n_derived && uses_ok; ++di) {
                    PirValueId dv = derived[di].old_val;
                    for (uint32_t b = 0u; b < fn->blocks.len && uses_ok; ++b) {
                        bool in_lp = (b < lp->num_blocks && lp->in_loop[b]);
                        const PirBlock *blk = &fn->blocks.data[b];
                        for (uint32_t j = 0u; j < blk->insts.len && uses_ok; ++j) {
                            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                            if (pir_inst_is_dbg(ins)) continue;

                            bool uses_dv = false;
                            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                                if (ins->operands[k].kind == PIR_OPER_VAL &&
                                    ins->operands[k].u.val == dv) {
                                    uses_dv = true;
                                    break;
                                }
                            }
                            if (uses_dv) {
                                if (!in_lp) { uses_ok = false; break; }
                                if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
                                    pir_type_eq(ins->ty, i64_ty) && !licm_has_trap_flag(ins->flags) &&
                                    ins->results[0] != PIR_INVALID_ID) {
                                    sext_uses++;
                                } else if (licm_widen_is_signed_or_eq_cmp(ins->op) &&
                                           ins->operand_count == 2u && pir_type_eq(ins->ty, i32_ty) &&
                                           ins->flags == PIR_FLAG_NONE) {
                                    for (uint32_t k = 0u; k < 2u; ++k) {
                                        PirOperand o = ins->operands[k];
                                        if (o.kind == PIR_OPER_VAL &&
                                            licm_widen_val_in_set(o.u.val, iv, iv_next_val,
                                                                  derived, n_derived, NULL)) {
                                            continue;
                                        }
                                        if (!op_is_invariant(fn, lp, o) || o.kind == PIR_OPER_UNDEF ||
                                            pir_op_is_tls_sym(mod, &o)) {
                                            uses_ok = false;
                                            break;
                                        }
                                        if (o.kind == PIR_OPER_VAL) {
                                            if (o.u.val >= fn->values.len ||
                                                !pir_type_eq(fn->values.data[o.u.val].type, i32_ty)) {
                                                uses_ok = false;
                                                break;
                                            }
                                            PirBlockId db = fn->values.data[o.u.val].def_block;
                                            if (db != PIR_INVALID_ID &&
                                                (db >= dom.num_blocks || !pir_dom_dominates(&dom, db, h))) {
                                                uses_ok = false;
                                                break;
                                            }
                                        } else if (o.kind != PIR_OPER_IMM_INT) {
                                            uses_ok = false;
                                            break;
                                        }
                                    }
                                } else {
                                    uses_ok = false;
                                    break;
                                }
                            }

                            uint32_t nt = pir_inst_target_count(ins);
                            for (uint32_t ti = 0u; ti < nt && uses_ok; ++ti) {
                                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                                    if (bt->args[ai].kind == PIR_OPER_VAL &&
                                        bt->args[ai].u.val == dv) {
                                        uses_ok = false;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                if (!uses_ok || sext_uses == 0u) continue;

                /* Ensure a dedicated JMP preheader to place sext.i64(init / inv_lim). */
                if (out_edges != 1u || out_op != PIR_OP_JMP) {
                    uint32_t prev_nblks = fn->blocks.len;
                    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, &cfg, lp);
                    if (pre != PIR_INVALID_ID && fn->blocks.len != prev_nblks) {
                        changed         = true;
                        overall_changed = true;
                        break;
                    }
                    continue;
                }

                PirBlockId pre = out_blk;
                PirInstId pre_tid = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
                PirOperand init32 = fn->insts.data[pre_tid].targets[0].args[pidx];
                uint32_t sline = fn->insts.data[iv_next_id].src_line;
                uint32_t sloc  = fn->insts.data[iv_next_id].loc_idx;

                /* 1. Widen preheader init32 -> init64. */
                PirOperand init64;
                uint64_t init_cu = 0u;
                PirOperand rinit = licm_resolve_preheader_init(fn, &cfg, pre, init32);
                if (pir_op_const_int(fn, rinit, &init_cu)) {
                    init64 = licm_imm_i64(pir_sext_bits(init_cu & UINT64_C(0xFFFFFFFF), 32u), i64_ty);
                } else {
                    PirValueId sv = pir_fn_new_val(mod, fn, "ivw_i", i64_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst sx = pir_make_inst(PIR_OP_SEXT, i64_ty, sline, sloc);
                    sx.operand_count = 1u;
                    sx.operands      = pir_alloc_ops(mod, 1u);
                    sx.operands[0]   = init32;
                    sx.results[0]    = sv;
                    licm_insert_before_term(fn, pre, sx);
                    init64 = pir_op_val(sv, i64_ty);
                }

                /* 2. Replace header param iv -> iv64 and rewrite preheader edge arg. */
                PirValueId iv64 = pir_fn_new_val(mod, fn, "iv64", i64_ty, h, PIR_INVALID_ID, pidx);
                fn->blocks.data[h].params.data[pidx] = iv64;
                fn->values.data[iv].def_block = PIR_INVALID_ID;
                fn->values.data[iv].def_inst  = PIR_INVALID_ID;
                fn->insts.data[pre_tid].targets[0].args[pidx] = init64;

                /* 3. Rewrite iv_next_id in-place to add.i64 [unsafe_s] iv64, step and update latch. */
                PirValueId iv_next64 = pir_fn_new_val(mod, fn, "ivn64", i64_ty,
                                                      iv_next_blk, iv_next_id, 0u);
                {
                    PirInst *nmut = &fn->insts.data[iv_next_id];
                    nmut->op          = PIR_OP_ADD;
                    nmut->ty          = i64_ty;
                    nmut->flags       = PIR_FLAG_UNSAFE_S;
                    nmut->operands[0] = pir_op_val(iv64, i64_ty);
                    nmut->operands[1] = licm_imm_i64(step, i64_ty);
                    nmut->results[0]  = iv_next64;
                }
                fn->values.data[iv_next_val].def_block = PIR_INVALID_ID;
                fn->values.data[iv_next_val].def_inst  = PIR_INVALID_ID;
                pir_inst_target(&fn->insts.data[latch_tid], latch_side)->args[pidx] =
                    pir_op_val(iv_next64, i64_ty);

                /* 4. Rewrite derived add/sub.i32 [unsafe_s] in-place to i64. */
                for (uint32_t di = 0u; di < n_derived; ++di) {
                    PirValueId dv64 = pir_fn_new_val(mod, fn, "ivd64", i64_ty,
                                                     derived[di].blk, derived[di].iid, 0u);
                    derived[di].new_val = dv64;
                    PirInst *dmut = &fn->insts.data[derived[di].iid];
                    dmut->ty = i64_ty;
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        if (dmut->operands[k].kind == PIR_OPER_VAL &&
                            dmut->operands[k].u.val == iv) {
                            dmut->operands[k] = pir_op_val(iv64, i64_ty);
                        } else if (dmut->operands[k].kind == PIR_OPER_VAL &&
                                   dmut->operands[k].u.val == iv_next_val) {
                            dmut->operands[k] = pir_op_val(iv_next64, i64_ty);
                        } else {
                            uint64_t cu = 0u;
                            (void)pir_op_const_int(fn, dmut->operands[k], &cu);
                            dmut->operands[k] = licm_imm_i64(
                                pir_sext_bits(cu & UINT64_C(0xFFFFFFFF), 32u), i64_ty);
                        }
                    }
                    dmut->results[0] = dv64;
                    fn->values.data[derived[di].old_val].def_block = PIR_INVALID_ID;
                    fn->values.data[derived[di].old_val].def_inst  = PIR_INVALID_ID;
                }

                /* 5. Eliminate all sext.i64 uses and widen all signed/eq cmp uses inside lp. */
                PirValueId inv_cache_old[16];
                PirValueId inv_cache_new[16];
                uint32_t   inv_cache_len = 0u;

                for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                    PirBlockId b = lp->blocks.data[bi];
                    uint32_t j = 0u;
                    while (j < fn->blocks.data[b].insts.len) {
                        PirInstId iid = fn->blocks.data[b].insts.data[j];
                        PirInst *ins = &fn->insts.data[iid];
                        if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
                            pir_type_eq(ins->ty, i64_ty) &&
                            ins->operands[0].kind == PIR_OPER_VAL) {
                            int32_t which = 0;
                            if (licm_widen_val_in_set(ins->operands[0].u.val, iv, iv_next_val,
                                                      derived, n_derived, &which)) {
                                PirValueId rep = (which == -2) ? iv64
                                               : (which == -1) ? iv_next64
                                                               : derived[which].new_val;
                                PirValueId old_res = ins->results[0];
                                pir_fn_replace_val_uses(fn, old_res, rep);
                                licm_remove_inst_at(fn, b, j);
                                continue;
                            }
                        } else if (licm_widen_is_signed_or_eq_cmp(ins->op) &&
                                   ins->operand_count == 2u && pir_type_eq(ins->ty, i32_ty)) {
                            bool touches = false;
                            for (uint32_t k = 0u; k < 2u; ++k) {
                                if (ins->operands[k].kind == PIR_OPER_VAL &&
                                    licm_widen_val_in_set(ins->operands[k].u.val, iv, iv_next_val,
                                                          derived, n_derived, NULL)) {
                                    touches = true;
                                    break;
                                }
                            }
                            if (touches) {
                                uint32_t cline = ins->src_line;
                                uint32_t cloc  = ins->loc_idx;
                                PirOperand new_ops[2];
                                for (uint32_t k = 0u; k < 2u; ++k) {
                                    PirOperand o = fn->insts.data[iid].operands[k];
                                    int32_t which = 0;
                                    if (o.kind == PIR_OPER_VAL &&
                                        licm_widen_val_in_set(o.u.val, iv, iv_next_val,
                                                              derived, n_derived, &which)) {
                                        PirValueId rep = (which == -2) ? iv64
                                                       : (which == -1) ? iv_next64
                                                                       : derived[which].new_val;
                                        new_ops[k] = pir_op_val(rep, i64_ty);
                                    } else {
                                        uint64_t cu = 0u;
                                        if (pir_op_const_int(fn, o, &cu)) {
                                            new_ops[k] = licm_imm_i64(
                                                pir_sext_bits(cu & UINT64_C(0xFFFFFFFF), 32u), i64_ty);
                                        } else {
                                            PirValueId cached = PIR_INVALID_ID;
                                            for (uint32_t ci = 0u; ci < inv_cache_len; ++ci) {
                                                if (inv_cache_old[ci] == o.u.val) {
                                                    cached = inv_cache_new[ci];
                                                    break;
                                                }
                                            }
                                            if (cached == PIR_INVALID_ID) {
                                                cached = pir_fn_new_val(mod, fn, "ivw_l", i64_ty,
                                                                        pre, PIR_INVALID_ID, 0u);
                                                PirInst sx = pir_make_inst(PIR_OP_SEXT, i64_ty, cline, cloc);
                                                sx.operand_count = 1u;
                                                sx.operands      = pir_alloc_ops(mod, 1u);
                                                sx.operands[0]   = o;
                                                sx.results[0]    = cached;
                                                licm_insert_before_term(fn, pre, sx);
                                                if (inv_cache_len < 16u) {
                                                    inv_cache_old[inv_cache_len] = o.u.val;
                                                    inv_cache_new[inv_cache_len] = cached;
                                                    inv_cache_len++;
                                                }
                                            }
                                            new_ops[k] = pir_op_val(cached, i64_ty);
                                        }
                                    }
                                }
                                PirInst *cmut = &fn->insts.data[iid];
                                cmut->ty          = i64_ty;
                                cmut->operands[0] = new_ops[0];
                                cmut->operands[1] = new_ops[1];
                            }
                        }
                        j++;
                    }
                }

                pir_fn_sanitize_dbg_refs(fn);
                changed         = true;
                overall_changed = true;
                break;
            }
        }

        free(order);
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (!changed) break;
    }

    return overall_changed;
}

/* =========================================================================
 * IV Monotonic Bounds-Check Unswitching (BCE Versioning)
 *
 * For small counted innermost loops with monotonic step (+1 or -1) and
 * signed loop bound, hoists 1..8 loop-invariant in-loop bounds checks
 * (unsigned range `cmp_gt_u(sub(iv, lo), sub(hi, lo))`, optional empty-range
 * OR `cmp_gt_s(lo, hi)`, `cmp_ge_u(iv, len)`, or signed `iv < lo || iv > hi`
 * and single-sided checks) into a preheader `bce_guard`. When all range
 * checks hold across [min_iv, max_iv], dispatches to a cloned `bce_fhdr`
 * fast loop with every matched bounds-check branch folded to an unconditional
 * JMP to its in-loop continuation; otherwise falls back to the original
 * checked loop with exact trap/exception semantics.
 * ========================================================================= */

typedef struct {
    PirBlockId br_blk;
    uint32_t   cont_side;
    bool       has_lo;
    bool       lo_strict;
    PirOperand lo_op;
    bool       has_hi;
    bool       hi_strict;
    PirOperand hi_op;
} LicmBceCheck;

static bool licm_bce_has_prefix(const char *lbl) {
    return lbl != NULL && strncmp(lbl, "bce_", 4u) == 0;
}

static bool licm_bce_op_dom_hdr(const PirFunction *fn, const PirDom *dom,
                                const PirLoop *lp, PirOperand op) {
    if (op.kind == PIR_OPER_IMM_INT) return true;
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirBlockId db = fn->values.data[op.u.val].def_block;
    if (db == PIR_INVALID_ID) return true;
    if (db < lp->num_blocks && lp->in_loop[db]) return false;
    return db < dom->num_blocks && pir_dom_dominates(dom, db, lp->header);
}

static bool licm_bce_norm_inv_op(const PirModule *mod, const PirFunction *fn,
                                 const PirDom *dom, const PirLoop *lp,
                                 PirOperand op, PirType iv_ty, uint32_t iv_bits,
                                 PirOperand *out) {
    if (op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &op)) return false;
    uint64_t cu = 0u;
    if (pir_op_const_int(fn, op, &cu)) {
        int64_t sv = pir_sext_bits(cu & pir_mask_bits(iv_bits), iv_bits);
        *out = licm_imm_i64(sv, iv_ty);
        return true;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len &&
        pir_type_eq(fn->values.data[op.u.val].type, iv_ty) &&
        licm_bce_op_dom_hdr(fn, dom, lp, op)) {
        *out = op;
        return true;
    }
    return false;
}

static bool licm_bce_op_eq(const PirFunction *fn, PirOperand a, PirOperand b, uint32_t iv_bits) {
    if (pir_operand_eq_exact(a, b)) return true;
    uint64_t ca = 0u, cb = 0u;
    if (pir_op_const_int(fn, a, &ca) && pir_op_const_int(fn, b, &cb)) {
        uint64_t mask = pir_mask_bits(iv_bits);
        return (ca & mask) == (cb & mask);
    }
    return false;
}

static bool licm_bce_block_is_trap_exit(const PirModule *mod, const PirFunction *fn, PirBlockId b) {
    if (b >= fn->blocks.len) return false;
    const PirBlock *blk = &fn->blocks.data[b];
    if (blk->insts.len == 0u) return false;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_UNREACHABLE) return true;
        if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
            ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM &&
            mod != NULL && ins->operands[0].u.sym.is_func &&
            ins->operands[0].u.sym.id < mod->funcs.len &&
            (mod->funcs.data[ins->operands[0].u.sym.id].attrs & PIR_FATTR_NORETURN) != 0u) {
            return true;
        }
    }
    return false;
}

static bool licm_bce_match_unsigned_oob(const PirModule *mod, const PirFunction *fn,
                                        const PirDom *dom, const PirLoop *lp,
                                        PirOperand off_op, PirOperand span_op,
                                        PirValueId iv, PirType iv_ty, uint32_t iv_bits,
                                        PirOperand *lo_out, PirOperand *hi_out) {
    int64_t min_s = (iv_bits == 32u) ? (int64_t)INT32_MIN : INT64_MIN;
    int64_t max_s = (iv_bits == 32u) ? (int64_t)INT32_MAX : INT64_MAX;
    uint64_t mask = pir_mask_bits(iv_bits);

    /* Match off_op as `iv - lo` (sub(iv, lo), add(iv, -L), or bare iv with lo = 0). */
    PirOperand lo_op;
    memset(&lo_op, 0, sizeof(lo_op));
    bool lo_is_const = false;
    int64_t lo_const_s = 0;

    if (off_op.kind != PIR_OPER_VAL || off_op.u.val >= fn->values.len) return false;
    if (off_op.u.val == iv) {
        lo_op       = licm_imm_i64(0, iv_ty);
        lo_is_const = true;
        lo_const_s  = 0;
    } else {
        PirInstId oid = fn->values.data[off_op.u.val].def_inst;
        if (oid == PIR_INVALID_ID || oid >= fn->insts.len) return false;
        const PirInst *oi = &fn->insts.data[oid];
        if (!pir_type_eq(oi->ty, iv_ty) || licm_has_trap_flag(oi->flags) ||
            oi->operand_count != 2u) {
            return false;
        }
        if (oi->op == PIR_OP_SUB &&
            oi->operands[0].kind == PIR_OPER_VAL && oi->operands[0].u.val == iv) {
            if (!licm_bce_norm_inv_op(mod, fn, dom, lp, oi->operands[1], iv_ty, iv_bits, &lo_op)) {
                return false;
            }
            uint64_t cu = 0u;
            if (pir_op_const_int(fn, lo_op, &cu)) {
                lo_is_const = true;
                lo_const_s  = pir_sext_bits(cu & mask, iv_bits);
            }
        } else if (oi->op == PIR_OP_ADD) {
            uint64_t cu = 0u;
            bool ok_add = false;
            if (oi->operands[0].kind == PIR_OPER_VAL && oi->operands[0].u.val == iv &&
                pir_op_const_int(fn, oi->operands[1], &cu)) {
                ok_add = true;
            } else if (oi->operands[1].kind == PIR_OPER_VAL && oi->operands[1].u.val == iv &&
                       pir_op_const_int(fn, oi->operands[0], &cu)) {
                ok_add = true;
            }
            if (!ok_add) return false;
            int64_t sc = pir_sext_bits(cu & mask, iv_bits);
            if (sc == min_s) return false;
            lo_const_s  = -sc;
            lo_is_const = true;
            lo_op       = licm_imm_i64(lo_const_s, iv_ty);
        } else {
            return false;
        }
    }

    /* Match span_op as `hi - lo`. */
    PirOperand hi_op;
    memset(&hi_op, 0, sizeof(hi_op));
    bool matched_hi = false;

    uint64_t span_c = 0u;
    if (pir_op_const_int(fn, span_op, &span_c)) {
        span_c &= mask;
        if (lo_is_const) {
            uint64_t max_span = (iv_bits == 32u)
                              ? (uint64_t)((int64_t)INT32_MAX - lo_const_s)
                              : ((uint64_t)max_s - (uint64_t)lo_const_s);
            if (span_c <= max_span) {
                int64_t hi_s = (iv_bits == 32u)
                             ? (lo_const_s + (int64_t)span_c)
                             : (int64_t)((uint64_t)lo_const_s + span_c);
                hi_op      = licm_imm_i64(hi_s, iv_ty);
                matched_hi = true;
            }
        }
    } else if (span_op.kind == PIR_OPER_VAL && span_op.u.val < fn->values.len) {
        PirInstId sid = fn->values.data[span_op.u.val].def_inst;
        if (sid != PIR_INVALID_ID && sid < fn->insts.len) {
            const PirInst *si = &fn->insts.data[sid];
            if (pir_type_eq(si->ty, iv_ty) && !licm_has_trap_flag(si->flags) &&
                si->operand_count == 2u) {
                if (si->op == PIR_OP_SUB &&
                    licm_bce_op_eq(fn, si->operands[1], lo_op, iv_bits)) {
                    if (licm_bce_norm_inv_op(mod, fn, dom, lp, si->operands[0],
                                             iv_ty, iv_bits, &hi_op)) {
                        matched_hi = true;
                    }
                } else if (si->op == PIR_OP_ADD && lo_is_const) {
                    for (int side = 0; side < 2 && !matched_hi; ++side) {
                        uint64_t ac = 0u;
                        if (pir_op_const_int(fn, si->operands[1 - side], &ac)) {
                            int64_t sc = pir_sext_bits(ac & mask, iv_bits);
                            if (sc != min_s && -sc == lo_const_s &&
                                licm_bce_norm_inv_op(mod, fn, dom, lp, si->operands[side],
                                                     iv_ty, iv_bits, &hi_op)) {
                                matched_hi = true;
                            }
                        }
                    }
                }
            }
        }
        if (!matched_hi && lo_is_const && lo_const_s == 0 &&
            licm_bce_norm_inv_op(mod, fn, dom, lp, span_op, iv_ty, iv_bits, &hi_op)) {
            matched_hi = true;
        }
    }

    if (!matched_hi) return false;
    *lo_out = lo_op;
    *hi_out = hi_op;
    return true;
}

static bool licm_bce_match_empty_range_cmp(const PirFunction *fn, PirOperand cmp_op,
                                           bool want_empty, PirOperand lo_op, PirOperand hi_op,
                                           PirType iv_ty, uint32_t iv_bits) {
    if (cmp_op.kind != PIR_OPER_VAL || cmp_op.u.val >= fn->values.len) return false;
    PirInstId cid = fn->values.data[cmp_op.u.val].def_inst;
    if (cid == PIR_INVALID_ID || cid >= fn->insts.len) return false;
    const PirInst *c = &fn->insts.data[cid];
    if (c->operand_count != 2u || !pir_type_eq(c->ty, iv_ty) || licm_has_trap_flag(c->flags)) {
        return false;
    }
    PirOpcode cop = c->op;
    if (!want_empty && !pir_cmp_invert(cop, &cop)) return false;
    if (cop == PIR_OP_CMP_GT_S &&
        licm_bce_op_eq(fn, c->operands[0], lo_op, iv_bits) &&
        licm_bce_op_eq(fn, c->operands[1], hi_op, iv_bits)) {
        return true;
    }
    if (cop == PIR_OP_CMP_LT_S &&
        licm_bce_op_eq(fn, c->operands[0], hi_op, iv_bits) &&
        licm_bce_op_eq(fn, c->operands[1], lo_op, iv_bits)) {
        return true;
    }
    return false;
}

static bool licm_bce_match_cmp_leaf(const PirModule *mod, const PirFunction *fn,
                                    const PirDom *dom, const PirLoop *lp,
                                    PirOperand cond_op, bool want_oob,
                                    PirValueId iv, PirType iv_ty, uint32_t iv_bits,
                                    LicmBceCheck *out) {
    if (cond_op.kind != PIR_OPER_VAL || cond_op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[cond_op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *ins = &fn->insts.data[did];
    if (ins->operand_count != 2u || !pir_type_eq(ins->ty, iv_ty) ||
        licm_has_trap_flag(ins->flags)) {
        return false;
    }

    PirOpcode cop = ins->op;
    if (!want_oob && !pir_cmp_invert(cop, &cop)) return false;

    memset(out, 0, sizeof(*out));
    if (cop == PIR_OP_CMP_GT_U || cop == PIR_OP_CMP_LT_U) {
        PirOperand off_op  = (cop == PIR_OP_CMP_GT_U) ? ins->operands[0] : ins->operands[1];
        PirOperand span_op = (cop == PIR_OP_CMP_GT_U) ? ins->operands[1] : ins->operands[0];
        PirOperand lo_op, hi_op;
        if (licm_bce_match_unsigned_oob(mod, fn, dom, lp, off_op, span_op,
                                        iv, iv_ty, iv_bits, &lo_op, &hi_op)) {
            out->has_lo    = true;
            out->lo_strict = false;
            out->lo_op     = lo_op;
            out->has_hi    = true;
            out->hi_strict = false;
            out->hi_op     = hi_op;
            return true;
        }
        return false;
    }

    if (cop == PIR_OP_CMP_GE_U || cop == PIR_OP_CMP_LE_U) {
        PirOperand lhs = (cop == PIR_OP_CMP_GE_U) ? ins->operands[0] : ins->operands[1];
        PirOperand rhs = (cop == PIR_OP_CMP_GE_U) ? ins->operands[1] : ins->operands[0];
        PirOperand len_op;
        if (lhs.kind == PIR_OPER_VAL && lhs.u.val == iv &&
            licm_bce_norm_inv_op(mod, fn, dom, lp, rhs, iv_ty, iv_bits, &len_op)) {
            out->has_lo    = true;
            out->lo_strict = false;
            out->lo_op     = licm_imm_i64(0, iv_ty);
            out->has_hi    = true;
            out->hi_strict = true;
            out->hi_op     = len_op;
            return true;
        }
        return false;
    }

    if (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S ||
        cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S) {
        PirOperand other;
        if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == iv) {
            other = ins->operands[1];
        } else if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val == iv &&
                   pir_cmp_swap(cop, &cop)) {
            other = ins->operands[0];
        } else {
            return false;
        }
        PirOperand bound_op;
        if (!licm_bce_norm_inv_op(mod, fn, dom, lp, other, iv_ty, iv_bits, &bound_op)) {
            return false;
        }
        if (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S) {
            out->has_lo    = true;
            out->lo_strict = (cop == PIR_OP_CMP_LE_S);
            out->lo_op     = bound_op;
            return true;
        }
        if (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S) {
            out->has_hi    = true;
            out->hi_strict = (cop == PIR_OP_CMP_GE_S);
            out->hi_op     = bound_op;
            return true;
        }
    }
    return false;
}

static bool licm_bce_match_cond(const PirModule *mod, const PirFunction *fn,
                                const PirDom *dom, const PirLoop *lp,
                                PirOperand cond_op, bool want_oob,
                                PirValueId iv, PirType iv_ty, uint32_t iv_bits,
                                LicmBceCheck *out) {
    /* Unwrap up to 2 levels of boolean negation: xor(x, 1) or cmp_eq(x, 0). */
    for (uint32_t depth = 0u; depth < 2u; ++depth) {
        if (cond_op.kind != PIR_OPER_VAL || cond_op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[cond_op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->operand_count == 2u && !licm_has_trap_flag(ins->flags)) {
            uint64_t cv = 0u;
            if (ins->op == PIR_OP_XOR) {
                if (pir_op_const_int(fn, ins->operands[1], &cv) && cv == 1u) {
                    cond_op  = ins->operands[0];
                    want_oob = !want_oob;
                    continue;
                }
                if (pir_op_const_int(fn, ins->operands[0], &cv) && cv == 1u) {
                    cond_op  = ins->operands[1];
                    want_oob = !want_oob;
                    continue;
                }
            } else if (ins->op == PIR_OP_CMP_EQ) {
                if (pir_op_const_int(fn, ins->operands[1], &cv) && cv == 0u) {
                    cond_op  = ins->operands[0];
                    want_oob = !want_oob;
                    continue;
                }
                if (pir_op_const_int(fn, ins->operands[0], &cv) && cv == 0u) {
                    cond_op  = ins->operands[1];
                    want_oob = !want_oob;
                    continue;
                }
            }
        }
        break;
    }

    if (cond_op.kind != PIR_OPER_VAL || cond_op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[cond_op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *ins = &fn->insts.data[did];
    if (licm_has_trap_flag(ins->flags)) return false;

    if (((want_oob && ins->op == PIR_OP_OR) || (!want_oob && ins->op == PIR_OP_AND)) &&
        ins->operand_count == 2u) {
        /* Try empty-range OR/AND unsigned range check in either operand order. */
        for (int side = 0; side < 2; ++side) {
            LicmBceCheck u_chk;
            if (licm_bce_match_cmp_leaf(mod, fn, dom, lp, ins->operands[side], want_oob,
                                        iv, iv_ty, iv_bits, &u_chk) &&
                u_chk.has_lo && u_chk.has_hi && !u_chk.lo_strict && !u_chk.hi_strict &&
                licm_bce_match_empty_range_cmp(fn, ins->operands[1 - side], want_oob,
                                               u_chk.lo_op, u_chk.hi_op, iv_ty, iv_bits)) {
                *out = u_chk;
                return true;
            }
        }
        /* Try combined signed checks: (iv < lo || iv > hi) or (iv >= lo && iv <= hi). */
        LicmBceCheck c0, c1;
        if (licm_bce_match_cmp_leaf(mod, fn, dom, lp, ins->operands[0], want_oob,
                                    iv, iv_ty, iv_bits, &c0) &&
            licm_bce_match_cmp_leaf(mod, fn, dom, lp, ins->operands[1], want_oob,
                                    iv, iv_ty, iv_bits, &c1)) {
            if (c0.has_lo && !c0.has_hi && !c1.has_lo && c1.has_hi) {
                memset(out, 0, sizeof(*out));
                out->has_lo    = true;
                out->lo_strict = c0.lo_strict;
                out->lo_op     = c0.lo_op;
                out->has_hi    = true;
                out->hi_strict = c1.hi_strict;
                out->hi_op     = c1.hi_op;
                return true;
            }
            if (c1.has_lo && !c1.has_hi && !c0.has_lo && c0.has_hi) {
                memset(out, 0, sizeof(*out));
                out->has_lo    = true;
                out->lo_strict = c1.lo_strict;
                out->lo_op     = c1.lo_op;
                out->has_hi    = true;
                out->hi_strict = c0.hi_strict;
                out->hi_op     = c0.hi_op;
                return true;
            }
        }
        return false;
    }

    return licm_bce_match_cmp_leaf(mod, fn, dom, lp, cond_op, want_oob,
                                   iv, iv_ty, iv_bits, out);
}

static bool licm_try_iv_bce_unswitch(PirModule *mod, PirFunction *fn,
                                     const PirCfg *cfg, const PirDom *dom,
                                     PirLoopInfo *li, uint32_t lidx,
                                     bool *rebuilt_needed) {
    enum {
        BCE_MAX_BLOCKS    = 8u,
        BCE_MAX_INSTS     = 64u,
        BCE_MAX_CHECKS    = 8u,
        BCE_MAX_LIVE_OUTS = 16u
    };

    PirLoop *lp = &li->loops.data[lidx];
    if (fn->blocks.len >= 256u) return false;
    if (!pir_loop_is_innermost(li, lidx)) return false;
    if (lp->blocks.len == 0u || lp->blocks.len > BCE_MAX_BLOCKS) return false;

    PirBlockId h = lp->header;
    uint32_t orig_nblks = fn->blocks.len;
    if (h == 0u || h >= orig_nblks || !cfg->reachable[h]) return false;
    if (fn->blocks.data[h].params.len == 0u) return false;
    if (licm_bce_has_prefix(fn->blocks.data[h].label)) return false;

    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;

    /* Never re-version a loop already behind a bce_ guard/preheader; require single entry. */
    bool has_out_pred = false;
    for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
        PirBlockId pb = cfg->preds[h].data[pi];
        if (pb >= orig_nblks || !cfg->reachable[pb]) return false;
        if (pb < lp->num_blocks && lp->in_loop[pb]) continue;
        has_out_pred = true;
        if (licm_bce_has_prefix(fn->blocks.data[pb].label)) return false;
        if (cfg->preds[pb].len == 1u) {
            PirBlockId gpb = cfg->preds[pb].data[0];
            if (gpb < orig_nblks && licm_bce_has_prefix(fn->blocks.data[gpb].label)) {
                return false;
            }
        }
    }
    if (!has_out_pred) return false;

    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        if (b == h) continue;
        for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
            PirBlockId pb = cfg->preds[b].data[pi];
            if (pb < orig_nblks && cfg->reachable[pb] &&
                (pb >= lp->num_blocks || !lp->in_loop[pb])) {
                return false;
            }
        }
    }

    {
        const PirBlock *lblk_chk = &fn->blocks.data[latch];
        if (lblk_chk->insts.len == 0u) return false;
        PirOpcode lop = fn->insts.data[lblk_chk->insts.data[lblk_chk->insts.len - 1u]].op;
        if (lop != PIR_OP_JMP && lop != PIR_OP_BR) return false;
    }

    /* Validate loop size (<= 64 non-dbg insts) and check no forbidden-to-clone insts. */
    uint32_t loop_insts = 0u;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        if (blk->insts.len == 0u) return false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (licm_lcsr_clone_forbidden(mod, ins)) return false;
            if (!pir_inst_is_dbg(ins)) loop_insts++;
        }
    }
    if (loop_insts == 0u || loop_insts > BCE_MAX_INSTS) return false;

    /* Find a monotonic counted IV (step == +1 or -1) with a signed/NE loop bound
     * and 1..BCE_MAX_CHECKS in-loop bounds-check branches. */
    bool       found_iv          = false;
    uint32_t   best_pidx         = 0u;
    PirType    best_iv_ty        = pir_type_scalar(PIR_SCALAR_I64);
    uint32_t   best_iv_bits      = 0u;
    int64_t    best_step         = 0;
    PirBlockId best_exit_blk     = PIR_INVALID_ID;
    bool       best_cmp_iv_next  = false;
    PirOpcode  best_norm_cop     = PIR_OP_UNREACHABLE;
    PirOperand best_lim_op;
    memset(&best_lim_op, 0, sizeof(best_lim_op));
    LicmBceCheck best_checks[BCE_MAX_CHECKS];
    uint32_t     best_n_checks   = 0u;

    uint32_t nparams = fn->blocks.data[h].params.len;
    for (uint32_t pidx = 0u; pidx < nparams; ++pidx) {
        PirValueId iv = fn->blocks.data[h].params.data[pidx];
        if (iv >= fn->values.len) continue;
        PirType iv_ty = fn->values.data[iv].type;
        uint32_t iv_bits = pir_scalar_int_bits(iv_ty);
        if (iv_bits != 32u && iv_bits != 64u) continue;

        PirOperand iv_back_op;
        if (!licm_get_header_edge_arg(fn, latch, h, pidx, &iv_back_op) ||
            iv_back_op.kind != PIR_OPER_VAL || iv_back_op.u.val >= fn->values.len) {
            continue;
        }
        PirValueId iv_next_val = iv_back_op.u.val;
        PirBlockId iv_next_blk = fn->values.data[iv_next_val].def_block;
        if (iv_next_blk >= lp->num_blocks || !lp->in_loop[iv_next_blk]) continue;
        PirInstId iv_next_id = fn->values.data[iv_next_val].def_inst;
        if (iv_next_id == PIR_INVALID_ID || iv_next_id >= fn->insts.len) continue;
        const PirInst *step_ins = &fn->insts.data[iv_next_id];
        if ((step_ins->op != PIR_OP_ADD && step_ins->op != PIR_OP_SUB) ||
            step_ins->operand_count != 2u || !pir_type_eq(step_ins->ty, iv_ty) ||
            licm_has_trap_flag(step_ins->flags)) {
            continue;
        }

        uint64_t iv_mask = pir_mask_bits(iv_bits);
        int64_t step_s = 0;
        bool step_ok = false;
        if (step_ins->op == PIR_OP_ADD) {
            uint64_t su = 0u;
            if (step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
                pir_op_const_int(fn, step_ins->operands[1], &su)) {
                step_s  = pir_sext_bits(su & iv_mask, iv_bits);
                step_ok = true;
            } else if (step_ins->operands[1].kind == PIR_OPER_VAL &&
                       step_ins->operands[1].u.val == iv &&
                       pir_op_const_int(fn, step_ins->operands[0], &su)) {
                step_s  = pir_sext_bits(su & iv_mask, iv_bits);
                step_ok = true;
            }
        } else {
            uint64_t su = 0u;
            if (step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
                pir_op_const_int(fn, step_ins->operands[1], &su)) {
                int64_t ss = pir_sext_bits(su & iv_mask, iv_bits);
                if (ss != INT64_MIN) {
                    step_s  = -ss;
                    step_ok = true;
                }
            }
        }
        if (!step_ok || (step_s != 1 && step_s != -1)) continue;

        /* Match the loop's non-trap exit branch dominating latch (prefer latch, then header). */
        PirBlockId exit_blk   = PIR_INVALID_ID;
        int        exit_prio  = -1;
        bool       cmp_iv_nxt = false;
        PirOpcode  norm_cop   = PIR_OP_UNREACHABLE;
        PirOperand lim_op;
        memset(&lim_op, 0, sizeof(lim_op));

        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId eb = lp->blocks.data[bi];
            if (!pir_dom_dominates(dom, eb, latch)) continue;
            const PirBlock *eblk = &fn->blocks.data[eb];
            const PirInst *et = &fn->insts.data[eblk->insts.data[eblk->insts.len - 1u]];
            if (et->op != PIR_OP_BR || et->operand_count != 1u ||
                et->operands[0].kind != PIR_OPER_VAL || et->operands[0].u.val >= fn->values.len) {
                continue;
            }
            PirBlockId t0 = et->targets[0].target;
            PirBlockId t1 = et->targets[1].target;
            bool t0_in = (t0 < lp->num_blocks && lp->in_loop[t0]);
            bool t1_in = (t1 < lp->num_blocks && lp->in_loop[t1]);
            if (t0_in == t1_in) continue;
            PirBlockId ex_dst = t0_in ? t1 : t0;
            if (licm_bce_block_is_trap_exit(mod, fn, ex_dst)) continue;

            PirInstId cid = fn->values.data[et->operands[0].u.val].def_inst;
            if (cid == PIR_INVALID_ID || cid >= fn->insts.len) continue;
            const PirInst *cmp = &fn->insts.data[cid];
            if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, iv_ty) ||
                licm_has_trap_flag(cmp->flags)) {
                continue;
            }
            PirOpcode cop = cmp->op;
            if (!t0_in && !pir_cmp_invert(cop, &cop)) continue;

            bool is_nxt = false;
            PirOperand raw_lim;
            memset(&raw_lim, 0, sizeof(raw_lim));
            if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == iv_next_val) {
                is_nxt  = true;
                raw_lim = cmp->operands[1];
            } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
                       cmp->operands[1].u.val == iv_next_val && pir_cmp_swap(cop, &cop)) {
                is_nxt  = true;
                raw_lim = cmp->operands[0];
            } else if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == iv) {
                is_nxt  = false;
                raw_lim = cmp->operands[1];
            } else if (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val == iv &&
                       pir_cmp_swap(cop, &cop)) {
                is_nxt  = false;
                raw_lim = cmp->operands[0];
            } else {
                continue;
            }

            bool cop_ok = (step_s > 0)
                ? (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S || cop == PIR_OP_CMP_NE)
                : (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S || cop == PIR_OP_CMP_NE);
            if (!cop_ok) continue;

            PirOperand cand_lim;
            if (!licm_bce_norm_inv_op(mod, fn, dom, lp, raw_lim, iv_ty, iv_bits, &cand_lim)) {
                continue;
            }
            int prio = (eb == latch ? 4 : (eb == h ? 2 : 0)) + (is_nxt ? 1 : 0);
            if (prio > exit_prio) {
                exit_prio  = prio;
                exit_blk   = eb;
                cmp_iv_nxt = is_nxt;
                norm_cop   = cop;
                lim_op     = cand_lim;
            }
        }
        if (exit_blk == PIR_INVALID_ID) continue;

        /* Collect in-loop bounds-check branches on iv. */
        LicmBceCheck cands[BCE_MAX_CHECKS];
        uint32_t n_cands = 0u;
        for (uint32_t bi = 0u; bi < lp->blocks.len && n_cands < BCE_MAX_CHECKS; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            if (b == exit_blk) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            const PirInst *bt = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (bt->op != PIR_OP_BR || bt->operand_count != 1u ||
                bt->operands[0].kind != PIR_OPER_VAL || bt->operands[0].u.val >= fn->values.len) {
                continue;
            }
            PirBlockId t0 = bt->targets[0].target;
            PirBlockId t1 = bt->targets[1].target;
            bool t0_in = (t0 < lp->num_blocks && lp->in_loop[t0]);
            bool t1_in = (t1 < lp->num_blocks && lp->in_loop[t1]);
            if (t0_in == t1_in) continue;

            /* want_oob = true when target 0 is outside loop (br oob, trap, cont). */
            bool want_oob = !t0_in;
            LicmBceCheck chk;
            if (licm_bce_match_cond(mod, fn, dom, lp, bt->operands[0], want_oob,
                                    iv, iv_ty, iv_bits, &chk)) {
                chk.br_blk    = b;
                chk.cont_side = t0_in ? 0u : 1u;
                cands[n_cands++] = chk;
            }
        }
        if (n_cands == 0u) continue;

        /* Verify exit bound mode is compatible with check positions. */
        bool all_after_exit = true;
        for (uint32_t ci = 0u; ci < n_cands; ++ci) {
            if (cands[ci].br_blk == exit_blk ||
                !pir_dom_dominates(dom, exit_blk, cands[ci].br_blk)) {
                all_after_exit = false;
                break;
            }
        }
        if (!cmp_iv_nxt && !all_after_exit) {
            if (step_s > 0 && norm_cop == PIR_OP_CMP_LE_S) continue;
            if (step_s < 0 && norm_cop == PIR_OP_CMP_GE_S) continue;
        }

        if (!found_iv || n_cands > best_n_checks) {
            found_iv         = true;
            best_pidx        = pidx;
            best_iv_ty       = iv_ty;
            best_iv_bits     = iv_bits;
            best_step        = step_s;
            best_exit_blk    = exit_blk;
            best_cmp_iv_next = cmp_iv_nxt;
            best_norm_cop    = norm_cop;
            best_lim_op      = lim_op;
            best_n_checks    = n_cands;
            memcpy(best_checks, cands, (size_t)n_cands * sizeof(LicmBceCheck));
        }
    }
    if (!found_iv) return false;

    /* Compute outside blocks reachable from fast-loop exits (excluding eliminated trap edges). */
    bool *is_chk_blk = (bool *)calloc(orig_nblks > 0u ? orig_nblks : 1u, sizeof(bool));
    bool *fast_reach = (bool *)calloc(orig_nblks > 0u ? orig_nblks : 1u, sizeof(bool));
    PirBlockId *bfs_q = (PirBlockId *)malloc((orig_nblks > 0u ? orig_nblks : 1u) * sizeof(PirBlockId));
    if (!is_chk_blk || !fast_reach || !bfs_q) abort();

    for (uint32_t ci = 0u; ci < best_n_checks; ++ci) {
        is_chk_blk[best_checks[ci].br_blk] = true;
    }
    uint32_t qh = 0u, qt = 0u;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        if (is_chk_blk[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId dst = pir_inst_target_const(term, ti)->target;
            if (dst < orig_nblks && !(dst < lp->num_blocks && lp->in_loop[dst]) &&
                !fast_reach[dst]) {
                fast_reach[dst] = true;
                bfs_q[qt++] = dst;
            }
        }
    }
    while (qh < qt) {
        PirBlockId u = bfs_q[qh++];
        for (uint32_t si = 0u; si < cfg->succs[u].len; ++si) {
            PirBlockId v = cfg->succs[u].data[si];
            if (v < orig_nblks && !(v < lp->num_blocks && lp->in_loop[v]) && !fast_reach[v]) {
                fast_reach[v] = true;
                bfs_q[qt++] = v;
            }
        }
    }
    free(bfs_q);

    /* Collect bare live-out values defined in lp and used in fast-reachable outside blocks. */
    uint32_t orig_nvals = fn->values.len;
    bool *in_lp_val  = (bool *)calloc(orig_nvals > 0u ? orig_nvals : 1u, sizeof(bool));
    bool *lo_use_blk = (bool *)calloc(orig_nblks > 0u ? orig_nblks : 1u, sizeof(bool));
    if (!in_lp_val || !lo_use_blk) abort();

    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            if (blk->params.data[p] < orig_nvals) in_lp_val[blk->params.data[p]] = true;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv < orig_nvals) in_lp_val[rv] = true;
            }
        }
    }

    PirValueId live_outs[BCE_MAX_LIVE_OUTS];
    uint32_t n_lo = 0u;
    bool too_many_lo = false;
    for (uint32_t ob = 0u; ob < orig_nblks && !too_many_lo; ++ob) {
        if (!fast_reach[ob] || !cfg->reachable[ob]) continue;
        const PirBlock *oblk = &fn->blocks.data[ob];
        for (uint32_t j = 0u; j < oblk->insts.len && !too_many_lo; ++j) {
            const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind == PIR_OPER_VAL &&
                    ins->operands[oi].u.val < orig_nvals &&
                    in_lp_val[ins->operands[oi].u.val]) {
                    PirValueId lv = ins->operands[oi].u.val;
                    lo_use_blk[ob] = true;
                    bool dup = false;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (live_outs[q] == lv) { dup = true; break; }
                    }
                    if (!dup) {
                        if (n_lo >= BCE_MAX_LIVE_OUTS) { too_many_lo = true; break; }
                        live_outs[n_lo++] = lv;
                    }
                }
            }
            if (too_many_lo) break;
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && !too_many_lo; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL &&
                        bt->args[ai].u.val < orig_nvals &&
                        in_lp_val[bt->args[ai].u.val]) {
                        PirValueId lv = bt->args[ai].u.val;
                        lo_use_blk[ob] = true;
                        bool dup = false;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (live_outs[q] == lv) { dup = true; break; }
                        }
                        if (!dup) {
                            if (n_lo >= BCE_MAX_LIVE_OUTS) { too_many_lo = true; break; }
                            live_outs[n_lo++] = lv;
                        }
                    }
                }
            }
        }
    }

    PirBlockId lcssa_exit = PIR_INVALID_ID;
    if (too_many_lo) {
        free(lo_use_blk);
        free(in_lp_val);
        free(fast_reach);
        free(is_chk_blk);
        return false;
    }
    if (n_lo > 0u) {
        for (uint32_t bi = 0u; bi < lp->blocks.len && lcssa_exit == PIR_INVALID_ID; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            if (is_chk_blk[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            const PirInst *bt_ins = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(bt_ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId eb = pir_inst_target_const(bt_ins, ti)->target;
                if (eb == 0u || eb >= orig_nblks || (eb < lp->num_blocks && lp->in_loop[eb]) ||
                    !cfg->reachable[eb] || !fast_reach[eb]) {
                    continue;
                }
                bool eb_ok = true;
                for (uint32_t ob = 0u; ob < orig_nblks && eb_ok; ++ob) {
                    if (lo_use_blk[ob] && cfg->reachable[ob] && !pir_dom_dominates(dom, eb, ob)) {
                        eb_ok = false;
                    }
                }
                if (!eb_ok) continue;
                for (uint32_t pb = 0u; pb < orig_nblks && eb_ok; ++pb) {
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t pnt = pir_inst_target_count(pt);
                    bool targets_eb = false;
                    for (uint32_t pti = 0u; pti < pnt; ++pti) {
                        if (pir_inst_target_const(pt, pti)->target == eb) {
                            targets_eb = true;
                            break;
                        }
                    }
                    if (!targets_eb) continue;
                    if (pb >= lp->num_blocks || !lp->in_loop[pb]) {
                        eb_ok = false;
                        break;
                    }
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirBlockId db = fn->values.data[live_outs[q]].def_block;
                        if (db == PIR_INVALID_ID || db >= dom->num_blocks ||
                            !pir_dom_dominates(dom, db, pb)) {
                            eb_ok = false;
                            break;
                        }
                    }
                }
                if (eb_ok) {
                    lcssa_exit = eb;
                    break;
                }
            }
        }
        if (lcssa_exit == PIR_INVALID_ID) {
            free(lo_use_blk);
            free(in_lp_val);
            free(fast_reach);
            free(is_chk_blk);
            return false;
        }
    }
    free(lo_use_blk);
    free(in_lp_val);
    free(fast_reach);

    /* Ensure dedicated JMP preheader before committing any mutation. */
    uint32_t prev_nblks = fn->blocks.len;
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) {
        free(is_chk_blk);
        return false;
    }
    if (fn->blocks.len != prev_nblks) {
        free(is_chk_blk);
        *rebuilt_needed = true;
        return true;
    }

    {
        bool pre_ok = true;
        for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
            PirBlockId pb = cfg->preds[h].data[pi];
            if (!cfg->reachable[pb] || (pb != pre && pb != latch)) {
                pre_ok = false;
                break;
            }
        }
        const PirBlock *pblk_chk = &fn->blocks.data[pre];
        if (!pre_ok || pblk_chk->insts.len == 0u) {
            free(is_chk_blk);
            return false;
        }
        const PirInst *pterm_chk = &fn->insts.data[pblk_chk->insts.data[pblk_chk->insts.len - 1u]];
        if (pterm_chk->op != PIR_OP_JMP || pterm_chk->targets[0].target != h ||
            best_pidx >= pterm_chk->targets[0].arg_count) {
            free(is_chk_blk);
            return false;
        }
    }

    PirInstId pre_tid = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
    PirOperand iv_init_op = fn->insts.data[pre_tid].targets[0].args[best_pidx];
    if (iv_init_op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &iv_init_op)) {
        free(is_chk_blk);
        return false;
    }
    if (iv_init_op.kind == PIR_OPER_IMM_INT) {
        iv_init_op.type = best_iv_ty;
    } else if (iv_init_op.kind != PIR_OPER_VAL || iv_init_op.u.val >= fn->values.len ||
               !pir_type_eq(fn->values.data[iv_init_op.u.val].type, best_iv_ty)) {
        free(is_chk_blk);
        return false;
    }

    /* === Commit Bounds-Check Unswitching === */

    /* 1. Materialize LCSSA params on lcssa_exit for bare live-outs used in fast-reachable blocks. */
    if (n_lo > 0u) {
        PirValueId lcssa_params[BCE_MAX_LIVE_OUTS];
        for (uint32_t q = 0u; q < n_lo; ++q) {
            PirValueId lv = live_outs[q];
            PirType vty   = fn->values.data[lv].type;
            uint32_t pidx = fn->blocks.data[lcssa_exit].params.len;
            PirValueId pv = pir_fn_new_val(mod, fn, "lcssa", vty, lcssa_exit, PIR_INVALID_ID, pidx);
            PIR_VEC_PUSH(&fn->blocks.data[lcssa_exit].params, pv);
            lcssa_params[q] = pv;
        }
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            PirInstId tid = fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u];
            PirInst *t = &fn->insts.data[tid];
            uint32_t nt = pir_inst_target_count(t);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(t, ti);
                if (bt->target == lcssa_exit) {
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirValueId lv = live_outs[q];
                        licm_append_edge_arg(mod, bt, pir_op_val(lv, fn->values.data[lv].type));
                    }
                }
            }
        }
        for (uint32_t ob = 0u; ob < orig_nblks; ++ob) {
            if (ob < lp->num_blocks && lp->in_loop[ob]) continue;
            if (!cfg->reachable[ob] || !pir_dom_dominates(dom, lcssa_exit, ob)) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind != PIR_OPER_VAL) continue;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (ins->operands[oi].u.val == live_outs[q]) {
                            ins->operands[oi].u.val = lcssa_params[q];
                            break;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (bt->args[ai].u.val == live_outs[q]) {
                                bt->args[ai].u.val = lcssa_params[q];
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    /* 2. Snapshot preheader init args and loop block list (header first). */
    uint32_t init_argc = fn->insts.data[pre_tid].targets[0].arg_count;
    PirOperand init_args_stack[32];
    PirOperand *init_args = (init_argc <= 32u)
        ? init_args_stack
        : (PirOperand *)malloc((size_t)init_argc * sizeof(PirOperand));
    if (init_argc > 32u && !init_args) abort();
    if (init_argc > 0u && fn->insts.data[pre_tid].targets[0].args) {
        memcpy(init_args, fn->insts.data[pre_tid].targets[0].args,
               (size_t)init_argc * sizeof(PirOperand));
    }

    uint32_t h_line = fn->blocks.data[h].src_line;
    uint32_t h_loc  = fn->insts.data[pre_tid].loc_idx;
    PirType i8_ty   = pir_type_scalar(PIR_SCALAR_I8);

    PirBlockId orig_blks[BCE_MAX_BLOCKS];
    uint32_t   orig_lens[BCE_MAX_BLOCKS];
    uint32_t   n_lp_blks = 0u;
    orig_blks[n_lp_blks] = h;
    orig_lens[n_lp_blks] = fn->blocks.data[h].insts.len;
    n_lp_blks++;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        if (b == h) continue;
        orig_blks[n_lp_blks] = b;
        orig_lens[n_lp_blks] = fn->blocks.data[b].insts.len;
        n_lp_blks++;
    }

    uint32_t cur_nblks = fn->blocks.len;
    uint32_t cur_nvals = fn->values.len;

    /* 3. Create bce_guard, bce_fpre, bce_spre, and cloned fast loop blocks. */
    PirBlockId guard_blk = pir_fn_new_block(mod, fn, "bce_guard", h_line);
    PirBlockId fast_pre  = pir_fn_new_block(mod, fn, "bce_fpre",  h_line);
    PirBlockId slow_pre  = pir_fn_new_block(mod, fn, "bce_spre",  h_line);
    PirBlockId clone_blks[BCE_MAX_BLOCKS];
    for (uint32_t m = 0u; m < n_lp_blks; ++m) {
        clone_blks[m] = pir_fn_new_block(mod, fn, (m == 0u) ? "bce_fhdr" : "bce_fblk",
                                         fn->blocks.data[orig_blks[m]].src_line);
    }

    /* 4. Redirect preheader to bce_guard (0 args). */
    {
        PirInst *pterm = &fn->insts.data[pre_tid];
        pterm->targets[0].target    = guard_blk;
        pterm->targets[0].args      = NULL;
        pterm->targets[0].arg_count = 0u;
    }

    /* 5. Populate bce_guard: loop-range + non-wrap + bounds checks across [min_iv, max_iv]. */
    bool all_checks_after_exit = true;
    for (uint32_t ci = 0u; ci < best_n_checks; ++ci) {
        if (best_checks[ci].br_blk == best_exit_blk ||
            !pir_dom_dominates(dom, best_exit_blk, best_checks[ci].br_blk)) {
            all_checks_after_exit = false;
            break;
        }
    }

    int64_t min_s = (best_iv_bits == 32u) ? (int64_t)INT32_MIN : INT64_MIN;
    int64_t max_s = (best_iv_bits == 32u) ? (int64_t)INT32_MAX : INT64_MAX;
    PirOperand min_iv_op = iv_init_op;
    PirOperand max_iv_op = best_lim_op;
    PirValueId ok_v      = PIR_INVALID_ID;

    if (best_cmp_iv_next || all_checks_after_exit) {
        if (best_step > 0) {
            if (best_norm_cop == PIR_OP_CMP_LT_S || best_norm_cop == PIR_OP_CMP_NE) {
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_LT_S,
                                              best_iv_ty, i8_ty, iv_init_op, best_lim_op,
                                              "bce_ord", h_line, h_loc);
                min_iv_op = iv_init_op;
                PirValueId lim_m1 = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_SUB,
                                                           best_iv_ty, best_iv_ty,
                                                           best_lim_op,
                                                           licm_imm_i64(1, best_iv_ty),
                                                           "bce_max", h_line, h_loc);
                max_iv_op = pir_op_val(lim_m1, best_iv_ty);
            } else { /* PIR_OP_CMP_LE_S */
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_LE_S,
                                              best_iv_ty, i8_ty, iv_init_op, best_lim_op,
                                              "bce_ord", h_line, h_loc);
                PirValueId nw = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_LT_S,
                                                       best_iv_ty, i8_ty, best_lim_op,
                                                       licm_imm_i64(max_s, best_iv_ty),
                                                       "bce_nw", h_line, h_loc);
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                              pir_op_val(ok_v, i8_ty), pir_op_val(nw, i8_ty),
                                              "bce_ok0", h_line, h_loc);
                min_iv_op = iv_init_op;
                max_iv_op = best_lim_op;
            }
        } else {
            if (best_norm_cop == PIR_OP_CMP_GT_S || best_norm_cop == PIR_OP_CMP_NE) {
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GT_S,
                                              best_iv_ty, i8_ty, iv_init_op, best_lim_op,
                                              "bce_ord", h_line, h_loc);
                PirValueId lim_p1 = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_ADD,
                                                           best_iv_ty, best_iv_ty,
                                                           best_lim_op,
                                                           licm_imm_i64(1, best_iv_ty),
                                                           "bce_min", h_line, h_loc);
                min_iv_op = pir_op_val(lim_p1, best_iv_ty);
                max_iv_op = iv_init_op;
            } else { /* PIR_OP_CMP_GE_S */
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GE_S,
                                              best_iv_ty, i8_ty, iv_init_op, best_lim_op,
                                              "bce_ord", h_line, h_loc);
                PirValueId nw = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GT_S,
                                                       best_iv_ty, i8_ty, best_lim_op,
                                                       licm_imm_i64(min_s, best_iv_ty),
                                                       "bce_nw", h_line, h_loc);
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                              pir_op_val(ok_v, i8_ty), pir_op_val(nw, i8_ty),
                                              "bce_ok0", h_line, h_loc);
                min_iv_op = best_lim_op;
                max_iv_op = iv_init_op;
            }
        }
    } else {
        /* Bottom-tested check comparing iv directly before incrementing (e.g. for I in lo .. hi). */
        if (best_step > 0) {
            ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_LE_S,
                                          best_iv_ty, i8_ty, iv_init_op, best_lim_op,
                                          "bce_ord", h_line, h_loc);
            min_iv_op = iv_init_op;
            max_iv_op = best_lim_op;
        } else {
            ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_CMP_GE_S,
                                          best_iv_ty, i8_ty, iv_init_op, best_lim_op,
                                          "bce_ord", h_line, h_loc);
            min_iv_op = best_lim_op;
            max_iv_op = iv_init_op;
        }
    }

    for (uint32_t ci = 0u; ci < best_n_checks; ++ci) {
        if (best_checks[ci].has_lo) {
            bool dup_lo = false;
            for (uint32_t cj = 0u; cj < ci; ++cj) {
                if (best_checks[cj].has_lo &&
                    best_checks[cj].lo_strict == best_checks[ci].lo_strict &&
                    licm_bce_op_eq(fn, best_checks[cj].lo_op, best_checks[ci].lo_op,
                                   best_iv_bits)) {
                    dup_lo = true;
                    break;
                }
            }
            if (!dup_lo) {
                PirOpcode lop = best_checks[ci].lo_strict ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LE_S;
                PirValueId clo = licm_lcsr_emit_bin_app(mod, fn, guard_blk, lop,
                                                        best_iv_ty, i8_ty,
                                                        best_checks[ci].lo_op, min_iv_op,
                                                        "bce_lo", h_line, h_loc);
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                              pir_op_val(ok_v, i8_ty), pir_op_val(clo, i8_ty),
                                              "bce_okl", h_line, h_loc);
            }
        }
        if (best_checks[ci].has_hi) {
            bool dup_hi = false;
            for (uint32_t cj = 0u; cj < ci; ++cj) {
                if (best_checks[cj].has_hi &&
                    best_checks[cj].hi_strict == best_checks[ci].hi_strict &&
                    licm_bce_op_eq(fn, best_checks[cj].hi_op, best_checks[ci].hi_op,
                                   best_iv_bits)) {
                    dup_hi = true;
                    break;
                }
            }
            if (!dup_hi) {
                PirOpcode hop = best_checks[ci].hi_strict ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LE_S;
                PirValueId chi = licm_lcsr_emit_bin_app(mod, fn, guard_blk, hop,
                                                        best_iv_ty, i8_ty,
                                                        max_iv_op, best_checks[ci].hi_op,
                                                        "bce_hi", h_line, h_loc);
                ok_v = licm_lcsr_emit_bin_app(mod, fn, guard_blk, PIR_OP_AND, i8_ty, i8_ty,
                                              pir_op_val(ok_v, i8_ty), pir_op_val(chi, i8_ty),
                                              "bce_okh", h_line, h_loc);
            }
        }
    }

    /* Emit guard_blk branch -> fast_pre / slow_pre, and JMPs in fast_pre / slow_pre. */
    {
        PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), h_line, h_loc);
        br.operand_count = 1u;
        br.operands      = pir_alloc_ops(mod, 1u);
        br.operands[0]   = pir_op_val(ok_v, i8_ty);
        br.targets[0].target    = fast_pre;
        br.targets[0].args      = NULL;
        br.targets[0].arg_count = 0u;
        br.targets[1].target    = slow_pre;
        br.targets[1].args      = NULL;
        br.targets[1].arg_count = 0u;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_blk].insts, br);

        PirInst fj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), h_line, h_loc);
        fj.targets[0].target    = clone_blks[0];
        fj.targets[0].arg_count = init_argc;
        if (init_argc > 0u) {
            fj.targets[0].args = pir_alloc_ops(mod, init_argc);
            memcpy(fj.targets[0].args, init_args, (size_t)init_argc * sizeof(PirOperand));
        }
        pir_fn_append_inst(fn, &fn->blocks.data[fast_pre].insts, fj);

        PirInst sj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), h_line, h_loc);
        sj.targets[0].target    = h;
        sj.targets[0].arg_count = init_argc;
        if (init_argc > 0u) {
            sj.targets[0].args = pir_alloc_ops(mod, init_argc);
            memcpy(sj.targets[0].args, init_args, (size_t)init_argc * sizeof(PirOperand));
        }
        pir_fn_append_inst(fn, &fn->blocks.data[slow_pre].insts, sj);
    }

    /* 6. Clone loop blocks into clone_blks[], folding every matched check branch to JMP. */
    PirBlockId *blk_map = (PirBlockId *)malloc((cur_nblks > 0u ? cur_nblks : 1u) * sizeof(PirBlockId));
    PirValueId *val_map = (PirValueId *)malloc((cur_nvals > 0u ? cur_nvals : 1u) * sizeof(PirValueId));
    if (!blk_map || !val_map) abort();

    for (uint32_t bi = 0u; bi < cur_nblks; ++bi) blk_map[bi] = PIR_INVALID_ID;
    for (uint32_t m = 0u; m < n_lp_blks; ++m) blk_map[orig_blks[m]] = clone_blks[m];
    for (uint32_t vi = 0u; vi < cur_nvals; ++vi) val_map[vi] = PIR_INVALID_ID;

    for (uint32_t m = 0u; m < n_lp_blks; ++m) {
        PirBlockId ob = orig_blks[m];
        PirBlockId db = clone_blks[m];
        uint32_t np = fn->blocks.data[ob].params.len;
        for (uint32_t p = 0u; p < np; ++p) {
            PirValueId old_p = fn->blocks.data[ob].params.data[p];
            PirType pty = fn->values.data[old_p].type;
            PirValueId new_p = pir_fn_new_val(mod, fn, "bce_p", pty, db, PIR_INVALID_ID, p);
            PIR_VEC_PUSH(&fn->blocks.data[db].params, new_p);
            if (old_p < cur_nvals) val_map[old_p] = new_p;
        }
    }

    for (uint32_t m = 0u; m < n_lp_blks; ++m) {
        PirBlockId ob = orig_blks[m];
        PirBlockId db = clone_blks[m];
        uint32_t limit = is_chk_blk[ob] ? (orig_lens[m] - 1u) : orig_lens[m];
        for (uint32_t j = 0u; j < limit; ++j) {
            PirInstId oiid = fn->blocks.data[ob].insts.data[j];
            const PirInst *orig = &fn->insts.data[oiid];
            uint32_t rc = pir_inst_result_count(orig);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId old_rv = pir_inst_result(orig, r);
                if (old_rv != PIR_INVALID_ID && old_rv < cur_nvals) {
                    PirType rty = fn->values.data[old_rv].type;
                    PirValueId nrv = pir_fn_new_val(mod, fn, "bce", rty, db, PIR_INVALID_ID, r);
                    val_map[old_rv] = nrv;
                }
            }
        }
    }

    for (uint32_t m = 0u; m < n_lp_blks; ++m) {
        PirBlockId ob = orig_blks[m];
        PirBlockId db = clone_blks[m];
        uint32_t limit = is_chk_blk[ob] ? (orig_lens[m] - 1u) : orig_lens[m];
        for (uint32_t j = 0u; j < limit; ++j) {
            PirInstId oiid = fn->blocks.data[ob].insts.data[j];
            PirInst orig = fn->insts.data[oiid];
            PirInst ni = pir_clone_inst_remapped(mod, fn, db, &orig,
                                                 val_map, cur_nvals,
                                                 blk_map, cur_nblks, NULL);
            pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ni);
        }
        if (is_chk_blk[ob]) {
            uint32_t cside = 0u;
            for (uint32_t ci = 0u; ci < best_n_checks; ++ci) {
                if (best_checks[ci].br_blk == ob) {
                    cside = best_checks[ci].cont_side;
                    break;
                }
            }
            PirInstId otid = fn->blocks.data[ob].insts.data[orig_lens[m] - 1u];
            PirInst oterm = fn->insts.data[otid];
            PirBranchTarget orig_bt = oterm.targets[cside];
            PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                        oterm.src_line, oterm.loc_idx);
            jmp.targets[0].target = (orig_bt.target < cur_nblks &&
                                     blk_map[orig_bt.target] != PIR_INVALID_ID)
                                  ? blk_map[orig_bt.target] : orig_bt.target;
            jmp.targets[0].arg_count = orig_bt.arg_count;
            if (orig_bt.arg_count > 0u && orig_bt.args) {
                jmp.targets[0].args = pir_alloc_ops(mod, orig_bt.arg_count);
                for (uint32_t ai = 0u; ai < orig_bt.arg_count; ++ai) {
                    PirOperand op = orig_bt.args[ai];
                    if (op.kind == PIR_OPER_VAL && op.u.val < cur_nvals &&
                        val_map[op.u.val] != PIR_INVALID_ID) {
                        op.u.val = val_map[op.u.val];
                    }
                    jmp.targets[0].args[ai] = op;
                }
            }
            pir_fn_append_inst(fn, &fn->blocks.data[db].insts, jmp);
        }
    }

    free(val_map);
    free(blk_map);
    if (init_args != init_args_stack) free(init_args);
    free(is_chk_blk);

    pir_fn_sanitize_dbg_refs(fn);
    *rebuilt_needed = true;
    return true;
}

bool pir_opt_licm_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                     bool allow_load_sr) {
    if (fn->blocks.len == 0u) return false;
    bool overall_changed = false;

    if (target && target->ptr_bytes == 8u && target->caps.max_int_bits >= 64u) {
        if (licm_widen_i32_ivs(mod, fn, target)) {
            overall_changed = true;
        }
    }

    for (uint32_t round = 0u; round < 64u; ++round) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }

        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        uint32_t nl = li.loops.len;
        if (nl == 0u) {
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
            pir_cfg_destroy(&cfg);
            break;
        }

        bool rebuilt_needed = false;
        bool hoisted_any    = false;

        uint32_t *order = licm_sort_loops_innermost(&li);

        LicmNonEsc non_esc;
        non_esc.fn          = fn;
        non_esc.root_alloca = NULL;
        non_esc.non_esc     = pir_fn_find_nonescaping_allocas(mod, fn, true,
                                                              licm_nocapture_call_filter,
                                                              NULL, &non_esc.root_alloca);
        non_esc.cap         = fn->insts.len;
        non_esc.val_cap     = fn->values.len;

        uint32_t pa_fold_cap = 0u;
        uint8_t *pa_all_fold = licm_build_pa_all_fold(fn, target, &pa_fold_cap);
        LicmLoopStoreList loop_stores;
        memset(&loop_stores, 0, sizeof(loop_stores));

        for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
            PirLoop *lp = &li.loops.data[order[oi]];
            /* Sort loop blocks in RPO order once instead of scanning 0..cfg.rpo_len each iter. */
            for (uint32_t bi = 1u; bi < lp->blocks.len; ++bi) {
                PirBlockId key = lp->blocks.data[bi];
                uint32_t kr = cfg.rpo_num[key];
                uint32_t k = bi;
                while (k > 0u && cfg.rpo_num[lp->blocks.data[k - 1u]] > kr) {
                    lp->blocks.data[k] = lp->blocks.data[k - 1u];
                    k--;
                }
                lp->blocks.data[k] = key;
            }

            uint32_t leff    = loop_scan_effects(mod, fn, target, &cfg, lp);
            bool has_barrier = (leff & PIR_EFF_MEM_BARRIER) != 0u;
            bool has_call    = (leff & PIR_EFF_REAL_CALL) != 0u;
            uint32_t addr_hoist_lim = target->caps.addr_hoist_limit;
            uint32_t gp_budget = pir_target_licm_gp_budget(target);
            uint32_t cold_gp_thresh  = (gp_budget >= 3u) ? ((gp_budget * 2u) / 3u) : gp_budget;
            uint32_t cold_cmp_thresh = (gp_budget >= 2u) ? (gp_budget / 2u) : 1u;
            uint32_t gp_pres = licm_count_loop_gp_pressure(fn, lp);
            uint32_t fp_load_cap = (target->caps.alloc_fpr > 0u)
                                   ? (uint32_t)(target->caps.alloc_fpr / 2u) : 0u;
            uint32_t fp_pres = (fp_load_cap > 0u)
                               ? licm_count_loop_pressure(fn, lp, true) : 0u;
            loop_stores.len   = 0u;
            loop_stores.built = false;

            bool loop_changed = true;
            uint32_t split_count = 0u;
            uint32_t spec_hoist_cnt = 0u;
            while (loop_changed) {
                loop_changed = false;
                /* Prioritize always-executed (latch-dominating) blocks before cold blocks so
                 * hot loop invariants claim callee-saved registers first. */
                for (int hot_phase = 0; hot_phase < 2 && !rebuilt_needed; ++hot_phase) {
                for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                    PirBlockId b = lp->blocks.data[bi];
                    bool b_dom_latches = licm_block_dominates_latches(&cfg, &dom, lp, b);
                    if ((hot_phase == 0) != b_dom_latches) continue;
                    bool b_is_cold_arm = (!b_dom_latches) &&
                                         licm_block_is_cold_arm(mod, fn, &cfg, lp, b);

                    uint32_t j = 0u;
                    while (j + 1u < fn->blocks.data[b].insts.len) {
                        PirInstId iid = fn->blocks.data[b].insts.data[j];
                        const PirInst *ins = &fn->insts.data[iid];
                        bool can_hoist = false;
                        bool hoisted_fp_load = false;
                        bool hoisted_gp_inc  = false;

                        if (licm_is_pure_hoistable(mod, fn, ins) &&
                            licm_all_ops_hoist_inv(mod, fn, lp, ins)) {
                            /* 128-bit vector regs are caller-saved on AAPCS64 and SysV x64, and
                             * trivial constants / symbol addresses / constant-offset ptr_add are
                             * cheaper to fold or rematerialize than to hold in callee-saved regs
                             * or spill slots across a call. On Thumb-2, hoisting PIR_OP_ADDR into
                             * a free callee-saved reg saves movw+movt every iter (e.g. crc32).
                             * Also avoid hoisting PIR_OP_CONST or cheap GP comparisons/ALU from
                             * cold (non-latch-dominating) blocks when GP pressure approaches the
                             * target LICM budget (e.g. inflate_fast window-wrap guards), while
                             * allowing up to 6 speculative pure ops from non-cold conditional
                             * arms when headroom below gp_budget remains. */
                            bool is_const_ptr_add = (ins->op == PIR_OP_PTR_ADD &&
                                                     ins->operand_count == 2u &&
                                                     ins->operands[1].kind == PIR_OPER_IMM_INT);
                            bool skip_spec_call = false;
                            if (!b_dom_latches &&
                                (pir_inst_effects(mod, fn, ins) & PIR_EFF_REAL_CALL) != 0u) {
                                /* Allow multi-level hoisting of pure math / readnone calls out
                                 * of child-loop preheaders (e.g. rotated inner loops guarded by
                                 * a zero-trip check) while keeping speculative hoisting from
                                 * arbitrary non-child conditional branches disabled. */
                                if (!licm_block_hosts_child_loop_entry(mod, fn, &dom, &li,
                                                                       order[oi], b)) {
                                    skip_spec_call = true;
                                }
                            }
                            bool skip_addr = (ins->op == PIR_OP_ADDR &&
                                              !(addr_hoist_lim > 0u && gp_pres < addr_hoist_lim));
                            bool skip_cold_const = (ins->op == PIR_OP_CONST &&
                                                    (!b_dom_latches ||
                                                     licm_const_only_used_in_cold(fn, &cfg, &dom, lp,
                                                                                  ins->results[0]) ||
                                                     (pir_type_is_int(ins->ty) &&
                                                      licm_block_behind_mid_loop_exit(mod, fn, &cfg,
                                                                                      &dom, lp, b))));
                            bool skip_cold_gp = false;
                            if (!b_dom_latches && !skip_cold_const && licm_is_cheap_cold_gp_op(ins)) {
                                bool is_ic = (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U);
                                uint32_t thresh = is_ic ? cold_cmp_thresh : cold_gp_thresh;
                                if (gp_pres >= thresh &&
                                    licm_hoist_increases_gp_pressure(fn, lp, iid, ins)) {
                                    if (b_is_cold_arm || pir_target_is_tight_regs(target) ||
                                        (target != NULL && target->caps.alloc_gpr > 0u &&
                                         target->caps.alloc_gpr < 16u) ||
                                        spec_hoist_cnt >= 6u || gp_pres + 1u >= gp_budget) {
                                        skip_cold_gp = true;
                                    }
                                }
                            }
                            if (!skip_spec_call && !skip_cold_const && !skip_cold_gp &&
                                !(has_call && (ins->ty.kind == PIR_TYPE_VECTOR ||
                                               ins->op == PIR_OP_CONST ||
                                               skip_addr ||
                                               is_const_ptr_add))) {
                                bool skip_free_disp_pa = false;
                                if (is_const_ptr_add) {
                                    PirValueId rv = ins->results[0];
                                    if (pa_all_fold && rv < pa_fold_cap && pa_all_fold[rv] != 2u) {
                                        skip_free_disp_pa = (pa_all_fold[rv] != 0u);
                                    } else {
                                        skip_free_disp_pa = licm_is_free_disp_ptr_add(fn, target, ins);
                                    }
                                }
                                bool skip_free_neg = licm_is_free_neg_for_add(fn, b, ins);
                                if (!skip_free_disp_pa && !skip_free_neg) {
                                    can_hoist = true;
                                    if (!pir_type_is_float(ins->ty) &&
                                        ins->ty.kind != PIR_TYPE_VECTOR &&
                                        licm_hoist_increases_gp_pressure(fn, lp, iid, ins)) {
                                        hoisted_gp_inc = true;
                                    }
                                }
                            }
                        } else if (load_is_safe_to_hoist(mod, fn, target, &cfg, &dom, lp, b, j, ins,
                                                          has_barrier, &non_esc, &loop_stores)) {
                            bool is_fp_load = pir_type_is_float(ins->ty) ||
                                              ins->ty.kind == PIR_TYPE_VECTOR;
                            if (!(has_call && ins->ty.kind == PIR_TYPE_VECTOR) &&
                                (!is_fp_load || fp_load_cap == 0u || fp_pres < fp_load_cap)) {
                                can_hoist = true;
                                hoisted_fp_load = is_fp_load;
                                if (!is_fp_load &&
                                    licm_hoist_increases_gp_pressure(fn, lp, iid, ins)) {
                                    hoisted_gp_inc = true;
                                }
                            }
                        }

                        if (can_hoist) {
                            uint32_t prev_nblks = fn->blocks.len;
                            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, &cfg, lp);
                            if (pre == PIR_INVALID_ID) {
                                j++;
                                continue;
                            }
                            /* Materialize any un-hoisted loop-internal CONST / non-TLS ADDR /
                             * const ptr_add operands into `pre` before hoisting `iid` so the
                             * hoisted instruction has SSA-valid dominance while remaining in-loop
                             * uses keep their local rematerializable definition. */
                            uint32_t op_cnt = fn->insts.data[iid].operand_count;
                            PirOperand mat_orig[8];
                            PirOperand mat_repl[8];
                            uint32_t n_mat = 0u;
                            for (uint32_t k = 0u; k < op_cnt; ++k) {
                                PirOperand op = fn->insts.data[iid].operands[k];
                                if (!op_is_invariant(fn, lp, op)) {
                                    PirOperand mat;
                                    bool reused = false;
                                    for (uint32_t m = 0u; m < n_mat; ++m) {
                                        if (pir_operand_eq_exact(mat_orig[m], op)) {
                                            mat = mat_repl[m];
                                            reused = true;
                                            break;
                                        }
                                    }
                                    if (!reused) {
                                        mat = licm_materialize_in_preheader(mod, fn, lp, pre, op, 0u,
                                                                            pa_all_fold, pa_fold_cap);
                                        if (n_mat < 8u) {
                                            mat_orig[n_mat] = op;
                                            mat_repl[n_mat] = mat;
                                            n_mat++;
                                        }
                                    }
                                    fn->insts.data[iid].operands[k] = mat;
                                }
                            }
                            hoist_inst(fn, b, j, pre);
                            if (hoisted_fp_load) fp_pres++;
                            if (hoisted_gp_inc) {
                                gp_pres++;
                                if (!b_dom_latches) spec_hoist_cnt++;
                            }
                            hoisted_any  = true;
                            loop_changed = true;
                            if (fn->blocks.len != prev_nblks) {
                                /* A new preheader block was inserted; rebuild CFG/dom/loops. */
                                rebuilt_needed = true;
                                break;
                            }
                            continue;
                        }

                        if (licm_try_split_inv_base(mod, fn, target, &cfg, lp, b, &j, &split_count,
                                                    &non_esc, &rebuilt_needed)) {
                            PirValueId mut_rv = fn->insts.data[iid].results[0];
                            if (pa_all_fold && mut_rv < pa_fold_cap) {
                                pa_all_fold[mut_rv] = 2u;
                            }
                            loop_stores.len   = 0u;
                            loop_stores.built = false;
                            hoisted_any  = true;
                            loop_changed = true;
                            if (rebuilt_needed) break;
                            j++;
                            continue;
                        }
                        if (licm_try_hoist_fast_fdiv_recip(mod, fn, target, &cfg, lp, b, j,
                                                           b_dom_latches, &rebuilt_needed)) {
                            hoisted_any  = true;
                            loop_changed = true;
                            if (rebuilt_needed) break;
                            j++;
                            continue;
                        }
                        j++;
                    }
                    if (rebuilt_needed) break;
                }
                }
                if (rebuilt_needed) break;
            }
        }

        /* After hoisting and invariant-base splitting stabilize, run invariant memory promotion,
         * bounded subword IV widening, affine IV pointer SR, pointer IV offset shift, and
         * inner-loop preheader code sinking. */
        if (!rebuilt_needed && !hoisted_any) {
            for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
                uint32_t lidx = order[oi];
                uint32_t leff = loop_scan_effects(mod, fn, target, &cfg, &li.loops.data[lidx]);
                bool has_barrier = (leff & PIR_EFF_MEM_BARRIER) != 0u;
                bool has_call    = (leff & PIR_EFF_REAL_CALL) != 0u;
                if (licm_try_hoist_dual_bound_exit(mod, fn, &cfg, &dom,
                                                   &li.loops.data[lidx], &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_try_iv_bce_unswitch(mod, fn, &cfg, &dom, &li, lidx, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_try_promote_inv_mem(mod, fn, target, &cfg, &dom, &li, lidx,
                                             has_barrier, has_call, &non_esc, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_try_promote_ssa_inv_mem(mod, fn, target, &cfg, &dom, &li, lidx,
                                                 has_barrier, has_call, &non_esc, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_try_loop_carried_sr(mod, fn, target, &cfg, &dom, &li, lidx,
                                             has_barrier, has_call, &non_esc, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_try_loop_carried_sr_versioned(mod, fn, target, &cfg, &dom, &li, lidx,
                                                       has_barrier, has_call, &non_esc, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (allow_load_sr &&
                    licm_try_loop_carried_load_sr(mod, fn, target, &cfg, &dom, &li, lidx,
                                                  has_barrier, has_call, &non_esc, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_try_iv_sr(mod, fn, target, &cfg, &li, lidx, has_call, false, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (!rebuilt_needed &&
                    licm_try_sink_past_inner_loop(mod, fn, target, &cfg, &dom,
                                                  &li.loops.data[lidx], &non_esc)) {
                    hoisted_any = true;
                }
            }
        }

        PIR_VEC_FREE(&loop_stores);
        free(pa_all_fold);
        free(non_esc.root_alloca);
        free(non_esc.non_esc);
        free(order);
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (rebuilt_needed || hoisted_any) overall_changed = true;
        if (!rebuilt_needed && !hoisted_any) break;
    }
    return overall_changed;
}

bool pir_opt_licm(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    return pir_opt_licm_ex(mod, fn, target, false);
}

/* Localize entry/outer-block PIR_OP_ADDR definitions into call-free innermost loop preheaders
 * when the function contains calls elsewhere. This shrinks symbol-address live ranges so they
 * no longer cross unrelated calls and can occupy free caller-saved GPRs instead of spilling or
 * rematerializing inside hot inner loops (e.g. BiCGSTAB AXPY in bwaves, stencils in imagick). */
static bool licm_localize_loop_addrs(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                     const PirCfg *cfg, const PirLoopInfo *li) {
    if (!target || target->caps.alloc_gpr < 10u || fn->blocks.len < 2u || li->loops.len == 0u) {
        return false;
    }

    bool fn_has_call = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !fn_has_call; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_REAL_CALL) != 0u) {
                fn_has_call = true;
                break;
            }
        }
    }
    if (!fn_has_call) return false;
    bool any_localized = false;

    uint32_t nl = li->loops.len;
    uint32_t max_loc = (uint32_t)(target->caps.alloc_gpr - 6u);
    if (max_loc > 16u) max_loc = 16u;

    for (uint32_t lidx = 0u; lidx < nl; ++lidx) {
        const PirLoop *lp = &li->loops.data[lidx];
        /* Innermost loops only (no nested loop header strictly inside lp). */
        if (!pir_loop_is_innermost(li, lidx)) continue;

        uint32_t leff = loop_scan_effects(mod, fn, target, cfg, lp);
        if ((leff & PIR_EFF_REAL_CALL) != 0u) continue;

        /* Require an existing unique non-loop preheader jumping unconditionally to header
         * (never perturb CFG structure late in the pipeline). */
        PirBlockId pre = PIR_INVALID_ID;
        uint32_t n_ext_preds = 0u;
        PirBlockId hdr = lp->header;
        for (uint32_t p = 0u; p < cfg->preds[hdr].len; ++p) {
            PirBlockId pb = cfg->preds[hdr].data[p];
            if (pb < lp->num_blocks && lp->in_loop[pb]) continue;
            pre = pb;
            n_ext_preds++;
        }
        if (n_ext_preds != 1u || pre == PIR_INVALID_ID || fn->blocks.data[pre].insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u]];
        if (pterm->op != PIR_OP_JMP || pterm->targets[0].target != hdr) continue;

        /* Collect unique external non-TLS PIR_OP_ADDR values used inside lp. */
        PirValueId ext_addrs[16];
        uint32_t n_ext = 0u;
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_DBG_VALUE || ins->op == PIR_OP_DBG_DECLARE) continue;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId v = ins->operands[k].u.val;
                    if (v >= fn->values.len) continue;
                    PirBlockId db = fn->values.data[v].def_block;
                    if (db == pre || (db < lp->num_blocks && lp->in_loop[db])) continue;
                    PirInstId did = fn->values.data[v].def_inst;
                    if (did == PIR_INVALID_ID || did >= fn->insts.len) continue;
                    const PirInst *dins = &fn->insts.data[did];
                    if (dins->op != PIR_OP_ADDR || dins->operand_count != 1u ||
                        pir_op_is_tls_sym(mod, &dins->operands[0])) {
                        continue;
                    }
                    bool dup = false;
                    for (uint32_t e = 0u; e < n_ext; ++e) {
                        if (ext_addrs[e] == v) { dup = true; break; }
                    }
                    if (!dup && n_ext < max_loc) {
                        ext_addrs[n_ext++] = v;
                    }
                }
            }
        }
        if (n_ext == 0u) continue;

        PirValueId new_addrs[16];
        for (uint32_t e = 0u; e < n_ext; ++e) {
            PirValueId old_v = ext_addrs[e];
            PirInst orig = fn->insts.data[fn->values.data[old_v].def_inst];
            PirType vty  = fn->values.data[old_v].type;
            PirValueId nv = pir_fn_new_val(mod, fn, "laddr", vty, pre, PIR_INVALID_ID, 0u);
            PirInst ci = pir_make_inst(PIR_OP_ADDR, orig.ty, orig.src_line, orig.loc_idx);
            ci.operand_count = 1u;
            ci.operands = pir_alloc_ops(mod, 1u);
            ci.operands[0] = orig.operands[0];
            ci.results[0] = nv;
            pir_block_insert_inst_at(fn, pre, fn->blocks.data[pre].insts.len - 1u, ci);
            new_addrs[e] = nv;
            any_localized = true;
        }

        /* Rewrite uses of ext_addrs[e] -> new_addrs[e] inside lp and pre's jmp args. */
        {
            PirInst *pj = &fn->insts.data[fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u]];
            for (uint32_t a = 0u; a < pj->targets[0].arg_count; ++a) {
                if (pj->targets[0].args[a].kind != PIR_OPER_VAL) continue;
                for (uint32_t e = 0u; e < n_ext; ++e) {
                    if (pj->targets[0].args[a].u.val == ext_addrs[e]) {
                        pj->targets[0].args[a].u.val = new_addrs[e];
                        break;
                    }
                }
            }
        }
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    for (uint32_t e = 0u; e < n_ext; ++e) {
                        if (ins->operands[k].u.val == ext_addrs[e]) {
                            ins->operands[k].u.val = new_addrs[e];
                            break;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ins, ti);
                    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                        if (bt->args[a].kind != PIR_OPER_VAL) continue;
                        for (uint32_t e = 0u; e < n_ext; ++e) {
                            if (bt->args[a].u.val == ext_addrs[e]) {
                                bt->args[a].u.val = new_addrs[e];
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    return any_localized;
}

/* Late affine pointer IV strength reduction (including i32 [unsafe_s] loop IVs on 64-bit
 * targets, 32-bit post-unroll IV-SR, pointer-end LFTR, and multi-step countdown IVs),
 * plus preheader symbol-address localization for call-free inner loops.
 * Runs after DSE, loop_vec, loop_unroll, and slp_vec so alias/stride disambiguation on
 * `ptr_add(base, mul(sext(iv), stride))` remains fully visible to all earlier passes. */
bool pir_opt_iv_sr_late(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!target || fn->blocks.len == 0u) return false;
    bool overall_changed = false;
    bool localized = false;

    for (uint32_t iter = 0u; iter < 64u; ++iter) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            return overall_changed;
        }
        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        uint32_t nl = li.loops.len;
        if (nl == 0u) {
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
            pir_cfg_destroy(&cfg);
            return overall_changed;
        }

        uint32_t *order = licm_sort_loops_innermost(&li);

        bool changed = false;
        bool rebuilt_needed = false;
        for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
            uint32_t lidx = order[oi];
            uint32_t leff = loop_scan_effects(mod, fn, target, &cfg, &li.loops.data[lidx]);
            bool has_call = (leff & PIR_EFF_REAL_CALL) != 0u;
            if (licm_try_iv_sr(mod, fn, target, &cfg, &li, lidx, has_call, true, &rebuilt_needed)) {
                changed = true;
                break;
            }
        }

        free(order);
        if (!changed && !rebuilt_needed) {
            if (licm_localize_loop_addrs(mod, fn, target, &cfg, &li)) {
                overall_changed = true;
            }
            localized = true;
        }
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (changed || rebuilt_needed) overall_changed = true;
        if (!changed && !rebuilt_needed) break;
    }

    if (!localized && target->caps.alloc_gpr >= 10u && fn->blocks.len >= 2u) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (pir_cfg_has_backedge(&cfg)) {
            PirDom dom;
            PirLoopInfo li;
            pir_dom_build(&dom, &cfg);
            pir_loops_build(&li, &cfg, &dom);
            if (li.loops.len > 0u && licm_localize_loop_addrs(mod, fn, target, &cfg, &li)) {
                overall_changed = true;
            }
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
        }
        pir_cfg_destroy(&cfg);
    }
    return overall_changed;
}

/* =========================================================================
 * Bounded Loop Unswitching (BR & small SWITCH)
 *
 * Hoists a loop-invariant branch or small switch out of an innermost loop
 * into its preheader, cloning only the blocks reachable under each outcome
 * and specializing the unswitched terminator to an unconditional JMP in
 * every clone. Preserves strict SSA dominance via LCSSA exit params when
 * needed and sanitizes debug value bindings.
 * ========================================================================= */

static bool unsw_inst_forbidden(const PirModule *mod, const PirInst *ins) {
    if (ins->unwind_lpad_id != 0u) return true;
    if (pir_call_is_returns_twice(mod, ins)) return true;
    if (ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_ALLOCA_PTR ||
        ins->op == PIR_OP_ALLOCA_DYN ||
        ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
        ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
        ins->op == PIR_OP_RESUME ||
        ins->op == PIR_OP_VA_START || ins->op == PIR_OP_VA_ARG ||
        ins->op == PIR_OP_VA_ARG_BUF || ins->op == PIR_OP_VA_COPY ||
        ins->op == PIR_OP_VA_END ||
        ins->op == PIR_OP_DBG_DECLARE) {
        return true;
    }
    return false;
}

static bool unsw_val_outside_dom(const PirFunction *fn, const PirDom *dom,
                                 const PirLoop *lp, PirValueId v) {
    if (v >= fn->values.len) return false;
    PirBlockId db = fn->values.data[v].def_block;
    if (db == PIR_INVALID_ID) return true; /* Function parameter */
    if (db < lp->num_blocks && lp->in_loop[db]) return false;
    return db < dom->num_blocks && pir_dom_dominates(dom, db, lp->header);
}

enum {
    UNSW_MAX_HOIST   = 6u,
    UNSW_MAX_ARM_CAP = 32u
};

static bool unsw_collect_inv_dag(const PirModule *mod, const PirFunction *fn,
                                 const PirDom *dom, const PirLoop *lp,
                                 PirOperand cop, uint32_t depth,
                                 PirBlockId *hblks, PirInstId *hiids, uint32_t *nhoist) {
    if (cop.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &cop)) return false;
    if (cop.kind != PIR_OPER_VAL) return true;
    if (cop.u.val >= fn->values.len) return false;
    PirValueId cv = cop.u.val;
    if (unsw_val_outside_dom(fn, dom, lp, cv)) return true;
    if (depth >= 4u) return false;

    PirBlockId db = fn->values.data[cv].def_block;
    PirInstId did = fn->values.data[cv].def_inst;
    if (db == PIR_INVALID_ID || db >= lp->num_blocks || !lp->in_loop[db] ||
        did == PIR_INVALID_ID || did >= fn->insts.len) {
        return false;
    }
    for (uint32_t i = 0u; i < *nhoist; ++i) {
        if (hiids[i] == did) return true;
    }
    const PirInst *dins = &fn->insts.data[did];
    if (pir_inst_result_count(dins) != 1u || dins->results[0] != cv) return false;
    if (!licm_is_pure_hoistable(mod, fn, dins)) return false;
    if ((pir_inst_effects(mod, fn, dins) & PIR_EFF_REAL_CALL) != 0u) return false;

    for (uint32_t k = 0u; k < dins->operand_count; ++k) {
        if (!unsw_collect_inv_dag(mod, fn, dom, lp, dins->operands[k],
                                  depth + 1u, hblks, hiids, nhoist)) {
            return false;
        }
    }
    if (*nhoist >= UNSW_MAX_HOIST) return false;
    hblks[*nhoist] = db;
    hiids[*nhoist] = did;
    (*nhoist)++;
    return true;
}

static bool unsw_cond_is_invariant(const PirModule *mod, const PirFunction *fn,
                                   const PirDom *dom, const PirLoop *lp,
                                   PirOperand cop, bool allow_dag,
                                   PirBlockId *hblks_out, PirInstId *hiids_out,
                                   uint32_t *nhoist_out) {
    *nhoist_out = 0u;
    if (cop.kind != PIR_OPER_VAL || cop.u.val >= fn->values.len) return false;
    PirValueId cv = cop.u.val;
    if (unsw_val_outside_dom(fn, dom, lp, cv)) {
        return true;
    }
    if (allow_dag) {
        return unsw_collect_inv_dag(mod, fn, dom, lp, cop, 0u, hblks_out, hiids_out, nhoist_out);
    }
    /* -O2 conservative mode: single pure hoistable instruction inside lp. */
    PirBlockId db = fn->values.data[cv].def_block;
    PirInstId did = fn->values.data[cv].def_inst;
    if (db == PIR_INVALID_ID || db >= lp->num_blocks || !lp->in_loop[db] ||
        did == PIR_INVALID_ID || did >= fn->insts.len) {
        return false;
    }
    const PirInst *dins = &fn->insts.data[did];
    if (pir_inst_result_count(dins) != 1u || dins->results[0] != cv) return false;
    if ((pir_inst_effects(mod, fn, dins) & PIR_EFF_PURE_HOISTABLE) == 0u) return false;
    for (uint32_t k = 0u; k < dins->operand_count; ++k) {
        PirOperand op = dins->operands[k];
        if (op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &op)) return false;
        if (op.kind == PIR_OPER_VAL && !unsw_val_outside_dom(fn, dom, lp, op.u.val)) {
            return false;
        }
    }
    hblks_out[0] = db;
    hiids_out[0] = did;
    *nhoist_out  = 1u;
    return true;
}

static uint32_t unsw_collect_arm_blocks(const PirFunction *fn, const PirLoop *lp,
                                        PirBlockId cond_blk, PirBlockId chosen_target,
                                        PirBlockId *out_blks, uint32_t max_blks,
                                        uint32_t *out_insts) {
    bool in_set[UNSW_MAX_ARM_CAP];
    memset(in_set, 0, sizeof(in_set));
    uint32_t nlb = lp->blocks.len;
    if (nlb == 0u || nlb > UNSW_MAX_ARM_CAP || nlb > max_blks) return 0u;

    PirBlockId hdr = lp->header;
    uint32_t hdr_idx = UINT32_MAX;
    for (uint32_t i = 0u; i < nlb; ++i) {
        if (lp->blocks.data[i] == hdr) { hdr_idx = i; break; }
    }
    if (hdr_idx == UINT32_MAX) return 0u;

    uint32_t qh = 0u, qt = 0u;
    in_set[hdr_idx] = true;
    out_blks[qt++]  = hdr;
    uint32_t inst_cnt = 0u;

    while (qh < qt) {
        PirBlockId u = out_blks[qh++];
        const PirBlock *ublk = &fn->blocks.data[u];
        inst_cnt += pir_block_non_dbg_count(fn, ublk);
        if (ublk->insts.len == 0u) continue;
        if (u == cond_blk) {
            if (chosen_target < lp->num_blocks && lp->in_loop[chosen_target]) {
                for (uint32_t i = 0u; i < nlb; ++i) {
                    if (lp->blocks.data[i] == chosen_target && !in_set[i]) {
                        in_set[i] = true;
                        out_blks[qt++] = chosen_target;
                        break;
                    }
                }
            }
        } else {
            const PirInst *ut = &fn->insts.data[ublk->insts.data[ublk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(ut);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId s = pir_inst_target_const(ut, ti)->target;
                if (s < lp->num_blocks && lp->in_loop[s]) {
                    for (uint32_t i = 0u; i < nlb; ++i) {
                        if (lp->blocks.data[i] == s && !in_set[i]) {
                            in_set[i] = true;
                            out_blks[qt++] = s;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (out_insts) *out_insts = inst_cnt;
    return qt;
}

static PirBranchTarget unsw_copy_init_target(PirModule *mod, PirBlockId dst_hdr,
                                             const PirOperand *init_args, uint32_t init_argc) {
    PirBranchTarget bt;
    bt.target    = dst_hdr;
    bt.arg_count = init_argc;
    if (init_argc > 0u && init_args) {
        bt.args = pir_alloc_ops(mod, init_argc);
        memcpy(bt.args, init_args, (size_t)init_argc * sizeof(PirOperand));
    } else {
        bt.args = NULL;
    }
    return bt;
}

static bool unsw_try_one_loop(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                              const PirCfg *cfg, const PirDom *dom, PirLoopInfo *li,
                              uint32_t lidx, bool o3, uint32_t *o3_added_io) {
    enum {
        UNSW_MAX_BR_BLOCKS_O2   = 12u,
        UNSW_MAX_SW_BLOCKS_O2   = 12u,
        UNSW_MAX_BLOCKS_O3      = 24u,
        UNSW_MAX_ARM_BLKS_O3    = 18u,
        UNSW_MAX_SW_CASES       = 6u,
        UNSW_MAX_ARMS           = 7u,
        UNSW_MAX_LIVE_OUTS      = 16u,
        UNSW_MAX_SW_TOTAL_O2    = 260u,
        UNSW_MAX_SW_TOTAL_O3    = 360u,
        UNSW_MAX_O3_ADDED       = 320u,
        UNSW_MAX_O3_ADDED_TIGHT = 96u,
        UNSW_MAX_FN_INSTS       = 8192u
    };

    PirLoop *lp = &li->loops.data[lidx];
    uint32_t orig_nblks = fn->blocks.len;
    PirBlockId hdr = lp->header;
    if (hdr == 0u || hdr >= orig_nblks || !cfg->reachable[hdr]) return false;

    bool tight_gpr = (target != NULL &&
                      ((target->caps.alloc_gpr > 0u && target->caps.alloc_gpr <= 8u) ||
                       target->ptr_bytes < 4u));
    bool has_simd  = (target != NULL && target->caps.max_simd_bits >= 128u);
    bool o3_wide   = (o3 && !tight_gpr);
    uint32_t max_lp_blocks  = o3_wide ? UNSW_MAX_BLOCKS_O3 : UNSW_MAX_BR_BLOCKS_O2;
    uint32_t max_arm_blocks = o3_wide ? UNSW_MAX_ARM_BLKS_O3 : UNSW_MAX_BR_BLOCKS_O2;
    uint32_t max_br_insts   = tight_gpr ? 45u
                            : (o3_wide ? 260u : (has_simd ? 180u : 80u));
    uint32_t max_sw_insts   = tight_gpr ? 45u : (o3_wide ? 160u : 80u);
    uint32_t max_sw_total   = o3_wide ? UNSW_MAX_SW_TOTAL_O3 : UNSW_MAX_SW_TOTAL_O2;
    uint32_t max_o3_added   = tight_gpr ? UNSW_MAX_O3_ADDED_TIGHT : UNSW_MAX_O3_ADDED;
    bool allow_switch       = (target != NULL && target->ptr_bytes >= 4u && target->caps.has_switch);

    if (lp->blocks.len == 0u || lp->blocks.len > max_lp_blocks) return false;

    /* Innermost loops only (no nested loop header strictly inside lp). */
    if (!pir_loop_is_innermost(li, lidx)) return false;

    /* Require single-entry natural loop and at least one reachable outside predecessor. */
    bool has_out_pred = false;
    for (uint32_t pi = 0u; pi < cfg->preds[hdr].len; ++pi) {
        PirBlockId pb = cfg->preds[hdr].data[pi];
        if (pb < orig_nblks && cfg->reachable[pb] && !lp->in_loop[pb]) {
            has_out_pred = true;
            break;
        }
    }
    if (!has_out_pred) return false;

    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        PirBlockId b = lp->blocks.data[m];
        if (b == hdr) continue;
        for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
            PirBlockId pb = cfg->preds[b].data[pi];
            if (pb < orig_nblks && cfg->reachable[pb] && !lp->in_loop[pb]) {
                return false;
            }
        }
    }

    /* Validate instructions inside lp and count non-dbg instructions. */
    uint32_t loop_insts = 0u;
    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[m]];
        if (blk->insts.len == 0u) return false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (unsw_inst_forbidden(mod, ins)) return false;
            if (!pir_inst_is_dbg(ins)) loop_insts++;
        }
    }
    if (loop_insts == 0u || loop_insts > max_br_insts) return false;

    /* Find the best loop-invariant BR or small SWITCH candidate in RPO order. */
    PirBlockId best_cblk      = PIR_INVALID_ID;
    int        best_score     = -1;
    uint32_t   best_nhoist    = 0u;
    PirBlockId best_hblks[UNSW_MAX_HOIST];
    PirInstId  best_hiids[UNSW_MAX_HOIST];
    uint32_t   best_n_arms    = 0u;
    uint32_t   best_nt        = 0u;
    uint32_t   best_net_added = 0u;
    bool       best_is_o3_ext = false;
    uint32_t   best_uniq_ti[UNSW_MAX_ARMS];
    uint32_t   best_arm_of_ti[UNSW_MAX_ARMS];
    uint32_t   best_arm_insts[UNSW_MAX_ARMS];

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        if (b >= lp->num_blocks || !lp->in_loop[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];

        bool is_sw = false;
        if (term->op == PIR_OP_BR && term->operand_count == 1u) {
            if (tight_gpr && lp->blocks.len > 10u) continue;
        } else if (term->op == PIR_OP_SWITCH && term->operand_count == 1u) {
            if (!allow_switch || loop_insts > max_sw_insts ||
                lp->blocks.len > (o3_wide ? UNSW_MAX_BLOCKS_O3 : UNSW_MAX_SW_BLOCKS_O2) ||
                term->switch_case_count < 2u ||
                term->switch_case_count > UNSW_MAX_SW_CASES) {
                continue;
            }
            bool has_range = false;
            for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
                if (term->switch_cases[c].is_range) { has_range = true; break; }
            }
            if (has_range) continue;
            is_sw = true;
        } else {
            continue;
        }

        PirBlockId hblks[UNSW_MAX_HOIST];
        PirInstId  hiids[UNSW_MAX_HOIST];
        uint32_t   nhoist = 0u;
        if (!unsw_cond_is_invariant(mod, fn, dom, lp, term->operands[0], o3,
                                    hblks, hiids, &nhoist)) {
            continue;
        }

        uint32_t nt = pir_inst_target_count(term);
        if (nt < 2u || nt > UNSW_MAX_ARMS) continue;

        uint32_t uniq_ti[UNSW_MAX_ARMS];
        uint32_t arm_of_ti[UNSW_MAX_ARMS];
        uint32_t n_arms = 0u;
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(term, ti);
            uint32_t found = UINT32_MAX;
            for (uint32_t a = 0u; a < n_arms; ++a) {
                if (pir_branch_target_equal(bt, pir_inst_target_const(term, uniq_ti[a]))) {
                    found = a;
                    break;
                }
            }
            if (found != UINT32_MAX) {
                arm_of_ti[ti] = found;
            } else {
                arm_of_ti[ti] = n_arms;
                uniq_ti[n_arms++] = ti;
            }
        }
        if (n_arms < 2u) continue;

        uint32_t arm_insts[UNSW_MAX_ARMS];
        uint32_t total_all_arms = 0u;
        uint32_t max_arm_insts  = 0u;
        uint32_t min_arm_insts  = UINT32_MAX;
        bool arms_ok = true;
        for (uint32_t a = 0u; a < n_arms; ++a) {
            PirBlockId tmp_blks[UNSW_MAX_ARM_CAP];
            PirBlockId chosen = pir_inst_target_const(term, uniq_ti[a])->target;
            uint32_t a_insts = 0u;
            uint32_t k = unsw_collect_arm_blocks(fn, lp, b, chosen, tmp_blks,
                                                 UNSW_MAX_ARM_CAP, &a_insts);
            if (k == 0u || k > max_arm_blocks) { arms_ok = false; break; }
            arm_insts[a] = a_insts;
            total_all_arms += a_insts;
            if (a_insts > max_arm_insts) max_arm_insts = a_insts;
            if (a_insts < min_arm_insts) min_arm_insts = a_insts;
        }
        if (!arms_ok) continue;

        /* Net added instructions after unswitching and dead-arm pruning: each arm keeps
         * only its reachable blocks, so blocks exclusively dominated by an opposite arm
         * become unreachable in the original loop and are immediately deleted. */
        uint32_t new_cloned = total_all_arms - max_arm_insts;
        uint32_t net_added  = (total_all_arms > loop_insts)
                            ? (total_all_arms - loop_insts) : 0u;
        if (is_sw && total_all_arms > max_sw_total) continue;
        if (fn->insts.len + new_cloned > UNSW_MAX_FN_INSTS) continue;

        bool is_o3_ext = (lp->blocks.len > UNSW_MAX_BR_BLOCKS_O2) ||
                         (nhoist > 1u) ||
                         (!is_sw && loop_insts > (has_simd ? 180u : 80u)) ||
                         (is_sw && (loop_insts > 80u || total_all_arms > UNSW_MAX_SW_TOTAL_O2));
        if (is_o3_ext) {
            if (!o3) continue;
            if (min_arm_insts >= loop_insts) continue;
            if (o3_added_io && *o3_added_io + net_added > max_o3_added) continue;
        }

        bool dom_latches = licm_block_dominates_latches(cfg, dom, lp, b);
        uint32_t saved = (loop_insts > min_arm_insts) ? (loop_insts - min_arm_insts) : 0u;
        int score = (dom_latches ? 1000 : 0) + (is_sw ? 500 : 0) + (int)(saved > 400u ? 400u : saved);
        if (score > best_score) {
            best_score      = score;
            best_cblk       = b;
            best_nhoist     = nhoist;
            best_n_arms     = n_arms;
            best_nt         = nt;
            best_net_added  = net_added;
            best_is_o3_ext  = is_o3_ext;
            if (nhoist > 0u) {
                memcpy(best_hblks, hblks, (size_t)nhoist * sizeof(PirBlockId));
                memcpy(best_hiids, hiids, (size_t)nhoist * sizeof(PirInstId));
            }
            memcpy(best_uniq_ti,   uniq_ti,   (size_t)n_arms * sizeof(uint32_t));
            memcpy(best_arm_of_ti, arm_of_ti, (size_t)nt     * sizeof(uint32_t));
            memcpy(best_arm_insts, arm_insts, (size_t)n_arms * sizeof(uint32_t));
        }
    }
    if (best_cblk == PIR_INVALID_ID) return false;

    /* Check bare live-out values defined inside lp and used outside lp. */
    uint32_t orig_nvals = fn->values.len;
    bool *in_lp_val = (bool *)calloc(orig_nvals > 0u ? orig_nvals : 1u, sizeof(bool));
    bool *lo_use_blk = (bool *)calloc(orig_nblks > 0u ? orig_nblks : 1u, sizeof(bool));
    if (!in_lp_val || !lo_use_blk) abort();

    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[m]];
        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            if (blk->params.data[p] < orig_nvals) in_lp_val[blk->params.data[p]] = true;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv < orig_nvals) in_lp_val[rv] = true;
            }
        }
    }
    for (uint32_t hi = 0u; hi < best_nhoist; ++hi) {
        if (best_hiids[hi] < fn->insts.len) {
            PirValueId hv = fn->insts.data[best_hiids[hi]].results[0];
            if (hv < orig_nvals) in_lp_val[hv] = false;
        }
    }

    PirValueId live_outs[UNSW_MAX_LIVE_OUTS];
    uint32_t n_lo = 0u;
    bool too_many_lo = false;
    for (uint32_t ob = 0u; ob < orig_nblks && !too_many_lo; ++ob) {
        if (lp->in_loop[ob]) continue;
        const PirBlock *oblk = &fn->blocks.data[ob];
        for (uint32_t j = 0u; j < oblk->insts.len && !too_many_lo; ++j) {
            const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < orig_nvals &&
                    in_lp_val[ins->operands[k].u.val]) {
                    PirValueId lv = ins->operands[k].u.val;
                    lo_use_blk[ob] = true;
                    bool dup = false;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (live_outs[q] == lv) { dup = true; break; }
                    }
                    if (!dup) {
                        if (n_lo >= UNSW_MAX_LIVE_OUTS) { too_many_lo = true; break; }
                        live_outs[n_lo++] = lv;
                    }
                }
            }
            if (too_many_lo) break;
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && !too_many_lo; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL &&
                        bt->args[ai].u.val < orig_nvals &&
                        in_lp_val[bt->args[ai].u.val]) {
                        PirValueId lv = bt->args[ai].u.val;
                        lo_use_blk[ob] = true;
                        bool dup = false;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (live_outs[q] == lv) { dup = true; break; }
                        }
                        if (!dup) {
                            if (n_lo >= UNSW_MAX_LIVE_OUTS) { too_many_lo = true; break; }
                            live_outs[n_lo++] = lv;
                        }
                    }
                }
            }
        }
    }

    PirBlockId lcssa_exit = PIR_INVALID_ID;
    if (too_many_lo) {
        free(lo_use_blk);
        free(in_lp_val);
        return false;
    }
    if (n_lo > 0u) {
        /* Find a dedicated exit block whose predecessors are ALL inside lp (even unreachable
         * ones) and that dominates every reachable outside use block, with every live-out
         * def dominating all predecessors of that exit block. */
        for (uint32_t m = 0u; m < lp->blocks.len && lcssa_exit == PIR_INVALID_ID; ++m) {
            PirBlockId b = lp->blocks.data[m];
            const PirBlock *blk = &fn->blocks.data[b];
            const PirInst *bt_ins = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(bt_ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId eb = pir_inst_target_const(bt_ins, ti)->target;
                if (eb == 0u || eb >= orig_nblks || lp->in_loop[eb] || !cfg->reachable[eb]) {
                    continue;
                }
                bool eb_ok = true;
                for (uint32_t ob = 0u; ob < orig_nblks && eb_ok; ++ob) {
                    if (lo_use_blk[ob] && cfg->reachable[ob] && !pir_dom_dominates(dom, eb, ob)) {
                        eb_ok = false;
                    }
                }
                if (!eb_ok) continue;
                /* Check ALL blocks in fn that target eb (reachable or unreachable). */
                for (uint32_t pb = 0u; pb < orig_nblks && eb_ok; ++pb) {
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t pnt = pir_inst_target_count(pt);
                    bool targets_eb = false;
                    for (uint32_t pti = 0u; pti < pnt; ++pti) {
                        if (pir_inst_target_const(pt, pti)->target == eb) {
                            targets_eb = true;
                            break;
                        }
                    }
                    if (!targets_eb) continue;
                    if (!lp->in_loop[pb]) {
                        eb_ok = false;
                        break;
                    }
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirBlockId db = fn->values.data[live_outs[q]].def_block;
                        if (db == PIR_INVALID_ID || db >= dom->num_blocks ||
                            !pir_dom_dominates(dom, db, pb)) {
                            eb_ok = false;
                            break;
                        }
                    }
                }
                if (eb_ok) {
                    lcssa_exit = eb;
                    break;
                }
            }
        }
        if (lcssa_exit == PIR_INVALID_ID) {
            free(lo_use_blk);
            free(in_lp_val);
            return false;
        }
    }
    free(lo_use_blk);
    free(in_lp_val);

    /* Validate all hoist instruction indices before mutating any IR. */
    for (uint32_t hi = 0u; hi < best_nhoist; ++hi) {
        const PirBlock *hblk = &fn->blocks.data[best_hblks[hi]];
        bool found_hi = false;
        for (uint32_t j = 0u; j + 1u < hblk->insts.len; ++j) {
            if (hblk->insts.data[j] == best_hiids[hi]) { found_hi = true; break; }
        }
        if (!found_hi) return false;
    }

    /* === Commit Unswitching === */

    /* 1. Materialize LCSSA block params on lcssa_exit for any bare live-out values. */
    if (n_lo > 0u) {
        PirValueId lcssa_params[UNSW_MAX_LIVE_OUTS];
        for (uint32_t q = 0u; q < n_lo; ++q) {
            PirValueId lv = live_outs[q];
            PirType vty   = fn->values.data[lv].type;
            uint32_t pidx = fn->blocks.data[lcssa_exit].params.len;
            PirValueId pv = pir_fn_new_val(mod, fn, "lcssa", vty, lcssa_exit, PIR_INVALID_ID, pidx);
            PIR_VEC_PUSH(&fn->blocks.data[lcssa_exit].params, pv);
            lcssa_params[q] = pv;
        }
        for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
            PirBlockId b = lp->blocks.data[m];
            PirInstId tid = fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u];
            PirInst *t = &fn->insts.data[tid];
            uint32_t nt = pir_inst_target_count(t);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(t, ti);
                if (bt->target == lcssa_exit) {
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirValueId lv = live_outs[q];
                        licm_append_edge_arg(mod, bt, pir_op_val(lv, fn->values.data[lv].type));
                    }
                }
            }
        }
        for (uint32_t ob = 0u; ob < orig_nblks; ++ob) {
            if (lp->in_loop[ob]) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (ins->operands[k].u.val == live_outs[q]) {
                            ins->operands[k].u.val = lcssa_params[q];
                            break;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (bt->args[ai].u.val == live_outs[q]) {
                                bt->args[ai].u.val = lcssa_params[q];
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    /* 2. Ensure dedicated preheader ending in JMP hdr(init_args). */
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;

    /* 3. Hoist pure invariant condition DAG into preheader in topological order. */
    for (uint32_t hi = 0u; hi < best_nhoist; ++hi) {
        const PirBlock *hblk = &fn->blocks.data[best_hblks[hi]];
        for (uint32_t j = 0u; j + 1u < hblk->insts.len; ++j) {
            if (hblk->insts.data[j] == best_hiids[hi]) {
                hoist_inst(fn, best_hblks[hi], j, pre);
                break;
            }
        }
    }

    /* 4. Put the largest arm in slot 0 (kept in-place in original loop) so clones are minimal. */
    uint32_t largest_a = 0u;
    for (uint32_t a = 1u; a < best_n_arms; ++a) {
        if (best_arm_insts[a] > best_arm_insts[largest_a]) {
            largest_a = a;
        }
    }
    if (largest_a != 0u) {
        uint32_t tmp_ti = best_uniq_ti[0];
        best_uniq_ti[0] = best_uniq_ti[largest_a];
        best_uniq_ti[largest_a] = tmp_ti;
        for (uint32_t ti = 0u; ti < best_nt; ++ti) {
            if (best_arm_of_ti[ti] == 0u) best_arm_of_ti[ti] = largest_a;
            else if (best_arm_of_ti[ti] == largest_a) best_arm_of_ti[ti] = 0u;
        }
    }

    /* Snapshot preheader JMP init_args and cond_blk's terminator before cloning. */
    PirInstId pre_tid = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
    const PirInst *pre_term_ro = &fn->insts.data[pre_tid];
    if (pre_term_ro->op != PIR_OP_JMP || pre_term_ro->targets[0].target != hdr) return false;
    uint32_t init_argc = pre_term_ro->targets[0].arg_count;
    PirOperand init_args_stack[32];
    PirOperand *init_args = (init_argc <= 32u)
        ? init_args_stack
        : (PirOperand *)malloc((size_t)init_argc * sizeof(PirOperand));
    if (init_argc > 32u && !init_args) abort();
    if (init_argc > 0u && pre_term_ro->targets[0].args) {
        memcpy(init_args, pre_term_ro->targets[0].args, (size_t)init_argc * sizeof(PirOperand));
    }

    PirInstId cond_tid = fn->blocks.data[best_cblk].insts.data[fn->blocks.data[best_cblk].insts.len - 1u];
    PirInst cond_term_snap = fn->insts.data[cond_tid];

    uint32_t cur_nblks = fn->blocks.len;
    uint32_t cur_nvals = fn->values.len;
    PirBlockId *blk_map = (PirBlockId *)malloc((cur_nblks > 0u ? cur_nblks : 1u) * sizeof(PirBlockId));
    PirValueId *val_map = (PirValueId *)malloc((cur_nvals > 0u ? cur_nvals : 1u) * sizeof(PirValueId));
    if (!blk_map || !val_map) abort();

    /* 5. Clone reachable-in-arm loop bodies for arms 1 .. best_n_arms - 1. */
    PirBlockId arm_hdr[UNSW_MAX_ARMS];
    arm_hdr[0] = hdr;

    for (uint32_t a = 1u; a < best_n_arms; ++a) {
        PirBranchTarget orig_bt = *pir_inst_target_const(&cond_term_snap, best_uniq_ti[a]);
        PirBlockId arm_blks[UNSW_MAX_ARM_CAP];
        uint32_t k = unsw_collect_arm_blocks(fn, lp, best_cblk, orig_bt.target,
                                             arm_blks, UNSW_MAX_ARM_CAP, NULL);
        if (k == 0u) {
            /* Should never happen since pre-check succeeded. */
            arm_hdr[a] = hdr;
            continue;
        }

        PirBlockId clone_bids[UNSW_MAX_ARM_CAP];
        uint32_t   orig_lens[UNSW_MAX_ARM_CAP];
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            orig_lens[m]  = fn->blocks.data[ob].insts.len;
            clone_bids[m] = pir_fn_new_block(mod, fn, "unsw", fn->blocks.data[ob].src_line);
        }
        arm_hdr[a] = clone_bids[0];

        for (uint32_t bi = 0u; bi < cur_nblks; ++bi) blk_map[bi] = PIR_INVALID_ID;
        for (uint32_t m = 0u; m < k; ++m) blk_map[arm_blks[m]] = clone_bids[m];
        for (uint32_t vi = 0u; vi < cur_nvals; ++vi) val_map[vi] = PIR_INVALID_ID;

        /* Clone block parameters for all cloned blocks (including header). */
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            PirBlockId db = clone_bids[m];
            uint32_t np = fn->blocks.data[ob].params.len;
            for (uint32_t p = 0u; p < np; ++p) {
                PirValueId old_p = fn->blocks.data[ob].params.data[p];
                PirType pty = fn->values.data[old_p].type;
                PirValueId new_p = pir_fn_new_val(mod, fn, "unsw_p", pty, db, PIR_INVALID_ID, p);
                PIR_VEC_PUSH(&fn->blocks.data[db].params, new_p);
                if (old_p < cur_nvals) val_map[old_p] = new_p;
            }
        }

        /* Pass 1: pre-allocate all instruction result ValueIds across the cloned blocks. */
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            PirBlockId db = clone_bids[m];
            uint32_t limit = (ob == best_cblk) ? (orig_lens[m] - 1u) : orig_lens[m];
            for (uint32_t j = 0u; j < limit; ++j) {
                PirInstId oiid = fn->blocks.data[ob].insts.data[j];
                const PirInst *orig = &fn->insts.data[oiid];
                uint32_t rc = pir_inst_result_count(orig);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId old_rv = pir_inst_result(orig, r);
                    if (old_rv != PIR_INVALID_ID && old_rv < cur_nvals) {
                        PirType rty = fn->values.data[old_rv].type;
                        PirValueId nrv = pir_fn_new_val(mod, fn, "unsw", rty, db, PIR_INVALID_ID, r);
                        val_map[old_rv] = nrv;
                    }
                }
            }
        }

        /* Pass 2: clone instructions with remapped operands, results, and branch targets. */
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            PirBlockId db = clone_bids[m];
            uint32_t limit = (ob == best_cblk) ? (orig_lens[m] - 1u) : orig_lens[m];
            for (uint32_t j = 0u; j < limit; ++j) {
                PirInstId oiid = fn->blocks.data[ob].insts.data[j];
                PirInst orig = fn->insts.data[oiid];
                PirInst ni = pir_clone_inst_remapped(mod, fn, db, &orig,
                                                     val_map, cur_nvals,
                                                     blk_map, cur_nblks, NULL);
                pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ni);
            }
            if (ob == best_cblk) {
                PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                            cond_term_snap.src_line, cond_term_snap.loc_idx);
                jmp.targets[0].target = (orig_bt.target < cur_nblks &&
                                         blk_map[orig_bt.target] != PIR_INVALID_ID)
                                        ? blk_map[orig_bt.target] : orig_bt.target;
                jmp.targets[0].arg_count = orig_bt.arg_count;
                if (orig_bt.arg_count > 0u && orig_bt.args) {
                    jmp.targets[0].args = pir_alloc_ops(mod, orig_bt.arg_count);
                    for (uint32_t ai = 0u; ai < orig_bt.arg_count; ++ai) {
                        PirOperand op = orig_bt.args[ai];
                        if (op.kind == PIR_OPER_VAL && op.u.val < cur_nvals &&
                            val_map[op.u.val] != PIR_INVALID_ID) {
                            op.u.val = val_map[op.u.val];
                        }
                        jmp.targets[0].args[ai] = op;
                    }
                }
                pir_fn_append_inst(fn, &fn->blocks.data[db].insts, jmp);
            }
        }
    }

    /* 6. Specialize arm 0 (original loop) in place: replace cond_blk terminator with JMP. */
    {
        PirBranchTarget orig_bt0 = *pir_inst_target_const(&cond_term_snap, best_uniq_ti[0]);
        PirInst *cterm = &fn->insts.data[cond_tid];
        cterm->op                 = PIR_OP_JMP;
        cterm->ty                 = pir_type_scalar(PIR_SCALAR_VOID);
        cterm->flags              = PIR_FLAG_NONE;
        cterm->operands           = NULL;
        cterm->operand_count      = 0u;
        cterm->targets[0]         = orig_bt0;
        cterm->targets[1].target    = PIR_INVALID_ID;
        cterm->targets[1].args      = NULL;
        cterm->targets[1].arg_count = 0u;
        cterm->switch_cases       = NULL;
        cterm->switch_case_count  = 0u;
    }

    /* 7. Rewrite preheader terminator from JMP to BR / SWITCH dispatching to arm headers. */
    {
        PirInst *pterm = &fn->insts.data[pre_tid];
        pterm->flags         = PIR_FLAG_NONE;
        pterm->operand_count = 1u;
        pterm->operands      = pir_alloc_ops(mod, 1u);
        pterm->operands[0]   = cond_term_snap.operands[0];
        if (cond_term_snap.op == PIR_OP_BR) {
            pterm->op                = PIR_OP_BR;
            pterm->ty                = cond_term_snap.ty;
            pterm->targets[0]        = unsw_copy_init_target(mod, arm_hdr[best_arm_of_ti[0]],
                                                             init_args, init_argc);
            pterm->targets[1]        = unsw_copy_init_target(mod, arm_hdr[best_arm_of_ti[1]],
                                                             init_args, init_argc);
            pterm->switch_cases      = NULL;
            pterm->switch_case_count = 0u;
        } else {
            uint32_t nc = cond_term_snap.switch_case_count;
            pterm->op                   = PIR_OP_SWITCH;
            pterm->ty                   = cond_term_snap.ty;
            pterm->targets[0]           = unsw_copy_init_target(mod, arm_hdr[best_arm_of_ti[0]],
                                                                init_args, init_argc);
            pterm->targets[1].target    = PIR_INVALID_ID;
            pterm->targets[1].args      = NULL;
            pterm->targets[1].arg_count = 0u;
            pterm->switch_case_count    = nc;
            pterm->switch_cases         = (PirSwitchCase *)pir_arena_alloc(
                &mod->arena, (size_t)nc * sizeof(PirSwitchCase));
            for (uint32_t c = 0u; c < nc; ++c) {
                pterm->switch_cases[c] = cond_term_snap.switch_cases[c];
                pterm->switch_cases[c].target = unsw_copy_init_target(
                    mod, arm_hdr[best_arm_of_ti[c + 1u]], init_args, init_argc);
            }
        }
    }

    free(val_map);
    free(blk_map);
    if (init_args != init_args_stack) free(init_args);

    if (best_is_o3_ext && o3_added_io) {
        *o3_added_io += best_net_added;
    }

    pir_fn_sanitize_dbg_refs(fn);
    return true;
}

bool pir_opt_loop_unswitch_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                              bool o3) {
    if (!fn || fn->blocks.len < 2u || fn->insts.len > 4096u) return false;
    bool overall_changed = false;
    uint32_t o3_added = 0u;

    for (uint32_t unsw_cnt = 0u; unsw_cnt < 8u && fn->insts.len <= 8192u; ++unsw_cnt) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }
        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        bool changed = false;
        uint32_t nl = li.loops.len;
        if (nl > 0u) {
            uint32_t *order = licm_sort_loops_innermost(&li);
            for (uint32_t oi = 0u; oi < nl; ++oi) {
                if (unsw_try_one_loop(mod, fn, target, &cfg, &dom, &li, order[oi], o3, &o3_added)) {
                    changed = true;
                    break;
                }
            }
            free(order);
        }

        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (!changed) break;
        overall_changed = true;
    }

    return overall_changed;
}

bool pir_opt_loop_unswitch(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    return pir_opt_loop_unswitch_ex(mod, fn, target, false);
}
