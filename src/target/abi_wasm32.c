/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * WebAssembly 32-bit (wasm32-unknown-unknown) Basic C ABI Classifier:
 *   - Scalar parameters (i8/i16/i32/i64/f32/f64/ptr) pass directly as Wasm params.
 *   - Non-empty struct/union byval(@T) arguments pass indirectly via pointer to a
 *     caller-allocated copy on the linear-memory shadow stack.
 *   - Non-empty struct/union returns (retbuf(@T)) return indirectly via hidden sret
 *     pointer passed as parameter 0 (function returns void).
 *   - Variadic arguments pack sequentially into a caller-allocated linear-memory
 *     buffer passed via a trailing hidden i32 pointer parameter.
 */

#include "lower/lower.h"
#include "target/abi.h"

#include <string.h>

bool pir_abi_wasm32_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    (void)st;
    memset(out, 0, sizeof(*out));

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        if (ly.size == 0u || pir_agg_is_pad_only(mod, pd->abi_type)) {
            pir_abi_set_empty(out);
            return true;
        }
        /* Pass non-empty aggregates indirectly via pointer to caller shadow-stack copy. */
        out->kind = PIR_ABI_INDIRECT;
        return true;
    }

    pir_abi_set_direct1(out, pd->type);
    return true;
}

bool pir_abi_wasm32_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out) {
    return pir_abi_retbuf_indirect(mod, target, agg_ty, true, 0u, out);
}
