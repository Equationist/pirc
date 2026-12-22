/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared 16-bit Virtual-Register Instruction Selection (LIR -> MIR) for
 * Microchip PIC18/PIC16, Zilog Z80, STMicroelectronics STM8, and MOS 6502/65C02/65816.
 *
 * After soft-float + i64 + i32 legalization, all LIR values are i8, i16, or ptr (16-bit).
 * All four targets reuse MI_AVR_* 16-bit/8-bit MIR opcodes with target-specific physical
 * registers, constant-multiply heuristics, hardware mul/udiv support, and stack conventions
 * captured in Emb16IselCfg.
 *
 * Preserves width == 1 on i8 operations so target asm/obj emitters generate native
 * single-byte 8-bit instructions without touching high bytes.
 */

#include "analysis/cfg.h"
#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "lower/lower.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *diag_name;
    const char *mul_wide_err_name;
    MPReg       arg_regs[4];
    MPReg       ind_call_preg;
    MPReg       cas_des_preg;
    uint32_t    max_alloca_align;
    bool        split_func_sym_offset;
    bool        has_hw_mul;
    bool        has_hw_mul_wide;
    bool        mul_early_clobber;
    bool        mul_imm8;
    bool        const_mul_neg1;
    bool        const_mul_5;
    bool        const_mul_9_17;
    bool        const_mul_6_10_12;
    bool        const_mul_7_15;
    bool        const_mul_31;
    bool        const_mul_shift_add;
    bool        has_hw_udiv;
    bool        has_hw_sdiv;
    bool        has_hw_bitops;
    bool        has_hw_rot;
    bool        sp_below_tos;
    bool        use_ret_pcopy;
} Emb16IselCfg;

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    const Emb16IselCfg  *cfg;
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
    uint8_t   *is_fusion_root;
} Emb16ISelCtx;

static void emb16_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    (void)ty;
    *out_rc    = MREG_CLASS_GP;
    *out_bytes = 2u;
}

static uint8_t emb16_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) return 1u;
    return 2u;
}

static void emit(Emb16ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(Emb16ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 2u);
}

static void emit_li(Emb16ISelCtx *c, MVReg dst, uint16_t val, uint8_t width, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_LI, width, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(Emb16ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_zext8(Emb16ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_ZEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_sext8(Emb16ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_SEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_sym_addr(Emb16ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    PirSymMeta sm = pir_isel_lookup_sym(c->mod, name);
    if (c->cfg->split_func_sym_offset && sm.is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
            mop_vreg_def(t), mop_sym(name, 0, true, sm.is_tls, false)));
        emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)(int16_t)offset)));
    } else {
        emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
            mop_vreg_def(dst), mop_sym(name, offset, sm.is_func, sm.is_tls, false)));
    }
}

static uint16_t emb16_ext_imm16(const PirOperand *op, uint8_t w, bool is_signed) {
    uint16_t raw = pir_isel_eval_imm_u16(op);
    if (w == 1u) {
        return is_signed ? (uint16_t)(int16_t)(int8_t)(raw & 0xFFu) : (raw & 0xFFu);
    }
    return raw;
}

static MVReg mat_op(Emb16ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg dst = new_gp(c);
            uint8_t w = emb16_val_width(op->type);
            uint16_t v = pir_isel_eval_imm_u16(op);
            if (w == 1u) v &= 0xFFu;
            emit_li(c, dst, v, w, loc);
            return dst;
        }
        case PIR_OPER_IMM_FLOAT: {
            MVReg dst = new_gp(c);
            emit_li(c, dst, 0u, 2u, loc);
            return dst;
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
        case PIR_OPER_UNDEF: {
            MVReg dst = new_gp(c);
            emit_li(c, dst, 0u, emb16_val_width(op->type), loc);
            return dst;
        }
        case PIR_OPER_SYM: {
            MVReg dst = new_gp(c);
            emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            return dst;
        }
    }
    return new_gp(c);
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((Emb16ISelCtx *)ctx, op, loc);
}

static MVReg mat_ext16(Emb16ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w >= 2u) return mat_op(c, op, loc);
    if (op->kind == PIR_OPER_IMM_INT) {
        MVReg dst = new_gp(c);
        emit_li(c, dst, emb16_ext_imm16(op, 1u, is_signed), 2u, loc);
        return dst;
    }
    MVReg raw = mat_op(c, op, loc);
    MVReg dst = new_gp(c);
    if (is_signed) emit_sext8(c, dst, raw, loc);
    else           emit_zext8(c, dst, raw, loc);
    return dst;
}

static bool emb16_try_eval_const16(const Emb16ISelCtx *c, const PirOperand *op, uint16_t *out_val) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out_val = pir_isel_eval_imm_u16(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[diid];
            if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out_val = pir_isel_eval_imm_u16(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static bool emb16_resolve_addr(const Emb16ISelCtx *c, const PirOperand *ptr_op,
                               bool *out_is_slot, uint32_t *out_slot,
                               MVReg *out_base, int64_t *out_disp) {
    *out_is_slot = false;
    *out_slot    = 0u;
    *out_base    = MVREG_NONE;
    *out_disp    = 0;
    if (ptr_op->kind != PIR_OPER_VAL) return false;

    PirValueId cur = ptr_op->u.val;
    PirInstId diid = c->val_def_inst[cur];
    if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_ALLOCA_PTR &&
        c->alloca_slot[cur] != UINT32_MAX) {
        *out_is_slot = true;
        *out_slot    = c->alloca_slot[cur];
        *out_disp    = 0;
        return true;
    }
    PirIselConstPtrChain chain;
    pir_isel_trace_const_ptr_chain(c->fn, NULL, c->val_def_inst, cur,
                                   -32768, 32767, NULL, NULL, NULL, &chain);
    if (chain.steps > 0u) {
        PirInstId biid = c->val_def_inst[chain.base_val];
        if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
            c->alloca_slot[chain.base_val] != UINT32_MAX) {
            *out_is_slot = true;
            *out_slot    = c->alloca_slot[chain.base_val];
            *out_disp    = chain.disp;
            return true;
        }
        if (chain.disp != 0) {
            *out_base = c->val_vreg[chain.base_val];
            *out_disp = chain.disp;
            return true;
        }
    }
    return false;
}

static void emit_trap_if_nz(Emb16ISelCtx *c, MVReg cond, uint8_t width, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_2(MI_AVR_BR_NZ, width, loc, mop_vreg_use(cond), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp_imm(Emb16ISelCtx *c, MVReg reg, uint16_t imm, MCond cc, uint8_t width, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_4(MI_AVR_BR_CMP, width, loc,
        mop_vreg_use(reg), mop_imm((int64_t)imm), mop_cond(cc), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp_rr(Emb16ISelCtx *c, MVReg lhs, MVReg rhs, MCond cc, uint8_t width, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_4(MI_AVR_BR_CMP, width, loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_branch_pcopy(Emb16ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

/* Plan 16-bit MCU C ABI arguments (4 GP regs r0..r3, 2-byte aligned stack overflow). */
static uint64_t emb16_plan_args(const MPReg arg_regs[4], uint32_t nargs, bool is_variadic,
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
            if (gp_used + gw <= 4u) {
                for (uint32_t k = 0u; k < gw && (i + k) < nargs; ++k) {
                    out_regs[i + k] = arg_regs[gp_used++];
                    out_off[i + k]  = 0;
                }
            } else {
                uint32_t rem_regs = (gp_used < 4u) ? (4u - gp_used) : 0u;
                for (uint32_t k = 0u; k < gw && (i + k) < nargs; ++k) {
                    if (k < rem_regs) {
                        out_regs[i + k] = arg_regs[gp_used++];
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
        if (gp_used < 4u) {
            out_regs[i] = arg_regs[gp_used++];
        } else {
            out_off[i] = (int64_t)stk_off;
            stk_off   += 2u;
        }
    }
    return pir_frame_align_up_u64(stk_off, 2u);
}

static void emit_mul_wide(Emb16ISelCtx *c, MVReg rlo, MVReg rhi,
                          MVReg lhs, MVReg rhs, bool is_signed, uint32_t loc) {
    MInst mw = minst_make_4(MI_AVR_MUL_WIDE, 2u, loc,
        mop_vreg_def(rlo), mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
    mw.is_signed = is_signed;
    emit(c, mw);
}

static void emit_call_helper2(Emb16ISelCtx *c, const char *hname, MVReg dst,
                              MVReg a, MVReg b, uint32_t loc) {
    c->mf->has_calls = true;
    MVReg pa = new_gp(c); c->mf->vregs.data[pa].fixed_preg = c->cfg->arg_regs[0];
    MVReg pb = new_gp(c); c->mf->vregs.data[pb].fixed_preg = c->cfg->arg_regs[1];
    MPCopyEntry ents[2];
    memset(ents, 0, sizeof(ents));
    ents[0].dst = pa; ents[0].src = a; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
    ents[1].dst = pb; ents[1].src = b; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 2u, loc);
    pc.aux_id = pid;
    emit(c, pc);

    MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc, mop_sym(hname, 0, true, false, false));
    cl.is_call = true;
    emit(c, cl);

    if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
        c->mf->vregs.data[dst].hint_preg = c->cfg->arg_regs[0];
    }
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_preg_use(c->cfg->arg_regs[0])));
}

/* Strength-reduce x * K according to target-specific multiply cost heuristics. */
static bool try_emit_const_mul(Emb16ISelCtx *c, MVReg dst, MVReg x, uint16_t k, uint8_t w, uint32_t loc) {
    const Emb16IselCfg *cfg = c->cfg;
    if (w == 1u) k &= 0xFFu;
    if (k == 0u) {
        emit_li(c, dst, 0u, w, loc);
        return true;
    }
    if (k == 1u) {
        emit_copy(c, dst, x, loc);
        return true;
    }
    if (cfg->const_mul_neg1 && ((w == 1u && k == 0xFFu) || (w == 2u && k == 0xFFFFu))) {
        MVReg z = new_gp(c);
        emit_li(c, z, 0u, w, loc);
        emit(c, minst_make_3(MI_AVR_SUB, w, loc, mop_vreg_def(dst), mop_vreg_use(z), mop_vreg_use(x)));
        return true;
    }
    if ((k & (uint16_t)(k - 1u)) == 0u) {
        uint16_t sh = 0u, tmp = k;
        while (tmp > 1u) { tmp >>= 1u; sh++; }
        emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)sh)));
        return true;
    }
    if (k == 3u || (cfg->const_mul_5 && k == 5u) ||
        (cfg->const_mul_9_17 && (k == 9u || k == 17u))) {
        int64_t sh = (k == 3u) ? 1 : (k == 5u) ? 2 : (k == 9u) ? 3 : 4;
        MVReg t = new_gp(c);
        emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(t), mop_vreg_use(x), mop_imm(sh)));
        emit(c, minst_make_3(MI_AVR_ADD, w, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(x)));
        return true;
    }
    if (cfg->const_mul_6_10_12 && (k == 6u || k == 10u || k == 12u)) {
        MVReg t1 = new_gp(c), t2 = new_gp(c);
        int64_t sh1 = (k == 6u) ? 1 : (k == 10u) ? 2 : 1;
        int64_t sh2 = (k == 12u) ? 2 : 1;
        emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(t1), mop_vreg_use(x), mop_imm(sh1)));
        emit(c, minst_make_3(MI_AVR_ADD, w, loc, mop_vreg_def(t2), mop_vreg_use(t1), mop_vreg_use(x)));
        emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(dst), mop_vreg_use(t2), mop_imm(sh2)));
        return true;
    }
    if ((cfg->const_mul_7_15 && (k == 7u || k == 15u)) || (cfg->const_mul_31 && k == 31u)) {
        int64_t sh = (k == 7u) ? 3 : (k == 15u) ? 4 : 5;
        MVReg t = new_gp(c);
        emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(t), mop_vreg_use(x), mop_imm(sh)));
        emit(c, minst_make_3(MI_AVR_SUB, w, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(x)));
        return true;
    }
    if (cfg->const_mul_shift_add) {
        uint32_t bits[16], nb = 0u;
        for (uint32_t b = 0u; b < 16u; ++b) {
            if ((k & (1u << b)) != 0u) bits[nb++] = b;
        }
        if (nb == 2u) {
            MVReg t1 = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(t1), mop_vreg_use(x),
                                 mop_imm((int64_t)(bits[1] - bits[0]))));
            if (bits[0] == 0u) {
                emit(c, minst_make_3(MI_AVR_ADD, w, loc, mop_vreg_def(dst), mop_vreg_use(t1), mop_vreg_use(x)));
            } else {
                MVReg t2 = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ADD, w, loc, mop_vreg_def(t2), mop_vreg_use(t1), mop_vreg_use(x)));
                emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(dst), mop_vreg_use(t2),
                                     mop_imm((int64_t)bits[0])));
            }
            return true;
        }
        if (nb == 3u && bits[2] <= 8u) {
            MVReg t1 = new_gp(c), t2 = new_gp(c), t3 = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(t1), mop_vreg_use(x),
                                 mop_imm((int64_t)(bits[2] - bits[1]))));
            emit(c, minst_make_3(MI_AVR_ADD, w, loc, mop_vreg_def(t2), mop_vreg_use(t1), mop_vreg_use(x)));
            emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(t3), mop_vreg_use(t2),
                                 mop_imm((int64_t)(bits[1] - bits[0]))));
            if (bits[0] == 0u) {
                emit(c, minst_make_3(MI_AVR_ADD, w, loc, mop_vreg_def(dst), mop_vreg_use(t3), mop_vreg_use(x)));
            } else {
                MVReg t4 = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ADD, w, loc, mop_vreg_def(t4), mop_vreg_use(t3), mop_vreg_use(x)));
                emit(c, minst_make_3(MI_AVR_SHLI, w, loc, mop_vreg_def(dst), mop_vreg_use(t4),
                                     mop_imm((int64_t)bits[0])));
            }
            return true;
        }
    }
    if (cfg->mul_imm8 && k <= 255u) {
        /* PIC18 single-cycle MULLW k: 16x8->16 in 10 TCY without loading k into a GP pair. */
        emit(c, minst_make_3(MI_AVR_MUL, w, loc,
            mop_vreg_def_ec(dst), mop_vreg_use(x), mop_imm((int64_t)k)));
        return true;
    }
    return false;
}

static void emit_call_inst(Emb16ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    bool is_ind  = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_variadic               = csig.is_variadic;
    PirType ret_ty                 = csig.ret_type;
    const PirParamDecl *cal_params = csig.params;
    uint32_t cal_param_cnt         = csig.param_count;

    uint32_t first_arg = 1u;
    MVReg ind_target = is_ind ? mat_op(c, &inst->operands[0], loc) : MVREG_NONE;

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint64_t *byval_sz  = nargs ? (uint64_t *)calloc(nargs, sizeof(uint64_t)) : NULL;
    uint8_t  *grp_words = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    MPReg    *arg_regs  = nargs ? (MPReg *)calloc(nargs, sizeof(MPReg)) : NULL;
    int64_t  *arg_off   = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
    MVReg    *arg_vregs = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    if (nargs && (!byval_sz || !grp_words || !arg_regs || !arg_off || !arg_vregs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        if (cal_params && i < cal_param_cnt && cal_params[i].abi_byval_size > 0u) {
            byval_sz[i] = cal_params[i].abi_byval_size;
        }
        if (aop->call_byval_size > 0u) {
            byval_sz[i] = aop->call_byval_size;
        }
        if (cal_params && i < cal_param_cnt && cal_params[i].abi_group_words >= 2u) {
            grp_words[i] = cal_params[i].abi_group_words;
        }
        if (aop->call_group_words >= 2u) {
            grp_words[i] = aop->call_group_words;
        }
        arg_vregs[i] = mat_op(c, aop, loc);
    }

    c->mf->has_calls = true;
    uint64_t out_bytes = emb16_plan_args(c->cfg->arg_regs, nargs, is_variadic,
                                         byval_sz, grp_words, arg_regs, arg_off);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_regs[i] != MREG_NONE) continue;
        if (byval_sz[i] > 0u) {
            MInst cp = minst_make_2(MI_COPY_OUTARG_MEM, 2u, loc,
                mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i]));
            cp.aux_id = (uint32_t)byval_sz[i];
            emit(c, cp);
        } else {
            emit(c, minst_make_2(MI_STORE_OUTARG, 2u, loc,
                mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i])));
        }
    }

    MPCopyEntry reg_ents[5];
    uint32_t nreg = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_regs[i] == MREG_NONE) continue;
        MVReg pv = new_gp(c);
        c->mf->vregs.data[pv].fixed_preg = arg_regs[i];
        memset(&reg_ents[nreg], 0, sizeof(MPCopyEntry));
        reg_ents[nreg].dst       = pv;
        reg_ents[nreg].src       = arg_vregs[i];
        reg_ents[nreg].rclass    = MREG_CLASS_GP;
        reg_ents[nreg].byte_size = 2u;
        nreg++;
    }
    MVReg ind_v = MVREG_NONE;
    if (is_ind) {
        ind_v = new_gp(c);
        c->mf->vregs.data[ind_v].fixed_preg = c->cfg->ind_call_preg;
        memset(&reg_ents[nreg], 0, sizeof(MPCopyEntry));
        reg_ents[nreg].dst       = ind_v;
        reg_ents[nreg].src       = ind_target;
        reg_ents[nreg].rclass    = MREG_CLASS_GP;
        reg_ents[nreg].byte_size = 2u;
        nreg++;
    }
    if (nreg > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, reg_ents, nreg);
        MInst pc = minst_make(MI_PCOPY, 2u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }

    uint32_t rc = pir_inst_result_count(inst);
    if (rc == 1u && ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID) {
        rc = 0u;
    }
    if (rc > 4u) rc = 4u;

    MInst call_ins;
    if (is_ind) {
        call_ins = minst_make_1(MI_AVR_ICALL, 2u, loc, mop_vreg_use(ind_v));
    } else {
        call_ins = minst_make_1(MI_AVR_CALL, 2u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
    }
    call_ins.is_call = true;
    for (uint32_t k = 0u; k < rc; ++k) {
        if (call_ins.op_count < MINST_MAX_OPS) {
            call_ins.ops[call_ins.op_count++] = mop_preg_def(c->cfg->arg_regs[k]);
        }
    }
    emit(c, call_ins);

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    for (uint32_t k = 0u; k < rc; ++k) {
        PirValueId rvid = pir_inst_result(inst, k);
        if (rvid == PIR_INVALID_ID) continue;
        MVReg rv = c->val_vreg[rvid];
        MPReg rpreg = c->cfg->arg_regs[k];
        if (c->mf->vregs.data[rv].hint_preg == MREG_NONE) {
            c->mf->vregs.data[rv].hint_preg = rpreg;
        }
        emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(rv), mop_preg_use(rpreg)));
    }

    free(byval_sz);
    free(grp_words);
    free(arg_regs);
    free(arg_off);
    free(arg_vregs);
}

static void isel_div_rem(Emb16ISelCtx *c, const PirInst *inst, uint32_t loc) {
    uint8_t w   = emb16_val_width(inst->ty);
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst   = c->val_vreg[inst->results[0]];

    /* Fast power-of-2 unsigned div/rem strength reduction. */
    uint16_t k = 0u;
    if (!is_s && emb16_try_eval_const16(c, &inst->operands[1], &k)) {
        if (w == 1u) k &= 0xFFu;
        if (k > 0u && (k & (uint16_t)(k - 1u)) == 0u) {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            if (is_rem) {
                emit(c, minst_make_3(MI_AVR_ANDI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)(k - 1u))));
            } else if (k == 1u) {
                emit_copy(c, dst, a, loc);
            } else {
                uint16_t sh = 0u;
                while (k > 1u) { k >>= 1u; sh++; }
                emit(c, minst_make_3(MI_AVR_SHRI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)sh)));
            }
            return;
        }
    }

    /* Hardware unsigned div/rem (STM8 DIVW X,Y / DIV X,A). */
    if (!is_s && c->cfg->has_hw_udiv) {
        MVReg a = mat_op(c, &inst->operands[0], loc);
        MVReg b = mat_op(c, &inst->operands[1], loc);
        if (!(inst->flags & PIR_FLAG_UNSAFE)) {
            emit_trap_if_cmp_imm(c, b, 0u, MCOND_EQ, w, loc);
        }
        MInst dv = minst_make_3(MI_AVR_UDIV, w, loc,
            mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b));
        dv.aux_id = is_rem ? 1u : 0u;
        emit(c, dv);
        return;
    }

    /* Hardware signed div/rem (PIC24 REPEAT #17; DIV.S). */
    if (is_s && c->cfg->has_hw_sdiv) {
        MVReg a = mat_ext16(c, &inst->operands[0], w, true, loc);
        MVReg b = mat_ext16(c, &inst->operands[1], w, true, loc);
        if (!(inst->flags & PIR_FLAG_UNSAFE)) {
            emit_trap_if_cmp_imm(c, b, 0u, MCOND_EQ, 2u, loc);
        }
        MVReg is_min_m1 = MVREG_NONE;
        MVReg div_b = b;
        if (!(inst->flags & PIR_FLAG_UNSAFE)) {
            uint16_t min_u = (w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u;
            MVReg eq_min = new_gp(c), eq_m1 = new_gp(c);
            emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
                mop_vreg_def(eq_min), mop_vreg_use(a), mop_imm((int64_t)min_u), mop_cond(MCOND_EQ)));
            emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
                mop_vreg_def(eq_m1), mop_vreg_use(b), mop_imm((int64_t)0xFFFFu), mop_cond(MCOND_EQ)));
            is_min_m1 = new_gp(c);
            emit(c, minst_make_3(MI_AVR_AND, 1u, loc,
                mop_vreg_def(is_min_m1), mop_vreg_use(eq_min), mop_vreg_use(eq_m1)));
            if (inst->flags & PIR_FLAG_WRAP) {
                MVReg one_r = new_gp(c);
                emit_li(c, one_r, 1u, 2u, loc);
                div_b = new_gp(c);
                emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
                    mop_vreg_def(div_b), mop_vreg_use(is_min_m1), mop_vreg_use(one_r), mop_vreg_use(b)));
            } else {
                emit_trap_if_nz(c, is_min_m1, 1u, loc);
            }
        }
        MVReg res = (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
        MInst dv = minst_make_3(MI_AVR_UDIV, 2u, loc,
            mop_vreg_def(res), mop_vreg_use(a), mop_vreg_use(div_b));
        dv.aux_id    = is_rem ? 1u : 0u;
        dv.is_signed = true;
        emit(c, dv);
        if (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) {
            MVReg wrap_v = new_gp(c);
            emit_li(c, wrap_v, is_rem ? 0u : ((w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u), 2u, loc);
            emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(is_min_m1), mop_vreg_use(wrap_v), mop_vreg_use(res)));
        }
        return;
    }

    MVReg a = mat_ext16(c, &inst->operands[0], w, is_s, loc);
    MVReg b = mat_ext16(c, &inst->operands[1], w, is_s, loc);

    if (!(inst->flags & PIR_FLAG_UNSAFE)) {
        emit_trap_if_cmp_imm(c, b, 0u, MCOND_EQ, 2u, loc);
    }

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (is_s && !(inst->flags & PIR_FLAG_UNSAFE)) {
        uint16_t min_u = (w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u;
        MVReg eq_min = new_gp(c), eq_m1 = new_gp(c);
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(eq_min), mop_vreg_use(a), mop_imm((int64_t)min_u), mop_cond(MCOND_EQ)));
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(eq_m1), mop_vreg_use(b), mop_imm((int64_t)0xFFFFu), mop_cond(MCOND_EQ)));
        is_min_m1 = new_gp(c);
        emit(c, minst_make_3(MI_AVR_AND, 1u, loc,
            mop_vreg_def(is_min_m1), mop_vreg_use(eq_min), mop_vreg_use(eq_m1)));
        if (inst->flags & PIR_FLAG_WRAP) {
            MVReg one_r = new_gp(c);
            emit_li(c, one_r, 1u, 2u, loc);
            call_b = new_gp(c);
            emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
                mop_vreg_def(call_b), mop_vreg_use(is_min_m1), mop_vreg_use(one_r), mop_vreg_use(b)));
        } else {
            emit_trap_if_nz(c, is_min_m1, 1u, loc);
        }
    }

    const char *hname = is_s ? (is_rem ? "__modhi3" : "__divhi3")
                             : (is_rem ? "__umodhi3" : "__udivhi3");
    MVReg res = (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
    emit_call_helper2(c, hname, res, a, call_b, loc);

    if (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) {
        MVReg wrap_v = new_gp(c);
        emit_li(c, wrap_v, is_rem ? 0u : ((w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u), 2u, loc);
        emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(is_min_m1), mop_vreg_use(wrap_v), mop_vreg_use(res)));
    }
}

static bool is_icmp_op(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static void emb16_isel_inst(Emb16ISelCtx *c, PirInstId iid) {
    if (c->inst_fused[iid]) return;
    const PirInst *inst = &c->fn->insts.data[iid];
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = emb16_val_width(inst->ty);
            uint16_t v = (inst->operands[0].kind == PIR_OPER_IMM_INT)
                         ? pir_isel_eval_imm_u16(&inst->operands[0]) : 0u;
            if (w == 1u) v &= 0xFFu;
            emit_li(c, dst, v, w, loc);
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
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t slot = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 2u, loc,
                mop_vreg_def(dst), mop_slot(slot), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 2u) ? inst->align : 2u;
            if (al > 32768u) al = 32768u;
            MVReg rounded = new_gp(c), mask_v = new_gp(c);
            emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                mop_vreg_def(rounded), mop_vreg_use(sz), mop_imm((int64_t)(al - 1u))));
            emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                mop_vreg_def(mask_v), mop_vreg_use(rounded), mop_imm((int64_t)(uint16_t)(~(al - 1u)))));
            if (c->cfg->sp_below_tos) {
                /* STM8 SP points 1 byte BELOW top-of-stack: valid buffer starts at [new_sp + 1]. */
                MVReg cur_sp = new_gp(c), tos = new_gp(c), raw_ptr = new_gp(c);
                MVReg al_ptr = new_gp(c), new_sp = new_gp(c);
                emit(c, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_vreg_def(cur_sp)));
                emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                    mop_vreg_def(tos), mop_vreg_use(cur_sp), mop_imm(1)));
                emit(c, minst_make_3(MI_AVR_SUB, 2u, loc,
                    mop_vreg_def(raw_ptr), mop_vreg_use(tos), mop_vreg_use(mask_v)));
                emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                    mop_vreg_def(al_ptr), mop_vreg_use(raw_ptr), mop_imm((int64_t)(uint16_t)(~(al - 1u)))));
                emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                    mop_vreg_def(new_sp), mop_vreg_use(al_ptr), mop_imm(-1)));
                emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(new_sp)));
                emit_copy(c, dst, al_ptr, loc);
            } else {
                MVReg cur_sp = new_gp(c), new_sp = new_gp(c);
                emit(c, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_vreg_def(cur_sp)));
                emit(c, minst_make_3(MI_AVR_SUB, 2u, loc,
                    mop_vreg_def(new_sp), mop_vreg_use(cur_sp), mop_vreg_use(mask_v)));
                if (al > 2u) {
                    MVReg aligned_sp = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                        mop_vreg_def(aligned_sp), mop_vreg_use(new_sp),
                        mop_imm((int64_t)(uint16_t)(~(al - 1u)))));
                    new_sp = aligned_sp;
                }
                emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(new_sp)));
                emit_copy(c, dst, new_sp, loc);
            }
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_vreg_def(dst)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg sp = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(sp)));
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_slot = false;
            uint32_t slot = 0u;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (emb16_resolve_addr(c, &inst->operands[0], &is_slot, &slot, &base, &disp) &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = disp + (int64_t)(int16_t)pir_isel_eval_imm_u16(&inst->operands[1]);
                if (is_slot && off >= -32768 && off <= 32767) {
                    emit(c, minst_make_3(MI_FRAME_ADDR, 2u, loc,
                        mop_vreg_def(dst), mop_slot(slot), mop_imm(off)));
                    return;
                }
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int16_t off = (int16_t)pir_isel_eval_imm_u16(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, lhs, loc);
                } else {
                    emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)off)));
                }
            } else {
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_AVR_ADD, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = emb16_val_width(inst->ty);
            bool is_slot = false;
            uint32_t slot = 0u;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            bool is_vol = (inst->flags & PIR_FLAG_VOLATILE) != 0u;
            if (emb16_resolve_addr(c, &inst->operands[0], &is_slot, &slot, &base, &disp)) {
                if (is_slot) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                        mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                    ld.aux_width   = w;
                    ld.is_volatile = is_vol;
                    emit(c, ld);
                    return;
                }
                MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(disp));
                ld.aux_width   = w;
                ld.is_volatile = is_vol;
                emit(c, ld);
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.aux_width   = w;
            ld.is_volatile = is_vol;
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            uint8_t w = emb16_val_width(inst->ty);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            bool is_slot = false;
            uint32_t slot = 0u;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            bool is_vol = (inst->flags & PIR_FLAG_VOLATILE) != 0u;
            if (emb16_resolve_addr(c, &inst->operands[1], &is_slot, &slot, &base, &disp)) {
                if (is_slot) {
                    MInst st = minst_make_3(MI_STORE_SLOT, w, loc,
                        mop_vreg_use(val), mop_slot(slot), mop_imm(disp));
                    st.aux_width   = w;
                    st.is_volatile = is_vol;
                    emit(c, st);
                    return;
                }
                MInst st = minst_make_3(MI_AVR_ST, w, loc,
                    mop_vreg_use(val), mop_vreg_use(base), mop_imm(disp));
                st.aux_width   = w;
                st.is_volatile = is_vol;
                emit(c, st);
                return;
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(MI_AVR_ST, w, loc,
                mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
            st.aux_width   = w;
            st.is_volatile = is_vol;
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = emb16_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = emb16_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = emb16_val_width(inst->ty);
            MInst rmw = minst_make_3(MI_AVR_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            rmw.aux_id = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w   = emb16_val_width(inst->ty);
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp   = mat_ext16(c, &inst->operands[1], w, false, loc);
            MVReg des   = mat_op(c, &inst->operands[2], loc);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = c->cfg->arg_regs[0];
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = c->cfg->arg_regs[1];
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = c->cfg->arg_regs[2];
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = c->cfg->arg_regs[3];
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = c->cfg->cas_des_preg;
            MPCopyEntry ents[3];
            memset(ents, 0, sizeof(ents));
            ents[0].dst = p_ptr; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
            ents[1].dst = p_exp; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
            ents[2].dst = p_des; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 2u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 2u, loc); pc.aux_id = pid; emit(c, pc);

            MInst cas = minst_make(MI_AVR_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0]   = mop_vreg_def_ec(p_old);
            cas.ops[1]   = mop_vreg_def_ec(p_ok);
            cas.ops[2]   = mop_vreg_use(p_ptr);
            cas.ops[3]   = mop_vreg_use(p_exp);
            cas.ops[4]   = mop_vreg_use(p_des);
            emit(c, cas);
            emit_copy(c, d_old, p_old, loc);
            emit_copy(c, d_ok,  p_ok,  loc);
            return;
        }

        case PIR_OP_FENCE:
            return;

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = emb16_val_width(inst->ty);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP_S) != 0u);
            bool trap_u = ((inst->flags & PIR_FLAG_TRAP_U) != 0u);
            bool is_sub = (inst->op == PIR_OP_SUB);

            if (!trap_s && !trap_u) {
                if (!is_sub && (inst->operands[1].kind == PIR_OPER_IMM_INT ||
                                inst->operands[0].kind == PIR_OPER_IMM_INT)) {
                    bool rhs_imm = (inst->operands[1].kind == PIR_OPER_IMM_INT);
                    MVReg reg_v  = mat_op(c, rhs_imm ? &inst->operands[0] : &inst->operands[1], loc);
                    int16_t imm  = (int16_t)pir_isel_eval_imm_u16(rhs_imm ? &inst->operands[1] : &inst->operands[0]);
                    if (w == 1u) imm = (int16_t)(uint8_t)imm;
                    if (imm == 0) emit_copy(c, dst, reg_v, loc);
                    else emit(c, minst_make_3(MI_AVR_ADDI, w, loc,
                                              mop_vreg_def(dst), mop_vreg_use(reg_v), mop_imm((int64_t)imm)));
                    return;
                }
                if (is_sub && inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    MVReg reg_v = mat_op(c, &inst->operands[0], loc);
                    uint16_t k  = pir_isel_eval_imm_u16(&inst->operands[1]);
                    int16_t neg = (int16_t)(uint16_t)(0u - k);
                    if (w == 1u) neg = (int16_t)(uint8_t)neg;
                    if (neg == 0) emit_copy(c, dst, reg_v, loc);
                    else emit(c, minst_make_3(MI_AVR_ADDI, w, loc,
                                              mop_vreg_def(dst), mop_vreg_use(reg_v), mop_imm((int64_t)neg)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(is_sub ? MI_AVR_SUB : MI_AVR_ADD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                return;
            }

            /* Trapping add/sub: materialize full width and check overflow. */
            MVReg lhs = mat_ext16(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext16(c, &inst->operands[1], w, trap_s, loc);
            MVReg res = new_gp(c);
            emit(c, minst_make_3(is_sub ? MI_AVR_SUB : MI_AVR_ADD, w, loc,
                mop_vreg_def(res), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            if (trap_u) {
                if (is_sub) emit_trap_if_cmp_rr(c, lhs, rhs, MCOND_CC, w, loc);
                else        emit_trap_if_cmp_rr(c, res, lhs, MCOND_CC, w, loc);
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
                if (is_sub) {
                    emit(c, minst_make_3(MI_AVR_XOR, w, loc, mop_vreg_def(x1), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                    emit(c, minst_make_3(MI_AVR_XOR, w, loc, mop_vreg_def(x2), mop_vreg_use(lhs), mop_vreg_use(res)));
                } else {
                    emit(c, minst_make_3(MI_AVR_XOR, w, loc, mop_vreg_def(x1), mop_vreg_use(res), mop_vreg_use(lhs)));
                    emit(c, minst_make_3(MI_AVR_XOR, w, loc, mop_vreg_def(x2), mop_vreg_use(res), mop_vreg_use(rhs)));
                }
                emit(c, minst_make_3(MI_AVR_AND, w, loc, mop_vreg_def(x3), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_trap_if_cmp_imm(c, x3, 0u, MCOND_LT, w, loc);
            }
            emit_copy(c, dst, res, loc);
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = emb16_val_width(inst->ty);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP_S) != 0u);
            bool trap_u = ((inst->flags & PIR_FLAG_TRAP_U) != 0u);

            if (!trap_s && !trap_u) {
                uint16_t k = 0u;
                if (emb16_try_eval_const16(c, &inst->operands[1], &k)) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    if (try_emit_const_mul(c, dst, lhs, k, w, loc)) return;
                } else if (emb16_try_eval_const16(c, &inst->operands[0], &k)) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    if (try_emit_const_mul(c, dst, rhs, k, w, loc)) return;
                }
                if (c->cfg->has_hw_mul) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    MOperand d_op = c->cfg->mul_early_clobber ? mop_vreg_def_ec(dst) : mop_vreg_def(dst);
                    emit(c, minst_make_3(MI_AVR_MUL, w, loc, d_op, mop_vreg_use(lhs), mop_vreg_use(rhs)));
                } else {
                    MVReg a16 = (w == 1u) ? mat_ext16(c, &inst->operands[0], 1u, false, loc)
                                          : mat_op(c, &inst->operands[0], loc);
                    MVReg b16 = (w == 1u) ? mat_ext16(c, &inst->operands[1], 1u, false, loc)
                                          : mat_op(c, &inst->operands[1], loc);
                    emit_call_helper2(c, "__mulhi3", dst, a16, b16, loc);
                }
                return;
            }

            /* Trapping multiply */
            if (w == 1u) {
                MVReg a16 = mat_ext16(c, &inst->operands[0], 1u, trap_s, loc);
                MVReg b16 = mat_ext16(c, &inst->operands[1], 1u, trap_s, loc);
                MVReg prod = new_gp(c);
                if (c->cfg->has_hw_mul) {
                    MOperand p_op = c->cfg->mul_early_clobber ? mop_vreg_def_ec(prod) : mop_vreg_def(prod);
                    emit(c, minst_make_3(MI_AVR_MUL, 2u, loc, p_op, mop_vreg_use(a16), mop_vreg_use(b16)));
                } else {
                    emit_call_helper2(c, "__mulhi3", prod, a16, b16, loc);
                }
                MVReg chk = new_gp(c);
                if (trap_s) emit_sext8(c, chk, prod, loc);
                else        emit_zext8(c, chk, prod, loc);
                emit_trap_if_cmp_rr(c, prod, chk, MCOND_NE, 2u, loc);
                emit_copy(c, dst, prod, loc);
                return;
            }

            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            if (c->cfg->has_hw_mul_wide) {
                MVReg hi = new_gp(c);
                emit_mul_wide(c, dst, hi, lhs, rhs, trap_s, loc);
                if (trap_s) {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_SARI, 2u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(15)));
                    emit_trap_if_cmp_rr(c, hi, sgn, MCOND_NE, 2u, loc);
                } else {
                    emit_trap_if_cmp_imm(c, hi, 0u, MCOND_NE, 2u, loc);
                }
            } else {
                MVReg prod = new_gp(c);
                emit_call_helper2(c, "__mulhi3", prod, lhs, rhs, loc);
                uint32_t chk_mb = mfunc_new_block(c->mf, NULL);
                uint32_t ok_mb  = mfunc_new_block(c->mf, NULL);
                emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                    mop_vreg_use(lhs), mop_imm(0), mop_cond(MCOND_EQ), mop_block(ok_mb)));
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(chk_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, ok_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, chk_mb);
                c->cur_mblk = chk_mb;
                if (trap_s) {
                    MVReg eq_m1 = new_gp(c), eq_min = new_gp(c), both = new_gp(c);
                    emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
                        mop_vreg_def(eq_m1), mop_vreg_use(lhs), mop_imm(0xFFFF), mop_cond(MCOND_EQ)));
                    emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
                        mop_vreg_def(eq_min), mop_vreg_use(rhs), mop_imm(0x8000), mop_cond(MCOND_EQ)));
                    emit(c, minst_make_3(MI_AVR_AND, 1u, loc,
                        mop_vreg_def(both), mop_vreg_use(eq_m1), mop_vreg_use(eq_min)));
                    emit_trap_if_nz(c, both, 1u, loc);
                }
                MVReg q = new_gp(c);
                emit_call_helper2(c, trap_s ? "__divhi3" : "__udivhi3", q, prod, lhs, loc);
                emit_trap_if_cmp_rr(c, q, rhs, MCOND_NE, 2u, loc);
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(ok_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, ok_mb);
                c->cur_mblk = ok_mb;
                emit_copy(c, dst, prod, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            if (!c->cfg->has_hw_mul_wide) {
                pir_diag_error(c->diag, inst->src_line, 0u,
                               "%s: unlowered PIR opcode %u in @%s",
                               c->cfg->mul_wide_err_name ? c->cfg->mul_wide_err_name : c->cfg->diag_name,
                               (unsigned)inst->op, c->fn->name);
                c->ok = false;
                return;
            }
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit_mul_wide(c, rlo, rhi, lhs, rhs, (inst->op == PIR_OP_MUL_WIDE_S), loc);
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_div_rem(c, inst, loc);
            return;

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = emb16_val_width(inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT ||
                inst->operands[0].kind == PIR_OPER_IMM_INT) {
                bool rhs_imm = (inst->operands[1].kind == PIR_OPER_IMM_INT);
                MVReg reg_v  = mat_op(c, rhs_imm ? &inst->operands[0] : &inst->operands[1], loc);
                uint16_t imm = pir_isel_eval_imm_u16(rhs_imm ? &inst->operands[1] : &inst->operands[0]);
                if (w == 1u) imm &= 0xFFu;
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_ANDI
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_ORI : MI_AVR_XORI;
                emit(c, minst_make_3(op, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(reg_v), mop_imm((int64_t)imm)));
                return;
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_AND
                       : (inst->op == PIR_OP_OR)  ? MI_AVR_OR : MI_AVR_XOR;
            emit(c, minst_make_3(op, w, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = emb16_val_width(inst->ty);
            uint16_t bw = (uint16_t)w * 8u;
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP) != 0u);
            MVReg lhs   = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t raw = emb16_ext_imm16(&inst->operands[1], w, false);
                if (trap_s && raw >= bw) {
                    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
                    return;
                }
                uint16_t sh = (uint16_t)(raw & (bw - 1u));
                if (sh == 0u) {
                    emit_copy(c, dst, lhs, loc);
                } else {
                    MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHLI
                               : (inst->op == PIR_OP_SHR) ? MI_AVR_SHRI : MI_AVR_SARI;
                    emit(c, minst_make_3(op, w, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
                }
                return;
            }
            MVReg rhs = mat_ext16(c, &inst->operands[1], w, false, loc);
            if (trap_s) {
                emit_trap_if_cmp_imm(c, rhs, bw, MCOND_CS, 2u, loc);
            }
            MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHL
                       : (inst->op == PIR_OP_SHR) ? MI_AVR_SHR : MI_AVR_SAR;
            emit(c, minst_make_3(op, w, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t sw = emb16_val_width(inst->operands[0].type);
            uint8_t dw = emb16_val_width(inst->ty);
            MVReg src  = mat_op(c, &inst->operands[0], loc);
            if (sw == 1u && dw == 2u) emit_zext8(c, dst, src, loc);
            else                      emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_SEXT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t sw = emb16_val_width(inst->operands[0].type);
            uint8_t dw = emb16_val_width(inst->ty);
            MVReg src  = mat_op(c, &inst->operands[0], loc);
            if (sw == 1u && dw == 2u) emit_sext8(c, dst, src, loc);
            else                      emit_copy(c, dst, src, loc);
            return;
        }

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

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = emb16_val_width(inst->operands[0].type);
            MCond cc  = pir_isel_icmp_to_mcond(inst->op);
            /* Fast MSB bit-test: (x & 0x8000) != 0 -> x <s 0; (x & 0x80) != 0 (i8) -> x <s 0. */
            if ((cc == MCOND_EQ || cc == MCOND_NE) &&
                inst->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u16(&inst->operands[1]) == 0u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId aiid = c->val_def_inst[inst->operands[0].u.val];
                if (aiid != PIR_INVALID_ID && c->fn->insts.data[aiid].op == PIR_OP_AND) {
                    const PirInst *ai = &c->fn->insts.data[aiid];
                    uint16_t msb_mask = (w == 1u) ? 0x80u : 0x8000u;
                    uint16_t mk = 0u;
                    if (emb16_try_eval_const16(c, &ai->operands[1], &mk) &&
                        (w == 1u ? (mk & 0xFFu) : mk) == msb_mask) {
                        MVReg x = mat_op(c, &ai->operands[0], loc);
                        emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(x), mop_imm(0),
                            mop_cond(cc == MCOND_NE ? MCOND_LT : MCOND_GE)));
                        return;
                    }
                }
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                uint16_t imm = pir_isel_eval_imm_u16(&inst->operands[1]);
                if (w == 1u) imm &= 0xFFu;
                emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc)));
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                MVReg lhs = mat_op(c, &inst->operands[1], loc);
                uint16_t imm = pir_isel_eval_imm_u16(&inst->operands[0]);
                if (w == 1u) imm &= 0xFFu;
                emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm),
                    mop_cond(pir_cond_swap(cc))));
            } else {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            uint8_t w  = emb16_val_width(inst->ty);
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit(c, minst_make_4(MI_AVR_SELECT, w, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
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
        case PIR_OP_CALL_INDIRECT:
            emit_call_inst(c, inst);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t tb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(tb)));
            mfunc_add_edge(c->mf, c->cur_mblk, tb);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = c->blk_map[inst->targets[0].target];
            uint32_t f_mb = c->blk_map[inst->targets[1].target];
            bool t_args   = (inst->targets[0].arg_count > 0u);
            bool f_args   = (inst->targets[1].arg_count > 0u);
            uint32_t t_tr = t_args ? mfunc_new_block(c->mf, NULL) : t_mb;
            uint32_t f_tr = f_args ? mfunc_new_block(c->mf, NULL) : f_mb;

            if (c->is_fusion_root[iid]) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint8_t cw = emb16_val_width(cmp->operands[0].type);
                MCond cc   = pir_isel_icmp_to_mcond(cmp->op);
                bool did_msb = false;
                if ((cc == MCOND_EQ || cc == MCOND_NE) &&
                    cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u16(&cmp->operands[1]) == 0u &&
                    cmp->operands[0].kind == PIR_OPER_VAL) {
                    PirInstId aiid = c->val_def_inst[cmp->operands[0].u.val];
                    if (aiid != PIR_INVALID_ID && c->fn->insts.data[aiid].op == PIR_OP_AND) {
                        const PirInst *ai = &c->fn->insts.data[aiid];
                        uint16_t msb_mask = (cw == 1u) ? 0x80u : 0x8000u;
                        uint16_t mk = 0u;
                        if (emb16_try_eval_const16(c, &ai->operands[1], &mk) &&
                            (cw == 1u ? (mk & 0xFFu) : mk) == msb_mask) {
                            MVReg x = mat_op(c, &ai->operands[0], loc);
                            emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                                mop_vreg_use(x), mop_imm(0),
                                mop_cond(cc == MCOND_NE ? MCOND_LT : MCOND_GE), mop_block(t_tr)));
                            did_msb = true;
                        }
                    }
                }
                if (did_msb) {
                    /* emitted sign-bit branch */
                } else if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                    MVReg lhs = mat_op(c, &cmp->operands[0], loc);
                    uint16_t imm = pir_isel_eval_imm_u16(&cmp->operands[1]);
                    if (cw == 1u) imm &= 0xFFu;
                    emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                        mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc), mop_block(t_tr)));
                } else if (cmp->operands[0].kind == PIR_OPER_IMM_INT) {
                    MVReg lhs = mat_op(c, &cmp->operands[1], loc);
                    uint16_t imm = pir_isel_eval_imm_u16(&cmp->operands[0]);
                    if (cw == 1u) imm &= 0xFFu;
                    emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                        mop_vreg_use(lhs), mop_imm((int64_t)imm),
                        mop_cond(pir_cond_swap(cc)), mop_block(t_tr)));
                } else {
                    MVReg lhs = mat_op(c, &cmp->operands[0], loc);
                    MVReg rhs = mat_op(c, &cmp->operands[1], loc);
                    emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_tr)));
                }
            } else {
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_2(MI_AVR_BR_NZ, 1u, loc, mop_vreg_use(cond), mop_block(t_tr)));
            }
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(f_tr)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_tr);
            mfunc_add_edge(c->mf, c->cur_mblk, f_tr);

            if (t_args) {
                c->cur_mblk = t_tr;
                emit_branch_pcopy(c, &inst->targets[0], loc);
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(t_mb)));
                mfunc_add_edge(c->mf, t_tr, t_mb);
            }
            if (f_args) {
                c->cur_mblk = f_tr;
                emit_branch_pcopy(c, &inst->targets[1], loc);
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(f_mb)));
                mfunc_add_edge(c->mf, f_tr, f_mb);
            }
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = emb16_val_width(inst->ty);
            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            MVReg val = mat_ext16(c, &inst->operands[0], w, plan.use_jtable && plan.use_signed, loc);
            uint32_t def_mb = pir_isel_resolve_edge_target(
                c->mf, c->fn, c->blk_map, &c->cur_mblk, c->val_vreg, &inst->targets[0],
                MI_AVR_JMP, loc, mat_op_cb, c);
            uint32_t ncases = inst->switch_case_count;
            uint32_t *case_mbs = ncases ? (uint32_t *)calloc(ncases, sizeof(uint32_t)) : NULL;
            if (ncases && !case_mbs) abort();
            for (uint32_t k = 0u; k < ncases; ++k) {
                case_mbs[k] = pir_isel_resolve_edge_target(
                    c->mf, c->fn, c->blk_map, &c->cur_mblk, c->val_vreg,
                    &inst->switch_cases[k].target, MI_AVR_JMP, loc, mat_op_cb, c);
            }

            if (plan.use_jtable) {
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, case_mbs);
                MVReg idx_v = val;
                if (plan.min_val != 0) {
                    int16_t neg_min = (int16_t)(uint16_t)(0u - (uint16_t)plan.min_val);
                    idx_v = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                        mop_vreg_def(idx_v), mop_vreg_use(val), mop_imm((int64_t)neg_min)));
                }
                emit(c, minst_make_2(MI_AVR_SWITCH_TBL, 2u, loc,
                    mop_vreg_use(idx_v), mop_jtable(jtid)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                for (uint32_t k = 0u; k < ncases; ++k) {
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mbs[k]);
                }
                free(case_mbs);
                return;
            }

            uint32_t orig_mb = c->cur_mblk;
            for (uint32_t k = 0u; k < ncases; ++k) {
                uint16_t cv = (uint16_t)pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                    mop_vreg_use(val), mop_imm((int64_t)cv), mop_cond(MCOND_EQ), mop_block(case_mbs[k])));
                mfunc_add_edge(c->mf, orig_mb, case_mbs[k]);
            }
            free(case_mbs);
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(def_mb)));
            mfunc_add_edge(c->mf, orig_mb, def_mb);
            return;
        }

        case PIR_OP_RET: {
            uint32_t rc = inst->operand_count;
            if (rc > 4u) rc = 4u;
            MInst ret_ins = minst_make(MI_AVR_RET, 2u, loc);
            if (rc >= 1u) {
                MVReg rvs[4];
                for (uint32_t k = 0u; k < rc; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL) {
                        MVReg rvid = c->val_vreg[inst->operands[k].u.val];
                        if (c->mf->vregs.data[rvid].hint_preg == MREG_NONE) {
                            c->mf->vregs.data[rvid].hint_preg = c->cfg->arg_regs[k];
                        }
                    }
                    rvs[k] = mat_op(c, &inst->operands[k], loc);
                    if (c->mf->vregs.data[rvs[k]].hint_preg == MREG_NONE) {
                        c->mf->vregs.data[rvs[k]].hint_preg = c->cfg->arg_regs[k];
                    }
                }
                if (c->cfg->use_ret_pcopy && rc > 1u) {
                    MPCopyEntry rents[4];
                    memset(rents, 0, sizeof(rents));
                    for (uint32_t k = 0u; k < rc; ++k) {
                        MPReg rpreg = c->cfg->arg_regs[k];
                        MVReg pv = new_gp(c);
                        c->mf->vregs.data[pv].fixed_preg = rpreg;
                        rents[k].dst       = pv;
                        rents[k].src       = rvs[k];
                        rents[k].rclass    = MREG_CLASS_GP;
                        rents[k].byte_size = 2u;
                        ret_ins.ops[ret_ins.op_count++] = mop_vreg_use(pv);
                    }
                    uint32_t pid = mfunc_add_pcopy(c->mf, rents, rc);
                    MInst pc = minst_make(MI_PCOPY, 2u, loc);
                    pc.aux_id = pid;
                    emit(c, pc);
                } else {
                    for (uint32_t k = 0u; k < rc; ++k) {
                        MPReg rpreg = c->cfg->arg_regs[k];
                        emit(c, minst_make_2(MI_COPY, 2u, loc, mop_preg_def(rpreg), mop_vreg_use(rvs[k])));
                        ret_ins.ops[ret_ins.op_count++] = mop_preg_use(rpreg);
                    }
                }
            }
            emit(c, ret_ins);
            return;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
            return;

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_CLZ:
        case PIR_OP_CTZ:
        case PIR_OP_POPCNT:
        case PIR_OP_BSWAP:
            if (c->cfg->has_hw_bitops) {
                MVReg dst = c->val_vreg[inst->results[0]];
                uint8_t w = emb16_val_width(inst->ty);
                MVReg src = mat_op(c, &inst->operands[0], loc);
                MInst bi = minst_make_2(MI_AVR_BITOP, w, loc, mop_vreg_def(dst), mop_vreg_use(src));
                bi.aux_id = (inst->op == PIR_OP_CLZ)    ? 0u
                          : (inst->op == PIR_OP_CTZ)    ? 1u
                          : (inst->op == PIR_OP_BSWAP)  ? 2u : 3u;
                emit(c, bi);
                return;
            }
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "%s: unlowered PIR opcode %u in @%s",
                           c->cfg->diag_name, (unsigned)inst->op, c->fn->name);
            c->ok = false;
            return;

        case PIR_OP_ROTL:
        case PIR_OP_ROTR:
            if (c->cfg->has_hw_rot) {
                MVReg dst = c->val_vreg[inst->results[0]];
                uint8_t w = emb16_val_width(inst->ty);
                MVReg src = mat_op(c, &inst->operands[0], loc);
                bool is_r = (inst->op == PIR_OP_ROTR);
                uint16_t rk = 0u;
                if (emb16_try_eval_const16(c, &inst->operands[1], &rk)) {
                    uint16_t mask = (w == 1u) ? 7u : 15u;
                    rk &= mask;
                    if (rk == 0u) {
                        emit_copy(c, dst, src, loc);
                    } else {
                        MInst bi = minst_make_3(MI_AVR_BITOP, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(src), mop_imm((int64_t)rk));
                        bi.aux_id = is_r ? 7u : 6u;
                        emit(c, bi);
                    }
                } else {
                    MVReg amt = mat_op(c, &inst->operands[1], loc);
                    MInst bi = minst_make_3(MI_AVR_BITOP, w, loc,
                        mop_vreg_def(dst), mop_vreg_use(src), mop_vreg_use(amt));
                    bi.aux_id = is_r ? 5u : 4u;
                    emit(c, bi);
                }
                return;
            }
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "%s: unlowered PIR opcode %u in @%s",
                           c->cfg->diag_name, (unsigned)inst->op, c->fn->name);
            c->ok = false;
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U: case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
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
                           "%s: unlowered PIR opcode %u in @%s",
                           c->cfg->diag_name, (unsigned)inst->op, c->fn->name);
            c->ok = false;
            return;
    }
}

static bool emb16_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                            const PirTargetSpec *target, const Emb16IselCfg *cfg,
                            MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, emb16_vreg_spec, false, PIR_ISEL_ALLOCA_NONE, 2u, &maps);

    Emb16ISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod      = mod;
    c.fn       = fn;
    c.target   = target;
    c.cfg      = cfg;
    c.mf       = out_mf;
    c.diag     = diag;
    c.ok       = true;
    c.val_vreg = maps.val_vreg;
    c.blk_map  = maps.blk_map;

    uint32_t nvals = fn->values.len;
    uint32_t nblks = fn->blocks.len;
    uint32_t ninst = fn->insts.len;

    c.alloca_slot    = nvals ? (uint32_t *)malloc(nvals * sizeof(uint32_t)) : NULL;
    c.val_def_inst   = nvals ? (PirInstId *)malloc(nvals * sizeof(PirInstId)) : NULL;
    c.val_def_blk    = nvals ? (uint32_t *)malloc(nvals * sizeof(uint32_t)) : NULL;
    c.val_uses       = nvals ? (uint32_t *)calloc(nvals, sizeof(uint32_t)) : NULL;
    c.inst_fused     = ninst ? (uint8_t *)calloc(ninst, sizeof(uint8_t)) : NULL;
    c.is_fusion_root = ninst ? (uint8_t *)calloc(ninst, sizeof(uint8_t)) : NULL;
    if ((nvals && (!c.alloca_slot || !c.val_def_inst || !c.val_def_blk || !c.val_uses)) ||
        (ninst && (!c.inst_fused || !c.is_fusion_root))) {
        abort();
    }

    for (uint32_t v = 0u; v < nvals; ++v) {
        c.alloca_slot[v]  = UINT32_MAX;
        c.val_def_inst[v] = PIR_INVALID_ID;
        c.val_def_blk[v]  = UINT32_MAX;
    }

    /* Pass 1: record def inst/block, use counts, and static alloca stack slots. */
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_DBG_DECLARE || inst->op == PIR_OP_DBG_VALUE) continue;
            uint32_t nr = pir_inst_result_count(inst);
            for (uint32_t r = 0u; r < nr; ++r) {
                PirValueId rv = pir_inst_result(inst, r);
                if (rv != PIR_INVALID_ID) {
                    c.val_def_inst[rv] = iid;
                    c.val_def_blk[rv]  = b;
                }
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL) {
                    c.val_uses[inst->operands[k].u.val]++;
                }
            }
            if (inst->op == PIR_OP_JMP || inst->op == PIR_OP_BR || inst->op == PIR_OP_SWITCH) {
                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u : 1u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                        if (inst->targets[t].args[a].kind == PIR_OPER_VAL) {
                            c.val_uses[inst->targets[t].args[a].u.val]++;
                        }
                    }
                }
                if (inst->op == PIR_OP_SWITCH) {
                    for (uint32_t sc = 0u; sc < inst->switch_case_count; ++sc) {
                        const PirBranchTarget *bt = &inst->switch_cases[sc].target;
                        for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                            if (bt->args[a].kind == PIR_OPER_VAL) {
                                c.val_uses[bt->args[a].u.val]++;
                            }
                        }
                    }
                }
            }
            if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID) {
                uint32_t al = (inst->align > 0u) ? inst->align : 2u;
                if (al > cfg->max_alloca_align) al = cfg->max_alloca_align;
                uint64_t sz = (inst->imm_u64 > 0u) ? inst->imm_u64 : 1u;
                c.alloca_slot[inst->results[0]] = mfunc_add_slot(out_mf, sz, al, false);
            }
        }
    }

    /* Pass 2: fuse single-use same-block icmp -> br into MI_AVR_BR_CMP,
     * and single-use same-block (x & msb_mask) -> icmp_eq/ne(..., 0). */
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_BR && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c.val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c.val_uses[cv] == 1u &&
                    c.val_def_blk[cv] == b && is_icmp_op(fn->insts.data[ciid].op)) {
                    c.inst_fused[ciid]    = 1u;
                    c.is_fusion_root[iid] = 1u;
                }
            }
            if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
                inst->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u16(&inst->operands[1]) == 0u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId av = inst->operands[0].u.val;
                PirInstId aiid = c.val_def_inst[av];
                if (aiid != PIR_INVALID_ID && c.val_uses[av] == 1u &&
                    c.val_def_blk[av] == b && fn->insts.data[aiid].op == PIR_OP_AND) {
                    const PirInst *ai = &fn->insts.data[aiid];
                    uint8_t cw = emb16_val_width(inst->operands[0].type);
                    uint16_t msb_mask = (cw == 1u) ? 0x80u : 0x8000u;
                    uint16_t mk = 0u;
                    if (emb16_try_eval_const16(&c, &ai->operands[1], &mk) &&
                        (cw == 1u ? (mk & 0xFFu) : mk) == msb_mask) {
                        c.inst_fused[aiid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 3: materialize incoming function arguments in entry block.
     * Copy incoming register args FIRST, then stack args so incoming ABI arg regs
     * do not spuriously interfere with entry allocas. */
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
    uint64_t fixed_stk = emb16_plan_args(cfg->arg_regs, nparams, fn->is_variadic,
                                         p_byval, p_grp, p_regs, p_off);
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

    /* Pass 4: lower every block's instructions. */
    for (uint32_t b = 0u; b < nblks && c.ok; ++b) {
        c.cur_mblk = c.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            emb16_isel_inst(&c, blk->insts.data[j]);
        }
    }

    pir_isel_free_func_maps(&maps);
    free(c.alloca_slot);
    free(c.val_def_inst);
    free(c.val_def_blk);
    free(c.val_uses);
    free(c.inst_fused);
    free(c.is_fusion_root);
    return c.ok;
}

/* =========================================================================
 * Target-Specific Entry Points
 * ========================================================================= */

bool pir_pic_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    static const Emb16IselCfg pic18_cfg = {
        .diag_name             = "PIC backend",
        .mul_wide_err_name     = "PIC16 isel",
        .arg_regs              = { PIC_R0, PIC_R1, PIC_R2, PIC_R3 },
        .ind_call_preg         = PIC_T1,
        .cas_des_preg          = PIC_R4,
        .max_alloca_align      = 8u,
        .split_func_sym_offset = true,
        .has_hw_mul            = true,
        .has_hw_mul_wide       = true,
        .mul_early_clobber     = true,
        .mul_imm8              = true,
        .const_mul_neg1        = false,
        .const_mul_5           = false,
        .const_mul_9_17        = false,
        .const_mul_6_10_12     = false,
        .const_mul_7_15        = false,
        .const_mul_31          = false,
        .const_mul_shift_add   = false,
        .has_hw_udiv           = false,
        .sp_below_tos          = false,
        .use_ret_pcopy         = false,
    };
    static const Emb16IselCfg pic16_cfg = {
        .diag_name             = "PIC backend",
        .mul_wide_err_name     = "PIC16 isel",
        .arg_regs              = { PIC_R0, PIC_R1, PIC_R2, PIC_R3 },
        .ind_call_preg         = PIC_T1,
        .cas_des_preg          = PIC_R4,
        .max_alloca_align      = 8u,
        .split_func_sym_offset = true,
        .has_hw_mul            = false,
        .has_hw_mul_wide       = false,
        .mul_early_clobber     = false,
        .mul_imm8              = false,
        .const_mul_neg1        = false,
        .const_mul_5           = true,
        .const_mul_9_17        = true,
        .const_mul_6_10_12     = true,
        .const_mul_7_15        = true,
        .const_mul_31          = false,
        .const_mul_shift_add   = true,
        .has_hw_udiv           = false,
        .sp_below_tos          = false,
        .use_ret_pcopy         = false,
    };
    const Emb16IselCfg *cfg = (target->arch == PIR_ARCH_PIC18) ? &pic18_cfg : &pic16_cfg;
    return emb16_isel_func(mod, fn, fn_index, target, cfg, out_mf, diag);
}

bool pir_z80_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    static const Emb16IselCfg z80_cfg = {
        .diag_name             = "Z80 backend",
        .mul_wide_err_name     = NULL,
        .arg_regs              = { Z80_R0, Z80_R1, Z80_R2, Z80_R3 },
        .ind_call_preg         = Z80_T1,
        .cas_des_preg          = Z80_R4,
        .max_alloca_align      = 2u,
        .split_func_sym_offset = true,
        .has_hw_mul            = false,
        .has_hw_mul_wide       = false,
        .mul_early_clobber     = false,
        .mul_imm8              = false,
        .const_mul_neg1        = false,
        .const_mul_5           = true,
        .const_mul_9_17        = true,
        .const_mul_6_10_12     = false,
        .const_mul_7_15        = true,
        .const_mul_31          = true,
        .const_mul_shift_add   = true,
        .has_hw_udiv           = false,
        .sp_below_tos          = false,
        .use_ret_pcopy         = true,
    };
    return emb16_isel_func(mod, fn, fn_index, target, &z80_cfg, out_mf, diag);
}

bool pir_stm8_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    static const Emb16IselCfg stm8_cfg = {
        .diag_name             = "STM8 backend",
        .mul_wide_err_name     = NULL,
        .arg_regs              = { STM8_R0, STM8_R1, STM8_R2, STM8_R3 },
        .ind_call_preg         = STM8_R10,
        .cas_des_preg          = STM8_R10,
        .max_alloca_align      = 2u,
        .split_func_sym_offset = true,
        .has_hw_mul            = true,
        .has_hw_mul_wide       = true,
        .mul_early_clobber     = false,
        .mul_imm8              = false,
        .const_mul_neg1        = false,
        .const_mul_5           = true,
        .const_mul_9_17        = false,
        .const_mul_6_10_12     = false,
        .const_mul_7_15        = false,
        .const_mul_31          = false,
        .const_mul_shift_add   = false,
        .has_hw_udiv           = true,
        .sp_below_tos          = true,
        .use_ret_pcopy         = false,
    };
    return emb16_isel_func(mod, fn, fn_index, target, &stm8_cfg, out_mf, diag);
}

bool pir_mos65_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    static const Emb16IselCfg mos65_cfg = {
        .diag_name             = "MOS65 backend",
        .mul_wide_err_name     = NULL,
        .arg_regs              = { MOS65_R0, MOS65_R1, MOS65_R2, MOS65_R3 },
        .ind_call_preg         = MOS65_T1,
        .cas_des_preg          = MOS65_R4,
        .max_alloca_align      = 2u,
        .split_func_sym_offset = false,
        .has_hw_mul            = false,
        .has_hw_mul_wide       = false,
        .mul_early_clobber     = false,
        .mul_imm8              = false,
        .const_mul_neg1        = true,
        .const_mul_5           = true,
        .const_mul_9_17        = true,
        .const_mul_6_10_12     = false,
        .const_mul_7_15        = true,
        .const_mul_31          = false,
        .const_mul_shift_add   = true,
        .has_hw_udiv           = false,
        .sp_below_tos          = false,
        .use_ret_pcopy         = false,
    };
    return emb16_isel_func(mod, fn, fn_index, target, &mos65_cfg, out_mf, diag);
}

bool pir_pic24_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    static const Emb16IselCfg pic24_cfg = {
        .diag_name             = "PIC24 backend",
        .mul_wide_err_name     = NULL,
        .arg_regs              = { PIC24_W0, PIC24_W1, PIC24_W2, PIC24_W3 },
        .ind_call_preg         = PIC24_W7,
        .cas_des_preg          = PIC24_W8,
        .max_alloca_align      = 2u,
        .split_func_sym_offset = true,
        .has_hw_mul            = true,
        .has_hw_mul_wide       = true,
        .mul_early_clobber     = false,
        .mul_imm8              = false,
        .const_mul_neg1        = true,
        .const_mul_5           = false,
        .const_mul_9_17        = false,
        .const_mul_6_10_12     = false,
        .const_mul_7_15        = false,
        .const_mul_31          = false,
        .const_mul_shift_add   = false,
        .has_hw_udiv           = true,
        .has_hw_sdiv           = true,
        .has_hw_bitops         = true,
        .has_hw_rot            = true,
        .sp_below_tos          = false,
        .use_ret_pcopy         = true,
    };
    return emb16_isel_func(mod, fn, fn_index, target, &pic24_cfg, out_mf, diag);
}
