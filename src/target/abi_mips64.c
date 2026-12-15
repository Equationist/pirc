/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * MIPS 64-bit N64 C ABI Classifier (mips64-unknown-elf / mips64el-unknown-elf /
 * mips64-unknown-linux-gnu / mips64el-unknown-linux-gnu).
 *
 * Official MIPS N64 ABI Rules (verified against Clang -mcpu=mips64r2 -mabi=64):
 *   - 8 unified 8-byte argument slots (slot 0..7):
 *       * Slot k < 8: GP in $a(k) ($4..$11), non-variadic scalar f32/f64 in $f(12+k).
 *       * Overflow slots >= 8: 8-byte aligned stack at 0($sp)+ (NO mandatory home area).
 *   - Struct value arguments (byval(@T)):
 *       * Empty / pad-only -> 0 slots.
 *       * size <= 16 bytes -> 1..2 8-byte slots: an 8-byte chunk consisting of a single
 *         aligned f64 field (not inside a union or packed) passes in $f(12+slot);
 *         all other chunks (including f32 / {f32,f32} / ints) pass in GP $a(slot)
 *         (left-justified on Big-Endian, right-justified on Little-Endian).
 *       * size > 16 bytes -> passed inline across remaining $a(slot)..$a7 + 0($sp)+
 *         via stack_byval_size.
 *   - Struct returns (retbuf(@T)):
 *       * Empty / pad-only -> void.
 *       * size <= 16 bytes:
 *           - Struct containing ONLY 1 or 2 scalar FP fields (f32 or f64, not union/array):
 *             returned in $f0 (1 field) or $f0, $f2 (2 fields)!
 *           - Otherwise: returned in $v0 (<=8B) or $v0, $v1 (9..16B) as 1..2 i64 words
 *             (left-justified on Big-Endian).
 *       * size > 16 bytes -> hidden sret pointer in $a0 ($4), returned in $v0 ($2)
 *         (PIR_CABI_RET_SRET_RAX).
 *   - i128: passed directly as 2 i64 words in consecutive slots, returned in $v0:$v1.
 *   - Vectors: <= 16B direct in 1..2 i64 GP slots; > 16B indirect via ptr.
 */

#include "target/abi.h"
#include "lower/lower.h"

#include <string.h>

typedef struct {
    bool     only_fp;
    uint32_t fp_count;
    PirType  fp_types[2];
    uint64_t fp_offs[2];
    bool     has_f64_at[2];
    bool     has_non_f64_at[2];
} Mips64AggWalk;

static void walk_m64_agg(const PirModule *mod, const PirTargetSpec *target,
                         PirType ty, uint64_t base_off, bool in_packed,
                         Mips64AggWalk *w) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_VOID) return;
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        uint64_t end = base_off + (ly.size > 0u ? ly.size : 1u);
        uint32_t si = (uint32_t)(base_off / 8u);
        if (ty.u.scalar == PIR_SCALAR_F64 && !in_packed && (base_off % 8u) == 0u && si < 2u) {
            w->has_f64_at[si] = true;
        } else {
            for (uint32_t k = si; k < 2u && (uint64_t)k * 8u < end; ++k) {
                w->has_non_f64_at[k] = true;
            }
        }
        if (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64) {
            if (!in_packed && w->fp_count < 2u) {
                w->fp_types[w->fp_count] = ty;
                w->fp_offs[w->fp_count]  = base_off;
                w->fp_count++;
            } else {
                w->only_fp = false;
            }
        } else {
            w->only_fp = false;
        }
        return;
    }
    if (ty.kind == PIR_TYPE_VECTOR) {
        w->only_fp = false;
        w->has_non_f64_at[0] = true;
        w->has_non_f64_at[1] = true;
        return;
    }
    uint32_t aid = ty.u.agg_id;
    if (aid >= mod->agg_types.len) { w->only_fp = false; return; }
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->kind == PIR_AGG_UNION || agg->kind == PIR_AGG_ARRAY) {
        w->only_fp = false;
        PirTypeLayout ly = pir_type_layout(mod, target, ty);
        uint64_t end = base_off + (ly.size > 0u ? ly.size : 1u);
        for (uint32_t k = (uint32_t)(base_off / 8u); k < 2u && (uint64_t)k * 8u < end; ++k) {
            w->has_non_f64_at[k] = true;
        }
        return;
    }
    bool packed = in_packed || (agg->kind == PIR_AGG_PACKED_STRUCT);
    uint64_t pos = 0u;
    for (uint32_t i = 0u; i < agg->field_count; ++i) {
        PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
        uint64_t foff = (agg->kind == PIR_AGG_LAYOUT)
                        ? (agg->field_offsets ? agg->field_offsets[i] : 0u)
                        : (packed ? pos : pir_abi_align_up(pos, fl.align));
        walk_m64_agg(mod, target, agg->fields[i], base_off + foff, packed, w);
        pos = foff + fl.size;
    }
}

bool pir_abi_mips64_retbuf(const PirModule *mod, const PirTargetSpec *target,
                           PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    if (ly.size > 16u || pir_abi_is_forced_memory(mod, agg_ty)) {
        out->kind    = PIR_ABI_INDIRECT;
        out->gp_used = 1u;
        return true;
    }

    Mips64AggWalk w;
    memset(&w, 0, sizeof(w));
    w.only_fp = true;
    walk_m64_agg(mod, target, agg_ty, 0u, false, &w);

    if (w.only_fp && w.fp_count >= 1u && w.fp_count <= 2u) {
        out->kind            = PIR_ABI_DIRECT;
        out->has_reg_offsets = true;
        out->reg_count       = w.fp_count;
        out->fp_used         = w.fp_count;
        for (uint32_t k = 0u; k < w.fp_count; ++k) {
            out->regs[k]        = w.fp_types[k];
            out->reg_offsets[k] = w.fp_offs[k];
        }
        return true;
    }

    uint32_t nslices = (ly.size <= 8u) ? 1u : 2u;
    out->kind            = PIR_ABI_DIRECT;
    out->has_reg_offsets = true;
    out->reg_count       = nslices;
    out->gp_used         = nslices;
    for (uint32_t s = 0u; s < nslices; ++s) {
        out->regs[s]        = pir_type_scalar(PIR_SCALAR_I64);
        out->reg_offsets[s] = (uint64_t)s * 8u;
    }
    return true;
}

bool pir_abi_mips64_param(const PirModule *mod, const PirTargetSpec *target,
                          const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirType ti64 = pir_type_scalar(PIR_SCALAR_I64);
    PirType tf64 = pir_type_scalar(PIR_SCALAR_F64);

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirType agg_ty = pd->abi_type;
        PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
        if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        if (ly.align >= 16u && st->gp_used < 8u && (st->gp_used & 1u) != 0u) {
            /* MIPS64 N64: 16-byte aligned aggregates start on an even 8-byte arg slot. */
            out->pad_gp_before = 1u;
            st->gp_used += 1u;
        }
        if (!pir_abi_is_forced_memory(mod, agg_ty) && ly.size <= 16u) {
            uint32_t nslices = (ly.size <= 8u) ? 1u : 2u;
            Mips64AggWalk w;
            memset(&w, 0, sizeof(w));
            w.only_fp = true;
            walk_m64_agg(mod, target, agg_ty, 0u, false, &w);

            out->kind            = PIR_ABI_DIRECT;
            out->has_reg_offsets = true;
            out->reg_count       = nslices;
            if (ly.align >= 16u) out->stack_align = 16u;
            for (uint32_t s = 0u; s < nslices; ++s) {
                bool pure_f64 = w.has_f64_at[s] && !w.has_non_f64_at[s];
                out->regs[s]        = pure_f64 ? tf64 : ti64;
                out->reg_offsets[s] = (uint64_t)s * 8u;
                if (st->gp_used < 8u) {
                    if (pure_f64) out->fp_used++;
                    else          out->gp_used++;
                    st->gp_used++;
                }
            }
            return true;
        }

        /* > 16B struct byval: inline across remaining $a0..$a7 + 0($sp)+ */
        uint32_t nslots = (uint32_t)((ly.size + 7u) / 8u);
        uint32_t rem    = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t used   = (nslots < rem) ? nslots : rem;
        out->kind              = PIR_ABI_INDIRECT;
        out->stack_byval_size  = ly.size;
        out->stack_byval_align = (ly.align >= 16u) ? 16u : 8u;
        out->gp_used           = used;
        st->gp_used           += used;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        out->kind        = PIR_ABI_DIRECT;
        out->reg_count   = 1u;
        out->regs[0]     = pd->type;
        out->stack_align = 16u;
        uint32_t rem     = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t used    = (2u < rem) ? 2u : rem;
        out->gp_used     = used;
        st->gp_used     += used;
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->type);
        if (ly.size > 16u) {
            out->kind = PIR_ABI_INDIRECT;
            if (st->gp_used < 8u) {
                out->gp_used = 1u;
                st->gp_used += 1u;
            }
            return true;
        }
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 1u;
        out->regs[0]   = pd->type;
        if (ly.size >= 16u && target->caps.max_simd_bits >= 128u) {
            if (st->gp_used < 8u && (st->gp_used & 1u) != 0u) {
                out->pad_gp_before = 1u;
                st->gp_used += 1u;
            }
            out->stack_align = 16u;
        }
        uint32_t vgp = 0u, vfp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &vgp, &vfp);
        uint32_t slots = vgp + vfp;
        uint32_t rem   = (st->gp_used < 8u) ? (8u - st->gp_used) : 0u;
        uint32_t used  = (slots < rem) ? slots : rem;
        if (vfp > 0u) out->fp_used = used;
        else          out->gp_used = used;
        st->gp_used   += used;
        return true;
    }

    bool is_fp = (pd->type.kind == PIR_TYPE_SCALAR &&
                  (pd->type.u.scalar == PIR_SCALAR_F32 || pd->type.u.scalar == PIR_SCALAR_F64));
    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;
    if (st->gp_used < 8u) {
        if (is_fp) out->fp_used = 1u;
        else       out->gp_used = 1u;
        st->gp_used += 1u;
    }
    return true;
}
