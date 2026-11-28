/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 32-bit Big-Endian (SPARCv8, sparc-unknown-elf / sparc-unknown-linux-gnu)
 * C ABI Classifier (System V SPARC ABI).
 *
 * Rules:
 *   - Up to 6 32-bit argument words in %o0..%o5 (%i0..%i5 in callee after `save`);
 *     overflow arguments on 4-byte-aligned stack starting at [%sp+92] / [%fp+92].
 *   - Even float (1 word) and double (2 consecutive words, NO even-register alignment!)
 *     are passed in %o0..%o5 / stack!
 *   - Integer returns in %o0 (%i0); 64-bit i64 returns in %o0:%o1 (%o0=hi, %o1=lo).
 *   - Hardware FPU f32 returns in %f0; f64 returns in %f0:%f1.
 *   - Aggregate value arguments (byval(@T)) are passed by hidden pointer (caller copy)
 *     in a single GP register / stack word (matching SysV SPARCv8 & Clang).
 *   - Non-empty aggregate returns (retbuf(@T)) use a hidden sret pointer at [%sp+64]
 *     (NOT consuming %o0!), with `unimp <size>` after the call delay slot and callee
 *     returning via `jmp %i7+12; restore` with the sret pointer in %i0.
 */

#include "target/abi.h"
#include "lower/lower.h"

#include <string.h>

bool pir_abi_sparc32_param(const PirModule *mod, const PirTargetSpec *target,
                           const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        /* SysV SPARCv8 passes aggregate byval via caller-copied hidden pointer in 1 GP slot. */
        out->kind = PIR_ABI_INDIRECT;
        if (st->gp_used < 6u) {
            st->gp_used += 1u;
            out->gp_used = 1u;
        }
        return true;
    }

    PirType ty = pd->type;
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I128) {
            out->kind = PIR_ABI_INDIRECT;
            if (st->gp_used < 6u) {
                st->gp_used += 1u;
                out->gp_used = 1u;
            }
            return true;
        }
        uint32_t words = (ty.u.scalar == PIR_SCALAR_I64 || ty.u.scalar == PIR_SCALAR_F64) ? 2u : 1u;
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 1u;
        out->regs[0]   = ty;
        uint32_t used  = 0u;
        for (uint32_t k = 0u; k < words && st->gp_used < 6u; ++k) {
            st->gp_used += 1u;
            used++;
        }
        out->gp_used = used;
        return true;
    }

    out->kind = PIR_ABI_INDIRECT;
    if (st->gp_used < 6u) {
        st->gp_used += 1u;
        out->gp_used = 1u;
    }
    return true;
}

bool pir_abi_sparc32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                            PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    /* Hidden sret pointer lives at [%sp+64], consuming 0 GP arg registers (%o0..%o5). */
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 0u;
    return true;
}
