/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel 8086 Real Mode (i8086-unknown-elf, 16-bit Little-Endian CISC)
 * Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_X64_* 2-address MIR opcodes with 16-bit GP vregs:
 *   - Allocatable GP pool: AX, DX, CX (caller-saved), BX (callee-saved).
 *   - Regalloc scratches:  SI (GP0), DI (GP1) (2 scratches -> every MIR inst
 *     has at most 2 GP vreg operands!).
 *   - Calling convention:
 *       * Up to 3 scalar 16-bit words in AX, DX, CX; remaining args & byval
 *         structs & variadic args on 2-byte aligned stack (caller cleans up).
 *       * Returns: i8/i16/ptr in AX; i32/f32 in AX:DX (lo:hi); i64/f64/i128/agg
 *         via hidden sret pointer in AX.
 *   - Fused instructions & performance:
 *       * Fused CMP/TEST + Jcc (eliminates SETCC materialization for branches,
 *         uses TEST r,r for cmp-with-0 and TEST r,imm for bitmask tests).
 *       * Native 16x16->32 MUL/IMUL (DX:AX) and 32/16 DIV/IDIV (DX:AX).
 *       * Native ADC/SBB for add_carry/sub_borrow & JO/JC for add/sub/mul_ovf.
 *       * Native ROL/ROR shifts/rotates (strength-reduced for 1..3 and 8;
 *         CL-pinned for variable and >= 4 counts).
 *       * Frame-slot address folding & CISC memory-operand folding in i8086_frame.c.
 */

#include "analysis/cfg.h"
#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "lower/lower.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;
    bool                 ok;

    MVReg    *val_vreg;
    uint32_t *alloca_slot;
    uint32_t *blk_map;
    uint32_t  cur_mblk;

    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
} I8086ISelCtx;

static const MPReg I8086_ARG_REGS[3] = { I8086_AX, I8086_DX, I8086_CX };
static const MPReg I8086_RET_REGS[2] = { I8086_AX, I8086_DX };

static void i8086_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    (void)ty;
    *out_rc    = MREG_CLASS_GP;
    *out_bytes = 2u;
}

static uint8_t i8086_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) return 1u;
    return 2u;
}

static void emit(I8086ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(I8086ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 2u);
}

static void emit_mov_imm(I8086ISelCtx *c, MVReg dst, uint16_t val, uint32_t loc) {
    MInst mi = minst_make_2(MI_X64_MOV_RI, 2u, loc, mop_vreg_def(dst), mop_imm((int64_t)val));
    mi.aux_id = 1u; /* allow xor-zero idiom when flags are not live */
    emit(c, mi);
}

static void emit_copy(I8086ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_zext8(I8086ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    MInst mi = minst_make_2(MI_X64_MOVZX, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src));
    mi.aux_width = 1u;
    emit(c, mi);
}

static void emit_sext8(I8086ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    MInst mi = minst_make_2(MI_X64_MOVSX, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src));
    mi.aux_width = 1u;
    emit(c, mi);
}

static bool try_eval_const16(const I8086ISelCtx *c, const PirOperand *op, uint16_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u16(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId di = c->val_def_inst[op->u.val];
        if (di != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[di];
            if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = pir_isel_eval_imm_u16(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static MVReg mat_op(I8086ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg dst = new_gp(c);
            uint16_t v = pir_isel_eval_imm_u16(op);
            if (i8086_val_width(op->type) == 1u) v &= 0xFFu;
            emit_mov_imm(c, dst, v, loc);
            return dst;
        }
        case PIR_OPER_IMM_FLOAT:
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
        case PIR_OPER_UNDEF: {
            MVReg dst = new_gp(c);
            emit_mov_imm(c, dst, 0u, loc);
            return dst;
        }
        case PIR_OPER_SYM: {
            MVReg dst = new_gp(c);
            PirSymMeta sm = pir_isel_lookup_sym(c->mod, op->u.sym.name);
            emit(c, minst_make_2(MI_X64_SYM_ADDR, 2u, loc,
                mop_vreg_def(dst), mop_sym(op->u.sym.name, op->u.sym.offset, sm.is_func, sm.is_tls, false)));
            return dst;
        }
    }
    return new_gp(c);
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((I8086ISelCtx *)ctx, op, loc);
}

static MVReg mat_ext16(I8086ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w >= 2u) return mat_op(c, op, loc);
    uint16_t k = 0u;
    if (try_eval_const16(c, op, &k)) {
        MVReg dst = new_gp(c);
        uint16_t v = is_signed ? (uint16_t)(int16_t)(int8_t)(k & 0xFFu) : (k & 0xFFu);
        emit_mov_imm(c, dst, v, loc);
        return dst;
    }
    MVReg raw = mat_op(c, op, loc);
    MVReg dst = new_gp(c);
    if (is_signed) emit_sext8(c, dst, raw, loc);
    else           emit_zext8(c, dst, raw, loc);
    return dst;
}

static bool resolve_addr(const I8086ISelCtx *c, const PirOperand *ptr_op,
                         bool *out_is_slot, uint32_t *out_slot,
                         MVReg *out_base, int64_t *out_disp) {
    *out_is_slot = false;
    *out_slot    = 0u;
    *out_base    = MVREG_NONE;
    *out_disp    = 0;
    if (ptr_op->kind != PIR_OPER_VAL) return false;

    PirValueId cur = ptr_op->u.val;
    int64_t acc = 0;
    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        PirInstId di = c->val_def_inst[cur];
        if (di == PIR_INVALID_ID) break;
        const PirInst *d = &c->fn->insts.data[di];
        if (d->op == PIR_OP_ALLOCA_PTR && c->alloca_slot[cur] != UINT32_MAX) {
            *out_is_slot = true;
            *out_slot    = c->alloca_slot[cur];
            *out_disp    = acc;
            return true;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operands[0].kind == PIR_OPER_VAL &&
            d->operands[1].kind == PIR_OPER_IMM_INT) {
            int64_t off = (int64_t)(int16_t)pir_isel_eval_imm_u16(&d->operands[1]);
            int64_t next = acc + off;
            if (next < -32768 || next > 32767) break;
            acc = next;
            cur = d->operands[0].u.val;
            continue;
        }
        break;
    }
    if (acc != 0) {
        *out_base = c->val_vreg[cur];
        *out_disp = acc;
        return true;
    }
    return false;
}

/* Plan i8086 arguments: up to 3 scalar 16-bit words in {AX, DX, CX};
 * byval structs, variadic args, and overflow go on 2-byte aligned stack. */
static uint64_t i8086_plan_args(uint32_t nargs, bool is_variadic,
                                const uint64_t *byval_sz, const uint8_t *grp_words,
                                MPReg *out_regs, int64_t *out_off) {
    uint32_t gp_used = 0u;
    uint64_t stk_off = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        out_regs[i] = MREG_NONE;
        out_off[i]  = 0;
        if (byval_sz[i] > 0u) {
            stk_off    = pir_frame_align_up_u64(stk_off, 2u);
            out_off[i] = (int64_t)stk_off;
            stk_off   += pir_frame_align_up_u64(byval_sz[i], 2u);
            continue;
        }
        if (is_variadic) {
            out_off[i] = (int64_t)stk_off;
            stk_off   += 2u;
            continue;
        }
        uint32_t gw = (grp_words[i] > 1u) ? (uint32_t)grp_words[i] : 1u;
        if (gw > 1u) {
            if (gp_used + gw <= 3u) {
                for (uint32_t k = 0u; k < gw && (i + k) < nargs; ++k) {
                    out_regs[i + k] = I8086_ARG_REGS[gp_used++];
                    out_off[i + k]  = 0;
                }
            } else {
                uint32_t rem = (gp_used < 3u) ? (3u - gp_used) : 0u;
                for (uint32_t k = 0u; k < gw && (i + k) < nargs; ++k) {
                    if (k < rem) {
                        out_regs[i + k] = I8086_ARG_REGS[gp_used++];
                        out_off[i + k]  = 0;
                    } else {
                        out_regs[i + k] = MREG_NONE;
                        out_off[i + k]  = (int64_t)stk_off;
                        stk_off        += 2u;
                    }
                }
            }
            i += gw - 1u;
            continue;
        }
        if (gp_used < 3u) {
            out_regs[i] = I8086_ARG_REGS[gp_used++];
        } else {
            out_off[i] = (int64_t)stk_off;
            stk_off   += 2u;
        }
    }
    return pir_frame_align_up_u64(stk_off, 2u);
}

static bool is_icmp_op(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool is_signed_icmp(PirOpcode op) {
    return op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
           op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S;
}

static void emit_trap_if_jcc(I8086ISelCtx *c, MCond cc, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(cc), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);
    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_X64_UD2, 2u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_setcc_vreg(I8086ISelCtx *c, MVReg dst, MCond cc, uint32_t loc) {
    emit(c, minst_make_2(MI_X64_SETCC, 2u, loc, mop_vreg_def(dst), mop_cond(cc)));
}

/* Emit flags for an integer comparison (widening i8 cleanly so SI/DI scratches are always valid). */
static MCond emit_icmp_flags(I8086ISelCtx *c, const PirInst *cmp_inst, uint32_t loc) {
    uint8_t w   = i8086_val_width(cmp_inst->operands[0].type);
    bool is_s   = is_signed_icmp(cmp_inst->op);
    MCond cc    = pir_isel_icmp_to_mcond(cmp_inst->op);

    /* Fused (x & mask) == 0 / != 0 -> TEST x, mask */
    uint16_t rk = 0u;
    if ((cmp_inst->op == PIR_OP_CMP_EQ || cmp_inst->op == PIR_OP_CMP_NE) &&
        try_eval_const16(c, &cmp_inst->operands[1], &rk) &&
        ((w == 1u ? (rk & 0xFFu) : rk) == 0u)) {
        if (cmp_inst->operands[0].kind == PIR_OPER_VAL) {
            PirInstId ai = c->val_def_inst[cmp_inst->operands[0].u.val];
            if (ai != PIR_INVALID_ID && c->inst_fused[ai]) {
                const PirInst *and_ins = &c->fn->insts.data[ai];
                uint16_t mk = 0u;
                if (try_eval_const16(c, &and_ins->operands[1], &mk)) {
                    MVReg xv = mat_op(c, &and_ins->operands[0], loc);
                    if (w == 1u) mk &= 0xFFu;
                    emit(c, minst_make_2(MI_X64_TEST_RI, 2u, loc, mop_vreg_use(xv), mop_imm((int64_t)mk)));
                    return cc;
                }
            }
        }
        MVReg lv = mat_ext16(c, &cmp_inst->operands[0], w, false, loc);
        emit(c, minst_make_2(MI_X64_TEST_RR, 2u, loc, mop_vreg_use(lv), mop_vreg_use(lv)));
        return cc;
    }

    MVReg lv = mat_ext16(c, &cmp_inst->operands[0], w, is_s, loc);
    if (try_eval_const16(c, &cmp_inst->operands[1], &rk)) {
        uint16_t imm = (w == 1u) ? (is_s ? (uint16_t)(int16_t)(int8_t)(rk & 0xFFu) : (rk & 0xFFu)) : rk;
        if (imm == 0u && !is_s && (cc == MCOND_EQ || cc == MCOND_NE)) {
            emit(c, minst_make_2(MI_X64_TEST_RR, 2u, loc, mop_vreg_use(lv), mop_vreg_use(lv)));
        } else {
            emit(c, minst_make_2(MI_X64_CMP_RI, 2u, loc, mop_vreg_use(lv), mop_imm((int64_t)(int16_t)imm)));
        }
        return cc;
    }
    MVReg rv = mat_ext16(c, &cmp_inst->operands[1], w, is_s, loc);
    emit(c, minst_make_2(MI_X64_CMP_RR, 2u, loc, mop_vreg_use(lv), mop_vreg_use(rv)));
    return cc;
}

static void emit_branch_pcopy(I8086ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static void emit_2addr_bin(I8086ISelCtx *c, MOpcode op_rr, MOpcode op_ri,
                           MVReg dst, const PirOperand *lhs_op, const PirOperand *rhs_op,
                           bool is_comm, uint32_t loc) {
    uint16_t k = 0u;
    if (op_ri != MI_NOP && try_eval_const16(c, rhs_op, &k)) {
        MVReg lv = mat_op(c, lhs_op, loc);
        emit_copy(c, dst, lv, loc);
        emit(c, minst_make_2(op_ri, 2u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)(int16_t)k)));
        return;
    }
    if (is_comm && op_ri != MI_NOP && try_eval_const16(c, lhs_op, &k)) {
        MVReg rv = mat_op(c, rhs_op, loc);
        emit_copy(c, dst, rv, loc);
        emit(c, minst_make_2(op_ri, 2u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)(int16_t)k)));
        return;
    }
    MVReg lv = mat_op(c, lhs_op, loc);
    MVReg rv = mat_op(c, rhs_op, loc);
    emit_copy(c, dst, lv, loc);
    emit(c, minst_make_2(op_rr, 2u, loc, mop_vreg_defuse(dst), mop_vreg_use(rv)));
}

/* Emit 16x16->32 multiply using 8086 MUL/IMUL (AX * src -> DX:AX). */
static void emit_mul_1(I8086ISelCtx *c, MVReg dst_lo, MVReg dst_hi,
                       MVReg lhs, MVReg rhs, bool is_signed, uint32_t loc) {
    MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
    MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
    /* Keep rhs out of AX/DX if needed: regalloc handles fixed-reg copy cleanly. */
    emit_copy(c, p_ax, lhs, loc);
    MInst mu = minst_make(is_signed ? MI_X64_IMUL_1 : MI_X64_MUL_1, 2u, loc);
    mu.op_count = 3u;
    mu.ops[0]   = mop_vreg_defuse(p_ax);
    mu.ops[1]   = mop_vreg_def(p_dx);
    mu.ops[2]   = mop_vreg_use(rhs);
    emit(c, mu);
    if (dst_lo != MVREG_NONE) emit_copy(c, dst_lo, p_ax, loc);
    if (dst_hi != MVREG_NONE) emit_copy(c, dst_hi, p_dx, loc);
}

static void emit_div_rem(I8086ISelCtx *c, const PirInst *inst, uint32_t loc) {
    uint8_t w   = i8086_val_width(inst->ty);
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst   = c->val_vreg[inst->results[0]];

    /* Fast power-of-2 unsigned div/rem strength reduction */
    uint16_t k = 0u;
    if (!is_s && try_eval_const16(c, &inst->operands[1], &k)) {
        if (w == 1u) k &= 0xFFu;
        if (k > 0u && (k & (uint16_t)(k - 1u)) == 0u) {
            MVReg a = mat_ext16(c, &inst->operands[0], w, false, loc);
            if (is_rem) {
                emit_copy(c, dst, a, loc);
                emit(c, minst_make_2(MI_X64_AND_RI, 2u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)(k - 1u))));
            } else if (k == 1u) {
                emit_copy(c, dst, a, loc);
            } else {
                uint16_t sh = 0u;
                while (k > 1u) { k >>= 1u; sh++; }
                emit_copy(c, dst, a, loc);
                if (sh <= 3u || sh == 8u) {
                    emit(c, minst_make_2(MI_X64_SHR_RI, 2u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)sh)));
                } else {
                    MVReg p_cx = new_gp(c); c->mf->vregs.data[p_cx].fixed_preg = I8086_CX;
                    emit_mov_imm(c, p_cx, sh, loc);
                    emit(c, minst_make_2(MI_X64_SHR_CL, 2u, loc, mop_vreg_defuse(dst), mop_vreg_use(p_cx)));
                }
            }
            return;
        }
    }

    MVReg a = mat_ext16(c, &inst->operands[0], w, is_s, loc);
    MVReg b = mat_ext16(c, &inst->operands[1], w, is_s, loc);

    if (!(inst->flags & PIR_FLAG_UNSAFE)) {
        emit(c, minst_make_2(MI_X64_TEST_RR, 2u, loc, mop_vreg_use(b), mop_vreg_use(b)));
        emit_trap_if_jcc(c, MCOND_EQ, loc);
    }

    uint32_t wrap_done = UINT32_MAX;
    uint32_t do_div_mb = UINT32_MAX;
    if (is_s && !(inst->flags & PIR_FLAG_UNSAFE)) {
        uint16_t min_u = (w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u;
        uint32_t chk_m1 = mfunc_new_block(c->mf, NULL);
        do_div_mb       = mfunc_new_block(c->mf, NULL);
        emit(c, minst_make_2(MI_X64_CMP_RI, 2u, loc, mop_vreg_use(a), mop_imm((int64_t)(int16_t)min_u)));
        emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(MCOND_EQ), mop_block(chk_m1)));
        emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(do_div_mb)));
        mfunc_add_edge(c->mf, c->cur_mblk, chk_m1);
        mfunc_add_edge(c->mf, c->cur_mblk, do_div_mb);

        c->cur_mblk = chk_m1;
        emit(c, minst_make_2(MI_X64_CMP_RI, 2u, loc, mop_vreg_use(b), mop_imm(-1)));
        if (inst->flags & PIR_FLAG_WRAP) {
            uint32_t wrap_mb = mfunc_new_block(c->mf, NULL);
            wrap_done        = mfunc_new_block(c->mf, NULL);
            emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(MCOND_EQ), mop_block(wrap_mb)));
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(do_div_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, wrap_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, do_div_mb);

            c->cur_mblk = wrap_mb;
            emit_mov_imm(c, dst, is_rem ? 0u : min_u, loc);
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(wrap_done)));
            mfunc_add_edge(c->mf, c->cur_mblk, wrap_done);
        } else {
            uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
            emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(MCOND_EQ), mop_block(trap_mb)));
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(do_div_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, do_div_mb);

            c->cur_mblk = trap_mb;
            emit(c, minst_make(MI_X64_UD2, 2u, loc));
        }
        c->cur_mblk = do_div_mb;
    }

    /* Pin dividend in AX, divisor in BX/CX (not AX/DX!), sign/zero extend into DX */
    MVReg p_ax  = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg  = I8086_AX;
    MVReg p_dx  = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg  = I8086_DX;
    MVReg p_div = new_gp(c); c->mf->vregs.data[p_div].fixed_preg = I8086_CX;
    MPCopyEntry ents[2];
    memset(ents, 0, sizeof(ents));
    ents[0].dst = p_ax;  ents[0].src = a; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
    ents[1].dst = p_div; ents[1].src = b; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 2u, loc);
    pc.aux_id = pid;
    emit(c, pc);

    if (is_s) {
        emit(c, minst_make_2(MI_X64_CQO, 2u, loc, mop_vreg_def(p_dx), mop_vreg_use(p_ax)));
    } else {
        emit_mov_imm(c, p_dx, 0u, loc);
    }
    MInst dv = minst_make(is_s ? MI_X64_IDIV : MI_X64_DIV, 2u, loc);
    dv.op_count = 3u;
    dv.ops[0]   = mop_vreg_defuse(p_ax);
    dv.ops[1]   = mop_vreg_defuse(p_dx);
    dv.ops[2]   = mop_vreg_use(p_div);
    emit(c, dv);
    emit_copy(c, dst, is_rem ? p_dx : p_ax, loc);

    if (wrap_done != UINT32_MAX) {
        emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(wrap_done)));
        mfunc_add_edge(c->mf, c->cur_mblk, wrap_done);
        c->cur_mblk = wrap_done;
    }
}

static void emit_shift_or_rot(I8086ISelCtx *c, const PirInst *inst, uint32_t loc) {
    uint8_t w = i8086_val_width(inst->ty);
    MVReg dst = c->val_vreg[inst->results[0]];
    bool is_rot = (inst->op == PIR_OP_ROTL || inst->op == PIR_OP_ROTR);
    bool is_shr = (inst->op == PIR_OP_SHR);
    bool is_sar = (inst->op == PIR_OP_SAR);
    bool is_shl = (inst->op == PIR_OP_SHL);
    bool trap_s = (inst->flags & PIR_FLAG_TRAP) != 0u;
    uint16_t mask = (w == 1u) ? 7u : 15u;

    MOpcode op_ri = is_shl ? MI_X64_SHL_RI
                  : is_shr ? MI_X64_SHR_RI
                  : is_sar ? MI_X64_SAR_RI
                  : (inst->op == PIR_OP_ROTL) ? MI_X64_ROL_RI : MI_X64_ROR_RI;
    MOpcode op_cl = is_shl ? MI_X64_SHL_CL
                  : is_shr ? MI_X64_SHR_CL
                  : is_sar ? MI_X64_SAR_CL
                  : (inst->op == PIR_OP_ROTL) ? MI_X64_ROL_CL : MI_X64_ROR_CL;

    /* For byte SHR/SAR, widen lhs to 16-bit so SI/DI scratches are always valid. */
    MVReg lhs = (w == 1u && (is_shr || is_sar))
                ? mat_ext16(c, &inst->operands[0], 1u, is_sar, loc)
                : mat_op(c, &inst->operands[0], loc);

    uint16_t k = 0u;
    if (try_eval_const16(c, &inst->operands[1], &k)) {
        uint16_t raw = (w == 1u) ? (k & 0xFFu) : k;
        if (!is_rot && trap_s && raw >= (uint16_t)(w * 8u)) {
            emit(c, minst_make(MI_X64_UD2, 2u, loc));
            return;
        }
        uint16_t amt = raw & mask;
        if (amt == 0u) {
            emit_copy(c, dst, lhs, loc);
            return;
        }
        /* Native 1..3 immediate shift/rot (and 8 for 16-bit) need no CL register! */
        uint8_t op_w = (is_rot && w == 1u) ? 1u : 2u;
        if (op_w == 1u) {
            /* Pin byte rotate to AX so AL is guaranteed to have an 8-bit subreg! */
            MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
            emit_copy(c, p_ax, lhs, loc);
            if (amt <= 3u) {
                emit(c, minst_make_2(op_ri, 1u, loc, mop_vreg_defuse(p_ax), mop_imm((int64_t)amt)));
            } else {
                MVReg p_cx = new_gp(c); c->mf->vregs.data[p_cx].fixed_preg = I8086_CX;
                emit_mov_imm(c, p_cx, amt, loc);
                emit(c, minst_make_2(op_cl, 1u, loc, mop_vreg_defuse(p_ax), mop_vreg_use(p_cx)));
            }
            emit_copy(c, dst, p_ax, loc);
            return;
        }
        if (amt <= 3u || amt == 8u) {
            emit_copy(c, dst, lhs, loc);
            emit(c, minst_make_2(op_ri, 2u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)amt)));
        } else {
            MVReg p_cx = new_gp(c); c->mf->vregs.data[p_cx].fixed_preg = I8086_CX;
            emit_copy(c, dst, lhs, loc);
            emit_mov_imm(c, p_cx, amt, loc);
            emit(c, minst_make_2(op_cl, 2u, loc, mop_vreg_defuse(dst), mop_vreg_use(p_cx)));
        }
        return;
    }

    MVReg rhs = mat_ext16(c, &inst->operands[1], w, false, loc);
    if (!is_rot && trap_s) {
        emit(c, minst_make_2(MI_X64_CMP_RI, 2u, loc, mop_vreg_use(rhs), mop_imm((int64_t)(w * 8u))));
        emit_trap_if_jcc(c, MCOND_CS, loc);
    }

    MVReg p_cx = new_gp(c); c->mf->vregs.data[p_cx].fixed_preg = I8086_CX;
    if (is_rot && w == 1u) {
        MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
        MPCopyEntry ents[2];
        memset(ents, 0, sizeof(ents));
        ents[0].dst = p_ax; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
        ents[1].dst = p_cx; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
        MInst pc = minst_make(MI_PCOPY, 2u, loc);
        pc.aux_id = pid;
        emit(c, pc);
        emit(c, minst_make_2(MI_X64_AND_RI, 2u, loc, mop_vreg_defuse(p_cx), mop_imm(7)));
        emit(c, minst_make_2(op_cl, 1u, loc, mop_vreg_defuse(p_ax), mop_vreg_use(p_cx)));
        emit_copy(c, dst, p_ax, loc);
        return;
    }
    emit_copy(c, p_cx, rhs, loc);
    emit(c, minst_make_2(MI_X64_AND_RI, 2u, loc, mop_vreg_defuse(p_cx), mop_imm((int64_t)mask)));
    emit_copy(c, dst, lhs, loc);
    emit(c, minst_make_2(op_cl, 2u, loc, mop_vreg_defuse(dst), mop_vreg_use(p_cx)));
}

static void emit_ovf_or_carry(I8086ISelCtx *c, const PirInst *inst, uint32_t loc) {
    uint8_t w = i8086_val_width(inst->ty);
    MVReg d_res = c->val_vreg[inst->results[0]];
    MVReg d_flg = c->val_vreg[inst->results[1]];

    if (inst->op == PIR_OP_ADD_CARRY || inst->op == PIR_OP_SUB_BORROW) {
        bool is_sub = (inst->op == PIR_OP_SUB_BORROW);
        MVReg lhs = mat_ext16(c, &inst->operands[0], w, false, loc);
        MVReg rhs = mat_ext16(c, &inst->operands[1], w, false, loc);
        MVReg cin = mat_op(c, &inst->operands[2], loc);
        /* Set CF = (cin & 1) via `cmp 0, cin` or `add cin, 0xFFFF`? Even cleaner:
         * `mov tmp, cin; and tmp, 1; neg tmp` sets CF = (tmp != 0)! */
        MVReg t = new_gp(c);
        emit_copy(c, t, cin, loc);
        emit(c, minst_make_2(MI_X64_AND_RI, 2u, loc, mop_vreg_defuse(t), mop_imm(1)));
        if (w == 1u) {
            /* 8-bit carry chain in AX: AL = AL + BL + CF */
            MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
            MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
            emit_copy(c, p_ax, lhs, loc);
            emit_copy(c, p_dx, rhs, loc);
            emit(c, minst_make_1(MI_X64_NEG, 2u, loc, mop_vreg_defuse(t)));
            emit(c, minst_make_2(is_sub ? MI_X64_SBB_RR : MI_X64_ADC_RR, 1u, loc,
                                 mop_vreg_defuse(p_ax), mop_vreg_use(p_dx)));
            emit_setcc_vreg(c, d_flg, MCOND_CC, loc);
            emit_copy(c, d_res, p_ax, loc);
        } else {
            emit_copy(c, d_res, lhs, loc);
            emit(c, minst_make_1(MI_X64_NEG, 2u, loc, mop_vreg_defuse(t)));
            emit(c, minst_make_2(is_sub ? MI_X64_SBB_RR : MI_X64_ADC_RR, 2u, loc,
                                 mop_vreg_defuse(d_res), mop_vreg_use(rhs)));
            emit_setcc_vreg(c, d_flg, MCOND_CC, loc);
        }
        return;
    }

    if (inst->op == PIR_OP_MUL_OVF_S || inst->op == PIR_OP_MUL_OVF_U) {
        bool is_s = (inst->op == PIR_OP_MUL_OVF_S);
        if (w == 1u) {
            MVReg lhs = mat_ext16(c, &inst->operands[0], 1u, is_s, loc);
            MVReg rhs = mat_ext16(c, &inst->operands[1], 1u, is_s, loc);
            MVReg prod = new_gp(c);
            emit_mul_1(c, prod, MVREG_NONE, lhs, rhs, is_s, loc);
            emit_copy(c, d_res, prod, loc);
            MVReg chk = new_gp(c);
            if (is_s) emit_sext8(c, chk, prod, loc);
            else      emit_zext8(c, chk, prod, loc);
            emit(c, minst_make_2(MI_X64_CMP_RR, 2u, loc, mop_vreg_use(prod), mop_vreg_use(chk)));
            emit_setcc_vreg(c, d_flg, MCOND_NE, loc);
        } else {
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
            MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
            emit_copy(c, p_ax, lhs, loc);
            MInst mu = minst_make(is_s ? MI_X64_IMUL_1 : MI_X64_MUL_1, 2u, loc);
            mu.op_count = 3u;
            mu.ops[0]   = mop_vreg_defuse(p_ax);
            mu.ops[1]   = mop_vreg_def(p_dx);
            mu.ops[2]   = mop_vreg_use(rhs);
            emit(c, mu);
            /* 8086 MUL/IMUL sets OF=CF=1 iff upper half overflows! */
            emit_setcc_vreg(c, d_flg, MCOND_VS, loc);
            emit_copy(c, d_res, p_ax, loc);
        }
        return;
    }

    /* ADD_OVF_S/U, SUB_OVF_S/U */
    bool is_sub = (inst->op == PIR_OP_SUB_OVF_S || inst->op == PIR_OP_SUB_OVF_U);
    bool is_s   = (inst->op == PIR_OP_ADD_OVF_S || inst->op == PIR_OP_SUB_OVF_S);
    MCond ov_cc = is_s ? MCOND_VS : MCOND_CC;
    if (w == 1u) {
        MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
        MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
        MVReg lv = mat_op(c, &inst->operands[0], loc);
        MVReg rv = mat_op(c, &inst->operands[1], loc);
        emit_copy(c, p_ax, lv, loc);
        emit_copy(c, p_dx, rv, loc);
        emit(c, minst_make_2(is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR, 1u, loc,
                             mop_vreg_defuse(p_ax), mop_vreg_use(p_dx)));
        emit_setcc_vreg(c, d_flg, ov_cc, loc);
        emit_copy(c, d_res, p_ax, loc);
    } else {
        emit_2addr_bin(c, is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR,
                       is_sub ? MI_X64_SUB_RI : MI_X64_ADD_RI,
                       d_res, &inst->operands[0], &inst->operands[1], !is_sub, loc);
        emit_setcc_vreg(c, d_flg, ov_cc, loc);
    }
}

static void i8086_isel_inst(I8086ISelCtx *c, PirInstId iid) {
    if (c->inst_fused[iid]) return;
    const PirInst *inst = &c->fn->insts.data[iid];
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint16_t v = (inst->operands[0].kind == PIR_OPER_IMM_INT)
                         ? pir_isel_eval_imm_u16(&inst->operands[0]) : 0u;
            if (i8086_val_width(inst->ty) == 1u) v &= 0xFFu;
            emit_mov_imm(c, dst, v, loc);
            return;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            PirSymMeta sm = pir_isel_lookup_sym(c->mod, inst->operands[0].u.sym.name);
            emit(c, minst_make_2(MI_X64_SYM_ADDR, 2u, loc,
                mop_vreg_def(dst),
                mop_sym(inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset,
                        sm.is_func, sm.is_tls, false)));
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 2u, loc,
                mop_vreg_def(dst), mop_slot(c->alloca_slot[inst->results[0]]), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 2u) ? inst->align : 2u;
            if (al > 32768u) al = 32768u;
            MVReg rounded = new_gp(c), sp_v = new_gp(c);
            emit_copy(c, rounded, sz, loc);
            emit(c, minst_make_2(MI_X64_ADD_RI, 2u, loc, mop_vreg_defuse(rounded), mop_imm((int64_t)(al - 1u))));
            emit(c, minst_make_2(MI_X64_AND_RI, 2u, loc, mop_vreg_defuse(rounded),
                                 mop_imm((int64_t)(int16_t)(~(al - 1u)))));
            MInst r_sp = minst_make_1(MI_X64_MOV_RSP, 2u, loc, mop_vreg_def(sp_v));
            r_sp.aux_id = 0u; /* dst = SP */
            emit(c, r_sp);
            emit(c, minst_make_2(MI_X64_SUB_RR, 2u, loc, mop_vreg_defuse(sp_v), mop_vreg_use(rounded)));
            if (al > 2u) {
                emit(c, minst_make_2(MI_X64_AND_RI, 2u, loc, mop_vreg_defuse(sp_v),
                                     mop_imm((int64_t)(int16_t)(~(al - 1u)))));
            }
            MInst w_sp = minst_make_1(MI_X64_MOV_RSP, 2u, loc, mop_vreg_use(sp_v));
            w_sp.aux_id = 1u; /* SP = src */
            emit(c, w_sp);
            emit_copy(c, dst, sp_v, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst mi = minst_make_1(MI_X64_MOV_RSP, 2u, loc, mop_vreg_def(dst));
            mi.aux_id = 0u;
            emit(c, mi);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst mi = minst_make_1(MI_X64_MOV_RSP, 2u, loc, mop_vreg_use(src));
            mi.aux_id = 1u;
            emit(c, mi);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_slot = false;
            uint32_t slot = 0u;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (resolve_addr(c, &inst->operands[0], &is_slot, &slot, &base, &disp) &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = disp + (int64_t)(int16_t)pir_isel_eval_imm_u16(&inst->operands[1]);
                if (is_slot && off >= -32768 && off <= 32767) {
                    emit(c, minst_make_3(MI_FRAME_ADDR, 2u, loc,
                        mop_vreg_def(dst), mop_slot(slot), mop_imm(off)));
                    return;
                }
            }
            emit_2addr_bin(c, MI_X64_ADD_RR, MI_X64_ADD_RI, dst,
                           &inst->operands[0], &inst->operands[1], true, loc);
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i8086_val_width(inst->ty);
            bool is_vol = (inst->flags & PIR_FLAG_VOLATILE) != 0u;
            bool is_slot = false;
            uint32_t slot = 0u;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (resolve_addr(c, &inst->operands[0], &is_slot, &slot, &base, &disp)) {
                if (is_slot) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                        mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                    ld.aux_width   = w;
                    ld.is_volatile = is_vol;
                    emit(c, ld);
                    return;
                }
                MInst ld = minst_make_3(MI_X64_MOV_RM, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(disp));
                ld.is_volatile = is_vol;
                emit(c, ld);
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_X64_MOV_RM, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_volatile = is_vol;
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            uint8_t w = i8086_val_width(inst->ty);
            bool is_vol = (inst->flags & PIR_FLAG_VOLATILE) != 0u;
            MVReg val = mat_op(c, &inst->operands[0], loc);
            bool is_slot = false;
            uint32_t slot = 0u;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (resolve_addr(c, &inst->operands[1], &is_slot, &slot, &base, &disp)) {
                if (is_slot) {
                    MInst st = minst_make_3(MI_STORE_SLOT, w, loc,
                        mop_vreg_use(val), mop_slot(slot), mop_imm(disp));
                    st.aux_width   = w;
                    st.is_volatile = is_vol;
                    emit(c, st);
                    return;
                }
                MInst st = minst_make_3(MI_X64_MOV_MR, w, loc,
                    mop_vreg_use(val), mop_vreg_use(base), mop_imm(disp));
                st.is_volatile = is_vol;
                emit(c, st);
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(MI_X64_MOV_MR, w, loc,
                mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
            st.is_volatile = is_vol;
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i8086_val_width(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_X64_MOV_RM, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_volatile = true;
            emit(c, ld);
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            uint8_t w = i8086_val_width(inst->ty);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(MI_X64_MOV_MR, w, loc,
                mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
            st.is_volatile = true;
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i8086_val_width(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            /* Pin ptr=BX, val=DX, dst_old=AX (all have 8-bit subregs & BX is valid [bx] base!) */
            MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
            MVReg p_bx = new_gp(c); c->mf->vregs.data[p_bx].fixed_preg = I8086_BX;
            MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
            MPCopyEntry ents[2];
            memset(ents, 0, sizeof(ents));
            ents[0].dst = p_bx; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
            ents[1].dst = p_dx; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 2u, loc);
            pc.aux_id = pid;
            emit(c, pc);
            MInst rmw = minst_make_3(MI_X64_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(p_ax), mop_vreg_use(p_bx), mop_vreg_use(p_dx));
            rmw.aux_id = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            emit_copy(c, dst, p_ax, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w   = i8086_val_width(inst->ty);
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp   = mat_op(c, &inst->operands[1], loc);
            MVReg des   = mat_op(c, &inst->operands[2], loc);
            /* Pin: exp/old=AX, ptr=BX, des=CX, ok=DX (all 4 have 8-bit subregs & [bx]!) */
            MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
            MVReg p_bx = new_gp(c); c->mf->vregs.data[p_bx].fixed_preg = I8086_BX;
            MVReg p_cx = new_gp(c); c->mf->vregs.data[p_cx].fixed_preg = I8086_CX;
            MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
            MPCopyEntry ents[3];
            memset(ents, 0, sizeof(ents));
            ents[0].dst = p_ax; ents[0].src = exp; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
            ents[1].dst = p_bx; ents[1].src = ptr; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
            ents[2].dst = p_cx; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 2u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 2u, loc);
            pc.aux_id = pid;
            emit(c, pc);
            MInst cas = minst_make(MI_X64_ATOMIC_CAS, w, loc);
            cas.op_count = 4u;
            cas.ops[0]   = mop_vreg_defuse(p_ax);
            cas.ops[1]   = mop_vreg_def_ec(p_dx);
            cas.ops[2]   = mop_vreg_use(p_bx);
            cas.ops[3]   = mop_vreg_use(p_cx);
            emit(c, cas);
            emit_copy(c, d_old, p_ax, loc);
            emit_copy(c, d_ok,  p_dx, loc);
            return;
        }

        case PIR_OP_FENCE:
            return;

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i8086_val_width(inst->ty);
            bool is_sub = (inst->op == PIR_OP_SUB);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            if (!trap_s && !trap_u) {
                /* Unary negation idiom: 0 - x -> NEG */
                uint16_t k0 = 0u;
                if (is_sub && try_eval_const16(c, &inst->operands[0], &k0) && k0 == 0u) {
                    MVReg rv = mat_op(c, &inst->operands[1], loc);
                    emit_copy(c, dst, rv, loc);
                    emit(c, minst_make_1(MI_X64_NEG, 2u, loc, mop_vreg_defuse(dst)));
                    return;
                }
                emit_2addr_bin(c, is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR,
                               is_sub ? MI_X64_SUB_RI : MI_X64_ADD_RI,
                               dst, &inst->operands[0], &inst->operands[1], !is_sub, loc);
                return;
            }
            MCond ov_cc = trap_s ? MCOND_VS : MCOND_CC;
            if (w == 1u) {
                MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
                MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
                MVReg lv = mat_op(c, &inst->operands[0], loc);
                MVReg rv = mat_op(c, &inst->operands[1], loc);
                emit_copy(c, p_ax, lv, loc);
                emit_copy(c, p_dx, rv, loc);
                emit(c, minst_make_2(is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR, 1u, loc,
                                     mop_vreg_defuse(p_ax), mop_vreg_use(p_dx)));
                emit_trap_if_jcc(c, ov_cc, loc);
                emit_copy(c, dst, p_ax, loc);
            } else {
                emit_2addr_bin(c, is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR,
                               is_sub ? MI_X64_SUB_RI : MI_X64_ADD_RI,
                               dst, &inst->operands[0], &inst->operands[1], !is_sub, loc);
                emit_trap_if_jcc(c, ov_cc, loc);
            }
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i8086_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            if (!trap_s && !trap_u) {
                /* Strength-reduce small power-of-2 & constant multiplies (8086 MUL is ~120 cycles!) */
                uint16_t k = 0u;
                const PirOperand *x_op = NULL;
                if (try_eval_const16(c, &inst->operands[1], &k)) {
                    x_op = &inst->operands[0];
                } else if (try_eval_const16(c, &inst->operands[0], &k)) {
                    x_op = &inst->operands[1];
                }
                if (x_op) {
                    if (w == 1u) k &= 0xFFu;
                    if (k == 0u) { emit_mov_imm(c, dst, 0u, loc); return; }
                    if (k == 1u) { emit_copy(c, dst, mat_op(c, x_op, loc), loc); return; }
                    if (k == (w == 1u ? 0xFFu : 0xFFFFu)) {
                        emit_copy(c, dst, mat_op(c, x_op, loc), loc);
                        emit(c, minst_make_1(MI_X64_NEG, 2u, loc, mop_vreg_defuse(dst)));
                        return;
                    }
                    if ((k & (uint16_t)(k - 1u)) == 0u) {
                        uint16_t sh = 0u, tmp = k;
                        while (tmp > 1u) { tmp >>= 1u; sh++; }
                        emit_copy(c, dst, mat_op(c, x_op, loc), loc);
                        if (sh <= 3u || sh == 8u) {
                            emit(c, minst_make_2(MI_X64_SHL_RI, 2u, loc, mop_vreg_defuse(dst), mop_imm((int64_t)sh)));
                        } else {
                            MVReg p_cx = new_gp(c); c->mf->vregs.data[p_cx].fixed_preg = I8086_CX;
                            emit_mov_imm(c, p_cx, sh, loc);
                            emit(c, minst_make_2(MI_X64_SHL_CL, 2u, loc, mop_vreg_defuse(dst), mop_vreg_use(p_cx)));
                        }
                        return;
                    }
                    if (k == 3u || k == 5u || k == 9u) {
                        int64_t sh = (k == 3u) ? 1 : (k == 5u) ? 2 : 3;
                        MVReg xv = mat_op(c, x_op, loc);
                        emit_copy(c, dst, xv, loc);
                        emit(c, minst_make_2(MI_X64_SHL_RI, 2u, loc, mop_vreg_defuse(dst), mop_imm(sh)));
                        emit(c, minst_make_2(MI_X64_ADD_RR, 2u, loc, mop_vreg_defuse(dst), mop_vreg_use(xv)));
                        return;
                    }
                    if (k == 6u || k == 10u || k == 12u) {
                        int64_t sh1 = (k == 10u) ? 2 : 1;
                        int64_t sh2 = (k == 12u) ? 2 : 1;
                        MVReg xv = mat_op(c, x_op, loc);
                        emit_copy(c, dst, xv, loc);
                        emit(c, minst_make_2(MI_X64_SHL_RI, 2u, loc, mop_vreg_defuse(dst), mop_imm(sh1)));
                        emit(c, minst_make_2(MI_X64_ADD_RR, 2u, loc, mop_vreg_defuse(dst), mop_vreg_use(xv)));
                        emit(c, minst_make_2(MI_X64_SHL_RI, 2u, loc, mop_vreg_defuse(dst), mop_imm(sh2)));
                        return;
                    }
                }
                MVReg lv = mat_op(c, &inst->operands[0], loc);
                MVReg rv = mat_op(c, &inst->operands[1], loc);
                emit_mul_1(c, dst, MVREG_NONE, lv, rv, false, loc);
                return;
            }
            if (w == 1u) {
                MVReg lv = mat_ext16(c, &inst->operands[0], 1u, trap_s, loc);
                MVReg rv = mat_ext16(c, &inst->operands[1], 1u, trap_s, loc);
                MVReg prod = new_gp(c);
                emit_mul_1(c, prod, MVREG_NONE, lv, rv, trap_s, loc);
                MVReg chk = new_gp(c);
                if (trap_s) emit_sext8(c, chk, prod, loc);
                else        emit_zext8(c, chk, prod, loc);
                emit(c, minst_make_2(MI_X64_CMP_RR, 2u, loc, mop_vreg_use(prod), mop_vreg_use(chk)));
                emit_trap_if_jcc(c, MCOND_NE, loc);
                emit_copy(c, dst, prod, loc);
            } else {
                MVReg lv = mat_op(c, &inst->operands[0], loc);
                MVReg rv = mat_op(c, &inst->operands[1], loc);
                MVReg p_ax = new_gp(c); c->mf->vregs.data[p_ax].fixed_preg = I8086_AX;
                MVReg p_dx = new_gp(c); c->mf->vregs.data[p_dx].fixed_preg = I8086_DX;
                emit_copy(c, p_ax, lv, loc);
                MInst mu = minst_make(trap_s ? MI_X64_IMUL_1 : MI_X64_MUL_1, 2u, loc);
                mu.op_count = 3u;
                mu.ops[0]   = mop_vreg_defuse(p_ax);
                mu.ops[1]   = mop_vreg_def(p_dx);
                mu.ops[2]   = mop_vreg_use(rv);
                emit(c, mu);
                emit_trap_if_jcc(c, MCOND_VS, loc);
                emit_copy(c, dst, p_ax, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            uint8_t w = i8086_val_width(inst->ty);
            MVReg lv = mat_ext16(c, &inst->operands[0], w, is_s, loc);
            MVReg rv = mat_ext16(c, &inst->operands[1], w, is_s, loc);
            if (w == 1u) {
                MVReg prod = new_gp(c);
                emit_mul_1(c, prod, MVREG_NONE, lv, rv, is_s, loc);
                emit_copy(c, c->val_vreg[inst->results[0]], prod, loc);
                MVReg hi = c->val_vreg[inst->results[1]];
                emit_copy(c, hi, prod, loc);
                emit(c, minst_make_2(MI_X64_SHR_RI, 2u, loc, mop_vreg_defuse(hi), mop_imm(8)));
            } else {
                emit_mul_1(c, c->val_vreg[inst->results[0]], c->val_vreg[inst->results[1]],
                           lv, rv, is_s, loc);
            }
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            emit_div_rem(c, inst, loc);
            return;

        case PIR_OP_AND:
            emit_2addr_bin(c, MI_X64_AND_RR, MI_X64_AND_RI, c->val_vreg[inst->results[0]],
                           &inst->operands[0], &inst->operands[1], true, loc);
            return;

        case PIR_OP_OR:
            emit_2addr_bin(c, MI_X64_OR_RR, MI_X64_OR_RI, c->val_vreg[inst->results[0]],
                           &inst->operands[0], &inst->operands[1], true, loc);
            return;

        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint16_t k = 0u;
            if (try_eval_const16(c, &inst->operands[1], &k) && k == 0xFFFFu) {
                emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), loc);
                emit(c, minst_make_1(MI_X64_NOT, 2u, loc, mop_vreg_defuse(dst)));
                return;
            }
            emit_2addr_bin(c, MI_X64_XOR_RR, MI_X64_XOR_RI, dst,
                           &inst->operands[0], &inst->operands[1], true, loc);
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR:
        case PIR_OP_ROTL:
        case PIR_OP_ROTR:
            emit_shift_or_rot(c, inst, loc);
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
            emit_ovf_or_carry(c, inst, loc);
            return;

        case PIR_OP_TRUNC:
        case PIR_OP_BITCAST:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = i8086_val_width(inst->operands[0].type);
            if (sw == 1u) emit_zext8(c, dst, mat_op(c, &inst->operands[0], loc), loc);
            else          emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), loc);
            return;
        }

        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = i8086_val_width(inst->operands[0].type);
            if (sw == 1u) emit_sext8(c, dst, mat_op(c, &inst->operands[0], loc), loc);
            else          emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), loc);
            return;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MCond cc = emit_icmp_flags(c, inst, loc);
            emit_setcc_vreg(c, c->val_vreg[inst->results[0]], cc, loc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg tv  = mat_op(c, &inst->operands[1], loc);
            MVReg fv  = mat_op(c, &inst->operands[2], loc);
            uint32_t take_f = mfunc_new_block(c->mf, NULL);
            uint32_t done_b = mfunc_new_block(c->mf, NULL);
            emit_copy(c, dst, tv, loc);
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ci = c->val_def_inst[inst->operands[0].u.val];
                if (ci != PIR_INVALID_ID && c->inst_fused[ci] &&
                    is_icmp_op(c->fn->insts.data[ci].op)) {
                    MCond cc = emit_icmp_flags(c, &c->fn->insts.data[ci], loc);
                    emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(cc), mop_block(done_b)));
                } else {
                    MVReg cv = mat_ext16(c, &inst->operands[0], i8086_val_width(inst->operands[0].type), false, loc);
                    emit(c, minst_make_2(MI_X64_TEST_RR, 2u, loc, mop_vreg_use(cv), mop_vreg_use(cv)));
                    emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(MCOND_NE), mop_block(done_b)));
                }
            } else {
                MVReg cv = mat_ext16(c, &inst->operands[0], i8086_val_width(inst->operands[0].type), false, loc);
                emit(c, minst_make_2(MI_X64_TEST_RR, 2u, loc, mop_vreg_use(cv), mop_vreg_use(cv)));
                emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(MCOND_NE), mop_block(done_b)));
            }
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(take_f)));
            mfunc_add_edge(c->mf, c->cur_mblk, done_b);
            mfunc_add_edge(c->mf, c->cur_mblk, take_f);

            c->cur_mblk = take_f;
            emit_copy(c, dst, fv, loc);
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(done_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, done_b);

            c->cur_mblk = done_b;
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 2u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT: {
            c->mf->has_calls = true;
            bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
            PirCallSigInfo csig;
            pir_isel_collect_call_sig(c->mod, inst, &csig);
            bool is_var                    = csig.is_variadic;
            const PirParamDecl *callee_p   = csig.params;
            uint32_t callee_pc             = csig.param_count;
            uint32_t arg_start             = 1u;
            uint32_t nargs                 = (inst->operand_count > arg_start)
                                             ? (inst->operand_count - arg_start) : 0u;

            uint64_t *a_byval = nargs ? (uint64_t *)calloc(nargs, sizeof(uint64_t)) : NULL;
            uint8_t  *a_grp   = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
            MPReg    *a_regs  = nargs ? (MPReg *)calloc(nargs, sizeof(MPReg)) : NULL;
            int64_t  *a_off   = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
            MVReg    *a_vregs = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
            if (nargs && (!a_byval || !a_grp || !a_regs || !a_off || !a_vregs)) abort();

            MVReg raw_fn = is_ind ? mat_op(c, &inst->operands[0], loc) : MVREG_NONE;
            for (uint32_t i = 0u; i < nargs; ++i) {
                const PirOperand *aop = &inst->operands[arg_start + i];
                if (i < callee_pc && callee_p) {
                    a_byval[i] = callee_p[i].abi_byval_size;
                    a_grp[i]   = callee_p[i].abi_group_words;
                }
                if (aop->call_byval_size > 0u)  a_byval[i] = aop->call_byval_size;
                if (aop->call_group_words >= 2u) a_grp[i]  = aop->call_group_words;
                a_vregs[i] = mat_op(c, aop, loc);
            }

            uint64_t out_bytes = i8086_plan_args(nargs, is_var, a_byval, a_grp, a_regs, a_off);
            if (out_bytes > c->mf->max_out_args_bytes) {
                c->mf->max_out_args_bytes = out_bytes;
            }
            if (out_bytes > 0u) {
                emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 2u, loc, mop_imm((int64_t)out_bytes)));
            }

            for (uint32_t i = 0u; i < nargs; ++i) {
                if (a_regs[i] != MREG_NONE) continue;
                if (a_byval[i] > 0u) {
                    MInst cp = minst_make_2(MI_COPY_OUTARG_MEM, 2u, loc,
                                            mop_vreg_use(a_vregs[i]), mop_imm(a_off[i]));
                    cp.aux_id = (uint32_t)a_byval[i];
                    emit(c, cp);
                } else {
                    emit(c, minst_make_2(MI_STORE_OUTARG, 2u, loc,
                                         mop_vreg_use(a_vregs[i]), mop_imm(a_off[i])));
                }
            }

            MPCopyEntry pc_ents[4];
            memset(pc_ents, 0, sizeof(pc_ents));
            uint32_t pc_cnt = 0u;
            MVReg ind_fn_v = MVREG_NONE;
            if (is_ind) {
                ind_fn_v = new_gp(c);
                c->mf->vregs.data[ind_fn_v].fixed_preg = I8086_BX;
                pc_ents[pc_cnt].dst       = ind_fn_v;
                pc_ents[pc_cnt].src       = raw_fn;
                pc_ents[pc_cnt].rclass    = MREG_CLASS_GP;
                pc_ents[pc_cnt].byte_size = 2u;
                pc_cnt++;
            }
            for (uint32_t i = 0u; i < nargs; ++i) {
                if (a_regs[i] == MREG_NONE) continue;
                MVReg pv = new_gp(c);
                c->mf->vregs.data[pv].fixed_preg = a_regs[i];
                pc_ents[pc_cnt].dst       = pv;
                pc_ents[pc_cnt].src       = a_vregs[i];
                pc_ents[pc_cnt].rclass    = MREG_CLASS_GP;
                pc_ents[pc_cnt].byte_size = 2u;
                pc_cnt++;
            }
            if (pc_cnt > 0u) {
                uint32_t pid = mfunc_add_pcopy(c->mf, pc_ents, pc_cnt);
                MInst pc = minst_make(MI_PCOPY, 2u, loc);
                pc.aux_id = pid;
                emit(c, pc);
            }

            MInst cl;
            if (is_ind) {
                cl = minst_make_1(MI_X64_CALL_IND, 2u, loc, mop_vreg_use(ind_fn_v));
            } else {
                cl = minst_make_1(MI_X64_CALL, 2u, loc,
                                  mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
            }
            cl.is_call = true;
            emit(c, cl);

            if (out_bytes > 0u) {
                emit(c, minst_make_1(MI_CALL_ADJ_UP, 2u, loc, mop_imm((int64_t)out_bytes)));
            }

            uint32_t rc = pir_inst_result_count(inst);
            if (rc == 1u && csig.ret_type.kind == PIR_TYPE_SCALAR &&
                csig.ret_type.u.scalar == PIR_SCALAR_VOID) {
                rc = 0u;
            }
            if (rc > 2u) rc = 2u;
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rvid = pir_inst_result(inst, r);
                if (rvid == PIR_INVALID_ID) continue;
                MVReg rv = c->val_vreg[rvid];
                if (c->mf->vregs.data[rv].hint_preg == MREG_NONE) {
                    c->mf->vregs.data[rv].hint_preg = I8086_RET_REGS[r];
                }
                emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(rv), mop_preg_use(I8086_RET_REGS[r])));
            }

            free(a_byval);
            free(a_grp);
            free(a_regs);
            free(a_off);
            free(a_vregs);
            return;
        }

        case PIR_OP_JMP: {
            const PirBranchTarget *bt = &inst->targets[0];
            uint32_t dst_mb = c->blk_map[bt->target];
            emit_branch_pcopy(c, bt, loc);
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            const PirBranchTarget *t_bt = &inst->targets[0];
            const PirBranchTarget *f_bt = &inst->targets[1];
            uint32_t t_mb = c->blk_map[t_bt->target];
            uint32_t f_mb = c->blk_map[f_bt->target];
            bool t_args   = (t_bt->arg_count > 0u);
            bool f_args   = (f_bt->arg_count > 0u);
            uint32_t t_tr = t_args ? mfunc_new_block(c->mf, NULL) : t_mb;
            uint32_t f_tr = f_args ? mfunc_new_block(c->mf, NULL) : f_mb;
            MCond cc = MCOND_NE;
            bool fused = false;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ci = c->val_def_inst[inst->operands[0].u.val];
                if (ci != PIR_INVALID_ID && c->inst_fused[ci] &&
                    is_icmp_op(c->fn->insts.data[ci].op)) {
                    cc    = emit_icmp_flags(c, &c->fn->insts.data[ci], loc);
                    fused = true;
                }
            }
            if (!fused) {
                MVReg cv = mat_ext16(c, &inst->operands[0],
                                     i8086_val_width(inst->operands[0].type), false, loc);
                emit(c, minst_make_2(MI_X64_TEST_RR, 2u, loc, mop_vreg_use(cv), mop_vreg_use(cv)));
                cc = MCOND_NE;
            }
            uint32_t orig_mb = c->cur_mblk;
            emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(cc), mop_block(t_tr)));
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(f_tr)));
            mfunc_add_edge(c->mf, orig_mb, t_tr);
            mfunc_add_edge(c->mf, orig_mb, f_tr);
            if (t_args) {
                c->cur_mblk = t_tr;
                emit_branch_pcopy(c, t_bt, loc);
                emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(t_mb)));
                mfunc_add_edge(c->mf, t_tr, t_mb);
            }
            if (f_args) {
                c->cur_mblk = f_tr;
                emit_branch_pcopy(c, f_bt, loc);
                emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(f_mb)));
                mfunc_add_edge(c->mf, f_tr, f_mb);
            }
            c->cur_mblk = orig_mb;
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = i8086_val_width(inst->operands[0].type);
            const PirBranchTarget *def_bt = &inst->targets[0];
            uint32_t def_dest = c->blk_map[def_bt->target];
            uint32_t def_mb   = (def_bt->arg_count > 0u) ? mfunc_new_block(c->mf, NULL) : def_dest;
            uint32_t ncases   = inst->switch_case_count;
            uint32_t *case_mbs = ncases ? (uint32_t *)malloc((size_t)ncases * sizeof(uint32_t)) : NULL;
            if (ncases && !case_mbs) abort();
            uint32_t orig_mb = c->cur_mblk;
            if (def_bt->arg_count > 0u) {
                c->cur_mblk = def_mb;
                emit_branch_pcopy(c, def_bt, loc);
                emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(def_dest)));
                mfunc_add_edge(c->mf, def_mb, def_dest);
            }
            for (uint32_t k = 0u; k < ncases; ++k) {
                const PirBranchTarget *cbt = &inst->switch_cases[k].target;
                uint32_t cdest = c->blk_map[cbt->target];
                if (cbt->arg_count > 0u) {
                    uint32_t tr = mfunc_new_block(c->mf, NULL);
                    c->cur_mblk = tr;
                    emit_branch_pcopy(c, cbt, loc);
                    emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(cdest)));
                    mfunc_add_edge(c->mf, tr, cdest);
                    case_mbs[k] = tr;
                } else {
                    case_mbs[k] = cdest;
                }
            }
            c->cur_mblk = orig_mb;

            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);

            if (plan.use_jtable) {
                MVReg val = mat_ext16(c, &inst->operands[0], w, plan.use_signed, loc);
                MVReg idx = new_gp(c);
                emit_copy(c, idx, val, loc);
                if (plan.min_val != 0) {
                    emit(c, minst_make_2(MI_X64_SUB_RI, 2u, loc,
                                         mop_vreg_defuse(idx), mop_imm((int64_t)(int16_t)plan.min_val)));
                }
                emit(c, minst_make_2(MI_X64_CMP_RI, 2u, loc,
                                     mop_vreg_use(idx), mop_imm((int64_t)plan.span)));
                emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(MCOND_CS), mop_block(def_mb)));

                uint32_t *entries = (uint32_t *)malloc((size_t)plan.span * sizeof(uint32_t));
                if (!entries) abort();
                for (uint32_t e = 0u; e < plan.span; ++e) entries[e] = def_mb;
                for (uint32_t k = 0u; k < ncases; ++k) {
                    int64_t cv = plan.use_signed
                                 ? pir_switch_case_s64(&inst->switch_cases[k], inst->operands[0].type)
                                 : (int64_t)pir_switch_case_u64(&inst->switch_cases[k], inst->operands[0].type);
                    uint32_t slot_i = (uint32_t)(cv - plan.min_val);
                    if (slot_i < plan.span) entries[slot_i] = case_mbs[k];
                }
                uint32_t jtid = mfunc_add_jtable(c->mf, plan.min_val, plan.span, entries, def_mb);
                free(entries);

                /* Pin jump-table index in BX (so `add bx, bx; jmp [bx + LJT]` is 2 instructions!) */
                MVReg p_bx = new_gp(c); c->mf->vregs.data[p_bx].fixed_preg = I8086_BX;
                emit_copy(c, p_bx, idx, loc);
                emit(c, minst_make_2(MI_X64_SWITCH_TBL, 2u, loc,
                                     mop_vreg_use(p_bx), mop_jtable(jtid)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                for (uint32_t k = 0u; k < ncases; ++k) {
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mbs[k]);
                }
                free(case_mbs);
                return;
            }

            MVReg val = mat_ext16(c, &inst->operands[0], w, false, loc);
            for (uint32_t k = 0u; k < ncases; ++k) {
                uint16_t cv = (uint16_t)pir_isel_switch_case_u64(&inst->switch_cases[k], inst->operands[0].type);
                emit(c, minst_make_2(MI_X64_CMP_RI, 2u, loc, mop_vreg_use(val), mop_imm((int64_t)(int16_t)cv)));
                emit(c, minst_make_2(MI_X64_JCC, 2u, loc, mop_cond(MCOND_EQ), mop_block(case_mbs[k])));
                mfunc_add_edge(c->mf, orig_mb, case_mbs[k]);
            }
            free(case_mbs);
            emit(c, minst_make_1(MI_X64_JMP, 2u, loc, mop_block(def_mb)));
            mfunc_add_edge(c->mf, orig_mb, def_mb);
            return;
        }

        case PIR_OP_RET: {
            uint32_t rc = inst->operand_count;
            if (rc > 2u) rc = 2u;
            MInst ret_ins = minst_make(MI_X64_RET, 2u, loc);
            if (rc == 1u) {
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                if (c->mf->vregs.data[rv].hint_preg == MREG_NONE) {
                    c->mf->vregs.data[rv].hint_preg = I8086_AX;
                }
                emit(c, minst_make_2(MI_COPY, 2u, loc, mop_preg_def(I8086_AX), mop_vreg_use(rv)));
                ret_ins.ops[ret_ins.op_count++] = mop_preg_use(I8086_AX);
            } else if (rc == 2u) {
                MVReg rv0 = mat_op(c, &inst->operands[0], loc);
                MVReg rv1 = mat_op(c, &inst->operands[1], loc);
                MVReg p0 = new_gp(c); c->mf->vregs.data[p0].fixed_preg = I8086_AX;
                MVReg p1 = new_gp(c); c->mf->vregs.data[p1].fixed_preg = I8086_DX;
                MPCopyEntry ents[2];
                memset(ents, 0, sizeof(ents));
                ents[0].dst = p0; ents[0].src = rv0; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
                ents[1].dst = p1; ents[1].src = rv1; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
                uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
                MInst pc = minst_make(MI_PCOPY, 2u, loc);
                pc.aux_id = pid;
                emit(c, pc);
                ret_ins.ops[ret_ins.op_count++] = mop_vreg_use(p0);
                ret_ins.ops[ret_ins.op_count++] = mop_vreg_use(p1);
            }
            emit(c, ret_ins);
            return;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_X64_UD2, 2u, loc));
            return;

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE: case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC:
        case PIR_OP_SITOFP: case PIR_OP_UITOFP: case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF:
        case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "i8086 backend: unlowered PIR opcode %u in @%s",
                           (unsigned)inst->op, c->fn->name);
            c->ok = false;
            return;
    }
}

bool pir_i8086_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, i8086_vreg_spec, false, PIR_ISEL_ALLOCA_NONE, 2u, &maps);

    I8086ISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod         = mod;
    c.fn          = fn;
    c.target      = target;
    c.mf          = out_mf;
    c.diag        = diag;
    c.ok          = true;
    c.val_vreg    = maps.val_vreg;
    c.blk_map     = maps.blk_map;
    c.alloca_slot = (uint32_t *)malloc((size_t)(fn->values.len + 1u) * sizeof(uint32_t));
    c.val_def_inst = (PirInstId *)malloc((size_t)(fn->values.len + 1u) * sizeof(PirInstId));
    c.val_def_blk  = (uint32_t *)malloc((size_t)(fn->values.len + 1u) * sizeof(uint32_t));
    c.val_uses     = (uint32_t *)calloc((size_t)(fn->values.len + 1u), sizeof(uint32_t));
    c.inst_fused   = (uint8_t *)calloc((size_t)(fn->insts.len + 1u), sizeof(uint8_t));
    if (!c.alloca_slot || !c.val_def_inst || !c.val_def_blk || !c.val_uses || !c.inst_fused) abort();

    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        c.alloca_slot[v]  = UINT32_MAX;
        c.val_def_inst[v] = PIR_INVALID_ID;
        c.val_def_blk[v]  = UINT32_MAX;
    }

    uint32_t nblks = fn->blocks.len;
    /* Pass 1: allocate fixed alloca slots & collect def/use counts for fusion */
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_DBG_DECLARE || inst->op == PIR_OP_DBG_VALUE) continue;
            uint32_t nr = pir_inst_result_count(inst);
            for (uint32_t r = 0u; r < nr; ++r) {
                PirValueId vid = pir_inst_result(inst, r);
                if (vid != PIR_INVALID_ID && vid < fn->values.len) {
                    c.val_def_inst[vid] = iid;
                    c.val_def_blk[vid]  = b;
                }
            }
            if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID) {
                uint64_t sz = (inst->imm_u64 > 0u) ? inst->imm_u64 : 1u;
                uint32_t al = (inst->align > 2u) ? 2u : (inst->align > 0u ? inst->align : 2u);
                c.alloca_slot[inst->results[0]] = mfunc_add_slot(out_mf, sz, al, false);
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < fn->values.len) {
                    c.val_uses[inst->operands[k].u.val]++;
                }
            }
            if (inst->op == PIR_OP_JMP || inst->op == PIR_OP_BR || inst->op == PIR_OP_SWITCH) {
                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u : 1u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                        if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                            inst->targets[t].args[a].u.val < fn->values.len) {
                            c.val_uses[inst->targets[t].args[a].u.val]++;
                        }
                    }
                }
            }
            if (inst->op == PIR_OP_SWITCH) {
                for (uint32_t sc = 0u; sc < inst->switch_case_count; ++sc) {
                    for (uint32_t a = 0u; a < inst->switch_cases[sc].target.arg_count; ++a) {
                        if (inst->switch_cases[sc].target.args[a].kind == PIR_OPER_VAL &&
                            inst->switch_cases[sc].target.args[a].u.val < fn->values.len) {
                            c.val_uses[inst->switch_cases[sc].target.args[a].u.val]++;
                        }
                    }
                }
            }
        }
    }

    /* Pass 2: fuse single-use same-block icmp -> br/select, and (x & imm) -> cmp ==/!= 0 */
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if ((inst->op == PIR_OP_BR || inst->op == PIR_OP_SELECT) &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ci = c.val_def_inst[cv];
                if (ci != PIR_INVALID_ID && c.val_uses[cv] == 1u &&
                    c.val_def_blk[cv] == b && is_icmp_op(fn->insts.data[ci].op)) {
                    c.inst_fused[ci] = 1u;
                }
            }
            if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                uint16_t rk = 0u;
                uint8_t cw = i8086_val_width(inst->operands[0].type);
                if (try_eval_const16(&c, &inst->operands[1], &rk) &&
                    ((cw == 1u ? (rk & 0xFFu) : rk) == 0u)) {
                    PirValueId av = inst->operands[0].u.val;
                    PirInstId ai = c.val_def_inst[av];
                    uint16_t mk = 0u;
                    if (ai != PIR_INVALID_ID && c.val_uses[av] == 1u &&
                        c.val_def_blk[av] == b && fn->insts.data[ai].op == PIR_OP_AND &&
                        try_eval_const16(&c, &fn->insts.data[ai].operands[1], &mk)) {
                        c.inst_fused[ai] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 3: materialize incoming function arguments */
    c.cur_mblk = 0u;
    uint32_t nparams = fn->param_count;
    uint64_t *p_byval = nparams ? (uint64_t *)calloc(nparams, sizeof(uint64_t)) : NULL;
    uint8_t  *p_grp   = nparams ? (uint8_t *)calloc(nparams, sizeof(uint8_t)) : NULL;
    MPReg    *p_regs  = nparams ? (MPReg *)calloc(nparams, sizeof(MPReg)) : NULL;
    int64_t  *p_off   = nparams ? (int64_t *)calloc(nparams, sizeof(int64_t)) : NULL;
    if (nparams && (!p_byval || !p_grp || !p_regs || !p_off)) abort();

    for (uint32_t i = 0u; i < nparams; ++i) {
        p_byval[i] = fn->params[i].abi_byval_size;
        p_grp[i]   = fn->params[i].abi_group_words;
    }
    uint64_t fixed_stk = i8086_plan_args(nparams, fn->is_variadic, p_byval, p_grp, p_regs, p_off);
    out_mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

    for (uint32_t i = 0u; i < nparams; ++i) {
        if (p_regs[i] == MREG_NONE) continue;
        MVReg pv = c.val_vreg[fn->params[i].val_id];
        out_mf->vregs.data[pv].hint_preg = p_regs[i];
        emit(&c, minst_make_2(MI_COPY, 2u, 0u, mop_vreg_def(pv), mop_preg_use(p_regs[i])));
    }
    for (uint32_t i = 0u; i < nparams; ++i) {
        if (p_regs[i] != MREG_NONE) continue;
        MVReg pv = c.val_vreg[fn->params[i].val_id];
        if (p_byval[i] > 0u) {
            emit(&c, minst_make_2(MI_INARG_ADDR, 2u, 0u, mop_vreg_def(pv), mop_imm(p_off[i])));
        } else {
            emit(&c, minst_make_2(MI_LOAD_INARG, 2u, 0u, mop_vreg_def(pv), mop_imm(p_off[i])));
        }
    }
    free(p_byval);
    free(p_grp);
    free(p_regs);
    free(p_off);

    /* Pass 4: lower every block */
    for (uint32_t b = 0u; b < nblks && c.ok; ++b) {
        c.cur_mblk = c.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            i8086_isel_inst(&c, blk->insts.data[j]);
        }
    }

    pir_isel_free_func_maps(&maps);
    free(c.alloca_slot);
    free(c.val_def_inst);
    free(c.val_def_blk);
    free(c.val_uses);
    free(c.inst_fused);
    return c.ok;
}
