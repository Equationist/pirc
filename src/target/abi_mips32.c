/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * MIPS 32-bit O32 C ABI Classifier (mips-unknown-elf / mipsel-unknown-elf /
 * mips-unknown-linux-gnu / mipsel-unknown-linux-gnu).
 *
 * Official MIPS O32 ABI Rules (verified against Clang -mcpu=mips32r2 -mabi=32):
 *   - 4 x 32-bit argument slots in $a0..$a3 ($4..$7), backed by a mandatory
 *     16-byte caller home area at 0($sp)..12($sp); overflow args at 16($sp)+.
 *   - Leading floating-point argument rule:
 *       * Arg 0 if scalar f32/f64 (and no hidden sret) -> $f12 (consumes 1 or 2 GP slots).
 *       * Arg 1 if scalar f32/f64 AND Arg 0 was also FP -> $f14 (consumes 1 or 2 GP slots).
 *       * Once ANY non-FP arg (including hidden sret) is seen, all subsequent FP args
 *         pass in GP regs ($a0..$a3) / stack (with 8-byte alignment for f64).
 *   - 8-byte aligned arguments (i64, f64, align>=8 structs) align to an even
 *     slot ($a0:$a1, $a2:$a3, or 8-byte aligned stack offset).
 *   - Aggregate returns (retbuf(@T)):
 *       * Empty/pad-only -> void.
 *       * Any non-empty aggregate (even 1 byte) -> hidden sret pointer in $a0 ($4),
 *         returned in $v0 ($2) (PIR_CABI_RET_SRET_RAX).
 *   - Aggregate value arguments (byval(@T)):
 *       * <= 16 bytes -> passed directly as 1..4 i32 words (left-justified on BE,
 *         right-justified on LE, splitting seamlessly across $a0..$a3 + 16($sp)+).
 *       * > 16 bytes -> passed inline by value across remaining $a0..$a3 + stack
 *         via stack_byval_size (callee homes remaining $a regs into 0($fp)..12($fp)).
 *   - i128 & vectors (32-bit target without SIMD): passed/returned indirectly via ptr.
 */

#include "target/abi.h"
#include "lower/lower.h"

bool pir_abi_mips32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out) {
    /* MIPS O32: every non-empty aggregate returns via hidden sret pointer in $a0 -> $v0. */
    return pir_abi_retbuf_indirect(mod, target, agg_ty, true, 1u, out);
}

bool pir_abi_mips32_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirType agg_ty = pd->abi_type;
        PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
        if (ly.size == 0u || pir_agg_is_pad_only(mod, agg_ty)) {
            pir_abi_set_empty(out);
            return true;
        }
        /* Any non-FP arg locks out leading FP register allocation. */
        st->fp_used = 2u;

        uint32_t nat_al = pir_abi_natural_align(mod, target, agg_ty);
        if (!pir_abi_is_forced_memory(mod, agg_ty) && ly.size <= 16u) {
            uint32_t nw = (uint32_t)((ly.size + 3u) / 4u);
            if (nat_al >= 8u) {
                pir_abi_align_even_gp(st, 4u);
                out->stack_align = 8u;
            }
            pir_abi_pack_words(out, ti32, nw);
            out->gp_used = pir_abi_take_gp(st, nw, 4u);
            return true;
        }

        /* > 16B struct byval: inline copy across remaining $a0..$a3 + 16($sp)+. */
        uint32_t nw = (uint32_t)((ly.size + 3u) / 4u);
        if (nat_al >= 8u) pir_abi_align_even_gp(st, 4u);
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = (nat_al >= 8u) ? 8u : 4u;
        out->gp_used           = pir_abi_take_gp(st, nw, 4u);
        return true;
    }

    PirType ty = pd->type;
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I128) {
            st->fp_used = 2u;
            pir_abi_set_indirect_gp(out, st, 4u);
            return true;
        }
        if (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64) {
            bool is_f64 = (ty.u.scalar == PIR_SCALAR_F64);
            bool leading_fp = !st->is_va_anon &&
                              ((st->fp_used == 0u && st->gp_used == 0u) ||
                               (st->fp_used == 1u));
            if (is_f64) {
                pir_abi_align_even_gp(st, 4u);
                out->stack_align = 8u;
            }
            pir_abi_set_direct1(out, ty);
            uint32_t slots = is_f64 ? 2u : 1u;
            if (leading_fp) {
                st->fp_used++;
                out->fp_used = 1u;
                pir_abi_take_gp(st, slots, 4u);
            } else {
                st->fp_used = 2u;
                uint32_t rem = (st->gp_used < 4u) ? (4u - st->gp_used) : 0u;
                uint32_t used = (slots <= rem) ? slots : 0u;
                out->gp_used = used;
                st->gp_used += (used > 0u) ? used : rem;
            }
            return true;
        }
        if (ty.u.scalar == PIR_SCALAR_I64) {
            st->fp_used = 2u;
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
        }
        st->fp_used = 2u;
        pir_abi_set_direct1(out, ty);
        out->gp_used = pir_abi_take_gp(st, 1u, 4u);
        return true;
    }

    /* Vectors: passed indirectly on 32-bit target without SIMD. */
    st->fp_used = 2u;
    pir_abi_set_indirect_gp(out, st, 4u);
    return true;
}
