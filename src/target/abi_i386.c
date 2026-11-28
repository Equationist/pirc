/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * System V i386 (cdecl) C ABI Classifier:
 *   - All arguments are passed on the stack in 4-byte aligned slots (0 GP/FP arg regs).
 *   - Struct/union byval(@T) arguments are copied inline onto the stack argument area
 *     (4-byte aligned, rounded up to a multiple of 4 bytes).
 *   - All non-empty struct/union returns (retbuf(@T)) are returned via hidden sret pointer
 *     passed as the first stack argument, returned in eax, and popped by the callee via `ret $4`.
 *   - Scalar returns: i8/i16/i32/ptr in eax; i64 in eax:edx; f32/f64 in x87 st(0).
 */

#include "lower/lower.h"
#include "target/abi.h"

#include <string.h>

bool pir_abi_i386_param(const PirModule *mod, const PirTargetSpec *target,
                        const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    (void)st;
    memset(out, 0, sizeof(*out));

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, pd->abi_type)) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        /* SysV i386: copy aggregate bytes directly into outgoing stack argument slots. */
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = (ly.align > 4u) ? 4u : (ly.align > 0u ? ly.align : 4u);
        return true;
    }

    /* All scalar/vector parameters pass on the 4-byte-aligned stack. */
    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;
    return true;
}

bool pir_abi_i386_retbuf(const PirModule *mod, const PirTargetSpec *target,
                         PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    /* SysV i386: every non-empty aggregate returns via hidden sret ptr (callee pops via ret $4). */
    out->kind = PIR_ABI_INDIRECT;
    return true;
}
