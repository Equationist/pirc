/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "analysis/alias.h"

#include <stdlib.h>
#include <string.h>

#include "opt/opt.h"

static uint64_t gcd_u64(uint64_t a, uint64_t b) {
    while (b != 0u) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* Extract constant byte stride factor for a variable ptr_add offset (e.g. mul(idx, 56) or shl(idx, 3)).
 * Non-power-of-two strides are ONLY sound when the ptr_add chain is [inbounds] AND the mul is
 * [unsafe_s]; [unsafe_u] alone permits signed wraparound mod 2^64 (e.g. 1537228672809129301 * 12 = -4). */
static uint64_t extract_var_stride(const PirFunction *fn, PirOperand off_op,
                                   bool inbounds, uint8_t ptr_bytes,
                                   bool *out_no_wrap) {
    *out_no_wrap = false;
    if (off_op.kind != PIR_OPER_VAL || off_op.u.val >= fn->values.len) return 1u;
    PirInstId did = fn->values.data[off_op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return 1u;
    const PirInst *ins = &fn->insts.data[did];
    if (ins->op == PIR_OP_MUL && ins->operand_count == 2u) {
        int64_t c = 0;
        PirOperand var_op;
        bool found = false;
        if (pir_op_const_i64(fn, ins->operands[0], &c) && c > 1 && c <= 65536) {
            var_op = ins->operands[1];
            found  = true;
        } else if (pir_op_const_i64(fn, ins->operands[1], &c) && c > 1 && c <= 65536) {
            var_op = ins->operands[0];
            found  = true;
        }
        if (found) {
            uint64_t u = (uint64_t)c;
            if (inbounds && (ins->flags & PIR_FLAG_UNSAFE_S) != 0u &&
                pir_type_bits(ins->ty, ptr_bytes) <= (uint32_t)ptr_bytes * 8u) {
                return u;
            }
            /* On 64-bit targets, a 32-bit-or-narrower extended index times c <= 65536
             * has magnitude < 2^48 << 2^64, so (a - b) * c cannot wrap mod 2^64. */
            if (ptr_bytes == 8u && ins->ty.kind == PIR_TYPE_SCALAR &&
                ins->ty.u.scalar == PIR_SCALAR_I64 &&
                var_op.kind == PIR_OPER_VAL && var_op.u.val < fn->values.len) {
                PirInstId vid = fn->values.data[var_op.u.val].def_inst;
                if (vid != PIR_INVALID_ID) {
                    const PirInst *vins = &fn->insts.data[vid];
                    if ((vins->op == PIR_OP_SEXT || vins->op == PIR_OP_ZEXT) &&
                        vins->operand_count == 1u) {
                        uint32_t sbits = pir_scalar_int_bits(vins->operands[0].type);
                        if (sbits > 0u && sbits <= 32u) {
                            *out_no_wrap = true;
                            return u;
                        }
                    }
                }
            }
            /* Wrapping mul mod 2^32 / 2^64 only guarantees alignment to the largest pow2 factor of c. */
            return u & (UINT64_C(0) - u);
        }
    } else if (ins->op == PIR_OP_SHL && ins->operand_count == 2u) {
        int64_t sh = 0;
        uint32_t bits = pir_type_bits(ins->ty, ptr_bytes);
        if (bits > 0u && pir_op_const_i64(fn, ins->operands[1], &sh)) {
            if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u) {
                sh = (int64_t)((uint64_t)sh & (uint64_t)(bits - 1u));
            }
            if (sh >= 1 && (uint64_t)sh < (uint64_t)bits && sh <= 16) {
                return (uint64_t)1u << (uint32_t)sh;
            }
        }
    }
    return 1u;
}

/* Soundly bound a dynamic ptr_add byte offset expression [dmin, dmax] without wrapping
 * its own integer width. Only produces bounds when every intermediate step stays within
 * signed range of its integer type (hence exact modulo 2^bits). */
static void alias_dyn_offset_bounds(const PirFunction *fn, PirOperand dyn_op,
                                    uint8_t ptr_bytes,
                                    int64_t *dmin, int64_t *dmax,
                                    bool *has_dmin, bool *has_dmax,
                                    int depth) {
    *dmin     = 0;
    *dmax     = 0;
    *has_dmin = false;
    *has_dmax = false;
    if (depth >= 8) return;

    int64_t kc = 0;
    if (pir_op_const_i64(fn, dyn_op, &kc)) {
        uint32_t cbits = pir_scalar_int_bits(dyn_op.type);
        if (cbits == 0u || cbits > 64u) cbits = (uint32_t)ptr_bytes * 8u;
        kc = pir_sext_bits((uint64_t)kc, cbits);
        *dmin     = kc;
        *dmax     = kc;
        *has_dmin = true;
        *has_dmax = true;
        return;
    }

    if (dyn_op.kind != PIR_OPER_VAL || dyn_op.u.val >= fn->values.len) return;
    PirInstId did = fn->values.data[dyn_op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return;
    const PirInst *ins = &fn->insts.data[did];

    if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u) {
        alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                dmin, dmax, has_dmin, has_dmax, depth + 1);
        return;
    }

    /* Scalar integer / float comparisons always produce an i8 boolean in [0, 1]. */
    if ((ins->op == PIR_OP_CMP_EQ   || ins->op == PIR_OP_CMP_NE   ||
         ins->op == PIR_OP_CMP_LT_S || ins->op == PIR_OP_CMP_LT_U ||
         ins->op == PIR_OP_CMP_LE_S || ins->op == PIR_OP_CMP_LE_U ||
         ins->op == PIR_OP_CMP_GT_S || ins->op == PIR_OP_CMP_GT_U ||
         ins->op == PIR_OP_CMP_GE_S || ins->op == PIR_OP_CMP_GE_U ||
         ins->op == PIR_OP_FCMP_OEQ || ins->op == PIR_OP_FCMP_ONE ||
         ins->op == PIR_OP_FCMP_OLT || ins->op == PIR_OP_FCMP_OLE ||
         ins->op == PIR_OP_FCMP_OGT || ins->op == PIR_OP_FCMP_OGE ||
         ins->op == PIR_OP_FCMP_UEQ || ins->op == PIR_OP_FCMP_UNE ||
         ins->op == PIR_OP_FCMP_ULT || ins->op == PIR_OP_FCMP_ULE ||
         ins->op == PIR_OP_FCMP_UGT || ins->op == PIR_OP_FCMP_UGE) &&
        fn->values.data[dyn_op.u.val].type.kind == PIR_TYPE_SCALAR &&
        fn->values.data[dyn_op.u.val].type.u.scalar == PIR_SCALAR_I8) {
        *dmin     = 0;
        *dmax     = 1;
        *has_dmin = true;
        *has_dmax = true;
        return;
    }

    uint32_t bits = pir_scalar_int_bits(ins->ty);
    if (bits == 0u || bits > 64u) return;
    int64_t smin = pir_smin_bits(bits);
    int64_t smax = pir_smax_bits(bits);

    if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u) {
        int64_t xmin = 0, xmax = 0;
        bool has_xmin = false, has_xmax = false;
        alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
        if (has_xmin && has_xmax && xmin <= xmax && xmin >= smin && xmax <= smax) {
            *dmin     = xmin;
            *dmax     = xmax;
            *has_dmin = true;
            *has_dmax = true;
        }
        return;
    }

    if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits > 0u && sbits < bits && sbits <= 32u) {
            int64_t zmax = (int64_t)((UINT64_C(1) << sbits) - 1u);
            int64_t xmin = 0, xmax = 0;
            bool has_xmin = false, has_xmax = false;
            alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                    &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
            if (has_xmin && has_xmax && xmin >= 0 && xmax <= zmax && xmin <= xmax) {
                *dmin = xmin;
                *dmax = xmax;
            } else {
                *dmin = 0;
                *dmax = zmax;
            }
            *has_dmin = true;
            *has_dmax = true;
        }
        return;
    }

    if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u) {
        uint32_t sbits = pir_scalar_int_bits(ins->operands[0].type);
        if (sbits > 0u && sbits < bits && sbits <= 32u) {
            int64_t lo = pir_smin_bits(sbits);
            int64_t hi = pir_smax_bits(sbits);
            int64_t xmin = 0, xmax = 0;
            bool has_xmin = false, has_xmax = false;
            alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                    &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
            if (has_xmin && xmin > lo) lo = xmin;
            if (has_xmax && xmax < hi) hi = xmax;
            if (lo <= hi) {
                *dmin     = lo;
                *dmax     = hi;
                *has_dmin = true;
                *has_dmax = true;
            }
        }
        return;
    }

    if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
        int64_t raw_m = 0;
        PirOperand var_op;
        bool found_m = false;
        if (pir_op_const_i64(fn, ins->operands[1], &raw_m)) {
            var_op  = ins->operands[0];
            found_m = true;
        } else if (pir_op_const_i64(fn, ins->operands[0], &raw_m)) {
            var_op  = ins->operands[1];
            found_m = true;
        }
        if (found_m) {
            uint64_t mask = (uint64_t)raw_m & pir_mask_bits(bits);
            if (mask <= (uint64_t)smax) {
                int64_t m = (int64_t)mask;
                int64_t xmin = 0, xmax = 0;
                bool has_xmin = false, has_xmax = false;
                alias_dyn_offset_bounds(fn, var_op, ptr_bytes,
                                        &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
                if (has_xmin && has_xmax && xmin >= 0 && xmax >= 0 && xmax < m) {
                    m = xmax;
                }
                *dmin     = 0;
                *dmax     = m;
                *has_dmin = true;
                *has_dmax = true;
            }
        }
        return;
    }

    if (ins->op == PIR_OP_SHR && ins->operand_count == 2u) {
        int64_t sh = 0;
        if (pir_op_const_i64(fn, ins->operands[1], &sh)) {
            if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u) {
                sh = (int64_t)((uint64_t)sh & (uint64_t)(bits - 1u));
            }
            if (sh == 0) {
                alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                        dmin, dmax, has_dmin, has_dmax, depth + 1);
            } else if (sh >= 1 && (uint64_t)sh < (uint64_t)bits) {
                uint64_t umax = pir_mask_bits(bits) >> (uint32_t)sh;
                if (umax <= (uint64_t)smax) {
                    int64_t xmin = 0, xmax = 0;
                    bool has_xmin = false, has_xmax = false;
                    alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                            &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
                    if (has_xmin && has_xmax && xmin >= 0 && xmin <= xmax &&
                        (uint64_t)xmax <= pir_mask_bits(bits)) {
                        *dmin = (int64_t)((uint64_t)xmin >> (uint32_t)sh);
                        *dmax = (int64_t)((uint64_t)xmax >> (uint32_t)sh);
                    } else {
                        *dmin = 0;
                        *dmax = (int64_t)umax;
                    }
                    *has_dmin = true;
                    *has_dmax = true;
                }
            }
        }
        return;
    }

    if ((ins->op == PIR_OP_REM_U || ins->op == PIR_OP_DIV_U) && ins->operand_count == 2u) {
        int64_t raw_c = 0;
        if (pir_op_const_i64(fn, ins->operands[1], &raw_c)) {
            uint64_t uc = (uint64_t)raw_c & pir_mask_bits(bits);
            if (ins->op == PIR_OP_REM_U && uc > 0u && (uc - 1u) <= (uint64_t)smax) {
                *dmin     = 0;
                *dmax     = (int64_t)(uc - 1u);
                *has_dmin = true;
                *has_dmax = true;
            } else if (ins->op == PIR_OP_DIV_U && uc >= 2u) {
                uint64_t umax = pir_mask_bits(bits) / uc;
                if (umax <= (uint64_t)smax) {
                    *dmin     = 0;
                    *dmax     = (int64_t)umax;
                    *has_dmin = true;
                    *has_dmax = true;
                }
            }
        }
        return;
    }

    if (ins->op == PIR_OP_MUL && ins->operand_count == 2u) {
        int64_t raw_c = 0;
        PirOperand var_op;
        bool found_c = false;
        if (pir_op_const_i64(fn, ins->operands[1], &raw_c)) {
            var_op  = ins->operands[0];
            found_c = true;
        } else if (pir_op_const_i64(fn, ins->operands[0], &raw_c)) {
            var_op  = ins->operands[1];
            found_c = true;
        }
        if (found_c) {
            int64_t mul_c = pir_sext_bits((uint64_t)raw_c, bits);
            if (mul_c > 0) {
                int64_t xmin = 0, xmax = 0;
                bool has_xmin = false, has_xmax = false;
                alias_dyn_offset_bounds(fn, var_op, ptr_bytes,
                                        &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
                if (has_xmin && has_xmax && xmin <= xmax &&
                    xmin >= smin / mul_c && xmax <= smax / mul_c) {
                    *dmin     = xmin * mul_c;
                    *dmax     = xmax * mul_c;
                    *has_dmin = true;
                    *has_dmax = true;
                }
            }
        }
        return;
    }

    if (ins->op == PIR_OP_SHL && ins->operand_count == 2u) {
        int64_t sh = 0;
        if (pir_op_const_i64(fn, ins->operands[1], &sh)) {
            if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u) {
                sh = (int64_t)((uint64_t)sh & (uint64_t)(bits - 1u));
            }
            if (sh == 0) {
                alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                        dmin, dmax, has_dmin, has_dmax, depth + 1);
            } else if (sh >= 1 && (uint64_t)sh < (uint64_t)bits && sh < 63) {
                int64_t mul_c = INT64_C(1) << (uint32_t)sh;
                int64_t xmin = 0, xmax = 0;
                bool has_xmin = false, has_xmax = false;
                alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                        &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
                if (has_xmin && has_xmax && xmin <= xmax &&
                    xmin >= smin / mul_c && xmax <= smax / mul_c) {
                    *dmin     = xmin * mul_c;
                    *dmax     = xmax * mul_c;
                    *has_dmin = true;
                    *has_dmax = true;
                }
            }
        }
        return;
    }

    if (ins->op == PIR_OP_ADD && ins->operand_count == 2u) {
        int64_t raw_c = 0;
        PirOperand var_op;
        bool found_c = false;
        if (pir_op_const_i64(fn, ins->operands[1], &raw_c)) {
            var_op  = ins->operands[0];
            found_c = true;
        } else if (pir_op_const_i64(fn, ins->operands[0], &raw_c)) {
            var_op  = ins->operands[1];
            found_c = true;
        }
        if (found_c) {
            int64_t add_c = pir_sext_bits((uint64_t)raw_c, bits);
            int64_t xmin = 0, xmax = 0;
            bool has_xmin = false, has_xmax = false;
            alias_dyn_offset_bounds(fn, var_op, ptr_bytes,
                                    &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
            int64_t nmin = 0, nmax = 0;
            if (has_xmin && has_xmax && xmin <= xmax &&
                pir_safe_add_i64(xmin, add_c, &nmin) &&
                pir_safe_add_i64(xmax, add_c, &nmax) &&
                nmin >= smin && nmax <= smax) {
                *dmin     = nmin;
                *dmax     = nmax;
                *has_dmin = true;
                *has_dmax = true;
            }
        } else if (depth < 6) {
            int64_t amin = 0, amax = 0, bmin = 0, bmax = 0;
            bool hamin = false, hamax = false, hbmin = false, hbmax = false;
            alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                    &amin, &amax, &hamin, &hamax, depth + 1);
            alias_dyn_offset_bounds(fn, ins->operands[1], ptr_bytes,
                                    &bmin, &bmax, &hbmin, &hbmax, depth + 1);
            int64_t nmin = 0, nmax = 0;
            if (hamin && hamax && hbmin && hbmax &&
                amin <= amax && bmin <= bmax &&
                pir_safe_add_i64(amin, bmin, &nmin) &&
                pir_safe_add_i64(amax, bmax, &nmax) &&
                nmin >= smin && nmax <= smax) {
                *dmin     = nmin;
                *dmax     = nmax;
                *has_dmin = true;
                *has_dmax = true;
            }
        }
        return;
    }

    if (ins->op == PIR_OP_SUB && ins->operand_count == 2u) {
        int64_t raw_c = 0;
        if (pir_op_const_i64(fn, ins->operands[1], &raw_c)) {
            int64_t sub_c = pir_sext_bits((uint64_t)raw_c, bits);
            if (sub_c != INT64_MIN) {
                int64_t xmin = 0, xmax = 0;
                bool has_xmin = false, has_xmax = false;
                alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                        &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
                int64_t nmin = 0, nmax = 0;
                if (has_xmin && has_xmax && xmin <= xmax &&
                    pir_safe_add_i64(xmin, -sub_c, &nmin) &&
                    pir_safe_add_i64(xmax, -sub_c, &nmax) &&
                    nmin >= smin && nmax <= smax) {
                    *dmin     = nmin;
                    *dmax     = nmax;
                    *has_dmin = true;
                    *has_dmax = true;
                }
            }
        } else if (pir_op_const_i64(fn, ins->operands[0], &raw_c)) {
            int64_t lhs_c = pir_sext_bits((uint64_t)raw_c, bits);
            int64_t xmin = 0, xmax = 0;
            bool has_xmin = false, has_xmax = false;
            alias_dyn_offset_bounds(fn, ins->operands[1], ptr_bytes,
                                    &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
            int64_t nmin = 0, nmax = 0;
            if (has_xmin && has_xmax && xmin <= xmax &&
                xmin != INT64_MIN && xmax != INT64_MIN &&
                pir_safe_add_i64(lhs_c, -xmax, &nmin) &&
                pir_safe_add_i64(lhs_c, -xmin, &nmax) &&
                nmin >= smin && nmax <= smax) {
                *dmin     = nmin;
                *dmax     = nmax;
                *has_dmin = true;
                *has_dmax = true;
            }
        }
        return;
    }

    if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u && depth < 6) {
        int64_t amin = 0, amax = 0, bmin = 0, bmax = 0;
        bool hamin = false, hamax = false, hbmin = false, hbmax = false;
        alias_dyn_offset_bounds(fn, ins->operands[1], ptr_bytes,
                                &amin, &amax, &hamin, &hamax, depth + 1);
        alias_dyn_offset_bounds(fn, ins->operands[2], ptr_bytes,
                                &bmin, &bmax, &hbmin, &hbmax, depth + 1);
        if (hamin && hamax && hbmin && hbmax && amin <= amax && bmin <= bmax) {
            int64_t nmin = (amin < bmin) ? amin : bmin;
            int64_t nmax = (amax > bmax) ? amax : bmax;
            if (nmin >= smin && nmax <= smax) {
                *dmin     = nmin;
                *dmax     = nmax;
                *has_dmin = true;
                *has_dmax = true;
            }
        }
        return;
    }

    if (ins->op == PIR_OP_OR && ins->operand_count == 2u && depth < 6) {
        int64_t amin = 0, amax = 0, bmin = 0, bmax = 0;
        bool hamin = false, hamax = false, hbmin = false, hbmax = false;
        alias_dyn_offset_bounds(fn, ins->operands[0], ptr_bytes,
                                &amin, &amax, &hamin, &hamax, depth + 1);
        alias_dyn_offset_bounds(fn, ins->operands[1], ptr_bytes,
                                &bmin, &bmax, &hbmin, &hbmax, depth + 1);
        int64_t nmax = 0;
        if (hamin && hamax && hbmin && hbmax &&
            amin >= 0 && amin <= amax && bmin >= 0 && bmin <= bmax &&
            pir_safe_add_i64(amax, bmax, &nmax) && nmax <= smax) {
            *dmin     = (amin > bmin) ? amin : bmin;
            *dmax     = nmax;
            *has_dmin = true;
            *has_dmax = true;
        }
        return;
    }

    if (ins->op == PIR_OP_XOR && ins->operand_count == 2u) {
        int64_t raw_c = 0;
        PirOperand var_op;
        bool found_c = false;
        if (pir_op_const_i64(fn, ins->operands[1], &raw_c)) {
            var_op  = ins->operands[0];
            found_c = true;
        } else if (pir_op_const_i64(fn, ins->operands[0], &raw_c)) {
            var_op  = ins->operands[1];
            found_c = true;
        }
        if (found_c) {
            uint64_t uc = (uint64_t)raw_c & pir_mask_bits(bits);
            if (uc <= (uint64_t)smax) {
                int64_t cval = (int64_t)uc;
                int64_t xmin = 0, xmax = 0;
                bool has_xmin = false, has_xmax = false;
                alias_dyn_offset_bounds(fn, var_op, ptr_bytes,
                                        &xmin, &xmax, &has_xmin, &has_xmax, depth + 1);
                if (has_xmin && has_xmax && xmin >= 0 && xmin <= xmax) {
                    if (xmax <= 1 && cval == 1) {
                        *dmin     = 0;
                        *dmax     = 1;
                        *has_dmin = true;
                        *has_dmax = true;
                    } else {
                        int64_t nmax = 0;
                        if (pir_safe_add_i64(xmax, cval, &nmax) && nmax <= smax) {
                            *dmin     = 0;
                            *dmax     = nmax;
                            *has_dmin = true;
                            *has_dmax = true;
                        }
                    }
                }
            }
        }
        return;
    }
}

static bool alias_is_heap_alloc_call(const PirFunction *fn, const PirInst *ins, PirValueId res_v) {
    if (!fn || !ins || ins->op != PIR_OP_CALL || ins->sig_id != PIR_INVALID_ID) {
        return false;
    }
    if (ins->results[0] != res_v || ins->results[1] != PIR_INVALID_ID) {
        return false;
    }
    if (res_v >= fn->values.len ||
        fn->values.data[res_v].type.kind != PIR_TYPE_SCALAR ||
        fn->values.data[res_v].type.u.scalar != PIR_SCALAR_PTR) {
        return false;
    }
    if (ins->operand_count < 2u || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0 ||
        !ins->operands[0].u.sym.name) {
        return false;
    }
    const char *nm = ins->operands[0].u.sym.name;
    if (strcmp(nm, "malloc") == 0 || strcmp(nm, "strdup") == 0) {
        return ins->operand_count == 2u;
    }
    if (strcmp(nm, "calloc") == 0 || strcmp(nm, "aligned_alloc") == 0 ||
        strcmp(nm, "strndup") == 0) {
        return ins->operand_count == 3u;
    }
    return false;
}

/* Private tag array encoding which noalias parameter indices (0..31) a loaded
 * PIR_PTR_UNKNOWN pointer is provably disjoint from (stored in PirPtrInfo.global_name):
 *   [0..31]  : disjoint from every noalias param EXCEPT index k
 *   [32..63] : disjoint ONLY from noalias param index (k - 32)
 *   [64]     : disjoint from ALL noalias params */
static const char alias_noalias_disjoint_tag[65];

static bool alias_is_noalias_tag(const char *s) {
    if (!s) return false;
    uintptr_t p  = (uintptr_t)s;
    uintptr_t lo = (uintptr_t)&alias_noalias_disjoint_tag[0];
    uintptr_t hi = (uintptr_t)&alias_noalias_disjoint_tag[64];
    return p >= lo && p <= hi;
}

static bool alias_noalias_tag_disjoint_from(const char *tag, uint32_t param_idx) {
    if (!alias_is_noalias_tag(tag)) return false;
    uintptr_t idx = (uintptr_t)tag - (uintptr_t)&alias_noalias_disjoint_tag[0];
    if (idx == 64u) return true;
    if (idx < 32u) return param_idx != (uint32_t)idx;
    if (idx < 64u) return param_idx == (uint32_t)(idx - 32u);
    return false;
}

static PirPtrInfo pir_alias_decompose_ex(const PirFunction *fn, PirOperand op,
                                         uint8_t ptr_bytes, bool trace_phi,
                                         bool allow_load_tag);

/* Return true if noalias parameter `param_idx` of `fn` is provably never captured
 * (never stored to memory, converted to int, selected, or passed to a call) and
 * never dereferenced to load a pointer (which could point back into `*param_idx`).
 * When `guard_word_copy` is true, also rejects pointer-sized raw loads from the param
 * that are directly stored to memory (prevents type-punned struct copies into allocas). */
static bool alias_noalias_param_is_uncaptured(const PirFunction *fn, uint32_t param_idx,
                                              uint8_t ptr_bytes, bool guard_word_copy) {
    if (!fn || param_idx >= fn->param_count || fn->values.len == 0u) return false;
    PirValueId pv = fn->params[param_idx].val_id;
    if (pv == PIR_INVALID_ID || pv >= fn->values.len) return false;

    uint32_t nvals = fn->values.len;
    uint8_t stack_taint[256];
    uint8_t *taint = (nvals <= 256u) ? stack_taint : (uint8_t *)calloc(nvals, sizeof(uint8_t));
    if (!taint) abort();
    if (nvals <= 256u) memset(stack_taint, 0, nvals);
    taint[pv] = 1u;

    bool chg = true;
    for (uint32_t it = 0u; it < 12u && chg; ++it) {
        chg = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    taint[ins->results[0]] != 1u) {
                    if (((ins->op == PIR_OP_COPY || ins->op == PIR_OP_PTR_ADD) &&
                         ins->operand_count >= 1u) ||
                        pir_inst_is_ptr_bitcast(ins)) {
                        if (ins->operands[0].kind == PIR_OPER_VAL &&
                            ins->operands[0].u.val < nvals &&
                            taint[ins->operands[0].u.val] == 1u) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    if (bt->target >= fn->blocks.len) continue;
                    const PirBlock *tb = &fn->blocks.data[bt->target];
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL &&
                            bt->args[ai].u.val < nvals &&
                            taint[bt->args[ai].u.val] == 1u) {
                            if (ai < tb->params.len && tb->params.data[ai] < nvals &&
                                taint[tb->params.data[ai]] != 1u) {
                                taint[tb->params.data[ai]] = 1u;
                                chg = true;
                            }
                        }
                    }
                }
            }
        }
    }
    if (chg) {
        if (taint != stack_taint) free(taint);
        return false;
    }

    if (guard_word_copy) {
        uint32_t ptr_bits = (uint32_t)ptr_bytes * 8u;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    taint[ins->results[0]] == 0u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals &&
                    taint[ins->operands[0].u.val] == 1u &&
                    pir_type_bits(ins->ty, ptr_bytes) == ptr_bits) {
                    taint[ins->results[0]] = 2u;
                }
            }
        }
    }

    bool ok = true;
    for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals &&
                    taint[ins->operands[1].u.val] == 1u) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals &&
                    (taint[ins->operands[0].u.val] == 1u ||
                     (guard_word_copy && taint[ins->operands[0].u.val] == 2u))) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals &&
                    taint[ins->operands[0].u.val] == 1u) {
                    if (ins->ty.kind == PIR_TYPE_SCALAR &&
                        ins->ty.u.scalar == PIR_SCALAR_PTR) {
                        ok = false;
                    }
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                ins->operand_count == 2u) {
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < nvals &&
                    taint[ins->operands[k].u.val] == 1u) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (taint != stack_taint) free(taint);
    return ok;
}

static const char *alias_loaded_ptr_noalias_tag(const PirFunction *fn,
                                                const PirInst *load_ins,
                                                uint8_t ptr_bytes) {
    if (!fn || !load_ins || load_ins->op != PIR_OP_LOAD || load_ins->operand_count < 1u ||
        fn->insts.len > 2048u || fn->values.len == 0u) {
        return NULL;
    }
    uint32_t all_na_mask = 0u;
    for (uint32_t pi = 0u; pi < fn->param_count && pi < 32u; ++pi) {
        if ((fn->params[pi].attrs & PIR_PATTR_NOALIAS) != 0u &&
            fn->params[pi].val_id != PIR_INVALID_ID &&
            fn->params[pi].val_id < fn->values.len) {
            all_na_mask |= (UINT32_C(1) << pi);
        }
    }
    if (all_na_mask == 0u) return NULL;

    PirPtrInfo la = pir_alias_decompose_ex(fn, load_ins->operands[0], ptr_bytes, false, false);
    uint32_t cand_mask = all_na_mask;
    if (la.kind == PIR_PTR_PARAM_NOALIAS && la.obj_id < 32u) {
        cand_mask &= ~(UINT32_C(1) << la.obj_id);
    }
    if (cand_mask == 0u) return NULL;

    bool guard_word_copy = (la.kind == PIR_PTR_ALLOCA || la.kind == PIR_PTR_UNKNOWN);
    uint32_t safe_mask = 0u;
    for (uint32_t pi = 0u; pi < 32u; ++pi) {
        if ((cand_mask & (UINT32_C(1) << pi)) == 0u) continue;
        if (alias_noalias_param_is_uncaptured(fn, pi, ptr_bytes, guard_word_copy)) {
            safe_mask |= (UINT32_C(1) << pi);
        }
    }
    if (safe_mask == 0u) return NULL;
    if (safe_mask == all_na_mask) {
        return &alias_noalias_disjoint_tag[64];
    }
    uint32_t excl = all_na_mask & ~safe_mask;
    if (excl != 0u && (excl & (excl - 1u)) == 0u) {
        for (uint32_t pi = 0u; pi < 32u; ++pi) {
            if ((excl & (UINT32_C(1) << pi)) != 0u) {
                return &alias_noalias_disjoint_tag[pi];
            }
        }
    }
    for (uint32_t pi = 0u; pi < 32u; ++pi) {
        if ((safe_mask & (UINT32_C(1) << pi)) != 0u) {
            return &alias_noalias_disjoint_tag[32u + pi];
        }
    }
    return NULL;
}

static bool alias_is_verified_heap_alloc(const PirModule *mod, const PirPtrInfo *p) {
    if (!mod || !p || p->kind != PIR_PTR_UNKNOWN || !p->global_name ||
        p->obj_id == PIR_INVALID_ID || alias_is_noalias_tag(p->global_name)) {
        return false;
    }
    PirOperand sym;
    memset(&sym, 0, sizeof(sym));
    sym.kind          = PIR_OPER_SYM;
    sym.u.sym.name    = p->global_name;
    sym.u.sym.is_func = true;
    sym.u.sym.id      = PIR_INVALID_ID;
    uint32_t fi = pir_mod_find_func(mod, &sym);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) {
        return false;
    }
    const PirFunction *callee = &mod->funcs.data[fi];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || !callee->name ||
        strcmp(callee->name, p->global_name) != 0 ||
        callee->cabi_ret.kind != PIR_CABI_RET_NONE ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    if (pir_fn_ret_count(callee) != 1u ||
        callee->ret_type.kind != PIR_TYPE_SCALAR ||
        callee->ret_type.u.scalar != PIR_SCALAR_PTR) {
        return false;
    }
    const char *nm = callee->name;
    if (strcmp(nm, "malloc") == 0) {
        return callee->param_count == 1u &&
               callee->params[0].abi_kind == PIR_PARAM_NORMAL &&
               pir_scalar_int_bits(callee->params[0].type) > 0u;
    }
    if (strcmp(nm, "calloc") == 0 || strcmp(nm, "aligned_alloc") == 0) {
        return callee->param_count == 2u &&
               callee->params[0].abi_kind == PIR_PARAM_NORMAL &&
               callee->params[1].abi_kind == PIR_PARAM_NORMAL &&
               pir_scalar_int_bits(callee->params[0].type) > 0u &&
               pir_scalar_int_bits(callee->params[1].type) > 0u;
    }
    if (strcmp(nm, "strdup") == 0) {
        return callee->param_count == 1u &&
               callee->params[0].abi_kind == PIR_PARAM_NORMAL &&
               callee->params[0].type.kind == PIR_TYPE_SCALAR &&
               callee->params[0].type.u.scalar == PIR_SCALAR_PTR;
    }
    if (strcmp(nm, "strndup") == 0) {
        return callee->param_count == 2u &&
               callee->params[0].abi_kind == PIR_PARAM_NORMAL &&
               callee->params[1].abi_kind == PIR_PARAM_NORMAL &&
               callee->params[0].type.kind == PIR_TYPE_SCALAR &&
               callee->params[0].type.u.scalar == PIR_SCALAR_PTR &&
               pir_scalar_int_bits(callee->params[1].type) > 0u;
    }
    return false;
}

typedef enum {
    ALIAS_PHI_NONE = 0, /* Only self-cycles seen so far */
    ALIAS_PHI_OK,       /* Unique root base object found */
    ALIAS_PHI_FAIL      /* Unknown, conflicting, or depth exceeded */
} AliasPhiStatus;

typedef struct {
    PirPtrBaseKind kind;
    uint32_t       obj_id;
    const char    *global_name;
} AliasPhiRoot;

static bool alias_phi_same_root(const AliasPhiRoot *a, const AliasPhiRoot *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_PTR_GLOBAL) {
        return a->global_name != NULL && b->global_name != NULL &&
               strcmp(a->global_name, b->global_name) == 0;
    }
    if (a->kind == PIR_PTR_UNKNOWN) {
        if (a->obj_id == PIR_INVALID_ID || a->obj_id != b->obj_id ||
            a->global_name == NULL || b->global_name == NULL) {
            return false;
        }
        if (alias_is_noalias_tag(a->global_name) || alias_is_noalias_tag(b->global_name)) {
            return a->global_name == b->global_name;
        }
        return strcmp(a->global_name, b->global_name) == 0;
    }
    return a->obj_id == b->obj_id;
}

/* Trace the underlying root object of a loop-carried pointer PHI (max depth 8).
 * Every non-self incoming edge must trace to the exact same strong root object
 * (ALLOCA, GLOBAL, PARAM_NOALIAS, heap allocator call, or noalias-tagged pointer load),
 * while backedges may derive via ptr_add / copy / ptr_bitcast / select from an active PHI in `vis`. */
static AliasPhiStatus alias_trace_phi_root(const PirFunction *fn, PirOperand op,
                                           uint8_t ptr_bytes, bool allow_load_tag,
                                           PirValueId *vis, uint32_t vis_len,
                                           AliasPhiRoot *out_root) {
    for (uint32_t depth = 0u; depth < 32u; ++depth) {
        if (op.kind == PIR_OPER_SYM) {
            if (!op.u.sym.name) return ALIAS_PHI_FAIL;
            out_root->kind        = PIR_PTR_GLOBAL;
            out_root->obj_id      = (!op.u.sym.is_func && op.u.sym.id != PIR_INVALID_ID)
                                    ? op.u.sym.id : PIR_INVALID_ID;
            out_root->global_name = op.u.sym.name;
            return ALIAS_PHI_OK;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) {
            return ALIAS_PHI_FAIL;
        }
        PirValueId v = op.u.val;
        for (uint32_t k = 0u; k < vis_len; ++k) {
            if (vis[k] == v) return ALIAS_PHI_NONE;
        }
        const PirValueDef *vd = &fn->values.data[v];
        if (vd->def_block == PIR_INVALID_ID) {
            uint32_t pi = vd->param_index;
            if (pi < fn->param_count && (fn->params[pi].attrs & PIR_PATTR_NOALIAS) != 0u) {
                out_root->kind        = PIR_PTR_PARAM_NOALIAS;
                out_root->obj_id      = pi;
                out_root->global_name = NULL;
                return ALIAS_PHI_OK;
            }
            return ALIAS_PHI_FAIL;
        }
        if (vd->def_inst == PIR_INVALID_ID) {
            if (vis_len >= 8u) return ALIAS_PHI_FAIL;
            if (vd->type.kind != PIR_TYPE_SCALAR || vd->type.u.scalar != PIR_SCALAR_PTR) {
                return ALIAS_PHI_FAIL;
            }
            PirBlockId target_blk = vd->def_block;
            uint32_t pidx = vd->param_index;
            vis[vis_len] = v;

            bool has_root = false;
            uint32_t edge_cnt = 0u;
            AliasPhiRoot found;
            memset(&found, 0, sizeof(found));

            for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                const PirBlock *blk = &fn->blocks.data[b];
                if (blk->insts.len == 0u) continue;
                const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(term);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                    if (bt->target != target_blk) continue;
                    edge_cnt++;
                    if (pidx >= bt->arg_count) return ALIAS_PHI_FAIL;
                    AliasPhiRoot er;
                    memset(&er, 0, sizeof(er));
                    AliasPhiStatus st = alias_trace_phi_root(fn, bt->args[pidx],
                                                             ptr_bytes, allow_load_tag,
                                                             vis, vis_len + 1u, &er);
                    if (st == ALIAS_PHI_FAIL) return ALIAS_PHI_FAIL;
                    if (st == ALIAS_PHI_OK) {
                        if (!has_root) {
                            found = er;
                            has_root = true;
                        } else if (!alias_phi_same_root(&found, &er)) {
                            return ALIAS_PHI_FAIL;
                        }
                    }
                }
            }
            if (edge_cnt == 0u || !has_root) return ALIAS_PHI_FAIL;
            *out_root = found;
            return ALIAS_PHI_OK;
        }
        if (vd->def_inst >= fn->insts.len) {
            return ALIAS_PHI_FAIL;
        }
        const PirInst *ins = &fn->insts.data[vd->def_inst];
        if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN) {
            out_root->kind        = PIR_PTR_ALLOCA;
            out_root->obj_id      = vd->def_inst;
            out_root->global_name = NULL;
            return ALIAS_PHI_OK;
        }
        if (alias_is_heap_alloc_call(fn, ins, v)) {
            out_root->kind        = PIR_PTR_UNKNOWN;
            out_root->obj_id      = v;
            out_root->global_name = ins->operands[0].u.sym.name;
            return ALIAS_PHI_OK;
        }
        if (allow_load_tag && ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
            vd->type.kind == PIR_TYPE_SCALAR && vd->type.u.scalar == PIR_SCALAR_PTR) {
            const char *tag = alias_loaded_ptr_noalias_tag(fn, ins, ptr_bytes);
            if (tag) {
                out_root->kind        = PIR_PTR_UNKNOWN;
                out_root->obj_id      = v;
                out_root->global_name = tag;
                return ALIAS_PHI_OK;
            }
            return ALIAS_PHI_FAIL;
        }
        if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u && vis_len < 8u) {
            vis[vis_len] = v;
            AliasPhiRoot r1, r2;
            memset(&r1, 0, sizeof(r1));
            memset(&r2, 0, sizeof(r2));
            AliasPhiStatus s1 = alias_trace_phi_root(fn, ins->operands[1],
                                                     ptr_bytes, allow_load_tag,
                                                     vis, vis_len + 1u, &r1);
            if (s1 == ALIAS_PHI_FAIL) return ALIAS_PHI_FAIL;
            AliasPhiStatus s2 = alias_trace_phi_root(fn, ins->operands[2],
                                                     ptr_bytes, allow_load_tag,
                                                     vis, vis_len + 1u, &r2);
            if (s2 == ALIAS_PHI_FAIL) return ALIAS_PHI_FAIL;
            if (s1 == ALIAS_PHI_OK && s2 == ALIAS_PHI_OK) {
                if (!alias_phi_same_root(&r1, &r2)) return ALIAS_PHI_FAIL;
                *out_root = r1;
                return ALIAS_PHI_OK;
            }
            if (s1 == ALIAS_PHI_OK) { *out_root = r1; return ALIAS_PHI_OK; }
            if (s2 == ALIAS_PHI_OK) { *out_root = r2; return ALIAS_PHI_OK; }
            return ALIAS_PHI_NONE;
        }
        if (((ins->op == PIR_OP_ADDR || ins->op == PIR_OP_CONST || ins->op == PIR_OP_COPY) &&
             ins->operand_count >= 1u) ||
            pir_inst_is_ptr_bitcast(ins)) {
            op = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count >= 2u) {
            op = ins->operands[0];
            continue;
        }
        return ALIAS_PHI_FAIL;
    }
    return ALIAS_PHI_FAIL;
}

static PirPtrInfo pir_alias_decompose_ex(const PirFunction *fn, PirOperand op,
                                         uint8_t ptr_bytes, bool trace_phi,
                                         bool allow_load_tag) {
    PirPtrInfo info;
    memset(&info, 0, sizeof(info));
    info.kind           = PIR_PTR_UNKNOWN;
    info.obj_id         = PIR_INVALID_ID;
    info.has_offset     = true;
    info.has_min_offset = true;
    info.has_max_offset = true;
    info.offset         = 0;
    info.min_offset     = 0;
    info.max_offset     = 0;
    info.stride         = 0u;
    info.all_inbounds   = true;
    info.stride_no_wrap = (ptr_bytes == 8u);
    bool all_inbounds = true;

    for (uint32_t depth = 0u; depth < 32u; ++depth) {
        if (op.kind == PIR_OPER_SYM) {
            if (!op.u.sym.name) {
                info.kind = PIR_PTR_UNKNOWN;
                return info;
            }
            info.kind         = PIR_PTR_GLOBAL;
            info.obj_id       = (!op.u.sym.is_func && op.u.sym.id != PIR_INVALID_ID)
                                ? op.u.sym.id : PIR_INVALID_ID;
            info.global_name  = op.u.sym.name;
            info.all_inbounds = all_inbounds;
            int64_t so = pir_trunc_ptr_offset(op.u.sym.offset, (uint32_t)ptr_bytes);
            if ((so > 0 && info.offset > INT64_MAX - so) ||
                (so < 0 && info.offset < INT64_MIN - so)) {
                info.has_offset     = false;
                info.stride         = 1u;
                info.stride_no_wrap = false;
            } else {
                info.offset += so;
                if (info.offset < -(INT64_C(1) << 30) || info.offset > (INT64_C(1) << 30)) {
                    info.stride_no_wrap = false;
                }
            }
            if (info.has_min_offset && !pir_safe_add_i64(info.min_offset, so, &info.min_offset)) {
                info.has_min_offset = false;
            }
            if (info.has_max_offset && !pir_safe_add_i64(info.max_offset, so, &info.max_offset)) {
                info.has_max_offset = false;
            }
            if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
                info.offset = pir_trunc_ptr_offset(info.offset, (uint32_t)ptr_bytes);
            }
            return info;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) {
            info.kind = PIR_PTR_UNKNOWN;
            return info;
        }
        const PirValueDef *vd = &fn->values.data[op.u.val];
        if (vd->def_block == PIR_INVALID_ID) {
            /* Function parameter */
            uint32_t pi = vd->param_index;
            info.obj_id       = pi;
            info.all_inbounds = all_inbounds;
            info.kind         = (pi < fn->param_count && (fn->params[pi].attrs & PIR_PATTR_NOALIAS))
                                ? PIR_PTR_PARAM_NOALIAS : PIR_PTR_PARAM;
            if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
                info.offset = pir_trunc_ptr_offset(info.offset, (uint32_t)ptr_bytes);
            }
            return info;
        }
        if (vd->def_inst == PIR_INVALID_ID || vd->def_inst >= fn->insts.len) {
            if (trace_phi && vd->def_inst == PIR_INVALID_ID) {
                PirValueId vis[8];
                AliasPhiRoot root;
                memset(&root, 0, sizeof(root));
                if (alias_trace_phi_root(fn, op, ptr_bytes, allow_load_tag,
                                         vis, 0u, &root) == ALIAS_PHI_OK) {
                    info.kind           = root.kind;
                    info.obj_id         = root.obj_id;
                    info.global_name    = root.global_name;
                    info.has_offset     = false;
                    info.offset         = 0;
                    info.has_min_offset = false;
                    info.has_max_offset = false;
                    info.min_offset     = INT64_MIN;
                    info.max_offset     = INT64_MAX;
                    info.stride         = 1u;
                    info.all_inbounds   = false;
                    info.stride_no_wrap = false;
                    return info;
                }
            }
            info.kind         = PIR_PTR_UNKNOWN;
            info.obj_id       = op.u.val;
            info.all_inbounds = all_inbounds;
            if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
                info.offset = pir_trunc_ptr_offset(info.offset, (uint32_t)ptr_bytes);
            }
            return info;
        }
        const PirInst *ins = &fn->insts.data[vd->def_inst];
        if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN) {
            info.kind         = PIR_PTR_ALLOCA;
            info.obj_id       = vd->def_inst;
            info.all_inbounds = all_inbounds;
            if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
                info.offset = pir_trunc_ptr_offset(info.offset, (uint32_t)ptr_bytes);
            }
            return info;
        }
        if (alias_is_heap_alloc_call(fn, ins, op.u.val)) {
            info.kind         = PIR_PTR_UNKNOWN;
            info.obj_id       = op.u.val;
            info.global_name  = ins->operands[0].u.sym.name;
            info.all_inbounds = all_inbounds;
            if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
                info.offset = pir_trunc_ptr_offset(info.offset, (uint32_t)ptr_bytes);
            }
            return info;
        }
        if ((ins->op == PIR_OP_ADDR || ins->op == PIR_OP_CONST || ins->op == PIR_OP_COPY) &&
            ins->operand_count >= 1u) {
            op = ins->operands[0];
            continue;
        }
        if (pir_inst_is_ptr_bitcast(ins)) {
            op = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count >= 2u) {
            if ((ins->flags & PIR_FLAG_INBOUNDS) == 0u) {
                all_inbounds = false;
                if (!info.has_offset && info.stride > 1u && !info.stride_no_wrap) {
                    info.stride &= (UINT64_C(0) - info.stride);
                }
            }
            int64_t d = 0;
            if (pir_op_const_i64(fn, ins->operands[1], &d)) {
                if (ptr_bytes < 8u) {
                    d = pir_trunc_ptr_offset(d, (uint32_t)ptr_bytes);
                }
                if (ptr_bytes < 8u && !all_inbounds) {
                    info.offset = pir_trunc_ptr_offset(
                        (int64_t)((uint64_t)info.offset + (uint64_t)d), (uint32_t)ptr_bytes);
                } else if ((d > 0 && info.offset > INT64_MAX - d) ||
                           (d < 0 && info.offset < INT64_MIN - d)) {
                    info.has_offset     = false;
                    info.stride         = 1u;
                    info.stride_no_wrap = false;
                } else {
                    info.offset += d;
                    if (info.offset < -(INT64_C(1) << 30) || info.offset > (INT64_C(1) << 30)) {
                        info.stride_no_wrap = false;
                    }
                }
                if (info.has_min_offset && !pir_safe_add_i64(info.min_offset, d, &info.min_offset)) {
                    info.has_min_offset = false;
                }
                if (info.has_max_offset && !pir_safe_add_i64(info.max_offset, d, &info.max_offset)) {
                    info.has_max_offset = false;
                }
            } else {
                bool step_nw = false;
                uint64_t st = extract_var_stride(fn, ins->operands[1], all_inbounds, ptr_bytes, &step_nw);
                if (!step_nw) info.stride_no_wrap = false;
                info.stride = info.has_offset ? st : gcd_u64(info.stride, st);
                info.has_offset = false;

                int64_t dmin = 0, dmax = 0;
                bool has_dmin = false, has_dmax = false;
                alias_dyn_offset_bounds(fn, ins->operands[1], ptr_bytes,
                                        &dmin, &dmax, &has_dmin, &has_dmax, 0);
                if (info.has_min_offset && has_dmin &&
                    pir_safe_add_i64(info.min_offset, dmin, &info.min_offset)) {
                    /* preserved */
                } else {
                    info.has_min_offset = false;
                }
                if (info.has_max_offset && has_dmax &&
                    pir_safe_add_i64(info.max_offset, dmax, &info.max_offset)) {
                    /* preserved */
                } else {
                    info.has_max_offset = false;
                }
            }
            op = ins->operands[0];
            continue;
        }
        if (trace_phi && ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
            PirValueId vis[8];
            AliasPhiRoot root;
            memset(&root, 0, sizeof(root));
            if (alias_trace_phi_root(fn, op, ptr_bytes, allow_load_tag,
                                     vis, 0u, &root) == ALIAS_PHI_OK) {
                info.kind           = root.kind;
                info.obj_id         = root.obj_id;
                info.global_name    = root.global_name;
                info.has_offset     = false;
                info.offset         = 0;
                info.has_min_offset = false;
                info.has_max_offset = false;
                info.min_offset     = INT64_MIN;
                info.max_offset     = INT64_MAX;
                info.stride         = 1u;
                info.all_inbounds   = false;
                info.stride_no_wrap = false;
                return info;
            }
        }
        info.kind         = PIR_PTR_UNKNOWN;
        info.obj_id       = op.u.val;
        if (allow_load_tag && ins->op == PIR_OP_LOAD &&
            vd->type.kind == PIR_TYPE_SCALAR && vd->type.u.scalar == PIR_SCALAR_PTR) {
            info.global_name = alias_loaded_ptr_noalias_tag(fn, ins, ptr_bytes);
        }
        info.all_inbounds = all_inbounds;
        if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
            info.offset = pir_trunc_ptr_offset(info.offset, (uint32_t)ptr_bytes);
        }
        return info;
    }
    info.kind         = PIR_PTR_UNKNOWN;
    info.obj_id       = (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len)
                        ? op.u.val : PIR_INVALID_ID;
    info.all_inbounds = all_inbounds;
    if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
        info.offset = pir_trunc_ptr_offset(info.offset, (uint32_t)ptr_bytes);
    }
    return info;
}

PirPtrInfo pir_alias_decompose(const PirFunction *fn, PirOperand op, uint8_t ptr_bytes) {
    return pir_alias_decompose_ex(fn, op, ptr_bytes, true, true);
}

static bool alias_is_rodata_global(const PirModule *mod, const PirPtrInfo *p) {
    if (!mod || !p || p->kind != PIR_PTR_GLOBAL || !p->global_name) {
        return false;
    }
    uint32_t gid = pir_mod_find_global_by_name(mod, p->global_name, p->obj_id, NULL);
    if (gid == PIR_INVALID_ID || gid >= mod->globals.len) {
        return false;
    }
    const PirGlobal *g = &mod->globals.data[gid];
    return g->seg == PIR_GSEG_RODATA &&
           g->linkage != PIR_LINK_EXTERN &&
           g->linkage != PIR_LINK_WEAK &&
           !g->is_weak_extern;
}

PirBaseRelation pir_alias_compare_bases(const PirModule *mod,
                                        const PirPtrInfo *a,
                                        const PirPtrInfo *b) {
    if (!a || !b) {
        return PIR_BASE_UNKNOWN;
    }
    bool ha = alias_is_verified_heap_alloc(mod, a);
    bool hb = alias_is_verified_heap_alloc(mod, b);
    if (ha && hb) {
        return (a->obj_id == b->obj_id) ? PIR_BASE_SAME : PIR_BASE_DISJOINT;
    }
    if (ha || hb) {
        const PirPtrInfo *other = ha ? b : a;
        if (other->kind == PIR_PTR_ALLOCA ||
            other->kind == PIR_PTR_GLOBAL ||
            other->kind == PIR_PTR_PARAM_NOALIAS) {
            return PIR_BASE_DISJOINT;
        }
        return PIR_BASE_UNKNOWN;
    }
    /* Immutable defined .rodata globals can never be validly written through any
     * non-global pointer (param, unknown, alloca, heap); same-global .rodata pairs
     * stay PIR_BASE_SAME below so redundant read elimination still sees MUST alias. */
    bool ro_a = alias_is_rodata_global(mod, a);
    bool ro_b = alias_is_rodata_global(mod, b);
    if ((ro_a && b->kind != PIR_PTR_GLOBAL) ||
        (ro_b && a->kind != PIR_PTR_GLOBAL)) {
        return PIR_BASE_DISJOINT;
    }
    if (a->kind == PIR_PTR_UNKNOWN || b->kind == PIR_PTR_UNKNOWN) {
        if (a->kind == PIR_PTR_UNKNOWN && b->kind == PIR_PTR_UNKNOWN &&
            a->obj_id != PIR_INVALID_ID && a->obj_id == b->obj_id) {
            return PIR_BASE_SAME;
        }
        if (a->kind == PIR_PTR_UNKNOWN && b->kind == PIR_PTR_PARAM_NOALIAS &&
            alias_noalias_tag_disjoint_from(a->global_name, b->obj_id)) {
            return PIR_BASE_DISJOINT;
        }
        if (b->kind == PIR_PTR_UNKNOWN && a->kind == PIR_PTR_PARAM_NOALIAS &&
            alias_noalias_tag_disjoint_from(b->global_name, a->obj_id)) {
            return PIR_BASE_DISJOINT;
        }
        return PIR_BASE_UNKNOWN;
    }

    if (a->kind == b->kind) {
        if (a->kind == PIR_PTR_GLOBAL) {
            if (a->global_name && b->global_name && strcmp(a->global_name, b->global_name) == 0) {
                return PIR_BASE_SAME;
            }
            if (mod) {
                const char *ca = NULL;
                const char *cb = NULL;
                uint32_t ga = pir_mod_find_global_by_name(mod, a->global_name, a->obj_id, &ca);
                uint32_t gb = pir_mod_find_global_by_name(mod, b->global_name, b->obj_id, &cb);
                if (ga != PIR_INVALID_ID && gb != PIR_INVALID_ID) {
                    if (ga == gb) return PIR_BASE_SAME;
                    /* Distinct defined globals (including linkonce/weak definitions such as
                     * Fortran COMMON blocks, whose aliases are already canonicalized above)
                     * cannot alias each other; internal globals cannot be aliased by externs,
                     * and defined .rodata globals cannot alias mutable .data/.tls globals. */
                    const PirGlobal *gga = &mod->globals.data[ga];
                    const PirGlobal *ggb = &mod->globals.data[gb];
                    if ((gga->linkage != PIR_LINK_EXTERN && !gga->is_weak_extern &&
                         ggb->linkage != PIR_LINK_EXTERN && !ggb->is_weak_extern) ||
                        (gga->linkage == PIR_LINK_INTERNAL && !gga->is_weak_extern) ||
                        (ggb->linkage == PIR_LINK_INTERNAL && !ggb->is_weak_extern) ||
                        (ro_a && ggb->seg != PIR_GSEG_RODATA) ||
                        (ro_b && gga->seg != PIR_GSEG_RODATA)) {
                        return PIR_BASE_DISJOINT;
                    }
                    return PIR_BASE_UNKNOWN;
                }
                if (ca && cb && strcmp(ca, cb) == 0) return PIR_BASE_SAME;
                return PIR_BASE_UNKNOWN;
            }
            if (a->obj_id != PIR_INVALID_ID && b->obj_id != PIR_INVALID_ID) {
                return (a->obj_id == b->obj_id) ? PIR_BASE_SAME : PIR_BASE_UNKNOWN;
            }
            return PIR_BASE_UNKNOWN;
        }
        if (a->obj_id == b->obj_id) {
            return PIR_BASE_SAME;
        }
        if (a->kind == PIR_PTR_ALLOCA || a->kind == PIR_PTR_PARAM_NOALIAS) {
            return PIR_BASE_DISJOINT;
        }
        return PIR_BASE_UNKNOWN;
    }

    /* Distinct known base kinds: allocas and noalias params cannot alias any other base object. */
    if (a->kind == PIR_PTR_ALLOCA || b->kind == PIR_PTR_ALLOCA ||
        a->kind == PIR_PTR_PARAM_NOALIAS || b->kind == PIR_PTR_PARAM_NOALIAS) {
        return PIR_BASE_DISJOINT;
    }
    return PIR_BASE_UNKNOWN;
}

static bool alias_bounds_before(const PirPtrInfo *a, uint32_t sza,
                                const PirPtrInfo *b, uint32_t szb,
                                uint8_t ptr_bytes) {
    if (!a->has_max_offset || !b->has_min_offset ||
        a->max_offset > INT64_MAX - (int64_t)sza ||
        a->max_offset + (int64_t)sza > b->min_offset) {
        return false;
    }
    if (a->all_inbounds && b->all_inbounds) {
        return true;
    }
    if (a->has_min_offset && b->has_max_offset &&
        a->min_offset <= a->max_offset && b->min_offset <= b->max_offset) {
        uint64_t span = (uint64_t)b->max_offset - (uint64_t)a->min_offset;
        if (ptr_bytes >= 8u) {
            return span <= UINT64_MAX - (uint64_t)szb;
        }
        uint64_t mod_sz = UINT64_C(1) << ((uint32_t)ptr_bytes * 8u);
        return span < mod_sz && (uint64_t)szb <= mod_sz - span;
    }
    return false;
}

PirAliasResult pir_alias_query_info(const PirModule *mod,
                                    const PirPtrInfo *a, uint32_t sz1,
                                    const PirPtrInfo *b, uint32_t sz2,
                                    uint8_t ptr_bytes) {
    PirBaseRelation rel = pir_alias_compare_bases(mod, a, b);

    if (rel == PIR_BASE_DISJOINT) {
        return PIR_ALIAS_NO;
    }

    if (rel == PIR_BASE_SAME) {
        if (a->has_offset && b->has_offset) {
            uint64_t mask = pir_ptr_int_mask(ptr_bytes);
            uint64_t oa   = (uint64_t)a->offset & mask;
            uint64_t ob   = (uint64_t)b->offset & mask;
            if (oa == ob && sz1 == sz2) return PIR_ALIAS_MUST;
            uint64_t diff_ba = (ob - oa) & mask;
            uint64_t diff_ab = (oa - ob) & mask;
            if (diff_ba >= (uint64_t)sz1 && diff_ab >= (uint64_t)sz2) {
                return PIR_ALIAS_NO;
            }
            return PIR_ALIAS_MAY;
        }
        /* Bounded sub-object offset disjointness:
         * If [a->min_offset, a->max_offset + sz1) and [b->min_offset, b->max_offset + sz2)
         * are strictly separated and cannot wrap modulo 2^(8*ptr_bytes), they cannot alias. */
        if (sz1 > 0u && sz2 > 0u &&
            (alias_bounds_before(a, sz1, b, sz2, ptr_bytes) ||
             alias_bounds_before(b, sz2, a, sz1, ptr_bytes))) {
            return PIR_ALIAS_NO;
        }
        /* Stride-modular field disambiguation for arrays of structs:
         * base + S*i + off1 (sz1) and base + S*j + off2 (sz2) can never alias if
         * [off1 mod S, off1 mod S + sz1) and [off2 mod S, off2 mod S + sz2) are disjoint within [0, S). */
        uint64_t stride = a->has_offset ? b->stride
                        : b->has_offset ? a->stride
                        : gcd_u64(a->stride, b->stride);
        /* Without [inbounds] on both chains (and without provably bounded 64-bit
         * index steps), pointer wraparound mod 2^(8*ptr_bytes) only preserves
         * congruence modulo power-of-two divisors of stride. */
        if ((!a->all_inbounds || !b->all_inbounds) &&
            !(a->stride_no_wrap && b->stride_no_wrap)) {
            stride &= (UINT64_C(0) - stride);
        }
        if (stride > 1u && sz1 > 0u && sz2 > 0u && sz1 <= stride && sz2 <= stride) {
            int64_t s  = (int64_t)stride;
            int64_t oa = ((a->offset % s) + s) % s;
            int64_t ob = ((b->offset % s) + s) % s;
            if (oa + (int64_t)sz1 <= s && ob + (int64_t)sz2 <= s) {
                if (oa + (int64_t)sz1 <= ob || ob + (int64_t)sz2 <= oa) {
                    return PIR_ALIAS_NO;
                }
            }
        }
        return PIR_ALIAS_MAY;
    }

    return PIR_ALIAS_MAY;
}

/* Strip COPY / ptr_bitcast wrappers to inspect the underlying pointer instruction. */
static const PirInst *alias_unwrap_ptr_def(const PirFunction *fn, PirOperand op) {
    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return NULL;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return NULL;
        const PirInst *ins = &fn->insts.data[did];
        if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) || pir_inst_is_ptr_bitcast(ins)) {
            op = ins->operands[0];
            continue;
        }
        return ins;
    }
    return NULL;
}

/* Return true if `u` (when PIR_PTR_UNKNOWN) did not stop because of pir_alias_decompose's
 * 32-step derivation depth cap on a ptr_add/copy/bitcast chain. */
static bool alias_unknown_not_truncated(const PirFunction *fn, const PirPtrInfo *u) {
    if (u->kind != PIR_PTR_UNKNOWN || u->obj_id == PIR_INVALID_ID ||
        u->obj_id >= fn->values.len) {
        return true;
    }
    PirInstId did = fn->values.data[u->obj_id].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return true;
    const PirInst *d = &fn->insts.data[did];
    return d->op != PIR_OP_PTR_ADD && d->op != PIR_OP_COPY &&
           d->op != PIR_OP_ALLOCA_PTR && d->op != PIR_OP_ALLOCA_DYN &&
           !pir_inst_is_ptr_bitcast(d);
}

static bool alias_is_stdlib_nocapture_call(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->sig_id != PIR_INVALID_ID ||
        ins->operand_count < 2u || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0 ||
        !ins->operands[0].u.sym.name) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *callee = &mod->funcs.data[fi];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || !callee->name ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    const char *nm = callee->name;
    return strcmp(nm, "strlen") == 0 || strcmp(nm, "strnlen") == 0 ||
           strcmp(nm, "strcmp") == 0 || strcmp(nm, "strncmp") == 0 ||
           strcmp(nm, "bcmp") == 0;
}

static bool alias_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                         uint32_t param_idx, uint32_t depth);

static bool alias_call_arg_nocapture(const PirModule *mod, const PirFunction *fn,
                                     const PirInst *ins, uint32_t arg_op_idx,
                                     bool ret_unused, uint32_t depth) {
    (void)fn;
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk == PIR_STDLIB_MEM_MEMCMP) {
        return arg_op_idx == 1u || arg_op_idx == 2u;
    }
    if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
        if (arg_op_idx == 2u) return true;
        return arg_op_idx == 1u && ret_unused;
    }
    if (mk == PIR_STDLIB_MEM_MEMSET) {
        return arg_op_idx == 1u && ret_unused;
    }
    if (alias_is_stdlib_nocapture_call(mod, ins)) {
        return true;
    }
    if (ins->sig_id != PIR_INVALID_ID || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *sub = &mod->funcs.data[fi];
    if ((sub->attrs & PIR_FATTR_READONLY) != 0u &&
        (ret_unused || pir_fn_ret_count(sub) == 0u)) {
        return true;
    }
    if (arg_op_idx == 0u) return false;
    return alias_callee_param_nocapture(mod, sub, arg_op_idx - 1u, depth);
}

/* Sound bounded interprocedural nocapture check for pointer parameter `param_idx` of `callee`.
 * Returns true only when no pointer derived from `param_idx` can ever be stored to memory,
 * returned, converted to an integer, compared against a non-zero address, or passed to any
 * potentially capturing call. */
static bool alias_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                         uint32_t param_idx, uint32_t depth) {
    if (!mod || !callee || depth >= 2u) return false;
    if (!callee->is_defined || callee->is_weak_extern || callee->linkage == PIR_LINK_WEAK ||
        callee->naked_asm != NULL || callee->is_variadic ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    if (callee->blocks.len == 0u || callee->insts.len > 1024u || callee->values.len == 0u) {
        return false;
    }
    if (param_idx >= callee->param_count) return false;
    if (callee->params[param_idx].abi_kind != PIR_PARAM_NORMAL ||
        callee->params[param_idx].type.kind != PIR_TYPE_SCALAR ||
        callee->params[param_idx].type.u.scalar != PIR_SCALAR_PTR) {
        return false;
    }
    PirValueId pv = callee->params[param_idx].val_id;
    if (pv == PIR_INVALID_ID || pv >= callee->values.len) return false;

    uint32_t nvals = callee->values.len;
    uint8_t stack_taint[256];
    uint8_t *taint = (nvals <= 256u) ? stack_taint : (uint8_t *)calloc(nvals, sizeof(uint8_t));
    if (!taint) abort();
    if (nvals <= 256u) memset(stack_taint, 0, nvals);
    taint[pv] = 1u;

    /* Propagate taint through COPY, ptr_bitcast, PTR_ADD op0, mem* dst return, and block args. */
    bool chg = true;
    for (uint32_t it = 0u; it < 12u && chg; ++it) {
        chg = false;
        for (uint32_t b = 0u; b < callee->blocks.len; ++b) {
            const PirBlock *blk = &callee->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    !taint[ins->results[0]]) {
                    if (((ins->op == PIR_OP_COPY || ins->op == PIR_OP_PTR_ADD) &&
                         ins->operand_count >= 1u) ||
                        pir_inst_is_ptr_bitcast(ins)) {
                        if (ins->operands[0].kind == PIR_OPER_VAL &&
                            ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    } else if (ins->op == PIR_OP_CALL) {
                        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                        if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                             mk == PIR_STDLIB_MEM_MEMSET) &&
                            ins->operand_count >= 2u &&
                            ins->operands[1].kind == PIR_OPER_VAL &&
                            ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    if (bt->target >= callee->blocks.len) continue;
                    const PirBlock *tb = &callee->blocks.data[bt->target];
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL &&
                            bt->args[ai].u.val < nvals && taint[bt->args[ai].u.val]) {
                            if (ai < tb->params.len && tb->params.data[ai] < nvals &&
                                !taint[tb->params.data[ai]]) {
                                taint[tb->params.data[ai]] = 1u;
                                chg = true;
                            }
                        }
                    }
                }
            }
        }
    }
    if (chg) {
        if (taint != stack_taint) free(taint);
        return false;
    }

    bool ok = true;
    for (uint32_t b = 0u; b < callee->blocks.len && ok; ++b) {
        const PirBlock *blk = &callee->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins) || ins->op == PIR_OP_LOAD) continue;
            if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                ins->operand_count == 2u) {
                int64_t cv = 0;
                if ((pir_op_const_i64(callee, ins->operands[0], &cv) && cv == 0) ||
                    (pir_op_const_i64(callee, ins->operands[1], &cv) && cv == 0)) {
                    continue;
                }
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                    continue;
                }
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                    mk == PIR_STDLIB_MEM_MEMSET) {
                    /* Return value taint already propagated above; check size/fill operands. */
                    if (ins->operand_count >= 4u &&
                        ins->operands[3].kind == PIR_OPER_VAL &&
                        ins->operands[3].u.val < nvals && taint[ins->operands[3].u.val]) {
                        ok = false;
                    }
                    if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count >= 3u &&
                        ins->operands[2].kind == PIR_OPER_VAL &&
                        ins->operands[2].u.val < nvals && taint[ins->operands[2].u.val]) {
                        ok = false;
                    }
                    continue;
                }
                for (uint32_t k = 1u; k < ins->operand_count && ok; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL &&
                        ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                        if (!alias_call_arg_nocapture(mod, callee, ins, k, false, depth + 1u)) {
                            ok = false;
                        }
                    }
                }
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (taint != stack_taint) free(taint);
    return ok;
}

/* Memoized upward SSA derivation lookup for alias_alloca_is_non_captured:
 *   0      = unvisited
 *   1      = not derived from alloca_val
 *   2..33  = derived from alloca_val at depth (state - 2), i.e. 0..31
 *   34     = derived from alloca_val at depth >= 32 (exceeds decompose cap -> reject)
 *   35     = active on current walk (cycle -> not derived from alloca_val) */
static uint8_t alias_alloca_taint_state(const PirFunction *fn, PirValueId v, uint8_t *state) {
    uint32_t nvals = fn->values.len;
    if (v >= nvals) return 1u;
    if (state[v] != 0u) return state[v];
    if (fn->values.data[v].type.kind != PIR_TYPE_SCALAR ||
        fn->values.data[v].type.u.scalar != PIR_SCALAR_PTR) {
        state[v] = 1u;
        return 1u;
    }

    PirValueId fast_path[64];
    uint32_t   fast_len    = 0u;
    uint32_t   total_steps = 0u;
    PirValueId cur         = v;
    uint8_t    root_st     = 1u;

    for (;;) {
        if (state[cur] != 0u) {
            root_st = (state[cur] == 35u) ? 1u : state[cur];
            break;
        }
        state[cur] = 35u;
        if (fast_len < 64u) fast_path[fast_len++] = cur;
        total_steps++;

        PirInstId did = fn->values.data[cur].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) {
            root_st = 1u;
            break;
        }
        const PirInst *d = &fn->insts.data[did];
        if ((((d->op == PIR_OP_COPY || d->op == PIR_OP_PTR_ADD) &&
              d->operand_count >= 1u) ||
             pir_inst_is_ptr_bitcast(d)) &&
            d->operands[0].kind == PIR_OPER_VAL &&
            d->operands[0].u.val < nvals) {
            cur = d->operands[0].u.val;
            continue;
        }
        root_st = 1u;
        break;
    }

    if (total_steps <= 64u) {
        uint8_t st = root_st;
        for (uint32_t k = fast_len; k > 0u; --k) {
            PirValueId u = fast_path[k - 1u];
            if (st == 1u || st >= 34u) {
                state[u] = st;
            } else {
                st = (st < 33u) ? (uint8_t)(st + 1u) : 34u;
                state[u] = st;
            }
        }
    } else {
        PirValueId u = v;
        for (uint32_t i = 0u; i < total_steps; ++i) {
            if (root_st == 1u || root_st >= 34u) {
                state[u] = root_st;
            } else {
                uint32_t dist = (uint32_t)(root_st - 2u) + (total_steps - i);
                state[u] = (dist < 32u) ? (uint8_t)(2u + dist) : 34u;
            }
            if (i + 1u < total_steps) {
                const PirInst *d = &fn->insts.data[fn->values.data[u].def_inst];
                u = d->operands[0].u.val;
            }
        }
    }

    return state[v];
}

static bool alias_alloca_op_tainted(const PirFunction *fn, PirOperand op, uint8_t *state) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirValueId v = op.u.val;
    if (fn->values.data[v].type.kind != PIR_TYPE_SCALAR ||
        fn->values.data[v].type.u.scalar != PIR_SCALAR_PTR) {
        return false;
    }
    return alias_alloca_taint_state(fn, v, state) >= 2u;
}

/* Return true if local alloca `alloca_iid` in `fn` is provably never captured (its address
 * is never stored into memory, returned, converted to int, merged into an untraceable PHI,
 * or passed to a potentially capturing call). Single-pass O(N) memoized SSA scan bounded
 * cleanly to functions with <= 16384 insts. */
static bool alias_alloca_is_non_captured(const PirModule *mod, const PirFunction *fn,
                                         PirInstId alloca_iid) {
    if (!mod || !fn || alloca_iid >= fn->insts.len || fn->insts.len > 16384u ||
        fn->values.len == 0u) {
        return false;
    }
    const PirInst *ains = &fn->insts.data[alloca_iid];
    if ((ains->op != PIR_OP_ALLOCA_PTR && ains->op != PIR_OP_ALLOCA_DYN) ||
        ains->results[0] == PIR_INVALID_ID || ains->results[0] >= fn->values.len) {
        return false;
    }
    uint32_t nvals = fn->values.len;
    uint8_t stack_state[1024];
    uint8_t *state = (nvals <= 1024u) ? stack_state : (uint8_t *)calloc(nvals, sizeof(uint8_t));
    if (!state) abort();
    if (nvals <= 1024u) memset(stack_state, 0, nvals);
    state[ains->results[0]] = 2u;

    bool ok = true;
    for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && ok; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (alias_alloca_op_tainted(fn, bt->args[ai], state)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (!ok) break;
            if (pir_inst_is_dbg(ins) || ins->op == PIR_OP_LOAD) continue;
            if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    alias_alloca_taint_state(fn, ins->results[0], state) >= 34u) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (alias_alloca_op_tainted(fn, ins->operands[1], state)) {
                    ok = false;
                    continue;
                }
                if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    alias_alloca_taint_state(fn, ins->results[0], state) >= 34u) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
                if (alias_alloca_op_tainted(fn, ins->operands[0], state)) {
                    ok = false;
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                ins->operand_count == 2u) {
                int64_t cv = 0;
                if ((pir_op_const_i64(fn, ins->operands[0], &cv) && cv == 0) ||
                    (pir_op_const_i64(fn, ins->operands[1], &cv) && cv == 0)) {
                    continue;
                }
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u &&
                    alias_alloca_op_tainted(fn, ins->operands[0], state)) {
                    ok = false;
                    continue;
                }
                bool ret_checked = (ins->results[0] == PIR_INVALID_ID);
                bool ret_unused  = ret_checked;
                for (uint32_t k = 1u; k < ins->operand_count && ok; ++k) {
                    if (!alias_alloca_op_tainted(fn, ins->operands[k], state)) continue;
                    if (alias_call_arg_nocapture(mod, fn, ins, k, ret_unused, 0u)) continue;
                    if (!ret_checked) {
                        ret_checked = true;
                        ret_unused  = true;
                        PirValueId rv = ins->results[0];
                        for (uint32_t ub = 0u; ub < fn->blocks.len && ret_unused; ++ub) {
                            const PirBlock *ublk = &fn->blocks.data[ub];
                            for (uint32_t uj = 0u; uj < ublk->insts.len; ++uj) {
                                const PirInst *ui = &fn->insts.data[ublk->insts.data[uj]];
                                if (!pir_inst_is_dbg(ui) && pir_inst_uses_val(ui, rv)) {
                                    ret_unused = false;
                                    break;
                                }
                            }
                        }
                        if (ret_unused && alias_call_arg_nocapture(mod, fn, ins, k, true, 0u)) {
                            continue;
                        }
                    }
                    ok = false;
                }
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (alias_alloca_op_tainted(fn, ins->operands[k], state)) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (state != stack_state) free(state);
    return ok;
}

PirAliasResult pir_alias_query_mod(const PirModule *mod, const PirFunction *fn,
                                   PirOperand p1, uint32_t sz1,
                                   PirOperand p2, uint32_t sz2,
                                   uint8_t ptr_bytes) {
    /* Exact same SSA value -> MUST alias if equal size. */
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL && p1.u.val == p2.u.val) {
        return (sz1 == sz2) ? PIR_ALIAS_MUST : PIR_ALIAS_MAY;
    }

    PirPtrInfo a = pir_alias_decompose_ex(fn, p1, ptr_bytes, true, true);
    PirPtrInfo b = pir_alias_decompose_ex(fn, p2, ptr_bytes, true, true);
    PirAliasResult res = pir_alias_query_info(mod, &a, sz1, &b, sz2, ptr_bytes);
    if (res == PIR_ALIAS_MAY && (!a.has_offset || !b.has_offset)) {
        /* Fallback without PHI root unfolding so pointers derived from the same
         * pointer PHI (e.g. p_iv vs ptr_add(p_iv, 4)) retain exact relative offsets. */
        PirPtrInfo a0 = pir_alias_decompose_ex(fn, p1, ptr_bytes, false, true);
        PirPtrInfo b0 = pir_alias_decompose_ex(fn, p2, ptr_bytes, false, true);
        if (a0.kind == PIR_PTR_UNKNOWN && b0.kind == PIR_PTR_UNKNOWN &&
            a0.obj_id != PIR_INVALID_ID && a0.obj_id == b0.obj_id) {
            PirAliasResult r0 = pir_alias_query_info(mod, &a0, sz1, &b0, sz2, ptr_bytes);
            if (r0 != PIR_ALIAS_MAY) return r0;
        }
        /* Exact same variable offset on same-base constant-offset pointers:
         * ((base + c2) + v) - ((base + c1) + v) === (c2 - c1) (mod 2^(8*ptr_bytes)). */
        const PirInst *d1 = alias_unwrap_ptr_def(fn, p1);
        const PirInst *d2 = alias_unwrap_ptr_def(fn, p2);
        if (d1 && d2 && d1->op == PIR_OP_PTR_ADD && d2->op == PIR_OP_PTR_ADD &&
            d1->operand_count == 2u && d2->operand_count == 2u &&
            pir_scalar_int_bits(d1->ty) == (uint32_t)ptr_bytes * 8u &&
            pir_scalar_int_bits(d2->ty) == (uint32_t)ptr_bytes * 8u &&
            pir_operand_eq_exact(d1->operands[1], d2->operands[1])) {
            PirPtrInfo ba = pir_alias_decompose_ex(fn, d1->operands[0], ptr_bytes, false, true);
            PirPtrInfo bb = pir_alias_decompose_ex(fn, d2->operands[0], ptr_bytes, false, true);
            if (ba.has_offset && bb.has_offset &&
                pir_alias_compare_bases(mod, &ba, &bb) == PIR_BASE_SAME) {
                PirAliasResult rv = pir_alias_query_info(mod, &ba, sz1, &bb, sz2, ptr_bytes);
                if (rv != PIR_ALIAS_MAY) return rv;
            }
        }
    }
    if (res == PIR_ALIAS_MAY) {
        if (a.kind == PIR_PTR_ALLOCA && b.kind == PIR_PTR_UNKNOWN &&
            alias_unknown_not_truncated(fn, &b) &&
            alias_alloca_is_non_captured(mod, fn, a.obj_id)) {
            return PIR_ALIAS_NO;
        }
        if (b.kind == PIR_PTR_ALLOCA && a.kind == PIR_PTR_UNKNOWN &&
            alias_unknown_not_truncated(fn, &a) &&
            alias_alloca_is_non_captured(mod, fn, b.obj_id)) {
            return PIR_ALIAS_NO;
        }
    }
    return res;
}
