/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "lower/lower.h"

#include <stdlib.h>
#include <string.h>

static uint64_t align_up_u64_chk(uint64_t v, uint32_t align, bool *ovf) {
    if (align <= 1u) return v;
    uint64_t m = (uint64_t)align - 1u;
    if (v > UINT64_MAX - m) {
        if (ovf) *ovf = true;
        return UINT64_MAX;
    }
    return (v + m) & ~m;
}

static uint64_t align_up_u64(uint64_t v, uint32_t align) {
    return align_up_u64_chk(v, align, NULL);
}

static bool is_pow2_u64(uint64_t v, uint32_t *out_shift) {
    if (v == 0u || (v & (v - 1u)) != 0u) return false;
    uint32_t s = 0u;
    while (v > 1u) { v >>= 1u; s++; }
    *out_shift = s;
    return true;
}

static PirTypeLayout pir_type_layout_rec(const PirModule *mod, const PirTargetSpec *target,
                                         PirType ty, PirTypeLayout *cache, uint8_t *done,
                                         uint32_t depth) {
    PirTypeLayout res = { 0u, 1u, 0u, false };
    if (depth > 256u) {
        res.overflow = true;
        return res;
    }
    switch (ty.kind) {
        case PIR_TYPE_SCALAR:
            switch (ty.u.scalar) {
                case PIR_SCALAR_VOID:   res.size = 0u; res.align = 1u; break;
                case PIR_SCALAR_I8:     res.size = 1u; res.align = 1u; break;
                case PIR_SCALAR_I16:
                case PIR_SCALAR_F16:    res.size = 2u; res.align = 2u; break;
                case PIR_SCALAR_I32:
                case PIR_SCALAR_F32:    res.size = 4u; res.align = 4u; break;
                case PIR_SCALAR_I64:
                case PIR_SCALAR_F64:    res.size = 8u; res.align = 8u; break;
                case PIR_SCALAR_I128:   res.size = 16u; res.align = 16u; break;
                case PIR_SCALAR_IPTR:
                case PIR_SCALAR_PTR:
                    res.size  = target->ptr_bytes;
                    res.align = target->ptr_bytes;
                    break;
                case PIR_SCALAR_VALIST:
                    res.size  = target->va_list_size;
                    res.align = target->va_list_align;
                    break;
            }
            if (target->arch == PIR_ARCH_AVR) {
                res.align = 1u;
            } else if (target->arch == PIR_ARCH_MSP430 ||
                       target->arch == PIR_ARCH_PIC18 ||
                       target->arch == PIR_ARCH_PIC16 ||
                       target->arch == PIR_ARCH_I8051) {
                if (res.align > 2u) res.align = 2u;
            } else if (target->arch == PIR_ARCH_I386 &&
                       (ty.u.scalar == PIR_SCALAR_I64 || ty.u.scalar == PIR_SCALAR_F64)) {
                /* System V i386 ABI: 64-bit scalars (i64/f64) have 4-byte natural alignment. */
                res.align = 4u;
            }
            return res;
        case PIR_TYPE_VECTOR: {
            uint32_t b = (uint32_t)(pir_vec_bits(ty.u.vec) / 8u);
            res.size  = b;
            res.align = b;
            return res;
        }
        case PIR_TYPE_NAMED_AGG: {
            uint32_t aid = ty.u.agg_id;
            if (aid >= mod->agg_types.len) {
                res.overflow = true;
                return res;
            }
            if (cache && done) {
                if (done[aid] == 1u) return cache[aid];
                if (done[aid] == 2u) {
                    res.overflow = true;
                    return res;
                }
                done[aid] = 2u; /* visiting */
            }
            const PirAggDef *agg = &mod->agg_types.data[aid];
            switch (agg->kind) {
                case PIR_AGG_STRUCT: {
                    uint64_t off = 0u;
                    uint32_t max_al = 1u;
                    for (uint32_t i = 0u; i < agg->field_count; ++i) {
                        PirTypeLayout fl = pir_type_layout_rec(mod, target, agg->fields[i], cache, done, depth + 1u);
                        if (fl.overflow) res.overflow = true;
                        off = align_up_u64_chk(off, fl.align, &res.overflow);
                        if (fl.size > UINT64_MAX - off) {
                            res.overflow = true;
                            off = UINT64_MAX;
                        } else {
                            off += fl.size;
                        }
                        if (fl.align > max_al) max_al = fl.align;
                    }
                    res.size  = align_up_u64_chk(off, max_al, &res.overflow);
                    res.align = max_al;
                    break;
                }
                case PIR_AGG_PACKED_STRUCT: {
                    uint64_t off = 0u;
                    for (uint32_t i = 0u; i < agg->field_count; ++i) {
                        PirTypeLayout fl = pir_type_layout_rec(mod, target, agg->fields[i], cache, done, depth + 1u);
                        if (fl.overflow) res.overflow = true;
                        if (fl.size > UINT64_MAX - off) {
                            res.overflow = true;
                            off = UINT64_MAX;
                        } else {
                            off += fl.size;
                        }
                    }
                    res.size  = off;
                    res.align = 1u;
                    break;
                }
                case PIR_AGG_UNION: {
                    uint64_t max_sz = 0u;
                    uint32_t max_al = 1u;
                    for (uint32_t i = 0u; i < agg->field_count; ++i) {
                        PirTypeLayout fl = pir_type_layout_rec(mod, target, agg->fields[i], cache, done, depth + 1u);
                        if (fl.overflow) res.overflow = true;
                        if (fl.size > max_sz) max_sz = fl.size;
                        if (fl.align > max_al) max_al = fl.align;
                    }
                    res.size  = align_up_u64_chk(max_sz, max_al, &res.overflow);
                    res.align = max_al;
                    break;
                }
                case PIR_AGG_ARRAY: {
                    PirTypeLayout el = pir_type_layout_rec(mod, target, agg->elem_type, cache, done, depth + 1u);
                    if (el.overflow) res.overflow = true;
                    uint64_t stride  = align_up_u64_chk(el.size, el.align, &res.overflow);
                    if (stride > 0u && agg->array_len > UINT64_MAX / stride) {
                        res.overflow = true;
                        res.size = UINT64_MAX;
                    } else {
                        res.size = stride * agg->array_len;
                    }
                    res.align  = el.align;
                    res.stride = stride;
                    break;
                }
                case PIR_AGG_LAYOUT: {
                    for (uint32_t i = 0u; i < agg->field_count; ++i) {
                        PirTypeLayout fl = pir_type_layout_rec(mod, target, agg->fields[i], cache, done, depth + 1u);
                        if (fl.overflow) res.overflow = true;
                    }
                    res.size  = agg->explicit_size;
                    res.align = agg->min_align ? agg->min_align : 1u;
                    break;
                }
            }
            if (agg->min_align > res.align) {
                res.align = agg->min_align;
                res.size  = align_up_u64_chk(res.size, res.align, &res.overflow);
            }
            uint64_t max_sz = pir_max_alloc_bytes(target->ptr_bytes);
            if (res.size > max_sz || res.stride > max_sz) {
                res.overflow = true;
            }
            if (cache && done && aid < mod->agg_types.len) {
                cache[aid] = res;
                done[aid] = 1u;
            }
            return res;
        }
    }
    return res;
}

PirTypeLayout pir_type_layout(const PirModule *mod, const PirTargetSpec *target, PirType ty) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || !mod || mod->agg_types.len == 0u) {
        return pir_type_layout_rec(mod, target, ty, NULL, NULL, 0u);
    }
    uint32_t n = mod->agg_types.len;
    PirTypeLayout stack_cache[64];
    uint8_t stack_done[64];
    PirTypeLayout *cache = stack_cache;
    uint8_t *done = stack_done;
    if (n > 64u) {
        cache = (PirTypeLayout *)calloc(n, sizeof(PirTypeLayout));
        done  = (uint8_t *)calloc(n, sizeof(uint8_t));
        if (!cache || !done) abort();
    } else {
        memset(done, 0, n);
    }
    PirTypeLayout res = pir_type_layout_rec(mod, target, ty, cache, done, 0u);
    if (n > 64u) {
        free(cache);
        free(done);
    }
    return res;
}

uint64_t pir_field_offset(const PirModule *mod, const PirTargetSpec *target,
                          PirTypeId agg_id, uint32_t field_idx) {
    const PirAggDef *agg = &mod->agg_types.data[agg_id];
    if (agg->kind == PIR_AGG_UNION || agg->kind == PIR_AGG_ARRAY) {
        return 0u;
    }
    if (agg->kind == PIR_AGG_LAYOUT) {
        return (field_idx < agg->field_count && agg->field_offsets) ? agg->field_offsets[field_idx] : 0u;
    }
    uint64_t off = 0u;
    for (uint32_t i = 0u; i < field_idx; ++i) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
        if (agg->kind == PIR_AGG_STRUCT) {
            off = align_up_u64(off, fl.align);
        }
        off += fl.size;
    }
    if (agg->kind == PIR_AGG_STRUCT && field_idx < agg->field_count) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[field_idx]);
        off = align_up_u64(off, fl.align);
    }
    return off;
}

static PirValueId emit_ptr_add_const(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                                     PirInstIdVec *out, PirOperand base, uint64_t offset,
                                     PirType idx_ty, uint32_t line, uint32_t loc) {
    if (offset == 0u && base.kind == PIR_OPER_VAL) {
        return base.u.val;
    }
    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, line, loc);
    pa.flags         = PIR_FLAG_INBOUNDS;
    pa.operand_count = 2u;
    pa.operands      = pir_alloc_ops(mod, 2u);
    pa.operands[0]   = base;
    pa.operands[1]   = pir_op_imm_i(offset, false, idx_ty);
    pa.results[0]    = pir_fn_new_val(mod, fn, "gep",
                                      base.type.kind == PIR_TYPE_SCALAR && base.type.u.scalar == PIR_SCALAR_PTR
                                      ? base.type : pir_type_scalar(PIR_SCALAR_PTR),
                                      blk_id, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, pa);
    return pa.results[0];
}

static PirScalarType pick_chunk_type(uint64_t rem, uint32_t align, uint32_t *out_bytes) {
    if (rem >= 8u && align >= 8u) { *out_bytes = 8u; return PIR_SCALAR_I64; }
    if (rem >= 4u && align >= 4u) { *out_bytes = 4u; return PIR_SCALAR_I32; }
    if (rem >= 2u && align >= 2u) { *out_bytes = 2u; return PIR_SCALAR_I16; }
    *out_bytes = 1u;
    return PIR_SCALAR_I8;
}

static void lower_volatile_mem_intrinsic(PirModule *mod, const PirTargetSpec *target,
                                         PirFuncId fi, PirBlockId blk_id, uint32_t inst_pos,
                                         uint32_t old_len, PirInstIdVec *out,
                                         const PirInst *inst) {
    PirFunction *fn = &mod->funcs.data[fi];
    PirType t8     = pir_type_scalar(PIR_SCALAR_I8);
    PirType tvoid  = pir_type_scalar(PIR_SCALAR_VOID);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t ln = inst->src_line, lc = inst->loc_idx;

    PirOperand dst = inst->operands[0];
    PirOperand src = inst->operands[1];
    PirOperand len = inst->operands[2];
    PirType dst_pty = (dst.type.kind == PIR_TYPE_SCALAR && dst.type.u.scalar == PIR_SCALAR_PTR)
                      ? dst.type : pir_type_scalar(PIR_SCALAR_PTR);
    PirType src_pty = (src.type.kind == PIR_TYPE_SCALAR && src.type.u.scalar == PIR_SCALAR_PTR)
                      ? src.type : pir_type_scalar(PIR_SCALAR_PTR);

    /* Normalize length to target pointer-index integer width. */
    PirOperand n_op = len;
    if (len.kind == PIR_OPER_IMM_INT) {
        uint64_t lv = len.u.imm_int.is_negative ? (UINT64_C(0) - len.u.imm_int.lo) : len.u.imm_int.lo;
        n_op = pir_op_imm_i(lv & pir_ptr_int_mask(target->ptr_bytes), false, idx_ty);
    } else if (!pir_type_eq(len.type, idx_ty)) {
        uint32_t lbits = pir_type_bits(len.type, target->ptr_bytes);
        uint32_t ibits = (uint32_t)target->ptr_bytes * 8u;
        PirInst cv = pir_make_inst(lbits > ibits ? PIR_OP_TRUNC : PIR_OP_ZEXT, idx_ty, ln, lc);
        cv.operand_count = 1u; cv.operands = pir_alloc_ops(mod, 1u);
        cv.operands[0] = len;
        cv.results[0]  = pir_fn_new_val(mod, fn, "vmlen", idx_ty, blk_id, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, out, cv);
        n_op = pir_op_val(cv.results[0], idx_ty);
    }

    PirValueId is_bwd = PIR_INVALID_ID;
    PirValueId last_idx = PIR_INVALID_ID;
    if (inst->op == PIR_OP_MEMMOVE) {
        PirInst cg = pir_make_inst(PIR_OP_CMP_GT_U, dst_pty, ln, lc);
        cg.operand_count = 2u; cg.operands = pir_alloc_ops(mod, 2u);
        cg.operands[0] = dst; cg.operands[1] = src;
        cg.results[0]  = pir_fn_new_val(mod, fn, "vmbwd", t8, blk_id, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, out, cg);
        is_bwd = cg.results[0];

        PirInst lm1 = pir_make_inst(PIR_OP_SUB, idx_ty, ln, lc);
        lm1.flags = PIR_FLAG_WRAP;
        lm1.operand_count = 2u; lm1.operands = pir_alloc_ops(mod, 2u);
        lm1.operands[0] = n_op; lm1.operands[1] = pir_op_imm_i(1u, false, idx_ty);
        lm1.results[0]  = pir_fn_new_val(mod, fn, "vmlast", idx_ty, blk_id, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, out, lm1);
        last_idx = lm1.results[0];
    }

    PirBlockId hdr_b  = pir_fn_new_block(mod, fn, "vm_hdr", ln);
    PirBlockId body_b = pir_fn_new_block(mod, fn, "vm_body", ln);
    PirBlockId cont_b = pir_fn_new_block(mod, fn, "vm_cont", ln);

    PirValueId iv = pir_fn_new_val(mod, fn, "vmi", idx_ty, hdr_b, PIR_INVALID_ID, 0u);
    PIR_VEC_PUSH(&fn->blocks.data[hdr_b].params, iv);

    /* Jump from current block to loop header with i = 0. */
    PirInst jh = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
    jh.targets[0].target    = hdr_b;
    jh.targets[0].arg_count = 1u;
    jh.targets[0].args      = pir_alloc_ops(mod, 1u);
    jh.targets[0].args[0]   = pir_op_imm_i(0u, false, idx_ty);
    pir_fn_append_inst(fn, out, jh);

    /* Header: br (i < n), body, cont */
    PirInst lt = pir_make_inst(PIR_OP_CMP_LT_U, idx_ty, ln, lc);
    lt.operand_count = 2u; lt.operands = pir_alloc_ops(mod, 2u);
    lt.operands[0] = pir_op_val(iv, idx_ty); lt.operands[1] = n_op;
    lt.results[0]  = pir_fn_new_val(mod, fn, "vmc", t8, hdr_b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, &fn->blocks.data[hdr_b].insts, lt);

    PirInst br = pir_make_inst(PIR_OP_BR, tvoid, ln, lc);
    br.operand_count = 1u; br.operands = pir_alloc_ops(mod, 1u);
    br.operands[0] = pir_op_val(lt.results[0], t8);
    br.targets[0].target = body_b;
    br.targets[1].target = cont_b;
    pir_fn_append_inst(fn, &fn->blocks.data[hdr_b].insts, br);

    /* Body: compute byte offset (forward or backward for memmove), volatile load/store, i+1. */
    PirOperand off_op = pir_op_val(iv, idx_ty);
    if (inst->op == PIR_OP_MEMMOVE) {
        PirInst rev = pir_make_inst(PIR_OP_SUB, idx_ty, ln, lc);
        rev.flags = PIR_FLAG_WRAP;
        rev.operand_count = 2u; rev.operands = pir_alloc_ops(mod, 2u);
        rev.operands[0] = pir_op_val(last_idx, idx_ty);
        rev.operands[1] = pir_op_val(iv, idx_ty);
        rev.results[0]  = pir_fn_new_val(mod, fn, "vmrev", idx_ty, body_b, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, rev);

        PirInst sel = pir_make_inst(PIR_OP_SELECT, idx_ty, ln, lc);
        sel.operand_count = 3u; sel.operands = pir_alloc_ops(mod, 3u);
        sel.operands[0] = pir_op_val(is_bwd, t8);
        sel.operands[1] = pir_op_val(rev.results[0], idx_ty);
        sel.operands[2] = pir_op_val(iv, idx_ty);
        sel.results[0]  = pir_fn_new_val(mod, fn, "vmoff", idx_ty, body_b, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, sel);
        off_op = pir_op_val(sel.results[0], idx_ty);
    }

    PirOperand byte_op = src;
    if (inst->op != PIR_OP_MEMSET) {
        PirInst spa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
        spa.flags = PIR_FLAG_INBOUNDS;
        spa.operand_count = 2u; spa.operands = pir_alloc_ops(mod, 2u);
        spa.operands[0] = src; spa.operands[1] = off_op;
        spa.results[0]  = pir_fn_new_val(mod, fn, "vmsp", src_pty, body_b, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, spa);

        PirInst ld = pir_make_inst(PIR_OP_LOAD, t8, ln, lc);
        ld.align = 1u; ld.flags = PIR_FLAG_VOLATILE;
        ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
        ld.operands[0] = pir_op_val(spa.results[0], src_pty);
        ld.results[0]  = pir_fn_new_val(mod, fn, "vmb", t8, body_b, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, ld);
        byte_op = pir_op_val(ld.results[0], t8);
    }

    PirInst dpa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
    dpa.flags = PIR_FLAG_INBOUNDS;
    dpa.operand_count = 2u; dpa.operands = pir_alloc_ops(mod, 2u);
    dpa.operands[0] = dst; dpa.operands[1] = off_op;
    dpa.results[0]  = pir_fn_new_val(mod, fn, "vmdp", dst_pty, body_b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, dpa);

    PirInst st = pir_make_inst(PIR_OP_STORE, t8, ln, lc);
    st.align = 1u; st.flags = PIR_FLAG_VOLATILE;
    st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
    st.operands[0] = byte_op;
    st.operands[1] = pir_op_val(dpa.results[0], dst_pty);
    pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, st);

    PirInst inc = pir_make_inst(PIR_OP_ADD, idx_ty, ln, lc);
    inc.flags = PIR_FLAG_WRAP;
    inc.operand_count = 2u; inc.operands = pir_alloc_ops(mod, 2u);
    inc.operands[0] = pir_op_val(iv, idx_ty);
    inc.operands[1] = pir_op_imm_i(1u, false, idx_ty);
    inc.results[0]  = pir_fn_new_val(mod, fn, "vmi1", idx_ty, body_b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, inc);

    PirInst jb = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
    jb.targets[0].target    = hdr_b;
    jb.targets[0].arg_count = 1u;
    jb.targets[0].args      = pir_alloc_ops(mod, 1u);
    jb.targets[0].args[0]   = pir_op_val(inc.results[0], idx_ty);
    pir_fn_append_inst(fn, &fn->blocks.data[body_b].insts, jb);

    /* Move remaining instructions of blk_id into cont_b and update def_block. */
    for (uint32_t k = inst_pos + 1u; k < old_len; ++k) {
        PirInstId rem_id = fn->blocks.data[blk_id].insts.data[k];
        PIR_VEC_PUSH(&fn->blocks.data[cont_b].insts, rem_id);
        const PirInst *ri = &fn->insts.data[rem_id];
        uint32_t rcnt = pir_inst_result_count(ri);
        for (uint32_t r = 0u; r < rcnt; ++r) {
            PirValueId rv = pir_inst_result(ri, r);
            if (rv != PIR_INVALID_ID && rv < fn->values.len) {
                fn->values.data[rv].def_block = cont_b;
            }
        }
    }
}

static bool lower_mem_intrinsic(PirModule *mod, const PirTargetSpec *target,
                                PirFuncId fi, PirBlockId blk_id, PirInstIdVec *out,
                                const PirInst *inst, PirDiag *diag) {
    PirFunction *fn = &mod->funcs.data[fi];
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirOperand dst = inst->operands[0];
    PirOperand src = inst->operands[1];
    PirOperand len = inst->operands[2];
    uint32_t al = inst->align;

    bool const_small = (len.kind == PIR_OPER_IMM_INT &&
                        (!len.u.imm_int.is_negative || len.u.imm_int.lo == 0u) &&
                        len.u.imm_int.hi == 0u && len.u.imm_int.lo <= 64u);

    if (const_small && len.u.imm_int.lo == 0u) {
        return true;
    }

    if (const_small && inst->op == PIR_OP_MEMSET && src.kind == PIR_OPER_IMM_INT) {
        uint64_t total = len.u.imm_int.lo;
        uint8_t byte_v = (uint8_t)(src.u.imm_int.is_negative
                                   ? (UINT64_C(0) - src.u.imm_int.lo)
                                   : src.u.imm_int.lo);
        uint64_t rep64 = (uint64_t)byte_v * 0x0101010101010101ULL;
        uint64_t off = 0u;
        while (off < total) {
            uint32_t csz = 1u;
            PirScalarType ct = pick_chunk_type(total - off, al, &csz);
            PirValueId dp = emit_ptr_add_const(mod, fn, blk_id, out, dst, off, idx_ty,
                                               inst->src_line, inst->loc_idx);
            uint64_t val = (csz == 8u) ? rep64 : (rep64 & (((uint64_t)1u << (csz * 8u)) - 1u));
            PirInst st = pir_make_inst(PIR_OP_STORE, pir_type_scalar(ct),
                                       inst->src_line, inst->loc_idx);
            st.align         = csz;
            st.operand_count = 2u;
            st.operands      = pir_alloc_ops(mod, 2u);
            st.operands[0]   = pir_op_imm_i(val, false, pir_type_scalar(ct));
            st.operands[1]   = pir_op_val(dp, pir_type_scalar(PIR_SCALAR_PTR));
            pir_fn_append_inst(fn, out, st);
            off += csz;
        }
        return true;
    }

    /* Large or dynamic length -> extern C call (@memcpy / @memmove / @memset). */
    const char *cname = (inst->op == PIR_OP_MEMCPY)  ? "memcpy"
                      : (inst->op == PIR_OP_MEMMOVE) ? "memmove" : "memset";
    PirType ptys[3];
    ptys[0] = pir_type_scalar(PIR_SCALAR_PTR);
    ptys[1] = (inst->op == PIR_OP_MEMSET) ? pir_type_scalar(PIR_SCALAR_I32)
                                          : pir_type_scalar(PIR_SCALAR_PTR);
    ptys[2] = idx_ty;
    PirFuncId cid = pir_ensure_verified_extern_func(mod, cname, ptys, 3u,
                                                    pir_type_scalar(PIR_SCALAR_PTR),
                                                    inst->src_line,
                                                    "memory intrinsic lowering", diag);
    if (cid == PIR_INVALID_ID) {
        return false;
    }
    fn = &mod->funcs.data[fi]; /* Re-fetch after potential mod->funcs realloc */

    PirOperand arg1 = src;
    if (inst->op == PIR_OP_MEMSET) {
        if (src.kind == PIR_OPER_IMM_INT) {
            uint8_t byte_v = (uint8_t)(src.u.imm_int.is_negative
                                       ? (UINT64_C(0) - src.u.imm_int.lo)
                                       : src.u.imm_int.lo);
            arg1 = pir_op_imm_i((uint64_t)byte_v, false, pir_type_scalar(PIR_SCALAR_I32));
        } else {
            PirInst z = pir_make_inst(PIR_OP_ZEXT, pir_type_scalar(PIR_SCALAR_I32),
                                      inst->src_line, inst->loc_idx);
            z.operand_count = 1u;
            z.operands      = pir_alloc_ops(mod, 1u);
            z.operands[0]   = src;
            z.results[0]    = pir_fn_new_val(mod, fn, "ms_b", pir_type_scalar(PIR_SCALAR_I32),
                                             blk_id, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, z);
            arg1 = pir_op_val(z.results[0], pir_type_scalar(PIR_SCALAR_I32));
        }
    }

    PirOperand arg2 = len;
    if (!pir_type_eq(arg2.type, idx_ty)) {
        if (arg2.kind == PIR_OPER_IMM_INT) {
            if (idx_ty.u.scalar == PIR_SCALAR_I32 ||
                (arg2.type.kind == PIR_TYPE_SCALAR && arg2.type.u.scalar == PIR_SCALAR_I32)) {
                uint32_t v32 = arg2.u.imm_int.is_negative
                               ? (0u - (uint32_t)arg2.u.imm_int.lo)
                               : (uint32_t)arg2.u.imm_int.lo;
                arg2.u.imm_int.lo          = (uint64_t)v32;
                arg2.u.imm_int.hi          = 0u;
                arg2.u.imm_int.is_negative = false;
            }
            arg2.type = idx_ty;
        } else {
            PirOpcode cop = (idx_ty.u.scalar == PIR_SCALAR_I64) ? PIR_OP_ZEXT : PIR_OP_TRUNC;
            PirInst c = pir_make_inst(cop, idx_ty, inst->src_line, inst->loc_idx);
            c.operand_count = 1u;
            c.operands      = pir_alloc_ops(mod, 1u);
            c.operands[0]   = len;
            c.results[0]    = pir_fn_new_val(mod, fn, "mlen", idx_ty, blk_id, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, c);
            arg2 = pir_op_val(c.results[0], idx_ty);
        }
    }

    PirInst call = pir_make_inst(PIR_OP_CALL, pir_type_scalar(PIR_SCALAR_PTR),
                                 inst->src_line, inst->loc_idx);
    call.flags         = PIR_FLAG_NOUNWIND;
    call.operand_count = 4u;
    call.operands      = pir_alloc_ops(mod, 4u);
    call.operands[0]   = pir_op_sym_func(mod->funcs.data[cid].name, cid);
    call.operands[1]   = dst;
    call.operands[2]   = arg1;
    call.operands[3]   = arg2;
    pir_fn_append_inst(fn, out, call);
    return true;
}

typedef PIR_VEC(PirGlobalItem) GItemVec;

static void emit_zero_gitem(GItemVec *out, uint64_t len) {
    if (len == 0u) return;
    if (out->len > 0u && out->data[out->len - 1u].kind == PIR_GITEM_ZERO) {
        out->data[out->len - 1u].len += len;
        return;
    }
    PirGlobalItem zi;
    memset(&zi, 0, sizeof(zi));
    zi.kind = PIR_GITEM_ZERO;
    zi.len  = len;
    PIR_VEC_PUSH(out, zi);
}

static void emit_bytes_gitem(PirModule *mod, GItemVec *out, const uint8_t *buf, uint64_t len) {
    if (len == 0u) return;
    uint8_t *copy = PIR_ARENA_NEW_ARRAY(&mod->arena, uint8_t, len);
    memcpy(copy, buf, (size_t)len);
    PirGlobalItem bi;
    memset(&bi, 0, sizeof(bi));
    bi.kind  = PIR_GITEM_BYTES;
    bi.bytes = copy;
    bi.len   = len;
    PIR_VEC_PUSH(out, bi);
}

static void encode_u64_bytes(uint8_t *buf, uint64_t val, uint32_t sz, bool be) {
    for (uint32_t i = 0u; i < sz; ++i) {
        uint32_t sh = be ? ((sz - 1u - i) * 8u) : (i * 8u);
        buf[i] = (uint8_t)((val >> sh) & 0xFFu);
    }
}

static bool pir_agg_is_pad_only_rec(const PirModule *mod, PirType ty, int8_t *cache, uint32_t depth) {
    if (depth > 256u || !mod || ty.kind != PIR_TYPE_NAMED_AGG || ty.u.agg_id >= mod->agg_types.len) {
        return false;
    }
    uint32_t aid = ty.u.agg_id;
    if (cache) {
        if (cache[aid] == 1) return true;
        if (cache[aid] == 0 || cache[aid] == 2) return false;
        cache[aid] = 2; /* visiting */
    }
    const PirAggDef *agg = &mod->agg_types.data[aid];
    bool res = false;
    switch (agg->kind) {
        case PIR_AGG_ARRAY:
            res = (agg->array_len == 0u || pir_agg_is_pad_only_rec(mod, agg->elem_type, cache, depth + 1u));
            break;
        case PIR_AGG_STRUCT:
        case PIR_AGG_PACKED_STRUCT:
        case PIR_AGG_UNION:
        case PIR_AGG_LAYOUT:
            res = true;
            for (uint32_t f = 0u; f < agg->field_count && res; ++f) {
                if (!pir_agg_is_pad_only_rec(mod, agg->fields[f], cache, depth + 1u)) res = false;
            }
            break;
    }
    if (cache) cache[aid] = res ? 1 : 0;
    return res;
}

bool pir_agg_is_pad_only_cached(const PirModule *mod, PirType ty, int8_t *cache) {
    return pir_agg_is_pad_only_rec(mod, ty, cache, 0u);
}

bool pir_agg_is_pad_only(const PirModule *mod, PirType ty) {
    if (ty.kind != PIR_TYPE_NAMED_AGG || !mod || mod->agg_types.len == 0u) return false;
    int8_t stack_cache[64];
    int8_t *cache = (mod->agg_types.len <= 64u) ? stack_cache : (int8_t *)malloc(mod->agg_types.len);
    if (!cache) abort();
    memset(cache, -1, mod->agg_types.len);
    bool r = pir_agg_is_pad_only_rec(mod, ty, cache, 0u);
    if (cache != stack_cache) free(cache);
    return r;
}

static void pir_agg_init_walk_rec(const PirModule *mod, const PirTargetSpec *target,
                                  PirType ty, const PirGlobalItem *items, uint32_t item_count,
                                  uint32_t *idx, int8_t *pad_cache,
                                  const PirAggInitVisitor *vis, void *ctx, uint32_t depth) {
    PirTypeLayout ly = { 0u, 1u, 0u, false };
    if (vis->emit_implicit_zeros && target) {
        ly = pir_type_layout(mod, target, ty);
        if (ly.size == 0u) return;
    }
    if (depth > 256u) {
        if (vis->on_depth_exceeded) vis->on_depth_exceeded(ctx);
        if (vis->emit_implicit_zeros && vis->on_gap) vis->on_gap(ly.size, ctx);
        return;
    }
    /* Padding / pad-only fields never consume any initializer items (not even zeroinit). */
    if (pir_agg_is_pad_only_cached(mod, ty, pad_cache)) {
        if (vis->emit_implicit_zeros && vis->on_gap) vis->on_gap(ly.size, ctx);
        return;
    }
    if (*idx >= item_count) {
        if (vis->emit_implicit_zeros && vis->on_gap) vis->on_gap(ly.size, ctx);
        return;
    }
    if (items[*idx].kind == PIR_GITEM_ZERO) {
        const PirGlobalItem *zi = &items[*idx];
        bool consume_whole = (ty.kind == PIR_TYPE_SCALAR);
        if (zi->len != 0u && target && !vis->emit_implicit_zeros) {
            ly = pir_type_layout(mod, target, ty);
        }
        if (!consume_whole) {
            if (zi->len != 0u) {
                if (target) {
                    consume_whole = (ly.overflow || zi->len >= ly.size);
                } else {
                    consume_whole = (depth > 0u || item_count == 1u);
                }
            } else {
                consume_whole = !(depth == 0u && item_count > 1u);
            }
        }
        if (consume_whole) {
            (*idx)++;
            if (vis->on_zero) vis->on_zero(ty, zi, ly.size, ctx);
            return;
        }
    }
    if (ty.kind == PIR_TYPE_SCALAR) {
        const PirGlobalItem *it = &items[(*idx)++];
        if (vis->on_scalar) vis->on_scalar(ty.u.scalar, it, ly.size, ctx);
        return;
    }
    if (ty.kind == PIR_TYPE_VECTOR) {
        PirType ety = pir_type_scalar(pir_vec_elem_scalar(ty.u.vec));
        uint32_t lanes = pir_vec_lanes(ty.u.vec);
        for (uint32_t l = 0u; l < lanes; ++l) {
            if (!vis->emit_implicit_zeros && *idx >= item_count) break;
            pir_agg_init_walk_rec(mod, target, ety, items, item_count, idx, pad_cache, vis, ctx, depth + 1u);
        }
        return;
    }
    if (ty.u.agg_id >= mod->agg_types.len) return;
    const PirAggDef *ad = &mod->agg_types.data[ty.u.agg_id];
    switch (ad->kind) {
        case PIR_AGG_ARRAY:
            if (pir_agg_is_pad_only_cached(mod, ad->elem_type, pad_cache)) {
                if (vis->emit_implicit_zeros && vis->on_gap) vis->on_gap(ly.size, ctx);
            } else if (*idx < item_count && items[*idx].kind == PIR_GITEM_BYTES &&
                       ad->elem_type.kind == PIR_TYPE_SCALAR &&
                       ad->elem_type.u.scalar == PIR_SCALAR_I8) {
                const PirGlobalItem *bi = &items[(*idx)++];
                if (vis->on_i8_string) vis->on_i8_string(ad->array_len, ly.size, bi, ctx);
            } else {
                PirTypeLayout el = { 0u, 1u, 0u, false };
                if (vis->emit_implicit_zeros && target) {
                    el = pir_type_layout(mod, target, ad->elem_type);
                }
                for (uint64_t k = 0u; k < ad->array_len; ++k) {
                    if (*idx >= item_count) {
                        if (vis->emit_implicit_zeros && vis->on_gap) {
                            vis->on_gap((ad->array_len - k) * ly.stride, ctx);
                        }
                        break;
                    }
                    uint32_t before = *idx;
                    pir_agg_init_walk_rec(mod, target, ad->elem_type, items, item_count, idx, pad_cache, vis, ctx, depth + 1u);
                    if (vis->emit_implicit_zeros && vis->on_gap && ly.stride > el.size) {
                        vis->on_gap(ly.stride - el.size, ctx);
                    }
                    if (*idx == before) {
                        if (vis->emit_implicit_zeros && vis->on_gap && k + 1u < ad->array_len) {
                            vis->on_gap((ad->array_len - k - 1u) * ly.stride, ctx);
                        }
                        break;
                    }
                }
                if (vis->emit_implicit_zeros && vis->on_gap) {
                    uint64_t emitted = ad->array_len * ly.stride;
                    if (ly.size > emitted) vis->on_gap(ly.size - emitted, ctx);
                }
            }
            break;
        case PIR_AGG_STRUCT:
        case PIR_AGG_PACKED_STRUCT:
        case PIR_AGG_LAYOUT: {
            uint64_t off = 0u;
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                if (!vis->emit_implicit_zeros && *idx >= item_count) break;
                PirTypeLayout fl = { 0u, 1u, 0u, false };
                if (vis->emit_implicit_zeros && target) {
                    fl = pir_type_layout(mod, target, ad->fields[f]);
                    uint64_t next_off = (ad->kind == PIR_AGG_LAYOUT)
                                        ? (ad->field_offsets ? ad->field_offsets[f] : 0u)
                                        : (ad->kind == PIR_AGG_STRUCT ? align_up_u64(off, fl.align) : off);
                    if (next_off > off && vis->on_gap) vis->on_gap(next_off - off, ctx);
                    off = next_off;
                }
                uint32_t before = *idx;
                pir_agg_init_walk_rec(mod, target, ad->fields[f], items, item_count, idx, pad_cache, vis, ctx, depth + 1u);
                if (vis->emit_implicit_zeros) {
                    off += fl.size;
                } else if (*idx == before && !pir_agg_is_pad_only_cached(mod, ad->fields[f], pad_cache)) {
                    break;
                }
            }
            if (vis->emit_implicit_zeros && vis->on_gap && ly.size > off) {
                vis->on_gap(ly.size - off, ctx);
            }
            break;
        }
        case PIR_AGG_UNION:
            if (ad->field_count > 0u) {
                if (*idx < item_count && items[*idx].kind == PIR_GITEM_RELOC) {
                    bool has_ptr = false;
                    for (uint32_t f = 0u; f < ad->field_count; ++f) {
                        if (ad->fields[f].kind == PIR_TYPE_SCALAR &&
                            ad->fields[f].u.scalar == PIR_SCALAR_PTR) {
                            has_ptr = true;
                            break;
                        }
                    }
                    if (has_ptr) {
                        const PirGlobalItem *ri = &items[(*idx)++];
                        if (vis->on_union_reloc) vis->on_union_reloc(ri, ctx);
                        if (vis->emit_implicit_zeros && target && vis->on_gap && ly.size > target->ptr_bytes) {
                            vis->on_gap(ly.size - target->ptr_bytes, ctx);
                        }
                        break;
                    }
                }
                pir_agg_init_walk_rec(mod, target, ad->fields[0], items, item_count, idx, pad_cache, vis, ctx, depth + 1u);
                if (vis->emit_implicit_zeros && target && vis->on_gap) {
                    PirTypeLayout f0_ly = pir_type_layout(mod, target, ad->fields[0]);
                    if (ly.size > f0_ly.size) vis->on_gap(ly.size - f0_ly.size, ctx);
                }
            } else if (vis->emit_implicit_zeros && vis->on_gap) {
                vis->on_gap(ly.size, ctx);
            }
            break;
    }
}

uint32_t pir_agg_init_walk(const PirModule *mod, const PirTargetSpec *target,
                           PirType ty, const PirGlobalItem *items, uint32_t item_count,
                           int8_t *pad_cache, const PirAggInitVisitor *vis, void *ctx) {
    uint32_t idx = 0u;
    pir_agg_init_walk_rec(mod, target, ty, items, item_count, &idx, pad_cache, vis, ctx, 0u);
    return idx;
}

typedef struct {
    PirModule           *mod;
    const PirTargetSpec *target;
    GItemVec            *out;
} FlattenCtx;

static void flatten_on_gap(uint64_t bytes, void *ctx) {
    FlattenCtx *fc = (FlattenCtx *)ctx;
    emit_zero_gitem(fc->out, bytes);
}

static void flatten_on_zero(PirType ty, const PirGlobalItem *item, uint64_t byte_size, void *ctx) {
    (void)ty;
    (void)item;
    FlattenCtx *fc = (FlattenCtx *)ctx;
    emit_zero_gitem(fc->out, byte_size);
}

static void flatten_on_scalar(PirScalarType sc, const PirGlobalItem *it, uint64_t byte_size, void *ctx) {
    FlattenCtx *fc = (FlattenCtx *)ctx;
    if (it->kind == PIR_GITEM_ZERO) {
        emit_zero_gitem(fc->out, byte_size);
    } else if (it->kind == PIR_GITEM_RELOC) {
        PIR_VEC_PUSH(fc->out, *it);
    } else if (it->kind == PIR_GITEM_BYTES) {
        uint64_t copy_n = (it->len < byte_size) ? it->len : byte_size;
        emit_bytes_gitem(fc->mod, fc->out, it->bytes, copy_n);
        if (copy_n < byte_size) emit_zero_gitem(fc->out, byte_size - copy_n);
    } else if (it->kind == PIR_GITEM_FLOAT) {
        if (sc == PIR_SCALAR_F16) {
            uint16_t hb = (uint16_t)(it->float_bits & 0xFFFFu);
            if (it->item_scalar != PIR_SCALAR_F16) {
                uint32_t fb = it->has_f32_bits ? it->float32_bits : 0u;
                if (!it->has_f32_bits) {
                    double dv = 0.0;
                    memcpy(&dv, &it->float_bits, 8u);
                    float fv = (float)dv;
                    memcpy(&fb, &fv, 4u);
                }
                hb = pir_f32_to_f16_bits(fb);
            }
            uint8_t buf[2];
            encode_u64_bytes(buf, (uint64_t)hb, 2u, fc->target->is_big_endian);
            emit_bytes_gitem(fc->mod, fc->out, buf, 2u);
        } else if (sc == PIR_SCALAR_F32) {
            uint32_t fb = 0u;
            if (it->has_f32_bits) {
                fb = it->float32_bits;
            } else {
                double dv = 0.0;
                memcpy(&dv, &it->float_bits, 8u);
                float fv = (float)dv;
                memcpy(&fb, &fv, 4u);
            }
            uint8_t buf[4];
            encode_u64_bytes(buf, (uint64_t)fb, 4u, fc->target->is_big_endian);
            emit_bytes_gitem(fc->mod, fc->out, buf, 4u);
        } else {
            uint8_t buf[8];
            encode_u64_bytes(buf, it->float_bits, 8u, fc->target->is_big_endian);
            emit_bytes_gitem(fc->mod, fc->out, buf, 8u);
        }
    } else if (it->kind == PIR_GITEM_INT) {
        uint64_t lo = it->int_lo;
        uint64_t hi = it->int_hi;
        if (it->int_neg) {
            uint64_t nlo = ~lo + 1u;
            uint64_t cy  = (nlo == 0u) ? 1u : 0u;
            lo = nlo;
            hi = ~hi + cy;
        }
        if (sc == PIR_SCALAR_I128) {
            uint8_t buf[16];
            if (fc->target->is_big_endian) {
                encode_u64_bytes(buf, hi, 8u, true);
                encode_u64_bytes(buf + 8, lo, 8u, true);
            } else {
                encode_u64_bytes(buf, lo, 8u, false);
                encode_u64_bytes(buf + 8, hi, 8u, false);
            }
            emit_bytes_gitem(fc->mod, fc->out, buf, 16u);
        } else if (sc == PIR_SCALAR_F32) {
            float fv = it->int_neg ? -(float)it->int_lo : (float)it->int_lo;
            uint32_t fb = 0u;
            memcpy(&fb, &fv, 4u);
            uint8_t buf[4];
            encode_u64_bytes(buf, (uint64_t)fb, 4u, fc->target->is_big_endian);
            emit_bytes_gitem(fc->mod, fc->out, buf, 4u);
        } else if (sc == PIR_SCALAR_F64) {
            double dv = it->int_neg ? -(double)it->int_lo : (double)it->int_lo;
            uint64_t db = 0u;
            memcpy(&db, &dv, 8u);
            uint8_t buf[8];
            encode_u64_bytes(buf, db, 8u, fc->target->is_big_endian);
            emit_bytes_gitem(fc->mod, fc->out, buf, 8u);
        } else if (byte_size <= 8u) {
            uint8_t buf[8];
            encode_u64_bytes(buf, lo, (uint32_t)byte_size, fc->target->is_big_endian);
            emit_bytes_gitem(fc->mod, fc->out, buf, byte_size);
        } else {
            emit_zero_gitem(fc->out, byte_size);
        }
    }
}

static void flatten_on_i8_string(uint64_t array_len, uint64_t byte_size,
                                 const PirGlobalItem *bi, void *ctx) {
    FlattenCtx *fc = (FlattenCtx *)ctx;
    uint64_t cap_n = (array_len < byte_size) ? array_len : byte_size;
    uint64_t cn = (bi->len < cap_n) ? bi->len : cap_n;
    emit_bytes_gitem(fc->mod, fc->out, bi->bytes, cn);
    if (cn < byte_size) emit_zero_gitem(fc->out, byte_size - cn);
}

static void flatten_on_union_reloc(const PirGlobalItem *ri, void *ctx) {
    FlattenCtx *fc = (FlattenCtx *)ctx;
    PIR_VEC_PUSH(fc->out, *ri);
}

static void flatten_agg_global(PirModule *mod, const PirTargetSpec *target, PirType ty,
                               const PirGlobalItem *src, uint32_t src_cnt,
                               GItemVec *out, int8_t *pad_cache) {
    FlattenCtx fc = { mod, target, out };
    PirAggInitVisitor vis = {
        true,
        NULL,
        flatten_on_gap,
        flatten_on_zero,
        flatten_on_scalar,
        flatten_on_i8_string,
        flatten_on_union_reloc
    };
    (void)pir_agg_init_walk(mod, target, ty, src, src_cnt, pad_cache, &vis, &fc);
}

bool pir_lower_aggregates(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    PirType ptr_int_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));

    /* Validate aggregate type layouts for 64-bit size overflow before lowering. */
    for (uint32_t ti = 0u; ti < mod->agg_types.len; ++ti) {
        PirTypeLayout ly = pir_type_layout(mod, target, pir_type_agg(ti));
        if (ly.overflow) {
            pir_diag_error(diag, mod->agg_types.data[ti].src_line, 0u,
                           "aggregate type layout size overflow");
            return false;
        }
    }

    /* 1. Lower aggregate/memory instructions in every defined function. */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (!mod->funcs.data[fi].is_defined) continue;

        /* Note: lower_mem_intrinsic may append extern funcs and reallocate mod->funcs.data,
         * so index mod->funcs.data[fi] fresh when needed. */
        for (uint32_t b = 0u; b < mod->funcs.data[fi].blocks.len; ++b) {
            PirInstIdVec new_insts = {0};
            uint32_t old_len = mod->funcs.data[fi].blocks.data[b].insts.len;

            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = mod->funcs.data[fi].blocks.data[b].insts.data[j];
                PirInst copy  = mod->funcs.data[fi].insts.data[iid];
                PirFunction *fn = &mod->funcs.data[fi];

                if (copy.op == PIR_OP_ALLOCA) {
                    PirTypeLayout ly = pir_type_layout(mod, target, copy.aux_type);
                    if (ly.overflow) {
                        pir_diag_error(diag, copy.src_line, 0u, "alloca type size overflow");
                        PIR_VEC_FREE(&new_insts);
                        return false;
                    }
                    uint32_t al = (copy.align > ly.align) ? copy.align : ly.align;
                    PirInst *slot = &fn->insts.data[iid];
                    slot->op       = PIR_OP_ALLOCA_PTR;
                    slot->ty       = pir_type_scalar(PIR_SCALAR_PTR);
                    slot->aux_type = pir_type_scalar(PIR_SCALAR_VOID);
                    slot->imm_u64  = ly.size;
                    slot->align    = al > 0u ? al : 1u;
                    PIR_VEC_PUSH(&new_insts, iid);
                } else if (copy.op == PIR_OP_FIELD_PTR) {
                    uint64_t off = pir_field_offset(mod, target, copy.aux_type.u.agg_id,
                                                    (uint32_t)copy.imm_u64);
                    off &= pir_ptr_int_mask(target->ptr_bytes);
                    if (off == 0u && copy.operands[0].kind == PIR_OPER_VAL &&
                        copy.results[0] != copy.operands[0].u.val) {
                        pir_fn_replace_val_uses(fn, copy.results[0], copy.operands[0].u.val);
                    } else {
                        PirInst *slot = &fn->insts.data[iid];
                        slot->op            = PIR_OP_PTR_ADD;
                        slot->ty            = ptr_int_ty;
                        slot->aux_type      = pir_type_scalar(PIR_SCALAR_VOID);
                        slot->flags         = PIR_FLAG_INBOUNDS;
                        slot->imm_u64       = 0u;
                        slot->operand_count = 2u;
                        slot->operands      = pir_alloc_ops(mod, 2u);
                        slot->operands[0]   = copy.operands[0];
                        slot->operands[1]   = pir_op_imm_i(off, false, ptr_int_ty);
                        PIR_VEC_PUSH(&new_insts, iid);
                    }
                } else if (copy.op == PIR_OP_ELEM_PTR) {
                    uint64_t stride = 0u;
                    if (copy.aux_type.kind == PIR_TYPE_NAMED_AGG &&
                        mod->agg_types.data[copy.aux_type.u.agg_id].kind == PIR_AGG_ARRAY) {
                        PirTypeLayout ly = pir_type_layout(mod, target, copy.aux_type);
                        stride = ly.stride;
                    } else {
                        PirTypeLayout ly = pir_type_layout(mod, target, copy.aux_type);
                        stride = align_up_u64(ly.size, ly.align);
                    }
                    PirOperand idx = copy.operands[1];
                    PirType idx_ty = ptr_int_ty;

                    if (idx.kind == PIR_OPER_IMM_INT) {
                        uint64_t k = idx.u.imm_int.lo;
                        bool neg = idx.u.imm_int.is_negative;
                        if (idx.type.kind == PIR_TYPE_SCALAR && idx.type.u.scalar == PIR_SCALAR_I32 &&
                            ptr_int_ty.u.scalar == PIR_SCALAR_I64 && !neg && (k & UINT64_C(0x80000000)) != 0u) {
                            /* Sign-extend raw 32-bit negative pattern when widening to 64-bit. */
                            int64_t sv = (int64_t)(int32_t)(uint32_t)k;
                            neg = (sv < 0);
                            k = neg ? (UINT64_C(0) - (uint64_t)sv) : (uint64_t)sv;
                        }
                        uint64_t off = k * stride;
                        if (target->ptr_bytes == 2u) {
                            uint16_t u16 = neg ? (uint16_t)(0u - (uint16_t)off) : (uint16_t)off;
                            off = (uint64_t)u16;
                            neg = false;
                        } else if (target->ptr_bytes == 4u) {
                            uint32_t u32 = neg ? (0u - (uint32_t)off) : (uint32_t)off;
                            off = (uint64_t)u32;
                            neg = false;
                        } else if (neg && off > (UINT64_C(1) << 63)) {
                            off = UINT64_C(0) - off;
                            neg = false;
                        }
                        if (off == 0u) neg = false;
                        if (off == 0u && copy.operands[0].kind == PIR_OPER_VAL &&
                            copy.results[0] != copy.operands[0].u.val) {
                            pir_fn_replace_val_uses(fn, copy.results[0], copy.operands[0].u.val);
                        } else {
                            PirInst *slot = &fn->insts.data[iid];
                            slot->op            = PIR_OP_PTR_ADD;
                            slot->ty            = idx_ty;
                            slot->aux_type      = pir_type_scalar(PIR_SCALAR_VOID);
                            slot->flags         = PIR_FLAG_INBOUNDS;
                            slot->operand_count = 2u;
                            slot->operands      = pir_alloc_ops(mod, 2u);
                            slot->operands[0]   = copy.operands[0];
                            slot->operands[1]   = pir_op_imm_i(off, neg, idx_ty);
                            PIR_VEC_PUSH(&new_insts, iid);
                        }
                    } else {
                        PirOperand wide_idx = idx;
                        uint32_t src_bits = pir_scalar_bits(idx.type.u.scalar, target->ptr_bytes);
                        uint32_t dst_bits = (uint32_t)target->ptr_bytes * 8u;
                        if (idx.type.kind == PIR_TYPE_SCALAR && src_bits < dst_bits) {
                            PirInst sx = pir_make_inst(PIR_OP_SEXT, ptr_int_ty, copy.src_line, copy.loc_idx);
                            sx.operand_count = 1u;
                            sx.operands      = pir_alloc_ops(mod, 1u);
                            sx.operands[0]   = idx;
                            sx.results[0]    = pir_fn_new_val(mod, fn, "eidx", ptr_int_ty, b, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(fn, &new_insts, sx);
                            wide_idx = pir_op_val(sx.results[0], ptr_int_ty);
                        } else if (idx.type.kind == PIR_TYPE_SCALAR && src_bits > dst_bits) {
                            PirInst tr = pir_make_inst(PIR_OP_TRUNC, ptr_int_ty, copy.src_line, copy.loc_idx);
                            tr.operand_count = 1u;
                            tr.operands      = pir_alloc_ops(mod, 1u);
                            tr.operands[0]   = idx;
                            tr.results[0]    = pir_fn_new_val(mod, fn, "eidx", ptr_int_ty, b, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(fn, &new_insts, tr);
                            wide_idx = pir_op_val(tr.results[0], ptr_int_ty);
                        }
                        PirOperand byte_off = wide_idx;
                        uint32_t sh = 0u;
                        uint64_t eff_stride = stride & pir_ptr_int_mask(target->ptr_bytes);
                        uint32_t max_sh = (uint32_t)target->ptr_bytes * 8u;
                        if (eff_stride == 0u) {
                            byte_off = pir_op_imm_i(0u, false, idx_ty);
                        } else if (eff_stride == 1u) {
                            /* byte_off is already wide_idx */
                        } else if (is_pow2_u64(eff_stride, &sh) && sh < max_sh) {
                            PirInst s = pir_make_inst(PIR_OP_SHL, idx_ty, copy.src_line, copy.loc_idx);
                            s.operand_count = 2u;
                            s.operands      = pir_alloc_ops(mod, 2u);
                            s.operands[0]   = wide_idx;
                            s.operands[1]   = pir_op_imm_i(sh, false, idx_ty);
                            s.results[0]    = pir_fn_new_val(mod, fn, "eoff", idx_ty, b, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(fn, &new_insts, s);
                            byte_off = pir_op_val(s.results[0], idx_ty);
                        } else {
                            PirInst m = pir_make_inst(PIR_OP_MUL, idx_ty, copy.src_line, copy.loc_idx);
                            m.operand_count = 2u;
                            m.operands      = pir_alloc_ops(mod, 2u);
                            m.operands[0]   = wide_idx;
                            m.operands[1]   = pir_op_imm_i(eff_stride, false, idx_ty);
                            m.results[0]    = pir_fn_new_val(mod, fn, "eoff", idx_ty, b, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(fn, &new_insts, m);
                            byte_off = pir_op_val(m.results[0], idx_ty);
                        }
                        PirInst *slot = &mod->funcs.data[fi].insts.data[iid];
                        slot->op            = PIR_OP_PTR_ADD;
                        slot->ty            = idx_ty;
                        slot->aux_type      = pir_type_scalar(PIR_SCALAR_VOID);
                        slot->flags         = PIR_FLAG_INBOUNDS;
                        slot->operand_count = 2u;
                        slot->operands      = pir_alloc_ops(mod, 2u);
                        slot->operands[0]   = copy.operands[0];
                        slot->operands[1]   = byte_off;
                        PIR_VEC_PUSH(&new_insts, iid);
                    }
                } else if (copy.op == PIR_OP_MEMCPY || copy.op == PIR_OP_MEMMOVE ||
                           copy.op == PIR_OP_MEMSET) {
                    if ((copy.flags & PIR_FLAG_VOLATILE) != 0u) {
                        lower_volatile_mem_intrinsic(mod, target, fi, b, j, old_len, &new_insts, &copy);
                        break;
                    }
                    if (!lower_mem_intrinsic(mod, target, fi, b, &new_insts, &copy, diag)) {
                        PIR_VEC_FREE(&new_insts);
                        return false;
                    }
                } else {
                    PIR_VEC_PUSH(&new_insts, iid);
                }
            }
            PIR_VEC_FREE(&mod->funcs.data[fi].blocks.data[b].insts);
            mod->funcs.data[fi].blocks.data[b].insts = new_insts;
        }
    }

    /* 2. Flatten typed aggregate globals into byte-count zeroinit / raw data. */
    int8_t *pad_cache = (int8_t *)malloc(mod->agg_types.len + 1u);
    if (!pad_cache) abort();
    memset(pad_cache, -1, mod->agg_types.len + 1u);
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        PirGlobal *g = &mod->globals.data[i];
        if (g->has_type && g->type.kind == PIR_TYPE_NAMED_AGG) {
            PirType orig_ty = g->type;
            PirTypeLayout ly = pir_type_layout(mod, target, orig_ty);
            if (ly.overflow) {
                pir_diag_error(diag, g->src_line, 0u, "global aggregate type size overflow");
                free(pad_cache);
                return false;
            }
            if (g->align < ly.align) g->align = ly.align;
            g->flat_size = ly.size;
            if (g->linkage == PIR_LINK_EXTERN) {
                g->has_type    = true;
                g->type        = pir_type_scalar(PIR_SCALAR_I8);
                g->is_zeroinit = false;
                g->is_braced   = false;
                g->item_count  = 0u;
                g->items       = NULL;
                continue;
            }
            g->has_type = false;
            g->type     = pir_type_scalar(PIR_SCALAR_VOID);
            if (g->is_zeroinit || g->item_count == 0u) {
                g->is_zeroinit = true;
                g->is_braced   = false;
                g->item_count  = 1u;
                g->items       = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
                g->items[0].kind = PIR_GITEM_ZERO;
                g->items[0].len  = ly.size > 0u ? ly.size : 1u;
            } else {
                GItemVec flat = {0};
                flatten_agg_global(mod, target, orig_ty, g->items, g->item_count, &flat, pad_cache);
                g->is_braced  = true;
                g->item_count = flat.len;
                if (flat.len > 0u) {
                    g->items = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, flat.len);
                    memcpy(g->items, flat.data, flat.len * sizeof(PirGlobalItem));
                } else {
                    g->items = NULL;
                }
                PIR_VEC_FREE(&flat);
            }
        }
    }
    free(pad_cache);

    /* 3. Remove all HIR aggregate type declarations. */
    mod->agg_types.len = 0u;
    return true;
}
