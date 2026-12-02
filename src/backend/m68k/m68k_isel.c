/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Motorola 68000 / 68040 (m68k-unknown-elf / m68k-unknown-linux-gnu)
 * Instruction Selection (LIR -> MIR).
 *
 * System V M68k cdecl calling convention:
 *   - All arguments passed on the 4-byte-aligned stack (big-endian).
 *   - Integer/pointer returns in %d0; 64-bit i64 returns in %d0:%d1 (%d0=hi, %d1=lo).
 *   - Hardware FPU f32/f64 returns in %fp0.
 *   - Inline byval aggregates on stack; non-empty retbuf aggregates via hidden sret pointer.
 *   - Reuses MI_T2_* MIR opcodes so no new MOpcode enum values are added.
 */

#include "analysis/cfg.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "lower/lower.h"
#include "opt/opt.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define M68K_MAX_LOOP_SR 4u

typedef struct {
    PirInstId  root_iid;    /* PTR_ADD or MUL instruction being replaced */
    PirValueId root_val;    /* result value of root_iid */
    PirValueId base_val;    /* base pointer value (or PIR_INVALID_ID if plain MUL) */
    PirValueId mul_inv;     /* loop-invariant multiplier value (or PIR_INVALID_ID if const stride) */
    uint32_t   shift;       /* 0..3 shift on index or mul */
    int64_t    const_stride;/* constant stride when mul_inv == PIR_INVALID_ID */
    MVReg      sr_vreg;     /* loop-carried pointer/accum vreg */
    MVReg      sr_next;     /* incremented vreg for backedge */
    MVReg      stride_vreg; /* loop-invariant stride vreg when mul_inv != PIR_INVALID_ID */
    bool       stepped;     /* whether sr_next has been emitted in current block */
} M68kSREntry;

typedef struct {
    bool         active;
    uint32_t     entry_pblk;
    uint32_t     back_edge_pblk; /* h itself or 1-inst jmp trampoline back to h */
    uint32_t     iv_pidx;
    PirValueId   iv_val;
    PirValueId   iv_ext_val;    /* optional zext(iv) */
    PirInstId    iv_ext_iid;
    PirInstId    iv_add_iid;    /* add(iv_ext, 1) */
    PirValueId   iv_add_val;
    PirInstId    iv_trunc_iid;  /* optional trunc(iv_add) */
    PirValueId   iv_next_val;
    PirInstId    iv_zext_iid;   /* optional zext(iv_next) */
    PirValueId   iv_cmp_val;
    PirInstId    cmp_iid;
    PirInstId    br_iid;
    uint32_t     back_edge_idx; /* 0 or 1 in BR targets */
    PirOperand   bound_op;
    bool         use_countdown;
    MVReg        rem_vreg;
    MVReg        rem_next;
    uint32_t     n_sr;
    M68kSREntry  sr[M68K_MAX_LOOP_SR];
} M68kLoopSR;

typedef struct {
    PirValueId lhs;
    PirValueId rhs;
    bool       is_signed;
    MVReg      quot;
} M68kDivCache;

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
    uint32_t *blk_rpo_pos;
    uint32_t  cur_mblk;
    uint32_t  cur_pblk;

    /* Hidden multi-reg return buffer vreg (for i64 returns in %d0:%d1). */
    MVReg     multi_ret_vreg;

    /* O(N) fusion & value-use metadata */
    PirInstId  *val_def_inst;
    uint32_t   *val_def_blk;
    uint32_t   *val_uses;
    uint8_t    *val_demand_bytes;
    uint8_t    *val_zext_known;
    uint8_t    *val_nonneg;
    PirValueId *val_alias;
    uint8_t    *inst_fused;
    uint8_t    *is_fusion_root;
    uint8_t    *load_signed_ext;
    M68kLoopSR *loop_sr;

    /* Intra-block div/rem CSE and nonzero divisor tracking */
    M68kDivCache div_cache[4];
    uint32_t     div_cache_len;
    PirValueId   nz_checked[8];
    uint32_t     nz_checked_len;
} M68kISelCtx;

static uint8_t m68k_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static void emit(M68kISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(M68kISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(M68kISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static void emit_li(M68kISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)(int32_t)val)));
}

static void emit_copy(M68kISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_ext(M68kISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, 4u, loc);
        return;
    }
    MInst e = minst_make_2(MI_T2_EXT, from_w, loc, mop_vreg_def(dst), mop_vreg_use(src));
    e.is_signed = is_signed;
    emit(c, e);
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(M68kISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    emit(c, minst_make_2(MI_T2_SYM_ADDR, 4u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 4u, loc);
        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset)));
    }
}

static void emit_load_imm_fp(M68kISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static PirValueId m68k_resolve_val(const M68kISelCtx *c, PirValueId v) {
    uint32_t guard = 0u;
    while (c->val_alias && v < c->fn->values.len && c->val_alias[v] != PIR_INVALID_ID && guard < 8u) {
        v = c->val_alias[v];
        guard++;
    }
    return v;
}

static MVReg mat_op(M68kISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[m68k_resolve_val(c, op->u.val)];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_F64) ? 8u : 4u;
            MVReg r = new_fp(c, w);
            emit_load_imm_fp(c, r, op->u.imm_float.bits, w, loc);
            return r;
        }
        case PIR_OPER_SYM: {
            MVReg r = new_gp(c);
            emit_sym_addr(c, r, op->u.sym.name, op->u.sym.offset, loc);
            return r;
        }
        case PIR_OPER_UNDEF: {
            PirOperand z = pir_isel_undef_to_zero_op(op);
            return mat_op(c, &z, loc);
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            break;
    }
    return new_gp(c);
}

static MCond m68k_swap_cond(MCond cc) {
    switch (cc) {
        case MCOND_LT: return MCOND_GT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_GT: return MCOND_LT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_LS: return MCOND_CS;
        case MCOND_HI: return MCOND_CC;
        case MCOND_CS: return MCOND_LS;
        case MCOND_EQ: case MCOND_NE:
        case MCOND_MI: case MCOND_PL:
        case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return cc;
    }
    return cc;
}

static uint32_t m68k_extend_imm_u32(uint32_t raw, uint8_t w, bool is_signed) {
    if (w == 1u) return is_signed ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu);
    if (w == 2u) return is_signed ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu);
    return raw;
}

static bool m68k_is_already_zext_subword(const M68kISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u32(op) <= mask;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId v = m68k_resolve_val(c, op->u.val);
    if (c->val_zext_known && v < c->fn->values.len &&
        c->val_zext_known[v] != 0u && c->val_zext_known[v] <= w) {
        return true;
    }
    PirInstId diid = c->val_def_inst[v];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD: {
            uint8_t lw = m68k_val_width(d->ty);
            if (pir_isel_is_fp_type(d->ty) || lw > w) return false;
            if (c->load_signed_ext && c->load_signed_ext[diid]) return false;
            /* If demand_bytes <= lw, load skips zero-extension, so upper bits are NOT zero! */
            if (c->val_demand_bytes && d->results[0] < c->fn->values.len &&
                c->val_demand_bytes[d->results[0]] <= lw) return false;
            return true;
        }
        case PIR_OP_ATOMIC_LOAD:
            return m68k_val_width(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ZEXT: {
            uint8_t sw = m68k_val_width(d->operands[0].type);
            if (sw > w) return false;
            /* If ZEXT itself was elided due to low demand_bytes, it didn't zero-extend! */
            if (c->val_demand_bytes && d->results[0] < c->fn->values.len &&
                c->val_demand_bytes[d->results[0]] <= sw) return false;
            return true;
        }
        case PIR_OP_AND:
            if (d->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u32(&d->operands[1]) <= mask) {
                return true;
            }
            if (d->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u32(&d->operands[0]) <= mask) {
                return true;
            }
            return false;
        case PIR_OP_TRUNC: {
            uint8_t tw = m68k_val_width(d->ty);
            return tw <= w && m68k_is_already_zext_subword(c, &d->operands[0], tw);
        }
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u32(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool m68k_is_known_nonneg_i32(const M68kISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        return (int32_t)pir_isel_eval_imm_u32(op) >= 0;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_nonneg) return false;
    PirValueId v = m68k_resolve_val(c, op->u.val);
    return (v < c->fn->values.len && c->val_nonneg[v] != 0u);
}

static MVReg mat_ext(M68kISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 4u && op->kind == PIR_OPER_IMM_INT) {
        uint32_t v = m68k_extend_imm_u32(pir_isel_eval_imm_u32(op), w, is_signed);
        MVReg r = new_gp(c);
        emit_li(c, r, v, loc);
        return r;
    }
    if (w < 4u && !is_signed && m68k_is_already_zext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    if (w < 4u && is_signed && op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_LOAD &&
            c->load_signed_ext && c->load_signed_ext[diid] &&
            m68k_val_width(c->fn->insts.data[diid].ty) == w) {
            return mat_op(c, op, loc);
        }
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static bool m68k_imm_disp_fits(int64_t disp) {
    return disp >= -32768 && disp <= 32767;
}

static bool m68k_try_match_idx_ptr_add(const M68kISelCtx *c, PirInstId paiid, uint32_t cur_blk,
                                       const PirOperand **out_base, const PirOperand **out_idx,
                                       uint32_t *out_sh, PirInstId *out_shl_iid) {
    const PirInst *pa = &c->fn->insts.data[paiid];
    if (pa->op != PIR_OP_PTR_ADD || pa->results[0] == PIR_INVALID_ID ||
        pa->operands[0].kind != PIR_OPER_VAL || pa->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    if (c->val_def_blk[pa->results[0]] != cur_blk) {
        return false;
    }
    *out_base    = &pa->operands[0];
    *out_idx     = &pa->operands[1];
    *out_sh      = 0u;
    *out_shl_iid = PIR_INVALID_ID;
    PirValueId iv = pa->operands[1].u.val;
    PirInstId siid = c->val_def_inst[iv];
    if (siid != PIR_INVALID_ID && c->val_def_blk[iv] == cur_blk &&
        c->fn->insts.data[siid].op == PIR_OP_SHL &&
        c->fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
        c->fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
        m68k_val_width(c->fn->insts.data[siid].ty) == 4u &&
        !(c->fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
        uint32_t sh = pir_isel_eval_imm_u32(&c->fn->insts.data[siid].operands[1]) & 31u;
        if (sh >= 1u && sh <= 3u) {
            *out_idx     = &c->fn->insts.data[siid].operands[0];
            *out_sh      = sh;
            *out_shl_iid = siid;
        }
    }
    return true;
}

static void m68k_demand_op(const PirFunction *fn, uint8_t *dem, const PirOperand *op,
                           uint8_t bytes, bool *changed) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return;
    if (bytes > dem[op->u.val]) {
        dem[op->u.val] = bytes;
        *changed = true;
    }
}

static bool m68k_op_is_imm_val(const M68kISelCtx *c, const PirOperand *op, uint32_t *out_val) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out_val = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < c->fn->values.len && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[diid];
            if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
                d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out_val = pir_isel_eval_imm_u32(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static bool m68k_val_is_loop_inv(const M68kISelCtx *c, PirValueId v, uint32_t loop_blk, uint32_t entry_blk) {
    if (v >= c->fn->values.len) return false;
    uint32_t db = c->val_def_blk[v];
    if (db == UINT32_MAX || db == loop_blk) return false;
    if (c->blk_rpo_pos && (c->blk_rpo_pos[db] == UINT32_MAX ||
                           c->blk_rpo_pos[entry_blk] == UINT32_MAX ||
                           c->blk_rpo_pos[db] > c->blk_rpo_pos[entry_blk])) {
        return false;
    }
    return true;
}

static bool m68k_is_pure_jmp_to(const PirFunction *fn, uint32_t blk_id, uint32_t target_blk,
                                const PirBranchTarget **out_bt) {
    if (blk_id >= fn->blocks.len) return false;
    const PirBlock *eb = &fn->blocks.data[blk_id];
    if (eb->params.len != 0u || eb->insts.len != 1u) return false;
    const PirInst *ji = &fn->insts.data[eb->insts.data[0]];
    if (ji->op != PIR_OP_JMP || ji->targets[0].target != target_blk) return false;
    if (out_bt) *out_bt = &ji->targets[0];
    return true;
}

static void m68k_analyze_loop_sr(M68kISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nb = fn->blocks.len;
    uint32_t nv = fn->values.len;

    c->loop_sr = (M68kLoopSR *)calloc((size_t)nb + 1u, sizeof(M68kLoopSR));
    uint32_t *pred_cnt    = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *ext_preds   = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *unique_pred = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    uint8_t  *is_back_tr  = (uint8_t *)calloc((size_t)nb + 1u, sizeof(uint8_t));
    if (!c->loop_sr || !pred_cnt || !ext_preds || !unique_pred || !is_back_tr) abort();
    for (uint32_t b = 0u; b < nb; ++b) unique_pred[b] = UINT32_MAX;

    /* Count total predecessors per block first. */
    for (uint32_t b = 0u; b < nb; ++b) {
        if (c->blk_rpo_pos[b] == UINT32_MAX) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            uint32_t dst = term->targets[t].target;
            if (dst < nb) pred_cnt[dst]++;
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            uint32_t dst = term->switch_cases[k].target.target;
            if (dst < nb) pred_cnt[dst]++;
        }
    }

    /* Identify single-pred 1-inst jmp backedge trampolines (h -> edge -> h). */
    for (uint32_t h = 1u; h < nb; ++h) {
        if (c->blk_rpo_pos[h] == UINT32_MAX) continue;
        const PirBlock *hblk = &fn->blocks.data[h];
        if (hblk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
        if (term->op != PIR_OP_BR) continue;
        for (uint32_t t = 0u; t < 2u; ++t) {
            uint32_t dst = term->targets[t].target;
            if (dst != h && dst < nb && pred_cnt[dst] == 1u && m68k_is_pure_jmp_to(fn, dst, h, NULL)) {
                is_back_tr[dst] = 1u;
            }
        }
    }

    /* Count non-self, non-backedge-trampoline predecessors for every block. */
    for (uint32_t b = 0u; b < nb; ++b) {
        if (c->blk_rpo_pos[b] == UINT32_MAX || is_back_tr[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            uint32_t dst = term->targets[t].target;
            if (dst < nb && dst != b) {
                ext_preds[dst]++;
                unique_pred[dst] = b;
            }
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            uint32_t dst = term->switch_cases[k].target.target;
            if (dst < nb && dst != b) {
                ext_preds[dst]++;
                unique_pred[dst] = b;
            }
        }
    }

    for (uint32_t h = 1u; h < nb; ++h) {
        if (c->blk_rpo_pos[h] == UINT32_MAX) continue;
        if (ext_preds[h] != 1u) continue;
        uint32_t pblk = unique_pred[h];
        if (pblk == UINT32_MAX || c->blk_rpo_pos[pblk] >= c->blk_rpo_pos[h]) continue;

        const PirBlock *hblk = &fn->blocks.data[h];
        if (hblk->params.len == 0u || hblk->insts.len == 0u) continue;

        /* Skip loops containing calls to avoid call-save spills of synthetic SR vregs. */
        bool has_call = false;
        for (uint32_t j = 0u; j < hblk->insts.len; ++j) {
            PirOpcode op = fn->insts.data[hblk->insts.data[j]].op;
            if (op == PIR_OP_CALL || op == PIR_OP_CALL_INDIRECT) { has_call = true; break; }
        }
        if (has_call) continue;

        PirInstId br_iid = hblk->insts.data[hblk->insts.len - 1u];
        const PirInst *br = &fn->insts.data[br_iid];
        if (br->op != PIR_OP_BR) continue;

        uint32_t back_idx = UINT32_MAX;
        uint32_t back_pblk = h;
        const PirBranchTarget *back_bt = NULL;
        for (uint32_t t = 0u; t < 2u; ++t) {
            uint32_t dst = br->targets[t].target;
            if (dst == h) {
                back_idx  = t;
                back_pblk = h;
                back_bt   = &br->targets[t];
                break;
            }
            const PirBranchTarget *jbt = NULL;
            if (dst < nb && is_back_tr[dst] && m68k_is_pure_jmp_to(fn, dst, h, &jbt)) {
                back_idx  = t;
                back_pblk = dst;
                back_bt   = jbt;
                break;
            }
        }
        if (back_idx == UINT32_MAX || !back_bt || back_bt->arg_count != hblk->params.len) continue;
        /* Make sure the other branch target does NOT also go back to h. */
        uint32_t other_dst = br->targets[1u - back_idx].target;
        if (other_dst == h || (other_dst < nb && is_back_tr[other_dst])) continue;

        /* Find the unique incoming branch target from pblk -> h. */
        const PirBlock *p_blk = &fn->blocks.data[pblk];
        if (p_blk->insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[p_blk->insts.data[p_blk->insts.len - 1u]];
        const PirBranchTarget *entry_bt = NULL;
        uint32_t entry_cnt = 0u;
        uint32_t pnt = (pterm->op == PIR_OP_BR) ? 2u
                     : (pterm->op == PIR_OP_JMP || pterm->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < pnt; ++t) {
            if (pterm->targets[t].target == h) { entry_bt = &pterm->targets[t]; entry_cnt++; }
        }
        if (!entry_bt || entry_cnt != 1u || entry_bt->arg_count != hblk->params.len) continue;

        /* Check branch condition is a single-use CMP in H. */
        if (br->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId cond_v = br->operands[0].u.val;
        PirInstId cmp_iid = c->val_def_inst[cond_v];
        if (cmp_iid == PIR_INVALID_ID || c->val_def_blk[cond_v] != h || c->val_uses[cond_v] != 1u) continue;
        const PirInst *cmp = &fn->insts.data[cmp_iid];
        if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) continue;

        /* Look for a primary induction variable param iv = 0, iv_next = iv + 1, guarded by iv_next < bound. */
        for (uint32_t pi = 0u; pi < hblk->params.len; ++pi) {
            PirValueId iv_val = hblk->params.data[pi];
            if (pir_isel_is_fp_type(fn->values.data[iv_val].type)) continue;
            uint8_t iv_w = m68k_val_width(fn->values.data[iv_val].type);
            uint32_t init_v = 0u;
            if (!m68k_op_is_imm_val(c, &entry_bt->args[pi], &init_v) || init_v != 0u) continue;
            if (back_bt->args[pi].kind != PIR_OPER_VAL) continue;

            /* Unwrap backedge arg: supports:
             *   1) add(iv_ext, 1)
             *   2) trunc_w(add(iv_ext, 1))
             *   3) zext(trunc_w(add(iv_ext, 1)))   <-- rotated LIR pattern! */
            PirValueId iv_back_val  = back_bt->args[pi].u.val;
            PirInstId  iv_zext_iid  = PIR_INVALID_ID;
            PirValueId iv_next_val  = iv_back_val;
            PirInstId  iv_trunc_iid = PIR_INVALID_ID;
            PirValueId iv_add_val   = iv_back_val;
            uint8_t    eff_iv_w     = iv_w;

            PirInstId diid = c->val_def_inst[iv_back_val];
            if (diid == PIR_INVALID_ID || c->val_def_blk[iv_back_val] != h) continue;
            if (fn->insts.data[diid].op == PIR_OP_ZEXT &&
                fn->insts.data[diid].operands[0].kind == PIR_OPER_VAL) {
                iv_zext_iid = diid;
                iv_next_val = fn->insts.data[diid].operands[0].u.val;
                diid = c->val_def_inst[iv_next_val];
                if (diid == PIR_INVALID_ID || c->val_def_blk[iv_next_val] != h) continue;
            }
            if (fn->insts.data[diid].op == PIR_OP_TRUNC &&
                fn->insts.data[diid].operands[0].kind == PIR_OPER_VAL) {
                iv_trunc_iid = diid;
                eff_iv_w = m68k_val_width(fn->insts.data[diid].ty);
                iv_add_val = fn->insts.data[diid].operands[0].u.val;
                diid = c->val_def_inst[iv_add_val];
                if (diid == PIR_INVALID_ID || c->val_def_blk[iv_add_val] != h) continue;
            }
            const PirInst *add_ins = &fn->insts.data[diid];
            if (add_ins->op != PIR_OP_ADD || (add_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;
            uint32_t step_v = 0u;
            PirValueId add_base_v = PIR_INVALID_ID;
            if (m68k_op_is_imm_val(c, &add_ins->operands[1], &step_v) && step_v == 1u &&
                add_ins->operands[0].kind == PIR_OPER_VAL) {
                add_base_v = add_ins->operands[0].u.val;
            } else if (m68k_op_is_imm_val(c, &add_ins->operands[0], &step_v) && step_v == 1u &&
                       add_ins->operands[1].kind == PIR_OPER_VAL) {
                add_base_v = add_ins->operands[1].u.val;
            } else {
                continue;
            }
            PirInstId iv_ext_iid = PIR_INVALID_ID;
            PirValueId iv_ext_val = iv_val;
            if (add_base_v == iv_val) {
                iv_ext_val = iv_val;
            } else {
                PirInstId eiid = c->val_def_inst[add_base_v];
                if (eiid != PIR_INVALID_ID && c->val_def_blk[add_base_v] == h &&
                    fn->insts.data[eiid].op == PIR_OP_ZEXT &&
                    fn->insts.data[eiid].operands[0].kind == PIR_OPER_VAL &&
                    fn->insts.data[eiid].operands[0].u.val == iv_val) {
                    iv_ext_iid = eiid;
                    iv_ext_val = add_base_v;
                } else {
                    continue;
                }
            }

            /* Check CMP compares iv_back_val (or zext(iv_next_val)) < bound (continuing backedge). */
            PirValueId iv_cmp_val = PIR_INVALID_ID;
            PirOperand bound_op;
            memset(&bound_op, 0, sizeof(bound_op));
            bool cmp_ok = false;

            PirOpcode back_op = cmp->op;
            if (back_idx == 1u) {
                switch ((unsigned)back_op) {
                    case PIR_OP_CMP_LT_S: back_op = PIR_OP_CMP_GE_S; break;
                    case PIR_OP_CMP_GE_S: back_op = PIR_OP_CMP_LT_S; break;
                    case PIR_OP_CMP_LE_S: back_op = PIR_OP_CMP_GT_S; break;
                    case PIR_OP_CMP_GT_S: back_op = PIR_OP_CMP_LE_S; break;
                    case PIR_OP_CMP_LT_U: back_op = PIR_OP_CMP_GE_U; break;
                    case PIR_OP_CMP_GE_U: back_op = PIR_OP_CMP_LT_U; break;
                    case PIR_OP_CMP_LE_U: back_op = PIR_OP_CMP_GT_U; break;
                    case PIR_OP_CMP_GT_U: back_op = PIR_OP_CMP_LE_U; break;
                    default: back_op = PIR_OP_UNREACHABLE; break;
                }
            }
            const PirOperand *lhs_c = &cmp->operands[0];
            const PirOperand *rhs_c = &cmp->operands[1];
            if (back_op == PIR_OP_CMP_GT_S || back_op == PIR_OP_CMP_GT_U) {
                const PirOperand *tmp = lhs_c; lhs_c = rhs_c; rhs_c = tmp;
                back_op = (back_op == PIR_OP_CMP_GT_S) ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U;
            }
            if ((back_op == PIR_OP_CMP_LT_S || back_op == PIR_OP_CMP_LT_U) &&
                lhs_c->kind == PIR_OPER_VAL) {
                PirValueId lv = lhs_c->u.val;
                if (lv == iv_back_val || lv == iv_next_val || lv == iv_add_val) {
                    iv_cmp_val = lv;
                    bound_op = *rhs_c;
                    cmp_ok = true;
                } else if (iv_zext_iid == PIR_INVALID_ID) {
                    PirInstId ziid = c->val_def_inst[lv];
                    if (ziid != PIR_INVALID_ID && c->val_def_blk[lv] == h &&
                        fn->insts.data[ziid].op == PIR_OP_ZEXT &&
                        fn->insts.data[ziid].operands[0].kind == PIR_OPER_VAL &&
                        fn->insts.data[ziid].operands[0].u.val == iv_next_val) {
                        iv_zext_iid = ziid;
                        iv_cmp_val = lv;
                        bound_op = *rhs_c;
                        cmp_ok = true;
                    }
                }
            }
            if (!cmp_ok) continue;

            /* Verify bound is loop-invariant, non-negative, and <= max_u(eff_iv_w) so iv+1 never wraps. */
            uint32_t max_b = (eff_iv_w == 1u) ? 255u : (eff_iv_w == 2u) ? 65535u : 0x7FFFFFFEu;
            bool bound_ok = false;
            uint32_t bimm = 0u;
            if (m68k_op_is_imm_val(c, &bound_op, &bimm)) {
                if (bimm <= max_b) {
                    bound_ok = true;
                    bound_op.kind = PIR_OPER_IMM_INT;
                    bound_op.u.imm_int.lo = (uint64_t)bimm;
                    bound_op.u.imm_int.hi = 0u;
                }
            } else if (bound_op.kind == PIR_OPER_VAL &&
                       m68k_val_is_loop_inv(c, bound_op.u.val, h, pblk)) {
                PirValueId bv = bound_op.u.val;
                if (eff_iv_w == 1u && c->val_zext_known[bv] == 1u) bound_ok = true;
                else if (eff_iv_w == 2u && (c->val_zext_known[bv] == 1u || c->val_zext_known[bv] == 2u)) bound_ok = true;
                else if (eff_iv_w == 4u && c->val_nonneg[bv] != 0u) bound_ok = true;
            }
            if (!bound_ok) continue;

            /* Matched valid IV! */
            M68kLoopSR *lsr = &c->loop_sr[h];
            lsr->active         = true;
            lsr->entry_pblk     = pblk;
            lsr->back_edge_pblk = back_pblk;
            lsr->iv_pidx        = pi;
            lsr->iv_val         = iv_val;
            lsr->iv_ext_val     = iv_ext_val;
            lsr->iv_ext_iid     = iv_ext_iid;
            lsr->iv_add_iid     = diid;
            lsr->iv_add_val     = iv_add_val;
            lsr->iv_trunc_iid   = iv_trunc_iid;
            lsr->iv_next_val    = iv_next_val;
            lsr->iv_zext_iid    = iv_zext_iid;
            lsr->iv_cmp_val     = iv_cmp_val;
            lsr->cmp_iid        = cmp_iid;
            lsr->br_iid         = br_iid;
            lsr->back_edge_idx  = back_idx;
            lsr->bound_op       = bound_op;
            lsr->rem_vreg       = MVREG_NONE;
            lsr->rem_next       = MVREG_NONE;

            /* Eliminate zext(trunc(iv + 1)) since iv + 1 <= max_u(eff_iv_w) always! */
            if (iv_zext_iid != PIR_INVALID_ID) {
                PirValueId zv = fn->insts.data[iv_zext_iid].results[0];
                if (zv < nv && c->val_uses[iv_next_val] <= 2u) {
                    c->val_alias[zv] = iv_add_val;
                    c->val_vreg[zv]  = c->val_vreg[iv_add_val];
                    c->inst_fused[iv_zext_iid] = 2u;
                    c->val_zext_known[iv_add_val] = eff_iv_w;
                    if (eff_iv_w < 4u) c->val_nonneg[iv_add_val] = 1u;
                }
            }

            /* Scan H for strength-reducible PTR_ADD / MUL using iv_val or iv_ext_val. */
            uint32_t iv_accounted_uses = 0u;
            uint32_t iv_ext_accounted_uses = 0u;
            if (iv_ext_iid != PIR_INVALID_ID) {
                iv_accounted_uses++;
                iv_ext_accounted_uses++;
            } else {
                iv_accounted_uses++;
            }

            PirInstId sr_inner_mul[M68K_MAX_LOOP_SR];
            PirInstId sr_inner_shl[M68K_MAX_LOOP_SR];
            for (uint32_t k = 0u; k < M68K_MAX_LOOP_SR; ++k) {
                sr_inner_mul[k] = PIR_INVALID_ID;
                sr_inner_shl[k] = PIR_INVALID_ID;
            }

            for (uint32_t j = 0u; j < hblk->insts.len && lsr->n_sr < M68K_MAX_LOOP_SR; ++j) {
                PirInstId iid = hblk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_VAL) {
                    PirValueId base_v = ins->operands[0].u.val;
                    if (!m68k_val_is_loop_inv(c, base_v, h, pblk)) continue;
                    PirValueId off_v = ins->operands[1].u.val;
                    uint32_t sh = 0u;
                    PirInstId shl_iid = PIR_INVALID_ID;
                    PirValueId idx_v = off_v;

                    PirInstId siid = c->val_def_inst[off_v];
                    if (siid != PIR_INVALID_ID && c->val_def_blk[off_v] == h &&
                        fn->insts.data[siid].op == PIR_OP_SHL &&
                        fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
                        fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
                        !(fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
                        uint32_t sv = pir_isel_eval_imm_u32(&fn->insts.data[siid].operands[1]) & 31u;
                        if (sv >= 1u && sv <= 3u) {
                            sh = sv;
                            shl_iid = siid;
                            idx_v = fn->insts.data[siid].operands[0].u.val;
                        }
                    }

                    if (idx_v == iv_val || idx_v == iv_ext_val) {
                        uint32_t idx = lsr->n_sr++;
                        lsr->sr[idx].root_iid     = iid;
                        lsr->sr[idx].root_val     = ins->results[0];
                        lsr->sr[idx].base_val     = base_v;
                        lsr->sr[idx].mul_inv      = PIR_INVALID_ID;
                        lsr->sr[idx].shift        = sh;
                        lsr->sr[idx].const_stride = (int64_t)(UINT64_C(1) << sh);
                        lsr->sr[idx].sr_vreg      = new_gp(c);
                        lsr->sr[idx].sr_next      = new_gp(c);
                        lsr->sr[idx].stride_vreg  = MVREG_NONE;
                        sr_inner_shl[idx]         = shl_iid;
                        continue;
                    }

                    PirInstId miid = c->val_def_inst[idx_v];
                    if (miid != PIR_INVALID_ID && c->val_def_blk[idx_v] == h &&
                        fn->insts.data[miid].op == PIR_OP_MUL &&
                        !(fn->insts.data[miid].flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                        fn->insts.data[miid].operands[0].kind == PIR_OPER_VAL &&
                        fn->insts.data[miid].operands[1].kind == PIR_OPER_VAL) {
                        PirValueId m0 = fn->insts.data[miid].operands[0].u.val;
                        PirValueId m1 = fn->insts.data[miid].operands[1].u.val;
                        PirValueId minv = PIR_INVALID_ID;
                        if ((m0 == iv_val || m0 == iv_ext_val) && m68k_val_is_loop_inv(c, m1, h, pblk)) {
                            minv = m1;
                        } else if ((m1 == iv_val || m1 == iv_ext_val) && m68k_val_is_loop_inv(c, m0, h, pblk)) {
                            minv = m0;
                        }
                        if (minv != PIR_INVALID_ID) {
                            uint32_t idx = lsr->n_sr++;
                            lsr->sr[idx].root_iid     = iid;
                            lsr->sr[idx].root_val     = ins->results[0];
                            lsr->sr[idx].base_val     = base_v;
                            lsr->sr[idx].mul_inv      = minv;
                            lsr->sr[idx].shift        = sh;
                            lsr->sr[idx].const_stride = 0;
                            lsr->sr[idx].sr_vreg      = new_gp(c);
                            lsr->sr[idx].sr_next      = new_gp(c);
                            lsr->sr[idx].stride_vreg  = (sh == 0u) ? c->val_vreg[minv] : new_gp(c);
                            sr_inner_shl[idx]         = shl_iid;
                            sr_inner_mul[idx]         = miid;
                        }
                    }
                }
            }

            uint32_t *inner_consumed = (uint32_t *)calloc((size_t)fn->insts.len + 1u, sizeof(uint32_t));
            if (!inner_consumed) abort();
            for (uint32_t k = 0u; k < lsr->n_sr; ++k) {
                c->inst_fused[lsr->sr[k].root_iid] = 2u;
                c->val_vreg[lsr->sr[k].root_val]   = lsr->sr[k].sr_vreg;
                if (sr_inner_shl[k] != PIR_INVALID_ID) {
                    inner_consumed[sr_inner_shl[k]]++;
                } else if (sr_inner_mul[k] != PIR_INVALID_ID) {
                    inner_consumed[sr_inner_mul[k]]++;
                } else {
                    PirValueId rv = fn->insts.data[lsr->sr[k].root_iid].operands[1].u.val;
                    if (rv == iv_val) iv_accounted_uses++;
                    else if (rv == iv_ext_val) iv_ext_accounted_uses++;
                }
            }
            for (uint32_t k = 0u; k < lsr->n_sr; ++k) {
                PirInstId siid = sr_inner_shl[k];
                if (siid != PIR_INVALID_ID && c->inst_fused[siid] == 0u) {
                    PirValueId sv = fn->insts.data[siid].results[0];
                    if (sv < nv && inner_consumed[siid] == c->val_uses[sv]) {
                        c->inst_fused[siid] = 2u;
                        if (sr_inner_mul[k] != PIR_INVALID_ID) {
                            inner_consumed[sr_inner_mul[k]]++;
                        } else {
                            PirValueId op0v = fn->insts.data[siid].operands[0].u.val;
                            if (op0v == iv_val) iv_accounted_uses++;
                            else if (op0v == iv_ext_val) iv_ext_accounted_uses++;
                        }
                    }
                }
            }
            for (uint32_t k = 0u; k < lsr->n_sr; ++k) {
                PirInstId miid = sr_inner_mul[k];
                if (miid != PIR_INVALID_ID && c->inst_fused[miid] == 0u) {
                    PirValueId mv = fn->insts.data[miid].results[0];
                    if (mv < nv && inner_consumed[miid] == c->val_uses[mv]) {
                        c->inst_fused[miid] = 2u;
                        PirValueId m0 = fn->insts.data[miid].operands[0].u.val;
                        PirValueId m1 = fn->insts.data[miid].operands[1].u.val;
                        if (m0 == iv_val || m1 == iv_val) iv_accounted_uses++;
                        else if (m0 == iv_ext_val || m1 == iv_ext_val) iv_ext_accounted_uses++;
                    }
                }
            }
            free(inner_consumed);

            /* Check if iv is now completely dead except for the loop counter & exit compare! */
            bool iv_dead = (iv_accounted_uses == c->val_uses[iv_val]);
            if (iv_dead && iv_ext_iid != PIR_INVALID_ID) {
                iv_dead = (iv_ext_accounted_uses == c->val_uses[iv_ext_val]);
            }
            if (iv_dead) {
                uint32_t add_expected = (iv_trunc_iid != PIR_INVALID_ID) ? 1u
                                      : ((iv_cmp_val == iv_add_val ? 1u : 0u) +
                                         (iv_back_val == iv_add_val ? 1u : 0u));
                if (c->val_uses[iv_add_val] != add_expected) iv_dead = false;
            }
            if (iv_dead && iv_trunc_iid != PIR_INVALID_ID) {
                uint32_t tr_expected = (iv_zext_iid != PIR_INVALID_ID ? 1u : 0u) +
                                       (iv_back_val == iv_next_val ? 1u : 0u) +
                                       (iv_cmp_val == iv_next_val ? 1u : 0u);
                if (c->val_uses[iv_next_val] != tr_expected) iv_dead = false;
            }
            if (iv_dead && iv_zext_iid != PIR_INVALID_ID) {
                PirValueId zv = fn->insts.data[iv_zext_iid].results[0];
                uint32_t z_expected = (iv_back_val == zv ? 1u : 0u) + (iv_cmp_val == zv ? 1u : 0u);
                if (c->val_uses[zv] != z_expected) iv_dead = false;
            }
            /* Also ensure iv values are not passed on the exit edge (or its pure jmp trampoline). */
            const PirBranchTarget *exit_bt = &br->targets[1u - back_idx];
            if (other_dst < nb && fn->blocks.data[other_dst].params.len == 0u &&
                fn->blocks.data[other_dst].insts.len == 1u &&
                fn->insts.data[fn->blocks.data[other_dst].insts.data[0]].op == PIR_OP_JMP) {
                exit_bt = &fn->insts.data[fn->blocks.data[other_dst].insts.data[0]].targets[0];
            }
            for (uint32_t a = 0u; a < exit_bt->arg_count && iv_dead; ++a) {
                if (exit_bt->args[a].kind == PIR_OPER_VAL) {
                    PirValueId av = exit_bt->args[a].u.val;
                    if (av == iv_val || av == iv_ext_val || av == iv_add_val ||
                        av == iv_next_val || av == iv_cmp_val || av == iv_back_val) {
                        iv_dead = false;
                    }
                }
            }

            if (iv_dead) {
                lsr->use_countdown = true;
                lsr->rem_vreg      = new_gp(c);
                lsr->rem_next      = new_gp(c);
                if (iv_ext_iid != PIR_INVALID_ID)   c->inst_fused[iv_ext_iid]   = 2u;
                c->inst_fused[diid] = 2u;
                if (iv_trunc_iid != PIR_INVALID_ID) c->inst_fused[iv_trunc_iid] = 2u;
                if (iv_zext_iid != PIR_INVALID_ID)  c->inst_fused[iv_zext_iid]  = 2u;
                c->inst_fused[cmp_iid] = 2u;
            }
            break;
        }
    }

    free(pred_cnt);
    free(ext_preds);
    free(unique_pred);
    free(is_back_tr);
}

static void m68k_analyze_fusion(M68kISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c->val_def_inst     = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk      = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses         = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->val_demand_bytes = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->val_zext_known   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->val_nonneg       = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->val_alias        = (PirValueId *)malloc(((size_t)nv + 1u) * sizeof(PirValueId));
    c->inst_fused       = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root   = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->load_signed_ext  = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    uint32_t *ptr_folded = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->val_demand_bytes || !c->val_zext_known || !c->val_nonneg || !c->val_alias ||
        !c->inst_fused || !c->is_fusion_root || !c->load_signed_ext || !ptr_folded) abort();

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
        c->val_alias[v]    = PIR_INVALID_ID;
    }

    /* Record function params in block 0 and block params in their defining block. */
    for (uint32_t p = 0u; p < fn->param_count; ++p) {
        PirValueId pv = fn->params[p].val_id;
        if (pv < nv) c->val_def_blk[pv] = 0u;
    }

    /* Pass 1: record defining inst/block and exact use count for every SSA value. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            PirValueId pv = blk->params.data[p];
            if (pv < nv) c->val_def_blk[pv] = b;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (inst->results[r] != PIR_INVALID_ID && inst->results[r] < nv) {
                    c->val_def_inst[inst->results[r]] = iid;
                    c->val_def_blk[inst->results[r]]  = b;
                }
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                    c->val_uses[inst->operands[k].u.val]++;
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        c->val_uses[inst->targets[t].args[a].u.val]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        c->val_uses[bt->args[a].u.val]++;
                    }
                }
            }
        }
    }

    /* Pass 1b: backward demanded-bytes analysis (eliminates dead sext/zext & subword load ext). */
    for (uint32_t iter = 0u; iter < 16u; ++iter) {
        bool changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                uint8_t rd = (inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv)
                             ? c->val_demand_bytes[inst->results[0]] : 0u;
                switch ((unsigned)inst->op) {
                    case PIR_OP_TRUNC: {
                        if (rd > 0u) {
                            uint8_t tw = m68k_val_width(inst->ty);
                            uint8_t d = (rd < tw) ? rd : tw;
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], d, &changed);
                        }
                        break;
                    }
                    case PIR_OP_ZEXT:
                    case PIR_OP_SEXT: {
                        if (rd > 0u) {
                            uint8_t sw = m68k_val_width(inst->operands[0].type);
                            uint8_t d = (rd <= sw) ? rd : sw;
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], d, &changed);
                        }
                        break;
                    }
                    case PIR_OP_ADD:
                    case PIR_OP_SUB:
                    case PIR_OP_MUL: {
                        if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], 4u, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], 4u, &changed);
                        } else if (rd > 0u) {
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], rd, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], rd, &changed);
                        }
                        break;
                    }
                    case PIR_OP_AND: {
                        if (rd > 0u) {
                            uint8_t d = rd;
                            uint32_t imm = 0u;
                            if (m68k_op_is_imm_val(c, &inst->operands[1], &imm) ||
                                m68k_op_is_imm_val(c, &inst->operands[0], &imm)) {
                                if ((imm & 0xFFFFFF00u) == 0u && d > 1u) d = 1u;
                                else if ((imm & 0xFFFF0000u) == 0u && d > 2u) d = 2u;
                            }
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], d, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], d, &changed);
                        }
                        break;
                    }
                    case PIR_OP_OR:
                    case PIR_OP_XOR: {
                        if (rd > 0u) {
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], rd, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], rd, &changed);
                        }
                        break;
                    }
                    case PIR_OP_SHL: {
                        if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], 4u, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], 4u, &changed);
                        } else if (rd > 0u) {
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], rd, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], 4u, &changed);
                        }
                        break;
                    }
                    case PIR_OP_SELECT: {
                        if (rd > 0u) {
                            uint8_t vd = pir_isel_is_fp_type(inst->ty) ? 4u : rd;
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], 4u, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], vd, &changed);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[2], vd, &changed);
                        }
                        break;
                    }
                    case PIR_OP_STORE: {
                        uint8_t sw = pir_isel_is_fp_type(inst->operands[0].type) ? 4u
                                   : m68k_val_width(inst->operands[0].type);
                        m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], sw, &changed);
                        m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[1], 4u, &changed);
                        break;
                    }
                    case PIR_OP_RET: {
                        if (inst->operand_count > 0u) {
                            uint8_t rw = pir_isel_is_fp_type(fn->ret_type) ? 4u
                                       : m68k_val_width(fn->ret_type);
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[0], rw, &changed);
                        }
                        break;
                    }
                    case PIR_OP_JMP:
                    case PIR_OP_BR:
                    case PIR_OP_SWITCH: {
                        for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[k], 4u, &changed);
                        }
                        uint32_t nt = (inst->op == PIR_OP_BR) ? 2u : 1u;
                        for (uint32_t t = 0u; t < nt; ++t) {
                            const PirBranchTarget *bt = &inst->targets[t];
                            const PirBlock *dblk = &fn->blocks.data[bt->target];
                            for (uint32_t a = 0u; a < bt->arg_count && a < dblk->params.len; ++a) {
                                PirValueId dp = dblk->params.data[a];
                                if (dp < nv && c->val_demand_bytes[dp] > 0u) {
                                    m68k_demand_op(fn, c->val_demand_bytes, &bt->args[a],
                                                   c->val_demand_bytes[dp], &changed);
                                }
                            }
                        }
                        for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                            const PirBranchTarget *bt = &inst->switch_cases[k].target;
                            const PirBlock *dblk = &fn->blocks.data[bt->target];
                            for (uint32_t a = 0u; a < bt->arg_count && a < dblk->params.len; ++a) {
                                PirValueId dp = dblk->params.data[a];
                                if (dp < nv && c->val_demand_bytes[dp] > 0u) {
                                    m68k_demand_op(fn, c->val_demand_bytes, &bt->args[a],
                                                   c->val_demand_bytes[dp], &changed);
                                }
                            }
                        }
                        break;
                    }
                    default: {
                        for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                            m68k_demand_op(fn, c->val_demand_bytes, &inst->operands[k], 4u, &changed);
                        }
                        break;
                    }
                }
            }
        }
        if (!changed) break;
    }

    /* Pass 1c: forward known-zext & known-nonneg metadata (used for div guards & loop SR). */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            PirValueId res = inst->results[0];
            if (res == PIR_INVALID_ID || res >= nv) continue;
            if (inst->op == PIR_OP_ZEXT) {
                uint8_t sw = m68k_val_width(inst->operands[0].type);
                if (sw < 4u && c->val_demand_bytes[res] > sw) {
                    c->val_zext_known[res] = sw;
                    c->val_nonneg[res]     = 1u;
                }
            } else if (inst->op == PIR_OP_LOAD && !pir_isel_is_fp_type(inst->ty)) {
                uint8_t lw = m68k_val_width(inst->ty);
                if (lw < 4u && c->val_demand_bytes[res] > lw) {
                    c->val_zext_known[res] = lw;
                    c->val_nonneg[res]     = 1u;
                }
            } else if (inst->op == PIR_OP_AND) {
                uint32_t imm = 0u;
                if (m68k_op_is_imm_val(c, &inst->operands[1], &imm) ||
                    m68k_op_is_imm_val(c, &inst->operands[0], &imm)) {
                    if (imm <= 0xFFu)        { c->val_zext_known[res] = 1u; c->val_nonneg[res] = 1u; }
                    else if (imm <= 0xFFFFu) { c->val_zext_known[res] = 2u; c->val_nonneg[res] = 1u; }
                    else if (imm < 0x80000000u) { c->val_nonneg[res] = 1u; }
                }
            } else if (inst->op == PIR_OP_CONST && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                uint32_t imm = pir_isel_eval_imm_u32(&inst->operands[0]);
                if (imm <= 0xFFu)        { c->val_zext_known[res] = 1u; c->val_nonneg[res] = 1u; }
                else if (imm <= 0xFFFFu) { c->val_zext_known[res] = 2u; c->val_nonneg[res] = 1u; }
                else if (imm < 0x80000000u) { c->val_nonneg[res] = 1u; }
            } else if (inst->op == PIR_OP_SHR && inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]) & 31u;
                if (sh >= 1u) c->val_nonneg[res] = 1u;
                if (sh >= 24u) c->val_zext_known[res] = 1u;
                else if (sh >= 16u) c->val_zext_known[res] = 2u;
            }
        }
    }

    /* Pass 1d: post-increment cancellation: add(ext/trunc(add(x, c1)), c2) -> x when (c1+c2)==0 mod dw. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op != PIR_OP_ADD || (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
                inst->results[0] == PIR_INVALID_ID) continue;
            uint32_t c2 = 0u;
            PirValueId cur = PIR_INVALID_ID;
            if (m68k_op_is_imm_val(c, &inst->operands[1], &c2) && inst->operands[0].kind == PIR_OPER_VAL) {
                cur = inst->operands[0].u.val;
            } else if (m68k_op_is_imm_val(c, &inst->operands[0], &c2) && inst->operands[1].kind == PIR_OPER_VAL) {
                cur = inst->operands[1].u.val;
            } else {
                continue;
            }
            uint8_t dw = c->val_demand_bytes[inst->results[0]];
            if (dw == 0u) dw = 4u;
            uint32_t mask = (dw == 1u) ? 0xFFu : (dw == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
            /* Chase through ZEXT/TRUNC of width >= dw. */
            for (uint32_t step = 0u; step < 4u && cur < nv; ++step) {
                PirInstId ci = c->val_def_inst[cur];
                if (ci == PIR_INVALID_ID) break;
                const PirInst *ci_ins = &fn->insts.data[ci];
                if (ci_ins->op == PIR_OP_TRUNC && m68k_val_width(ci_ins->ty) >= dw &&
                    ci_ins->operands[0].kind == PIR_OPER_VAL) {
                    cur = ci_ins->operands[0].u.val;
                } else if (ci_ins->op == PIR_OP_ZEXT && m68k_val_width(ci_ins->operands[0].type) >= dw &&
                           ci_ins->operands[0].kind == PIR_OPER_VAL) {
                    cur = ci_ins->operands[0].u.val;
                } else {
                    break;
                }
            }
            PirInstId pi = (cur < nv) ? c->val_def_inst[cur] : PIR_INVALID_ID;
            if (pi == PIR_INVALID_ID) continue;
            const PirInst *pins = &fn->insts.data[pi];
            if (pins->op != PIR_OP_ADD || (pins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;
            uint32_t c1 = 0u;
            PirValueId orig_v = PIR_INVALID_ID;
            if (m68k_op_is_imm_val(c, &pins->operands[1], &c1) && pins->operands[0].kind == PIR_OPER_VAL) {
                orig_v = pins->operands[0].u.val;
            } else if (m68k_op_is_imm_val(c, &pins->operands[0], &c1) && pins->operands[1].kind == PIR_OPER_VAL) {
                orig_v = pins->operands[1].u.val;
            } else {
                continue;
            }
            if (((c1 + c2) & mask) == 0u) {
                PirValueId rv = m68k_resolve_val(c, orig_v);
                c->val_alias[inst->results[0]] = rv;
                c->val_vreg[inst->results[0]]  = c->val_vreg[rv];
                c->inst_fused[iid] = 2u;
                /* Propagate zext/nonneg if orig_v was zero-extended to dw! */
                if (c->val_zext_known[rv] != 0u && c->val_zext_known[rv] <= dw) {
                    c->val_zext_known[inst->results[0]] = c->val_zext_known[rv];
                    c->val_nonneg[inst->results[0]] = 1u;
                }
            }
        }
    }

    /* Pass 1e: self-loop IV strength reduction & countdown conversion. */
    m68k_analyze_loop_sr(c);

    /* Pass 2a: fuse single-use sext(load i8/i16) into signed load (skip if demand <= load width). */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_SEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId lv = inst->operands[0].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u) {
                    const PirInst *ld = &fn->insts.data[liid];
                    uint8_t lw = m68k_val_width(ld->ty);
                    if (ld->op == PIR_OP_LOAD && !pir_isel_is_fp_type(ld->ty) && lw < 4u &&
                        inst->results[0] < nv && c->val_demand_bytes[inst->results[0]] > lw) {
                        c->load_signed_ext[liid] = 1u;
                        c->val_zext_known[lv]    = 0u;
                        c->val_nonneg[lv]        = 0u;
                    }
                }
            }
        }
    }

    /* Pass 2b: memory address folding (ALLOCA_PTR, PTR_ADD simm16, indexed PTR_ADD),
     * CMP/FCMP+BR, and CMP_NE/EQ(x, 0) + SELECT fusion. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid] != 0u) continue;
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirInstId piid = c->val_def_inst[pop->u.val];
                    if (piid != PIR_INVALID_ID && c->inst_fused[piid] == 0u) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            ptr_folded[piid]++;
                        } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                            if (m68k_imm_disp_fits((int64_t)imm)) {
                                ptr_folded[piid]++;
                            }
                        } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_VAL) {
                            const PirOperand *mb, *mi;
                            uint32_t msh = 0u;
                            PirInstId mshl = PIR_INVALID_ID;
                            if (m68k_try_match_idx_ptr_add(c, piid, b, &mb, &mi, &msh, &mshl)) {
                                ptr_folded[piid]++;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_BR && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                        (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            if (inst->op == PIR_OP_SELECT && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (cmp->op == PIR_OP_CMP_NE || cmp->op == PIR_OP_CMP_EQ) {
                        uint32_t z = 1u;
                        bool rhs_z = m68k_op_is_imm_val(c, &cmp->operands[1], &z) && z == 0u;
                        bool lhs_z = !rhs_z && m68k_op_is_imm_val(c, &cmp->operands[0], &z) && z == 0u;
                        if (rhs_z || lhs_z) {
                            c->inst_fused[ciid]    = 1u;
                            c->is_fusion_root[iid] = 1u;
                        }
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD whose every use folded into LOAD/STORE (+ single-use SHL & ALLOCA_PTR). */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid] != 0u) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
            if (inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                PirInstId biid = c->val_def_inst[inst->operands[0].u.val];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR) {
                    ptr_folded[biid]++;
                }
            }
            if (inst->operands[1].kind == PIR_OPER_VAL) {
                PirValueId sv = inst->operands[1].u.val;
                PirInstId siid = c->val_def_inst[sv];
                if (siid != PIR_INVALID_ID && c->inst_fused[siid] == 0u && c->val_uses[sv] == 1u &&
                    c->val_def_blk[sv] == c->val_def_blk[inst->results[0]] &&
                    fn->insts.data[siid].op == PIR_OP_SHL &&
                    fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
                    fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
                    m68k_val_width(fn->insts.data[siid].ty) == 4u &&
                    !(fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
                    uint32_t sh = pir_isel_eval_imm_u32(&fn->insts.data[siid].operands[1]) & 31u;
                    if (sh >= 1u && sh <= 3u) {
                        c->inst_fused[siid] = 1u;
                    }
                }
            }
        }
    }

    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid] != 0u) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    free(ptr_folded);
}

static void emit_trap_if_z(M68kISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_2(MI_T2_BR_Z, 4u, loc, mop_vreg_use(cond), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmpi(M68kISelCtx *c, MCond cc, MVReg lhs, uint32_t imm, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
        mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm), mop_cond(cc), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_nz(M68kISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_vreg_use(cond), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp(M68kISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_T2_BC, 4u, loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* =========================================================================
 * SysV M68k Stack Argument Planner (All Args on 4-byte Aligned Stack)
 * ========================================================================= */

static uint64_t m68k_plan_stack_args(uint32_t n, uint32_t fixed_n, bool is_variadic,
                                     const uint8_t *widths, const bool *is_fp,
                                     const uint64_t *byval_sz, const bool *no_f32_prom,
                                     int64_t *out_off, uint64_t *out_sz) {
    (void)fixed_n; (void)is_variadic; (void)no_f32_prom;
    uint64_t off = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint64_t sz = 4u;
        if (byval_sz && byval_sz[i] > 0u) {
            sz = (byval_sz[i] + 3u) & ~UINT64_C(3);
            if (sz == 0u) sz = 4u;
        } else if (is_fp[i] && widths[i] == 8u) {
            sz = 8u;
        } else {
            sz = 4u;
        }
        out_off[i] = (int64_t)off;
        if (out_sz) out_sz[i] = sz;
        off += sz;
    }
    return (off + 3u) & ~UINT64_C(3);
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((M68kISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(M68kISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_pb = bt->target;
    const M68kLoopSR *lsr = (c->loop_sr && dst_pb < c->fn->blocks.len && c->loop_sr[dst_pb].active)
                            ? &c->loop_sr[dst_pb] : NULL;
    if (!lsr) {
        pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
        return;
    }

    bool is_back = (c->cur_pblk == dst_pb || c->cur_pblk == lsr->back_edge_pblk);
    if (!is_back) {
        /* Preheader entry edge: materialize non-constant SR strides once before entering loop. */
        for (uint32_t s = 0u; s < lsr->n_sr; ++s) {
            const M68kSREntry *e = &lsr->sr[s];
            if (e->mul_inv != PIR_INVALID_ID && e->shift > 0u) {
                MVReg mv = c->val_vreg[m68k_resolve_val(c, e->mul_inv)];
                emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                    mop_vreg_def(e->stride_vreg), mop_vreg_use(mv), mop_imm((int64_t)e->shift)));
            }
        }
    }

    uint32_t cap = bt->arg_count + lsr->n_sr + (lsr->use_countdown ? 1u : 0u);
    if (cap == 0u) return;
    const PirBlock *dst_blk = &c->fn->blocks.data[dst_pb];
    MPCopyEntry *ents = (MPCopyEntry *)calloc((size_t)cap, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t cnt = 0u;

    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (lsr->use_countdown && k == lsr->iv_pidx) continue;
        PirValueId dv = dst_blk->params.data[k];
        const PirOperand *aop = &bt->args[k];
        MVReg dvreg = c->val_vreg[dv];
        const MVRegInfo *dvi = &c->mf->vregs.data[dvreg];
        ents[cnt].dst       = dvreg;
        ents[cnt].rclass    = dvi->rclass;
        ents[cnt].byte_size = dvi->byte_size;
        if (aop->kind == PIR_OPER_VAL) {
            PirValueId sv_id = m68k_resolve_val(c, aop->u.val);
            MVReg sv = c->val_vreg[sv_id];
            if (sv == dvreg) continue;
            uint32_t imm32 = 0u;
            if (dvi->rclass == MREG_CLASS_GP && m68k_op_is_imm_val(c, aop, &imm32) &&
                ((int32_t)imm32 >= -128 && (int32_t)imm32 <= 127)) {
                ents[cnt].src_is_imm = true;
                ents[cnt].imm_bits   = (uint64_t)(int64_t)(int32_t)imm32;
            } else {
                ents[cnt].src = sv;
            }
        } else if (aop->kind == PIR_OPER_IMM_INT && dvi->rclass == MREG_CLASS_GP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = pir_isel_eval_imm_u64(aop);
        } else if (aop->kind == PIR_OPER_IMM_FLOAT && dvi->rclass == MREG_CLASS_FP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = aop->u.imm_float.bits;
        } else {
            ents[cnt].src = mat_op(c, aop, loc);
        }
        cnt++;
    }

    for (uint32_t s = 0u; s < lsr->n_sr; ++s) {
        const M68kSREntry *e = &lsr->sr[s];
        ents[cnt].dst       = e->sr_vreg;
        ents[cnt].rclass    = MREG_CLASS_GP;
        ents[cnt].byte_size = 4u;
        if (is_back) {
            ents[cnt].src = e->sr_next;
        } else if (e->base_val != PIR_INVALID_ID) {
            ents[cnt].src = c->val_vreg[m68k_resolve_val(c, e->base_val)];
        } else {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = 0u;
        }
        cnt++;
    }

    if (lsr->use_countdown) {
        ents[cnt].dst       = lsr->rem_vreg;
        ents[cnt].rclass    = MREG_CLASS_GP;
        ents[cnt].byte_size = 4u;
        if (is_back) {
            ents[cnt].src = lsr->rem_next;
        } else if (lsr->bound_op.kind == PIR_OPER_IMM_INT) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = pir_isel_eval_imm_u64(&lsr->bound_op);
        } else {
            ents[cnt].src = mat_op(c, &lsr->bound_op, loc);
        }
        cnt++;
    }

    if (cnt > 0u) {
        uint32_t pcid = mfunc_add_pcopy(c->mf, ents, cnt);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pcid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(M68kISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_pb = bt->target;
    bool has_sr = (c->loop_sr && dst_pb < c->fn->blocks.len && c->loop_sr[dst_pb].active);
    if (!has_sr) {
        return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                            c->val_vreg, bt, MI_T2_B, loc, mat_op_cb, c);
    }
    uint32_t dst_mb = c->blk_map[dst_pb];
    uint32_t tramp  = mfunc_new_block(c->mf, NULL);
    uint32_t saved  = c->cur_mblk;
    c->cur_mblk = tramp;
    emit_branch_pcopy(c, bt, loc);
    emit(c, minst_make_1(MI_T2_B, 0u, loc, mop_block(dst_mb)));
    mfunc_add_edge(c->mf, tramp, dst_mb);
    c->cur_mblk = saved;
    return tramp;
}

/* =========================================================================
 * Call Lowering (Direct & Indirect)
 * ========================================================================= */

static void isel_call(M68kISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind                       = csig.is_ind;
    PirCabiRetInfo cabi_ret           = csig.cabi_ret;
    bool is_variadic                  = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;
    PirType ret_ty                    = csig.ret_type;

    bool is_multi_ret = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_arg = is_multi_ret ? 2u : 1u;
    MVReg multi_ret_buf = MVREG_NONE;
    if (is_multi_ret && inst->operand_count >= 2u) {
        multi_ret_buf = mat_op(c, &inst->operands[1], loc);
    }

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint32_t eff_fixed = is_multi_ret ? (callee_param_count > 0u ? callee_param_count - 1u : 0u)
                                      : callee_param_count;

    MVReg    *arg_v    = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool     *arg_fp   = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    bool     *arg_imm  = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    int64_t  *arg_iv   = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
    uint8_t  *arg_w    = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    uint64_t *byval_sz = nargs ? (uint64_t *)calloc(nargs, sizeof(uint64_t)) : NULL;
    bool     *no_f32p  = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    int64_t  *arg_off  = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
    if (nargs && (!arg_v || !arg_fp || !arg_imm || !arg_iv || !arg_w || !byval_sz || !no_f32p || !arg_off)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_fp[i]  = pir_isel_is_fp_type(aop->type);
        arg_w[i]   = m68k_val_width(aop->type);
        no_f32p[i] = false;

        uint32_t pi = is_multi_ret ? (i + 1u) : i;
        if (callee_params && pi < callee_param_count && callee_params[pi].abi_byval_size > 0u) {
            byval_sz[i] = callee_params[pi].abi_byval_size;
        }
        if (aop->call_byval_size > 0u) {
            byval_sz[i] = aop->call_byval_size;
        }

        if (!arg_fp[i] && byval_sz[i] == 0u && aop->kind == PIR_OPER_IMM_INT) {
            uint32_t raw = pir_isel_eval_imm_u32(aop);
            bool sext = (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            uint32_t ev = (arg_w[i] < 4u) ? m68k_extend_imm_u32(raw, arg_w[i], sext) : raw;
            arg_imm[i] = true;
            arg_iv[i]  = (int64_t)(int32_t)ev;
            arg_v[i]   = MVREG_NONE;
            arg_w[i]   = 4u;
            continue;
        }

        /* Extend i8/i16 args to 32-bit stack slot (default zeroext unless signext). */
        if (!arg_fp[i] && byval_sz[i] == 0u && arg_w[i] < 4u) {
            bool sext = (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            arg_v[i] = mat_ext(c, aop, arg_w[i], sext, loc);
            arg_w[i] = 4u;
        } else {
            arg_v[i] = mat_op(c, aop, loc);
        }
    }

    uint64_t out_bytes = m68k_plan_stack_args(nargs, eff_fixed, is_variadic,
                                              arg_w, arg_fp, byval_sz, no_f32p, arg_off, NULL);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (byval_sz[i] > 0u) {
            uint64_t rem = byval_sz[i];
            int64_t off = 0;
            while (rem >= 4u) {
                MVReg w = new_gp(c);
                emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                    mop_vreg_def(w), mop_vreg_use(arg_v[i]), mop_imm(off)));

                emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc, mop_vreg_use(w), mop_imm(arg_off[i] + off)));
                off += 4;
                rem -= 4u;
            }
            while (rem > 0u) {
                MVReg b = new_gp(c);
                MInst ld = minst_make_3(MI_T2_LD, 1u, loc,
                    mop_vreg_def(b), mop_vreg_use(arg_v[i]), mop_imm(off));
                ld.is_signed = false;
                emit(c, ld);

                emit(c, minst_make_2(MI_STORE_OUTARG, 1u, loc, mop_vreg_use(b), mop_imm(arg_off[i] + off)));
                off += 1;
                rem -= 1u;
            }
        } else if (arg_imm[i]) {
            emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc, mop_imm(arg_iv[i]), mop_imm(arg_off[i])));
        } else {
            uint8_t sw = arg_fp[i] ? arg_w[i] : 4u;
            emit(c, minst_make_2(MI_STORE_OUTARG, sw, loc, mop_vreg_use(arg_v[i]), mop_imm(arg_off[i])));
        }
    }

    if (is_ind) {
        MInst ci = minst_make_1(MI_T2_CALL_IND, 4u, loc, mop_vreg_use(ind_target));
        ci.is_call  = true;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_T2_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* Capture return value(s) */
    if (is_multi_ret && multi_ret_buf != MVREG_NONE) {
        /* 64-bit i64 return in %d0:%d1 (big-endian: %d0=hi at +0, %d1=lo at +4). */
        MVReg r0 = new_gp(c);
        MVReg r1 = new_gp(c);
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(r0), mop_preg_use(M68K_D0)));
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(r1), mop_preg_use(M68K_D1)));

        emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(r0), mop_vreg_use(multi_ret_buf), mop_imm(0)));
        emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(r1), mop_vreg_use(multi_ret_buf), mop_imm(4)));
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (pir_isel_is_fp_type(ret_ty)) {
            uint8_t fw = m68k_val_width(ret_ty);
            emit(c, minst_make_2(MI_COPY, fw, loc, mop_vreg_def(dst), mop_preg_use(M68K_FP(0u))));
        } else {
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(M68K_D0)));
        }
    }

    free(arg_v);
    free(arg_fp);
    free(arg_imm);
    free(arg_iv);
    free(arg_w);
    free(byval_sz);
    free(no_f32p);
    free(arg_off);
}

/* =========================================================================
 * Instruction Selection Per LIR Instruction
 * ========================================================================= */

static void isel_inst(M68kISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;
    MVReg dst = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;
    uint8_t w = m68k_val_width(inst->ty);

    switch (inst->op) {
        case PIR_OP_CONST: {
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_FLOAT) {
                emit_load_imm_fp(c, dst, op->u.imm_float.bits, w, loc);
            } else if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            } else {
                emit_li(c, dst, pir_isel_eval_imm_u32(op), loc);
            }
            break;
        }

        case PIR_OP_ADDR: {
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            break;
        }

        case PIR_OP_ALLOCA_PTR: {
            uint32_t slot = c->alloca_slot[iid];
            emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(dst), mop_slot(slot), mop_imm(0)));
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            /* sp = (sp - align_up(sz, 4)) & -align; dst = sp */
            MVReg sz = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align > 4u ? inst->align : 4u;
            MVReg rsz = new_gp(c);
            emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                mop_vreg_def(rsz), mop_vreg_use(sz), mop_imm((int64_t)(al - 1u))));
            MVReg asz = new_gp(c);
            emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                mop_vreg_def(asz), mop_vreg_use(rsz), mop_imm(-(int64_t)al)));
            MVReg cur_sp = new_gp(c);
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(cur_sp), mop_preg_use(M68K_SP)));
            MVReg nsp = new_gp(c);
            emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                mop_vreg_def(nsp), mop_vreg_use(cur_sp), mop_vreg_use(asz)));
            MVReg ansp = new_gp(c);
            emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                mop_vreg_def(ansp), mop_vreg_use(nsp), mop_imm(-(int64_t)al)));
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(M68K_SP), mop_vreg_use(ansp)));
            emit_copy(c, dst, ansp, 4u, loc);
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_STACKSAVE: {
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(dst), mop_preg_use(M68K_SP)));
            break;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg sv = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(M68K_SP), mop_vreg_use(sv)));
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, base, 4u, loc);
                } else {
                    MInst ad = minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off));
                    emit(c, ad);
                }
            } else {
                MVReg off = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            break;
        }

        case PIR_OP_LOAD: {
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = (!is_fp && c->load_signed_ext && c->load_signed_ext[iid] != 0u);
            uint32_t no_ext_flag = (!is_fp && !is_s && w < 4u && c->val_demand_bytes &&
                                    inst->results[0] < c->fn->values.len &&
                                    c->val_demand_bytes[inst->results[0]] <= w) ? 2u : 0u;
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId piid = c->val_def_inst[inst->operands[0].u.val];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[piid] != UINT32_MAX) {
                        MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[piid]), mop_imm(0));
                        ld.is_signed = is_s;
                        ld.aux_id    = no_ext_flag;
                        emit(c, ld);
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                        if (m68k_imm_disp_fits((int64_t)imm)) {
                            PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                            if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                    mop_vreg_def(dst), mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)imm));
                                ld.is_signed = is_s;
                                ld.aux_id    = no_ext_flag;
                                emit(c, ld);
                                break;
                            }
                            MVReg base = mat_op(c, &pi->operands[0], loc);
                            MInst ld = minst_make_3(is_fp ? MI_T2_VLD : MI_T2_LD, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)imm));
                            ld.is_signed = is_s;
                            ld.aux_id    = no_ext_flag;
                            emit(c, ld);
                            break;
                        }
                    } else if (c->inst_fused && c->inst_fused[piid] == 1u &&
                               pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                               pi->operands[1].kind == PIR_OPER_VAL) {
                        const PirOperand *mb, *mi;
                        uint32_t msh = 0u;
                        PirInstId mshl = PIR_INVALID_ID;
                        if (m68k_try_match_idx_ptr_add(c, piid, c->cur_pblk, &mb, &mi, &msh, &mshl)) {
                            if (mshl != PIR_INVALID_ID && c->inst_fused[mshl] != 1u) {
                                mi  = &pi->operands[1];
                                msh = 0u;
                            }
                            MVReg base = mat_op(c, mb, loc);
                            MVReg idx  = mat_op(c, mi, loc);
                            MInst ld = minst_make_4(MI_T2_LD_IDX, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx), mop_imm((int64_t)msh));
                            ld.is_signed = is_s;
                            ld.aux_id    = no_ext_flag;
                            emit(c, ld);
                            break;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            if (is_fp) {
                emit(c, minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0)));
            } else {
                MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.is_signed = is_s;
                ld.aux_id    = no_ext_flag;
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            bool is_fp = pir_isel_is_fp_type(inst->operands[0].type);
            MOperand vop;
            if (!is_fp && (inst->operands[0].kind == PIR_OPER_IMM_INT ||
                           inst->operands[0].kind == PIR_OPER_UNDEF)) {
                uint32_t raw = (inst->operands[0].kind == PIR_OPER_IMM_INT)
                               ? pir_isel_eval_imm_u32(&inst->operands[0]) : 0u;
                vop = mop_imm((int64_t)(int32_t)raw);
            } else {
                vop = mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            }

            if (inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId piid = c->val_def_inst[inst->operands[1].u.val];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[piid] != UINT32_MAX) {
                        emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                            vop, mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                        if (m68k_imm_disp_fits((int64_t)imm)) {
                            PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                            if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                                    vop, mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)imm)));
                                break;
                            }
                            MVReg base = mat_op(c, &pi->operands[0], loc);
                            emit(c, minst_make_3(is_fp ? MI_T2_VST : MI_T2_ST, sw, loc,
                                vop, mop_vreg_use(base), mop_imm((int64_t)imm)));
                            break;
                        }
                    } else if (c->inst_fused && c->inst_fused[piid] == 1u &&
                               pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                               pi->operands[1].kind == PIR_OPER_VAL) {
                        const PirOperand *mb, *mi;
                        uint32_t msh = 0u;
                        PirInstId mshl = PIR_INVALID_ID;
                        if (m68k_try_match_idx_ptr_add(c, piid, c->cur_pblk, &mb, &mi, &msh, &mshl)) {
                            if (mshl != PIR_INVALID_ID && c->inst_fused[mshl] != 1u) {
                                mi  = &pi->operands[1];
                                msh = 0u;
                            }
                            MVReg base = mat_op(c, mb, loc);
                            MVReg idx  = mat_op(c, mi, loc);
                            emit(c, minst_make_4(MI_T2_ST_IDX, sw, loc,
                                vop, mop_vreg_use(base), mop_vreg_use(idx), mop_imm((int64_t)msh)));
                            break;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(is_fp ? MI_T2_VST : MI_T2_ST, sw, loc, vop, mop_vreg_use(ptr), mop_imm(0)));
            break;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    uint32_t raw = pir_isel_eval_imm_u32(&inst->operands[1]);
                    uint32_t eff = is_add ? raw : (0u - raw);
                    if (eff == 0u) {
                        emit_copy(c, dst, lhs, 4u, loc);
                    } else {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)eff)));
                    }
                    break;
                }
                if (is_add && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    uint32_t raw = pir_isel_eval_imm_u32(&inst->operands[0]);
                    if (raw == 0u) {
                        emit_copy(c, dst, rhs, 4u, loc);
                    } else {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm((int64_t)(int32_t)raw)));
                    }
                    break;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst op = minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, op);
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

                uint32_t max_u = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                if (is_add && w < 4u) {
                    emit_trap_if_cmpi(c, MCOND_HI, raw, max_u, loc);
                } else if (is_add) {
                    emit_trap_if_cmp(c, MCOND_CC, raw, lhs, loc);
                } else {
                    emit_trap_if_cmp(c, MCOND_CC, lhs, rhs, loc);
                }
                emit_copy(c, dst, raw, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

                if (w < 4u) {
                    MVReg er = new_gp(c);
                    emit_ext(c, er, raw, w, true, loc);
                    emit_trap_if_cmp(c, MCOND_NE, er, raw, loc);
                } else {
                    MVReg t1 = new_gp(c);
                    emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                        mop_vreg_def(t1), mop_vreg_use(raw), mop_vreg_use(lhs)));
                    MVReg t2 = new_gp(c);
                    emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                        mop_vreg_def(t2), mop_vreg_use(is_add ? raw : lhs), mop_vreg_use(rhs)));
                    MVReg t3 = new_gp(c);
                    emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                        mop_vreg_def(t3), mop_vreg_use(t1), mop_vreg_use(t2)));
                    emit_trap_if_cmpi(c, MCOND_LT, t3, 0u, loc);
                }
                emit_copy(c, dst, raw, 4u, loc);
            }
            break;
        }

        case PIR_OP_MUL: {
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                const PirOperand *vop = &inst->operands[0];
                uint32_t kimm = 0u;
                bool has_imm = m68k_op_is_imm_val(c, &inst->operands[1], &kimm);
                if (!has_imm && m68k_op_is_imm_val(c, &inst->operands[0], &kimm)) {
                    has_imm = true;
                    vop = &inst->operands[1];
                }
                if (has_imm) {
                    if (kimm == 0u) {
                        emit_li(c, dst, 0u, loc);
                        break;
                    }
                    MVReg v = mat_op(c, vop, loc);
                    if (kimm == 1u) {
                        emit_copy(c, dst, v, 4u, loc);
                        break;
                    }
                    if ((kimm & (kimm - 1u)) == 0u) {
                        uint32_t sh = 0u;
                        uint32_t tmp = kimm;
                        while (tmp > 1u) { tmp >>= 1u; sh++; }
                        emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(v), mop_imm((int64_t)sh)));
                        break;
                    }
                    if (kimm == 3u || kimm == 5u || kimm == 9u) {
                        uint32_t sh = (kimm == 3u) ? 1u : (kimm == 5u) ? 2u : 3u;
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                            mop_vreg_def(t), mop_vreg_use(v), mop_imm((int64_t)sh)));
                        emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(v)));
                        break;
                    }
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = false;
                emit(c, mw);

                uint32_t max_u = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                if (w < 4u) {
                    emit_trap_if_cmpi(c, MCOND_HI, lo, max_u, loc);
                } else {
                    emit_trap_if_nz(c, hi, loc);
                }
                emit_copy(c, dst, lo, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = true;
                emit(c, mw);

                if (w < 4u) {
                    MVReg el = new_gp(c);
                    emit_ext(c, el, lo, w, true, loc);
                    emit_trap_if_cmp(c, MCOND_NE, el, lo, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(lo), mop_imm(31)));
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
                emit_copy(c, dst, lo, 4u, loc);
            }
            break;
        }

        case PIR_OP_MUL_WIDE_S:
        case PIR_OP_MUL_WIDE_U: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            if (w == 4u) {
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(rlo), mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = is_s;
                emit(c, mw);
            } else {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, rlo, prod, 4u, loc);
                emit(c, minst_make_3(is_s ? MI_T2_ASRI : MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(rhi), mop_vreg_use(prod), mop_imm((int64_t)(w * 8u))));
            }
            break;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);

            PirValueId lv_id = (inst->operands[0].kind == PIR_OPER_VAL)
                               ? m68k_resolve_val(c, inst->operands[0].u.val) : PIR_INVALID_ID;
            PirValueId rv_id = (inst->operands[1].kind == PIR_OPER_VAL)
                               ? m68k_resolve_val(c, inst->operands[1].u.val) : PIR_INVALID_ID;

            /* Reuse earlier same-block quotient for rem(a, b) after div(a, b)! */
            if (is_rem && lv_id != PIR_INVALID_ID && rv_id != PIR_INVALID_ID) {
                for (uint32_t dc = 0u; dc < c->div_cache_len; ++dc) {
                    if (c->div_cache[dc].lhs == lv_id && c->div_cache[dc].rhs == rv_id &&
                        c->div_cache[dc].is_signed == is_s) {
                        MVReg p = new_gp(c);
                        emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                            mop_vreg_def(p), mop_vreg_use(c->div_cache[dc].quot), mop_vreg_use(rhs)));
                        emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(p)));
                        goto divrem_done;
                    }
                }
            }

            /* Always trap on division by zero (unless rhs is a non-zero imm or already checked). */
            bool rhs_nz = false;
            uint32_t rimm = 0u;
            if (m68k_op_is_imm_val(c, &inst->operands[1], &rimm) && rimm != 0u) {
                rhs_nz = true;
            } else if (rv_id != PIR_INVALID_ID) {
                for (uint32_t k = 0u; k < c->nz_checked_len; ++k) {
                    if (c->nz_checked[k] == rv_id) { rhs_nz = true; break; }
                }
            }
            if (!rhs_nz) {
                emit_trap_if_z(c, rhs, loc);
                if (rv_id != PIR_INVALID_ID && c->nz_checked_len < 8u) {
                    c->nz_checked[c->nz_checked_len++] = rv_id;
                }
            }

            /* Signed MIN / -1 check (elide when lhs or rhs is provably >= 0 so MIN/-1 is impossible!). */
            bool can_ovf = is_s;
            if (can_ovf && w == 4u &&
                (m68k_is_known_nonneg_i32(c, &inst->operands[0]) ||
                 m68k_is_known_nonneg_i32(c, &inst->operands[1]))) {
                can_ovf = false;
            }
            if (can_ovf) {
                uint32_t smin_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
                MVReg c1 = new_gp(c);
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(c1), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)smin_v), mop_cond(MCOND_EQ)));
                MVReg c2 = new_gp(c);
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(c2), mop_vreg_use(rhs), mop_imm(-1), mop_cond(MCOND_EQ)));
                MVReg both = new_gp(c);
                emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                    mop_vreg_def(both), mop_vreg_use(c1), mop_vreg_use(c2)));
                if ((inst->flags & PIR_FLAG_TRAP) != 0u || (inst->flags & PIR_FLAG_TRAP_S) != 0u) {
                    emit_trap_if_nz(c, both, loc);
                } else {
                    /* Safe divisor = both ? 1 : rhs so divs.l never traps in wrap mode;
                     * and fix result (MIN/-1 -> MIN for div, 0 for rem). */
                    MVReg one = new_gp(c); emit_li(c, one, 1u, loc);
                    MVReg safe_r = new_gp(c);
                    emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                        mop_vreg_def(safe_r), mop_vreg_use(both), mop_vreg_use(one), mop_vreg_use(rhs)));
                    rhs = safe_r;
                }
            }

            MVReg q = is_rem ? new_gp(c) : dst;
            MInst dv = minst_make_3(MI_T2_DIV, 4u, loc, mop_vreg_def(q), mop_vreg_use(lhs), mop_vreg_use(rhs));
            dv.is_signed = is_s;
            emit(c, dv);
            if (!is_rem && !can_ovf && lv_id != PIR_INVALID_ID && rv_id != PIR_INVALID_ID &&
                c->div_cache_len < 4u) {
                c->div_cache[c->div_cache_len].lhs       = lv_id;
                c->div_cache[c->div_cache_len].rhs       = rv_id;
                c->div_cache[c->div_cache_len].is_signed = is_s;
                c->div_cache[c->div_cache_len].quot      = q;
                c->div_cache_len++;
            }
            if (is_rem) {
                MVReg p = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc, mop_vreg_def(p), mop_vreg_use(q), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(p)));
            }
        divrem_done:
            break;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            const PirOperand *lhs_op = &inst->operands[0];
            const PirOperand *rhs_op = &inst->operands[1];
            if (rhs_op->kind != PIR_OPER_IMM_INT && lhs_op->kind == PIR_OPER_IMM_INT) {
                lhs_op = &inst->operands[1];
                rhs_op = &inst->operands[0];
            }
            if (rhs_op->kind == PIR_OPER_IMM_INT) {
                uint32_t raw = pir_isel_eval_imm_u32(rhs_op);
                if (inst->op == PIR_OP_AND && raw == 0u) {
                    emit_li(c, dst, 0u, loc);
                    break;
                }
                if (inst->op == PIR_OP_OR && raw == 0xFFFFFFFFu) {
                    emit_li(c, dst, 0xFFFFFFFFu, loc);
                    break;
                }
                MVReg lhs = mat_op(c, lhs_op, loc);
                if ((inst->op == PIR_OP_AND && raw == 0xFFFFFFFFu) ||
                    ((inst->op == PIR_OP_OR || inst->op == PIR_OP_XOR) && raw == 0u)) {
                    emit_copy(c, dst, lhs, 4u, loc);
                } else {
                    MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_T2_ORI : MI_T2_XORI;
                    emit(c, minst_make_3(mop, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)raw)));
                }
                break;
            }
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_AND
                        : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
            MVReg lhs = mat_op(c, lhs_op, loc);
            MVReg rhs = mat_op(c, rhs_op, loc);
            emit(c, minst_make_3(mop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            break;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            bool is_shl = (inst->op == PIR_OP_SHL);
            bool is_sar = (inst->op == PIR_OP_SAR);
            uint32_t bits = (uint32_t)w * 8u;
            MVReg lhs = is_shl ? mat_op(c, &inst->operands[0], loc)
                               : mat_ext(c, &inst->operands[0], w, is_sar, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && sh >= bits) {
                    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
                    emit_li(c, dst, 0u, loc);
                } else {
                    sh &= (bits - 1u);
                    if (sh == 0u) {
                        emit_copy(c, dst, lhs, 4u, loc);
                    } else {
                        MOpcode sop = is_shl ? MI_T2_SHLI : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                        emit(c, minst_make_3(sop, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
                    }
                }
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                    emit_trap_if_cmpi(c, MCOND_CS, rhs, bits, loc);
                }
                MVReg cnt = new_gp(c);
                emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                    mop_vreg_def(cnt), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                MOpcode sop = is_shl ? MI_T2_SHL : is_sar ? MI_T2_ASR : MI_T2_LSR;
                emit(c, minst_make_3(sop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt)));
            }
            break;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            uint8_t cw = m68k_val_width(inst->operands[0].type);
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            const PirOperand *lhs_op = &inst->operands[0];
            const PirOperand *rhs_op = &inst->operands[1];
            if (rhs_op->kind != PIR_OPER_IMM_INT && lhs_op->kind == PIR_OPER_IMM_INT) {
                lhs_op = &inst->operands[1];
                rhs_op = &inst->operands[0];
                cc = m68k_swap_cond(cc);
            }
            MVReg lhs = mat_ext(c, lhs_op, cw, is_s, loc);
            if (rhs_op->kind == PIR_OPER_IMM_INT) {
                uint32_t imm = m68k_extend_imm_u32(pir_isel_eval_imm_u32(rhs_op), cw, is_s);
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm), mop_cond(cc)));
            } else {
                MVReg rhs = mat_ext(c, rhs_op, cw, is_s, loc);
                emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
            }
            break;
        }

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            MOpcode fop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_FNEG: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FNEG, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            break;
        }

        case PIR_OP_FABS: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FABS, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            break;
        }

        case PIR_OP_FSQRT: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FSQRT, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            break;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            uint8_t fw = m68k_val_width(inst->operands[0].type);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            /* Encode exact PIR fcmp predicate in aux_id (0..11) for native M68k fb<pred>! */
            uint32_t pred = (uint32_t)(inst->op - PIR_OP_FCMP_OEQ);
            MInst fc = minst_make_3(MI_T2_FCMP_SET, fw, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b));
            fc.aux_id   = pred;
            emit(c, fc);
            break;
        }

        case PIR_OP_TRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            break;
        }

        case PIR_OP_ZEXT: {
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool low_dem = (c->val_demand_bytes && inst->results[0] < c->fn->values.len &&
                            c->val_demand_bytes[inst->results[0]] <= sw);
            if (low_dem || (sw < 4u && m68k_is_already_zext_subword(c, &inst->operands[0], sw))) {
                emit_copy(c, dst, src, 4u, loc);
            } else {
                emit_ext(c, dst, src, sw, false, loc);
            }
            break;
        }

        case PIR_OP_SEXT: {
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            bool low_dem = (c->val_demand_bytes && inst->results[0] < c->fn->values.len &&
                            c->val_demand_bytes[inst->results[0]] <= sw);
            if (low_dem) {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, 4u, loc);
                break;
            }
            if (sw < 4u && inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId diid = c->val_def_inst[m68k_resolve_val(c, inst->operands[0].u.val)];
                if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_LOAD &&
                    c->load_signed_ext && c->load_signed_ext[diid] &&
                    m68k_val_width(c->fn->insts.data[diid].ty) == sw) {
                    MVReg src = mat_op(c, &inst->operands[0], loc);
                    emit_copy(c, dst, src, 4u, loc);
                    break;
                }
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, sw, true, loc);
            break;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FCVT_F2F, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            break;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst cv = minst_make_2(MI_T2_FCVT_I2F, w, loc, mop_vreg_def(dst), mop_vreg_use(src));
            cv.is_signed = is_s;
            emit(c, cv);
            break;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s         = (inst->op == PIR_OP_FPTOSI);
            PirFptoiMode mode = pir_isel_fptoi_mode(inst->flags);
            uint8_t fw        = m68k_val_width(inst->operands[0].type);
            MVReg src         = mat_op(c, &inst->operands[0], loc);
            MInst cv          = minst_make(MI_T2_FCVT_F2I, fw, loc);
            cv.is_signed = is_s;
            cv.aux_width = w; /* target integer width 1/2/4 */
            cv.aux_id    = (mode == PIR_FPTOI_TRAP) ? 2u : (mode == PIR_FPTOI_SAT) ? 1u : 0u;
            cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            break;
        }

        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 4u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, w, loc);
            } else if (dst_fp && !src_fp) {
                emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
            break;
        }

        case PIR_OP_SELECT: {
            const PirOperand *cond_op = &inst->operands[0];
            const PirOperand *tv_op   = &inst->operands[1];
            const PirOperand *fv_op   = &inst->operands[2];
            if (c->is_fusion_root && c->is_fusion_root[iid] && cond_op->kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[cond_op->u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint32_t z = 1u;
                bool rhs_z = m68k_op_is_imm_val(c, &cmp->operands[1], &z) && z == 0u;
                cond_op = rhs_z ? &cmp->operands[0] : &cmp->operands[1];
                if (cmp->op == PIR_OP_CMP_EQ) {
                    const PirOperand *tmp = tv_op; tv_op = fv_op; fv_op = tmp;
                }
            }
            uint8_t cw = m68k_val_width(cond_op->type);
            MVReg cond = mat_ext(c, cond_op, cw, false, loc);
            MVReg tv   = mat_op(c, tv_op, loc);
            MVReg fv   = mat_op(c, fv_op, loc);
            emit(c, minst_make_4(pir_isel_is_fp_type(inst->ty) ? MI_T2_FSELECT : MI_T2_SELECT, w, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            break;
        }

        case PIR_OP_FENCE: {
            emit(c, minst_make(MI_T2_DMB, 4u, loc));
            break;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_ATOMIC_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr)));
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t sw = m68k_val_width(inst->operands[0].type);
            emit(c, minst_make_2(MI_T2_ATOMIC_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            break;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst rmw = minst_make_3(MI_T2_ATOMIC_RMW, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            break;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_op(c, &inst->operands[1], loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            MVReg r_old = c->val_vreg[inst->results[0]];
            MVReg r_ok  = c->val_vreg[inst->results[1]];
            MInst cas = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0] = mop_vreg_def(r_old);
            cas.ops[1] = mop_vreg_def(r_ok);
            cas.ops[2] = mop_vreg_use(ptr);
            cas.ops[3] = mop_vreg_use(exp);
            cas.ops[4] = mop_vreg_use(des);
            emit(c, cas);
            break;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            c->div_cache_len  = 0u;
            c->nz_checked_len = 0u;
            break;

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap)));
            break;
        }

        case PIR_OP_VA_END:
            break;

        case PIR_OP_VA_COPY: {
            MVReg d_ap = mat_op(c, &inst->operands[0], loc);
            MVReg s_ap = mat_op(c, &inst->operands[1], loc);
            MVReg cur  = new_gp(c);
            emit(c, minst_make_3(MI_T2_LD, 4u, loc, mop_vreg_def(cur), mop_vreg_use(s_ap), mop_imm(0)));
            emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(cur), mop_vreg_use(d_ap), mop_imm(0)));
            break;
        }

        case PIR_OP_VA_ARG: {
            MVReg ap  = mat_op(c, &inst->operands[0], loc);
            MVReg cur = new_gp(c);
            emit(c, minst_make_3(MI_T2_LD, 4u, loc, mop_vreg_def(cur), mop_vreg_use(ap), mop_imm(0)));

            int64_t step = (pir_isel_is_fp_type(inst->ty) && w == 8u) ? 8 : 4;
            MVReg nxt = new_gp(c);
            emit(c, minst_make_3(MI_T2_ADDI, 4u, loc, mop_vreg_def(nxt), mop_vreg_use(cur), mop_imm(step)));
            emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(nxt), mop_vreg_use(ap), mop_imm(0)));

            if (pir_isel_is_fp_type(inst->ty)) {
                emit(c, minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(cur), mop_imm(0)));
            } else {
                /* Big-endian 4-byte stack slot: i8/i16/i32/ptr all reside in low bits of 32-bit word. */
                emit(c, minst_make_3(MI_T2_LD, 4u, loc, mop_vreg_def(dst), mop_vreg_use(cur), mop_imm(0)));
            }
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            /* If this block is a self-loop with active SR, emit SR increments before the branch! */
            M68kLoopSR *lsr = (c->loop_sr && c->cur_pblk < c->fn->blocks.len &&
                               c->loop_sr[c->cur_pblk].active &&
                               c->loop_sr[c->cur_pblk].br_iid == iid)
                              ? &c->loop_sr[c->cur_pblk] : NULL;
            if (lsr) {
                for (uint32_t s = 0u; s < lsr->n_sr; ++s) {
                    M68kSREntry *e = &lsr->sr[s];
                    if (e->mul_inv == PIR_INVALID_ID) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(e->sr_next), mop_vreg_use(e->sr_vreg), mop_imm(e->const_stride)));
                    } else {
                        emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                            mop_vreg_def(e->sr_next), mop_vreg_use(e->sr_vreg), mop_vreg_use(e->stride_vreg)));
                    }
                }
                if (lsr->use_countdown) {
                    MInst dec = minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(lsr->rem_next), mop_vreg_use(lsr->rem_vreg), mop_imm(-1));
                    dec.aux_id = 1u; /* rem in [0, 0x7FFFFFFE] => rem - 1 never sets V flag */
                    emit(c, dec);
                }
            }

            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (lsr && lsr->use_countdown) {
                uint32_t back_mb = (lsr->back_edge_idx == 0u) ? t_mb : f_mb;
                uint32_t exit_mb = (lsr->back_edge_idx == 0u) ? f_mb : t_mb;
                emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                    mop_vreg_use(lsr->rem_next), mop_imm(0), mop_cond(MCOND_GT), mop_block(back_mb)));
                emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(exit_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, back_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, exit_mb);
                break;
            }

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    uint8_t cw = m68k_val_width(cmp->operands[0].type);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    const PirOperand *lhs_op = &cmp->operands[0];
                    const PirOperand *rhs_op = &cmp->operands[1];
                    if (rhs_op->kind != PIR_OPER_IMM_INT && lhs_op->kind == PIR_OPER_IMM_INT) {
                        lhs_op = &cmp->operands[1];
                        rhs_op = &cmp->operands[0];
                        cc = m68k_swap_cond(cc);
                    }
                    MVReg lhs = mat_ext(c, lhs_op, cw, is_s, loc);
                    if (rhs_op->kind == PIR_OPER_IMM_INT) {
                        uint32_t imm = m68k_extend_imm_u32(pir_isel_eval_imm_u32(rhs_op), cw, is_s);
                        if (imm == 0u && (cc == MCOND_EQ || cc == MCOND_NE)) {
                            emit(c, minst_make_2(cc == MCOND_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                4u, loc, mop_vreg_use(lhs), mop_block(t_mb)));
                        } else {
                            emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm),
                                mop_cond(cc), mop_block(t_mb)));
                        }
                    } else {
                        MVReg rhs = mat_ext(c, rhs_op, cw, is_s, loc);
                        emit(c, minst_make_4(MI_T2_BC, 4u, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_mb)));
                    }
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    uint8_t fw = m68k_val_width(cmp->operands[0].type);
                    MVReg a = mat_op(c, &cmp->operands[0], loc);
                    MVReg b = mat_op(c, &cmp->operands[1], loc);
                    MInst fbc = minst_make_3(MI_T2_FBC, fw, loc,
                        mop_vreg_use(a), mop_vreg_use(b), mop_block(t_mb));
                    fbc.aux_id = (uint32_t)(cmp->op - PIR_OP_FCMP_OEQ);
                    emit(c, fbc);
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
            }

            uint8_t cw = m68k_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            emit(c, minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_vreg_use(cond), mop_block(t_mb)));
            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw = m68k_val_width(inst->operands[0].type);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;
            PirSwitchPlan plan = pir_isel_plan_switch(inst, true, 1025u, 2u, 16u);
            MVReg val = mat_ext(c, &inst->operands[0], cw, plan.use_jtable ? plan.use_signed : false, loc);

            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);

                MVReg idx = new_gp(c);
                if (plan.min_val == 0) {
                    emit_copy(c, idx, val, 4u, loc);
                } else {
                    emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                }
                emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                    mop_vreg_use(idx), mop_imm((int64_t)(int32_t)plan.span),
                    mop_cond(MCOND_CS), mop_block(def_mb)));

                emit(c, minst_make_2(MI_T2_SWITCH_TBL, 4u, loc, mop_vreg_use(idx), mop_jtable(jtid)));

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[e]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t tgt_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    uint32_t kv = (uint32_t)pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                    if (kv == 0u) {
                        emit(c, minst_make_2(MI_T2_BR_Z, 4u, loc, mop_vreg_use(val), mop_block(tgt_mb)));
                    } else {
                        emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                            mop_vreg_use(val), mop_imm((int64_t)(int32_t)kv),
                            mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                /* Load big-endian i64 return into %d0 (hi at +0) and %d1 (lo at +4). */
                MVReg r0 = new_gp(c);
                MVReg r1 = new_gp(c);
                emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                    mop_vreg_def(r0), mop_vreg_use(c->multi_ret_vreg), mop_imm(0)));
                emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                    mop_vreg_def(r1), mop_vreg_use(c->multi_ret_vreg), mop_imm(4)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(M68K_D0), mop_vreg_use(r0)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(M68K_D1), mop_vreg_use(r1)));
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                if (pir_isel_is_fp_type(rty)) {
                    MVReg v = mat_op(c, &inst->operands[0], loc);
                    uint8_t fw = m68k_val_width(rty);
                    emit(c, minst_make_2(MI_COPY, fw, loc, mop_preg_def(M68K_FP(0u)), mop_vreg_use(v)));
                } else {
                    uint8_t rw = m68k_val_width(rty);
                    bool sext = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                    MVReg v = (rw < 4u) ? mat_ext(c, &inst->operands[0], rw, sext, loc)
                                        : mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(M68K_D0), mop_vreg_use(v)));
                }
            }
            emit(c, minst_make(MI_T2_RET, 4u, loc));
            break;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            break;

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP:
            emit(c, minst_make(MI_T2_TRAP, 4u, loc));
            break;

        /* Legalized / HIR / optional opcodes (never reach LIR on M68k) */
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "m68k backend: unexpected non-LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            break;
    }
}

/* =========================================================================
 * Public Entry Point: Function Instruction Selection
 * ========================================================================= */

static void m68k_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) {
        *out_rc = MREG_CLASS_GP; *out_bytes = 0u;
    } else if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = m68k_val_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 4u;
    }
}

bool pir_m68k_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    mfunc_init(mf, fn, fn_index, target);
    M68kISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod            = mod;
    c.fn             = fn;
    c.target         = target;
    c.mf             = mf;
    c.diag           = diag;
    c.ok             = true;
    c.multi_ret_vreg = MVREG_NONE;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(mf, fn, m68k_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 4u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;
    c.blk_rpo_pos = (uint32_t *)malloc(((size_t)fn->blocks.len + 1u) * sizeof(uint32_t));
    if (!c.blk_rpo_pos) abort();
    for (uint32_t b = 0u; b <= fn->blocks.len; ++b) c.blk_rpo_pos[b] = UINT32_MAX;
    for (uint32_t r = 0u; r < maps.rpo_len; ++r) c.blk_rpo_pos[maps.blk_order[r]] = r;
    m68k_analyze_fusion(&c);

    /* 3. Lower incoming arguments in entry block (all args on 4-byte aligned stack). */
    c.cur_mblk = c.blk_map[0];
    c.cur_pblk = 0u;
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_p = is_multi_ret ? 1u : 0u;

    if (is_multi_ret && fn->param_count >= 1u) {
        /* Multi-reg return: param 0 is a local 8-byte buffer in our frame! */
        uint32_t slot = mfunc_add_slot(mf, 8u, 4u, false);
        MVReg bv = c.val_vreg[fn->params[0].val_id];
        emit(&c, minst_make_3(MI_FRAME_ADDR, 4u, 0u, mop_vreg_def(bv), mop_slot(slot), mop_imm(0)));
        c.multi_ret_vreg = bv;
    }

    uint32_t nparams = (fn->param_count > first_p) ? (fn->param_count - first_p) : 0u;
    uint8_t  *pw   = nparams ? (uint8_t *)calloc(nparams, sizeof(uint8_t)) : NULL;
    bool     *pfp  = nparams ? (bool *)calloc(nparams, sizeof(bool)) : NULL;
    uint64_t *pbv  = nparams ? (uint64_t *)calloc(nparams, sizeof(uint64_t)) : NULL;
    int64_t  *poff = nparams ? (int64_t *)calloc(nparams, sizeof(int64_t)) : NULL;
    if (nparams && (!pw || !pfp || !pbv || !poff)) abort();

    for (uint32_t i = 0u; i < nparams; ++i) {
        const PirParamDecl *pd = &fn->params[first_p + i];
        pw[i]  = m68k_val_width(pd->type);
        pfp[i] = pir_isel_is_fp_type(pd->type);
        pbv[i] = pd->abi_byval_size;
    }
    uint64_t fixed_stk = m68k_plan_stack_args(nparams, nparams, false, pw, pfp, pbv, NULL, poff, NULL);
    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = 0u;
    mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

    for (uint32_t i = 0u; i < nparams; ++i) {
        const PirParamDecl *pd = &fn->params[first_p + i];
        MVReg pv = c.val_vreg[pd->val_id];
        if (pbv[i] > 0u) {
            /* Inline byval parameter: take address of caller's stack slot via MI_INARG_ADDR. */
            emit(&c, minst_make_2(MI_INARG_ADDR, 4u, 0u, mop_vreg_def(pv), mop_imm(poff[i])));
        } else {
            uint8_t lw = pfp[i] ? pw[i] : 4u;
            emit(&c, minst_make_2(MI_LOAD_INARG, lw, 0u, mop_vreg_def(pv), mop_imm(poff[i])));
        }
    }

    free(pw);
    free(pfp);
    free(pbv);
    free(poff);

    /* 4. Emit MIR instructions for all reachable blocks in RPO order. */
    for (uint32_t r = 0u; r < maps.rpo_len && c.ok; ++r) {
        uint32_t pb = maps.blk_order[r];
        c.cur_pblk       = pb;
        c.cur_mblk       = c.blk_map[pb];
        c.div_cache_len  = 0u;
        c.nz_checked_len = 0u;
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    free(c.blk_rpo_pos);
    free(c.val_def_inst);
    free(c.val_def_blk);
    free(c.val_uses);
    free(c.val_demand_bytes);
    free(c.val_zext_known);
    free(c.val_nonneg);
    free(c.val_alias);
    free(c.inst_fused);
    free(c.is_fusion_root);
    free(c.load_signed_ext);
    free(c.loop_sr);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}
