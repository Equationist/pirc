/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Xtensa Call0 ABI Classifier (32-bit Little-Endian, soft-float):
 *   - 6 GP argument registers: a2..a7 (32-bit words).
 *   - 4 GP return registers: a2..a5 (aggregates <= 16B returned directly; > 16B via hidden sret in a2).
 *   - 64-bit scalars (i64, f64) and 8B-aligned aggregates align to an even GP slot (a2:a3, a4:a5, a6:a7)
 *     and 8B-aligned stack slot.
 *   - Byval aggregates <= 16B pass directly in 1..4 GP words (or on stack if insufficient regs remain);
 *     aggregates > 16B pass indirectly via caller-copy pointer in 1 GP slot.
 *   - i128 and vectors pass/return via caller-copy / hidden sret pointer.
 */

#include "target/abi.h"

#include <string.h>

#include "lower/lower.h"

bool pir_abi_xtensa_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st,
                          PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirType t32 = pir_type_scalar(PIR_SCALAR_I32);

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->abi_type);
        uint32_t nat_al  = pir_abi_natural_align(mod, target, pd->abi_type);
        if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, pd->abi_type)) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        if (ly.size > 16u || pir_abi_is_forced_memory(mod, pd->abi_type)) {
            out->kind    = PIR_ABI_INDIRECT;
            out->gp_used = 1u;
            if (st->gp_used < 6u) st->gp_used++;
            return true;
        }
        uint32_t nw = (uint32_t)((ly.size + 3u) / 4u);
        if (nw == 0u) nw = 1u;
        if (nw > 4u)  nw = 4u;

        bool need_even = (nat_al >= 8u);
        uint32_t cur = st->gp_used;
        uint32_t pad = 0u;
        if (need_even && cur < 6u && (cur & 1u) != 0u) {
            pad = 1u;
            cur++;
        }
        out->kind        = PIR_ABI_DIRECT;
        out->reg_count   = nw;
        out->stack_align = need_even ? 8u : 4u;
        for (uint32_t k = 0u; k < nw; ++k) out->regs[k] = t32;

        if (cur < 6u) {
            out->pad_gp_before = pad;
            st->gp_used        = cur;
            uint32_t take      = (6u - cur < nw) ? (6u - cur) : nw;
            out->gp_used       = take;
            st->gp_used       += take;
        } else {
            out->force_stack = true;
            st->gp_used      = 6u;
        }
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        if (st->gp_used < 6u) st->gp_used++;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        if (st->gp_used < 6u) st->gp_used++;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR &&
        (pd->type.u.scalar == PIR_SCALAR_I64 || pd->type.u.scalar == PIR_SCALAR_F64)) {
        out->kind        = PIR_ABI_DIRECT;
        out->reg_count   = 1u;
        out->regs[0]     = pd->type;
        out->stack_align = 8u;
        if (st->gp_used < 6u && (st->gp_used & 1u) != 0u) {
            st->gp_used++;
        }
        if (st->gp_used + 2u <= 6u) {
            out->gp_used = 2u;
            st->gp_used += 2u;
        } else {
            st->gp_used = 6u;
        }
        return true;
    }

    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;
    out->gp_used   = 1u;
    if (st->gp_used < 6u) st->gp_used++;
    return true;
}

bool pir_abi_xtensa_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    if (!pir_abi_is_forced_memory(mod, agg_ty) && ly.size <= 16u) {
        uint32_t nw = (uint32_t)((ly.size + 3u) / 4u);
        if (nw == 0u) nw = 1u;
        if (nw > 4u)  nw = 4u;
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = nw;
        out->gp_used   = nw;
        for (uint32_t k = 0u; k < nw; ++k) {
            out->regs[k] = pir_type_scalar(PIR_SCALAR_I32);
        }
        return true;
    }
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
}
