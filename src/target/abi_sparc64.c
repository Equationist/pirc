/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) System V psABI Calling Convention Classifier.
 *
 * Official SPARCv9 64-bit psABI:
 *   - Stack pointer biased by +2047 (`%sp + 2047` is 16-byte aligned).
 *   - Unified 8-byte parameter slots (slot 0, 1, 2, ...):
 *       * Integer/pointer in slot k: %o(k) (%i(k) in callee) if k < 6, else [%sp+2047+128+k*8].
 *       * Non-variadic f64 in slot k: %f(2*k) if k < 16, else stack slot.
 *       * Non-variadic f32 in slot k: %f(2*k + 1) (odd single reg!) if k < 16, else stack slot.
 *       * Variadic anonymous args (all scalar types including promoted double): GP %o(k) / stack.
 *   - Aggregates (`byval`):
 *       * size == 0 / pad-only -> 0 slots.
 *       * size <= 16 bytes -> passed directly in 1..2 8-byte slots (left-justified in big-endian
 *         GP regs, or in FP regs for pure f32/f64 8-byte slices).
 *       * size > 16 bytes -> passed indirectly by hidden pointer in 1 slot.
 *   - Aggregate returns (`retbuf`):
 *       * size == 0 / pad-only -> 0 regs.
 *       * size <= 32 bytes -> returned directly in up to 4 registers:
 *         each 8-byte slice at offset off = 0, 8, 16, 24 goes in %f(off/4) (f64) or
 *         %f(off/4), %f(off/4+1) (f32 pair) if purely FP, else left-justified in %o(off/8).
 *       * size > 32 bytes -> hidden sret pointer in slot 0 (%o0), normal `ret; restore`.
 */

#include "target/abi.h"

#include <string.h>

#include "lower/lower.h"

typedef struct {
    bool     has_int_lo; /* int/ptr/union bytes in [slice*8 + 0 .. +3] */
    bool     has_int_hi; /* int/ptr/union bytes in [slice*8 + 4 .. +7] */
    bool     has_f64;
    bool     has_f32_lo; /* offset % 8 == 0 */
    bool     has_f32_hi; /* offset % 8 == 4 */
    bool     has_other;
} Sparc64Slice;

static void mark_int_span(Sparc64Slice *slices, uint32_t nslices,
                          uint64_t base_off, uint64_t size) {
    uint64_t end = base_off + (size > 0u ? size : 1u);
    uint32_t h0 = (uint32_t)(base_off / 4u);
    for (uint32_t h = h0; (uint64_t)h * 4u < end; ++h) {
        uint32_t si = h / 2u;
        if (si >= nslices) break;
        if ((h & 1u) == 0u) slices[si].has_int_lo = true;
        else                slices[si].has_int_hi = true;
    }
}

static void walk_sparc64_slices(const PirModule *mod, const PirTargetSpec *target,
                                PirType ty, uint64_t base_off,
                                Sparc64Slice *slices, uint32_t nslices) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_VOID) return;
        uint32_t si = (uint32_t)(base_off / 8u);
        if (si >= nslices) return;
        if (ty.u.scalar == PIR_SCALAR_F64 && (base_off % 8u) == 0u) {
            slices[si].has_f64 = true;
        } else if (ty.u.scalar == PIR_SCALAR_F32 && (base_off % 4u) == 0u) {
            if ((base_off % 8u) == 0u) slices[si].has_f32_lo = true;
            else                       slices[si].has_f32_hi = true;
        } else {
            PirTypeLayout ly = pir_type_layout(mod, target, ty);
            mark_int_span(slices, nslices, base_off, ly.size);
        }
        return;
    }
    if (ty.kind == PIR_TYPE_VECTOR) {
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        uint32_t si = (uint32_t)(base_off / 8u);
        uint64_t end = base_off + (ly.size > 0u ? ly.size : 1u);
        for (uint32_t k = si; k < nslices && (uint64_t)k * 8u < end; ++k) {
            slices[k].has_other = true;
        }
        return;
    }
    uint32_t aid = ty.u.agg_id;
    if (aid >= mod->agg_types.len) return;
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->kind == PIR_AGG_UNION) {
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        mark_int_span(slices, nslices, base_off, ly.size);
        return;
    }
    if (agg->kind == PIR_AGG_ARRAY) {
        if (agg->array_len == 0u) return;
        PirTypeLayout al = pir_type_layout(mod, target, ty);
        PirTypeLayout el = pir_type_layout(mod, target, agg->elem_type);
        if (el.size == 0u) return;
        uint64_t stride = (al.stride > 0u) ? al.stride : el.size;
        uint64_t limit  = (uint64_t)nslices * 8u;
        for (uint64_t i = 0u; i < agg->array_len; ++i) {
            uint64_t eoff = base_off + i * stride;
            if (eoff >= limit) break;
            walk_sparc64_slices(mod, target, agg->elem_type, eoff, slices, nslices);
        }
        return;
    }
    bool is_packed = (agg->kind == PIR_AGG_PACKED_STRUCT);
    uint64_t pos = 0u;
    for (uint32_t i = 0u; i < agg->field_count; ++i) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
        uint64_t foff = (agg->kind == PIR_AGG_LAYOUT)
                        ? (agg->field_offsets ? agg->field_offsets[i] : 0u)
                        : (is_packed ? pos : pir_abi_align_up(pos, fl.align));
        walk_sparc64_slices(mod, target, agg->fields[i], base_off + foff, slices, nslices);
        pos = foff + fl.size;
    }
}

static void classify_sparc64_agg(const PirModule *mod, const PirTargetSpec *target,
                                 PirType agg_ty, uint64_t size, bool for_ret,
                                 PirAbiArgInfo *out) {
    uint32_t nslices = (uint32_t)((size + 7u) / 8u);
    if (nslices == 0u) nslices = 1u;
    if (nslices > 4u) nslices = 4u;

    Sparc64Slice slices[4];
    memset(slices, 0, sizeof(slices));
    walk_sparc64_slices(mod, target, agg_ty, 0u, slices, nslices);

    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
    PirType ti64 = pir_type_scalar(PIR_SCALAR_I64);
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    PirType tf64 = pir_type_scalar(PIR_SCALAR_F64);

    /* Count total regs needed when expanding f32 pairs / mixed GP+f32 slices;
     * if > PIR_ABI_MAX_REGS, fall back to i64 per slice. */
    uint32_t need_regs = 0u;
    for (uint32_t s = 0u; s < nslices; ++s) {
        bool has_int  = slices[s].has_int_lo || slices[s].has_int_hi;
        bool pure_f32 = !has_int && !slices[s].has_f64 && !slices[s].has_other &&
                        (slices[s].has_f32_lo || slices[s].has_f32_hi);
        bool mixed_if = !slices[s].has_f64 && !slices[s].has_other &&
                        slices[s].has_int_lo && !slices[s].has_int_hi &&
                        !slices[s].has_f32_lo && slices[s].has_f32_hi;
        bool mixed_fi = !slices[s].has_f64 && !slices[s].has_other &&
                        !slices[s].has_int_lo && slices[s].has_int_hi &&
                        slices[s].has_f32_lo && !slices[s].has_f32_hi;
        bool pure_f32_pair = pure_f32 &&
            ((slices[s].has_f32_lo && slices[s].has_f32_hi) ||
             (for_ret && ((!slices[s].has_f32_lo && slices[s].has_f32_hi) ||
                          (slices[s].has_f32_lo && !slices[s].has_f32_hi && s + 1u < nslices))));
        if (pure_f32_pair || mixed_if || mixed_fi) {
            need_regs += 2u;
        } else {
            need_regs += 1u;
        }
    }

    out->kind            = PIR_ABI_DIRECT;
    out->has_reg_offsets = true;
    out->reg_count       = 0u;
    out->gp_used         = 0u;
    out->fp_used         = 0u;

    for (uint32_t s = 0u; s < nslices; ++s) {
        uint64_t off = (uint64_t)s * 8u;
        bool has_int  = slices[s].has_int_lo || slices[s].has_int_hi;
        bool pure_f64 = !has_int && !slices[s].has_f32_lo && !slices[s].has_f32_hi &&
                        !slices[s].has_other && slices[s].has_f64;
        bool pure_f32 = (need_regs <= PIR_ABI_MAX_REGS) &&
                        !has_int && !slices[s].has_f64 && !slices[s].has_other &&
                        (slices[s].has_f32_lo || slices[s].has_f32_hi);
        bool mixed_if = (need_regs <= PIR_ABI_MAX_REGS) &&
                        !slices[s].has_f64 && !slices[s].has_other &&
                        slices[s].has_int_lo && !slices[s].has_int_hi &&
                        !slices[s].has_f32_lo && slices[s].has_f32_hi;
        bool mixed_fi = (need_regs <= PIR_ABI_MAX_REGS) &&
                        !slices[s].has_f64 && !slices[s].has_other &&
                        !slices[s].has_int_lo && slices[s].has_int_hi &&
                        slices[s].has_f32_lo && !slices[s].has_f32_hi;
        if (pure_f64) {
            out->regs[out->reg_count]        = tf64;
            out->reg_offsets[out->reg_count] = off;
            out->reg_count++;
            out->fp_used++;
        } else if (pure_f32) {
            bool emit_lo = slices[s].has_f32_lo || (for_ret && slices[s].has_f32_hi);
            bool emit_hi = slices[s].has_f32_hi ||
                           (for_ret && slices[s].has_f32_lo && s + 1u < nslices);
            if (emit_lo) {
                out->regs[out->reg_count]        = tf32;
                out->reg_offsets[out->reg_count] = off;
                out->reg_count++;
                out->fp_used++;
            }
            if (emit_hi) {
                out->regs[out->reg_count]        = tf32;
                out->reg_offsets[out->reg_count] = off + 4u;
                out->reg_count++;
                out->fp_used++;
            }
        } else if (mixed_if) {
            out->regs[out->reg_count]        = ti32;
            out->reg_offsets[out->reg_count] = off;
            out->reg_count++;
            out->gp_used++;
            out->regs[out->reg_count]        = tf32;
            out->reg_offsets[out->reg_count] = off + 4u;
            out->reg_count++;
            out->fp_used++;
        } else if (mixed_fi) {
            out->regs[out->reg_count]        = tf32;
            out->reg_offsets[out->reg_count] = off;
            out->reg_count++;
            out->fp_used++;
            out->regs[out->reg_count]        = ti32;
            out->reg_offsets[out->reg_count] = off + 4u;
            out->reg_count++;
            out->gp_used++;
        } else {
            out->regs[out->reg_count]        = ti64;
            out->reg_offsets[out->reg_count] = off;
            out->reg_count++;
            out->gp_used++;
        }
    }
}

bool pir_abi_sparc64_param(const PirModule *mod, const PirTargetSpec *target,
                           const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, pd->abi_type)) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        if (ly.size > 16u || pir_abi_is_forced_memory(mod, pd->abi_type)) {
            out->kind    = PIR_ABI_INDIRECT;
            out->gp_used = 1u;
            st->gp_used += 1u;
            return true;
        }
        uint32_t nslices = (ly.size <= 8u) ? 1u : 2u;
        classify_sparc64_agg(mod, target, pd->abi_type, ly.size, false, out);
        if (out->reg_count == 1u &&
            out->regs[0].kind == PIR_TYPE_SCALAR &&
            out->regs[0].u.scalar == PIR_SCALAR_F32 &&
            out->reg_offsets[0] == 0u) {
            /* Distinguish offset-0 struct { float } (%f(2*slot)) from scalar float (%f(2*slot+1)). */
            out->stack_align = 4u;
        }
        st->gp_used += nslices;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        out->kind        = PIR_ABI_DIRECT;
        out->reg_count   = 1u;
        out->regs[0]     = pd->type;
        out->stack_align = 16u;
        out->gp_used     = 2u;
        st->gp_used     += 2u;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->type);
        if (ly.size > 16u) {
            out->kind      = PIR_ABI_INDIRECT;
            out->reg_count = 0u;
            out->gp_used   = 1u;
            st->gp_used   += 1u;
            return true;
        }
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 1u;
        out->regs[0]   = pd->type;
        uint32_t vgp = 0u, vfp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &vgp, &vfp);
        out->gp_used   = vgp;
        out->fp_used   = vfp;
        st->gp_used   += vgp + vfp;
        return true;
    }

    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;
    if (pd->type.kind == PIR_TYPE_SCALAR &&
        (pd->type.u.scalar == PIR_SCALAR_F32 || pd->type.u.scalar == PIR_SCALAR_F64)) {
        out->fp_used = 1u;
    } else {
        out->gp_used = 1u;
    }
    st->gp_used += 1u;
    return true;
}

bool pir_abi_sparc64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                            PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    if (ly.size > 32u || pir_abi_is_forced_memory(mod, agg_ty)) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        return true;
    }
    classify_sparc64_agg(mod, target, agg_ty, ly.size, true, out);
    return true;
}
