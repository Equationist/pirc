/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "lower/lower.h"
#include "target/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Expand 64x64->128 mul_wide into 32-bit partial products. */
static void expand_mul_wide_64(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                               bool is_signed, PirOperand a, PirOperand b,
                               PirValueId rlo, PirValueId rhi, uint32_t ln, uint32_t lc) {
    PirType t64 = pir_type_scalar(PIR_SCALAR_I64);
    PirValueId hu = PIR_INVALID_ID;
    pir_lower_emit_schoolbook_mul_u(mod, fn, blk, out, t64, 64u, a, b,
                                    rlo, is_signed ? PIR_INVALID_ID : rhi,
                                    NULL, &hu, ln, lc);
    if (is_signed) {
        PirValueId sa  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SAR, t64, 0u, a, pir_op_imm_i(63u, false, t64), ln, lc, PIR_INVALID_ID);
        PirValueId sb  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SAR, t64, 0u, b, pir_op_imm_i(63u, false, t64), ln, lc, PIR_INVALID_ID);
        PirValueId ca  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, t64, 0u, pir_op_val(sa, t64), b, ln, lc, PIR_INVALID_ID);
        PirValueId cb  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, t64, 0u, pir_op_val(sb, t64), a, ln, lc, PIR_INVALID_ID);
        PirValueId hs0 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, t64, 0u, pir_op_val(hu, t64), pir_op_val(ca, t64), ln, lc, PIR_INVALID_ID);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, t64, 0u, pir_op_val(hs0, t64), pir_op_val(cb, t64), ln, lc, rhi);
    }
}

/* SWAR popcnt on any scalar integer width (8, 16, 32, 64). */
static PirValueId emit_popcnt_swar(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                                   PirType ty, PirOperand x, uint32_t ln, uint32_t lc, PirValueId preset) {
    unsigned bits = pir_scalar_bits(ty.u.scalar, 8u);
    uint64_t mask = (bits == 64u) ? UINT64_MAX : (((uint64_t)1u << bits) - 1u);

    /* Stage 1: pairs */
    PirValueId s1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, x, pir_op_imm_i(1u, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId m1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(s1, ty), pir_op_imm_i(0x5555555555555555ULL & mask, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId r1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, x, pir_op_val(m1, ty), ln, lc, PIR_INVALID_ID);

    /* Stage 2: nibbles */
    PirOperand m33 = pir_op_imm_i(0x3333333333333333ULL & mask, false, ty);
    PirValueId a2  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(r1, ty), m33, ln, lc, PIR_INVALID_ID);
    PirValueId s2  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, pir_op_val(r1, ty), pir_op_imm_i(2u, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId b2  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(s2, ty), m33, ln, lc, PIR_INVALID_ID);
    PirValueId r2  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(a2, ty), pir_op_val(b2, ty), ln, lc, PIR_INVALID_ID);

    /* Stage 3: bytes */
    PirValueId s3  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, pir_op_val(r2, ty), pir_op_imm_i(4u, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId c3  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(r2, ty), pir_op_val(s3, ty), ln, lc, PIR_INVALID_ID);
    PirValueId r3  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(c3, ty), pir_op_imm_i(0x0F0F0F0F0F0F0F0FULL & mask, false, ty), ln, lc, bits == 8u ? preset : PIR_INVALID_ID);
    if (bits == 8u) return r3;

    /* Horizontal byte sum via multiply + shift */
    PirValueId mul = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, ty, 0u, pir_op_val(r3, ty), pir_op_imm_i(0x0101010101010101ULL & mask, false, ty), ln, lc, PIR_INVALID_ID);
    return pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, pir_op_val(mul, ty), pir_op_imm_i(bits - 8u, false, ty), ln, lc, preset);
}

static void expand_bitop(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                         const PirInst *inst) {
    PirType ty = inst->ty;
    unsigned bits = pir_scalar_bits(ty.u.scalar, 8u);
    uint32_t ln = inst->src_line, lc = inst->loc_idx;
    PirOperand x = inst->operands[0];
    PirValueId res = inst->results[0];

    if (inst->op == PIR_OP_POPCNT) {
        emit_popcnt_swar(mod, fn, blk, out, ty, x, ln, lc, res);
    } else if (inst->op == PIR_OP_CLZ) {
        /* Smear highest set bit rightward, then return bits - popcnt(smeared). */
        PirOperand cur = x;
        for (unsigned sh = 1u; sh < bits; sh <<= 1u) {
            PirValueId s = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, cur, pir_op_imm_i(sh, false, ty), ln, lc, PIR_INVALID_ID);
            PirValueId o = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_OR, ty, 0u, cur, pir_op_val(s, ty), ln, lc, PIR_INVALID_ID);
            cur = pir_op_val(o, ty);
        }
        PirValueId pc = emit_popcnt_swar(mod, fn, blk, out, ty, cur, ln, lc, PIR_INVALID_ID);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, pir_op_imm_i(bits, false, ty), pir_op_val(pc, ty), ln, lc, res);
    } else if (inst->op == PIR_OP_CTZ) {
        /* popcnt((~x) & (x - 1)): handles x == 0 -> bits automatically! */
        uint64_t all1 = (bits == 64u) ? UINT64_MAX : (((uint64_t)1u << bits) - 1u);
        PirValueId nx = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, x, pir_op_imm_i(all1, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId xm = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, x, pir_op_imm_i(1u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId m  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(nx, ty), pir_op_val(xm, ty), ln, lc, PIR_INVALID_ID);
        emit_popcnt_swar(mod, fn, blk, out, ty, pir_op_val(m, ty), ln, lc, res);
    } else { /* PIR_OP_BSWAP */
        unsigned nbytes = bits / 8u;
        PirValueId acc = PIR_INVALID_ID;
        for (unsigned i = 0u; i < nbytes; ++i) {
            unsigned src_sh = i * 8u;
            unsigned dst_sh = (nbytes - 1u - i) * 8u;
            PirOperand b_op = x;
            if (src_sh > 0u) {
                PirValueId s = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, b_op, pir_op_imm_i(src_sh, false, ty), ln, lc, PIR_INVALID_ID);
                b_op = pir_op_val(s, ty);
            }
            PirValueId masked = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, b_op, pir_op_imm_i(0xFFu, false, ty), ln, lc, PIR_INVALID_ID);
            PirOperand placed = pir_op_val(masked, ty);
            if (dst_sh > 0u) {
                PirValueId l = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHL, ty, 0u, placed, pir_op_imm_i(dst_sh, false, ty), ln, lc, PIR_INVALID_ID);
                placed = pir_op_val(l, ty);
            }
            if (i == 0u) {
                acc = placed.u.val;
            } else {
                acc = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_OR, ty, 0u, pir_op_val(acc, ty), placed,
                                         ln, lc, (i + 1u == nbytes) ? res : PIR_INVALID_ID);
            }
        }
    }
}

static bool g_defer_ovf = false;

void pir_legalize_set_defer_ovf(bool defer) {
    g_defer_ovf = defer;
}

static bool legalize_eval_const_int(const PirFunction *fn, PirOperand op, uint64_t *out) {
    for (uint32_t depth = 0u; depth < 8u && op.kind == PIR_OPER_VAL; ++depth) {
        if (!fn || op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op != PIR_OP_CONST && d->op != PIR_OP_COPY) || d->operand_count != 1u) {
            return false;
        }
        op = d->operands[0];
    }
    if (op.kind != PIR_OPER_IMM_INT) return false;
    if (out) {
        *out = op.u.imm_int.is_negative ? (UINT64_C(0) - op.u.imm_int.lo) : op.u.imm_int.lo;
    }
    return true;
}

static PirOperand legalize_imm_i32_s(int32_t v, PirType t32) {
    if (v < 0) {
        return pir_op_imm_i((uint64_t)(-(int64_t)v), true, t32);
    }
    return pir_op_imm_i((uint64_t)(uint32_t)v, false, t32);
}

static bool try_expand_mul_ovf_const_i32(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                         PirInstIdVec *out, bool is_s,
                                         PirOperand a, PirOperand b,
                                         PirValueId r0, PirValueId r1,
                                         uint32_t ln, uint32_t lc,
                                         bool *ovf_zero_out) {
    PirType t32 = pir_type_scalar(PIR_SCALAR_I32);
    PirType t8  = pir_type_scalar(PIR_SCALAR_I8);
    uint64_t ca = 0u, cb = 0u;
    bool has_a = legalize_eval_const_int(fn, a, &ca);
    bool has_b = legalize_eval_const_int(fn, b, &cb);
    if (!has_a && !has_b) return false;

    if (ovf_zero_out) *ovf_zero_out = false;

    if (has_a && has_b) {
        uint32_t ua = (uint32_t)ca;
        uint32_t ub = (uint32_t)cb;
        uint32_t prod_u = 0u;
        bool ovf = false;
        if (is_s) {
            int64_t p = (int64_t)(int32_t)ua * (int64_t)(int32_t)ub;
            ovf = (p < (int64_t)INT32_MIN || p > (int64_t)INT32_MAX);
            prod_u = (uint32_t)(int32_t)p;
        } else {
            uint64_t p = (uint64_t)ua * (uint64_t)ub;
            ovf = (p > (uint64_t)UINT32_MAX);
            prod_u = (uint32_t)p;
        }
        pir_lower_emit_un(mod, fn, blk, out, PIR_OP_CONST, t32,
                          pir_op_imm_i((uint64_t)prod_u, false, t32), ln, lc, r0);
        if (r1 != PIR_INVALID_ID) {
            pir_lower_emit_un(mod, fn, blk, out, PIR_OP_CONST, t8,
                              pir_op_imm_i(ovf ? 1u : 0u, false, t8), ln, lc, r1);
        }
        if (ovf_zero_out && !ovf) *ovf_zero_out = true;
        return true;
    }

    PirOperand x = has_b ? a : b;
    uint32_t uc  = (uint32_t)(has_b ? cb : ca);
    x.has_explicit_type = false;

    if (uc == 0u) {
        pir_lower_emit_un(mod, fn, blk, out, PIR_OP_CONST, t32,
                          pir_op_imm_i(0u, false, t32), ln, lc, r0);
        if (r1 != PIR_INVALID_ID) {
            pir_lower_emit_un(mod, fn, blk, out, PIR_OP_CONST, t8,
                              pir_op_imm_i(0u, false, t8), ln, lc, r1);
        }
        if (ovf_zero_out) *ovf_zero_out = true;
        return true;
    }
    if (uc == 1u) {
        PirOpcode cop = (x.kind == PIR_OPER_VAL) ? PIR_OP_COPY : PIR_OP_CONST;
        pir_lower_emit_un(mod, fn, blk, out, cop, t32, x, ln, lc, r0);
        if (r1 != PIR_INVALID_ID) {
            pir_lower_emit_un(mod, fn, blk, out, PIR_OP_CONST, t8,
                              pir_op_imm_i(0u, false, t8), ln, lc, r1);
        }
        if (ovf_zero_out) *ovf_zero_out = true;
        return true;
    }

    if (is_s) {
        int32_t sc = (int32_t)uc;
        if (sc == -1) {
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, t32, 0u,
                               pir_op_imm_i(0u, false, t32), x, ln, lc, r0);
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_EQ, t32, 0u,
                               x, legalize_imm_i32_s(INT32_MIN, t32), ln, lc, r1);
            return true;
        }
        if (sc > 0 && ((uc & (uc - 1u)) == 0u)) {
            uint32_t k = 0u;
            while ((uc >> k) > 1u) k++;
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHL, t32, 0u,
                               x, pir_op_imm_i((uint64_t)k, false, t32), ln, lc, r0);
            PirValueId back = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SAR, t32, 0u,
                                                 pir_op_val(r0, t32),
                                                 pir_op_imm_i((uint64_t)k, false, t32),
                                                 ln, lc, PIR_INVALID_ID);
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, t32, 0u,
                               pir_op_val(back, t32), x, ln, lc, r1);
            return true;
        }
        /* General non-zero signed constant: exact [min_x, max_x] unsigned range check. */
        int32_t min_x, max_x;
        if (sc > 0) {
            min_x = (int32_t)((int64_t)INT32_MIN / (int64_t)sc);
            max_x = (int32_t)((int64_t)INT32_MAX / (int64_t)sc);
        } else {
            min_x = (int32_t)((int64_t)INT32_MAX / (int64_t)sc);
            max_x = (int32_t)((int64_t)INT32_MIN / (int64_t)sc);
        }
        uint32_t span = (uint32_t)((int64_t)max_x - (int64_t)min_x);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, t32, 0u,
                           x, legalize_imm_i32_s(sc, t32), ln, lc, r0);
        PirOperand shifted = x;
        if (min_x != 0) {
            PirValueId d = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, t32, 0u,
                                              x, legalize_imm_i32_s(min_x, t32),
                                              ln, lc, PIR_INVALID_ID);
            shifted = pir_op_val(d, t32);
        }
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_GT_U, t32, 0u,
                           shifted, pir_op_imm_i((uint64_t)span, false, t32), ln, lc, r1);
        return true;
    }

    /* Unsigned constant C >= 2. */
    if ((uc & (uc - 1u)) == 0u) {
        uint32_t k = 0u;
        while ((uc >> k) > 1u) k++;
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHL, t32, 0u,
                           x, pir_op_imm_i((uint64_t)k, false, t32), ln, lc, r0);
        PirValueId hi = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, t32, 0u,
                                           x, pir_op_imm_i((uint64_t)(32u - k), false, t32),
                                           ln, lc, PIR_INVALID_ID);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, t32, 0u,
                           pir_op_val(hi, t32), pir_op_imm_i(0u, false, t32), ln, lc, r1);
        return true;
    }
    uint32_t max_x = UINT32_MAX / uc;
    pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, t32, 0u,
                       x, pir_op_imm_i((uint64_t)uc, false, t32), ln, lc, r0);
    pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_GT_U, t32, 0u,
                       x, pir_op_imm_i((uint64_t)max_x, false, t32), ln, lc, r1);
    return true;
}

/* Native-width (16/32/64-bit) widening multiply + overflow check without dead self-compare. */
static void emit_mul_ovf_same_width(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                    PirInstIdVec *out, const PirTargetSpec *target,
                                    PirType ty, uint32_t bits, bool is_s,
                                    PirOperand a, PirOperand b,
                                    PirValueId r0, PirValueId r1,
                                    uint32_t ln, uint32_t lc) {
    PirValueId lo_id = r0;
    PirValueId hi_id = PIR_INVALID_ID;
    unsigned max_ib = (target && target->caps.max_int_bits > 0u)
                      ? (unsigned)target->caps.max_int_bits : 64u;
    if (target && target->caps.has_mul_wide && bits == max_ib) {
        PirInst mw = pir_make_inst(is_s ? PIR_OP_MUL_WIDE_S : PIR_OP_MUL_WIDE_U, ty, ln, lc);
        mw.operand_count = 2u;
        mw.operands      = pir_alloc_ops(mod, 2u);
        mw.operands[0]   = a;
        mw.operands[1]   = b;
        mw.results[0]    = (r0 != PIR_INVALID_ID)
                           ? r0 : pir_fn_new_val(mod, fn, "mlo", ty, blk, PIR_INVALID_ID, 0u);
        mw.results[1]    = pir_fn_new_val(mod, fn, "mhi", ty, blk, PIR_INVALID_ID, 1u);
        pir_fn_append_inst(fn, out, mw);
        lo_id = mw.results[0];
        hi_id = mw.results[1];
    } else {
        PirValueId hu = PIR_INVALID_ID;
        pir_lower_emit_schoolbook_mul_u(mod, fn, blk, out, ty, bits, a, b,
                                        r0, PIR_INVALID_ID, &lo_id, &hu, ln, lc);
        if (is_s) {
            PirValueId sa  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SAR, ty, 0u, a,
                                                pir_op_imm_i((uint64_t)(bits - 1u), false, ty),
                                                ln, lc, PIR_INVALID_ID);
            PirValueId sb  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SAR, ty, 0u, b,
                                                pir_op_imm_i((uint64_t)(bits - 1u), false, ty),
                                                ln, lc, PIR_INVALID_ID);
            PirValueId ca  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u,
                                                pir_op_val(sa, ty), b, ln, lc, PIR_INVALID_ID);
            PirValueId cb  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u,
                                                pir_op_val(sb, ty), a, ln, lc, PIR_INVALID_ID);
            PirValueId hs0 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u,
                                                pir_op_val(hu, ty), pir_op_val(ca, ty),
                                                ln, lc, PIR_INVALID_ID);
            hi_id = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u,
                                       pir_op_val(hs0, ty), pir_op_val(cb, ty),
                                       ln, lc, PIR_INVALID_ID);
        } else {
            hi_id = hu;
        }
    }
    if (is_s) {
        PirValueId sgn = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SAR, ty, 0u,
                                            pir_op_val(lo_id, ty),
                                            pir_op_imm_i((uint64_t)(bits - 1u), false, ty),
                                            ln, lc, PIR_INVALID_ID);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, ty, 0u,
                           pir_op_val(hi_id, ty), pir_op_val(sgn, ty), ln, lc, r1);
    } else {
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, ty, 0u,
                           pir_op_val(hi_id, ty), pir_op_imm_i(0u, false, ty), ln, lc, r1);
    }
}

static bool can_use_mul_ovf_s32_fastpath(const PirFunction *fn, const PirTargetSpec *target,
                                         const PirInst *inst) {
    if (!target || target->caps.has_mul_wide || target->ptr_bytes != 4u) return false;
    if (inst->ty.kind != PIR_TYPE_SCALAR || inst->ty.u.scalar != PIR_SCALAR_I32) return false;
    if (inst->operand_count != 2u) return false;
    bool is_s_mul = (inst->op == PIR_OP_MUL_OVF_S) ||
                    (inst->op == PIR_OP_MUL && (inst->flags & PIR_FLAG_TRAP_S) != 0u);
    if (!is_s_mul) return false;
    if (legalize_eval_const_int(fn, inst->operands[0], NULL) ||
        legalize_eval_const_int(fn, inst->operands[1], NULL)) {
        return false;
    }
    return true;
}

/* Non-constant mul_ovf_s.i32 / mul.i32 [trap_s] on !has_mul_wide 32-bit targets:
 * 16-bit fast path: if both operands fit in signed i16 (product in [-2^30, 2^30],
 * cannot overflow i32), compute single mul.i32 with ovf=0; else exact slow path. */
static void emit_mul_ovf_s32_fastpath(PirModule *mod, PirFunction *fn, PirBlockId b,
                                      uint32_t inst_pos, PirInstIdVec *out,
                                      const PirTargetSpec *target, const PirInst *copy,
                                      bool is_trap) {
    PirType t32 = pir_type_scalar(PIR_SCALAR_I32);
    PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
    PirType t8  = pir_type_scalar(PIR_SCALAR_I8);
    uint32_t ln = copy->src_line, lc = copy->loc_idx;

    PirValueId va_id = pir_lower_ensure_val(mod, fn, b, out, copy->operands[0], t32, ln, lc);
    PirValueId vb_id = pir_lower_ensure_val(mod, fn, b, out, copy->operands[1], t32, ln, lc);
    PirOperand va = pir_op_val(va_id, t32);
    PirOperand vb = pir_op_val(vb_id, t32);

    PirValueId ta = pir_lower_emit_un(mod, fn, b, out, PIR_OP_TRUNC, t16, va, ln, lc, PIR_INVALID_ID);
    PirValueId sa = pir_lower_emit_un(mod, fn, b, out, PIR_OP_SEXT, t32, pir_op_val(ta, t16), ln, lc, PIR_INVALID_ID);
    PirValueId da = pir_lower_emit_bin(mod, fn, b, out, PIR_OP_XOR, t32, 0u, pir_op_val(sa, t32), va, ln, lc, PIR_INVALID_ID);

    PirValueId tb = pir_lower_emit_un(mod, fn, b, out, PIR_OP_TRUNC, t16, vb, ln, lc, PIR_INVALID_ID);
    PirValueId sb = pir_lower_emit_un(mod, fn, b, out, PIR_OP_SEXT, t32, pir_op_val(tb, t16), ln, lc, PIR_INVALID_ID);
    PirValueId db = pir_lower_emit_bin(mod, fn, b, out, PIR_OP_XOR, t32, 0u, pir_op_val(sb, t32), vb, ln, lc, PIR_INVALID_ID);

    PirValueId any_hi  = pir_lower_emit_bin(mod, fn, b, out, PIR_OP_OR, t32, 0u,
                                            pir_op_val(da, t32), pir_op_val(db, t32),
                                            ln, lc, PIR_INVALID_ID);
    PirValueId is_fast = pir_lower_emit_bin(mod, fn, b, out, PIR_OP_CMP_EQ, t32, 0u,
                                            pir_op_val(any_hi, t32), pir_op_imm_i(0u, false, t32),
                                            ln, lc, PIR_INVALID_ID);

    PirBlockId fast_blk = pir_fn_new_block(mod, fn, "mo_f", ln);
    PirBlockId slow_blk = pir_fn_new_block(mod, fn, "mo_s", ln);
    PirBlockId trap_blk = PIR_INVALID_ID;
    if (is_trap && !target->caps.has_trap_if) {
        trap_blk = pir_fn_new_block(mod, fn, "mo_t", ln);
    }
    PirBlockId cont_blk = pir_lower_split_block_tail(mod, fn, b, inst_pos + 1u, "mo_c", ln);

    PirValueId r0 = copy->results[0];
    PirValueId r1 = is_trap ? PIR_INVALID_ID : copy->results[1];
    uint32_t nparams = 0u;
    if (r0 != PIR_INVALID_ID) {
        fn->values.data[r0].def_block   = cont_blk;
        fn->values.data[r0].def_inst    = PIR_INVALID_ID;
        fn->values.data[r0].param_index = nparams++;
        PIR_VEC_PUSH(&fn->blocks.data[cont_blk].params, r0);
    }
    if (r1 != PIR_INVALID_ID) {
        fn->values.data[r1].def_block   = cont_blk;
        fn->values.data[r1].def_inst    = PIR_INVALID_ID;
        fn->values.data[r1].param_index = nparams++;
        PIR_VEC_PUSH(&fn->blocks.data[cont_blk].params, r1);
    }

    pir_lower_emit_br(mod, fn, out, pir_op_val(is_fast, t8), fast_blk, slow_blk, ln, lc);

    /* Fast path: single 32-bit multiply, guaranteed overflow-free. */
    PirInstIdVec *fout = &fn->blocks.data[fast_blk].insts;
    PirValueId f_lo = pir_lower_emit_bin(mod, fn, fast_blk, fout, PIR_OP_MUL, t32, 0u,
                                         va, vb, ln, lc, PIR_INVALID_ID);
    PirBranchTarget f_bt;
    memset(&f_bt, 0, sizeof(f_bt));
    f_bt.target = cont_blk;
    if (nparams > 0u) {
        f_bt.arg_count = nparams;
        f_bt.args      = pir_alloc_ops(mod, nparams);
        uint32_t ai = 0u;
        if (r0 != PIR_INVALID_ID) f_bt.args[ai++] = pir_op_val(f_lo, t32);
        if (r1 != PIR_INVALID_ID) f_bt.args[ai++] = pir_op_imm_i(0u, false, t8);
    }
    pir_lower_emit_jmp_target(fn, fout, f_bt, ln, lc);

    /* Slow path: exact 32x32->64 signed schoolbook multiply + hi != (lo >>s 31) check. */
    PirInstIdVec *sout = &fn->blocks.data[slow_blk].insts;
    PirValueId s_lo = pir_fn_new_val(mod, fn, "msl", t32, slow_blk, PIR_INVALID_ID, 0u);
    PirValueId s_ov = pir_fn_new_val(mod, fn, "mso", t8, slow_blk, PIR_INVALID_ID, 0u);
    emit_mul_ovf_same_width(mod, fn, slow_blk, sout, target, t32, 32u, true,
                            va, vb, s_lo, s_ov, ln, lc);

    PirBranchTarget s_bt;
    memset(&s_bt, 0, sizeof(s_bt));
    s_bt.target = cont_blk;
    if (nparams > 0u) {
        s_bt.arg_count = nparams;
        s_bt.args      = pir_alloc_ops(mod, nparams);
        uint32_t ai = 0u;
        if (r0 != PIR_INVALID_ID) s_bt.args[ai++] = pir_op_val(s_lo, t32);
        if (r1 != PIR_INVALID_ID) s_bt.args[ai++] = pir_op_val(s_ov, t8);
    }
    if (is_trap) {
        if (target->caps.has_trap_if) {
            PirInst tif = pir_make_inst(PIR_OP_TRAP_IF, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
            tif.operand_count = 1u;
            tif.operands      = pir_alloc_ops(mod, 1u);
            tif.operands[0]   = pir_op_val(s_ov, t8);
            pir_fn_append_inst(fn, sout, tif);
            pir_lower_emit_jmp_target(fn, sout, s_bt, ln, lc);
        } else {
            PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
            pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);
            PirBranchTarget t_bt;
            memset(&t_bt, 0, sizeof(t_bt));
            t_bt.target = trap_blk;
            pir_lower_emit_br_targets(mod, fn, sout, pir_op_val(s_ov, t8), t_bt, s_bt, ln, lc);
        }
    } else {
        pir_lower_emit_jmp_target(fn, sout, s_bt, ln, lc);
    }
}

static void expand_ovf_or_carry(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                                const PirTargetSpec *target, const PirInst *inst,
                                bool *ovf_zero_out) {
    PirType ty = inst->ty;
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);
    unsigned bits = pir_scalar_bits(ty.u.scalar, 8u);
    unsigned max_ib = (target && target->caps.max_int_bits > 0u)
                      ? (unsigned)target->caps.max_int_bits : 64u;
    uint32_t ln = inst->src_line, lc = inst->loc_idx;
    PirOperand a = inst->operands[0], b = inst->operands[1];
    PirValueId r0 = inst->results[0], r1 = inst->results[1];

    if (ovf_zero_out) *ovf_zero_out = false;

    if (inst->op == PIR_OP_ADD_OVF_U) {
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, a, b, ln, lc, r0);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(r0, ty), a, ln, lc, r1);
    } else if (inst->op == PIR_OP_SUB_OVF_U) {
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, a, b, ln, lc, r0);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, a, b, ln, lc, r1);
    } else if (inst->op == PIR_OP_ADD_OVF_S) {
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, a, b, ln, lc, r0);
        PirValueId t1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, pir_op_val(r0, ty), a, ln, lc, PIR_INVALID_ID);
        PirValueId t2 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, pir_op_val(r0, ty), b, ln, lc, PIR_INVALID_ID);
        PirValueId t3 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(t1, ty), pir_op_val(t2, ty), ln, lc, PIR_INVALID_ID);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty, 0u, pir_op_val(t3, ty), pir_op_imm_i(0u, false, ty), ln, lc, r1);
    } else if (inst->op == PIR_OP_SUB_OVF_S) {
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, a, b, ln, lc, r0);
        PirValueId t1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, a, b, ln, lc, PIR_INVALID_ID);
        PirValueId t2 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, a, pir_op_val(r0, ty), ln, lc, PIR_INVALID_ID);
        PirValueId t3 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(t1, ty), pir_op_val(t2, ty), ln, lc, PIR_INVALID_ID);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty, 0u, pir_op_val(t3, ty), pir_op_imm_i(0u, false, ty), ln, lc, r1);
    } else if (inst->op == PIR_OP_MUL_OVF_U || inst->op == PIR_OP_MUL_OVF_S) {
        bool is_s = (inst->op == PIR_OP_MUL_OVF_S);
        if (bits == 32u &&
            try_expand_mul_ovf_const_i32(mod, fn, blk, out, is_s, a, b, r0, r1, ln, lc, ovf_zero_out)) {
            return;
        }
        if (bits < max_ib && bits < 64u) {
            PirType wty = pir_type_scalar(bits == 8u ? PIR_SCALAR_I16 : (bits == 16u ? PIR_SCALAR_I32 : PIR_SCALAR_I64));
            PirOpcode ext = is_s ? PIR_OP_SEXT : PIR_OP_ZEXT;
            PirOperand va = pir_op_val(pir_lower_ensure_val(mod, fn, blk, out, a, a.type, ln, lc), a.type);
            PirOperand vb = pir_op_val(pir_lower_ensure_val(mod, fn, blk, out, b, b.type, ln, lc), b.type);
            PirValueId wa = pir_lower_emit_un(mod, fn, blk, out, ext, wty, va, ln, lc, PIR_INVALID_ID);
            PirValueId wb = pir_lower_emit_un(mod, fn, blk, out, ext, wty, vb, ln, lc, PIR_INVALID_ID);
            PirValueId wp = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, wty, 0u, pir_op_val(wa, wty), pir_op_val(wb, wty), ln, lc, PIR_INVALID_ID);
            pir_lower_emit_un(mod, fn, blk, out, PIR_OP_TRUNC, ty, pir_op_val(wp, wty), ln, lc, r0);
            if (is_s) {
                PirValueId back = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_SEXT, wty, pir_op_val(r0, ty), ln, lc, PIR_INVALID_ID);
                pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, wty, 0u, pir_op_val(wp, wty), pir_op_val(back, wty), ln, lc, r1);
            } else {
                PirValueId hi = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, wty, 0u, pir_op_val(wp, wty), pir_op_imm_i(bits, false, wty), ln, lc, PIR_INVALID_ID);
                pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, wty, 0u, pir_op_val(hi, wty), pir_op_imm_i(0u, false, wty), ln, lc, r1);
            }
        } else {
            emit_mul_ovf_same_width(mod, fn, blk, out, target, ty, bits, is_s,
                                    a, b, r0, r1, ln, lc);
        }
    } else if (inst->op == PIR_OP_ADD_CARRY || inst->op == PIR_OP_SUB_BORROW) {
        PirValueId c_bit = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, t8, 0u, inst->operands[2], pir_op_imm_i(1u, false, t8), ln, lc, PIR_INVALID_ID);
        PirOperand c_ext = (bits == 8u) ? pir_op_val(c_bit, t8)
                                        : pir_op_val(pir_lower_emit_un(mod, fn, blk, out, PIR_OP_ZEXT, ty, pir_op_val(c_bit, t8), ln, lc, PIR_INVALID_ID), ty);
        if (inst->op == PIR_OP_ADD_CARRY) {
            PirValueId s1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, a, b, ln, lc, PIR_INVALID_ID);
            PirValueId o1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(s1, ty), a, ln, lc, PIR_INVALID_ID);
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(s1, ty), c_ext, ln, lc, r0);
            PirValueId o2 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(r0, ty), pir_op_val(s1, ty), ln, lc, PIR_INVALID_ID);
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_OR, t8, 0u, pir_op_val(o1, t8), pir_op_val(o2, t8), ln, lc, r1);
        } else {
            PirValueId o1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, a, b, ln, lc, PIR_INVALID_ID);
            PirValueId d1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, a, b, ln, lc, PIR_INVALID_ID);
            PirValueId o2 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(d1, ty), c_ext, ln, lc, PIR_INVALID_ID);
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, pir_op_val(d1, ty), c_ext, ln, lc, r0);
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_OR, t8, 0u, pir_op_val(o1, t8), pir_op_val(o2, t8), ln, lc, r1);
        }
    }
}

/* =========================================================================
 * Switch (Point & Inclusive Range) -> Coalesced Ranges & 2-Way Balanced BST
 * ========================================================================= */

typedef struct {
    uint64_t        lo;
    uint64_t        hi;
    PirBranchTarget target;
} SwitchInterval;

static int cmp_switch_interval(const void *a, const void *b) {
    uint64_t la = ((const SwitchInterval *)a)->lo;
    uint64_t lb = ((const SwitchInterval *)b)->lo;
    return (la < lb) ? -1 : (la > lb ? 1 : 0);
}

static PirBranchTarget clone_branch_target(PirModule *mod, PirBranchTarget bt) {
    if (bt.arg_count > 0u && bt.args) {
        PirOperand *cp = pir_alloc_ops(mod, bt.arg_count);
        memcpy(cp, bt.args, bt.arg_count * sizeof(PirOperand));
        bt.args = cp;
    }
    return bt;
}

static PirValueId emit_interval_match(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                                      PirInstIdVec *out, PirType ty, PirOperand val,
                                      const SwitchInterval *r, uint64_t known_lo, uint64_t known_hi,
                                      uint32_t ln, uint32_t lc) {
    if (r->lo == r->hi) {
        return pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_EQ, ty, 0u,
                                  val, pir_op_imm_i(r->lo, false, ty), ln, lc, PIR_INVALID_ID);
    }
    if (r->lo == known_lo) {
        return pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_LE_U, ty, 0u,
                                  val, pir_op_imm_i(r->hi, false, ty), ln, lc, PIR_INVALID_ID);
    }
    if (r->hi == known_hi) {
        return pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_GE_U, ty, 0u,
                                  val, pir_op_imm_i(r->lo, false, ty), ln, lc, PIR_INVALID_ID);
    }
    PirValueId diff = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_SUB, ty, 0u,
                                         val, pir_op_imm_i(r->lo, false, ty), ln, lc, PIR_INVALID_ID);
    PirOperand span = pir_op_imm_i(r->hi - r->lo, false, ty);
    return pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_LE_U, ty, 0u,
                              pir_op_val(diff, ty), span, ln, lc, PIR_INVALID_ID);
}

typedef struct {
    PirBranchTarget bt;
    uint64_t        mask;
    uint64_t        single_val;
    uint32_t        iv_cnt;
    uint32_t        case_cnt;
} SwitchBitTarget;

static unsigned switch_bittest_word_bits(const PirTargetSpec *target) {
    if (!target) return 0u;
    if (target->ptr_bytes >= 8u && target->caps.max_int_bits >= 64u) return 64u;
    if (target->ptr_bytes >= 4u && target->caps.max_int_bits >= 32u) return 32u;
    /* Enable 16-bit bit-tests only on 16-bit ISAs with fast variable shifts (e.g. PIC24/8086),
     * skipping 8-bit/1-bit-shift MCUs like AVR/MSP430/Z80/6502/8051/STM8/PIC16/PIC18. */
    if (target->caps.max_int_bits >= 16u && target->caps.has_hw_rot) return 16u;
    return 0u;
}

static PirType switch_bittest_type(unsigned word_bits, unsigned sw_bits, uint64_t span,
                                   unsigned *out_bt_bits) {
    if (word_bits <= 16u) {
        *out_bt_bits = 16u;
        return pir_type_scalar(PIR_SCALAR_I16);
    }
    if (span >= 32u || sw_bits == 64u) {
        *out_bt_bits = 64u;
        return pir_type_scalar(PIR_SCALAR_I64);
    }
    *out_bt_bits = 32u;
    return pir_type_scalar(PIR_SCALAR_I32);
}

/* Lower a compact sub-range of sorted switch intervals (<=4 distinct targets, >=3 cases,
 * span < word_bits on 16/32/64-bit targets with fast variable shifts) to a range check +
 * bitmask shift test:
 *   off = val - min_v; if (off <= span) { if (((mask >> off) & 1) != 0) goto target; ... } */
static bool try_emit_switch_bittest(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                                    PirInstIdVec *cur_out, PirType ty, PirOperand val,
                                    const SwitchInterval *ivs, int lo, int hi,
                                    uint64_t known_lo, uint64_t known_hi,
                                    PirBranchTarget def_bt, const PirTargetSpec *target,
                                    uint32_t ln, uint32_t lc) {
    if (!target || hi <= lo || ty.kind != PIR_TYPE_SCALAR) return false;
    unsigned word_bits = switch_bittest_word_bits(target);
    if (word_bits == 0u) return false;

    unsigned sw_bits = pir_scalar_bits(ty.u.scalar, target->ptr_bytes);
    if (sw_bits == 0u || sw_bits > word_bits) return false;

    uint64_t min_v = ivs[lo].lo;
    uint64_t max_v = ivs[hi].hi;
    if (max_v < min_v) return false;
    uint64_t span = max_v - min_v;
    if (span >= (uint64_t)word_bits) return false;

    SwitchBitTarget tgts[4];
    uint32_t nt = 0u;
    uint32_t total_cases = 0u;
    uint64_t covered_mask = 0u;

    for (int k = lo; k <= hi; ++k) {
        uint32_t u = nt;
        for (uint32_t i = 0u; i < nt; ++i) {
            if (pir_branch_target_equal(&tgts[i].bt, &ivs[k].target)) {
                u = i;
                break;
            }
        }
        if (u == nt) {
            if (nt >= 4u) return false;
            tgts[nt].bt         = ivs[k].target;
            tgts[nt].mask       = 0u;
            tgts[nt].single_val = ivs[k].lo;
            tgts[nt].iv_cnt     = 0u;
            tgts[nt].case_cnt   = 0u;
            nt++;
        }
        tgts[u].iv_cnt++;
        for (uint64_t v = ivs[k].lo; ; ++v) {
            uint64_t bit = UINT64_C(1) << (unsigned)(v - min_v);
            tgts[u].mask |= bit;
            covered_mask |= bit;
            tgts[u].case_cnt++;
            total_cases++;
            if (v == ivs[k].hi) break;
        }
    }

    if (nt == 0u || total_cases < 3u) return false;
    bool any_multi_iv = false;
    for (uint32_t u = 0u; u < nt; ++u) {
        if (tgts[u].iv_cnt >= 2u) { any_multi_iv = true; break; }
    }
    if (!any_multi_iv) return false;

    uint64_t full_mask = (span == 63u) ? UINT64_MAX : ((UINT64_C(1) << (unsigned)(span + 1u)) - 1u);
    bool all_covered = (covered_mask == full_mask);
    bool need_rng    = !(known_lo >= min_v && known_hi <= max_v);
    uint32_t niv_sub = (uint32_t)(hi - lo + 1);
    uint32_t bt_branches = (need_rng ? 1u : 0u) + (all_covered ? (nt - 1u) : nt);
    if (bt_branches >= niv_sub) return false;

    /* Deterministically order targets by descending interval count, then case count. */
    for (uint32_t i = 1u; i < nt; ++i) {
        SwitchBitTarget key = tgts[i];
        uint32_t j = i;
        while (j > 0u &&
               (tgts[j - 1u].iv_cnt < key.iv_cnt ||
                (tgts[j - 1u].iv_cnt == key.iv_cnt && tgts[j - 1u].case_cnt < key.case_cnt))) {
            tgts[j] = tgts[j - 1u];
            j--;
        }
        tgts[j] = key;
    }

    PirInstIdVec *out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
    PirOperand off_op = val;
    if (min_v != 0u) {
        PirValueId d = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_SUB, ty, 0u,
                                          val, pir_op_imm_i(min_v, false, ty),
                                          ln, lc, PIR_INVALID_ID);
        off_op = pir_op_val(d, ty);
    }

    PirBlockId cur_blk = blk_id;
    PirInstIdVec *cur_vec = cur_out;
    if (need_rng) {
        PirBlockId test_blk = pir_fn_new_block(mod, fn, "sw_bt", ln);
        out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
        PirValueId in_rng = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_LE_U, ty, 0u,
                                               off_op, pir_op_imm_i(span, false, ty),
                                               ln, lc, PIR_INVALID_ID);
        PirBranchTarget test_bt;
        memset(&test_bt, 0, sizeof(test_bt));
        test_bt.target = test_blk;
        pir_lower_emit_br_targets(mod, fn, out,
                                  pir_op_val(in_rng, pir_type_scalar(PIR_SCALAR_I8)),
                                  test_bt, clone_branch_target(mod, def_bt), ln, lc);
        cur_blk = test_blk;
        cur_vec = NULL;
    }

    unsigned bt_bits = 32u;
    PirType bt_ty = switch_bittest_type(word_bits, sw_bits, span, &bt_bits);
    PirOperand off_w = off_op;
    if (bt_bits > sw_bits) {
        PirInstIdVec *vec = cur_vec ? cur_vec : &fn->blocks.data[cur_blk].insts;
        PirValueId ov = pir_lower_ensure_val(mod, fn, cur_blk, vec, off_op, ty, ln, lc);
        PirValueId ext = pir_lower_emit_un(mod, fn, cur_blk, vec, PIR_OP_ZEXT, bt_ty,
                                           pir_op_val(ov, ty), ln, lc, PIR_INVALID_ID);
        off_w = pir_op_val(ext, bt_ty);
    }

    for (uint32_t u = 0u; u < nt; ++u) {
        if (u + 1u == nt && all_covered) {
            PirInstIdVec *vec = cur_vec ? cur_vec : &fn->blocks.data[cur_blk].insts;
            pir_lower_emit_jmp_target(fn, vec, clone_branch_target(mod, tgts[u].bt), ln, lc);
            break;
        }
        PirBlockId next_blk = PIR_INVALID_ID;
        PirBranchTarget false_bt;
        if (u + 1u < nt) {
            next_blk = pir_fn_new_block(mod, fn, "sw_bn", ln);
            memset(&false_bt, 0, sizeof(false_bt));
            false_bt.target = next_blk;
        } else {
            false_bt = clone_branch_target(mod, def_bt);
        }
        PirInstIdVec *vec = cur_vec ? cur_vec : &fn->blocks.data[cur_blk].insts;
        PirValueId hit;
        if (tgts[u].case_cnt == 1u) {
            hit = pir_lower_emit_bin(mod, fn, cur_blk, vec, PIR_OP_CMP_EQ, ty, 0u,
                                     val, pir_op_imm_i(tgts[u].single_val, false, ty),
                                     ln, lc, PIR_INVALID_ID);
        } else {
            PirValueId sh = pir_lower_emit_bin(mod, fn, cur_blk, vec, PIR_OP_SHR, bt_ty, 0u,
                                               pir_op_imm_i(tgts[u].mask, false, bt_ty),
                                               off_w, ln, lc, PIR_INVALID_ID);
            PirValueId bit = pir_lower_emit_bin(mod, fn, cur_blk, vec, PIR_OP_AND, bt_ty, 0u,
                                                pir_op_val(sh, bt_ty),
                                                pir_op_imm_i(1u, false, bt_ty),
                                                ln, lc, PIR_INVALID_ID);
            hit = pir_lower_emit_bin(mod, fn, cur_blk, vec, PIR_OP_CMP_NE, bt_ty, 0u,
                                     pir_op_val(bit, bt_ty),
                                     pir_op_imm_i(0u, false, bt_ty),
                                     ln, lc, PIR_INVALID_ID);
        }
        pir_lower_emit_br_targets(mod, fn, vec,
                                  pir_op_val(hit, pir_type_scalar(PIR_SCALAR_I8)),
                                  clone_branch_target(mod, tgts[u].bt), false_bt, ln, lc);
        if (u + 1u < nt) {
            cur_blk = next_blk;
            cur_vec = NULL;
        }
    }
    return true;
}

static void emit_switch_node(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                             PirInstIdVec *cur_out, PirType ty, PirOperand val,
                             const SwitchInterval *ivs, int lo, int hi,
                             uint64_t known_lo, uint64_t known_hi,
                             PirBranchTarget def_bt, const PirTargetSpec *target,
                             uint32_t ln, uint32_t lc);

/* When a switch subtree cannot lower as a single whole-range bit-test (e.g. >4 targets or
 * sparse outliers outside word_bits), peel a dominant destination target owning >=3 disjoint
 * intervals within a window of span < word_bits into one O(1) bit-test, then lower the rest. */
static bool try_peel_switch_bittest(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                                    PirInstIdVec *cur_out, PirType ty, PirOperand val,
                                    const SwitchInterval *ivs, int lo, int hi,
                                    uint64_t known_lo, uint64_t known_hi,
                                    PirBranchTarget def_bt, const PirTargetSpec *target,
                                    uint32_t ln, uint32_t lc) {
    if (!target || ty.kind != PIR_TYPE_SCALAR) return false;
    int niv = hi - lo + 1;
    if (niv < 4 || niv > 64) return false;

    unsigned word_bits = switch_bittest_word_bits(target);
    if (word_bits == 0u) return false;
    unsigned sw_bits = pir_scalar_bits(ty.u.scalar, target->ptr_bytes);
    if (sw_bits == 0u || sw_bits > word_bits) return false;

    uint32_t best_iv_cnt   = 0u;
    uint32_t best_case_cnt = 0u;
    uint64_t best_min      = 0u;
    uint64_t best_max      = 0u;
    uint64_t best_mask     = 0u;
    int      best_start    = -1;
    int      best_end      = -1;
    PirBranchTarget best_bt;
    memset(&best_bt, 0, sizeof(best_bt));

    for (int i = lo; i <= hi; ++i) {
        /* Only evaluate each distinct PirBranchTarget once (at its first occurrence). */
        bool seen = false;
        for (int p = lo; p < i; ++p) {
            if (pir_branch_target_equal(&ivs[p].target, &ivs[i].target)) {
                seen = true;
                break;
            }
        }
        if (seen) continue;

        int idxs[64];
        int cnt = 0;
        for (int k = i; k <= hi; ++k) {
            if (pir_branch_target_equal(&ivs[k].target, &ivs[i].target)) {
                idxs[cnt++] = k;
            }
        }
        if (cnt < 3) continue;

        /* Sliding window over this target's sorted intervals with span < word_bits. */
        int right = 0;
        for (int left = 0; left < cnt; ++left) {
            uint64_t w_lo = ivs[idxs[left]].lo;
            if (right < left) right = left;
            while (right + 1 < cnt &&
                   ivs[idxs[right + 1]].hi >= w_lo &&
                   (ivs[idxs[right + 1]].hi - w_lo) < (uint64_t)word_bits) {
                right++;
            }
            if (ivs[idxs[right]].hi < w_lo ||
                (ivs[idxs[right]].hi - w_lo) >= (uint64_t)word_bits) {
                continue;
            }
            uint32_t w_ivs = (uint32_t)(right - left + 1);
            if (w_ivs < 3u || (int)w_ivs >= niv) continue;

            uint64_t w_hi = ivs[idxs[right]].hi;
            uint64_t w_span = w_hi - w_lo;
            uint32_t w_cases = 0u;
            uint64_t w_mask = 0u;
            for (int m = left; m <= right; ++m) {
                const SwitchInterval *iv = &ivs[idxs[m]];
                for (uint64_t v = iv->lo; ; ++v) {
                    w_mask |= UINT64_C(1) << (unsigned)(v - w_lo);
                    w_cases++;
                    if (v == iv->hi) break;
                }
            }
            bool better = false;
            if (w_ivs > best_iv_cnt) {
                better = true;
            } else if (w_ivs == best_iv_cnt) {
                if (w_cases > best_case_cnt) {
                    better = true;
                } else if (w_cases == best_case_cnt && w_span < (best_max - best_min)) {
                    better = true;
                }
            }
            if (better) {
                best_iv_cnt   = w_ivs;
                best_case_cnt = w_cases;
                best_min      = w_lo;
                best_max      = w_hi;
                best_mask     = w_mask;
                best_start    = idxs[left];
                best_end      = idxs[right];
                best_bt       = ivs[i].target;
            }
        }
    }

    if (best_iv_cnt < 3u) return false;

    uint64_t span = best_max - best_min;
    bool need_rng = !(known_lo >= best_min && known_hi <= best_max);

    PirBlockId rest_blk = pir_fn_new_block(mod, fn, "sw_br", ln);
    PirBranchTarget rest_bt;
    memset(&rest_bt, 0, sizeof(rest_bt));
    rest_bt.target = rest_blk;

    PirInstIdVec *out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
    PirOperand off_op = val;
    if (best_min != 0u) {
        PirValueId d = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_SUB, ty, 0u,
                                          val, pir_op_imm_i(best_min, false, ty),
                                          ln, lc, PIR_INVALID_ID);
        off_op = pir_op_val(d, ty);
    }

    PirBlockId cur_blk = blk_id;
    PirInstIdVec *cur_vec = cur_out;
    if (need_rng) {
        PirBlockId test_blk = pir_fn_new_block(mod, fn, "sw_bt", ln);
        out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
        PirValueId in_rng = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_LE_U, ty, 0u,
                                               off_op, pir_op_imm_i(span, false, ty),
                                               ln, lc, PIR_INVALID_ID);
        PirBranchTarget test_bt;
        memset(&test_bt, 0, sizeof(test_bt));
        test_bt.target = test_blk;
        pir_lower_emit_br_targets(mod, fn, out,
                                  pir_op_val(in_rng, pir_type_scalar(PIR_SCALAR_I8)),
                                  test_bt, rest_bt, ln, lc);
        cur_blk = test_blk;
        cur_vec = NULL;
    }

    unsigned bt_bits = 32u;
    PirType bt_ty = switch_bittest_type(word_bits, sw_bits, span, &bt_bits);
    PirInstIdVec *vec = cur_vec ? cur_vec : &fn->blocks.data[cur_blk].insts;
    PirOperand off_w = off_op;
    if (bt_bits > sw_bits) {
        PirValueId ov = pir_lower_ensure_val(mod, fn, cur_blk, vec, off_op, ty, ln, lc);
        PirValueId ext = pir_lower_emit_un(mod, fn, cur_blk, vec, PIR_OP_ZEXT, bt_ty,
                                           pir_op_val(ov, ty), ln, lc, PIR_INVALID_ID);
        off_w = pir_op_val(ext, bt_ty);
    }
    PirValueId sh = pir_lower_emit_bin(mod, fn, cur_blk, vec, PIR_OP_SHR, bt_ty, 0u,
                                       pir_op_imm_i(best_mask, false, bt_ty),
                                       off_w, ln, lc, PIR_INVALID_ID);
    PirValueId bit = pir_lower_emit_bin(mod, fn, cur_blk, vec, PIR_OP_AND, bt_ty, 0u,
                                        pir_op_val(sh, bt_ty),
                                        pir_op_imm_i(1u, false, bt_ty),
                                        ln, lc, PIR_INVALID_ID);
    PirValueId hit = pir_lower_emit_bin(mod, fn, cur_blk, vec, PIR_OP_CMP_NE, bt_ty, 0u,
                                        pir_op_val(bit, bt_ty),
                                        pir_op_imm_i(0u, false, bt_ty),
                                        ln, lc, PIR_INVALID_ID);
    pir_lower_emit_br_targets(mod, fn, vec,
                              pir_op_val(hit, pir_type_scalar(PIR_SCALAR_I8)),
                              clone_branch_target(mod, best_bt), rest_bt, ln, lc);

    SwitchInterval rest_ivs[64];
    int n_rest = 0;
    for (int k = lo; k <= hi; ++k) {
        if (k >= best_start && k <= best_end &&
            pir_branch_target_equal(&ivs[k].target, &best_bt)) {
            continue;
        }
        rest_ivs[n_rest++] = ivs[k];
    }
    emit_switch_node(mod, fn, rest_blk, NULL, ty, val, rest_ivs, 0, n_rest - 1,
                     known_lo, known_hi, def_bt, target, ln, lc);
    return true;
}

/* Pure 2-way binary split with tracked [known_lo, known_hi] unsigned bounds:
 *  - Compact multi-interval subtrees (<=3 targets, span < word_bits) lower via bit-test.
 *  - Internal nodes (>=4 intervals) emit a single `cmp.lt.u val, pivot; br` (1 cmp + 1 branch).
 *  - Small leaves (<=3 intervals) emit compact linear point/range checks (with known-bound elision).
 *  - Any 1-interval leaf covering [known_lo, known_hi] emits an unconditional jmp (0 compares). */
static void emit_switch_node(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                             PirInstIdVec *cur_out, PirType ty, PirOperand val,
                             const SwitchInterval *ivs, int lo, int hi,
                             uint64_t known_lo, uint64_t known_hi,
                             PirBranchTarget def_bt, const PirTargetSpec *target,
                             uint32_t ln, uint32_t lc) {
    PirInstIdVec *out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
    if (lo > hi) {
        pir_lower_emit_jmp_target(fn, out, clone_branch_target(mod, def_bt), ln, lc);
        return;
    }

    if (lo == hi) {
        const SwitchInterval *r = &ivs[lo];
        if (r->lo == known_lo && r->hi == known_hi) {
            pir_lower_emit_jmp_target(fn, out, clone_branch_target(mod, r->target), ln, lc);
            return;
        }
        PirValueId matched = emit_interval_match(mod, fn, blk_id, out, ty, val, r,
                                                 known_lo, known_hi, ln, lc);
        pir_lower_emit_br_targets(mod, fn, out,
                                  pir_op_val(matched, pir_type_scalar(PIR_SCALAR_I8)),
                                  clone_branch_target(mod, r->target),
                                  clone_branch_target(mod, def_bt), ln, lc);
        return;
    }

    if (try_emit_switch_bittest(mod, fn, blk_id, cur_out, ty, val, ivs, lo, hi,
                                known_lo, known_hi, def_bt, target, ln, lc)) {
        return;
    }

    if (try_peel_switch_bittest(mod, fn, blk_id, cur_out, ty, val, ivs, lo, hi,
                                known_lo, known_hi, def_bt, target, ln, lc)) {
        return;
    }

    if (hi - lo + 1 <= 3) {
        const SwitchInterval *r = &ivs[lo];
        PirBlockId next_blk = pir_fn_new_block(mod, fn, "sw_n", ln);
        out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
        PirValueId matched;
        uint64_t next_known_lo = known_lo;
        if (r->lo == known_lo && r->hi != UINT64_MAX && r->hi + 1u == ivs[lo + 1].lo) {
            uint64_t pivot = ivs[lo + 1].lo;
            matched = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_LT_U, ty, 0u,
                                         val, pir_op_imm_i(pivot, false, ty), ln, lc, PIR_INVALID_ID);
            next_known_lo = pivot;
        } else {
            matched = emit_interval_match(mod, fn, blk_id, out, ty, val, r,
                                          known_lo, known_hi, ln, lc);
            if (r->lo == known_lo && r->hi < known_hi) {
                next_known_lo = r->hi + 1u;
            }
        }
        PirBranchTarget next_bt;
        memset(&next_bt, 0, sizeof(next_bt));
        next_bt.target = next_blk;
        pir_lower_emit_br_targets(mod, fn, out,
                                  pir_op_val(matched, pir_type_scalar(PIR_SCALAR_I8)),
                                  clone_branch_target(mod, r->target), next_bt, ln, lc);

        emit_switch_node(mod, fn, next_blk, NULL, ty, val, ivs, lo + 1, hi,
                         next_known_lo, known_hi, def_bt, target, ln, lc);
        return;
    }

    int mid = lo + (hi - lo + 1) / 2; /* guaranteed lo < mid && mid <= hi */
    uint64_t pivot = ivs[mid].lo;     /* guaranteed pivot > ivs[mid-1].hi >= known_lo */
    PirBlockId left_blk  = pir_fn_new_block(mod, fn, "sw_l", ln);
    PirBlockId right_blk = pir_fn_new_block(mod, fn, "sw_r", ln);
    /* Re-fetch out if cur_out == NULL because pir_fn_new_block may realloc fn->blocks.data! */
    out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;

    PirValueId lt = pir_lower_emit_bin(mod, fn, blk_id, out, PIR_OP_CMP_LT_U, ty, 0u,
                                       val, pir_op_imm_i(pivot, false, ty), ln, lc, PIR_INVALID_ID);
    pir_lower_emit_br(mod, fn, out, pir_op_val(lt, pir_type_scalar(PIR_SCALAR_I8)),
                      left_blk, right_blk, ln, lc);

    emit_switch_node(mod, fn, left_blk,  NULL, ty, val, ivs, lo, mid - 1,
                     known_lo, pivot - 1u, def_bt, target, ln, lc);
    emit_switch_node(mod, fn, right_blk, NULL, ty, val, ivs, mid, hi,
                     pivot, known_hi, def_bt, target, ln, lc);
}

static bool switch_has_range(const PirInst *inst) {
    for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
        if (inst->switch_cases[k].is_range) return true;
    }
    return false;
}

static void switch_case_u64_bounds(const PirSwitchCase *sc, uint64_t mask,
                                   uint64_t *out_lo, uint64_t *out_hi) {
    uint64_t ulo = (sc->lo_neg ? (UINT64_C(0) - sc->lo_lo) : sc->lo_lo) & mask;
    uint64_t uhi = sc->is_range
                   ? ((sc->hi_neg ? (UINT64_C(0) - sc->hi_lo) : sc->hi_lo) & mask)
                   : ulo;
    *out_lo = ulo;
    *out_hi = uhi;
}

/* Build sorted, disjoint, coalesced non-default [lo, hi] intervals for a switch. */
static uint32_t build_switch_intervals(const PirInst *sw, uint64_t mask, SwitchInterval *ivs) {
    uint32_t nc = sw->switch_case_count;
    uint32_t niv = 0u;
    for (uint32_t k = 0u; k < nc; ++k) {
        const PirSwitchCase *sc = &sw->switch_cases[k];
        if (pir_branch_target_equal(&sc->target, &sw->targets[0])) continue;
        uint64_t ulo = 0u, uhi = 0u;
        switch_case_u64_bounds(sc, mask, &ulo, &uhi);
        if (!sc->is_range || !sc->is_signed_range || ulo <= uhi) {
            ivs[niv].lo = ulo; ivs[niv].hi = uhi; ivs[niv].target = sc->target; niv++;
        } else {
            /* Signed range (.range_s) crossing 0 splits cleanly into [ulo, mask] and [0, uhi]. */
            ivs[niv].lo = ulo; ivs[niv].hi = mask; ivs[niv].target = sc->target; niv++;
            ivs[niv].lo = 0u;  ivs[niv].hi = uhi;  ivs[niv].target = sc->target; niv++;
        }
    }
    if (niv <= 1u) return niv;
    qsort(ivs, niv, sizeof(SwitchInterval), cmp_switch_interval);
    uint32_t nr = 0u;
    for (uint32_t k = 0u; k < niv; ++k) {
        if (nr > 0u) {
            SwitchInterval *prev = &ivs[nr - 1u];
            if (ivs[k].lo <= prev->hi) continue;
            if (prev->hi != UINT64_MAX && ivs[k].lo == prev->hi + 1u &&
                pir_branch_target_equal(&prev->target, &ivs[k].target)) {
                prev->hi = ivs[k].hi;
                continue;
            }
        }
        ivs[nr++] = ivs[k];
    }
    return nr;
}

static void lower_switch_to_bst(PirModule *mod, PirFunction *fn, PirBlockId b,
                                PirInstIdVec *out, const PirInst *sw,
                                const PirTargetSpec *target) {
    uint32_t nc = sw->switch_case_count;
    unsigned bits = pir_scalar_bits(sw->ty.u.scalar, target->ptr_bytes);
    uint64_t mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    SwitchInterval *ivs = nc ? (SwitchInterval *)malloc((size_t)nc * 2u * sizeof(SwitchInterval)) : NULL;
    if (nc && !ivs) abort();
    uint32_t niv = build_switch_intervals(sw, mask, ivs);
    emit_switch_node(mod, fn, b, out, sw->ty, sw->operands[0],
                     ivs, 0, (int)niv - 1, 0u, mask, sw->targets[0], target,
                     sw->src_line, sw->loc_idx);
    free(ivs);
}

/* If a range switch expands to a target-scaled point cap and qualifies for a target jump table,
 * replace its case array with expanded point cases in-place and return true. */
static bool try_expand_range_switch_for_jtable(PirModule *mod, PirInst *sw,
                                               const PirTargetSpec *target) {
    unsigned bits = pir_scalar_bits(sw->ty.u.scalar, target->ptr_bytes);
    uint64_t mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t max_exp = (target->ptr_bytes >= 4u) ? 512u : 256u;
    uint64_t total = 0u;
    for (uint32_t k = 0u; k < sw->switch_case_count; ++k) {
        const PirSwitchCase *sc = &sw->switch_cases[k];
        if (pir_branch_target_equal(&sc->target, &sw->targets[0])) continue;
        if (!sc->is_range) {
            total += 1u;
        } else {
            uint64_t ulo = 0u, uhi = 0u;
            switch_case_u64_bounds(sc, mask, &ulo, &uhi);
            if (!sc->is_signed_range || ulo <= uhi) {
                if (uhi < ulo || (uhi - ulo) >= max_exp) return false;
                total += (uhi - ulo) + 1u;
            } else {
                if ((mask - ulo) >= max_exp || uhi >= max_exp) return false;
                total += (mask - ulo + 1u) + (uhi + 1u);
            }
        }
        if (total > max_exp) return false;
    }
    if (total < 4u) return false;

    PirSwitchCase *pts = (PirSwitchCase *)calloc((size_t)total, sizeof(PirSwitchCase));
    if (!pts) abort();
    uint32_t np = 0u;
    for (uint32_t k = 0u; k < sw->switch_case_count; ++k) {
        const PirSwitchCase *sc = &sw->switch_cases[k];
        if (pir_branch_target_equal(&sc->target, &sw->targets[0])) continue;
        if (!sc->is_range) {
            pts[np++] = *sc;
        } else {
            uint64_t ulo = 0u, uhi = 0u;
            switch_case_u64_bounds(sc, mask, &ulo, &uhi);
            uint64_t v = ulo;
            for (;;) {
                memset(&pts[np], 0, sizeof(PirSwitchCase));
                pts[np].lo_lo  = v;
                pts[np].target = sc->target;
                np++;
                if (v == uhi) break;
                v = (v + 1u) & mask;
            }
        }
    }

    PirInst probe = *sw;
    probe.switch_cases      = pts;
    probe.switch_case_count = np;
    PirSwitchPlan plan = pir_target_plan_switch(target, &probe);
    if (!plan.use_jtable) {
        free(pts);
        return false;
    }

    PirSwitchCase *arena_pts = PIR_ARENA_NEW_ARRAY(&mod->arena, PirSwitchCase, np);
    for (uint32_t i = 0u; i < np; ++i) {
        arena_pts[i] = pts[i];
        arena_pts[i].target = clone_branch_target(mod, pts[i].target);
    }
    free(pts);
    sw->switch_cases      = arena_pts;
    sw->switch_case_count = np;
    return true;
}

static bool inst_is_trap_arith(const PirInst *ins) {
    if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL) &&
        (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return true;
    }
    if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) &&
        (ins->flags & PIR_FLAG_TRAP) != 0u) {
        return true;
    }
    if ((ins->op == PIR_OP_FPTOSI || ins->op == PIR_OP_FPTOUI) &&
        (ins->flags & PIR_FLAG_TRAP) != 0u) {
        return true;
    }
    return false;
}

static void scalarize_vec_trap_arith(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                     PirInstIdVec *out, const PirInst *copy) {
    PirType dst_vty = copy->ty;
    PirType dst_ety = pir_type_scalar(pir_vec_elem_scalar(dst_vty.u.vec));
    uint32_t lanes  = pir_vec_lanes(dst_vty.u.vec);
    uint32_t ln = copy->src_line, lc = copy->loc_idx;
    PirValueId cur_vec = PIR_INVALID_ID;
    for (uint32_t l = 0u; l < lanes; ++l) {
        PirOperand lops[2];
        for (uint32_t k = 0u; k < copy->operand_count && k < 2u; ++k) {
            PirType op_vty = copy->operands[k].type;
            if (copy->operands[k].kind == PIR_OPER_VAL &&
                copy->operands[k].u.val < fn->values.len) {
                op_vty = fn->values.data[copy->operands[k].u.val].type;
            }
            PirType op_ety = pir_type_scalar(pir_vec_elem_scalar(op_vty.u.vec));
            PirInst ex = pir_make_inst(PIR_OP_EXTRACT, op_vty, ln, lc);
            ex.imm_u64 = l; ex.operand_count = 1u; ex.operands = pir_alloc_ops(mod, 1u);
            ex.operands[0] = copy->operands[k];
            ex.results[0]  = pir_fn_new_val(mod, fn, "vtx", op_ety, blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, ex);
            lops[k] = pir_op_val(ex.results[0], op_ety);
        }
        PirInst sc = pir_make_inst(copy->op, dst_ety, ln, lc);
        sc.flags         = copy->flags;
        sc.operand_count = copy->operand_count;
        sc.operands      = pir_alloc_ops(mod, copy->operand_count);
        for (uint32_t k = 0u; k < copy->operand_count; ++k) sc.operands[k] = lops[k];
        sc.results[0]    = pir_fn_new_val(mod, fn, "vtr", dst_ety, blk, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, out, sc);
        cur_vec = pir_lower_emit_vec_lane_build(mod, fn, blk, out, dst_vty, dst_ety,
                                                cur_vec, sc.results[0], l, lanes,
                                                copy->results[0], ln, lc);
    }
}

static bool emit_trap_on_cond(PirModule *mod, PirFunction *fn, PirBlockId b,
                              uint32_t tail_start, PirInstIdVec *out,
                              const PirTargetSpec *target, PirValueId cond_i8,
                              const char *trap_pfx, const char *cont_pfx,
                              uint32_t ln, uint32_t lc) {
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);
    if (target->caps.has_trap_if) {
        PirInst tif = pir_make_inst(PIR_OP_TRAP_IF, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
        tif.operand_count = 1u;
        tif.operands      = pir_alloc_ops(mod, 1u);
        tif.operands[0]   = pir_op_val(cond_i8, t8);
        pir_fn_append_inst(fn, out, tif);
        return false;
    }
    PirBlockId trap_blk = pir_fn_new_block(mod, fn, trap_pfx, ln);
    PirBlockId cont_blk = pir_lower_split_block_tail(mod, fn, b, tail_start, cont_pfx, ln);
    PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);
    pir_lower_emit_br(mod, fn, out, pir_op_val(cond_i8, t8), trap_blk, cont_blk, ln, lc);
    return true;
}

static bool inst_is_wide_for_target(const PirBackendCaps *c, PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR || c->max_int_bits == 0u) return false;
    return (c->max_int_bits < 64u && ty.u.scalar == PIR_SCALAR_I64) ||
           (c->max_int_bits < 32u && ty.u.scalar == PIR_SCALAR_I32);
}

static bool inst_is_ovf_or_trap_arith_to_lower(const PirTargetSpec *target,
                                               const PirInst *ins, bool defer_ovf) {
    const PirBackendCaps *c = &target->caps;
    bool is_op_wide = inst_is_wide_for_target(c, ins->ty);
    unsigned max_ib = (c->max_int_bits > 0u) ? (unsigned)c->max_int_bits : 64u;
    if ((!c->has_ovf_ops || is_op_wide) &&
        (ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_ADD_OVF_U ||
         ins->op == PIR_OP_SUB_OVF_S || ins->op == PIR_OP_SUB_OVF_U)) {
        return true;
    }
    if ((is_op_wide || (!defer_ovf && (!c->has_ovf_ops || !c->has_mul_wide))) &&
        (ins->op == PIR_OP_MUL_OVF_S || ins->op == PIR_OP_MUL_OVF_U)) {
        return true;
    }
    if (ins->ty.kind == PIR_TYPE_SCALAR &&
        (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL) &&
        (ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u &&
        (!c->has_trap_arith ||
         (!defer_ovf && !c->has_mul_wide && ins->op == PIR_OP_MUL &&
          pir_scalar_bits(ins->ty.u.scalar, target->ptr_bytes) == max_ib))) {
        return true;
    }
    return false;
}

static bool try_lower_ovf_or_trap_arith(PirModule *mod, PirFunction *fn, PirBlockId b,
                                        uint32_t j, PirInstIdVec *out,
                                        const PirTargetSpec *target, const PirInst *copy,
                                        bool defer_ovf, bool *split_out) {
    *split_out = false;
    if (!inst_is_ovf_or_trap_arith_to_lower(target, copy, defer_ovf)) {
        return false;
    }
    const PirBackendCaps *c = &target->caps;
    bool is_op_wide = inst_is_wide_for_target(c, copy->ty);
    uint32_t ln = copy->src_line, lc = copy->loc_idx;

    if (copy->op == PIR_OP_ADD_OVF_S || copy->op == PIR_OP_ADD_OVF_U ||
        copy->op == PIR_OP_SUB_OVF_S || copy->op == PIR_OP_SUB_OVF_U) {
        expand_ovf_or_carry(mod, fn, b, out, target, copy, NULL);
        return true;
    }
    if (copy->op == PIR_OP_MUL_OVF_S || copy->op == PIR_OP_MUL_OVF_U) {
        if (can_use_mul_ovf_s32_fastpath(fn, target, copy)) {
            emit_mul_ovf_s32_fastpath(mod, fn, b, j, out, target, copy, false);
            *split_out = true;
            return true;
        }
        expand_ovf_or_carry(mod, fn, b, out, target, copy, NULL);
        return true;
    }

    /* Scalar ADD/SUB/MUL with [trap_s] / [trap_u]. */
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);
    bool is_s = (copy->flags & PIR_FLAG_TRAP_S) != 0u;
    bool must_expand_ovf = is_op_wide ||
                           (!defer_ovf &&
                            (!c->has_ovf_ops ||
                             (!c->has_mul_wide && copy->op == PIR_OP_MUL)));
    if (must_expand_ovf && can_use_mul_ovf_s32_fastpath(fn, target, copy)) {
        emit_mul_ovf_s32_fastpath(mod, fn, b, j, out, target, copy, true);
        *split_out = true;
        return true;
    }
    PirOpcode ovf_op = (copy->op == PIR_OP_ADD)
                       ? (is_s ? PIR_OP_ADD_OVF_S : PIR_OP_ADD_OVF_U)
                       : (copy->op == PIR_OP_SUB)
                       ? (is_s ? PIR_OP_SUB_OVF_S : PIR_OP_SUB_OVF_U)
                       : (is_s ? PIR_OP_MUL_OVF_S : PIR_OP_MUL_OVF_U);
    PirValueId ovf = pir_fn_new_val(mod, fn, "tovf", t8, b, PIR_INVALID_ID, 0u);
    PirInst ov = *copy;
    ov.op         = ovf_op;
    ov.flags      = 0u;
    ov.results[0] = copy->results[0];
    ov.results[1] = ovf;
    bool ovf_zero = false;
    if (must_expand_ovf) {
        expand_ovf_or_carry(mod, fn, b, out, target, &ov, &ovf_zero);
    } else {
        pir_fn_append_inst(fn, out, ov);
    }
    if (!ovf_zero) {
        *split_out = emit_trap_on_cond(mod, fn, b, j + 1u, out, target, ovf,
                                       "ta_t", "ta_c", ln, lc);
    }
    return true;
}

static bool inst_needs_optional_legalize(const PirTargetSpec *target,
                                         const PirInst *ins, bool defer_ovf) {
    const PirBackendCaps *c = &target->caps;
    if (!c->has_trap_if && ins->op == PIR_OP_TRAP_IF) return true;
    if (inst_is_ovf_or_trap_arith_to_lower(target, ins, defer_ovf)) return true;
    bool is_op_wide = inst_is_wide_for_target(c, ins->ty);
    if ((!c->has_ovf_ops || !c->has_add_carry || is_op_wide) &&
        (ins->op == PIR_OP_ADD_CARRY || ins->op == PIR_OP_SUB_BORROW)) {
        return true;
    }
    if (!c->has_trap_arith && ins->ty.kind == PIR_TYPE_SCALAR &&
        (ins->flags & PIR_FLAG_TRAP) != 0u &&
        (ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR ||
         ins->op == PIR_OP_FPTOSI || ins->op == PIR_OP_FPTOUI)) {
        return true;
    }
    bool narrow_i64 = (c->max_int_bits > 0u && c->max_int_bits < 64u);
    bool is_op_i64  = (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64);
    if ((!c->has_mul_wide || (narrow_i64 && is_op_i64)) &&
        (ins->op == PIR_OP_MUL_WIDE_U || ins->op == PIR_OP_MUL_WIDE_S)) {
        return true;
    }
    if ((!c->has_bitops || is_op_wide) &&
        (ins->op == PIR_OP_CLZ || ins->op == PIR_OP_CTZ ||
         ins->op == PIR_OP_POPCNT || ins->op == PIR_OP_BSWAP)) {
        return true;
    }
    if (ins->op == PIR_OP_SWITCH &&
        (!c->has_switch || is_op_wide || switch_has_range(ins))) {
        return true;
    }
    return false;
}

bool pir_legalize_optional_ops(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    const PirBackendCaps *c = &target->caps;
    bool narrow_i64 = (c->max_int_bits > 0u && c->max_int_bits < 64u);
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);

    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;

        /* Pre-pass when !has_trap_arith: scalarize any vector trapping arith/shift/fp2i
         * so the main loop lowers every lane uniformly with trap_if/branch. */
        if (!c->has_trap_arith) {
            bool has_vec_trap = false;
            for (uint32_t i = 0u; i < fn->insts.len; ++i) {
                if (fn->insts.data[i].ty.kind == PIR_TYPE_VECTOR &&
                    inst_is_trap_arith(&fn->insts.data[i])) {
                    has_vec_trap = true;
                    break;
                }
            }
            if (has_vec_trap) {
                for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
                    uint32_t blen = fn->blocks.data[b].insts.len;
                    bool blk_vt = false;
                    for (uint32_t j = 0u; j < blen; ++j) {
                        const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
                        if (ins->ty.kind == PIR_TYPE_VECTOR && inst_is_trap_arith(ins)) {
                            blk_vt = true;
                            break;
                        }
                    }
                    if (!blk_vt) continue;
                    PirInstIdVec tmp = {0};
                    pir_inst_vec_reserve(&tmp, blen);
                    for (uint32_t j = 0u; j < blen; ++j) {
                        PirInstId iid = fn->blocks.data[b].insts.data[j];
                        PirInst copy  = fn->insts.data[iid];
                        if (copy.ty.kind == PIR_TYPE_VECTOR && inst_is_trap_arith(&copy)) {
                            scalarize_vec_trap_arith(mod, fn, b, &tmp, &copy);
                        } else {
                            PIR_VEC_PUSH(&tmp, iid);
                        }
                    }
                    PIR_VEC_FREE(&fn->blocks.data[b].insts);
                    fn->blocks.data[b].insts = tmp;
                }
            }
        }

        bool fn_needs = false;
        for (uint32_t i = 0u; i < fn->insts.len; ++i) {
            if (inst_needs_optional_legalize(target, &fn->insts.data[i], g_defer_ovf)) {
                fn_needs = true;
                break;
            }
        }
        if (!fn_needs) continue;

        /* Loop with dynamic fn->blocks.len so continuation blocks split by trap_if
         * are also scanned for subsequent instructions / trap_ifs. */
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            uint32_t old_len = fn->blocks.data[b].insts.len;
            bool blk_needs = false;
            for (uint32_t j = 0u; j < old_len; ++j) {
                if (inst_needs_optional_legalize(target,
                                                 &fn->insts.data[fn->blocks.data[b].insts.data[j]],
                                                 g_defer_ovf)) {
                    blk_needs = true;
                    break;
                }
            }
            if (!blk_needs) continue;

            PirInstIdVec new_insts = {0};
            pir_inst_vec_reserve(&new_insts, old_len);

            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                uint32_t ln = copy.src_line, lc = copy.loc_idx;
                bool is_op_i64  = (copy.ty.kind == PIR_TYPE_SCALAR && copy.ty.u.scalar == PIR_SCALAR_I64);
                bool is_op_wide = inst_is_wide_for_target(c, copy.ty);
                bool split = false;

                if (!c->has_trap_if && copy.op == PIR_OP_TRAP_IF) {
                    PirBlockId trap_blk = pir_fn_new_block(mod, fn, "tif_t", ln);
                    PirBlockId cont_blk = pir_lower_split_block_tail(mod, fn, b, j + 1u, "tif_c", ln);
                    PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                    pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);
                    pir_lower_emit_br(mod, fn, &new_insts, copy.operands[0], trap_blk, cont_blk, ln, lc);
                    break;
                } else if (try_lower_ovf_or_trap_arith(mod, fn, b, j, &new_insts, target, &copy,
                                                       g_defer_ovf, &split)) {
                    if (split) break;
                } else if ((!c->has_ovf_ops || !c->has_add_carry || is_op_wide) &&
                           (copy.op == PIR_OP_ADD_CARRY || copy.op == PIR_OP_SUB_BORROW)) {
                    expand_ovf_or_carry(mod, fn, b, &new_insts, target, &copy, NULL);
                } else if (!c->has_trap_arith && copy.ty.kind == PIR_TYPE_SCALAR &&
                           (copy.op == PIR_OP_SHL || copy.op == PIR_OP_SHR || copy.op == PIR_OP_SAR) &&
                           (copy.flags & PIR_FLAG_TRAP) != 0u) {
                    unsigned bits = pir_scalar_bits(copy.ty.u.scalar, target->ptr_bytes);
                    PirOperand sh_amt = copy.operands[1];
                    sh_amt.has_explicit_type = false;
                    PirValueId bad = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_GE_U,
                                                        copy.ty, 0u, sh_amt,
                                                        pir_op_imm_i(bits, false, copy.ty),
                                                        ln, lc, PIR_INVALID_ID);
                    fn->insts.data[iid].flags &= ~(uint32_t)PIR_FLAG_TRAP;
                    if (emit_trap_on_cond(mod, fn, b, j, &new_insts, target, bad,
                                          "sh_t", "sh_c", ln, lc)) {
                        break;
                    }
                    PIR_VEC_PUSH(&new_insts, iid);
                } else if (!c->has_trap_arith && copy.ty.kind == PIR_TYPE_SCALAR &&
                           (copy.op == PIR_OP_FPTOSI || copy.op == PIR_OP_FPTOUI) &&
                           (copy.flags & PIR_FLAG_TRAP) != 0u) {
                    PirType fty = copy.operands[0].type;
                    if (copy.operands[0].kind == PIR_OPER_VAL &&
                        copy.operands[0].u.val < fn->values.len) {
                        fty = fn->values.data[copy.operands[0].u.val].type;
                    }
                    bool s32 = (fty.kind == PIR_TYPE_SCALAR && fty.u.scalar == PIR_SCALAR_F32);
                    PirScalarType dsc = copy.ty.u.scalar;
                    bool is_s = (copy.op == PIR_OP_FPTOSI);
                    PirFpToIntBounds bnd;
                    pir_fp_to_int_bounds(dsc, is_s, s32, true, &bnd);
                    PirOperand fop = copy.operands[0];
                    fop.has_explicit_type = false;
                    PirOperand lo_op = pir_op_imm_f(bnd.lo_bits, fty);
                    PirOperand hi_op = pir_op_imm_f(bnd.hi_bits, fty);
                    if (s32) {
                        lo_op.u.imm_float.f32_bits = (uint32_t)bnd.lo_bits; lo_op.u.imm_float.has_f32_bits = true;
                        hi_op.u.imm_float.f32_bits = (uint32_t)bnd.hi_bits; hi_op.u.imm_float.has_f32_bits = true;
                    }
                    PirValueId too_lo = pir_lower_emit_bin(mod, fn, b, &new_insts,
                                                           bnd.use_le ? PIR_OP_FCMP_ULE : PIR_OP_FCMP_ULT,
                                                           fty, 0u, fop, lo_op, ln, lc, PIR_INVALID_ID);
                    PirValueId too_hi = pir_lower_emit_bin(mod, fn, b, &new_insts,
                                                           PIR_OP_FCMP_OGE,
                                                           fty, 0u, fop, hi_op, ln, lc, PIR_INVALID_ID);
                    PirValueId bad = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_OR, t8, 0u,
                                                        pir_op_val(too_lo, t8), pir_op_val(too_hi, t8),
                                                        ln, lc, PIR_INVALID_ID);
                    fn->insts.data[iid].flags = (copy.flags & ~(uint32_t)PIR_FLAG_TRAP) | PIR_FLAG_UNSAFE;
                    if (emit_trap_on_cond(mod, fn, b, j, &new_insts, target, bad,
                                          "fp_t", "fp_c", ln, lc)) {
                        break;
                    }
                    PIR_VEC_PUSH(&new_insts, iid);
                } else if ((!c->has_mul_wide || (narrow_i64 && is_op_i64)) &&
                           (copy.op == PIR_OP_MUL_WIDE_U || copy.op == PIR_OP_MUL_WIDE_S)) {
                    bool is_s = (copy.op == PIR_OP_MUL_WIDE_S);
                    if (copy.ty.u.scalar == PIR_SCALAR_I16 || copy.ty.u.scalar == PIR_SCALAR_I32) {
                        PirType wty = pir_type_scalar(copy.ty.u.scalar == PIR_SCALAR_I16
                                                      ? PIR_SCALAR_I32 : PIR_SCALAR_I64);
                        uint32_t sh_amt = (copy.ty.u.scalar == PIR_SCALAR_I16) ? 16u : 32u;
                        PirOpcode ext = is_s ? PIR_OP_SEXT : PIR_OP_ZEXT;
                        PirOperand va = pir_op_val(pir_lower_ensure_val(mod, fn, b, &new_insts, copy.operands[0], copy.operands[0].type, ln, lc), copy.operands[0].type);
                        PirOperand vb = pir_op_val(pir_lower_ensure_val(mod, fn, b, &new_insts, copy.operands[1], copy.operands[1].type, ln, lc), copy.operands[1].type);
                        PirValueId wa = pir_lower_emit_un(mod, fn, b, &new_insts, ext, wty, va, ln, lc, PIR_INVALID_ID);
                        PirValueId wb = pir_lower_emit_un(mod, fn, b, &new_insts, ext, wty, vb, ln, lc, PIR_INVALID_ID);
                        PirValueId wp = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_MUL, wty, 0u, pir_op_val(wa, wty), pir_op_val(wb, wty), ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_un(mod, fn, b, &new_insts, PIR_OP_TRUNC, copy.ty, pir_op_val(wp, wty), ln, lc, copy.results[0]);
                        PirValueId sh = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_SHR, wty, 0u, pir_op_val(wp, wty), pir_op_imm_i(sh_amt, false, wty), ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_un(mod, fn, b, &new_insts, PIR_OP_TRUNC, copy.ty, pir_op_val(sh, wty), ln, lc, copy.results[1]);
                    } else {
                        expand_mul_wide_64(mod, fn, b, &new_insts, is_s, copy.operands[0], copy.operands[1],
                                           copy.results[0], copy.results[1], ln, lc);
                    }
                } else if ((!c->has_bitops || is_op_wide) &&
                           (copy.op == PIR_OP_CLZ || copy.op == PIR_OP_CTZ ||
                            copy.op == PIR_OP_POPCNT || copy.op == PIR_OP_BSWAP)) {
                    expand_bitop(mod, fn, b, &new_insts, &copy);
                } else if (copy.op == PIR_OP_SWITCH &&
                           (!c->has_switch || is_op_wide || switch_has_range(&copy))) {
                    if (c->has_switch && !is_op_wide && switch_has_range(&copy) &&
                        try_expand_range_switch_for_jtable(mod, &fn->insts.data[iid], target)) {
                        PIR_VEC_PUSH(&new_insts, iid);
                    } else {
                        lower_switch_to_bst(mod, fn, b, &new_insts, &copy, target);
                    }
                } else {
                    PIR_VEC_PUSH(&new_insts, iid);
                }
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = new_insts;
        }
    }
    return true;
}

bool pir_legalize_overflow_ops(PirModule *mod, const PirTargetSpec *target,
                               PirDiag *diag, bool *changed_out) {
    (void)diag;
    if (changed_out) *changed_out = false;
    if (!mod || !target) return true;
    const PirBackendCaps *c = &target->caps;
    if (c->has_ovf_ops && c->has_mul_wide && c->has_trap_arith) return true;

    bool any_changed = false;

    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;

        bool fn_has = false;
        for (uint32_t i = 0u; i < fn->insts.len; ++i) {
            if (inst_is_ovf_or_trap_arith_to_lower(target, &fn->insts.data[i], false)) {
                fn_has = true;
                break;
            }
        }
        if (!fn_has) continue;

        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            uint32_t old_len = fn->blocks.data[b].insts.len;
            bool blk_has = false;
            for (uint32_t j = 0u; j < old_len; ++j) {
                if (inst_is_ovf_or_trap_arith_to_lower(target,
                                                       &fn->insts.data[fn->blocks.data[b].insts.data[j]],
                                                       false)) {
                    blk_has = true;
                    break;
                }
            }
            if (!blk_has) continue;

            PirInstIdVec new_insts = {0};
            pir_inst_vec_reserve(&new_insts, old_len);

            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                bool split = false;
                if (try_lower_ovf_or_trap_arith(mod, fn, b, j, &new_insts, target, &copy,
                                                false, &split)) {
                    any_changed = true;
                    if (split) break;
                } else {
                    PIR_VEC_PUSH(&new_insts, iid);
                }
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = new_insts;
        }
    }

    if (changed_out) *changed_out = any_changed;
    return true;
}

typedef struct {
    uint64_t      key;
    PirSwitchCase sc;
} SwPointCase;

static int cmp_sw_point_case(const void *a, const void *b) {
    uint64_t ka = ((const SwPointCase *)a)->key;
    uint64_t kb = ((const SwPointCase *)b)->key;
    return (ka < kb) ? -1 : (ka > kb ? 1 : 0);
}

static uint32_t append_pts_to_intervals(const SwPointCase *pts, uint32_t lo_i, uint32_t hi_i,
                                        SwitchInterval *ivs, uint32_t nr) {
    for (uint32_t k = lo_i; k < hi_i; ++k) {
        if (nr > 0u) {
            SwitchInterval *prev = &ivs[nr - 1u];
            if (pts[k].key <= prev->hi) continue;
            if (prev->hi != UINT64_MAX && pts[k].key == prev->hi + 1u &&
                pir_branch_target_equal(&prev->target, &pts[k].sc.target)) {
                prev->hi = pts[k].key;
                continue;
            }
        }
        ivs[nr].lo     = pts[k].key;
        ivs[nr].hi     = pts[k].key;
        ivs[nr].target = pts[k].sc.target;
        nr++;
    }
    return nr;
}

static void emit_switch_cluster_jtable(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                       const PirInst *sw, const SwPointCase *pts, uint32_t np) {
    PirSwitchCase *cl_cases = PIR_ARENA_NEW_ARRAY(&mod->arena, PirSwitchCase, np);
    for (uint32_t k = 0u; k < np; ++k) {
        cl_cases[k] = pts[k].sc;
        cl_cases[k].target = clone_branch_target(mod, cl_cases[k].target);
    }
    PirInst cl_sw = pir_make_inst(PIR_OP_SWITCH, sw->ty, sw->src_line, sw->loc_idx);
    cl_sw.operand_count     = 1u;
    cl_sw.operands          = pir_alloc_ops(mod, 1u);
    cl_sw.operands[0]       = sw->operands[0];
    cl_sw.targets[0]        = clone_branch_target(mod, sw->targets[0]);
    cl_sw.switch_cases      = cl_cases;
    cl_sw.switch_case_count = np;
    pir_fn_append_inst(fn, &fn->blocks.data[blk].insts, cl_sw);
}

static bool find_best_dense_cluster(const PirInst *sw, const SwPointCase *pts, uint32_t np,
                                    uint64_t jt_max_span, PirSwitchCase *probe_cases,
                                    const PirTargetSpec *target, bool allow_full,
                                    uint32_t *out_i, uint32_t *out_j) {
    uint32_t best_i = 0u, best_j = 0u, best_n = 0u;
    uint64_t best_span = UINT64_MAX;
    uint32_t j_max = 0u;

    for (uint32_t i = 0u; i + 5u <= np; ++i) {
        if (j_max < i) j_max = i;
        while (j_max + 1u < np && pts[j_max + 1u].key - pts[i].key < jt_max_span) {
            j_max++;
        }
        if (j_max < i + 4u) continue;
        if (j_max - i + 1u < best_n) continue;

        /* Scan j downward from j_max: first j passing pir_target_plan_switch maximizes n for i. */
        for (uint32_t j = j_max; j >= i + 4u; --j) {
            if (!allow_full && i == 0u && j + 1u == np) continue;
            uint32_t n = j - i + 1u;
            if (n < best_n) break;
            uint64_t span = (pts[j].key - pts[i].key) + 1u;
            if (n == best_n && span >= best_span) continue;

            uint64_t max_mul = (span <= 256u) ? 4u
                             : ((target->ptr_bytes >= 8u && span <= 512u) ? 5u : 4u);
            if (span > (uint64_t)n * max_mul + 16u) continue;

            uint32_t uniq_blks = 0u;
            for (uint32_t a = i; a <= j && uniq_blks < 4u; ++a) {
                bool seen = false;
                for (uint32_t prev = i; prev < a; ++prev) {
                    if (pts[prev].sc.target.target == pts[a].sc.target.target) {
                        seen = true;
                        break;
                    }
                }
                if (!seen) uniq_blks++;
            }
            if (uniq_blks < 4u) continue;

            for (uint32_t k = 0u; k < n; ++k) probe_cases[k] = pts[i + k].sc;
            PirInst probe = *sw;
            probe.switch_cases      = probe_cases;
            probe.switch_case_count = n;
            PirSwitchPlan plan = pir_target_plan_switch(target, &probe);
            if (!plan.use_jtable) continue;

            best_i    = i;
            best_j    = j;
            best_n    = n;
            best_span = span;
            break;
        }
    }

    if (best_n == 0u) return false;
    *out_i = best_i;
    *out_j = best_j;
    return true;
}

static bool lower_switch_points_clusters(PirModule *mod, PirFunction *fn, PirBlockId b,
                                         const PirInst *sw, const SwPointCase *pts, uint32_t np,
                                         uint64_t known_lo, uint64_t known_hi,
                                         uint64_t jt_max_span, PirSwitchCase *probe_cases,
                                         const PirTargetSpec *target, uint32_t depth) {
    /* On recursive outer slices, emit a direct jump table if the entire slice now qualifies. */
    if (depth > 0u && np >= 4u && pts[np - 1u].key - pts[0].key < jt_max_span) {
        for (uint32_t k = 0u; k < np; ++k) probe_cases[k] = pts[k].sc;
        PirInst probe = *sw;
        probe.switch_cases      = probe_cases;
        probe.switch_case_count = np;
        PirSwitchPlan plan = pir_target_plan_switch(target, &probe);
        if (plan.use_jtable) {
            emit_switch_cluster_jtable(mod, fn, b, sw, pts, np);
            return true;
        }
    }

    uint32_t best_i = 0u, best_j = 0u;
    if (depth < 4u && np >= 6u &&
        find_best_dense_cluster(sw, pts, np, jt_max_span, probe_cases, target,
                                depth > 0u, &best_i, &best_j)) {
        uint32_t best_n = best_j - best_i + 1u;
        if (best_i == 0u && best_j + 1u == np) {
            emit_switch_cluster_jtable(mod, fn, b, sw, pts, np);
            return true;
        }

        uint64_t cl_min = pts[best_i].key;
        uint64_t cl_max = pts[best_j].key;
        bool has_left  = (best_i > 0u);
        bool has_right = (best_j + 1u < np);
        uint32_t ln = sw->src_line, lc = sw->loc_idx;

        PirBlockId cluster_blk = pir_fn_new_block(mod, fn, "sw_jt", ln);
        emit_switch_cluster_jtable(mod, fn, cluster_blk, sw, pts + best_i, best_n);

        PirBlockId outer_blk = pir_fn_new_block(mod, fn, "sw_out", ln);
        PirInstIdVec *bout = &fn->blocks.data[b].insts;

        uint32_t n_outer = np - best_n;
        SwPointCase *outer_pts = (SwPointCase *)malloc((size_t)n_outer * sizeof(SwPointCase));
        if (!outer_pts) abort();
        uint32_t wp = 0u;
        for (uint32_t k = 0u; k < best_i; ++k) outer_pts[wp++] = pts[k];
        for (uint32_t k = best_j + 1u; k < np; ++k) outer_pts[wp++] = pts[k];

        uint64_t outer_lo = known_lo, outer_hi = known_hi;
        if (has_left && !has_right) {
            outer_hi = cl_min - 1u;
            PirValueId lt = pir_lower_emit_bin(mod, fn, b, bout, PIR_OP_CMP_LT_U, sw->ty, 0u,
                                               sw->operands[0], pir_op_imm_i(cl_min, false, sw->ty),
                                               ln, lc, PIR_INVALID_ID);
            pir_lower_emit_br(mod, fn, bout, pir_op_val(lt, pir_type_scalar(PIR_SCALAR_I8)),
                              outer_blk, cluster_blk, ln, lc);
        } else if (!has_left && has_right) {
            outer_lo = cl_max + 1u;
            PirValueId le = pir_lower_emit_bin(mod, fn, b, bout, PIR_OP_CMP_LE_U, sw->ty, 0u,
                                               sw->operands[0], pir_op_imm_i(cl_max, false, sw->ty),
                                               ln, lc, PIR_INVALID_ID);
            pir_lower_emit_br(mod, fn, bout, pir_op_val(le, pir_type_scalar(PIR_SCALAR_I8)),
                              cluster_blk, outer_blk, ln, lc);
        } else {
            PirOperand off_op = sw->operands[0];
            if (cl_min != 0u) {
                PirValueId d = pir_lower_emit_bin(mod, fn, b, bout, PIR_OP_SUB, sw->ty, 0u,
                                                  sw->operands[0], pir_op_imm_i(cl_min, false, sw->ty),
                                                  ln, lc, PIR_INVALID_ID);
                off_op = pir_op_val(d, sw->ty);
            }
            PirValueId in_cl = pir_lower_emit_bin(mod, fn, b, bout, PIR_OP_CMP_LE_U, sw->ty, 0u,
                                                  off_op, pir_op_imm_i(cl_max - cl_min, false, sw->ty),
                                                  ln, lc, PIR_INVALID_ID);
            pir_lower_emit_br(mod, fn, bout, pir_op_val(in_cl, pir_type_scalar(PIR_SCALAR_I8)),
                              cluster_blk, outer_blk, ln, lc);
        }

        (void)lower_switch_points_clusters(mod, fn, outer_blk, sw, outer_pts, n_outer,
                                           outer_lo, outer_hi, jt_max_span, probe_cases,
                                           target, depth + 1u);
        free(outer_pts);
        return true;
    }

    if (depth == 0u) return false;

    SwitchInterval *ivs = (SwitchInterval *)malloc((size_t)np * sizeof(SwitchInterval));
    if (!ivs) abort();
    uint32_t niv = append_pts_to_intervals(pts, 0u, np, ivs, 0u);
    emit_switch_node(mod, fn, b, NULL, sw->ty, sw->operands[0],
                     ivs, 0, (int)niv - 1, known_lo, known_hi,
                     sw->targets[0], target, sw->src_line, sw->loc_idx);
    free(ivs);
    return true;
}

/* If a non-jtable switch contains one or more dense contiguous sub-clusters verified by
 * pir_target_plan_switch, peel out up to 4 dense jump-table clusters and lower any sparse
 * outer cases via bit-tests / 2-way BST. */
static bool try_lower_switch_dense_cluster(PirModule *mod, PirFunction *fn, PirBlockId b,
                                           const PirInst *sw, const PirTargetSpec *target) {
    if (!target || !target->caps.has_switch) return false;
    if (sw->ty.kind != PIR_TYPE_SCALAR || switch_has_range(sw)) return false;
    uint32_t nc = sw->switch_case_count;
    if (nc < 6u) return false;

    SwPointCase *pts = (SwPointCase *)malloc((size_t)nc * sizeof(SwPointCase));
    if (!pts) abort();
    uint32_t np = 0u;
    for (uint32_t k = 0u; k < nc; ++k) {
        const PirSwitchCase *sc = &sw->switch_cases[k];
        if (pir_branch_target_equal(&sc->target, &sw->targets[0])) continue;
        pts[np].key = pir_switch_case_u64(sc, sw->ty);
        pts[np].sc  = *sc;
        np++;
    }
    if (np < 6u) {
        free(pts);
        return false;
    }

    qsort(pts, np, sizeof(SwPointCase), cmp_sw_point_case);
    uint32_t uniq_np = 1u;
    for (uint32_t k = 1u; k < np; ++k) {
        if (pts[k].key != pts[uniq_np - 1u].key) {
            pts[uniq_np++] = pts[k];
        }
    }
    np = uniq_np;
    if (np < 6u) {
        free(pts);
        return false;
    }

    uint64_t jt_max_span = (target->ptr_bytes >= 8u) ? 1024u
                         : ((target->ptr_bytes >= 4u) ? 512u : 256u);
    PirSwitchCase *probe_cases = (PirSwitchCase *)malloc((size_t)np * sizeof(PirSwitchCase));
    if (!probe_cases) abort();

    unsigned bits = pir_scalar_bits(sw->ty.u.scalar, target->ptr_bytes);
    uint64_t mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    bool extracted = lower_switch_points_clusters(mod, fn, b, sw, pts, np, 0u, mask,
                                                  jt_max_span, probe_cases, target, 0u);
    free(probe_cases);
    free(pts);
    return extracted;
}

void pir_lower_non_jt_switches(PirModule *mod, const PirTargetSpec *target) {
    if (!mod || !target) return;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;

        uint32_t orig_blocks = fn->blocks.len;
        for (PirBlockId b = 0u; b < orig_blocks; ++b) {
            uint32_t ninst = fn->blocks.data[b].insts.len;
            if (ninst == 0u) continue;
            PirInstId term_id = fn->blocks.data[b].insts.data[ninst - 1u];
            PirInst copy = fn->insts.data[term_id];
            if (copy.op != PIR_OP_SWITCH) continue;

            PirSwitchPlan plan = pir_target_plan_switch(target, &copy);
            if (plan.use_jtable) {
                /* Prune redundant default-targeting cases so pir_opt_edge_split cannot
                 * split them into distinct trampoline blocks and invalidate pir_target_plan_switch. */
                PirInst *sw = &fn->insts.data[term_id];
                uint32_t w = 0u;
                for (uint32_t c = 0u; c < sw->switch_case_count; ++c) {
                    if (!pir_branch_target_equal(&sw->switch_cases[c].target, &sw->targets[0])) {
                        if (w != c) sw->switch_cases[w] = sw->switch_cases[c];
                        w++;
                    }
                }
                sw->switch_case_count = w;
                continue;
            }

            /* Pop the switch terminator and split dense jump-table clusters or emit 2-way BST. */
            fn->blocks.data[b].insts.len = ninst - 1u;
            if (!try_lower_switch_dense_cluster(mod, fn, b, &copy, target)) {
                lower_switch_to_bst(mod, fn, b, NULL, &copy, target);
            }
        }
    }
}

/* =========================================================================
 * Pass 4.4: Universal Math, Bitops, Saturating, FP Primitives & Extended RMW
 * ========================================================================= */

static PirOperand imm_u128_ty(uint64_t lo, uint64_t hi, bool is_neg, PirType ty) {
    PirOperand op = pir_op_imm_i(lo, is_neg, ty);
    op.u.imm_int.hi = hi;
    return op;
}

static PirOperand repeat_byte_mask(uint8_t byte_pat, unsigned bits, PirType ty) {
    uint64_t pat64 = (uint64_t)byte_pat * 0x0101010101010101ULL;
    if (bits == 128u) return imm_u128_ty(pat64, pat64, false, ty);
    uint64_t mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    return pir_op_imm_i(pat64 & mask, false, ty);
}

static bool op_is_universal_math(PirOpcode op) {
    return (op >= PIR_OP_NEG && op <= PIR_OP_SUB_SAT_U) ||
           op == PIR_OP_ROTL || op == PIR_OP_ROTR || op == PIR_OP_BITREV ||
           (op >= PIR_OP_FABS && op <= PIR_OP_ROUND);
}

static bool op_is_native_scalar(const PirTargetSpec *target, PirOpcode op, PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    const PirBackendCaps *c = &target->caps;
    uint8_t max_int = (c->max_int_bits > 0u) ? c->max_int_bits : 64u;
    if (op == PIR_OP_ROTL || op == PIR_OP_ROTR) {
        /* Wide rotates (ty_bits > max_int_bits, e.g. i64 on 32-bit or i32 on 16-bit) are
         * lowered directly by wide_int.c into compact half-width shift/or/swap sequences. */
        if ((ty.u.scalar == PIR_SCALAR_I64 && max_int < 64u) ||
            (ty.u.scalar == PIR_SCALAR_I32 && max_int < 32u)) {
            return true;
        }
        return c->has_hw_rot &&
               (((ty.u.scalar == PIR_SCALAR_I8 || ty.u.scalar == PIR_SCALAR_I16) && max_int == 16u) ||
                (ty.u.scalar == PIR_SCALAR_I32 && max_int >= 32u) ||
                (ty.u.scalar == PIR_SCALAR_I64 && max_int >= 64u));
    }
    if (op == PIR_OP_BITREV) {
        return c->has_hw_bitrev &&
               ((ty.u.scalar == PIR_SCALAR_I32 && max_int >= 32u) ||
                (ty.u.scalar == PIR_SCALAR_I64 && max_int >= 64u));
    }
    if (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64) {
        if (ty.u.scalar == PIR_SCALAR_F64 && !c->has_hw_f64) return false;
        if (op == PIR_OP_FABS || op == PIR_OP_FSQRT) return c->has_hw_fabs_fsqrt;
        if (op == PIR_OP_FMA) return c->has_hw_fma;
        if (op == PIR_OP_FMIN || op == PIR_OP_FMAX) return c->has_hw_fmin_fmax;
        if (op == PIR_OP_FLOOR || op == PIR_OP_CEIL || op == PIR_OP_FTRUNC || op == PIR_OP_ROUND) {
            return c->has_hw_round_fp;
        }
    }
    return false;
}

static bool expand_scalar_universal(PirModule *mod, const PirTargetSpec *target,
                                    PirFuncId fi, PirBlockId blk, PirInstIdVec *out,
                                    PirOpcode op, PirType ty, uint32_t flags,
                                    const PirOperand *ops, uint32_t op_cnt,
                                    uint32_t ln, uint32_t lc, PirValueId dst, PirDiag *diag) {
    PirFunction *fn = &mod->funcs.data[fi];

    /* Keep natively supported scalar ops directly in LIR. */
    if (op_is_native_scalar(target, op, ty)) {
        PirInst ni = pir_make_inst(op, ty, ln, lc);
        ni.flags         = flags;
        ni.operand_count = op_cnt;
        ni.operands      = pir_alloc_ops(mod, op_cnt);
        for (uint32_t k = 0u; k < op_cnt; ++k) ni.operands[k] = ops[k];
        ni.results[0]    = dst;
        pir_fn_append_inst(fn, out, ni);
        return true;
    }

    /* Scalar f16: fabs clears sign bit directly; fma promotes via f64 to avoid
     * double-rounding (f16->f64->fma.f64->fptrunc.f16 uses round-to-odd); other FP ops promote via f32. */
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F16 && op != PIR_OP_FABS) {
        PirType promo_ty = pir_type_scalar((op == PIR_OP_FMA) ? PIR_SCALAR_F64 : PIR_SCALAR_F32);
        PirOperand wops[3];
        for (uint32_t k = 0u; k < op_cnt && k < 3u; ++k) {
            PirValueId w = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_FPEXT, promo_ty, ops[k], ln, lc, PIR_INVALID_ID);
            wops[k] = pir_op_val(w, promo_ty);
        }
        PirValueId r_promo = pir_fn_new_val(mod, fn, "f16u", promo_ty, blk, PIR_INVALID_ID, 0u);
        if (!expand_scalar_universal(mod, target, fi, blk, out, op, promo_ty, flags,
                                     wops, op_cnt, ln, lc, r_promo, diag)) {
            return false;
        }
        fn = &mod->funcs.data[fi];
        pir_lower_emit_un(mod, fn, blk, out, PIR_OP_FPTRUNC, ty, pir_op_val(r_promo, promo_ty), ln, lc, dst);
        return true;
    }

    if (op == PIR_OP_NEG) {
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u,
                           pir_op_imm_i(0u, false, ty), ops[0], ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_NOT) {
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_XOR, ty, 0u,
                           ops[0], pir_op_imm_i(1u, true, ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_ABS) {
        PirValueId nv = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u,
                                           pir_op_imm_i(0u, false, ty), ops[0], ln, lc, PIR_INVALID_ID);
        PirValueId lt = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty, 0u,
                                           ops[0], pir_op_imm_i(0u, false, ty), ln, lc, PIR_INVALID_ID);
        pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(lt, t8), pir_op_val(nv, ty), ops[0], ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_MIN_S || op == PIR_OP_MIN_U || op == PIR_OP_MAX_S || op == PIR_OP_MAX_U) {
        PirOpcode cop = (op == PIR_OP_MIN_S) ? PIR_OP_CMP_LT_S
                      : (op == PIR_OP_MIN_U) ? PIR_OP_CMP_LT_U
                      : (op == PIR_OP_MAX_S) ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U;
        PirValueId c = pir_lower_emit_bin(mod, fn, blk, out, cop, ty, 0u, ops[0], ops[1], ln, lc, PIR_INVALID_ID);
        pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(c, t8), ops[0], ops[1], ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_ADD_SAT_U || op == PIR_OP_SUB_SAT_U) {
        bool is_add = (op == PIR_OP_ADD_SAT_U);
        PirInst ov = pir_make_inst(is_add ? PIR_OP_ADD_OVF_U : PIR_OP_SUB_OVF_U, ty, ln, lc);
        ov.operand_count = 2u; ov.operands = pir_alloc_ops(mod, 2u);
        ov.operands[0] = ops[0]; ov.operands[1] = ops[1];
        ov.results[0]  = pir_fn_new_val(mod, fn, "satr", ty, blk, PIR_INVALID_ID, 0u);
        ov.results[1]  = pir_fn_new_val(mod, fn, "sato", t8, blk, PIR_INVALID_ID, 1u);
        pir_fn_append_inst(fn, out, ov);
        PirOperand clamp = is_add ? pir_op_imm_i(1u, true, ty) : pir_op_imm_i(0u, false, ty);
        pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(ov.results[1], t8), clamp,
                           pir_op_val(ov.results[0], ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_ADD_SAT_S || op == PIR_OP_SUB_SAT_S) {
        bool is_add = (op == PIR_OP_ADD_SAT_S);
        unsigned bits = pir_scalar_bits(ty.u.scalar, target->ptr_bytes);
        PirInst ov = pir_make_inst(is_add ? PIR_OP_ADD_OVF_S : PIR_OP_SUB_OVF_S, ty, ln, lc);
        ov.operand_count = 2u; ov.operands = pir_alloc_ops(mod, 2u);
        ov.operands[0] = ops[0]; ov.operands[1] = ops[1];
        ov.results[0]  = pir_fn_new_val(mod, fn, "satr", ty, blk, PIR_INVALID_ID, 0u);
        ov.results[1]  = pir_fn_new_val(mod, fn, "sato", t8, blk, PIR_INVALID_ID, 1u);
        pir_fn_append_inst(fn, out, ov);

        PirOperand smax, smin;
        if (bits == 128u) {
            smax = imm_u128_ty(UINT64_MAX, UINT64_C(0x7FFFFFFFFFFFFFFF), false, ty);
            smin = imm_u128_ty(0u, UINT64_C(0x8000000000000000), true, ty);
        } else {
            smax = pir_op_imm_i((UINT64_C(1) << (bits - 1u)) - 1u, false, ty);
            smin = pir_op_imm_i(UINT64_C(1) << (bits - 1u), true, ty);
        }
        PirValueId is_neg = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty, 0u,
                                               pir_op_val(ov.results[0], ty),
                                               pir_op_imm_i(0u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId clamp = pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(is_neg, t8),
                                              smax, smin, ln, lc, PIR_INVALID_ID);
        pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(ov.results[1], t8),
                           pir_op_val(clamp, ty), pir_op_val(ov.results[0], ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_ROTL || op == PIR_OP_ROTR) {
        bool is_l = (op == PIR_OP_ROTL);
        unsigned bits = pir_scalar_bits(ty.u.scalar, target->ptr_bytes);
        PirOperand wmask = pir_op_imm_i(bits - 1u, false, ty);
        PirValueId a_m = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, ops[1], wmask, ln, lc, PIR_INVALID_ID);
        PirValueId nb  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, ty, 0u,
                                            pir_op_imm_i(0u, false, ty), ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId o_m = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u,
                                            pir_op_val(nb, ty), wmask, ln, lc, PIR_INVALID_ID);
        PirValueId p1  = pir_lower_emit_bin(mod, fn, blk, out, is_l ? PIR_OP_SHL : PIR_OP_SHR, ty, 0u,
                                            ops[0], pir_op_val(a_m, ty), ln, lc, PIR_INVALID_ID);
        PirValueId p2  = pir_lower_emit_bin(mod, fn, blk, out, is_l ? PIR_OP_SHR : PIR_OP_SHL, ty, 0u,
                                            ops[0], pir_op_val(o_m, ty), ln, lc, PIR_INVALID_ID);
        pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_OR, ty, 0u,
                           pir_op_val(p1, ty), pir_op_val(p2, ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_BITREV) {
        static const uint8_t pats[3] = { 0x55u, 0x33u, 0x0Fu };
        static const uint8_t shs[3]  = { 1u, 2u, 4u };
        unsigned bits = pir_scalar_bits(ty.u.scalar, target->ptr_bytes);
        PirOperand cur = ops[0];
        PirValueId r = PIR_INVALID_ID;
        for (uint32_t s = 0u; s < 3u; ++s) {
            PirOperand m = repeat_byte_mask(pats[s], bits, ty);
            PirOperand sh = pir_op_imm_i(shs[s], false, ty);
            PirValueId a1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, cur, sh, ln, lc, PIR_INVALID_ID);
            PirValueId b1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(a1, ty), m, ln, lc, PIR_INVALID_ID);
            PirValueId c1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, cur, m, ln, lc, PIR_INVALID_ID);
            PirValueId d1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHL, ty, 0u, pir_op_val(c1, ty), sh, ln, lc, PIR_INVALID_ID);
            r = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_OR, ty, 0u, pir_op_val(b1, ty), pir_op_val(d1, ty), ln, lc,
                                   (s == 2u && bits == 8u) ? dst : PIR_INVALID_ID);
            cur = pir_op_val(r, ty);
        }
        if (bits > 8u) {
            pir_lower_emit_un(mod, fn, blk, out, PIR_OP_BSWAP, ty, pir_op_val(r, ty), ln, lc, dst);
        }
        return true;
    }
    if (op == PIR_OP_FABS) {
        PirType ity = (ty.u.scalar == PIR_SCALAR_F16) ? pir_type_scalar(PIR_SCALAR_I16)
                    : (ty.u.scalar == PIR_SCALAR_F32) ? pir_type_scalar(PIR_SCALAR_I32)
                    : pir_type_scalar(PIR_SCALAR_I64);
        uint64_t mask = (ty.u.scalar == PIR_SCALAR_F16) ? UINT64_C(0x7FFF)
                      : (ty.u.scalar == PIR_SCALAR_F32) ? UINT64_C(0x7FFFFFFF)
                      : UINT64_C(0x7FFFFFFFFFFFFFFF);
        PirValueId bi = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_BITCAST, ity, ops[0], ln, lc, PIR_INVALID_ID);
        PirValueId cl = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ity, 0u,
                                           pir_op_val(bi, ity), pir_op_imm_i(mask, false, ity), ln, lc, PIR_INVALID_ID);
        pir_lower_emit_un(mod, fn, blk, out, PIR_OP_BITCAST, ty, pir_op_val(cl, ity), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_FMIN || op == PIR_OP_FMAX) {
        PirType ity = (ty.u.scalar == PIR_SCALAR_F32) ? pir_type_scalar(PIR_SCALAR_I32)
                                                      : pir_type_scalar(PIR_SCALAR_I64);
        PirValueId a_nan = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_FCMP_UNE, ty, 0u, ops[0], ops[0], ln, lc, PIR_INVALID_ID);
        PirValueId b_nan = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_FCMP_UNE, ty, 0u, ops[1], ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId a_bi  = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_BITCAST, ity, ops[0], ln, lc, PIR_INVALID_ID);
        PirValueId b_bi  = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_BITCAST, ity, ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId eq_bi = pir_lower_emit_bin(mod, fn, blk, out,
                                              op == PIR_OP_FMIN ? PIR_OP_OR : PIR_OP_AND,
                                              ity, 0u, pir_op_val(a_bi, ity), pir_op_val(b_bi, ity),
                                              ln, lc, PIR_INVALID_ID);
        PirValueId eq_v  = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_BITCAST, ty,
                                             pir_op_val(eq_bi, ity), ln, lc, PIR_INVALID_ID);
        PirValueId oeq   = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_FCMP_OEQ, ty, 0u, ops[0], ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId ord   = pir_lower_emit_bin(mod, fn, blk, out,
                                              op == PIR_OP_FMIN ? PIR_OP_FCMP_OLT : PIR_OP_FCMP_OGT,
                                              ty, 0u, ops[0], ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId r0 = pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(oeq, t8), pir_op_val(eq_v, ty), ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId r1 = pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(ord, t8), ops[0], pir_op_val(r0, ty), ln, lc, PIR_INVALID_ID);
        PirValueId r2 = pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(b_nan, t8), ops[0], pir_op_val(r1, ty), ln, lc, PIR_INVALID_ID);
        pir_lower_emit_sel(mod, fn, blk, out, ty, pir_op_val(a_nan, t8), ops[1], pir_op_val(r2, ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_FSQRT || op == PIR_OP_FMA || op == PIR_OP_FLOOR ||
        op == PIR_OP_CEIL  || op == PIR_OP_FTRUNC || op == PIR_OP_ROUND) {
        bool is_f32 = (ty.u.scalar == PIR_SCALAR_F32);
        const char *cname = NULL;
        if (op == PIR_OP_FSQRT)       cname = is_f32 ? "sqrtf"  : "sqrt";
        else if (op == PIR_OP_FMA)    cname = is_f32 ? "fmaf"   : "fma";
        else if (op == PIR_OP_FLOOR)  cname = is_f32 ? "floorf" : "floor";
        else if (op == PIR_OP_CEIL)   cname = is_f32 ? "ceilf"  : "ceil";
        else if (op == PIR_OP_FTRUNC) cname = is_f32 ? "truncf" : "trunc";
        else                          cname = is_f32 ? "roundf" : "round";
        PirType ptys[3] = { ty, ty, ty };
        PirFuncId cid = pir_ensure_verified_extern_func(mod, cname, ptys, op_cnt, ty,
                                                        ln, "FP math lowering", diag);
        if (cid == PIR_INVALID_ID) return false;
        mod->funcs.data[cid].attrs |= PIR_FATTR_NOUNWIND | PIR_FATTR_READONLY;
        fn = &mod->funcs.data[fi]; /* Re-fetch after potential mod->funcs realloc */
        PirInst cl = pir_make_inst(PIR_OP_CALL, ty, ln, lc);
        cl.operand_count = 1u + op_cnt;
        cl.operands      = pir_alloc_ops(mod, 1u + op_cnt);
        cl.operands[0]   = pir_op_sym_func(mod->funcs.data[cid].name, cid);
        for (uint32_t k = 0u; k < op_cnt; ++k) cl.operands[1u + k] = ops[k];
        cl.results[0]    = dst;
        pir_fn_append_inst(fn, out, cl);
        return true;
    }
    return false;
}

static bool expand_vec_universal(PirModule *mod, const PirTargetSpec *target,
                                 PirFuncId fi, PirBlockId blk, PirInstIdVec *out,
                                 const PirInst *copy, PirDiag *diag) {
    PirFunction *fn = &mod->funcs.data[fi];
    PirType vty = copy->ty;
    PirType ety = pir_type_scalar(pir_vec_elem_scalar(vty.u.vec));
    uint32_t lanes = pir_vec_lanes(vty.u.vec);
    uint32_t ln = copy->src_line, lc = copy->loc_idx;

    /* Fast path for vector neg/not: splat + vector sub/xor (2 instructions!). */
    if (copy->op == PIR_OP_NEG || copy->op == PIR_OP_NOT) {
        PirValueId sp = pir_lower_emit_un(mod, fn, blk, out, PIR_OP_SPLAT, vty,
                                          (copy->op == PIR_OP_NEG) ? pir_op_imm_i(0u, false, ety)
                                                                   : pir_op_imm_i(1u, true, ety),
                                          ln, lc, PIR_INVALID_ID);
        if (copy->op == PIR_OP_NEG) {
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SUB, vty, 0u,
                               pir_op_val(sp, vty), copy->operands[0], ln, lc, copy->results[0]);
        } else {
            pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_XOR, vty, 0u,
                               copy->operands[0], pir_op_val(sp, vty), ln, lc, copy->results[0]);
        }
        return true;
    }

    /* General lane-wise expansion for all other vector universal math/bitops/sat/FP ops. */
    PirValueId cur_vec = PIR_INVALID_ID;
    for (uint32_t l = 0u; l < lanes; ++l) {
        fn = &mod->funcs.data[fi];
        PirOperand lops[3];
        for (uint32_t k = 0u; k < copy->operand_count && k < 3u; ++k) {
            PirInst ex = pir_make_inst(PIR_OP_EXTRACT, vty, ln, lc);
            ex.imm_u64 = l; ex.operand_count = 1u; ex.operands = pir_alloc_ops(mod, 1u);
            ex.operands[0] = copy->operands[k];
            ex.results[0]  = pir_fn_new_val(mod, fn, "vex", ety, blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, ex);
            lops[k] = pir_op_val(ex.results[0], ety);
        }
        PirValueId lr = pir_fn_new_val(mod, fn, "vlr", ety, blk, PIR_INVALID_ID, 0u);
        if (!expand_scalar_universal(mod, target, fi, blk, out, copy->op, ety, copy->flags,
                                     lops, copy->operand_count, ln, lc, lr, diag)) {
            return false;
        }
        fn = &mod->funcs.data[fi];
        cur_vec = pir_lower_emit_vec_lane_build(mod, fn, blk, out, vty, ety,
                                                cur_vec, lr, l, lanes,
                                                copy->results[0], ln, lc);
    }
    return true;
}

static bool is_extended_rmw(PirRmwOp r) {
    return r == PIR_RMW_NAND ||
           r == PIR_RMW_MIN_S || r == PIR_RMW_MIN_U ||
           r == PIR_RMW_MAX_S || r == PIR_RMW_MAX_U;
}

static void lower_extended_atomic_rmw(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                                      uint32_t inst_pos, PirInstIdVec *out, const PirInst *copy) {
    PirType ty = copy->ty;
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);
    uint32_t ln = copy->src_line, lc = copy->loc_idx;

    PirMemOrder fail_ord = copy->order;
    if (fail_ord == PIR_ORDER_RELEASE || fail_ord == PIR_ORDER_ACQ_REL) {
        fail_ord = PIR_ORDER_RELAXED;
    } else if (fail_ord == PIR_ORDER_SEQ_CST) {
        fail_ord = PIR_ORDER_ACQUIRE;
    }

    PirInst init_ld = pir_make_inst(PIR_OP_ATOMIC_LOAD, ty, ln, lc);
    init_ld.order = PIR_ORDER_RELAXED;
    init_ld.operand_count = 1u; init_ld.operands = pir_alloc_ops(mod, 1u);
    init_ld.operands[0] = copy->operands[0];
    init_ld.results[0]  = pir_fn_new_val(mod, fn, "rmw_i", ty, blk_id, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, init_ld);

    PirBlockId loop_b = pir_fn_new_block(mod, fn, "rmw_lp", ln);
    PirBlockId done_b = pir_lower_split_block_tail(mod, fn, blk_id, inst_pos + 1u, "rmw_dn", ln);

    PirValueId cur_v = pir_fn_new_val(mod, fn, "rmw_c", ty, loop_b, PIR_INVALID_ID, 0u);
    PIR_VEC_PUSH(&fn->blocks.data[loop_b].params, cur_v);

    /* Rebind original result ValueId directly as done_b's block parameter! */
    PirValueId res_v = copy->results[0];
    if (res_v != PIR_INVALID_ID) {
        fn->values.data[res_v].def_block   = done_b;
        fn->values.data[res_v].def_inst    = PIR_INVALID_ID;
        fn->values.data[res_v].param_index = 0u;
        PIR_VEC_PUSH(&fn->blocks.data[done_b].params, res_v);
    }

    PirOperand init_arg = pir_op_val(init_ld.results[0], ty);
    pir_lower_emit_jmp(mod, fn, out, loop_b, &init_arg, ln, lc);

    PirInstIdVec *lp_out = &fn->blocks.data[loop_b].insts;
    PirOperand cur_op = pir_op_val(cur_v, ty);
    PirValueId nxt_v;
    if (copy->rmw_op == PIR_RMW_NAND) {
        PirValueId an = pir_lower_emit_bin(mod, fn, loop_b, lp_out, PIR_OP_AND, ty, 0u,
                                           cur_op, copy->operands[1], ln, lc, PIR_INVALID_ID);
        nxt_v = pir_lower_emit_bin(mod, fn, loop_b, lp_out, PIR_OP_XOR, ty, 0u,
                                   pir_op_val(an, ty), pir_op_imm_i(1u, true, ty), ln, lc, PIR_INVALID_ID);
    } else {
        PirOpcode cop = (copy->rmw_op == PIR_RMW_MIN_S) ? PIR_OP_CMP_LT_S
                      : (copy->rmw_op == PIR_RMW_MIN_U) ? PIR_OP_CMP_LT_U
                      : (copy->rmw_op == PIR_RMW_MAX_S) ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U;
        PirValueId cc = pir_lower_emit_bin(mod, fn, loop_b, lp_out, cop, ty, 0u,
                                           cur_op, copy->operands[1], ln, lc, PIR_INVALID_ID);
        nxt_v = pir_lower_emit_sel(mod, fn, loop_b, lp_out, ty, pir_op_val(cc, t8),
                                   cur_op, copy->operands[1], ln, lc, PIR_INVALID_ID);
    }

    PirInst cas = pir_make_inst(PIR_OP_ATOMIC_CMPXCHG, ty, ln, lc);
    cas.order      = copy->order;
    cas.fail_order = fail_ord;
    cas.flags      = 0u;
    cas.operand_count = 3u; cas.operands = pir_alloc_ops(mod, 3u);
    cas.operands[0] = copy->operands[0];
    cas.operands[1] = cur_op;
    cas.operands[2] = pir_op_val(nxt_v, ty);
    cas.results[0]  = pir_fn_new_val(mod, fn, "rmw_o", ty, loop_b, PIR_INVALID_ID, 0u);
    cas.results[1]  = pir_fn_new_val(mod, fn, "rmw_ok", t8, loop_b, PIR_INVALID_ID, 1u);
    pir_fn_append_inst(fn, lp_out, cas);

    PirBranchTarget done_bt, loop_bt;
    memset(&done_bt, 0, sizeof(done_bt));
    memset(&loop_bt, 0, sizeof(loop_bt));
    done_bt.target = done_b;
    if (res_v != PIR_INVALID_ID) {
        done_bt.arg_count = 1u;
        done_bt.args      = pir_alloc_ops(mod, 1u);
        done_bt.args[0]   = pir_op_val(cas.results[0], ty);
    }
    loop_bt.target    = loop_b;
    loop_bt.arg_count = 1u;
    loop_bt.args      = pir_alloc_ops(mod, 1u);
    loop_bt.args[0]   = pir_op_val(cas.results[0], ty);
    pir_lower_emit_br_targets(mod, fn, lp_out, pir_op_val(cas.results[1], t8),
                              done_bt, loop_bt, ln, lc);
}

bool pir_lower_universal_ops(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    uint32_t orig_funcs = mod->funcs.len;
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        if (!mod->funcs.data[fi].is_defined || mod->funcs.data[fi].naked_asm != NULL) continue;
        bool has_any = false;
        for (uint32_t i = 0u; i < mod->funcs.data[fi].insts.len; ++i) {
            const PirInst *ins = &mod->funcs.data[fi].insts.data[i];
            if (op_is_universal_math(ins->op) ||
                (ins->op == PIR_OP_ATOMIC_RMW && is_extended_rmw(ins->rmw_op))) {
                has_any = true;
                break;
            }
        }
        if (!has_any) continue;

        for (uint32_t b = 0u; b < mod->funcs.data[fi].blocks.len; ++b) {
            PirInstIdVec new_insts = {0};
            uint32_t old_len = mod->funcs.data[fi].blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = mod->funcs.data[fi].blocks.data[b].insts.data[j];
                PirInst copy  = mod->funcs.data[fi].insts.data[iid];
                if (copy.op == PIR_OP_ATOMIC_RMW && is_extended_rmw(copy.rmw_op)) {
                    lower_extended_atomic_rmw(mod, &mod->funcs.data[fi], b, j, &new_insts, &copy);
                    break;
                } else if (op_is_universal_math(copy.op)) {
                    if (copy.ty.kind == PIR_TYPE_VECTOR) {
                        if (copy.op == PIR_OP_FMA && target->caps.has_hw_vec_fma &&
                            target->caps.max_simd_bits >= 128u) {
                            PIR_VEC_PUSH(&new_insts, iid);
                        } else if (!expand_vec_universal(mod, target, fi, b, &new_insts, &copy, diag)) {
                            PIR_VEC_FREE(&new_insts);
                            return false;
                        }
                    } else if (op_is_native_scalar(target, copy.op, copy.ty)) {
                        PIR_VEC_PUSH(&new_insts, iid);
                    } else {
                        if (!expand_scalar_universal(mod, target, fi, b, &new_insts, copy.op, copy.ty,
                                                     copy.flags, copy.operands, copy.operand_count,
                                                     copy.src_line, copy.loc_idx, copy.results[0], diag)) {
                            PIR_VEC_FREE(&new_insts);
                            return false;
                        }
                    }
                } else {
                    PIR_VEC_PUSH(&new_insts, iid);
                }
            }
            PIR_VEC_FREE(&mod->funcs.data[fi].blocks.data[b].insts);
            mod->funcs.data[fi].blocks.data[b].insts = new_insts;
        }
    }
    return true;
}
