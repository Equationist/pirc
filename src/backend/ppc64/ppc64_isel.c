/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PowerPC 64-bit Little-Endian (ELFv2 / POWER8) Instruction Selection (LIR -> MIR).
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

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

    /* O(N) fusion & integer value-extension analysis metadata. */
    PirIselIntAnalysis   ia;
    uint32_t            *val_def_inst;
    uint32_t            *val_def_blk;
    uint32_t            *val_uses;
    uint8_t             *inst_fused;
    PirInstId           *div_for_rem;
    uint8_t             *rot_or_amt;
} P64Isel;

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
        case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: return 8u;
    }
    return 8u;
}

static uint8_t reg_width(PirType t) {
    uint8_t w = type_width(t);
    if (pir_isel_is_fp_type(t)) return w;
    return (w >= 8u) ? 8u : 4u;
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
    emit(is, minst_make_2(MI_PPC_LI, width, is->cur_loc, mop_vreg_def(dst), mop_imm(imm)));
}

static void emit_copy_v(P64Isel *is, MVReg dst, MVReg src, uint8_t width) {
    emit(is, minst_make_2(MI_COPY, width, is->cur_loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_to_preg(P64Isel *is, MPReg dst, MVReg src, uint8_t width) {
    emit(is, minst_make_2(MI_COPY, width, is->cur_loc, mop_preg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_from_preg(P64Isel *is, MVReg dst, MPReg src, uint8_t width) {
    emit(is, minst_make_2(MI_COPY, width, is->cur_loc, mop_vreg_def(dst), mop_preg_use(src)));
}

static void emit_rr(P64Isel *is, MOpcode op, MVReg dst, MVReg a, MVReg b, uint8_t width) {
    emit(is, minst_make_3(op, width, is->cur_loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
}

static void emit_ri(P64Isel *is, MOpcode op, MVReg dst, MVReg a, int64_t imm, uint8_t width) {
    emit(is, minst_make_3(op, width, is->cur_loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm)));
}

static void emit_uop(P64Isel *is, MOpcode op, MVReg dst, MVReg src, uint8_t width, uint32_t aux) {
    MInst m = minst_make_2(op, width, is->cur_loc, mop_vreg_def(dst), mop_vreg_use(src));
    m.aux_id = aux;
    emit(is, m);
}

static void emit_b(P64Isel *is, uint32_t mblk) {
    mfunc_add_edge(is->mf, is->cur_mblk, mblk);
    emit(is, minst_make_1(MI_PPC_B, 8u, is->cur_loc, mop_block(mblk)));
}

static void emit_bc(P64Isel *is, MCond c, uint32_t mblk) {
    mfunc_add_edge(is->mf, is->cur_mblk, mblk);
    emit(is, minst_make_2(MI_PPC_BC, 8u, is->cur_loc, mop_cond(c), mop_block(mblk)));
}

static void emit_trap(P64Isel *is) {
    MInst m = minst_make(MI_PPC_TRAP, 4u, is->cur_loc);
    m.op_count = 0u;
    emit(is, m);
}

static void emit_bc_trap(P64Isel *is, MCond cond) {
    uint32_t b_trap = new_mblock(is);
    uint32_t b_ok   = new_mblock(is);
    emit_bc(is, cond, b_trap);
    emit_b(is, b_ok);
    is->cur_mblk = b_trap;
    emit_trap(is);
    is->cur_mblk = b_ok;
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
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls; *out_use_got = sm.use_got;
}

static void emit_sym_addr(P64Isel *is, MVReg dst, const char *name, int64_t offset) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(is->mod, name, &is_func, &is_tls, &use_got);

    MVReg base = (offset != 0) ? new_gp(is, 8u) : dst;
    emit(is, minst_make_2(is_tls ? MI_PPC_TLS_ADDR : MI_PPC_SYM_ADDR, 8u, is->cur_loc,
        mop_vreg_def(base), mop_sym(name, 0, is_func, is_tls, use_got)));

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
            uint64_t u = pir_isel_eval_imm_u64(op);
            MVReg r = new_gp(is, reg_width(ty));
            emit_li(is, r, (int64_t)u, 8u);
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
            emit(is, minst_make_2(MI_PPC_LOAD_IMM_FP, w, is->cur_loc,
                mop_vreg_def(r), mop_imm((int64_t)bits)));
            return r;
        }

        case PIR_OPER_SYM: {
            MVReg r = new_gp(is, 8u);
            emit_sym_addr(is, r, op->u.sym.name, op->u.sym.offset);
            return r;
        }

        case PIR_OPER_UNDEF: {
            if (ty.kind == PIR_TYPE_VECTOR) {
                is->mf->has_vec = true;
                MVReg r = mfunc_new_vreg(is->mf, MREG_CLASS_FP, 16u);
                emit(is, minst_make_1(MI_VEC_ZERO, 16u, is->cur_loc, mop_vreg_def(r)));
                return r;
            }
            PirOperand z = pir_isel_undef_to_zero_op(op);
            return mat_op(is, &z, hint_ty);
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
    MInst ld = minst_make_3(is_fp ? MI_PPC_FLD : MI_PPC_LD, width, is->cur_loc,
        mop_vreg_def(dst), mop_vreg_use(breg), mop_imm(doff));
    ld.is_signed = is_signed;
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
    emit(is, minst_make_3(is_fp ? MI_PPC_FST : MI_PPC_ST, width, is->cur_loc,
        mop_vreg_use(val), mop_vreg_use(breg), mop_imm(doff)));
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
        emit(is, minst_make_1(MI_CALL_ADJ_DOWN, 8u, is->cur_loc, mop_imm(64)));
    }
    emit_copy_to_preg(is, PPC_R3, a0, 8u);
    emit_copy_to_preg(is, PPC_R4, a1, 8u);
    emit_copy_to_preg(is, PPC_R5, a2, 8u);
    MInst call = minst_make_1(MI_PPC_CALL, 8u, is->cur_loc, mop_sym(name, 0, true, false, false));
    call.is_call = true;
    emit(is, call);
    if (is->mf->has_alloca_dyn) {
        emit(is, minst_make_1(MI_CALL_ADJ_UP, 8u, is->cur_loc, mop_imm(64)));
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
        emit(is, minst_make_2(is_unsigned ? MI_PPC_CMPLW : MI_PPC_CMPW, 8u, is->cur_loc,
            mop_vreg_use(a), mop_vreg_use(b)));
        return;
    }
    emit(is, minst_make_2(is_unsigned ? MI_PPC_CMPLW : MI_PPC_CMPW, (width == 8u) ? 8u : 4u, is->cur_loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs)));
}

static void emit_setcc(P64Isel *is, MVReg dst, MCond cond) {
    emit(is, minst_make_2(MI_PPC_SETCC, 4u, is->cur_loc, mop_vreg_def(dst), mop_cond(cond)));
}

static void emit_cror(P64Isel *is, uint32_t bt, uint32_t ba, uint32_t bb) {
    MInst cr = minst_make(MI_PPC_CROR, 4u, is->cur_loc);
    cr.aux_id = (bt << 16u) | (ba << 8u) | bb;
    emit(is, cr);
}

static bool p64_is_int_cmp(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool p64_is_fp_cmp(PirOpcode op) {
    return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
}

static PirValueId p64_canon_val(const P64Isel *is, PirValueId v) {
    return (is->ia.val_alias && v < is->ia.nv) ? is->ia.val_alias[v] : v;
}

static uint8_t p64_op_vprop(const P64Isel *is, const PirOperand *op) {
    if (op->kind == PIR_OPER_VAL && is->ia.props && op->u.val < is->ia.nv) {
        return is->ia.props[p64_canon_val(is, op->u.val)];
    }
    if (op->kind == PIR_OPER_IMM_INT) {
        uint64_t u = pir_isel_eval_imm_u64(op);
        int64_t s = (int64_t)u;
        uint8_t p = 0u;
        if (u <= 0xFFu) {
            p |= (uint8_t)(PIR_VPROP_ZEXT8 | PIR_VPROP_ZEXT16 | PIR_VPROP_ZEXT32 |
                           PIR_VPROP_SEXT16 | PIR_VPROP_SEXT32 | PIR_VPROP_U16_BOUNDED);
        } else if (u <= 0xFFFFu) {
            p |= (uint8_t)(PIR_VPROP_ZEXT16 | PIR_VPROP_ZEXT32 | PIR_VPROP_SEXT32 | PIR_VPROP_U16_BOUNDED);
        } else if (u <= 0xFFFFFFFFu) {
            p |= (uint8_t)PIR_VPROP_ZEXT32;
        }
        if (s >= -128 && s <= 127) {
            p |= (uint8_t)(PIR_VPROP_SEXT8 | PIR_VPROP_SEXT16 | PIR_VPROP_SEXT32);
        } else if (s >= -32768 && s <= 32767) {
            p |= (uint8_t)(PIR_VPROP_SEXT16 | PIR_VPROP_SEXT32);
        } else if (s >= -2147483648LL && s <= 2147483647LL) {
            p |= (uint8_t)PIR_VPROP_SEXT32;
        }
        return p;
    }
    return 0u;
}

static bool p64_is_known_zext(const P64Isel *is, const PirOperand *op, uint8_t w) {
    return pir_vprop_has_zext(p64_op_vprop(is, op), w);
}

static bool p64_is_known_sext(const P64Isel *is, const PirOperand *op, uint8_t w) {
    return pir_vprop_has_sext(p64_op_vprop(is, op), w);
}

static MVReg mat_ext(P64Isel *is, const PirOperand *op, PirType hint_ty, uint8_t w, bool is_signed) {
    MVReg v = mat_op(is, op, hint_ty);
    if (w >= 8u) return v;
    if (is_signed ? p64_is_known_sext(is, op, w) : p64_is_known_zext(is, op, w)) {
        return v;
    }
    MVReg e = new_gp(is, 8u);
    if (is_signed) emit_sext(is, e, v, w);
    else           emit_mask_u(is, e, v, w);
    return e;
}

static bool p64_same_operand(const P64Isel *is, const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) {
        return p64_canon_val(is, a->u.val) == p64_canon_val(is, b->u.val);
    }
    if (a->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u64(a) == pir_isel_eval_imm_u64(b);
    }
    return false;
}

static bool p64_is_pow2_u64(uint64_t v, uint32_t *out_sh) {
    if (v == 0u || (v & (v - 1u)) != 0u) return false;
    uint32_t sh = 0u;
    while ((v >> sh) > 1u) sh++;
    *out_sh = sh;
    return true;
}

static bool p64_resolve_mem_addr(const P64Isel *is, const PirOperand *ptr_op,
                                 uint32_t cur_blk, bool *out_is_slot, uint32_t *out_sid,
                                 MVReg *out_base, int64_t *out_disp) {
    *out_is_slot = false;
    *out_sid = UINT32_MAX;
    *out_base = MVREG_NONE;
    *out_disp = 0;
    if (ptr_op->kind != PIR_OPER_VAL || !is->val_def_inst) return false;
    PirValueId vid = p64_canon_val(is, ptr_op->u.val);
    if (is->alloca_slot[vid] != UINT32_MAX) {
        *out_is_slot = true;
        *out_sid = is->alloca_slot[vid];
        *out_disp = 0;
        return true;
    }
    uint32_t di = is->val_def_inst[vid];
    if (di == PIR_INVALID_ID) return false;
    const PirInst *d = &is->fn->insts.data[di];
    if (d->op == PIR_OP_PTR_ADD && d->operands[1].kind == PIR_OPER_IMM_INT &&
        d->operands[0].kind == PIR_OPER_VAL) {
        int64_t off = (int64_t)pir_isel_eval_imm_u64(&d->operands[1]);
        PirValueId bvid = p64_canon_val(is, d->operands[0].u.val);
        if (is->alloca_slot[bvid] != UINT32_MAX && off >= -32768 && off <= 32767) {
            *out_is_slot = true;
            *out_sid = is->alloca_slot[bvid];
            *out_disp = off;
            return true;
        }
        if (is->val_def_blk[vid] == cur_blk && is->val_uses[vid] == 1u &&
            off >= -32768 && off <= 32767) {
            *out_base = is->val_vreg[bvid];
            *out_disp = off;
            return true;
        }
    }
    return false;
}

static MCond emit_p64_int_cmp(P64Isel *is, const PirInst *cmp) {
    PirType cty = cmp->ty;
    uint8_t cw = type_width(cty);
    bool is_eq  = (cmp->op == PIR_OP_CMP_EQ   || cmp->op == PIR_OP_CMP_NE);
    bool is_uns = (cmp->op == PIR_OP_CMP_LT_U || cmp->op == PIR_OP_CMP_LE_U ||
                   cmp->op == PIR_OP_CMP_GT_U || cmp->op == PIR_OP_CMP_GE_U);
    bool is_u   = is_uns || is_eq;
    if (is_eq && (cw == 1u || cw == 2u)) {
        if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
            if (p64_is_known_sext(is, &cmp->operands[0], cw) &&
                !p64_is_known_zext(is, &cmp->operands[0], cw)) {
                is_u = false;
            }
        } else if (p64_is_known_sext(is, &cmp->operands[0], cw) &&
                   p64_is_known_sext(is, &cmp->operands[1], cw) &&
                   !(p64_is_known_zext(is, &cmp->operands[0], cw) &&
                     p64_is_known_zext(is, &cmp->operands[1], cw))) {
            is_u = false;
        }
    }

    bool emitted_imm = false;
    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
        uint64_t u = pir_isel_eval_imm_u64(&cmp->operands[1]);
        if (cw == 1u)      u = is_u ? (u & 0xFFu) : (uint64_t)(int64_t)(int8_t)u;
        else if (cw == 2u) u = is_u ? (u & 0xFFFFu) : (uint64_t)(int64_t)(int16_t)u;
        else if (cw == 4u) u = is_u ? (u & 0xFFFFFFFFu) : (uint64_t)(int64_t)(int32_t)u;

        if (is_eq && u == 0u && (cw == 1u || cw == 2u) &&
            !p64_is_known_zext(is, &cmp->operands[0], cw) &&
            !p64_is_known_sext(is, &cmp->operands[0], cw)) {
            /* andi. sets CR0 directly against 0 — no cmpdi needed! */
            MVReg a = mat_op(is, &cmp->operands[0], cty);
            MVReg tmp = new_gp(is, 8u);
            emit_mask_u(is, tmp, a, cw);
            emitted_imm = true;
        } else {
            uint8_t cmp_w = (cw == 4u) ? 4u : 8u;
            bool use_cmpwi_for_u0 = is_uns && u == 0u && p64_is_known_zext(is, &cmp->operands[0], 2u);
            if (is_uns && !use_cmpwi_for_u0) {
                if (u <= 65535u) {
                    MVReg ea = (cw == 1u || cw == 2u)
                               ? mat_ext(is, &cmp->operands[0], cty, cw, false)
                               : mat_op(is, &cmp->operands[0], cty);
                    emit(is, minst_make_2(MI_PPC_CMPLWI, cmp_w, is->cur_loc, mop_vreg_use(ea), mop_imm((int64_t)u)));
                    emitted_imm = true;
                }
            } else {
                int64_t sv = (cw == 4u) ? (int64_t)(int32_t)u : (int64_t)u;
                if (sv >= -32768 && sv <= 32767) {
                    MVReg ea = (cw == 1u || cw == 2u)
                               ? mat_ext(is, &cmp->operands[0], cty, cw, !is_u)
                               : mat_op(is, &cmp->operands[0], cty);
                    emit(is, minst_make_2(MI_PPC_CMPWI, cmp_w, is->cur_loc, mop_vreg_use(ea), mop_imm(sv)));
                    emitted_imm = true;
                } else if (is_eq && is_u && u <= 65535u) {
                    MVReg ea = (cw == 1u || cw == 2u)
                               ? mat_ext(is, &cmp->operands[0], cty, cw, false)
                               : mat_op(is, &cmp->operands[0], cty);
                    emit(is, minst_make_2(MI_PPC_CMPLWI, cmp_w, is->cur_loc, mop_vreg_use(ea), mop_imm((int64_t)u)));
                    emitted_imm = true;
                }
            }
        }
    }
    if (!emitted_imm) {
        MVReg ea = (cw == 1u || cw == 2u)
                   ? mat_ext(is, &cmp->operands[0], cty, cw, !is_u)
                   : mat_op(is, &cmp->operands[0], cty);
        MVReg eb = (cw == 1u || cw == 2u)
                   ? mat_ext(is, &cmp->operands[1], cty, cw, !is_u)
                   : mat_op(is, &cmp->operands[1], cty);
        bool both_nonneg = (cw <= 2u && is_u) ||
                           (p64_is_known_zext(is, &cmp->operands[0], 2u) &&
                            p64_is_known_zext(is, &cmp->operands[1], 2u));
        MOpcode cop = (is_uns && !both_nonneg) ? MI_PPC_CMPLW : MI_PPC_CMPW;
        emit(is, minst_make_2(cop, (cw == 4u) ? 4u : 8u, is->cur_loc, mop_vreg_use(ea), mop_vreg_use(eb)));
    }
    if (cmp->op == PIR_OP_CMP_NE) return MCOND_NE;
    if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LT_U) return MCOND_LT;
    if (cmp->op == PIR_OP_CMP_LE_S || cmp->op == PIR_OP_CMP_LE_U) return MCOND_LE;
    if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GT_U) return MCOND_GT;
    if (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U) return MCOND_GE;
    return MCOND_EQ;
}

static MCond emit_p64_fp_cmp(P64Isel *is, const PirInst *cmp) {
    MVReg a = mat_op(is, &cmp->operands[0], cmp->ty);
    MVReg b = mat_op(is, &cmp->operands[1], cmp->ty);
    emit(is, minst_make_2(MI_PPC_FCMPU, 8u, is->cur_loc, mop_vreg_use(a), mop_vreg_use(b)));
    switch ((unsigned)cmp->op) {
        case PIR_OP_FCMP_OEQ: return MCOND_EQ;
        case PIR_OP_FCMP_OLT: return MCOND_LT;
        case PIR_OP_FCMP_OGT: return MCOND_GT;
        case PIR_OP_FCMP_UNE: return MCOND_NE;
        case PIR_OP_FCMP_UGE: return MCOND_GE;
        case PIR_OP_FCMP_ULE: return MCOND_LE;
        case PIR_OP_FCMP_OLE: emit_cror(is, 2u, 0u, 2u); return MCOND_EQ;
        case PIR_OP_FCMP_OGE: emit_cror(is, 2u, 1u, 2u); return MCOND_EQ;
        case PIR_OP_FCMP_ONE: emit_cror(is, 2u, 0u, 1u); return MCOND_EQ;
        case PIR_OP_FCMP_UEQ: emit_cror(is, 2u, 2u, 3u); return MCOND_EQ;
        case PIR_OP_FCMP_ULT: emit_cror(is, 2u, 0u, 3u); return MCOND_EQ;
        default:              emit_cror(is, 2u, 1u, 3u); return MCOND_EQ;
    }
}

static void emit_p64_isel_gp(P64Isel *is, MVReg dst, MVReg tv, MVReg fv, MCond cc, uint8_t rw) {
    uint32_t bit = 2u;
    bool inv = false;
    switch (cc) {
        case MCOND_LT: case MCOND_CC: case MCOND_MI: bit = 0u; inv = false; break;
        case MCOND_GE: case MCOND_CS: case MCOND_PL: bit = 0u; inv = true;  break;
        case MCOND_GT: case MCOND_HI:                bit = 1u; inv = false; break;
        case MCOND_LE: case MCOND_LS:                bit = 1u; inv = true;  break;
        case MCOND_EQ:                               bit = 2u; inv = false; break;
        case MCOND_NE:                               bit = 2u; inv = true;  break;
        case MCOND_VS: case MCOND_P:                 bit = 3u; inv = false; break;
        case MCOND_VC: case MCOND_NP:                bit = 3u; inv = true;  break;
    }
    MInst m = minst_make_3(MI_PPC_ISEL, rw, is->cur_loc,
        mop_vreg_def(dst), mop_vreg_use(inv ? fv : tv), mop_vreg_use(inv ? tv : fv));
    m.aux_id = bit;
    emit(is, m);
}

static void emit_fcmp_set(P64Isel *is, PirOpcode op, MVReg dst, MVReg lhs, MVReg rhs) {
    emit(is, minst_make_2(MI_PPC_FCMPU, 8u, is->cur_loc, mop_vreg_use(lhs), mop_vreg_use(rhs)));
    MCond cc = MCOND_EQ;
    switch ((unsigned)op) {
        case PIR_OP_FCMP_OEQ: cc = MCOND_EQ; break;
        case PIR_OP_FCMP_OLT: cc = MCOND_LT; break;
        case PIR_OP_FCMP_OGT: cc = MCOND_GT; break;
        case PIR_OP_FCMP_UNE: cc = MCOND_NE; break;
        case PIR_OP_FCMP_UGE: cc = MCOND_GE; break;
        case PIR_OP_FCMP_ULE: cc = MCOND_LE; break;
        case PIR_OP_FCMP_OLE: emit_cror(is, 2u, 0u, 2u); cc = MCOND_EQ; break;
        case PIR_OP_FCMP_OGE: emit_cror(is, 2u, 1u, 2u); cc = MCOND_EQ; break;
        case PIR_OP_FCMP_ONE: emit_cror(is, 2u, 0u, 1u); cc = MCOND_EQ; break;
        case PIR_OP_FCMP_UEQ: emit_cror(is, 2u, 2u, 3u); cc = MCOND_EQ; break;
        case PIR_OP_FCMP_ULT: emit_cror(is, 2u, 0u, 3u); cc = MCOND_EQ; break;
        default:              emit_cror(is, 2u, 1u, 3u); cc = MCOND_EQ; break;
    }
    emit_setcc(is, dst, cc);
}

static void emit_fptoi(P64Isel *is, MVReg dst, MVReg src, uint8_t dst_w, bool is_signed,
                       bool is_sat, bool is_trap) {
    MVReg res = new_gp(is, 8u);
    uint32_t b_nan  = new_mblock(is);
    uint32_t b_ord  = new_mblock(is);
    uint32_t b_done = new_mblock(is);

    emit(is, minst_make_2(MI_PPC_FCMPU, 8u, is->cur_loc, mop_vreg_use(src), mop_vreg_use(src)));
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
        PirFptoiBounds b = pir_isel_fptoi_bounds(is_signed, dst_w);

        MVReg flo = new_fp(is, 8u);
        emit(is, minst_make_2(MI_PPC_LOAD_IMM_FP, 8u, is->cur_loc,
            mop_vreg_def(flo), mop_imm((int64_t)b.lo_f64_bits)));

        MVReg fhi = new_fp(is, 8u);
        emit(is, minst_make_2(MI_PPC_LOAD_IMM_FP, 8u, is->cur_loc,
            mop_vreg_def(fhi), mop_imm((int64_t)b.hi_f64_bits)));

        uint32_t b_trap = new_mblock(is);
        uint32_t b_chk2 = new_mblock(is);
        uint32_t b_conv = new_mblock(is);

        emit(is, minst_make_2(MI_PPC_FCMPU, 8u, is->cur_loc, mop_vreg_use(src), mop_vreg_use(flo)));
        emit_bc(is, b.lo_use_lt ? MCOND_LT : MCOND_LE, b_trap);
        emit_b(is, b_chk2);

        is->cur_mblk = b_chk2;
        emit(is, minst_make_2(MI_PPC_FCMPU, 8u, is->cur_loc, mop_vreg_use(src), mop_vreg_use(fhi)));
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

static void emit_itofp(P64Isel *is, MVReg dst, const PirOperand *src_op, PirType src_ty,
                       uint8_t src_w, uint8_t dst_w, bool is_signed) {
    MVReg ext = mat_ext(is, src_op, src_ty, src_w, is_signed);
    MVReg ftmp = new_fp(is, 8u);
    emit_uop(is, MI_PPC_FCTIWZ, ftmp, ext, 8u, 6u);
    uint32_t aux = is_signed ? ((dst_w == 4u) ? 1u : 0u) : ((dst_w == 4u) ? 3u : 2u);
    emit_uop(is, MI_PPC_FCTIWZ, dst, ftmp, dst_w, aux);
}

static void emit_arith_trap(P64Isel *is, PirOpcode op, MVReg dst,
                            const PirOperand *lhs_op, const PirOperand *rhs_op, PirType ty,
                            uint8_t width, bool is_signed) {
    MVReg ea = mat_ext(is, lhs_op, ty, width, is_signed);
    MVReg eb = mat_ext(is, rhs_op, ty, width, is_signed);
    MOpcode mop = (op == PIR_OP_ADD) ? MI_PPC_ADD
                : (op == PIR_OP_SUB) ? MI_PPC_SUB : MI_PPC_MULLW;
    emit_rr(is, mop, dst, ea, eb, 8u);

    if (width < 8u) {
        MVReg chk = new_gp(is, 8u);
        if (is_signed) emit_sext(is, chk, dst, width);
        else           emit_mask_u(is, chk, dst, width);
        emit_int_cmp(is, dst, chk, 8u, false);
        emit_bc_trap(is, MCOND_NE);
        return;
    }
    if (op == PIR_OP_MUL) {
        MVReg hi = new_gp(is, 8u);
        emit_rr(is, is_signed ? MI_PPC_MULHW : MI_PPC_MULHWU, hi, ea, eb, 8u);
        if (is_signed) {
            MVReg sgn = new_gp(is, 8u);
            emit_ri(is, MI_PPC_SRAWI, sgn, dst, 63, 8u);
            emit_int_cmp(is, hi, sgn, 8u, false);
        } else {
            emit(is, minst_make_2(MI_PPC_CMPWI, 8u, is->cur_loc, mop_vreg_use(hi), mop_imm(0)));
        }
        emit_bc_trap(is, MCOND_NE);
        return;
    }
    if (!is_signed) {
        if (op == PIR_OP_ADD) emit_int_cmp(is, dst, ea, 8u, true);
        else                  emit_int_cmp(is, ea, eb, 8u, true);
        emit_bc_trap(is, MCOND_LT);
        return;
    }
    MVReg x1 = new_gp(is, 8u), x2 = new_gp(is, 8u), x3 = new_gp(is, 8u);
    emit_rr(is, MI_PPC_XOR, x1, op == PIR_OP_ADD ? dst : ea, op == PIR_OP_ADD ? ea : eb, 8u);
    emit_rr(is, MI_PPC_XOR, x2, op == PIR_OP_ADD ? dst : ea, op == PIR_OP_ADD ? eb : dst, 8u);
    emit_rr(is, MI_PPC_AND, x3, x1, x2, 8u);
    emit(is, minst_make_2(MI_PPC_CMPWI, 8u, is->cur_loc, mop_vreg_use(x3), mop_imm(0)));
    emit_bc_trap(is, MCOND_LT);
}

static void emit_div_rem(P64Isel *is, uint32_t inst_idx, const PirInst *inst, MVReg dst, uint8_t width) {
    PirOpcode op   = inst->op;
    uint32_t flags = inst->flags;
    bool is_signed = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem    = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    uint8_t op_w   = (width == 8u) ? 8u : 4u;

    /* Same-block DIV + REM fusion: reuse quotient q -> rem = a - q * b. */
    if (is_rem && is->div_for_rem && is->div_for_rem[inst_idx] != PIR_INVALID_ID) {
        const PirInst *di = &is->fn->insts.data[is->div_for_rem[inst_idx]];
        MVReg q = is->val_vreg[di->results[0]];
        MVReg a = mat_op(is, &inst->operands[0], inst->ty);
        MVReg b = mat_op(is, &inst->operands[1], inst->ty);
        MVReg p = new_gp(is, op_w);
        emit_rr(is, MI_PPC_MULLW, p, q, b, op_w);
        emit_rr(is, MI_PPC_SUB, dst, a, p, op_w);
        return;
    }

    /* Unsigned constant power-of-2 divisor strength reduction. */
    if (!is_signed && inst->operands[1].kind == PIR_OPER_IMM_INT) {
        uint64_t kv = pir_isel_eval_imm_u64(&inst->operands[1]);
        uint64_t k = (width == 1u) ? (kv & 0xFFu) : (width == 2u) ? (kv & 0xFFFFu)
                   : (width == 4u) ? (kv & UINT64_C(0xFFFFFFFF)) : kv;
        uint32_t sh = 0u;
        if (p64_is_pow2_u64(k, &sh)) {
            if (!is_rem) {
                MVReg a = (width < 4u) ? mat_ext(is, &inst->operands[0], inst->ty, width, false)
                                       : mat_op(is, &inst->operands[0], inst->ty);
                if (sh == 0u) emit_copy_v(is, dst, a, op_w);
                else          emit_ri(is, MI_PPC_SRWI, dst, a, (int64_t)sh, op_w);
                return;
            }
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            uint64_t mask = k - 1u;
            if (mask == 0u) {
                emit_li(is, dst, 0, 8u);
            } else if (mask <= 65535u) {
                emit_ri(is, MI_PPC_ANDI, dst, a, (int64_t)mask, op_w);
            } else if (mask == UINT64_C(0xFFFFFFFF)) {
                emit_mask_u(is, dst, a, 4u);
            } else {
                MVReg m = new_gp(is, 8u);
                emit_li(is, m, (int64_t)mask, 8u);
                emit_rr(is, MI_PPC_AND, dst, a, m, op_w);
            }
            return;
        }
    }

    bool trap_zero = (flags & PIR_FLAG_UNSAFE) == 0u;
    bool do_wrap   = (flags & PIR_FLAG_WRAP) != 0u;
    bool trap_ovf  = is_signed && !do_wrap && ((flags & PIR_FLAG_UNSAFE) == 0u);

    /* For width == 4u, divw/divwu/cmpw/cmpwi/mullw/subf operate strictly on the low 32 bits. */
    MVReg a = (width < 4u) ? mat_ext(is, &inst->operands[0], inst->ty, width, is_signed)
                           : mat_op(is, &inst->operands[0], inst->ty);
    MVReg b = (width < 4u) ? mat_ext(is, &inst->operands[1], inst->ty, width, is_signed)
                           : mat_op(is, &inst->operands[1], inst->ty);

    if (trap_zero) {
        emit(is, minst_make_2(MI_PPC_CMPWI, op_w, is->cur_loc, mop_vreg_use(b), mop_imm(0)));
        emit_bc_trap(is, MCOND_EQ);
    }

    if (is_signed && (trap_ovf || do_wrap)) {
        int64_t min_v = (width == 1u) ? -128 : (width == 2u) ? -32768
                      : (width == 4u) ? -2147483648LL : (-9223372036854775807LL - 1LL);
        MVReg res       = new_gp(is, op_w);
        uint32_t b_m1   = new_mblock(is);
        uint32_t b_ovf  = new_mblock(is);
        uint32_t b_norm = new_mblock(is);
        uint32_t b_done = new_mblock(is);

        emit(is, minst_make_2(MI_PPC_CMPWI, op_w, is->cur_loc, mop_vreg_use(b), mop_imm(-1)));
        emit_bc(is, MCOND_EQ, b_m1);
        emit_b(is, b_norm);

        is->cur_mblk = b_m1;
        MVReg vmin = new_gp(is, 8u);
        emit_li(is, vmin, min_v, 8u);
        emit_int_cmp(is, a, vmin, op_w, false);
        emit_bc(is, MCOND_EQ, b_ovf);
        emit_b(is, b_norm);

        is->cur_mblk = b_ovf;
        if (trap_ovf) {
            emit_trap(is);
        } else {
            emit_li(is, res, is_rem ? 0 : min_v, 8u);
            emit_b(is, b_done);
        }

        is->cur_mblk = b_norm;
        if (is_rem) {
            MVReg q = new_gp(is, op_w);
            MVReg p = new_gp(is, op_w);
            emit_rr(is, MI_PPC_DIVW, q, a, b, op_w);
            emit_rr(is, MI_PPC_MULLW, p, q, b, op_w);
            emit_rr(is, MI_PPC_SUB, res, a, p, op_w);
        } else {
            emit_rr(is, MI_PPC_DIVW, res, a, b, op_w);
        }
        emit_b(is, b_done);

        is->cur_mblk = b_done;
        emit_copy_v(is, dst, res, op_w);
        return;
    }

    if (is_rem) {
        MVReg q = new_gp(is, op_w);
        MVReg p = new_gp(is, op_w);
        emit_rr(is, is_signed ? MI_PPC_DIVW : MI_PPC_DIVWU, q, a, b, op_w);
        emit_rr(is, MI_PPC_MULLW, p, q, b, op_w);
        emit_rr(is, MI_PPC_SUB, dst, a, p, op_w);
    } else {
        emit_rr(is, is_signed ? MI_PPC_DIVW : MI_PPC_DIVWU, dst, a, b, op_w);
    }
}

static void emit_shift(P64Isel *is, const PirInst *inst, MVReg dst, uint8_t width) {
    PirOpcode op   = inst->op;
    uint32_t flags = inst->flags;
    bool is_sar = (op == PIR_OP_SAR);
    bool is_shr = (op == PIR_OP_SHR);
    uint8_t op_w = (width == 8u) ? 8u : 4u;
    uint32_t bits = (uint32_t)width * 8u;

    MVReg a;
    if (is_sar && width < 4u)      a = mat_ext(is, &inst->operands[0], inst->ty, width, true);
    else if (is_shr && width < 4u) a = mat_ext(is, &inst->operands[0], inst->ty, width, false);
    else                           a = mat_op(is, &inst->operands[0], inst->ty);

    MVReg sh;
    if ((flags & PIR_FLAG_TRAP) != 0u) {
        sh = (width < 4u) ? mat_ext(is, &inst->operands[1], inst->ty, width, false)
                          : mat_op(is, &inst->operands[1], inst->ty);
        emit(is, minst_make_2(MI_PPC_CMPLWI, op_w, is->cur_loc, mop_vreg_use(sh), mop_imm((int64_t)bits)));
        emit_bc_trap(is, MCOND_GE);
    } else {
        sh = mat_op(is, &inst->operands[1], inst->ty);
    }

    MVReg msh = new_gp(is, 8u);
    emit_ri(is, MI_PPC_ANDI, msh, sh, (int64_t)(bits - 1u), 8u);

    MOpcode mop = (op == PIR_OP_SHL) ? MI_PPC_SLW : (is_shr ? MI_PPC_SRW : MI_PPC_SRAW);
    emit_rr(is, mop, dst, a, msh, op_w);
}

static void emit_call(P64Isel *is, const PirInst *inst, bool is_indirect) {
    is->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(is->mod, inst, &csig);
    const PirFunction *callee_fn = csig.callee_fn;
    const PirSigDef   *callee_sig = csig.callee_sig;
    const char        *callee_name = (!is_indirect && inst->operands[0].u.sym.name)
                                     ? inst->operands[0].u.sym.name : "";
    bool is_vararg               = csig.is_variadic;
    PirCabiRetInfo cabi_ret      = csig.cabi_ret;

    /* Both PIR_OP_CALL (op0 = callee sym) and PIR_OP_CALL_INDIRECT (op0 = fn ptr) start args at 1 */
    uint32_t arg_start = 1u;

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
    uint32_t vec_i = 0u;
    uint64_t out_bytes = 64u;
    uint32_t fixed_n = is_vararg
                       ? ((call_multi_ret && csig.fixed_count > 0u) ? (csig.fixed_count - 1u) : csig.fixed_count)
                       : nargs;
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
        if (arg_ty[i].kind == PIR_TYPE_VECTOR) {
            uint8_t vbytes = (uint8_t)(pir_vec_bits(arg_ty[i].u.vec) / 8u);
            if (vbytes >= 16u && (slot & 1u) != 0u) slot++;
            vec_i++;
            slot += (vbytes >= 16u) ? 2u : 1u;
            if ((uint64_t)slot * 8u > out_bytes) out_bytes = (uint64_t)slot * 8u;
            i++;
            continue;
        }
        if (pir_isel_is_fp_type(arg_ty[i])) fp_i++;
        slot++;
        if ((uint64_t)slot * 8u > out_bytes) out_bytes = (uint64_t)slot * 8u;
        i++;
    }
    if (out_bytes > is->mf->max_out_args_bytes) {
        is->mf->max_out_args_bytes = out_bytes;
    }

    if (is->mf->has_alloca_dyn) {
        emit(is, minst_make_1(MI_CALL_ADJ_DOWN, 8u, is->cur_loc, mop_imm((int64_t)out_bytes)));
    }

    /* Pass 2: store stack args and collect GP/FP/VR register args. */
    typedef struct { MPReg preg; MVReg vreg; uint8_t width; } RegArg;
    RegArg reg_args[48];
    uint32_t n_reg_args = 0u;

    slot = 0u;
    fp_i = 0u;
    vec_i = 0u;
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
                emit(is, minst_make_3(MI_COPY_OUTARG_MEM, 8u, is->cur_loc,
                    mop_vreg_use(sp_src), mop_imm((int64_t)((uint64_t)(slot + reg_slots) * 8u)), mop_imm((int64_t)rem_sz)));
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
                    emit(is, minst_make_2(MI_STORE_OUTARG, 4u, is->cur_loc,
                        mop_vreg_use(arg_v[i + k]), mop_imm((int64_t)(base_byte + (uint64_t)k * 4u))));
                }
            }
            slot += ((uint32_t)gw + 1u) / 2u;
            i += gw;
            continue;
        }

        if (arg_ty[i].kind == PIR_TYPE_VECTOR) {
            is->mf->has_vec = true;
            uint8_t vbytes = (uint8_t)(pir_vec_bits(arg_ty[i].u.vec) / 8u);
            MVecArr varr = pir_isel_vec_to_arr(arg_ty[i].u.vec);
            if (vbytes >= 16u && (slot & 1u) != 0u) slot++;
            bool is_va_arg = (is_vararg && i >= fixed_n);
            if (vec_i < 12u) {
                reg_args[n_reg_args++] = (RegArg){ PPC_FP(2u + vec_i), arg_v[i], 16u };
            }
            if (vec_i >= 12u || is_va_arg) {
                if (vbytes >= 16u) {
                    emit(is, minst_make_2(MI_STORE_OUTARG, 16u, is->cur_loc,
                        mop_vreg_use(arg_v[i]), mop_imm((int64_t)((uint64_t)slot * 8u))));
                    if (is_va_arg && slot < 8u) {
                        MVReg lo_g = new_gp(is, 8u);
                        MVReg hi_g = new_gp(is, 8u);
                        MInst t0 = minst_make_3(MI_VEC_TO_GP, 8u, is->cur_loc,
                            mop_vreg_def(lo_g), mop_vreg_use(arg_v[i]), mop_imm(0));
                        t0.arr = varr; emit(is, t0);
                        MInst t1 = minst_make_3(MI_VEC_TO_GP, 8u, is->cur_loc,
                            mop_vreg_def(hi_g), mop_vreg_use(arg_v[i]), mop_imm(1));
                        t1.arr = varr; emit(is, t1);
                        reg_args[n_reg_args++] = (RegArg){ PPC_GP(3u + slot), lo_g, 8u };
                        if (slot + 1u < 8u) {
                            reg_args[n_reg_args++] = (RegArg){ PPC_GP(4u + slot), hi_g, 8u };
                        }
                    }
                } else {
                    MVReg lo_g = new_gp(is, 8u);
                    MInst t0 = minst_make_3(MI_VEC_TO_GP, 8u, is->cur_loc,
                        mop_vreg_def(lo_g), mop_vreg_use(arg_v[i]), mop_imm(0));
                    t0.arr = varr; emit(is, t0);
                    if (is_va_arg && slot < 8u) {
                        reg_args[n_reg_args++] = (RegArg){ PPC_GP(3u + slot), lo_g, 8u };
                    }
                    emit(is, minst_make_2(MI_STORE_OUTARG, 8u, is->cur_loc,
                        mop_vreg_use(lo_g), mop_imm((int64_t)((uint64_t)slot * 8u))));
                }
            }
            vec_i++;
            slot += (vbytes >= 16u) ? 2u : 1u;
            i++;
            continue;
        }

        if (pir_isel_is_fp_type(arg_ty[i])) {
            uint8_t fw = (arg_ty[i].u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
            MVReg fv = arg_v[i];
            bool put_in_fp = (fp_i < 13u);
            if (put_in_fp) {
                reg_args[n_reg_args++] = (RegArg){ PPC_FP(1u + fp_i), fv, fw };
                fp_i++;
            } else {
                MInst st = minst_make_2(MI_STORE_OUTARG, fw, is->cur_loc,
                    mop_vreg_use(fv), mop_imm((int64_t)((uint64_t)slot * 8u)));
                emit(is, st);
            }
            if (is_vararg) {
                if (slot < 8u) {
                    MVReg gv = new_gp(is, 8u);
                    emit_uop(is, MI_PPC_FCTIWZ, gv, fv, 8u, 7u); /* mffprd */
                    reg_args[n_reg_args++] = (RegArg){ PPC_GP(3u + slot), gv, 8u };
                } else if (put_in_fp) {
                    emit(is, minst_make_2(MI_STORE_OUTARG, fw, is->cur_loc,
                        mop_vreg_use(fv), mop_imm((int64_t)((uint64_t)slot * 8u))));
                }
            }
            slot++;
            i++;
            continue;
        }

        MVReg gv = arg_v[i];
        uint8_t tw = type_width(arg_ty[i]);
        if (tw < 4u) {
            bool sgn = (pattr & PIR_PATTR_SIGNEXT) != 0u;
            if (!(sgn ? p64_is_known_sext(is, op, tw) : p64_is_known_zext(is, op, tw))) {
                MVReg ev = new_gp(is, 8u);
                if (sgn) emit_sext(is, ev, gv, tw);
                else     emit_mask_u(is, ev, gv, tw);
                gv = ev;
            }
        } else if (tw == 4u) {
            bool zxt = (pattr & PIR_PATTR_ZEROEXT) != 0u;
            if (!(zxt ? p64_is_known_zext(is, op, 4u) : p64_is_known_sext(is, op, 4u))) {
                MVReg ev = new_gp(is, 8u);
                if (zxt) emit_mask_u(is, ev, gv, 4u);
                else     emit_sext(is, ev, gv, 4u);
                gv = ev;
            }
        }
        if (slot < 8u) {
            reg_args[n_reg_args++] = (RegArg){ PPC_GP(3u + slot), gv, 8u };
        } else {
            emit(is, minst_make_2(MI_STORE_OUTARG, 8u, is->cur_loc,
                mop_vreg_use(gv), mop_imm((int64_t)((uint64_t)slot * 8u))));
        }
        slot++;
        i++;
    }

    for (uint32_t k = 0u; k < n_reg_args; ++k) {
        emit_copy_to_preg(is, reg_args[k].preg, reg_args[k].vreg, reg_args[k].width);
    }

    if (is_indirect) {
        MInst ic = minst_make_1(MI_PPC_CALL_IND, 8u, is->cur_loc, mop_vreg_use(fn_ptr_v));
        ic.is_call = true;
        emit(is, ic);
    } else {
        MInst c = minst_make_1(MI_PPC_CALL, 8u, is->cur_loc, mop_sym(callee_name, 0, true, false, false));
        c.is_call = true;
        emit(is, c);
    }

    if (is->mf->has_alloca_dyn) {
        emit(is, minst_make_1(MI_CALL_ADJ_UP, 8u, is->cur_loc, mop_imm((int64_t)out_bytes)));
    }

    if (call_multi_ret) {
        uint32_t gp_r = 0u, fp_r = 0u;
        MVReg rv[8];
        for (uint32_t r = 0u; r < cabi_ret.reg_count; ++r) {
            PirType rt = cabi_ret.regs[r];
            bool rfp = pir_isel_is_fp_type(rt);
            uint8_t rw = type_width(rt);
            rv[r] = rfp ? new_fp(is, rw) : new_gp(is, 8u);
            MPReg pr = rfp ? PPC_FP(1u + fp_r++) : PPC_GP(3u + gp_r++);
            emit_copy_from_preg(is, rv[r], pr, rfp ? rw : 8u);
        }
        for (uint32_t r = 0u; r < cabi_ret.reg_count; ++r) {
            PirType rt = cabi_ret.regs[r];
            bool rfp = pir_isel_is_fp_type(rt);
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
        if (inst->ty.kind == PIR_TYPE_VECTOR) {
            is->mf->has_vec = true;
            emit_copy_from_preg(is, dst, PPC_FP(2u), 16u);
        } else if (pir_isel_is_fp_type(inst->ty)) {
            emit_copy_from_preg(is, dst, PPC_F1, type_width(inst->ty));
        } else {
            emit_copy_from_preg(is, dst, PPC_R3, reg_width(inst->ty));
        }
    }

    free(arg_v);
    free(arg_ty);
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    P64Isel *is = (P64Isel *)ctx;
    is->cur_loc = loc;
    return mat_op(is, op, op->type);
}

static void vec_emit_scalar_div_rem(void *ctx, PirOpcode op, PirType el_ty, uint32_t flags,
                                    MVReg la, MVReg lb, MVReg dst, uint32_t loc) {
    P64Isel *is = (P64Isel *)ctx;
    is->cur_loc = loc;
    uint8_t width = type_width(el_ty);
    bool is_signed = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem    = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    uint8_t op_w   = (width == 8u) ? 8u : 4u;
    bool trap_zero = (flags & PIR_FLAG_UNSAFE) == 0u;
    bool do_wrap   = (flags & PIR_FLAG_WRAP) != 0u;
    bool trap_ovf  = is_signed && !do_wrap && ((flags & PIR_FLAG_UNSAFE) == 0u);

    if (trap_zero) {
        emit(is, minst_make_2(MI_PPC_CMPWI, op_w, loc, mop_vreg_use(lb), mop_imm(0)));
        emit_bc_trap(is, MCOND_EQ);
    }

    if (is_signed && (trap_ovf || do_wrap)) {
        int64_t min_v = (width == 1u) ? -128 : (width == 2u) ? -32768
                      : (width == 4u) ? -2147483648LL : (-9223372036854775807LL - 1LL);
        MVReg res       = new_gp(is, op_w);
        uint32_t b_m1   = new_mblock(is);
        uint32_t b_ovf  = new_mblock(is);
        uint32_t b_norm = new_mblock(is);
        uint32_t b_done = new_mblock(is);

        emit(is, minst_make_2(MI_PPC_CMPWI, op_w, loc, mop_vreg_use(lb), mop_imm(-1)));
        emit_bc(is, MCOND_EQ, b_m1);
        emit_b(is, b_norm);

        is->cur_mblk = b_m1;
        MVReg vmin = new_gp(is, 8u);
        emit_li(is, vmin, min_v, 8u);
        emit_int_cmp(is, la, vmin, op_w, false);
        emit_bc(is, MCOND_EQ, b_ovf);
        emit_b(is, b_norm);

        is->cur_mblk = b_ovf;
        if (trap_ovf) {
            emit_trap(is);
        } else {
            emit_li(is, res, is_rem ? 0 : min_v, 8u);
            emit_b(is, b_done);
        }

        is->cur_mblk = b_norm;
        if (is_rem) {
            MVReg q = new_gp(is, op_w);
            MVReg p = new_gp(is, op_w);
            emit_rr(is, MI_PPC_DIVW, q, la, lb, op_w);
            emit_rr(is, MI_PPC_MULLW, p, q, lb, op_w);
            emit_rr(is, MI_PPC_SUB, res, la, p, op_w);
        } else {
            emit_rr(is, MI_PPC_DIVW, res, la, lb, op_w);
        }
        emit_b(is, b_done);

        is->cur_mblk = b_done;
        emit_copy_v(is, dst, res, op_w);
        return;
    }

    if (is_rem) {
        MVReg q = new_gp(is, op_w);
        MVReg p = new_gp(is, op_w);
        emit_rr(is, is_signed ? MI_PPC_DIVW : MI_PPC_DIVWU, q, la, lb, op_w);
        emit_rr(is, MI_PPC_MULLW, p, q, lb, op_w);
        emit_rr(is, MI_PPC_SUB, dst, la, p, op_w);
    } else {
        emit_rr(is, is_signed ? MI_PPC_DIVW : MI_PPC_DIVWU, dst, la, lb, op_w);
    }
}

static void vec_emit_scalar_fptoi(void *ctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                  uint32_t flags, MVReg src, MVReg dst, uint32_t loc) {
    (void)src_ty;
    (void)flags;
    P64Isel *is = (P64Isel *)ctx;
    is->cur_loc = loc;
    uint8_t dst_w = type_width(dst_ty);
    MVReg ftmp = new_fp(is, 8u);
    MVReg res  = new_gp(is, 8u);
    emit_uop(is, MI_PPC_FCTIWZ, ftmp, src, 8u, is_signed ? 4u : 5u);
    emit_uop(is, MI_PPC_FCTIWZ, res, ftmp, 8u, 7u);
    if (is_signed) {
        /* POWER8 fctidz maps NaN -> INT64_MIN; PIR [sat] requires NaN -> 0. */
        MVReg zv = new_gp(is, 8u);
        MVReg cl = new_gp(is, 8u);
        emit_li(is, zv, 0, 8u);
        emit(is, minst_make_2(MI_PPC_FCMPU, 8u, loc, mop_vreg_use(src), mop_vreg_use(src)));
        emit_p64_isel_gp(is, cl, zv, res, MCOND_VS, 8u);
        res = cl;
    }
    if (dst_w < 8u) {
        int64_t lo_i = is_signed ? -(INT64_C(1) << (dst_w * 8u - 1u)) : 0;
        int64_t hi_i = is_signed ? ((INT64_C(1) << (dst_w * 8u - 1u)) - 1)
                                 : ((INT64_C(1) << (dst_w * 8u)) - 1);
        if (is_signed) {
            MVReg vlo = new_gp(is, 8u);
            MVReg cl1 = new_gp(is, 8u);
            emit_li(is, vlo, lo_i, 8u);
            emit_int_cmp(is, res, vlo, 8u, false);
            emit_p64_isel_gp(is, cl1, vlo, res, MCOND_LT, 8u);
            res = cl1;
        }
        MVReg vhi = new_gp(is, 8u);
        MVReg cl2 = new_gp(is, 8u);
        emit_li(is, vhi, hi_i, 8u);
        emit_int_cmp(is, res, vhi, 8u, !is_signed);
        emit_p64_isel_gp(is, cl2, vhi, res, MCOND_GT, 8u);
        res = cl2;
    }
    emit_copy_v(is, dst, res, (dst_w == 8u) ? 8u : 4u);
}

static void vec_emit_scalar_itofp(void *ctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                  MVReg src, MVReg dst, uint32_t loc) {
    (void)src_ty;
    P64Isel *is = (P64Isel *)ctx;
    is->cur_loc = loc;
    uint8_t dst_w = type_width(dst_ty);
    MVReg ftmp = new_fp(is, 8u);
    emit_uop(is, MI_PPC_FCTIWZ, ftmp, src, 8u, 6u);
    uint32_t aux = is_signed ? ((dst_w == 4u) ? 1u : 0u) : ((dst_w == 4u) ? 3u : 2u);
    emit_uop(is, MI_PPC_FCTIWZ, dst, ftmp, dst_w, aux);
}

static bool lower_vec_branching_inst(P64Isel *is, const PirInst *inst, MVReg dst) {
    if (inst->ty.kind != PIR_TYPE_VECTOR) return false;
    if (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_DIV_U ||
        inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U) {
        is->mf->has_vec = true;
        PirVecType vt = inst->ty.u.vec;
        MVecArr arr = pir_isel_vec_to_arr(vt);
        PirScalarType el = pir_vec_elem_scalar(vt);
        PirType el_ty = pir_type_scalar(el);
        uint32_t lanes = pir_vec_lanes(vt);
        uint8_t ew = reg_width(el_ty);
        bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
        MVReg va = mat_op(is, &inst->operands[0], inst->ty);
        MVReg vb = mat_op(is, &inst->operands[1], inst->ty);
        MVReg acc = MVREG_NONE;
        for (uint32_t l = 0u; l < lanes; ++l) {
            MVReg la = new_gp(is, ew);
            MVReg lb = new_gp(is, ew);
            MVReg lr = new_gp(is, ew);
            MInst ea = minst_make_3(MI_VEC_EXTRACT, 16u, is->cur_loc, mop_vreg_def(la), mop_vreg_use(va), mop_imm((int64_t)l));
            ea.arr = arr; ea.is_signed = is_s; emit(is, ea);
            MInst eb = minst_make_3(MI_VEC_EXTRACT, 16u, is->cur_loc, mop_vreg_def(lb), mop_vreg_use(vb), mop_imm((int64_t)l));
            eb.arr = arr; eb.is_signed = is_s; emit(is, eb);
            vec_emit_scalar_div_rem(is, inst->op, el_ty, inst->flags, la, lb, lr, is->cur_loc);
            MVReg nxt = (l + 1u == lanes) ? dst : mfunc_new_vreg(is->mf, MREG_CLASS_FP, 16u);
            if (l == 0u) {
                MInst sp = minst_make_2(MI_VEC_SPLAT, 16u, is->cur_loc, mop_vreg_def(nxt), mop_vreg_use(lr));
                sp.arr = arr; emit(is, sp);
            } else {
                MInst ii = minst_make_4(MI_VEC_INSERT, 16u, is->cur_loc, mop_vreg_def(nxt), mop_vreg_use(acc),
                                        mop_vreg_use(lr), mop_imm((int64_t)l));
                ii.arr = arr; emit(is, ii);
            }
            acc = nxt;
        }
        return true;
    }
    if ((inst->op == PIR_OP_FPTOSI || inst->op == PIR_OP_FPTOUI) &&
        (inst->flags & PIR_FLAG_TRAP) != 0u) {
        is->mf->has_vec = true;
        bool is_s = (inst->op == PIR_OP_FPTOSI);
        PirVecType svt = inst->operands[0].type.u.vec;
        PirVecType dvt = inst->ty.u.vec;
        MVecArr sarr = pir_isel_vec_to_arr(svt);
        MVecArr darr = pir_isel_vec_to_arr(dvt);
        PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
        PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
        uint32_t lanes = pir_vec_lanes(dvt);
        uint8_t sw = type_width(sel_ty);
        uint8_t dw = reg_width(del_ty);
        MVReg src = mat_op(is, &inst->operands[0], inst->operands[0].type);
        MVReg acc = MVREG_NONE;
        for (uint32_t l = 0u; l < lanes; ++l) {
            MVReg ls = new_fp(is, sw);
            MVReg ld = new_gp(is, dw);
            MInst ex = minst_make_3(MI_VEC_EXTRACT, 16u, is->cur_loc, mop_vreg_def(ls), mop_vreg_use(src), mop_imm((int64_t)l));
            ex.arr = sarr; ex.aux_id = 1u; emit(is, ex);
            emit_fptoi(is, ld, ls, type_width(del_ty), is_s, false, true);
            MVReg nxt = (l + 1u == lanes) ? dst : mfunc_new_vreg(is->mf, MREG_CLASS_FP, 16u);
            if (l == 0u) {
                MInst sp = minst_make_2(MI_VEC_SPLAT, 16u, is->cur_loc, mop_vreg_def(nxt), mop_vreg_use(ld));
                sp.arr = darr; emit(is, sp);
            } else {
                MInst ii = minst_make_4(MI_VEC_INSERT, 16u, is->cur_loc, mop_vreg_def(nxt), mop_vreg_use(acc),
                                        mop_vreg_use(ld), mop_imm((int64_t)l));
                ii.arr = darr; emit(is, ii);
            }
            acc = nxt;
        }
        return true;
    }
    return false;
}

static void emit_branch_pcopy(P64Isel *is, const PirBranchTarget *bt) {
    pir_isel_emit_branch_pcopy(is->mf, is->fn, is->cur_mblk, is->val_vreg, bt, is->cur_loc, mat_op_cb, is);
}

static bool lower_inst(P64Isel *is, uint32_t cur_blk, uint32_t inst_idx, const PirInst *inst) {
    is->cur_loc = inst->loc_idx;
    if (is->inst_fused && is->inst_fused[inst_idx]) return true;
    MVReg dst = (inst->results[0] != PIR_INVALID_ID) ? is->val_vreg[inst->results[0]] : MVREG_NONE;

    if (lower_vec_branching_inst(is, inst, dst)) return true;

    if (inst->op != PIR_OP_LOAD && inst->op != PIR_OP_STORE &&
        inst->op != PIR_OP_CALL && inst->op != PIR_OP_CALL_INDIRECT &&
        inst->op != PIR_OP_RET  && inst->op != PIR_OP_ATOMIC_LOAD &&
        inst->op != PIR_OP_ATOMIC_STORE) {
        PirVecIselHooks vh;
        vh.mf                  = is->mf;
        vh.fn                  = is->fn;
        vh.cur_mblk            = is->cur_mblk;
        vh.ctx                 = is;
        vh.mat_op              = mat_op_cb;
        vh.emit_scalar_div_rem = NULL;
        vh.emit_scalar_fptoi   = vec_emit_scalar_fptoi;
        vh.emit_scalar_itofp   = vec_emit_scalar_itofp;
        if (pir_isel_emit_vec_inst(&vh, inst, dst, is->cur_loc)) {
            return true;
        }
    }

    uint8_t w = type_width(inst->ty);
    uint8_t rw = reg_width(inst->ty);

    switch (inst->op) {
        case PIR_OP_CONST: {
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_INT) {
                uint64_t u = pir_isel_eval_imm_u64(op);
                emit_li(is, dst, (int64_t)u, 8u);
                return true;
            }
            if (op->kind == PIR_OPER_IMM_FLOAT) {
                uint64_t bits = (w == 4u)
                    ? (op->u.imm_float.has_f32_bits ? (uint64_t)op->u.imm_float.f32_bits
                                                    : (uint64_t)(uint32_t)(op->u.imm_float.bits & 0xFFFFFFFFu))
                    : op->u.imm_float.bits;
                emit(is, minst_make_2(MI_PPC_LOAD_IMM_FP, w, is->cur_loc,
                    mop_vreg_def(dst), mop_imm((int64_t)bits)));
                return true;
            }
            if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(is, dst, op->u.sym.name, op->u.sym.offset);
                return true;
            }
            MVReg v = mat_op(is, op, inst->ty);
            emit_copy_v(is, dst, v, pir_isel_is_fp_type(inst->ty) ? w : rw);
            return true;
        }

        case PIR_OP_ADDR: {
            emit_sym_addr(is, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset);
            return true;
        }

        case PIR_OP_ADD: {
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                emit_arith_trap(is, PIR_OP_ADD, dst, &inst->operands[0], &inst->operands[1],
                                inst->ty, w, (inst->flags & PIR_FLAG_TRAP_S) != 0u);
                return true;
            }
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                if (w == 1u)      imm = (int8_t)imm;
                else if (w == 2u) imm = (int16_t)imm;
                else if (w == 4u) imm = (int32_t)imm;
                if (imm == 0) {
                    emit_copy_v(is, dst, a, rw);
                    return true;
                }
                if (imm >= -32768 && imm <= 32767) {
                    emit_ri(is, MI_PPC_ADDI, dst, a, imm, rw);
                    return true;
                }
            }
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_rr(is, MI_PPC_ADD, dst, a, b, rw);
            return true;
        }

        case PIR_OP_SUB: {
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                emit_arith_trap(is, PIR_OP_SUB, dst, &inst->operands[0], &inst->operands[1],
                                inst->ty, w, (inst->flags & PIR_FLAG_TRAP_S) != 0u);
                return true;
            }
            if (inst->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u64(&inst->operands[0]) == 0u) {
                MVReg b = mat_op(is, &inst->operands[1], inst->ty);
                emit_uop(is, MI_PPC_NEG, dst, b, rw, 0u);
                return true;
            }
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                if (w == 1u)      imm = (int8_t)imm;
                else if (w == 2u) imm = (int16_t)imm;
                else if (w == 4u) imm = (int32_t)imm;
                if (imm == 0) {
                    emit_copy_v(is, dst, a, rw);
                    return true;
                }
                if (imm >= -32767 && imm <= 32768) {
                    emit_ri(is, MI_PPC_ADDI, dst, a, -imm, rw);
                    return true;
                }
            }
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_rr(is, MI_PPC_SUB, dst, a, b, rw);
            return true;
        }

        case PIR_OP_MUL: {
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                emit_arith_trap(is, PIR_OP_MUL, dst, &inst->operands[0], &inst->operands[1],
                                inst->ty, w, (inst->flags & PIR_FLAG_TRAP_S) != 0u);
                return true;
            }
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                uint64_t full = (w == 8u) ? UINT64_MAX : ((UINT64_C(1) << (w * 8u)) - 1u);
                uint64_t mu = raw & full;
                uint32_t sh = 0u;
                if (mu == 0u) {
                    emit_li(is, dst, 0, 8u);
                    return true;
                }
                if (mu == 1u) {
                    emit_copy_v(is, dst, a, rw);
                    return true;
                }
                if (mu == full) {
                    emit_uop(is, MI_PPC_NEG, dst, a, rw, 0u);
                    return true;
                }
                if (p64_is_pow2_u64(mu, &sh) && sh < (uint32_t)w * 8u) {
                    emit_ri(is, MI_PPC_SLWI, dst, a, (int64_t)sh, (w == 8u) ? 8u : 4u);
                    return true;
                }
                int64_t imm = (int64_t)raw;
                if (w == 1u)      imm = (int8_t)imm;
                else if (w == 2u) imm = (int16_t)imm;
                else if (w == 4u) imm = (int32_t)imm;
                if (imm >= -32768 && imm <= 32767) {
                    emit_ri(is, MI_PPC_MULLI, dst, a, imm, rw);
                    return true;
                }
            }
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            emit_rr(is, MI_PPC_MULLW, dst, a, b, rw);
            return true;
        }

        case PIR_OP_MUL_WIDE_S:
        case PIR_OP_MUL_WIDE_U: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lo = dst;
            MVReg hi = is->val_vreg[inst->results[1]];
            if (w < 4u) {
                MVReg ea = mat_ext(is, &inst->operands[0], inst->ty, w, is_s);
                MVReg eb = mat_ext(is, &inst->operands[1], inst->ty, w, is_s);
                MVReg prod = new_gp(is, 8u);
                emit_rr(is, MI_PPC_MULLW, prod, ea, eb, 8u);
                emit_copy_v(is, lo, prod, 4u);
                emit_ri(is, is_s ? MI_PPC_SRAWI : MI_PPC_SRWI, hi, prod, (int64_t)(w * 8u), 8u);
            } else {
                MVReg a = mat_op(is, &inst->operands[0], inst->ty);
                MVReg b = mat_op(is, &inst->operands[1], inst->ty);
                emit_rr(is, MI_PPC_MULLW, lo, a, b, rw);
                emit_rr(is, is_s ? MI_PPC_MULHW : MI_PPC_MULHWU, hi, a, b, rw);
            }
            return true;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            emit_div_rem(is, inst_idx, inst, dst, w);
            return true;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            if (inst->op == PIR_OP_OR && is->rot_or_amt && is->rot_or_amt[inst_idx] != 0u) {
                PirValueId v0 = p64_canon_val(is, inst->operands[0].u.val);
                const PirInst *s0 = &is->fn->insts.data[is->val_def_inst[v0]];
                MVReg x = mat_op(is, &s0->operands[0], inst->ty);
                MInst rot = minst_make_3(MI_PPC_SRWI, (w == 8u) ? 8u : 4u, is->cur_loc,
                    mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)is->rot_or_amt[inst_idx]));
                rot.aux_id = 1u; /* rlwinm (w=4) / rldicl (w=8) rotate-left */
                emit(is, rot);
                return true;
            }
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t u = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (inst->op == PIR_OP_AND) {
                    if (u == 0u) {
                        emit_li(is, dst, 0, 8u);
                        return true;
                    }
                    if (u == UINT64_MAX ||
                        (u == 0xFFu && p64_is_known_zext(is, &inst->operands[0], 1u)) ||
                        (u == 0xFFFFu && p64_is_known_zext(is, &inst->operands[0], 2u)) ||
                        (u == UINT64_C(0xFFFFFFFF) && p64_is_known_zext(is, &inst->operands[0], 4u))) {
                        emit_copy_v(is, dst, a, rw);
                        return true;
                    }
                    if (u == UINT64_C(0xFFFFFFFF)) {
                        emit_mask_u(is, dst, a, 4u);
                        return true;
                    }
                } else if (u == 0u) {
                    emit_copy_v(is, dst, a, rw);
                    return true;
                }
                if (inst->op == PIR_OP_XOR &&
                    (u == UINT64_MAX ||
                     (w == 4u && u == UINT64_C(0xFFFFFFFF) && !p64_is_known_zext(is, &inst->operands[0], 4u)))) {
                    emit_rr(is, MI_PPC_NOR, dst, a, a, rw);
                    return true;
                }
                if (u <= 65535u) {
                    MOpcode iop = (inst->op == PIR_OP_AND) ? MI_PPC_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_PPC_ORI : MI_PPC_XORI;
                    emit_ri(is, iop, dst, a, (int64_t)u, rw);
                    return true;
                }
            }
            MVReg b = mat_op(is, &inst->operands[1], inst->ty);
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_PPC_AND
                        : (inst->op == PIR_OP_OR)  ? MI_PPC_OR : MI_PPC_XOR;
            emit_rr(is, mop, dst, a, b, rw);
            return true;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t bits = (uint32_t)w * 8u;
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (w == 1u) raw &= 0xFFu;
                else if (w == 2u) raw &= 0xFFFFu;
                else if (w == 4u) raw &= 0xFFFFFFFFu;
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && raw >= bits) {
                    emit_trap(is);
                    return true;
                }
                uint32_t sh = (uint32_t)(raw & (bits - 1u));
                MVReg ea;
                if (inst->op == PIR_OP_SAR && (w < 4u || (w == 4u && sh == 0u))) {
                    ea = mat_ext(is, &inst->operands[0], inst->ty, w, true);
                } else if (inst->op == PIR_OP_SHR && (w < 4u || (w == 4u && sh == 0u))) {
                    ea = mat_ext(is, &inst->operands[0], inst->ty, w, false);
                } else {
                    ea = mat_op(is, &inst->operands[0], inst->ty);
                }
                if (sh == 0u) {
                    emit_copy_v(is, dst, ea, rw);
                } else {
                    MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_PPC_SLWI
                                : (inst->op == PIR_OP_SHR) ? MI_PPC_SRWI : MI_PPC_SRAWI;
                    emit_ri(is, sop, dst, ea, (int64_t)sh, (w == 8u) ? 8u : 4u);
                }
                return true;
            }
            emit_shift(is, inst, dst, w);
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

        case PIR_OP_FABS: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            emit_uop(is, MI_PPC_FABS, dst, a, w, 0u);
            return true;
        }

        case PIR_OP_FSQRT: {
            MVReg a = mat_op(is, &inst->operands[0], inst->ty);
            emit_uop(is, MI_PPC_FSQRT, dst, a, w, 0u);
            return true;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U: {
            MCond cond = emit_p64_int_cmp(is, inst);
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
            MVReg t = mat_op(is, &inst->operands[1], inst->ty);
            MVReg f = mat_op(is, &inst->operands[2], inst->ty);
            const PirInst *fcmp = NULL;
            if (inst->operands[0].kind == PIR_OPER_VAL && is->val_def_inst) {
                uint32_t di = is->val_def_inst[p64_canon_val(is, inst->operands[0].u.val)];
                if (di != PIR_INVALID_ID && is->inst_fused && is->inst_fused[di]) {
                    fcmp = &is->fn->insts.data[di];
                }
            }
            MCond cc = MCOND_NE;
            if (fcmp && p64_is_int_cmp(fcmp->op)) {
                cc = emit_p64_int_cmp(is, fcmp);
            } else if (fcmp && p64_is_fp_cmp(fcmp->op)) {
                cc = emit_p64_fp_cmp(is, fcmp);
            } else if (p64_is_known_zext(is, &inst->operands[0], 1u) ||
                       p64_is_known_sext(is, &inst->operands[0], 1u)) {
                MVReg c = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
                emit(is, minst_make_2(MI_PPC_CMPWI, 4u, is->cur_loc, mop_vreg_use(c), mop_imm(0)));
            } else {
                MVReg c = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
                MVReg cm = new_gp(is, 4u);
                /* andi. sets CR0 directly against 0 — no cmpwi needed! */
                emit_ri(is, MI_PPC_ANDI, cm, c, 0xFF, 4u);
            }

            if (!pir_isel_is_fp_type(inst->ty)) {
                /* POWER8 branchless integer select via `isel`! */
                emit_p64_isel_gp(is, dst, t, f, cc, rw);
                return true;
            }

            uint32_t b_t = new_mblock(is);
            uint32_t b_f = new_mblock(is);
            uint32_t b_d = new_mblock(is);
            emit_bc(is, cc, b_t);
            emit_b(is, b_f);

            is->cur_mblk = b_t;
            emit_copy_v(is, dst, t, w);
            emit_b(is, b_d);

            is->cur_mblk = b_f;
            emit_copy_v(is, dst, f, w);
            emit_b(is, b_d);

            is->cur_mblk = b_d;
            return true;
        }

        case PIR_OP_ZEXT: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            uint8_t sw = type_width(sty);
            if (sw >= 8u || p64_is_known_zext(is, &inst->operands[0], sw)) {
                emit_copy_v(is, dst, a, rw);
                return true;
            }
            emit_mask_u(is, dst, a, sw);
            return true;
        }

        case PIR_OP_SEXT: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            uint8_t sw = type_width(sty);
            if (sw >= 8u || p64_is_known_sext(is, &inst->operands[0], sw)) {
                emit_copy_v(is, dst, a, rw);
                return true;
            }
            emit_sext(is, dst, a, sw);
            return true;
        }

        case PIR_OP_TRUNC: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            if (w >= 8u ||
                pir_isel_demanded_within_bytes(is->ia.demanded, is->ia.nv,
                                               p64_canon_val(is, inst->results[0]), w)) {
                emit_copy_v(is, dst, a, rw);
                return true;
            }
            emit_mask_u(is, dst, a, w);
            return true;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            PirType sty = inst->operands[0].type;
            MVReg a = mat_op(is, &inst->operands[0], sty);
            PirFptoiMode mode = pir_isel_fptoi_mode(inst->flags);
            emit_fptoi(is, dst, a, w, inst->op == PIR_OP_FPTOSI,
                       mode == PIR_FPTOI_SAT, mode == PIR_FPTOI_TRAP);
            return true;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            PirType sty = inst->operands[0].type;
            emit_itofp(is, dst, &inst->operands[0], sty, type_width(sty), w, inst->op == PIR_OP_SITOFP);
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
            bool s_fp = pir_isel_is_fp_type(sty);
            bool d_fp = pir_isel_is_fp_type(inst->ty);
            if (s_fp == d_fp) {
                emit_copy_v(is, dst, a, d_fp ? w : rw);
            } else if (w == 8u) {
                emit_uop(is, MI_PPC_FCTIWZ, dst, a, 8u, d_fp ? 6u : 7u);
            } else {
                uint32_t sl = ensure_fp_tmp_slot(is);
                emit(is, minst_make_2(MI_STORE_SLOT, 4u, is->cur_loc, mop_vreg_use(a), mop_slot(sl)));
                emit(is, minst_make_2(MI_LOAD_SLOT, 4u, is->cur_loc, mop_vreg_def(dst), mop_slot(sl)));
            }
            return true;
        }

        case PIR_OP_PTRTOINT: {
            MVReg a = mat_op(is, &inst->operands[0], inst->operands[0].type);
            if (w < 8u &&
                !pir_isel_demanded_within_bytes(is->ia.demanded, is->ia.nv,
                                                p64_canon_val(is, inst->results[0]), w)) {
                emit_mask_u(is, dst, a, w);
            } else {
                emit_copy_v(is, dst, a, rw);
            }
            return true;
        }

        case PIR_OP_INTTOPTR: {
            PirType sty = inst->operands[0].type;
            uint8_t sw = type_width(sty);
            MVReg a = (sw < 8u) ? mat_ext(is, &inst->operands[0], sty, sw, false)
                                : mat_op(is, &inst->operands[0], sty);
            emit_copy_v(is, dst, a, rw);
            return true;
        }

        case PIR_OP_ADDRSPACECAST: {
            MVReg a = mat_op(is, &inst->operands[0], inst->operands[0].type);
            emit_copy_v(is, dst, a, rw);
            return true;
        }

        case PIR_OP_ALLOCA_PTR: {
            uint32_t sl = is->alloca_slot[inst->results[0]];
            emit(is, minst_make_3(MI_FRAME_ADDR, 8u, is->cur_loc,
                mop_vreg_def(dst), mop_slot(sl), mop_imm(0)));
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
                int64_t off = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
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
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                is->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t mb  = pir_isel_vec_arr_mem_bytes(arr);
                bool is_slot = false;
                uint32_t sid = UINT32_MAX;
                MVReg base = MVREG_NONE;
                int64_t disp = 0;
                if (p64_resolve_mem_addr(is, &inst->operands[0], cur_blk, &is_slot, &sid, &base, &disp)) {
                    if (is_slot && mb == 16u) {
                        emit(is, minst_make_3(MI_LOAD_SLOT, 16u, is->cur_loc,
                            mop_vreg_def(dst), mop_slot(sid), mop_imm(disp)));
                        return true;
                    }
                    MVReg addr;
                    if (is_slot) {
                        addr = new_gp(is, 8u);
                        emit(is, minst_make_3(MI_FRAME_ADDR, 8u, is->cur_loc,
                            mop_vreg_def(addr), mop_slot(sid), mop_imm(disp)));
                    } else if (disp != 0) {
                        addr = new_gp(is, 8u);
                        emit_ri(is, MI_PPC_ADDI, addr, base, disp, 8u);
                    } else {
                        addr = base;
                    }
                    MInst vld = minst_make_3(MI_VEC_LD, mb, is->cur_loc,
                        mop_vreg_def(dst), mop_vreg_use(addr), mop_imm(0));
                    vld.arr = arr;
                    emit(is, vld);
                    return true;
                }
                MVReg ptr = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
                MInst vld = minst_make_3(MI_VEC_LD, mb, is->cur_loc,
                    mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                vld.arr = arr;
                emit(is, vld);
                return true;
            }
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_sext = (!is_fp && is->ia.load_signed_ext && inst_idx < is->ia.ni &&
                            is->ia.load_signed_ext[inst_idx] != 0u);
            bool is_slot = false;
            uint32_t sid = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (p64_resolve_mem_addr(is, &inst->operands[0], cur_blk, &is_slot, &sid, &base, &disp)) {
                if (is_slot) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, is->cur_loc,
                        mop_vreg_def(dst), mop_slot(sid), mop_imm(disp));
                    ld.is_signed = is_sext;
                    emit(is, ld);
                    return true;
                }
                emit_load_mem(is, dst, base, disp, w, is_fp, is_sext);
                return true;
            }
            MVReg ptr = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit_load_mem(is, dst, ptr, 0, w, is_fp, is_sext);
            return true;
        }

        case PIR_OP_STORE: {
            PirType vty = inst->ty;
            if (vty.kind == PIR_TYPE_VECTOR) {
                is->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(vty.u.vec);
                uint8_t mb  = pir_isel_vec_arr_mem_bytes(arr);
                MVReg val = mat_op(is, &inst->operands[0], vty);
                bool is_slot = false;
                uint32_t sid = UINT32_MAX;
                MVReg base = MVREG_NONE;
                int64_t disp = 0;
                if (p64_resolve_mem_addr(is, &inst->operands[1], cur_blk, &is_slot, &sid, &base, &disp)) {
                    if (is_slot && mb == 16u) {
                        emit(is, minst_make_3(MI_STORE_SLOT, 16u, is->cur_loc,
                            mop_vreg_use(val), mop_slot(sid), mop_imm(disp)));
                        return true;
                    }
                    MVReg addr;
                    if (is_slot) {
                        addr = new_gp(is, 8u);
                        emit(is, minst_make_3(MI_FRAME_ADDR, 8u, is->cur_loc,
                            mop_vreg_def(addr), mop_slot(sid), mop_imm(disp)));
                    } else if (disp != 0) {
                        addr = new_gp(is, 8u);
                        emit_ri(is, MI_PPC_ADDI, addr, base, disp, 8u);
                    } else {
                        addr = base;
                    }
                    MInst vst = minst_make_3(MI_VEC_ST, mb, is->cur_loc,
                        mop_vreg_use(val), mop_vreg_use(addr), mop_imm(0));
                    vst.arr = arr;
                    emit(is, vst);
                    return true;
                }
                MVReg ptr = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR));
                MInst vst = minst_make_3(MI_VEC_ST, mb, is->cur_loc,
                    mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
                vst.arr = arr;
                emit(is, vst);
                return true;
            }
            uint8_t vw = type_width(vty);
            bool is_fp = pir_isel_is_fp_type(vty);
            MVReg val = mat_op(is, &inst->operands[0], vty);
            bool is_slot = false;
            uint32_t sid = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t disp = 0;
            if (p64_resolve_mem_addr(is, &inst->operands[1], cur_blk, &is_slot, &sid, &base, &disp)) {
                if (is_slot) {
                    emit(is, minst_make_3(MI_STORE_SLOT, vw, is->cur_loc,
                        mop_vreg_use(val), mop_slot(sid), mop_imm(disp)));
                    return true;
                }
                emit_store_mem(is, val, base, disp, vw, is_fp);
                return true;
            }
            MVReg ptr = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_PTR));
            emit_store_mem(is, val, ptr, 0, vw, is_fp);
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
            if (inst->operands[2].kind == PIR_OPER_IMM_INT && !inst->operands[2].u.imm_int.is_negative &&
                inst->operands[2].u.imm_int.lo <= 64u) {
                MVReg v = mat_op(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_I8));
                emit_memset_inline(is, d, v, inst->operands[2].u.imm_int.lo);
            } else {
                MVReg n = mat_op(is, &inst->operands[2], pir_type_scalar(PIR_SCALAR_I64));
                MVReg vu = mat_ext(is, &inst->operands[1], pir_type_scalar(PIR_SCALAR_I8), 1u, false);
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
            /* Pin operands to caller-saved GP regs disjoint from r0/r11/r12/r30 so sub-word
             * LL/SC scratch regs (r11/r12) never collide with spilled reloads. */
            MVReg p_old = new_gp(is, 8u); is->mf->vregs.data[p_old].fixed_preg = PPC_R3;
            MVReg p_ptr = new_gp(is, 8u); is->mf->vregs.data[p_ptr].fixed_preg = PPC_R4;
            MVReg p_val = new_gp(is, 8u); is->mf->vregs.data[p_val].fixed_preg = PPC_R5;
            emit_copy_v(is, p_ptr, ptr, 8u);
            emit_copy_v(is, p_val, val, 8u);
            MInst m = minst_make_3(MI_PPC_ATOMIC_RMW, w, is->cur_loc,
                mop_vreg_def_ec(p_old), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            m.aux_id = (uint32_t)inst->rmw_op;
            emit(is, m);
            emit_copy_v(is, dst, p_old, rw);
            return true;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg ptr = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            MVReg exp = mat_op(is, &inst->operands[1], inst->ty);
            MVReg des = mat_op(is, &inst->operands[2], inst->ty);
            MVReg ok  = is->val_vreg[inst->results[1]];
            MVReg p_old = new_gp(is, 8u); is->mf->vregs.data[p_old].fixed_preg = PPC_R3;
            MVReg p_ok  = new_gp(is, 8u); is->mf->vregs.data[p_ok].fixed_preg  = PPC_R4;
            MVReg p_ptr = new_gp(is, 8u); is->mf->vregs.data[p_ptr].fixed_preg = PPC_R5;
            MVReg p_exp = new_gp(is, 8u); is->mf->vregs.data[p_exp].fixed_preg = PPC_R6;
            MVReg p_des = new_gp(is, 8u); is->mf->vregs.data[p_des].fixed_preg = PPC_R7;
            emit_copy_v(is, p_ptr, ptr, 8u);
            emit_copy_v(is, p_exp, exp, 8u);
            emit_copy_v(is, p_des, des, 8u);
            MInst m = minst_make(MI_PPC_ATOMIC_CAS, w, is->cur_loc);
            m.op_count = 5u;
            m.ops[0] = mop_vreg_def_ec(p_old);
            m.ops[1] = mop_vreg_def_ec(p_ok);
            m.ops[2] = mop_vreg_use(p_ptr);
            m.ops[3] = mop_vreg_use(p_exp);
            m.ops[4] = mop_vreg_use(p_des);
            emit(is, m);
            emit_copy_v(is, dst, p_old, rw);
            emit_copy_v(is, ok, p_ok, 4u);
            return true;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_PTR));
            emit(is, minst_make_1(MI_VA_START, 8u, is->cur_loc, mop_vreg_use(ap)));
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
            const PirInst *fcmp = NULL;
            if (inst->operands[0].kind == PIR_OPER_VAL && is->val_def_inst) {
                uint32_t di = is->val_def_inst[p64_canon_val(is, inst->operands[0].u.val)];
                if (di != PIR_INVALID_ID && is->inst_fused && is->inst_fused[di]) {
                    fcmp = &is->fn->insts.data[di];
                }
            }
            MCond cc = MCOND_NE;
            if (fcmp && p64_is_int_cmp(fcmp->op)) {
                cc = emit_p64_int_cmp(is, fcmp);
            } else if (fcmp && p64_is_fp_cmp(fcmp->op)) {
                cc = emit_p64_fp_cmp(is, fcmp);
            } else if (p64_is_known_zext(is, &inst->operands[0], 1u) ||
                       p64_is_known_sext(is, &inst->operands[0], 1u)) {
                MVReg cond = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
                emit(is, minst_make_2(MI_PPC_CMPWI, 4u, is->cur_loc, mop_vreg_use(cond), mop_imm(0)));
            } else {
                MVReg cond = mat_op(is, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8));
                MVReg cm = new_gp(is, 4u);
                /* andi. already sets CR0 against 0 — no cmpwi needed! */
                emit_ri(is, MI_PPC_ANDI, cm, cond, 0xFF, 4u);
            }

            bool has_t = (inst->targets[0].arg_count > 0u);
            bool has_e = (inst->targets[1].arg_count > 0u);
            uint32_t mt = has_t ? new_mblock(is) : is->block_map[inst->targets[0].target];
            uint32_t me = has_e ? new_mblock(is) : is->block_map[inst->targets[1].target];
            emit_bc(is, cc, mt);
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
            MVReg sv = mat_ext(is, &inst->operands[0], sty, sw, true);

            uint32_t def_mblk = is->block_map[inst->targets[0].target];
            uint32_t ncases = inst->switch_case_count;
            if (ncases == 0u) {
                emit_branch_pcopy(is, &inst->targets[0]);
                emit_b(is, def_mblk);
                return true;
            }

            PirSwitchPlan plan = pir_target_plan_switch(is->target, inst);
            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)ncases * sizeof(uint32_t));
                if (!cmblks) abort();
                mfunc_add_edge(is->mf, is->cur_mblk, def_mblk);
                for (uint32_t c = 0u; c < ncases; ++c) {
                    cmblks[c] = is->block_map[inst->switch_cases[c].target.target];
                    mfunc_add_edge(is->mf, is->cur_mblk, cmblks[c]);
                }
                uint32_t jid = pir_isel_build_jtable(is->mf, inst, &plan, def_mblk, cmblks);
                free(cmblks);
                emit(is, minst_make_3(MI_PPC_SWITCH_TBL, 8u, is->cur_loc,
                    mop_vreg_use(sv), mop_jtable(jid), mop_block(def_mblk)));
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
                    emit(is, minst_make_2(MI_PPC_CMPWI, 8u, is->cur_loc, mop_vreg_use(sv), mop_imm(cv)));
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
                    bool rfp = pir_isel_is_fp_type(rt);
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
                if (rty.kind == PIR_TYPE_VECTOR) {
                    is->mf->has_vec = true;
                    MVReg v = mat_op(is, &inst->operands[0], rty);
                    emit_copy_to_preg(is, PPC_FP(2u), v, 16u);
                } else if (pir_isel_is_fp_type(rty)) {
                    MVReg v = mat_op(is, &inst->operands[0], rty);
                    emit_copy_to_preg(is, PPC_F1, v, type_width(rty));
                } else {
                    uint8_t rtw = type_width(rty);
                    MVReg v;
                    if (rtw < 4u) {
                        v = mat_ext(is, &inst->operands[0], rty, rtw,
                                    (is->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u);
                    } else if (rtw == 4u) {
                        v = mat_ext(is, &inst->operands[0], rty, 4u,
                                    (is->fn->attrs & PIR_FATTR_RET_ZEROEXT) == 0u);
                    } else {
                        v = mat_op(is, &inst->operands[0], rty);
                    }
                    emit_copy_to_preg(is, PPC_R3, v, 8u);
                }
            }
            MInst ret = minst_make(MI_PPC_RET, 8u, is->cur_loc);
            emit(is, ret);
            return true;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return true;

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
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(is->diag, inst->src_line, 0u,
                           "PPC64 isel: unsupported non-LIR opcode %u", (unsigned)inst->op);
            return false;
    }
    return false;
}

static void ppc64_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) {
        *out_rc = MREG_CLASS_GP; *out_bytes = 0u;
    } else if (ty.kind == PIR_TYPE_VECTOR) {
        *out_rc = MREG_CLASS_FP; *out_bytes = 16u;
    } else if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = type_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = reg_width(ty);
    }
}

static const PirMirLsr32Ops PPC64_LSR_OPS = {
    .op_j          = MI_PPC_B,
    .op_bcc        = MI_PPC_BC,
    .op_bci        = MI_NOP,
    .op_br_z       = MI_NOP,
    .op_br_nz      = MI_NOP,
    .op_switch_tbl = MI_PPC_SWITCH_TBL,
    .op_li         = MI_PPC_LI,
    .op_add        = MI_PPC_ADD,
    .op_addi       = MI_PPC_ADDI,
    .op_slli       = MI_PPC_SLWI,
    .op_mul        = MI_PPC_MULLW,
    .op_seqz       = MI_NOP,
    .op_cmpi_set   = MI_NOP,
    .zero_preg     = MREG_NONE,
    .bcc_cond_op   = 0u,
    .bcc_lhs_op    = 0u,
    .bcc_rhs_op    = 1u,
    .ptr_width     = 8u,
    .op_cmp        = MI_PPC_CMPW,
    .op_cmpi       = MI_PPC_CMPWI
};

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

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, ppc64_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 1u, &maps);
    is.val_vreg    = maps.val_vreg;
    is.alloca_slot = maps.alloca_slot;
    is.block_map   = maps.blk_map;
    uint32_t init_vregs = out_mf->vregs.len;

    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    pir_isel_int_analysis_run(fn, false, &is.ia);
    /* Guard against scalar int-analysis aliasing/fusing PIR_TYPE_VECTOR ops. */
    if (is.ia.inst_fused) {
        for (uint32_t iid = 0u; iid < ninsts; ++iid) {
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->ty.kind == PIR_TYPE_VECTOR ||
                (ins->operand_count > 0u && ins->operands[0].type.kind == PIR_TYPE_VECTOR)) {
                is.ia.inst_fused[iid] = 0u;
                if (is.ia.load_signed_ext) is.ia.load_signed_ext[iid] = 0u;
            }
        }
    }
    if (is.ia.val_alias) {
        for (uint32_t v = 0u; v < nvals; ++v) {
            if (fn->values.data[v].type.kind == PIR_TYPE_VECTOR) {
                is.ia.val_alias[v] = v;
                if (is.ia.props) is.ia.props[v] = 0u;
            }
        }
    }
    for (uint32_t v = 0u; v < nvals; ++v) {
        PirValueId av = p64_canon_val(&is, v);
        if (av != v) is.val_vreg[v] = is.val_vreg[av];
    }

    is.val_def_inst = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    is.val_def_blk  = (uint32_t *)malloc(((size_t)nvals + 1u) * sizeof(uint32_t));
    is.val_uses     = (uint32_t *)calloc((size_t)nvals + 1u, sizeof(uint32_t));
    is.inst_fused   = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    is.div_for_rem  = (PirInstId *)malloc(((size_t)ninsts + 1u) * sizeof(PirInstId));
    is.rot_or_amt   = (uint8_t *)calloc((size_t)ninsts + 1u, sizeof(uint8_t));
    if (!is.val_def_inst || !is.val_def_blk || !is.val_uses ||
        !is.inst_fused || !is.div_for_rem || !is.rot_or_amt) abort();
    for (uint32_t v = 0u; v < nvals; ++v) {
        is.val_def_inst[v] = PIR_INVALID_ID;
        is.val_def_blk[v]  = PIR_INVALID_ID;
    }
    for (uint32_t ii = 0u; ii < ninsts; ++ii) {
        is.inst_fused[ii]  = is.ia.inst_fused[ii];
        is.div_for_rem[ii] = PIR_INVALID_ID;
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            if (is.inst_fused[ii]) continue;
            const PirInst *in = &fn->insts.data[ii];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (in->results[r] != PIR_INVALID_ID) {
                    PirValueId rv = p64_canon_val(&is, in->results[r]);
                    is.val_def_inst[rv] = ii;
                    is.val_def_blk[rv]  = b;
                }
            }
            for (uint32_t k = 0u; k < in->operand_count; ++k) {
                if (in->operands[k].kind == PIR_OPER_VAL) {
                    is.val_uses[p64_canon_val(&is, in->operands[k].u.val)]++;
                }
            }
            uint32_t nt = (in->op == PIR_OP_BR) ? 2u
                        : (in->op == PIR_OP_JMP || in->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < in->targets[t].arg_count; ++a) {
                    if (in->targets[t].args[a].kind == PIR_OPER_VAL) {
                        is.val_uses[p64_canon_val(&is, in->targets[t].args[a].u.val)]++;
                    }
                }
            }
            if (in->op == PIR_OP_SWITCH) {
                for (uint32_t k = 0u; k < in->switch_case_count; ++k) {
                    for (uint32_t a = 0u; a < in->switch_cases[k].target.arg_count; ++a) {
                        if (in->switch_cases[k].target.args[a].kind == PIR_OPER_VAL) {
                            is.val_uses[p64_canon_val(&is, in->switch_cases[k].target.args[a].u.val)]++;
                        }
                    }
                }
            }
        }
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            uint32_t ii = pb->insts.data[j];
            if (is.inst_fused[ii]) continue;
            const PirInst *in = &fn->insts.data[ii];
            if (in->op == PIR_OP_LOAD || in->op == PIR_OP_STORE) {
                const PirOperand *po = (in->op == PIR_OP_LOAD) ? &in->operands[0] : &in->operands[1];
                if (po->kind == PIR_OPER_VAL) {
                    PirValueId pv = p64_canon_val(&is, po->u.val);
                    uint32_t di = is.val_def_inst[pv];
                    if (di != PIR_INVALID_ID && is.val_def_blk[pv] == b && is.val_uses[pv] == 1u) {
                        const PirInst *pa = &fn->insts.data[di];
                        if (pa->op == PIR_OP_PTR_ADD && pa->operands[1].kind == PIR_OPER_IMM_INT &&
                            pa->operands[0].kind == PIR_OPER_VAL) {
                            int64_t off = (int64_t)pir_isel_eval_imm_u64(&pa->operands[1]);
                            if (off >= -32768 && off <= 32767) {
                                is.inst_fused[di] = 1u;
                                PirValueId bvid = p64_canon_val(&is, pa->operands[0].u.val);
                                if (is.alloca_slot[bvid] != UINT32_MAX && is.val_uses[bvid] == 1u &&
                                    is.val_def_inst[bvid] != PIR_INVALID_ID) {
                                    is.inst_fused[is.val_def_inst[bvid]] = 1u;
                                }
                            }
                        } else if (pa->op == PIR_OP_ALLOCA_PTR && is.alloca_slot[pv] != UINT32_MAX) {
                            is.inst_fused[di] = 1u;
                        }
                    }
                }
            }
            if ((in->op == PIR_OP_BR || (in->op == PIR_OP_SELECT && in->ty.kind != PIR_TYPE_VECTOR)) &&
                in->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = p64_canon_val(&is, in->operands[0].u.val);
                uint32_t di = is.val_def_inst[cv];
                if (di != PIR_INVALID_ID && is.val_def_blk[cv] == b && is.val_uses[cv] == 1u) {
                    PirOpcode dop = fn->insts.data[di].op;
                    if (p64_is_int_cmp(dop) || p64_is_fp_cmp(dop)) {
                        is.inst_fused[di] = 1u;
                    }
                }
            }
            /* Same-block DIV + REM fusion: rem = a - q * b. */
            if ((in->op == PIR_OP_REM_S || in->op == PIR_OP_REM_U) &&
                in->ty.kind == PIR_TYPE_SCALAR) {
                PirOpcode want_div = (in->op == PIR_OP_REM_S) ? PIR_OP_DIV_S : PIR_OP_DIV_U;
                uint32_t start = (j > 16u) ? (j - 16u) : 0u;
                for (uint32_t k = j; k > start; --k) {
                    PirInstId diid = pb->insts.data[k - 1u];
                    const PirInst *di = &fn->insts.data[diid];
                    if (di->op == want_div && di->ty.kind == in->ty.kind &&
                        di->ty.u.scalar == in->ty.u.scalar &&
                        p64_same_operand(&is, &di->operands[0], &in->operands[0]) &&
                        p64_same_operand(&is, &di->operands[1], &in->operands[1]) &&
                        pir_isel_div_rem_flags_compat(in->op == PIR_OP_REM_S, di->flags, in->flags)) {
                        is.div_for_rem[ii] = diid;
                        break;
                    }
                }
            }
            /* 32-bit / 64-bit rotate idiom: (x << k) | (x >> (bits - k)). */
            if (in->op == PIR_OP_OR && in->ty.kind == PIR_TYPE_SCALAR &&
                in->operands[0].kind == PIR_OPER_VAL && in->operands[1].kind == PIR_OPER_VAL) {
                uint8_t ow = type_width(in->ty);
                if (ow == 4u || ow == 8u) {
                    uint32_t bits = (uint32_t)ow * 8u;
                    PirValueId v0 = p64_canon_val(&is, in->operands[0].u.val);
                    PirValueId v1 = p64_canon_val(&is, in->operands[1].u.val);
                    uint32_t d0 = is.val_def_inst[v0];
                    uint32_t d1 = is.val_def_inst[v1];
                    if (d0 != PIR_INVALID_ID && d1 != PIR_INVALID_ID && d0 != d1 &&
                        is.val_def_blk[v0] == b && is.val_def_blk[v1] == b &&
                        !is.inst_fused[d0] && !is.inst_fused[d1]) {
                        const PirInst *i0 = &fn->insts.data[d0];
                        const PirInst *i1 = &fn->insts.data[d1];
                        const PirInst *shl_i = NULL, *shr_i = NULL;
                        if (i0->op == PIR_OP_SHL && i1->op == PIR_OP_SHR) { shl_i = i0; shr_i = i1; }
                        else if (i0->op == PIR_OP_SHR && i1->op == PIR_OP_SHL) { shl_i = i1; shr_i = i0; }
                        if (shl_i && shr_i &&
                            ((shl_i->flags | shr_i->flags) & PIR_FLAG_TRAP) == 0u &&
                            shl_i->ty.kind == in->ty.kind && shl_i->ty.u.scalar == in->ty.u.scalar &&
                            shr_i->ty.kind == in->ty.kind && shr_i->ty.u.scalar == in->ty.u.scalar &&
                            shl_i->operands[1].kind == PIR_OPER_IMM_INT &&
                            shr_i->operands[1].kind == PIR_OPER_IMM_INT &&
                            p64_same_operand(&is, &shl_i->operands[0], &shr_i->operands[0])) {
                            uint64_t kl = pir_isel_eval_imm_u64(&shl_i->operands[1]);
                            uint64_t kr = pir_isel_eval_imm_u64(&shr_i->operands[1]);
                            if (kl > 0u && kr > 0u && kl < bits && kr < bits && (kl + kr) == bits) {
                                is.rot_or_amt[ii] = (uint8_t)kl;
                                if (is.val_uses[v0] == 1u) is.inst_fused[d0] = 1u;
                                if (is.val_uses[v1] == 1u) is.inst_fused[d1] = 1u;
                            }
                        }
                    }
                }
            }
        }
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
        emit(&is, minst_make_3(MI_FRAME_ADDR, 8u, 0u,
            mop_vreg_def(is.multi_ret_ptr), mop_slot(rslot), mop_imm(0)));
        start_p = 1u;
    }

    uint32_t slot = 0u;
    uint32_t fp_i = 0u;
    uint32_t vec_i = 0u;
    uint32_t pi = start_p;
    while (pi < fn->param_count) {
        const PirParamDecl *pd = &fn->params[pi];
        MVReg pv = is.val_vreg[pd->val_id];

        if (pd->abi_byval_size > 0u) {
            uint64_t bsz = pd->abi_byval_size;
            uint32_t nslots = (uint32_t)((bsz + 7u) / 8u);
            if (slot >= 8u) {
                emit(&is, minst_make_2(MI_INARG_ADDR, 8u, 0u,
                    mop_vreg_def(pv), mop_imm((int64_t)((uint64_t)slot * 8u))));
            } else {
                uint32_t lslot = mfunc_add_slot(out_mf, bsz, pd->abi_byval_align ? pd->abi_byval_align : 8u, false);
                emit(&is, minst_make_3(MI_FRAME_ADDR, 8u, 0u, mop_vreg_def(pv), mop_slot(lslot), mop_imm(0)));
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
                    emit(&is, minst_make_2(MI_INARG_ADDR, 8u, 0u,
                        mop_vreg_def(rem_src), mop_imm((int64_t)((uint64_t)(slot + reg_slots) * 8u))));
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
                    emit(&is, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                        mop_vreg_def(kv), mop_imm((int64_t)(base_byte + (uint64_t)k * 4u))));
                }
            }
            slot += (gw + 1u) / 2u;
            pi += gw;
            continue;
        }

        if (pd->type.kind == PIR_TYPE_VECTOR) {
            out_mf->has_vec = true;
            uint8_t vbytes = (uint8_t)(pir_vec_bits(pd->type.u.vec) / 8u);
            if (vbytes >= 16u && (slot & 1u) != 0u) slot++;
            if (vec_i < 12u) {
                emit_copy_from_preg(&is, pv, PPC_FP(2u + vec_i), 16u);
            } else if (vbytes >= 16u) {
                emit(&is, minst_make_2(MI_LOAD_INARG, 16u, 0u,
                    mop_vreg_def(pv), mop_imm((int64_t)((uint64_t)slot * 8u))));
            } else {
                MVReg lo_g = new_gp(&is, 8u);
                emit(&is, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                    mop_vreg_def(lo_g), mop_imm((int64_t)((uint64_t)slot * 8u))));
                MInst fg = minst_make_2(MI_VEC_FROM_GP, 8u, 0u,
                    mop_vreg_def(pv), mop_vreg_use(lo_g));
                fg.arr = pir_isel_vec_to_arr(pd->type.u.vec);
                emit(&is, fg);
            }
            vec_i++;
            slot += (vbytes >= 16u) ? 2u : 1u;
            pi++;
            continue;
        }

        if (pir_isel_is_fp_type(pd->type)) {
            uint8_t fw = (pd->type.u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
            if (fp_i < 13u) {
                emit_copy_from_preg(&is, pv, PPC_FP(1u + fp_i), fw);
                fp_i++;
            } else {
                emit(&is, minst_make_2(MI_LOAD_INARG, fw, 0u,
                    mop_vreg_def(pv), mop_imm((int64_t)((uint64_t)slot * 8u))));
            }
            slot++;
            pi++;
            continue;
        }

        if (slot < 8u) {
            emit_copy_from_preg(&is, pv, PPC_GP(3u + slot), reg_width(pd->type));
        } else {
            emit(&is, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                mop_vreg_def(pv), mop_imm((int64_t)((uint64_t)slot * 8u))));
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
    for (uint32_t r = 0u; r < maps.rpo_len && ok; ++r) {
        PirBlockId pb = maps.blk_order[r];
        const PirBlock *blk = &fn->blocks.data[pb];
        is.cur_mblk = is.block_map[pb];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            uint32_t ii = blk->insts.data[j];
            ok = lower_inst(&is, pb, ii, &fn->insts.data[ii]);
        }
    }

    if (ok && init_vregs > 0u) {
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_u16) abort();
        for (uint32_t v = 0u; v < nvals; ++v) {
            if (is.ia.val_alias[v] == v && (is.ia.props[v] & PIR_VPROP_U16_BOUNDED) != 0u) {
                MVReg vr = is.val_vreg[v];
                if (vr != MVREG_NONE && vr < init_vregs) vreg_u16[vr] = 1u;
            }
        }
        pir_mir_opt_lsr32(out_mf, &PPC64_LSR_OPS, vreg_u16, init_vregs);
        free(vreg_u16);
    }

    pir_isel_int_analysis_free(&is.ia);
    free(is.val_def_inst);
    free(is.val_def_blk);
    free(is.val_uses);
    free(is.inst_fused);
    free(is.div_for_rem);
    free(is.rot_or_amt);
    pir_isel_free_func_maps(&maps);
    return ok;
}
