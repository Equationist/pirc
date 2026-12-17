/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "lower/lower.h"
#include "target/abi.h"

#include <stdlib.h>
#include <string.h>

/* Split descriptor: every oversized vector ValueId expands into `count` pieces
 * (count = 2 for v256 -> 2*v128 when max_simd_bits==128; count = lanes for scalarize). */
typedef struct {
    PirType     piece_ty;
    uint32_t    count;       /* 0 = not split */
    PirValueId *ids;         /* Arena-allocated array of length `count` */
} VecSplit;

typedef struct {
    PirType    piece_ty;
    uint32_t   count;
    PirOperand ops[64];      /* Max lanes in any PIR vector is 64 (v64i8) */
} SimdPieces;

typedef PIR_VEC(PirAliasPair) SimdAliasVec;

static bool needs_split(PirType t, uint16_t max_bits) {
    return t.kind == PIR_TYPE_VECTOR && pir_vec_bits(t.u.vec) > max_bits;
}

static PirVecType half_vec_type(PirVecType v) {
    switch (v) {
        case PIR_VEC_V64I8:  return PIR_VEC_V32I8;
        case PIR_VEC_V32I16: return PIR_VEC_V16I16;
        case PIR_VEC_V16I32: return PIR_VEC_V8I32;
        case PIR_VEC_V8I64:  return PIR_VEC_V4I64;
        case PIR_VEC_V16F32: return PIR_VEC_V8F32;
        case PIR_VEC_V8F64:  return PIR_VEC_V4F64;
        case PIR_VEC_V32I8:  return PIR_VEC_V16I8;
        case PIR_VEC_V16I16: return PIR_VEC_V8I16;
        case PIR_VEC_V8I32:  return PIR_VEC_V4I32;
        case PIR_VEC_V4I64:  return PIR_VEC_V2I64;
        case PIR_VEC_V8F32:  return PIR_VEC_V4F32;
        case PIR_VEC_V4F64:  return PIR_VEC_V2F64;
        case PIR_VEC_NONE:
        case PIR_VEC_V8I8:  case PIR_VEC_V4I16: case PIR_VEC_V2I32: case PIR_VEC_V2F32:
        case PIR_VEC_V16I8: case PIR_VEC_V8I16: case PIR_VEC_V4I32: case PIR_VEC_V2I64:
        case PIR_VEC_V4F32: case PIR_VEC_V2F64:
            return PIR_VEC_NONE;
    }
    return PIR_VEC_NONE;
}

void pir_vec_split_spec(PirVecType v, uint16_t max_bits, PirType *out_piece_ty, uint32_t *out_count) {
    PirScalarType elem = pir_vec_elem_scalar(v);
    uint32_t lanes     = pir_vec_lanes(v);
    uint16_t bits      = pir_vec_bits(v);
    if (max_bits < 64u || (max_bits == 64u && (elem == PIR_SCALAR_I64 || elem == PIR_SCALAR_F64))) {
        *out_piece_ty = pir_type_scalar(elem);
        *out_count    = lanes;
        return;
    }
    if (max_bits == 256u && bits == 512u) {
        PirVecType half = half_vec_type(v);
        *out_piece_ty   = pir_type_vec(half != PIR_VEC_NONE ? half : v);
        *out_count      = 2u;
        return;
    }
    if (max_bits == 128u && bits == 512u) {
        PirVecType qtr = half_vec_type(half_vec_type(v));
        *out_piece_ty  = pir_type_vec(qtr != PIR_VEC_NONE ? qtr : v);
        *out_count     = 4u;
        return;
    }
    if (max_bits == 128u && bits == 256u) {
        PirVecType half = half_vec_type(v);
        *out_piece_ty   = pir_type_vec(half != PIR_VEC_NONE ? half : v);
        *out_count      = 2u;
        return;
    }
    PirVecType v64 = PIR_VEC_NONE;
    switch (elem) {
        case PIR_SCALAR_I8:  v64 = PIR_VEC_V8I8;  break;
        case PIR_SCALAR_I16: v64 = PIR_VEC_V4I16; break;
        case PIR_SCALAR_I32: v64 = PIR_VEC_V2I32; break;
        case PIR_SCALAR_F32: v64 = PIR_VEC_V2F32; break;
        case PIR_SCALAR_I64: case PIR_SCALAR_F64: case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR: case PIR_SCALAR_F16:
        case PIR_SCALAR_PTR: case PIR_SCALAR_VALIST: case PIR_SCALAR_VOID:
            *out_piece_ty = pir_type_scalar(elem);
            *out_count    = lanes;
            return;
    }
    *out_piece_ty = pir_type_vec(v64);
    *out_count    = (uint32_t)(bits / 64u);
}

static PirOperand simd_op_undef(PirType ty, bool explicit_ty) {
    PirOperand o;
    memset(&o, 0, sizeof(o));
    o.kind              = PIR_OPER_UNDEF;
    o.type              = ty;
    o.has_explicit_type = explicit_ty;
    return o;
}

static bool simd_operand_to_pieces(PirOperand op, PirType expected_ty,
                                   const VecSplit *splits, uint32_t orig_vals,
                                   uint16_t max_bits, SimdPieces *out) {
    if (op.kind == PIR_OPER_VAL && op.u.val < orig_vals && splits[op.u.val].count > 0u) {
        const VecSplit *sp = &splits[op.u.val];
        out->piece_ty = sp->piece_ty;
        out->count    = sp->count;
        for (uint32_t p = 0u; p < sp->count; ++p) {
            out->ops[p] = pir_op_val(sp->ids[p], sp->piece_ty);
        }
        return true;
    }
    if (op.kind == PIR_OPER_UNDEF) {
        PirType ty = (op.type.kind == PIR_TYPE_VECTOR) ? op.type : expected_ty;
        if (needs_split(ty, max_bits)) {
            pir_vec_split_spec(ty.u.vec, max_bits, &out->piece_ty, &out->count);
            for (uint32_t p = 0u; p < out->count; ++p) {
                out->ops[p] = simd_op_undef(out->piece_ty, op.has_explicit_type);
            }
            return true;
        }
    }
    return false;
}

static void emit_simd_piece_def(PirModule *mod, PirFunction *fn, PirBlockId b,
                                PirInstIdVec *out, SimdAliasVec *aliases,
                                PirValueId dst, PirType ty, PirOperand src,
                                uint32_t ln, uint32_t lc) {
    if (src.kind == PIR_OPER_VAL) {
        PirAliasPair al = { dst, src.u.val };
        PIR_VEC_PUSH(aliases, al);
    } else if (ty.kind == PIR_TYPE_VECTOR) {
        PirType ety = pir_type_scalar(pir_vec_elem_scalar(ty.u.vec));
        PirOperand elem_op = (src.kind == PIR_OPER_UNDEF) ? simd_op_undef(ety, false) : src;
        pir_lower_emit_un(mod, fn, b, out, PIR_OP_SPLAT, ty, elem_op, ln, lc, dst);
    } else {
        if (src.kind == PIR_OPER_UNDEF) src.has_explicit_type = false;
        pir_lower_emit_un(mod, fn, b, out, PIR_OP_CONST, ty, src, ln, lc, dst);
    }
}

static uint32_t aligned_offset_align(uint32_t base_align, uint64_t off, uint32_t max_al) {
    uint32_t al = base_align < max_al ? base_align : max_al;
    while (al > 1u && (off % al) != 0u) al >>= 1u;
    return al > 0u ? al : 1u;
}

static PirValueId emit_vec_lane_build(PirModule *mod, PirFunction *fn, PirBlockId b,
                                      PirInstIdVec *out, PirType vty, PirType ety,
                                      PirValueId cur_v, PirValueId lane_v,
                                      uint32_t lane, uint32_t total_lanes,
                                      PirValueId final_dst, uint32_t ln, uint32_t lc) {
    PirValueId dst = (lane + 1u == total_lanes)
                     ? final_dst
                     : pir_fn_new_val(mod, fn, "vb", vty, b, PIR_INVALID_ID, 0u);
    if (lane == 0u) {
        return pir_lower_emit_un(mod, fn, b, out, PIR_OP_SPLAT, vty,
                                 pir_op_val(lane_v, ety), ln, lc, dst);
    }
    PirInst ins = pir_make_inst(PIR_OP_INSERT, vty, ln, lc);
    ins.imm_u64 = lane;
    ins.operand_count = 2u; ins.operands = pir_alloc_ops(mod, 2u);
    ins.operands[0] = pir_op_val(cur_v, vty);
    ins.operands[1] = pir_op_val(lane_v, ety);
    ins.results[0]  = dst;
    pir_fn_append_inst(fn, out, ins);
    return dst;
}

static bool branch_target_has_oversized(const PirBranchTarget *bt, uint16_t max_bits) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (needs_split(bt->args[k].type, max_bits)) return true;
    }
    return false;
}

static void expand_branch_target_simd(PirModule *mod, PirBranchTarget *bt,
                                      const VecSplit *splits, uint32_t orig_vals,
                                      uint16_t max_bits) {
    if (bt->arg_count == 0u) return;
    bool has_any = false;
    SimdPieces tmp;
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (simd_operand_to_pieces(bt->args[k], bt->args[k].type, splits, orig_vals, max_bits, &tmp)) {
            has_any = true;
            break;
        }
    }
    if (!has_any) return;
    PIR_VEC(PirOperand) nargs = {0};
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        PirOperand a = bt->args[k];
        SimdPieces ps;
        if (simd_operand_to_pieces(a, a.type, splits, orig_vals, max_bits, &ps)) {
            for (uint32_t p = 0u; p < ps.count; ++p) {
                PIR_VEC_PUSH(&nargs, ps.ops[p]);
            }
        } else {
            PIR_VEC_PUSH(&nargs, a);
        }
    }
    bt->arg_count = nargs.len;
    bt->args      = pir_alloc_ops(mod, nargs.len);
    memcpy(bt->args, nargs.data, nargs.len * sizeof(PirOperand));
    PIR_VEC_FREE(&nargs);
}

static bool is_cmp_op(PirOpcode op) {
    return (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) ||
           (op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE);
}

static bool is_vec_cast_op(PirOpcode op) {
    return op == PIR_OP_TRUNC  || op == PIR_OP_SEXT   || op == PIR_OP_ZEXT   ||
           op == PIR_OP_FPTRUNC || op == PIR_OP_FPEXT ||
           op == PIR_OP_SITOFP || op == PIR_OP_UITOFP ||
           op == PIR_OP_FPTOSI || op == PIR_OP_FPTOUI;
}

static bool simd_ret_uses_multiret(const PirTargetSpec *target, PirCallingConv cc,
                                   PirType orig_ret_ty) {
    return cc == PIR_CC_C &&
           target->arch == PIR_ARCH_X86_64 &&
           !pir_os_is_win_abi(target->os) &&
           target->caps.max_simd_bits == 128u &&
           orig_ret_ty.kind == PIR_TYPE_VECTOR &&
           pir_vec_bits(orig_ret_ty.u.vec) == 256u;
}

static void set_simd_sret_cabi(const PirTargetSpec *target, PirCallingConv cc,
                               PirType orig_ret_ty, PirCabiRetInfo *cabi_ret) {
    if (cc != PIR_CC_C) return;
    uint64_t vsz = (orig_ret_ty.kind == PIR_TYPE_VECTOR)
                   ? (uint64_t)(pir_vec_bits(orig_ret_ty.u.vec) / 8u) : 0u;
    uint32_t val = (vsz > 0u && vsz <= 64u) ? (uint32_t)vsz : 16u;
    pir_abi_set_hidden_sret_cabi(target, vsz, val, cabi_ret);
}

static bool simd_ret_needs_cabi_sret(const PirTargetSpec *target, PirCallingConv cc,
                                     PirType ret_ty) {
    return cc == PIR_CC_C &&
           ret_ty.kind == PIR_TYPE_VECTOR &&
           pir_abi_ret_uses_hidden_sret(target, ret_ty);
}

static bool simd_call_is_c(const PirModule *mod, const PirInst *ins, uint32_t orig_funcs) {
    if (ins->sig_id < mod->sigs.len) {
        return mod->sigs.data[ins->sig_id].cc == PIR_CC_C;
    }
    if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
        ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.is_func &&
        ins->operands[0].u.sym.id < orig_funcs) {
        return mod->funcs.data[ins->operands[0].u.sym.id].cc == PIR_CC_C;
    }
    return false;
}

static PirValueId split_simd_signature(PirModule *mod, const PirTargetSpec *target,
                                       PirCallingConv cc, uint32_t *attrs_io,
                                       PirParamDecl **params_io, uint32_t *count_io,
                                       PirType *ret_ty_io, PirType **ret_types_io,
                                       uint32_t *ret_count_io, PirCabiRetInfo *cabi_ret_io,
                                       PirFunction *defined_fn, const VecSplit *splits,
                                       uint16_t max_bits) {
    PirParamDecl *old_p = *params_io;
    uint32_t old_n      = *count_io;
    bool ret_is_ov      = needs_split(*ret_ty_io, max_bits) ||
                          simd_ret_needs_cabi_sret(target, cc, *ret_ty_io);
    bool has_any        = ret_is_ov;
    for (uint32_t i = 0u; i < old_n && !has_any; ++i) {
        if (needs_split(old_p[i].type, max_bits)) { has_any = true; }
    }
    if (!has_any) return PIR_INVALID_ID;

    PirType tptr  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    PirValueId ret_out_val = PIR_INVALID_ID;
    PIR_VEC(PirParamDecl) np = {0};

    if (ret_is_ov) {
        if (simd_ret_uses_multiret(target, cc, *ret_ty_io)) {
            /* SysV AMD64 without AVX returns bare 256-bit vectors split across (xmm0, xmm1). */
            PirType pty;
            uint32_t cnt = 0u;
            pir_vec_split_spec(ret_ty_io->u.vec, 128u, &pty, &cnt);
            PirType rts[2] = { pty, pty };
            pir_set_ret_types(mod, ret_ty_io, ret_types_io, ret_count_io, rts, cnt);
        } else {
            PirParamDecl op;
            memset(&op, 0, sizeof(op));
            op.type     = tptr;
            op.abi_type = tvoid;
            if (defined_fn) {
                ret_out_val = pir_fn_new_val(mod, defined_fn, "simd_out", tptr,
                                             PIR_INVALID_ID, PIR_INVALID_ID, 0u);
                op.name   = defined_fn->values.data[ret_out_val].name;
                op.val_id = ret_out_val;
            } else {
                op.val_id = PIR_INVALID_ID;
            }
            PIR_VEC_PUSH(&np, op);

            PirType orig_ret = *ret_ty_io;
            pir_set_ret_types(mod, ret_ty_io, ret_types_io, ret_count_io, NULL, 0u);
            if (attrs_io) *attrs_io &= ~(uint32_t)PIR_FATTR_READONLY;
            set_simd_sret_cabi(target, cc, orig_ret, cabi_ret_io);
        }
    }

    for (uint32_t i = 0u; i < old_n; ++i) {
        if (needs_split(old_p[i].type, max_bits)) {
            if (defined_fn && splits) {
                const VecSplit *sp = &splits[old_p[i].val_id];
                for (uint32_t p = 0u; p < sp->count; ++p) {
                    PirParamDecl pd = old_p[i];
                    pd.type   = sp->piece_ty;
                    pd.val_id = sp->ids[p];
                    pd.name   = defined_fn->values.data[pd.val_id].name;
                    if (p > 0u) pd.abi_stack_align = 0u;
                    PIR_VEC_PUSH(&np, pd);
                }
            } else {
                PirType pty;
                uint32_t cnt = 0u;
                pir_vec_split_spec(old_p[i].type.u.vec, max_bits, &pty, &cnt);
                for (uint32_t p = 0u; p < cnt; ++p) {
                    PirParamDecl pd = old_p[i];
                    pd.type = pty;
                    if (p > 0u) {
                        pd.name            = NULL;
                        pd.val_id          = PIR_INVALID_ID;
                        pd.abi_stack_align = 0u;
                    }
                    PIR_VEC_PUSH(&np, pd);
                }
            }
        } else {
            PIR_VEC_PUSH(&np, old_p[i]);
        }
    }

    if (defined_fn) {
        for (uint32_t k = 0u; k < np.len; ++k) {
            if (np.data[k].val_id != PIR_INVALID_ID) {
                defined_fn->values.data[np.data[k].val_id].param_index = k;
            }
        }
    }
    *count_io = np.len;
    if (np.len > 0u) {
        *params_io = PIR_ARENA_NEW_ARRAY(&mod->arena, PirParamDecl, np.len);
        memcpy(*params_io, np.data, np.len * sizeof(PirParamDecl));
    } else {
        *params_io = NULL;
    }
    PIR_VEC_FREE(&np);
    return ret_out_val;
}

static bool legalize_simd_func(PirModule *mod, const PirTargetSpec *target, PirFuncId fi,
                               const uint32_t *fn_orig_params, const uint32_t *sig_orig_params,
                               uint32_t orig_funcs, PirDiag *diag) {
    PirFunction *fn = &mod->funcs.data[fi];
    if (!fn->is_defined) return true;
    uint16_t max_bits = target->caps.max_simd_bits;

    PirType orig_ret_ty    = fn->ret_type;
    bool ret_is_split      = needs_split(orig_ret_ty, max_bits);
    bool ret_is_cabi_sret  = !ret_is_split && simd_ret_needs_cabi_sret(target, fn->cc, orig_ret_ty);
    bool ret_is_ov         = ret_is_split || ret_is_cabi_sret;
    bool has_oversized     = ret_is_ov;
    for (uint32_t i = 0u; i < fn->param_count && !has_oversized; ++i) {
        if (needs_split(fn->params[i].type, max_bits)) has_oversized = true;
    }
    for (uint32_t v = 0u; v < fn->values.len && !has_oversized; ++v) {
        if (needs_split(fn->values.data[v].type, max_bits)) has_oversized = true;
    }
    for (uint32_t i = 0u; i < fn->insts.len && !has_oversized; ++i) {
        const PirInst *ins = &fn->insts.data[i];
        if (needs_split(ins->ty, max_bits)) {
            has_oversized = true;
            break;
        }
        if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT) &&
            simd_ret_needs_cabi_sret(target,
                                     simd_call_is_c(mod, ins, orig_funcs) ? PIR_CC_C : PIR_CC_INTERNAL,
                                     ins->ty)) {
            has_oversized = true;
            break;
        }
        for (uint32_t k = 0u; k < ins->operand_count && !has_oversized; ++k) {
            if (needs_split(ins->operands[k].type, max_bits)) has_oversized = true;
        }
        if (!has_oversized && (ins->op == PIR_OP_JMP || ins->op == PIR_OP_BR || ins->op == PIR_OP_SWITCH)) {
            if (branch_target_has_oversized(&ins->targets[0], max_bits)) {
                has_oversized = true;
            } else if (ins->op == PIR_OP_BR && branch_target_has_oversized(&ins->targets[1], max_bits)) {
                has_oversized = true;
            } else if (ins->op == PIR_OP_SWITCH) {
                for (uint32_t c = 0u; c < ins->switch_case_count && !has_oversized; ++c) {
                    if (branch_target_has_oversized(&ins->switch_cases[c].target, max_bits)) {
                        has_oversized = true;
                    }
                }
            }
        }
    }
    if (!has_oversized) return true;

    PirType t8    = pir_type_scalar(PIR_SCALAR_I8);
    PirType tptr  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    PirType tf64  = pir_type_scalar(PIR_SCALAR_F64);

    uint32_t orig_vals = fn->values.len;
    VecSplit *splits = (VecSplit *)calloc(orig_vals + 1u, sizeof(VecSplit));
    if (!splits) abort();

    for (uint32_t v = 0u; v < orig_vals; ++v) {
        PirType vt = fn->values.data[v].type;
        if (!needs_split(vt, max_bits)) continue;
        PirType pty;
        uint32_t cnt = 0u;
        pir_vec_split_spec(vt.u.vec, max_bits, &pty, &cnt);
        splits[v].piece_ty = pty;
        splits[v].count    = cnt;
        splits[v].ids      = PIR_ARENA_NEW_ARRAY(&mod->arena, PirValueId, cnt);
        PirBlockId db = fn->values.data[v].def_block;
        uint32_t   pi = fn->values.data[v].param_index;
        fn->values.data[v].type = pty;
        splits[v].ids[0] = v;
        for (uint32_t p = 1u; p < cnt; ++p) {
            splits[v].ids[p] = pir_fn_new_val(mod, fn, "vp", pty, db, PIR_INVALID_ID, pi);
        }
    }

    /* Expand block params. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirValueIdVec nparams = {0};
        for (uint32_t k = 0u; k < fn->blocks.data[b].params.len; ++k) {
            PirValueId pv = fn->blocks.data[b].params.data[k];
            if (pv < orig_vals && splits[pv].count > 0u) {
                for (uint32_t p = 0u; p < splits[pv].count; ++p) {
                    PIR_VEC_PUSH(&nparams, splits[pv].ids[p]);
                }
            } else {
                PIR_VEC_PUSH(&nparams, pv);
            }
        }
        for (uint32_t k = 0u; k < nparams.len; ++k) {
            fn->values.data[nparams.data[k]].param_index = k;
        }
        PIR_VEC_FREE(&fn->blocks.data[b].params);
        fn->blocks.data[b].params = nparams;
    }

    /* Expand function signature if any params or return are oversized vectors. */
    bool ret_is_mret = ret_is_split && simd_ret_uses_multiret(target, fn->cc, orig_ret_ty);
    PirValueId ret_out_val = split_simd_signature(mod, target, fn->cc, &fn->attrs,
                                                  &fn->params, &fn->param_count,
                                                  &fn->ret_type, &fn->ret_types, &fn->ret_count,
                                                  &fn->cabi_ret,
                                                  fn, splits, max_bits);

    SimdAliasVec aliases = {0};
    PirInstIdVec entry_allocas = {0};
    bool ok = true;

    for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
        PirInstIdVec new_insts = {0};
        uint32_t old_len = fn->blocks.data[b].insts.len;

        for (uint32_t j = 0u; j < old_len && ok; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst copy  = fn->insts.data[iid];
            uint32_t ln = copy.src_line, lc = copy.loc_idx;

            if (copy.op == PIR_OP_JMP || copy.op == PIR_OP_BR || copy.op == PIR_OP_SWITCH) {
                PirInst *slot = &fn->insts.data[iid];
                expand_branch_target_simd(mod, &slot->targets[0], splits, orig_vals, max_bits);
                if (copy.op == PIR_OP_BR) {
                    expand_branch_target_simd(mod, &slot->targets[1], splits, orig_vals, max_bits);
                } else if (copy.op == PIR_OP_SWITCH) {
                    for (uint32_t c = 0u; c < slot->switch_case_count; ++c) {
                        expand_branch_target_simd(mod, &slot->switch_cases[c].target, splits, orig_vals, max_bits);
                    }
                }
                PIR_VEC_PUSH(&new_insts, iid);
                continue;
            }

            if (copy.op == PIR_OP_DBG_VALUE) {
                PirInst *slot = &fn->insts.data[iid];
                if (slot->operand_count == 1u) {
                    PirOperand *ao = &slot->operands[0];
                    bool dead_vec = (ao->kind == PIR_OPER_VAL && ao->u.val < orig_vals &&
                                     splits[ao->u.val].count > 0u) ||
                                    needs_split(ao->type, max_bits);
                    if (dead_vec) {
                        memset(ao, 0, sizeof(*ao));
                        ao->kind = PIR_OPER_UNDEF;
                        ao->type = pir_type_scalar(PIR_SCALAR_I8);
                    }
                }
                PIR_VEC_PUSH(&new_insts, iid);
                continue;
            }

            /* Check if any operand or primary type needs splitting (or native C ABI sret). */
            bool call_is_cabi_sret = (copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT) &&
                                     !needs_split(copy.ty, max_bits) &&
                                     simd_ret_needs_cabi_sret(target,
                                         simd_call_is_c(mod, &copy, orig_funcs) ? PIR_CC_C : PIR_CC_INTERNAL,
                                         copy.ty);
            bool op_split = needs_split(copy.ty, max_bits) || (copy.op == PIR_OP_RET && ret_is_ov) ||
                            call_is_cabi_sret;
            for (uint32_t k = 0u; k < copy.operand_count && !op_split; ++k) {
                PirOperand ao = copy.operands[k];
                if ((ao.kind == PIR_OPER_VAL && ao.u.val < orig_vals && splits[ao.u.val].count > 0u) ||
                    needs_split(ao.type, max_bits)) {
                    op_split = true;
                }
            }
            if (!op_split) {
                PIR_VEC_PUSH(&new_insts, iid);
                continue;
            }

            PirValueId r0 = copy.results[0];
            const VecSplit *rsp = (r0 != PIR_INVALID_ID && r0 < orig_vals && splits[r0].count > 0u)
                                  ? &splits[r0] : NULL;

            if (copy.op == PIR_OP_COPY) {
                SimdPieces sps;
                if (!rsp || !simd_operand_to_pieces(copy.operands[0], copy.ty, splits, orig_vals, max_bits, &sps) ||
                    sps.count != rsp->count) {
                    pir_diag_error(diag, ln, 0u, "mismatched oversized vector operand in copy");
                    ok = false; break;
                }
                for (uint32_t p = 0u; p < rsp->count; ++p) {
                    if (sps.ops[p].kind == PIR_OPER_VAL) {
                        pir_lower_emit_un(mod, fn, b, &new_insts, PIR_OP_COPY, rsp->piece_ty,
                                          sps.ops[p], ln, lc, rsp->ids[p]);
                    } else {
                        emit_simd_piece_def(mod, fn, b, &new_insts, &aliases,
                                            rsp->ids[p], rsp->piece_ty, sps.ops[p], ln, lc);
                    }
                }
            } else if (copy.op == PIR_OP_SPLAT) {
                if (rsp->piece_ty.kind != PIR_TYPE_VECTOR) {
                    /* Scalarized splat: every lane is the scalar operand. */
                    for (uint32_t p = 0u; p < rsp->count; ++p) {
                        emit_simd_piece_def(mod, fn, b, &new_insts, &aliases,
                                            rsp->ids[p], rsp->piece_ty, copy.operands[0], ln, lc);
                    }
                } else {
                    for (uint32_t p = 0u; p < rsp->count; ++p) {
                        pir_lower_emit_un(mod, fn, b, &new_insts, PIR_OP_SPLAT,
                                          rsp->piece_ty, copy.operands[0], ln, lc, rsp->ids[p]);
                    }
                }
            } else if (copy.op == PIR_OP_EXTRACT) {
                SimdPieces vps;
                if (!simd_operand_to_pieces(copy.operands[0], copy.ty, splits, orig_vals, max_bits, &vps)) {
                    pir_diag_error(diag, ln, 0u, "mismatched oversized vector operand in extract");
                    ok = false; break;
                }
                uint64_t idx = copy.imm_u64;
                if (vps.piece_ty.kind != PIR_TYPE_VECTOR) {
                    emit_simd_piece_def(mod, fn, b, &new_insts, &aliases,
                                        r0, vps.piece_ty, vps.ops[idx], ln, lc);
                } else {
                    uint32_t piece_lanes = pir_vec_lanes(vps.piece_ty.u.vec);
                    uint32_t which = (uint32_t)(idx / piece_lanes);
                    uint64_t sub   = idx % piece_lanes;
                    PirInst ex = pir_make_inst(PIR_OP_EXTRACT, vps.piece_ty, ln, lc);
                    ex.imm_u64 = sub;
                    ex.operand_count = 1u; ex.operands = pir_alloc_ops(mod, 1u);
                    ex.operands[0] = vps.ops[which];
                    ex.results[0]  = r0;
                    pir_fn_append_inst(fn, &new_insts, ex);
                }
            } else if (copy.op == PIR_OP_INSERT) {
                SimdPieces vps;
                if (!simd_operand_to_pieces(copy.operands[0], copy.ty, splits, orig_vals, max_bits, &vps)) {
                    pir_diag_error(diag, ln, 0u, "mismatched oversized vector operand in insert");
                    ok = false; break;
                }
                uint64_t idx = copy.imm_u64;
                if (rsp->piece_ty.kind != PIR_TYPE_VECTOR) {
                    for (uint32_t p = 0u; p < rsp->count; ++p) {
                        PirOperand src_op = (p == idx) ? copy.operands[1] : vps.ops[p];
                        emit_simd_piece_def(mod, fn, b, &new_insts, &aliases,
                                            rsp->ids[p], rsp->piece_ty, src_op, ln, lc);
                    }
                } else {
                    uint32_t piece_lanes = pir_vec_lanes(vps.piece_ty.u.vec);
                    uint32_t which = (uint32_t)(idx / piece_lanes);
                    uint64_t sub   = idx % piece_lanes;
                    for (uint32_t p = 0u; p < rsp->count; ++p) {
                        if (p == which) {
                            PirInst ins = pir_make_inst(PIR_OP_INSERT, rsp->piece_ty, ln, lc);
                            ins.imm_u64 = sub;
                            ins.operand_count = 2u; ins.operands = pir_alloc_ops(mod, 2u);
                            ins.operands[0] = vps.ops[p];
                            ins.operands[1] = copy.operands[1];
                            ins.results[0]  = rsp->ids[p];
                            pir_fn_append_inst(fn, &new_insts, ins);
                        } else {
                            emit_simd_piece_def(mod, fn, b, &new_insts, &aliases,
                                                rsp->ids[p], rsp->piece_ty, vps.ops[p], ln, lc);
                        }
                    }
                }
            } else if (copy.op == PIR_OP_SHUFFLE) {
                SimdPieces aps, bps;
                if (!simd_operand_to_pieces(copy.operands[0], copy.ty, splits, orig_vals, max_bits, &aps) ||
                    !simd_operand_to_pieces(copy.operands[1], copy.ty, splits, orig_vals, max_bits, &bps)) {
                    pir_diag_error(diag, ln, 0u, "mismatched oversized vector operand in shuffle");
                    ok = false; break;
                }
                uint32_t lanes = pir_vec_lanes(copy.ty.u.vec);
                if (rsp->piece_ty.kind != PIR_TYPE_VECTOR) {
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint8_t idx = copy.shuffle_mask[l];
                        PirOperand src_op = (idx < lanes) ? aps.ops[idx] : bps.ops[idx - lanes];
                        emit_simd_piece_def(mod, fn, b, &new_insts, &aliases,
                                            rsp->ids[l], rsp->piece_ty, src_op, ln, lc);
                    }
                } else {
                    /* Build each vector output piece via extract + insert (handles 2, 4, or 8 pieces). */
                    uint32_t piece_lanes = pir_vec_lanes(rsp->piece_ty.u.vec);
                    PirType elem_ty = pir_type_scalar(pir_vec_elem_scalar(copy.ty.u.vec));
                    PirOperand sources[16];
                    for (uint32_t p = 0u; p < aps.count && p < 8u; ++p) {
                        sources[p]             = aps.ops[p];
                        sources[aps.count + p] = bps.ops[p];
                    }
                    for (uint32_t piece = 0u; piece < rsp->count; ++piece) {
                        PirValueId cur_v = PIR_INVALID_ID;
                        for (uint32_t l = 0u; l < piece_lanes; ++l) {
                            uint8_t idx = copy.shuffle_mask[piece * piece_lanes + l];
                            uint32_t src_piece = (uint32_t)idx / piece_lanes;
                            uint32_t src_lane  = (uint32_t)idx % piece_lanes;
                            PirInst ex = pir_make_inst(PIR_OP_EXTRACT, rsp->piece_ty, ln, lc);
                            ex.imm_u64 = src_lane;
                            ex.operand_count = 1u; ex.operands = pir_alloc_ops(mod, 1u);
                            ex.operands[0] = sources[src_piece];
                            ex.results[0]  = pir_fn_new_val(mod, fn, "sh_e", elem_ty, b, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(fn, &new_insts, ex);

                            cur_v = emit_vec_lane_build(mod, fn, b, &new_insts, rsp->piece_ty, elem_ty,
                                                        cur_v, ex.results[0], l, piece_lanes,
                                                        rsp->ids[piece], ln, lc);
                        }
                    }
                }
            } else if (copy.op == PIR_OP_LOAD) {
                uint32_t piece_bytes = (uint32_t)(pir_type_bits(rsp->piece_ty, target->ptr_bytes) / 8u);
                PirType pty = pir_lower_resolve_ptr_type(mod, fn, copy.operands[0]);
                PirValueId base_v = pir_lower_ptr_op_to_val(mod, fn, b, &new_insts, copy.operands[0], ln, lc);
                for (uint32_t p = 0u; p < rsp->count; ++p) {
                    uint64_t off = (uint64_t)p * piece_bytes;
                    PirValueId ptr_p = pir_emit_ptr_add_const(mod, fn, b, &new_insts, base_v, off, target, ln, lc);
                    PirInst ld = pir_make_inst(PIR_OP_LOAD, rsp->piece_ty, ln, lc);
                    ld.align = aligned_offset_align(copy.align, off, piece_bytes);
                    ld.flags = copy.flags;
                    ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
                    ld.operands[0] = pir_op_val(ptr_p, pty);
                    ld.results[0]  = rsp->ids[p];
                    pir_fn_append_inst(fn, &new_insts, ld);
                }
            } else if (copy.op == PIR_OP_STORE) {
                SimdPieces vps;
                if (!simd_operand_to_pieces(copy.operands[0], copy.ty, splits, orig_vals, max_bits, &vps)) {
                    pir_diag_error(diag, ln, 0u, "mismatched oversized vector operand in store");
                    ok = false; break;
                }
                uint32_t piece_bytes = (uint32_t)(pir_type_bits(vps.piece_ty, target->ptr_bytes) / 8u);
                PirType pty = pir_lower_resolve_ptr_type(mod, fn, copy.operands[1]);
                PirValueId base_v = pir_lower_ptr_op_to_val(mod, fn, b, &new_insts, copy.operands[1], ln, lc);
                for (uint32_t p = 0u; p < vps.count; ++p) {
                    uint64_t off = (uint64_t)p * piece_bytes;
                    PirValueId ptr_p = pir_emit_ptr_add_const(mod, fn, b, &new_insts, base_v, off, target, ln, lc);
                    PirInst st = pir_make_inst(PIR_OP_STORE, vps.piece_ty, ln, lc);
                    st.align = aligned_offset_align(copy.align, off, piece_bytes);
                    st.flags = copy.flags;
                    st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
                    st.operands[0] = vps.ops[p];
                    st.operands[1] = pir_op_val(ptr_p, pty);
                    pir_fn_append_inst(fn, &new_insts, st);
                }
            } else if (copy.op == PIR_OP_BITCAST) {
                SimdPieces sps;
                bool has_ssp = simd_operand_to_pieces(copy.operands[0], copy.operands[0].type,
                                                      splits, orig_vals, max_bits, &sps);
                if (has_ssp && rsp && sps.count == rsp->count &&
                    pir_type_bits(sps.piece_ty, target->ptr_bytes) ==
                    pir_type_bits(rsp->piece_ty, target->ptr_bytes)) {
                    for (uint32_t p = 0u; p < rsp->count; ++p) {
                        pir_lower_emit_un(mod, fn, b, &new_insts, PIR_OP_BITCAST, rsp->piece_ty,
                                          sps.ops[p], ln, lc, rsp->ids[p]);
                    }
                } else {
                    /* General cross-lane-count bitcast via entry-block stack slot. */
                    uint32_t total_bytes = (uint32_t)(pir_type_bits(copy.ty, target->ptr_bytes) / 8u);
                    PirValueId vbc_v = pir_fn_emit_entry_alloca(mod, fn, "vbc",
                                                                total_bytes, total_bytes,
                                                                ln, lc, &entry_allocas);
                    if (has_ssp) {
                        uint32_t pb = (uint32_t)(pir_type_bits(sps.piece_ty, target->ptr_bytes) / 8u);
                        for (uint32_t p = 0u; p < sps.count; ++p) {
                            PirValueId sp = pir_emit_ptr_add_const(mod, fn, b, &new_insts, vbc_v,
                                                                   (uint64_t)p * pb, target, ln, lc);
                            PirInst st = pir_make_inst(PIR_OP_STORE, sps.piece_ty, ln, lc);
                            st.align = pb; st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
                            st.operands[0] = sps.ops[p];
                            st.operands[0].has_explicit_type = false;
                            st.operands[1] = pir_op_val(sp, tptr);
                            pir_fn_append_inst(fn, &new_insts, st);
                        }
                    } else {
                        PirType st_ty = copy.operands[0].type;
                        PirOperand st_op = copy.operands[0];
                        if (st_op.kind == PIR_OPER_IMM_INT &&
                            !(st_ty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(st_ty.u.scalar))) {
                            st_ty = pir_type_scalar(total_bytes == 4u ? PIR_SCALAR_I32 : PIR_SCALAR_I64);
                            st_op.type = st_ty;
                        }
                        st_op.has_explicit_type = false;
                        PirInst st = pir_make_inst(PIR_OP_STORE, st_ty, ln, lc);
                        st.align = total_bytes; st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
                        st.operands[0] = st_op;
                        st.operands[1] = pir_op_val(vbc_v, tptr);
                        pir_fn_append_inst(fn, &new_insts, st);
                    }
                    if (rsp) {
                        uint32_t pb = (uint32_t)(pir_type_bits(rsp->piece_ty, target->ptr_bytes) / 8u);
                        for (uint32_t p = 0u; p < rsp->count; ++p) {
                            PirValueId lp = pir_emit_ptr_add_const(mod, fn, b, &new_insts, vbc_v,
                                                                   (uint64_t)p * pb, target, ln, lc);
                            PirInst ld = pir_make_inst(PIR_OP_LOAD, rsp->piece_ty, ln, lc);
                            ld.align = pb; ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
                            ld.operands[0] = pir_op_val(lp, tptr);
                            ld.results[0]  = rsp->ids[p];
                            pir_fn_append_inst(fn, &new_insts, ld);
                        }
                    } else {
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, copy.ty, ln, lc);
                        ld.align = total_bytes; ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
                        ld.operands[0] = pir_op_val(vbc_v, tptr);
                        ld.results[0]  = r0;
                        pir_fn_append_inst(fn, &new_insts, ld);
                    }
                }
            } else if (copy.op == PIR_OP_SELECT) {
                PirType cond_ty = pir_type_vec(pir_vec_mask_type(copy.ty.u.vec));
                SimdPieces cps, tps, fps;
                if (!simd_operand_to_pieces(copy.operands[0], cond_ty, splits, orig_vals, max_bits, &cps) ||
                    !simd_operand_to_pieces(copy.operands[1], copy.ty, splits, orig_vals, max_bits, &tps) ||
                    !simd_operand_to_pieces(copy.operands[2], copy.ty, splits, orig_vals, max_bits, &fps)) {
                    pir_diag_error(diag, ln, 0u, "mismatched oversized vector operand in select");
                    ok = false; break;
                }
                for (uint32_t p = 0u; p < rsp->count; ++p) {
                    PirOperand cond_p = cps.ops[p];
                    if (rsp->piece_ty.kind != PIR_TYPE_VECTOR) {
                        /* Convert -1/0 integer mask lane to i8 1/0 for scalar select. */
                        PirValueId ne = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE,
                                                           cps.piece_ty, 0u, cond_p,
                                                           pir_op_imm_i(0u, false, cps.piece_ty),
                                                           ln, lc, PIR_INVALID_ID);
                        cond_p = pir_op_val(ne, t8);
                    }
                    pir_lower_emit_sel(mod, fn, b, &new_insts, rsp->piece_ty, cond_p,
                                       tps.ops[p], fps.ops[p], ln, lc, rsp->ids[p]);
                }
            } else if (is_cmp_op(copy.op)) {
                SimdPieces aps, bps;
                if (!simd_operand_to_pieces(copy.operands[0], copy.ty, splits, orig_vals, max_bits, &aps) ||
                    !simd_operand_to_pieces(copy.operands[1], copy.ty, splits, orig_vals, max_bits, &bps)) {
                    pir_diag_error(diag, ln, 0u, "mismatched oversized vector operand in cmp");
                    ok = false; break;
                }
                for (uint32_t p = 0u; p < rsp->count; ++p) {
                    PirOperand a_p = aps.ops[p];
                    PirOperand b_p = bps.ops[p];
                    if (rsp->piece_ty.kind != PIR_TYPE_VECTOR) {
                        /* Scalar cmp returns i8 (0/1); widen to -1/0 mask lane. */
                        PirValueId cv = pir_lower_emit_bin(mod, fn, b, &new_insts, copy.op,
                                                           aps.piece_ty, 0u, a_p, b_p, ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_sel(mod, fn, b, &new_insts, rsp->piece_ty, pir_op_val(cv, t8),
                                           pir_op_imm_i(1u, true, rsp->piece_ty),
                                           pir_op_imm_i(0u, false, rsp->piece_ty), ln, lc, rsp->ids[p]);
                    } else {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, copy.op, aps.piece_ty, 0u,
                                           a_p, b_p, ln, lc, rsp->ids[p]);
                    }
                }
            } else if (is_vec_cast_op(copy.op) && copy.ty.kind == PIR_TYPE_VECTOR &&
                       copy.operand_count == 1u && copy.operands[0].type.kind == PIR_TYPE_VECTOR) {
                SimdPieces sps;
                bool has_ssp = simd_operand_to_pieces(copy.operands[0], copy.operands[0].type,
                                                      splits, orig_vals, max_bits, &sps);
                if (has_ssp && rsp && sps.count == rsp->count) {
                    for (uint32_t p = 0u; p < rsp->count; ++p) {
                        PirInst ni = pir_make_inst(copy.op, rsp->piece_ty, ln, lc);
                        ni.flags         = copy.flags;
                        ni.operand_count = 1u;
                        ni.operands      = pir_alloc_ops(mod, 1u);
                        ni.operands[0]   = sps.ops[p];
                        ni.results[0]    = rsp->ids[p];
                        pir_fn_append_inst(fn, &new_insts, ni);
                    }
                } else {
                    /* Cross-width vector cast where source and destination have different piece counts. */
                    PirVecType svt = copy.operands[0].type.u.vec;
                    PirVecType dvt = copy.ty.u.vec;
                    uint32_t lanes = pir_vec_lanes(dvt);
                    PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                    PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                    bool src_scalar = has_ssp && (sps.piece_ty.kind != PIR_TYPE_VECTOR);
                    bool dst_scalar = (rsp != NULL) && (rsp->piece_ty.kind != PIR_TYPE_VECTOR);
                    uint32_t src_piece_lanes = (has_ssp && !src_scalar)
                                               ? pir_vec_lanes(sps.piece_ty.u.vec) : lanes;
                    uint32_t dst_piece_lanes = (rsp != NULL && !dst_scalar)
                                               ? pir_vec_lanes(rsp->piece_ty.u.vec) : lanes;

                    PirValueId dst_cur[8] = {
                        PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID,
                        PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID
                    };
                    for (uint32_t l = 0u; l < lanes && ok; ++l) {
                        PirOperand src_lane_op;
                        if (src_scalar) {
                            src_lane_op = sps.ops[l];
                        } else {
                            PirType ex_ty = has_ssp ? sps.piece_ty : copy.operands[0].type;
                            PirInst ex = pir_make_inst(PIR_OP_EXTRACT, ex_ty, ln, lc);
                            ex.imm_u64 = has_ssp ? (l % src_piece_lanes) : l;
                            ex.operand_count = 1u; ex.operands = pir_alloc_ops(mod, 1u);
                            ex.operands[0] = has_ssp ? sps.ops[l / src_piece_lanes] : copy.operands[0];
                            if (ex.operands[0].kind == PIR_OPER_UNDEF) ex.operands[0].has_explicit_type = false;
                            ex.results[0]  = pir_fn_new_val(mod, fn, "vc_e", sel_ty, b, PIR_INVALID_ID, 0u);
                            pir_fn_append_inst(fn, &new_insts, ex);
                            src_lane_op = pir_op_val(ex.results[0], sel_ty);
                        }

                        PirInst cv = pir_make_inst(copy.op, del_ty, ln, lc);
                        cv.flags = copy.flags;
                        cv.operand_count = 1u; cv.operands = pir_alloc_ops(mod, 1u);
                        cv.operands[0] = src_lane_op;
                        cv.results[0]  = dst_scalar
                                         ? rsp->ids[l]
                                         : pir_fn_new_val(mod, fn, "vc_c", del_ty, b, PIR_INVALID_ID, 0u);
                        pir_fn_append_inst(fn, &new_insts, cv);

                        if (dst_scalar) continue;
                        uint32_t dp = (rsp == NULL) ? 0u : (l / dst_piece_lanes);
                        uint32_t dl = (rsp == NULL) ? l  : (l % dst_piece_lanes);
                        if (dp >= 8u) {
                            pir_diag_error(diag, ln, 0u, "cross-width vector cast exceeded max piece count");
                            ok = false; break;
                        }
                        dst_cur[dp] = emit_vec_lane_build(mod, fn, b, &new_insts,
                                                          (rsp == NULL) ? copy.ty : rsp->piece_ty,
                                                          del_ty, dst_cur[dp], cv.results[0],
                                                          dl, dst_piece_lanes,
                                                          (rsp == NULL) ? r0 : rsp->ids[dp], ln, lc);
                    }
                    if (!ok) break;
                }
            } else if (copy.op == PIR_OP_RET && ret_is_ov) {
                if (ret_is_cabi_sret) {
                    if (copy.operand_count < 1u) {
                        pir_diag_error(diag, ln, 0u, "missing vector operand in C ABI sret return");
                        ok = false; break;
                    }
                    uint32_t vbytes = (uint32_t)(pir_vec_bits(orig_ret_ty.u.vec) / 8u);
                    PirInst st = pir_make_inst(PIR_OP_STORE, orig_ret_ty, ln, lc);
                    st.align = vbytes > 0u ? vbytes : 1u;
                    st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
                    st.operands[0] = copy.operands[0];
                    st.operands[1] = pir_op_val(ret_out_val, tptr);
                    pir_fn_append_inst(fn, &new_insts, st);
                    PirInst *slot = &fn->insts.data[iid];
                    slot->ty            = tvoid;
                    slot->operand_count = 0u;
                    slot->operands      = NULL;
                    PIR_VEC_PUSH(&new_insts, iid);
                    continue;
                }
                SimdPieces sps;
                if (copy.operand_count < 1u ||
                    !simd_operand_to_pieces(copy.operands[0], orig_ret_ty, splits, orig_vals, max_bits, &sps)) {
                    pir_diag_error(diag, ln, 0u,
                                   "mismatched oversized vector operand in ret");
                    ok = false; break;
                }
                if (ret_is_mret) {
                    /* SysV AMD64 without AVX: return split v128 pieces directly as multi-value ret. */
                    PirInst *slot = &fn->insts.data[iid];
                    slot->ty            = sps.piece_ty;
                    slot->operand_count = sps.count;
                    slot->operands      = pir_alloc_ops(mod, sps.count);
                    for (uint32_t p = 0u; p < sps.count; ++p) {
                        slot->operands[p] = sps.ops[p];
                    }
                    PIR_VEC_PUSH(&new_insts, iid);
                } else {
                    /* Store split return vector pieces into hidden sret/out pointer, then void ret. */
                    uint64_t pbytes = pir_type_bits(sps.piece_ty, target->ptr_bytes) / 8u;
                    for (uint32_t p = 0u; p < sps.count; ++p) {
                        PirValueId dp = pir_emit_ptr_add_const(mod, fn, b, &new_insts, ret_out_val,
                                                               (uint64_t)p * pbytes, target, ln, lc);
                        PirInst st = pir_make_inst(PIR_OP_STORE, sps.piece_ty, ln, lc);
                        st.align = (uint32_t)(pbytes > 0u ? pbytes : 1u);
                        st.operand_count = 2u; st.operands = pir_alloc_ops(mod, 2u);
                        st.operands[0] = sps.ops[p];
                        st.operands[1] = pir_op_val(dp, tptr);
                        pir_fn_append_inst(fn, &new_insts, st);
                    }
                    PirInst *slot = &fn->insts.data[iid];
                    slot->ty            = tvoid;
                    slot->operand_count = 0u;
                    slot->operands      = NULL;
                    PIR_VEC_PUSH(&new_insts, iid);
                }
            } else if (copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT) {
                /* Lower oversized vector return (either SysV x64 v256 multi-ret or hidden sret
                 * stack buffer + arg 0), and split oversized vector arguments matching callee params. */
                bool call_ret_ov = needs_split(copy.ty, max_bits);
                bool call_is_var = false;
                bool call_is_c   = false;
                uint32_t fixed_n = 0u;
                if (copy.sig_id < mod->sigs.len) {
                    const PirSigDef *sig = &mod->sigs.data[copy.sig_id];
                    call_is_var = sig->is_variadic;
                    call_is_c   = (sig->cc == PIR_CC_C);
                    fixed_n     = sig_orig_params[copy.sig_id];
                } else if (copy.op == PIR_OP_CALL && copy.operands[0].kind == PIR_OPER_SYM &&
                           copy.operands[0].u.sym.is_func &&
                           copy.operands[0].u.sym.id < orig_funcs) {
                    const PirFunction *cal = &mod->funcs.data[copy.operands[0].u.sym.id];
                    call_is_var = cal->is_variadic;
                    call_is_c   = (cal->cc == PIR_CC_C);
                    fixed_n     = fn_orig_params[copy.operands[0].u.sym.id];
                }
                bool call_ret_mret = call_ret_ov &&
                                     simd_ret_uses_multiret(target, call_is_c ? PIR_CC_C : PIR_CC_INTERNAL, copy.ty);
                bool call_ret_sret = (call_ret_ov && !call_ret_mret) || call_is_cabi_sret;
                PirValueId ret_tmp = PIR_INVALID_ID;
                if (call_ret_sret) {
                    uint64_t tbytes = pir_vec_bits(copy.ty.u.vec) / 8u;
                    ret_tmp = pir_fn_emit_entry_alloca(mod, fn, "sv_ret",
                                                       tbytes, (uint32_t)tbytes,
                                                       ln, lc, &entry_allocas);
                }
                PIR_VEC(PirOperand) nargs = {0};
                PIR_VEC_PUSH(&nargs, copy.operands[0]);
                if (call_ret_sret) {
                    PIR_VEC_PUSH(&nargs, pir_op_val(ret_tmp, tptr));
                }
                for (uint32_t k = 1u; k < copy.operand_count; ++k) {
                    PirOperand a = copy.operands[k];
                    SimdPieces sps;
                    if (simd_operand_to_pieces(a, a.type, splits, orig_vals, max_bits, &sps)) {
                        bool is_var_arg = call_is_var && (k - 1u) >= fixed_n;
                        bool promote_f32 = (max_bits == 0u && is_var_arg && call_is_c &&
                                            sps.piece_ty.kind == PIR_TYPE_SCALAR &&
                                            sps.piece_ty.u.scalar == PIR_SCALAR_F32);
                        for (uint32_t p = 0u; p < sps.count; ++p) {
                            PirOperand po = sps.ops[p];
                            if (promote_f32) {
                                /* C99 default argument promotion for scalarized variadic f32 vector pieces. */
                                if (po.kind == PIR_OPER_UNDEF) {
                                    po = simd_op_undef(tf64, true);
                                } else {
                                    PirValueId extv = pir_lower_emit_un(mod, fn, b, &new_insts, PIR_OP_FPEXT,
                                                                        tf64, po, ln, lc, PIR_INVALID_ID);
                                    po = pir_op_val(extv, tf64);
                                }
                            }
                            po.call_stack_align  = (p == 0u) ? a.call_stack_align : 0u;
                            po.call_force_stack  = a.call_force_stack;
                            po.call_group_words  = a.call_group_words;
                            po.has_explicit_type = a.has_explicit_type || is_var_arg;
                            PIR_VEC_PUSH(&nargs, po);
                        }
                    } else {
                        PIR_VEC_PUSH(&nargs, a);
                    }
                }
                PirInst *slot = &fn->insts.data[iid];
                slot->operand_count = nargs.len;
                slot->operands      = pir_alloc_ops(mod, nargs.len);
                memcpy(slot->operands, nargs.data, nargs.len * sizeof(PirOperand));
                PIR_VEC_FREE(&nargs);
                if (call_ret_mret) {
                    PirType pty;
                    uint32_t pcnt = 0u;
                    pir_vec_split_spec(copy.ty.u.vec, 128u, &pty, &pcnt);
                    slot->ty            = pty;
                    slot->results[0]    = PIR_INVALID_ID;
                    slot->results[1]    = PIR_INVALID_ID;
                    slot->extra_results = NULL;
                    slot->result_count  = 0u;
                    if (rsp) {
                        if (rsp->count > 2u) {
                            pir_inst_alloc_results(mod, slot, rsp->count);
                        }
                        for (uint32_t p = 0u; p < rsp->count; ++p) {
                            pir_inst_set_result(slot, p, rsp->ids[p]);
                            fn->values.data[rsp->ids[p]].def_block   = b;
                            fn->values.data[rsp->ids[p]].def_inst    = iid;
                            fn->values.data[rsp->ids[p]].param_index = p;
                        }
                    }
                    PIR_VEC_PUSH(&new_insts, iid);
                } else {
                    if (call_ret_sret) {
                        slot->ty            = tvoid;
                        slot->results[0]    = PIR_INVALID_ID;
                        slot->results[1]    = PIR_INVALID_ID;
                        slot->extra_results = NULL;
                        slot->result_count  = 0u;
                    }
                    PIR_VEC_PUSH(&new_insts, iid);
                    if (call_ret_sret && rsp) {
                        uint64_t pbytes = pir_type_bits(rsp->piece_ty, target->ptr_bytes) / 8u;
                        for (uint32_t p = 0u; p < rsp->count; ++p) {
                            PirValueId sp_ptr = pir_emit_ptr_add_const(mod, fn, b, &new_insts, ret_tmp,
                                                                       (uint64_t)p * pbytes, target, ln, lc);
                            PirInst ld = pir_make_inst(PIR_OP_LOAD, rsp->piece_ty, ln, lc);
                            ld.align = (uint32_t)(pbytes > 0u ? pbytes : 1u);
                            ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
                            ld.operands[0] = pir_op_val(sp_ptr, tptr);
                            ld.results[0]  = rsp->ids[p];
                            pir_fn_append_inst(fn, &new_insts, ld);
                        }
                    } else if (call_is_cabi_sret && r0 != PIR_INVALID_ID) {
                        uint32_t vbytes = (uint32_t)(pir_vec_bits(copy.ty.u.vec) / 8u);
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, copy.ty, ln, lc);
                        ld.align = vbytes > 0u ? vbytes : 1u;
                        ld.operand_count = 1u; ld.operands = pir_alloc_ops(mod, 1u);
                        ld.operands[0] = pir_op_val(ret_tmp, tptr);
                        ld.results[0]  = r0;
                        pir_fn_append_inst(fn, &new_insts, ld);
                    }
                }
            } else {
                /* Generic lane-wise unary or binary op (arith, bitwise, shift, float). */
                if (!rsp || copy.op == PIR_OP_RET || copy.op == PIR_OP_INVOKE ||
                    copy.operand_count > 3u) {
                    pir_diag_error(diag, ln, 0u,
                                   "oversized vector exceeds target SIMD width (%u bits) in unsupported op",
                                   (unsigned)max_bits);
                    ok = false; break;
                }
                SimdPieces ops_p[3];
                for (uint32_t k = 0u; k < copy.operand_count; ++k) {
                    if (!simd_operand_to_pieces(copy.operands[k], copy.ty, splits, orig_vals, max_bits, &ops_p[k]) ||
                        ops_p[k].count != rsp->count) {
                        pir_diag_error(diag, ln, 0u,
                                       "mismatched oversized vector operand in SIMD legalization");
                        ok = false; break;
                    }
                }
                if (!ok) break;
                for (uint32_t p = 0u; p < rsp->count; ++p) {
                    PirInst ni = pir_make_inst(copy.op, rsp->piece_ty, ln, lc);
                    ni.flags         = copy.flags;
                    ni.operand_count = copy.operand_count;
                    ni.operands      = pir_alloc_ops(mod, copy.operand_count);
                    for (uint32_t k = 0u; k < copy.operand_count; ++k) {
                        ni.operands[k] = ops_p[k].ops[p];
                    }
                    ni.results[0] = rsp->ids[p];
                    pir_fn_append_inst(fn, &new_insts, ni);
                }
            }
        }
        if (!ok) {
            PIR_VEC_FREE(&new_insts);
            break;
        }
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
        fn->blocks.data[b].insts = new_insts;
    }

    if (ok) {
        pir_fn_prepend_entry_insts(fn, &entry_allocas);
        pir_lower_apply_alias_pairs(fn, aliases.data, aliases.len);
    } else {
        PIR_VEC_FREE(&entry_allocas);
    }
    PIR_VEC_FREE(&aliases);
    free(splits);
    return ok;
}

bool pir_legalize_simd(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    bool need_cabi_vec_sret = (target->arch == PIR_ARCH_RV64);
    if (target->caps.max_simd_bits >= 512u && !need_cabi_vec_sret) {
        return true;
    }
    uint16_t max_bits   = target->caps.max_simd_bits;
    uint32_t orig_funcs = mod->funcs.len;
    uint32_t orig_sigs  = mod->sigs.len;
    uint32_t *fn_orig_params  = (uint32_t *)calloc(orig_funcs + 1u, sizeof(uint32_t));
    uint32_t *sig_orig_params = (uint32_t *)calloc(orig_sigs + 1u, sizeof(uint32_t));
    if (!fn_orig_params || !sig_orig_params) abort();
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        fn_orig_params[fi] = mod->funcs.data[fi].param_count;
    }
    for (uint32_t si = 0u; si < orig_sigs; ++si) {
        sig_orig_params[si] = mod->sigs.data[si].param_count;
    }

    bool ok = true;
    for (uint32_t fi = 0u; fi < orig_funcs && ok; ++fi) {
        if (mod->funcs.data[fi].is_defined && mod->funcs.data[fi].naked_asm == NULL) {
            if (!legalize_simd_func(mod, target, fi, fn_orig_params, sig_orig_params, orig_funcs, diag)) {
                ok = false;
            }
        } else {
            (void)split_simd_signature(mod, target, mod->funcs.data[fi].cc, &mod->funcs.data[fi].attrs,
                                       &mod->funcs.data[fi].params, &mod->funcs.data[fi].param_count,
                                       &mod->funcs.data[fi].ret_type, &mod->funcs.data[fi].ret_types,
                                       &mod->funcs.data[fi].ret_count, &mod->funcs.data[fi].cabi_ret,
                                       NULL, NULL, max_bits);
        }
    }
    free(fn_orig_params);
    free(sig_orig_params);
    if (!ok) return false;

    for (uint32_t si = 0u; si < mod->sigs.len; ++si) {
        (void)split_simd_signature(mod, target, mod->sigs.data[si].cc, &mod->sigs.data[si].attrs,
                                   &mod->sigs.data[si].params, &mod->sigs.data[si].param_count,
                                   &mod->sigs.data[si].ret_type, &mod->sigs.data[si].ret_types,
                                   &mod->sigs.data[si].ret_count, &mod->sigs.data[si].cabi_ret,
                                   NULL, NULL, max_bits);
    }

    /* Flatten oversized typed vector globals (> max_simd_bits) into raw byte/zeroinit data. */
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        PirGlobal *g = &mod->globals.data[gi];
        if (!g->has_type || g->type.kind != PIR_TYPE_VECTOR) continue;
        if (pir_vec_bits(g->type.u.vec) <= max_bits) continue;
        PirVecType vt = g->type.u.vec;
        PirScalarType elem = pir_vec_elem_scalar(vt);
        uint32_t lanes = pir_vec_lanes(vt);
        uint32_t esz = pir_scalar_bits(elem, target->ptr_bytes) / 8u;
        uint32_t total_bytes = lanes * esz;
        uint32_t nat_align   = pir_type_layout(mod, target, g->type).align;
        if (g->align < nat_align) g->align = nat_align;
        if (g->linkage == PIR_LINK_EXTERN) {
            g->has_type    = true;
            g->type        = pir_type_scalar(PIR_SCALAR_I8);
            g->is_zeroinit = false;
            g->is_braced   = false;
            g->item_count  = 0u;
            g->items       = NULL;
            continue;
        }
        g->has_type = false;
        g->type     = pir_type_scalar(PIR_SCALAR_VOID);
        if (g->is_zeroinit || g->item_count == 0u ||
            (g->item_count == 1u && g->items[0].kind == PIR_GITEM_ZERO)) {
            g->is_zeroinit   = true;
            g->is_braced     = false;
            g->item_count    = 1u;
            g->items         = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
            g->items[0].kind = PIR_GITEM_ZERO;
            g->items[0].len  = total_bytes;
        } else {
            uint8_t *buf = PIR_ARENA_NEW_ARRAY(&mod->arena, uint8_t, total_bytes);
            memset(buf, 0, total_bytes);
            for (uint32_t l = 0u; l < lanes && l < g->item_count; ++l) {
                const PirGlobalItem *it = &g->items[l];
                uint64_t raw = 0u;
                if (it->kind == PIR_GITEM_INT) {
                    if (pir_scalar_is_float(elem)) {
                        raw = pir_gitem_float_bits(it, elem);
                    } else {
                        raw = it->int_neg ? (UINT64_C(0) - it->int_lo) : it->int_lo;
                    }
                } else if (it->kind == PIR_GITEM_FLOAT) {
                    raw = pir_gitem_float_bits(it, elem);
                }
                for (uint32_t k = 0u; k < esz; ++k) {
                    uint32_t sh = target->is_big_endian ? ((esz - 1u - k) * 8u) : (k * 8u);
                    buf[l * esz + k] = (uint8_t)((raw >> sh) & 0xFFu);
                }
            }
            g->is_braced      = true;
            g->item_count     = 1u;
            g->items          = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
            g->items[0].kind  = PIR_GITEM_BYTES;
            g->items[0].bytes = buf;
            g->items[0].len   = total_bytes;
        }
    }
    return true;
}
