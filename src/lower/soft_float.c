/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Reusable Soft-Float Legalization Pass (f32 -> i32, f64 -> i64).
 *
 * Triggered when `!target->caps.has_hw_fp` (e.g., AVR, soft-float ARM/RV32I).
 * Runs after optional ops legalization and BEFORE `pir_legalize_i64` / `pir_legalize_i32`,
 * so all lowered f64 (now i64) and f32 (now i32) operations, calls, returns,
 * spills, and globals are automatically lowered down to native integer width.
 *
 * Standard libgcc / compiler-rt helper conventions:
 *   f32: __addsf3, __subsf3, __mulsf3, __divsf3, __extendsfdf2,
 *        __floatsisf, __floatunsisf, __floatdisf, __floatundisf,
 *        __fixsfsi, __fixunssfsi, __fixsfdi, __fixunssfdi, __pir_fcmp_sf
 *   f64: __adddf3, __subdf3, __muldf3, __divdf3, __truncdfsf2,
 *        __floatsidf, __floatunsidf, __floatdidf, __floatundidf,
 *        __fixdfsi, __fixunsdfsi, __fixdfdi, __fixunsdfdi, __pir_fcmp_df
 *
 * __pir_fcmp_{sf,df}(a, b) -> i8:
 *   -1 (0xFF) if a < b, 0 if a == b, 1 if a > b, 2 if unordered (NaN).
 */

#include "lower/lower.h"
#include "target/target.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static bool is_f32(PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_F32;
}

static bool is_f64(PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_F64;
}

static bool is_fp(PirType t) {
    return is_f32(t) || is_f64(t);
}

static PirType map_fp_type(PirType t) {
    if (is_f32(t)) return pir_type_scalar(PIR_SCALAR_I32);
    if (is_f64(t)) return pir_type_scalar(PIR_SCALAR_I64);
    return t;
}

static PirOperand map_float_imm_to_int(PirOperand op, PirType int_ty, uint64_t bits) {
    PirOperand r = pir_op_imm_i(bits, false, int_ty);
    r.has_explicit_type = op.has_explicit_type;
    r.call_stack_align  = op.call_stack_align;
    r.call_force_stack  = op.call_force_stack;
    r.call_group_words  = op.call_group_words;
    return r;
}

static PirOperand map_fp_operand(PirOperand op) {
    if (op.kind == PIR_OPER_IMM_FLOAT) {
        PirType it = map_fp_type(op.type);
        uint64_t bits = is_f32(op.type) ? (op.u.imm_float.bits & UINT32_MAX) : op.u.imm_float.bits;
        return map_float_imm_to_int(op, it, bits);
    }
    if (is_fp(op.type)) {
        op.type = map_fp_type(op.type);
    }
    return op;
}

static void map_branch_target_fp(PirBranchTarget *bt) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        bt->args[k] = map_fp_operand(bt->args[k]);
    }
}

static PirValueId emit_sf_call(PirModule *mod, PirFuncId fi, PirBlockId b, PirInstIdVec *out,
                               const char *hname, PirType arg_ty, uint32_t nargs, PirType ret_ty,
                               const PirOperand *args, uint32_t ln, uint32_t lc,
                               PirValueId dst, PirDiag *diag) {
    PirType ptys[2] = { arg_ty, arg_ty };
    PirFuncId hid = pir_ensure_verified_extern_func(mod, hname, ptys, nargs, ret_ty,
                                                    ln, "soft-float legalization", diag);
    if (hid == PIR_INVALID_ID) return PIR_INVALID_ID;
    PirFunction *fn = &mod->funcs.data[fi];
    PirInst cl = pir_make_inst(PIR_OP_CALL, ret_ty, ln, lc);
    cl.flags = PIR_FLAG_NOUNWIND;
    cl.operand_count = 1u + nargs;
    cl.operands = pir_alloc_ops(mod, 1u + nargs);
    cl.operands[0] = pir_op_sym_func(mod->funcs.data[hid].name, hid);
    for (uint32_t k = 0u; k < nargs; ++k) cl.operands[1u + k] = args[k];
    cl.results[0] = (dst != PIR_INVALID_ID)
                    ? dst : pir_fn_new_val(mod, fn, "sfc", ret_ty, b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, cl);
    return cl.results[0];
}

static PirValueId emit_call1(PirModule *mod, PirFuncId fi, PirBlockId b, PirInstIdVec *out,
                             const char *hname, PirType arg_ty, PirType ret_ty,
                             PirOperand a, uint32_t ln, uint32_t lc,
                             PirValueId dst, PirDiag *diag) {
    return emit_sf_call(mod, fi, b, out, hname, arg_ty, 1u, ret_ty, &a, ln, lc, dst, diag);
}

static PirValueId emit_call2(PirModule *mod, PirFuncId fi, PirBlockId b, PirInstIdVec *out,
                             const char *hname, PirType arg_ty, PirType ret_ty,
                             PirOperand a, PirOperand c, uint32_t ln, uint32_t lc,
                             PirValueId dst, PirDiag *diag) {
    PirOperand ops[2] = { a, c };
    return emit_sf_call(mod, fi, b, out, hname, arg_ty, 2u, ret_ty, ops, ln, lc, dst, diag);
}

static void rewrite_cabi_ret_fp(PirCabiRetInfo *cr) {
    if (cr->kind != PIR_CABI_RET_MULTI_REG) return;
    for (uint32_t k = 0u; k < cr->reg_count && k < 8u; ++k) {
        cr->regs[k] = map_fp_type(cr->regs[k]);
    }
}

static void rewrite_fp_gitem_to_int(PirGlobalItem *it, bool is_f32_item, PirScalarType new_item_sc) {
    uint64_t bits = 0u;
    if (it->kind == PIR_GITEM_FLOAT) {
        if (is_f32_item) {
            bits = it->has_f32_bits ? (uint64_t)it->float32_bits : (it->float_bits & UINT32_MAX);
        } else {
            bits = it->float_bits;
        }
    } else if (it->kind == PIR_GITEM_INT) {
        if (is_f32_item) {
            float fv = it->int_neg ? -(float)it->int_lo : (float)it->int_lo;
            uint32_t fb = 0u;
            memcpy(&fb, &fv, 4u);
            bits = (uint64_t)fb;
        } else {
            double dv = it->int_neg ? -(double)it->int_lo : (double)it->int_lo;
            memcpy(&bits, &dv, 8u);
        }
    } else {
        return;
    }
    it->kind        = PIR_GITEM_INT;
    it->item_scalar = new_item_sc;
    it->int_lo      = bits;
    it->int_hi      = 0u;
    it->int_neg     = false;
}

bool pir_legalize_soft_float(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    if (!target || target->caps.has_hw_fp) {
        return true;
    }

    PirType t8  = pir_type_scalar(PIR_SCALAR_I8);
    PirType t32 = pir_type_scalar(PIR_SCALAR_I32);
    PirType t64 = pir_type_scalar(PIR_SCALAR_I64);

    /* Record original param/variadic info before rewriting declarations. */
    uint32_t orig_funcs = mod->funcs.len;
    uint32_t orig_sigs  = mod->sigs.len;

    /* 1. Rewrite all function & signature declarations (f32 -> i32, f64 -> i64). */
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        fn->ret_type = map_fp_type(fn->ret_type);
        rewrite_cabi_ret_fp(&fn->cabi_ret);
        for (uint32_t i = 0u; i < fn->param_count; ++i) {
            fn->params[i].type = map_fp_type(fn->params[i].type);
        }
    }
    for (uint32_t si = 0u; si < orig_sigs; ++si) {
        PirSigDef *sig = &mod->sigs.data[si];
        sig->ret_type = map_fp_type(sig->ret_type);
        rewrite_cabi_ret_fp(&sig->cabi_ret);
        for (uint32_t i = 0u; i < sig->param_count; ++i) {
            sig->params[i].type = map_fp_type(sig->params[i].type);
        }
    }

    /* 2. Rewrite typed f32/f64 globals and untyped braced f32/f64 global items
     *    to integer bit-pattern globals/items (i32/i64). */
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        PirGlobal *g = &mod->globals.data[gi];
        if (g->has_type && is_fp(g->type)) {
            bool g32 = is_f32(g->type);
            g->type = g32 ? t32 : t64;
            if (g->linkage != PIR_LINK_EXTERN && !g->is_zeroinit && g->item_count > 0u) {
                rewrite_fp_gitem_to_int(&g->items[0], g32, PIR_SCALAR_VOID);
            }
        } else if (!g->has_type && g->is_braced && g->linkage != PIR_LINK_EXTERN) {
            for (uint32_t k = 0u; k < g->item_count; ++k) {
                PirGlobalItem *it = &g->items[k];
                if (it->item_scalar == PIR_SCALAR_F32) {
                    rewrite_fp_gitem_to_int(it, true, PIR_SCALAR_I32);
                } else if (it->item_scalar == PIR_SCALAR_F64) {
                    rewrite_fp_gitem_to_int(it, false, PIR_SCALAR_I64);
                }
            }
        }
    }

    /* 3. Rewrite all defined functions. */
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        if (!mod->funcs.data[fi].is_defined || mod->funcs.data[fi].naked_asm != NULL) continue;

        /* Track which values were originally f32 / f64 before rewriting their types. */
        uint32_t orig_vals = mod->funcs.data[fi].values.len;
        uint8_t *val_fp_kind = (uint8_t *)calloc(orig_vals + 1u, 1u);
        if (!val_fp_kind) abort();
        for (uint32_t v = 0u; v < orig_vals; ++v) {
            PirType vt = mod->funcs.data[fi].values.data[v].type;
            if (is_f32(vt)) {
                val_fp_kind[v] = 1u;
                mod->funcs.data[fi].values.data[v].type = t32;
            } else if (is_f64(vt)) {
                val_fp_kind[v] = 2u;
                mod->funcs.data[fi].values.data[v].type = t64;
            }
        }

        PIR_VEC(PirAliasPair) aliases = {0};

        for (uint32_t b = 0u; b < mod->funcs.data[fi].blocks.len; ++b) {
            PirInstIdVec new_insts = {0};
            uint32_t old_len = mod->funcs.data[fi].blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = mod->funcs.data[fi].blocks.data[b].insts.data[j];
                PirInst copy  = mod->funcs.data[fi].insts.data[iid];
                uint32_t ln = copy.src_line, lc = copy.loc_idx;

                if (copy.op == PIR_OP_JMP || copy.op == PIR_OP_BR || copy.op == PIR_OP_SWITCH) {
                    map_branch_target_fp(&mod->funcs.data[fi].insts.data[iid].targets[0]);
                    if (copy.op == PIR_OP_BR) {
                        map_branch_target_fp(&mod->funcs.data[fi].insts.data[iid].targets[1]);
                    } else if (copy.op == PIR_OP_SWITCH) {
                        for (uint32_t c = 0u; c < copy.switch_case_count; ++c) {
                            map_branch_target_fp(&mod->funcs.data[fi].insts.data[iid].switch_cases[c].target);
                        }
                    }
                    PIR_VEC_PUSH(&new_insts, iid);
                    continue;
                }

                if (copy.op == PIR_OP_BITCAST) {
                    bool dst_fp = is_fp(copy.ty);
                    bool src_fp = is_fp(copy.operands[0].type) ||
                                  (copy.operands[0].kind == PIR_OPER_VAL &&
                                   copy.operands[0].u.val < orig_vals &&
                                   val_fp_kind[copy.operands[0].u.val] != 0u);
                    if (dst_fp || src_fp) {
                        PirOperand mo = map_fp_operand(copy.operands[0]);
                        PirType dty = map_fp_type(copy.ty);
                        if (pir_type_eq(dty, mo.type)) {
                            if (mo.kind == PIR_OPER_VAL) {
                                PirAliasPair al = { copy.results[0], mo.u.val };
                                PIR_VEC_PUSH(&aliases, al);
                            } else {
                                pir_lower_emit_un(mod, &mod->funcs.data[fi], b, &new_insts, PIR_OP_CONST,
                                                  dty, mo, ln, lc, copy.results[0]);
                            }
                        } else {
                            PirInst *slot = &mod->funcs.data[fi].insts.data[iid];
                            slot->ty = dty;
                            PirOperand *nops = pir_alloc_ops(mod, 1u);
                            nops[0] = mo;
                            slot->operands = nops;
                            PIR_VEC_PUSH(&new_insts, iid);
                        }
                        continue;
                    }
                    PIR_VEC_PUSH(&new_insts, iid);
                    continue;
                }

                if (copy.op == PIR_OP_FNEG) {
                    bool f32 = is_f32(copy.ty);
                    PirType ity = f32 ? t32 : t64;
                    uint64_t smask = f32 ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000);
                    PirOperand a = map_fp_operand(copy.operands[0]);
                    pir_lower_emit_bin(mod, &mod->funcs.data[fi], b, &new_insts, PIR_OP_XOR, ity, 0u,
                                       a, pir_op_imm_i(smask, false, ity), ln, lc, copy.results[0]);
                    continue;
                }

                if (copy.op == PIR_OP_FADD || copy.op == PIR_OP_FSUB ||
                    copy.op == PIR_OP_FMUL || copy.op == PIR_OP_FDIV) {
                    bool f32 = is_f32(copy.ty);
                    PirType ity = f32 ? t32 : t64;
                    const char *hname = (copy.op == PIR_OP_FADD) ? (f32 ? "__addsf3" : "__adddf3")
                                      : (copy.op == PIR_OP_FSUB) ? (f32 ? "__subsf3" : "__subdf3")
                                      : (copy.op == PIR_OP_FMUL) ? (f32 ? "__mulsf3" : "__muldf3")
                                                                 : (f32 ? "__divsf3" : "__divdf3");
                    PirOperand a = map_fp_operand(copy.operands[0]);
                    PirOperand c = map_fp_operand(copy.operands[1]);
                    if (emit_call2(mod, fi, b, &new_insts, hname, ity, ity, a, c, ln, lc,
                                   copy.results[0], diag) == PIR_INVALID_ID) {
                        PIR_VEC_FREE(&new_insts); PIR_VEC_FREE(&aliases); free(val_fp_kind);
                        return false;
                    }
                    continue;
                }

                if (copy.op == PIR_OP_FPEXT || copy.op == PIR_OP_FPTRUNC) {
                    bool is_ext = (copy.op == PIR_OP_FPEXT);
                    PirOperand a = map_fp_operand(copy.operands[0]);
                    if (emit_call1(mod, fi, b, &new_insts,
                                   is_ext ? "__extendsfdf2" : "__truncdfsf2",
                                   is_ext ? t32 : t64, is_ext ? t64 : t32,
                                   a, ln, lc, copy.results[0], diag) == PIR_INVALID_ID) {
                        PIR_VEC_FREE(&new_insts); PIR_VEC_FREE(&aliases); free(val_fp_kind);
                        return false;
                    }
                    continue;
                }

                if (copy.op == PIR_OP_SITOFP || copy.op == PIR_OP_UITOFP) {
                    bool is_s = (copy.op == PIR_OP_SITOFP);
                    bool d32  = is_f32(copy.ty);
                    PirType dty = d32 ? t32 : t64;
                    PirOperand src = copy.operands[0];
                    PirScalarType ssc = src.type.u.scalar;
                    if (ssc == PIR_SCALAR_I64) {
                        const char *hname = is_s ? (d32 ? "__floatdisf" : "__floatdidf")
                                                 : (d32 ? "__floatundisf" : "__floatundidf");
                        if (emit_call1(mod, fi, b, &new_insts, hname, t64, dty, src, ln, lc,
                                       copy.results[0], diag) == PIR_INVALID_ID) {
                            PIR_VEC_FREE(&new_insts); PIR_VEC_FREE(&aliases); free(val_fp_kind);
                            return false;
                        }
                    } else {
                        PirOperand s32 = src;
                        if (ssc == PIR_SCALAR_I8 || ssc == PIR_SCALAR_I16) {
                            PirValueId wv = pir_lower_emit_un(mod, &mod->funcs.data[fi], b, &new_insts,
                                                              is_s ? PIR_OP_SEXT : PIR_OP_ZEXT, t32, src,
                                                              ln, lc, PIR_INVALID_ID);
                            s32 = pir_op_val(wv, t32);
                        }
                        const char *hname = is_s ? (d32 ? "__floatsisf" : "__floatsidf")
                                                 : (d32 ? "__floatunsisf" : "__floatunsidf");
                        if (emit_call1(mod, fi, b, &new_insts, hname, t32, dty, s32, ln, lc,
                                       copy.results[0], diag) == PIR_INVALID_ID) {
                            PIR_VEC_FREE(&new_insts); PIR_VEC_FREE(&aliases); free(val_fp_kind);
                            return false;
                        }
                    }
                    continue;
                }

                if (copy.op >= PIR_OP_FCMP_OEQ && copy.op <= PIR_OP_FCMP_UGE) {
                    bool f32 = is_f32(copy.ty);
                    PirType ity = f32 ? t32 : t64;
                    PirOperand a = map_fp_operand(copy.operands[0]);
                    PirOperand c = map_fp_operand(copy.operands[1]);
                    PirValueId cmp = emit_call2(mod, fi, b, &new_insts,
                                                f32 ? "__pir_fcmp_sf" : "__pir_fcmp_df",
                                                ity, t8, a, c, ln, lc, PIR_INVALID_ID, diag);
                    if (cmp == PIR_INVALID_ID) {
                        PIR_VEC_FREE(&new_insts); PIR_VEC_FREE(&aliases); free(val_fp_kind);
                        return false;
                    }
                    PirFunction *fn = &mod->funcs.data[fi];
                    PirOperand cv = pir_op_val(cmp, t8);
                    PirOperand cm1 = pir_op_imm_i(0xFFu, false, t8); /* -1 */
                    PirOperand c0  = pir_op_imm_i(0u, false, t8);
                    PirOperand c1  = pir_op_imm_i(1u, false, t8);
                    PirOperand c2  = pir_op_imm_i(2u, false, t8);
                    PirValueId res = copy.results[0];
                    if (copy.op == PIR_OP_FCMP_OEQ) {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u, cv, c0, ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_OLT) {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u, cv, cm1, ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_OLE) {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_LE_S, t8, 0u, cv, c0, ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_OGT) {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u, cv, c1, ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_OGE) {
                        PirValueId t1 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_GE_S, t8, 0u, cv, c0, ln, lc, PIR_INVALID_ID);
                        PirValueId t2 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE, t8, 0u, cv, c2, ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_AND, t8, 0u, pir_op_val(t1, t8), pir_op_val(t2, t8), ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_ONE) {
                        PirValueId t1 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE, t8, 0u, cv, c0, ln, lc, PIR_INVALID_ID);
                        PirValueId t2 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE, t8, 0u, cv, c2, ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_AND, t8, 0u, pir_op_val(t1, t8), pir_op_val(t2, t8), ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_UEQ) {
                        PirValueId t1 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u, cv, c0, ln, lc, PIR_INVALID_ID);
                        PirValueId t2 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u, cv, c2, ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_OR, t8, 0u, pir_op_val(t1, t8), pir_op_val(t2, t8), ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_UNE) {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE, t8, 0u, cv, c0, ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_ULT) {
                        PirValueId t1 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u, cv, cm1, ln, lc, PIR_INVALID_ID);
                        PirValueId t2 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u, cv, c2, ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_OR, t8, 0u, pir_op_val(t1, t8), pir_op_val(t2, t8), ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_ULE) {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE, t8, 0u, cv, c1, ln, lc, res);
                    } else if (copy.op == PIR_OP_FCMP_UGT) {
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_GE_S, t8, 0u, cv, c1, ln, lc, res);
                    } else { /* PIR_OP_FCMP_UGE */
                        pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE, t8, 0u, cv, cm1, ln, lc, res);
                    }
                    continue;
                }

                if (copy.op == PIR_OP_FPTOSI || copy.op == PIR_OP_FPTOUI) {
                    bool is_s   = (copy.op == PIR_OP_FPTOSI);
                    bool is_trp = (copy.flags & PIR_FLAG_TRAP) != 0u;
                    bool is_sat = (copy.flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u;
                    bool s32    = is_f32(copy.operands[0].type) ||
                                  (copy.operands[0].kind == PIR_OPER_VAL &&
                                   copy.operands[0].u.val < orig_vals &&
                                   val_fp_kind[copy.operands[0].u.val] == 1u);
                    PirType fity = s32 ? t32 : t64;
                    PirOperand src = map_fp_operand(copy.operands[0]);
                    PirScalarType dsc = copy.ty.u.scalar;
                    bool d64 = (dsc == PIR_SCALAR_I64);
                    PirType wty = d64 ? t64 : t32;

                    /* Exact IEEE-754 bounds for [min, max_excl). For [trap], float-to-int truncates
                     * toward zero before checking range, so values in (dmin - 1.0, dmin) are valid
                     * whenever dmin - 1.0 is strictly less than dmin in the source float format. */
                    double dmin = 0.0, dmax_excl = 0.0;
                    uint64_t imin_u = 0u, imax_u = 0u;
                    if (is_s) {
                        if (dsc == PIR_SCALAR_I8)       { dmin = -128.0; dmax_excl = 128.0; imin_u = (uint64_t)(int64_t)-128; imax_u = 127u; }
                        else if (dsc == PIR_SCALAR_I16) { dmin = -32768.0; dmax_excl = 32768.0; imin_u = (uint64_t)(int64_t)-32768; imax_u = 32767u; }
                        else if (dsc == PIR_SCALAR_I32) { dmin = -2147483648.0; dmax_excl = 2147483648.0; imin_u = (uint64_t)(int64_t)INT32_MIN; imax_u = (uint64_t)INT32_MAX; }
                        else                            { dmin = -9223372036854775808.0; dmax_excl = 9223372036854775808.0; imin_u = UINT64_C(0x8000000000000000); imax_u = UINT64_C(0x7FFFFFFFFFFFFFFF); }
                    } else {
                        dmin = 0.0; imin_u = 0u;
                        if (dsc == PIR_SCALAR_I8)       { dmax_excl = 256.0; imax_u = 255u; }
                        else if (dsc == PIR_SCALAR_I16) { dmax_excl = 65536.0; imax_u = 65535u; }
                        else if (dsc == PIR_SCALAR_I32) { dmax_excl = 4294967296.0; imax_u = UINT32_MAX; }
                        else                            { dmax_excl = 18446744073709551616.0; imax_u = UINT64_MAX; }
                    }
                    double dmin_m1 = dmin - 1.0;
                    bool trap_use_le = is_trp && (s32 ? ((float)dmin_m1 < (float)dmin)
                                                      : (dmin_m1 < dmin));
                    double dlo_cmp = trap_use_le ? dmin_m1 : dmin;
                    uint64_t bmin = 0u, bmax = 0u;
                    if (s32) {
                        float fmin = (float)dlo_cmp, fmax = (float)dmax_excl;
                        uint32_t umin = 0u, umax = 0u;
                        memcpy(&umin, &fmin, 4u); memcpy(&umax, &fmax, 4u);
                        bmin = (uint64_t)umin; bmax = (uint64_t)umax;
                    } else {
                        memcpy(&bmin, &dlo_cmp, 8u); memcpy(&bmax, &dmax_excl, 8u);
                    }

                    const char *cmp_fn = s32 ? "__pir_fcmp_sf" : "__pir_fcmp_df";
                    const char *fix_fn = d64
                        ? (is_s ? (s32 ? "__fixsfdi" : "__fixdfdi") : (s32 ? "__fixunssfdi" : "__fixunsdfdi"))
                        : (is_s ? (s32 ? "__fixsfsi" : "__fixdfsi") : (s32 ? "__fixunssfsi" : "__fixunsdfsi"));

                    PirValueId is_nan = PIR_INVALID_ID, too_lo = PIR_INVALID_ID, too_hi = PIR_INVALID_ID;
                    if (is_trp || is_sat) {
                        PirValueId cn = emit_call2(mod, fi, b, &new_insts, cmp_fn, fity, t8, src, src, ln, lc, PIR_INVALID_ID, diag);
                        PirValueId cl = emit_call2(mod, fi, b, &new_insts, cmp_fn, fity, t8, src, pir_op_imm_i(bmin, false, fity), ln, lc, PIR_INVALID_ID, diag);
                        PirValueId ch = emit_call2(mod, fi, b, &new_insts, cmp_fn, fity, t8, src, pir_op_imm_i(bmax, false, fity), ln, lc, PIR_INVALID_ID, diag);
                        if (cn == PIR_INVALID_ID || cl == PIR_INVALID_ID || ch == PIR_INVALID_ID) {
                            PIR_VEC_FREE(&new_insts); PIR_VEC_FREE(&aliases); free(val_fp_kind);
                            return false;
                        }
                        PirFunction *fn = &mod->funcs.data[fi];
                        is_nan = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_EQ, t8, 0u,
                                                    pir_op_val(cn, t8), pir_op_imm_i(2u, false, t8), ln, lc, PIR_INVALID_ID);
                        too_lo = pir_lower_emit_bin(mod, fn, b, &new_insts,
                                                    trap_use_le ? PIR_OP_CMP_LE_S : PIR_OP_CMP_EQ, t8, 0u,
                                                    pir_op_val(cl, t8),
                                                    pir_op_imm_i(trap_use_le ? 0u : 0xFFu, false, t8),
                                                    ln, lc, PIR_INVALID_ID);
                        PirValueId ch_ge0 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_GE_S, t8, 0u,
                                                               pir_op_val(ch, t8), pir_op_imm_i(0u, false, t8), ln, lc, PIR_INVALID_ID);
                        PirValueId ch_ord = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_CMP_NE, t8, 0u,
                                                               pir_op_val(ch, t8), pir_op_imm_i(2u, false, t8), ln, lc, PIR_INVALID_ID);
                        too_hi = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_AND, t8, 0u,
                                                    pir_op_val(ch_ge0, t8), pir_op_val(ch_ord, t8), ln, lc, PIR_INVALID_ID);
                        if (is_trp) {
                            PirValueId b1 = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_OR, t8, 0u,
                                                               pir_op_val(is_nan, t8), pir_op_val(too_lo, t8), ln, lc, PIR_INVALID_ID);
                            PirValueId bad = pir_lower_emit_bin(mod, fn, b, &new_insts, PIR_OP_OR, t8, 0u,
                                                                pir_op_val(b1, t8), pir_op_val(too_hi, t8), ln, lc, PIR_INVALID_ID);
                            pir_lower_emit_trap_if(mod, fn, b, &new_insts, bad, ln, lc);
                        }
                    }

                    bool need_trunc = (dsc == PIR_SCALAR_I8 || dsc == PIR_SCALAR_I16);
                    PirValueId raw_dst = (!is_sat && !need_trunc) ? copy.results[0] : PIR_INVALID_ID;
                    PirValueId raw = emit_call1(mod, fi, b, &new_insts, fix_fn, fity, wty, src,
                                                ln, lc, raw_dst, diag);
                    if (raw == PIR_INVALID_ID) {
                        PIR_VEC_FREE(&new_insts); PIR_VEC_FREE(&aliases); free(val_fp_kind);
                        return false;
                    }
                    PirFunction *fn = &mod->funcs.data[fi];
                    PirValueId cur = raw;
                    if (is_sat) {
                        uint64_t mask = d64 ? UINT64_MAX : UINT32_MAX;
                        PirValueId s1 = pir_lower_emit_sel(mod, fn, b, &new_insts, wty, pir_op_val(too_lo, t8),
                                                           pir_op_imm_i(imin_u & mask, false, wty),
                                                           pir_op_val(cur, wty), ln, lc, PIR_INVALID_ID);
                        PirValueId s2 = pir_lower_emit_sel(mod, fn, b, &new_insts, wty, pir_op_val(too_hi, t8),
                                                           pir_op_imm_i(imax_u & mask, false, wty),
                                                           pir_op_val(s1, wty), ln, lc, PIR_INVALID_ID);
                        cur = pir_lower_emit_sel(mod, fn, b, &new_insts, wty, pir_op_val(is_nan, t8),
                                                 pir_op_imm_i(0u, false, wty),
                                                 pir_op_val(s2, wty), ln, lc,
                                                 need_trunc ? PIR_INVALID_ID : copy.results[0]);
                    }
                    if (need_trunc) {
                        pir_lower_emit_un(mod, fn, b, &new_insts, PIR_OP_TRUNC, copy.ty,
                                          pir_op_val(cur, wty), ln, lc, copy.results[0]);
                    }
                    continue;
                }

                /* Generic mapping for call/const/load/store/select/ret/etc. */
                PirInst *slot = &mod->funcs.data[fi].insts.data[iid];
                slot->ty = map_fp_type(slot->ty);
                for (uint32_t k = 0u; k < slot->operand_count; ++k) {
                    slot->operands[k] = map_fp_operand(slot->operands[k]);
                }
                PIR_VEC_PUSH(&new_insts, iid);
            }
            PIR_VEC_FREE(&mod->funcs.data[fi].blocks.data[b].insts);
            mod->funcs.data[fi].blocks.data[b].insts = new_insts;
        }

        pir_lower_apply_alias_pairs(&mod->funcs.data[fi], aliases.data, aliases.len);
        PIR_VEC_FREE(&aliases);
        free(val_fp_kind);
    }
    return true;
}

/* =========================================================================
 * Half-Precision Float (f16) Legalization Pass (f16 -> i16 storage + f32 ops)
 * =========================================================================
 * Runs right after aggregate lowering (before i128 / soft_float / i64 / i32),
 * so f16 works identically on all 20 backends (including soft-float & 16-bit)
 * and the interpreter without any external runtime helpers.
 */

static bool is_f16(PirType t) {
    return t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_F16;
}

/* Exact IEEE-754 f64 -> f16 RNE conversion via round-to-odd f32 intermediate
 * (sticky bit in bit 0 of f32 mantissa prevents double rounding on all inputs). */
uint16_t pir_f64_to_f16_bits(uint64_t f64_bits) {
    uint32_t sign32 = (uint32_t)((f64_bits >> 32u) & UINT64_C(0x80000000));
    uint32_t exp64  = (uint32_t)((f64_bits >> 52u) & UINT64_C(0x7FF));
    uint64_t mant64 = f64_bits & UINT64_C(0x000FFFFFFFFFFFFF);
    uint32_t f32_bits;
    if (exp64 == 2047u) {
        if (mant64 == 0u) {
            f32_bits = sign32 | 0x7F800000u;
        } else {
            f32_bits = sign32 | 0x7FC00000u | (uint32_t)(mant64 >> 29u);
        }
    } else if (exp64 >= 1039u) {
        f32_bits = sign32 | 0x7F800000u;
    } else if (exp64 < 998u) {
        f32_bits = sign32;
    } else {
        uint32_t exp32  = exp64 - 896u;
        uint32_t sticky = ((mant64 & UINT64_C(0x1FFFFFFF)) != 0u) ? 1u : 0u;
        uint32_t mant32 = (uint32_t)(mant64 >> 29u) | sticky;
        f32_bits = sign32 | (exp32 << 23u) | mant32;
    }
    return pir_f32_to_f16_bits(f32_bits);
}

static PirType map_f16_type(PirType t) {
    return is_f16(t) ? pir_type_scalar(PIR_SCALAR_I16) : t;
}

static PirType map_f16_abi_type(bool is_c, bool cabi_f16_fp, PirType t) {
    if (!is_f16(t)) return t;
    return pir_type_scalar((is_c && cabi_f16_fp) ? PIR_SCALAR_F32 : PIR_SCALAR_I16);
}

static bool op_was_f16(PirOperand op, uint32_t orig_vals, const uint8_t *was_f16) {
    return is_f16(op.type) ||
           (op.kind == PIR_OPER_VAL && op.u.val < orig_vals && was_f16[op.u.val] != 0u);
}

/* Pack a legalized i16 bit-pattern into the low 16 bits of an f32 carrier so
 * x86-64 / ARM64 C ABI calls pass/return _Float16 in XMM / VFP registers. */
static PirOperand emit_i16_to_f32_carrier(PirModule *mod, PirFunction *fn,
                                          PirBlockId b, PirInstIdVec *out,
                                          PirOperand i16_op, uint32_t ln, uint32_t lc) {
    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    PirOperand res;
    if (i16_op.kind == PIR_OPER_UNDEF) {
        res = i16_op;
        res.type = tf32;
    } else if (i16_op.kind == PIR_OPER_IMM_INT) {
        uint32_t u32 = (uint32_t)(i16_op.u.imm_int.lo & 0xFFFFu);
        PirValueId fv = pir_lower_emit_un(mod, fn, b, out, PIR_OP_BITCAST, tf32,
                                          pir_op_imm_i(u32, false, ti32), ln, lc, PIR_INVALID_ID);
        res = pir_op_val(fv, tf32);
    } else {
        PirOperand clean = i16_op;
        pir_op_strip_call_meta(&clean);
        PirValueId zv = pir_lower_emit_un(mod, fn, b, out, PIR_OP_ZEXT, ti32,
                                          clean, ln, lc, PIR_INVALID_ID);
        PirValueId fv = pir_lower_emit_un(mod, fn, b, out, PIR_OP_BITCAST, tf32,
                                          pir_op_val(zv, ti32), ln, lc, PIR_INVALID_ID);
        res = pir_op_val(fv, tf32);
    }
    res.call_byval_size  = i16_op.call_byval_size;
    res.call_byval_align = i16_op.call_byval_align;
    res.call_stack_align = i16_op.call_stack_align;
    res.call_force_stack = i16_op.call_force_stack;
    res.call_group_words = i16_op.call_group_words;
    return res;
}

static void emit_f32_carrier_to_i16(PirModule *mod, PirFunction *fn,
                                    PirBlockId b, PirInstIdVec *out,
                                    PirValueId f32_v, PirValueId dst_i16_v,
                                    uint32_t ln, uint32_t lc) {
    PirType ti32 = pir_type_scalar(PIR_SCALAR_I32);
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    PirType t16  = pir_type_scalar(PIR_SCALAR_I16);
    PirValueId iv = pir_lower_emit_un(mod, fn, b, out, PIR_OP_BITCAST, ti32,
                                      pir_op_val(f32_v, tf32), ln, lc, PIR_INVALID_ID);
    pir_lower_emit_un(mod, fn, b, out, PIR_OP_TRUNC, t16,
                      pir_op_val(iv, ti32), ln, lc, dst_i16_v);
}

static PirOperand map_f16_op(PirOperand op) {
    if (is_f16(op.type)) {
        if (op.kind == PIR_OPER_IMM_FLOAT) {
            return map_float_imm_to_int(op, pir_type_scalar(PIR_SCALAR_I16),
                                        op.u.imm_float.bits & 0xFFFFu);
        }
        op.type = pir_type_scalar(PIR_SCALAR_I16);
    }
    return op;
}

static void map_f16_bt(PirBranchTarget *bt) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        bt->args[k] = map_f16_op(bt->args[k]);
    }
}

static void emit_br_inst(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                         PirValueId cond, PirBlockId tb, PirBlockId fb,
                         PirOperand *targs, uint32_t ntargs) {
    PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), 0u, 0u);
    br.operand_count = 1u;
    br.operands = pir_alloc_ops(mod, 1u);
    br.operands[0] = pir_op_val(cond, pir_type_scalar(PIR_SCALAR_I8));
    br.targets[0].target = tb;
    br.targets[0].arg_count = ntargs;
    if (ntargs > 0u) {
        br.targets[0].args = pir_alloc_ops(mod, ntargs);
        memcpy(br.targets[0].args, targs, ntargs * sizeof(PirOperand));
    }
    br.targets[1].target = fb;
    pir_fn_append_inst(fn, out, br);
}

static void emit_ret_inst(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                          PirType ty, PirOperand v) {
    PirInst rt = pir_make_inst(PIR_OP_RET, ty, 0u, 0u);
    rt.operand_count = 1u;
    rt.operands = pir_alloc_ops(mod, 1u);
    rt.operands[0] = v;
    pir_fn_append_inst(fn, out, rt);
}

static PirFuncId create_f16_helper_fn(PirModule *mod, const char *name, const char *pname,
                                      PirType param_ty, PirType ret_ty, bool *already_exists) {
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (mod->funcs.data[i].name && strcmp(mod->funcs.data[i].name, name) == 0) {
            *already_exists = true;
            return i;
        }
    }
    *already_exists = false;
    PirFunction f;
    memset(&f, 0, sizeof(f));
    f.name = pir_arena_strdup(&mod->arena, name);
    f.linkage = PIR_LINK_INTERNAL;
    f.cc = PIR_CC_INTERNAL;
    f.attrs = PIR_FATTR_NOUNWIND;
    f.param_count = 1u;
    f.params = PIR_ARENA_NEW_ARRAY(&mod->arena, PirParamDecl, 1u);
    memset(f.params, 0, sizeof(PirParamDecl));
    f.params[0].name = pname;
    f.params[0].type = param_ty;
    f.ret_type = ret_ty;
    f.is_defined = true;
    f.dbg_id = PIR_INVALID_ID;
    PirFuncId fid = mod->funcs.len;
    PIR_VEC_PUSH(&mod->funcs, f);
    return fid;
}

static void emit_f16_rne_ret(PirModule *mod, PirFunction *fn, PirBlockId blk,
                             PirValueId sign, PirValueId base, PirValueId rem, PirOperand half) {
    PirType t8  = pir_type_scalar(PIR_SCALAR_I8);
    PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
    PirType t32 = pir_type_scalar(PIR_SCALAR_I32);
    PirInstIdVec *o = &fn->blocks.data[blk].insts;
    PirValueId gt  = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_CMP_GT_U, t32, 0u, pir_op_val(rem, t32), half, 0u, 0u, PIR_INVALID_ID);
    PirValueId eq  = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(rem, t32), half, 0u, 0u, PIR_INVALID_ID);
    PirValueId lsb = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_AND, t32, 0u, pir_op_val(base, t32), pir_op_imm_i(1u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId odd = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_CMP_NE, t32, 0u, pir_op_val(lsb, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId tie = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_AND, t8, 0u, pir_op_val(eq, t8), pir_op_val(odd, t8), 0u, 0u, PIR_INVALID_ID);
    PirValueId rnd = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_OR, t8, 0u, pir_op_val(gt, t8), pir_op_val(tie, t8), 0u, 0u, PIR_INVALID_ID);
    PirValueId r32 = pir_lower_emit_un(mod, fn, blk, o, PIR_OP_ZEXT, t32, pir_op_val(rnd, t8), 0u, 0u, PIR_INVALID_ID);
    PirValueId res = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_ADD, t32, PIR_FLAG_WRAP, pir_op_val(base, t32), pir_op_val(r32, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId mr  = pir_lower_emit_bin(mod, fn, blk, o, PIR_OP_OR, t32, 0u, pir_op_val(sign, t32), pir_op_val(res, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId r16 = pir_lower_emit_un(mod, fn, blk, o, PIR_OP_TRUNC, t16, pir_op_val(mr, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, t16, pir_op_val(r16, t16));
}

static PirFuncId build_f16_to_f32_helper(PirModule *mod) {
    PirType t16  = pir_type_scalar(PIR_SCALAR_I16);
    PirType t32  = pir_type_scalar(PIR_SCALAR_I32);
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    bool exists = false;
    PirFuncId fid = create_f16_helper_fn(mod, "__pir_f16_to_f32", "h", t16, tf32, &exists);
    if (exists) return fid;
    PirFunction *fn = &mod->funcs.data[fid];

    PirBlockId b_ent  = pir_fn_new_block(mod, fn, "entry", 0u);
    PirBlockId b_ez   = pir_fn_new_block(mod, fn, "exp_zero", 0u);
    PirBlockId b_sub  = pir_fn_new_block(mod, fn, "sub_loop", 0u);
    PirBlockId b_subd = pir_fn_new_block(mod, fn, "sub_done", 0u);
    PirBlockId b_nz   = pir_fn_new_block(mod, fn, "exp_nz", 0u);
    PirBlockId b_inf  = pir_fn_new_block(mod, fn, "exp_inf", 0u);
    PirBlockId b_norm = pir_fn_new_block(mod, fn, "exp_norm", 0u);
    PirBlockId b_retz = pir_fn_new_block(mod, fn, "ret_zero", 0u);

    PirValueId ph = pir_fn_new_val(mod, fn, "h", t16, b_ent, PIR_INVALID_ID, 0u);
    fn->params[0].val_id = ph;
    fn->params[0].name   = fn->values.data[ph].name;
    PirValueId sm = pir_fn_new_val(mod, fn, "sm", t32, b_sub, PIR_INVALID_ID, 0u);
    PirValueId se = pir_fn_new_val(mod, fn, "se", t32, b_sub, PIR_INVALID_ID, 1u);
    PIR_VEC_PUSH(&fn->blocks.data[b_sub].params, sm);
    PIR_VEC_PUSH(&fn->blocks.data[b_sub].params, se);

    /* entry */
    PirInstIdVec *o = &fn->blocks.data[b_ent].insts;
    PirValueId u    = pir_lower_emit_un(mod, fn, b_ent, o, PIR_OP_ZEXT, t32, pir_op_val(ph, t16), 0u, 0u, PIR_INVALID_ID);
    PirValueId sbit = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(u, t32), pir_op_imm_i(0x8000u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sign = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_SHL, t32, 0u, pir_op_val(sbit, t32), pir_op_imm_i(16u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId e0   = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_SHR, t32, 0u, pir_op_val(u, t32), pir_op_imm_i(10u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId exp  = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(e0, t32), pir_op_imm_i(0x1Fu, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId mant = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(u, t32), pir_op_imm_i(0x3FFu, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId c_ez = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(exp, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    emit_br_inst(mod, fn, o, c_ez, b_ez, b_nz, NULL, 0u);

    /* exp_zero */
    o = &fn->blocks.data[b_ez].insts;
    PirValueId c_mz = pir_lower_emit_bin(mod, fn, b_ez, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirOperand s_init[2] = { pir_op_val(mant, t32), pir_op_imm_i(113u, false, t32) };
    {
        PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), 0u, 0u);
        br.operand_count = 1u; br.operands = pir_alloc_ops(mod, 1u);
        br.operands[0] = pir_op_val(c_mz, pir_type_scalar(PIR_SCALAR_I8));
        br.targets[0].target = b_retz;
        br.targets[1].target = b_sub; br.targets[1].arg_count = 2u;
        br.targets[1].args = pir_alloc_ops(mod, 2u);
        br.targets[1].args[0] = s_init[0]; br.targets[1].args[1] = s_init[1];
        pir_fn_append_inst(fn, o, br);
    }

    /* ret_zero */
    o = &fn->blocks.data[b_retz].insts;
    PirValueId fz = pir_lower_emit_un(mod, fn, b_retz, o, PIR_OP_BITCAST, tf32, pir_op_val(sign, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, tf32, pir_op_val(fz, tf32));

    /* sub_loop */
    o = &fn->blocks.data[b_sub].insts;
    PirValueId mb   = pir_lower_emit_bin(mod, fn, b_sub, o, PIR_OP_AND, t32, 0u, pir_op_val(sm, t32), pir_op_imm_i(0x400u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId more = pir_lower_emit_bin(mod, fn, b_sub, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(mb, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sm1  = pir_lower_emit_bin(mod, fn, b_sub, o, PIR_OP_SHL, t32, 0u, pir_op_val(sm, t32), pir_op_imm_i(1u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId se1  = pir_lower_emit_bin(mod, fn, b_sub, o, PIR_OP_SUB, t32, PIR_FLAG_WRAP, pir_op_val(se, t32), pir_op_imm_i(1u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirOperand s_next[2] = { pir_op_val(sm1, t32), pir_op_val(se1, t32) };
    emit_br_inst(mod, fn, o, more, b_sub, b_subd, s_next, 2u);

    /* sub_done */
    o = &fn->blocks.data[b_subd].insts;
    PirValueId sm_c = pir_lower_emit_bin(mod, fn, b_subd, o, PIR_OP_AND, t32, 0u, pir_op_val(sm, t32), pir_op_imm_i(0x3FFu, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId se_s = pir_lower_emit_bin(mod, fn, b_subd, o, PIR_OP_SHL, t32, 0u, pir_op_val(se, t32), pir_op_imm_i(23u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sm_s = pir_lower_emit_bin(mod, fn, b_subd, o, PIR_OP_SHL, t32, 0u, pir_op_val(sm_c, t32), pir_op_imm_i(13u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId s_r0 = pir_lower_emit_bin(mod, fn, b_subd, o, PIR_OP_OR, t32, 0u, pir_op_val(sign, t32), pir_op_val(se_s, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId s_r1 = pir_lower_emit_bin(mod, fn, b_subd, o, PIR_OP_OR, t32, 0u, pir_op_val(s_r0, t32), pir_op_val(sm_s, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId fsub = pir_lower_emit_un(mod, fn, b_subd, o, PIR_OP_BITCAST, tf32, pir_op_val(s_r1, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, tf32, pir_op_val(fsub, tf32));

    /* exp_nz */
    o = &fn->blocks.data[b_nz].insts;
    PirValueId c_inf = pir_lower_emit_bin(mod, fn, b_nz, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(exp, t32), pir_op_imm_i(31u, false, t32), 0u, 0u, PIR_INVALID_ID);
    emit_br_inst(mod, fn, o, c_inf, b_inf, b_norm, NULL, 0u);

    /* exp_inf (Inf or qNaN) */
    o = &fn->blocks.data[b_inf].insts;
    PirValueId c_imz = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId ms    = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_SHL, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(13u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId qnan  = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_OR, t32, 0u, pir_op_imm_i(0x7FC00000u, false, t32), pir_op_val(ms, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId body  = pir_lower_emit_sel(mod, fn, b_inf, o, t32, pir_op_val(c_imz, pir_type_scalar(PIR_SCALAR_I8)),
                                          pir_op_imm_i(0x7F800000u, false, t32), pir_op_val(qnan, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId resi  = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_OR, t32, 0u, pir_op_val(sign, t32), pir_op_val(body, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId finf  = pir_lower_emit_un(mod, fn, b_inf, o, PIR_OP_BITCAST, tf32, pir_op_val(resi, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, tf32, pir_op_val(finf, tf32));

    /* exp_norm */
    o = &fn->blocks.data[b_norm].insts;
    PirValueId ne  = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_ADD, t32, PIR_FLAG_WRAP, pir_op_val(exp, t32), pir_op_imm_i(112u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId nes = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_SHL, t32, 0u, pir_op_val(ne, t32), pir_op_imm_i(23u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId nms = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_SHL, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(13u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId nr0 = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_OR, t32, 0u, pir_op_val(sign, t32), pir_op_val(nes, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId nr1 = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_OR, t32, 0u, pir_op_val(nr0, t32), pir_op_val(nms, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId fnm = pir_lower_emit_un(mod, fn, b_norm, o, PIR_OP_BITCAST, tf32, pir_op_val(nr1, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, tf32, pir_op_val(fnm, tf32));

    return fid;
}

static PirFuncId build_f32_to_f16_helper(PirModule *mod) {
    PirType t8   = pir_type_scalar(PIR_SCALAR_I8);
    PirType t16  = pir_type_scalar(PIR_SCALAR_I16);
    PirType t32  = pir_type_scalar(PIR_SCALAR_I32);
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    bool exists = false;
    PirFuncId fid = create_f16_helper_fn(mod, "__pir_f32_to_f16", "x", tf32, t16, &exists);
    if (exists) return fid;
    PirFunction *fn = &mod->funcs.data[fid];

    PirBlockId b_ent  = pir_fn_new_block(mod, fn, "entry", 0u);
    PirBlockId b_inf  = pir_fn_new_block(mod, fn, "spec", 0u);
    PirBlockId b_fin  = pir_fn_new_block(mod, fn, "finite", 0u);
    PirBlockId b_ovf  = pir_fn_new_block(mod, fn, "ovf", 0u);
    PirBlockId b_chk  = pir_fn_new_block(mod, fn, "chk_sub", 0u);
    PirBlockId b_sub  = pir_fn_new_block(mod, fn, "sub", 0u);
    PirBlockId b_subz = pir_fn_new_block(mod, fn, "sub_zero", 0u);
    PirBlockId b_subm = pir_fn_new_block(mod, fn, "sub_math", 0u);
    PirBlockId b_norm = pir_fn_new_block(mod, fn, "norm", 0u);

    PirValueId px = pir_fn_new_val(mod, fn, "x", tf32, b_ent, PIR_INVALID_ID, 0u);
    fn->params[0].val_id = px;
    fn->params[0].name   = fn->values.data[px].name;

    /* entry */
    PirInstIdVec *o = &fn->blocks.data[b_ent].insts;
    PirValueId u    = pir_lower_emit_un(mod, fn, b_ent, o, PIR_OP_BITCAST, t32, pir_op_val(px, tf32), 0u, 0u, PIR_INVALID_ID);
    PirValueId s0   = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_SHR, t32, 0u, pir_op_val(u, t32), pir_op_imm_i(16u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sign = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(s0, t32), pir_op_imm_i(0x8000u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId e0   = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_SHR, t32, 0u, pir_op_val(u, t32), pir_op_imm_i(23u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId exp  = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(e0, t32), pir_op_imm_i(0xFFu, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId mant = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(u, t32), pir_op_imm_i(0x7FFFFFu, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId c_sp = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(exp, t32), pir_op_imm_i(255u, false, t32), 0u, 0u, PIR_INVALID_ID);
    emit_br_inst(mod, fn, o, c_sp, b_inf, b_fin, NULL, 0u);

    /* spec (Inf / NaN) */
    o = &fn->blocks.data[b_inf].insts;
    PirValueId c_imz = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId ms    = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_SHR, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(13u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId qn    = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_OR, t32, 0u, pir_op_val(ms, t32), pir_op_imm_i(0x7E00u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sb    = pir_lower_emit_sel(mod, fn, b_inf, o, t32, pir_op_val(c_imz, t8),
                                          pir_op_imm_i(0x7C00u, false, t32), pir_op_val(qn, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sr    = pir_lower_emit_bin(mod, fn, b_inf, o, PIR_OP_OR, t32, 0u, pir_op_val(sign, t32), pir_op_val(sb, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sr16  = pir_lower_emit_un(mod, fn, b_inf, o, PIR_OP_TRUNC, t16, pir_op_val(sr, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, t16, pir_op_val(sr16, t16));

    /* finite */
    o = &fn->blocks.data[b_fin].insts;
    PirValueId eb    = pir_lower_emit_bin(mod, fn, b_fin, o, PIR_OP_SUB, t32, PIR_FLAG_WRAP, pir_op_val(exp, t32), pir_op_imm_i(112u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId c_ovf = pir_lower_emit_bin(mod, fn, b_fin, o, PIR_OP_CMP_GE_S, t32, 0u, pir_op_val(eb, t32), pir_op_imm_i(31u, false, t32), 0u, 0u, PIR_INVALID_ID);
    emit_br_inst(mod, fn, o, c_ovf, b_ovf, b_chk, NULL, 0u);

    /* ovf */
    o = &fn->blocks.data[b_ovf].insts;
    PirValueId ov  = pir_lower_emit_bin(mod, fn, b_ovf, o, PIR_OP_OR, t32, 0u, pir_op_val(sign, t32), pir_op_imm_i(0x7C00u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId o16 = pir_lower_emit_un(mod, fn, b_ovf, o, PIR_OP_TRUNC, t16, pir_op_val(ov, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, t16, pir_op_val(o16, t16));

    /* chk_sub */
    o = &fn->blocks.data[b_chk].insts;
    PirValueId c_sub = pir_lower_emit_bin(mod, fn, b_chk, o, PIR_OP_CMP_LE_S, t32, 0u, pir_op_val(eb, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    emit_br_inst(mod, fn, o, c_sub, b_sub, b_norm, NULL, 0u);

    /* sub */
    o = &fn->blocks.data[b_sub].insts;
    PirValueId c_uf = pir_lower_emit_bin(mod, fn, b_sub, o, PIR_OP_CMP_LT_S, t32, 0u, pir_op_val(eb, t32), pir_op_imm_i(10u, true, t32), 0u, 0u, PIR_INVALID_ID);
    emit_br_inst(mod, fn, o, c_uf, b_subz, b_subm, NULL, 0u);

    /* sub_zero */
    o = &fn->blocks.data[b_subz].insts;
    PirValueId sz16 = pir_lower_emit_un(mod, fn, b_subz, o, PIR_OP_TRUNC, t16, pir_op_val(sign, t32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, t16, pir_op_val(sz16, t16));

    /* sub_math */
    o = &fn->blocks.data[b_subm].insts;
    PirValueId m1   = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_OR, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(0x800000u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sh   = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_SUB, t32, PIR_FLAG_WRAP, pir_op_imm_i(14u, false, t32), pir_op_val(eb, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sh_1 = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_SUB, t32, PIR_FLAG_WRAP, pir_op_val(sh, t32), pir_op_imm_i(1u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId res0 = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_SHR, t32, 0u, pir_op_val(m1, t32), pir_op_val(sh, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId half = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_SHL, t32, 0u, pir_op_imm_i(1u, false, t32), pir_op_val(sh_1, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId bit  = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_SHL, t32, 0u, pir_op_imm_i(1u, false, t32), pir_op_val(sh, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId msk  = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_SUB, t32, PIR_FLAG_WRAP, pir_op_val(bit, t32), pir_op_imm_i(1u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId rem  = pir_lower_emit_bin(mod, fn, b_subm, o, PIR_OP_AND, t32, 0u, pir_op_val(m1, t32), pir_op_val(msk, t32), 0u, 0u, PIR_INVALID_ID);
    emit_f16_rne_ret(mod, fn, b_subm, sign, res0, rem, pir_op_val(half, t32));

    /* norm */
    o = &fn->blocks.data[b_norm].insts;
    PirValueId es   = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_SHL, t32, 0u, pir_op_val(eb, t32), pir_op_imm_i(10u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId mn   = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_SHR, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(13u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId n0   = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_OR, t32, 0u, pir_op_val(es, t32), pir_op_val(mn, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId nrem = pir_lower_emit_bin(mod, fn, b_norm, o, PIR_OP_AND, t32, 0u, pir_op_val(mant, t32), pir_op_imm_i(0x1FFFu, false, t32), 0u, 0u, PIR_INVALID_ID);
    emit_f16_rne_ret(mod, fn, b_norm, sign, n0, nrem, pir_op_imm_i(0x1000u, false, t32));

    return fid;
}

static PirValueId emit_f16_call(PirModule *mod, PirFunction *fn, PirBlockId b,
                                PirInstIdVec *out, PirFuncId hid, PirType ret_ty,
                                PirOperand arg, uint32_t ln, uint32_t lc, PirValueId dst) {
    PirInst cl = pir_make_inst(PIR_OP_CALL, ret_ty, ln, lc);
    cl.flags = PIR_FLAG_NOUNWIND;
    cl.operand_count = 2u;
    cl.operands = pir_alloc_ops(mod, 2u);
    cl.operands[0] = pir_op_sym_func(mod->funcs.data[hid].name, hid);
    cl.operands[1] = arg;
    cl.results[0] = (dst != PIR_INVALID_ID)
                    ? dst : pir_fn_new_val(mod, fn, "h16", ret_ty, b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, cl);
    return cl.results[0];
}

/* Exact IEEE-754 f64 -> f16 RNE helper using round-to-odd packing into f32 + __pir_f32_to_f16. */
static PirFuncId build_f64_to_f16_helper(PirModule *mod, PirFuncId h_f32_to_f16) {
    PirType t8   = pir_type_scalar(PIR_SCALAR_I8);
    PirType t16  = pir_type_scalar(PIR_SCALAR_I16);
    PirType t32  = pir_type_scalar(PIR_SCALAR_I32);
    PirType t64  = pir_type_scalar(PIR_SCALAR_I64);
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    PirType tf64 = pir_type_scalar(PIR_SCALAR_F64);
    bool exists = false;
    PirFuncId fid = create_f16_helper_fn(mod, "__pir_f64_to_f16", "x", tf64, t16, &exists);
    if (exists) return fid;
    PirFunction *fn = &mod->funcs.data[fid];

    PirBlockId b_ent   = pir_fn_new_block(mod, fn, "entry", 0u);
    PirBlockId b_spec  = pir_fn_new_block(mod, fn, "spec", 0u);
    PirBlockId b_fin   = pir_fn_new_block(mod, fn, "finite", 0u);
    PirBlockId b_range = pir_fn_new_block(mod, fn, "range", 0u);
    PirBlockId b_call  = pir_fn_new_block(mod, fn, "call_h", 0u);

    PirValueId px = pir_fn_new_val(mod, fn, "x", tf64, b_ent, PIR_INVALID_ID, 0u);
    fn->params[0].val_id = px;
    fn->params[0].name   = fn->values.data[px].name;

    PirValueId p_fbits = pir_fn_new_val(mod, fn, "fbits", t32, b_call, PIR_INVALID_ID, 0u);
    PIR_VEC_PUSH(&fn->blocks.data[b_call].params, p_fbits);

    /* entry */
    PirInstIdVec *o = &fn->blocks.data[b_ent].insts;
    PirValueId u      = pir_lower_emit_un(mod, fn, b_ent, o, PIR_OP_BITCAST, t64, pir_op_val(px, tf64), 0u, 0u, PIR_INVALID_ID);
    PirValueId s64    = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_SHR, t64, 0u, pir_op_val(u, t64), pir_op_imm_i(32u, false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId s32    = pir_lower_emit_un(mod, fn, b_ent, o, PIR_OP_TRUNC, t32, pir_op_val(s64, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId sign32 = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(s32, t32), pir_op_imm_i(0x80000000u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId e64    = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_SHR, t64, 0u, pir_op_val(u, t64), pir_op_imm_i(52u, false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId e32r   = pir_lower_emit_un(mod, fn, b_ent, o, PIR_OP_TRUNC, t32, pir_op_val(e64, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId exp64  = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t32, 0u, pir_op_val(e32r, t32), pir_op_imm_i(0x7FFu, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId mant64 = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_AND, t64, 0u, pir_op_val(u, t64), pir_op_imm_i(UINT64_C(0x000FFFFFFFFFFFFF), false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId c_sp   = pir_lower_emit_bin(mod, fn, b_ent, o, PIR_OP_CMP_EQ, t32, 0u, pir_op_val(exp64, t32), pir_op_imm_i(2047u, false, t32), 0u, 0u, PIR_INVALID_ID);
    emit_br_inst(mod, fn, o, c_sp, b_spec, b_fin, NULL, 0u);

    /* spec (Inf / NaN) */
    o = &fn->blocks.data[b_spec].insts;
    PirValueId c_imz = pir_lower_emit_bin(mod, fn, b_spec, o, PIR_OP_CMP_EQ, t64, 0u, pir_op_val(mant64, t64), pir_op_imm_i(0u, false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId ms64  = pir_lower_emit_bin(mod, fn, b_spec, o, PIR_OP_SHR, t64, 0u, pir_op_val(mant64, t64), pir_op_imm_i(29u, false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId ms32  = pir_lower_emit_un(mod, fn, b_spec, o, PIR_OP_TRUNC, t32, pir_op_val(ms64, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId qn    = pir_lower_emit_bin(mod, fn, b_spec, o, PIR_OP_OR, t32, 0u, pir_op_val(ms32, t32), pir_op_imm_i(0x7FC00000u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId sb    = pir_lower_emit_sel(mod, fn, b_spec, o, t32, pir_op_val(c_imz, t8),
                                          pir_op_imm_i(0x7F800000u, false, t32), pir_op_val(qn, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId fsp   = pir_lower_emit_bin(mod, fn, b_spec, o, PIR_OP_OR, t32, 0u, pir_op_val(sign32, t32), pir_op_val(sb, t32), 0u, 0u, PIR_INVALID_ID);
    {
        PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), 0u, 0u);
        jmp.targets[0].target = b_call;
        jmp.targets[0].arg_count = 1u;
        jmp.targets[0].args = pir_alloc_ops(mod, 1u);
        jmp.targets[0].args[0] = pir_op_val(fsp, t32);
        pir_fn_append_inst(fn, o, jmp);
    }

    /* finite: overflow (>= 1039) or underflow (< 998) vs in-range [998..1038] */
    o = &fn->blocks.data[b_fin].insts;
    PirValueId c_ovf = pir_lower_emit_bin(mod, fn, b_fin, o, PIR_OP_CMP_GE_U, t32, 0u, pir_op_val(exp64, t32), pir_op_imm_i(1039u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId c_uf  = pir_lower_emit_bin(mod, fn, b_fin, o, PIR_OP_CMP_LT_U, t32, 0u, pir_op_val(exp64, t32), pir_op_imm_i(998u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId c_oob = pir_lower_emit_bin(mod, fn, b_fin, o, PIR_OP_OR, t8, 0u, pir_op_val(c_ovf, t8), pir_op_val(c_uf, t8), 0u, 0u, PIR_INVALID_ID);
    PirValueId oob_b = pir_lower_emit_sel(mod, fn, b_fin, o, t32, pir_op_val(c_ovf, t8),
                                          pir_op_imm_i(0x7F800000u, false, t32), pir_op_imm_i(0u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId foob  = pir_lower_emit_bin(mod, fn, b_fin, o, PIR_OP_OR, t32, 0u, pir_op_val(sign32, t32), pir_op_val(oob_b, t32), 0u, 0u, PIR_INVALID_ID);
    PirOperand oob_arg = pir_op_val(foob, t32);
    emit_br_inst(mod, fn, o, c_oob, b_call, b_range, &oob_arg, 1u);

    /* range [998..1038]: pack into normal f32 with round-to-odd sticky bit in mant32[0] */
    o = &fn->blocks.data[b_range].insts;
    PirValueId exp32 = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_SUB, t32, PIR_FLAG_WRAP, pir_op_val(exp64, t32), pir_op_imm_i(896u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId es32  = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_SHL, t32, 0u, pir_op_val(exp32, t32), pir_op_imm_i(23u, false, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId mh64  = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_SHR, t64, 0u, pir_op_val(mant64, t64), pir_op_imm_i(29u, false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId mh32  = pir_lower_emit_un(mod, fn, b_range, o, PIR_OP_TRUNC, t32, pir_op_val(mh64, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId ml64  = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_AND, t64, 0u, pir_op_val(mant64, t64), pir_op_imm_i(UINT64_C(0x1FFFFFFF), false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId c_st  = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_CMP_NE, t64, 0u, pir_op_val(ml64, t64), pir_op_imm_i(0u, false, t64), 0u, 0u, PIR_INVALID_ID);
    PirValueId st32  = pir_lower_emit_un(mod, fn, b_range, o, PIR_OP_ZEXT, t32, pir_op_val(c_st, t8), 0u, 0u, PIR_INVALID_ID);
    PirValueId m32   = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_OR, t32, 0u, pir_op_val(mh32, t32), pir_op_val(st32, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId f0    = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_OR, t32, 0u, pir_op_val(sign32, t32), pir_op_val(es32, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId fnorm = pir_lower_emit_bin(mod, fn, b_range, o, PIR_OP_OR, t32, 0u, pir_op_val(f0, t32), pir_op_val(m32, t32), 0u, 0u, PIR_INVALID_ID);
    {
        PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), 0u, 0u);
        jmp.targets[0].target = b_call;
        jmp.targets[0].arg_count = 1u;
        jmp.targets[0].args = pir_alloc_ops(mod, 1u);
        jmp.targets[0].args[0] = pir_op_val(fnorm, t32);
        pir_fn_append_inst(fn, o, jmp);
    }

    /* call_h */
    o = &fn->blocks.data[b_call].insts;
    PirValueId fv  = pir_lower_emit_un(mod, fn, b_call, o, PIR_OP_BITCAST, tf32, pir_op_val(p_fbits, t32), 0u, 0u, PIR_INVALID_ID);
    PirValueId res = emit_f16_call(mod, fn, b_call, o, h_f32_to_f16, t16, pir_op_val(fv, tf32), 0u, 0u, PIR_INVALID_ID);
    emit_ret_inst(mod, fn, o, t16, pir_op_val(res, t16));
    return fid;
}

static bool bt_has_f16(const PirBranchTarget *bt) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (is_f16(bt->args[k].type)) return true;
    }
    return false;
}

bool pir_legalize_f16(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    bool cabi_f16_fp = pir_target_cabi_f16_in_fp_reg(target);
    bool has_f16 = false;
    bool needs_helpers = false;
    bool needs_f64_to_f16 = false;
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (is_f16(g->type)) has_f16 = true;
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            if (g->items[k].item_scalar == PIR_SCALAR_F16) has_f16 = true;
        }
    }
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        const PirSigDef *s = &mod->sigs.data[i];
        if (is_f16(s->ret_type)) has_f16 = true;
        for (uint32_t r = 0u; r < s->ret_count; ++r) {
            if (s->ret_types && is_f16(s->ret_types[r])) has_f16 = true;
        }
        for (uint32_t r = 0u; r < s->cabi_ret.reg_count; ++r) {
            if (is_f16(s->cabi_ret.regs[r])) has_f16 = true;
        }
        for (uint32_t p = 0u; p < s->param_count; ++p) {
            if (is_f16(s->params[p].type)) has_f16 = true;
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *fn = &mod->funcs.data[fi];
        if (is_f16(fn->ret_type)) has_f16 = true;
        for (uint32_t r = 0u; r < fn->ret_count; ++r) {
            if (fn->ret_types && is_f16(fn->ret_types[r])) has_f16 = true;
        }
        for (uint32_t r = 0u; r < fn->cabi_ret.reg_count; ++r) {
            if (is_f16(fn->cabi_ret.regs[r])) has_f16 = true;
        }
        for (uint32_t p = 0u; p < fn->param_count; ++p) {
            if (is_f16(fn->params[p].type)) has_f16 = true;
        }
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            if (is_f16(fn->values.data[v].type)) has_f16 = true;
        }
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            const PirInst *ins = &fn->insts.data[ii];
            bool inst_has_f16 = is_f16(ins->ty);
            for (uint32_t k = 0u; k < ins->operand_count && !inst_has_f16; ++k) {
                if (is_f16(ins->operands[k].type)) inst_has_f16 = true;
            }
            if (!inst_has_f16 && (ins->op == PIR_OP_JMP || ins->op == PIR_OP_BR || ins->op == PIR_OP_SWITCH)) {
                if (bt_has_f16(&ins->targets[0])) inst_has_f16 = true;
                else if (ins->op == PIR_OP_BR && bt_has_f16(&ins->targets[1])) inst_has_f16 = true;
                else if (ins->op == PIR_OP_SWITCH) {
                    for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                        if (bt_has_f16(&ins->switch_cases[c].target)) { inst_has_f16 = true; break; }
                    }
                }
            }
            if (inst_has_f16) {
                has_f16 = true;
                if ((ins->op >= PIR_OP_FADD && ins->op <= PIR_OP_FDIV) ||
                    (ins->op >= PIR_OP_FCMP_OEQ && ins->op <= PIR_OP_FCMP_UGE) ||
                    ins->op == PIR_OP_FPEXT || ins->op == PIR_OP_FPTRUNC ||
                    ins->op == PIR_OP_FPTOSI || ins->op == PIR_OP_FPTOUI ||
                    ins->op == PIR_OP_SITOFP || ins->op == PIR_OP_UITOFP) {
                    needs_helpers = true;
                    if (ins->op == PIR_OP_FPTRUNC && is_f16(ins->ty) &&
                        ins->operand_count >= 1u && is_f64(ins->operands[0].type)) {
                        needs_f64_to_f16 = true;
                    }
                }
            }
        }
    }
    if (!has_f16) return true;

    PirType t16  = pir_type_scalar(PIR_SCALAR_I16);
    PirType tf32 = pir_type_scalar(PIR_SCALAR_F32);
    PirType tf64 = pir_type_scalar(PIR_SCALAR_F64);

    /* Rewrite f16 globals to i16 bit-patterns. */
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        PirGlobal *g = &mod->globals.data[i];
        if (is_f16(g->type)) {
            g->type = t16;
            if (g->linkage != PIR_LINK_EXTERN && !g->is_zeroinit && g->item_count == 1u) {
                PirGlobalItem *it = &g->items[0];
                if (it->kind == PIR_GITEM_FLOAT) {
                    uint16_t hb = (uint16_t)(it->float_bits & 0xFFFFu);
                    it->kind = PIR_GITEM_INT;
                    it->item_scalar = PIR_SCALAR_VOID;
                    it->int_lo = (uint64_t)hb; it->int_hi = 0u; it->int_neg = false;
                } else if (it->kind == PIR_GITEM_INT) {
                    uint16_t hb;
                    if (it->int_hi != 0u) {
                        hb = it->int_neg ? (uint16_t)0xFC00u : (uint16_t)0x7C00u;
                    } else {
                        double dv = it->int_neg ? -(double)it->int_lo : (double)it->int_lo;
                        uint64_t db = 0u; memcpy(&db, &dv, 8u);
                        hb = pir_f64_to_f16_bits(db);
                    }
                    it->item_scalar = PIR_SCALAR_VOID;
                    it->int_lo = (uint64_t)hb;
                    it->int_hi = 0u; it->int_neg = false;
                }
            }
        }
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            PirGlobalItem *it = &g->items[k];
            if (it->item_scalar == PIR_SCALAR_F16) {
                uint16_t hb = 0u;
                if (it->kind == PIR_GITEM_FLOAT) {
                    hb = (uint16_t)(it->float_bits & 0xFFFFu);
                } else if (it->kind == PIR_GITEM_INT) {
                    if (it->int_hi != 0u) {
                        hb = it->int_neg ? (uint16_t)0xFC00u : (uint16_t)0x7C00u;
                    } else {
                        double dv = it->int_neg ? -(double)it->int_lo : (double)it->int_lo;
                        uint64_t db = 0u; memcpy(&db, &dv, 8u);
                        hb = pir_f64_to_f16_bits(db);
                    }
                }
                it->kind = PIR_GITEM_INT;
                it->item_scalar = PIR_SCALAR_I16;
                it->int_lo = (uint64_t)hb; it->int_hi = 0u; it->int_neg = false;
            }
        }
    }

    uint32_t orig_funcs = mod->funcs.len;
    uint8_t *sig_f16_mret = mod->sigs.len ? (uint8_t *)calloc(mod->sigs.len, 1u) : NULL;
    uint8_t *fn_f16_mret  = orig_funcs    ? (uint8_t *)calloc(orig_funcs, 1u)    : NULL;
    if ((mod->sigs.len && !sig_f16_mret) || (orig_funcs && !fn_f16_mret)) abort();

    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        PirSigDef *s = &mod->sigs.data[i];
        bool is_c = (s->cc == PIR_CC_C);
        s->ret_type = map_f16_abi_type(is_c, cabi_f16_fp, s->ret_type);
        for (uint32_t r = 0u; r < s->ret_count; ++r) {
            if (s->ret_types) s->ret_types[r] = map_f16_abi_type(is_c, cabi_f16_fp, s->ret_types[r]);
        }
        if (is_c && cabi_f16_fp && s->cabi_ret.kind == PIR_CABI_RET_MULTI_REG &&
            s->cabi_ret.reg_count > 0u && is_f16(s->cabi_ret.regs[0])) {
            sig_f16_mret[i] = (uint8_t)s->cabi_ret.reg_count;
            s->cabi_ret.agg_size = (uint64_t)s->cabi_ret.reg_count * 4u;
            if (s->cabi_ret.agg_align < 4u) s->cabi_ret.agg_align = 4u;
        }
        for (uint32_t r = 0u; r < s->cabi_ret.reg_count; ++r) {
            s->cabi_ret.regs[r] = map_f16_abi_type(is_c, cabi_f16_fp, s->cabi_ret.regs[r]);
        }
        for (uint32_t p = 0u; p < s->param_count; ++p) {
            s->params[p].type = map_f16_abi_type(is_c, cabi_f16_fp, s->params[p].type);
        }
    }
    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        bool is_c = (fn->cc == PIR_CC_C);
        fn->ret_type = map_f16_abi_type(is_c, cabi_f16_fp, fn->ret_type);
        for (uint32_t r = 0u; r < fn->ret_count; ++r) {
            if (fn->ret_types) fn->ret_types[r] = map_f16_abi_type(is_c, cabi_f16_fp, fn->ret_types[r]);
        }
        if (is_c && cabi_f16_fp && fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG &&
            fn->cabi_ret.reg_count > 0u && is_f16(fn->cabi_ret.regs[0])) {
            fn_f16_mret[fi] = (uint8_t)fn->cabi_ret.reg_count;
            fn->cabi_ret.agg_size = (uint64_t)fn->cabi_ret.reg_count * 4u;
            if (fn->cabi_ret.agg_align < 4u) fn->cabi_ret.agg_align = 4u;
        }
        for (uint32_t r = 0u; r < fn->cabi_ret.reg_count; ++r) {
            fn->cabi_ret.regs[r] = map_f16_abi_type(is_c, cabi_f16_fp, fn->cabi_ret.regs[r]);
        }
        for (uint32_t p = 0u; p < fn->param_count; ++p) {
            fn->params[p].type = map_f16_abi_type(is_c, cabi_f16_fp, fn->params[p].type);
        }
    }

    PirFuncId h_to_f32     = PIR_INVALID_ID;
    PirFuncId h_to_f16     = PIR_INVALID_ID;
    PirFuncId h_f64_to_f16 = PIR_INVALID_ID;
    if (needs_helpers) {
        h_to_f32 = build_f16_to_f32_helper(mod);
        h_to_f16 = build_f32_to_f16_helper(mod);
        if (needs_f64_to_f16) {
            h_f64_to_f16 = build_f64_to_f16_helper(mod, h_to_f16);
        }
    }

    for (uint32_t fi = 0u; fi < orig_funcs; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;

        uint32_t orig_vals = fn->values.len;
        uint8_t *was_f16 = (uint8_t *)calloc(orig_vals + 1u, 1u);
        if (!was_f16) abort();
        for (uint32_t v = 0u; v < orig_vals; ++v) {
            if (is_f16(fn->values.data[v].type)) {
                was_f16[v] = 1u;
                fn->values.data[v].type = t16;
            }
        }
        PIR_VEC(PirAliasPair) aliases = {0};
        PirInstIdVec entry_unpack = {0};
        if (fn->cc == PIR_CC_C && cabi_f16_fp && fn->blocks.len > 0u) {
            for (uint32_t p = 0u; p < fn->param_count; ++p) {
                PirValueId orig_v = fn->params[p].val_id;
                if (orig_v < orig_vals && was_f16[orig_v] != 0u) {
                    PirValueId p_f32 = pir_fn_new_val(mod, fn, "f16p", tf32,
                                                      PIR_INVALID_ID, PIR_INVALID_ID, p);
                    fn->params[p].val_id = p_f32;
                    fn->values.data[orig_v].def_block   = 0u;
                    fn->values.data[orig_v].param_index = 0u;
                    emit_f32_carrier_to_i16(mod, fn, 0u, &entry_unpack, p_f32, orig_v,
                                            fn->src_line, 0u);
                }
            }
        }

        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {0};
            uint32_t old_len = fn->blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                uint32_t ln = copy.src_line, lc = copy.loc_idx;

                if (copy.op == PIR_OP_JMP || copy.op == PIR_OP_BR || copy.op == PIR_OP_SWITCH) {
                    map_f16_bt(&fn->insts.data[iid].targets[0]);
                    if (copy.op == PIR_OP_BR) map_f16_bt(&fn->insts.data[iid].targets[1]);
                    else if (copy.op == PIR_OP_SWITCH) {
                        for (uint32_t c = 0u; c < copy.switch_case_count; ++c) {
                            map_f16_bt(&fn->insts.data[iid].switch_cases[c].target);
                        }
                    }
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }

                bool src0_f16 = (copy.operand_count >= 1u) &&
                                (is_f16(copy.operands[0].type) ||
                                 (copy.operands[0].kind == PIR_OPER_VAL &&
                                  copy.operands[0].u.val < orig_vals &&
                                  was_f16[copy.operands[0].u.val]));
                bool dst_f16 = is_f16(copy.ty);

                if (copy.op == PIR_OP_CONST && dst_f16) {
                    fn->insts.data[iid].ty = t16;
                    fn->insts.data[iid].operands[0] = map_f16_op(copy.operands[0]);
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }
                if (copy.op == PIR_OP_BITCAST && (dst_f16 || src0_f16)) {
                    PirOperand a = map_f16_op(copy.operands[0]);
                    PirType dty  = map_f16_type(copy.ty);
                    PirType aty  = (a.kind == PIR_OPER_VAL && a.u.val < fn->values.len)
                                   ? fn->values.data[a.u.val].type : a.type;
                    if (pir_type_eq(dty, aty)) {
                        if (a.kind == PIR_OPER_VAL && copy.results[0] != PIR_INVALID_ID) {
                            PirAliasPair al = { copy.results[0], a.u.val };
                            PIR_VEC_PUSH(&aliases, al);
                        } else {
                            fn->insts.data[iid].op = PIR_OP_CONST;
                            fn->insts.data[iid].ty = dty;
                            fn->insts.data[iid].operands[0] = a;
                            PIR_VEC_PUSH(&out, iid);
                        }
                    } else if (dty.kind == PIR_TYPE_SCALAR && dty.u.scalar == PIR_SCALAR_I16 &&
                               aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_PTR) {
                        fn->insts.data[iid].op = PIR_OP_PTRTOINT;
                        fn->insts.data[iid].ty = dty;
                        fn->insts.data[iid].operands[0] = a;
                        PIR_VEC_PUSH(&out, iid);
                    } else if (dty.kind == PIR_TYPE_SCALAR && dty.u.scalar == PIR_SCALAR_PTR &&
                               aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_I16) {
                        fn->insts.data[iid].op = PIR_OP_INTTOPTR;
                        fn->insts.data[iid].ty = dty;
                        fn->insts.data[iid].operands[0] = a;
                        PIR_VEC_PUSH(&out, iid);
                    } else {
                        fn->insts.data[iid].ty = dty;
                        fn->insts.data[iid].operands[0] = a;
                        PIR_VEC_PUSH(&out, iid);
                    }
                    continue;
                }
                if (copy.op == PIR_OP_FNEG && dst_f16) {
                    pir_lower_emit_bin(mod, fn, b, &out, PIR_OP_XOR, t16, 0u,
                                       map_f16_op(copy.operands[0]), pir_op_imm_i(0x8000u, false, t16),
                                       ln, lc, copy.results[0]);
                    continue;
                }
                if ((copy.op >= PIR_OP_FADD && copy.op <= PIR_OP_FDIV) && dst_f16) {
                    PirValueId a32 = emit_f16_call(mod, fn, b, &out, h_to_f32, tf32,
                                                   map_f16_op(copy.operands[0]), ln, lc, PIR_INVALID_ID);
                    PirValueId b32 = emit_f16_call(mod, fn, b, &out, h_to_f32, tf32,
                                                   map_f16_op(copy.operands[1]), ln, lc, PIR_INVALID_ID);
                    PirValueId r32 = pir_lower_emit_bin(mod, fn, b, &out, copy.op, tf32, copy.flags,
                                                        pir_op_val(a32, tf32), pir_op_val(b32, tf32),
                                                        ln, lc, PIR_INVALID_ID);
                    emit_f16_call(mod, fn, b, &out, h_to_f16, t16,
                                  pir_op_val(r32, tf32), ln, lc, copy.results[0]);
                    continue;
                }
                if ((copy.op >= PIR_OP_FCMP_OEQ && copy.op <= PIR_OP_FCMP_UGE) && dst_f16) {
                    PirValueId a32 = emit_f16_call(mod, fn, b, &out, h_to_f32, tf32,
                                                   map_f16_op(copy.operands[0]), ln, lc, PIR_INVALID_ID);
                    PirValueId b32 = emit_f16_call(mod, fn, b, &out, h_to_f32, tf32,
                                                   map_f16_op(copy.operands[1]), ln, lc, PIR_INVALID_ID);
                    pir_lower_emit_bin(mod, fn, b, &out, copy.op, tf32, 0u,
                                       pir_op_val(a32, tf32), pir_op_val(b32, tf32),
                                       ln, lc, copy.results[0]);
                    continue;
                }
                if (copy.op == PIR_OP_FPEXT && src0_f16) {
                    if (is_f32(copy.ty)) {
                        emit_f16_call(mod, fn, b, &out, h_to_f32, tf32,
                                      map_f16_op(copy.operands[0]), ln, lc, copy.results[0]);
                    } else {
                        PirValueId v32 = emit_f16_call(mod, fn, b, &out, h_to_f32, tf32,
                                                       map_f16_op(copy.operands[0]), ln, lc, PIR_INVALID_ID);
                        pir_lower_emit_un(mod, fn, b, &out, PIR_OP_FPEXT, tf64,
                                          pir_op_val(v32, tf32), ln, lc, copy.results[0]);
                    }
                    continue;
                }
                if (copy.op == PIR_OP_FPTRUNC && dst_f16) {
                    PirOperand src = copy.operands[0];
                    PirFuncId hid = is_f64(src.type) ? h_f64_to_f16 : h_to_f16;
                    emit_f16_call(mod, fn, b, &out, hid, t16, src, ln, lc, copy.results[0]);
                    continue;
                }
                if ((copy.op == PIR_OP_SITOFP || copy.op == PIR_OP_UITOFP) && dst_f16) {
                    PirValueId v32 = pir_lower_emit_un(mod, fn, b, &out, copy.op, tf32,
                                                       copy.operands[0], ln, lc, PIR_INVALID_ID);
                    emit_f16_call(mod, fn, b, &out, h_to_f16, t16,
                                  pir_op_val(v32, tf32), ln, lc, copy.results[0]);
                    continue;
                }
                if ((copy.op == PIR_OP_FPTOSI || copy.op == PIR_OP_FPTOUI) && src0_f16) {
                    PirValueId v32 = emit_f16_call(mod, fn, b, &out, h_to_f32, tf32,
                                                   map_f16_op(copy.operands[0]), ln, lc, PIR_INVALID_ID);
                    PirInst cv = pir_make_inst(copy.op, copy.ty, ln, lc);
                    cv.flags = copy.flags;
                    cv.operand_count = 1u; cv.operands = pir_alloc_ops(mod, 1u);
                    cv.operands[0] = pir_op_val(v32, tf32);
                    cv.results[0]  = copy.results[0];
                    pir_fn_append_inst(fn, &out, cv);
                    continue;
                }

                if (cabi_f16_fp && fn->cc == PIR_CC_C && copy.op == PIR_OP_RET &&
                    fn_f16_mret[fi] > 0u && fn->param_count >= 1u &&
                    fn->params[0].val_id != PIR_INVALID_ID) {
                    /* Repack 2-byte f16 HFA elements in local multi_ret slot backwards into
                     * 4-byte f32 carrier slots (0, 4, 8, 12) for FP register return. */
                    PirValueId rbuf = fn->params[0].val_id;
                    for (uint32_t k = fn_f16_mret[fi]; k > 0u; --k) {
                        uint32_t idx = k - 1u;
                        PirValueId sp = pir_emit_ptr_add_const(mod, fn, b, &out, rbuf,
                                                               (uint64_t)idx * 2u, target, ln, lc);
                        PirValueId hv = pir_lower_emit_load(mod, fn, b, &out, t16, sp, 2u, 0u,
                                                            ln, lc, PIR_INVALID_ID);
                        PirOperand fv = emit_i16_to_f32_carrier(mod, fn, b, &out,
                                                                pir_op_val(hv, t16), ln, lc);
                        PirValueId dp = pir_emit_ptr_add_const(mod, fn, b, &out, rbuf,
                                                               (uint64_t)idx * 4u, target, ln, lc);
                        pir_lower_emit_store(mod, fn, &out, tf32, fv, dp, 4u, 0u, ln, lc);
                    }
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }

                if (cabi_f16_fp && fn->cc == PIR_CC_C && copy.op == PIR_OP_RET &&
                    (dst_f16 || (copy.operand_count >= 1u &&
                                 op_was_f16(copy.operands[0], orig_vals, was_f16)))) {
                    for (uint32_t k = 0u; k < copy.operand_count; ++k) {
                        if (dst_f16 || op_was_f16(copy.operands[k], orig_vals, was_f16)) {
                            PirOperand packed = emit_i16_to_f32_carrier(
                                mod, fn, b, &out, map_f16_op(copy.operands[k]), ln, lc);
                            fn->insts.data[iid].operands[k] = packed;
                        } else {
                            fn->insts.data[iid].operands[k] = map_f16_op(copy.operands[k]);
                        }
                    }
                    fn->insts.data[iid].ty = dst_f16 ? tf32 : map_f16_type(copy.ty);
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }

                if (cabi_f16_fp &&
                    (copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT ||
                     copy.op == PIR_OP_TAILCALL || copy.op == PIR_OP_TAILCALL_INDIRECT)) {
                    bool is_c_call = false;
                    uint8_t call_f16_mret = 0u;
                    if (copy.sig_id < mod->sigs.len) {
                        is_c_call = (mod->sigs.data[copy.sig_id].cc == PIR_CC_C);
                        call_f16_mret = sig_f16_mret[copy.sig_id];
                    } else if ((copy.op == PIR_OP_CALL || copy.op == PIR_OP_TAILCALL) &&
                               copy.operand_count >= 1u &&
                               copy.operands[0].kind == PIR_OPER_SYM &&
                               copy.operands[0].u.sym.is_func &&
                               copy.operands[0].u.sym.id < orig_funcs) {
                        uint32_t cid = copy.operands[0].u.sym.id;
                        is_c_call = (mod->funcs.data[cid].cc == PIR_CC_C);
                        call_f16_mret = fn_f16_mret[cid];
                    }
                    if (is_c_call) {
                        PirOperand orig_mret_out = {0};
                        PirValueId tmp_mret_buf  = PIR_INVALID_ID;
                        if (call_f16_mret > 0u && copy.operand_count >= 2u &&
                            (copy.op == PIR_OP_CALL || copy.op == PIR_OP_CALL_INDIRECT)) {
                            orig_mret_out = map_f16_op(copy.operands[1]);
                            tmp_mret_buf = pir_fn_emit_entry_alloca(mod, fn, "f16mret",
                                                                    (uint64_t)call_f16_mret * 4u,
                                                                    4u, ln, lc, &entry_unpack);
                        }
                        for (uint32_t k = 0u; k < copy.operand_count; ++k) {
                            if (k == 1u && tmp_mret_buf != PIR_INVALID_ID) {
                                fn->insts.data[iid].operands[k] = pir_op_val(tmp_mret_buf, pir_type_scalar(PIR_SCALAR_PTR));
                            } else if (k >= 1u && op_was_f16(copy.operands[k], orig_vals, was_f16)) {
                                PirOperand packed = emit_i16_to_f32_carrier(
                                    mod, fn, b, &out, map_f16_op(copy.operands[k]), ln, lc);
                                fn->insts.data[iid].operands[k] = packed;
                            } else {
                                fn->insts.data[iid].operands[k] = map_f16_op(copy.operands[k]);
                            }
                        }
                        if (dst_f16) {
                            if (copy.op == PIR_OP_TAILCALL || copy.op == PIR_OP_TAILCALL_INDIRECT) {
                                fn->insts.data[iid].ty = tf32;
                                PIR_VEC_PUSH(&out, iid);
                            } else {
                                PirValueId orig_res = copy.results[0];
                                PirValueId f32_res  = pir_fn_new_val(mod, fn, "f16r", tf32, b, iid, 0u);
                                fn->insts.data[iid].ty = tf32;
                                fn->insts.data[iid].results[0] = f32_res;
                                PIR_VEC_PUSH(&out, iid);
                                if (orig_res != PIR_INVALID_ID) {
                                    emit_f32_carrier_to_i16(mod, fn, b, &out, f32_res, orig_res, ln, lc);
                                }
                            }
                        } else {
                            fn->insts.data[iid].ty = map_f16_type(copy.ty);
                            PIR_VEC_PUSH(&out, iid);
                            if (tmp_mret_buf != PIR_INVALID_ID) {
                                PirValueId dst_v = pir_lower_ptr_op_to_val(mod, fn, b, &out,
                                                                           orig_mret_out, ln, lc);
                                for (uint32_t k = 0u; k < call_f16_mret; ++k) {
                                    PirValueId sp = pir_emit_ptr_add_const(mod, fn, b, &out, tmp_mret_buf,
                                                                           (uint64_t)k * 4u, target, ln, lc);
                                    PirValueId fv = pir_lower_emit_load(mod, fn, b, &out, tf32, sp, 4u, 0u,
                                                                        ln, lc, PIR_INVALID_ID);
                                    PirValueId hv = pir_fn_new_val(mod, fn, "f16u", t16, b, PIR_INVALID_ID, 0u);
                                    emit_f32_carrier_to_i16(mod, fn, b, &out, fv, hv, ln, lc);
                                    PirValueId dp = pir_emit_ptr_add_const(mod, fn, b, &out, dst_v,
                                                                           (uint64_t)k * 2u, target, ln, lc);
                                    pir_lower_emit_store(mod, fn, &out, t16, pir_op_val(hv, t16),
                                                         dp, 2u, 0u, ln, lc);
                                }
                            }
                        }
                        continue;
                    }
                }

                /* Generic mapping for load/store/select/ret/call/etc. */
                PirInst *slot = &fn->insts.data[iid];
                slot->ty = map_f16_type(slot->ty);
                for (uint32_t k = 0u; k < slot->operand_count; ++k) {
                    slot->operands[k] = map_f16_op(slot->operands[k]);
                }
                PIR_VEC_PUSH(&out, iid);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }

        pir_fn_prepend_entry_insts(fn, &entry_unpack);
        pir_lower_apply_alias_pairs(fn, aliases.data, aliases.len);
        PIR_VEC_FREE(&aliases);
        free(was_f16);
    }
    free(sig_f16_mret);
    free(fn_f16_mret);
    return true;
}
