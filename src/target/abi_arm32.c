/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM 32-bit AAPCS32 / AAPCS32-VFP (Thumb-2 Cortex-M7/M4/M3) C ABI Classifier.
 *
 * Official ARM AAPCS32 + VFP Co-processor Register Candidates:
 *   - Core GP argument registers: r0..r3 (4 x 32-bit).
 *   - VFP argument registers (hard-float, non-variadic): s0..s15 (16 x 32-bit,
 *     overlaid with d0..d7), with AAPCS-VFP backfilling tracked via a 16-bit
 *     occupancy mask stored in st->fp_used (bits 0..15 = s0..s15, bit 16 = spilled).
 *   - 8-byte aligned core arguments (i64, f64 in soft/variadic, align>=8 structs):
 *     even-register aligned (r0:r1 or r2:r3); if r3 would be split, skip r3 and
 *     spill to an 8-byte aligned stack slot.
 *   - HFA (Homogeneous Floating-Point Aggregate, hard-float non-variadic):
 *     1..4 f32 or 1..4 f64 elements -> passed in contiguous s/d regs (or stack),
 *     returned in s0..s3 / d0..d3.
 *   - Non-HFA aggregates:
 *       * retbuf: <= 4 bytes returned in r0; > 4 bytes via hidden sret pointer in r0.
 *       * byval:  <= 16 bytes passed directly as 1..4 i32 words (splitting across
 *                 remaining r0..r3 and stack); > 16 bytes passed indirectly by pointer.
 *   - i128 / vectors (32-bit target without SIMD): passed/returned indirectly via ptr.
 */

#include "target/abi.h"

#include "lower/lower.h"

#define ARM32_VFP_SPILLED_BIT (1u << 16u)

static bool arm32_detect_hfa(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, PirType *out_base, uint32_t *out_cnt) {
    if (!target->caps.has_hw_fp) return false;
    PirAbiHfaInfo hfa;
    if (!pir_abi_walk_hfa(mod, target, agg_ty, 4u, 0u, true, false, &hfa)) return false;
    *out_base = hfa.base_ty;
    *out_cnt  = hfa.count;
    return true;
}

/* Try to allocate `n_slots` contiguous 32-bit VFP s-registers aligned to `align_slots` (1 or 2)
 * using AAPCS32-VFP backfilling. Updates *fp_state on success; marks spilled on failure. */
static bool arm32_alloc_vfp_slots(uint32_t *fp_state, uint32_t n_slots, uint32_t align_slots) {
    if ((*fp_state & ARM32_VFP_SPILLED_BIT) != 0u) return false;
    uint32_t mask = *fp_state & 0xFFFFu;
    uint32_t need = (1u << n_slots) - 1u;
    for (uint32_t s = 0u; s + n_slots <= 16u; s += align_slots) {
        if ((mask & (need << s)) == 0u) {
            *fp_state = (*fp_state & ~0xFFFFu) | (mask | (need << s));
            return true;
        }
    }
    *fp_state |= ARM32_VFP_SPILLED_BIT;
    return false;
}

bool pir_abi_arm32_retbuf_ex(const PirModule *mod, const PirTargetSpec *target,
                             PirType agg_ty, bool is_variadic, PirAbiArgInfo *out) {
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

    /* AAPCS32 §6.5: variadic functions always use the Base Standard (never VFP HFA return). */
    PirType hfa_base = pir_type_scalar(PIR_SCALAR_VOID);
    uint32_t hfa_cnt = 0u;
    if (!is_variadic && arm32_detect_hfa(mod, target, agg_ty, &hfa_base, &hfa_cnt)) {
        pir_abi_pack_words(out, hfa_base, hfa_cnt);
        out->fp_used = hfa_cnt;
        return true;
    }

    /* Official AAPCS32: composite <= 4 bytes returns in r0; > 4 bytes uses hidden sret ptr in r0. */
    if (ly.size <= 4u) {
        pir_abi_set_direct1(out, pir_type_scalar(PIR_SCALAR_I32));
        out->gp_used = 1u;
        return true;
    }

    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
}

bool pir_abi_arm32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out) {
    return pir_abi_arm32_retbuf_ex(mod, target, agg_ty, false, out);
}

bool pir_abi_arm32_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
    /* AAPCS32 §6.5: variadic functions always use the Base Standard (no VFP arg regs). */
    bool use_vfp = target->caps.has_hw_fp && !st->is_variadic;

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirType agg_ty = pd->abi_type;
        PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
        if (ly.size == 0u || pir_agg_is_pad_only(mod, agg_ty)) {
            pir_abi_set_empty(out);
            return true;
        }
        if (pir_abi_is_forced_memory(mod, agg_ty)) {
            pir_abi_set_indirect_gp(out, st, 4u);
            return true;
        }

        /* Hard-float non-variadic HFA (1..4 f32 or 1..4 f64) */
        PirType hfa_base = pir_type_scalar(PIR_SCALAR_VOID);
        uint32_t hfa_cnt = 0u;
        if (use_vfp && arm32_detect_hfa(mod, target, agg_ty, &hfa_base, &hfa_cnt)) {
            uint32_t slots_per = (hfa_base.u.scalar == PIR_SCALAR_F64) ? 2u : 1u;
            bool in_regs = arm32_alloc_vfp_slots(&st->fp_used, hfa_cnt * slots_per, slots_per);
            pir_abi_pack_words(out, hfa_base, hfa_cnt);
            out->fp_used     = in_regs ? hfa_cnt : 0u;
            out->force_stack = !in_regs;
            out->stack_align = (slots_per == 2u) ? 8u : 4u;
            return true;
        }

        /* Non-HFA composite: <= 16 bytes passes as 1..4 i32 words (splitting r0..r3 + stack). */
        if (ly.size <= 16u) {
            uint32_t nw = (uint32_t)((ly.size + 3u) / 4u);
            uint32_t nat_al = pir_abi_natural_align(mod, target, agg_ty);
            if (nat_al >= 8u) {
                pir_abi_align_even_gp(st, 4u);
                out->stack_align = 8u;
            }
            pir_abi_pack_words(out, ti32, nw);
            out->gp_used = pir_abi_take_gp(st, nw, 4u);
            return true;
        }

        /* > 16 bytes non-HFA composite: pass indirectly via caller-copy pointer in 1 GP reg. */
        pir_abi_set_indirect_gp(out, st, 4u);
        return true;
    }

    /* Normal scalar / vector parameters */
    PirType ty = pd->type;
    if (ty.kind == PIR_TYPE_VECTOR) {
        pir_abi_set_indirect_gp(out, st, 4u);
        return true;
    }

    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I128:
                pir_abi_set_indirect_gp(out, st, 4u);
                return true;

            case PIR_SCALAR_I64:
                pir_abi_align_even_gp(st, 4u);
                pir_abi_set_direct1(out, ty);
                out->stack_align = 8u;
                if (st->gp_used + 2u <= 4u) {
                    out->gp_used = 2u;
                    st->gp_used += 2u;
                } else {
                    st->gp_used = 4u;
                }
                return true;

            case PIR_SCALAR_F32:
                pir_abi_set_direct1(out, ty);
                if (use_vfp) {
                    if (arm32_alloc_vfp_slots(&st->fp_used, 1u, 1u)) {
                        out->fp_used = 1u;
                    } else {
                        out->force_stack = true;
                    }
                } else {
                    out->gp_used = pir_abi_take_gp(st, 1u, 4u);
                }
                return true;

            case PIR_SCALAR_F64:
                pir_abi_set_direct1(out, ty);
                out->stack_align = 8u;
                if (use_vfp) {
                    if (arm32_alloc_vfp_slots(&st->fp_used, 2u, 2u)) {
                        out->fp_used = 1u;
                    } else {
                        out->force_stack = true;
                    }
                } else {
                    pir_abi_align_even_gp(st, 4u);
                    if (st->gp_used + 2u <= 4u) {
                        out->gp_used = 2u;
                        st->gp_used += 2u;
                    } else {
                        st->gp_used = 4u;
                    }
                }
                return true;

            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_I32:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_F16:
            case PIR_SCALAR_VALIST:
            case PIR_SCALAR_VOID:
                pir_abi_set_direct1(out, ty);
                out->gp_used = pir_abi_take_gp(st, 1u, 4u);
                return true;
        }
    }

    return false;
}
