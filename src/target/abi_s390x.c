/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * IBM s390x (SystemZ z13, 64-bit Big-Endian) ELF ABI Calling Convention Classifier.
 *
 * Verified against Clang --target=s390x-unknown-linux-gnu -march=z13 -O2:
 *   - Independent GP (5 regs: %r2..%r6) and FP (4 regs: %f0, %f2, %f4, %f6) counters.
 *   - Overflow stack arguments start at 160(%r15) in 8-byte slots (narrow ints
 *     right-justified at slot + (8 - width)).
 *   - Aggregate returns (`retbuf`):
 *       * Empty / pad-only -> void (0 regs).
 *       * EVERY non-empty aggregate return (regardless of size, even 1B / 4B / 8B!)
 *         uses a hidden sret pointer in %r2 (PIR_ABI_INDIRECT, gp_used = 1, NOT returned).
 *   - Aggregate params (`byval`):
 *       * Empty / pad-only -> 0 slots.
 *       * Size in {1, 2, 4, 8}:
 *           - Single-element f32 (size 4) -> direct f32 in FP reg (%f0/%f2/%f4/%f6 or stack).
 *           - Single-element f64 (size 8) -> direct f64 in FP reg (%f0/%f2/%f4/%f6 or stack).
 *           - Otherwise -> direct scalar int (i8/i16/i32/i64 matching size) in 1 GP reg
 *             (right-justified in big-endian register/stack slot).
 *       * All other sizes (3, 5, 6, 7, or > 8 bytes):
 *           - PIR_ABI_INDIRECT: caller copies to temp alloca and passes pointer in 1 GP reg.
 *   - i128: passed indirectly via pointer in 1 GP reg / stack; returned via hidden sret pointer in %r2.
 *   - Vectors: > 16B indirect via pointer in 1 GP reg; <= 16B direct.
 */

#include "target/abi.h"

#include <string.h>

#include "lower/lower.h"

static bool s390x_single_fp_agg(const PirModule *mod, const PirTargetSpec *target,
                                PirType ty, uint64_t expected_size, PirScalarType *out_fp) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_F32 && expected_size == 4u) {
            *out_fp = PIR_SCALAR_F32;
            return true;
        }
        if (ty.u.scalar == PIR_SCALAR_F64 && expected_size == 8u) {
            *out_fp = PIR_SCALAR_F64;
            return true;
        }
        return false;
    }
    if (ty.kind == PIR_TYPE_VECTOR) return false;
    uint32_t aid = ty.u.agg_id;
    if (aid >= mod->agg_types.len) return false;
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->kind == PIR_AGG_STRUCT || agg->kind == PIR_AGG_PACKED_STRUCT ||
        agg->kind == PIR_AGG_LAYOUT) {
        uint32_t found = 0u;
        PirType single = pir_type_scalar(PIR_SCALAR_VOID);
        for (uint32_t i = 0u; i < agg->field_count; ++i) {
            PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
            if (fl.size == 0u || pir_abi_is_pad_only_agg(mod, agg->fields[i])) continue;
            found++;
            if (found > 1u) return false;
            single = agg->fields[i];
        }
        if (found != 1u) return false;
        return s390x_single_fp_agg(mod, target, single, expected_size, out_fp);
    }
    return false;
}

static bool s390x_single_vec_agg(const PirModule *mod, const PirTargetSpec *target,
                                 PirType ty, uint64_t expected_size, PirType *out_vec) {
    if (ty.kind == PIR_TYPE_VECTOR) {
        uint64_t vsz = (uint64_t)(pir_vec_bits(ty.u.vec) / 8u);
        if (vsz == expected_size && (vsz == 8u || vsz == 16u)) {
            *out_vec = ty;
            return true;
        }
        return false;
    }
    if (ty.kind == PIR_TYPE_SCALAR) return false;
    uint32_t aid = ty.u.agg_id;
    if (aid >= mod->agg_types.len) return false;
    const PirAggDef *agg = &mod->agg_types.data[aid];
    if (agg->kind == PIR_AGG_STRUCT || agg->kind == PIR_AGG_PACKED_STRUCT ||
        agg->kind == PIR_AGG_LAYOUT) {
        uint32_t found = 0u;
        PirType single = pir_type_scalar(PIR_SCALAR_VOID);
        for (uint32_t i = 0u; i < agg->field_count; ++i) {
            PirTypeLayout fl = pir_type_layout(mod, target, agg->fields[i]);
            if (fl.size == 0u || pir_abi_is_pad_only_agg(mod, agg->fields[i])) continue;
            found++;
            if (found > 1u) return false;
            single = agg->fields[i];
        }
        if (found != 1u) return false;
        return s390x_single_vec_agg(mod, target, single, expected_size, out_vec);
    }
    return false;
}

bool pir_abi_s390x_retbuf(const PirModule *mod, const PirTargetSpec *target,
                          PirType agg_ty, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));
    PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
    if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 0u;
        return true;
    }
    /* SystemZ ELF ABI: EVERY non-empty aggregate return uses hidden sret pointer in %r2. */
    out->kind    = PIR_ABI_INDIRECT;
    out->gp_used = 1u;
    return true;
}

bool pir_abi_s390x_param(const PirModule *mod, const PirTargetSpec *target,
                         const PirParamDecl *pd, PirAbiRegState *st, PirAbiArgInfo *out) {
    memset(out, 0, sizeof(*out));

    if (pd->abi_kind == PIR_PARAM_BYVAL) {
        PirType agg_ty = pd->abi_type;
        PirTypeLayout ly = pir_type_layout(mod, target, agg_ty);
        if (ly.size == 0u || pir_abi_is_pad_only_agg(mod, agg_ty)) {
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 0u;
            return true;
        }
        if (target->caps.max_simd_bits >= 128u && (ly.size == 8u || ly.size == 16u)) {
            PirType vty;
            if (s390x_single_vec_agg(mod, target, agg_ty, ly.size, &vty)) {
                /* SystemZ z13 Vector ABI: single-vector struct (8B/16B) passes in %v24..%v31. */
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = vty;
                if (st->vec_used < 8u) {
                    out->vec_used = 1u;
                    st->vec_used += 1u;
                }
                return true;
            }
        }
        if (ly.size == 1u || ly.size == 2u || ly.size == 4u || ly.size == 8u) {
            PirScalarType fp_sc = PIR_SCALAR_VOID;
            if ((ly.size == 4u || ly.size == 8u) &&
                s390x_single_fp_agg(mod, target, agg_ty, ly.size, &fp_sc)) {
                out->kind      = PIR_ABI_DIRECT;
                out->reg_count = 1u;
                out->regs[0]   = pir_type_scalar(fp_sc);
                if (st->fp_used < 4u) {
                    out->fp_used = 1u;
                    st->fp_used += 1u;
                }
                return true;
            }
            PirScalarType isc = (ly.size == 1u) ? PIR_SCALAR_I8
                              : (ly.size == 2u) ? PIR_SCALAR_I16
                              : (ly.size == 4u) ? PIR_SCALAR_I32 : PIR_SCALAR_I64;
            out->kind      = PIR_ABI_DIRECT;
            out->reg_count = 1u;
            out->regs[0]   = pir_type_scalar(isc);
            if (st->gp_used < 5u) {
                out->gp_used = 1u;
                st->gp_used += 1u;
            }
            return true;
        }
        /* Sizes 3, 5, 6, 7, or > 8: passed indirectly by hidden pointer in 1 GP reg. */
        out->kind = PIR_ABI_INDIRECT;
        if (st->gp_used < 5u) {
            out->gp_used = 1u;
            st->gp_used += 1u;
        }
        return true;
    }

    if (pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_I128) {
        /* SystemZ ELF ABI: __int128 is passed indirectly via hidden pointer in 1 GP reg (or stack). */
        out->kind = PIR_ABI_INDIRECT;
        if (st->gp_used < 5u) {
            out->gp_used = 1u;
            st->gp_used += 1u;
        }
        return true;
    }

    if (pd->type.kind == PIR_TYPE_VECTOR) {
        PirTypeLayout ly = pir_type_layout(mod, target, pd->type);
        if (ly.size > 16u) {
            out->kind = PIR_ABI_INDIRECT;
            if (st->gp_used < 5u) {
                out->gp_used = 1u;
                st->gp_used += 1u;
            }
            return true;
        }
        out->kind      = PIR_ABI_DIRECT;
        out->reg_count = 1u;
        out->regs[0]   = pd->type;
        if (target->caps.max_simd_bits >= 128u) {
            /* SystemZ z13 Vector ABI: non-variadic <=16B vectors pass in %v24,%v26,%v28,%v30,
             * %v25,%v27,%v29,%v31 using an independent VR counter (does not consume GP or FP regs). */
            if (st->vec_used < 8u) {
                out->vec_used = 1u;
                st->vec_used += 1u;
            }
            return true;
        }
        uint32_t vgp = 0u, vfp = 0u;
        pir_abi_vec_param_regs(target, pd->type.u.vec, &vgp, &vfp);
        if (vgp > 0u) {
            uint32_t rem  = (st->gp_used < 5u) ? (5u - st->gp_used) : 0u;
            uint32_t used = (vgp < rem) ? vgp : rem;
            out->gp_used  = used;
            st->gp_used  += used;
        }
        if (vfp > 0u) {
            uint32_t frem  = (st->fp_used < 4u) ? (4u - st->fp_used) : 0u;
            uint32_t fused = (vfp < frem) ? vfp : frem;
            out->fp_used   = fused;
            st->fp_used   += fused;
        }
        return true;
    }

    bool is_fp = (pd->type.kind == PIR_TYPE_SCALAR &&
                  (pd->type.u.scalar == PIR_SCALAR_F32 || pd->type.u.scalar == PIR_SCALAR_F64));
    out->kind      = PIR_ABI_DIRECT;
    out->reg_count = 1u;
    out->regs[0]   = pd->type;
    if (is_fp) {
        if (st->fp_used < 4u) {
            out->fp_used = 1u;
            st->fp_used += 1u;
        }
    } else {
        if (st->gp_used < 5u) {
            out->gp_used = 1u;
            st->gp_used += 1u;
        }
    }
    return true;
}
