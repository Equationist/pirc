/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "analysis/alias.h"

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

static int64_t alias_smin(uint32_t bits) {
    return (bits >= 64u) ? INT64_MIN : -(INT64_C(1) << (bits - 1u));
}

static int64_t alias_smax(uint32_t bits) {
    return (bits >= 64u) ? INT64_MAX : (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
}

static bool alias_add_i64_ok(int64_t a, int64_t b, int64_t *out) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) {
        return false;
    }
    *out = a + b;
    return true;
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

    uint32_t bits = pir_scalar_int_bits(ins->ty);
    if (bits == 0u || bits > 64u) return;
    int64_t smin = alias_smin(bits);
    int64_t smax = alias_smax(bits);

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
            int64_t lo = alias_smin(sbits);
            int64_t hi = alias_smax(sbits);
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
            if (sh >= 1 && (uint64_t)sh < (uint64_t)bits) {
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
                alias_add_i64_ok(xmin, add_c, &nmin) &&
                alias_add_i64_ok(xmax, add_c, &nmax) &&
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
                    alias_add_i64_ok(xmin, -sub_c, &nmin) &&
                    alias_add_i64_ok(xmax, -sub_c, &nmax) &&
                    nmin >= smin && nmax <= smax) {
                    *dmin     = nmin;
                    *dmax     = nmax;
                    *has_dmin = true;
                    *has_dmax = true;
                }
            }
        }
        return;
    }
}

PirPtrInfo pir_alias_decompose(const PirFunction *fn, PirOperand op, uint8_t ptr_bytes) {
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
            if (info.has_min_offset && !alias_add_i64_ok(info.min_offset, so, &info.min_offset)) {
                info.has_min_offset = false;
            }
            if (info.has_max_offset && !alias_add_i64_ok(info.max_offset, so, &info.max_offset)) {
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
        if ((ins->op == PIR_OP_ADDR || ins->op == PIR_OP_CONST || ins->op == PIR_OP_COPY) &&
            ins->operand_count >= 1u) {
            op = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_BITCAST && ins->operand_count >= 1u &&
            ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR &&
            ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
            ins->operands[0].type.u.scalar == PIR_SCALAR_PTR) {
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
                if (info.has_min_offset && !alias_add_i64_ok(info.min_offset, d, &info.min_offset)) {
                    info.has_min_offset = false;
                }
                if (info.has_max_offset && !alias_add_i64_ok(info.max_offset, d, &info.max_offset)) {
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
                    alias_add_i64_ok(info.min_offset, dmin, &info.min_offset)) {
                    /* preserved */
                } else {
                    info.has_min_offset = false;
                }
                if (info.has_max_offset && has_dmax &&
                    alias_add_i64_ok(info.max_offset, dmax, &info.max_offset)) {
                    /* preserved */
                } else {
                    info.has_max_offset = false;
                }
            }
            op = ins->operands[0];
            continue;
        }
        info.kind         = PIR_PTR_UNKNOWN;
        info.obj_id       = op.u.val;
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

PirBaseRelation pir_alias_compare_bases(const PirModule *mod,
                                        const PirPtrInfo *a,
                                        const PirPtrInfo *b) {
    if (!a || !b) {
        return PIR_BASE_UNKNOWN;
    }
    if (a->kind == PIR_PTR_UNKNOWN || b->kind == PIR_PTR_UNKNOWN) {
        if (a->kind == PIR_PTR_UNKNOWN && b->kind == PIR_PTR_UNKNOWN &&
            a->obj_id != PIR_INVALID_ID && a->obj_id == b->obj_id) {
            return PIR_BASE_SAME;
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
                     * cannot alias each other; extern/weak-extern symbols may alias via linker
                     * aliases across TUs. */
                    if (mod->globals.data[ga].linkage != PIR_LINK_EXTERN &&
                        !mod->globals.data[ga].is_weak_extern &&
                        mod->globals.data[gb].linkage != PIR_LINK_EXTERN &&
                        !mod->globals.data[gb].is_weak_extern) {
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

PirAliasResult pir_alias_query_mod(const PirModule *mod, const PirFunction *fn,
                                   PirOperand p1, uint32_t sz1,
                                   PirOperand p2, uint32_t sz2,
                                   uint8_t ptr_bytes) {
    /* Exact same SSA value -> MUST alias if equal size. */
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL && p1.u.val == p2.u.val) {
        return (sz1 == sz2) ? PIR_ALIAS_MUST : PIR_ALIAS_MAY;
    }

    PirPtrInfo a = pir_alias_decompose(fn, p1, ptr_bytes);
    PirPtrInfo b = pir_alias_decompose(fn, p2, ptr_bytes);
    PirBaseRelation rel = pir_alias_compare_bases(mod, &a, &b);

    if (rel == PIR_BASE_DISJOINT) {
        return PIR_ALIAS_NO;
    }

    if (rel == PIR_BASE_SAME) {
        if (a.has_offset && b.has_offset) {
            uint64_t mask = pir_ptr_int_mask(ptr_bytes);
            uint64_t oa   = (uint64_t)a.offset & mask;
            uint64_t ob   = (uint64_t)b.offset & mask;
            if (oa == ob && sz1 == sz2) return PIR_ALIAS_MUST;
            uint64_t diff_ba = (ob - oa) & mask;
            uint64_t diff_ab = (oa - ob) & mask;
            if (diff_ba >= (uint64_t)sz1 && diff_ab >= (uint64_t)sz2) {
                return PIR_ALIAS_NO;
            }
            return PIR_ALIAS_MAY;
        }
        /* Bounded sub-object offset disjointness:
         * If [a.min_offset, a.max_offset + sz1) and [b.min_offset, b.max_offset + sz2)
         * are strictly separated and cannot wrap modulo 2^(8*ptr_bytes), they cannot alias. */
        if (sz1 > 0u && sz2 > 0u) {
            if (a.has_max_offset && b.has_min_offset &&
                a.max_offset <= INT64_MAX - (int64_t)sz1 &&
                a.max_offset + (int64_t)sz1 <= b.min_offset) {
                if (a.all_inbounds && b.all_inbounds) {
                    return PIR_ALIAS_NO;
                }
                if (a.has_min_offset && b.has_max_offset &&
                    a.min_offset <= a.max_offset && b.min_offset <= b.max_offset) {
                    uint64_t span = (uint64_t)b.max_offset - (uint64_t)a.min_offset;
                    if (ptr_bytes >= 8u) {
                        if (span <= UINT64_MAX - (uint64_t)sz2) {
                            return PIR_ALIAS_NO;
                        }
                    } else {
                        uint64_t mod_sz = UINT64_C(1) << ((uint32_t)ptr_bytes * 8u);
                        if (span < mod_sz && (uint64_t)sz2 <= mod_sz - span) {
                            return PIR_ALIAS_NO;
                        }
                    }
                }
            }
            if (b.has_max_offset && a.has_min_offset &&
                b.max_offset <= INT64_MAX - (int64_t)sz2 &&
                b.max_offset + (int64_t)sz2 <= a.min_offset) {
                if (a.all_inbounds && b.all_inbounds) {
                    return PIR_ALIAS_NO;
                }
                if (b.has_min_offset && a.has_max_offset &&
                    b.min_offset <= b.max_offset && a.min_offset <= a.max_offset) {
                    uint64_t span = (uint64_t)a.max_offset - (uint64_t)b.min_offset;
                    if (ptr_bytes >= 8u) {
                        if (span <= UINT64_MAX - (uint64_t)sz1) {
                            return PIR_ALIAS_NO;
                        }
                    } else {
                        uint64_t mod_sz = UINT64_C(1) << ((uint32_t)ptr_bytes * 8u);
                        if (span < mod_sz && (uint64_t)sz1 <= mod_sz - span) {
                            return PIR_ALIAS_NO;
                        }
                    }
                }
            }
        }
        /* Stride-modular field disambiguation for arrays of structs:
         * base + S*i + off1 (sz1) and base + S*j + off2 (sz2) can never alias if
         * [off1 mod S, off1 mod S + sz1) and [off2 mod S, off2 mod S + sz2) are disjoint within [0, S). */
        uint64_t stride = a.has_offset ? b.stride
                        : b.has_offset ? a.stride
                        : gcd_u64(a.stride, b.stride);
        /* Without [inbounds] on both chains (and without provably bounded 64-bit
         * index steps), pointer wraparound mod 2^(8*ptr_bytes) only preserves
         * congruence modulo power-of-two divisors of stride. */
        if ((!a.all_inbounds || !b.all_inbounds) &&
            !(a.stride_no_wrap && b.stride_no_wrap)) {
            stride &= (UINT64_C(0) - stride);
        }
        if (stride > 1u && sz1 > 0u && sz2 > 0u && sz1 <= stride && sz2 <= stride) {
            int64_t s  = (int64_t)stride;
            int64_t oa = ((a.offset % s) + s) % s;
            int64_t ob = ((b.offset % s) + s) % s;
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
