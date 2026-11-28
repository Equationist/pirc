/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Motorola 68000 / 68040 (m68k-unknown-elf / m68k-unknown-linux-gnu) C ABI Classifier.
 *
 * System V M68k cdecl rules:
 *   - All arguments are passed on the 4-byte-aligned stack (big-endian, high word first).
 *   - Scalar integer/pointer returns in %d0; 64-bit i64 returns in %d0:%d1 (%d0 = hi, %d1 = lo).
 *   - Hardware FPU scalar f32/f64 returns in %fp0.
 *   - Aggregate value arguments (byval(@T)) are copied inline onto the 4-byte-aligned stack.
 *   - All non-empty aggregate returns (retbuf(@T)) use a hidden sret pointer as param 0 on stack.
 */

#include "target/abi.h"
#include "lower/lower.h"

#include <string.h>

bool pir_abi_m68k_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    (void)st;
    memset(out, 0, sizeof(*out));

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = 4u;
        return true;
    }

    PirType ty = pd->type;
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I128) {
            out->kind = PIR_ABI_INDIRECT;
            return true;
        }
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 1u;
        out->regs[0]   = ty;
        return true;
    }

    out->kind = PIR_ABI_INDIRECT;
    return true;
}

bool pir_abi_m68k_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    out->kind = PIR_ABI_INDIRECT;
    return true;
}
