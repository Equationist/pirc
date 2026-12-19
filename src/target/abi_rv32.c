/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 32-bit ILP32D (RV32IMAFD) Calling Convention Classifier.
 *
 * Official RISC-V psABI (ILP32D, XLEN=32, FLEN=64):
 *   - GP argument registers: a0..a7 (8 x 32-bit)
 *   - FP argument registers: fa0..fa7 (8 x 64-bit)
 *   - Hardware-FP struct flattening (non-union, non-packed, up to 2 leaves):
 *       * 1 float (f32/f64)                 -> 1 FP reg
 *       * 2 floats (f32/f64 in any combo)   -> 2 FP regs
 *       * 1 float + 1 int (<= 4B)           -> 1 FP reg + 1 GP reg (preserving offsets)
 *     Only used if enough FP (and GP) registers remain; otherwise falls back
 *     to the Integer Calling Convention.
 *   - Integer Calling Convention fallback for aggregates:
 *       * size == 0 / pad-only -> 0 regs
 *       * size <= 8 bytes (2*XLEN) -> 1 (<=4B) or 2 (5..8B) i32 GP words
 *         (if 1 GP reg remains for an 8B struct, lo word in a7, hi word on stack!)
 *       * size > 8 bytes -> passed indirectly by pointer (caller copy) in 1 GP reg,
 *         or returned via hidden sret pointer in a0.
 *   - Scalars:
 *       * i8/i16/i32/ptr: 1 GP reg
 *       * i64: 2 GP regs (NO even-register alignment for non-variadic calls;
 *         may split lo in a7 and hi on stack!)
 *       * f32/f64: 1 FP reg if fp_used < 8; else 1 or 2 GP regs (or stack).
 *       * i128: passed/returned via 16B caller-copy / hidden sret pointer (> 2*XLEN).
 */

#include "target/abi.h"

#include <stdlib.h>
#include <string.h>

#include "lower/lower.h"

bool pir_abi_rv32_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
    bool is_rv32e = (target->arch == PIR_ARCH_RV32EC);
    uint32_t max_gp = is_rv32e ? 6u : 8u;
    bool has_fp  = target->caps.has_hw_fp;
    bool has_f64 = target->caps.has_hw_f64;

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u || pir_agg_is_pad_only(mod, pd->abi_type)) {
            pir_abi_set_empty(out);
            return true;
        }
        if (pir_abi_is_forced_memory(mod, pd->abi_type)) {
            out->kind    = PIR_ABI_INDIRECT;
            out->gp_used = 1u;
            if (st->gp_used < max_gp) st->gp_used++;
            return true;
        }
        if (has_fp && !st->is_va_anon) {
            uint32_t avail_gp = (st->gp_used < max_gp) ? (max_gp - st->gp_used) : 0u;
            uint32_t avail_fp = (st->fp_used < 8u) ? (8u - st->fp_used) : 0u;
            if (pir_abi_riscv_try_fp_struct(mod, target, pd->abi_type, 4u, avail_gp, avail_fp, out)) {
                st->gp_used += out->gp_used;
                st->fp_used += out->fp_used;
                return true;
            }
        }
        /* Integer calling convention fallback: <= 8 bytes in 1..2 i32 words, else indirect ptr. */
        if (ly.size <= 8u) {
            uint32_t nregs = (ly.size <= 4u) ? 1u : 2u;
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = nregs;
            out->gp_used   = nregs;
            for (uint32_t i = 0u; i < nregs; ++i) {
                out->regs[i] = ti32;
            }
            if (!is_rv32e && ly.align >= 8u) {
                if (st->is_va_anon) {
                    if (st->gp_used < max_gp && (st->gp_used & 1u) != 0u) st->gp_used++;
                    out->stack_align = 8u;
                } else if (st->gp_used >= max_gp) {
                    out->stack_align = 8u;
                }
            }
            st->gp_used += nregs;
            if (st->gp_used > max_gp) st->gp_used = max_gp;
            return true;
        }
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        if (st->gp_used < max_gp) st->gp_used++;
        return true;
    }

    /* Normal scalar/vector parameter */
    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        /* 16B scalar (> 2*XLEN): passed indirectly by pointer on RV32/RV32E. */
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        if (st->gp_used < max_gp) st->gp_used++;
        return true;
    }

    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;

    if (pd->type.kind == PIR_TYPE_SCALAR) {
        switch (pd->type.u.scalar) {
            case PIR_SCALAR_F32:
                if (has_fp && !st->is_va_anon && st->fp_used < 8u) {
                    out->fp_used = 1u;
                    st->fp_used++;
                } else {
                    out->gp_used = 1u;
                    if (st->gp_used < max_gp) st->gp_used++;
                }
                break;
            case PIR_SCALAR_F64:
                if (has_f64 && !st->is_va_anon && st->fp_used < 8u) {
                    out->fp_used = 1u;
                    st->fp_used++;
                } else {
                    if (st->is_va_anon) {
                        if (!is_rv32e) {
                            if (st->gp_used < max_gp && (st->gp_used & 1u) != 0u) {
                                st->gp_used++;
                            }
                            out->stack_align = 8u;
                        }
                        uint32_t avail = (st->gp_used < max_gp) ? (max_gp - st->gp_used) : 0u;
                        out->gp_used = (avail >= 2u) ? 2u : avail;
                        st->gp_used += out->gp_used;
                    } else {
                        out->gp_used = 2u;
                        if (!is_rv32e && st->gp_used >= max_gp) out->stack_align = 8u;
                        st->gp_used += 2u;
                        if (st->gp_used > max_gp) st->gp_used = max_gp;
                    }
                }
                break;
            case PIR_SCALAR_I64:
                out->gp_used = 2u;
                if (!is_rv32e && st->gp_used >= max_gp) out->stack_align = 8u;
                st->gp_used += 2u;
                if (st->gp_used > max_gp) st->gp_used = max_gp;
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
                if (st->gp_used < max_gp) st->gp_used++;
                break;
        }
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        /* On RV32/RV32E (max_simd_bits == 0), vectors > 8B are passed indirectly; <= 8B scalarized. */
        PirTypeLayout ly = pir_type_layout(mod, target, pd->type);
        if (ly.size > 8u) {
            out->kind      = PIR_ABI_INDIRECT;
            out->reg_count = 0u;
            out->gp_used   = 1u;
            if (st->gp_used < max_gp) st->gp_used++;
            return true;
        }
        uint32_t gp = 0u, fp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &gp, &fp);
        out->gp_used = gp;
        out->fp_used = has_fp ? fp : 0u;
        st->gp_used += gp;
        if (st->gp_used > max_gp) st->gp_used = max_gp;
        if (has_fp) {
            st->fp_used += fp;
            if (st->fp_used > 8u) st->fp_used = 8u;
        }
        return true;
    }

    return true;
}

bool pir_abi_rv32_retbuf(const PirModule *mod, const PirTargetSpec *target,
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
    /* Return registers on ILP32D: up to 2 GP (a0, a1) and/or 2 FP (fa0, fa1). */
    if (target->caps.has_hw_fp &&
        pir_abi_riscv_try_fp_struct(mod, target, agg_ty, 4u, 2u, 2u, out)) {
        return true;
    }
    if (ly.size <= 8u) {
        uint32_t nregs = (ly.size <= 4u) ? 1u : 2u;
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = nregs;
        out->gp_used   = nregs;
        for (uint32_t i = 0u; i < nregs; ++i) {
            out->regs[i] = pir_type_scalar(PIR_SCALAR_I32);
        }
        return true;
    }
    /* > 8B: hidden sret pointer passed as first GP argument in a0 (consumes 1 GP arg reg). */
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
}
