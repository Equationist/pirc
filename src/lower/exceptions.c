/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "lower/lower.h"
#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
#include "opt/opt.h"
#include "target/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef bool (*PirExceptionLowerer)(PirModule *mod, const PirTargetSpec *target, PirDiag *diag);

static const char *EXC_HEAD_NAME = "__pir_exc_head";
static const char *SETJMP_NAME   = "__pir_setjmp";
static const char *RESUME_NAME   = "__pir_unwind_resume";

static void ensure_exc_head_global(PirModule *mod) {
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        if (strcmp(mod->globals.data[i].name, EXC_HEAD_NAME) == 0) return;
    }
    PirGlobal g;
    memset(&g, 0, sizeof(g));
    g.name        = pir_arena_strdup(&mod->arena, EXC_HEAD_NAME);
    g.linkage     = PIR_LINK_WEAK;
    g.seg         = PIR_GSEG_TLS;
    g.align       = 8u;
    g.has_type    = true;
    g.type        = pir_type_scalar(PIR_SCALAR_PTR);
    g.item_count  = 1u;
    g.items       = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
    g.items[0].kind   = PIR_GITEM_INT;
    g.items[0].int_lo = 0u;
    g.dbg_id          = PIR_INVALID_ID;
    PIR_VEC_PUSH(&mod->globals, g);
}

static bool target_uses_kind(const PirBranchTarget *bt, PirOperandKind kind) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (bt->args[k].kind == kind) return true;
    }
    return false;
}

static PirBranchTarget clone_target_replace(PirModule *mod, const PirBranchTarget *bt,
                                            PirOperandKind kind, PirValueId repl_val,
                                            PirType repl_ty) {
    PirBranchTarget out = *bt;
    if (bt->arg_count > 0u) {
        out.args = pir_alloc_ops(mod, bt->arg_count);
        for (uint32_t k = 0u; k < bt->arg_count; ++k) {
            if (bt->args[k].kind == kind) {
                out.args[k] = pir_op_val(repl_val, repl_ty);
            } else {
                out.args[k] = bt->args[k];
            }
        }
    }
    return out;
}

static PirBranchTarget clone_target_replace_rets(PirModule *mod, const PirBranchTarget *bt,
                                                 const PirInst *call_inst,
                                                 PirType ret_ty, const PirType *ret_types,
                                                 uint32_t ret_count) {
    PirBranchTarget out = *bt;
    if (bt->arg_count > 0u) {
        out.args = pir_alloc_ops(mod, bt->arg_count);
        for (uint32_t k = 0u; k < bt->arg_count; ++k) {
            if (bt->args[k].kind == PIR_OPER_INVOKE_RET) {
                uint32_t ri = bt->args[k].u.invoke_ret.index;
                PirValueId rv = pir_inst_result(call_inst, ri);
                PirType rt = pir_ret_list_type(ret_ty, ret_types, ret_count, ri);
                out.args[k] = pir_op_val(rv, rt);
            } else {
                out.args[k] = bt->args[k];
            }
        }
    }
    return out;
}

static void bind_invoke_call_results(PirModule *mod, PirFunction *fn, PirBlockId def_blk,
                                     PirInst *call, PirType ret_ty, const PirType *ret_types,
                                     uint32_t ret_count) {
    if (ret_count == 0u) return;
    if (ret_count > 2u) {
        pir_inst_alloc_results(mod, call, ret_count);
    }
    for (uint32_t r = 0u; r < ret_count; ++r) {
        PirType rt = pir_ret_list_type(ret_ty, ret_types, ret_count, r);
        PirValueId rv = pir_fn_new_val(mod, fn, "inv_r", rt, def_blk, PIR_INVALID_ID, r);
        pir_inst_set_result(call, r, rv);
    }
}

static PirOperand make_global_sym(const char *name) {
    PirOperand o;
    memset(&o, 0, sizeof(o));
    o.kind       = PIR_OPER_SYM;
    o.type       = pir_type_scalar(PIR_SCALAR_PTR);
    o.u.sym.name = name;
    o.u.sym.id   = PIR_INVALID_ID;
    return o;
}

static PirValueId exc_emit_addr(PirModule *mod, PirFunction *fn, PirBlockId b,
                                PirInstIdVec *out, const char *sym, uint32_t ln, uint32_t lc) {
    return pir_lower_emit_un(mod, fn, b, out, PIR_OP_ADDR, pir_type_scalar(PIR_SCALAR_PTR),
                             make_global_sym(sym), ln, lc, PIR_INVALID_ID);
}

static bool invoke_is_throwing(const PirModule *mod, const PirInst *ins) {
    if (ins->op == PIR_OP_INVOKE) {
        uint32_t attrs = 0u;
        if (ins->sig_id < mod->sigs.len) attrs |= mod->sigs.data[ins->sig_id].attrs;
        if (ins->operand_count > 0u && ins->operands[0].kind == PIR_OPER_SYM &&
            ins->operands[0].u.sym.id < mod->funcs.len) {
            attrs |= mod->funcs.data[ins->operands[0].u.sym.id].attrs;
        }
        return !(attrs & PIR_FATTR_NOUNWIND);
    }
    if (ins->op == PIR_OP_INVOKE_INDIRECT) {
        return !(mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND);
    }
    return false;
}

static void exc_prepare_runtime(PirModule *mod,
                                PirFuncId *setjmp_out, PirFuncId *resume_out) {
    PirType tptr  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti32  = pir_type_scalar(PIR_SCALAR_I32);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    bool any_throwing = false;
    bool any_resume   = false;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (invoke_is_throwing(mod, ins)) any_throwing = true;
                else if (ins->op == PIR_OP_RESUME) any_resume = true;
            }
        }
    }
    *setjmp_out = PIR_INVALID_ID;
    *resume_out = PIR_INVALID_ID;
    if (any_throwing) {
        ensure_exc_head_global(mod);
        PirType sj_p[1] = { tptr };
        *setjmp_out = pir_ensure_extern_func(mod, SETJMP_NAME, sj_p, 1u, ti32);
        mod->funcs.data[*setjmp_out].attrs |= PIR_FATTR_RETURNS_TWICE;
    }
    if (any_resume) {
        PirType rs_p[1] = { tptr };
        *resume_out = pir_ensure_extern_func(mod, RESUME_NAME, rs_p, 1u, tvoid);
        mod->funcs.data[*resume_out].attrs = PIR_FATTR_NORETURN;
    }
}

static void invoke_get_sig(const PirModule *mod, const PirInst *ins,
                           bool *is_nw, PirType *ret_ty,
                           const PirType **ret_types, uint32_t *ret_cnt) {
    bool use_sig = (ins->op == PIR_OP_INVOKE_INDIRECT) || (ins->sig_id < mod->sigs.len);
    if (use_sig) {
        const PirSigDef *sig = &mod->sigs.data[ins->sig_id];
        uint32_t attrs = sig->attrs;
        if (ins->op == PIR_OP_INVOKE && ins->operand_count > 0u &&
            ins->operands[0].kind == PIR_OPER_SYM &&
            ins->operands[0].u.sym.id < mod->funcs.len) {
            attrs |= mod->funcs.data[ins->operands[0].u.sym.id].attrs;
        }
        *is_nw     = (attrs & PIR_FATTR_NOUNWIND) != 0u;
        *ret_ty    = sig->ret_type;
        *ret_types = sig->ret_types;
        *ret_cnt   = pir_sig_ret_count(sig);
    } else {
        const PirFunction *cf = &mod->funcs.data[ins->operands[0].u.sym.id];
        *is_nw     = (cf->attrs & PIR_FATTR_NOUNWIND) != 0u;
        *ret_ty    = cf->ret_type;
        *ret_types = cf->ret_types;
        *ret_cnt   = pir_fn_ret_count(cf);
    }
}

static void emit_resume_lower(PirModule *mod, PirFunction *fn, PirInstIdVec *bi,
                              PirFuncId resume_id, PirOperand exn_op,
                              uint32_t ln, uint32_t lc) {
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    PirInst call = pir_make_inst(PIR_OP_CALL, tvoid, ln, lc);
    call.operand_count = 2u; call.operands = pir_alloc_ops(mod, 2u);
    call.operands[0] = pir_op_sym_func(mod->funcs.data[resume_id].name, resume_id);
    call.operands[1] = exn_op;
    pir_fn_append_inst(fn, bi, call);
    PirInst unr = pir_make_inst(PIR_OP_UNREACHABLE, tvoid, ln, lc);
    pir_fn_append_inst(fn, bi, unr);
}

static void emit_invoke_call_jmp(PirModule *mod, PirFunction *fn, PirBlockId b,
                                 PirInstIdVec *bi, const PirInst *copy,
                                 PirType ret_ty, const PirType *ret_types, uint32_t ret_cnt,
                                 bool is_nw, uint32_t lpad_id) {
    bool is_ind   = (copy->op == PIR_OP_INVOKE_INDIRECT);
    bool need_ret = (ret_cnt > 0u) && target_uses_kind(&copy->targets[0], PIR_OPER_INVOKE_RET);
    uint32_t ln = copy->src_line, lc = copy->loc_idx;

    PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
    if (is_nw) call.flags = PIR_FLAG_NOUNWIND;
    call.sig_id         = copy->sig_id;
    call.operand_count  = copy->operand_count;
    call.operands       = copy->operands;
    call.unwind_lpad_id = lpad_id;
    if (need_ret) {
        bind_invoke_call_results(mod, fn, b, &call, ret_ty, ret_types, ret_cnt);
    }
    pir_fn_append_inst(fn, bi, call);
    pir_lower_emit_jmp_target(fn, bi,
                              clone_target_replace_rets(mod, &copy->targets[0],
                                                        &call, ret_ty, ret_types, ret_cnt),
                              ln, lc);
}

static void emit_catch_load_exn_jmp(PirModule *mod, const PirTargetSpec *target,
                                    PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                                    PirValueId exc_frame, const PirBranchTarget *catch_bt,
                                    uint32_t ln, uint32_t lc) {
    PirType tptr    = pir_type_scalar(PIR_SCALAR_PTR);
    uint32_t pb     = target->ptr_bytes;
    uint32_t ptr_al = pir_target_ptr_align(target);
    PirValueId ep   = pir_emit_ptr_add_const(mod, fn, blk, out, exc_frame, pb, target, ln, lc);
    PirValueId lexn = pir_lower_emit_load(mod, fn, blk, out, tptr, ep, ptr_al, 0u, ln, lc, PIR_INVALID_ID);
    pir_lower_emit_jmp_target(fn, out,
                              clone_target_replace(mod, catch_bt, PIR_OPER_INVOKE_EXN, lexn, tptr),
                              ln, lc);
}

static uint64_t exc_jmpbuf_bytes(const PirTargetSpec *target) {
    if (target->arch == PIR_ARCH_AVR) return 32u;
    if (pir_arch_is_mcu16(target->arch)) {
        return 24u;
    }
    if (target->arch == PIR_ARCH_PPC64) return 656u;
    return 384u;
}

static bool exc_operand_eq(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (!pir_type_eq(a->type, b->type)) return false;
    switch (a->kind) {
        case PIR_OPER_VAL:
            return a->u.val == b->u.val;
        case PIR_OPER_IMM_INT:
            return a->u.imm_int.lo == b->u.imm_int.lo &&
                   a->u.imm_int.hi == b->u.imm_int.hi &&
                   a->u.imm_int.is_negative == b->u.imm_int.is_negative;
        case PIR_OPER_IMM_FLOAT:
            return pir_imm_float_bits(a) == pir_imm_float_bits(b);
        case PIR_OPER_SYM:
            if (a->u.sym.id != b->u.sym.id || a->u.sym.offset != b->u.sym.offset ||
                a->u.sym.is_func != b->u.sym.is_func) {
                return false;
            }
            if (a->u.sym.name == b->u.sym.name) return true;
            return a->u.sym.name && b->u.sym.name &&
                   strcmp(a->u.sym.name, b->u.sym.name) == 0;
        case PIR_OPER_INVOKE_RET:
            return a->u.invoke_ret.index == b->u.invoke_ret.index;
        case PIR_OPER_INVOKE_EXN:
        case PIR_OPER_UNDEF:
            return true;
    }
    return false;
}

static bool exc_bt_eq(const PirBranchTarget *a, const PirBranchTarget *b) {
    if (a->target != b->target || a->arg_count != b->arg_count) return false;
    for (uint32_t k = 0u; k < a->arg_count; ++k) {
        if (!exc_operand_eq(&a->args[k], &b->args[k])) return false;
    }
    return true;
}

static bool exc_call_can_unwind(const PirModule *mod, const PirInst *ins) {
    if (ins->op == PIR_OP_CALL) {
        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) return false;
        if (ins->sig_id < mod->sigs.len &&
            (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
            return false;
        }
        if (ins->operand_count > 0u && ins->operands[0].kind == PIR_OPER_SYM) {
            uint32_t cid = ins->operands[0].u.sym.id;
            if (cid >= mod->funcs.len) cid = pir_mod_find_func(mod, &ins->operands[0]);
            if (cid < mod->funcs.len &&
                (mod->funcs.data[cid].attrs & PIR_FATTR_NOUNWIND) != 0u) {
                return false;
            }
        }
        return true;
    }
    if (ins->op == PIR_OP_CALL_INDIRECT) {
        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) return false;
        if (ins->sig_id < mod->sigs.len &&
            (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
            return false;
        }
        return true;
    }
    return false;
}

static PirBlockId exc_dom_lca(const PirDom *dom, PirBlockId a, PirBlockId b) {
    if (a == PIR_INVALID_ID) return b;
    if (b == PIR_INVALID_ID) return a;
    uint32_t guard = 0u;
    while (a != b && guard < dom->num_blocks * 2u + 4u) {
        if (pir_dom_dominates(dom, a, b)) return a;
        if (pir_dom_dominates(dom, b, a)) return b;
        a = dom->idom[a];
        if (a == PIR_INVALID_ID) return 0u;
        guard++;
    }
    return (a == b) ? a : 0u;
}

static bool exc_val_valid_for_catch(const PirFunction *fn, const PirDom *dom,
                                    uint32_t orig_blocks, PirBlockId dom_d,
                                    const uint8_t *in_catch, const PirOperand *op,
                                    bool allow_in_catch) {
    if (op->kind != PIR_OPER_VAL) return true;
    if (op->u.val >= fn->values.len) return false;
    PirBlockId db = fn->values.data[op->u.val].def_block;
    if (db == PIR_INVALID_ID) return true;
    if (db >= orig_blocks) return false;
    if (pir_dom_dominates(dom, db, dom_d)) return true;
    return allow_in_catch && in_catch[db] != 0u;
}

static bool exc_region_candidate_valid(const PirModule *mod, const PirFunction *fn,
                                       const PirCfg *cfg, const PirDom *dom,
                                       uint32_t orig_blocks, PirBlockId dom_d,
                                       const PirBranchTarget *rep_uw,
                                       const uint8_t *in_group, uint32_t group_cnt,
                                       const uint8_t *claimed, const uint8_t *prev_lpad,
                                       uint8_t *in_S, uint8_t *in_catch, PirBlockId *queue) {
    /* 1. dom_d must not already be claimed and must have no predecessor inside its own
     *    dominator subtree (so it is a single-entry non-loop-header entry point). */
    if (claimed[dom_d] || prev_lpad[dom_d]) return false;
    for (uint32_t pi = 0u; pi < cfg->preds[dom_d].len; ++pi) {
        PirBlockId p = cfg->preds[dom_d].data[pi];
        if (p < orig_blocks && cfg->reachable[p] && pir_dom_dominates(dom, dom_d, p)) {
            return false;
        }
    }

    /* 2. Unwind arguments of rep_uw must all be dominated by dom_d (or entry params/imms). */
    for (uint32_t k = 0u; k < rep_uw->arg_count; ++k) {
        if (!exc_val_valid_for_catch(fn, dom, orig_blocks, dom_d, in_catch, &rep_uw->args[k], false)) {
            return false;
        }
    }

    /* 3. Compute S: blocks reachable from dom_d inside dom_subtree(dom_d) without
     *    following any invoke unwind edge. */
    memset(in_S, 0, orig_blocks);
    uint32_t qh = 0u, qt = 0u;
    in_S[dom_d] = 1u;
    queue[qt++] = dom_d;
    uint32_t seen_group = 0u;

    while (qh < qt) {
        PirBlockId u = queue[qh++];
        if (claimed[u] || prev_lpad[u]) return false;
        if (in_group[u]) seen_group++;
        const PirBlock *ublk = &fn->blocks.data[u];
        if (ublk->insts.len == 0u) continue;

        /* Non-terminator instructions of dom_d stay BEFORE setjmp, so only check
         * non-terminator instructions in blocks u != dom_d. */
        if (u != dom_d) {
            for (uint32_t j = 0u; j + 1u < ublk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[ublk->insts.data[j]];
                if (exc_call_can_unwind(mod, ins)) return false;
            }
        }

        const PirInst *term = &fn->insts.data[ublk->insts.data[ublk->insts.len - 1u]];
        if (term->op == PIR_OP_INVOKE || term->op == PIR_OP_INVOKE_INDIRECT) {
            if (invoke_is_throwing(mod, term) && !in_group[u]) {
                /* A throwing invoke targeting a different landing pad inside S. */
                return false;
            }
            PirBlockId succ = term->targets[0].target;
            if (succ < orig_blocks && cfg->reachable[succ] &&
                pir_dom_dominates(dom, dom_d, succ) && !in_S[succ]) {
                in_S[succ] = 1u;
                queue[qt++] = succ;
            }
        } else {
            uint32_t nt = pir_inst_target_count(term);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId succ = pir_inst_target_const(term, ti)->target;
                if (succ < orig_blocks && cfg->reachable[succ] &&
                    pir_dom_dominates(dom, dom_d, succ) && !in_S[succ]) {
                    in_S[succ] = 1u;
                    queue[qt++] = succ;
                }
            }
        }
    }

    if (seen_group != group_cnt) return false;

    /* 4. Compute in_catch: blocks reachable from rep_uw->target (stopping at dom_d). */
    memset(in_catch, 0, orig_blocks);
    PirBlockId lpad = rep_uw->target;
    if (lpad >= orig_blocks) return false;
    qh = 0u; qt = 0u;
    if (lpad != dom_d) {
        in_catch[lpad] = 1u;
        queue[qt++] = lpad;
    }
    while (qh < qt) {
        PirBlockId u = queue[qh++];
        if (in_group[u]) return false; /* catch path cannot re-enter a coalesced invoke without dom_d */
        const PirBlock *ublk = &fn->blocks.data[u];
        if (ublk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[ublk->insts.data[ublk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId succ = pir_inst_target_const(term, ti)->target;
            if (succ < orig_blocks && succ != dom_d && !in_catch[succ]) {
                in_catch[succ] = 1u;
                queue[qt++] = succ;
            }
        }
    }

    /* 5. Every SSA value used inside in_catch must be defined in a block dominating dom_d
     *    (so it is live before setjmp and preserved across longjmp) or inside in_catch itself. */
    for (uint32_t u = 0u; u < orig_blocks; ++u) {
        if (!in_catch[u]) continue;
        const PirBlock *ublk = &fn->blocks.data[u];
        for (uint32_t j = 0u; j < ublk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[ublk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (!exc_val_valid_for_catch(fn, dom, orig_blocks, dom_d, in_catch,
                                             &ins->operands[k], true)) {
                    return false;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (!exc_val_valid_for_catch(fn, dom, orig_blocks, dom_d, in_catch,
                                                 &bt->args[k], true)) {
                        return false;
                    }
                }
            }
        }
    }

    return true;
}

static void exc_lower_coalesced_block(PirModule *mod, const PirTargetSpec *target,
                                      PirFunction *fn, PirBlockId b,
                                      PirValueId ah, PirValueId lprev,
                                      PirFuncId resume_id, uint32_t orig_blocks,
                                      const uint8_t *in_S) {
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    uint32_t ptr_al = pir_target_ptr_align(target);

    if (fn->blocks.data[b].insts.len == 0u) return;
    uint32_t last_idx = fn->blocks.data[b].insts.len - 1u;
    PirInstId term_id = fn->blocks.data[b].insts.data[last_idx];
    PirInst copy      = fn->insts.data[term_id];
    uint32_t ln = copy.src_line, lc = copy.loc_idx;

    if (copy.op == PIR_OP_RET || copy.op == PIR_OP_TAILCALL ||
        copy.op == PIR_OP_TAILCALL_INDIRECT) {
        fn->blocks.data[b].insts.len = last_idx;
        pir_lower_emit_store(mod, fn, &fn->blocks.data[b].insts, tptr,
                             pir_op_val(lprev, tptr), ah, ptr_al, 0u, ln, lc);
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, copy);
        return;
    }

    if (copy.op == PIR_OP_RESUME) {
        fn->blocks.data[b].insts.len = last_idx;
        pir_lower_emit_store(mod, fn, &fn->blocks.data[b].insts, tptr,
                             pir_op_val(lprev, tptr), ah, ptr_al, 0u, ln, lc);
        emit_resume_lower(mod, fn, &fn->blocks.data[b].insts, resume_id,
                          copy.operands[0], ln, lc);
        return;
    }

    if (copy.op == PIR_OP_INVOKE || copy.op == PIR_OP_INVOKE_INDIRECT) {
        bool is_nw = false;
        PirType ret_ty = tvoid;
        const PirType *ret_types = NULL;
        uint32_t ret_cnt = 0u;
        invoke_get_sig(mod, &copy, &is_nw, &ret_ty, &ret_types, &ret_cnt);

        fn->blocks.data[b].insts.len = last_idx;
        bool is_ind   = (copy.op == PIR_OP_INVOKE_INDIRECT);
        bool need_ret = (ret_cnt > 0u) && target_uses_kind(&copy.targets[0], PIR_OPER_INVOKE_RET);
        PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
        if (is_nw) call.flags = PIR_FLAG_NOUNWIND;
        call.sig_id        = copy.sig_id;
        call.operand_count = copy.operand_count;
        call.operands      = copy.operands;
        if (need_ret) {
            bind_invoke_call_results(mod, fn, b, &call, ret_ty, ret_types, ret_cnt);
        }
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, call);
        PirBlockId ok_tgt = copy.targets[0].target;
        if (ok_tgt >= orig_blocks || !in_S[ok_tgt]) {
            pir_lower_emit_store(mod, fn, &fn->blocks.data[b].insts, tptr,
                                 pir_op_val(lprev, tptr), ah, ptr_al, 0u, ln, lc);
        }
        pir_lower_emit_jmp_target(fn, &fn->blocks.data[b].insts,
                                  clone_target_replace_rets(mod, &copy.targets[0],
                                                            &call, ret_ty, ret_types, ret_cnt),
                                  ln, lc);
        return;
    }

    if (copy.op == PIR_OP_JMP) {
        PirBlockId tgt = copy.targets[0].target;
        if (tgt >= orig_blocks || !in_S[tgt]) {
            fn->blocks.data[b].insts.len = last_idx;
            pir_lower_emit_store(mod, fn, &fn->blocks.data[b].insts, tptr,
                                 pir_op_val(lprev, tptr), ah, ptr_al, 0u, ln, lc);
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, copy);
        }
        return;
    }

    if (copy.op == PIR_OP_BR || copy.op == PIR_OP_SWITCH) {
        uint32_t nt = pir_inst_target_count(&copy);
        bool any_exit = false;
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId tgt = pir_inst_target_const(&copy, ti)->target;
            if (tgt >= orig_blocks || !in_S[tgt]) {
                any_exit = true;
                break;
            }
        }
        if (!any_exit) return;

        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBranchTarget orig_bt = *pir_inst_target_const(&fn->insts.data[term_id], ti);
            if (orig_bt.target < orig_blocks && in_S[orig_bt.target]) continue;
            PirBlockId pop_blk = pir_fn_new_block(mod, fn, "exc_pop", ln);
            PirInstIdVec *pbv = &fn->blocks.data[pop_blk].insts;
            pir_lower_emit_store(mod, fn, pbv, tptr,
                                 pir_op_val(lprev, tptr), ah, ptr_al, 0u, ln, lc);
            pir_lower_emit_jmp_target(fn, pbv, orig_bt, ln, lc);
            PirBranchTarget *mt = pir_inst_target(&fn->insts.data[term_id], ti);
            mt->target    = pop_blk;
            mt->args      = NULL;
            mt->arg_count = 0u;
        }
    }
}

/* Coalesce shadow-stack setjmp regions: when >= 2 reachable throwing invokes share the
 * exact same unwind target (lpad, args), push exc_frame and call @__pir_setjmp ONCE at
 * the best loop-outermost dominating non-loop-header block D, and pop on every region exit. */
static void coalesce_shadow_stack_regions(PirModule *mod, const PirTargetSpec *target,
                                          PirFunction *fn, PirValueId exc_frame,
                                          PirFuncId setjmp_id, PirFuncId resume_id,
                                          uint32_t orig_blocks, uint8_t *handled_blk) {
    if (orig_blocks == 0u || pir_fn_has_returns_twice(mod, fn)) return;

    PirCfg cfg;
    PirDom dom;
    PirLoopInfo loops;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);
    pir_loops_build(&loops, &cfg, &dom);

    /* Collect reachable throwing invokes and per-block loop depths. */
    PirBlockId *inv_blks  = (PirBlockId *)malloc(orig_blocks * sizeof(PirBlockId));
    uint32_t   *inv_grp   = (uint32_t *)malloc(orig_blocks * sizeof(uint32_t));
    uint32_t   *blk_depth = (uint32_t *)calloc(orig_blocks, sizeof(uint32_t));
    uint8_t    *claimed   = (uint8_t *)calloc(orig_blocks, 1u);
    uint8_t    *prev_lpad = (uint8_t *)calloc(orig_blocks, 1u);
    uint8_t    *in_group  = (uint8_t *)malloc(orig_blocks);
    uint8_t    *in_S      = (uint8_t *)malloc(orig_blocks);
    uint8_t    *in_catch  = (uint8_t *)malloc(orig_blocks);
    PirBlockId *queue     = (PirBlockId *)malloc(orig_blocks * sizeof(PirBlockId));
    PirBlockId *cand_doms = (PirBlockId *)malloc(orig_blocks * sizeof(PirBlockId));
    if (!inv_blks || !inv_grp || !blk_depth || !claimed || !prev_lpad ||
        !in_group || !in_S || !in_catch || !queue || !cand_doms) {
        abort();
    }

    for (uint32_t li = 0u; li < loops.loops.len; ++li) {
        const PirLoop *lp = &loops.loops.data[li];
        for (uint32_t k = 0u; k < lp->blocks.len; ++k) {
            if (lp->blocks.data[k] < orig_blocks) blk_depth[lp->blocks.data[k]]++;
        }
    }

    uint32_t n_inv = 0u;
    for (uint32_t b = 0u; b < orig_blocks; ++b) {
        if (!cfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (invoke_is_throwing(mod, term)) {
            inv_blks[n_inv] = b;
            inv_grp[n_inv]  = UINT32_MAX;
            n_inv++;
        }
    }

    if (n_inv >= 2u) {
        PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
        PirType ti32   = pir_type_scalar(PIR_SCALAR_I32);
        PirType ti8    = pir_type_scalar(PIR_SCALAR_I8);
        uint32_t pb     = target->ptr_bytes;
        uint32_t ptr_al = pir_target_ptr_align(target);

        /* Partition reachable throwing invokes by exact unwind target (lpad, args). */
        uint32_t ngroups = 0u;
        for (uint32_t i = 0u; i < n_inv; ++i) {
            if (inv_grp[i] != UINT32_MAX) continue;
            const PirBlock *bi = &fn->blocks.data[inv_blks[i]];
            const PirBranchTarget *uwi = &fn->insts.data[bi->insts.data[bi->insts.len - 1u]].targets[1];
            uint32_t gid = ngroups++;
            inv_grp[i] = gid;
            for (uint32_t j = i + 1u; j < n_inv; ++j) {
                if (inv_grp[j] != UINT32_MAX) continue;
                const PirBlock *bj = &fn->blocks.data[inv_blks[j]];
                const PirBranchTarget *uwj = &fn->insts.data[bj->insts.data[bj->insts.len - 1u]].targets[1];
                if (exc_bt_eq(uwi, uwj)) {
                    inv_grp[j] = gid;
                }
            }
        }

        for (uint32_t gid = 0u; gid < ngroups; ++gid) {
            memset(in_group, 0, orig_blocks);
            uint32_t group_cnt = 0u;
            PirBlockId lca = PIR_INVALID_ID;
            PirBlockId rep_blk = PIR_INVALID_ID;
            for (uint32_t i = 0u; i < n_inv; ++i) {
                if (inv_grp[i] != gid) continue;
                PirBlockId ib = inv_blks[i];
                in_group[ib] = 1u;
                group_cnt++;
                lca = exc_dom_lca(&dom, lca, ib);
                if (rep_blk == PIR_INVALID_ID) rep_blk = ib;
            }
            if (group_cnt < 2u || lca == PIR_INVALID_ID || rep_blk == PIR_INVALID_ID) continue;

            const PirBlock *rblk = &fn->blocks.data[rep_blk];
            PirBranchTarget rep_uw = fn->insts.data[rblk->insts.data[rblk->insts.len - 1u]].targets[1];

            /* Build dominator chain from lca up to block 0. */
            uint32_t ncand = 0u;
            PirBlockId cur = lca;
            while (cur < orig_blocks && ncand < orig_blocks) {
                cand_doms[ncand++] = cur;
                if (cur == 0u) break;
                PirBlockId par = dom.idom[cur];
                if (par == cur || par == PIR_INVALID_ID) break;
                cur = par;
            }

            /* Choose the valid candidate with minimum loop depth (closest to lca on ties)
             * so setjmp is hoisted completely out of enclosing loops without needlessly
             * executing on early-exit paths when already at depth 0. */
            PirBlockId best_d = PIR_INVALID_ID;
            uint32_t best_depth = UINT32_MAX;
            for (uint32_t ci = 0u; ci < ncand; ++ci) {
                PirBlockId d = cand_doms[ci];
                if (blk_depth[d] >= best_depth) continue;
                if (exc_region_candidate_valid(mod, fn, &cfg, &dom, orig_blocks, d,
                                               &rep_uw, in_group, group_cnt,
                                               claimed, prev_lpad,
                                               in_S, in_catch, queue)) {
                    best_d = d;
                    best_depth = blk_depth[d];
                    if (best_depth == 0u) break;
                }
            }
            if (best_d == PIR_INVALID_ID) continue;

            /* Recompute in_S for best_d (already valid). */
            (void)exc_region_candidate_valid(mod, fn, &cfg, &dom, orig_blocks, best_d,
                                             &rep_uw, in_group, group_cnt,
                                             claimed, prev_lpad,
                                             in_S, in_catch, queue);

            /* Claim all blocks in S and record lpad so later groups stay disjoint. */
            for (uint32_t b = 0u; b < orig_blocks; ++b) {
                if (in_S[b]) {
                    claimed[b]     = 1u;
                    handled_blk[b] = 1u;
                }
            }
            if (rep_uw.target < orig_blocks) {
                prev_lpad[rep_uw.target] = 1u;
            }

            /* Split best_d right before its terminator: non-terminator insts stay in best_d
             * BEFORE setjmp; best_d's terminator moves to body_blk inside the guarded region. */
            uint32_t d_last = fn->blocks.data[best_d].insts.len - 1u;
            PirInstId d_term_id = fn->blocks.data[best_d].insts.data[d_last];
            uint32_t dln = fn->insts.data[d_term_id].src_line;
            uint32_t dlc = fn->insts.data[d_term_id].loc_idx;

            PirBlockId body_blk  = pir_fn_new_block(mod, fn, "exc_body", dln);
            PirBlockId catch_blk = pir_fn_new_block(mod, fn, "exc_catch", dln);

            fn->blocks.data[best_d].insts.len = d_last;
            PIR_VEC_PUSH(&fn->blocks.data[body_blk].insts, d_term_id);

            /* Emit single push + setjmp + br in best_d. */
            PirInstIdVec *dv = &fn->blocks.data[best_d].insts;
            PirValueId ah    = exc_emit_addr(mod, fn, best_d, dv, EXC_HEAD_NAME, dln, dlc);
            PirValueId lprev = pir_lower_emit_load(mod, fn, best_d, dv, tptr, ah, ptr_al, 0u, dln, dlc, PIR_INVALID_ID);
            pir_lower_emit_store(mod, fn, dv, tptr, pir_op_val(lprev, tptr), exc_frame, ptr_al, 0u, dln, dlc);
            pir_lower_emit_store(mod, fn, dv, tptr, pir_op_val(exc_frame, tptr), ah, ptr_al, 0u, dln, dlc);
            PirValueId jb = pir_emit_ptr_add_const(mod, fn, best_d, dv, exc_frame, 2u * pb, target, dln, dlc);

            PirInst sj = pir_make_inst(PIR_OP_CALL, ti32, dln, dlc);
            sj.flags = PIR_FLAG_NOUNWIND; sj.operand_count = 2u; sj.operands = pir_alloc_ops(mod, 2u);
            sj.operands[0] = pir_op_sym_func(mod->funcs.data[setjmp_id].name, setjmp_id);
            sj.operands[1] = pir_op_val(jb, tptr);
            sj.results[0]  = pir_fn_new_val(mod, fn, "esj", ti32, best_d, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, dv, sj);

            PirValueId cmp = pir_lower_emit_bin(mod, fn, best_d, dv, PIR_OP_CMP_NE, ti32, 0u,
                                                pir_op_val(sj.results[0], ti32),
                                                pir_op_imm_i(0u, false, ti32), dln, dlc, PIR_INVALID_ID);
            pir_lower_emit_br(mod, fn, dv, pir_op_val(cmp, ti8), catch_blk, body_blk, dln, dlc);

            /* Emit catch_blk: pop frame, load exn, jump to rep_uw. */
            PirInstIdVec *kb = &fn->blocks.data[catch_blk].insts;
            pir_lower_emit_store(mod, fn, kb, tptr, pir_op_val(lprev, tptr), ah, ptr_al, 0u, dln, dlc);
            emit_catch_load_exn_jmp(mod, target, fn, catch_blk, kb, exc_frame, &rep_uw, dln, dlc);

            /* Lower body_blk and every block u in S \ {best_d}. */
            exc_lower_coalesced_block(mod, target, fn, body_blk, ah, lprev,
                                      resume_id, orig_blocks, in_S);
            for (uint32_t b = 0u; b < orig_blocks; ++b) {
                if (in_S[b] && b != best_d) {
                    exc_lower_coalesced_block(mod, target, fn, b, ah, lprev,
                                              resume_id, orig_blocks, in_S);
                }
            }
        }
    }

    free(cand_doms);
    free(queue);
    free(in_catch);
    free(in_S);
    free(in_group);
    free(prev_lpad);
    free(claimed);
    free(blk_depth);
    free(inv_grp);
    free(inv_blks);
    pir_loops_destroy(&loops);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
}

static bool lower_exceptions_shadow_stack(PirModule *mod, const PirTargetSpec *target,
                                          PirDiag *diag) {
    (void)diag;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti32   = pir_type_scalar(PIR_SCALAR_I32);
    PirType ti8    = pir_type_scalar(PIR_SCALAR_I8);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    uint32_t pb     = target->ptr_bytes;
    uint32_t ptr_al = pir_target_ptr_align(target);

    PirFuncId setjmp_id = PIR_INVALID_ID;
    PirFuncId resume_id = PIR_INVALID_ID;
    exc_prepare_runtime(mod, &setjmp_id, &resume_id);

    uint32_t orig_funcs = mod->funcs.len;
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;

        /* Check if this function needs a shadow-stack frame in entry block. */
        uint32_t n_throwing = 0u;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) continue;
            if (invoke_is_throwing(mod, &fn->insts.data[blk->insts.data[blk->insts.len - 1u]])) {
                n_throwing++;
            }
        }

        PirValueId exc_frame = PIR_INVALID_ID;
        if (n_throwing > 0u) {
            /* Prepend one frame slot { prev: ptr, exn: ptr, jmp_buf } to blocks[0]. */
            uint64_t jb_sz = exc_jmpbuf_bytes(target);
            uint32_t al_align = (target->arch == PIR_ARCH_AVR) ? 1u
                              : pir_arch_is_mcu16(target->arch) ? 2u : 16u;
            PirInstIdVec entry_al = {0};
            exc_frame = pir_fn_emit_entry_alloca(mod, fn, "exc_fr", 2u * pb + jb_sz, al_align,
                                                 fn->src_line, 0u, &entry_al);
            pir_fn_prepend_entry_insts(fn, &entry_al);
        }

        uint32_t orig_blocks = fn->blocks.len;
        uint8_t *handled_blk = NULL;
        if (n_throwing >= 2u && orig_blocks > 0u) {
            handled_blk = (uint8_t *)calloc(orig_blocks, 1u);
            if (!handled_blk) abort();
            coalesce_shadow_stack_regions(mod, target, fn, exc_frame,
                                          setjmp_id, resume_id,
                                          orig_blocks, handled_blk);
        }

        for (uint32_t b = 0u; b < orig_blocks; ++b) {
            if (handled_blk && handled_blk[b]) continue;
            if (fn->blocks.data[b].insts.len == 0u) continue;
            uint32_t last_idx = fn->blocks.data[b].insts.len - 1u;
            PirInstId term_id = fn->blocks.data[b].insts.data[last_idx];
            PirInst copy      = fn->insts.data[term_id];
            uint32_t ln = copy.src_line, lc = copy.loc_idx;

            if (copy.op == PIR_OP_RESUME) {
                fn->blocks.data[b].insts.len = last_idx;
                emit_resume_lower(mod, fn, &fn->blocks.data[b].insts, resume_id, copy.operands[0], ln, lc);
                continue;
            }
            if (copy.op != PIR_OP_INVOKE && copy.op != PIR_OP_INVOKE_INDIRECT) continue;

            bool is_nw = false;
            PirType ret_ty = tvoid;
            const PirType *ret_types = NULL;
            uint32_t ret_cnt = 0u;
            invoke_get_sig(mod, &copy, &is_nw, &ret_ty, &ret_types, &ret_cnt);

            /* Remove the invoke terminator from block b. */
            fn->blocks.data[b].insts.len = last_idx;

            if (is_nw) {
                emit_invoke_call_jmp(mod, fn, b, &fn->blocks.data[b].insts, &copy,
                                     ret_ty, ret_types, ret_cnt, true, 0u);
                continue;
            }

            /* Shadow-stack lowering: push frame, setjmp, branch to call vs catch. */
            PirBlockId call_blk  = pir_fn_new_block(mod, fn, "exc_call", ln);
            PirBlockId catch_blk = pir_fn_new_block(mod, fn, "exc_catch", ln);

            PirInstIdVec *cur = &fn->blocks.data[b].insts;
            PirValueId ah    = exc_emit_addr(mod, fn, b, cur, EXC_HEAD_NAME, ln, lc);
            PirValueId lprev = pir_lower_emit_load(mod, fn, b, cur, tptr, ah, ptr_al, 0u, ln, lc, PIR_INVALID_ID);
            pir_lower_emit_store(mod, fn, cur, tptr, pir_op_val(lprev, tptr), exc_frame, ptr_al, 0u, ln, lc);
            pir_lower_emit_store(mod, fn, cur, tptr, pir_op_val(exc_frame, tptr), ah, ptr_al, 0u, ln, lc);
            PirValueId jb = pir_emit_ptr_add_const(mod, fn, b, cur, exc_frame, 2u * pb, target, ln, lc);

            PirInst sj = pir_make_inst(PIR_OP_CALL, ti32, ln, lc);
            sj.flags = PIR_FLAG_NOUNWIND; sj.operand_count = 2u; sj.operands = pir_alloc_ops(mod, 2u);
            sj.operands[0] = pir_op_sym_func(mod->funcs.data[setjmp_id].name, setjmp_id);
            sj.operands[1] = pir_op_val(jb, tptr);
            sj.results[0]  = pir_fn_new_val(mod, fn, "esj", ti32, b, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, cur, sj);

            PirValueId cmp = pir_lower_emit_bin(mod, fn, b, cur, PIR_OP_CMP_NE, ti32, 0u,
                                                pir_op_val(sj.results[0], ti32),
                                                pir_op_imm_i(0u, false, ti32), ln, lc, PIR_INVALID_ID);
            pir_lower_emit_br(mod, fn, cur, pir_op_val(cmp, ti8), catch_blk, call_blk, ln, lc);

            /* .exc_call: call callee, pop frame, jmp .ok(...) */
            PirInstIdVec *cb = &fn->blocks.data[call_blk].insts;
            bool is_ind   = (copy.op == PIR_OP_INVOKE_INDIRECT);
            bool need_ret = (ret_cnt > 0u) && target_uses_kind(&copy.targets[0], PIR_OPER_INVOKE_RET);
            PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
            call.sig_id        = copy.sig_id;
            call.operand_count = copy.operand_count;
            call.operands      = copy.operands;
            if (need_ret) {
                bind_invoke_call_results(mod, fn, call_blk, &call, ret_ty, ret_types, ret_cnt);
            }
            pir_fn_append_inst(fn, cb, call);
            pir_lower_emit_store(mod, fn, cb, tptr, pir_op_val(lprev, tptr), ah, ptr_al, 0u, ln, lc);
            pir_lower_emit_jmp_target(fn, cb,
                                      clone_target_replace_rets(mod, &copy.targets[0],
                                                                &call, ret_ty, ret_types, ret_cnt),
                                      ln, lc);

            /* .exc_catch: pop frame, load frame.exn, jmp .catch(...) */
            PirInstIdVec *kb = &fn->blocks.data[catch_blk].insts;
            pir_lower_emit_store(mod, fn, kb, tptr, pir_op_val(lprev, tptr), ah, ptr_al, 0u, ln, lc);
            emit_catch_load_exn_jmp(mod, target, fn, catch_blk, kb, exc_frame, &copy.targets[1], ln, lc);
        }
        free(handled_blk);
    }
    return true;
}

static void tw_mark_non_dom_op(const PirFunction *fn, const PirDom *dom, PirBlockId use_blk,
                               uint32_t orig_vals, const PirOperand *op, uint8_t *needs_spill) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= orig_vals) return;
    PirBlockId def_blk = fn->values.data[op->u.val].def_block;
    if (def_blk == PIR_INVALID_ID || def_blk == 0u || def_blk == use_blk) return;
    if (!pir_dom_dominates(dom, def_blk, use_blk)) {
        needs_spill[op->u.val] = 1u;
    }
}

static void tw_collect_op(const PirFunction *fn, const PirDom *dom, PirBlockId u,
                          uint32_t orig_vals, const uint8_t *needs_spill,
                          const PirOperand *op, PirValueId *reload_map, PirValueIdVec *uniq_vals) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= orig_vals || !needs_spill[op->u.val]) return;
    PirBlockId d = fn->values.data[op->u.val].def_block;
    if (d != PIR_INVALID_ID && d != 0u && d != u && !pir_dom_dominates(dom, d, u) &&
        reload_map[op->u.val] == PIR_INVALID_ID) {
        reload_map[op->u.val] = op->u.val; /* mark queued */
        PIR_VEC_PUSH(uniq_vals, op->u.val);
    }
}

static void tw_collect_block_non_dom(PirFunction *fn, const PirDom *dom, PirBlockId u,
                                     uint32_t orig_vals, const uint8_t *needs_spill,
                                     PirValueId *reload_map, PirValueIdVec *uniq_vals) {
    const PirInstIdVec *bi = &fn->blocks.data[u].insts;
    for (uint32_t j = 0u; j < bi->len; ++j) {
        PirInst *ins = &fn->insts.data[bi->data[j]];
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            tw_collect_op(fn, dom, u, orig_vals, needs_spill, &ins->operands[k], reload_map, uniq_vals);
        }
        uint32_t nt = pir_inst_target_count(ins);
        for (uint32_t t = 0u; t < nt; ++t) {
            const PirBranchTarget *bt = pir_inst_target(ins, t);
            for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                tw_collect_op(fn, dom, u, orig_vals, needs_spill, &bt->args[k], reload_map, uniq_vals);
            }
        }
    }
}

static void tw_rewrite_block_ops(PirFunction *fn, PirBlockId u, uint32_t orig_vals,
                                 const PirValueId *reload_map) {
    const PirInstIdVec *bi = &fn->blocks.data[u].insts;
    for (uint32_t j = 0u; j < bi->len; ++j) {
        PirInst *ins = &fn->insts.data[bi->data[j]];
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            PirOperand *op = &ins->operands[k];
            if (op->kind == PIR_OPER_VAL && op->u.val < orig_vals &&
                reload_map[op->u.val] != PIR_INVALID_ID) {
                op->u.val = reload_map[op->u.val];
            }
        }
        uint32_t nt = pir_inst_target_count(ins);
        for (uint32_t t = 0u; t < nt; ++t) {
            PirBranchTarget *bt = pir_inst_target(ins, t);
            for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                PirOperand *op = &bt->args[k];
                if (op->kind == PIR_OPER_VAL && op->u.val < orig_vals &&
                    reload_map[op->u.val] != PIR_INVALID_ID) {
                    op->u.val = reload_map[op->u.val];
                }
            }
        }
    }
}

/* After table-unwind splits block 0 with a dispatch switch directly to landing pads,
 * SSA values defined outside block 0 no longer statically dominate uses reachable from
 * landing pads. Spill any such non-dominated value into an entry alloca at its def and
 * reload it at the start of each non-dominated using block. */
static void repair_table_unwind_dominance(PirModule *mod, const PirTargetSpec *target,
                                          PirFunction *fn) {
    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    uint32_t orig_vals = fn->values.len;
    uint8_t *needs_spill = (uint8_t *)calloc(orig_vals + 1u, 1u);
    if (!needs_spill) abort();

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirInstIdVec *bi = &fn->blocks.data[b].insts;
        for (uint32_t j = 0u; j < bi->len; ++j) {
            PirInst *ins = &fn->insts.data[bi->data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                tw_mark_non_dom_op(fn, &dom, b, orig_vals, &ins->operands[k], needs_spill);
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t t = 0u; t < nt; ++t) {
                const PirBranchTarget *bt = pir_inst_target(ins, t);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    tw_mark_non_dom_op(fn, &dom, b, orig_vals, &bt->args[k], needs_spill);
                }
            }
        }
    }

    bool any = false;
    for (uint32_t v = 0u; v < orig_vals; ++v) {
        if (needs_spill[v]) { any = true; break; }
    }
    if (!any) {
        free(needs_spill);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        return;
    }

    PirValueId *spill_slot  = (PirValueId *)malloc((orig_vals + 1u) * sizeof(PirValueId));
    uint32_t   *spill_align = (uint32_t *)calloc(orig_vals + 1u, sizeof(uint32_t));
    PirValueId *reload_map  = (PirValueId *)malloc((orig_vals + 1u) * sizeof(PirValueId));
    if (!spill_slot || !spill_align || !reload_map) abort();
    for (uint32_t v = 0u; v < orig_vals; ++v) {
        spill_slot[v] = PIR_INVALID_ID;
        reload_map[v] = PIR_INVALID_ID;
    }

    /* 1. Emit entry allocas in block 0 for all spilled values. */
    PirInstIdVec new_allocas = {0};
    for (uint32_t v = 0u; v < orig_vals; ++v) {
        if (!needs_spill[v]) continue;
        PirType vt = fn->values.data[v].type;
        PirTypeLayout ly = pir_type_layout(mod, target, vt);
        uint64_t sz = (ly.size > 0u) ? ly.size : 1u;
        uint32_t al = (ly.align > 0u) ? ly.align : 1u;
        spill_slot[v]  = pir_fn_emit_entry_alloca(mod, fn, "tw_dom", sz, al,
                                                  fn->src_line, 0u, &new_allocas);
        spill_align[v] = al;
    }
    pir_fn_prepend_entry_insts(fn, &new_allocas);

    /* 2. Store each spilled value right after its definition in its defining block. */
    for (uint32_t d = 1u; d < fn->blocks.len; ++d) {
        bool has_def = false;
        for (uint32_t p = 0u; p < fn->blocks.data[d].params.len; ++p) {
            PirValueId pv = fn->blocks.data[d].params.data[p];
            if (pv < orig_vals && needs_spill[pv]) { has_def = true; break; }
        }
        if (!has_def) {
            const PirInstIdVec *di = &fn->blocks.data[d].insts;
            for (uint32_t j = 0u; j < di->len && !has_def; ++j) {
                const PirInst *ins = &fn->insts.data[di->data[j]];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv < orig_vals && needs_spill[rv]) { has_def = true; break; }
                }
            }
        }
        if (!has_def) continue;

        PirInstIdVec out = {0};
        uint32_t bln = fn->blocks.data[d].src_line;
        for (uint32_t p = 0u; p < fn->blocks.data[d].params.len; ++p) {
            PirValueId pv = fn->blocks.data[d].params.data[p];
            if (pv < orig_vals && needs_spill[pv]) {
                PirType vt = fn->values.data[pv].type;
                pir_lower_emit_store(mod, fn, &out, vt, pir_op_val(pv, vt),
                                     spill_slot[pv], spill_align[pv], 0u, bln, 0u);
            }
        }
        uint32_t old_len = fn->blocks.data[d].insts.len;
        for (uint32_t j = 0u; j < old_len; ++j) {
            PirInstId iid = fn->blocks.data[d].insts.data[j];
            PIR_VEC_PUSH(&out, iid);
            PirInst ins_copy = fn->insts.data[iid];
            uint32_t rc = pir_inst_result_count(&ins_copy);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(&ins_copy, r);
                if (rv < orig_vals && needs_spill[rv]) {
                    PirType vt = fn->values.data[rv].type;
                    pir_lower_emit_store(mod, fn, &out, vt, pir_op_val(rv, vt),
                                         spill_slot[rv], spill_align[rv], 0u,
                                         ins_copy.src_line, ins_copy.loc_idx);
                }
            }
        }
        PIR_VEC_FREE(&fn->blocks.data[d].insts);
        fn->blocks.data[d].insts = out;
    }

    /* 3. Reload each non-dominated spilled value at the start of each using block. */
    PirValueIdVec uniq_vals = {0};
    for (uint32_t u = 0u; u < fn->blocks.len; ++u) {
        uniq_vals.len = 0u;
        tw_collect_block_non_dom(fn, &dom, u, orig_vals, needs_spill, reload_map, &uniq_vals);
        if (uniq_vals.len == 0u) continue;

        PirInstIdVec prefix = {0};
        uint32_t uln = fn->blocks.data[u].src_line;
        for (uint32_t k = 0u; k < uniq_vals.len; ++k) {
            PirValueId v = uniq_vals.data[k];
            PirType vt = fn->values.data[v].type;
            PirValueId rlv = pir_lower_emit_load(mod, fn, u, &prefix, vt,
                                                 spill_slot[v], spill_align[v], 0u,
                                                 uln, 0u, PIR_INVALID_ID);
            reload_map[v] = rlv;
        }
        tw_rewrite_block_ops(fn, u, orig_vals, reload_map);
        for (uint32_t k = 0u; k < uniq_vals.len; ++k) {
            reload_map[uniq_vals.data[k]] = PIR_INVALID_ID;
        }

        PirInstIdVec combined = {0};
        for (uint32_t k = 0u; k < prefix.len; ++k) PIR_VEC_PUSH(&combined, prefix.data[k]);
        for (uint32_t k = 0u; k < fn->blocks.data[u].insts.len; ++k) {
            PIR_VEC_PUSH(&combined, fn->blocks.data[u].insts.data[k]);
        }
        PIR_VEC_FREE(&prefix);
        PIR_VEC_FREE(&fn->blocks.data[u].insts);
        fn->blocks.data[u].insts = combined;
    }
    PIR_VEC_FREE(&uniq_vals);

    free(reload_map);
    free(spill_align);
    free(spill_slot);
    free(needs_spill);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
}

static bool lower_exceptions_table(PirModule *mod, const PirTargetSpec *target,
                                   PirDiag *diag) {
    (void)diag;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti32   = pir_type_scalar(PIR_SCALAR_I32);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t pb    = target->ptr_bytes;

    PirFuncId setjmp_id = PIR_INVALID_ID;
    PirFuncId resume_id = PIR_INVALID_ID;
    exc_prepare_runtime(mod, &setjmp_id, &resume_id);

    uint32_t orig_funcs = mod->funcs.len;
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->blocks.len == 0u) continue;

        /* Count throwing invoke sites in this function. */
        uint32_t n_sites = 0u;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) continue;
            if (invoke_is_throwing(mod, &fn->insts.data[blk->insts.data[blk->insts.len - 1u]])) {
                n_sites++;
            }
        }

        /* First handle resume and nounwind invokes in functions with 0 throwing invokes. */
        if (n_sites == 0u) {
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                PirInstIdVec *bi = &fn->blocks.data[b].insts;
                if (bi->len == 0u) continue;
                PirInst copy = fn->insts.data[bi->data[bi->len - 1u]];
                if (copy.op == PIR_OP_RESUME) {
                    bi->len--;
                    emit_resume_lower(mod, fn, bi, resume_id, copy.operands[0], copy.src_line, copy.loc_idx);
                } else if (copy.op == PIR_OP_INVOKE || copy.op == PIR_OP_INVOKE_INDIRECT) {
                    bool is_nw = false;
                    PirType ret_ty = tvoid;
                    const PirType *ret_types = NULL;
                    uint32_t ret_cnt = 0u;
                    invoke_get_sig(mod, &copy, &is_nw, &ret_ty, &ret_types, &ret_cnt);
                    bi->len--;
                    emit_invoke_call_jmp(mod, fn, b, bi, &copy, ret_ty, ret_types, ret_cnt, is_nw, 0u);
                }
            }
            continue;
        }

        /* Declare internal-emitted LSDA symbol @__pir_lsda_<fi> for PC-range table lookup. */
        char lsda_buf[40];
        snprintf(lsda_buf, sizeof(lsda_buf), "__pir_lsda_%u", fi);
        const char *lsda_name = pir_arena_strdup(&mod->arena, lsda_buf);
        PirGlobal lg;
        memset(&lg, 0, sizeof(lg));
        lg.name        = lsda_name;
        lg.linkage     = PIR_LINK_EXTERN;
        lg.seg         = PIR_GSEG_RODATA;
        lg.align       = 4u;
        lg.has_type    = true;
        lg.type        = pir_type_scalar(PIR_SCALAR_I32);
        lg.dbg_id      = PIR_INVALID_ID;
        PIR_VEC_PUSH(&mod->globals, lg);

        /* Split original entry block 0: keep static allocas in block 0, move body to body_blk. */
        PirBlockId body_blk = pir_fn_new_block(mod, fn, "tw_body", fn->src_line);
        PirInstIdVec entry_allocas = { NULL, 0u, 0u };
        PirInstIdVec body_insts    = { NULL, 0u, 0u };
        for (uint32_t j = 0u; j < fn->blocks.data[0].insts.len; ++j) {
            PirInstId iid = fn->blocks.data[0].insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_ALLOCA_PTR) {
                PIR_VEC_PUSH(&entry_allocas, iid);
            } else {
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv < fn->values.len) fn->values.data[rv].def_block = body_blk;
                }
                PIR_VEC_PUSH(&body_insts, iid);
            }
        }
        PIR_VEC_FREE(&fn->blocks.data[0].insts);
        fn->blocks.data[0].insts        = entry_allocas;
        fn->blocks.data[body_blk].insts = body_insts;

        /* Allocate table exception frame in entry block 0:
         * [0]=prev|1, [pb]=exn, [2*pb]=jmp_buf(jb_sz), [2*pb+jb_sz]=lsda_ptr */
        PirInstIdVec *eb = &fn->blocks.data[0].insts;
        uint32_t fline = fn->src_line;
        uint64_t jb_sz = exc_jmpbuf_bytes(target);
        PirValueId exc_frame = pir_fn_emit_entry_alloca(mod, fn, "tw_frm",
                                                        2u * (uint64_t)pb + jb_sz + (uint64_t)pb,
                                                        16u, fline, 0u, eb);

        /* Collect landing-pad switch cases as we rewrite each throwing invoke. */
        PirSwitchCase *cases = PIR_ARENA_NEW_ARRAY(&mod->arena, PirSwitchCase, n_sites);
        uint32_t site_idx = 0u;
        uint32_t orig_blocks = fn->blocks.len;

        /* First load old_head at entry (we'll finish entry block right after spilling unwind args). */
        PirValueId ah0   = exc_emit_addr(mod, fn, 0u, eb, EXC_HEAD_NAME, fline, 0u);
        PirValueId old_h = pir_lower_emit_load(mod, fn, 0u, eb, tptr, ah0, pb, 0u, fline, 0u, PIR_INVALID_ID);
        PirInstIdVec spill_allocas = {0};

        /* Rewrite all blocks (starting from 1, since block 0 is entry setup). */
        for (uint32_t b = 1u; b < orig_blocks; ++b) {
            PirInstIdVec *bi = &fn->blocks.data[b].insts;
            if (bi->len == 0u) continue;
            PirInstId tid = bi->data[bi->len - 1u];
            PirInst copy = fn->insts.data[tid];
            uint32_t ln = copy.src_line, lc = copy.loc_idx;

            if (copy.op == PIR_OP_RET || copy.op == PIR_OP_TAILCALL ||
                copy.op == PIR_OP_TAILCALL_INDIRECT) {
                bi->len--;
                if (copy.op == PIR_OP_TAILCALL || copy.op == PIR_OP_TAILCALL_INDIRECT) {
                    /* Convert tailcall to call + pop + ret so frame stays popped cleanly. */
                    bool is_ind = (copy.op == PIR_OP_TAILCALL_INDIRECT);
                    uint32_t fn_rc = pir_ret_list_count(fn->ret_type, fn->ret_count);
                    PirInst cl = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL,
                                               fn_rc > 0u ? fn->ret_type : tvoid, ln, lc);
                    cl.sig_id = copy.sig_id; cl.operand_count = copy.operand_count;
                    cl.operands = copy.operands;
                    bind_invoke_call_results(mod, fn, b, &cl, fn->ret_type, fn->ret_types, fn_rc);
                    pir_fn_append_inst(fn, bi, cl);
                    copy = pir_make_inst(PIR_OP_RET, fn_rc > 0u ? fn->ret_type : tvoid, ln, lc);
                    if (fn_rc > 0u) {
                        copy.operand_count = fn_rc;
                        copy.operands = pir_alloc_ops(mod, fn_rc);
                        for (uint32_t r = 0u; r < fn_rc; ++r) {
                            copy.operands[r] = pir_op_val(pir_inst_result(&cl, r),
                                                          pir_ret_list_type(fn->ret_type, fn->ret_types, fn_rc, r));
                        }
                    }
                }
                /* Restore __pir_exc_head = old_head (idempotent even after catch). */
                PirValueId ah = exc_emit_addr(mod, fn, b, bi, EXC_HEAD_NAME, ln, lc);
                pir_lower_emit_store(mod, fn, bi, tptr, pir_op_val(old_h, tptr), ah, pb, 0u, ln, lc);
                pir_fn_append_inst(fn, bi, copy);
                continue;
            }

            if (copy.op == PIR_OP_RESUME) {
                bi->len--;
                emit_resume_lower(mod, fn, bi, resume_id, copy.operands[0], ln, lc);
                continue;
            }
            if (copy.op != PIR_OP_INVOKE && copy.op != PIR_OP_INVOKE_INDIRECT) continue;

            bool is_nw = false;
            PirType ret_ty = tvoid;
            const PirType *ret_types = NULL;
            uint32_t ret_cnt = 0u;
            invoke_get_sig(mod, &copy, &is_nw, &ret_ty, &ret_types, &ret_cnt);

            bi->len--;
            if (is_nw) {
                emit_invoke_call_jmp(mod, fn, b, bi, &copy, ret_ty, ret_types, ret_cnt, true, 0u);
                continue;
            }

            /* Table-unwound invoke: ZERO overhead on happy path (plain tagged call + jmp)! */
            uint32_t lpad_id = ++site_idx;
            PirBlockId lpad_blk = pir_fn_new_block(mod, fn, "tw_lp", ln);
            bi = &fn->blocks.data[b].insts;

            /* Spill any non-entry SSA values passed to the unwind target into entry allocas. */
            PirBranchTarget lpad_bt = copy.targets[1];
            if (lpad_bt.arg_count > 0u) {
                lpad_bt.args = pir_alloc_ops(mod, lpad_bt.arg_count);
                for (uint32_t k = 0u; k < lpad_bt.arg_count; ++k) {
                    PirOperand ao = copy.targets[1].args[k];
                    if (ao.kind == PIR_OPER_VAL && ao.u.val < fn->values.len &&
                        fn->values.data[ao.u.val].def_block != PIR_INVALID_ID) {
                        PirType vt = fn->values.data[ao.u.val].type;
                        PirTypeLayout ly = pir_type_layout(mod, target, vt);
                        uint32_t sp_al = ly.align > 0u ? ly.align : 1u;
                        PirValueId spv = pir_fn_emit_entry_alloca(mod, fn, "tw_sp", ly.size, sp_al,
                                                                  fline, 0u, &spill_allocas);
                        pir_lower_emit_store(mod, fn, bi, vt, ao, spv, sp_al, 0u, ln, lc);
                        PirValueId rlv = pir_lower_emit_load(mod, fn, lpad_blk, &fn->blocks.data[lpad_blk].insts,
                                                             vt, spv, sp_al, 0u, ln, lc, PIR_INVALID_ID);
                        lpad_bt.args[k] = pir_op_val(rlv, vt);
                    } else {
                        lpad_bt.args[k] = ao;
                    }
                }
            }

            /* Hot path: single tagged call + jmp .then */
            emit_invoke_call_jmp(mod, fn, b, bi, &copy, ret_ty, ret_types, ret_cnt, false, lpad_id);

            /* Landing pad block: load exn from frame+pb and jump to unwind block. */
            emit_catch_load_exn_jmp(mod, target, fn, lpad_blk, &fn->blocks.data[lpad_blk].insts,
                                    exc_frame, &lpad_bt, ln, lc);

            memset(&cases[lpad_id - 1u], 0, sizeof(PirSwitchCase));
            cases[lpad_id - 1u].lo_lo         = (uint64_t)lpad_id;
            cases[lpad_id - 1u].target.target = lpad_blk;
        }

        /* Prepend unwind spill allocas at start of entry block 0 before non-alloca setup insts. */
        pir_fn_prepend_entry_insts(fn, &spill_allocas);

        /* Complete entry block 0: tag prev|1, store lsda ptr, push frame, single setjmp, switch! */
        eb = &fn->blocks.data[0].insts;
        PirValueId p2i = pir_lower_emit_un(mod, fn, 0u, eb, PIR_OP_PTRTOINT, idx_ty,
                                           pir_op_val(old_h, tptr), fline, 0u, PIR_INVALID_ID);
        PirValueId tag = pir_lower_emit_bin(mod, fn, 0u, eb, PIR_OP_OR, idx_ty, 0u,
                                            pir_op_val(p2i, idx_ty), pir_op_imm_i(1u, false, idx_ty),
                                            fline, 0u, PIR_INVALID_ID);
        PirValueId i2p = pir_lower_emit_un(mod, fn, 0u, eb, PIR_OP_INTTOPTR, tptr,
                                           pir_op_val(tag, idx_ty), fline, 0u, PIR_INVALID_ID);
        pir_lower_emit_store(mod, fn, eb, tptr, pir_op_val(i2p, tptr), exc_frame, pb, 0u, fline, 0u);

        PirValueId lsda_p = pir_emit_ptr_add_const(mod, fn, 0u, eb, exc_frame,
                                                   2u * (uint64_t)pb + jb_sz, target, fline, 0u);
        PirValueId alsda  = exc_emit_addr(mod, fn, 0u, eb, lsda_name, fline, 0u);
        pir_lower_emit_store(mod, fn, eb, tptr, pir_op_val(alsda, tptr), lsda_p, pb, 0u, fline, 0u);
        pir_lower_emit_store(mod, fn, eb, tptr, pir_op_val(exc_frame, tptr), ah0, pb, 0u, fline, 0u);

        PirValueId jb = pir_emit_ptr_add_const(mod, fn, 0u, eb, exc_frame,
                                               2u * (uint64_t)pb, target, fline, 0u);
        PirInst sj = pir_make_inst(PIR_OP_CALL, ti32, fline, 0u);
        sj.operand_count = 2u; sj.operands = pir_alloc_ops(mod, 2u);
        sj.operands[0] = pir_op_sym_func(mod->funcs.data[setjmp_id].name, setjmp_id);
        sj.operands[1] = pir_op_val(jb, tptr);
        sj.results[0]  = pir_fn_new_val(mod, fn, "tw_rc", ti32, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, sj);

        PirInst sw = pir_make_inst(PIR_OP_SWITCH, ti32, fline, 0u);
        sw.operand_count = 1u; sw.operands = pir_alloc_ops(mod, 1u);
        sw.operands[0] = pir_op_val(sj.results[0], ti32);
        sw.targets[0].target = body_blk;
        sw.switch_cases = cases;
        sw.switch_case_count = site_idx;
        pir_fn_append_inst(fn, eb, sw);

        repair_table_unwind_dominance(mod, target, fn);
    }
    return true;
}

/* Optimistic fixed-point reachable-block nounwind inference run before EH lowering.
 * Proves non-interposable defined functions (internal/hidden linkage, or non-weak on
 * bare-metal OS_NONE) nounwind when no reachable block can execute `resume` or a
 * throwing call/tailcall (including mutually recursive non-throwing cycles). */
static void exc_infer_nounwind(PirModule *mod, const PirTargetSpec *target) {
    uint32_t nf = mod->funcs.len;
    if (nf == 0u) return;

    /* Skip inference if no invoke exists anywhere in the module. */
    bool any_invoke = false;
    for (uint32_t fi = 0u; fi < nf && !any_invoke; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t b = 0u; b < fn->blocks.len && !any_invoke; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) continue;
            PirOpcode op = fn->insts.data[blk->insts.data[blk->insts.len - 1u]].op;
            if (op == PIR_OP_INVOKE || op == PIR_OP_INVOKE_INDIRECT) any_invoke = true;
        }
    }
    if (!any_invoke) return;

    uint32_t max_blks = 0u;
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].blocks.len > max_blks) {
            max_blks = mod->funcs.data[fi].blocks.len;
        }
    }
    if (max_blks == 0u) return;

    uint8_t    *cand_nw = (uint8_t *)calloc(nf, 1u);
    uint8_t    *reach   = (uint8_t *)malloc(max_blks);
    PirBlockId *queue   = (PirBlockId *)malloc(max_blks * sizeof(PirBlockId));
    if (!cand_nw || !reach || !queue) {
        free(cand_nw);
        free(reach);
        free(queue);
        return;
    }

    bool bare_metal = (target && target->os == PIR_OS_BAREMETAL);
    for (uint32_t fi = 0u; fi < nf; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if ((fn->attrs & PIR_FATTR_NOUNWIND) != 0u) {
            cand_nw[fi] = 1u;
            continue;
        }
        if (!fn->is_defined || fn->blocks.len == 0u || fn->naked_asm != NULL) continue;
        bool non_interposable = (fn->linkage == PIR_LINK_INTERNAL ||
                                 fn->linkage == PIR_LINK_HIDDEN) ||
                                (bare_metal && fn->linkage != PIR_LINK_WEAK);
        if (non_interposable) {
            cand_nw[fi] = 1u;
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t fi = 0u; fi < nf; ++fi) {
            if (!cand_nw[fi]) continue;
            const PirFunction *fn = &mod->funcs.data[fi];
            if ((fn->attrs & PIR_FATTR_NOUNWIND) != 0u) continue;
            if (!fn->is_defined || fn->blocks.len == 0u) {
                cand_nw[fi] = 0u;
                changed = true;
                continue;
            }

            uint32_t nb = fn->blocks.len;
            memset(reach, 0, nb);
            uint32_t qh = 0u, qt = 0u;
            reach[0] = 1u;
            queue[qt++] = 0u;

            bool can_throw = false;
            while (qh < qt && !can_throw) {
                PirBlockId bid = queue[qh++];
                const PirBlock *blk = &fn->blocks.data[bid];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if (ins->op == PIR_OP_RESUME) {
                        can_throw = true;
                        break;
                    }
                    if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) {
                        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) continue;
                        bool call_nw = false;
                        if (ins->sig_id < mod->sigs.len &&
                            (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
                            call_nw = true;
                        }
                        if (!call_nw && ins->operand_count > 0u &&
                            ins->operands[0].kind == PIR_OPER_SYM &&
                            ins->operands[0].u.sym.id < nf) {
                            PirFuncId cid = ins->operands[0].u.sym.id;
                            if (cand_nw[cid]) {
                                call_nw = true;
                            }
                        }
                        if (!call_nw) {
                            can_throw = true;
                            break;
                        }
                    } else if (ins->op == PIR_OP_CALL_INDIRECT ||
                               ins->op == PIR_OP_TAILCALL_INDIRECT) {
                        if ((ins->flags & PIR_FLAG_NOUNWIND) != 0u) continue;
                        bool call_nw = (ins->sig_id < mod->sigs.len &&
                                        (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u);
                        if (!call_nw) {
                            can_throw = true;
                            break;
                        }
                    }
                }
                if (can_throw || blk->insts.len == 0u) continue;

                PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(term);
                bool inv_nw = false;
                if (term->op == PIR_OP_INVOKE) {
                    if (term->sig_id < mod->sigs.len &&
                        (mod->sigs.data[term->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
                        inv_nw = true;
                    } else if (term->operand_count > 0u &&
                               term->operands[0].kind == PIR_OPER_SYM &&
                               term->operands[0].u.sym.id < nf &&
                               cand_nw[term->operands[0].u.sym.id]) {
                        inv_nw = true;
                    }
                } else if (term->op == PIR_OP_INVOKE_INDIRECT) {
                    if (term->sig_id < mod->sigs.len &&
                        (mod->sigs.data[term->sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u) {
                        inv_nw = true;
                    }
                }
                for (uint32_t t = 0u; t < nt; ++t) {
                    if (inv_nw && t == 1u) continue; /* unwind target unreachable for nounwind invoke */
                    PirBlockId succ = pir_inst_target(term, t)->target;
                    if (succ < nb && !reach[succ]) {
                        reach[succ] = 1u;
                        queue[qt++] = succ;
                    }
                }
            }

            if (can_throw) {
                cand_nw[fi] = 0u;
                changed = true;
            }
        }
    }

    for (uint32_t fi = 0u; fi < nf; ++fi) {
        if (cand_nw[fi] && mod->funcs.data[fi].is_defined) {
            mod->funcs.data[fi].attrs |= PIR_FATTR_NOUNWIND;
        }
    }

    free(cand_nw);
    free(reach);
    free(queue);
}

bool pir_lower_exceptions(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    exc_infer_nounwind(mod, target);
    PirExceptionLowerer lowerer = (target->caps.unwind_model == PIR_UNWIND_TABLE)
                                      ? lower_exceptions_table
                                      : lower_exceptions_shadow_stack;
    return lowerer(mod, target, diag);
}
