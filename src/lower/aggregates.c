/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "lower/lower.h"
#include "target/target.h"

#include <stdlib.h>
#include <string.h>

struct PirLayoutCache {
    uint64_t       key;
    uint32_t       count;
    uint32_t       cap;
    PirTypeLayout *entries;
    uint8_t       *done;
};

static void pir_layout_cache_destroy_impl(struct PirLayoutCache *lc) {
    if (!lc) return;
    free(lc->entries);
    free(lc->done);
    free(lc);
}

void pir_layout_cache_ensure(PirModule *mod) {
    if (!mod || mod->layout_cache) return;
    struct PirLayoutCache *lc = (struct PirLayoutCache *)calloc(1u, sizeof(*lc));
    if (!lc) abort();
    mod->layout_cache         = lc;
    mod->layout_cache_destroy = pir_layout_cache_destroy_impl;
}

void pir_layout_cache_invalidate(PirModule *mod) {
    if (!mod || !mod->layout_cache) return;
    struct PirLayoutCache *lc = mod->layout_cache;
    lc->key   = 0u;
    lc->count = 0u;
}

static uint64_t layout_cache_key(const PirTargetSpec *target) {
    if (!target) return 0u;
    return ((uint64_t)(uint32_t)target->arch) |
           ((uint64_t)target->ptr_bytes << 16u) |
           ((uint64_t)target->va_list_size << 24u) |
           ((uint64_t)target->va_list_align << 40u) |
           UINT64_C(0x8000000000000000);
}

static struct PirLayoutCache *layout_cache_prepare(const PirModule *mod,
                                                   const PirTargetSpec *target,
                                                   uint32_t n) {
    struct PirLayoutCache *lc = mod ? mod->layout_cache : NULL;
    if (!lc || n == 0u) return NULL;
    uint64_t k = layout_cache_key(target);
    if (n > lc->cap) {
        uint32_t new_cap = (lc->cap > 0u) ? lc->cap : 64u;
        while (new_cap < n) {
            if (new_cap > UINT32_MAX / 2u) { new_cap = n; break; }
            new_cap *= 2u;
        }
        PirTypeLayout *ne = (PirTypeLayout *)realloc(lc->entries, (size_t)new_cap * sizeof(PirTypeLayout));
        uint8_t *nd = (uint8_t *)realloc(lc->done, (size_t)new_cap);
        if (!ne || !nd) abort();
        lc->entries = ne;
        lc->done    = nd;
        lc->cap     = new_cap;
    }
    if (lc->key != k || n < lc->count) {
        memset(lc->done, 0, n);
        lc->key   = k;
        lc->count = n;
    } else if (n > lc->count) {
        memset(lc->done + lc->count, 0, n - lc->count);
        lc->count = n;
    }
    return lc;
}

static uint64_t align_up_u64_chk(uint64_t v, uint32_t align, bool *ovf) {
    if (align <= 1u) return v;
    uint64_t m = (uint64_t)align - 1u;
    if (v > UINT64_MAX - m) {
        if (ovf) *ovf = true;
        return UINT64_MAX;
    }
    return (v + m) & ~m;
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
                case PIR_SCALAR_I128:   res.size = 16u; res.align = pir_i128_align(target); break;
                case PIR_SCALAR_IPTR:
                case PIR_SCALAR_PTR:
                    res.size  = target->ptr_bytes;
                    res.align = pir_target_ptr_align(target);
                    break;
                case PIR_SCALAR_VALIST:
                    res.size  = target->va_list_size;
                    res.align = target->va_list_align;
                    break;
            }
            if (target->arch == PIR_ARCH_AVR) {
                res.align = 1u;
            } else if (pir_arch_is_mcu16(target->arch)) {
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
            res.align = (target->arch == PIR_ARCH_S390X && b > 8u) ? 8u : b;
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
    struct PirLayoutCache *lc = layout_cache_prepare(mod, target, n);
    if (lc) {
        uint32_t aid = ty.u.agg_id;
        if (aid < n && lc->done[aid] == 1u) {
            return lc->entries[aid];
        }
        return pir_type_layout_rec(mod, target, ty, lc->entries, lc->done, 0u);
    }
    PirTypeLayout stack_cache[256];
    uint8_t stack_done[256];
    PirTypeLayout *cache = stack_cache;
    uint8_t *done = stack_done;
    if (n > 256u) {
        cache = (PirTypeLayout *)calloc(n, sizeof(PirTypeLayout));
        done  = (uint8_t *)calloc(n, sizeof(uint8_t));
        if (!cache || !done) abort();
    } else {
        memset(done, 0, n);
    }
    PirTypeLayout res = pir_type_layout_rec(mod, target, ty, cache, done, 0u);
    if (n > 256u) {
        free(cache);
        free(done);
    }
    return res;
}

static uint64_t pir_field_offset_cached(const PirModule *mod, const PirTargetSpec *target,
                                        PirTypeId agg_id, uint32_t field_idx,
                                        PirTypeLayout *ly_cache, uint8_t *ly_done,
                                        uint64_t **field_offs) {
    const PirAggDef *agg = &mod->agg_types.data[agg_id];
    if (agg->kind == PIR_AGG_UNION || agg->kind == PIR_AGG_ARRAY) {
        return 0u;
    }
    if (agg->kind == PIR_AGG_LAYOUT) {
        return (field_idx < agg->field_count && agg->field_offsets) ? agg->field_offsets[field_idx] : 0u;
    }
    if (field_idx >= agg->field_count) {
        return 0u;
    }
    if (field_offs && agg_id < mod->agg_types.len) {
        if (!field_offs[agg_id]) {
            uint64_t *offs = (uint64_t *)malloc((size_t)agg->field_count * sizeof(uint64_t));
            if (!offs) abort();
            uint64_t pos = 0u;
            for (uint32_t i = 0u; i < agg->field_count; ++i) {
                PirTypeLayout fl = pir_type_layout_rec(mod, target, agg->fields[i], ly_cache, ly_done, 0u);
                if (agg->kind == PIR_AGG_STRUCT) {
                    pos = pir_abi_align_up(pos, fl.align);
                }
                offs[i] = pos;
                pos += fl.size;
            }
            field_offs[agg_id] = offs;
        }
        return field_offs[agg_id][field_idx];
    }
    uint64_t off = 0u;
    for (uint32_t i = 0u; i < field_idx; ++i) {
        PirTypeLayout fl = pir_type_layout_rec(mod, target, agg->fields[i], ly_cache, ly_done, 0u);
        if (agg->kind == PIR_AGG_STRUCT) {
            off = pir_abi_align_up(off, fl.align);
        }
        off += fl.size;
    }
    if (agg->kind == PIR_AGG_STRUCT) {
        PirTypeLayout fl = pir_type_layout_rec(mod, target, agg->fields[field_idx], ly_cache, ly_done, 0u);
        off = pir_abi_align_up(off, fl.align);
    }
    return off;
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
    uint32_t n = mod->agg_types.len;
    struct PirLayoutCache *lc = layout_cache_prepare(mod, target, n);
    if (lc) {
        return pir_field_offset_cached(mod, target, agg_id, field_idx, lc->entries, lc->done, NULL);
    }
    PirTypeLayout stack_cache[256];
    uint8_t stack_done[256];
    PirTypeLayout *cache = stack_cache;
    uint8_t *done = stack_done;
    if (n > 256u) {
        cache = (PirTypeLayout *)calloc(n, sizeof(PirTypeLayout));
        done  = (uint8_t *)calloc(n, sizeof(uint8_t));
        if (!cache || !done) abort();
    } else if (n > 0u) {
        memset(done, 0, n);
    }
    uint64_t off = pir_field_offset_cached(mod, target, agg_id, field_idx, cache, done, NULL);
    if (n > 256u) {
        free(cache);
        free(done);
    }
    return off;
}

static PirOperand normalize_mem_len(PirModule *mod, const PirTargetSpec *target,
                                    PirFunction *fn, PirBlockId blk_id, PirInstIdVec *out,
                                    PirOperand len, PirType idx_ty, uint32_t ln, uint32_t lc) {
    if (len.kind == PIR_OPER_IMM_INT) {
        uint64_t lv = len.u.imm_int.is_negative ? (UINT64_C(0) - len.u.imm_int.lo) : len.u.imm_int.lo;
        uint32_t lbits = pir_type_bits(len.type, target->ptr_bytes);
        if (lbits > 0u && lbits < 64u) {
            lv &= (UINT64_C(1) << lbits) - 1u;
        }
        return pir_op_imm_i(lv & pir_ptr_int_mask(target->ptr_bytes), false, idx_ty);
    }
    if (!pir_type_eq(len.type, idx_ty)) {
        uint32_t lbits = pir_type_bits(len.type, target->ptr_bytes);
        uint32_t ibits = (uint32_t)target->ptr_bytes * 8u;
        PirValueId cv = pir_lower_emit_un(mod, fn, blk_id, out,
                                          lbits > ibits ? PIR_OP_TRUNC : PIR_OP_ZEXT,
                                          idx_ty, len, ln, lc, PIR_INVALID_ID);
        return pir_op_val(cv, idx_ty);
    }
    return len;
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
                                         PirInstIdVec *out, const PirInst *inst) {
    PirFunction *fn = &mod->funcs.data[fi];
    PirType t8     = pir_type_scalar(PIR_SCALAR_I8);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t ln = inst->src_line, lc = inst->loc_idx;

    PirOperand dst = inst->operands[0];
    PirOperand src = inst->operands[1];
    PirOperand len = inst->operands[2];
    PirType dst_pty = (dst.type.kind == PIR_TYPE_SCALAR && dst.type.u.scalar == PIR_SCALAR_PTR)
                      ? dst.type : pir_type_scalar(PIR_SCALAR_PTR);

    PirOperand n_op = normalize_mem_len(mod, target, fn, blk_id, out, len, idx_ty, ln, lc);

    PirValueId is_bwd = PIR_INVALID_ID;
    PirValueId last_idx = PIR_INVALID_ID;
    if (inst->op == PIR_OP_MEMMOVE) {
        is_bwd   = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_GT_U, dst_pty, 0u,
                                      dst, src, ln, lc, PIR_INVALID_ID);
        last_idx = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_SUB, idx_ty, 0u,
                                      n_op, pir_op_imm_i(1u, false, idx_ty), ln, lc, PIR_INVALID_ID);
    }

    PirBlockId hdr_b  = pir_fn_new_block(mod, fn, "vm_hdr", ln);
    PirBlockId body_b = pir_fn_new_block(mod, fn, "vm_body", ln);
    PirBlockId cont_b = pir_lower_split_block_tail(mod, fn, blk_id, inst_pos + 1u, "vm_cont", ln);

    PirValueId iv = pir_fn_new_val(mod, fn, "vmi", idx_ty, hdr_b, PIR_INVALID_ID, 0u);
    PIR_VEC_PUSH(&fn->blocks.data[hdr_b].params, iv);

    /* Jump from current block to loop header with i = 0. */
    PirOperand zero_idx = pir_op_imm_i(0u, false, idx_ty);
    pir_lower_emit_jmp(mod, fn, out, hdr_b, &zero_idx, ln, lc);

    /* Header: br (i < n), body, cont */
    PirInstIdVec *hb = &fn->blocks.data[hdr_b].insts;
    PirValueId ltv = pir_lower_emit_bin(mod, fn, hdr_b, hb, PIR_OP_CMP_LT_U, idx_ty, 0u,
                                        pir_op_val(iv, idx_ty), n_op, ln, lc, PIR_INVALID_ID);
    pir_lower_emit_br(mod, fn, hb, pir_op_val(ltv, t8), body_b, cont_b, ln, lc);

    /* Body: compute byte offset (forward or backward for memmove), volatile load/store, i+1. */
    PirInstIdVec *bb = &fn->blocks.data[body_b].insts;
    PirOperand off_op = pir_op_val(iv, idx_ty);
    if (inst->op == PIR_OP_MEMMOVE) {
        PirValueId rev = pir_lower_emit_bin(mod, fn, body_b, bb, PIR_OP_SUB, idx_ty, 0u,
                                            pir_op_val(last_idx, idx_ty), pir_op_val(iv, idx_ty),
                                            ln, lc, PIR_INVALID_ID);
        PirValueId sel = pir_lower_emit_sel(mod, fn, body_b, bb, idx_ty, pir_op_val(is_bwd, t8),
                                            pir_op_val(rev, idx_ty), pir_op_val(iv, idx_ty),
                                            ln, lc, PIR_INVALID_ID);
        off_op = pir_op_val(sel, idx_ty);
    }

    PirOperand byte_op = src;
    if (inst->op != PIR_OP_MEMSET) {
        PirValueId sp = pir_lower_emit_ptr_add_val(mod, fn, body_b, bb, src, off_op, idx_ty,
                                                   PIR_FLAG_INBOUNDS, ln, lc);
        PirValueId bv = pir_lower_emit_load(mod, fn, body_b, bb, t8, sp, 1u, PIR_FLAG_VOLATILE,
                                            ln, lc, PIR_INVALID_ID);
        byte_op = pir_op_val(bv, t8);
    }

    PirValueId dp = pir_lower_emit_ptr_add_val(mod, fn, body_b, bb, dst, off_op, idx_ty,
                                               PIR_FLAG_INBOUNDS, ln, lc);
    pir_lower_emit_store(mod, fn, bb, t8, byte_op, dp, 1u, PIR_FLAG_VOLATILE, ln, lc);

    PirValueId inc = pir_lower_emit_bin(mod, fn, body_b, bb, PIR_OP_ADD, idx_ty, 0u,
                                        pir_op_val(iv, idx_ty), pir_op_imm_i(1u, false, idx_ty),
                                        ln, lc, PIR_INVALID_ID);
    PirOperand inc_op = pir_op_val(inc, idx_ty);
    pir_lower_emit_jmp(mod, fn, bb, hdr_b, &inc_op, ln, lc);
}

static bool op_is_local_alloca_derived(const PirFunction *fn, PirOperand op) {
    for (uint32_t depth = 0u; depth < 8u && op.kind == PIR_OPER_VAL; ++depth) {
        if (!fn || op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_ALLOCA || d->op == PIR_OP_ALLOCA_PTR) {
            return true;
        }
        if ((d->op == PIR_OP_FIELD_PTR || d->op == PIR_OP_ELEM_PTR ||
             d->op == PIR_OP_PTR_ADD || d->op == PIR_OP_COPY) &&
            d->operand_count >= 1u) {
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

static bool lower_mem_intrinsic(PirModule *mod, const PirTargetSpec *target,
                                PirFuncId fi, PirBlockId blk_id, PirInstIdVec *out,
                                const PirInst *inst, PirFuncId mem_cids[3], PirDiag *diag) {
    PirFunction *fn = &mod->funcs.data[fi];
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirOperand dst = inst->operands[0];
    PirOperand src = inst->operands[1];
    PirOperand len = inst->operands[2];
    uint32_t al = inst->align > 0u ? inst->align : 1u;
    uint32_t ln = inst->src_line, lc = inst->loc_idx;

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
        PirValueId dst_v = pir_lower_ptr_op_to_val(mod, fn, blk_id, out, dst, ln, lc);
        uint64_t off = 0u;
        while (off < total) {
            uint32_t csz = 1u;
            PirScalarType ct = pick_chunk_type(total - off, al, &csz);
            PirValueId dp = pir_emit_ptr_add_const(mod, fn, blk_id, out, dst_v, off, target, ln, lc);
            uint64_t val = (csz == 8u) ? rep64 : (rep64 & (((uint64_t)1u << (csz * 8u)) - 1u));
            PirType cty = pir_type_scalar(ct);
            pir_lower_emit_store(mod, fn, out, cty, pir_op_imm_i(val, false, cty), dp, csz, 0u, ln, lc);
            off += csz;
        }
        return true;
    }

    /* Inline small non-volatile constant-length PIR_OP_MEMCPY directly when neither
     * operand is a local alloca (preserving call @memcpy on allocas for mem2reg SROA).
     * Expanding here retains inst->align for dynamic/heap pointers on strict-align targets,
     * and uses ptr-typed chunks at ptr-aligned slots to preserve pointer/stacksave provenance. */
    if (const_small && inst->op == PIR_OP_MEMCPY &&
        !op_is_local_alloca_derived(fn, dst) && !op_is_local_alloca_derived(fn, src)) {
        PirType dst_pty = pir_lower_resolve_ptr_type(mod, fn, dst);
        PirType src_pty = pir_lower_resolve_ptr_type(mod, fn, src);
        uint64_t total = len.u.imm_int.lo;
        uint32_t max_int_bytes = (target->caps.max_int_bits > 0u)
                                 ? ((uint32_t)target->caps.max_int_bits / 8u) : 8u;
        uint32_t max_word = (max_int_bytes < (uint32_t)target->ptr_bytes)
                            ? max_int_bytes : (uint32_t)target->ptr_bytes;
        if (max_word > 8u) max_word = 8u;
        if (max_word == 0u) max_word = 1u;
        uint64_t max_bytes = (max_word >= 4u) ? 32u : 8u;
        uint32_t eff_al = target->caps.has_fast_unaligned ? max_word : al;
        if (eff_al > max_word) eff_al = max_word;
        if (eff_al == 0u) eff_al = 1u;
        bool align_safe = (al >= (uint32_t)target->ptr_bytes) ||
                          (al >= 4u) ||
                          (total < (uint64_t)target->ptr_bytes);
        if (dst_pty.addrspace == 0u && src_pty.addrspace == 0u &&
            total <= max_bytes && align_safe &&
            ((eff_al >= 4u && max_word >= 4u) || total <= 8u)) {
            uint64_t offs[8];
            uint32_t cszs[8];
            uint32_t nchunks = 0u;
            uint64_t off = 0u;
            bool ok = true;
            while (off < total) {
                if (nchunks >= 8u) { ok = false; break; }
                uint32_t csz = 1u;
                (void)pick_chunk_type(total - off, eff_al, &csz);
                offs[nchunks] = off;
                cszs[nchunks] = csz;
                nchunks++;
                off += csz;
            }
            if (ok && nchunks > 0u) {
                PirValueId dst_v = pir_lower_ptr_op_to_val(mod, fn, blk_id, out, dst, ln, lc);
                PirValueId src_v = pir_lower_ptr_op_to_val(mod, fn, blk_id, out, src, ln, lc);
                for (uint32_t k = 0u; k < nchunks; ++k) {
                    uint32_t csz = cszs[k];
                    PirScalarType ct;
                    if (csz == (uint32_t)target->ptr_bytes && al >= (uint32_t)target->ptr_bytes) {
                        ct = PIR_SCALAR_PTR;
                    } else if (csz == 8u) {
                        ct = PIR_SCALAR_I64;
                    } else if (csz == 4u) {
                        ct = PIR_SCALAR_I32;
                    } else if (csz == 2u) {
                        ct = PIR_SCALAR_I16;
                    } else {
                        ct = PIR_SCALAR_I8;
                    }
                    PirType cty = pir_type_scalar(ct);
                    uint32_t chunk_al = (al < csz) ? al : csz;
                    PirValueId sp = pir_emit_ptr_add_const(mod, fn, blk_id, out, src_v,
                                                           offs[k], target, ln, lc);
                    PirValueId lv = pir_lower_emit_load(mod, fn, blk_id, out, cty, sp,
                                                        chunk_al, 0u, ln, lc, PIR_INVALID_ID);
                    PirValueId dp = pir_emit_ptr_add_const(mod, fn, blk_id, out, dst_v,
                                                           offs[k], target, ln, lc);
                    pir_lower_emit_store(mod, fn, out, cty, pir_op_val(lv, cty), dp,
                                         chunk_al, 0u, ln, lc);
                }
                return true;
            }
        }
    }

    /* Large or dynamic length -> extern C call (@memcpy / @memmove / @memset). */
    uint32_t mem_slot = (inst->op == PIR_OP_MEMCPY)  ? 0u
                      : (inst->op == PIR_OP_MEMMOVE) ? 1u : 2u;
    PirType c_int_ty = (target->ptr_bytes == 2u) ? pir_type_scalar(PIR_SCALAR_I16)
                                                 : pir_type_scalar(PIR_SCALAR_I32);
    PirFuncId cid = mem_cids[mem_slot];
    if (cid == PIR_INVALID_ID) {
        static const char *const MEM_NAMES[3] = { "memcpy", "memmove", "memset" };
        PirType ptys[3];
        ptys[0] = pir_type_scalar(PIR_SCALAR_PTR);
        ptys[1] = (inst->op == PIR_OP_MEMSET) ? c_int_ty
                                              : pir_type_scalar(PIR_SCALAR_PTR);
        ptys[2] = idx_ty;
        cid = pir_ensure_verified_extern_func(mod, MEM_NAMES[mem_slot], ptys, 3u,
                                              pir_type_scalar(PIR_SCALAR_PTR),
                                              ln, "memory intrinsic lowering", diag);
        if (cid == PIR_INVALID_ID) {
            return false;
        }
        mem_cids[mem_slot] = cid;
    }
    fn = &mod->funcs.data[fi]; /* Re-fetch after potential mod->funcs realloc */

    PirOperand arg1 = src;
    if (inst->op == PIR_OP_MEMSET) {
        if (src.kind == PIR_OPER_IMM_INT) {
            uint8_t byte_v = (uint8_t)(src.u.imm_int.is_negative
                                       ? (UINT64_C(0) - src.u.imm_int.lo)
                                       : src.u.imm_int.lo);
            arg1 = pir_op_imm_i((uint64_t)byte_v, false, c_int_ty);
        } else {
            PirValueId zv = pir_lower_emit_un(mod, fn, blk_id, out, PIR_OP_ZEXT, c_int_ty,
                                              src, ln, lc, PIR_INVALID_ID);
            arg1 = pir_op_val(zv, c_int_ty);
        }
    }

    PirOperand arg2 = normalize_mem_len(mod, target, fn, blk_id, out, len, idx_ty, ln, lc);

    PirInst call = pir_make_inst(PIR_OP_CALL, pir_type_scalar(PIR_SCALAR_PTR), ln, lc);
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

typedef struct {
    uint64_t off;
    uint64_t size;
    uint32_t field_idx;
    uint32_t item_start;
    uint32_t item_end;
} AggLayoutInitField;

static int cmp_agg_layout_init(const void *a, const void *b) {
    const AggLayoutInitField *fa = (const AggLayoutInitField *)a;
    const AggLayoutInitField *fb = (const AggLayoutInitField *)b;
    if (fa->off != fb->off) return (fa->off < fb->off) ? -1 : 1;
    return (fa->field_idx < fb->field_idx) ? -1 : (fa->field_idx > fb->field_idx) ? 1 : 0;
}

/* Target-independent lower-bound byte size used when target == NULL (.target "generic")
 * to decide whether an explicit `.zero N` item covers an entire aggregate or only a sub-field.
 * Exact for aggregates containing no target-sized scalars (ptr/iptr/va_list); lower bound
 * (using ptr_bytes = 2, align = 1) when target-sized scalars are present. */
static uint64_t agg_min_byte_size_rec(const PirModule *mod, PirType ty, uint32_t depth) {
    if (depth > 256u) return 0u;
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_VOID) return 0u;
        if (ty.u.scalar == PIR_SCALAR_PTR || ty.u.scalar == PIR_SCALAR_IPTR ||
            ty.u.scalar == PIR_SCALAR_VALIST) {
            return 2u;
        }
        return (uint64_t)(pir_scalar_bits(ty.u.scalar, 2u) / 8u);
    }
    if (ty.kind == PIR_TYPE_VECTOR) {
        return (uint64_t)(pir_vec_bits(ty.u.vec) / 8u);
    }
    if (ty.kind != PIR_TYPE_NAMED_AGG || !mod || ty.u.agg_id >= mod->agg_types.len) {
        return 0u;
    }
    const PirAggDef *ad = &mod->agg_types.data[ty.u.agg_id];
    switch (ad->kind) {
        case PIR_AGG_LAYOUT:
            return ad->explicit_size;
        case PIR_AGG_ARRAY: {
            if (ad->array_len == 0u) return 0u;
            uint64_t esz = agg_min_byte_size_rec(mod, ad->elem_type, depth + 1u);
            if (esz == 0u) return 0u;
            if (esz > UINT64_MAX / ad->array_len) return UINT64_MAX;
            return ad->array_len * esz;
        }
        case PIR_AGG_STRUCT:
        case PIR_AGG_PACKED_STRUCT: {
            uint64_t sum = 0u;
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                uint64_t fsz = agg_min_byte_size_rec(mod, ad->fields[f], depth + 1u);
                if (fsz > UINT64_MAX - sum) return UINT64_MAX;
                sum += fsz;
            }
            return sum;
        }
        case PIR_AGG_UNION: {
            uint64_t mx = 0u;
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                uint64_t fsz = agg_min_byte_size_rec(mod, ad->fields[f], depth + 1u);
                if (fsz > mx) mx = fsz;
            }
            return mx;
        }
    }
    return 0u;
}

static uint64_t agg_min_byte_size(const PirModule *mod, PirType ty) {
    return agg_min_byte_size_rec(mod, ty, 0u);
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
                    uint64_t min_sz = agg_min_byte_size(mod, ty);
                    consume_whole = !(depth == 0u && item_count > 1u) &&
                                    (min_sz == 0u || zi->len >= min_sz);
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
            if (ad->kind == PIR_AGG_LAYOUT && vis->emit_implicit_zeros && target) {
                uint32_t nf = ad->field_count;
                bool needs_sort = false;
                uint64_t prev_end = 0u;
                for (uint32_t f = 0u; f < nf; ++f) {
                    uint64_t foff = ad->field_offsets ? ad->field_offsets[f] : 0u;
                    PirTypeLayout fl = pir_type_layout(mod, target, ad->fields[f]);
                    if (foff < prev_end) {
                        needs_sort = true;
                        break;
                    }
                    prev_end = foff + fl.size;
                }
                if (needs_sort) {
                    AggLayoutInitField stack_entries[32];
                    AggLayoutInitField *entries = (nf <= 32u) ? stack_entries
                                                              : (AggLayoutInitField *)malloc((size_t)nf * sizeof(AggLayoutInitField));
                    if (!entries) abort();
                    PirAggInitVisitor noop_vis;
                    memset(&noop_vis, 0, sizeof(noop_vis));
                    for (uint32_t f = 0u; f < nf; ++f) {
                        PirTypeLayout fl = pir_type_layout(mod, target, ad->fields[f]);
                        entries[f].off        = ad->field_offsets ? ad->field_offsets[f] : 0u;
                        entries[f].size       = fl.size;
                        entries[f].field_idx  = f;
                        entries[f].item_start = *idx;
                        if (*idx < item_count) {
                            pir_agg_init_walk_rec(mod, target, ad->fields[f], items, item_count,
                                                  idx, pad_cache, &noop_vis, NULL, depth + 1u);
                        }
                        entries[f].item_end = *idx;
                    }
                    if (nf > 1u) qsort(entries, nf, sizeof(AggLayoutInitField), cmp_agg_layout_init);
                    uint64_t off = 0u;
                    for (uint32_t k = 0u; k < nf; ++k) {
                        if (entries[k].off < off) continue;
                        if (entries[k].off > off && vis->on_gap) vis->on_gap(entries[k].off - off, ctx);
                        off = entries[k].off;
                        uint32_t sub_idx = entries[k].item_start;
                        pir_agg_init_walk_rec(mod, target, ad->fields[entries[k].field_idx],
                                              items, entries[k].item_end, &sub_idx, pad_cache,
                                              vis, ctx, depth + 1u);
                        off += entries[k].size;
                    }
                    if (vis->on_gap && ly.size > off) vis->on_gap(ly.size - off, ctx);
                    if (entries != stack_entries) free(entries);
                    break;
                }
            }
            uint64_t off = 0u;
            for (uint32_t f = 0u; f < ad->field_count; ++f) {
                if (!vis->emit_implicit_zeros && *idx >= item_count) break;
                PirTypeLayout fl = { 0u, 1u, 0u, false };
                if (vis->emit_implicit_zeros && target) {
                    fl = pir_type_layout(mod, target, ad->fields[f]);
                    uint64_t next_off = (ad->kind == PIR_AGG_LAYOUT)
                                        ? (ad->field_offsets ? ad->field_offsets[f] : 0u)
                                        : (ad->kind == PIR_AGG_STRUCT ? pir_abi_align_up(off, fl.align) : off);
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
                if (*idx < item_count && pir_gitem_is_ptr(&items[*idx])) {
                    uint32_t ptr_f = PIR_INVALID_ID;
                    for (uint32_t f = 0u; f < ad->field_count; ++f) {
                        if (ad->fields[f].kind == PIR_TYPE_SCALAR &&
                            ad->fields[f].u.scalar == PIR_SCALAR_PTR) {
                            ptr_f = f;
                            break;
                        }
                    }
                    if (ptr_f != PIR_INVALID_ID) {
                        if (items[*idx].kind == PIR_GITEM_RELOC) {
                            const PirGlobalItem *ri = &items[(*idx)++];
                            if (vis->on_union_reloc) vis->on_union_reloc(ri, ctx);
                        } else {
                            pir_agg_init_walk_rec(mod, target, ad->fields[ptr_f],
                                                  items, item_count, idx, pad_cache, vis, ctx, depth + 1u);
                        }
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
    } else if (it->kind == PIR_GITEM_RELOC || it->kind == PIR_GITEM_REL32) {
        PIR_VEC_PUSH(fc->out, *it);
    } else if (it->kind == PIR_GITEM_BYTES) {
        uint64_t copy_n = (it->len < byte_size) ? it->len : byte_size;
        emit_bytes_gitem(fc->mod, fc->out, it->bytes, copy_n);
        if (copy_n < byte_size) emit_zero_gitem(fc->out, byte_size - copy_n);
    } else if (it->kind == PIR_GITEM_FLOAT) {
        uint64_t fb = pir_gitem_float_bits(it, sc);
        uint32_t nb = (sc == PIR_SCALAR_F16) ? 2u : (sc == PIR_SCALAR_F32 ? 4u : 8u);
        uint8_t buf[8];
        encode_u64_bytes(buf, fb, nb, fc->target->is_big_endian);
        emit_bytes_gitem(fc->mod, fc->out, buf, nb);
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
        } else if (pir_scalar_is_float(sc)) {
            uint64_t fb = pir_gitem_float_bits(it, sc);
            uint32_t nb = (sc == PIR_SCALAR_F16) ? 2u : (sc == PIR_SCALAR_F32 ? 4u : 8u);
            uint8_t buf[8];
            encode_u64_bytes(buf, fb, nb, fc->target->is_big_endian);
            emit_bytes_gitem(fc->mod, fc->out, buf, nb);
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

static bool inst_is_agg_lower_op(PirOpcode op) {
    return op == PIR_OP_ALLOCA || op == PIR_OP_FIELD_PTR || op == PIR_OP_ELEM_PTR ||
           op == PIR_OP_MEMCPY || op == PIR_OP_MEMMOVE || op == PIR_OP_MEMSET;
}

bool pir_lower_aggregates(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    PirType ptr_int_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint32_t n_aggs = mod->agg_types.len;
    pir_layout_cache_ensure(mod);
    struct PirLayoutCache *lc = layout_cache_prepare(mod, target, n_aggs);
    PirTypeLayout *ly_cache = lc ? lc->entries : NULL;
    uint8_t *ly_done = lc ? lc->done : NULL;
    uint64_t **field_offs = NULL;
    if (n_aggs > 0u) {
        field_offs = (uint64_t **)calloc(n_aggs, sizeof(uint64_t *));
        if (!field_offs) abort();
    }
    PirFuncId mem_cids[3] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
    bool ok = true;

    /* 1. Lower aggregate/memory instructions in every defined function. */
    for (uint32_t fi = 0u; fi < mod->funcs.len && ok; ++fi) {
        if (!mod->funcs.data[fi].is_defined) continue;

        PIR_VEC(PirAliasPair) aliases = {0};
        /* Note: lower_mem_intrinsic may append extern funcs and reallocate mod->funcs.data,
         * so index mod->funcs.data[fi] fresh when needed. */
        for (uint32_t b = 0u; b < mod->funcs.data[fi].blocks.len && ok; ++b) {
            uint32_t old_len = mod->funcs.data[fi].blocks.data[b].insts.len;
            bool blk_needs = false;
            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = mod->funcs.data[fi].blocks.data[b].insts.data[j];
                if (inst_is_agg_lower_op(mod->funcs.data[fi].insts.data[iid].op)) {
                    blk_needs = true;
                    break;
                }
            }
            if (!blk_needs) continue;

            PirInstIdVec new_insts = {0};
            pir_inst_vec_reserve(&new_insts, old_len);

            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = mod->funcs.data[fi].blocks.data[b].insts.data[j];
                PirInst copy  = mod->funcs.data[fi].insts.data[iid];
                PirFunction *fn = &mod->funcs.data[fi];

                if (copy.op == PIR_OP_ALLOCA) {
                    PirTypeLayout ly = pir_type_layout_rec(mod, target, copy.aux_type, ly_cache, ly_done, 0u);
                    if (ly.overflow) {
                        pir_diag_error(diag, copy.src_line, 0u, "alloca type size overflow");
                        PIR_VEC_FREE(&new_insts);
                        ok = false;
                        break;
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
                    uint64_t off = pir_field_offset_cached(mod, target, copy.aux_type.u.agg_id,
                                                           (uint32_t)copy.imm_u64,
                                                           ly_cache, ly_done, field_offs);
                    off &= pir_ptr_int_mask(target->ptr_bytes);
                    if (off == 0u && copy.operands[0].kind == PIR_OPER_VAL &&
                        copy.results[0] != copy.operands[0].u.val) {
                        PirAliasPair ap = { copy.results[0], copy.operands[0].u.val };
                        PIR_VEC_PUSH(&aliases, ap);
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
                        PirTypeLayout ly = pir_type_layout_rec(mod, target, copy.aux_type, ly_cache, ly_done, 0u);
                        stride = ly.stride;
                    } else {
                        PirTypeLayout ly = pir_type_layout_rec(mod, target, copy.aux_type, ly_cache, ly_done, 0u);
                        stride = pir_abi_align_up(ly.size, ly.align);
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
                            PirAliasPair ap = { copy.results[0], copy.operands[0].u.val };
                            PIR_VEC_PUSH(&aliases, ap);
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
                        if (idx.type.kind == PIR_TYPE_SCALAR && src_bits != dst_bits) {
                            PirValueId wv = pir_lower_emit_un(mod, fn, b, &new_insts,
                                                              src_bits < dst_bits ? PIR_OP_SEXT : PIR_OP_TRUNC,
                                                              ptr_int_ty, idx, copy.src_line, copy.loc_idx,
                                                              PIR_INVALID_ID);
                            wide_idx = pir_op_val(wv, ptr_int_ty);
                        }
                        PirOperand byte_off = wide_idx;
                        uint32_t sh = 0u;
                        uint64_t eff_stride = stride & pir_ptr_int_mask(target->ptr_bytes);
                        uint32_t max_sh = (uint32_t)target->ptr_bytes * 8u;
                        if (eff_stride == 0u) {
                            byte_off = pir_op_imm_i(0u, false, idx_ty);
                        } else if (eff_stride > 1u) {
                            bool pow2 = is_pow2_u64(eff_stride, &sh) && sh < max_sh;
                            PirValueId ov = pir_lower_emit_bin(mod, fn, b, &new_insts,
                                                               pow2 ? PIR_OP_SHL : PIR_OP_MUL,
                                                               idx_ty, 0u, wide_idx,
                                                               pir_op_imm_i(pow2 ? sh : eff_stride, false, idx_ty),
                                                               copy.src_line, copy.loc_idx, PIR_INVALID_ID);
                            byte_off = pir_op_val(ov, idx_ty);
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
                        lower_volatile_mem_intrinsic(mod, target, fi, b, j, &new_insts, &copy);
                        break;
                    }
                    if (!lower_mem_intrinsic(mod, target, fi, b, &new_insts, &copy, mem_cids, diag)) {
                        PIR_VEC_FREE(&new_insts);
                        ok = false;
                        break;
                    }
                } else {
                    PIR_VEC_PUSH(&new_insts, iid);
                }
            }
            if (ok) {
                PIR_VEC_FREE(&mod->funcs.data[fi].blocks.data[b].insts);
                mod->funcs.data[fi].blocks.data[b].insts = new_insts;
            }
        }
        if (ok) {
            pir_lower_apply_alias_pairs(&mod->funcs.data[fi], aliases.data, aliases.len);
        }
        PIR_VEC_FREE(&aliases);
    }

    if (ok) {
        /* 2. Flatten typed aggregate globals into byte-count zeroinit / raw data. */
        int8_t *pad_cache = (int8_t *)malloc(n_aggs + 1u);
        if (!pad_cache) abort();
        memset(pad_cache, -1, n_aggs + 1u);
        for (uint32_t i = 0u; i < mod->globals.len; ++i) {
            PirGlobal *g = &mod->globals.data[i];
            if (g->has_type && g->type.kind == PIR_TYPE_NAMED_AGG) {
                PirType orig_ty = g->type;
                PirTypeLayout ly = pir_type_layout_rec(mod, target, orig_ty, ly_cache, ly_done, 0u);
                if (ly.overflow) {
                    pir_diag_error(diag, g->src_line, 0u, "global aggregate type size overflow");
                    ok = false;
                    break;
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
                if (g->is_zeroinit || g->item_count == 0u ||
                    (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO &&
                     (g->items[0].len == 0u || g->items[0].len == ly.size))) {
                    g->is_zeroinit = true;
                    g->is_braced   = false;
                    g->item_count  = 1u;
                    g->items       = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
                    memset(&g->items[0], 0, sizeof(PirGlobalItem));
                    g->items[0].kind = PIR_GITEM_ZERO;
                    g->items[0].len  = ly.size > 0u ? ly.size : 1u;
                } else {
                    GItemVec flat = {0};
                    flatten_agg_global(mod, target, orig_ty, g->items, g->item_count, &flat, pad_cache);
                    if (flat.len == 0u) {
                        emit_zero_gitem(&flat, 1u);
                    }
                    g->is_braced  = true;
                    g->item_count = flat.len;
                    g->items = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, flat.len);
                    memcpy(g->items, flat.data, flat.len * sizeof(PirGlobalItem));
                    PIR_VEC_FREE(&flat);
                }
            } else if (!g->has_type && g->linkage != PIR_LINK_EXTERN) {
                if (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO && g->items[0].len > 0u) {
                    g->is_zeroinit = true;
                    g->is_braced   = false;
                } else if (g->item_count > 0u && !g->is_zeroinit) {
                    g->is_braced = true;
                }
            }
        }
        free(pad_cache);
    }

    if (field_offs) {
        for (uint32_t i = 0u; i < n_aggs; ++i) free(field_offs[i]);
        free(field_offs);
    }
    if (!ok) return false;

    /* 3. Remove all HIR aggregate type declarations. */
    mod->agg_types.len = 0u;
    pir_layout_cache_invalidate(mod);
    return true;
}
