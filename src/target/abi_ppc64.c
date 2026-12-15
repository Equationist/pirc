/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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

bool pir_abi_ppc64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    if (pir_abi_is_forced_memory(mod, agg_ty)) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        return true;
    }

    PirAbiHfaInfo hfa;
    if (pir_abi_walk_hfa(mod, target, agg_ty, 8u, 0u, false, true, &hfa)) {
        out->kind            = PIR_ABI_DIRECT;
        out->has_reg_offsets = true;
        out->reg_count       = hfa.count;
        out->fp_used         = hfa.count;
        for (uint32_t k = 0u; k < hfa.count; ++k) {
            out->regs[k]        = hfa.base_ty;
            out->reg_offsets[k] = hfa.offsets[k];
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

        bool forced_mem = pir_abi_is_forced_memory(mod, agg_ty);

        PirAbiHfaInfo hfa;
        if (!forced_mem && pir_abi_walk_hfa(mod, target, agg_ty, 8u, 0u, false, true, &hfa)) {
            uint32_t nslots = (uint32_t)((ly.size + 7u) / 8u);
            uint32_t fp_rem = (st->fp_used < 13u) ? (13u - st->fp_used) : 0u;
            uint32_t fp_use = (hfa.count < fp_rem) ? hfa.count : fp_rem;
            out->kind            = PIR_ABI_DIRECT;
            out->has_reg_offsets = true;
            out->reg_count       = hfa.count;
            out->fp_used         = fp_use;
            for (uint32_t k = 0u; k < hfa.count; ++k) {
                out->regs[k]        = hfa.base_ty;
                out->reg_offsets[k] = hfa.offsets[k];
            }
            st->fp_used += fp_use;
            st->gp_used += nslots;
            return true;
        }

        if (ly.align >= 16u && (st->gp_used & 1u) != 0u) {
            /* ELFv2: 16-byte aligned aggregates start on an even 8-byte parameter slot. */
            out->pad_gp_before = 1u;
            st->gp_used += 1u;
        }

        if (!forced_mem && ly.size <= 16u) {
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
        if (target->caps.max_simd_bits >= 128u) {
            /* ELFv2 VSX/VMX ABI: 8B/16B vectors pass in v2..v13 (up to 12 VRs, independent
             * of scalar f1..f13) and reserve 1 (8B) or 2 (16B, 16B-aligned) 8-byte slots
             * in the parameter save area. */
            if (ly.size >= 16u && (st->gp_used & 1u) != 0u) {
                st->gp_used++;
            }
            uint32_t nslots = (ly.size >= 16u) ? 2u : 1u;
            if (st->vec_used < 12u) {
                out->vec_used = 1u;
                st->vec_used += 1u;
            }
            st->gp_used += nslots;
            if (ly.size >= 16u) out->stack_align = 16u;
            return true;
        }
        uint32_t vgp = 0u, vfp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &vgp, &vfp);
        if (vgp > 0u) {
            uint32_t rem  = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
            uint32_t used = (vgp < rem) ? vgp : rem;
            out->gp_used  = used;
            st->gp_used  += vgp;
        }
        if (vfp > 0u) {
            uint32_t frem  = (st->fp_used < 13u) ? (13u - st->fp_used) : 0u;
            uint32_t fused = (vfp < frem) ? vfp : frem;
            out->fp_used   = fused;
            st->fp_used   += fused;
            st->gp_used   += vfp;
        }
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
