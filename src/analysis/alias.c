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
            if (inbounds && (ins->flags & PIR_FLAG_UNSAFE_S) != 0u) {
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

PirPtrInfo pir_alias_decompose(const PirFunction *fn, PirOperand op, uint8_t ptr_bytes) {
    PirPtrInfo info;
    memset(&info, 0, sizeof(info));
    info.kind         = PIR_PTR_UNKNOWN;
    info.obj_id       = PIR_INVALID_ID;
    info.has_offset     = true;
    info.offset         = 0;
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
            int64_t so = (ptr_bytes == 2u)
                         ? (int64_t)(int16_t)(uint16_t)op.u.sym.offset
                         : (ptr_bytes == 4u)
                         ? (int64_t)(int32_t)(uint32_t)op.u.sym.offset
                         : op.u.sym.offset;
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
            if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
                info.offset = (ptr_bytes == 2u)
                              ? (int64_t)(int16_t)(uint16_t)info.offset
                              : (int64_t)(int32_t)(uint32_t)info.offset;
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
                info.offset = (ptr_bytes == 2u)
                              ? (int64_t)(int16_t)(uint16_t)info.offset
                              : (int64_t)(int32_t)(uint32_t)info.offset;
            }
            return info;
        }
        if (vd->def_inst == PIR_INVALID_ID || vd->def_inst >= fn->insts.len) {
            info.kind = PIR_PTR_UNKNOWN;
            return info;
        }
        const PirInst *ins = &fn->insts.data[vd->def_inst];
        if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN) {
            info.kind         = PIR_PTR_ALLOCA;
            info.obj_id       = vd->def_inst;
            info.all_inbounds = all_inbounds;
            if (ptr_bytes < 8u && !all_inbounds && info.has_offset) {
                info.offset = (ptr_bytes == 2u)
                              ? (int64_t)(int16_t)(uint16_t)info.offset
                              : (int64_t)(int32_t)(uint32_t)info.offset;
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
                if (ptr_bytes < 8u && !all_inbounds) {
                    info.offset = (ptr_bytes == 2u)
                                  ? (int64_t)(int16_t)((uint16_t)info.offset + (uint16_t)d)
                                  : (int64_t)(int32_t)((uint32_t)info.offset + (uint32_t)d);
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
            } else {
                bool step_nw = false;
                uint64_t st = extract_var_stride(fn, ins->operands[1], all_inbounds, ptr_bytes, &step_nw);
                if (!step_nw) info.stride_no_wrap = false;
                info.stride = info.has_offset ? st : gcd_u64(info.stride, st);
                info.has_offset = false;
            }
            op = ins->operands[0];
            continue;
        }
        info.kind = PIR_PTR_UNKNOWN;
        return info;
    }
    info.kind = PIR_PTR_UNKNOWN;
    return info;
}

PirBaseRelation pir_alias_compare_bases(const PirModule *mod,
                                        const PirPtrInfo *a,
                                        const PirPtrInfo *b) {
    if (!a || !b || a->kind == PIR_PTR_UNKNOWN || b->kind == PIR_PTR_UNKNOWN) {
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
                    /* Distinct non-interposable defined globals cannot alias; extern and weak
                     * globals may alias via linker aliases/interposition across TUs. */
                    if (mod->globals.data[ga].linkage != PIR_LINK_EXTERN &&
                        mod->globals.data[ga].linkage != PIR_LINK_WEAK &&
                        mod->globals.data[gb].linkage != PIR_LINK_EXTERN &&
                        mod->globals.data[gb].linkage != PIR_LINK_WEAK) {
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

static PirAliasResult alias_query_impl(const PirModule *mod, const PirFunction *fn,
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
            if (ptr_bytes == 2u && (!a.all_inbounds || !b.all_inbounds)) {
                uint16_t oa = (uint16_t)a.offset;
                uint16_t ob = (uint16_t)b.offset;
                if (oa == ob && sz1 == sz2) return PIR_ALIAS_MUST;
                uint16_t d1 = (uint16_t)(ob - oa);
                uint16_t d2 = (uint16_t)(oa - ob);
                if ((uint32_t)d1 >= sz1 && (uint32_t)d2 >= sz2) return PIR_ALIAS_NO;
                return PIR_ALIAS_MAY;
            }
            if (ptr_bytes == 4u && (!a.all_inbounds || !b.all_inbounds)) {
                uint32_t oa = (uint32_t)a.offset;
                uint32_t ob = (uint32_t)b.offset;
                if (oa == ob && sz1 == sz2) return PIR_ALIAS_MUST;
                uint32_t d1 = ob - oa;
                uint32_t d2 = oa - ob;
                if (d1 >= sz1 && d2 >= sz2) return PIR_ALIAS_NO;
                return PIR_ALIAS_MAY;
            }
            if (a.offset == b.offset && sz1 == sz2) return PIR_ALIAS_MUST;
            uint64_t diff_ba = (uint64_t)b.offset - (uint64_t)a.offset;
            uint64_t diff_ab = (uint64_t)a.offset - (uint64_t)b.offset;
            if (diff_ba >= (uint64_t)sz1 && diff_ab >= (uint64_t)sz2) {
                return PIR_ALIAS_NO;
            }
            return PIR_ALIAS_MAY;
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

PirAliasResult pir_alias_query(const PirFunction *fn,
                               PirOperand p1, uint32_t sz1,
                               PirOperand p2, uint32_t sz2,
                               uint8_t ptr_bytes) {
    return alias_query_impl(NULL, fn, p1, sz1, p2, sz2, ptr_bytes);
}

PirAliasResult pir_alias_query_mod(const PirModule *mod, const PirFunction *fn,
                                   PirOperand p1, uint32_t sz1,
                                   PirOperand p2, uint32_t sz2,
                                   uint8_t ptr_bytes) {
    return alias_query_impl(mod, fn, p1, sz1, p2, sz2, ptr_bytes);
}
