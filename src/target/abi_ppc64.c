/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PowerPC 64-bit Little-Endian ELFv2 C ABI Classifier
 * (powerpc64le-unknown-linux-gnu / powerpc64le-unknown-elf).
 *
 * Official ELFv2 ABI Rules (verified against Clang -mcpu=pwr8 -O2):
 *   - Parameter save area starts at sp+32 (after 32B frame header: backchain, CR, LR, TOC).
 *   - Unified 8-byte parameter slots (slot = st->gp_used = 0, 1, 2, ...):
 *       * GP args: if slot < 8, in r(3 + slot), else in 32 + 8*slot(sp); slot += 1.
 *       * Scalar FP args (f32/f64): if fp_used < 13, in f(1 + fp_used), else in 32 + 8*slot(sp);
 *         fp_used += 1 AND slot += 1!
 *   - Homogeneous Floating-Point Aggregates (HFA: struct/array of 1..8 identical f32 or f64,
 *     not packed/unaligned, no padding/other fields):
 *       * Returned directly in f1..fN (1 <= N <= 8).
 *       * Passed directly in consecutive FP regs (up to 13 total FP regs, remaining on stack),
 *         advancing slot by ceil(size / 8) 8-byte slots!
 *   - Non-HFA Aggregates:
 *       * Empty / pad-only -> 0 slots / void.
 *       * Return (retbuf):
 *           - size <= 16B -> returned directly in r3 (<=8B) or r3, r4 (9..16B).
 *           - size > 16B  -> hidden sret pointer in r3 (slot 0, NOT returned in r3).
 *       * Param (byval):
 *           - size <= 16B -> 1..2 i64 words in consecutive GP slots r(3+slot).. + stack.
 *           - size > 16B  -> passed inline across remaining r(3+slot)..r10 + parameter save area
 *             via stack_byval_size.
 *   - i128: 2 consecutive 8-byte slots (no odd-slot skip), returned in r3:r4.
 *   - Vectors: <= 16B direct in 1..2 GP slots; > 16B indirect via ptr.
 */

#include "target/abi.h"
#include "lower/lower.h"

#include <string.h>

static uint64_t p64_align_up(uint64_t v, uint32_t al) {
    if (al <= 1u) return v;
    uint64_t m = (uint64_t)al - 1u;
    return (v + m) & ~m;
}

typedef struct {
    bool          valid;
    PirScalarType base;
    uint32_t      count;
    uint64_t      offs[8];
} Ppc64Hfa;

static void walk_ppc64_hfa(const PirModule *mod, const PirTargetSpec *target,
                           PirType ty, uint64_t base_off, bool in_packed,
                           Ppc64Hfa *h) {
    if (!h->valid) return;
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_VOID) return;
        if (in_packed || (ty.u.scalar != PIR_SCALAR_F32 && ty.u.scalar != PIR_SCALAR_F64)) {
            h->valid = false;
            return;
        }
        uint64_t esz = (ty.u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
        if ((base_off % esz) != 0u) {
            h->valid = false;
            return;
        }
        if (h->count == 0u) {
            h->base = ty.u.scalar;
        } else if (h->base != ty.u.scalar) {
            h->valid = false;
            return;
        }
        if (h->count >= 8u) {
            h->valid = false;
            return;
        }
        h->offs[h->count++] = base_off;
        return;
    }
    if (ty.kind == PIR_TYPE_VECTOR) {
        h->valid = false;
        return;
    }
    uint32_t aid = ty.u.agg_id;
    if (aid >= mod->agg_types.len) { h->valid = false; return; }
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->kind == PIR_AGG_UNION) {
        h->valid = false;
        return;
    }
    if (agg->kind == PIR_AGG_ARRAY) {
        if (agg->array_len == 0u || agg->array_len > 8u) {
            h->valid = false;
            return;
        }
        PirTypeLayout el = pir_type_layout(mod, target, agg->elem_type);
        uint64_t stride = el.stride > 0u ? el.stride : el.size;
        for (uint64_t i = 0u; i < agg->array_len && h->valid; ++i) {
            walk_ppc64_hfa(mod, target, agg->elem_type, base_off + i * stride, in_packed, h);
        }
        return;
    }
    bool packed = in_packed || (agg->kind == PIR_AGG_PACKED_STRUCT);
    uint64_t pos = 0u;
    for (uint32_t i = 0u; i < agg->field_count && h->valid; ++i) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
        uint64_t foff = (agg->kind == PIR_AGG_LAYOUT)
                        ? (agg->field_offsets ? agg->field_offsets[i] : 0u)
                        : (packed ? pos : p64_align_up(pos, fl.align));
        walk_ppc64_hfa(mod, target, agg->fields[i], base_off + foff, packed, h);
        pos = foff + fl.size;
    }
}

static bool classify_ppc64_hfa(const PirModule *mod, const PirTargetSpec *target,
                               PirType agg_ty, Ppc64Hfa *out_h) {
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u) return false;
    memset(out_h, 0, sizeof(*out_h));
    out_h->valid = true;
    walk_ppc64_hfa(mod, target, agg_ty, 0u, false, out_h);
    if (!out_h->valid || out_h->count == 0u || out_h->count > 8u) return false;
    uint64_t esz = (out_h->base == PIR_SCALAR_F32) ? 4u : 8u;
    /* Must have no padding bytes: total size == count * elem_size and contiguous offsets. */
    if (ly.size != (uint64_t)out_h->count * esz) return false;
    for (uint32_t i = 0u; i < out_h->count; ++i) {
        if (out_h->offs[i] != (uint64_t)i * esz) return false;
    }
    return true;
}

bool pir_abi_ppc64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }

    Ppc64Hfa hfa;
    if (classify_ppc64_hfa(mod, target, agg_ty, &hfa)) {
        out->kind            = PIR_ABI_DIRECT;
        out->has_reg_offsets = true;
        out->reg_count       = hfa.count;
        out->fp_used         = hfa.count;
        PirType ety          = pir_type_scalar(hfa.base);
        for (uint32_t k = 0u; k < hfa.count; ++k) {
            out->regs[k]        = ety;
            out->reg_offsets[k] = hfa.offs[k];
        }
        return true;
    }

    if (ly.size > 16u) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        return true;
    }

    uint32_t nslices = (ly.size <= 8u) ? 1u : 2u;
    out->kind            = PIR_ABI_DIRECT;
    out->has_reg_offsets = true;
    out->reg_count       = nslices;
    out->gp_used         = nslices;
    for (uint32_t s = 0u; s < nslices; ++s) {
        out->regs[s]        = pir_type_scalar(PIR_SCALAR_I64);
        out->reg_offsets[s] = (uint64_t)s * 8u;
    }
    return true;
}

bool pir_abi_ppc64_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirType ti64 = pir_type_scalar(PIR_SCALAR_I64);

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirType agg_ty = pd->abi_type;
        PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
        if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }

        Ppc64Hfa hfa;
        if (classify_ppc64_hfa(mod, target, agg_ty, &hfa)) {
            uint32_t nslots = (uint32_t)((ly.size + 7u) / 8u);
            uint32_t fp_rem = (st->fp_used < 13u) ? (13u - st->fp_used) : 0u;
            uint32_t fp_use = (hfa.count < fp_rem) ? hfa.count : fp_rem;
            out->kind            = PIR_ABI_DIRECT;
            out->has_reg_offsets = true;
            out->reg_count       = hfa.count;
            out->fp_used         = fp_use;
            PirType ety          = pir_type_scalar(hfa.base);
            for (uint32_t k = 0u; k < hfa.count; ++k) {
                out->regs[k]        = ety;
                out->reg_offsets[k] = hfa.offs[k];
            }
            st->fp_used += fp_use;
            st->gp_used += nslots;
            return true;
        }

        if (ly.size <= 16u) {
            uint32_t nslices = (ly.size <= 8u) ? 1u : 2u;
            out->kind            = PIR_ABI_DIRECT;
            out->has_reg_offsets = true;
            out->reg_count       = nslices;
            for (uint32_t s = 0u; s < nslices; ++s) {
                out->regs[s]        = ti64;
                out->reg_offsets[s] = (uint64_t)s * 8u;
                if (st->gp_used < 8u) out->gp_used++;
                st->gp_used++;
            }
            return true;
        }

        /* > 16B non-HFA struct byval: inline across remaining r(3+slot)..r10 + stack save area */
        uint32_t nslots = (uint32_t)((ly.size + 7u) / 8u);
        uint32_t rem    = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t used   = (nslots < rem) ? nslots : rem;
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = (ly.align >= 16u) ? 16u : 8u;
        out->gp_used           = used;
        st->gp_used           += nslots;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        out->kind        = PIR_ABI_DIRECT;
        out->reg_count   = 1u;
        out->regs[0]     = pd->type;
        uint32_t rem     = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t used    = (2u < rem) ? 2u : rem;
        out->gp_used     = used;
        st->gp_used     += 2u;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->type);
        if (ly.size > 16u) {
            out->kind = PIR_ABI_INDIRECT;
            if (st->gp_used < 8u) out->gp_used = 1u;
            st->gp_used += 1u;
            return true;
        }
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 1u;
        out->regs[0]   = pd->type;
        uint32_t slots = (ly.size <= 8u) ? 1u : 2u;
        uint32_t rem   = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t used  = (slots < rem) ? slots : rem;
        out->gp_used   = used;
        st->gp_used   += slots;
        return true;
    }

    bool is_fp = (pd->type.kind == PIR_TYPE_SCALAR &&
                  (pd->type.u.scalar == PIR_SCALAR_F32 || pd->type.u.scalar == PIR_SCALAR_F64));
    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;
    if (is_fp) {
        if (st->fp_used < 13u) {
            out->fp_used = 1u;
            st->fp_used += 1u;
        }
        st->gp_used += 1u;
    } else {
        if (st->gp_used < 8u) out->gp_used = 1u;
        st->gp_used += 1u;
    }
    return true;
}
