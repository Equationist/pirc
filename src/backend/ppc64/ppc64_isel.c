/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PowerPC 64-bit Little-Endian (ELFv2 / POWER8) Instruction Selection (LIR -> MIR).
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;
    MVReg               *val_vreg;
    uint32_t            *alloca_slot;
    uint32_t            *block_map;
    uint32_t             cur_mblk;
    uint32_t             cur_loc;
    bool                 has_multi_ret;
    MVReg                multi_ret_ptr;
    uint32_t             fp_tmp_slot; /* 8B stack slot for f32<->i32 bitcast */
} P64Isel;

static bool is_fp_type(PirType t) {
    return t.kind == PIR_TYPE_SCALAR &&
           (t.u.scalar == PIR_SCALAR_F32 || t.u.scalar == PIR_SCALAR_F64);
}

static uint8_t type_width(PirType t) {
    if (t.kind != PIR_TYPE_SCALAR) return 8u;
    switch (t.u.scalar) {
        case PIR_SCALAR_VOID:   return 0u;
        case PIR_SCALAR_I8:     return 1u;
        case PIR_SCALAR_I16:    return 2u;
        case PIR_SCALAR_I32:    return 4u;
        case PIR_SCALAR_I64:    return 8u;
        case PIR_SCALAR_PTR:    return 8u;
        case PIR_SCALAR_F32:    return 4u;
        case PIR_SCALAR_F64:    return 8u;
        case PIR_SCALAR_I128:   return 16u;
        case PIR_SCALAR_VALIST: return 8u;
    }
    return 8u;
}

static uint8_t reg_width(PirType t) {
    uint8_t w = type_width(t);
    if (is_fp_type(t)) return w;
    return (w >= 8u) ? 8u : 4u;
}

static uint64_t eval_imm_u64(const PirOperand *op) {
    uint64_t v = op->u.imm_int.lo;
    if (op->u.imm_int.is_negative) v = UINT64_C(0) - v;
    return v;
}

static MBlock *cur_blk(P64Isel *is) {
    return &is->mf->blocks.data[is->cur_mblk];
}

static void emit(P64Isel *is, MInst ins) {
    ins.loc_idx = is->cur_loc;
    mblock_push(cur_blk(is), ins);
}

static uint32_t new_mblock(P64Isel *is) {
    return mfunc_new_block(is->mf, NULL);
}

static MVReg new_gp(P64Isel *is, uint8_t width) {
    return mfunc_new_vreg(is->mf, MREG_CLASS_GP, (width >= 8u) ? 8u : 4u);
}

static MVReg new_fp(P64Isel *is, uint8_t width) {
    return mfunc_new_vreg(is->mf, MREG_CLASS_FP, width == 4u ? 4u : 8u);
}

static uint32_t ensure_fp_tmp_slot(P64Isel *is) {
    if (is->fp_tmp_slot == UINT32_MAX) {
        is->fp_tmp_slot = mfunc_add_slot(is->mf, 8u, 8u, false);
    }
    return is->fp_tmp_slot;
}

static void emit_li(P64Isel *is, MVReg dst, int64_t imm, uint8_t width) {
    MInst m = minst_make(MI_PPC_LI, width, is->cur_loc);
    m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_imm(imm);
    emit(is, m);
}

static void emit_copy_v(P64Isel *is, MVReg dst, MVReg src, uint8_t width) {
    MInst m = minst_make(MI_COPY, width, is->cur_loc);
    m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_vreg_use(src);
    emit(is, m);
}

static void emit_copy_to_preg(P64Isel *is, MPReg dst, MVReg src, uint8_t width) {
    MInst m = minst_make(MI_COPY, width, is->cur_loc);
    m.op_count = 2u; m.ops[0] = mop_preg_def(dst); m.ops[1] = mop_vreg_use(src);
    emit(is, m);
}

static void emit_copy_from_preg(P64Isel *is, MVReg dst, MPReg src, uint8_t width) {
    MInst m = minst_make(MI_COPY, width, is->cur_loc);
    m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_preg_use(src);
    emit(is, m);
}

static void emit_rr(P64Isel *is, MOpcode op, MVReg dst, MVReg a, MVReg b, uint8_t width) {
    MInst m = minst_make(op, width, is->cur_loc);
    m.op_count = 3u;
    m.ops[0] = mop_vreg_def(dst);
    m.ops[1] = mop_vreg_use(a);
    m.ops[2] = mop_vreg_use(b);
    emit(is, m);
}

static void emit_ri(P64Isel *is, MOpcode op, MVReg dst, MVReg a, int64_t imm, uint8_t width) {
    MInst m = minst_make(op, width, is->cur_loc);
    m.op_count = 3u;
    m.ops[0] = mop_vreg_def(dst);
    m.ops[1] = mop_vreg_use(a);
    m.ops[2] = mop_imm(imm);
    emit(is, m);
}

static void emit_uop(P64Isel *is, MOpcode op, MVReg dst, MVReg src, uint8_t width, uint32_t aux) {
    MInst m = minst_make(op, width, is->cur_loc);
    m.aux_id = aux;
    m.op_count = 2u;
    m.ops[0] = mop_vreg_def(dst);
    m.ops[1] = mop_vreg_use(src);
    emit(is, m);
}

static void emit_b(P64Isel *is, uint32_t mblk) {
    mfunc_add_edge(is->mf, is->cur_mblk, mblk);
    MInst m = minst_make(MI_PPC_B, 8u, is->cur_loc);
    m.op_count = 1u; m.ops[0] = mop_block(mblk);
    emit(is, m);
}

static void emit_bc(P64Isel *is, MCond c, uint32_t mblk) {
    mfunc_add_edge(is->mf, is->cur_mblk, mblk);
    MInst m = minst_make(MI_PPC_BC, 8u, is->cur_loc);
    m.op_count = 2u; m.ops[0] = mop_cond(c); m.ops[1] = mop_block(mblk);
    emit(is, m);
}

static void emit_trap(P64Isel *is) {
    MInst m = minst_make(MI_PPC_TRAP, 4u, is->cur_loc);
    m.op_count = 0u;
    emit(is, m);
}

static void emit_mask_u(P64Isel *is, MVReg dst, MVReg src, uint8_t width) {
    if (width == 1u) {
        emit_ri(is, MI_PPC_ANDI, dst, src, 0xFF, 8u);
    } else if (width == 2u) {
        emit_ri(is, MI_PPC_ANDI, dst, src, 0xFFFF, 8u);
    } else if (width == 4u) {
        emit_uop(is, MI_PPC_EXTSB, dst, src, 8u, 1u); /* clrldi dst, src, 32 */
    } else {
        emit_copy_v(is, dst, src, 8u);
    }
}

static void emit_sext(P64Isel *is, MVReg dst, MVReg src, uint8_t width) {
    if (width == 1u) {
        emit_uop(is, MI_PPC_EXTSB, dst, src, 8u, 0u);
    } else if (width == 2u) {
        emit_uop(is, MI_PPC_EXTSH, dst, src, 4u, 0u);
    } else if (width == 4u) {
        emit_uop(is, MI_PPC_EXTSH, dst, src, 8u, 0u); /* extsw */
    } else {
        emit_copy_v(is, dst, src, 8u);
    }
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls, bool *out_use_got) {
    *out_is_func = false;
    *out_is_tls  = false;
    *out_use_got = false;
    if (!name) return;
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->name && strcmp(g->name, name) == 0) {
            *out_is_tls  = (g->seg == PIR_GSEG_TLS);
            *out_use_got = (g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK);
            return;
        }
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (f->name && strcmp(f->name, name) == 0) {
            *out_is_func = true;
            *out_use_got = (f->linkage == PIR_LINK_EXTERN || f->linkage == PIR_LINK_WEAK);
            return;
        }
    }
    *out_use_got = true;
}

static void emit_sym_addr(P64Isel *is, MVReg dst, const char *name, int64_t offset) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(is->mod, name, &is_func, &is_tls, &use_got);

    MVReg base = (offset != 0) ? new_gp(is, 8u) : dst;
    MInst a = minst_make(is_tls ? MI_PPC_TLS_ADDR : MI_PPC_SYM_ADDR, 8u, is->cur_loc);
    a.op_count = 2u;
    a.ops[0]   = mop_vreg_def(base);
    a.ops[1]   = mop_sym(name, 0, is_func, is_tls, use_got);
    emit(is, a);

    if (offset != 0) {
        if (offset >= -32768 && offset <= 32767) {
            emit_ri(is, MI_PPC_ADDI, dst, base, offset, 8u);
        } else {
            MVReg off_r = new_gp(is, 8u);
            emit_li(is, off_r, offset, 8u);
            emit_rr(is, MI_PPC_ADD, dst, base, off_r, 8u);
        }
    }
}

static MVReg mat_op(P64Isel *is, const PirOperand *op, PirType hint_ty) {
    PirType ty = (op->type.kind != PIR_TYPE_SCALAR || op->type.u.scalar != PIR_SCALAR_VOID)
                 ? op->type : hint_ty;
    switch (op->kind) {
        case PIR_OPER_VAL:
            return is->val_vreg[op->u.val];

        case PIR_OPER_IMM_INT: {
            uint64_t u = eval_imm_u64(op);
            int64_t sv = (int64_t)u;
            uint8_t w = type_width(ty);
            if (w == 1u)      sv = (int8_t)sv;
            else if (w == 2u) sv = (int16_t)sv;
            else if (w == 4u) sv = (int32_t)sv;
            MVReg r = new_gp(is, reg_width(ty));
            emit_li(is, r, sv, 8u);
            return r;
        }

        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
            MVReg r = new_fp(is, w);
            uint64_t bits;
            if (w == 4u) {
                if (op->u.imm_float.has_f32_bits) {
                    bits = (uint64_t)op->u.imm_float.f32_bits;
                } else {
                    bits = (uint64_t)(uint32_t)(op->u.imm_float.bits & 0xFFFFFFFFu);
                }
            } else {
                bits = op->u.imm_float.bits;
            }
            MInst ld = minst_make(MI_PPC_LOAD_IMM_FP, w, is->cur_loc);
            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(r); ld.ops[1] = mop_imm((int64_t)bits);
            emit(is, ld);
            return r;
        }

        case PIR_OPER_SYM: {
            MVReg r = new_gp(is, 8u);
            emit_sym_addr(is, r, op->u.sym.name, op->u.sym.offset);
            return r;
        }

        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            abort();
    }
    abort();
}

static void emit_load_mem(P64Isel *is, MVReg dst, MVReg base, int64_t off,
                          uint8_t width, bool is_fp, bool is_signed) {
    bool imm_ok = (off >= -32768 && off <= 32767) &&
                  (is_fp || (width != 8u && !(width == 4u && is_signed)) || ((off & 3) == 0));
    MVReg breg = base;
    int64_t doff = off;
    if (!imm_ok) {
        MVReg tmp = new_gp(is, 8u);
        if (off >= -32768 && off <= 32767) {
            emit_ri(is, MI_PPC_ADDI, tmp, base, off, 8u);
        } else {
            MVReg ov = new_gp(is, 8u);
            emit_li(is, ov, off, 8u);
            emit_rr(is, MI_PPC_ADD, tmp, base, ov, 8u);
        }
        breg = tmp;
        doff = 0;
    }
    MInst ld = minst_make(is_fp ? MI_PPC_FLD : MI_PPC_LD, width, is->cur_loc);
    ld.is_signed = is_signed;
    ld.op_count = 3u;
    ld.ops[0] = mop_vreg_def(dst);
    ld.ops[1] = mop_vreg_use(breg);
    ld.ops[2] = mop_imm(doff);
    emit(is, ld);
}

static void emit_store_mem(P64Isel *is, MVReg val, MVReg base, int64_t off,
                           uint8_t width, bool is_fp) {
    bool imm_ok = (off >= -32768 && off <= 32767) &&
                  (is_fp || width != 8u || ((off & 3) == 0));
    MVReg breg = base;
    int64_t doff = off;
    if (!imm_ok) {
        MVReg tmp = new_gp(is, 8u);
        if (off >= -32768 && off <= 32767) {
            emit_ri(is, MI_PPC_ADDI, tmp, base, off, 8u);
        } else {
            MVReg ov = new_gp(is, 8u);
            emit_li(is, ov, off, 8u);
            emit_rr(is, MI_PPC_ADD, tmp, base, ov, 8u);
        }
        breg = tmp;
        doff = 0;
    }
    MInst st = minst_make(is_fp ? MI_PPC_FST : MI_PPC_ST, width, is->cur_loc);
    st.op_count = 3u;
    st.ops[0] = mop_vreg_use(val);
    st.ops[1] = mop_vreg_use(breg);
    st.ops[2] = mop_imm(doff);
    emit(is, st);
}

static void emit_memcpy_inline(P64Isel *is, MVReg dst, MVReg src, uint64_t sz) {
    uint64_t off = 0u;
    while (off < sz) {
        uint8_t step = (sz - off >= 8u) ? 8u
                     : (sz - off >= 4u) ? 4u
                     : (sz - off >= 2u) ? 2u : 1u;
        MVReg tmp = new_gp(is, 8u);
        emit_load_mem(is, tmp, src, (int64_t)off, step, false, false);
        emit_store_mem(is, tmp, dst, (int64_t)off, step, false);
        off += step;
    }
}

static void emit_memset_inline(P64Isel *is, MVReg dst, MVReg byte_v, uint64_t sz) {
    if (sz == 0u) return;
    MVReg b = new_gp(is, 8u);
    emit_ri(is, MI_PPC_ANDI, b, byte_v, 0xFF, 8u);
    MVReg w8 = b;
    if (sz >= 8u) {
        MVReg t1 = new_gp(is, 8u);
        MVReg t2 = new_gp(is, 8u);
        MVReg t3 = new_gp(is, 8u);
        MVReg t4 = new_gp(is, 8u);
        MVReg t5 = new_gp(is, 8u);
        MVReg t6 = new_gp(is, 8u);
        emit_ri(is, MI_PPC_SLWI, t1, b, 8, 8u);
        emit_rr(is, MI_PPC_OR,   t2, b, t1, 8u);
        emit_ri(is, MI_PPC_SLWI, t3, t2, 16, 8u);
        emit_rr(is, MI_PPC_OR,   t4, t2, t3, 8u);
        emit_ri(is, MI_PPC_SLWI, t5, t4, 32, 8u);
        emit_rr(is, MI_PPC_OR,   t6, t4, t5, 8u);
        w8 = t6;
    }
    uint64_t off = 0u;
    while (off < sz) {
        if (sz - off >= 8u) {
            emit_store_mem(is, w8, dst, (int64_t)off, 8u, false);
            off += 8u;
        } else {
            emit_store_mem(is, b, dst, (int64_t)off, 1u, false);
            off += 1u;
        }
    }
}

static void emit_libcall_3(P64Isel *is, const char *name, MVReg a0, MVReg a1, MVReg a2) {
    is->mf->has_calls = true;
    if (is->mf->max_out_args_bytes < 64u) is->mf->max_out_args_bytes = 64u;
    if (is->mf->has_alloca_dyn) {
        MInst adj = minst_make(MI_CALL_ADJ_DOWN, 8u, is->cur_loc);
        adj.op_count = 1u; adj.ops[0] = mop_imm(64);
        emit(is, adj);
    }
    emit_copy_to_preg(is, PPC_R3, a0, 8u);
    emit_copy_to_preg(is, PPC_R4, a1, 8u);
    emit_copy_to_preg(is, PPC_R5, a2, 8u);
    MInst call = minst_make(MI_PPC_CALL, 8u, is->cur_loc);
    call.is_call = true;
    call.op_count = 1u; call.ops[0] = mop_sym(name, 0, true, false, false);
    emit(is, call);
    if (is->mf->has_alloca_dyn) {
        MInst adj = minst_make(MI_CALL_ADJ_UP, 8u, is->cur_loc);
        adj.op_count = 1u; adj.ops[0] = mop_imm(64);
        emit(is, adj);
    }
}

static void emit_int_cmp(P64Isel *is, MVReg lhs, MVReg rhs, uint8_t width, bool is_unsigned) {
    if (width == 1u || width == 2u) {
        MVReg a = new_gp(is, 8u);
        MVReg b = new_gp(is, 8u);
        if (is_unsigned) {
            emit_mask_u(is, a, lhs, width);
            emit_mask_u(is, b, rhs, width);
        } else {
            emit_sext(is, a, lhs, width);
            emit_sext(is, b, rhs, width);
        }
        MInst c = minst_make(is_unsigned ? MI_PPC_CMPLW : MI_PPC_CMPW, 8u, is->cur_loc);
        c.op_count = 2u; c.ops[0] = mop_vreg_use(a); c.ops[1] = mop_vreg_use(b);
        emit(is, c);
        return;
    }
    MInst c = minst_make(is_unsigned ? MI_PPC_CMPLW : MI_PPC_CMPW, (width == 8u) ? 8u : 4u, is->cur_loc);
    c.op_count = 2u; c.ops[0] = mop_vreg_use(lhs); c.ops[1] = mop_vreg_use(rhs);
    emit(is, c);
}

static void emit_setcc(P64Isel *is, MVReg dst, MCond cond) {
    MInst s = minst_make(MI_PPC_SETCC, 4u, is->cur_loc);
    s.op_count = 2u; s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_cond(cond);
    emit(is, s);
}

static void emit_fcmp_set(P64Isel *is, PirOpcode op, MVReg dst, MVReg lhs, MVReg rhs) {
    MInst cmp = minst_make(MI_PPC_FCMPU, 8u, is->cur_loc);
    cmp.op_count = 2u; cmp.ops[0] = mop_vreg_use(lhs); cmp.ops[1] = mop_vreg_use(rhs);
    emit(is, cmp);

    if (op == PIR_OP_FCMP_OEQ)      { emit_setcc(is, dst, MCOND_EQ); return; }
    if (op == PIR_OP_FCMP_OLT)      { emit_setcc(is, dst, MCOND_LT); return; }
    if (op == PIR_OP_FCMP_OGT)      { emit_setcc(is, dst, MCOND_GT); return; }
    if (op == PIR_OP_FCMP_UNE)      { emit_setcc(is, dst, MCOND_NE); return; }
    if (op == PIR_OP_FCMP_UGE)      { emit_setcc(is, dst, MCOND_GE); return; }
    if (op == PIR_OP_FCMP_ULE)      { emit_setcc(is, dst, MCOND_LE); return; }
    if (op == PIR_OP_FCMP_ONE) {
        MVReg neq = new_gp(is, 4u);
        MVReg ord = new_gp(is, 4u);
        emit_setcc(is, neq, MCOND_NE);
        emit_setcc(is, ord, MCOND_VC);
        emit_rr(is, MI_PPC_AND, dst, neq, ord, 4u);
        return;
    }
    if (op == PIR_OP_FCMP_OLE) {
        MVReg lt = new_gp(is, 4u);
        MVReg eq = new_gp(is, 4u);
        emit_setcc(is, lt, MCOND_LT);
        emit_setcc(is, eq, MCOND_EQ);
        emit_rr(is, MI_PPC_OR, dst, lt, eq, 4u);
        return;
    }
    if (op == PIR_OP_FCMP_OGE) {
        MVReg gt = new_gp(is, 4u);
        MVReg eq = new_gp(is, 4u);
        emit_setcc(is, gt, MCOND_GT);
        emit_setcc(is, eq, MCOND_EQ);
        emit_rr(is, MI_PPC_OR, dst, gt, eq, 4u);
        return;
    }
    if (op == PIR_OP_FCMP_UEQ) {
        MVReg eq = new_gp(is, 4u);
        MVReg un = new_gp(is, 4u);
        emit_setcc(is, eq, MCOND_EQ);
        emit_setcc(is, un, MCOND_VS);
        emit_rr(is, MI_PPC_OR, dst, eq, un, 4u);
        return;
    }
    if (op == PIR_OP_FCMP_ULT) {
        MVReg lt = new_gp(is, 4u);
        MVReg un = new_gp(is, 4u);
        emit_setcc(is, lt, MCOND_LT);
        emit_setcc(is, un, MCOND_VS);
        emit_rr(is, MI_PPC_OR, dst, lt, un, 4u);
        return;
    }
    if (op == PIR_OP_FCMP_UGT) {
        MVReg gt = new_gp(is, 4u);
        MVReg un = new_gp(is, 4u);
        emit_setcc(is, gt, MCOND_GT);
        emit_setcc(is, un, MCOND_VS);
        emit_rr(is, MI_PPC_OR, dst, gt, un, 4u);
        return;
    }
    emit_li(is, dst, 0, 4u);
}

static void emit_fptoi(P64Isel *is, MVReg dst, MVReg src, uint8_t dst_w, bool is_signed,
                       bool is_sat, bool is_trap) {
    MVReg res = new_gp(is, 8u);
    uint32_t b_nan  = new_mblock(is);
    uint32_t b_ord  = new_mblock(is);
    uint32_t b_done = new_mblock(is);

    MInst cmp_nan = minst_make(MI_PPC_FCMPU, 8u, is->cur_loc);
    cmp_nan.op_count = 2u; cmp_nan.ops[0] = mop_vreg_use(src); cmp_nan.ops[1] = mop_vreg_use(src);
    emit(is, cmp_nan);
    emit_bc(is, MCOND_VS, b_nan);
    emit_b(is, b_ord);

    is->cur_mblk = b_nan;
    if (is_trap) {
        emit_trap(is);
    } else {
        emit_li(is, res, 0, 8u);
        emit_b(is, b_done);
    }

    is->cur_mblk = b_ord;
    if (is_trap) {
        double min_d, max_excl_d;
        if (is_signed) {
            if (dst_w == 1u)      { min_d = -128.0;                 max_excl_d = 128.0; }
            else if (dst_w == 2u) { min_d = -32768.0;               max_excl_d = 32768.0; }
            else if (dst_w == 4u) { min_d = -2147483648.0;          max_excl_d = 2147483648.0; }
            else                  { min_d = -9223372036854775808.0; max_excl_d = 9223372036854775808.0; }
        } else {
            min_d = 0.0;
            if (dst_w == 1u)      max_excl_d = 256.0;
            else if (dst_w == 2u) max_excl_d = 65536.0;
            else if (dst_w == 4u) max_excl_d = 4294967296.0;
            else                  max_excl_d = 18446744073709551616.0;
        }
        double lo_excl = is_signed ? (dst_w == 8u ? -9223372036854775808.0 : (min_d - 1.0)) : -1.0;
        uint64_t lo_bits = 0u, hi_bits = 0u;
        memcpy(&lo_bits, &lo_excl, 8u);
        memcpy(&hi_bits, &max_excl_d, 8u);

        MVReg flo = new_fp(is, 8u);
        MInst llo = minst_make(MI_PPC_LOAD_IMM_FP, 8u, is->cur_loc);
        llo.op_count = 2u; llo.ops[0] = mop_vreg_def(flo); llo.ops[1] = mop_imm((int64_t)lo_bits);
        emit(is, llo);

        MVReg fhi = new_fp(is, 8u);
        MInst lhi = minst_make(MI_PPC_LOAD_IMM_FP, 8u, is->cur_loc);
        lhi.op_count = 2u; lhi.ops[0] = mop_vreg_def(fhi); lhi.ops[1] = mop_imm((int64_t)hi_bits);
        emit(is, lhi);

        uint32_t b_trap = new_mblock(is);
        uint32_t b_chk2 = new_mblock(is);
        uint32_t b_conv = new_mblock(is);

        MInst c1 = minst_make(MI_PPC_FCMPU, 8u, is->cur_loc);
        c1.op_count = 2u; c1.ops[0] = mop_vreg_use(src); c1.ops[1] = mop_vreg_use(flo);
        emit(is, c1);
        emit_bc(is, (is_signed && dst_w == 8u) ? MCOND_LT : MCOND_LE, b_trap);
        emit_b(is, b_chk2);

        is->cur_mblk = b_chk2;
        MInst c2 = minst_make(MI_PPC_FCMPU, 8u, is->cur_loc);
        c2.op_count = 2u; c2.ops[0] = mop_vreg_use(src); c2.ops[1] = mop_vreg_use(fhi);
        emit(is, c2);
        emit_bc(is, MCOND_GE, b_trap);
        emit_b(is, b_conv);

        is->cur_mblk = b_trap;
        emit_trap(is);

        is->cur_mblk = b_conv;
    }

    MVReg ftmp = new_fp(is, 8u);
    emit_uop(is, MI_PPC_FCTIWZ, ftmp, src, 8u, is_signed ? 4u : 5u);
    emit_uop(is, MI_PPC_FCTIWZ, res, ftmp, 8u, 7u);

    if (is_sat && dst_w < 8u) {
        int64_t lo_i = is_signed ? -(INT64_C(1) << (dst_w * 8u - 1u)) : 0;
        int64_t hi_i = is_signed ? ((INT64_C(1) << (dst_w * 8u - 1u)) - 1)
                                 : ((INT64_C(1) << (dst_w * 8u)) - 1);
        MVReg vlo = new_gp(is, 8u);
        MVReg vhi = new_gp(is, 8u);
        emit_li(is, vlo, lo_i, 8u);
        emit_li(is, vhi, hi_i, 8u);

        uint32_t b_cl_lo = new_mblock(is);
        uint32_t b_ck_hi = new_mblock(is);
        uint32_t b_cl_hi = new_mblock(is);

        if (is_signed) {
            emit_int_cmp(is, res, vlo, 8u, false);
            emit_bc(is, MCOND_LT, b_cl_lo);
            emit_b(is, b_ck_hi);
            is->cur_mblk = b_cl_lo;
            emit_copy_v(is, res, vlo, 8u);
            emit_b(is, b_done);
        } else {
            emit_b(is, b_ck_hi);
        }

        is->cur_mblk = b_ck_hi;
        emit_int_cmp(is, res, vhi, 8u, !is_signed);
        emit_bc(is, MCOND_GT, b_cl_hi);
        emit_b(is, b_done);

        is->cur_mblk = b_cl_hi;
        emit_copy_v(is, res, vhi, 8u);
        emit_b(is, b_done);
    } else {
        emit_b(is, b_done);
    }

    is->cur_mblk = b_done;
    emit_copy_v(is, dst, res, (dst_w == 8u) ? 8u : 4u);
}

static void emit_itofp(P64Isel *is, MVReg dst, MVReg src, uint8_t src_w, uint8_t dst_w, bool is_signed) {
    MVReg ext = new_gp(is, 8u);
    if (is_signed) emit_sext(is, ext, src, src_w);
    else           emit_mask_u(is, ext, src, src_w);
    MVReg ftmp = new_fp(is, 8u);
    emit_uop(is, MI_PPC_FCTIWZ, ftmp, ext, 8u, 6u);
    uint32_t aux = is_signed ? ((dst_w == 4u) ? 1u : 0u) : ((dst_w == 4u) ? 3u : 2u);
    emit_uop(is, MI_PPC_FCTIWZ, dst, ftmp, dst_w, aux);
}

static void emit_div_rem(P64Isel *is, PirOpcode op, MVReg dst, MVReg lhs, MVReg rhs,
                         uint8_t width, uint32_t flags) {
    bool is_signed = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem    = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    bool do_trap   = (flags & PIR_FLAG_TRAP) != 0u;
    bool do_wrap   = (flags & PIR_FLAG_WRAP) != 0u;

    MVReg a = new_gp(is, 8u);
    MVReg b = new_gp(is, 8u);
    if (is_signed) {
        emit_sext(is, a, lhs, width);
        emit_sext(is, b, rhs, width);
    } else {
        emit_mask_u(is, a, lhs, width);
        emit_mask_u(is, b, rhs, width);
    }

    uint8_t op_w = (width == 8u) ? 8u : 4u;
    MVReg res = new_gp(is, 8u);

    if (do_trap) {
        uint32_t b_trap = new_mblock(is);
        uint32_t b_nz   = new_mblock(is);
        MInst cz = minst_make(MI_PPC_CMPWI, op_w, is->cur_loc);
        cz.op_count = 2u; cz.ops[0] = mop_vreg_use(b); cz.ops[1] = mop_imm(0);
        emit(is, cz);
        emit_bc(is, MCOND_EQ, b_trap);
        emit_b(is, b_nz);

        is->cur_mblk = b_trap;
        emit_trap(is);

        is->cur_mblk = b_nz;
    }

    if (is_signed && (do_trap || do_wrap)) {
        int64_t min_v = (width == 1u) ? -128 : (width == 2u) ? -32768
                      : (width == 4u) ? -2147483648LL : (-9223372036854775807LL - 1LL);
        uint32_t b_m1   = new_mblock(is);
        uint32_t b_ovf  = new_mblock(is);
        uint32_t b_norm = new_mblock(is);
        uint32_t b_done = new_mblock(is);

        MInst cm1 = minst_make(MI_PPC_CMPWI, op_w, is->cur_loc);
        cm1.op_count = 2u; cm1.ops[0] = mop_vreg_use(b); cm1.ops[1] = mop_imm(-1);
        emit(is, cm1);
        emit_bc(is, MCOND_EQ, b_m1);
        emit_b(is, b_norm);

        is->cur_mblk = b_m1;
        MVReg vmin = new_gp(is, 8u);
        emit_li(is, vmin, min_v, 8u);
        emit_int_cmp(is, a, vmin, op_w, false);
        emit_bc(is, MCOND_EQ, b_ovf);
        emit_b(is, b_norm);

        is->cur_mblk = b_ovf;
        if (do_trap) {
            emit_trap(is);
        } else {
            emit_li(is, res, is_rem ? 0 : min_v, 8u);
            emit_b(is, b_done);
        }

        is->cur_mblk = b_norm;
        MVReg q = new_gp(is, 8u);
        emit_rr(is, MI_PPC_DIVW, q, a, b, op_w);
        if (is_rem) {
            MVReg p = new_gp(is, 8u);
            emit_rr(is, MI_PPC_MULLW, p, q, b, op_w);
            emit_rr(is, MI_PPC_SUB, res, a, p, op_w);
        } else {
            emit_copy_v(is, res, q, 8u);
        }
        emit_b(is, b_done);

        is->cur_mblk = b_done;
        emit_copy_v(is, dst, res, (width == 8u) ? 8u : 4u);
        return;
    }

    MVReg q = new_gp(is, 8u);
    emit_rr(is, is_signed ? MI_PPC_DIVW : MI_PPC_DIVWU, q, a, b, op_w);
    if (is_rem) {
        MVReg p = new_gp(is, 8u);
        emit_rr(is, MI_PPC_MULLW, p, q, b, op_w);
        emit_rr(is, MI_PPC_SUB, dst, a, p, op_w);
    } else {
        emit_copy_v(is, dst, q, (width == 8u) ? 8u : 4u);
    }
}

static void emit_shift(P64Isel *is, PirOpcode op, MVReg dst, MVReg lhs, MVReg rhs,
                       uint8_t width, uint32_t flags) {
    bool is_sar = (op == PIR_OP_SAR);
    bool is_shr = (op == PIR_OP_SHR);
    uint8_t op_w = (width == 8u) ? 8u : 4u;
    uint32_t bits = (uint32_t)width * 8u;

    MVReg a = new_gp(is, 8u);
    if (is_sar)      emit_sext(is, a, lhs, width);
    else if (is_shr) emit_mask_u(is, a, lhs, width);
    else             emit_copy_v(is, a, lhs, 8u);

    MVReg sh = new_gp(is, 8u);
    emit_mask_u(is, sh, rhs, width);

    if ((flags & PIR_FLAG_TRAP) != 0u) {
        uint32_t b_trap = new_mblock(is);
        uint32_t b_ok   = new_mblock(is);
        MInst c = minst_make(MI_PPC_CMPLWI, op_w, is->cur_loc);
        c.op_count = 2u; c.ops[0] = mop_vreg_use(sh); c.ops[1] = mop_imm((int64_t)bits);
        emit(is, c);
        emit_bc(is, MCOND_GE, b_trap);
        emit_b(is, b_ok);
        is->cur_mblk = b_trap;
        emit_trap(is);
        is->cur_mblk = b_ok;
    }

    MVReg msh = new_gp(is, 8u);
    emit_ri(is, MI_PPC_ANDI, msh, sh, (int64_t)(bits - 1u), 8u);

    MOpcode mop = (op == PIR_OP_SHL) ? MI_PPC_SLW : (is_shr ? MI_PPC_SRW : MI_PPC_SRAW);
    emit_rr(is, mop, dst, a, msh, op_w);
}

static void emit_call(P64Isel *is, const PirInst *inst, bool is_indirect) {
    is->mf->has_calls = true;
    const PirFunction *callee_fn = NULL;
    const PirSigDef   *callee_sig = NULL;
    const char        *callee_name = "";
    bool is_vararg = false;
    uint32_t fixed_params = 0u;
    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));

    /* Both PIR_OP_CALL (op0 = callee sym) and PIR_OP_CALL_INDIRECT (op0 = fn ptr) start args at 1 */
    uint32_t arg_start = 1u;
    if (!is_indirect) {
        callee_name = inst->operands[0].u.sym.name ? inst->operands[0].u.sym.name : "";
        for (uint32_t fi = 0u; fi < is->mod->funcs.len; ++fi) {
            const PirFunction *f = &is->mod->funcs.data[fi];
            if (f->name && strcmp(f->name, callee_name) == 0) {
                callee_fn = f;
                is_vararg = f->is_variadic;
                fixed_params = f->param_count;
                cabi_ret = f->cabi_ret;
                break;
            }
        }
    } else {
        if (inst->sig_id < is->mod->sigs.len) {
            callee_sig = &is->mod->sigs.data[inst->sig_id];
            is_vararg = callee_sig->is_variadic;
            fixed_params = callee_sig->param_count;
            cabi_ret = callee_sig->cabi_ret;
        }
    }

    bool call_multi_ret = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG &&
                           inst->operand_count > arg_start);
    MVReg multi_ret_buf = MVREG_NONE;
    if (call_multi_ret) {
        multi_ret_buf = mat_op(is, &inst->operands[arg_start], pir_type_scalar(PIR_SCALAR_PTR));
        arg_start++;
    }

    uint32_t nargs = (inst->operand_count > arg_start) ? (inst->operand_count - arg_start) : 0u;
    MVReg *arg_v = nargs > 0u ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    PirType *arg_ty = nargs > 0u ? (PirType *)calloc(nargs, sizeof(PirType)) : NULL;
    if (nargs > 0u && (!arg_v || !arg_ty)) abort();

    MVReg fn_ptr_v = MVREG_NONE;
    if (is_indirect) {
        fn_ptr_v = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
    }
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[arg_start + i];
        PirType ty = op->type;
        uint32_t p_idx = call_multi_ret ? (i + 1u) : i;
        if (callee_fn && p_idx < callee_fn->param_count) ty = callee_fn->params[p_idx].type;
        else if (callee_sig && p_idx < callee_sig->param_count) ty = callee_sig->params[p_idx].type;
        arg_ty[i] = ty;
        arg_v[i]  = mat_op(is, op, ty);
    }

    /* Pass 1: compute total outgoing parameter save area size (in bytes). */
    uint32_t slot = 0u;
    uint32_t fp_i = 0u;
    uint64_t out_bytes = 64u;
    uint32_t i = 0u;
    while (i < nargs) {
        const PirOperand *op = &inst->operands[arg_start + i];
        uint32_t p_idx = call_multi_ret ? (i + 1u) : i;
        uint64_t bv_sz = op->call_byval_size;
        uint8_t  gw    = op->call_group_words;
        if (callee_fn && p_idx < callee_fn->param_count) {
            if (bv_sz == 0u) bv_sz = callee_fn->params[p_idx].abi_byval_size;
            if (gw == 0u)    gw    = callee_fn->params[p_idx].abi_group_words;
        } else if (callee_sig && p_idx < callee_sig->param_count) {
            if (bv_sz == 0u) bv_sz = callee_sig->params[p_idx].abi_byval_size;
            if (gw == 0u)    gw    = callee_sig->params[p_idx].abi_group_words;
        }

        if (bv_sz > 0u) {
            uint32_t nslots = (uint32_t)((bv_sz + 7u) / 8u);
            slot += nslots;
            if ((uint64_t)slot * 8u > out_bytes) out_bytes = (uint64_t)slot * 8u;
            i++;
            continue;
        }
        if (gw > 1u && arg_ty[i].kind == PIR_TYPE_SCALAR && arg_ty[i].u.scalar == PIR_SCALAR_F32 &&
            i + gw <= nargs) {
            uint32_t nslots = ((uint32_t)gw + 1u) / 2u;
            fp_i += (uint32_t)gw;
            slot += nslots;
            if ((uint64_t)slot * 8u > out_bytes) out_bytes = (uint64_t)slot * 8u;
            i += gw;
            continue;
        }
        if (is_fp_type(arg_ty[i])) fp_i++;
        slot++;
        if ((uint64_t)slot * 8u > out_bytes) out_bytes = (uint64_t)slot * 8u;
        i++;
    }
    if (out_bytes > is->mf->max_out_args_bytes) {
        is->mf->max_out_args_bytes = out_bytes;
    }

    if (is->mf->has_alloca_dyn) {
        MInst adj = minst_make(MI_CALL_ADJ_DOWN, 8u, is->cur_loc);
        adj.op_count = 1u; adj.ops[0] = mop_imm((int64_t)out_bytes);
        emit(is, adj);
    }

    /* Pass 2: store stack args and collect GP/FP register args. */
    typedef struct { MPReg preg; MVReg vreg; uint8_t width; } RegArg;
    RegArg reg_args[32];
    uint32_t n_reg_args = 0u;

    slot = 0u;
    fp_i = 0u;
    i = 0u;
    while (i < nargs) {
        const PirOperand *op = &inst->operands[arg_start + i];
        uint32_t p_idx = call_multi_ret ? (i + 1u) : i;
        uint64_t bv_sz = op->call_byval_size;
        uint8_t  gw    = op->call_group_words;
        uint32_t pattr = 0u;
        if (callee_fn && p_idx < callee_fn->param_count) {
            if (bv_sz == 0u) bv_sz = callee_fn->params[p_idx].abi_byval_size;
            if (gw == 0u)    gw    = callee_fn->params[p_idx].abi_group_words;
            pattr = callee_fn->params[p_idx].attrs;
        } else if (callee_sig && p_idx < callee_sig->param_count) {
            if (bv_sz == 0u) bv_sz = callee_sig->params[p_idx].abi_byval_size;
            if (gw == 0u)    gw    = callee_sig->params[p_idx].abi_group_words;
            pattr = callee_sig->params[p_idx].attrs;
        }

        if (bv_sz > 0u) {
            uint32_t nslots = (uint32_t)((bv_sz + 7u) / 8u);
            uint32_t reg_slots = (slot < 8u) ? ((8u - slot < nslots) ? (8u - slot) : nslots) : 0u;
            for (uint32_t k = 0u; k < reg_slots; ++k) {
                uint64_t byte_off = (uint64_t)k * 8u;
                uint64_t rem_b = bv_sz - byte_off;
                MVReg wv = new_gp(is, 8u);
                if (rem_b >= 8u) {
                    emit_load_mem(is, wv, arg_v[i], (int64_t)byte_off, 8u, false, false);
                } else {
                    emit_li(is, wv, 0, 8u);
                    for (uint64_t bi = 0u; bi < rem_b; ++bi) {
                        MVReg bv = new_gp(is, 8u);
                        emit_load_mem(is, bv, arg_v[i], (int64_t)(byte_off + bi), 1u, false, false);
                        if (bi > 0u) {
                            MVReg sv = new_gp(is, 8u);
                            emit_ri(is, MI_PPC_SLWI, sv, bv, (int64_t)(bi * 8u), 8u);
                            bv = sv;
                        }
                        MVReg nv = new_gp(is, 8u);
                        emit_rr(is, MI_PPC_OR, nv, wv, bv, 8u);
                        wv = nv;
                    }
                }
                reg_args[n_reg_args++] = (RegArg){ PPC_GP(3u + slot + k), wv, 8u };
            }
            if (nslots > reg_slots) {
                uint64_t rem_off = (uint64_t)reg_slots * 8u;
                uint64_t rem_sz  = bv_sz - rem_off;
                MVReg sp_src = arg_v[i];
                if (rem_off > 0u) {
                    MVReg p2 = new_gp(is, 8u);
                    if (rem_off <= 32767u) {
                        emit_ri(is, MI_PPC_ADDI, p2, arg_v[i], (int64_t)rem_off, 8u);
                    } else {
                        MVReg ov = new_gp(is, 8u);
                        emit_li(is, ov, (int64_t)rem_off, 8u);
                        emit_rr(is, MI_PPC_ADD, p2, arg_v[i], ov, 8u);
                    }
                    sp_src = p2;
                }
                MInst cp = minst_make(MI_COPY_OUTARG_MEM, 8u, is->cur_loc);
                cp.op_count = 3u;
                cp.ops[0] = mop_vreg_use(sp_src);
                cp.ops[1] = mop_imm((int64_t)((uint64_t)(slot + reg_slots) * 8u));
                cp.ops[2] = mop_imm((int64_t)rem_sz);
                emit(is, cp);
            }
            slot += nslots;
            i++;
            continue;
        }

        if (gw > 1u && arg_ty[i].kind == PIR_TYPE_SCALAR && arg_ty[i].u.scalar == PIR_SCALAR_F32 &&
            i + gw <= nargs) {
            uint64_t base_byte = (uint64_t)slot * 8u;
            for (uint32_t k = 0u; k < (uint32_t)gw; ++k) {
                if (fp_i < 13u) {
                    reg_args[n_reg_args++] = (RegArg){ PPC_FP(1u + fp_i), arg_v[i + k], 4u };
                    fp_i++;
                } else {
                    MInst st = minst_make(MI_STORE_OUTARG, 4u, is->cur_loc);
                    st.op_count = 2u;
                    st.ops[0] = mop_vreg_use(arg_v[i + k]);
                    st.ops[1] = mop_imm((int64_t)(base_byte + (uint64_t)k * 4u));
                    emit(is, st);
                }
            }
            slot += ((uint32_t)gw + 1u) / 2u;
            i += gw;
            continue;
        }

        if (is_fp_type(arg_ty[i])) {
            uint8_t fw = (arg_ty[i].u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
            bool is_va_arg = is_vararg && (p_idx >= fixed_params);
            MVReg fv = arg_v[i];
            if (is_va_arg && fw == 4u && !op->call_no_f32_promote) fw = 8u;
            bool put_in_fp = (fp_i < 13u);
            if (put_in_fp) {
                reg_args[n_reg_args++] = (RegArg){ PPC_FP(1u + fp_i), fv, fw };
                fp_i++;
            } else {
                MInst st = minst_make(MI_STORE_OUTARG, fw, is->cur_loc);
                st.op_count = 2u;
                st.ops[0] = mop_vreg_use(fv);
                st.ops[1] = mop_imm((int64_t)((uint64_t)slot * 8u));
                emit(is, st);
            }
            if (is_vararg) {
                if (slot < 8u) {
                    MVReg gv = new_gp(is, 8u);
                    emit_uop(is, MI_PPC_FCTIWZ, gv, fv, 8u, 7u); /* mffprd */
                    reg_args[n_reg_args++] = (RegArg){ PPC_GP(3u + slot), gv, 8u };
                } else if (put_in_fp) {
                    MInst st = minst_make(MI_STORE_OUTARG, fw, is->cur_loc);
                    st.op_count = 2u;
                    st.ops[0] = mop_vreg_use(fv);
                    st.ops[1] = mop_imm((int64_t)((uint64_t)slot * 8u));
                    emit(is, st);
                }
            }
            slot++;
            i++;
            continue;
        }

        MVReg gv = arg_v[i];
        uint8_t tw = type_width(arg_ty[i]);
        if (tw < 4u) {
            MVReg ev = new_gp(is, 8u);
            if ((pattr & PIR_PATTR_SIGNEXT) != 0u) emit_sext(is, ev, gv, tw);
            else                                   emit_mask_u(is, ev, gv, tw);
            gv = ev;
        } else if (tw == 4u) {
            MVReg ev = new_gp(is, 8u);
            emit_sext(is, ev, gv, 4u);
            gv = ev;
        }
        if (slot < 8u) {
            reg_args[n_reg_args++] = (RegArg){ PPC_GP(3u + slot), gv, 8u };
        } else {
            MInst st = minst_make(MI_STORE_OUTARG, 8u, is->cur_loc);
            st.op_count = 2u;
            st.ops[0] = mop_vreg_use(gv);
            st.ops[1] = mop_imm((int64_t)((uint64_t)slot * 8u));
            emit(is, st);
        }
        slot++;
        i++;
    }

    for (uint32_t k = 0u; k < n_reg_args; ++k) {
        emit_copy_to_preg(is, reg_args[k].preg, reg_args[k].vreg, reg_args[k].width);
    }

    if (is_indirect) {
        MInst ic = minst_make(MI_PPC_CALL_IND, 8u, is->cur_loc);
        ic.is_call = true;
        ic.op_count = 1u; ic.ops[0] = mop_vreg_use(fn_ptr_v);
        emit(is, ic);
    } else {
        MInst c = minst_make(MI_PPC_CALL, 8u, is->cur_loc);
        c.is_call = true;
        c.op_count = 1u; c.ops[0] = mop_sym(callee_name, 0, true, false, false);
        emit(is, c);
    }

    if (is->mf->has_alloca_dyn) {
        MInst adj = minst_make(MI_CALL_ADJ_UP, 8u, is->cur_loc);
        adj.op_count = 1u; adj.ops[0] = mop_imm((int64_t)out_bytes);
        emit(is, adj);
    }

    if (call_multi_ret) {
        uint32_t gp_r = 0u, fp_r = 0u;
        MVReg rv[8];
        for (uint32_t r = 0u; r < cabi_ret.reg_count; ++r) {
            PirType rt = cabi_ret.regs[r];
            bool rfp = is_fp_type(rt);
            uint8_t rw = type_width(rt);
            rv[r] = rfp ? new_fp(is, rw) : new_gp(is, 8u);
            MPReg pr = rfp ? PPC_FP(1u + fp_r++) : PPC_GP(3u + gp_r++);
            emit_copy_from_preg(is, rv[r], pr, rfp ? rw : 8u);
        }
        for (uint32_t r = 0u; r < cabi_ret.reg_count; ++r) {
            PirType rt = cabi_ret.regs[r];
            bool rfp = is_fp_type(rt);
            uint8_t rw = type_width(rt);
            uint64_t off = cabi_ret.has_reg_offsets ? cabi_ret.reg_offsets[r] : (uint64_t)r * 8u;
            uint64_t rem = (cabi_ret.agg_size > off) ? (cabi_ret.agg_size - off) : 0u;
            if (rfp) {
                emit_store_mem(is, rv[r], multi_ret_buf, (int64_t)off, rw, true);
            } else if (rem >= 8u) {
                emit_store_mem(is, rv[r], multi_ret_buf, (int64_t)off, 8u, false);
            } else {
                for (uint64_t bi = 0u; bi < rem; ++bi) {
                    MVReg bv = rv[r];
                    if (bi > 0u) {
                        MVReg sv = new_gp(is, 8u);
                        emit_ri(is, MI_PPC_SRWI, sv, rv[r], (int64_t)(bi * 8u), 8u);
                        bv = sv;
                    }
                    emit_store_mem(is, bv, multi_ret_buf, (int64_t)(off + bi), 1u, false);
                }
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = is->val_vreg[inst->results[0]];
        if (is_fp_type(inst->ty)) {
            emit_copy_from_preg(is, dst, PPC_F1, type_width(inst->ty));
        } else {
            emit_copy_from_preg(is, dst, PPC_R3, reg_width(inst->ty));
        }
    }

    free(arg_v);
    free(arg_ty);
}

static void emit_branch_pcopy(P64Isel *is, const PirBranchTarget *bt) {
    if (!bt || bt->arg_count == 0u) return;
    const PirBlock *tb = &is->fn->blocks.data[bt->target];
    uint32_t cnt = bt->arg_count < tb->params.len ? bt->arg_count : tb->params.len;
    if (cnt == 0u) return;

    MPCopyEntry *ents = (MPCopyEntry *)calloc(cnt, sizeof(MPCopyEntry));
    if (!ents) abort();
    for (uint32_t i = 0u; i < cnt; ++i) {
        PirValueId dv = tb->params.data[i];
        PirType ty = is->fn->values.data[dv].type;
        MVReg dreg = is->val_vreg[dv];
        MVReg sreg = mat_op(is, &bt->args[i], ty);
        ents[i].dst        = dreg;
        ents[i].src        = sreg;
        ents[i].src_is_imm = false;
        ents[i].rclass     = is_fp_type(ty) ? MREG_CLASS_FP : MREG_CLASS_GP;
        ents[i].byte_size  = is_fp_type(ty) ? type_width(ty) : reg_width(ty);
    }
    uint32_t pid = mfunc_add_pcopy(is->mf, ents, cnt);
    free(ents);
    MInst m = minst_make(MI_PCOPY, 8u, is->cur_loc);
    m.aux_id = pid;
    m.op_count = 0u;
    emit(is, m);
}

static bool lower_inst(P64Isel *is, const PirInst *inst) {
    is->cur_loc = inst->loc_idx;
    MVReg dst = (inst->results[0] != PIR_INVALID_ID) ? is->val_vreg[inst->results[0]] : MVREG_NONE;
    uint8_t w = type_width(inst->ty);
    uint8_t rw = reg_width(inst->ty);

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg v = mat_op(is, &inst->operands[0], inst->ty);
            emit_copy_v(is, dst, v, is_fp_type(inst->ty) ? w : rw);
            return true;
        }

        case PIR_OP_ADDR: {
            MVReg v = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_copy_v(is, dst, v, 8u);
            return true;
        }

        case PIR_OP_ADD: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_rr(is, MI_PPC_ADD, dst, a, b, rw);
            return true;
        }

        case PIR_OP_SUB: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_rr(is, MI_PPC_SUB, dst, a, b, rw);
            return true;
        }

        case PIR_OP_MUL: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_rr(is, MI_PPC_MULLW, dst, a, b, rw);
            return true;
        }

        case PIR_OP_MUL_WIDE_S:
        case PIR_OP_MUL_WIDE_U: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            MVReg lo = dst;
            MVReg hi = is->val_vreg[inst->results[1]];
            if (w < 4u) {
                MVReg ea = new_gp(is, 8u);
                MVReg eb = new_gp(is, 8u);
                if (is_s) { emit_sext(is, ea, a, w); emit_sext(is, eb, b, w); }
                else      { emit_mask_u(is, ea, a, w); emit_mask_u(is, eb, b, w); }
                MVReg prod = new_gp(is, 8u);
                emit_rr(is, MI_PPC_MULLW, prod, ea, eb, 8u);
                emit_copy_v(is, lo, prod, 4u);
                emit_ri(is, is_s ? MI_PPC_SRAWI : MI_PPC_SRWI, hi, prod, (int64_t)(w * 8u), 8u);
            } else {
                emit_rr(is, MI_PPC_MULLW, lo, a, b, rw);
                emit_rr(is, is_s ? MI_PPC_MULHW : MI_PPC_MULHWU, hi, a, b, rw);
            }
            return true;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_div_rem(is, inst->op, dst, a, b, w, inst->flags);
            return true;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_PPC_AND
                        : (inst->op == PIR_OP_OR)  ? MI_PPC_OR : MI_PPC_XOR;
            emit_rr(is, mop, dst, a, b, rw);
            return true;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_shift(is, inst->op, dst, a, b, w, inst->flags);
            return true;
        }

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_PPC_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_PPC_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_PPC_FMUL : MI_PPC_FDIV;
            emit_rr(is, mop, dst, a, b, w);
            return true;
        }

        case PIR_OP_FNEG: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            emit_uop(is, MI_PPC_FNEG, dst, a, w, 0u);
            return true;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U: {
            PirType cty = inst->ty;
            uint8_t cw = type_width(cty);
            bool is_u = (inst->op == PIR_OP_CMP_LT_U || inst->op == PIR_OP_CMP_LE_U ||
                         inst->op == PIR_OP_CMP_GT_U || inst->op == PIR_OP_CMP_GE_U ||
                         inst->op == PIR_OP_CMP_EQ   || inst->op == PIR_OP_CMP_NE);
            MVReg a = mat_op(is, &inst->operands[0], cty);
            MVReg b = mat_op(is, &inst->operands[1], cty);
            emit_int_cmp(is, a, b, cw, is_u);
            MCond cond = MCOND_EQ;
            if (inst->op == PIR_OP_CMP_NE)                                       cond = MCOND_NE;
            else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) cond = MCOND_LT;
            else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) cond = MCOND_LE;
            else if (inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) cond = MCOND_GT;
            else if (inst->op == PIR_OP_CMP_GE_S || inst->op == PIR_OP_CMP_GE_U) cond = MCOND_GE;
            emit_setcc(is, dst, cond);
            return true;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            PirType cty = inst->ty;
            MVReg a = mat_op(is, &inst->operands[0], cty);
            MVReg b = mat_op(is, &inst->operands[1], cty);
            emit_fcmp_set(is, inst->op, dst, a, b);
            return true;
        }

        case PIR_OP_SELECT: {
            MVReg c = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
            MVReg t = mat_op(is, &inst->operands[1], inst->ty);
            MVReg f = mat_op(is, &inst->operands[2], inst->ty);
            MVReg cm = new_gp(is, 4u);
            emit_ri(is, MI_PPC_ANDI, cm, c, 0xFF, 4u);
            MInst cz = minst_make(MI_PPC_CMPWI, 4u, is->cur_loc);
            cz.op_count = 2u; cz.ops[0] = mop_vreg_use(cm); cz.ops[1] = mop_imm(0);
            emit(is, cz);

            uint32_t b_t = new_mblock(is);
            uint32_t b_f = new_mblock(is);
            uint32_t b_d = new_mblock(is);
            emit_bc(is, MCOND_NE, b_t);
            emit_b(is, b_f);

            is->cur_mblk = b_t;
            emit_copy_v(is, dst, t, is_fp_type(inst->ty) ? w : rw);
            emit_b(is, b_d);

            is->cur_mblk = b_f;
            emit_copy_v(is, dst, f, is_fp_type(inst->ty) ? w : rw);
            emit_b(is, b_d);

            is->cur_mblk = b_d;
            return true;
        }

        case PIR_OP_ZEXT: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            emit_mask_u(is, dst, a, type_width(sty));
            return true;
        }

        case PIR_OP_SEXT: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            emit_sext(is, dst, a, type_width(sty));
            return true;
        }

        case PIR_OP_TRUNC: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            emit_mask_u(is, dst, a, w);
            return true;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            emit_fptoi(is, dst, a, w, inst->op == PIR_OP_FPTOSI,
                       (inst->flags & PIR_FLAG_SAT) != 0u,
                       (inst->flags & PIR_FLAG_TRAP) != 0u);
            return true;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            emit_itofp(is, dst, a, type_width(sty), w, inst->op == PIR_OP_SITOFP);
            return true;
        }

        case PIR_OP_FPEXT: {
            MVReg a = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_F32));
            emit_copy_v(is, dst, a, 8u);
            return true;
        }

        case PIR_OP_FPTRUNC: {
            MVReg a = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_F64));
            emit_uop(is, MI_PPC_FRSP, dst, a, 4u, 0u);
            return true;
        }

        case PIR_OP_BITCAST: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            bool s_fp = is_fp_type(sty);
            bool d_fp = is_fp_type(inst->ty);
            if (s_fp == d_fp) {
                emit_copy_v(is, dst, a, d_fp ? w : rw);
            } else if (w == 8u) {
                emit_uop(is, MI_PPC_FCTIWZ, dst, a, 8u, d_fp ? 6u : 7u);
            } else {
                uint32_t sl = ensure_fp_tmp_slot(is);
                MInst st = minst_make(MI_STORE_SLOT, 4u, is->cur_loc);
                st.op_count = 2u; st.ops[0] = mop_vreg_use(a); st.ops[1] = mop_slot(sl);
                emit(is, st);
                MInst ld = minst_make(MI_LOAD_SLOT, 4u, is->cur_loc);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_slot(sl);
                emit(is, ld);
            }
            return true;
        }

        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR: {
            MVReg a = mat_op(is, &inst->operands[0], inst->operands[0].type);
            emit_copy_v(is, dst, a, rw);
            return true;
        }

        case PIR_OP_ALLOCA_PTR: {
            uint32_t sl = is->alloca_slot[inst->results[0]];
            MInst fa = minst_make(MI_FRAME_ADDR, 8u, is->cur_loc);
            fa.op_count = 3u;
            fa.ops[0] = mop_vreg_def(dst);
            fa.ops[1] = mop_slot(sl);
            fa.ops[2] = mop_imm(0);
            emit(is, fa);
            return true;
        }

        case PIR_OP_ALLOCA_DYN: {
            is->mf->has_alloca_dyn = true;
            MVReg sz = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I64));
            MVReg t1 = new_gp(is, 8u);
            MVReg t2 = new_gp(is, 8u);
            MVReg m16 = new_gp(is, 8u);
            emit_ri(is, MI_PPC_ADDI, t1, sz, 15, 8u);
            emit_li(is, m16, -16, 8u);
            emit_rr(is, MI_PPC_AND, t2, t1, m16, 8u);

            MVReg sp_old = new_gp(is, 8u);
            MInst gsp = minst_make(MI_PPC_MOV_SP, 8u, is->cur_loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(sp_old);
            emit(is, gsp);

            MVReg bc = new_gp(is, 8u);
            emit_load_mem(is, bc, sp_old, 0, 8u, false, false);

            MVReg sp_new = new_gp(is, 8u);
            emit_rr(is, MI_PPC_SUB, sp_new, sp_old, t2, 8u);

            MInst ssp = minst_make(MI_PPC_MOV_SP, 8u, is->cur_loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(sp_new);
            emit(is, ssp);

            emit_store_mem(is, bc, sp_new, 0, 8u, false);
            emit_ri(is, MI_PPC_ADDI, dst, sp_new, 32, 8u);
            return true;
        }

        case PIR_OP_STACKSAVE: {
            is->mf->has_alloca_dyn = true;
            MInst gsp = minst_make(MI_PPC_MOV_SP, 8u, is->cur_loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(dst);
            emit(is, gsp);
            return true;
        }

        case PIR_OP_STACKRESTORE: {
            is->mf->has_alloca_dyn = true;
            MVReg v = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MInst ssp = minst_make(MI_PPC_MOV_SP, 8u, is->cur_loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(v);
            emit(is, ssp);
            return true;
        }

        case PIR_OP_PTR_ADD: {
            MVReg base = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (int64_t)eval_imm_u64(&inst->operands[1]);
                if (off == 0) {
                    emit_copy_v(is, dst, base, 8u);
                    return true;
                }
                if (off >= -32768 && off <= 32767) {
                    emit_ri(is, MI_PPC_ADDI, dst, base, off, 8u);
                    return true;
                }
            }
            MVReg idx = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_I64));
            emit_rr(is, MI_PPC_ADD, dst, base, idx, 8u);
            return true;
        }

        case PIR_OP_LOAD: {
            MVReg ptr = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_load_mem(is, dst, ptr, 0, w, is_fp_type(inst->ty), false);
            return true;
        }

        case PIR_OP_STORE: {
            PirType vty = inst->ty;
            MVReg val = mat_op(is, &inst->operands[0], vty);
            MVReg ptr = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR));
            emit_store_mem(is, val, ptr, 0, type_width(vty), is_fp_type(vty));
            return true;
        }

        case PIR_OP_MEMCPY: {
            MVReg d = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MVReg s = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR));
            if (inst->operands[2].kind == PIR_OPER_IMM_INT && !inst->operands[2].u.imm_int.is_negative &&
                inst->operands[2].u.imm_int.lo <= 64u) {
                emit_memcpy_inline(is, d, s, inst->operands[2].u.imm_int.lo);
            } else {
                MVReg n = mat_op(is, &inst->operands[2], pir_type_scalar(PIR_SCALAR_I64));
                emit_libcall_3(is, "memcpy", d, s, n);
            }
            return true;
        }

        case PIR_OP_MEMMOVE: {
            MVReg d = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MVReg s = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR));
            MVReg n = mat_op(is, &inst->operands[2], pir_type_scalar(PIR_SCALAR_I64));
            emit_libcall_3(is, "memmove", d, s, n);
            return true;
        }

        case PIR_OP_MEMSET: {
            MVReg d = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MVReg v = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_I8));
            if (inst->operands[2].kind == PIR_OPER_IMM_INT && !inst->operands[2].u.imm_int.is_negative &&
                inst->operands[2].u.imm_int.lo <= 64u) {
                emit_memset_inline(is, d, v, inst->operands[2].u.imm_int.lo);
            } else {
                MVReg n = mat_op(is, &inst->operands[2], pir_type_scalar(PIR_SCALAR_I64));
                MVReg vu = new_gp(is, 8u);
                emit_ri(is, MI_PPC_ANDI, vu, v, 0xFF, 8u);
                emit_libcall_3(is, "memset", d, vu, n);
            }
            return true;
        }

        case PIR_OP_FENCE: {
            MInst sy = minst_make(MI_PPC_SYNC, 8u, is->cur_loc);
            sy.aux_id = (uint32_t)inst->order;
            emit(is, sy);
            return true;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg ptr = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst sy = minst_make(MI_PPC_SYNC, 8u, is->cur_loc);
                sy.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(is, sy);
            }
            emit_load_mem(is, dst, ptr, 0, w, false, false);
            if (inst->order >= PIR_ORDER_ACQUIRE) {
                MInst sy = minst_make(MI_PPC_SYNC, 8u, is->cur_loc);
                sy.aux_id = (uint32_t)PIR_ORDER_ACQUIRE;
                emit(is, sy);
            }
            return true;
        }

        case PIR_OP_ATOMIC_STORE: {
            PirType vty = inst->ty;
            MVReg val = mat_op(is, &inst->operands[0], vty);
            MVReg ptr = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR));
            if (inst->order >= PIR_ORDER_RELEASE) {
                MInst sy = minst_make(MI_PPC_SYNC, 8u, is->cur_loc);
                sy.aux_id = (uint32_t)inst->order;
                emit(is, sy);
            }
            emit_store_mem(is, val, ptr, 0, type_width(vty), false);
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst sy = minst_make(MI_PPC_SYNC, 8u, is->cur_loc);
                sy.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(is, sy);
            }
            return true;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg ptr = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MVReg val = mat_op(is, &inst->operands[1], inst->ty);
            MInst m = minst_make(MI_PPC_ATOMIC_RMW, w, is->cur_loc);
            m.aux_id = (uint32_t)inst->rmw_op;
            m.op_count = 3u;
            m.ops[0] = mop_vreg_def_ec(dst);
            m.ops[1] = mop_vreg_use(ptr);
            m.ops[2] = mop_vreg_use(val);
            emit(is, m);
            return true;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg ptr = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MVReg exp = mat_op(is, &inst->operands[1], inst->ty);
            MVReg des = mat_op(is, &inst->operands[2], inst->ty);
            MVReg ok  = is->val_vreg[inst->results[1]];
            MInst m = minst_make(MI_PPC_ATOMIC_CAS, w, is->cur_loc);
            m.op_count = 5u;
            m.ops[0] = mop_vreg_def_ec(dst);
            m.ops[1] = mop_vreg_def_ec(ok);
            m.ops[2] = mop_vreg_use(ptr);
            m.ops[3] = mop_vreg_use(exp);
            m.ops[4] = mop_vreg_use(des);
            emit(is, m);
            return true;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MInst m = minst_make(MI_VA_START, 8u, is->cur_loc);
            m.op_count = 1u; m.ops[0] = mop_vreg_use(ap);
            emit(is, m);
            return true;
        }

        case PIR_OP_VA_END:
            return true;

        case PIR_OP_CALL:
            emit_call(is, inst, false);
            return true;

        case PIR_OP_CALL_INDIRECT:
            emit_call(is, inst, true);
            return true;

        case PIR_OP_JMP:
            emit_branch_pcopy(is, &inst->targets[0]);
            emit_b(is, is->block_map[inst->targets[0].target]);
            return true;

        case PIR_OP_BR: {
            MVReg cond = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
            MVReg cm = new_gp(is, 4u);
            emit_ri(is, MI_PPC_ANDI, cm, cond, 0xFF, 4u);
            MInst cz = minst_make(MI_PPC_CMPWI, 4u, is->cur_loc);
            cz.op_count = 2u; cz.ops[0] = mop_vreg_use(cm); cz.ops[1] = mop_imm(0);
            emit(is, cz);

            bool has_t = (inst->targets[0].arg_count > 0u);
            bool has_e = (inst->targets[1].arg_count > 0u);
            uint32_t mt = has_t ? new_mblock(is) : is->block_map[inst->targets[0].target];
            uint32_t me = has_e ? new_mblock(is) : is->block_map[inst->targets[1].target];
            emit_bc(is, MCOND_NE, mt);
            emit_b(is, me);
            if (has_t) {
                is->cur_mblk = mt;
                emit_branch_pcopy(is, &inst->targets[0]);
                emit_b(is, is->block_map[inst->targets[0].target]);
            }
            if (has_e) {
                is->cur_mblk = me;
                emit_branch_pcopy(is, &inst->targets[1]);
                emit_b(is, is->block_map[inst->targets[1].target]);
            }
            return true;
        }

        case PIR_OP_SWITCH: {
            PirType sty = inst->ty;
            uint8_t sw = type_width(sty);
            MVReg sv_raw = mat_op(is, &inst->operands[0], sty);
            MVReg sv = new_gp(is, 8u);
            emit_sext(is, sv, sv_raw, sw);

            uint32_t def_mblk = is->block_map[inst->targets[0].target];
            uint32_t ncases = inst->switch_case_count;
            if (ncases == 0u) {
                emit_branch_pcopy(is, &inst->targets[0]);
                emit_b(is, def_mblk);
                return true;
            }

            bool any_edge_args = (inst->targets[0].arg_count > 0u);
            int64_t min_v = INT64_MAX, max_v = INT64_MIN;
            for (uint32_t c = 0u; c < ncases; ++c) {
                if (inst->switch_cases[c].target.arg_count > 0u) any_edge_args = true;
                int64_t cv = inst->switch_cases[c].is_negative
                             ? -(int64_t)inst->switch_cases[c].case_lo
                             : (int64_t)inst->switch_cases[c].case_lo;
                if (sw == 1u)      cv = (int8_t)cv;
                else if (sw == 2u) cv = (int16_t)cv;
                else if (sw == 4u) cv = (int32_t)cv;
                if (cv < min_v) min_v = cv;
                if (cv > max_v) max_v = cv;
            }
            uint64_t span = (max_v >= min_v) ? ((uint64_t)(max_v - min_v) + 1u) : UINT64_MAX;
            if (!any_edge_args && ncases >= 4u && span <= 256u && span <= (uint64_t)ncases * 2u) {
                uint32_t *tgts = (uint32_t *)malloc(span * sizeof(uint32_t));
                if (!tgts) abort();
                for (uint64_t k = 0u; k < span; ++k) tgts[k] = def_mblk;
                mfunc_add_edge(is->mf, is->cur_mblk, def_mblk);
                for (uint32_t c = 0u; c < ncases; ++c) {
                    int64_t cv = inst->switch_cases[c].is_negative
                                 ? -(int64_t)inst->switch_cases[c].case_lo
                                 : (int64_t)inst->switch_cases[c].case_lo;
                    if (sw == 1u)      cv = (int8_t)cv;
                    else if (sw == 2u) cv = (int16_t)cv;
                    else if (sw == 4u) cv = (int32_t)cv;
                    uint32_t tb = is->block_map[inst->switch_cases[c].target.target];
                    tgts[(uint64_t)(cv - min_v)] = tb;
                    mfunc_add_edge(is->mf, is->cur_mblk, tb);
                }
                uint32_t jid = mfunc_add_jtable(is->mf, min_v, (uint32_t)span, tgts, def_mblk);
                free(tgts);
                MInst stbl = minst_make(MI_PPC_SWITCH_TBL, 8u, is->cur_loc);
                stbl.op_count = 3u;
                stbl.ops[0] = mop_vreg_use(sv);
                stbl.ops[1] = mop_jtable(jid);
                stbl.ops[2] = mop_block(def_mblk);
                emit(is, stbl);
                return true;
            }

            uint32_t cur_dispatch = is->cur_mblk;
            for (uint32_t c = 0u; c < ncases; ++c) {
                is->cur_mblk = cur_dispatch;
                int64_t cv = inst->switch_cases[c].is_negative
                             ? -(int64_t)inst->switch_cases[c].case_lo
                             : (int64_t)inst->switch_cases[c].case_lo;
                if (sw == 1u)      cv = (int8_t)cv;
                else if (sw == 2u) cv = (int16_t)cv;
                else if (sw == 4u) cv = (int32_t)cv;
                if (cv >= -32768 && cv <= 32767) {
                    MInst ci = minst_make(MI_PPC_CMPWI, 8u, is->cur_loc);
                    ci.op_count = 2u; ci.ops[0] = mop_vreg_use(sv); ci.ops[1] = mop_imm(cv);
                    emit(is, ci);
                } else {
                    MVReg kv = new_gp(is, 8u);
                    emit_li(is, kv, cv, 8u);
                    emit_int_cmp(is, sv, kv, 8u, false);
                }
                uint32_t next_b = new_mblock(is);
                if (inst->switch_cases[c].target.arg_count > 0u) {
                    uint32_t tr = new_mblock(is);
                    emit_bc(is, MCOND_EQ, tr);
                    emit_b(is, next_b);
                    is->cur_mblk = tr;
                    emit_branch_pcopy(is, &inst->switch_cases[c].target);
                    emit_b(is, is->block_map[inst->switch_cases[c].target.target]);
                } else {
                    emit_bc(is, MCOND_EQ, is->block_map[inst->switch_cases[c].target.target]);
                    emit_b(is, next_b);
                }
                cur_dispatch = next_b;
            }
            is->cur_mblk = cur_dispatch;
            emit_branch_pcopy(is, &inst->targets[0]);
            emit_b(is, def_mblk);
            return true;
        }

        case PIR_OP_RET: {
            if (is->has_multi_ret) {
                const PirCabiRetInfo *cr = &is->fn->cabi_ret;
                uint32_t gp_r = 0u, fp_r = 0u;
                MVReg rv[8];
                MPReg rp[8];
                uint8_t rw_a[8];
                for (uint32_t r = 0u; r < cr->reg_count; ++r) {
                    PirType rt = cr->regs[r];
                    bool rfp = is_fp_type(rt);
                    uint8_t rbw = type_width(rt);
                    uint64_t off = cr->has_reg_offsets ? cr->reg_offsets[r] : (uint64_t)r * 8u;
                    uint64_t rem = (cr->agg_size > off) ? (cr->agg_size - off) : 0u;
                    rv[r] = rfp ? new_fp(is, rbw) : new_gp(is, 8u);
                    rp[r] = rfp ? PPC_FP(1u + fp_r++) : PPC_GP(3u + gp_r++);
                    rw_a[r] = rfp ? rbw : 8u;
                    if (rfp) {
                        emit_load_mem(is, rv[r], is->multi_ret_ptr, (int64_t)off, rbw, true, false);
                    } else if (rem >= 8u) {
                        emit_load_mem(is, rv[r], is->multi_ret_ptr, (int64_t)off, 8u, false, false);
                    } else {
                        emit_li(is, rv[r], 0, 8u);
                        for (uint64_t bi = 0u; bi < rem; ++bi) {
                            MVReg bv = new_gp(is, 8u);
                            emit_load_mem(is, bv, is->multi_ret_ptr, (int64_t)(off + bi), 1u, false, false);
                            if (bi > 0u) {
                                MVReg sv = new_gp(is, 8u);
                                emit_ri(is, MI_PPC_SLWI, sv, bv, (int64_t)(bi * 8u), 8u);
                                bv = sv;
                            }
                            MVReg nv = new_gp(is, 8u);
                            emit_rr(is, MI_PPC_OR, nv, rv[r], bv, 8u);
                            rv[r] = nv;
                        }
                    }
                }
                for (uint32_t r = 0u; r < cr->reg_count; ++r) {
                    emit_copy_to_preg(is, rp[r], rv[r], rw_a[r]);
                }
            } else if (inst->operand_count > 0u) {
                PirType rty = is->fn->ret_type;
                MVReg v = mat_op(is, &inst->operands[0], rty);
                if (is_fp_type(rty)) {
                    emit_copy_to_preg(is, PPC_F1, v, type_width(rty));
                } else {
                    uint8_t rtw = type_width(rty);
                    if (rtw < 4u) {
                        MVReg ev = new_gp(is, 8u);
                        if ((is->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u) emit_sext(is, ev, v, rtw);
                        else                                               emit_mask_u(is, ev, v, rtw);
                        v = ev;
                    } else if (rtw == 4u) {
                        MVReg ev = new_gp(is, 8u);
                        emit_sext(is, ev, v, 4u);
                        v = ev;
                    }
                    emit_copy_to_preg(is, PPC_R3, v, 8u);
                }
            }
            MInst ret = minst_make(MI_PPC_RET, 8u, is->cur_loc);
            emit(is, ret);
            return true;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit_trap(is);
            return true;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(is->diag, inst->src_line, 0u,
                           "PPC64 isel: unsupported non-LIR opcode %u", (unsigned)inst->op);
            return false;
    }
    return false;
}

bool pir_ppc64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    P64Isel is;
    memset(&is, 0, sizeof(is));
    is.mod           = mod;
    is.fn            = fn;
    is.target        = target;
    is.mf            = out_mf;
    is.diag          = diag;
    is.fp_tmp_slot   = UINT32_MAX;
    is.multi_ret_ptr = MVREG_NONE;

    uint32_t nvals = fn->values.len;
    is.val_vreg    = (MVReg *)malloc((nvals + 1u) * sizeof(MVReg));
    is.alloca_slot = (uint32_t *)malloc((nvals + 1u) * sizeof(uint32_t));
    is.block_map   = (uint32_t *)malloc((fn->blocks.len + 1u) * sizeof(uint32_t));
    if (!is.val_vreg || !is.alloca_slot || !is.block_map) abort();

    for (uint32_t v = 0u; v < nvals; ++v) {
        PirType vt = fn->values.data[v].type;
        if (vt.kind == PIR_TYPE_SCALAR && vt.u.scalar == PIR_SCALAR_VOID) {
            is.val_vreg[v] = MVREG_NONE;
        } else if (is_fp_type(vt)) {
            is.val_vreg[v] = new_fp(&is, type_width(vt));
        } else {
            is.val_vreg[v] = new_gp(&is, reg_width(vt));
        }
        is.alloca_slot[v] = UINT32_MAX;
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *inst = &fn->insts.data[blk->insts.data[j]];
            if (inst->op == PIR_OP_ALLOCA_PTR) {
                uint64_t sz = inst->imm_u64 > 0u ? inst->imm_u64 : 1u;
                uint32_t al = inst->align > 0u ? inst->align : 1u;
                is.alloca_slot[inst->results[0]] = mfunc_add_slot(out_mf, sz, al, false);
            }
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        is.block_map[b] = mfunc_new_block(out_mf, fn->blocks.data[b].label);
    }

    /* Entry block: bind incoming ELFv2 parameters */
    is.cur_mblk = is.block_map[0];
    is.cur_loc  = 0u;

    uint32_t start_p = 0u;
    if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count > 0u) {
        is.has_multi_ret = true;
        uint32_t rslot = mfunc_add_slot(out_mf,
                                        fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 1u,
                                        fn->cabi_ret.agg_align > 0u ? fn->cabi_ret.agg_align : 8u,
                                        false);
        is.multi_ret_ptr = is.val_vreg[fn->params[0].val_id];
        MInst fa = minst_make(MI_FRAME_ADDR, 8u, 0u);
        fa.op_count = 3u;
        fa.ops[0] = mop_vreg_def(is.multi_ret_ptr);
        fa.ops[1] = mop_slot(rslot);
        fa.ops[2] = mop_imm(0);
        emit(&is, fa);
        start_p = 1u;
    }

    uint32_t slot = 0u;
    uint32_t fp_i = 0u;
    uint32_t pi = start_p;
    while (pi < fn->param_count) {
        const PirParamDecl *pd = &fn->params[pi];
        MVReg pv = is.val_vreg[pd->val_id];

        if (pd->abi_byval_size > 0u) {
            uint64_t bsz = pd->abi_byval_size;
            uint32_t nslots = (uint32_t)((bsz + 7u) / 8u);
            if (slot >= 8u) {
                MInst ia = minst_make(MI_INARG_ADDR, 8u, 0u);
                ia.op_count = 2u; ia.ops[0] = mop_vreg_def(pv); ia.ops[1] = mop_imm((int64_t)((uint64_t)slot * 8u));
                emit(&is, ia);
            } else {
                uint32_t lslot = mfunc_add_slot(out_mf, bsz, pd->abi_byval_align ? pd->abi_byval_align : 8u, false);
                MInst fa = minst_make(MI_FRAME_ADDR, 8u, 0u);
                fa.op_count = 3u; fa.ops[0] = mop_vreg_def(pv); fa.ops[1] = mop_slot(lslot); fa.ops[2] = mop_imm(0);
                emit(&is, fa);
                uint32_t reg_slots = (8u - slot < nslots) ? (8u - slot) : nslots;
                for (uint32_t k = 0u; k < reg_slots; ++k) {
                    MVReg wv = new_gp(&is, 8u);
                    emit_copy_from_preg(&is, wv, PPC_GP(3u + slot + k), 8u);
                    uint64_t boff = (uint64_t)k * 8u;
                    uint64_t rem = bsz - boff;
                    if (rem >= 8u) {
                        emit_store_mem(&is, wv, pv, (int64_t)boff, 8u, false);
                    } else {
                        for (uint64_t bi = 0u; bi < rem; ++bi) {
                            MVReg bv = wv;
                            if (bi > 0u) {
                                MVReg sv = new_gp(&is, 8u);
                                emit_ri(&is, MI_PPC_SRWI, sv, wv, (int64_t)(bi * 8u), 8u);
                                bv = sv;
                            }
                            emit_store_mem(&is, bv, pv, (int64_t)(boff + bi), 1u, false);
                        }
                    }
                }
                if (nslots > reg_slots) {
                    MVReg rem_src = new_gp(&is, 8u);
                    MInst ia = minst_make(MI_INARG_ADDR, 8u, 0u);
                    ia.op_count = 2u; ia.ops[0] = mop_vreg_def(rem_src);
                    ia.ops[1] = mop_imm((int64_t)((uint64_t)(slot + reg_slots) * 8u));
                    emit(&is, ia);
                    MVReg rem_dst = new_gp(&is, 8u);
                    uint64_t doff = (uint64_t)reg_slots * 8u;
                    emit_ri(&is, MI_PPC_ADDI, rem_dst, pv, (int64_t)doff, 8u);
                    emit_memcpy_inline(&is, rem_dst, rem_src, bsz - doff);
                }
            }
            slot += nslots;
            pi++;
            continue;
        }

        if (pd->abi_group_words > 1u &&
            pd->type.kind == PIR_TYPE_SCALAR && pd->type.u.scalar == PIR_SCALAR_F32 &&
            pi + pd->abi_group_words <= fn->param_count) {
            uint32_t gw = pd->abi_group_words;
            uint64_t base_byte = (uint64_t)slot * 8u;
            for (uint32_t k = 0u; k < gw; ++k) {
                MVReg kv = is.val_vreg[fn->params[pi + k].val_id];
                if (fp_i < 13u) {
                    emit_copy_from_preg(&is, kv, PPC_FP(1u + fp_i), 4u);
                    fp_i++;
                } else {
                    MInst li = minst_make(MI_LOAD_INARG, 4u, 0u);
                    li.op_count = 2u; li.ops[0] = mop_vreg_def(kv);
                    li.ops[1] = mop_imm((int64_t)(base_byte + (uint64_t)k * 4u));
                    emit(&is, li);
                }
            }
            slot += (gw + 1u) / 2u;
            pi += gw;
            continue;
        }

        if (is_fp_type(pd->type)) {
            uint8_t fw = (pd->type.u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
            if (fp_i < 13u) {
                emit_copy_from_preg(&is, pv, PPC_FP(1u + fp_i), fw);
                fp_i++;
            } else {
                MInst li = minst_make(MI_LOAD_INARG, fw, 0u);
                li.op_count = 2u; li.ops[0] = mop_vreg_def(pv);
                li.ops[1] = mop_imm((int64_t)((uint64_t)slot * 8u));
                emit(&is, li);
            }
            slot++;
            pi++;
            continue;
        }

        if (slot < 8u) {
            emit_copy_from_preg(&is, pv, PPC_GP(3u + slot), reg_width(pd->type));
        } else {
            MInst li = minst_make(MI_LOAD_INARG, 8u, 0u);
            li.op_count = 2u; li.ops[0] = mop_vreg_def(pv);
            li.ops[1] = mop_imm((int64_t)((uint64_t)slot * 8u));
            emit(&is, li);
        }
        slot++;
        pi++;
    }

    if (fn->is_variadic) {
        out_mf->va_fixed_gp          = slot < 8u ? slot : 8u;
        out_mf->va_fixed_fp          = fp_i < 13u ? fp_i : 13u;
        out_mf->va_fixed_stack_bytes = (uint64_t)slot * 8u;
    }

    bool ok = true;
    for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        is.cur_mblk = is.block_map[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *inst = &fn->insts.data[blk->insts.data[j]];
            ok = lower_inst(&is, inst);
        }
    }

    free(is.val_vreg);
    free(is.alloca_slot);
    free(is.block_map);
    return ok;
}
