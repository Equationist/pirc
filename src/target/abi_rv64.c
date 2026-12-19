/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 64-bit LP64D (RV64IMAFD) Calling Convention Classifier.
 *
 * Official RISC-V psABI (LP64D, XLEN=64, FLEN=64):
 *   - GP argument registers: a0..a7 (8 x 64-bit)
 *   - FP argument registers: fa0..fa7 (8 x 64-bit)
 *   - Hardware-FP struct flattening (non-union, non-packed, up to 2 leaves):
 *       * 1 float (f32/f64)                  -> 1 FP reg
 *       * 2 floats (f32/f64 in any combo)    -> 2 FP regs
 *       * 1 float + 1 int (<= 8B)            -> 1 FP reg + 1 GP reg (preserving offsets)
 *     Only used if enough FP (and GP) registers remain; otherwise falls back
 *     to the Integer Calling Convention.
 *   - Integer Calling Convention fallback for aggregates:
 *       * size == 0 / pad-only -> 0 regs
 *       * size <= 16 bytes (2*XLEN) -> 1 (<=8B) or 2 (9..16B) i64 GP words
 *         (if 1 GP reg remains for a 16B struct, lo word in a7, hi word on stack!)
 *       * size > 16 bytes -> passed indirectly by pointer (caller copy) in 1 GP reg,
 *         or returned via hidden sret pointer in a0.
 *   - Scalars:
 *       * i8/i16/i32/i64/ptr: 1 GP reg
 *       * f32/f64: 1 FP reg if fp_used < 8; else 1 GP reg (or 8B stack).
 *       * i128: 2 GP regs (consecutive for fixed params, even GP reg pair for
 *         anonymous variadic args, or 16B-aligned stack), returned in a0:a1.
 */

#include "target/abi.h"

#include <stdlib.h>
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
        uint64_t foff = (agg->kind == PIR_AGG_LAYOUT)
                        ? (agg->field_offsets ? agg->field_offsets[i] : 0u)
                        : (is_packed ? pos : pir_abi_align_up(pos, fl.align));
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

bool pir_abi_rv64_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirType ti64 = pir_type_scalar(PIR_SCALAR_I64);

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u || pir_agg_is_pad_only(mod, pd->abi_type)) {
            pir_abi_set_empty(out);
            return true;
        }
        if (pir_abi_is_forced_memory(mod, pd->abi_type)) {
            out->kind    = PIR_ABI_INDIRECT;
            out->gp_used = 1u;
            if (st->gp_used < 8u) st->gp_used++;
            return true;
        }
        uint32_t avail_gp = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t avail_fp = (st->fp_used < 8u) ? (8u - st->fp_used) : 0u;
        if (!st->is_va_anon &&
            pir_abi_riscv_try_fp_struct(mod, target, pd->abi_type, 8u, avail_gp, avail_fp, out)) {
            st->gp_used += out->gp_used;
            st->fp_used += out->fp_used;
            return true;
        }
        if (ly.size <= 16u) {
            uint32_t nregs = (ly.size <= 8u) ? 1u : 2u;
            if (ly.align >= 16u) {
                if (st->is_va_anon && st->gp_used < 8u && (st->gp_used & 1u) != 0u) {
                    st->gp_used++;
                    avail_gp = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
                }
                out->stack_align = 16u;
            }
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = nregs;
            out->gp_used   = (nregs < avail_gp) ? nregs : avail_gp;
            for (uint32_t i = 0u; i < nregs; ++i) out->regs[i] = ti64;
            st->gp_used += out->gp_used;
            return true;
        }
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        if (st->gp_used < 8u) st->gp_used++;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        if (st->is_va_anon && st->gp_used < 8u && (st->gp_used & 1u) != 0u) {
            st->gp_used++;
        }
        out->kind        = PIR_ABI_DIRECT;
        out->reg_count   = 1u;
        out->regs[0]     = pd->type;
        out->stack_align = 16u;
        uint32_t avail   = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        out->gp_used     = (avail >= 2u) ? 2u : avail;
        st->gp_used     += out->gp_used;
        return true;
    }

    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;

    if (pd->type.kind == PIR_TYPE_SCALAR) {
        switch (pd->type.u.scalar) {
            case PIR_SCALAR_F32:
            case PIR_SCALAR_F64:
                if (!st->is_va_anon && st->fp_used < 8u) {
                    out->fp_used = 1u;
                    st->fp_used++;
                } else {
                    out->gp_used = 1u;
                    if (st->gp_used < 8u) st->gp_used++;
                }
                break;
            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_I32:
            case PIR_SCALAR_I64:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_F16:
            case PIR_SCALAR_VALIST:
                out->gp_used = 1u;
                if (st->gp_used < 8u) st->gp_used++;
                break;
        }
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->type);
        if (ly.size > 16u) {
            out->kind      = PIR_ABI_INDIRECT;
            out->reg_count = 0u;
            out->gp_used   = 1u;
            if (st->gp_used < 8u) st->gp_used++;
            return true;
        }
        if (ly.align >= 16u && target->caps.max_simd_bits >= 128u) {
            out->stack_align = 16u;
        }
        uint32_t gp = 0u, fp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &gp, &fp);
        uint32_t avail_gp = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t avail_fp = (st->fp_used < 8u) ? (8u - st->fp_used) : 0u;
        out->gp_used = (gp < avail_gp) ? gp : avail_gp;
        out->fp_used = (fp < avail_fp) ? fp : avail_fp;
        st->gp_used += out->gp_used;
        st->fp_used += out->fp_used;
        return true;
    }

    return true;
}

bool pir_abi_rv64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_agg_is_pad_only(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    if (pir_abi_is_forced_memory(mod, agg_ty)) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        return true;
    }
    /* Return registers on LP64D: up to 2 GP (a0, a1) and/or 2 FP (fa0, fa1). */
    if (pir_abi_riscv_try_fp_struct(mod, target, agg_ty, 8u, 2u, 2u, out)) {
        return true;
    }
    if (ly.size <= 16u) {
        uint32_t nregs = (ly.size <= 8u) ? 1u : 2u;
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = nregs;
        out->gp_used   = nregs;
        for (uint32_t i = 0u; i < nregs; ++i) {
            out->regs[i] = pir_type_scalar(PIR_SCALAR_I64);
        }
        return true;
    }
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
}
