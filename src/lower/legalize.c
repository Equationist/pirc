/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "lower/lower.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PirValueId emit2(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                        PirOpcode op, PirType ty, uint32_t flags,
                        PirOperand a, PirOperand b, uint32_t ln, uint32_t lc, PirValueId preset) {
    PirInst ins = pir_make_inst(op, ty, ln, lc);
    ins.flags         = flags;
    ins.operand_count = 2u;
    ins.operands      = pir_alloc_ops(mod, 2u);
    ins.operands[0]   = a;
    ins.operands[1]   = b;
    PirType rty = (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)
                  ? pir_type_scalar(PIR_SCALAR_I8) : ty;
    ins.results[0] = (preset != PIR_INVALID_ID)
                     ? preset : pir_fn_new_val(mod, fn, "lg", rty, blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, ins);
    return ins.results[0];
}

static PirValueId emit1(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                        PirOpcode op, PirType ty, PirOperand a,
                        uint32_t ln, uint32_t lc, PirValueId preset) {
    PirInst ins = pir_make_inst(op, ty, ln, lc);
    ins.operand_count = 1u;
    ins.operands      = pir_alloc_ops(mod, 1u);
    ins.operands[0]   = a;
    ins.results[0]    = (preset != PIR_INVALID_ID)
                        ? preset : pir_fn_new_val(mod, fn, "lg", ty, blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, ins);
    return ins.results[0];
}

/* Expand 64x64->128 mul_wide into 32-bit partial products. */
static void expand_mul_wide_64(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                               bool is_signed, PirOperand a, PirOperand b,
                               PirValueId rlo, PirValueId rhi, uint32_t ln, uint32_t lc) {
    PirType t64 = pir_type_scalar(PIR_SCALAR_I64);
    PirOperand m32 = pir_op_imm_i(0xFFFFFFFFu, false, t64);
    PirOperand s32 = pir_op_imm_i(32u, false, t64);

    PirValueId a0 = emit2(mod, fn, blk, out, PIR_OP_AND, t64, 0u, a, m32, ln, lc, PIR_INVALID_ID);
    PirValueId a1 = emit2(mod, fn, blk, out, PIR_OP_SHR, t64, PIR_FLAG_MASK, a, s32, ln, lc, PIR_INVALID_ID);
    PirValueId b0 = emit2(mod, fn, blk, out, PIR_OP_AND, t64, 0u, b, m32, ln, lc, PIR_INVALID_ID);
    PirValueId b1 = emit2(mod, fn, blk, out, PIR_OP_SHR, t64, PIR_FLAG_MASK, b, s32, ln, lc, PIR_INVALID_ID);

    PirValueId p00 = emit2(mod, fn, blk, out, PIR_OP_MUL, t64, 0u, pir_op_val(a0, t64), pir_op_val(b0, t64), ln, lc, PIR_INVALID_ID);
    PirValueId p01 = emit2(mod, fn, blk, out, PIR_OP_MUL, t64, 0u, pir_op_val(a0, t64), pir_op_val(b1, t64), ln, lc, PIR_INVALID_ID);
    PirValueId p10 = emit2(mod, fn, blk, out, PIR_OP_MUL, t64, 0u, pir_op_val(a1, t64), pir_op_val(b0, t64), ln, lc, PIR_INVALID_ID);
    PirValueId p11 = emit2(mod, fn, blk, out, PIR_OP_MUL, t64, 0u, pir_op_val(a1, t64), pir_op_val(b1, t64), ln, lc, PIR_INVALID_ID);

    PirValueId p00_hi = emit2(mod, fn, blk, out, PIR_OP_SHR, t64, PIR_FLAG_MASK, pir_op_val(p00, t64), s32, ln, lc, PIR_INVALID_ID);
    PirValueId p01_lo = emit2(mod, fn, blk, out, PIR_OP_AND, t64, 0u, pir_op_val(p01, t64), m32, ln, lc, PIR_INVALID_ID);
    PirValueId p10_lo = emit2(mod, fn, blk, out, PIR_OP_AND, t64, 0u, pir_op_val(p10, t64), m32, ln, lc, PIR_INVALID_ID);
    PirValueId mid0   = emit2(mod, fn, blk, out, PIR_OP_ADD, t64, 0u, pir_op_val(p00_hi, t64), pir_op_val(p01_lo, t64), ln, lc, PIR_INVALID_ID);
    PirValueId mid    = emit2(mod, fn, blk, out, PIR_OP_ADD, t64, 0u, pir_op_val(mid0, t64), pir_op_val(p10_lo, t64), ln, lc, PIR_INVALID_ID);

    PirValueId p00_lo = emit2(mod, fn, blk, out, PIR_OP_AND, t64, 0u, pir_op_val(p00, t64), m32, ln, lc, PIR_INVALID_ID);
    PirValueId mid_sh = emit2(mod, fn, blk, out, PIR_OP_SHL, t64, PIR_FLAG_MASK, pir_op_val(mid, t64), s32, ln, lc, PIR_INVALID_ID);
    emit2(mod, fn, blk, out, PIR_OP_OR, t64, 0u, pir_op_val(p00_lo, t64), pir_op_val(mid_sh, t64), ln, lc, rlo);

    PirValueId p01_hi = emit2(mod, fn, blk, out, PIR_OP_SHR, t64, PIR_FLAG_MASK, pir_op_val(p01, t64), s32, ln, lc, PIR_INVALID_ID);
    PirValueId p10_hi = emit2(mod, fn, blk, out, PIR_OP_SHR, t64, PIR_FLAG_MASK, pir_op_val(p10, t64), s32, ln, lc, PIR_INVALID_ID);
    PirValueId mid_hi = emit2(mod, fn, blk, out, PIR_OP_SHR, t64, PIR_FLAG_MASK, pir_op_val(mid, t64), s32, ln, lc, PIR_INVALID_ID);
    PirValueId h0 = emit2(mod, fn, blk, out, PIR_OP_ADD, t64, 0u, pir_op_val(p11, t64), pir_op_val(p01_hi, t64), ln, lc, PIR_INVALID_ID);
    PirValueId h1 = emit2(mod, fn, blk, out, PIR_OP_ADD, t64, 0u, pir_op_val(h0, t64), pir_op_val(p10_hi, t64), ln, lc, PIR_INVALID_ID);

    if (!is_signed) {
        emit2(mod, fn, blk, out, PIR_OP_ADD, t64, 0u, pir_op_val(h1, t64), pir_op_val(mid_hi, t64), ln, lc, rhi);
    } else {
        PirValueId hu  = emit2(mod, fn, blk, out, PIR_OP_ADD, t64, 0u, pir_op_val(h1, t64), pir_op_val(mid_hi, t64), ln, lc, PIR_INVALID_ID);
        PirValueId sa  = emit2(mod, fn, blk, out, PIR_OP_SAR, t64, PIR_FLAG_MASK, a, pir_op_imm_i(63u, false, t64), ln, lc, PIR_INVALID_ID);
        PirValueId sb  = emit2(mod, fn, blk, out, PIR_OP_SAR, t64, PIR_FLAG_MASK, b, pir_op_imm_i(63u, false, t64), ln, lc, PIR_INVALID_ID);
        PirValueId ca  = emit2(mod, fn, blk, out, PIR_OP_AND, t64, 0u, pir_op_val(sa, t64), b, ln, lc, PIR_INVALID_ID);
        PirValueId cb  = emit2(mod, fn, blk, out, PIR_OP_AND, t64, 0u, pir_op_val(sb, t64), a, ln, lc, PIR_INVALID_ID);
        PirValueId hs0 = emit2(mod, fn, blk, out, PIR_OP_SUB, t64, 0u, pir_op_val(hu, t64), pir_op_val(ca, t64), ln, lc, PIR_INVALID_ID);
        emit2(mod, fn, blk, out, PIR_OP_SUB, t64, 0u, pir_op_val(hs0, t64), pir_op_val(cb, t64), ln, lc, rhi);
    }
}

/* SWAR popcnt on any scalar integer width (8, 16, 32, 64). */
static PirValueId emit_popcnt_swar(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                                   PirType ty, PirOperand x, uint32_t ln, uint32_t lc, PirValueId preset) {
    unsigned bits = pir_scalar_bits(ty.u.scalar, 8u);
    uint64_t mask = (bits == 64u) ? UINT64_MAX : (((uint64_t)1u << bits) - 1u);

    /* Stage 1: pairs */
    PirValueId s1 = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, x, pir_op_imm_i(1u, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId m1 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(s1, ty), pir_op_imm_i(0x5555555555555555ULL & mask, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId r1 = emit2(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, x, pir_op_val(m1, ty), ln, lc, PIR_INVALID_ID);

    /* Stage 2: nibbles */
    PirOperand m33 = pir_op_imm_i(0x3333333333333333ULL & mask, false, ty);
    PirValueId a2  = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(r1, ty), m33, ln, lc, PIR_INVALID_ID);
    PirValueId s2  = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, pir_op_val(r1, ty), pir_op_imm_i(2u, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId b2  = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(s2, ty), m33, ln, lc, PIR_INVALID_ID);
    PirValueId r2  = emit2(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(a2, ty), pir_op_val(b2, ty), ln, lc, PIR_INVALID_ID);

    /* Stage 3: bytes */
    PirValueId s3  = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, pir_op_val(r2, ty), pir_op_imm_i(4u, false, ty), ln, lc, PIR_INVALID_ID);
    PirValueId c3  = emit2(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(r2, ty), pir_op_val(s3, ty), ln, lc, PIR_INVALID_ID);
    PirValueId r3  = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(c3, ty), pir_op_imm_i(0x0F0F0F0F0F0F0F0FULL & mask, false, ty), ln, lc, bits == 8u ? preset : PIR_INVALID_ID);
    if (bits == 8u) return r3;

    /* Horizontal byte sum via multiply + shift */
    PirValueId mul = emit2(mod, fn, blk, out, PIR_OP_MUL, ty, 0u, pir_op_val(r3, ty), pir_op_imm_i(0x0101010101010101ULL & mask, false, ty), ln, lc, PIR_INVALID_ID);
    return emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, pir_op_val(mul, ty), pir_op_imm_i(bits - 8u, false, ty), ln, lc, preset);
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
            PirValueId s = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, cur, pir_op_imm_i(sh, false, ty), ln, lc, PIR_INVALID_ID);
            PirValueId o = emit2(mod, fn, blk, out, PIR_OP_OR, ty, 0u, cur, pir_op_val(s, ty), ln, lc, PIR_INVALID_ID);
            cur = pir_op_val(o, ty);
        }
        PirValueId pc = emit_popcnt_swar(mod, fn, blk, out, ty, cur, ln, lc, PIR_INVALID_ID);
        emit2(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, pir_op_imm_i(bits, false, ty), pir_op_val(pc, ty), ln, lc, res);
    } else if (inst->op == PIR_OP_CTZ) {
        /* popcnt((~x) & (x - 1)): handles x == 0 -> bits automatically! */
        uint64_t all1 = (bits == 64u) ? UINT64_MAX : (((uint64_t)1u << bits) - 1u);
        PirValueId nx = emit2(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, x, pir_op_imm_i(all1, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId xm = emit2(mod, fn, blk, out, PIR_OP_SUB, ty, 0u, x, pir_op_imm_i(1u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId m  = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(nx, ty), pir_op_val(xm, ty), ln, lc, PIR_INVALID_ID);
        emit_popcnt_swar(mod, fn, blk, out, ty, pir_op_val(m, ty), ln, lc, res);
    } else { /* PIR_OP_BSWAP */
        unsigned nbytes = bits / 8u;
        PirValueId acc = PIR_INVALID_ID;
        for (unsigned i = 0u; i < nbytes; ++i) {
            unsigned src_sh = i * 8u;
            unsigned dst_sh = (nbytes - 1u - i) * 8u;
            PirOperand b_op = x;
            if (src_sh > 0u) {
                PirValueId s = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, b_op, pir_op_imm_i(src_sh, false, ty), ln, lc, PIR_INVALID_ID);
                b_op = pir_op_val(s, ty);
            }
            PirValueId masked = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, b_op, pir_op_imm_i(0xFFu, false, ty), ln, lc, PIR_INVALID_ID);
            PirOperand placed = pir_op_val(masked, ty);
            if (dst_sh > 0u) {
                PirValueId l = emit2(mod, fn, blk, out, PIR_OP_SHL, ty, PIR_FLAG_MASK, placed, pir_op_imm_i(dst_sh, false, ty), ln, lc, PIR_INVALID_ID);
                placed = pir_op_val(l, ty);
            }
            if (i == 0u) {
                acc = placed.u.val;
            } else {
                acc = emit2(mod, fn, blk, out, PIR_OP_OR, ty, 0u, pir_op_val(acc, ty), placed,
                            ln, lc, (i + 1u == nbytes) ? res : PIR_INVALID_ID);
            }
        }
    }
}

static PirOperand ensure_val(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                             PirOperand op, uint32_t ln, uint32_t lc) {
    if (op.kind == PIR_OPER_VAL) return op;
    PirValueId v = emit1(mod, fn, blk, out, PIR_OP_CONST, op.type, op, ln, lc, PIR_INVALID_ID);
    return pir_op_val(v, op.type);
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
        emit2(mod, fn, blk, out, PIR_OP_ADD, ty, PIR_FLAG_WRAP, a, b, ln, lc, r0);
        emit2(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(r0, ty), a, ln, lc, r1);
    } else if (inst->op == PIR_OP_SUB_OVF_U) {
        emit2(mod, fn, blk, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP, a, b, ln, lc, r0);
        emit2(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, a, b, ln, lc, r1);
    } else if (inst->op == PIR_OP_ADD_OVF_S) {
        emit2(mod, fn, blk, out, PIR_OP_ADD, ty, PIR_FLAG_WRAP, a, b, ln, lc, r0);
        PirValueId t1 = emit2(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, pir_op_val(r0, ty), a, ln, lc, PIR_INVALID_ID);
        PirValueId t2 = emit2(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, pir_op_val(r0, ty), b, ln, lc, PIR_INVALID_ID);
        PirValueId t3 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(t1, ty), pir_op_val(t2, ty), ln, lc, PIR_INVALID_ID);
        emit2(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty, 0u, pir_op_val(t3, ty), pir_op_imm_i(0u, false, ty), ln, lc, r1);
    } else if (inst->op == PIR_OP_SUB_OVF_S) {
        emit2(mod, fn, blk, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP, a, b, ln, lc, r0);
        PirValueId t1 = emit2(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, a, b, ln, lc, PIR_INVALID_ID);
        PirValueId t2 = emit2(mod, fn, blk, out, PIR_OP_XOR, ty, 0u, a, pir_op_val(r0, ty), ln, lc, PIR_INVALID_ID);
        PirValueId t3 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(t1, ty), pir_op_val(t2, ty), ln, lc, PIR_INVALID_ID);
        emit2(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty, 0u, pir_op_val(t3, ty), pir_op_imm_i(0u, false, ty), ln, lc, r1);
    } else if (inst->op == PIR_OP_MUL_OVF_U || inst->op == PIR_OP_MUL_OVF_S) {
        bool is_s = (inst->op == PIR_OP_MUL_OVF_S);
        if (bits < 64u) {
            PirType wty = pir_type_scalar(bits == 8u ? PIR_SCALAR_I16 : (bits == 16u ? PIR_SCALAR_I32 : PIR_SCALAR_I64));
            PirOpcode ext = is_s ? PIR_OP_SEXT : PIR_OP_ZEXT;
            PirOperand va = ensure_val(mod, fn, blk, out, a, ln, lc);
            PirOperand vb = ensure_val(mod, fn, blk, out, b, ln, lc);
            PirValueId wa = emit1(mod, fn, blk, out, ext, wty, va, ln, lc, PIR_INVALID_ID);
            PirValueId wb = emit1(mod, fn, blk, out, ext, wty, vb, ln, lc, PIR_INVALID_ID);
            PirValueId wp = emit2(mod, fn, blk, out, PIR_OP_MUL, wty, 0u, pir_op_val(wa, wty), pir_op_val(wb, wty), ln, lc, PIR_INVALID_ID);
            emit1(mod, fn, blk, out, PIR_OP_TRUNC, ty, pir_op_val(wp, wty), ln, lc, r0);
            if (is_s) {
                PirValueId back = emit1(mod, fn, blk, out, PIR_OP_SEXT, wty, pir_op_val(r0, ty), ln, lc, PIR_INVALID_ID);
                emit2(mod, fn, blk, out, PIR_OP_CMP_NE, wty, 0u, pir_op_val(wp, wty), pir_op_val(back, wty), ln, lc, r1);
            } else {
                PirValueId hi = emit2(mod, fn, blk, out, PIR_OP_SHR, wty, PIR_FLAG_MASK, pir_op_val(wp, wty), pir_op_imm_i(bits, false, wty), ln, lc, PIR_INVALID_ID);
                emit2(mod, fn, blk, out, PIR_OP_CMP_NE, wty, 0u, pir_op_val(hi, wty), pir_op_imm_i(0u, false, wty), ln, lc, r1);
            }
        } else {
            PirValueId hi = pir_fn_new_val(mod, fn, "mhi", ty, blk, PIR_INVALID_ID, 0u);
            expand_mul_wide_64(mod, fn, blk, out, is_s, a, b, r0, hi, ln, lc);
            if (is_s) {
                PirValueId sgn = emit2(mod, fn, blk, out, PIR_OP_SAR, ty, PIR_FLAG_MASK, pir_op_val(r0, ty), pir_op_imm_i(63u, false, ty), ln, lc, PIR_INVALID_ID);
                emit2(mod, fn, blk, out, PIR_OP_CMP_NE, ty, 0u, pir_op_val(hi, ty), pir_op_val(sgn, ty), ln, lc, r1);
            } else {
                emit2(mod, fn, blk, out, PIR_OP_CMP_NE, ty, 0u, pir_op_val(hi, ty), pir_op_imm_i(0u, false, ty), ln, lc, r1);
            }
        }
    } else if (inst->op == PIR_OP_ADD_CARRY || inst->op == PIR_OP_SUB_BORROW) {
        PirValueId c_bit = emit2(mod, fn, blk, out, PIR_OP_AND, t8, 0u, inst->operands[2], pir_op_imm_i(1u, false, t8), ln, lc, PIR_INVALID_ID);
        PirOperand c_ext = (bits == 8u) ? pir_op_val(c_bit, t8)
                                        : pir_op_val(emit1(mod, fn, blk, out, PIR_OP_ZEXT, ty, pir_op_val(c_bit, t8), ln, lc, PIR_INVALID_ID), ty);
        if (inst->op == PIR_OP_ADD_CARRY) {
            PirValueId s1 = emit2(mod, fn, blk, out, PIR_OP_ADD, ty, PIR_FLAG_WRAP, a, b, ln, lc, PIR_INVALID_ID);
            PirValueId o1 = emit2(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(s1, ty), a, ln, lc, PIR_INVALID_ID);
            emit2(mod, fn, blk, out, PIR_OP_ADD, ty, PIR_FLAG_WRAP, pir_op_val(s1, ty), c_ext, ln, lc, r0);
            PirValueId o2 = emit2(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(r0, ty), pir_op_val(s1, ty), ln, lc, PIR_INVALID_ID);
            emit2(mod, fn, blk, out, PIR_OP_OR, t8, 0u, pir_op_val(o1, t8), pir_op_val(o2, t8), ln, lc, r1);
        } else {
            PirValueId o1 = emit2(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, a, b, ln, lc, PIR_INVALID_ID);
            PirValueId d1 = emit2(mod, fn, blk, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP, a, b, ln, lc, PIR_INVALID_ID);
            PirValueId o2 = emit2(mod, fn, blk, out, PIR_OP_CMP_LT_U, ty, 0u, pir_op_val(d1, ty), c_ext, ln, lc, PIR_INVALID_ID);
            emit2(mod, fn, blk, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP, pir_op_val(d1, ty), c_ext, ln, lc, r0);
            emit2(mod, fn, blk, out, PIR_OP_OR, t8, 0u, pir_op_val(o1, t8), pir_op_val(o2, t8), ln, lc, r1);
        }
    }
}

/* =========================================================================
 * Switch (Point & Inclusive Range) -> Balanced Binary Search Tree Lowering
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

static void emit_switch_node(PirModule *mod, PirFunction *fn, PirBlockId blk_id,
                             PirInstIdVec *cur_out, PirType ty, PirOperand val,
                             const SwitchInterval *ivs, int lo, int hi,
                             PirBranchTarget def_bt, uint32_t ln, uint32_t lc) {
    PirInstIdVec *out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
    if (lo > hi) {
        PirInst j = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
        j.targets[0] = clone_branch_target(mod, def_bt);
        pir_fn_append_inst(fn, out, j);
        return;
    }
    int mid = lo + (hi - lo) / 2;
    PirOperand lo_op = pir_op_imm_i(ivs[mid].lo, false, ty);
    PirValueId matched;
    if (ivs[mid].lo == ivs[mid].hi) {
        matched = emit2(mod, fn, blk_id, out, PIR_OP_CMP_EQ, ty, 0u, val, lo_op, ln, lc, PIR_INVALID_ID);
    } else {
        PirValueId diff = emit2(mod, fn, blk_id, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP,
                                val, lo_op, ln, lc, PIR_INVALID_ID);
        PirOperand span = pir_op_imm_i(ivs[mid].hi - ivs[mid].lo, false, ty);
        matched = emit2(mod, fn, blk_id, out, PIR_OP_CMP_LE_U, ty, 0u,
                        pir_op_val(diff, ty), span, ln, lc, PIR_INVALID_ID);
    }
    if (lo == hi) {
        PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
        br.operand_count = 1u; br.operands = pir_alloc_ops(mod, 1u);
        br.operands[0] = pir_op_val(matched, pir_type_scalar(PIR_SCALAR_I8));
        br.targets[0]  = clone_branch_target(mod, ivs[mid].target);
        br.targets[1]  = clone_branch_target(mod, def_bt);
        pir_fn_append_inst(fn, out, br);
        return;
    }

    PirBlockId ne_blk = pir_fn_new_block(mod, fn, "sw", ln);
    /* Re-fetch out if cur_out == NULL because pir_fn_new_block may realloc fn->blocks.data! */
    out = cur_out ? cur_out : &fn->blocks.data[blk_id].insts;
    PirInst br_eq = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    br_eq.operand_count = 1u; br_eq.operands = pir_alloc_ops(mod, 1u);
    br_eq.operands[0] = pir_op_val(matched, pir_type_scalar(PIR_SCALAR_I8));
    br_eq.targets[0]  = clone_branch_target(mod, ivs[mid].target);
    br_eq.targets[1].target = ne_blk;
    pir_fn_append_inst(fn, out, br_eq);

    PirBlockId lo_blk = pir_fn_new_block(mod, fn, "sw", ln);
    PirBlockId hi_blk = pir_fn_new_block(mod, fn, "sw", ln);
    PirValueId lt = emit2(mod, fn, ne_blk, &fn->blocks.data[ne_blk].insts,
                          PIR_OP_CMP_LT_U, ty, 0u, val, lo_op, ln, lc, PIR_INVALID_ID);
    PirInst br_lt = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    br_lt.operand_count = 1u; br_lt.operands = pir_alloc_ops(mod, 1u);
    br_lt.operands[0] = pir_op_val(lt, pir_type_scalar(PIR_SCALAR_I8));
    br_lt.targets[0].target = lo_blk;
    br_lt.targets[1].target = hi_blk;
    pir_fn_append_inst(fn, &fn->blocks.data[ne_blk].insts, br_lt);

    emit_switch_node(mod, fn, lo_blk, NULL, ty, val, ivs, lo, mid - 1, def_bt, ln, lc);
    emit_switch_node(mod, fn, hi_blk, NULL, ty, val, ivs, mid + 1, hi, def_bt, ln, lc);
}

static bool switch_has_range(const PirInst *inst) {
    for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
        if (inst->switch_cases[k].is_range) return true;
    }
    return false;
}

bool pir_legalize_optional_ops(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    const PirBackendCaps *c = &target->caps;
    bool narrow_i64 = (c->max_int_bits > 0u && c->max_int_bits < 64u);
    bool narrow_i32 = (c->max_int_bits > 0u && c->max_int_bits < 32u);

    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;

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
                    PirBlockId cont_blk = pir_fn_new_block(mod, fn, "tif_c", ln);
                    PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                    pir_fn_append_inst(fn, &fn->blocks.data[trap_blk].insts, tr);

                    PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                    br.operand_count = 1u; br.operands = pir_alloc_ops(mod, 1u);
                    br.operands[0] = copy.operands[0];
                    br.targets[0].target = trap_blk;
                    br.targets[1].target = cont_blk;
                    pir_fn_append_inst(fn, &new_insts, br);

                    /* Move remaining instructions into cont_blk and update their def_block. */
                    for (uint32_t k = j + 1u; k < old_len; ++k) {
                        PirInstId rem_id = fn->blocks.data[b].insts.data[k];
                        PIR_VEC_PUSH(&fn->blocks.data[cont_blk].insts, rem_id);
                        const PirInst *ri = &fn->insts.data[rem_id];
                        uint32_t rcnt = pir_inst_result_count(ri);
                        for (uint32_t r = 0u; r < rcnt; ++r) {
                            PirValueId rv = pir_inst_result(ri, r);
                            if (rv != PIR_INVALID_ID && rv < fn->values.len) {
                                fn->values.data[rv].def_block = cont_blk;
                            }
                        }
                    }
                    break;
                } else if ((!c->has_ovf_ops || is_op_wide) &&
                    (copy.op == PIR_OP_ADD_OVF_S || copy.op == PIR_OP_ADD_OVF_U ||
                     copy.op == PIR_OP_SUB_OVF_S || copy.op == PIR_OP_SUB_OVF_U ||
                     copy.op == PIR_OP_MUL_OVF_S || copy.op == PIR_OP_MUL_OVF_U)) {
                    expand_ovf_or_carry(mod, fn, b, &new_insts, &copy);
                } else if ((!c->has_ovf_ops || !c->has_add_carry || is_op_wide) &&
                           (copy.op == PIR_OP_ADD_CARRY || copy.op == PIR_OP_SUB_BORROW)) {
                    expand_ovf_or_carry(mod, fn, b, &new_insts, &copy);
                } else if ((!c->has_mul_wide || (narrow_i64 && is_op_i64)) &&
                           (copy.op == PIR_OP_MUL_WIDE_U || copy.op == PIR_OP_MUL_WIDE_S)) {
                    bool is_s = (copy.op == PIR_OP_MUL_WIDE_S);
                    if (copy.ty.u.scalar == PIR_SCALAR_I16 || copy.ty.u.scalar == PIR_SCALAR_I32) {
                        PirType wty = pir_type_scalar(copy.ty.u.scalar == PIR_SCALAR_I16
                                                      ? PIR_SCALAR_I32 : PIR_SCALAR_I64);
                        uint32_t sh_amt = (copy.ty.u.scalar == PIR_SCALAR_I16) ? 16u : 32u;
                        PirOpcode ext = is_s ? PIR_OP_SEXT : PIR_OP_ZEXT;
                        PirOperand va = ensure_val(mod, fn, b, &new_insts, copy.operands[0], ln, lc);
                        PirOperand vb = ensure_val(mod, fn, b, &new_insts, copy.operands[1], ln, lc);
                        PirValueId wa = emit1(mod, fn, b, &new_insts, ext, wty, va, ln, lc, PIR_INVALID_ID);
                        PirValueId wb = emit1(mod, fn, b, &new_insts, ext, wty, vb, ln, lc, PIR_INVALID_ID);
                        PirValueId wp = emit2(mod, fn, b, &new_insts, PIR_OP_MUL, wty, 0u, pir_op_val(wa, wty), pir_op_val(wb, wty), ln, lc, PIR_INVALID_ID);
                        emit1(mod, fn, b, &new_insts, PIR_OP_TRUNC, copy.ty, pir_op_val(wp, wty), ln, lc, copy.results[0]);
                        PirValueId sh = emit2(mod, fn, b, &new_insts, PIR_OP_SHR, wty, PIR_FLAG_MASK, pir_op_val(wp, wty), pir_op_imm_i(sh_amt, false, wty), ln, lc, PIR_INVALID_ID);
                        emit1(mod, fn, b, &new_insts, PIR_OP_TRUNC, copy.ty, pir_op_val(sh, wty), ln, lc, copy.results[1]);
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
                    uint32_t nc = copy.switch_case_count;
                    SwitchInterval *ivs = nc ? (SwitchInterval *)malloc((size_t)nc * 2u * sizeof(SwitchInterval)) : NULL;
                    if (nc && !ivs) abort();
                    unsigned bits = pir_scalar_bits(copy.ty.u.scalar, target->ptr_bytes);
                    uint64_t mask = (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
                    uint32_t niv = 0u;
                    for (uint32_t k = 0u; k < nc; ++k) {
                        const PirSwitchCase *sc = &copy.switch_cases[k];
                        uint64_t ulo = (sc->is_negative ? (UINT64_C(0) - sc->case_lo) : sc->case_lo) & mask;
                        uint64_t uhi = sc->is_range
                                       ? ((sc->hi_is_negative ? (UINT64_C(0) - sc->case_hi) : sc->case_hi) & mask)
                                       : ulo;
                        if (ulo <= uhi) {
                            ivs[niv].lo = ulo; ivs[niv].hi = uhi; ivs[niv].target = sc->target; niv++;
                        } else {
                            /* Signed range crossing 0 splits cleanly into [ulo, mask] and [0, uhi]. */
                            ivs[niv].lo = ulo; ivs[niv].hi = mask; ivs[niv].target = sc->target; niv++;
                            ivs[niv].lo = 0u;  ivs[niv].hi = uhi;  ivs[niv].target = sc->target; niv++;
                        }
                    }
                    if (niv > 1u) qsort(ivs, niv, sizeof(SwitchInterval), cmp_switch_interval);
                    emit_switch_node(mod, fn, b, &new_insts, copy.ty, copy.operands[0],
                                     ivs, 0, (int)niv - 1, copy.targets[0], ln, lc);
                    free(ivs);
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

static PirValueId emit_sel3(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                            PirType ty, PirValueId cond, PirOperand tval, PirOperand fval,
                            uint32_t ln, uint32_t lc, PirValueId preset) {
    PirInst s = pir_make_inst(PIR_OP_SELECT, ty, ln, lc);
    s.operand_count = 3u;
    s.operands      = pir_alloc_ops(mod, 3u);
    s.operands[0]   = pir_op_val(cond, pir_type_scalar(PIR_SCALAR_I8));
    s.operands[1]   = tval;
    s.operands[2]   = fval;
    s.results[0]    = (preset != PIR_INVALID_ID)
                      ? preset : pir_fn_new_val(mod, fn, "uop", ty, blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, s);
    return s.results[0];
}

static PirValueId emit_cmp2(PirModule *mod, PirFunction *fn, PirBlockId blk, PirInstIdVec *out,
                            PirOpcode op, PirType ty, PirOperand a, PirOperand b,
                            uint32_t ln, uint32_t lc) {
    PirInst c = pir_make_inst(op, ty, ln, lc);
    c.operand_count = 2u;
    c.operands      = pir_alloc_ops(mod, 2u);
    c.operands[0]   = a;
    c.operands[1]   = b;
    c.results[0]    = pir_fn_new_val(mod, fn, "ucmp", pir_type_scalar(PIR_SCALAR_I8),
                                     blk, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, c);
    return c.results[0];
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

    /* Scalar f16: fabs clears sign bit directly; other FP ops promote via f32. */
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F16 && op != PIR_OP_FABS) {
        PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
        PirOperand wops[3];
        for (uint32_t k = 0u; k < op_cnt && k < 3u; ++k) {
            PirValueId w = emit1(mod, fn, blk, out, PIR_OP_FPEXT, tf32, ops[k], ln, lc, PIR_INVALID_ID);
            wops[k] = pir_op_val(w, tf32);
        }
        PirValueId r32 = pir_fn_new_val(mod, fn, "f16u", tf32, blk, PIR_INVALID_ID, 0u);
        if (!expand_scalar_universal(mod, target, fi, blk, out, op, tf32, flags,
                                     wops, op_cnt, ln, lc, r32, diag)) {
            return false;
        }
        fn = &mod->funcs.data[fi];
        emit1(mod, fn, blk, out, PIR_OP_FPTRUNC, ty, pir_op_val(r32, tf32), ln, lc, dst);
        return true;
    }

    if (op == PIR_OP_NEG) {
        emit2(mod, fn, blk, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP,
              pir_op_imm_i(0u, false, ty), ops[0], ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_NOT) {
        emit2(mod, fn, blk, out, PIR_OP_XOR, ty, 0u,
              ops[0], pir_op_imm_i(1u, true, ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_ABS) {
        PirValueId nv = emit2(mod, fn, blk, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP,
                              pir_op_imm_i(0u, false, ty), ops[0], ln, lc, PIR_INVALID_ID);
        PirValueId lt = emit_cmp2(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty,
                                  ops[0], pir_op_imm_i(0u, false, ty), ln, lc);
        emit_sel3(mod, fn, blk, out, ty, lt, pir_op_val(nv, ty), ops[0], ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_MIN_S || op == PIR_OP_MIN_U || op == PIR_OP_MAX_S || op == PIR_OP_MAX_U) {
        PirOpcode cop = (op == PIR_OP_MIN_S) ? PIR_OP_CMP_LT_S
                      : (op == PIR_OP_MIN_U) ? PIR_OP_CMP_LT_U
                      : (op == PIR_OP_MAX_S) ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U;
        PirValueId c = emit_cmp2(mod, fn, blk, out, cop, ty, ops[0], ops[1], ln, lc);
        emit_sel3(mod, fn, blk, out, ty, c, ops[0], ops[1], ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_ADD_SAT_U || op == PIR_OP_SUB_SAT_U) {
        bool is_add = (op == PIR_OP_ADD_SAT_U);
        PirInst ov = pir_make_inst(is_add ? PIR_OP_ADD_OVF_U : PIR_OP_SUB_OVF_U, ty, ln, lc);
        ov.operand_count = 2u; ov.operands = pir_alloc_ops(mod, 2u);
        ov.operands[0] = ops[0]; ov.operands[1] = ops[1];
        ov.results[0]  = pir_fn_new_val(mod, fn, "satr", ty, blk, PIR_INVALID_ID, 0u);
        ov.results[1]  = pir_fn_new_val(mod, fn, "sato", pir_type_scalar(PIR_SCALAR_I8),
                                        blk, PIR_INVALID_ID, 1u);
        pir_fn_append_inst(fn, out, ov);
        PirOperand clamp = is_add ? pir_op_imm_i(1u, true, ty) : pir_op_imm_i(0u, false, ty);
        emit_sel3(mod, fn, blk, out, ty, ov.results[1], clamp,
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
        ov.results[1]  = pir_fn_new_val(mod, fn, "sato", pir_type_scalar(PIR_SCALAR_I8),
                                        blk, PIR_INVALID_ID, 1u);
        pir_fn_append_inst(fn, out, ov);

        PirOperand smax, smin;
        if (bits == 128u) {
            smax = imm_u128_ty(UINT64_MAX, UINT64_C(0x7FFFFFFFFFFFFFFF), false, ty);
            smin = imm_u128_ty(0u, UINT64_C(0x8000000000000000), true, ty);
        } else {
            smax = pir_op_imm_i((UINT64_C(1) << (bits - 1u)) - 1u, false, ty);
            smin = pir_op_imm_i(UINT64_C(1) << (bits - 1u), true, ty);
        }
        PirValueId is_neg = emit_cmp2(mod, fn, blk, out, PIR_OP_CMP_LT_S, ty,
                                      pir_op_val(ov.results[0], ty),
                                      pir_op_imm_i(0u, false, ty), ln, lc);
        PirValueId clamp = emit_sel3(mod, fn, blk, out, ty, is_neg, smax, smin,
                                     ln, lc, PIR_INVALID_ID);
        emit_sel3(mod, fn, blk, out, ty, ov.results[1], pir_op_val(clamp, ty),
                  pir_op_val(ov.results[0], ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_ROTL || op == PIR_OP_ROTR) {
        bool is_l = (op == PIR_OP_ROTL);
        unsigned bits = pir_scalar_bits(ty.u.scalar, target->ptr_bytes);
        PirOperand wmask = pir_op_imm_i(bits - 1u, false, ty);
        PirValueId a_m = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, ops[1], wmask, ln, lc, PIR_INVALID_ID);
        PirValueId nb  = emit2(mod, fn, blk, out, PIR_OP_SUB, ty, PIR_FLAG_WRAP,
                               pir_op_imm_i(0u, false, ty), ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId o_m = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u,
                               pir_op_val(nb, ty), wmask, ln, lc, PIR_INVALID_ID);
        PirValueId p1  = emit2(mod, fn, blk, out, is_l ? PIR_OP_SHL : PIR_OP_SHR, ty, PIR_FLAG_MASK,
                               ops[0], pir_op_val(a_m, ty), ln, lc, PIR_INVALID_ID);
        PirValueId p2  = emit2(mod, fn, blk, out, is_l ? PIR_OP_SHR : PIR_OP_SHL, ty, PIR_FLAG_MASK,
                               ops[0], pir_op_val(o_m, ty), ln, lc, PIR_INVALID_ID);
        emit2(mod, fn, blk, out, PIR_OP_OR, ty, 0u,
              pir_op_val(p1, ty), pir_op_val(p2, ty), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_BITREV) {
        unsigned bits = pir_scalar_bits(ty.u.scalar, target->ptr_bytes);
        PirOperand m55 = repeat_byte_mask(0x55u, bits, ty);
        PirOperand m33 = repeat_byte_mask(0x33u, bits, ty);
        PirOperand m0f = repeat_byte_mask(0x0Fu, bits, ty);

        PirValueId a1 = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, ops[0], pir_op_imm_i(1u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId b1 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(a1, ty), m55, ln, lc, PIR_INVALID_ID);
        PirValueId c1 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, ops[0], m55, ln, lc, PIR_INVALID_ID);
        PirValueId d1 = emit2(mod, fn, blk, out, PIR_OP_SHL, ty, PIR_FLAG_MASK, pir_op_val(c1, ty), pir_op_imm_i(1u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId r1 = emit2(mod, fn, blk, out, PIR_OP_OR, ty, 0u, pir_op_val(b1, ty), pir_op_val(d1, ty), ln, lc, PIR_INVALID_ID);

        PirValueId a2 = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, pir_op_val(r1, ty), pir_op_imm_i(2u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId b2 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(a2, ty), m33, ln, lc, PIR_INVALID_ID);
        PirValueId c2 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(r1, ty), m33, ln, lc, PIR_INVALID_ID);
        PirValueId d2 = emit2(mod, fn, blk, out, PIR_OP_SHL, ty, PIR_FLAG_MASK, pir_op_val(c2, ty), pir_op_imm_i(2u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId r2 = emit2(mod, fn, blk, out, PIR_OP_OR, ty, 0u, pir_op_val(b2, ty), pir_op_val(d2, ty), ln, lc, PIR_INVALID_ID);

        PirValueId a3 = emit2(mod, fn, blk, out, PIR_OP_SHR, ty, PIR_FLAG_MASK, pir_op_val(r2, ty), pir_op_imm_i(4u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId b3 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(a3, ty), m0f, ln, lc, PIR_INVALID_ID);
        PirValueId c3 = emit2(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(r2, ty), m0f, ln, lc, PIR_INVALID_ID);
        PirValueId d3 = emit2(mod, fn, blk, out, PIR_OP_SHL, ty, PIR_FLAG_MASK, pir_op_val(c3, ty), pir_op_imm_i(4u, false, ty), ln, lc, PIR_INVALID_ID);
        PirValueId r3 = emit2(mod, fn, blk, out, PIR_OP_OR, ty, 0u, pir_op_val(b3, ty), pir_op_val(d3, ty), ln, lc,
                              (bits == 8u) ? dst : PIR_INVALID_ID);
        if (bits > 8u) {
            emit1(mod, fn, blk, out, PIR_OP_BSWAP, ty, pir_op_val(r3, ty), ln, lc, dst);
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
        PirValueId bi = emit1(mod, fn, blk, out, PIR_OP_BITCAST, ity, ops[0], ln, lc, PIR_INVALID_ID);
        PirValueId cl = emit2(mod, fn, blk, out, PIR_OP_AND, ity, 0u,
                              pir_op_val(bi, ity), pir_op_imm_i(mask, false, ity), ln, lc, PIR_INVALID_ID);
        emit1(mod, fn, blk, out, PIR_OP_BITCAST, ty, pir_op_val(cl, ity), ln, lc, dst);
        return true;
    }
    if (op == PIR_OP_FMIN || op == PIR_OP_FMAX) {
        PirValueId a_nan = emit_cmp2(mod, fn, blk, out, PIR_OP_FCMP_UNE, ty, ops[0], ops[0], ln, lc);
        PirValueId b_nan = emit_cmp2(mod, fn, blk, out, PIR_OP_FCMP_UNE, ty, ops[1], ops[1], ln, lc);
        PirValueId ord   = emit_cmp2(mod, fn, blk, out,
                                     op == PIR_OP_FMIN ? PIR_OP_FCMP_OLT : PIR_OP_FCMP_OGT,
                                     ty, ops[0], ops[1], ln, lc);
        PirValueId r1 = emit_sel3(mod, fn, blk, out, ty, ord, ops[0], ops[1], ln, lc, PIR_INVALID_ID);
        PirValueId r2 = emit_sel3(mod, fn, blk, out, ty, b_nan, ops[0], pir_op_val(r1, ty), ln, lc, PIR_INVALID_ID);
        emit_sel3(mod, fn, blk, out, ty, a_nan, ops[1], pir_op_val(r2, ty), ln, lc, dst);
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
        PirInst sp = pir_make_inst(PIR_OP_SPLAT, vty, ln, lc);
        sp.operand_count = 1u; sp.operands = pir_alloc_ops(mod, 1u);
        sp.operands[0] = (copy->op == PIR_OP_NEG) ? pir_op_imm_i(0u, false, ety)
                                                  : pir_op_imm_i(1u, true, ety);
        sp.results[0]  = pir_fn_new_val(mod, fn, "vsp", vty, blk, PIR_INVALID_ID, 0u);
        pir_fn_append_inst(fn, out, sp);
        if (copy->op == PIR_OP_NEG) {
            emit2(mod, fn, blk, out, PIR_OP_SUB, vty, PIR_FLAG_WRAP,
                  pir_op_val(sp.results[0], vty), copy->operands[0], ln, lc, copy->results[0]);
        } else {
            emit2(mod, fn, blk, out, PIR_OP_XOR, vty, 0u,
                  copy->operands[0], pir_op_val(sp.results[0], vty), ln, lc, copy->results[0]);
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
                                      uint32_t inst_pos, uint32_t old_len,
                                      PirInstIdVec *out, const PirInst *copy) {
    PirType ty    = copy->ty;
    PirType t8    = pir_type_scalar(PIR_SCALAR_I8);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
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
    PirBlockId done_b = pir_fn_new_block(mod, fn, "rmw_dn", ln);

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

    PirInst jl = pir_make_inst(PIR_OP_JMP, tvoid, ln, lc);
    jl.targets[0].target    = loop_b;
    jl.targets[0].arg_count = 1u;
    jl.targets[0].args      = pir_alloc_ops(mod, 1u);
    jl.targets[0].args[0]   = pir_op_val(init_ld.results[0], ty);
    pir_fn_append_inst(fn, out, jl);

    PirInstIdVec *lp_out = &fn->blocks.data[loop_b].insts;
    PirOperand cur_op = pir_op_val(cur_v, ty);
    PirValueId nxt_v;
    if (copy->rmw_op == PIR_RMW_NAND) {
        PirValueId an = emit2(mod, fn, loop_b, lp_out, PIR_OP_AND, ty, 0u,
                              cur_op, copy->operands[1], ln, lc, PIR_INVALID_ID);
        nxt_v = emit2(mod, fn, loop_b, lp_out, PIR_OP_XOR, ty, 0u,
                      pir_op_val(an, ty), pir_op_imm_i(1u, true, ty), ln, lc, PIR_INVALID_ID);
    } else {
        PirOpcode cop = (copy->rmw_op == PIR_RMW_MIN_S) ? PIR_OP_CMP_LT_S
                      : (copy->rmw_op == PIR_RMW_MIN_U) ? PIR_OP_CMP_LT_U
                      : (copy->rmw_op == PIR_RMW_MAX_S) ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U;
        PirValueId cc = emit_cmp2(mod, fn, loop_b, lp_out, cop, ty, cur_op, copy->operands[1], ln, lc);
        nxt_v = emit_sel3(mod, fn, loop_b, lp_out, ty, cc, cur_op, copy->operands[1], ln, lc, PIR_INVALID_ID);
    }

    PirInst cas = pir_make_inst(PIR_OP_ATOMIC_CMPXCHG, ty, ln, lc);
    cas.order      = copy->order;
    cas.fail_order = fail_ord;
    cas.flags      = PIR_FLAG_WEAK;
    cas.operand_count = 3u; cas.operands = pir_alloc_ops(mod, 3u);
    cas.operands[0] = copy->operands[0];
    cas.operands[1] = cur_op;
    cas.operands[2] = pir_op_val(nxt_v, ty);
    cas.results[0]  = pir_fn_new_val(mod, fn, "rmw_o", ty, loop_b, PIR_INVALID_ID, 0u);
    cas.results[1]  = pir_fn_new_val(mod, fn, "rmw_ok", t8, loop_b, PIR_INVALID_ID, 1u);
    pir_fn_append_inst(fn, lp_out, cas);

    PirInst br = pir_make_inst(PIR_OP_BR, tvoid, ln, lc);
    br.operand_count = 1u; br.operands = pir_alloc_ops(mod, 1u);
    br.operands[0] = pir_op_val(cas.results[1], t8);
    br.targets[0].target = done_b;
    if (res_v != PIR_INVALID_ID) {
        br.targets[0].arg_count = 1u;
        br.targets[0].args      = pir_alloc_ops(mod, 1u);
        br.targets[0].args[0]   = pir_op_val(cas.results[0], ty);
    }
    br.targets[1].target    = loop_b;
    br.targets[1].arg_count = 1u;
    br.targets[1].args      = pir_alloc_ops(mod, 1u);
    br.targets[1].args[0]   = pir_op_val(cas.results[0], ty);
    pir_fn_append_inst(fn, lp_out, br);

    for (uint32_t k = inst_pos + 1u; k < old_len; ++k) {
        PirInstId rem_id = fn->blocks.data[blk_id].insts.data[k];
        PIR_VEC_PUSH(&fn->blocks.data[done_b].insts, rem_id);
        const PirInst *ri = &fn->insts.data[rem_id];
        uint32_t rcnt = pir_inst_result_count(ri);
        for (uint32_t r = 0u; r < rcnt; ++r) {
            PirValueId rv = pir_inst_result(ri, r);
            if (rv != PIR_INVALID_ID && rv < fn->values.len) {
                fn->values.data[rv].def_block = done_b;
            }
        }
    }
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
                    lower_extended_atomic_rmw(mod, &mod->funcs.data[fi], b, j, old_len, &new_insts, &copy);
                    break;
                } else if (op_is_universal_math(copy.op)) {
                    if (copy.ty.kind == PIR_TYPE_VECTOR) {
                        if (!expand_vec_universal(mod, target, fi, b, &new_insts, &copy, diag)) {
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
