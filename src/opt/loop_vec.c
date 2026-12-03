/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "opt/opt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/alias.h"
#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
#include "lower/lower.h"

/*
 * General LIR Inner-Loop Auto-Vectorizer (128-bit SIMD, 2x unrolled).
 *
 * Matches canonical 2-block innermost loops (header + body):
 *   header(%iv: i64|i32):
 *     %c = cmp_lt_s/u %iv, %limit  (or mirrored cmp_ge_s/u)
 *     br %c, .body, .exit
 *   body:
 *     unit-stride loads/stores of uniform 32-bit or 64-bit scalar elements
 *     lane-wise pure vectorizable arithmetic / bitwise / compare / select ops
 *     %iv1 = add %iv, 1
 *     jmp .header(%iv1)
 *
 * When alias analysis proves store bases do not alias any other load/store
 * base (except exact same-index read-modify-write), emits an overflow-safe
 * 2x-unrolled 128-bit vector loop (STEP = 2 * VF elements/iter) that falls
 * directly into the original scalar loop for the remaining 0..STEP-1 tail
 * elements (and for n < STEP or n <= iv0).
 */

typedef struct {
    bool       is_mem_addr;   /* addr calc instruction (shl/mul/ptr_add/sext/sub) */
    bool       is_iv_step;    /* %iv1 = add %iv, 1 */
    bool       is_vec_op;     /* lane-wise vectorizable op or load/store */
    bool       is_inv_hoist;  /* alias-free loop-invariant load or pure scalar op hoisted to vpre */
    PirOperand mem_base;      /* loop-invariant base ptr (for load/store) */
    PirOperand mem_row_off;   /* optional loop-invariant i64 element row offset */
    bool       has_row_off;
    int64_t    mem_delta;     /* constant element index offset (e.g. -1 for 1-based arrays) */
} BodyInstInfo;

typedef struct {
    PirOperand base;
    PirOperand row_off;
    bool       has_row_off;
    int64_t    delta;
} MemAccessDesc;

typedef struct {
    PirOperand scalar_op;
    PirType    vec_ty;
    PirValueId splat_val;
} SplatEntry;

static bool op_is_imm_u64(PirOperand op, uint64_t *out) {
    if (op.kind != PIR_OPER_IMM_INT || op.u.imm_int.is_negative) return false;
    *out = op.u.imm_int.lo;
    return true;
}

static bool op_is_imm_i64(const PirFunction *fn, PirOperand op, int64_t *out) {
    int64_t v = 0;
    if (!pir_op_const_i64(fn, op, &v) || v < -1048576 || v > 1048576) return false;
    *out = v;
    return true;
}

static bool operand_outside_loop(const PirFunction *fn, const PirLoop *loop, PirOperand op) {
    if (op.kind != PIR_OPER_VAL) return true;
    if (op.u.val >= fn->values.len) return false;
    PirBlockId db = fn->values.data[op.u.val].def_block;
    if (db == PIR_INVALID_ID) return true; /* function param */
    return db < loop->num_blocks && !loop->in_loop[db];
}

static bool is_vectorizable_elem_type(PirType ty, uint32_t *out_bytes, uint32_t *out_vf) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:  *out_bytes = 1u; *out_vf = 16u; return true;
        case PIR_SCALAR_I16: *out_bytes = 2u; *out_vf = 8u;  return true;
        case PIR_SCALAR_F32: *out_bytes = 4u; *out_vf = 4u;  return true;
        case PIR_SCALAR_I32: *out_bytes = 4u; *out_vf = 4u;  return true;
        case PIR_SCALAR_F64: *out_bytes = 8u; *out_vf = 2u;  return true;
        case PIR_SCALAR_I64: *out_bytes = 8u; *out_vf = 2u;  return true;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_F16:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            return false;
    }
    return false;
}

static PirType base_ptr_type_of(const PirModule *mod, const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirType vt = fn->values.data[op.u.val].type;
        if (vt.kind == PIR_TYPE_SCALAR && vt.u.scalar == PIR_SCALAR_PTR) return vt;
    }
    if (op.kind == PIR_OPER_SYM && !op.u.sym.is_func && op.u.sym.id < mod->globals.len) {
        return pir_type_ptr_as(mod->globals.data[op.u.sym.id].addrspace);
    }
    if (op.type.kind == PIR_TYPE_SCALAR && op.type.u.scalar == PIR_SCALAR_PTR) {
        return op.type;
    }
    return pir_type_scalar(PIR_SCALAR_PTR);
}

static PirVecType vec_type_for_scalar_lane(PirScalarType sc, uint32_t vf) {
    if (vf == 16u) return PIR_VEC_V16I8;
    if (vf == 8u)  return PIR_VEC_V8I16;
    if (vf == 4u) {
        return (sc == PIR_SCALAR_F32) ? PIR_VEC_V4F32 : PIR_VEC_V4I32;
    }
    return (sc == PIR_SCALAR_F64) ? PIR_VEC_V2F64 : PIR_VEC_V2I64;
}

/* Match `iv` or `add/sub iv, const_delta` (with optional sext/zext matching `is_signed`,
 * either outside `sext(sub(iv, C))` or inside `sub(sext(iv), C)`). */
static bool match_iv_plus_const(const PirFunction *fn, PirBlockId body_bid,
                                PirValueId iv, bool is_signed, PirOperand idx_op,
                                int64_t *out_delta, bool *out_narrow_shift,
                                PirInstId *out_ext, PirInstId *out_adj) {
    *out_delta        = 0;
    *out_narrow_shift = false;
    *out_ext          = PIR_INVALID_ID;
    *out_adj          = PIR_INVALID_ID;
    if (idx_op.kind != PIR_OPER_VAL) return false;
    PirValueId cur = idx_op.u.val;
    if (cur == iv) return true;

    PirOpcode expect_ext = is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT;
    bool saw_ext = false;
    /* Unwrap optional sext/zext of i32 IV (or i32 IV + const) to i64; signedness must match loop IV! */
    if (cur < fn->values.len && fn->values.data[cur].def_inst != PIR_INVALID_ID &&
        fn->values.data[cur].def_block == body_bid) {
        PirInstId xid = fn->values.data[cur].def_inst;
        const PirInst *xins = &fn->insts.data[xid];
        if (xins->op == expect_ext &&
            xins->operand_count == 1u && xins->operands[0].kind == PIR_OPER_VAL) {
            *out_ext = xid;
            saw_ext  = true;
            cur = xins->operands[0].u.val;
            if (cur == iv) return true;
        }
    }

    /* Allow `add/sub iv, C` or `add/sub (sext/zext iv), C` (e.g. Ada 1-based `sub.i64 (sext.i64 %iv), 1`). */
    if (cur < fn->values.len && fn->values.data[cur].def_inst != PIR_INVALID_ID &&
        fn->values.data[cur].def_block == body_bid) {
        PirInstId aid = fn->values.data[cur].def_inst;
        const PirInst *ains = &fn->insts.data[aid];
        if ((ains->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u && ains->operand_count == 2u) {
            PirOperand var_op;
            int64_t c = 0;
            bool ok = false;
            if (ains->op == PIR_OP_ADD) {
                if (ains->operands[0].kind == PIR_OPER_VAL && op_is_imm_i64(fn, ains->operands[1], &c)) {
                    var_op = ains->operands[0]; ok = true;
                } else if (ains->operands[1].kind == PIR_OPER_VAL && op_is_imm_i64(fn, ains->operands[0], &c)) {
                    var_op = ains->operands[1]; ok = true;
                }
            } else if (ains->op == PIR_OP_SUB) {
                if (ains->operands[0].kind == PIR_OPER_VAL && op_is_imm_i64(fn, ains->operands[1], &c)) {
                    var_op = ains->operands[0]; c = -c; ok = true;
                }
            }
            if (ok) {
                if (var_op.u.val == iv) {
                    *out_delta        = c;
                    *out_narrow_shift = saw_ext;
                    *out_adj          = aid;
                    return true;
                }
                if (!saw_ext && var_op.u.val < fn->values.len &&
                    fn->values.data[var_op.u.val].def_inst != PIR_INVALID_ID &&
                    fn->values.data[var_op.u.val].def_block == body_bid) {
                    PirInstId xid = fn->values.data[var_op.u.val].def_inst;
                    const PirInst *xins = &fn->insts.data[xid];
                    if (xins->op == expect_ext && xins->operand_count == 1u &&
                        xins->operands[0].kind == PIR_OPER_VAL && xins->operands[0].u.val == iv) {
                        *out_delta        = c;
                        *out_narrow_shift = false;
                        *out_ext          = xid;
                        *out_adj          = aid;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

/* Check if `off_op` equals `((row_off +)? iv + delta) * elem_bytes`. */
static bool match_unit_stride_offset(const PirFunction *fn, const PirLoop *loop, PirBlockId body_bid,
                                     PirValueId iv, bool is_signed, uint32_t elem_bytes,
                                     PirOperand off_op, PirOperand *out_row_off, bool *out_has_row,
                                     int64_t *out_delta, bool *out_narrow_shift,
                                     PirInstId *out_inst1, PirInstId *out_inst2,
                                     PirInstId *out_inst3, PirInstId *out_inst4) {
    memset(out_row_off, 0, sizeof(*out_row_off));
    *out_has_row      = false;
    *out_delta        = 0;
    *out_narrow_shift = false;
    *out_inst1        = PIR_INVALID_ID;
    *out_inst2        = PIR_INVALID_ID;
    *out_inst3        = PIR_INVALID_ID;
    *out_inst4        = PIR_INVALID_ID;

    PirOperand idx_op;
    if (elem_bytes == 1u) {
        idx_op = off_op;
    } else {
        if (off_op.kind != PIR_OPER_VAL) return false;
        PirValueId ov = off_op.u.val;
        if (ov >= fn->values.len) return false;
        const PirValueDef *vd = &fn->values.data[ov];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
        const PirInst *ins = &fn->insts.data[vd->def_inst];
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;

        uint32_t shift_expect = (elem_bytes == 2u) ? 1u : (elem_bytes == 4u) ? 2u : 3u;
        bool matched = false;
        if (ins->op == PIR_OP_SHL && ins->operand_count == 2u) {
            uint64_t sh = 0u;
            if (op_is_imm_u64(ins->operands[1], &sh) && sh == (uint64_t)shift_expect) {
                idx_op = ins->operands[0];
                matched = true;
            }
        } else if (ins->op == PIR_OP_MUL && ins->operand_count == 2u) {
            uint64_t sc = 0u;
            if (op_is_imm_u64(ins->operands[1], &sc) && sc == (uint64_t)elem_bytes) {
                idx_op = ins->operands[0];
                matched = true;
            } else if (op_is_imm_u64(ins->operands[0], &sc) && sc == (uint64_t)elem_bytes) {
                idx_op = ins->operands[1];
                matched = true;
            }
        }
        if (!matched) return false;
        *out_inst1 = vd->def_inst;
    }

    if (match_iv_plus_const(fn, body_bid, iv, is_signed, idx_op, out_delta, out_narrow_shift,
                            out_inst2, out_inst3)) {
        return true;
    }

    /* Allow 2D/strided outer row offset `add.i64 row_off, (iv + delta)` where `row_off` is loop-invariant. */
    if (idx_op.kind == PIR_OPER_VAL && idx_op.u.val < fn->values.len &&
        fn->values.data[idx_op.u.val].def_inst != PIR_INVALID_ID &&
        fn->values.data[idx_op.u.val].def_block == body_bid) {
        PirInstId rid = fn->values.data[idx_op.u.val].def_inst;
        const PirInst *rins = &fn->insts.data[rid];
        if (rins->op == PIR_OP_ADD && rins->operand_count == 2u &&
            rins->ty.kind == PIR_TYPE_SCALAR && rins->ty.u.scalar == PIR_SCALAR_I64 &&
            (rins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            for (uint32_t side = 0u; side < 2u; ++side) {
                PirOperand inv_op = rins->operands[side];
                PirOperand var_op = rins->operands[1u - side];
                if (operand_outside_loop(fn, loop, inv_op) &&
                    match_iv_plus_const(fn, body_bid, iv, is_signed, var_op,
                                        out_delta, out_narrow_shift, out_inst2, out_inst3)) {
                    *out_row_off = inv_op;
                    *out_has_row = true;
                    *out_inst4   = rid;
                    return true;
                }
            }
        }
    }
    return false;
}

/* Match `ptr_add base, (((row_off +)? iv + delta) * elem_bytes)` where `base` is loop-invariant. */
static bool match_unit_stride_ptr(const PirModule *mod, const PirFunction *fn, const PirLoop *loop, PirBlockId body_bid,
                                  PirValueId iv, bool is_signed, uint32_t elem_bytes, PirOperand ptr_op,
                                  PirOperand *out_base, PirOperand *out_row_off, bool *out_has_row,
                                  int64_t *out_delta, bool *out_narrow_shift, PirInstId *out_pa,
                                  PirInstId *out_off1, PirInstId *out_off2,
                                  PirInstId *out_off3, PirInstId *out_off4) {
    if (ptr_op.kind != PIR_OPER_VAL) return false;
    PirValueId pv = ptr_op.u.val;
    if (pv >= fn->values.len) return false;
    const PirValueDef *vd = &fn->values.data[pv];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
    const PirInst *pa = &fn->insts.data[vd->def_inst];
    if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) return false;
    /* ptr_add.i32 truncates and sign-extends its i32 byte offset, whereas vectorized
     * address generation widens the IV to i64 before scaling; reject ptr_add.i32. */
    if (pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I32) return false;
    if (pir_op_is_tls_sym(mod, &pa->operands[0])) return false;
    if (!operand_outside_loop(fn, loop, pa->operands[0])) return false;
    if (!match_unit_stride_offset(fn, loop, body_bid, iv, is_signed, elem_bytes, pa->operands[1],
                                  out_row_off, out_has_row, out_delta, out_narrow_shift,
                                  out_off1, out_off2, out_off3, out_off4)) {
        return false;
    }
    *out_base = pa->operands[0];
    *out_pa   = vd->def_inst;
    return true;
}

static bool is_vectorizable_lane_op(const PirInst *ins, uint32_t elem_bytes) {
    uint32_t trap_flags = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    if ((ins->flags & trap_flags) != 0u) return false;
    if (ins->ty.kind != PIR_TYPE_SCALAR) return false;

    uint32_t bits = elem_bytes * 8u;
    PirOpcode op = ins->op;
    if (elem_bytes <= 2u) {
        /* Conservative SSE2 + NEON intersection for i8/i16 vectors */
        if (op == PIR_OP_ADD || op == PIR_OP_SUB ||
            op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR) {
            return pir_type_is_int(ins->ty) && pir_scalar_bits(ins->ty.u.scalar, 8u) == bits;
        }
        return false;
    }
    if (op == PIR_OP_FADD || op == PIR_OP_FSUB || op == PIR_OP_FMUL ||
        op == PIR_OP_FDIV || op == PIR_OP_FNEG ||
        (op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE)) {
        return pir_type_is_float(ins->ty) && pir_scalar_bits(ins->ty.u.scalar, 8u) == bits;
    }
    if (op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
        op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR ||
        op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
        (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
        return pir_type_is_int(ins->ty) && pir_scalar_bits(ins->ty.u.scalar, 8u) == bits;
    }
    if (op == PIR_OP_SELECT) {
        return (pir_type_is_float(ins->ty) || pir_type_is_int(ins->ty)) &&
               pir_scalar_bits(ins->ty.u.scalar, 8u) == bits;
    }
    return false;
}

static bool op_same_base(PirOperand a, PirOperand b) {
    if (a.kind != b.kind) return false;
    if (a.kind == PIR_OPER_VAL) return a.u.val == b.u.val;
    if (a.kind == PIR_OPER_SYM) {
        return a.u.sym.offset == b.u.sym.offset && a.u.sym.name && b.u.sym.name &&
               strcmp(a.u.sym.name, b.u.sym.name) == 0;
    }
    return false;
}

typedef enum {
    LV_ALIAS_NONE = 0,       /* Provably disjoint base objects */
    LV_ALIAS_EXACT_SAME = 1, /* Identical element address every iteration (safe RMW) */
    LV_ALIAS_DIFF_OFF = 2,   /* Same base object, close different offset (unsafe recurrence) */
    LV_ALIAS_MAY = 3         /* May alias across iterations -> requires runtime overlap guard */
} LoopVecAlias;

typedef struct {
    MemAccessDesc a;
    MemAccessDesc b;
    bool          allow_equal;
} MayAliasPair;

static PirValueId lv_emit_un(PirModule *mod, PirFunction *fn, PirBlockId bid,
                             PirOpcode op, PirType inst_ty, PirType res_ty,
                             PirOperand a, const char *name, uint32_t sline) {
    PirValueId v = pir_fn_new_val(mod, fn, name, res_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, inst_ty, sline, 0u);
    ins.operands = pir_alloc_ops(mod, 1u);
    ins.operands[0] = a;
    ins.operand_count = 1u;
    ins.results[0] = v;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
    return v;
}

static PirValueId lv_emit_bin(PirModule *mod, PirFunction *fn, PirBlockId bid,
                              PirOpcode op, PirType inst_ty, PirType res_ty, uint32_t flags,
                              PirOperand a, PirOperand b, const char *name, uint32_t sline) {
    PirValueId v = pir_fn_new_val(mod, fn, name, res_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, inst_ty, sline, 0u);
    ins.flags = flags;
    ins.operands = pir_alloc_ops(mod, 2u);
    ins.operands[0] = a;
    ins.operands[1] = b;
    ins.operand_count = 2u;
    ins.results[0] = v;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
    return v;
}

static bool mem_desc_same_row(const MemAccessDesc *a, const MemAccessDesc *b) {
    if (a->has_row_off != b->has_row_off) return false;
    return !a->has_row_off || op_same_base(a->row_off, b->row_off);
}

static bool mem_desc_eq(const MemAccessDesc *a, const MemAccessDesc *b) {
    return op_same_base(a->base, b->base) && mem_desc_same_row(a, b) && a->delta == b->delta;
}

static bool lv_add_may_pair(const PirModule *mod, const PirFunction *fn, const PirTargetSpec *target,
                            MayAliasPair *pairs, uint32_t *cnt,
                            const MemAccessDesc *a, const MemAccessDesc *b, bool allow_eq) {
    PirType ta = base_ptr_type_of(mod, fn, a->base);
    PirType tb = base_ptr_type_of(mod, fn, b->base);
    if (target->ptr_bytes != 8u || ta.addrspace != 0u || tb.addrspace != 0u) return false;
    for (uint32_t m = 0u; m < *cnt; ++m) {
        if ((mem_desc_eq(&pairs[m].a, a) && mem_desc_eq(&pairs[m].b, b)) ||
            (mem_desc_eq(&pairs[m].a, b) && mem_desc_eq(&pairs[m].b, a))) {
            if (!allow_eq) pairs[m].allow_equal = false;
            return true;
        }
    }
    if (*cnt >= 8u) return false;
    pairs[*cnt].a = *a;
    pairs[*cnt].b = *b;
    pairs[*cnt].allow_equal = allow_eq;
    (*cnt)++;
    return true;
}

static PirOperand emit_vec_eff_base(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                    const MemAccessDesc *desc, uint32_t elem_bytes,
                                    uint32_t shift_amt, uint32_t sline) {
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    PirType bptr_ty = base_ptr_type_of(mod, fn, desc->base);
    PirOperand eff = desc->base;
    if (desc->has_row_off) {
        PirOperand rb = desc->row_off;
        if (shift_amt > 0u) {
            rb = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_MASK,
                                        rb, pir_op_imm_i((uint64_t)shift_amt, false, i64_ty), "vrb", sline), i64_ty);
        }
        eff = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty, PIR_FLAG_NONE,
                                     eff, rb, "vrp", sline), bptr_ty);
    }
    if (desc->delta != 0) {
        int64_t bd = desc->delta * (int64_t)elem_bytes;
        PirOperand imm = pir_op_imm_i(bd < 0 ? (uint64_t)(-bd) : (uint64_t)bd, bd < 0, i64_ty);
        eff = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty, PIR_FLAG_NONE,
                                     eff, imm, "vab", sline), bptr_ty);
    }
    return eff;
}

/* Classify whole-array aliasing between two loop base pointers across ALL iterations.
 * Unlike single-element pir_alias_query(base_a, elem_bytes, base_b, elem_bytes) — which
 * wrongly returns NO for `buf + 4` vs `buf` when checking only i=0 — this decomposes to
 * the underlying base object so inlined overlapping slices (e.g. dst = buf + 1, src = buf)
 * are never mis-vectorized! */
static LoopVecAlias classify_loop_pair(const PirFunction *fn,
                                       const MemAccessDesc *a,
                                       const MemAccessDesc *b,
                                       uint32_t elem_bytes, uint8_t ptr_bytes) {
    if (op_same_base(a->base, b->base)) {
        if (mem_desc_same_row(a, b)) {
            return (a->delta == b->delta) ? LV_ALIAS_EXACT_SAME : LV_ALIAS_DIFF_OFF;
        }
        return LV_ALIAS_MAY;
    }
    PirPtrInfo pa = pir_alias_decompose(fn, a->base, ptr_bytes);
    PirPtrInfo pb = pir_alias_decompose(fn, b->base, ptr_bytes);
    bool same_obj = (pa.kind != PIR_PTR_UNKNOWN && pa.kind == pb.kind) &&
                    ((pa.kind == PIR_PTR_GLOBAL)
                     ? (pa.global_name && pb.global_name && strcmp(pa.global_name, pb.global_name) == 0)
                     : (pa.obj_id == pb.obj_id));
    if (same_obj) {
        if (!a->has_row_off && !b->has_row_off && pa.has_offset && pb.has_offset) {
            int64_t eb = (int64_t)elem_bytes;
            if (a->delta > INT64_MAX / eb || a->delta < INT64_MIN / eb ||
                b->delta > INT64_MAX / eb || b->delta < INT64_MIN / eb) {
                return LV_ALIAS_MAY;
            }
            int64_t da = a->delta * eb;
            int64_t db = b->delta * eb;
            if ((da > 0 && pa.offset > INT64_MAX - da) || (da < 0 && pa.offset < INT64_MIN - da) ||
                (db > 0 && pb.offset > INT64_MAX - db) || (db < 0 && pb.offset < INT64_MIN - db)) {
                return LV_ALIAS_MAY;
            }
            int64_t oa = pa.offset + da;
            int64_t ob = pb.offset + db;
            if (oa == ob) return LV_ALIAS_EXACT_SAME;
            uint64_t dist = (oa > ob) ? ((uint64_t)oa - (uint64_t)ob) : ((uint64_t)ob - (uint64_t)oa);
            /* Distance < 2 elements is guaranteed to overlap in any vectorized loop;
             * larger offsets (e.g. disjoint array fields in one struct) use runtime guard. */
            if (dist < (uint64_t)elem_bytes * 2u) return LV_ALIAS_DIFF_OFF;
            return LV_ALIAS_MAY;
        }
        return LV_ALIAS_MAY;
    }
    if ((pa.kind == PIR_PTR_ALLOCA && pb.kind == PIR_PTR_ALLOCA) ||
        (pa.kind == PIR_PTR_ALLOCA && pb.kind == PIR_PTR_GLOBAL) ||
        (pa.kind == PIR_PTR_GLOBAL && pb.kind == PIR_PTR_ALLOCA) ||
        (pa.kind == PIR_PTR_GLOBAL && pb.kind == PIR_PTR_GLOBAL) ||
        (pa.kind == PIR_PTR_PARAM_NOALIAS && pb.kind != PIR_PTR_UNKNOWN) ||
        (pb.kind == PIR_PTR_PARAM_NOALIAS && pa.kind != PIR_PTR_UNKNOWN)) {
        return LV_ALIAS_NONE;
    }
    return LV_ALIAS_MAY;
}

static bool check_no_external_uses(const PirFunction *fn, PirBlockId body_bid, const bool *in_body) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == body_bid) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < fn->values.len &&
                    in_body[ins->operands[k].u.val]) {
                    return false;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL &&
                        bt->args[k].u.val < fn->values.len &&
                        in_body[bt->args[k].u.val]) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static PirValueId get_or_emit_splat(PirModule *mod, PirFunction *fn, PirBlockId pre_bid,
                                    SplatEntry *splats, uint32_t *nsplats, uint32_t max_splats,
                                    PirOperand scalar_op, PirType vec_ty, uint32_t sline) {
    for (uint32_t i = 0u; i < *nsplats; ++i) {
        if (pir_type_eq(splats[i].vec_ty, vec_ty) &&
            splats[i].scalar_op.kind == scalar_op.kind) {
            bool eq = false;
            if (scalar_op.kind == PIR_OPER_VAL) eq = (splats[i].scalar_op.u.val == scalar_op.u.val);
            else if (scalar_op.kind == PIR_OPER_IMM_INT) {
                eq = (splats[i].scalar_op.u.imm_int.lo == scalar_op.u.imm_int.lo &&
                      splats[i].scalar_op.u.imm_int.is_negative == scalar_op.u.imm_int.is_negative);
            } else if (scalar_op.kind == PIR_OPER_IMM_FLOAT) {
                eq = (splats[i].scalar_op.u.imm_float.bits == scalar_op.u.imm_float.bits);
            }
            if (eq) return splats[i].splat_val;
        }
    }
    PirValueId sv = pir_fn_new_val(mod, fn, "vsplat", vec_ty, pre_bid, PIR_INVALID_ID, 0u);
    PirInst sp = pir_make_inst(PIR_OP_SPLAT, vec_ty, sline, 0u);
    sp.operands = pir_alloc_ops(mod, 1u);
    sp.operands[0] = scalar_op;
    sp.operand_count = 1u;
    sp.results[0] = sv;
    pir_fn_append_inst(fn, &fn->blocks.data[pre_bid].insts, sp);
    if (*nsplats < max_splats) {
        splats[*nsplats].scalar_op = scalar_op;
        splats[*nsplats].vec_ty    = vec_ty;
        splats[*nsplats].splat_val = sv;
        (*nsplats)++;
    }
    return sv;
}

static bool try_vectorize_loop(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                               const PirCfg *cfg, const PirLoop *loop) {
    if (loop->blocks.len != 2u) return false;
    PirBlockId hdr_bid  = loop->header;
    PirBlockId body_bid = (loop->blocks.data[0] == hdr_bid) ? loop->blocks.data[1] : loop->blocks.data[0];

    const PirBlock *hdr  = &fn->blocks.data[hdr_bid];
    const PirBlock *body = &fn->blocks.data[body_bid];

    /* Header must have 1 IV param (i32 or i64), 2 preds (1 outside + body), and 2 insts (cmp + br). */
    if (hdr->params.len != 1u || hdr->insts.len != 2u) return false;
    if (cfg->preds[hdr_bid].len != 2u) return false;
    if (body->params.len != 0u || body->insts.len < 3u || cfg->preds[body_bid].len != 1u ||
        cfg->preds[body_bid].data[0] != hdr_bid) return false;

    PirBlockId entry_pred = (cfg->preds[hdr_bid].data[0] == body_bid)
                            ? cfg->preds[hdr_bid].data[1]
                            : cfg->preds[hdr_bid].data[0];
    if (entry_pred == body_bid || loop->in_loop[entry_pred]) return false;

    /* Entry predecessor must jump cleanly to header (single target or br whose target matches). */
    const PirBlock *ep_blk = &fn->blocks.data[entry_pred];
    if (ep_blk->insts.len == 0u) return false;
    PirInstId ep_term_id = ep_blk->insts.data[ep_blk->insts.len - 1u];
    const PirInst *ep_term = &fn->insts.data[ep_term_id];
    if (ep_term->op != PIR_OP_JMP || ep_term->targets[0].target != hdr_bid ||
        ep_term->targets[0].arg_count != 1u) return false;
    PirOperand iv_init = ep_term->targets[0].args[0];

    PirValueId iv = hdr->params.data[0];
    PirType iv_ty = fn->values.data[iv].type;
    if (iv_ty.kind != PIR_TYPE_SCALAR ||
        (iv_ty.u.scalar != PIR_SCALAR_I64 && iv_ty.u.scalar != PIR_SCALAR_I32)) return false;

    /* Match header: cmp_lt/le_s/u %iv, %limit; br %c, .body, .exit (or mirrored cmp_ge/gt_s/u). */
    const PirInst *hcmp = &fn->insts.data[hdr->insts.data[0]];
    const PirInst *hbr  = &fn->insts.data[hdr->insts.data[1]];
    if (hbr->op != PIR_OP_BR || hbr->operands[0].kind != PIR_OPER_VAL ||
        hbr->operands[0].u.val != hcmp->results[0]) return false;

    bool is_signed    = false;
    bool is_inclusive = false;
    PirOperand limit_op;
    PirBlockId exit_bid = PIR_INVALID_ID;
    if ((hcmp->op == PIR_OP_CMP_LT_S || hcmp->op == PIR_OP_CMP_LT_U) &&
        hcmp->operands[0].kind == PIR_OPER_VAL && hcmp->operands[0].u.val == iv &&
        hbr->targets[0].target == body_bid && hbr->targets[0].arg_count == 0u) {
        is_signed    = (hcmp->op == PIR_OP_CMP_LT_S);
        is_inclusive = false;
        limit_op     = hcmp->operands[1];
        exit_bid     = hbr->targets[1].target;
    } else if ((hcmp->op == PIR_OP_CMP_GE_S || hcmp->op == PIR_OP_CMP_GE_U) &&
               hcmp->operands[0].kind == PIR_OPER_VAL && hcmp->operands[0].u.val == iv &&
               hbr->targets[1].target == body_bid && hbr->targets[1].arg_count == 0u) {
        is_signed    = (hcmp->op == PIR_OP_CMP_GE_S);
        is_inclusive = false;
        limit_op     = hcmp->operands[1];
        exit_bid     = hbr->targets[0].target;
    } else if ((hcmp->op == PIR_OP_CMP_LE_S || hcmp->op == PIR_OP_CMP_LE_U) &&
               hcmp->operands[0].kind == PIR_OPER_VAL && hcmp->operands[0].u.val == iv &&
               hbr->targets[0].target == body_bid && hbr->targets[0].arg_count == 0u) {
        is_signed    = (hcmp->op == PIR_OP_CMP_LE_S);
        is_inclusive = true;
        limit_op     = hcmp->operands[1];
        exit_bid     = hbr->targets[1].target;
    } else if ((hcmp->op == PIR_OP_CMP_GT_S || hcmp->op == PIR_OP_CMP_GT_U) &&
               hcmp->operands[0].kind == PIR_OPER_VAL && hcmp->operands[0].u.val == iv &&
               hbr->targets[1].target == body_bid && hbr->targets[1].arg_count == 0u) {
        is_signed    = (hcmp->op == PIR_OP_CMP_GT_S);
        is_inclusive = true;
        limit_op     = hcmp->operands[1];
        exit_bid     = hbr->targets[0].target;
    } else {
        return false;
    }
    if (exit_bid == PIR_INVALID_ID || loop->in_loop[exit_bid]) return false;
    if (!operand_outside_loop(fn, loop, limit_op)) return false;

    /* Body terminator must be `jmp .header(%iv_next)` where `%iv_next = add %iv, 1`. */
    const PirInst *bterm = &fn->insts.data[body->insts.data[body->insts.len - 1u]];
    if (bterm->op != PIR_OP_JMP || bterm->targets[0].target != hdr_bid ||
        bterm->targets[0].arg_count != 1u || bterm->targets[0].args[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId iv_next = bterm->targets[0].args[0].u.val;
    if (iv_next >= fn->values.len || fn->values.data[iv_next].def_block != body_bid ||
        fn->values.data[iv_next].def_inst == PIR_INVALID_ID) return false;
    PirInstId iv_step_id = fn->values.data[iv_next].def_inst;
    const PirInst *step_ins = &fn->insts.data[iv_step_id];
    if (step_ins->op != PIR_OP_ADD || (step_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint64_t step_c = 0u;
    bool step_ok = (step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
                    op_is_imm_u64(step_ins->operands[1], &step_c) && step_c == 1u) ||
                   (step_ins->operands[1].kind == PIR_OPER_VAL && step_ins->operands[1].u.val == iv &&
                    op_is_imm_u64(step_ins->operands[0], &step_c) && step_c == 1u);
    if (!step_ok) return false;

    /* Analyze all body instructions. */
    uint32_t nb = body->insts.len - 1u; /* excluding terminator */
    if (nb > 64u) return false; /* keep codegen tight & predictable */

    uint32_t elem_bytes = 0u, vf = 0u;
    uint32_t store_cnt = 0u, load_cnt = 0u;
    MemAccessDesc store_descs[16];
    MemAccessDesc load_descs[16];
    bool    has_narrow_delta = false;
    int64_t min_narrow_delta = 0;
    int64_t max_narrow_delta = 0;

    BodyInstInfo *binfo = (BodyInstInfo *)calloc(nb, sizeof(BodyInstInfo));
    bool *in_body_val   = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    bool *is_addr_inst  = (bool *)calloc(fn->insts.len + 1u, sizeof(bool));
    bool *is_vec_val    = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    bool *is_inv_val    = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    PirOperand inv_load_ptrs[8];
    uint32_t   inv_load_cnt = 0u;
    if (!binfo || !in_body_val || !is_addr_inst || !is_vec_val || !is_inv_val) abort();

    bool legal = true;

    /* Pass 1: Identify loads/stores, uniform element byte size, and unit-stride address chains. */
    for (uint32_t j = 0u; j < nb; ++j) {
        PirInstId iid = body->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < fn->values.len) {
            if (iid != iv_step_id) in_body_val[ins->results[0]] = true;
        }
        if (ins->results[1] != PIR_INVALID_ID) { legal = false; break; }

        if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) {
            if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) { legal = false; break; }
            uint32_t eb = 0u, lvf = 0u;
            if (!is_vectorizable_elem_type(ins->ty, &eb, &lvf)) { legal = false; break; }
            PirOperand pop = (ins->op == PIR_OP_LOAD) ? ins->operands[0] : ins->operands[1];
            PirOperand base, row_off;
            bool has_row_off = false;
            int64_t delta = 0;
            bool narrow_shift = false;
            PirInstId pa_id, off1, off2, off3, off4;
            if (ins->op == PIR_OP_LOAD && operand_outside_loop(fn, loop, pop)) {
                /* Loop-invariant load: hoist into guarded vpre_bid if disjoint from all loop stores. */
                if (inv_load_cnt >= 8u) { legal = false; break; }
                inv_load_ptrs[inv_load_cnt++] = pop;
                binfo[j].is_inv_hoist = true;
                continue;
            }
            if (elem_bytes == 0u) {
                elem_bytes = eb; vf = lvf;
            } else if (elem_bytes != eb) {
                legal = false; break;
            }
            if (!match_unit_stride_ptr(mod, fn, loop, body_bid, iv, is_signed, elem_bytes, pop,
                                       &base, &row_off, &has_row_off, &delta, &narrow_shift,
                                       &pa_id, &off1, &off2, &off3, &off4)) {
                legal = false; break;
            }
            if (narrow_shift && delta != 0) {
                has_narrow_delta = true;
                if (delta < min_narrow_delta) min_narrow_delta = delta;
                if (delta > max_narrow_delta) max_narrow_delta = delta;
            }
            is_addr_inst[pa_id] = true;
            if (off1 != PIR_INVALID_ID) is_addr_inst[off1] = true;
            if (off2 != PIR_INVALID_ID) is_addr_inst[off2] = true;
            if (off3 != PIR_INVALID_ID) is_addr_inst[off3] = true;
            if (off4 != PIR_INVALID_ID) is_addr_inst[off4] = true;
            binfo[j].is_vec_op   = true;
            binfo[j].mem_base    = base;
            binfo[j].mem_row_off = row_off;
            binfo[j].has_row_off = has_row_off;
            binfo[j].mem_delta   = delta;
            if (ins->op == PIR_OP_STORE) {
                if (store_cnt >= 16u) { legal = false; break; }
                store_descs[store_cnt].base        = base;
                store_descs[store_cnt].row_off     = row_off;
                store_descs[store_cnt].has_row_off = has_row_off;
                store_descs[store_cnt].delta       = delta;
                store_cnt++;
            } else {
                if (load_cnt >= 16u) { legal = false; break; }
                load_descs[load_cnt].base        = base;
                load_descs[load_cnt].row_off     = row_off;
                load_descs[load_cnt].has_row_off = has_row_off;
                load_descs[load_cnt].delta       = delta;
                load_cnt++;
            }
        }
    }

    if (!legal || store_cnt == 0u || elem_bytes == 0u) goto cleanup;

    /* Pass 2: Static alias safety check (disjoint bases, exact same-index RMW, or runtime overlap guard). */
    for (uint32_t k = 0u; k < inv_load_cnt && legal; ++k) {
        MemAccessDesc inv_d;
        memset(&inv_d, 0, sizeof(inv_d));
        inv_d.base = inv_load_ptrs[k];
        for (uint32_t si = 0u; si < store_cnt; ++si) {
            if (classify_loop_pair(fn, &store_descs[si], &inv_d,
                                   elem_bytes, target->ptr_bytes) != LV_ALIAS_NONE) {
                legal = false;
                break;
            }
        }
    }
    if (!legal) goto cleanup;

    MayAliasPair may_pairs[8];
    uint32_t     may_pair_cnt = 0u;

    for (uint32_t si = 0u; si < store_cnt && legal; ++si) {
        for (uint32_t sj = si + 1u; sj < store_cnt; ++sj) {
            LoopVecAlias al = classify_loop_pair(fn, &store_descs[si], &store_descs[sj],
                                                 elem_bytes, target->ptr_bytes);
            if (al == LV_ALIAS_DIFF_OFF ||
                (al == LV_ALIAS_MAY && !lv_add_may_pair(mod, fn, target, may_pairs, &may_pair_cnt,
                                                        &store_descs[si], &store_descs[sj], false))) {
                legal = false; break;
            }
        }
        for (uint32_t li = 0u; li < load_cnt && legal; ++li) {
            LoopVecAlias al = classify_loop_pair(fn, &store_descs[si], &load_descs[li],
                                                 elem_bytes, target->ptr_bytes);
            if (al == LV_ALIAS_DIFF_OFF ||
                (al == LV_ALIAS_MAY && !lv_add_may_pair(mod, fn, target, may_pairs, &may_pair_cnt,
                                                        &store_descs[si], &load_descs[li], store_cnt == 1u))) {
                legal = false; break;
            }
        }
    }
    if (!legal) goto cleanup;

    /* Pass 3: Verify every body instruction is either addr-calc, iv-step, hoisted-inv, or vectorizable lane op. */
    for (uint32_t j = 0u; j < nb && legal; ++j) {
        PirInstId iid = body->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (iid == iv_step_id) {
            binfo[j].is_iv_step = true;
            continue;
        }
        if (is_addr_inst[iid]) {
            binfo[j].is_mem_addr = true;
            continue;
        }
        if (binfo[j].is_inv_hoist) {
            is_inv_val[ins->results[0]] = true;
            continue;
        }
        if (ins->op == PIR_OP_LOAD) {
            is_vec_val[ins->results[0]] = true;
            continue;
        }
        if (ins->op == PIR_OP_STORE) {
            PirOperand sv = ins->operands[0];
            if (sv.kind == PIR_OPER_VAL && !operand_outside_loop(fn, loop, sv) &&
                !is_vec_val[sv.u.val] && !is_inv_val[sv.u.val]) {
                legal = false;
            }
            continue;
        }
        /* Pure scalar instruction whose operands are all loop-invariant or hoisted-invariant -> hoist to vpre! */
        if (ins->results[0] != PIR_INVALID_ID &&
            (pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) != 0u) {
            bool all_inv = true;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                PirOperand op = ins->operands[k];
                if (op.kind == PIR_OPER_VAL && !operand_outside_loop(fn, loop, op) && !is_inv_val[op.u.val]) {
                    all_inv = false;
                    break;
                }
            }
            if (all_inv) {
                binfo[j].is_inv_hoist = true;
                is_inv_val[ins->results[0]] = true;
                continue;
            }
        }
        if (!is_vectorizable_lane_op(ins, elem_bytes)) {
            legal = false; break;
        }
        /* All operands must be either vectorized body values or loop-invariant / hoisted-invariant scalars! */
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            PirOperand op = ins->operands[k];
            if (ins->op == PIR_OP_SELECT && k == 0u) {
                /* Condition must be a vectorized comparison mask from body */
                if (op.kind != PIR_OPER_VAL || !is_vec_val[op.u.val]) { legal = false; break; }
            } else if (op.kind == PIR_OPER_VAL) {
                if (!operand_outside_loop(fn, loop, op) && !is_vec_val[op.u.val] && !is_inv_val[op.u.val]) {
                    legal = false; break;
                }
            }
        }
        if (legal) {
            binfo[j].is_vec_op = true;
            is_vec_val[ins->results[0]] = true;
        }
    }
    if (!legal) goto cleanup;

    /* Pass 4: No value defined in body (except iv_next on backedge) may escape the loop. */
    if (!check_no_external_uses(fn, body_bid, in_body_val)) goto cleanup;

    /* =====================================================================
     * Transformation: Emit guard -> vec_pre -> vec_hdr -> vec_body (2x/4x unrolled)
     *                 and fall through to original scalar header(.header(%viv))!
     * ===================================================================== */
    {
        /* Target-register-budget aware interleave/unroll factor to avoid SIMD register spills. */
        uint32_t avail_vregs = (target->arch == PIR_ARCH_ARM64) ? 24u
                             : (target->arch == PIR_ARCH_X86_64) ? 14u : 12u;
        uint32_t est_vregs   = (load_cnt > 0u ? load_cnt : 1u) + 1u;
        bool fits_4x_regs    = (4u * est_vregs + 2u <= avail_vregs);
        const uint32_t unroll = (fits_4x_regs &&
                                 ((vf >= 4u && nb <= 20u) ||
                                  (vf == 2u && nb <= 14u && load_cnt <= 3u && store_cnt <= 2u)))
                                ? 4u : 2u;
        const uint32_t step   = vf * unroll; /* 64 for i8, 32 for i16, 16 for f32/i32, 8 or 4 for f64/i64 */
        /* Skip emitting dead vector guards when constant trip count is provably < step. */
        {
            uint64_t c_init = 0u, c_lim = 0u;
            if (pir_op_const_int(fn, iv_init, &c_init) && pir_op_const_int(fn, limit_op, &c_lim)) {
                int64_t si = (iv_ty.u.scalar == PIR_SCALAR_I32) ? (int64_t)(int32_t)c_init : (int64_t)c_init;
                int64_t sl = (iv_ty.u.scalar == PIR_SCALAR_I32) ? (int64_t)(int32_t)c_lim  : (int64_t)c_lim;
                uint64_t trips = 0u;
                bool overflow = false;
                if (is_signed) {
                    if (sl > si || (is_inclusive && sl == si)) {
                        uint64_t diff = (uint64_t)sl - (uint64_t)si;
                        if (is_inclusive && diff == UINT64_MAX) overflow = true;
                        else trips = diff + (is_inclusive ? 1u : 0u);
                    }
                } else {
                    uint64_t ui = (iv_ty.u.scalar == PIR_SCALAR_I32) ? (c_init & 0xFFFFFFFFULL) : c_init;
                    uint64_t ul = (iv_ty.u.scalar == PIR_SCALAR_I32) ? (c_lim & 0xFFFFFFFFULL) : c_lim;
                    if (ul > ui || (is_inclusive && ul == ui)) {
                        uint64_t diff = ul - ui;
                        if (is_inclusive && diff == UINT64_MAX) overflow = true;
                        else trips = diff + (is_inclusive ? 1u : 0u);
                    }
                }
                if (!overflow && trips < (uint64_t)step) goto cleanup;
            }
        }
        const uint32_t shift_amt = (elem_bytes == 1u) ? 0u
                                 : (elem_bytes == 2u) ? 1u
                                 : (elem_bytes == 4u) ? 2u : 3u;
        const uint32_t vec_bytes = vf * elem_bytes; /* 16 bytes */
        uint32_t sline = hdr->src_line;

        PirBlockId guard_bid = pir_fn_new_block(mod, fn, "vguard", sline);
        PirBlockId vpre_bid  = pir_fn_new_block(mod, fn, "vpre",   sline);
        PirBlockId vhdr_bid  = pir_fn_new_block(mod, fn, "vhdr",   sline);
        PirBlockId vbody_bid = pir_fn_new_block(mod, fn, "vbody",  sline);

        /* Redirect entry_pred's jump from hdr_bid -> guard_bid (0 args). */
        fn->insts.data[ep_term_id].targets[0].target    = guard_bid;
        fn->insts.data[ep_term_id].targets[0].args      = NULL;
        fn->insts.data[ep_term_id].targets[0].arg_count = 0u;

        /* Guard block: normalize inclusive limit to exclusive `excl_limit = limit + 1` (guarded
         * against MAX_VAL overflow), then check (iv_init < excl_limit) && ((unsigned)(excl_limit - iv_init) >= step). */
        PirType i8_ty  = pir_type_scalar(PIR_SCALAR_I8);
        PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);

        PirOperand excl_limit = limit_op;
        PirValueId c_ok = PIR_INVALID_ID;

        if (is_inclusive) {
            uint64_t max_val = 0u;
            if (iv_ty.u.scalar == PIR_SCALAR_I32) {
                max_val = is_signed ? 0x7FFFFFFFu : 0xFFFFFFFFu;
            } else {
                max_val = is_signed ? 0x7FFFFFFFFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
            }
            PirValueId c_max = pir_fn_new_val(mod, fn, "vg_max", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst i_max = pir_make_inst(is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U, iv_ty, sline, 0u);
            i_max.operands = pir_alloc_ops(mod, 2u);
            i_max.operands[0] = limit_op;
            i_max.operands[1] = pir_op_imm_i(max_val, false, iv_ty);
            i_max.operand_count = 2u;
            i_max.results[0] = c_max;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_max);

            PirValueId elim_v = pir_fn_new_val(mod, fn, "vg_elim", iv_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst i_elim = pir_make_inst(PIR_OP_ADD, iv_ty, sline, 0u);
            i_elim.flags = PIR_FLAG_WRAP;
            i_elim.operands = pir_alloc_ops(mod, 2u);
            i_elim.operands[0] = limit_op;
            i_elim.operands[1] = pir_op_imm_i(1u, false, iv_ty);
            i_elim.operand_count = 2u;
            i_elim.results[0] = elim_v;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_elim);

            excl_limit = pir_op_val(elim_v, iv_ty);
            c_ok = c_max;
        }

        PirValueId c_lt = pir_fn_new_val(mod, fn, "vg_lt", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_lt = pir_make_inst(is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U, iv_ty, sline, 0u);
        i_lt.operands = pir_alloc_ops(mod, 2u);
        i_lt.operands[0] = iv_init;
        i_lt.operands[1] = excl_limit;
        i_lt.operand_count = 2u;
        i_lt.results[0] = c_lt;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_lt);

        PirValueId v_diff = pir_fn_new_val(mod, fn, "vg_diff", iv_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_diff = pir_make_inst(PIR_OP_SUB, iv_ty, sline, 0u);
        i_diff.flags = PIR_FLAG_WRAP;
        i_diff.operands = pir_alloc_ops(mod, 2u);
        i_diff.operands[0] = excl_limit;
        i_diff.operands[1] = iv_init;
        i_diff.operand_count = 2u;
        i_diff.results[0] = v_diff;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_diff);

        PirValueId c_ge = pir_fn_new_val(mod, fn, "vg_ge", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_ge = pir_make_inst(PIR_OP_CMP_GE_U, iv_ty, sline, 0u);
        i_ge.operands = pir_alloc_ops(mod, 2u);
        i_ge.operands[0] = pir_op_val(v_diff, iv_ty);
        i_ge.operands[1] = pir_op_imm_i((uint64_t)step, false, iv_ty);
        i_ge.operand_count = 2u;
        i_ge.results[0] = c_ge;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_ge);

        PirValueId c_ok0 = pir_fn_new_val(mod, fn, "vg_ok", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_ok = pir_make_inst(PIR_OP_AND, i8_ty, sline, 0u);
        i_ok.operands = pir_alloc_ops(mod, 2u);
        i_ok.operands[0] = pir_op_val(c_lt, i8_ty);
        i_ok.operands[1] = pir_op_val(c_ge, i8_ty);
        i_ok.operand_count = 2u;
        i_ok.results[0] = c_ok0;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_ok);

        if (c_ok != PIR_INVALID_ID) {
            PirValueId c_and = pir_fn_new_val(mod, fn, "vg_oka", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst i_and = pir_make_inst(PIR_OP_AND, i8_ty, sline, 0u);
            i_and.operands = pir_alloc_ops(mod, 2u);
            i_and.operands[0] = pir_op_val(c_ok, i8_ty);
            i_and.operands[1] = pir_op_val(c_ok0, i8_ty);
            i_and.operand_count = 2u;
            i_and.results[0] = c_and;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_and);
            c_ok = c_and;
        } else {
            c_ok = c_ok0;
        }

        /* Guard against i32 wraparound when `sext(iv + delta)` was hoisted across an i32 shift. */
        if (has_narrow_delta && iv_ty.u.scalar == PIR_SCALAR_I32) {
            if (min_narrow_delta < 0) {
                uint64_t lo_bound = is_signed
                    ? (uint64_t)(-(int64_t)0x80000000LL - min_narrow_delta) /* INT32_MIN + |d| */
                    : (uint64_t)(-min_narrow_delta);
                bool lo_neg = is_signed && ((int64_t)(-2147483648LL - min_narrow_delta) < 0);
                uint64_t lo_mag = lo_neg ? (uint64_t)(2147483648LL + min_narrow_delta) : lo_bound;
                PirValueId c_dlo = pir_fn_new_val(mod, fn, "vg_dlo", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
                PirInst i_dlo = pir_make_inst(is_signed ? PIR_OP_CMP_GE_S : PIR_OP_CMP_GE_U, iv_ty, sline, 0u);
                i_dlo.operands = pir_alloc_ops(mod, 2u);
                i_dlo.operands[0] = iv_init;
                i_dlo.operands[1] = pir_op_imm_i(lo_mag, lo_neg, iv_ty);
                i_dlo.operand_count = 2u;
                i_dlo.results[0] = c_dlo;
                pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_dlo);

                PirValueId c_n = pir_fn_new_val(mod, fn, "vg_okd", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
                PirInst i_n = pir_make_inst(PIR_OP_AND, i8_ty, sline, 0u);
                i_n.operands = pir_alloc_ops(mod, 2u);
                i_n.operands[0] = pir_op_val(c_ok, i8_ty);
                i_n.operands[1] = pir_op_val(c_dlo, i8_ty);
                i_n.operand_count = 2u;
                i_n.results[0] = c_n;
                pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_n);
                c_ok = c_n;
            }
            if (max_narrow_delta > 0) {
                uint64_t hi_bound = (is_signed ? 0x7FFFFFFFu : 0xFFFFFFFFu) - (uint64_t)max_narrow_delta + 1u;
                PirValueId c_dhi = pir_fn_new_val(mod, fn, "vg_dhi", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
                PirInst i_dhi = pir_make_inst(is_signed ? PIR_OP_CMP_LE_S : PIR_OP_CMP_LE_U, iv_ty, sline, 0u);
                i_dhi.operands = pir_alloc_ops(mod, 2u);
                i_dhi.operands[0] = excl_limit;
                i_dhi.operands[1] = pir_op_imm_i(hi_bound, false, iv_ty);
                i_dhi.operand_count = 2u;
                i_dhi.results[0] = c_dhi;
                pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_dhi);

                PirValueId c_n = pir_fn_new_val(mod, fn, "vg_okh", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
                PirInst i_n = pir_make_inst(PIR_OP_AND, i8_ty, sline, 0u);
                i_n.operands = pir_alloc_ops(mod, 2u);
                i_n.operands[0] = pir_op_val(c_ok, i8_ty);
                i_n.operands[1] = pir_op_val(c_dhi, i8_ty);
                i_n.operand_count = 2u;
                i_n.results[0] = c_n;
                pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_n);
                c_ok = c_n;
            }
        }


        /* Runtime non-overlap guard for may-alias pointer pairs:
         * [a, a+L) and [b, b+L) are disjoint (even across wrap) iff (a-b) >=_u L && (b-a) >=_u L
         * (plus a == b for single-store exact same-index RMW). */
        if (may_pair_cnt > 0u) {
            PirType ptr0_ty = pir_type_scalar(PIR_SCALAR_PTR);
            PirOperand diff64 = pir_op_val(v_diff, iv_ty);
            if (iv_ty.u.scalar == PIR_SCALAR_I32) {
                diff64 = pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_ZEXT, i64_ty, i64_ty, diff64, "vg_d64", sline), i64_ty);
            } else {
                PirValueId c_sz = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LT_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                              diff64, pir_op_imm_i(UINT64_C(1) << 58u, false, i64_ty), "vg_sz", sline);
                c_ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                   pir_op_val(c_ok, i8_ty), pir_op_val(c_sz, i8_ty), "vg_oks", sline);
            }
            PirOperand sh_op = pir_op_imm_i((uint64_t)shift_amt, false, i64_ty);
            PirOperand len_bytes = (shift_amt > 0u)
                ? pir_op_val(lv_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_MASK, diff64, sh_op, "vg_lb", sline), i64_ty)
                : diff64;
            PirOperand init64 = (iv_ty.u.scalar == PIR_SCALAR_I32)
                ? pir_op_val(lv_emit_un(mod, fn, guard_bid, is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT, i64_ty, i64_ty, iv_init, "vg_i64", sline), i64_ty)
                : iv_init;
            PirOperand init_bytes = (shift_amt > 0u)
                ? pir_op_val(lv_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_MASK, init64, sh_op, "vg_ib", sline), i64_ty)
                : init64;
            for (uint32_t m = 0u; m < may_pair_cnt; ++m) {
                PirOperand ea = emit_vec_eff_base(mod, fn, guard_bid, &may_pairs[m].a, elem_bytes, shift_amt, sline);
                PirOperand eb = emit_vec_eff_base(mod, fn, guard_bid, &may_pairs[m].b, elem_bytes, shift_amt, sline);
                PirValueId pa_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_PTR_ADD, i64_ty, ptr0_ty, PIR_FLAG_NONE, ea, init_bytes, "vg_pa", sline);
                PirValueId pb_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_PTR_ADD, i64_ty, ptr0_ty, PIR_FLAG_NONE, eb, init_bytes, "vg_pb", sline);
                PirOperand ai = pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty, pir_op_val(pa_v, ptr0_ty), "vg_ai", sline), i64_ty);
                PirOperand bi_op = pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty, pir_op_val(pb_v, ptr0_ty), "vg_bi", sline), i64_ty);
                PirValueId d1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_WRAP, ai, bi_op, "vg_d1", sline);
                PirValueId d2 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_WRAP, bi_op, ai, "vg_d2", sline);
                PirValueId ok1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(d1, i64_ty), len_bytes, "vg_a1", sline);
                PirValueId ok2 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(d2, i64_ty), len_bytes, "vg_a2", sline);
                PirValueId pair_ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(ok1, i8_ty), pir_op_val(ok2, i8_ty), "vg_aa", sline);
                if (may_pairs[m].allow_equal) {
                    PirValueId eq_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_EQ, i64_ty, i8_ty, PIR_FLAG_NONE, ai, bi_op, "vg_eq", sline);
                    pair_ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_OR, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(pair_ok, i8_ty), pir_op_val(eq_v, i8_ty), "vg_ao", sline);
                }
                c_ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(c_ok, i8_ty), pir_op_val(pair_ok, i8_ty), "vg_oka", sline);
            }
        }

        PirInst gbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        gbr.operands = pir_alloc_ops(mod, 1u);
        gbr.operands[0] = pir_op_val(c_ok, i8_ty);
        gbr.operand_count = 1u;
        gbr.targets[0].target    = vpre_bid;
        gbr.targets[0].arg_count = 0u;
        gbr.targets[1].target    = hdr_bid;
        gbr.targets[1].args      = pir_alloc_ops(mod, 1u);
        gbr.targets[1].args[0]   = iv_init;
        gbr.targets[1].arg_count = 1u;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gbr);

        /* Preheader: compute vlimit = excl_limit - (step - 1) and splat loop-invariant operands. */
        PirValueId vlimit = pir_fn_new_val(mod, fn, "vlim", iv_ty, vpre_bid, PIR_INVALID_ID, 0u);
        PirInst i_vlim = pir_make_inst(PIR_OP_SUB, iv_ty, sline, 0u);
        i_vlim.flags = PIR_FLAG_WRAP;
        i_vlim.operands = pir_alloc_ops(mod, 2u);
        i_vlim.operands[0] = excl_limit;
        i_vlim.operands[1] = pir_op_imm_i((uint64_t)(step - 1u), false, iv_ty);
        i_vlim.operand_count = 2u;
        i_vlim.results[0] = vlimit;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, i_vlim);

        /* Pre-emit splats into vpre_bid, and save vec value mappings per unroll lane. */
        SplatEntry splats[32];
        uint32_t nsplats = 0u;

        /* Vector header: .vhdr(%viv: iv_ty): %vc = cmp_ge_s/u %viv, %vlim; br %vc, .hdr(%viv), .vbody
         * (putting .vbody as the false target makes it the zero-branch fallthrough!). */
        PirValueId viv = pir_fn_new_val(mod, fn, "viv", iv_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, viv);

        PirValueId vcond = pir_fn_new_val(mod, fn, "vcmp", i8_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PirInst i_vcmp = pir_make_inst(is_signed ? PIR_OP_CMP_GE_S : PIR_OP_CMP_GE_U, iv_ty, sline, 0u);
        i_vcmp.operands = pir_alloc_ops(mod, 2u);
        i_vcmp.operands[0] = pir_op_val(viv, iv_ty);
        i_vcmp.operands[1] = pir_op_val(vlimit, iv_ty);
        i_vcmp.operand_count = 2u;
        i_vcmp.results[0] = vcond;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, i_vcmp);

        PirInst vbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        vbr.operands = pir_alloc_ops(mod, 1u);
        vbr.operands[0] = pir_op_val(vcond, i8_ty);
        vbr.operand_count = 1u;
        vbr.targets[0].target    = hdr_bid;
        vbr.targets[0].args      = pir_alloc_ops(mod, 1u);
        vbr.targets[0].args[0]   = pir_op_val(viv, iv_ty);
        vbr.targets[0].arg_count = 1u;
        vbr.targets[1].target    = vbody_bid;
        vbr.targets[1].arg_count = 0u;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, vbr);

        /* Vector body: compute byte offset = (i64)viv << shift_amt. */
        PirValueId viv64 = viv;
        if (iv_ty.u.scalar == PIR_SCALAR_I32) {
            viv64 = pir_fn_new_val(mod, fn, "viv64", i64_ty, vbody_bid, PIR_INVALID_ID, 0u);
            PirInst ext = pir_make_inst(is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT, i64_ty, sline, 0u);
            ext.operands = pir_alloc_ops(mod, 1u);
            ext.operands[0] = pir_op_val(viv, iv_ty);
            ext.operand_count = 1u;
            ext.results[0] = viv64;
            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ext);
        }

        PirValueId voff = viv64;
        if (shift_amt > 0u) {
            voff = pir_fn_new_val(mod, fn, "voff", i64_ty, vbody_bid, PIR_INVALID_ID, 0u);
            PirInst i_off = pir_make_inst(PIR_OP_SHL, i64_ty, sline, 0u);
            i_off.flags = PIR_FLAG_MASK;
            i_off.operands = pir_alloc_ops(mod, 2u);
            i_off.operands[0] = pir_op_val(viv64, i64_ty);
            i_off.operands[1] = pir_op_imm_i((uint64_t)shift_amt, false, i64_ty);
            i_off.operand_count = 2u;
            i_off.results[0] = voff;
            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, i_off);
        }

        /* Cache `(base + delta*elem_bytes) + voff` once per unique (base, delta) pair! */
        MemAccessDesc uniq_bases[32];
        PirValueId base_ptrs[32];
        PirType    base_ptr_tys[32];
        uint32_t nuniq_bases = 0u;

        /* Snapshot body instruction IDs (vectorizing appends new insts to fn->insts). */
        PirInstId body_iids[64];
        for (uint32_t j = 0u; j < nb; ++j) body_iids[j] = fn->blocks.data[body_bid].insts.data[j];

        uint32_t orig_nvals = fn->values.len;
        PirValueId *inv_map = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
        if (!inv_map) abort();
        for (uint32_t v = 0u; v < orig_nvals; ++v) inv_map[v] = PIR_INVALID_ID;

        /* Emit hoisted loop-invariant loads & pure scalar ops once into guarded vpre_bid. */
        for (uint32_t j = 0u; j < nb; ++j) {
            if (!binfo[j].is_inv_hoist) continue;
            PirInst orig = fn->insts.data[body_iids[j]];
            PirInst hi = orig;
            hi.operands = orig.operand_count ? pir_alloc_ops(mod, orig.operand_count) : NULL;
            for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                PirOperand op = orig.operands[k];
                if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && inv_map[op.u.val] != PIR_INVALID_ID) {
                    op.u.val = inv_map[op.u.val];
                }
                hi.operands[k] = op;
            }
            PirType rty = fn->values.data[orig.results[0]].type;
            PirValueId hv = pir_fn_new_val(mod, fn, "vinv", rty, vpre_bid, PIR_INVALID_ID, 0u);
            hi.results[0] = hv;
            hi.results[1] = PIR_INVALID_ID;
            pir_inst_clear_spec_flags(&hi);
            pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, hi);
            inv_map[orig.results[0]] = hv;
        }

        PirValueId *vmap[4] = { NULL, NULL, NULL, NULL };
        for (uint32_t u = 0u; u < unroll; ++u) {
            vmap[u] = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
            if (!vmap[u]) abort();
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[u][v] = PIR_INVALID_ID;
        }

        /* Interleave unrolled streams across each operation (j outer, u inner) so independent
         * SIMD lanes execute in parallel on out-of-order vector pipes without false reg reuse. */
        for (uint32_t j = 0u; j < nb; ++j) {
            if (!binfo[j].is_vec_op) continue;
            PirInst orig = fn->insts.data[body_iids[j]];

            if (orig.op == PIR_OP_LOAD || orig.op == PIR_OP_STORE) {
                /* Compute adj_base + voff once per unique (base, row_off, delta) tuple */
                MemAccessDesc cur_desc;
                cur_desc.base        = binfo[j].mem_base;
                cur_desc.row_off     = binfo[j].mem_row_off;
                cur_desc.has_row_off = binfo[j].has_row_off;
                cur_desc.delta       = binfo[j].mem_delta;
                uint32_t bi = nuniq_bases;
                for (uint32_t k = 0u; k < nuniq_bases; ++k) {
                    if (mem_desc_eq(&uniq_bases[k], &cur_desc)) {
                        bi = k; break;
                    }
                }
                if (bi == nuniq_bases) {
                    PirType bptr_ty = base_ptr_type_of(mod, fn, cur_desc.base);
                    PirOperand eff_base = emit_vec_eff_base(mod, fn, vpre_bid, &cur_desc,
                                                            elem_bytes, shift_amt, sline);
                    PirValueId bp = pir_fn_new_val(mod, fn, "vbp", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                    /* Never fabricate [inbounds]: base may have been pre-shifted out of bounds
                     * (e.g. negative mem_delta or caller-provided pre-shifted base + positive offset). */
                    pa.flags = PIR_FLAG_NONE;
                    pa.operands = pir_alloc_ops(mod, 2u);
                    pa.operands[0] = eff_base;
                    pa.operands[1] = pir_op_val(voff, i64_ty);
                    pa.operand_count = 2u;
                    pa.results[0] = bp;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, pa);
                    uniq_bases[bi]   = cur_desc;
                    base_ptrs[bi]    = bp;
                    base_ptr_tys[bi] = bptr_ty;
                    nuniq_bases++;
                }

                PirType bptr_ty = base_ptr_tys[bi];
                PirType vty = pir_type_vec(vec_type_for_scalar_lane(orig.ty.u.scalar, vf));
                /* Scalar align == 0 means scalar natural alignment (elem_bytes), never 16-byte
                 * vector alignment; scalar align > elem_bytes also cannot hold across adjacent
                 * unit-stride elements without runtime peeling, so clamp to elem_bytes. */
                uint32_t vec_align = (orig.align > 0u && orig.align < elem_bytes) ? orig.align : elem_bytes;
                for (uint32_t u = 0u; u < unroll; ++u) {
                    PirValueId mem_ptr = base_ptrs[bi];
                    if (u > 0u) {
                        PirValueId bp2 = pir_fn_new_val(mod, fn, "vbp", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst pa2 = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                        pa2.flags = PIR_FLAG_NONE;
                        pa2.operands = pir_alloc_ops(mod, 2u);
                        pa2.operands[0] = pir_op_val(mem_ptr, bptr_ty);
                        pa2.operands[1] = pir_op_imm_i((uint64_t)(u * vec_bytes), false, i64_ty);
                        pa2.operand_count = 2u;
                        pa2.results[0] = bp2;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, pa2);
                        mem_ptr = bp2;
                    }
                    if (orig.op == PIR_OP_LOAD) {
                        PirValueId rv = pir_fn_new_val(mod, fn, "vld", vty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, vty, orig.src_line, orig.loc_idx);
                        ld.align = vec_align;
                        ld.operands = pir_alloc_ops(mod, 1u);
                        ld.operands[0] = pir_op_val(mem_ptr, bptr_ty);
                        ld.operand_count = 1u;
                        ld.results[0] = rv;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld);
                        vmap[u][orig.results[0]] = rv;
                    } else {
                        PirOperand sv = orig.operands[0];
                        PirValueId vsv = PIR_INVALID_ID;
                        if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && vmap[u][sv.u.val] != PIR_INVALID_ID) {
                            vsv = vmap[u][sv.u.val];
                        } else {
                            if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && inv_map[sv.u.val] != PIR_INVALID_ID) {
                                sv.u.val = inv_map[sv.u.val];
                            }
                            vsv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 32u, sv, vty, sline);
                        }
                        PirInst st = pir_make_inst(PIR_OP_STORE, vty, orig.src_line, orig.loc_idx);
                        st.align = vec_align;
                        st.operands = pir_alloc_ops(mod, 2u);
                        st.operands[0] = pir_op_val(vsv, vty);
                        st.operands[1] = pir_op_val(mem_ptr, bptr_ty);
                        st.operand_count = 2u;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, st);
                    }
                }
                continue;
            }

            /* Lane-wise vector op interleaved across all unrolled streams */
            PirVecType vvt = vec_type_for_scalar_lane(orig.ty.u.scalar, vf);
            PirType vop_ty = pir_type_vec(vvt);
            PirType vres_ty = vop_ty;
            if ((orig.op >= PIR_OP_CMP_EQ && orig.op <= PIR_OP_CMP_GE_U) ||
                (orig.op >= PIR_OP_FCMP_OEQ && orig.op <= PIR_OP_FCMP_UGE)) {
                vres_ty = pir_type_vec(pir_vec_mask_type(vvt));
            }
            for (uint32_t u = 0u; u < unroll; ++u) {
                PirInst vi = pir_make_inst(orig.op, vop_ty, orig.src_line, orig.loc_idx);
                vi.flags = orig.flags;
                vi.operands = pir_alloc_ops(mod, orig.operand_count);
                vi.operand_count = orig.operand_count;
                for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                    PirOperand op = orig.operands[k];
                    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap[u][op.u.val] != PIR_INVALID_ID) {
                        PirValueId mv = vmap[u][op.u.val];
                        vi.operands[k] = pir_op_val(mv, fn->values.data[mv].type);
                    } else {
                        if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && inv_map[op.u.val] != PIR_INVALID_ID) {
                            op.u.val = inv_map[op.u.val];
                        }
                        PirValueId spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 32u, op, vop_ty, sline);
                        vi.operands[k] = pir_op_val(spv, vop_ty);
                    }
                }
                PirValueId rv = pir_fn_new_val(mod, fn, "vop", vres_ty, vbody_bid, PIR_INVALID_ID, 0u);
                vi.results[0] = rv;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                vmap[u][orig.results[0]] = rv;
            }
        }

        for (uint32_t u = 0u; u < unroll; ++u) free(vmap[u]);
        free(inv_map);

        /* Terminate vpre_bid -> jmp vhdr_bid(iv_init) (after all splats have been emitted!). */
        PirInst pre_jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        pre_jmp.targets[0].target    = vhdr_bid;
        pre_jmp.targets[0].args      = pir_alloc_ops(mod, 1u);
        pre_jmp.targets[0].args[0]   = iv_init;
        pre_jmp.targets[0].arg_count = 1u;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, pre_jmp);

        /* Advance viv += step and jump back to vhdr_bid. */
        PirValueId viv_next = pir_fn_new_val(mod, fn, "viv1", iv_ty, vbody_bid, PIR_INVALID_ID, 0u);
        PirInst i_step = pir_make_inst(PIR_OP_ADD, iv_ty, sline, 0u);
        i_step.flags = PIR_FLAG_WRAP;
        i_step.operands = pir_alloc_ops(mod, 2u);
        i_step.operands[0] = pir_op_val(viv, iv_ty);
        i_step.operands[1] = pir_op_imm_i((uint64_t)step, false, iv_ty);
        i_step.operand_count = 2u;
        i_step.results[0] = viv_next;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, i_step);

        PirInst back_jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        back_jmp.targets[0].target    = vhdr_bid;
        back_jmp.targets[0].args      = pir_alloc_ops(mod, 1u);
        back_jmp.targets[0].args[0]   = pir_op_val(viv_next, iv_ty);
        back_jmp.targets[0].arg_count = 1u;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, back_jmp);
    }

    free(binfo);
    free(in_body_val);
    free(is_addr_inst);
    free(is_vec_val);
    free(is_inv_val);
    return true;

cleanup:
    free(binfo);
    free(in_body_val);
    free(is_addr_inst);
    free(is_vec_val);
    free(is_inv_val);
    return false;
}

/* =========================================================================
 * General 128-bit SIMD Reduction Auto-Vectorizer (sum / dot / bitwise)
 * ========================================================================= */

static PirVecType red_vec_type_for_lane(PirScalarType sc, uint32_t vf) {
    if (vf == 16u && sc == PIR_SCALAR_I8)  return PIR_VEC_V16I8;
    if (vf == 8u  && sc == PIR_SCALAR_I16) return PIR_VEC_V8I16;
    if (vf == 8u  && sc == PIR_SCALAR_I8)  return PIR_VEC_V8I8;
    if (vf == 4u  && sc == PIR_SCALAR_I32) return PIR_VEC_V4I32;
    if (vf == 4u  && sc == PIR_SCALAR_F32) return PIR_VEC_V4F32;
    if (vf == 4u  && sc == PIR_SCALAR_I16) return PIR_VEC_V4I16;
    if (vf == 2u  && sc == PIR_SCALAR_I64) return PIR_VEC_V2I64;
    if (vf == 2u  && sc == PIR_SCALAR_F64) return PIR_VEC_V2F64;
    if (vf == 2u  && sc == PIR_SCALAR_I32) return PIR_VEC_V2I32;
    if (vf == 2u  && sc == PIR_SCALAR_F32) return PIR_VEC_V2F32;
    return PIR_VEC_NONE;
}

static bool red_is_assoc_op(PirOpcode op, uint32_t flags, bool is_float) {
    if ((flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    if (is_float) return op == PIR_OP_FADD && (flags & PIR_FLAG_FAST) != 0u;
    return op == PIR_OP_ADD || op == PIR_OP_XOR || op == PIR_OP_OR || op == PIR_OP_AND;
}

static bool red_is_u16_bounded(const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_IMM_INT) {
        return !op.u.imm_int.is_negative && op.u.imm_int.hi == 0u && op.u.imm_int.lo <= 65535u;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *dins = &fn->insts.data[did];
            if (dins->op == PIR_OP_ZEXT && dins->operand_count == 1u &&
                dins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                (dins->operands[0].type.u.scalar == PIR_SCALAR_I16 ||
                 dins->operands[0].type.u.scalar == PIR_SCALAR_I8)) {
                return true;
            }
        }
    }
    return false;
}

static bool red_match_load_ptr(const PirFunction *fn, const PirLoop *loop,
                               PirBlockId body_bid, PirValueId iv, bool iv_is_u16,
                               bool is_signed, uint32_t elem_bytes, PirOperand ptr_op,
                               PirOperand *out_base) {
    if (ptr_op.kind != PIR_OPER_VAL || ptr_op.u.val >= fn->values.len) return false;
    PirInstId pa_id = fn->values.data[ptr_op.u.val].def_inst;
    if (pa_id == PIR_INVALID_ID || fn->values.data[ptr_op.u.val].def_block != body_bid) return false;
    const PirInst *pa = &fn->insts.data[pa_id];
    if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) return false;
    if (!operand_outside_loop(fn, loop, pa->operands[0])) return false;
    *out_base = pa->operands[0];

    PirOperand off = pa->operands[1];
    uint64_t shift_want = 0u;
    if (elem_bytes == 2u) shift_want = 1u;
    else if (elem_bytes == 4u) shift_want = 2u;
    else if (elem_bytes == 8u) shift_want = 3u;
    else if (elem_bytes != 1u) return false;

    if (shift_want > 0u) {
        if (off.kind != PIR_OPER_VAL || off.u.val >= fn->values.len) return false;
        PirInstId sid = fn->values.data[off.u.val].def_inst;
        if (sid == PIR_INVALID_ID || fn->values.data[off.u.val].def_block != body_bid) return false;
        const PirInst *sins = &fn->insts.data[sid];
        uint64_t c = 0u;
        if (sins->op == PIR_OP_SHL && sins->operand_count == 2u &&
            op_is_imm_u64(sins->operands[1], &c) && c == shift_want) {
            off = sins->operands[0];
        } else if (sins->op == PIR_OP_MUL && sins->operand_count == 2u &&
                   op_is_imm_u64(sins->operands[1], &c) && c == elem_bytes) {
            off = sins->operands[0];
        } else {
            return false;
        }
    }

    if (off.kind != PIR_OPER_VAL || off.u.val >= fn->values.len) return false;
    if (off.u.val == iv) return true;
    PirInstId xid = fn->values.data[off.u.val].def_inst;
    if (xid == PIR_INVALID_ID) return false;
    const PirInst *xins = &fn->insts.data[xid];
    PirOpcode want_ext = (iv_is_u16 || !is_signed) ? PIR_OP_ZEXT : PIR_OP_SEXT;
    if (xins->op == want_ext && xins->operand_count == 1u &&
        xins->operands[0].kind == PIR_OPER_VAL && xins->operands[0].u.val == iv) {
        return true;
    }
    return false;
}

static bool try_vectorize_reduction_loop(PirModule *mod, PirFunction *fn,
                                         const PirCfg *cfg, const PirLoop *loop) {
    if (loop->blocks.len != 2u) return false;
    PirBlockId hdr_bid  = loop->header;
    PirBlockId body_bid = (loop->blocks.data[0] == hdr_bid) ? loop->blocks.data[1] : loop->blocks.data[0];

    const PirBlock *hdr  = &fn->blocks.data[hdr_bid];
    const PirBlock *body = &fn->blocks.data[body_bid];
    if (hdr->params.len != 2u || hdr->insts.len < 2u || hdr->insts.len > 5u) return false;
    if (cfg->preds[hdr_bid].len != 2u) return false;
    if (body->params.len != 0u || body->insts.len < 4u || body->insts.len > 48u ||
        cfg->preds[body_bid].len != 1u || cfg->preds[body_bid].data[0] != hdr_bid) return false;

    PirBlockId entry_pred = (cfg->preds[hdr_bid].data[0] == body_bid)
                            ? cfg->preds[hdr_bid].data[1]
                            : cfg->preds[hdr_bid].data[0];
    if (entry_pred == body_bid || loop->in_loop[entry_pred]) return false;
    const PirBlock *ep_blk = &fn->blocks.data[entry_pred];
    if (ep_blk->insts.len == 0u) return false;
    PirInstId ep_term_id = ep_blk->insts.data[ep_blk->insts.len - 1u];
    const PirInst *ep_term = &fn->insts.data[ep_term_id];
    if (ep_term->op != PIR_OP_JMP || ep_term->targets[0].target != hdr_bid ||
        ep_term->targets[0].arg_count != 2u) return false;

    const PirInst *bterm = &fn->insts.data[body->insts.data[body->insts.len - 1u]];
    if (bterm->op != PIR_OP_JMP || bterm->targets[0].target != hdr_bid ||
        bterm->targets[0].arg_count != 2u) return false;

    /* Match header terminator `cmp + br` (preceded optionally by zext for u16 IV). */
    const PirInst *hbr  = &fn->insts.data[hdr->insts.data[hdr->insts.len - 1u]];
    const PirInst *hcmp = &fn->insts.data[hdr->insts.data[hdr->insts.len - 2u]];
    if (hbr->op != PIR_OP_BR || hbr->operands[0].kind != PIR_OPER_VAL ||
        hbr->operands[0].u.val != hcmp->results[0]) return false;
    if (hcmp->operand_count != 2u || hcmp->operands[0].kind != PIR_OPER_VAL) return false;

    bool is_signed = false, is_inclusive = false;
    PirBlockId exit_bid = PIR_INVALID_ID;
    if ((hcmp->op == PIR_OP_CMP_LT_S || hcmp->op == PIR_OP_CMP_LT_U) &&
        hbr->targets[0].target == body_bid && hbr->targets[0].arg_count == 0u) {
        is_signed = (hcmp->op == PIR_OP_CMP_LT_S); exit_bid = hbr->targets[1].target;
    } else if ((hcmp->op == PIR_OP_CMP_GE_S || hcmp->op == PIR_OP_CMP_GE_U) &&
               hbr->targets[1].target == body_bid && hbr->targets[1].arg_count == 0u) {
        is_signed = (hcmp->op == PIR_OP_CMP_GE_S); exit_bid = hbr->targets[0].target;
    } else if ((hcmp->op == PIR_OP_CMP_LE_S || hcmp->op == PIR_OP_CMP_LE_U) &&
               hbr->targets[0].target == body_bid && hbr->targets[0].arg_count == 0u) {
        is_signed = (hcmp->op == PIR_OP_CMP_LE_S); is_inclusive = true; exit_bid = hbr->targets[1].target;
    } else if ((hcmp->op == PIR_OP_CMP_GT_S || hcmp->op == PIR_OP_CMP_GT_U) &&
               hbr->targets[1].target == body_bid && hbr->targets[1].arg_count == 0u) {
        is_signed = (hcmp->op == PIR_OP_CMP_GT_S); is_inclusive = true; exit_bid = hbr->targets[0].target;
    } else {
        return false;
    }
    if (exit_bid == PIR_INVALID_ID || loop->in_loop[exit_bid]) return false;

    /* Identify which header param is the IV and whether it's a counted u16 IV or i32/i64 IV. */
    PirValueId cmp_lhs = hcmp->operands[0].u.val;
    PirOperand limit_op = hcmp->operands[1];
    uint32_t iv_idx = UINT32_MAX;
    bool iv_is_u16 = false;
    PirValueId iv_hdr_ext = PIR_INVALID_ID;
    PirInstId  hdr_limit_zext_id = PIR_INVALID_ID;

    for (uint32_t k = 0u; k < 2u; ++k) {
        if (hdr->params.data[k] == cmp_lhs) {
            PirType t = fn->values.data[cmp_lhs].type;
            if (t.kind == PIR_TYPE_SCALAR &&
                (t.u.scalar == PIR_SCALAR_I32 || t.u.scalar == PIR_SCALAR_I64)) {
                iv_idx = k;
                break;
            }
        }
    }
    if (iv_idx == UINT32_MAX) {
        /* Check counted non-wrapping u16 IV: %iv32 = zext.i32 %iv_i16 inside hdr. */
        if (cmp_lhs < fn->values.len && fn->values.data[cmp_lhs].def_block == hdr_bid &&
            fn->values.data[cmp_lhs].def_inst != PIR_INVALID_ID) {
            const PirInst *zins = &fn->insts.data[fn->values.data[cmp_lhs].def_inst];
            if (zins->op == PIR_OP_ZEXT && zins->operand_count == 1u &&
                zins->operands[0].kind == PIR_OPER_VAL) {
                for (uint32_t k = 0u; k < 2u; ++k) {
                    if (hdr->params.data[k] == zins->operands[0].u.val &&
                        fn->values.data[hdr->params.data[k]].type.kind == PIR_TYPE_SCALAR &&
                        fn->values.data[hdr->params.data[k]].type.u.scalar == PIR_SCALAR_I16) {
                        iv_idx = k;
                        iv_is_u16 = true;
                        iv_hdr_ext = cmp_lhs;
                        break;
                    }
                }
            }
        }
    }
    if (iv_idx == UINT32_MAX) return false;

    /* Check limit_op is outside loop (or is a zext inside hdr of a loop-invariant u16/u8). */
    PirOperand limit_outside_op = limit_op;
    if (!operand_outside_loop(fn, loop, limit_op)) {
        if (iv_is_u16 && limit_op.kind == PIR_OPER_VAL && limit_op.u.val < fn->values.len &&
            fn->values.data[limit_op.u.val].def_block == hdr_bid &&
            fn->values.data[limit_op.u.val].def_inst != PIR_INVALID_ID) {
            PirInstId lz = fn->values.data[limit_op.u.val].def_inst;
            const PirInst *lzins = &fn->insts.data[lz];
            if (lzins->op == PIR_OP_ZEXT && lzins->operand_count == 1u &&
                operand_outside_loop(fn, loop, lzins->operands[0]) &&
                lzins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                (lzins->operands[0].type.u.scalar == PIR_SCALAR_I16 ||
                 lzins->operands[0].type.u.scalar == PIR_SCALAR_I8)) {
                hdr_limit_zext_id = lz;
                limit_outside_op  = lzins->operands[0];
            } else {
                return false;
            }
        } else {
            return false;
        }
    }
    if (iv_is_u16 && hdr_limit_zext_id == PIR_INVALID_ID && !red_is_u16_bounded(fn, limit_op)) {
        return false;
    }

    /* Verify no unexpected header instructions beyond optional zext(iv), optional zext(limit), cmp, br. */
    for (uint32_t j = 0u; j + 2u < hdr->insts.len; ++j) {
        PirInstId hid = hdr->insts.data[j];
        if (iv_is_u16 && (fn->insts.data[hid].results[0] == iv_hdr_ext || hid == hdr_limit_zext_id)) {
            continue;
        }
        return false;
    }

    uint32_t acc_idx = 1u - iv_idx;
    PirValueId iv  = hdr->params.data[iv_idx];
    PirValueId acc = hdr->params.data[acc_idx];
    PirType iv_ty  = fn->values.data[iv].type;
    PirType acc_ty = fn->values.data[acc].type;
    uint32_t acc_bytes = 0u, vf = 0u;
    if (!is_vectorizable_elem_type(acc_ty, &acc_bytes, &vf)) return false;
    bool acc_is_float = pir_type_is_float(acc_ty);

    PirOperand iv_init  = ep_term->targets[0].args[iv_idx];
    PirOperand acc_init = ep_term->targets[0].args[acc_idx];

    /* Verify IV step in body: +1 (direct add or trunc.i16(add.i32(zext(iv), 1))). */
    if (bterm->targets[0].args[iv_idx].kind != PIR_OPER_VAL ||
        bterm->targets[0].args[acc_idx].kind != PIR_OPER_VAL) return false;
    PirValueId iv_next  = bterm->targets[0].args[iv_idx].u.val;
    PirValueId acc_next = bterm->targets[0].args[acc_idx].u.val;
    if (iv_next >= fn->values.len || acc_next >= fn->values.len) return false;
    if (fn->values.data[iv_next].def_block != body_bid ||
        fn->values.data[acc_next].def_block != body_bid) return false;

    PirInstId iv_step_id = fn->values.data[iv_next].def_inst;
    PirInstId iv_trunc_id = PIR_INVALID_ID;
    if (iv_step_id == PIR_INVALID_ID) return false;
    if (iv_is_u16) {
        const PirInst *tins = &fn->insts.data[iv_step_id];
        if (tins->op != PIR_OP_TRUNC || tins->operand_count != 1u ||
            tins->operands[0].kind != PIR_OPER_VAL) return false;
        iv_trunc_id = iv_step_id;
        PirValueId av = tins->operands[0].u.val;
        if (av >= fn->values.len || fn->values.data[av].def_block != body_bid ||
            fn->values.data[av].def_inst == PIR_INVALID_ID) return false;
        iv_step_id = fn->values.data[av].def_inst;
    }
    const PirInst *step_ins = &fn->insts.data[iv_step_id];
    if (step_ins->op != PIR_OP_ADD || (step_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirValueId step_base = iv_is_u16 ? iv_hdr_ext : iv;
    uint64_t step_c = 0u;
    bool step_ok = (step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == step_base &&
                    op_is_imm_u64(step_ins->operands[1], &step_c) && step_c == 1u) ||
                   (step_ins->operands[1].kind == PIR_OPER_VAL && step_ins->operands[1].u.val == step_base &&
                    op_is_imm_u64(step_ins->operands[0], &step_c) && step_c == 1u);
    if (!step_ok) return false;

    /* Match reduction update `acc_next` (direct or C-promoted narrow trunc(op(ext(acc), ext(rhs)))). */
    PirInstId red_inst_id = fn->values.data[acc_next].def_inst;
    if (red_inst_id == PIR_INVALID_ID) return false;
    PirOpcode  red_op = PIR_OP_ADD;
    uint32_t   red_flags = PIR_FLAG_NONE;
    PirOperand red_rhs;
    memset(&red_rhs, 0, sizeof(red_rhs));
    PirInstId  acc_ext_id = PIR_INVALID_ID;
    PirInstId  red_trunc_id = PIR_INVALID_ID;
    PirInstId  rhs_ext_id = PIR_INVALID_ID;

    const PirInst *an_ins = &fn->insts.data[red_inst_id];
    if (red_is_assoc_op(an_ins->op, an_ins->flags, acc_is_float) && an_ins->operand_count == 2u) {
        if (an_ins->operands[0].kind == PIR_OPER_VAL && an_ins->operands[0].u.val == acc) {
            red_op = an_ins->op; red_flags = an_ins->flags; red_rhs = an_ins->operands[1];
        } else if (an_ins->operands[1].kind == PIR_OPER_VAL && an_ins->operands[1].u.val == acc) {
            red_op = an_ins->op; red_flags = an_ins->flags; red_rhs = an_ins->operands[0];
        } else {
            return false;
        }
    } else if (!acc_is_float && (acc_bytes == 1u || acc_bytes == 2u) &&
               an_ins->op == PIR_OP_TRUNC && an_ins->operand_count == 1u &&
               an_ins->operands[0].kind == PIR_OPER_VAL) {
        /* C-promoted narrow reduction: trunc.i16(add.i32(sext/zext(acc), sext/zext(rhs_i16))) */
        PirValueId wv = an_ins->operands[0].u.val;
        if (wv >= fn->values.len || fn->values.data[wv].def_block != body_bid ||
            fn->values.data[wv].def_inst == PIR_INVALID_ID) return false;
        red_trunc_id = red_inst_id;
        red_inst_id  = fn->values.data[wv].def_inst;
        const PirInst *wins = &fn->insts.data[red_inst_id];
        if (!red_is_assoc_op(wins->op, wins->flags, false) || wins->operand_count != 2u) return false;
        int acc_side = -1;
        for (int s = 0; s < 2; ++s) {
            if (wins->operands[s].kind == PIR_OPER_VAL && wins->operands[s].u.val < fn->values.len &&
                fn->values.data[wins->operands[s].u.val].def_block == body_bid &&
                fn->values.data[wins->operands[s].u.val].def_inst != PIR_INVALID_ID) {
                PirInstId eid = fn->values.data[wins->operands[s].u.val].def_inst;
                const PirInst *eins = &fn->insts.data[eid];
                if ((eins->op == PIR_OP_SEXT || eins->op == PIR_OP_ZEXT) && eins->operand_count == 1u &&
                    eins->operands[0].kind == PIR_OPER_VAL && eins->operands[0].u.val == acc) {
                    acc_side = s;
                    acc_ext_id = eid;
                    break;
                }
            }
        }
        if (acc_side < 0) return false;
        PirOperand other = wins->operands[1 - acc_side];
        if (other.kind != PIR_OPER_VAL || other.u.val >= fn->values.len ||
            fn->values.data[other.u.val].def_block != body_bid ||
            fn->values.data[other.u.val].def_inst == PIR_INVALID_ID) return false;
        rhs_ext_id = fn->values.data[other.u.val].def_inst;
        const PirInst *reins = &fn->insts.data[rhs_ext_id];
        if ((reins->op != PIR_OP_SEXT && reins->op != PIR_OP_ZEXT) || reins->operand_count != 1u ||
            !pir_type_eq(reins->operands[0].type, acc_ty)) {
            return false;
        }
        red_op = wins->op;
        red_flags = PIR_FLAG_WRAP;
        red_rhs = reins->operands[0];
    } else {
        return false;
    }

    /* Safety check: zero stores, calls, or trapping ops in body; no body-defined value used outside body. */
    uint32_t nb = body->insts.len - 1u;
    for (uint32_t j = 0u; j < nb; ++j) {
        const PirInst *ins = &fn->insts.data[body->insts.data[j]];
        if (ins->op == PIR_OP_STORE || ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
            ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMSET || ins->op == PIR_OP_MEMMOVE ||
            ins->op == PIR_OP_ATOMIC_RMW || ins->op == PIR_OP_ATOMIC_CMPXCHG ||
            ins->op == PIR_OP_TRAP || (ins->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            return false;
        }
        if (ins->results[1] != PIR_INVALID_ID) return false;
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == body_bid) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < fn->values.len &&
                    fn->values.data[ins->operands[k].u.val].def_block == body_bid) {
                    return false;
                }
            }
            for (uint32_t t = 0u; t < 2u; ++t) {
                for (uint32_t k = 0u; k < ins->targets[t].arg_count; ++k) {
                    if (ins->targets[t].args[k].kind == PIR_OPER_VAL &&
                        ins->targets[t].args[k].u.val < fn->values.len &&
                        fn->values.data[ins->targets[t].args[k].u.val].def_block == body_bid) {
                        return false;
                    }
                }
            }
        }
    }

    /* Mark the pure body DAG feeding `red_rhs` (walking backwards). */
    uint8_t *in_dag = (uint8_t *)calloc(nb + 1u, sizeof(uint8_t));
    PirOperand *load_base = (PirOperand *)calloc(nb + 1u, sizeof(PirOperand));
    uint32_t   *load_eb   = (uint32_t *)calloc(nb + 1u, sizeof(uint32_t));
    if (!in_dag || !load_base || !load_eb) abort();

    if (red_rhs.kind != PIR_OPER_VAL || red_rhs.u.val >= fn->values.len ||
        fn->values.data[red_rhs.u.val].def_block != body_bid) {
        goto red_fail;
    }
    {
        /* Find index of red_rhs def in body */
        bool found_root = false;
        for (uint32_t j = 0u; j < nb; ++j) {
            if (fn->insts.data[body->insts.data[j]].results[0] == red_rhs.u.val) {
                in_dag[j] = 1u;
                found_root = true;
                break;
            }
        }
        if (!found_root) goto red_fail;

        /* Backward closure over DAG operands */
        uint32_t load_cnt = 0u;
        for (int j = (int)nb - 1; j >= 0; --j) {
            if (!in_dag[j]) continue;
            const PirInst *ins = &fn->insts.data[body->insts.data[j]];
            if (ins->ty.kind != PIR_TYPE_SCALAR) goto red_fail;
            PirVecType vt = red_vec_type_for_lane(ins->ty.u.scalar, vf);
            if (vt == PIR_VEC_NONE) goto red_fail;

            if (ins->op == PIR_OP_LOAD) {
                uint32_t eb = pir_scalar_bits(ins->ty.u.scalar, 8u) / 8u;
                if (!red_match_load_ptr(fn, loop, body_bid, iv, iv_is_u16, is_signed, eb,
                                        ins->operands[0], &load_base[j])) {
                    goto red_fail;
                }
                load_eb[j] = eb;
                load_cnt++;
                continue;
            }
            bool ok_op = false;
            if (ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) {
                ok_op = (ins->operand_count == 1u && ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                         red_vec_type_for_lane(ins->operands[0].type.u.scalar, vf) != PIR_VEC_NONE);
            } else if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL ||
                       ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR ||
                       ins->op == PIR_OP_FADD || ins->op == PIR_OP_FSUB || ins->op == PIR_OP_FMUL ||
                       ins->op == PIR_OP_FNEG) {
                ok_op = true;
            }
            if (!ok_op) goto red_fail;

            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                PirOperand op = ins->operands[k];
                if (op.kind == PIR_OPER_VAL && op.u.val == acc) goto red_fail; /* extra acc dependence */
                if (op.kind == PIR_OPER_VAL && op.u.val == iv) goto red_fail;
                if (operand_outside_loop(fn, loop, op)) continue;
                if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len ||
                    fn->values.data[op.u.val].def_block != body_bid) goto red_fail;
                bool found = false;
                for (uint32_t p = 0u; p < (uint32_t)j; ++p) {
                    if (fn->insts.data[body->insts.data[p]].results[0] == op.u.val) {
                        in_dag[p] = 1u;
                        found = true;
                        break;
                    }
                }
                if (!found) goto red_fail;
            }
        }
        if (load_cnt == 0u || load_cnt > 4u) goto red_fail;
    }

    /* Emit vectorized 2x-unrolled reduction loop: guard -> vpre -> vhdr -> vbody -> vexit -> orig hdr! */
    {
        const uint32_t unroll = 2u;
        const uint32_t step   = unroll * vf;
        const uint32_t sline  = hcmp->src_line;
        PirType i64_ty  = pir_type_scalar(PIR_SCALAR_I64);
        PirType i8_ty   = pir_type_scalar(PIR_SCALAR_I8);
        PirType void_ty = pir_type_scalar(PIR_SCALAR_VOID);
        PirVecType acc_vt  = red_vec_type_for_lane(acc_ty.u.scalar, vf);
        PirType    acc_vty = pir_type_vec(acc_vt);

        PirInstId body_iids[48];
        for (uint32_t j = 0u; j < nb; ++j) body_iids[j] = body->insts.data[j];
        uint32_t orig_nvals = fn->values.len;

        PirBlockId guard_bid = pir_fn_new_block(mod, fn, "rv_guard", sline);
        PirBlockId vpre_bid  = pir_fn_new_block(mod, fn, "rv_pre", sline);
        PirBlockId vhdr_bid  = pir_fn_new_block(mod, fn, "rv_hdr", sline);
        PirBlockId vbody_bid = pir_fn_new_block(mod, fn, "rv_body", sline);
        PirBlockId vexit_bid = pir_fn_new_block(mod, fn, "rv_exit", sline);

        /* Redirect entry_pred -> guard_bid */
        fn->insts.data[ep_term_id].targets[0].target    = guard_bid;
        fn->insts.data[ep_term_id].targets[0].arg_count = 0u;
        fn->insts.data[ep_term_id].targets[0].args      = NULL;

        /* Helper: promote iv_init and limit to i64 in guard_bid */
        PirOperand iv0_64 = iv_init;
        if (iv_ty.u.scalar != PIR_SCALAR_I64) {
            PirValueId v = pir_fn_new_val(mod, fn, "rv_iv0", i64_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst ex = pir_make_inst((iv_is_u16 || !is_signed) ? PIR_OP_ZEXT : PIR_OP_SEXT, i64_ty, sline, 0u);
            ex.operands = pir_alloc_ops(mod, 1u); ex.operands[0] = iv_init; ex.operand_count = 1u;
            ex.results[0] = v;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, ex);
            iv0_64 = pir_op_val(v, i64_ty);
        }
        PirOperand lim_64 = limit_outside_op;
        if (limit_outside_op.type.kind == PIR_TYPE_SCALAR && limit_outside_op.type.u.scalar != PIR_SCALAR_I64) {
            PirValueId v = pir_fn_new_val(mod, fn, "rv_lim", i64_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst ex = pir_make_inst((iv_is_u16 || !is_signed) ? PIR_OP_ZEXT : PIR_OP_SEXT, i64_ty, sline, 0u);
            ex.operands = pir_alloc_ops(mod, 1u); ex.operands[0] = limit_outside_op; ex.operand_count = 1u;
            ex.results[0] = v;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, ex);
            lim_64 = pir_op_val(v, i64_ty);
        }

        /* Check ordering (iv0_64 < lim_64, or <= for inclusive) and count >= step. */
        PirValueId c_ord = pir_fn_new_val(mod, fn, "rv_ord", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_ord = pir_make_inst(
            (iv_is_u16 || !is_signed)
                ? (is_inclusive ? PIR_OP_CMP_LE_U : PIR_OP_CMP_LT_U)
                : (is_inclusive ? PIR_OP_CMP_LE_S : PIR_OP_CMP_LT_S),
            i64_ty, sline, 0u);
        i_ord.operands = pir_alloc_ops(mod, 2u); i_ord.operands[0] = iv0_64; i_ord.operands[1] = lim_64;
        i_ord.operand_count = 2u; i_ord.results[0] = c_ord;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_ord);

        PirValueId diff = pir_fn_new_val(mod, fn, "rv_diff", i64_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_diff = pir_make_inst(PIR_OP_SUB, i64_ty, sline, 0u);
        i_diff.flags = PIR_FLAG_WRAP;
        i_diff.operands = pir_alloc_ops(mod, 2u); i_diff.operands[0] = lim_64; i_diff.operands[1] = iv0_64;
        i_diff.operand_count = 2u; i_diff.results[0] = diff;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_diff);

        PirValueId rem_cnt = diff;
        if (is_inclusive) {
            PirValueId d1 = pir_fn_new_val(mod, fn, "rv_cnt", i64_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst i_d1 = pir_make_inst(PIR_OP_ADD, i64_ty, sline, 0u);
            i_d1.flags = PIR_FLAG_WRAP;
            i_d1.operands = pir_alloc_ops(mod, 2u); i_d1.operands[0] = pir_op_val(diff, i64_ty);
            i_d1.operands[1] = pir_op_imm_i(1u, false, i64_ty); i_d1.operand_count = 2u; i_d1.results[0] = d1;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_d1);
            rem_cnt = d1;
        }

        PirValueId c_ge = pir_fn_new_val(mod, fn, "rv_ge", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_ge = pir_make_inst(PIR_OP_CMP_GE_U, i64_ty, sline, 0u);
        i_ge.operands = pir_alloc_ops(mod, 2u);
        i_ge.operands[0] = pir_op_val(rem_cnt, i64_ty);
        i_ge.operands[1] = pir_op_imm_i((uint64_t)step, false, i64_ty);
        i_ge.operand_count = 2u; i_ge.results[0] = c_ge;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_ge);

        PirValueId c_go = pir_fn_new_val(mod, fn, "rv_go", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_go = pir_make_inst(PIR_OP_AND, i8_ty, sline, 0u);
        i_go.operands = pir_alloc_ops(mod, 2u);
        i_go.operands[0] = pir_op_val(c_ord, i8_ty); i_go.operands[1] = pir_op_val(c_ge, i8_ty);
        i_go.operand_count = 2u; i_go.results[0] = c_go;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_go);

        PirInst gbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        gbr.operands = pir_alloc_ops(mod, 1u); gbr.operands[0] = pir_op_val(c_go, i8_ty); gbr.operand_count = 1u;
        gbr.targets[0].target = vpre_bid;
        gbr.targets[1].target = hdr_bid;
        gbr.targets[1].args   = pir_alloc_ops(mod, 2u);
        gbr.targets[1].args[iv_idx]  = iv_init;
        gbr.targets[1].args[acc_idx] = acc_init;
        gbr.targets[1].arg_count = 2u;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gbr);

        /* vpre: compute vend = iv0_64 + (rem_cnt & ~(step - 1)), splat identity vector */
        PirValueId nvec = pir_fn_new_val(mod, fn, "rv_nvec", i64_ty, vpre_bid, PIR_INVALID_ID, 0u);
        PirInst i_nv = pir_make_inst(PIR_OP_AND, i64_ty, sline, 0u);
        i_nv.operands = pir_alloc_ops(mod, 2u);
        i_nv.operands[0] = pir_op_val(rem_cnt, i64_ty);
        i_nv.operands[1] = pir_op_imm_i(~((uint64_t)step - 1u), false, i64_ty);
        i_nv.operand_count = 2u; i_nv.results[0] = nvec;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, i_nv);

        PirValueId vend = pir_fn_new_val(mod, fn, "rv_end", i64_ty, vpre_bid, PIR_INVALID_ID, 0u);
        PirInst i_ve = pir_make_inst(PIR_OP_ADD, i64_ty, sline, 0u);
        i_ve.flags = PIR_FLAG_WRAP;
        i_ve.operands = pir_alloc_ops(mod, 2u); i_ve.operands[0] = iv0_64; i_ve.operands[1] = pir_op_val(nvec, i64_ty);
        i_ve.operand_count = 2u; i_ve.results[0] = vend;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, i_ve);

        PirOperand id_sc;
        memset(&id_sc, 0, sizeof(id_sc));
        if (acc_is_float) {
            id_sc.kind = PIR_OPER_IMM_FLOAT; id_sc.type = acc_ty; id_sc.u.imm_float.bits = 0u;
        } else if (red_op == PIR_OP_AND) {
            id_sc = pir_op_imm_i(1u, true, acc_ty); /* -1 */
        } else {
            id_sc = pir_op_imm_i(0u, false, acc_ty);
        }
        PirValueId vinit = pir_fn_new_val(mod, fn, "rv_init", acc_vty, vpre_bid, PIR_INVALID_ID, 0u);
        PirInst i_sp = pir_make_inst(PIR_OP_SPLAT, acc_vty, sline, 0u);
        i_sp.operands = pir_alloc_ops(mod, 1u); i_sp.operands[0] = id_sc; i_sp.operand_count = 1u;
        i_sp.results[0] = vinit;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, i_sp);

        /* vhdr(%viv: i64, %va0: acc_vty, %va1: acc_vty) */
        PirValueId viv = pir_fn_new_val(mod, fn, "rv_iv", i64_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PirValueId va0 = pir_fn_new_val(mod, fn, "rv_a0", acc_vty, vhdr_bid, PIR_INVALID_ID, 0u);
        PirValueId va1 = pir_fn_new_val(mod, fn, "rv_a1", acc_vty, vhdr_bid, PIR_INVALID_ID, 0u);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, viv);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, va0);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, va1);

        PirValueId vcmp = pir_fn_new_val(mod, fn, "rv_cmp", i8_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PirInst i_vc = pir_make_inst(PIR_OP_CMP_LT_U, i64_ty, sline, 0u);
        i_vc.operands = pir_alloc_ops(mod, 2u);
        i_vc.operands[0] = pir_op_val(viv, i64_ty); i_vc.operands[1] = pir_op_val(vend, i64_ty);
        i_vc.operand_count = 2u; i_vc.results[0] = vcmp;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, i_vc);

        PirInst vbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        vbr.operands = pir_alloc_ops(mod, 1u); vbr.operands[0] = pir_op_val(vcmp, i8_ty); vbr.operand_count = 1u;
        vbr.targets[0].target = vbody_bid;
        vbr.targets[1].target = vexit_bid;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, vbr);

        /* vbody: emit DAG ops for u = 0, 1 */
        SplatEntry splats[16];
        uint32_t nsplats = 0u;
        PirValueId *vmap[2];
        for (uint32_t u = 0u; u < unroll; ++u) {
            vmap[u] = (PirValueId *)malloc((orig_nvals + 1u) * sizeof(PirValueId));
            if (!vmap[u]) abort();
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[u][v] = PIR_INVALID_ID;
        }

        for (uint32_t j = 0u; j < nb; ++j) {
            if (!in_dag[j]) continue;
            PirInst orig = fn->insts.data[body_iids[j]];
            PirVecType vvt = red_vec_type_for_lane(orig.ty.u.scalar, vf);
            PirType vty = pir_type_vec(vvt);
            if (orig.op == PIR_OP_LOAD) {
                uint32_t eb = load_eb[j];
                uint64_t sh = (eb == 2u) ? 1u : (eb == 4u) ? 2u : (eb == 8u) ? 3u : 0u;
                PirValueId boff = viv;
                if (sh > 0u) {
                    boff = pir_fn_new_val(mod, fn, "rv_off", i64_ty, vbody_bid, PIR_INVALID_ID, 0u);
                    PirInst is = pir_make_inst(PIR_OP_SHL, i64_ty, orig.src_line, orig.loc_idx);
                    is.flags = PIR_FLAG_MASK;
                    is.operands = pir_alloc_ops(mod, 2u);
                    is.operands[0] = pir_op_val(viv, i64_ty);
                    is.operands[1] = pir_op_imm_i(sh, false, i64_ty);
                    is.operand_count = 2u; is.results[0] = boff;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, is);
                }
                PirType bptr_ty = base_ptr_type_of(mod, fn, load_base[j]);
                PirValueId bp = pir_fn_new_val(mod, fn, "rv_bp", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                pa.operands = pir_alloc_ops(mod, 2u);
                pa.operands[0] = load_base[j]; pa.operands[1] = pir_op_val(boff, i64_ty);
                pa.operand_count = 2u; pa.results[0] = bp;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, pa);

                uint32_t vec_align = (orig.align > 0u && orig.align < eb) ? orig.align : eb;
                uint64_t chunk_bytes = (uint64_t)vf * (uint64_t)eb;
                for (uint32_t u = 0u; u < unroll; ++u) {
                    PirValueId mp = bp;
                    if (u > 0u) {
                        mp = pir_fn_new_val(mod, fn, "rv_bp2", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst pa2 = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                        pa2.operands = pir_alloc_ops(mod, 2u);
                        pa2.operands[0] = pir_op_val(bp, bptr_ty);
                        pa2.operands[1] = pir_op_imm_i((uint64_t)u * chunk_bytes, false, i64_ty);
                        pa2.operand_count = 2u; pa2.results[0] = mp;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, pa2);
                    }
                    PirValueId rv = pir_fn_new_val(mod, fn, "rv_ld", vty, vbody_bid, PIR_INVALID_ID, 0u);
                    PirInst ld = pir_make_inst(PIR_OP_LOAD, vty, orig.src_line, orig.loc_idx);
                    ld.align = vec_align;
                    ld.operands = pir_alloc_ops(mod, 1u); ld.operands[0] = pir_op_val(mp, bptr_ty);
                    ld.operand_count = 1u; ld.results[0] = rv;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld);
                    vmap[u][orig.results[0]] = rv;
                }
            } else {
                for (uint32_t u = 0u; u < unroll; ++u) {
                    PirInst vi = pir_make_inst(orig.op, vty, orig.src_line, orig.loc_idx);
                    vi.flags = orig.flags;
                    vi.operands = pir_alloc_ops(mod, orig.operand_count);
                    vi.operand_count = orig.operand_count;
                    for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                        PirOperand op = orig.operands[k];
                        if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap[u][op.u.val] != PIR_INVALID_ID) {
                            PirValueId mv = vmap[u][op.u.val];
                            vi.operands[k] = pir_op_val(mv, fn->values.data[mv].type);
                        } else {
                            PirType sp_ty = vty;
                            if (orig.op == PIR_OP_SEXT || orig.op == PIR_OP_ZEXT) {
                                sp_ty = pir_type_vec(red_vec_type_for_lane(op.type.u.scalar, vf));
                            }
                            PirValueId spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 16u, op, sp_ty, sline);
                            vi.operands[k] = pir_op_val(spv, sp_ty);
                        }
                    }
                    PirValueId rv = pir_fn_new_val(mod, fn, "rv_op", vty, vbody_bid, PIR_INVALID_ID, 0u);
                    vi.results[0] = rv;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                    vmap[u][orig.results[0]] = rv;
                }
            }
        }

        /* Accumulate va0 and va1 */
        PirValueId va_next[2];
        PirValueId va_cur[2] = { va0, va1 };
        for (uint32_t u = 0u; u < unroll; ++u) {
            va_next[u] = pir_fn_new_val(mod, fn, "rv_an", acc_vty, vbody_bid, PIR_INVALID_ID, 0u);
            PirInst acc_i = pir_make_inst(red_op, acc_vty, sline, 0u);
            acc_i.flags = red_flags;
            acc_i.operands = pir_alloc_ops(mod, 2u);
            acc_i.operands[0] = pir_op_val(va_cur[u], acc_vty);
            acc_i.operands[1] = pir_op_val(vmap[u][red_rhs.u.val], acc_vty);
            acc_i.operand_count = 2u; acc_i.results[0] = va_next[u];
            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, acc_i);
        }
        for (uint32_t u = 0u; u < unroll; ++u) free(vmap[u]);

        /* Terminate vpre -> vhdr(iv0_64, vinit, vinit) */
        PirInst pre_j = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        pre_j.targets[0].target = vhdr_bid;
        pre_j.targets[0].args   = pir_alloc_ops(mod, 3u);
        pre_j.targets[0].args[0] = iv0_64;
        pre_j.targets[0].args[1] = pir_op_val(vinit, acc_vty);
        pre_j.targets[0].args[2] = pir_op_val(vinit, acc_vty);
        pre_j.targets[0].arg_count = 3u;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, pre_j);

        /* Advance viv += step and jump back to vhdr */
        PirValueId viv1 = pir_fn_new_val(mod, fn, "rv_iv1", i64_ty, vbody_bid, PIR_INVALID_ID, 0u);
        PirInst i_st = pir_make_inst(PIR_OP_ADD, i64_ty, sline, 0u);
        i_st.flags = PIR_FLAG_WRAP;
        i_st.operands = pir_alloc_ops(mod, 2u);
        i_st.operands[0] = pir_op_val(viv, i64_ty);
        i_st.operands[1] = pir_op_imm_i((uint64_t)step, false, i64_ty);
        i_st.operand_count = 2u; i_st.results[0] = viv1;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, i_st);

        PirInst bj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        bj.targets[0].target = vhdr_bid;
        bj.targets[0].args   = pir_alloc_ops(mod, 3u);
        bj.targets[0].args[0] = pir_op_val(viv1, i64_ty);
        bj.targets[0].args[1] = pir_op_val(va_next[0], acc_vty);
        bj.targets[0].args[2] = pir_op_val(va_next[1], acc_vty);
        bj.targets[0].arg_count = 3u;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, bj);

        /* vexit: pairwise horizontal reduction via shuffle + red_op, then extract lane 0 */
        PirValueId cur_v = pir_fn_new_val(mod, fn, "rv_comb", acc_vty, vexit_bid, PIR_INVALID_ID, 0u);
        PirInst ic = pir_make_inst(red_op, acc_vty, sline, 0u);
        ic.flags = red_flags;
        ic.operands = pir_alloc_ops(mod, 2u);
        ic.operands[0] = pir_op_val(va0, acc_vty); ic.operands[1] = pir_op_val(va1, acc_vty);
        ic.operand_count = 2u; ic.results[0] = cur_v;
        pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ic);

        for (uint32_t half = vf / 2u; half >= 1u; half /= 2u) {
            PirValueId shv = pir_fn_new_val(mod, fn, "rv_sh", acc_vty, vexit_bid, PIR_INVALID_ID, 0u);
            PirInst sh = pir_make_inst(PIR_OP_SHUFFLE, acc_vty, sline, 0u);
            sh.operands = pir_alloc_ops(mod, 2u);
            sh.operands[0] = pir_op_val(cur_v, acc_vty);
            sh.operands[1] = pir_op_val(cur_v, acc_vty);
            sh.operand_count = 2u;
            sh.shuffle_len = vf;
            sh.shuffle_mask = (uint8_t *)pir_arena_alloc(&mod->arena, vf);
            for (uint32_t l = 0u; l < vf; ++l) {
                sh.shuffle_mask[l] = (uint8_t)((l + half) % vf);
            }
            sh.results[0] = shv;
            pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, sh);

            PirValueId nv = pir_fn_new_val(mod, fn, "rv_rd", acc_vty, vexit_bid, PIR_INVALID_ID, 0u);
            PirInst rd = pir_make_inst(red_op, acc_vty, sline, 0u);
            rd.flags = red_flags;
            rd.operands = pir_alloc_ops(mod, 2u);
            rd.operands[0] = pir_op_val(cur_v, acc_vty);
            rd.operands[1] = pir_op_val(shv, acc_vty);
            rd.operand_count = 2u; rd.results[0] = nv;
            pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, rd);
            cur_v = nv;
        }

        PirValueId hval = pir_fn_new_val(mod, fn, "rv_hval", acc_ty, vexit_bid, PIR_INVALID_ID, 0u);
        PirInst ex = pir_make_inst(PIR_OP_EXTRACT, acc_vty, sline, 0u);
        ex.imm_u64 = 0u;
        ex.operands = pir_alloc_ops(mod, 1u); ex.operands[0] = pir_op_val(cur_v, acc_vty);
        ex.operand_count = 1u; ex.results[0] = hval;
        pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ex);

        PirValueId acc_mid = pir_fn_new_val(mod, fn, "rv_amid", acc_ty, vexit_bid, PIR_INVALID_ID, 0u);
        PirInst am = pir_make_inst(red_op, acc_ty, sline, 0u);
        am.flags = red_flags;
        am.operands = pir_alloc_ops(mod, 2u);
        am.operands[0] = acc_init; am.operands[1] = pir_op_val(hval, acc_ty);
        am.operand_count = 2u; am.results[0] = acc_mid;
        pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, am);

        PirOperand iv_tail = pir_op_val(viv, i64_ty);
        if (iv_ty.u.scalar != PIR_SCALAR_I64) {
            PirValueId tv = pir_fn_new_val(mod, fn, "rv_ivt", iv_ty, vexit_bid, PIR_INVALID_ID, 0u);
            PirInst tr = pir_make_inst(PIR_OP_TRUNC, iv_ty, sline, 0u);
            tr.operands = pir_alloc_ops(mod, 1u); tr.operands[0] = pir_op_val(viv, i64_ty);
            tr.operand_count = 1u; tr.results[0] = tv;
            pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, tr);
            iv_tail = pir_op_val(tv, iv_ty);
        }

        PirInst ej = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        ej.targets[0].target = hdr_bid;
        ej.targets[0].args   = pir_alloc_ops(mod, 2u);
        ej.targets[0].args[iv_idx]  = iv_tail;
        ej.targets[0].args[acc_idx] = pir_op_val(acc_mid, acc_ty);
        ej.targets[0].arg_count = 2u;
        pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ej);

        (void)acc_ext_id; (void)red_trunc_id; (void)rhs_ext_id; (void)iv_trunc_id;
    }

    free(in_dag);
    free(load_base);
    free(load_eb);
    return true;

red_fail:
    free(in_dag);
    free(load_base);
    free(load_eb);
    return false;
}

bool pir_opt_loop_vec(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len < 2u) return false;
    if (!target || target->ptr_bytes != 8u || target->caps.max_simd_bits < 128u) return false;

    bool any_changed = false;
    /* Vectorize at most 16 loops per function (rebuild CFG/loops cleanly after each). */
    for (uint32_t round = 0u; round < 16u; ++round) {
        PirCfg cfg;
        PirDom dom;
        PirLoopInfo li;
        pir_cfg_build(&cfg, fn);
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        bool changed = false;
        for (uint32_t i = 0u; i < li.loops.len; ++i) {
            if (try_vectorize_loop(mod, fn, target, &cfg, &li.loops.data[i]) ||
                try_vectorize_reduction_loop(mod, fn, &cfg, &li.loops.data[i])) {
                changed = true;
                any_changed = true;
                break;
            }
        }

        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        if (!changed) break;
    }
    return any_changed;
}
