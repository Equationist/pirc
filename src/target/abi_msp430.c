/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * TI MSP430 (msp430-unknown-elf) C ABI Classifier.
 *
 * Official LLVM/Clang & TI MSP430 EABI rules (verified against clang --target=msp430-unknown-elf -O2):
 *   - 4 GP argument registers (r12, r13, r14, r15), 16 bits each.
 *   - No hardware floating-point registers (f32 -> i32, f64 -> i64 via soft-float).
 *   - Scalar natural alignments are capped at 2 bytes; pointers and va_list are 2 bytes.
 *   - All non-empty aggregate returns (retbuf(@T)) use a hidden sret pointer in r12
 *     (PIR_ABI_INDIRECT, consuming 1 GP arg register).
 *   - All aggregate value arguments (byval(@T)) are passed inline on the 2-byte-aligned stack
 *     (PIR_ABI_INDIRECT with stack_byval_size = size, stack_byval_align = 2, NOT consuming r12..r15).
 *   - Multi-word scalar args (i32 = 2x i16, i64 = 4x i16) occupy consecutive available
 *     registers from r12..r15 and spill remaining words to the 2-byte-aligned stack.
 *   - Variadic functions pass ALL arguments (fixed and variadic) on the 2-byte-aligned stack.
 */

#include "target/abi.h"
#include "lower/lower.h"

#include <string.h>

bool pir_abi_msp430_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        /* Clang MSP430 ABI: byval structs are copied inline onto the 2-byte-aligned stack. */
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = 2u;
        return true;
    }

    PirType ty = pd->type;
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I128:
                out->kind    = PIR_ABI_INDIRECT;
                out->gp_used = (st->gp_used < 4u) ? 1u : 0u;
                if (st->gp_used < 4u) st->gp_used++;
                return true;

            case PIR_SCALAR_I64:
            case PIR_SCALAR_F64:
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = ty;
                if (st->gp_used < 4u) {
                    uint32_t take = (4u - st->gp_used >= 4u) ? 4u : (4u - st->gp_used);
                    out->gp_used = take;
                    st->gp_used += take;
                }
                return true;

            case PIR_SCALAR_I32:
            case PIR_SCALAR_F32:
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = ty;
                if (st->gp_used < 4u) {
                    uint32_t take = (4u - st->gp_used >= 2u) ? 2u : (4u - st->gp_used);
                    out->gp_used = take;
                    st->gp_used += take;
                }
                return true;

            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_F16:
            case PIR_SCALAR_VALIST:
            case PIR_SCALAR_VOID:
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = ty;
                if (st->gp_used < 4u) {
                    out->gp_used = 1u;
                    st->gp_used++;
                }
                return true;
        }
    }

    /* Fallback for non-scalar (e.g. lowered vector): pass indirectly by pointer. */
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = (st->gp_used < 4u) ? 1u : 0u;
    if (st->gp_used < 4u) st->gp_used++;
    return true;
}

bool pir_abi_msp430_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    /* All non-empty structs return via hidden sret pointer in r12. */
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
}
