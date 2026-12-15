/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "target/abi.h"

#include <string.h>

#include "lower/lower.h"

static void classify_aapcs64_agg(const PirModule *mod, const PirTargetSpec *target,
                                 PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        out->gp_used   = 0u;
        out->fp_used   = 0u;
        return;
    }
    if (pir_abi_is_forced_memory(mod, agg_ty)) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        return;
    }

    PirAbiHfaInfo hfa;
    if (pir_abi_walk_hfa(mod, target, agg_ty, 4u, 64u, true, false, &hfa)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = hfa.count;
        out->fp_used   = hfa.count;
        for (uint32_t i = 0u; i < hfa.count; ++i) {
            out->regs[i] = hfa.base_ty;
        }
        return;
    }

    if (ly.size <= 16u) {
        uint32_t nregs = (ly.size <= 8u) ? 1u : 2u;
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = nregs;
        out->gp_used   = nregs;
        for (uint32_t i = 0u; i < nregs; ++i) {
            out->regs[i] = pir_type_scalar(PIR_SCALAR_I64);
        }
        return;
    }

    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
}

bool pir_abi_aapcs64_param(const PirModule *mod, const PirTargetSpec *target,
                           const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        classify_aapcs64_agg(mod, target, pd->abi_type, out);
        PirTypeLayout agg_ly = pir_type_layout(mod, target, pd->abi_type);
        uint32_t nat_al  = pir_abi_natural_align(mod, target, pd->abi_type);
        uint32_t nsaa_al = (nat_al > 16u) ? 16u : ((nat_al > 8u) ? nat_al : 8u);
        uint32_t dar_al  = (agg_ly.align > 16u) ? 16u : ((agg_ly.align > 8u) ? agg_ly.align : 8u);
        if (out->kind == PIR_ABI_DIRECT) {
            if (out->reg_count == 0u) {
                return true;
            }
            if (out->fp_used > 0u) {
                if (st->fp_used + out->fp_used > 8u) {
                    /* AAPCS64 all-or-nothing spill: consume remaining FP regs and pass by value on stack.
                     * On Darwin ARM64, fixed HFA stack alignment is the HFA base element alignment
                     * (4 for float, 8 for double), ignoring user _Alignas overrides.
                     * On Linux AAPCS64, stack slots are 8B minimum (capped at 16B natural align). */
                    PirTypeLayout bl = pir_type_layout(mod, target, out->regs[0]);
                    out->pad_fp_before = (st->fp_used < 8u) ? (8u - st->fp_used) : 0u;
                    st->fp_used = 8u;
                    out->stack_align = (target->os == PIR_OS_MACOS) ? bl.align : nsaa_al;
                    if (out->regs[0].kind == PIR_TYPE_SCALAR &&
                        out->regs[0].u.scalar == PIR_SCALAR_F16) {
                        if (target->os == PIR_OS_MACOS) {
                            /* Darwin ARM64 packs spilled f16 HFA elements at 2-byte stack slots;
                             * use force_stack i16 carriers so f16 legalization does not widen to f32. */
                            out->force_stack = true;
                            for (uint32_t i = 0u; i < out->reg_count; ++i) {
                                out->regs[i] = pir_type_scalar(PIR_SCALAR_I16);
                            }
                            out->fp_used = 0u;
                        } else if (out->reg_count >= 2u) {
                            /* Linux/Windows AAPCS64 packs 2..4 f16 elements into a single 8B NSAA slot. */
                            out->regs[0]   = pir_type_scalar(out->reg_count == 2u ? PIR_SCALAR_F32
                                                                                  : PIR_SCALAR_F64);
                            out->reg_count = 1u;
                            out->fp_used   = 1u;
                        }
                    } else if (target->os != PIR_OS_MACOS &&
                        out->regs[0].kind == PIR_TYPE_SCALAR &&
                        out->regs[0].u.scalar == PIR_SCALAR_F32 &&
                        out->reg_count >= 2u) {
                        uint32_t n = out->reg_count;
                        uint32_t k = 0u;
                        while (n >= 2u) {
                            out->regs[k++] = pir_type_scalar(PIR_SCALAR_F64);
                            n -= 2u;
                        }
                        if (n == 1u) {
                            out->regs[k++] = pir_type_scalar(PIR_SCALAR_F32);
                        }
                        out->reg_count = k;
                        out->fp_used   = k;
                    }
                } else {
                    st->fp_used += out->fp_used;
                }
            } else {
                /* Linux AAPCS64 §6.8.2: 16B naturally-aligned composite in GP regs starts at even reg.
                 * Windows ARM64: 16B aligned (incl. _Alignas(16)) fixed composite starts at even reg. */
                uint32_t gp_al = (target->os == PIR_OS_WINDOWS) ? agg_ly.align : nat_al;
                if (target->os != PIR_OS_MACOS && gp_al >= 16u &&
                    (st->gp_used & 1u) != 0u && st->gp_used < 8u) {
                    out->pad_gp_before++;
                    st->gp_used++;
                }
                if (st->gp_used + out->gp_used > 8u) {
                    /* AAPCS64 all-or-nothing spill: consume remaining GP regs and pass by value on stack.
                     * Darwin ARM64 aligns spilled non-HFA composites to effective align (clamped [8, 16]). */
                    if (st->gp_used < 8u) {
                        out->pad_gp_before += 8u - st->gp_used;
                    }
                    st->gp_used = 8u;
                    out->stack_align = (target->os == PIR_OS_MACOS) ? dar_al : nsaa_al;
                } else {
                    st->gp_used += out->gp_used;
                }
            }
        } else {
            if (st->gp_used < 8u) st->gp_used++;
        }
        return true;
    }

    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;
    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        /* Linux AAPCS64 and Windows ARM64 (fixed params) require even GP register pairing (x0:x1, x2:x3, ...);
         * Darwin ARM64 does NOT insert odd-register padding. (Win64 ARM64 variadic args skip GP pads in cabi.c.) */
        if (target->os != PIR_OS_MACOS &&
            (st->gp_used & 1u) != 0u && st->gp_used < 8u) {
            out->pad_gp_before++;
            st->gp_used++;
        }
        out->gp_used = 2u;
        if (st->gp_used + 2u <= 8u) {
            st->gp_used += 2u;
        } else {
            if (st->gp_used < 8u) {
                out->pad_gp_before += 8u - st->gp_used;
                st->gp_used = 8u;
            }
            out->stack_align = 16u;
        }
    } else if (pd->type.kind == PIR_TYPE_VECTOR) {
        if (pir_vec_bits(pd->type.u.vec) > 128u) {
            /* AAPCS64 has no >128-bit NEON parameter registers; pass >16B vectors indirectly. */
            out->kind      = PIR_ABI_INDIRECT;
            out->reg_count = 0u;
            out->gp_used   = 1u;
            out->fp_used   = 0u;
            if (st->gp_used < 8u) st->gp_used++;
            return true;
        }
        uint32_t vgp = 0u, vfp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &vgp, &vfp);
        out->gp_used = vgp;
        out->fp_used = vfp;
        if (vgp > 0u) st->gp_used = (st->gp_used + vgp < 8u) ? (st->gp_used + vgp) : 8u;
        if (vfp > 0u) st->fp_used = (st->fp_used + vfp < 8u) ? (st->fp_used + vfp) : 8u;
    } else if (pd->type.kind == PIR_TYPE_SCALAR &&
               (pd->type.u.scalar == PIR_SCALAR_F32 || pd->type.u.scalar == PIR_SCALAR_F64 ||
                (pd->type.u.scalar == PIR_SCALAR_F16 && pir_target_cabi_f16_in_fp_reg(target)))) {
        out->fp_used = 1u;
        if (st->fp_used < 8u) st->fp_used++;
    } else {
        out->gp_used = 1u;
        if (st->gp_used < 8u) st->gp_used++;
    }
    return true;
}

bool pir_abi_aapcs64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                            PirType agg_ty, PirAbiArgInfo *out) {
    classify_aapcs64_agg(mod, target, agg_ty, out);
    if (out->kind == PIR_ABI_INDIRECT) {
        out->gp_used = 0u; /* ARM64 sret uses x8, not x0..x7 */
        out->fp_used = 0u;
    }
    return true;
}
