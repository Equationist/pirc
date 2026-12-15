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

static void expand_ovf_or_carry(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                                const PirInst *inst) {
    PirType ty = inst->ty;
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);
    unsigned bits = pir_scalar_bits(ty.u.scalar, 8u);
    uint32_t ln = inst->src_line, lc = inst->loc_idx;
    PirOperand a = inst->operands[0], b = inst->operands[1];
    PirValueId r0 = inst->results[0], r1 = inst->results[1];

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
        if (bits < 64u) {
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
            PirValueId hi = pir_fn_new_val(mod, fn, "mhi", ty, blk, PIR_INVALID_ID, 0u);
            expand_mul_wide_64(mod, fn, blk, out, is_s, a, b, r0, hi, ln, lc);
            if (is_s) {
                PirValueId sgn = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SAR, ty, 0u, pir_op_val(r0, ty), pir_op_imm_i(63u, false, ty), ln, lc, PIR_INVALID_ID);
                pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, ty, 0u, pir_op_val(hi, ty), pir_op_val(sgn, ty), ln, lc, r1);
            } else {
                pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_CMP_NE, ty, 0u, pir_op_val(hi, ty), pir_op_imm_i(0u, false, ty), ln, lc, r1);
            }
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

/* Pure 2-way binary split with tracked [known_lo, known_hi] unsigned bounds:
 *  - Internal nodes (>=4 intervals) emit a single `cmp.lt.u val, pivot; br` (1 cmp + 1 branch).
 *  - Small leaves (<=3 intervals) emit compact linear point/range checks (with known-bound elision).
 *  - Any 1-interval leaf covering [known_lo, known_hi] emits an unconditional jmp (0 compares). */
static void emit_switch_node(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                             PirInstIdVec *cur_out, PirType ty, PirOperand val,
                             const SwitchInterval *ivs, int lo, int hi,
                             uint64_t known_lo, uint64_t known_hi,
                             PirBranchTarget def_bt, uint32_t ln, uint32_t lc) {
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
                         next_known_lo, known_hi, def_bt, ln, lc);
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
                     known_lo, pivot - 1u, def_bt, ln, lc);
    emit_switch_node(mod, fn, right_blk, NULL, ty, val, ivs, mid, hi,
                     pivot, known_hi, def_bt, ln, lc);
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
                     ivs, 0, (int)niv - 1, 0u, mask, sw->targets[0], sw->src_line, sw->loc_idx);
    free(ivs);
}

/* If a range switch expands to <=256 point cases and qualifies for a target jump table,
 * replace its case array with expanded point cases in-place and return true. */
static bool try_expand_range_switch_for_jtable(PirModule *mod, PirInst *sw,
                                               const PirTargetSpec *target) {
    unsigned bits = pir_scalar_bits(sw->ty.u.scalar, target->ptr_bytes);
    uint64_t mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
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
                if (uhi < ulo || (uhi - ulo) >= 256u) return false;
                total += (uhi - ulo) + 1u;
            } else {
                if ((mask - ulo) >= 256u || uhi >= 256u) return false;
                total += (mask - ulo + 1u) + (uhi + 1u);
            }
        }
        if (total > 256u) return false;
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
        if (l == 0u) {
            PirInst sp = pir_make_inst(PIR_OP_SPLAT, dst_vty, ln, lc);
            sp.operand_count = 1u; sp.operands = pir_alloc_ops(mod, 1u);
            sp.operands[0] = pir_op_val(sc.results[0], dst_ety);
            sp.results[0]  = (lanes == 1u) ? copy->results[0]
                                           : pir_fn_new_val(mod, fn, "vtv", dst_vty, blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, sp);
            cur_vec = sp.results[0];
        } else {
            PirInst ins = pir_make_inst(PIR_OP_INSERT, dst_vty, ln, lc);
            ins.imm_u64 = l; ins.operand_count = 2u; ins.operands = pir_alloc_ops(mod, 2u);
            ins.operands[0] = pir_op_val(cur_vec, dst_vty);
            ins.operands[1] = pir_op_val(sc.results[0], dst_ety);
            ins.results[0]  = (l + 1u == lanes) ? copy->results[0]
                                                : pir_fn_new_val(mod, fn, "vtv", dst_vty, blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, ins);
            cur_vec = ins.results[0];
        }
    }
}

bool pir_legalize_optional_ops(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    const PirBackendCaps *c = &target->caps;
    bool narrow_i64 = (c->max_int_bits > 0u && c->max_int_bits < 64u);
    bool narrow_i32 = (c->max_int_bits > 0u && c->max_int_bits < 32u);
    unsigned max_ib = (c->max_int_bits > 0u) ? (unsigned)c->max_int_bits : 64u;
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
                    PirInstIdVec tmp = {0};
                    uint32_t blen = fn->blocks.data[b].insts.len;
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

        /* Loop with dynamic fn->blocks.len so continuation blocks split by trap_if
         * are also scanned for subsequent instructions / trap_ifs. */
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec new_insts = {0};
            uint32_t old_len = fn->blocks.data[b].insts.len;

            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                uint32_t ln = copy.src_line, lc = copy.loc_idx;
                bool is_op_i64  = (copy.ty.kind == PIR_TYPE_SCALAR && copy.ty.u.scalar == PIR_SCALAR_I64);
                bool is_op_i32  = (copy.ty.kind == PIR_TYPE_SCALAR && copy.ty.u.scalar == PIR_SCALAR_I32);
                bool is_op_wide = (narrow_i64 && is_op_i64) || (narrow_i32 && is_op_i32);

                if (!c->has_trap_if && copy.op == PIR_OP_TRAP_IF) {
                    PirBlockId trap_blk = pir_fn_new_block(mod, fn, "tif_t", ln);
                    PirBlockId cont_blk = pir_lower_split_block_tail(mod, fn, b, j + 1u, "tif_c", ln);
                    PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                    pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);
                    pir_lower_emit_br(mod, fn, &new_insts, copy.operands[0], trap_blk, cont_blk, ln, lc);
                    break;
                } else if ((!c->has_ovf_ops || is_op_wide) &&
                    (copy.op == PIR_OP_ADD_OVF_S || copy.op == PIR_OP_ADD_OVF_U ||
                     copy.op == PIR_OP_SUB_OVF_S || copy.op == PIR_OP_SUB_OVF_U ||
                     copy.op == PIR_OP_MUL_OVF_S || copy.op == PIR_OP_MUL_OVF_U)) {
                    expand_ovf_or_carry(mod, fn, b, &new_insts, &copy);
                } else if ((!c->has_ovf_ops || !c->has_add_carry || is_op_wide) &&
                           (copy.op == PIR_OP_ADD_CARRY || copy.op == PIR_OP_SUB_BORROW)) {
                    expand_ovf_or_carry(mod, fn, b, &new_insts, &copy);
                } else if (copy.ty.kind == PIR_TYPE_SCALAR &&
                           (copy.op == PIR_OP_ADD || copy.op == PIR_OP_SUB || copy.op == PIR_OP_MUL) &&
                           (copy.flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u &&
                           (!c->has_trap_arith ||
                            (!c->has_mul_wide && copy.op == PIR_OP_MUL &&
                             pir_scalar_bits(copy.ty.u.scalar, target->ptr_bytes) == max_ib))) {
                    bool is_s = (copy.flags & PIR_FLAG_TRAP_S) != 0u;
                    PirOpcode ovf_op = (copy.op == PIR_OP_ADD)
                                       ? (is_s ? PIR_OP_ADD_OVF_S : PIR_OP_ADD_OVF_U)
                                       : (copy.op == PIR_OP_SUB)
                                       ? (is_s ? PIR_OP_SUB_OVF_S : PIR_OP_SUB_OVF_U)
                                       : (is_s ? PIR_OP_MUL_OVF_S : PIR_OP_MUL_OVF_U);
                    PirValueId ovf = pir_fn_new_val(mod, fn, "tovf", t8, b, PIR_INVALID_ID, 0u);
                    PirInst ov = copy;
                    ov.op         = ovf_op;
                    ov.flags      = 0u;
                    ov.results[0] = copy.results[0];
                    ov.results[1] = ovf;
                    bool must_expand_ovf = !c->has_ovf_ops || is_op_wide ||
                                           (!c->has_mul_wide && copy.op == PIR_OP_MUL &&
                                            pir_scalar_bits(copy.ty.u.scalar, target->ptr_bytes) == max_ib);
                    if (must_expand_ovf) {
                        expand_ovf_or_carry(mod, fn, b, &new_insts, &ov);
                    } else {
                        pir_fn_append_inst(fn, &new_insts, ov);
                    }
                    if (c->has_trap_if) {
                        PirInst tif = pir_make_inst(PIR_OP_TRAP_IF, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                        tif.operand_count = 1u; tif.operands = pir_alloc_ops(mod, 1u);
                        tif.operands[0] = pir_op_val(ovf, t8);
                        pir_fn_append_inst(fn, &new_insts, tif);
                    } else {
                        PirBlockId trap_blk = pir_fn_new_block(mod, fn, "ta_t", ln);
                        PirBlockId cont_blk = pir_lower_split_block_tail(mod, fn, b, j + 1u, "ta_c", ln);
                        PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                        pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);
                        pir_lower_emit_br(mod, fn, &new_insts, pir_op_val(ovf, t8),
                                          trap_blk, cont_blk, ln, lc);
                        break;
                    }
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
                    if (c->has_trap_if) {
                        PirInst tif = pir_make_inst(PIR_OP_TRAP_IF, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                        tif.operand_count = 1u; tif.operands = pir_alloc_ops(mod, 1u);
                        tif.operands[0] = pir_op_val(bad, t8);
                        pir_fn_append_inst(fn, &new_insts, tif);
                        PIR_VEC_PUSH(&new_insts, iid);
                    } else {
                        PirBlockId trap_blk = pir_fn_new_block(mod, fn, "sh_t", ln);
                        PirBlockId cont_blk = pir_lower_split_block_tail(mod, fn, b, j, "sh_c", ln);
                        PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                        pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);
                        pir_lower_emit_br(mod, fn, &new_insts, pir_op_val(bad, t8),
                                          trap_blk, cont_blk, ln, lc);
                        break;
                    }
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
                    double dmin = 0.0, dmax_excl = 0.0;
                    if (is_s) {
                        if (dsc == PIR_SCALAR_I8)       { dmin = -128.0; dmax_excl = 128.0; }
                        else if (dsc == PIR_SCALAR_I16) { dmin = -32768.0; dmax_excl = 32768.0; }
                        else if (dsc == PIR_SCALAR_I32) { dmin = -2147483648.0; dmax_excl = 2147483648.0; }
                        else                            { dmin = -9223372036854775808.0; dmax_excl = 9223372036854775808.0; }
                    } else {
                        dmin = 0.0;
                        if (dsc == PIR_SCALAR_I8)       { dmax_excl = 256.0; }
                        else if (dsc == PIR_SCALAR_I16) { dmax_excl = 65536.0; }
                        else if (dsc == PIR_SCALAR_I32) { dmax_excl = 4294967296.0; }
                        else                            { dmax_excl = 18446744073709551616.0; }
                    }
                    double dmin_m1 = dmin - 1.0;
                    bool use_ule = s32 ? ((float)dmin_m1 < (float)dmin) : (dmin_m1 < dmin);
                    double dlo_cmp = use_ule ? dmin_m1 : dmin;
                    uint64_t bmin = 0u, bmax = 0u;
                    if (s32) {
                        float fmin = (float)dlo_cmp, fmax = (float)dmax_excl;
                        uint32_t umin = 0u, umax = 0u;
                        memcpy(&umin, &fmin, 4u); memcpy(&umax, &fmax, 4u);
                        bmin = (uint64_t)umin; bmax = (uint64_t)umax;
                    } else {
                        memcpy(&bmin, &dlo_cmp, 8u); memcpy(&bmax, &dmax_excl, 8u);
                    }
                    PirOperand fop = copy.operands[0];
                    fop.has_explicit_type = false;
                    PirOperand lo_op = pir_op_imm_f(bmin, fty);
                    PirOperand hi_op = pir_op_imm_f(bmax, fty);
                    if (s32) {
                        lo_op.u.imm_float.f32_bits = (uint32_t)bmin; lo_op.u.imm_float.has_f32_bits = true;
                        hi_op.u.imm_float.f32_bits = (uint32_t)bmax; hi_op.u.imm_float.has_f32_bits = true;
                    }
                    PirValueId too_lo = pir_lower_emit_bin(mod, fn, b, &new_insts,
                                                           use_ule ? PIR_OP_FCMP_ULE : PIR_OP_FCMP_ULT,
                                                           fty, 0u, fop, lo_op, ln, lc, PIR_INVALID_ID);
                    PirValueId too_hi = pir_lower_emit_bin(mod, fn, b, &new_insts,
                                                           PIR_OP_FCMP_OGE,
                                                           fty, 0u, fop, hi_op, ln, lc, PIR_INVALID_ID);
                    PirValueId bad = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_OR, t8, 0u,
                                                        pir_op_val(too_lo, t8), pir_op_val(too_hi, t8),
                                                        ln, lc, PIR_INVALID_ID);
                    fn->insts.data[iid].flags = (copy.flags & ~(uint32_t)PIR_FLAG_TRAP) | PIR_FLAG_UNSAFE;
                    if (c->has_trap_if) {
                        PirInst tif = pir_make_inst(PIR_OP_TRAP_IF, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                        tif.operand_count = 1u; tif.operands = pir_alloc_ops(mod, 1u);
                        tif.operands[0] = pir_op_val(bad, t8);
                        pir_fn_append_inst(fn, &new_insts, tif);
                        PIR_VEC_PUSH(&new_insts, iid);
                    } else {
                        PirBlockId trap_blk = pir_fn_new_block(mod, fn, "fp_t", ln);
                        PirBlockId cont_blk = pir_lower_split_block_tail(mod, fn, b, j, "fp_c", ln);
                        PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                        pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);
                        pir_lower_emit_br(mod, fn, &new_insts, pir_op_val(bad, t8),
                                          trap_blk, cont_blk, ln, lc);
                        break;
                    }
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

            /* Pop the switch terminator and emit coalesced ranges / 2-way BST in its place. */
            fn->blocks.data[b].insts.len = ninst - 1u;
            lower_switch_to_bst(mod, fn, b, NULL, &copy, target);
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
        return c->has_hw_rot &&
               ((ty.u.scalar == PIR_SCALAR_I32 && max_int >= 32u) ||
                (ty.u.scalar == PIR_SCALAR_I64 && max_int >= 64u));
    }
    if (op == PIR_OP_BITREV) {
        return c->has_hw_bitrev &&
               ((ty.u.scalar == PIR_SCALAR_I32 && max_int >= 32u) ||
                (ty.u.scalar == PIR_SCALAR_I64 && max_int >= 64u));
    }
    if (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64) {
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
        if (l == 0u) {
            PirInst sp = pir_make_inst(PIR_OP_SPLAT, vty, ln, lc);
            sp.operand_count = 1u; sp.operands = pir_alloc_ops(mod, 1u);
            sp.operands[0] = pir_op_val(lr, ety);
            sp.results[0]  = (lanes == 1u) ? copy->results[0]
                                           : pir_fn_new_val(mod, fn, "vrv", vty, blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, sp);
            cur_vec = sp.results[0];
        } else {
            PirInst ins = pir_make_inst(PIR_OP_INSERT, vty, ln, lc);
            ins.imm_u64 = l; ins.operand_count = 2u; ins.operands = pir_alloc_ops(mod, 2u);
            ins.operands[0] = pir_op_val(cur_vec, vty);
            ins.operands[1] = pir_op_val(lr, ety);
            ins.results[0]  = (l + 1u == lanes) ? copy->results[0]
                                                : pir_fn_new_val(mod, fn, "vrv", vty, blk, PIR_INVALID_ID, 0u);
            pir_fn_append_inst(fn, out, ins);
            cur_vec = ins.results[0];
        }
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
