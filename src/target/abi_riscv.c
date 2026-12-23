/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified RISC-V (RV32 / RV32EC / RV64) & LoongArch64 Calling Convention Classifier.
 *
 * Covers:
 *   - RV32 ILP32 / ILP32F / ILP32D (XLEN=32, max_gp=8)
 *   - RV32EC ILP32E (XLEN=32, max_gp=6, soft-float)
 *   - RV64 / LoongArch64 LP64D (XLEN=64, FLEN=64, max_gp=8)
 */

#include "target/abi.h"

#include <string.h>

#include "lower/lower.h"

typedef struct {
    bool     valid;
    uint32_t count;
    PirType  tys[2];
    uint64_t offs[2];
    uint32_t fp_cnt;
    uint32_t gp_cnt;
} RiscvFpStructWalk;

static void walk_riscv_fp_struct(const PirModule *mod, const PirTargetSpec *target,
                                 PirType ty, uint64_t base_off, uint32_t max_int_bytes,
                                 RiscvFpStructWalk *w) {
    if (!w->valid) return;
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_VOID) return;
        if (w->count >= 2u) {
            w->valid = false;
            return;
        }
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        if (ty.u.scalar == PIR_SCALAR_F32 ||
            (ty.u.scalar == PIR_SCALAR_F64 && target->caps.has_hw_f64)) {
            w->tys[w->count]  = ty;
            w->offs[w->count] = base_off;
            w->count++;
            w->fp_cnt++;
            return;
        }
        if (ly.size <= max_int_bytes &&
            (ty.u.scalar == PIR_SCALAR_I8  || ty.u.scalar == PIR_SCALAR_I16 ||
             ty.u.scalar == PIR_SCALAR_I32 || ty.u.scalar == PIR_SCALAR_I64 ||
             ty.u.scalar == PIR_SCALAR_PTR)) {
            w->tys[w->count]  = ty;
            w->offs[w->count] = base_off;
            w->count++;
            w->gp_cnt++;
            if (w->gp_cnt > 1u) w->valid = false;
            return;
        }
        w->valid = false;
        return;
    }
    if (ty.kind == PIR_TYPE_VECTOR) {
        w->valid = false;
        return;
    }
    uint32_t aid = ty.u.agg_id;
    if (aid >= mod->agg_types.len) {
        w->valid = false;
        return;
    }
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->kind == PIR_AGG_UNION) {
        w->valid = false;
        return;
    }
    if (agg->kind == PIR_AGG_ARRAY) {
        if (agg->array_len == 0u) return;
        PirTypeLayout al = pir_type_layout(mod, target, ty);
        PirTypeLayout el = pir_type_layout(mod, target, agg->elem_type);
        if (el.size == 0u || pir_agg_is_pad_only(mod, agg->elem_type)) return;
        if (agg->array_len > 2u) {
            w->valid = false;
            return;
        }
        uint64_t stride = (al.stride > 0u) ? al.stride : el.size;
        for (uint64_t i = 0u; i < agg->array_len && w->valid; ++i) {
            walk_riscv_fp_struct(mod, target, agg->elem_type, base_off + i * stride, max_int_bytes, w);
        }
        return;
    }
    bool is_packed = (agg->kind == PIR_AGG_PACKED_STRUCT);
    uint64_t pos = 0u;
    for (uint32_t i = 0u; i < agg->field_count && w->valid; ++i) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
        uint64_t foff = pir_abi_agg_field_offset(agg, i, pos, fl.align, is_packed);
        walk_riscv_fp_struct(mod, target, agg->fields[i], base_off + foff, max_int_bytes, w);
        pos = foff + fl.size;
    }
}

bool pir_abi_riscv_try_fp_struct(const PirModule *mod, const PirTargetSpec *target,
                                 PirType agg_ty, uint32_t max_int_bytes,
                                 uint32_t avail_gp, uint32_t avail_fp,
                                 PirAbiArgInfo *out) {
    RiscvFpStructWalk w;
    memset(&w, 0, sizeof(w));
    w.valid = true;
    walk_riscv_fp_struct(mod, target, agg_ty, 0u, max_int_bytes, &w);
    if (!w.valid || w.fp_cnt == 0u || w.count == 0u || w.count > 2u) return false;
    if (w.fp_cnt > avail_fp || w.gp_cnt > avail_gp) return false;
    out->kind            = PIR_ABI_DIRECT;
    out->reg_count       = w.count;
    out->gp_used         = w.gp_cnt;
    out->fp_used         = w.fp_cnt;
    out->has_reg_offsets = true;
    for (uint32_t i = 0u; i < w.count; ++i) {
        out->regs[i]        = w.tys[i];
        out->reg_offsets[i] = w.offs[i];
    }
    return true;
}

bool pir_abi_riscv_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    bool is_64          = (target->ptr_bytes == 8u);
    bool is_rv32e       = (target->arch == PIR_ARCH_RV32EC);
    uint32_t xlen       = is_64 ? 8u : 4u;
    uint32_t max_direct = 2u * xlen;
    uint32_t max_gp     = is_rv32e ? 6u : 8u;
    bool has_fp         = target->caps.has_hw_fp;
    bool has_f64        = target->caps.has_hw_f64;
    PirType word_ty     = pir_type_scalar(is_64 ? PIR_SCALAR_I64 : PIR_SCALAR_I32);

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u || pir_agg_is_pad_only(mod, pd->abi_type)) {
            pir_abi_set_empty(out);
            return true;
        }
        if (pir_abi_is_forced_memory(mod, pd->abi_type)) {
            out->kind    = PIR_ABI_INDIRECT;
            out->gp_used = 1u;
            pir_abi_take_gp(st, 1u, max_gp);
            return true;
        }
        if (has_fp && !st->is_va_anon) {
            uint32_t avail_gp = (st->gp_used < max_gp) ? (max_gp - st->gp_used) : 0u;
            uint32_t avail_fp = (st->fp_used < 8u) ? (8u - st->fp_used) : 0u;
            if (pir_abi_riscv_try_fp_struct(mod, target, pd->abi_type, xlen, avail_gp, avail_fp, out)) {
                st->gp_used += out->gp_used;
                st->fp_used += out->fp_used;
                return true;
            }
        }
        if (ly.size <= max_direct) {
            uint32_t nregs = (ly.size <= xlen) ? 1u : 2u;
            if (!is_rv32e && ly.align >= max_direct) {
                if (st->is_va_anon) {
                    pir_abi_align_even_gp(st, max_gp);
                }
                if (is_64 || st->is_va_anon || st->gp_used >= max_gp) {
                    out->stack_align = max_direct;
                }
            }
            pir_abi_pack_words(out, word_ty, nregs);
            uint32_t used = pir_abi_take_gp(st, nregs, max_gp);
            out->gp_used = is_64 ? used : nregs;
            return true;
        }
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        pir_abi_take_gp(st, 1u, max_gp);
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        if (!is_64) {
            out->kind    = PIR_ABI_INDIRECT;
            out->gp_used = 1u;
            pir_abi_take_gp(st, 1u, max_gp);
            return true;
        }
        if (st->is_va_anon) {
            pir_abi_align_even_gp(st, max_gp);
        }
        pir_abi_set_direct1(out, pd->type);
        out->stack_align = 16u;
        out->gp_used     = pir_abi_take_gp(st, 2u, max_gp);
        return true;
    }

    pir_abi_set_direct1(out, pd->type);

    if (pd->type.kind == PIR_TYPE_SCALAR) {
        switch (pd->type.u.scalar) {
            case PIR_SCALAR_F32:
                if (has_fp && !st->is_va_anon && st->fp_used < 8u) {
                    out->fp_used = 1u;
                    st->fp_used++;
                } else {
                    out->gp_used = 1u;
                    pir_abi_take_gp(st, 1u, max_gp);
                }
                break;
            case PIR_SCALAR_F64:
                if (has_f64 && !st->is_va_anon && st->fp_used < 8u) {
                    out->fp_used = 1u;
                    st->fp_used++;
                } else if (is_64) {
                    out->gp_used = 1u;
                    pir_abi_take_gp(st, 1u, max_gp);
                } else if (st->is_va_anon) {
                    if (!is_rv32e) {
                        pir_abi_align_even_gp(st, max_gp);
                        out->stack_align = 8u;
                    }
                    out->gp_used = pir_abi_take_gp(st, 2u, max_gp);
                } else {
                    out->gp_used = 2u;
                    if (!is_rv32e && st->gp_used >= max_gp) out->stack_align = 8u;
                    pir_abi_take_gp(st, 2u, max_gp);
                }
                break;
            case PIR_SCALAR_I64:
                if (is_64) {
                    out->gp_used = 1u;
                    pir_abi_take_gp(st, 1u, max_gp);
                } else {
                    out->gp_used = 2u;
                    if (!is_rv32e && st->gp_used >= max_gp) out->stack_align = 8u;
                    pir_abi_take_gp(st, 2u, max_gp);
                }
                break;
            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_I32:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_F16:
            case PIR_SCALAR_VALIST:
                out->gp_used = 1u;
                pir_abi_take_gp(st, 1u, max_gp);
                break;
        }
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->type);
        if (ly.size > max_direct) {
            out->kind      = PIR_ABI_INDIRECT;
            out->reg_count = 0u;
            out->gp_used   = 1u;
            pir_abi_take_gp(st, 1u, max_gp);
            return true;
        }
        if (is_64 && ly.align >= 16u && target->caps.max_simd_bits >= 128u) {
            out->stack_align = 16u;
        }
        uint32_t gp = 0u, fp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &gp, &fp);
        uint32_t used_gp  = pir_abi_take_gp(st, gp, max_gp);
        uint32_t avail_fp = (has_fp && st->fp_used < 8u) ? (8u - st->fp_used) : 0u;
        uint32_t used_fp  = (fp < avail_fp) ? fp : avail_fp;
        if (has_fp) st->fp_used += used_fp;
        out->gp_used = is_64 ? used_gp : gp;
        out->fp_used = is_64 ? used_fp : (has_fp ? fp : 0u);
        return true;
    }

    return true;
}

bool pir_abi_riscv_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out) {
    bool is_64          = (target->ptr_bytes == 8u);
    uint32_t xlen       = is_64 ? 8u : 4u;
    uint32_t max_direct = 2u * xlen;
    PirType word_ty     = pir_type_scalar(is_64 ? PIR_SCALAR_I64 : PIR_SCALAR_I32);

    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_agg_is_pad_only(mod, agg_ty)) {
        pir_abi_set_empty(out);
        return true;
    }
    if (pir_abi_is_forced_memory(mod, agg_ty)) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        return true;
    }
    if (target->caps.has_hw_fp &&
        pir_abi_riscv_try_fp_struct(mod, target, agg_ty, xlen, 2u, 2u, out)) {
        return true;
    }
    if (ly.size <= max_direct) {
        uint32_t nregs = (ly.size <= xlen) ? 1u : 2u;
        pir_abi_pack_words(out, word_ty, nregs);
        out->gp_used = nregs;
        return true;
    }
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
}
