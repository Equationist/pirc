/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "lower/lower.h"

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

static PirBlockId add_block(PirModule *mod, PirFunction *fn, const char *pfx, uint32_t line) {
    char buf[48];
    PirBlockId bid = fn->blocks.len;
    snprintf(buf, sizeof(buf), "%s_%u", pfx, bid);
    PirBlock blk;
    memset(&blk, 0, sizeof(blk));
    blk.label    = pir_arena_strdup(&mod->arena, buf);
    blk.src_line = line;
    PIR_VEC_PUSH(&fn->blocks, blk);
    return bid;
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

static bool lower_exceptions_shadow_stack(PirModule *mod, const PirTargetSpec *target,
                                          PirDiag *diag) {
    (void)diag;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti32   = pir_type_scalar(PIR_SCALAR_I32);
    PirType ti8    = pir_type_scalar(PIR_SCALAR_I8);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t pb    = target->ptr_bytes;

    /* Scan whether any throwing invoke or resume exists. */
    bool any_throwing_invoke = false;
    bool any_resume          = false;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_INVOKE) {
                    uint32_t attrs = (ins->sig_id < mod->sigs.len)
                                     ? mod->sigs.data[ins->sig_id].attrs
                                     : mod->funcs.data[ins->operands[0].u.sym.id].attrs;
                    if (!(attrs & PIR_FATTR_NOUNWIND)) any_throwing_invoke = true;
                } else if (ins->op == PIR_OP_INVOKE_INDIRECT) {
                    const PirSigDef *sig = &mod->sigs.data[ins->sig_id];
                    if (!(sig->attrs & PIR_FATTR_NOUNWIND)) any_throwing_invoke = true;
                } else if (ins->op == PIR_OP_RESUME) {
                    any_resume = true;
                }
            }
        }
    }

    PirFuncId setjmp_id = PIR_INVALID_ID;
    PirFuncId resume_id = PIR_INVALID_ID;
    if (any_throwing_invoke) {
        ensure_exc_head_global(mod);
        PirType sj_p[1] = { tptr };
        setjmp_id = pir_ensure_extern_func(mod, SETJMP_NAME, sj_p, 1u, ti32);
    }
    if (any_resume) {
        PirType rs_p[1] = { tptr };
        resume_id = pir_ensure_extern_func(mod, RESUME_NAME, rs_p, 1u, tvoid);
        mod->funcs.data[resume_id].attrs = PIR_FATTR_NORETURN;
    }

    uint32_t orig_funcs = mod->funcs.len;
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;

        /* Check if this function needs a shadow-stack frame in entry block. */
        bool fn_needs_frame = false;
        for (uint32_t b = 0u; b < fn->blocks.len && !fn_needs_frame; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (term->op == PIR_OP_INVOKE &&
                !(((term->sig_id < mod->sigs.len) ? mod->sigs.data[term->sig_id].attrs
                                                  : mod->funcs.data[term->operands[0].u.sym.id].attrs) &
                  PIR_FATTR_NOUNWIND)) {
                fn_needs_frame = true;
            } else if (term->op == PIR_OP_INVOKE_INDIRECT &&
                       !(mod->sigs.data[term->sig_id].attrs & PIR_FATTR_NOUNWIND)) {
                fn_needs_frame = true;
            }
        }

        PirValueId exc_frame = PIR_INVALID_ID;
        if (fn_needs_frame) {
            /* Prepend one frame slot { prev: ptr, exn: ptr, jmp_buf } to blocks[0]. */
            uint64_t jb_sz = (target->arch == PIR_ARCH_AVR) ? 32u
                           : (target->arch == PIR_ARCH_MSP430 ||
                              target->arch == PIR_ARCH_PIC18 ||
                              target->arch == PIR_ARCH_PIC16 ||
                              target->arch == PIR_ARCH_I8051) ? 24u : 384u;
            PirInst al = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, fn->src_line, 0u);
            al.imm_u64    = 2u * pb + jb_sz;
            al.align      = (target->arch == PIR_ARCH_AVR) ? 1u
                          : (target->arch == PIR_ARCH_MSP430 ||
                             target->arch == PIR_ARCH_PIC18 ||
                             target->arch == PIR_ARCH_PIC16 ||
                             target->arch == PIR_ARCH_I8051) ? 2u : 16u;
            al.results[0] = pir_fn_new_val(mod, fn, "exc_fr", tptr, 0u, PIR_INVALID_ID, 0u);
            PirInstId aid = pir_fn_append_inst(fn, NULL, al);
            exc_frame     = al.results[0];

            PirInstIdVec new_entry = {0};
            PIR_VEC_PUSH(&new_entry, aid);
            for (uint32_t j = 0u; j < fn->blocks.data[0].insts.len; ++j) {
                PIR_VEC_PUSH(&new_entry, fn->blocks.data[0].insts.data[j]);
            }
            PIR_VEC_FREE(&fn->blocks.data[0].insts);
            fn->blocks.data[0].insts = new_entry;
        }

        uint32_t orig_blocks = fn->blocks.len;
        for (uint32_t b = 0u; b < orig_blocks; ++b) {
            if (fn->blocks.data[b].insts.len == 0u) continue;
            uint32_t last_idx = fn->blocks.data[b].insts.len - 1u;
            PirInstId term_id = fn->blocks.data[b].insts.data[last_idx];
            PirInst copy      = fn->insts.data[term_id];
            uint32_t ln = copy.src_line, lc = copy.loc_idx;

            if (copy.op == PIR_OP_RESUME) {
                fn->blocks.data[b].insts.len = last_idx;
                PirInst call = pir_make_inst(PIR_OP_CALL, tvoid, ln, lc);
                call.operand_count = 2u;
                call.operands      = pir_alloc_ops(mod, 2u);
                call.operands[0]   = pir_op_sym_func(mod->funcs.data[resume_id].name, resume_id);
                call.operands[1]   = copy.operands[0];
                pir_fn_append_inst(fn, &fn->blocks.data[b].insts, call);
                PirInst unr = pir_make_inst(PIR_OP_UNREACHABLE, tvoid, ln, lc);
                pir_fn_append_inst(fn, &fn->blocks.data[b].insts, unr);
                continue;
            }

            if (copy.op != PIR_OP_INVOKE && copy.op != PIR_OP_INVOKE_INDIRECT) continue;

            bool is_ind     = (copy.op == PIR_OP_INVOKE_INDIRECT);
            bool use_sig    = is_ind || (copy.sig_id < mod->sigs.len);
            bool is_nw      = use_sig ? ((mod->sigs.data[copy.sig_id].attrs & PIR_FATTR_NOUNWIND) != 0u)
                                      : ((mod->funcs.data[copy.operands[0].u.sym.id].attrs & PIR_FATTR_NOUNWIND) != 0u);
            PirType ret_ty  = use_sig ? mod->sigs.data[copy.sig_id].ret_type
                                      : mod->funcs.data[copy.operands[0].u.sym.id].ret_type;
            const PirType *ret_types = use_sig ? mod->sigs.data[copy.sig_id].ret_types
                                               : mod->funcs.data[copy.operands[0].u.sym.id].ret_types;
            uint32_t ret_cnt = use_sig ? pir_sig_ret_count(&mod->sigs.data[copy.sig_id])
                                       : pir_fn_ret_count(&mod->funcs.data[copy.operands[0].u.sym.id]);
            bool need_ret   = (ret_cnt > 0u) &&
                              target_uses_kind(&copy.targets[0], PIR_OPER_INVOKE_RET);

            /* Remove the invoke terminator from block b. */
            fn->blocks.data[b].insts.len = last_idx;

            if (is_nw) {
                /* Direct downgrade to call / call_indirect + jmp .ok. */
                PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
                call.flags         = PIR_FLAG_NOUNWIND;
                call.sig_id        = copy.sig_id;
                call.operand_count = copy.operand_count;
                call.operands      = copy.operands;
                if (need_ret) {
                    bind_invoke_call_results(mod, fn, b, &call, ret_ty, ret_types, ret_cnt);
                }
                pir_fn_append_inst(fn, &fn->blocks.data[b].insts, call);

                PirInst jmp = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
                jmp.targets[0] = clone_target_replace_rets(mod, &copy.targets[0],
                                                           &call, ret_ty, ret_types, ret_cnt);
                pir_fn_append_inst(fn, &fn->blocks.data[b].insts, jmp);
                continue;
            }

            /* Shadow-stack lowering: push frame, setjmp, branch to call vs catch. */
            PirBlockId call_blk  = add_block(mod, fn, "exc_call", ln);
            PirBlockId catch_blk = add_block(mod, fn, "exc_catch", ln);

            PirInstIdVec *cur = &fn->blocks.data[b].insts;

            PirInst ah = pir_make_inst(PIR_OP_ADDR, tptr, ln, lc);
            ah.operand_count = 1u; ah.operands = pir_alloc_ops(mod, 1u);
            ah.operands[0]   = make_global_sym(EXC_HEAD_NAME);
            ah.results[0]    = pir_fn_new_val(mod, fn, "eh", tptr, b, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, cur, ah);

            PirInst lprev = pir_make_inst(PIR_OP_LOAD, tptr, ln, lc);
            lprev.align = pb; lprev.operand_count = 1u; lprev.operands = pir_alloc_ops(mod, 1u);
            lprev.operands[0] = pir_op_val(ah.results[0], tptr);
            lprev.results[0]  = pir_fn_new_val(mod, fn, "eprev", tptr, b, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, cur, lprev);

            PirInst sprev = pir_make_inst(PIR_OP_STORE, tptr, ln, lc);
            sprev.align = pb; sprev.operand_count = 2u; sprev.operands = pir_alloc_ops(mod, 2u);
            sprev.operands[0] = pir_op_val(lprev.results[0], tptr);
            sprev.operands[1] = pir_op_val(exc_frame, tptr);
            pir_fn_append_inst(fn, cur, sprev);

            PirInst push = pir_make_inst(PIR_OP_STORE, tptr, ln, lc);
            push.align = pb; push.operand_count = 2u; push.operands = pir_alloc_ops(mod, 2u);
            push.operands[0] = pir_op_val(exc_frame, tptr);
            push.operands[1] = pir_op_val(ah.results[0], tptr);
            pir_fn_append_inst(fn, cur, push);

            PirInst jb = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
            jb.flags = PIR_FLAG_INBOUNDS; jb.operand_count = 2u; jb.operands = pir_alloc_ops(mod, 2u);
            jb.operands[0] = pir_op_val(exc_frame, tptr);
            jb.operands[1] = pir_op_imm_i(2u * pb, false, idx_ty);
            jb.results[0]  = pir_fn_new_val(mod, fn, "ejb", tptr, b, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, cur, jb);

            PirInst sj = pir_make_inst(PIR_OP_CALL, ti32, ln, lc);
            sj.flags = PIR_FLAG_NOUNWIND; sj.operand_count = 2u; sj.operands = pir_alloc_ops(mod, 2u);
            sj.operands[0] = pir_op_sym_func(mod->funcs.data[setjmp_id].name, setjmp_id);
            sj.operands[1] = pir_op_val(jb.results[0], tptr);
            sj.results[0]  = pir_fn_new_val(mod, fn, "esj", ti32, b, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, cur, sj);

            PirInst cmp = pir_make_inst(PIR_OP_CMP_NE, ti32, ln, lc);
            cmp.operand_count = 2u; cmp.operands = pir_alloc_ops(mod, 2u);
            cmp.operands[0] = pir_op_val(sj.results[0], ti32);
            cmp.operands[1] = pir_op_imm_i(0u, false, ti32);
            cmp.results[0]  = pir_fn_new_val(mod, fn, "ec", ti8, b, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, cur, cmp);

            PirInst br = pir_make_inst(PIR_OP_BR, tvoid, ln, lc);
            br.operand_count = 1u; br.operands = pir_alloc_ops(mod, 1u);
            br.operands[0] = pir_op_val(cmp.results[0], ti8);
            br.targets[0].target = catch_blk;
            br.targets[1].target = call_blk;
            pir_fn_append_inst(fn, cur, br);

            /* .exc_call: call callee, pop frame, jmp .ok(...) */
            PirInstIdVec *cb = &fn->blocks.data[call_blk].insts;
            PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
            call.sig_id        = copy.sig_id;
            call.operand_count = copy.operand_count;
            call.operands      = copy.operands;
            if (need_ret) {
                bind_invoke_call_results(mod, fn, call_blk, &call, ret_ty, ret_types, ret_cnt);
            }
            pir_fn_append_inst(fn, cb, call);

            PirInst pop1 = pir_make_inst(PIR_OP_STORE, tptr, ln, lc);
            pop1.align = pb; pop1.operand_count = 2u; pop1.operands = pir_alloc_ops(mod, 2u);
            pop1.operands[0] = pir_op_val(lprev.results[0], tptr);
            pop1.operands[1] = pir_op_val(ah.results[0], tptr);
            pir_fn_append_inst(fn, cb, pop1);

            PirInst jok = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
            jok.targets[0] = clone_target_replace_rets(mod, &copy.targets[0],
                                                       &call, ret_ty, ret_types, ret_cnt);
            pir_fn_append_inst(fn, cb, jok);

            /* .exc_catch: pop frame, load frame.exn, jmp .catch(...) */
            PirInstIdVec *kb = &fn->blocks.data[catch_blk].insts;
            PirInst pop2 = pir_make_inst(PIR_OP_STORE, tptr, ln, lc);
            pop2.align = pb; pop2.operand_count = 2u; pop2.operands = pir_alloc_ops(mod, 2u);
            pop2.operands[0] = pir_op_val(lprev.results[0], tptr);
            pop2.operands[1] = pir_op_val(ah.results[0], tptr);
            pir_fn_append_inst(fn, kb, pop2);

            PirInst ep = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
            ep.flags = PIR_FLAG_INBOUNDS; ep.operand_count = 2u; ep.operands = pir_alloc_ops(mod, 2u);
            ep.operands[0] = pir_op_val(exc_frame, tptr);
            ep.operands[1] = pir_op_imm_i(pb, false, idx_ty);
            ep.results[0]  = pir_fn_new_val(mod, fn, "eexnp", tptr, catch_blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, kb, ep);

            PirInst lexn = pir_make_inst(PIR_OP_LOAD, tptr, ln, lc);
            lexn.align = pb; lexn.operand_count = 1u; lexn.operands = pir_alloc_ops(mod, 1u);
            lexn.operands[0] = pir_op_val(ep.results[0], tptr);
            lexn.results[0]  = pir_fn_new_val(mod, fn, "eexn", tptr, catch_blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, kb, lexn);

            PirInst jcat = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
            jcat.targets[0] = clone_target_replace(mod, &copy.targets[1],
                                                   PIR_OPER_INVOKE_EXN, lexn.results[0], tptr);
            pir_fn_append_inst(fn, kb, jcat);
        }
    }
    return true;
}

static bool lower_exceptions_table(PirModule *mod, const PirTargetSpec *target,
                                   PirDiag *diag) {
    (void)diag;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti32   = pir_type_scalar(PIR_SCALAR_I32);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t pb    = target->ptr_bytes;

    bool any_throwing_invoke = false;
    bool any_resume          = false;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_INVOKE) {
                    uint32_t attrs = (ins->sig_id < mod->sigs.len)
                                     ? mod->sigs.data[ins->sig_id].attrs
                                     : mod->funcs.data[ins->operands[0].u.sym.id].attrs;
                    if (!(attrs & PIR_FATTR_NOUNWIND)) any_throwing_invoke = true;
                } else if (ins->op == PIR_OP_INVOKE_INDIRECT) {
                    const PirSigDef *sig = &mod->sigs.data[ins->sig_id];
                    if (!(sig->attrs & PIR_FATTR_NOUNWIND)) any_throwing_invoke = true;
                } else if (ins->op == PIR_OP_RESUME) {
                    any_resume = true;
                }
            }
        }
    }

    PirFuncId setjmp_id = PIR_INVALID_ID;
    PirFuncId resume_id = PIR_INVALID_ID;
    if (any_throwing_invoke) {
        ensure_exc_head_global(mod);
        PirType sj_p[1] = { tptr };
        setjmp_id = pir_ensure_extern_func(mod, SETJMP_NAME, sj_p, 1u, ti32);
        mod->funcs.data[setjmp_id].attrs |= PIR_FATTR_RETURNS_TWICE;
    }
    if (any_resume) {
        PirType rs_p[1] = { tptr };
        resume_id = pir_ensure_extern_func(mod, RESUME_NAME, rs_p, 1u, tvoid);
        mod->funcs.data[resume_id].attrs = PIR_FATTR_NORETURN;
    }

    uint32_t orig_funcs = mod->funcs.len;
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->blocks.len == 0u) continue;

        /* Count throwing invoke sites in this function. */
        uint32_t n_sites = 0u;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (term->op == PIR_OP_INVOKE &&
                !(((term->sig_id < mod->sigs.len) ? mod->sigs.data[term->sig_id].attrs
                                                  : mod->funcs.data[term->operands[0].u.sym.id].attrs) &
                  PIR_FATTR_NOUNWIND)) {
                n_sites++;
            } else if (term->op == PIR_OP_INVOKE_INDIRECT &&
                       !(mod->sigs.data[term->sig_id].attrs & PIR_FATTR_NOUNWIND)) {
                n_sites++;
            }
        }

        /* First handle resume and nounwind invokes in functions with 0 throwing invokes. */
        if (n_sites == 0u) {
            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                PirInstIdVec *bi = &fn->blocks.data[b].insts;
                if (bi->len == 0u) continue;
                PirInstId tid = bi->data[bi->len - 1u];
                PirInst copy = fn->insts.data[tid];
                uint32_t ln = copy.src_line, lc = copy.loc_idx;
                if (copy.op == PIR_OP_RESUME) {
                    bi->len--;
                    PirInst call = pir_make_inst(PIR_OP_CALL, tvoid, ln, lc);
                    call.operand_count = 2u; call.operands = pir_alloc_ops(mod, 2u);
                    call.operands[0] = pir_op_sym_func(mod->funcs.data[resume_id].name, resume_id);
                    call.operands[1] = copy.operands[0];
                    pir_fn_append_inst(fn, bi, call);
                    PirInst unr = pir_make_inst(PIR_OP_UNREACHABLE, tvoid, ln, lc);
                    pir_fn_append_inst(fn, bi, unr);
                } else if (copy.op == PIR_OP_INVOKE || copy.op == PIR_OP_INVOKE_INDIRECT) {
                    bool is_ind = (copy.op == PIR_OP_INVOKE_INDIRECT);
                    PirType ret_ty = tvoid;
                    const PirType *ret_types = NULL;
                    uint32_t ret_count = 0u;
                    if (is_ind || copy.sig_id < mod->sigs.len) {
                        const PirSigDef *sig = &mod->sigs.data[copy.sig_id];
                        ret_ty = sig->ret_type; ret_types = sig->ret_types;
                        ret_count = pir_ret_list_count(sig->ret_type, sig->ret_count);
                    } else {
                        const PirFunction *cf = &mod->funcs.data[copy.operands[0].u.sym.id];
                        ret_ty = cf->ret_type; ret_types = cf->ret_types;
                        ret_count = pir_ret_list_count(cf->ret_type, cf->ret_count);
                    }
                    bi->len--;
                    PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
                    call.sig_id = copy.sig_id; call.operand_count = copy.operand_count;
                    call.operands = copy.operands;
                    bind_invoke_call_results(mod, fn, b, &call, ret_ty, ret_types, ret_count);
                    pir_fn_append_inst(fn, bi, call);
                    PirInst jmp = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
                    jmp.targets[0] = clone_target_replace_rets(mod, &copy.targets[0], &call,
                                                               ret_ty, ret_types, ret_count);
                    pir_fn_append_inst(fn, bi, jmp);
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
        PirBlockId body_blk = add_block(mod, fn, "tw_body", fn->src_line);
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

        /* Allocate 416-byte table exception frame in entry block 0:
         * [0]=prev|1, [pb]=exn, [2*pb]=jmp_buf(384B), [2*pb+384]=lsda_ptr */
        PirInstIdVec *eb = &fn->blocks.data[0].insts;
        uint32_t fline = fn->src_line;
        PirInst al = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, fline, 0u);
        al.imm_u64 = 2u * (uint64_t)pb + 384u + (uint64_t)pb;
        al.align   = 16u;
        PirValueId exc_frame = pir_fn_new_val(mod, fn, "tw_frm", tptr, 0u, PIR_INVALID_ID, 0u);
        al.results[0] = exc_frame;
        pir_fn_append_inst(fn, eb, al);

        /* Collect landing-pad switch cases as we rewrite each throwing invoke. */
        PirSwitchCase *cases = PIR_ARENA_NEW_ARRAY(&mod->arena, PirSwitchCase, n_sites);
        uint32_t site_idx = 0u;
        uint32_t orig_blocks = fn->blocks.len;

        /* First pop old_head at entry (we'll finish entry block right after spilling unwind args). */
        PirInst ah0 = pir_make_inst(PIR_OP_ADDR, tptr, fline, 0u);
        ah0.operand_count = 1u; ah0.operands = pir_alloc_ops(mod, 1u);
        ah0.operands[0] = make_global_sym(EXC_HEAD_NAME);
        ah0.results[0]  = pir_fn_new_val(mod, fn, "tw_hd", tptr, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, ah0);

        PirInst old_h = pir_make_inst(PIR_OP_LOAD, tptr, fline, 0u);
        old_h.align = pb; old_h.operand_count = 1u; old_h.operands = pir_alloc_ops(mod, 1u);
        old_h.operands[0] = pir_op_val(ah0.results[0], tptr);
        old_h.results[0]  = pir_fn_new_val(mod, fn, "tw_old", tptr, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, old_h);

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
                    copy = pir_make_inst(PIR_OP_RET, tvoid, ln, lc);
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
                PirInst ah = pir_make_inst(PIR_OP_ADDR, tptr, ln, lc);
                ah.operand_count = 1u; ah.operands = pir_alloc_ops(mod, 1u);
                ah.operands[0] = make_global_sym(EXC_HEAD_NAME);
                ah.results[0]  = pir_fn_new_val(mod, fn, "tw_rh", tptr, b, PIR_INVALID_ID, 0u);
                pir_fn_append_inst(fn, bi, ah);
                PirInst pop = pir_make_inst(PIR_OP_STORE, tptr, ln, lc);
                pop.align = pb; pop.operand_count = 2u; pop.operands = pir_alloc_ops(mod, 2u);
                pop.operands[0] = pir_op_val(old_h.results[0], tptr);
                pop.operands[1] = pir_op_val(ah.results[0], tptr);
                pir_fn_append_inst(fn, bi, pop);
                pir_fn_append_inst(fn, bi, copy);
                continue;
            }

            if (copy.op == PIR_OP_RESUME) {
                bi->len--;
                PirInst call = pir_make_inst(PIR_OP_CALL, tvoid, ln, lc);
                call.operand_count = 2u; call.operands = pir_alloc_ops(mod, 2u);
                call.operands[0] = pir_op_sym_func(mod->funcs.data[resume_id].name, resume_id);
                call.operands[1] = copy.operands[0];
                pir_fn_append_inst(fn, bi, call);
                PirInst unr = pir_make_inst(PIR_OP_UNREACHABLE, tvoid, ln, lc);
                pir_fn_append_inst(fn, bi, unr);
                continue;
            }

            if (copy.op != PIR_OP_INVOKE && copy.op != PIR_OP_INVOKE_INDIRECT) continue;

            bool is_ind = (copy.op == PIR_OP_INVOKE_INDIRECT);
            bool is_nounwind = false;
            PirType ret_ty = tvoid;
            const PirType *ret_types = NULL;
            uint32_t ret_count = 0u;
            if (is_ind || copy.sig_id < mod->sigs.len) {
                const PirSigDef *sig = &mod->sigs.data[copy.sig_id];
                is_nounwind = (sig->attrs & PIR_FATTR_NOUNWIND) != 0u;
                ret_ty = sig->ret_type; ret_types = sig->ret_types;
                ret_count = pir_ret_list_count(sig->ret_type, sig->ret_count);
            } else {
                const PirFunction *cf = &mod->funcs.data[copy.operands[0].u.sym.id];
                is_nounwind = (cf->attrs & PIR_FATTR_NOUNWIND) != 0u;
                ret_ty = cf->ret_type; ret_types = cf->ret_types;
                ret_count = pir_ret_list_count(cf->ret_type, cf->ret_count);
            }

            bi->len--;
            if (is_nounwind) {
                PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
                call.sig_id = copy.sig_id; call.operand_count = copy.operand_count;
                call.operands = copy.operands;
                bind_invoke_call_results(mod, fn, b, &call, ret_ty, ret_types, ret_count);
                pir_fn_append_inst(fn, bi, call);
                PirInst jmp = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
                jmp.targets[0] = clone_target_replace_rets(mod, &copy.targets[0], &call,
                                                           ret_ty, ret_types, ret_count);
                pir_fn_append_inst(fn, bi, jmp);
                continue;
            }

            /* Table-unwound invoke: ZERO overhead on happy path (plain tagged call + jmp)! */
            uint32_t lpad_id = ++site_idx;
            PirBlockId lpad_blk = add_block(mod, fn, "tw_lp", ln);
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
                        PirInst sp = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, fline, 0u);
                        sp.imm_u64 = ly.size > 0u ? ly.size : 1u;
                        sp.align   = ly.align > 0u ? ly.align : 1u;
                        PirValueId spv = pir_fn_new_val(mod, fn, "tw_sp", tptr, 0u, PIR_INVALID_ID, 0u);
                        sp.results[0] = spv;
                        pir_fn_append_inst(fn, &fn->blocks.data[0].insts, sp);

                        PirInst st = pir_make_inst(PIR_OP_STORE, vt, ln, lc);
                        st.align = sp.align; st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
                        st.operands[0] = ao; st.operands[1] = pir_op_val(spv, tptr);
                        pir_fn_append_inst(fn, bi, st);

                        PirInst ld = pir_make_inst(PIR_OP_LOAD, vt, ln, lc);
                        ld.align = sp.align; ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
                        ld.operands[0] = pir_op_val(spv, tptr);
                        ld.results[0]  = pir_fn_new_val(mod, fn, "tw_rl", vt, lpad_blk, PIR_INVALID_ID, 0u);
                        pir_fn_append_inst(fn, &fn->blocks.data[lpad_blk].insts, ld);
                        lpad_bt.args[k] = pir_op_val(ld.results[0], vt);
                    } else {
                        lpad_bt.args[k] = ao;
                    }
                }
            }

            /* Hot path: single tagged call + jmp .then */
            PirInst call = pir_make_inst(is_ind ? PIR_OP_CALL_INDIRECT : PIR_OP_CALL, ret_ty, ln, lc);
            call.sig_id = copy.sig_id; call.operand_count = copy.operand_count;
            call.operands = copy.operands;
            call.unwind_lpad_id = lpad_id;
            bind_invoke_call_results(mod, fn, b, &call, ret_ty, ret_types, ret_count);
            pir_fn_append_inst(fn, bi, call);

            PirInst jok = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
            jok.targets[0] = clone_target_replace_rets(mod, &copy.targets[0], &call,
                                                       ret_ty, ret_types, ret_count);
            pir_fn_append_inst(fn, bi, jok);

            /* Landing pad block: load exn from frame+pb and jump to unwind block. */
            PirInstIdVec *lb = &fn->blocks.data[lpad_blk].insts;
            PirInst ep = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
            ep.flags = PIR_FLAG_INBOUNDS; ep.operand_count = 2u; ep.operands = pir_alloc_ops(mod, 2u);
            ep.operands[0] = pir_op_val(exc_frame, tptr);
            ep.operands[1] = pir_op_imm_i(pb, false, idx_ty);
            ep.results[0]  = pir_fn_new_val(mod, fn, "tw_ep", tptr, lpad_blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, lb, ep);

            PirInst lexn = pir_make_inst(PIR_OP_LOAD, tptr, ln, lc);
            lexn.align = pb; lexn.operand_count = 1u; lexn.operands = pir_alloc_ops(mod, 1u);
            lexn.operands[0] = pir_op_val(ep.results[0], tptr);
            lexn.results[0]  = pir_fn_new_val(mod, fn, "tw_exn", tptr, lpad_blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, lb, lexn);

            PirInst jcat = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
            jcat.targets[0] = clone_target_replace(mod, &lpad_bt, PIR_OPER_INVOKE_EXN,
                                                   lexn.results[0], tptr);
            pir_fn_append_inst(fn, lb, jcat);

            memset(&cases[lpad_id - 1u], 0, sizeof(PirSwitchCase));
            cases[lpad_id - 1u].case_lo       = (uint64_t)lpad_id;
            cases[lpad_id - 1u].target.target = lpad_blk;
        }

        /* Complete entry block 0: tag prev|1, store lsda ptr, push frame, single setjmp, switch! */
        eb = &fn->blocks.data[0].insts;
        PirInst p2i = pir_make_inst(PIR_OP_PTRTOINT, idx_ty, fline, 0u);
        p2i.operand_count = 1u; p2i.operands = pir_alloc_ops(mod, 1u);
        p2i.operands[0] = pir_op_val(old_h.results[0], tptr);
        p2i.results[0]  = pir_fn_new_val(mod, fn, "tw_pi", idx_ty, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, p2i);

        PirInst tag = pir_make_inst(PIR_OP_OR, idx_ty, fline, 0u);
        tag.operand_count = 2u; tag.operands = pir_alloc_ops(mod, 2u);
        tag.operands[0] = pir_op_val(p2i.results[0], idx_ty);
        tag.operands[1] = pir_op_imm_i(1u, false, idx_ty);
        tag.results[0]  = pir_fn_new_val(mod, fn, "tw_tg", idx_ty, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, tag);

        PirInst i2p = pir_make_inst(PIR_OP_INTTOPTR, tptr, fline, 0u);
        i2p.operand_count = 1u; i2p.operands = pir_alloc_ops(mod, 1u);
        i2p.operands[0] = pir_op_val(tag.results[0], idx_ty);
        i2p.results[0]  = pir_fn_new_val(mod, fn, "tw_tp", tptr, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, i2p);

        PirInst sprev = pir_make_inst(PIR_OP_STORE, tptr, fline, 0u);
        sprev.align = pb; sprev.operand_count = 2u; sprev.operands = pir_alloc_ops(mod, 2u);
        sprev.operands[0] = pir_op_val(i2p.results[0], tptr);
        sprev.operands[1] = pir_op_val(exc_frame, tptr);
        pir_fn_append_inst(fn, eb, sprev);

        PirInst lsda_p = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, fline, 0u);
        lsda_p.flags = PIR_FLAG_INBOUNDS; lsda_p.operand_count = 2u; lsda_p.operands = pir_alloc_ops(mod, 2u);
        lsda_p.operands[0] = pir_op_val(exc_frame, tptr);
        lsda_p.operands[1] = pir_op_imm_i(2u * (uint64_t)pb + 384u, false, idx_ty);
        lsda_p.results[0]  = pir_fn_new_val(mod, fn, "tw_lp", tptr, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, lsda_p);

        PirInst alsda = pir_make_inst(PIR_OP_ADDR, tptr, fline, 0u);
        alsda.operand_count = 1u; alsda.operands = pir_alloc_ops(mod, 1u);
        alsda.operands[0] = make_global_sym(lsda_name);
        alsda.results[0]  = pir_fn_new_val(mod, fn, "tw_la", tptr, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, alsda);

        PirInst slsda = pir_make_inst(PIR_OP_STORE, tptr, fline, 0u);
        slsda.align = pb; slsda.operand_count = 2u; slsda.operands = pir_alloc_ops(mod, 2u);
        slsda.operands[0] = pir_op_val(alsda.results[0], tptr);
        slsda.operands[1] = pir_op_val(lsda_p.results[0], tptr);
        pir_fn_append_inst(fn, eb, slsda);

        PirInst push = pir_make_inst(PIR_OP_STORE, tptr, fline, 0u);
        push.align = pb; push.operand_count = 2u; push.operands = pir_alloc_ops(mod, 2u);
        push.operands[0] = pir_op_val(exc_frame, tptr);
        push.operands[1] = pir_op_val(ah0.results[0], tptr);
        pir_fn_append_inst(fn, eb, push);

        PirInst jb = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, fline, 0u);
        jb.flags = PIR_FLAG_INBOUNDS; jb.operand_count = 2u; jb.operands = pir_alloc_ops(mod, 2u);
        jb.operands[0] = pir_op_val(exc_frame, tptr);
        jb.operands[1] = pir_op_imm_i(2u * (uint64_t)pb, false, idx_ty);
        jb.results[0]  = pir_fn_new_val(mod, fn, "tw_jb", tptr, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, jb);

        PirInst sj = pir_make_inst(PIR_OP_CALL, ti32, fline, 0u);
        sj.operand_count = 2u; sj.operands = pir_alloc_ops(mod, 2u);
        sj.operands[0] = pir_op_sym_func(mod->funcs.data[setjmp_id].name, setjmp_id);
        sj.operands[1] = pir_op_val(jb.results[0], tptr);
        sj.results[0]  = pir_fn_new_val(mod, fn, "tw_rc", ti32, 0u, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, eb, sj);

        PirInst sw = pir_make_inst(PIR_OP_SWITCH, ti32, fline, 0u);
        sw.operand_count = 1u; sw.operands = pir_alloc_ops(mod, 1u);
        sw.operands[0] = pir_op_val(sj.results[0], ti32);
        sw.targets[0].target = body_blk;
        sw.switch_cases = cases;
        sw.switch_case_count = site_idx;
        pir_fn_append_inst(fn, eb, sw);
    }
    return true;
}

bool pir_lower_exceptions(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    PirExceptionLowerer lowerer = (target->caps.unwind_model == PIR_UNWIND_TABLE)
                                      ? lower_exceptions_table
                                      : lower_exceptions_shadow_stack;
    return lowerer(mod, target, diag);
}
