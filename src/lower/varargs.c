/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "lower/lower.h"
#include "target/abi.h"

#include <stdlib.h>
#include <string.h>

static bool is_valist_type(PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_VALIST;
}

static uint32_t va_ptr_align(const PirTargetSpec *target) {
    return (target->arch == PIR_ARCH_AVR) ? 1u
         : (target->ptr_bytes > 0u ? (uint32_t)target->ptr_bytes : 8u);
}

static PirValueId va_ptr_to_val(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                PirInstIdVec *out, PirOperand op, uint32_t ln, uint32_t lc) {
    if (op.kind == PIR_OPER_VAL) return op.u.val;
    PirOpcode cop = (op.kind == PIR_OPER_SYM) ? PIR_OP_ADDR : PIR_OP_CONST;
    return pir_lower_emit_un(mod, fn, blk, out, cop, pir_type_scalar(PIR_SCALAR_PTR),
                             op, ln, lc, PIR_INVALID_ID);
}

static PirValueId va_emit_load(PirModule *mod, PirFunction *fn, PirBlockId blk,
                               PirInstIdVec *out, PirType ty, PirValueId ptr_v,
                               uint32_t align, uint32_t ln, uint32_t lc, PirValueId preset) {
    PirInst ld = pir_make_inst(PIR_OP_LOAD, ty, ln, lc);
    ld.align = align > 0u ? align : 1u;
    ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
    ld.operands[0] = pir_op_val(ptr_v, pir_type_scalar(PIR_SCALAR_PTR));
    if (preset != PIR_INVALID_ID) {
        ld.results[0] = preset;
        fn->values.data[preset].def_block = blk;
    } else {
        ld.results[0] = pir_fn_new_val(mod, fn, "vald", ty, blk, PIR_INVALID_ID, 0u);
    }
    pir_fn_append_inst(fn, out, ld);
    return ld.results[0];
}

static void va_emit_store(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                          PirType ty, PirOperand val, PirValueId ptr_v,
                          uint32_t align, uint32_t ln, uint32_t lc) {
    PirInst st = pir_make_inst(PIR_OP_STORE, ty, ln, lc);
    st.align = align > 0u ? align : 1u;
    st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
    st.operands[0] = val;
    st.operands[1] = pir_op_val(ptr_v, pir_type_scalar(PIR_SCALAR_PTR));
    pir_fn_append_inst(fn, out, st);
}

static void va_emit_memcpy(PirModule *mod, const PirTargetSpec *target,
                           PirFunction *fn, PirInstIdVec *out,
                           PirOperand dst, PirValueId src_v, uint64_t len,
                           uint32_t align, uint32_t ln, uint32_t lc) {
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirInst mc = pir_make_inst(PIR_OP_MEMCPY, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    mc.align = align > 0u ? align : 1u;
    mc.operand_count = 3u; mc.operands = pir_alloc_ops(mod, 3u);
    mc.operands[0] = dst;
    mc.operands[1] = pir_op_val(src_v, pir_type_scalar(PIR_SCALAR_PTR));
    mc.operands[2] = pir_op_imm_i(len, false, idx_ty);
    pir_fn_append_inst(fn, out, mc);
}

static PirValueId va_emit_ptr_add_val(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                      PirInstIdVec *out, PirValueId base_v, PirValueId off_v,
                                      PirType idx_ty, uint32_t ln, uint32_t lc) {
    PirType tptr = pir_type_scalar(PIR_SCALAR_PTR);
    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
    pa.operand_count = 2u; pa.operands = pir_alloc_ops(mod, 2u);
    pa.operands[0] = pir_op_val(base_v, tptr);
    pa.operands[1] = pir_op_val(off_v, idx_ty);
    pa.results[0]  = pir_fn_new_val(mod, fn, "vap", tptr, blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, pa);
    return pa.results[0];
}

static void va_emit_jmp(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                        PirBlockId dst_blk, PirValueId arg_ptr, uint32_t ln, uint32_t lc) {
    PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    jmp.targets[0].target = dst_blk;
    if (arg_ptr != PIR_INVALID_ID) {
        jmp.targets[0].arg_count = 1u;
        jmp.targets[0].args      = pir_alloc_ops(mod, 1u);
        jmp.targets[0].args[0]   = pir_op_val(arg_ptr, pir_type_scalar(PIR_SCALAR_PTR));
    }
    pir_fn_append_inst(fn, out, jmp);
}

static void va_emit_br(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                       PirValueId cond, PirBlockId t_blk, PirBlockId f_blk,
                       uint32_t ln, uint32_t lc) {
    PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    br.operand_count = 1u; br.operands = pir_alloc_ops(mod, 1u);
    br.operands[0] = pir_op_val(cond, pir_type_scalar(PIR_SCALAR_I8));
    br.targets[0].target = t_blk;
    br.targets[1].target = f_blk;
    pir_fn_append_inst(fn, out, br);
}

/* Materialize a va_arg / va_arg_buf value from a resolved argument-slot pointer `slot_ptr`. */
static void emit_va_arg_materialize(PirModule *mod, const PirTargetSpec *target,
                                    PirFunction *fn, PirBlockId dst_blk, PirInstIdVec *out,
                                    const PirInst *orig, const PirVaArgPlan *plan,
                                    PirValueId slot_ptr) {
    PirType tptr    = pir_type_scalar(PIR_SCALAR_PTR);
    uint32_t ptr_al = va_ptr_align(target);
    uint32_t ln = orig->src_line, lc = orig->loc_idx;

    PirValueId src_ptr = slot_ptr;
    if (plan->is_indirect) {
        src_ptr = va_emit_load(mod, fn, dst_blk, out, tptr, slot_ptr, ptr_al, ln, lc, PIR_INVALID_ID);
    }

    if (plan->is_buf) {
        PirValueId buf_src = src_ptr;
        if (target->arch == PIR_ARCH_S390X && !plan->is_indirect && !plan->is_fp &&
            plan->size > 0u && plan->size < 8u) {
            /* SystemZ s390x right-justifies direct 1/2/4B structs in 8-byte GP slots. */
            buf_src = pir_emit_ptr_add_const(mod, fn, dst_blk, out, src_ptr, 8u - plan->size, target, ln, lc);
        }
        va_emit_memcpy(mod, target, fn, out, orig->operands[0], buf_src, plan->size,
                       plan->align < ptr_al ? plan->align : ptr_al, ln, lc);
    } else if (plan->promote_f32) {
        PirValueId f64v = va_emit_load(mod, fn, dst_blk, out, plan->load_ty, src_ptr,
                                       ptr_al < 8u ? ptr_al : 8u, ln, lc, PIR_INVALID_ID);
        fn->values.data[orig->results[0]].def_block = dst_blk;
        pir_lower_emit_un(mod, fn, dst_blk, out, PIR_OP_FPTRUNC, plan->arg_ty,
                          pir_op_val(f64v, plan->load_ty), ln, lc, orig->results[0]);
    } else {
        PirValueId ld_ptr = src_ptr;
        if (target->is_big_endian && !plan->is_indirect && plan->size > 0u && plan->size < ptr_al) {
            /* Big-endian variadic sub-word ints (i8/i16) are promoted and right-aligned in word slot. */
            ld_ptr = pir_emit_ptr_add_const(mod, fn, dst_blk, out, src_ptr,
                                            (uint64_t)(ptr_al - plan->size), target, ln, lc);
        }
        uint32_t ld_align = plan->is_indirect
                            ? (plan->align > 0u ? plan->align : 1u)
                            : (plan->align < ptr_al ? plan->align : ptr_al);
        va_emit_load(mod, fn, dst_blk, out, plan->arg_ty, ld_ptr, ld_align, ln, lc, orig->results[0]);
    }
}

/* Split block `b` after instruction `split_after_j` for branched va_arg lowering. */
static PirBlockId split_block_for_va(PirModule *mod, PirFunction *fn, PirBlockId b,
                                     uint32_t split_after_j, PirInstIdVec *head_insts,
                                     uint32_t ln, PirValueId *out_ptr_param) {
    PirBlockId cont = pir_lower_split_block_tail(mod, fn, b, split_after_j + 1u, "va_cont", ln);
    if (out_ptr_param) {
        PirValueId arg_p = pir_fn_new_val(mod, fn, "va_p", pir_type_scalar(PIR_SCALAR_PTR),
                                          cont, PIR_INVALID_ID, 0u);
        PIR_VEC_PUSH(&fn->blocks.data[cont].params, arg_p);
        *out_ptr_param = arg_p;
    }
    PIR_VEC_FREE(&fn->blocks.data[b].insts);
    fn->blocks.data[b].insts = *head_insts;
    head_insts->data = NULL; head_insts->len = 0u; head_insts->cap = 0u;
    return cont;
}

/* Load cursor pointer at ap+field_off, align up if mem_align > ptr_al, advance by mem_step,
 * store updated cursor back, and return the aligned argument pointer. */
static PirValueId emit_va_cursor_consume(PirModule *mod, const PirTargetSpec *target,
                                         PirFunction *fn, PirBlockId blk, PirInstIdVec *insts,
                                         PirValueId ap_v, uint64_t field_off,
                                         uint64_t mem_align, uint64_t mem_step,
                                         uint32_t ln, uint32_t lc) {
    PirType tptr    = pir_type_scalar(PIR_SCALAR_PTR);
    uint32_t ptr_al = va_ptr_align(target);
    PirValueId cur_p = pir_emit_ptr_add_const(mod, fn, blk, insts, ap_v, field_off, target, ln, lc);
    PirValueId cur   = va_emit_load(mod, fn, blk, insts, tptr, cur_p, ptr_al, ln, lc, PIR_INVALID_ID);
    if (mem_align > ptr_al) {
        cur = pir_emit_align_ptr(mod, fn, blk, insts, cur, mem_align, target, ln, lc);
    }
    PirValueId next = pir_emit_ptr_add_const(mod, fn, blk, insts, cur, mem_step, target, ln, lc);
    va_emit_store(mod, fn, insts, tptr, pir_op_val(next, tptr), cur_p, ptr_al, ln, lc);
    return cur;
}

/* Descriptor capturing the reg-save diamond geometry for SysV x64, AAPCS64 Linux, PPC32, s390x. */
typedef struct {
    uint64_t      idx_field_off;
    PirScalarType idx_mem_sc;
    PirScalarType work_sc;
    uint32_t      idx_align_pow2;
    uint64_t      idx_step;
    bool          cmp_after_add;
    PirOpcode     cmp_op;
    uint64_t      cmp_limit;
    uint64_t      rsa_field_off;
    uint32_t      slot_shift;
    uint64_t      rsa_base_off;
    bool          sext_offset;
    bool          exhaust_in_mem;
    uint64_t      exhaust_val;
    uint64_t      oaa_field_off;
} VaRegSaveLayout;

static bool lower_va_arg_reg_save_diamond(PirModule *mod, const PirTargetSpec *target,
                                          PirFunction *fn, PirBlockId b, uint32_t j,
                                          PirInstIdVec *head, const PirInst *inst,
                                          const PirVaArgPlan *plan, const VaRegSaveLayout *ly) {
    if (plan->is_empty) return false;
    uint32_t ln = inst->src_line, lc = inst->loc_idx;
    PirOperand ap = plan->is_buf ? inst->operands[1] : inst->operands[0];
    PirValueId ap_v = va_ptr_to_val(mod, fn, b, head, ap, ln, lc);

    if (plan->force_mem) {
        PirValueId arg_mem = emit_va_cursor_consume(mod, target, fn, b, head, ap_v, ly->oaa_field_off,
                                                    plan->mem_align, plan->mem_step, ln, lc);
        emit_va_arg_materialize(mod, target, fn, b, head, inst, plan, arg_mem);
        return false;
    }

    PirType tptr       = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_mem_ty = pir_type_scalar(ly->idx_mem_sc);
    PirType work_ty    = pir_type_scalar(ly->work_sc);
    PirScalarType p_sc = pir_ptr_int_scalar(target->ptr_bytes);
    PirType idx_ty     = pir_type_scalar(p_sc);
    uint32_t idx_al    = pir_scalar_bits(ly->idx_mem_sc, target->ptr_bytes) / 8u;
    uint32_t ptr_al    = va_ptr_align(target);

    PirBlockId reg_blk  = pir_fn_new_block(mod, fn, "va_reg", ln);
    PirBlockId mem_blk  = pir_fn_new_block(mod, fn, "va_mem", ln);
    PirValueId res_ptr  = PIR_INVALID_ID;
    PirBlockId cont_blk = split_block_for_va(mod, fn, b, j, head, ln, plan->is_hfa ? NULL : &res_ptr);

    /* Header block `b`: load & optionally align counter, compare against register limit, branch. */
    PirInstIdVec *cur = &fn->blocks.data[b].insts;
    PirValueId idx_p   = pir_emit_ptr_add_const(mod, fn, b, cur, ap_v, ly->idx_field_off, target, ln, lc);
    PirValueId raw_idx = va_emit_load(mod, fn, b, cur, idx_mem_ty, idx_p, idx_al, ln, lc, PIR_INVALID_ID);
    PirValueId cur_idx = (ly->idx_mem_sc != ly->work_sc)
                         ? pir_lower_emit_un(mod, fn, b, cur, PIR_OP_ZEXT, work_ty,
                                             pir_op_val(raw_idx, idx_mem_ty), ln, lc, PIR_INVALID_ID)
                         : raw_idx;
    if (ly->idx_align_pow2 > 1u) {
        uint64_t wmask = (ly->work_sc == PIR_SCALAR_I64) ? UINT64_MAX : UINT32_MAX;
        PirValueId ad = pir_lower_emit_bin(mod, fn, b, cur, PIR_OP_ADD, work_ty, 0u,
                                           pir_op_val(cur_idx, work_ty),
                                           pir_op_imm_i((uint64_t)ly->idx_align_pow2 - 1u, false, work_ty),
                                           ln, lc, PIR_INVALID_ID);
        cur_idx = pir_lower_emit_bin(mod, fn, b, cur, PIR_OP_AND, work_ty, 0u,
                                     pir_op_val(ad, work_ty),
                                     pir_op_imm_i((~((uint64_t)ly->idx_align_pow2 - 1u)) & wmask, false, work_ty),
                                     ln, lc, PIR_INVALID_ID);
    }
    PirValueId next_idx = PIR_INVALID_ID;
    if (ly->cmp_after_add) {
        next_idx = pir_lower_emit_bin(mod, fn, b, cur, PIR_OP_ADD, work_ty, 0u,
                                      pir_op_val(cur_idx, work_ty),
                                      pir_op_imm_i(ly->idx_step, false, work_ty), ln, lc, PIR_INVALID_ID);
    }
    PirValueId cmp_lhs = ly->cmp_after_add ? next_idx : cur_idx;
    PirValueId cond = pir_lower_emit_bin(mod, fn, b, cur, ly->cmp_op, work_ty, 0u,
                                         pir_op_val(cmp_lhs, work_ty),
                                         pir_op_imm_i(ly->cmp_limit, false, work_ty), ln, lc, PIR_INVALID_ID);
    va_emit_br(mod, fn, cur, cond, reg_blk, mem_blk, ln, lc);

    /* reg_blk: compute slot in reg_save_area, advance counter, jump to cont_blk. */
    PirInstIdVec *rb = &fn->blocks.data[reg_blk].insts;
    PirValueId rsa_p = pir_emit_ptr_add_const(mod, fn, reg_blk, rb, ap_v, ly->rsa_field_off, target, ln, lc);
    PirValueId rsa   = va_emit_load(mod, fn, reg_blk, rb, tptr, rsa_p, ptr_al, ln, lc, PIR_INVALID_ID);
    PirValueId boff  = cur_idx;
    if (ly->slot_shift > 0u) {
        boff = pir_lower_emit_bin(mod, fn, reg_blk, rb, PIR_OP_SHL, work_ty, PIR_FLAG_MASK,
                                  pir_op_val(boff, work_ty),
                                  pir_op_imm_i(ly->slot_shift, false, work_ty), ln, lc, PIR_INVALID_ID);
    }
    if (ly->rsa_base_off > 0u) {
        boff = pir_lower_emit_bin(mod, fn, reg_blk, rb, PIR_OP_ADD, work_ty, 0u,
                                  pir_op_val(boff, work_ty),
                                  pir_op_imm_i(ly->rsa_base_off, false, work_ty), ln, lc, PIR_INVALID_ID);
    }
    if (ly->work_sc != p_sc) {
        boff = pir_lower_emit_un(mod, fn, reg_blk, rb, ly->sext_offset ? PIR_OP_SEXT : PIR_OP_ZEXT,
                                 idx_ty, pir_op_val(boff, work_ty), ln, lc, PIR_INVALID_ID);
    }
    PirValueId rslot = va_emit_ptr_add_val(mod, fn, reg_blk, rb, rsa, boff, idx_ty, ln, lc);
    if (!ly->cmp_after_add) {
        next_idx = pir_lower_emit_bin(mod, fn, reg_blk, rb, PIR_OP_ADD, work_ty, 0u,
                                      pir_op_val(cur_idx, work_ty),
                                      pir_op_imm_i(ly->idx_step, false, work_ty), ln, lc, PIR_INVALID_ID);
    }
    PirValueId st_idx = (ly->idx_mem_sc != ly->work_sc)
                        ? pir_lower_emit_un(mod, fn, reg_blk, rb, PIR_OP_TRUNC, idx_mem_ty,
                                            pir_op_val(next_idx, work_ty), ln, lc, PIR_INVALID_ID)
                        : next_idx;
    va_emit_store(mod, fn, rb, idx_mem_ty, pir_op_val(st_idx, idx_mem_ty), idx_p, idx_al, ln, lc);

    if (plan->is_hfa) {
        /* AAPCS64 Linux HFA: copy each element from its 16-byte __vr_top slot into packed dst_buf. */
        PirType ety = plan->abi.regs[0];
        PirTypeLayout ely = pir_type_layout(mod, target, ety);
        PirValueId dst_v = va_ptr_to_val(mod, fn, reg_blk, rb, inst->operands[0], ln, lc);
        uint32_t st_al = (plan->align > 0u && plan->align < ely.align) ? plan->align : ely.align;
        for (uint32_t k = 0u; k < plan->abi.reg_count; ++k) {
            PirValueId sp = pir_emit_ptr_add_const(mod, fn, reg_blk, rb, rslot, (uint64_t)k * 16u, target, ln, lc);
            PirValueId lv = va_emit_load(mod, fn, reg_blk, rb, ety, sp, ely.align, ln, lc, PIR_INVALID_ID);
            PirValueId dp = pir_emit_ptr_add_const(mod, fn, reg_blk, rb, dst_v, (uint64_t)k * ely.size, target, ln, lc);
            va_emit_store(mod, fn, rb, ety, pir_op_val(lv, ety), dp, st_al, ln, lc);
        }
        va_emit_jmp(mod, fn, rb, cont_blk, PIR_INVALID_ID, ln, lc);
    } else {
        va_emit_jmp(mod, fn, rb, cont_blk, rslot, ln, lc);
    }

    /* mem_blk: optionally mark reg counter exhausted, consume overflow_arg_area / __stack. */
    PirInstIdVec *mb = &fn->blocks.data[mem_blk].insts;
    if (ly->exhaust_in_mem) {
        va_emit_store(mod, fn, mb, idx_mem_ty, pir_op_imm_i(ly->exhaust_val, false, idx_mem_ty),
                      idx_p, idx_al, ln, lc);
    }
    PirValueId mslot = emit_va_cursor_consume(mod, target, fn, mem_blk, mb, ap_v, ly->oaa_field_off,
                                              plan->mem_align, plan->mem_step, ln, lc);
    if (plan->is_hfa) {
        va_emit_memcpy(mod, target, fn, mb, inst->operands[0], mslot, plan->size,
                       plan->align < 8u ? plan->align : 8u, ln, lc);
        va_emit_jmp(mod, fn, mb, cont_blk, PIR_INVALID_ID, ln, lc);
        return true;
    }
    va_emit_jmp(mod, fn, mb, cont_blk, mslot, ln, lc);

    /* Prepend materialization to cont_blk. */
    PirInstIdVec prep = {0};
    emit_va_arg_materialize(mod, target, fn, cont_blk, &prep, inst, plan, res_ptr);
    PirBlock *cb = &fn->blocks.data[cont_blk];
    for (uint32_t k = 0u; k < cb->insts.len; ++k) {
        PIR_VEC_PUSH(&prep, cb->insts.data[k]);
    }
    PIR_VEC_FREE(&cb->insts);
    cb->insts = prep;
    return true;
}

static bool lower_va_arg_sysv_agg(PirModule *mod, const PirTargetSpec *target,
                                  PirFunction *fn, PirBlockId b, uint32_t j,
                                  PirInstIdVec *head, const PirInst *inst) {
    PirType tptr = pir_type_scalar(PIR_SCALAR_PTR);
    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
    PirType ti64 = pir_type_scalar(PIR_SCALAR_I64);
    PirType ti8  = pir_type_scalar(PIR_SCALAR_I8);
    uint32_t ln = inst->src_line, lc = inst->loc_idx;

    PirOperand dst_buf = inst->operands[0];
    PirVaArgPlan plan;
    pir_abi_plan_va_arg(mod, target, inst->aux_type, true, &plan);
    if (plan.is_empty) return false;

    PirValueId ap_v = va_ptr_to_val(mod, fn, b, head, inst->operands[1], ln, lc);
    if (plan.force_mem) {
        PirValueId cur_oaa = emit_va_cursor_consume(mod, target, fn, b, head, ap_v, 8u,
                                                    plan.mem_align, plan.mem_step, ln, lc);
        if (plan.size > 0u) {
            va_emit_memcpy(mod, target, fn, head, dst_buf, cur_oaa, plan.size,
                           plan.align < 8u ? plan.align : 8u, ln, lc);
        }
        return false;
    }

    const PirAbiArgInfo info = plan.abi;
    PirBlockId reg_blk  = pir_fn_new_block(mod, fn, "va_reg", ln);
    PirBlockId mem_blk  = pir_fn_new_block(mod, fn, "va_mem", ln);
    PirBlockId cont_blk = split_block_for_va(mod, fn, b, j, head, ln, NULL);

    PirInstIdVec *cur = &fn->blocks.data[b].insts;
    PirValueId gp_off_p = PIR_INVALID_ID, gp_off_v = PIR_INVALID_ID;
    PirValueId fp_off_p = PIR_INVALID_ID, fp_off_v = PIR_INVALID_ID;
    PirValueId cond_val = PIR_INVALID_ID;
    if (info.gp_used > 0u) {
        gp_off_p = pir_emit_ptr_add_const(mod, fn, b, cur, ap_v, 0u, target, ln, lc);
        gp_off_v = va_emit_load(mod, fn, b, cur, ti32, gp_off_p, 4u, ln, lc, PIR_INVALID_ID);
        cond_val = pir_lower_emit_bin(mod, fn, b, cur, PIR_OP_CMP_LE_U, ti32, 0u,
                                      pir_op_val(gp_off_v, ti32),
                                      pir_op_imm_i(48u - (uint64_t)info.gp_used * 8u, false, ti32),
                                      ln, lc, PIR_INVALID_ID);
    }
    if (info.fp_used > 0u) {
        fp_off_p = pir_emit_ptr_add_const(mod, fn, b, cur, ap_v, 4u, target, ln, lc);
        fp_off_v = va_emit_load(mod, fn, b, cur, ti32, fp_off_p, 4u, ln, lc, PIR_INVALID_ID);
        PirValueId cf = pir_lower_emit_bin(mod, fn, b, cur, PIR_OP_CMP_LE_U, ti32, 0u,
                                           pir_op_val(fp_off_v, ti32),
                                           pir_op_imm_i(176u - (uint64_t)info.fp_used * 16u, false, ti32),
                                           ln, lc, PIR_INVALID_ID);
        cond_val = (cond_val == PIR_INVALID_ID)
                   ? cf
                   : pir_lower_emit_bin(mod, fn, b, cur, PIR_OP_AND, ti8, 0u,
                                        pir_op_val(cond_val, ti8), pir_op_val(cf, ti8),
                                        ln, lc, PIR_INVALID_ID);
    }
    va_emit_br(mod, fn, cur, cond_val, reg_blk, mem_blk, ln, lc);

    /* reg_blk: assemble aggregate chunks from reg_save_area (@16) directly into dst_buf */
    PirInstIdVec *rb = &fn->blocks.data[reg_blk].insts;
    PirValueId rsa_p = pir_emit_ptr_add_const(mod, fn, reg_blk, rb, ap_v, 16u, target, ln, lc);
    PirValueId rsa   = va_emit_load(mod, fn, reg_blk, rb, tptr, rsa_p, 8u, ln, lc, PIR_INVALID_ID);
    PirValueId dst_v = va_ptr_to_val(mod, fn, reg_blk, rb, dst_buf, ln, lc);

    uint32_t gp_i = 0u, fp_i = 0u;
    for (uint32_t k = 0u; k < info.reg_count; ++k) {
        PirType rty = info.regs[k];
        bool is_sse = pir_type_is_float(rty) || rty.kind == PIR_TYPE_VECTOR;
        uint64_t dst_off = info.has_reg_offsets ? info.reg_offsets[k] : ((uint64_t)k * 8u);
        uint64_t rem     = (plan.size > dst_off) ? (plan.size - dst_off) : 0u;
        uint64_t reg_sz  = (rty.kind == PIR_TYPE_VECTOR) ? (uint64_t)(pir_vec_bits(rty.u.vec) / 8u) : 8u;
        uint64_t chunk   = (rem < reg_sz) ? rem : reg_sz;
        if (chunk == 0u) continue;

        PirValueId base_off32 = is_sse ? fp_off_v : gp_off_v;
        uint64_t   delta      = is_sse ? ((uint64_t)fp_i * 16u) : ((uint64_t)gp_i * 8u);
        if (is_sse) fp_i++; else gp_i++;

        PirValueId off64 = pir_lower_emit_un(mod, fn, reg_blk, rb, PIR_OP_ZEXT, ti64,
                                             pir_op_val(base_off32, ti32), ln, lc, PIR_INVALID_ID);
        if (delta > 0u) {
            off64 = pir_lower_emit_bin(mod, fn, reg_blk, rb, PIR_OP_ADD, ti64, 0u,
                                       pir_op_val(off64, ti64), pir_op_imm_i(delta, false, ti64),
                                       ln, lc, PIR_INVALID_ID);
        }
        PirValueId srcp = va_emit_ptr_add_val(mod, fn, reg_blk, rb, rsa, off64, ti64, ln, lc);
        PirValueId dp   = pir_emit_ptr_add_const(mod, fn, reg_blk, rb, dst_v, dst_off, target, ln, lc);
        va_emit_memcpy(mod, target, fn, rb, pir_op_val(dp, tptr), srcp, chunk, 1u, ln, lc);
    }

    if (info.gp_used > 0u) {
        PirValueId ng = pir_lower_emit_bin(mod, fn, reg_blk, rb, PIR_OP_ADD, ti32, 0u,
                                           pir_op_val(gp_off_v, ti32),
                                           pir_op_imm_i((uint64_t)info.gp_used * 8u, false, ti32),
                                           ln, lc, PIR_INVALID_ID);
        va_emit_store(mod, fn, rb, ti32, pir_op_val(ng, ti32), gp_off_p, 4u, ln, lc);
    }
    if (info.fp_used > 0u) {
        PirValueId nf = pir_lower_emit_bin(mod, fn, reg_blk, rb, PIR_OP_ADD, ti32, 0u,
                                           pir_op_val(fp_off_v, ti32),
                                           pir_op_imm_i((uint64_t)info.fp_used * 16u, false, ti32),
                                           ln, lc, PIR_INVALID_ID);
        va_emit_store(mod, fn, rb, ti32, pir_op_val(nf, ti32), fp_off_p, 4u, ln, lc);
    }
    va_emit_jmp(mod, fn, rb, cont_blk, PIR_INVALID_ID, ln, lc);

    /* mem_blk: load overflow_arg_area (@8), align up if align > 8, advance, copy to dst_buf */
    PirInstIdVec *mb = &fn->blocks.data[mem_blk].insts;
    PirValueId cur_oaa = emit_va_cursor_consume(mod, target, fn, mem_blk, mb, ap_v, 8u,
                                                plan.mem_align, plan.mem_step, ln, lc);
    if (plan.size > 0u) {
        va_emit_memcpy(mod, target, fn, mb, dst_buf, cur_oaa, plan.size,
                       plan.align < 8u ? plan.align : 8u, ln, lc);
    }
    va_emit_jmp(mod, fn, mb, cont_blk, PIR_INVALID_ID, ln, lc);
    return true;
}

static bool lower_va_arg_reg_save(PirModule *mod, const PirTargetSpec *target,
                                  PirFunction *fn, PirBlockId b, uint32_t j,
                                  PirInstIdVec *head, const PirInst *inst) {
    bool is_sysv_x64    = (target->arch == PIR_ARCH_X86_64 && target->os != PIR_OS_WINDOWS);
    bool is_aapcs64_lin = (target->arch == PIR_ARCH_ARM64  && target->os != PIR_OS_MACOS && target->os != PIR_OS_WINDOWS);
    bool is_sysv_ppc32  = (target->arch == PIR_ARCH_PPC32);

    if (is_sysv_x64 && inst->op == PIR_OP_VA_ARG_BUF) {
        return lower_va_arg_sysv_agg(mod, target, fn, b, j, head, inst);
    }

    bool is_buf = (inst->op == PIR_OP_VA_ARG_BUF);
    PirVaArgPlan plan;
    pir_abi_plan_va_arg(mod, target, is_buf ? inst->aux_type : inst->ty, is_buf, &plan);

    VaRegSaveLayout ly;
    memset(&ly, 0, sizeof(ly));
    if (is_sysv_x64) {
        /* SysV x64: { gp_offset: i32 @0, fp_offset: i32 @4, overflow_arg_area: ptr @8, reg_save_area: ptr @16 } */
        uint64_t limit    = plan.is_fp ? 176u : 48u;
        uint64_t reg_step = plan.is_fp ? 16u : (plan.mem_step > 8u ? plan.mem_step : 8u);
        ly.idx_field_off = plan.is_fp ? 4u : 0u;
        ly.idx_mem_sc    = PIR_SCALAR_I32;
        ly.work_sc       = PIR_SCALAR_I32;
        ly.idx_step      = reg_step;
        ly.cmp_op        = PIR_OP_CMP_LE_U;
        ly.cmp_limit     = limit - reg_step;
        ly.rsa_field_off = 16u;
        ly.oaa_field_off = 8u;
    } else if (is_aapcs64_lin) {
        /* Linux AAPCS64: { __stack @0, __gr_top @8, __vr_top @16, __gr_offs: i32 @24, __vr_offs: i32 @28 } */
        ly.idx_field_off  = plan.is_fp ? 28u : 24u;
        ly.idx_mem_sc     = PIR_SCALAR_I32;
        ly.work_sc        = PIR_SCALAR_I32;
        ly.idx_align_pow2 = plan.align_gp16 ? 16u : 0u;
        ly.idx_step       = plan.is_hfa ? ((uint64_t)plan.abi.fp_used * 16u)
                          : plan.is_fp  ? 16u : (plan.mem_step > 8u ? plan.mem_step : 8u);
        ly.cmp_after_add  = true;
        ly.cmp_op         = PIR_OP_CMP_LE_S;
        ly.cmp_limit      = 0u;
        ly.rsa_field_off  = plan.is_fp ? 16u : 8u;
        ly.sext_offset    = true;
        ly.exhaust_in_mem = true;
        ly.exhaust_val    = 0u;
        ly.oaa_field_off  = 0u;
    } else if (is_sysv_ppc32) {
        /* SysV PPC32: { gpr: i8 @0, fpr: i8 @1, pad @2, overflow_arg_area @4, reg_save_area @8 } */
        bool need_2gp = (!plan.is_fp && !plan.is_indirect && plan.size > 4u);
        uint32_t reg_cnt = need_2gp ? 2u : 1u;
        ly.idx_field_off  = plan.is_fp ? 1u : 0u;
        ly.idx_mem_sc     = PIR_SCALAR_I8;
        ly.work_sc        = PIR_SCALAR_I32;
        ly.idx_align_pow2 = need_2gp ? 2u : 0u;
        ly.idx_step       = reg_cnt;
        ly.cmp_op         = PIR_OP_CMP_LE_U;
        ly.cmp_limit      = 8u - reg_cnt;
        ly.rsa_field_off  = 8u;
        ly.slot_shift     = plan.is_fp ? 3u : 2u;
        ly.rsa_base_off   = plan.is_fp ? 32u : 0u;
        ly.exhaust_in_mem = true;
        ly.exhaust_val    = 8u;
        ly.oaa_field_off  = 4u;
    } else {
        /* IBM s390x ELF: { __gpr: i64 @0, __fpr: i64 @8, __overflow_arg_area @16, __reg_save_area @24 } */
        uint64_t reg_cnt = (!plan.is_fp && !plan.is_indirect && plan.size > 8u)
                           ? ((plan.mem_step + 7u) / 8u) : 1u;
        ly.idx_field_off  = plan.is_fp ? 8u : 0u;
        ly.idx_mem_sc     = PIR_SCALAR_I64;
        ly.work_sc        = PIR_SCALAR_I64;
        ly.idx_step       = reg_cnt;
        ly.cmp_op         = PIR_OP_CMP_LE_U;
        ly.cmp_limit      = (plan.is_fp ? 4u : 5u) - reg_cnt;
        ly.rsa_field_off  = 24u;
        ly.slot_shift     = 3u;
        ly.rsa_base_off   = plan.is_fp ? 128u : 16u;
        ly.exhaust_in_mem = (reg_cnt > 1u);
        ly.exhaust_val    = 5u;
        ly.oaa_field_off  = 16u;
    }
    return lower_va_arg_reg_save_diamond(mod, target, fn, b, j, head, inst, &plan, &ly);
}

static void lower_va_arg_ptr_cursor(PirModule *mod, const PirTargetSpec *target,
                                    PirFunction *fn, PirBlockId b, PirInstIdVec *out,
                                    const PirInst *inst) {
    /* Darwin ARM64, Win64, & 32-bit pointer-cursor targets: va_list is a flat char * cursor. */
    uint32_t ln = inst->src_line, lc = inst->loc_idx;
    bool is_buf = (inst->op == PIR_OP_VA_ARG_BUF);
    PirVaArgPlan plan;
    pir_abi_plan_va_arg(mod, target, is_buf ? inst->aux_type : inst->ty, is_buf, &plan);
    if (plan.is_empty) return;
    PirValueId ap_v = va_ptr_to_val(mod, fn, b, out, is_buf ? inst->operands[1] : inst->operands[0], ln, lc);
    PirValueId cur_ptr = emit_va_cursor_consume(mod, target, fn, b, out, ap_v, 0u,
                                                plan.mem_align, plan.mem_step, ln, lc);
    emit_va_arg_materialize(mod, target, fn, b, out, inst, &plan, cur_ptr);
}

static PirTypeId ensure_aapcs64_valist_struct(PirModule *mod) {
    static const char *NAME = "__pir_aapcs64_va_list";
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        if (mod->agg_types.data[i].name && strcmp(mod->agg_types.data[i].name, NAME) == 0) {
            return i;
        }
    }
    PirAggDef d;
    memset(&d, 0, sizeof(d));
    d.name        = pir_arena_strdup(&mod->arena, NAME);
    d.kind        = PIR_AGG_STRUCT;
    d.field_count = 5u;
    d.fields      = PIR_ARENA_NEW_ARRAY(&mod->arena, PirType, 5u);
    d.fields[0]   = pir_type_scalar(PIR_SCALAR_PTR);
    d.fields[1]   = pir_type_scalar(PIR_SCALAR_PTR);
    d.fields[2]   = pir_type_scalar(PIR_SCALAR_PTR);
    d.fields[3]   = pir_type_scalar(PIR_SCALAR_I32);
    d.fields[4]   = pir_type_scalar(PIR_SCALAR_I32);
    PirTypeId id  = mod->agg_types.len;
    PIR_VEC_PUSH(&mod->agg_types, d);
    return id;
}

static void va_split_vec_spec(PirVecType vt, uint16_t max_bits, PirType *out_piece, uint32_t *out_cnt) {
    PirScalarType elem = pir_vec_elem_scalar(vt);
    uint32_t lanes = pir_vec_lanes(vt);
    uint16_t bits  = pir_vec_bits(vt);
    if (max_bits < 64u || (max_bits == 64u && (elem == PIR_SCALAR_I64 || elem == PIR_SCALAR_F64))) {
        *out_piece = pir_type_scalar(elem);
        *out_cnt   = lanes;
        return;
    }
    if (max_bits == 128u && bits == 256u) {
        PirVecType half = PIR_VEC_V4I32;
        switch (vt) {
            case PIR_VEC_V32I8:  half = PIR_VEC_V16I8; break;
            case PIR_VEC_V16I16: half = PIR_VEC_V8I16; break;
            case PIR_VEC_V8I32:  half = PIR_VEC_V4I32; break;
            case PIR_VEC_V4I64:  half = PIR_VEC_V2I64; break;
            case PIR_VEC_V8F32:  half = PIR_VEC_V4F32; break;
            case PIR_VEC_V4F64:  half = PIR_VEC_V2F64; break;
            case PIR_VEC_NONE:
            case PIR_VEC_V8I8: case PIR_VEC_V4I16: case PIR_VEC_V2I32: case PIR_VEC_V2F32:
            case PIR_VEC_V16I8: case PIR_VEC_V8I16: case PIR_VEC_V4I32: case PIR_VEC_V2I64:
            case PIR_VEC_V4F32: case PIR_VEC_V2F64:
                half = vt;
                break;
        }
        *out_piece = pir_type_vec(half);
        *out_cnt   = 2u;
        return;
    }
    PirVecType v64 = PIR_VEC_V2I32;
    switch (elem) {
        case PIR_SCALAR_I8:  v64 = PIR_VEC_V8I8;  break;
        case PIR_SCALAR_I16: v64 = PIR_VEC_V4I16; break;
        case PIR_SCALAR_I32: v64 = PIR_VEC_V2I32; break;
        case PIR_SCALAR_F32: v64 = PIR_VEC_V2F32; break;
        case PIR_SCALAR_I64: case PIR_SCALAR_F64: case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR: case PIR_SCALAR_F16:
        case PIR_SCALAR_PTR: case PIR_SCALAR_VALIST: case PIR_SCALAR_VOID:
            *out_piece = pir_type_scalar(elem);
            *out_cnt   = lanes;
            return;
    }
    *out_piece = pir_type_vec(v64);
    *out_cnt   = (uint32_t)(bits / 64u);
}

static bool params_have_valist_byval(const PirParamDecl *params, uint32_t count) {
    for (uint32_t k = 0u; k < count; ++k) {
        if (params[k].abi_kind == PIR_PARAM_BYVAL && is_valist_type(params[k].abi_type)) {
            return true;
        }
    }
    return false;
}

static void rewrite_valist_param_decls(PirModule *mod, const PirTargetSpec *target,
                                       PirParamDecl *params, uint32_t count,
                                       bool is_aapcs64_lin, bool is_ptr_cursor,
                                       PirFunction *defined_fn) {
    PirType tptr  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    uint32_t ptr_al = va_ptr_align(target);
    PirInstIdVec prologue = {0};

    for (uint32_t k = 0u; k < count; ++k) {
        if (params[k].abi_kind != PIR_PARAM_BYVAL || !is_valist_type(params[k].abi_type)) continue;
        if (is_aapcs64_lin) {
            params[k].abi_type = pir_type_agg(ensure_aapcs64_valist_struct(mod));
        } else {
            /* SysV x64 decays va_list[1] -> ptr; Darwin/Win64 passes char* cursor value,
             * so a defined callee spills the incoming cursor into a local slot reusing val_id. */
            params[k].abi_kind = PIR_PARAM_NORMAL;
            params[k].abi_type = tvoid;
            params[k].type     = tptr;
            if (is_ptr_cursor && defined_fn && defined_fn->blocks.len > 0u &&
                params[k].val_id != PIR_INVALID_ID) {
                PirValueId orig_v = params[k].val_id;
                PirValueId raw_p = pir_fn_new_val(mod, defined_fn, "va_in", tptr,
                                                  PIR_INVALID_ID, PIR_INVALID_ID, k);
                params[k].val_id = raw_p;
                params[k].name   = defined_fn->values.data[raw_p].name;

                defined_fn->values.data[orig_v].def_block   = 0u;
                defined_fn->values.data[orig_v].param_index = 0u;
                PirInst al_i = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, defined_fn->src_line, 0u);
                al_i.imm_u64    = target->va_list_size;
                al_i.align      = target->va_list_align;
                al_i.results[0] = orig_v;
                pir_fn_append_inst(defined_fn, &prologue, al_i);
                va_emit_store(mod, defined_fn, &prologue, tptr, pir_op_val(raw_p, tptr),
                              orig_v, ptr_al, defined_fn->src_line, 0u);
            }
        }
    }
    if (defined_fn) {
        pir_fn_prepend_entry_insts(defined_fn, &prologue);
    }
}

bool pir_lower_varargs(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    bool is_sysv_x64    = (target->arch == PIR_ARCH_X86_64 && target->os != PIR_OS_WINDOWS);
    bool is_aapcs64_lin = (target->arch == PIR_ARCH_ARM64  && target->os != PIR_OS_MACOS && target->os != PIR_OS_WINDOWS);
    bool is_ptr_cursor  = !is_sysv_x64 && !is_aapcs64_lin &&
                          target->arch != PIR_ARCH_PPC32 && target->arch != PIR_ARCH_S390X;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    uint32_t ptr_al = va_ptr_align(target);

    /* 1. Rewrite byval(va_list) on call / call_indirect sites and declarations BEFORE cabi runs. */
    bool *fn_has_valist_byval  = (bool *)calloc(mod->funcs.len + 1u, sizeof(bool));
    bool *sig_has_valist_byval = (bool *)calloc(mod->sigs.len + 1u, sizeof(bool));
    if (!fn_has_valist_byval || !sig_has_valist_byval) abort();
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        fn_has_valist_byval[i] = params_have_valist_byval(mod->funcs.data[i].params,
                                                          mod->funcs.data[i].param_count);
    }
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        sig_has_valist_byval[i] = params_have_valist_byval(mod->sigs.data[i].params,
                                                           mod->sigs.data[i].param_count);
    }

    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {0};
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                const PirParamDecl *cal_params = NULL;
                uint32_t cal_pcount = 0u;
                bool has_any = false;
                if ((copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT) &&
                    copy.sig_id < mod->sigs.len) {
                    const PirSigDef *sig = &mod->sigs.data[copy.sig_id];
                    cal_params = sig->params;
                    cal_pcount = sig->param_count;
                    has_any = sig_has_valist_byval[copy.sig_id];
                } else if (copy.op == PIR_OP_CALL && copy.operands[0].kind == PIR_OPER_SYM &&
                           copy.operands[0].u.sym.is_func) {
                    const PirFunction *cal = &mod->funcs.data[copy.operands[0].u.sym.id];
                    cal_params = cal->params;
                    cal_pcount = cal->param_count;
                    has_any = fn_has_valist_byval[copy.operands[0].u.sym.id];
                }
                if ((copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT) && !has_any) {
                    for (uint32_t k = 1u; k < copy.operand_count; ++k) {
                        if (copy.operands[k].call_abi == PIR_PARAM_BYVAL &&
                            is_valist_type(copy.operands[k].call_abi_type)) {
                            has_any = true;
                            break;
                        }
                    }
                }
                if (has_any) {
                    PirOperand *nops = pir_alloc_ops(mod, copy.operand_count);
                    memcpy(nops, copy.operands, copy.operand_count * sizeof(PirOperand));
                    for (uint32_t k = 1u; k < copy.operand_count; ++k) {
                        uint32_t pi = k - 1u;
                        bool is_fixed_vl = (cal_params && pi < cal_pcount &&
                                            cal_params[pi].abi_kind == PIR_PARAM_BYVAL &&
                                            is_valist_type(cal_params[pi].abi_type));
                        bool is_call_vl  = (nops[k].call_abi == PIR_PARAM_BYVAL &&
                                            is_valist_type(nops[k].call_abi_type));
                        if (!is_fixed_vl && !is_call_vl) continue;

                        if (is_ptr_cursor) {
                            PirOperand ptr_op = nops[k];
                            pir_op_strip_call_meta(&ptr_op);
                            PirValueId pv = va_ptr_to_val(mod, fn, b, &out, ptr_op, copy.src_line, copy.loc_idx);
                            PirValueId lv = va_emit_load(mod, fn, b, &out, tptr, pv, ptr_al,
                                                         copy.src_line, copy.loc_idx, PIR_INVALID_ID);
                            nops[k] = pir_op_val(lv, tptr);
                        } else if (is_aapcs64_lin) {
                            if (nops[k].call_abi == PIR_PARAM_BYVAL) {
                                nops[k].call_abi_type = pir_type_agg(ensure_aapcs64_valist_struct(mod));
                            }
                        } else {
                            /* SysV x64: va_list decays to plain ptr. */
                            nops[k].call_abi          = PIR_PARAM_NORMAL;
                            nops[k].call_abi_type     = tvoid;
                            nops[k].type              = tptr;
                            nops[k].has_explicit_type = false;
                        }
                    }
                    fn->insts.data[iid].operands = nops;
                }
                PIR_VEC_PUSH(&out, iid);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
    }
    free(fn_has_valist_byval);
    free(sig_has_valist_byval);

    /* Strip or transform byval(va_list) in function & signature parameter declarations. */
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        PirFunction *f = &mod->funcs.data[i];
        rewrite_valist_param_decls(mod, target, f->params, f->param_count,
                                   is_aapcs64_lin, is_ptr_cursor, f->is_defined ? f : NULL);
    }
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        PirSigDef *s = &mod->sigs.data[i];
        rewrite_valist_param_decls(mod, target, s->params, s->param_count,
                                   is_aapcs64_lin, is_ptr_cursor, NULL);
    }

    /* 1b. Expand oversized vector va_arg (> max_simd_bits) into piece-wise va_args + stack reassembly. */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;
        PirInstIdVec entry_allocas = {0};
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            bool has_ov = false;
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
                if (ins->op == PIR_OP_VA_ARG && ins->ty.kind == PIR_TYPE_VECTOR) {
                    PirVaArgPlan vp;
                    pir_abi_plan_va_arg(mod, target, ins->ty, false, &vp);
                    if (vp.split_vec) { has_ov = true; break; }
                }
            }
            if (!has_ov) continue;
            PirInstIdVec out = {0};
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                bool do_split = false;
                if (copy.op == PIR_OP_VA_ARG && copy.ty.kind == PIR_TYPE_VECTOR) {
                    PirVaArgPlan vp;
                    pir_abi_plan_va_arg(mod, target, copy.ty, false, &vp);
                    do_split = vp.split_vec;
                }
                if (do_split) {
                    PirType pty;
                    uint32_t cnt = 0u;
                    va_split_vec_spec(copy.ty.u.vec, target->caps.max_simd_bits, &pty, &cnt);
                    PirTypeLayout vly = pir_type_layout(mod, target, copy.ty);
                    PirTypeLayout ply = pir_type_layout(mod, target, pty);
                    uint32_t ln = copy.src_line, lc = copy.loc_idx;

                    PirValueId vav_v = pir_fn_emit_entry_alloca(mod, fn, "vav",
                                                                vly.size, vly.align,
                                                                ln, lc, &entry_allocas);
                    for (uint32_t p = 0u; p < cnt; ++p) {
                        PirInst va = pir_make_inst(PIR_OP_VA_ARG, pty, ln, lc);
                        va.operand_count = 1u; va.operands = pir_alloc_ops(mod, 1u);
                        va.operands[0] = copy.operands[0];
                        va.results[0]  = pir_fn_new_val(mod, fn, "vav_p", pty, b, PIR_INVALID_ID, 0u);
                        pir_fn_append_inst(fn, &out, va);

                        PirValueId sp = pir_emit_ptr_add_const(mod, fn, b, &out, vav_v,
                                                               (uint64_t)p * ply.size, target, ln, lc);
                        va_emit_store(mod, fn, &out, pty, pir_op_val(va.results[0], pty),
                                      sp, ply.align, ln, lc);
                    }
                    va_emit_load(mod, fn, b, &out, copy.ty, vav_v, vly.align, ln, lc, copy.results[0]);
                } else {
                    PIR_VEC_PUSH(&out, iid);
                }
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
        pir_fn_prepend_entry_insts(fn, &entry_allocas);
    }

    /* 2. Lower alloca va_list, va_copy, va_end, va_arg, va_arg_buf inside every function. */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;

        /* Loop over blocks; note block splitting appends cont_blk which we continue scanning! */
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {0};
            bool split = false;
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];

                if (copy.op == PIR_OP_ALLOCA && is_valist_type(copy.aux_type)) {
                    PirInst *slot = &fn->insts.data[iid];
                    slot->op       = PIR_OP_ALLOCA_PTR;
                    slot->ty       = tptr;
                    slot->aux_type = tvoid;
                    slot->imm_u64  = target->va_list_size;
                    slot->align    = target->va_list_align;
                    PIR_VEC_PUSH(&out, iid);
                } else if (copy.op == PIR_OP_VA_COPY) {
                    PirInst mc = pir_make_inst(PIR_OP_MEMCPY, tvoid, copy.src_line, copy.loc_idx);
                    mc.align = target->va_list_align;
                    mc.operand_count = 3u; mc.operands = pir_alloc_ops(mod, 3u);
                    mc.operands[0] = copy.operands[0];
                    mc.operands[1] = copy.operands[1];
                    mc.operands[2] = pir_op_imm_i(target->va_list_size, false, idx_ty);
                    pir_fn_append_inst(fn, &out, mc);
                } else if (copy.op == PIR_OP_VA_END) {
                    /* Delete va_end. */
                } else if (copy.op == PIR_OP_VA_ARG || copy.op == PIR_OP_VA_ARG_BUF) {
                    if (is_ptr_cursor) {
                        lower_va_arg_ptr_cursor(mod, target, fn, b, &out, &copy);
                    } else if (lower_va_arg_reg_save(mod, target, fn, b, j, &out, &copy)) {
                        split = true;
                        break;
                    }
                } else {
                    PIR_VEC_PUSH(&out, iid);
                }
            }
            if (!split) {
                PIR_VEC_FREE(&fn->blocks.data[b].insts);
                fn->blocks.data[b].insts = out;
            }
        }
    }
    return true;
}
