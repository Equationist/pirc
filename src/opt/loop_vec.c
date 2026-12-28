/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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
#include "target/target.h"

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
    bool       is_vec_op;     /* lane-wise vectorizable op or load/store */
    bool       is_inv_hoist;  /* alias-free loop-invariant load or pure scalar op hoisted to vpre */
    PirOperand mem_base;      /* loop-invariant base ptr (for load/store) */
    PirOperand mem_row_off;   /* optional loop-invariant i64/i32 element row offset (or byte offset if row_is_bytes) */
    bool       has_row_off;
    bool       row_neg;       /* true for `iv - row_off` (negated loop-invariant offset) */
    bool       row_is_bytes;  /* true when mem_row_off is already a byte offset */
    PirOperand mem_row_off2;  /* optional second loop-invariant i64 element row offset */
    bool       has_row_off2;
    bool       row_neg2;      /* true for `(iv +/- row_off) - row_off2` */
    uint8_t    row_shift;     /* extra log2 shift on row_off (1 for pair-scaled row_off) */
    uint32_t   mem_elem_bytes;/* per-access scalar element size in bytes (1, 2, 4, or 8) */
    int64_t    mem_delta;     /* constant element index offset (e.g. -1 for 1-based arrays) */
    int64_t    mem_byte_stride; /* 0 = unit stride; > elem_bytes = constant non-unit byte stride */
    bool       is_rev;        /* true for negative stride (`inv - iv`, `inv - 2*iv`, or `p--`) */
    bool       is_s2_single;  /* true for unpaired stride-2 load (requires +1 scalar tail guard) */
    bool       has_pair;      /* stride-2 paired load/store */
    bool       pair_is_hi;    /* true for odd partner (d0 + 1), false for even (d0) */
    uint32_t   pair_other;    /* body index of stride-2 partner */
    uint8_t    mem_ptr_iv_plus1; /* 0 = IV-indexed; 1..LV_MAX_PTR_IVS = pointer IV index + 1 */
} BodyInstInfo;

typedef struct {
    PirOperand base;
    PirOperand row_off;
    bool       has_row_off;
    bool       row_neg;
    bool       row_is_bytes;
    PirOperand row_off2;
    bool       has_row_off2;
    bool       row_neg2;
    uint8_t    row_shift;
    uint32_t   elem_bytes;
    int64_t    delta;
    int64_t    byte_stride;   /* 0 = unit stride; > elem_bytes = constant non-unit byte stride */
    bool       is_rev;
    bool       is_s2_single;
    uint8_t    ptr_iv_plus1;  /* 0 = IV-indexed; 1..LV_MAX_PTR_IVS = pointer IV index + 1 */
    uint8_t    tbaa;          /* PIR_TBAA_* tag (0 = aliases-all) */
} MemAccessDesc;

typedef struct {
    PirOperand scalar_op;
    PirType    vec_ty;
    PirValueId splat_val;
} SplatEntry;

static inline PirType lv_op_type(const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        return fn->values.data[op.u.val].type;
    }
    return op.type;
}

static bool lv_find_last_non_dbg_before_term(const PirFunction *fn, const PirBlock *blk,
                                             uint32_t *out_idx) {
    if (blk->insts.len < 2u) return false;
    uint32_t idx = pir_block_prev_non_dbg(fn, blk, blk->insts.len - 1u);
    if (idx == UINT32_MAX) return false;
    *out_idx = idx;
    return true;
}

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

static bool is_vectorizable_elem_type(const PirTargetSpec *target, PirType ty,
                                      uint32_t *out_bytes, uint32_t *out_vf) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    uint16_t pref_bits = pir_target_prefer_vec_bits(target);
    uint32_t vec_bits = 128u;
    if (pref_bits >= 512u)      vec_bits = 512u;
    else if (pref_bits >= 256u) vec_bits = 256u;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:  *out_bytes = 1u; *out_vf = vec_bits / 8u;  return true;
        case PIR_SCALAR_I16: *out_bytes = 2u; *out_vf = vec_bits / 16u; return true;
        case PIR_SCALAR_F32:
            if (target && !target->caps.has_hw_vec_f32) return false;
            *out_bytes = 4u; *out_vf = vec_bits / 32u; return true;
        case PIR_SCALAR_I32: *out_bytes = 4u; *out_vf = vec_bits / 32u; return true;
        case PIR_SCALAR_F64: *out_bytes = 8u; *out_vf = vec_bits / 64u; return true;
        case PIR_SCALAR_I64: *out_bytes = 8u; *out_vf = vec_bits / 64u; return true;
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
    if (op.kind == PIR_OPER_SYM && !op.u.sym.is_func) {
        return pir_type_ptr_as(pir_mod_global_addrspace(mod, &op));
    }
    if (op.type.kind == PIR_TYPE_SCALAR && op.type.u.scalar == PIR_SCALAR_PTR) {
        return op.type;
    }
    return pir_type_scalar(PIR_SCALAR_PTR);
}

static PirOperand lv_materialize_sym_base(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                          PirOperand op, PirType bptr_ty, uint32_t sline) {
    if (op.kind == PIR_OPER_SYM && bptr_ty.addrspace != 0u) {
        PirValueId av = pir_fn_new_val(mod, fn, "vba", bptr_ty, bid, PIR_INVALID_ID, 0u);
        PirInst ai = pir_make_inst(PIR_OP_ADDR, bptr_ty, sline, 0u);
        ai.operands = pir_alloc_ops(mod, 1u);
        ai.operands[0] = op;
        ai.operand_count = 1u;
        ai.results[0] = av;
        pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ai);
        return pir_op_val(av, bptr_ty);
    }
    return op;
}

static PirVecType vec_type_for_scalar_lane(PirScalarType sc, uint32_t vf) {
    /* 512-bit vectors (AVX-512) */
    if (vf == 64u && sc == PIR_SCALAR_I8)  return PIR_VEC_V64I8;
    if (vf == 32u && sc == PIR_SCALAR_I16) return PIR_VEC_V32I16;
    if (vf == 16u && sc == PIR_SCALAR_I32) return PIR_VEC_V16I32;
    if (vf == 16u && sc == PIR_SCALAR_F32) return PIR_VEC_V16F32;
    if (vf == 8u  && sc == PIR_SCALAR_I64) return PIR_VEC_V8I64;
    if (vf == 8u  && sc == PIR_SCALAR_F64) return PIR_VEC_V8F64;
    /* 256-bit vectors (AVX2) */
    if (vf == 32u && sc == PIR_SCALAR_I8)  return PIR_VEC_V32I8;
    if (vf == 16u && sc == PIR_SCALAR_I16) return PIR_VEC_V16I16;
    if (vf == 8u  && sc == PIR_SCALAR_I32) return PIR_VEC_V8I32;
    if (vf == 8u  && sc == PIR_SCALAR_F32) return PIR_VEC_V8F32;
    if (vf == 4u  && sc == PIR_SCALAR_I64) return PIR_VEC_V4I64;
    if (vf == 4u  && sc == PIR_SCALAR_F64) return PIR_VEC_V4F64;
    /* 128-bit & 64-bit vectors (SSE2 / NEON / WASM) */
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

/* Match `iv` or `2*iv` (shl 1 / mul 2), optionally through sext/zext. */
static bool match_iv_scaled(const PirFunction *fn, PirBlockId body_bid,
                            PirValueId iv, bool is_signed, bool allow_ext,
                            PirOperand op, uint32_t *out_scale,
                            bool *out_zext_signed, PirInstId *out_ext,
                            PirInstId *out_scale_id) {
    *out_scale    = 1u;
    *out_scale_id = PIR_INVALID_ID;
    if (op.kind != PIR_OPER_VAL) return false;
    PirValueId v = op.u.val;
    if (v == iv) return true;

    PirOpcode expect_ext = is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT;
    /* Check direct `shl/mul(inner, 2)` where inner is `iv` or `ext(iv)`. */
    if (v < fn->values.len && fn->values.data[v].def_inst != PIR_INVALID_ID &&
        fn->values.data[v].def_block == body_bid) {
        PirInstId id = fn->values.data[v].def_inst;
        const PirInst *ins = &fn->insts.data[id];
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            PirOperand base_op;
            bool is_x2 = false;
            uint64_t c = 0u;
            if (ins->op == PIR_OP_SHL && ins->operand_count == 2u &&
                ins->operands[0].kind == PIR_OPER_VAL &&
                op_is_imm_u64(ins->operands[1], &c) && c == 1u) {
                base_op = ins->operands[0]; is_x2 = true;
            } else if (ins->op == PIR_OP_MUL && ins->operand_count == 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    op_is_imm_u64(ins->operands[1], &c) && c == 2u) {
                    base_op = ins->operands[0]; is_x2 = true;
                } else if (ins->operands[1].kind == PIR_OPER_VAL &&
                           op_is_imm_u64(ins->operands[0], &c) && c == 2u) {
                    base_op = ins->operands[1]; is_x2 = true;
                }
            }
            if (is_x2) {
                if (base_op.u.val == iv) {
                    *out_scale    = 2u;
                    *out_scale_id = id;
                    return true;
                }
                if (allow_ext && base_op.u.val < fn->values.len &&
                    fn->values.data[base_op.u.val].def_inst != PIR_INVALID_ID &&
                    fn->values.data[base_op.u.val].def_block == body_bid) {
                    PirInstId xid = fn->values.data[base_op.u.val].def_inst;
                    const PirInst *xins = &fn->insts.data[xid];
                    if ((xins->op == expect_ext || (is_signed && xins->op == PIR_OP_ZEXT)) &&
                        xins->operand_count == 1u &&
                        xins->operands[0].kind == PIR_OPER_VAL && xins->operands[0].u.val == iv) {
                        if (is_signed && xins->op == PIR_OP_ZEXT && out_zext_signed) {
                            *out_zext_signed = true;
                        }
                        *out_ext      = xid;
                        *out_scale    = 2u;
                        *out_scale_id = id;
                        return true;
                    }
                }
            }
            if (allow_ext && (ins->op == expect_ext || (is_signed && ins->op == PIR_OP_ZEXT)) &&
                ins->operand_count == 1u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == iv) {
                if (is_signed && ins->op == PIR_OP_ZEXT && out_zext_signed) {
                    *out_zext_signed = true;
                }
                *out_ext = id;
                return true;
            }
        }
    }
    return false;
}

/* Match `(scale * iv) + const_delta` (scale in {1, 2}, with optional sext/zext matching
 * `is_signed`, either outside `sext(add(2*iv, C))` or inside `add(2*sext(iv), C)`). */
static bool match_iv_plus_const(const PirFunction *fn, PirBlockId body_bid,
                                PirValueId iv, bool is_signed, PirOperand idx_op,
                                int64_t *out_delta, uint32_t *out_scale,
                                bool *out_narrow_shift, bool *out_zext_signed,
                                PirInstId *out_ext, PirInstId *out_adj,
                                PirInstId *out_scale_id) {
    *out_delta        = 0;
    *out_scale        = 1u;
    *out_narrow_shift = false;
    if (out_zext_signed) *out_zext_signed = false;
    *out_ext          = PIR_INVALID_ID;
    *out_adj          = PIR_INVALID_ID;
    *out_scale_id     = PIR_INVALID_ID;
    if (idx_op.kind != PIR_OPER_VAL) return false;
    PirValueId cur = idx_op.u.val;
    if (cur == iv) return true;

    PirOpcode expect_ext = is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT;
    bool saw_ext = false;
    /* Unwrap optional sext/zext of i32 IV (or i32 IV*scale + const) to i64.
     * For signed IVs, also accept zext (e.g. GVN-narrowed non-negative `iv - 1`)
     * by recording `*out_zext_signed` so the vector preheader guards `scale*iv + delta >= 0`. */
    if (cur < fn->values.len && fn->values.data[cur].def_inst != PIR_INVALID_ID &&
        fn->values.data[cur].def_block == body_bid) {
        PirInstId xid = fn->values.data[cur].def_inst;
        const PirInst *xins = &fn->insts.data[xid];
        if ((xins->op == expect_ext || (is_signed && xins->op == PIR_OP_ZEXT)) &&
            xins->operand_count == 1u && xins->operands[0].kind == PIR_OPER_VAL) {
            if (is_signed && xins->op == PIR_OP_ZEXT && out_zext_signed) {
                *out_zext_signed = true;
            }
            *out_ext = xid;
            saw_ext  = true;
            cur = xins->operands[0].u.val;
            if (cur == iv) return true;
        }
    }

    /* Direct `2 * iv` or `2 * ext(iv)` without constant delta */
    {
        uint32_t sc = 1u;
        PirInstId xid2 = PIR_INVALID_ID, sid2 = PIR_INVALID_ID;
        if (match_iv_scaled(fn, body_bid, iv, is_signed, !saw_ext,
                            pir_op_val(cur, fn->values.data[cur].type),
                            &sc, out_zext_signed, &xid2, &sid2)) {
            if (xid2 != PIR_INVALID_ID) *out_ext = xid2;
            *out_scale        = sc;
            *out_scale_id     = sid2;
            *out_narrow_shift = (saw_ext && sc > 1u);
            return true;
        }
    }

    /* Allow `add/sub (scale*iv), C` or `add/sub (scale*ext(iv)), C`. */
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
                uint32_t sc = 1u;
                PirInstId xid2 = PIR_INVALID_ID, sid2 = PIR_INVALID_ID;
                if (match_iv_scaled(fn, body_bid, iv, is_signed, !saw_ext, var_op,
                                    &sc, out_zext_signed, &xid2, &sid2)) {
                    if (xid2 != PIR_INVALID_ID) *out_ext = xid2;
                    *out_delta        = c;
                    *out_scale        = sc;
                    *out_scale_id     = sid2;
                    *out_narrow_shift = saw_ext;
                    *out_adj          = aid;
                    return true;
                }
            }
        }
    }
    return false;
}

/* Check if `off_op` equals `(((row_off +/-)? (row_off2 +/-)? (+/- stride*iv) + delta) * elem_bytes (+ C * elem_bytes))`
 * with `stride` in {1, 2}, including reverse-stride `inv - iv` and `inv - (2*iv + C)`. */
static bool match_unit_stride_offset(const PirFunction *fn, const PirLoop *loop, PirBlockId body_bid,
                                     PirValueId iv, bool is_signed, uint32_t elem_bytes,
                                     bool allow_stride2,
                                     PirOperand off_op, PirOperand *out_row_off, bool *out_has_row,
                                     bool *out_row_neg, PirOperand *out_row_off2, bool *out_has_row2,
                                     bool *out_row_neg2, uint8_t *out_row_shift, uint32_t *out_elem_stride,
                                     bool *out_is_rev, int64_t *out_delta, int64_t *out_narrow_delta,
                                     int64_t *out_var_delta, bool *out_narrow_shift,
                                     uint32_t *out_narrow_scale, bool *out_zext_signed,
                                     PirInstId *out_inst1, PirInstId *out_inst2,
                                     PirInstId *out_inst3, PirInstId *out_inst4,
                                     PirInstId *out_inst5, PirInstId *out_inst6,
                                     PirInstId *out_inst7) {
    memset(out_row_off, 0, sizeof(*out_row_off));
    *out_has_row      = false;
    *out_row_neg      = false;
    if (out_row_off2) memset(out_row_off2, 0, sizeof(*out_row_off2));
    if (out_has_row2) *out_has_row2 = false;
    if (out_row_neg2) *out_row_neg2 = false;
    *out_row_shift    = 0u;
    *out_elem_stride  = 1u;
    if (out_is_rev) *out_is_rev = false;
    *out_delta        = 0;
    *out_narrow_delta = 0;
    if (out_var_delta) *out_var_delta = 0;
    *out_narrow_shift = false;
    *out_narrow_scale = 1u;
    if (out_zext_signed) *out_zext_signed = false;
    *out_inst1        = PIR_INVALID_ID;
    *out_inst2        = PIR_INVALID_ID;
    *out_inst3        = PIR_INVALID_ID;
    *out_inst4        = PIR_INVALID_ID;
    *out_inst5        = PIR_INVALID_ID;
    *out_inst6        = PIR_INVALID_ID;
    if (out_inst7) *out_inst7 = PIR_INVALID_ID;

    /* Peel optional outer 64-bit constant byte adjustment: add/sub.i64(scaled_off, C*elem_bytes). */
    int64_t outer_byte_delta = 0;
    if (off_op.kind == PIR_OPER_VAL && off_op.u.val < fn->values.len) {
        const PirValueDef *ovd = &fn->values.data[off_op.u.val];
        if (ovd->def_inst != PIR_INVALID_ID && ovd->def_block == body_bid) {
            const PirInst *oins = &fn->insts.data[ovd->def_inst];
            if ((oins->op == PIR_OP_ADD || oins->op == PIR_OP_SUB) && oins->operand_count == 2u &&
                oins->ty.kind == PIR_TYPE_SCALAR && oins->ty.u.scalar == PIR_SCALAR_I64 &&
                (oins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                PirOperand inner_off;
                int64_t bc = 0;
                bool matched_outer = false;
                if (oins->operands[0].kind == PIR_OPER_VAL && op_is_imm_i64(fn, oins->operands[1], &bc)) {
                    inner_off = oins->operands[0];
                    if (oins->op == PIR_OP_SUB) {
                        if (bc != INT64_MIN) { bc = -bc; matched_outer = true; }
                    } else {
                        matched_outer = true;
                    }
                } else if (oins->op == PIR_OP_ADD && oins->operands[1].kind == PIR_OPER_VAL &&
                           op_is_imm_i64(fn, oins->operands[0], &bc)) {
                    inner_off = oins->operands[1];
                    matched_outer = true;
                }
                if (matched_outer && bc != 0 && (bc % (int64_t)elem_bytes) == 0) {
                    int64_t ed = bc / (int64_t)elem_bytes;
                    if (ed >= -1048576 && ed <= 1048576) {
                        outer_byte_delta = ed;
                        *out_inst5 = ovd->def_inst;
                        off_op = inner_off;
                    }
                }
            }
        }
    }

    /* Peel optional outer 64-bit negation: sub.i64(0, scaled_off) (e.g. -(i * 2)). */
    bool outer_neg = false;
    PirInstId outer_neg_id = PIR_INVALID_ID;
    if (out_is_rev && elem_bytes > 1u &&
        off_op.kind == PIR_OPER_VAL && off_op.u.val < fn->values.len) {
        const PirValueDef *nvd = &fn->values.data[off_op.u.val];
        if (nvd->def_inst != PIR_INVALID_ID && nvd->def_block == body_bid) {
            const PirInst *nins = &fn->insts.data[nvd->def_inst];
            int64_t zc = 1;
            if (nins->op == PIR_OP_SUB && nins->operand_count == 2u &&
                nins->ty.kind == PIR_TYPE_SCALAR && nins->ty.u.scalar == PIR_SCALAR_I64 &&
                (nins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                op_is_imm_i64(fn, nins->operands[0], &zc) && zc == 0 &&
                nins->operands[1].kind == PIR_OPER_VAL) {
                outer_neg    = true;
                outer_neg_id = nvd->def_inst;
                off_op       = nins->operands[1];
            }
        }
    }

    PirOperand idx_op;
    uint32_t byte_scale = 1u;
    bool neg_scale = false;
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
            if (op_is_imm_u64(ins->operands[1], &sh)) {
                if (sh == (uint64_t)shift_expect) {
                    idx_op = ins->operands[0]; matched = true;
                } else if (allow_stride2 && sh == (uint64_t)(shift_expect + 1u)) {
                    idx_op = ins->operands[0]; byte_scale = 2u; matched = true;
                }
            }
        } else if (ins->op == PIR_OP_MUL && ins->operand_count == 2u) {
            int64_t sc = 0;
            for (uint32_t s = 0u; s < 2u && !matched; ++s) {
                if (!op_is_imm_i64(fn, ins->operands[s], &sc)) continue;
                int64_t eb_s = (int64_t)elem_bytes;
                if (sc == eb_s) {
                    idx_op = ins->operands[1u - s]; matched = true;
                } else if (allow_stride2 && sc == eb_s * 2) {
                    idx_op = ins->operands[1u - s]; byte_scale = 2u; matched = true;
                } else if (out_is_rev && !outer_neg && sc == -eb_s) {
                    idx_op = ins->operands[1u - s]; neg_scale = true; matched = true;
                } else if (out_is_rev && !outer_neg && allow_stride2 && sc == -eb_s * 2) {
                    idx_op = ins->operands[1u - s]; byte_scale = 2u; neg_scale = true; matched = true;
                }
            }
        }
        if (!matched) return false;
        *out_inst1 = vd->def_inst;
    }

    uint32_t iv_scale = 1u;
    if (match_iv_plus_const(fn, body_bid, iv, is_signed, idx_op, out_delta, &iv_scale,
                            out_narrow_shift, out_zext_signed, out_inst2, out_inst3, out_inst6)) {
        uint32_t total_stride = byte_scale * iv_scale;
        if (total_stride > (allow_stride2 ? 2u : 1u)) return false;
        bool is_neg = outer_neg || neg_scale;
        int64_t d_var = *out_delta;
        int64_t eff_d = is_neg ? -d_var : d_var;
        int64_t comb = eff_d * (int64_t)byte_scale + outer_byte_delta;
        if (comb < -1048576 || comb > 1048576) return false;
        *out_elem_stride  = total_stride;
        if (out_is_rev) *out_is_rev = is_neg;
        *out_narrow_delta = d_var;
        if (out_var_delta) *out_var_delta = d_var;
        *out_narrow_scale = iv_scale;
        *out_delta = comb;
        if (outer_neg) *out_inst4 = outer_neg_id;
        return true;
    }
    if (outer_neg || neg_scale) return false;

    /* Allow 2D/strided outer row offset and reverse-stride offsets:
     *   (a) add/sub.i64 row_off, (iv_scale*iv + delta)  [including inv - var and const - var]
     *   (b) sext.i64(add/sub.i32 (iv_scale*iv + d_var), row_off) (with optional outer +/- const delta) */
    if (idx_op.kind == PIR_OPER_VAL && idx_op.u.val < fn->values.len &&
        fn->values.data[idx_op.u.val].def_inst != PIR_INVALID_ID &&
        fn->values.data[idx_op.u.val].def_block == body_bid) {
        PirInstId rid = fn->values.data[idx_op.u.val].def_inst;
        const PirInst *rins = &fn->insts.data[rid];
        if ((rins->op == PIR_OP_ADD || rins->op == PIR_OP_SUB) && rins->operand_count == 2u &&
            rins->ty.kind == PIR_TYPE_SCALAR && rins->ty.u.scalar == PIR_SCALAR_I64 &&
            (rins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
            uint32_t first_side = (rins->op == PIR_OP_SUB && !out_is_rev) ? 1u : 0u;
            for (uint32_t side = first_side; side < 2u; ++side) {
                PirOperand inv_op = rins->operands[side];
                PirOperand var_op = rins->operands[1u - side];
                bool is_rev_sub = (rins->op == PIR_OP_SUB && side == 0u);
                int64_t c_imm = 0;
                bool inv_is_val = (inv_op.kind == PIR_OPER_VAL && operand_outside_loop(fn, loop, inv_op));
                bool inv_is_imm = (!inv_is_val && is_rev_sub && op_is_imm_i64(fn, inv_op, &c_imm) &&
                                   c_imm >= -1048576 && c_imm <= 1048576);
                if ((inv_is_val || inv_is_imm) &&
                    match_iv_plus_const(fn, body_bid, iv, is_signed, var_op,
                                        out_delta, &iv_scale, out_narrow_shift, out_zext_signed,
                                        out_inst2, out_inst3, out_inst6)) {
                    uint32_t total_stride = byte_scale * iv_scale;
                    if (total_stride > (allow_stride2 ? 2u : 1u)) return false;
                    int64_t d_var = *out_delta;
                    int64_t eff_d = is_rev_sub ? (c_imm - d_var) : d_var;
                    int64_t comb = eff_d * (int64_t)byte_scale + outer_byte_delta;
                    if (comb < -1048576 || comb > 1048576) return false;
                    *out_elem_stride  = total_stride;
                    if (out_is_rev) *out_is_rev = is_rev_sub;
                    *out_narrow_delta = d_var;
                    if (out_var_delta) *out_var_delta = d_var;
                    *out_narrow_scale = iv_scale;
                    *out_delta     = comb;
                    if (inv_is_val) {
                        *out_row_off = inv_op;
                        *out_has_row = true;
                    }
                    *out_row_neg   = (!is_rev_sub && rins->op == PIR_OP_SUB);
                    *out_row_shift = (byte_scale == 2u) ? 1u : 0u;
                    *out_inst4     = rid;
                    return true;
                }
                /* Two chained loop-invariant i64 offsets: (iv +/- inv1) +/- inv2 (e.g. z[i - stride - n]). */
                if (!is_rev_sub && out_row_off2 && out_has_row2 && out_row_neg2 &&
                    inv_op.kind == PIR_OPER_VAL && operand_outside_loop(fn, loop, inv_op) &&
                    var_op.kind == PIR_OPER_VAL && var_op.u.val < fn->values.len &&
                    fn->values.data[var_op.u.val].def_inst != PIR_INVALID_ID &&
                    fn->values.data[var_op.u.val].def_block == body_bid) {
                    PirInstId rid2 = fn->values.data[var_op.u.val].def_inst;
                    const PirInst *rins2 = &fn->insts.data[rid2];
                    if ((rins2->op == PIR_OP_ADD || rins2->op == PIR_OP_SUB) && rins2->operand_count == 2u &&
                        rins2->ty.kind == PIR_TYPE_SCALAR && rins2->ty.u.scalar == PIR_SCALAR_I64 &&
                        (rins2->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                        uint32_t first_side2 = (rins2->op == PIR_OP_SUB) ? 1u : 0u;
                        for (uint32_t side2 = first_side2; side2 < 2u; ++side2) {
                            PirOperand inv_op2 = rins2->operands[side2];
                            PirOperand var_op2 = rins2->operands[1u - side2];
                            if (inv_op2.kind == PIR_OPER_VAL && operand_outside_loop(fn, loop, inv_op2) &&
                                match_iv_plus_const(fn, body_bid, iv, is_signed, var_op2,
                                                    out_delta, &iv_scale, out_narrow_shift, out_zext_signed,
                                                    out_inst2, out_inst3, out_inst6)) {
                                uint32_t total_stride = byte_scale * iv_scale;
                                if (total_stride > (allow_stride2 ? 2u : 1u)) return false;
                                *out_elem_stride  = total_stride;
                                *out_narrow_delta = *out_delta;
                                if (out_var_delta) *out_var_delta = *out_delta;
                                *out_narrow_scale = iv_scale;
                                int64_t comb = (*out_delta) * (int64_t)byte_scale + outer_byte_delta;
                                if (comb < -1048576 || comb > 1048576) return false;
                                *out_delta     = comb;
                                *out_row_off   = inv_op2;
                                *out_has_row   = true;
                                *out_row_neg   = (rins2->op == PIR_OP_SUB);
                                *out_row_off2  = inv_op;
                                *out_has_row2  = true;
                                *out_row_neg2  = (rins->op == PIR_OP_SUB);
                                *out_row_shift = (byte_scale == 2u) ? 1u : 0u;
                                *out_inst4     = rid;
                                if (out_inst7) *out_inst7 = rid2;
                                return true;
                            }
                        }
                    }
                }
            }
        } else if (is_signed && rins->op == PIR_OP_SEXT && rins->operand_count == 1u &&
                   rins->ty.kind == PIR_TYPE_SCALAR && rins->ty.u.scalar == PIR_SCALAR_I64 &&
                   rins->operands[0].kind == PIR_OPER_VAL &&
                   rins->operands[0].u.val < fn->values.len &&
                   fn->values.data[rins->operands[0].u.val].def_inst != PIR_INVALID_ID &&
                   fn->values.data[rins->operands[0].u.val].def_block == body_bid) {
            PirInstId nid = fn->values.data[rins->operands[0].u.val].def_inst;
            const PirInst *nins = &fn->insts.data[nid];
            int64_t delta = 0;
            PirInstId adj_id = PIR_INVALID_ID;
            /* Optional outer +const / -const in i32: (iv +/- row_off) +/- delta or (row_off - var) +/- delta */
            if ((nins->op == PIR_OP_ADD || nins->op == PIR_OP_SUB) && nins->operand_count == 2u &&
                nins->ty.kind == PIR_TYPE_SCALAR && nins->ty.u.scalar == PIR_SCALAR_I32 &&
                (nins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                PirOperand inner_op;
                int64_t c = 0;
                bool has_c = false;
                if (nins->operands[0].kind == PIR_OPER_VAL && op_is_imm_i64(fn, nins->operands[1], &c)) {
                    inner_op = nins->operands[0];
                    delta = (nins->op == PIR_OP_SUB) ? -c : c;
                    has_c = true;
                } else if (nins->op == PIR_OP_ADD && nins->operands[1].kind == PIR_OPER_VAL &&
                           op_is_imm_i64(fn, nins->operands[0], &c)) {
                    inner_op = nins->operands[1];
                    delta = c;
                    has_c = true;
                }
                if (has_c && delta >= -1048576 && delta <= 1048576 &&
                    inner_op.u.val < fn->values.len &&
                    fn->values.data[inner_op.u.val].def_inst != PIR_INVALID_ID &&
                    fn->values.data[inner_op.u.val].def_block == body_bid) {
                    adj_id = nid;
                    nid = fn->values.data[inner_op.u.val].def_inst;
                    nins = &fn->insts.data[nid];
                } else if (has_c) {
                    return false;
                }
            }
            if ((nins->op == PIR_OP_ADD || nins->op == PIR_OP_SUB) && nins->operand_count == 2u &&
                nins->ty.kind == PIR_TYPE_SCALAR && nins->ty.u.scalar == PIR_SCALAR_I32 &&
                (nins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                uint32_t first_side = (nins->op == PIR_OP_SUB && !out_is_rev) ? 1u : 0u;
                for (uint32_t side = first_side; side < 2u; ++side) {
                    PirOperand inv_op = nins->operands[side];
                    PirOperand var_op = nins->operands[1u - side];
                    bool is_rev_sub = (nins->op == PIR_OP_SUB && side == 0u);
                    int64_t c_imm = 0;
                    bool inv_is_val = (inv_op.kind == PIR_OPER_VAL && operand_outside_loop(fn, loop, inv_op));
                    bool inv_is_imm = (!inv_is_val && is_rev_sub && op_is_imm_i64(fn, inv_op, &c_imm) &&
                                       c_imm >= -1048576 && c_imm <= 1048576 &&
                                       (adj_id == PIR_INVALID_ID || c_imm == 0));
                    if (!inv_is_val && !inv_is_imm) continue;
                    int64_t d_var = 0;
                    uint32_t v_sc = 1u;
                    bool dummy_ns = false, dummy_zs = false;
                    PirInstId v_ext = PIR_INVALID_ID, v_adj = PIR_INVALID_ID, v_sc_id = PIR_INVALID_ID;
                    if (!match_iv_plus_const(fn, body_bid, iv, is_signed, var_op,
                                             &d_var, &v_sc, &dummy_ns, &dummy_zs,
                                             &v_ext, &v_adj, &v_sc_id)) {
                        continue;
                    }
                    if (v_ext != PIR_INVALID_ID || dummy_zs) continue;
                    uint32_t total_stride = byte_scale * v_sc;
                    if (total_stride > (allow_stride2 ? 2u : 1u)) continue;
                    int64_t row_d = is_rev_sub ? (delta + c_imm - d_var) : (delta + d_var);
                    int64_t comb = row_d * (int64_t)byte_scale + outer_byte_delta;
                    if (row_d < -1048576 || row_d > 1048576 || comb < -1048576 || comb > 1048576) {
                        continue;
                    }
                    if (out_is_rev) *out_is_rev = is_rev_sub;
                    if (inv_is_val) {
                        *out_row_off = inv_op;
                        *out_has_row = true;
                    }
                    *out_row_neg      = (!is_rev_sub && nins->op == PIR_OP_SUB);
                    *out_row_shift    = (byte_scale == 2u) ? 1u : 0u;
                    *out_elem_stride  = total_stride;
                    *out_narrow_delta = row_d;
                    if (out_var_delta) *out_var_delta = d_var;
                    *out_narrow_scale = v_sc;
                    *out_delta        = comb;
                    *out_narrow_shift = true;
                    *out_inst2        = rid;     /* sext.i64 */
                    *out_inst3        = adj_id;  /* optional i32 +/- delta */
                    *out_inst4        = nid;     /* i32 add/sub with inv_op or const */
                    *out_inst6        = v_sc_id; /* optional i32 shl/mul(iv, 2) */
                    if (out_inst7) *out_inst7 = v_adj; /* optional i32 add/sub(scale*iv, d_var) */
                    return true;
                }
            }
        }
    }
    return false;
}

/* Match `ptr_add base, (((row_off +/-)? (row_off2 +/-)? (+/- stride*iv) + delta) * elem_bytes)` (with optional outer
 * `ptr_add inner, C*elem_bytes` and/or inner un-hoisted `ptr_add inv_base, C*elem_bytes` /
 * `addr @sym`) where the underlying base is loop-invariant. */
static bool match_unit_stride_ptr(const PirModule *mod, const PirFunction *fn, const PirLoop *loop, PirBlockId body_bid,
                                  PirValueId iv, bool is_signed, uint32_t elem_bytes,
                                  bool allow_stride2, PirOperand ptr_op,
                                  PirOperand *out_base, PirOperand *out_row_off, bool *out_has_row,
                                  bool *out_row_neg, PirOperand *out_row_off2, bool *out_has_row2,
                                  bool *out_row_neg2, uint8_t *out_row_shift, uint32_t *out_elem_stride,
                                  bool *out_is_rev, int64_t *out_delta, int64_t *out_narrow_delta,
                                  int64_t *out_var_delta, bool *out_narrow_shift,
                                  uint32_t *out_narrow_scale, bool *out_zext_signed, PirInstId *out_pa,
                                  PirInstId *out_pa2, PirInstId *out_pa3, PirInstId *out_pa4,
                                  PirInstId *out_off1, PirInstId *out_off2,
                                  PirInstId *out_off3, PirInstId *out_off4, PirInstId *out_off5,
                                  PirInstId *out_off6, PirInstId *out_off7) {
    *out_pa2 = PIR_INVALID_ID;
    *out_pa3 = PIR_INVALID_ID;
    *out_pa4 = PIR_INVALID_ID;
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

    int64_t extra_delta = 0;
    PirInstId outer_pa_id = PIR_INVALID_ID;
    /* Step 1: Peel optional outer GVN-folded constant byte offset: ptr_add.i64(inner_ptr, C). */
    {
        int64_t byte_off = 0;
        if (!operand_outside_loop(fn, loop, pa->operands[0]) &&
            op_is_imm_i64(fn, pa->operands[1], &byte_off)) {
            if (byte_off == 0 || (byte_off % (int64_t)elem_bytes) != 0) return false;
            extra_delta = byte_off / (int64_t)elem_bytes;
            outer_pa_id = vd->def_inst;
            if (pa->operands[0].kind != PIR_OPER_VAL) return false;
            PirValueId iv_p = pa->operands[0].u.val;
            if (iv_p >= fn->values.len) return false;
            vd = &fn->values.data[iv_p];
            if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
            pa = &fn->insts.data[vd->def_inst];
            if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) return false;
            if (pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I32) return false;
            if (pir_op_is_tls_sym(mod, &pa->operands[0])) return false;
        }
    }

    /* Step 2: Peel up to 2 inner un-hoisted base modifiers in body_bid:
     *   - ptr_add.i64(base, C*elem_bytes) (left in-loop by LICM free-disp heuristic, e.g. 2D stencils)
     *   - addr @sym (non-TLS global address left in-loop under GP pressure) */
    PirOperand base_op = pa->operands[0];
    PirInstId base_iids[2] = { PIR_INVALID_ID, PIR_INVALID_ID };
    uint32_t nbase_iids = 0u;
    while (!operand_outside_loop(fn, loop, base_op)) {
        if (nbase_iids >= 2u || base_op.kind != PIR_OPER_VAL || base_op.u.val >= fn->values.len) {
            return false;
        }
        const PirValueDef *bvd = &fn->values.data[base_op.u.val];
        if (bvd->def_inst == PIR_INVALID_ID || bvd->def_block != body_bid) return false;
        const PirInst *bi = &fn->insts.data[bvd->def_inst];
        if (bi->op == PIR_OP_PTR_ADD && bi->operand_count == 2u &&
            !(bi->ty.kind == PIR_TYPE_SCALAR && bi->ty.u.scalar == PIR_SCALAR_I32) &&
            !pir_op_is_tls_sym(mod, &bi->operands[0])) {
            int64_t boff = 0;
            if (!op_is_imm_i64(fn, bi->operands[1], &boff) ||
                (boff % (int64_t)elem_bytes) != 0) {
                return false;
            }
            int64_t d = boff / (int64_t)elem_bytes;
            if (d < -1048576 || d > 1048576) return false;
            extra_delta += d;
            base_iids[nbase_iids++] = bvd->def_inst;
            base_op = bi->operands[0];
        } else if (bi->op == PIR_OP_ADDR && bi->operand_count == 1u &&
                   bi->operands[0].kind == PIR_OPER_SYM &&
                   !pir_op_is_tls_sym(mod, &bi->operands[0])) {
            base_iids[nbase_iids++] = bvd->def_inst;
            base_op = bi->operands[0];
            break;
        } else {
            return false;
        }
    }
    if (!operand_outside_loop(fn, loop, base_op) || pir_op_is_tls_sym(mod, &base_op)) return false;

    if (!match_unit_stride_offset(fn, loop, body_bid, iv, is_signed, elem_bytes, allow_stride2,
                                  pa->operands[1], out_row_off, out_has_row, out_row_neg,
                                  out_row_off2, out_has_row2, out_row_neg2, out_row_shift,
                                  out_elem_stride, out_is_rev, out_delta, out_narrow_delta,
                                  out_var_delta, out_narrow_shift, out_narrow_scale, out_zext_signed,
                                  out_off1, out_off2, out_off3, out_off4, out_off5, out_off6, out_off7)) {
        return false;
    }
    if (extra_delta != 0) {
        /* 64-bit ptr_add constant offsets do not affect i32 narrow wraparound. */
        int64_t combined = *out_delta + extra_delta;
        if (combined < -1048576 || combined > 1048576) return false;
        *out_delta = combined;
    }
    *out_pa2  = outer_pa_id;
    *out_pa3  = base_iids[0];
    *out_pa4  = base_iids[1];
    *out_base = base_op;
    *out_pa   = vd->def_inst;
    return true;
}

/* Recursively match linear byte offset `coeff * ext(iv) + const_bytes` inside `body_bid`
 * (handles mul(iv, S), shl(iv, k), add(shl(iv, k1), shl(iv, k2)), add(shl(iv, k), iv),
 * sub(shl(iv, k), iv), etc., for constant-stride vector loads like w_conv1[oc][k][ic] or w_dw[c][k]). */
static bool lv_match_iv_linear_bytes(const PirFunction *fn, PirBlockId body_bid,
                                     PirValueId iv, bool is_signed, PirOperand op,
                                     int64_t *out_coeff, int64_t *out_const,
                                     PirInstId *addr_iids, uint32_t *naddr,
                                     uint32_t depth) {
    if (depth > 5u) return false;
    int64_t cv = 0;
    if (op_is_imm_i64(fn, op, &cv)) {
        *out_coeff = 0;
        *out_const = cv;
        return true;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirValueId v = op.u.val;
    if (v == iv) {
        *out_coeff = 1;
        *out_const = 0;
        return true;
    }
    const PirValueDef *vd = &fn->values.data[v];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
    PirInstId id = vd->def_inst;
    const PirInst *ins = &fn->insts.data[id];
    if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;

    PirOpcode expect_ext = is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT;
    if (ins->op == expect_ext && ins->operand_count == 1u &&
        ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64 &&
        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == iv) {
        *out_coeff = 1;
        *out_const = 0;
        if (*naddr < 16u) addr_iids[(*naddr)++] = id;
        return true;
    }
    if (ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I64) return false;
    if (ins->operand_count != 2u) return false;

    if (ins->op == PIR_OP_SHL) {
        uint64_t sh = 0u;
        if (!op_is_imm_u64(ins->operands[1], &sh) || sh > 10u) return false;
        int64_t c0 = 0, d0 = 0;
        if (!lv_match_iv_linear_bytes(fn, body_bid, iv, is_signed, ins->operands[0],
                                      &c0, &d0, addr_iids, naddr, depth + 1u)) return false;
        if (c0 < -4096 || c0 > 4096 || d0 < -1048576 || d0 > 1048576) return false;
        *out_coeff = c0 << sh;
        *out_const = d0 << sh;
        if (*naddr < 16u) addr_iids[(*naddr)++] = id;
        return true;
    }
    if (ins->op == PIR_OP_MUL) {
        int64_t k = 0;
        PirOperand inner;
        if (op_is_imm_i64(fn, ins->operands[1], &k))      inner = ins->operands[0];
        else if (op_is_imm_i64(fn, ins->operands[0], &k)) inner = ins->operands[1];
        else return false;
        if (k < -4096 || k > 4096) return false;
        int64_t c0 = 0, d0 = 0;
        if (!lv_match_iv_linear_bytes(fn, body_bid, iv, is_signed, inner,
                                      &c0, &d0, addr_iids, naddr, depth + 1u)) return false;
        if (c0 < -4096 || c0 > 4096 || d0 < -1048576 || d0 > 1048576) return false;
        *out_coeff = c0 * k;
        *out_const = d0 * k;
        if (*naddr < 16u) addr_iids[(*naddr)++] = id;
        return true;
    }
    if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) {
        uint32_t saved_n = *naddr;
        int64_t c0 = 0, d0 = 0, c1 = 0, d1 = 0;
        if (lv_match_iv_linear_bytes(fn, body_bid, iv, is_signed, ins->operands[0],
                                     &c0, &d0, addr_iids, naddr, depth + 1u) &&
            lv_match_iv_linear_bytes(fn, body_bid, iv, is_signed, ins->operands[1],
                                     &c1, &d1, addr_iids, naddr, depth + 1u)) {
            int64_t cc = (ins->op == PIR_OP_ADD) ? (c0 + c1) : (c0 - c1);
            int64_t dd = (ins->op == PIR_OP_ADD) ? (d0 + d1) : (d0 - d1);
            if (cc >= -4096 && cc <= 4096 && dd >= -1048576 && dd <= 1048576) {
                *out_coeff = cc;
                *out_const = dd;
                if (*naddr < 16u) addr_iids[(*naddr)++] = id;
                return true;
            }
        }
        *naddr = saved_n;
    }
    return false;
}

/* Match `ptr_add(base, S * ext(iv) + const_bytes)` with constant non-unit byte stride S > eb. */
static bool match_strided_load_ptr(const PirModule *mod, const PirFunction *fn,
                                   const PirLoop *loop, PirBlockId body_bid,
                                   PirValueId iv, bool is_signed, uint32_t elem_bytes,
                                   PirOperand ptr_op, PirOperand *out_base,
                                   int64_t *out_byte_stride, int64_t *out_byte_delta,
                                   PirInstId *addr_iids, uint32_t *out_naddr) {
    *out_naddr = 0u;
    int64_t extra_bytes = 0;
    PirOperand cur = ptr_op;
    const PirInst *pa = NULL;
    PirInstId pa_id = PIR_INVALID_ID;

    PirOperand base_op;
    memset(&base_op, 0, sizeof(base_op));
    for (uint32_t peel = 0u; peel < 3u; ++peel) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) return false;
        const PirValueDef *vd = &fn->values.data[cur.u.val];
        if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
        const PirInst *p = &fn->insts.data[vd->def_inst];
        if (p->op != PIR_OP_PTR_ADD || p->operand_count != 2u) return false;
        if (p->ty.kind == PIR_TYPE_SCALAR && p->ty.u.scalar == PIR_SCALAR_I32) return false;
        if (pir_op_is_tls_sym(mod, &p->operands[0])) return false;

        int64_t c = 0;
        if (!operand_outside_loop(fn, loop, p->operands[0]) &&
            op_is_imm_i64(fn, p->operands[1], &c)) {
            extra_bytes += c;
            if (*out_naddr < 16u) addr_iids[(*out_naddr)++] = vd->def_inst;
            cur = p->operands[0];
            continue;
        }
        pa      = p;
        pa_id   = vd->def_inst;
        base_op = p->operands[0];
        for (uint32_t bp = 0u; bp < 2u && !operand_outside_loop(fn, loop, base_op); ++bp) {
            if (base_op.kind != PIR_OPER_VAL || base_op.u.val >= fn->values.len) return false;
            const PirValueDef *bvd = &fn->values.data[base_op.u.val];
            if (bvd->def_inst == PIR_INVALID_ID || bvd->def_block != body_bid) return false;
            const PirInst *bi = &fn->insts.data[bvd->def_inst];
            int64_t bc = 0;
            if (bi->op == PIR_OP_PTR_ADD && bi->operand_count == 2u &&
                !(bi->ty.kind == PIR_TYPE_SCALAR && bi->ty.u.scalar == PIR_SCALAR_I32) &&
                !pir_op_is_tls_sym(mod, &bi->operands[0]) &&
                op_is_imm_i64(fn, bi->operands[1], &bc)) {
                extra_bytes += bc;
                if (*out_naddr < 16u) addr_iids[(*out_naddr)++] = bvd->def_inst;
                base_op = bi->operands[0];
            } else if (bi->op == PIR_OP_ADDR && bi->operand_count == 1u &&
                       bi->operands[0].kind == PIR_OPER_SYM &&
                       !pir_op_is_tls_sym(mod, &bi->operands[0])) {
                if (*out_naddr < 16u) addr_iids[(*out_naddr)++] = bvd->def_inst;
                base_op = bi->operands[0];
                break;
            } else {
                return false;
            }
        }
        if (!operand_outside_loop(fn, loop, base_op) || pir_op_is_tls_sym(mod, &base_op)) {
            return false;
        }
        break;
    }
    if (!pa || pa_id == PIR_INVALID_ID) return false;

    int64_t stride = 0, cbytes = 0;
    if (!lv_match_iv_linear_bytes(fn, body_bid, iv, is_signed, pa->operands[1],
                                  &stride, &cbytes, addr_iids, out_naddr, 0u)) {
        return false;
    }
    if (stride <= (int64_t)elem_bytes || stride > 4096) return false;
    int64_t total_delta = cbytes + extra_bytes;
    if (total_delta < -1048576 || total_delta > 1048576) return false;
    if (*out_naddr < 16u) addr_iids[(*out_naddr)++] = pa_id;

    *out_base        = base_op;
    *out_byte_stride = stride;
    *out_byte_delta  = total_delta;
    return true;
}

static inline uint32_t lv_elem_shift(uint32_t eb) {
    return (eb == 1u) ? 0u : (eb == 2u) ? 1u : (eb == 4u) ? 2u : 3u;
}

static bool lv_is_vec_cast_op(PirOpcode op) {
    return op == PIR_OP_SEXT   || op == PIR_OP_ZEXT   || op == PIR_OP_TRUNC   ||
           op == PIR_OP_SITOFP || op == PIR_OP_UITOFP ||
           op == PIR_OP_FPEXT  || op == PIR_OP_FPTRUNC ||
           op == PIR_OP_FPTOSI || op == PIR_OP_FPTOUI;
}

static bool lv_is_cmp_op(PirOpcode op) {
    return (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) ||
           (op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE);
}

/* Match an i64 operand known to be a signed or unsigned extension of a <=32-bit integer
 * (or constant fitting in int32_t / uint32_t), enabling native ARM64 NEON smull.2d/umull.2d. */
static bool lv_op_is_ext32_to_i64(const PirFunction *fn, PirOperand op,
                                  bool *out_can_s, bool *out_can_u,
                                  PirOperand *out_narrow) {
    *out_can_s = false;
    *out_can_u = false;
    if (out_narrow) memset(out_narrow, 0, sizeof(*out_narrow));
    int64_t cv = 0;
    if (pir_op_const_i64(fn, op, &cv)) {
        bool fits_s = (cv >= INT32_MIN && cv <= INT32_MAX);
        bool fits_u = (cv >= 0 && (uint64_t)cv <= UINT32_MAX);
        if (!fits_s && !fits_u) return false;
        *out_can_s = fits_s;
        *out_can_u = fits_u;
        if (out_narrow) {
            PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
            if (cv < 0) {
                *out_narrow = pir_op_imm_i(UINT64_C(0) - (uint64_t)cv, true, i32_ty);
            } else {
                *out_narrow = pir_op_imm_i((uint64_t)cv, false, i32_ty);
            }
        }
        return true;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *dins = &fn->insts.data[did];
            if ((dins->op == PIR_OP_SEXT || dins->op == PIR_OP_ZEXT) && dins->operand_count == 1u) {
                PirType st = lv_op_type(fn, dins->operands[0]);
                if (st.kind == PIR_TYPE_SCALAR &&
                    (st.u.scalar == PIR_SCALAR_I32 || st.u.scalar == PIR_SCALAR_I16 ||
                     st.u.scalar == PIR_SCALAR_I8)) {
                    *out_can_s = (dins->op == PIR_OP_SEXT);
                    *out_can_u = (dins->op == PIR_OP_ZEXT);
                    if (out_narrow) *out_narrow = dins->operands[0];
                    return true;
                }
            }
        }
    }
    return false;
}

static bool lv_is_widening_i64_mul(const PirFunction *fn, const PirInst *ins, bool *out_signed) {
    if (ins->op != PIR_OP_MUL || ins->operand_count != 2u ||
        ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I64 ||
        (ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    bool s0 = false, u0 = false, s1 = false, u1 = false;
    if (!lv_op_is_ext32_to_i64(fn, ins->operands[0], &s0, &u0, NULL) ||
        !lv_op_is_ext32_to_i64(fn, ins->operands[1], &s1, &u1, NULL)) {
        return false;
    }
    if (s0 && s1) {
        if (out_signed) *out_signed = true;
        return true;
    }
    if (u0 && u1) {
        if (out_signed) *out_signed = false;
        return true;
    }
    return false;
}

static bool is_vectorizable_lane_op(const PirTargetSpec *target, const PirFunction *fn,
                                    const PirInst *ins) {
    uint32_t trap_flags = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    if ((ins->flags & trap_flags) != 0u) return false;
    if (ins->ty.kind != PIR_TYPE_SCALAR) return false;

    uint32_t dummy_eb = 0u, dummy_vf = 0u;
    if (!is_vectorizable_elem_type(target, ins->ty, &dummy_eb, &dummy_vf)) return false;

    PirScalarType dsc = ins->ty.u.scalar;
    uint32_t dbits = pir_scalar_bits(dsc, 8u);
    PirOpcode op = ins->op;

    if (op == PIR_OP_SEXT || op == PIR_OP_ZEXT || op == PIR_OP_TRUNC) {
        if (ins->operand_count != 1u || !pir_type_is_int(ins->ty)) return false;
        PirType st = lv_op_type(fn, ins->operands[0]);
        if (!is_vectorizable_elem_type(target, st, &dummy_eb, &dummy_vf) || !pir_type_is_int(st)) {
            return false;
        }
        uint32_t sbits = pir_scalar_bits(st.u.scalar, 8u);
        return (op == PIR_OP_TRUNC) ? (dbits < sbits) : (dbits > sbits);
    }
    if (op == PIR_OP_SITOFP || op == PIR_OP_UITOFP) {
        if (ins->operand_count != 1u || !pir_type_is_float(ins->ty)) return false;
        PirType st = lv_op_type(fn, ins->operands[0]);
        if (!is_vectorizable_elem_type(target, st, &dummy_eb, &dummy_vf) || !pir_type_is_int(st)) {
            return false;
        }
        uint32_t sbits = pir_scalar_bits(st.u.scalar, 8u);
        /* Native vector int->fp for equal-width (i32->f32, i64->f64) and narrow->f32 (i8/i16->i32->f32). */
        return (sbits == dbits && (dbits == 32u || dbits == 64u)) ||
               (dbits == 32u && (sbits == 8u || sbits == 16u));
    }
    if (op == PIR_OP_FPEXT || op == PIR_OP_FPTRUNC) {
        if (ins->operand_count != 1u || !pir_type_is_float(ins->ty)) return false;
        PirType st = lv_op_type(fn, ins->operands[0]);
        if (!is_vectorizable_elem_type(target, st, &dummy_eb, &dummy_vf) || !pir_type_is_float(st)) {
            return false;
        }
        return (op == PIR_OP_FPEXT) ? (st.u.scalar == PIR_SCALAR_F32 && dsc == PIR_SCALAR_F64)
                                    : (st.u.scalar == PIR_SCALAR_F64 && dsc == PIR_SCALAR_F32);
    }
    if (op == PIR_OP_FPTOSI || op == PIR_OP_FPTOUI) {
        if (ins->operand_count != 1u || !pir_type_is_int(ins->ty) ||
            (ins->flags & PIR_FLAG_UNSAFE) == 0u) {
            return false;
        }
        PirType st = lv_op_type(fn, ins->operands[0]);
        if (!is_vectorizable_elem_type(target, st, &dummy_eb, &dummy_vf) || !pir_type_is_float(st)) {
            return false;
        }
        uint32_t sbits = pir_scalar_bits(st.u.scalar, 8u);
        return sbits == dbits && (dbits == 32u || dbits == 64u);
    }
    if (op == PIR_OP_FADD || op == PIR_OP_FSUB || op == PIR_OP_FMUL ||
        op == PIR_OP_FDIV || op == PIR_OP_FNEG ||
        (op == PIR_OP_FABS && target && target->caps.has_hw_vec_fabs) ||
        (op == PIR_OP_FMA && target && target->caps.has_hw_vec_fma) ||
        (op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE)) {
        return pir_type_is_float(ins->ty);
    }
    if (op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
        op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR ||
        op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
        (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U)) {
        if (op == PIR_OP_MUL) {
            if (dbits == 8u) return false;
            if (dbits == 64u && target && !target->caps.has_hw_vec_i64_mul) {
                if (!(target->arch == PIR_ARCH_ARM64 && lv_is_widening_i64_mul(fn, ins, NULL))) {
                    return false;
                }
            }
        }
        return pir_type_is_int(ins->ty);
    }
    if (op == PIR_OP_SELECT) {
        return pir_type_is_float(ins->ty) || pir_type_is_int(ins->ty);
    }
    return false;
}

static bool op_same_base(PirOperand a, PirOperand b) {
    return (a.kind == PIR_OPER_VAL || a.kind == PIR_OPER_SYM) && pir_operand_eq_exact(a, b);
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

static inline PirValueId lv_emit_un(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                    PirOpcode op, PirType inst_ty, PirType res_ty,
                                    PirOperand a, const char *name, uint32_t sline) {
    return pir_emit_un(mod, fn, bid, op, inst_ty, res_ty, a, name, sline, 0u);
}

static inline PirValueId lv_emit_bin(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                     PirOpcode op, PirType inst_ty, PirType res_ty, uint32_t flags,
                                     PirOperand a, PirOperand b, const char *name, uint32_t sline) {
    return pir_emit_bin(mod, fn, bid, op, inst_ty, res_ty, flags, a, b, name, sline, 0u);
}

#define LV_MAX_MAY_PAIRS 32u

static bool mem_desc_same_row(const MemAccessDesc *a, const MemAccessDesc *b) {
    if (a->has_row_off != b->has_row_off || a->row_neg != b->row_neg ||
        a->row_is_bytes != b->row_is_bytes ||
        a->has_row_off2 != b->has_row_off2 || a->row_neg2 != b->row_neg2 ||
        a->row_shift != b->row_shift) return false;
    if (a->has_row_off && !op_same_base(a->row_off, b->row_off)) return false;
    if (a->has_row_off2 && !op_same_base(a->row_off2, b->row_off2)) return false;
    return true;
}

static bool mem_desc_eq(const MemAccessDesc *a, const MemAccessDesc *b) {
    return op_same_base(a->base, b->base) && mem_desc_same_row(a, b) &&
           a->elem_bytes == b->elem_bytes && a->delta == b->delta &&
           a->byte_stride == b->byte_stride && a->is_rev == b->is_rev &&
           a->is_s2_single == b->is_s2_single && a->ptr_iv_plus1 == b->ptr_iv_plus1;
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
    if (*cnt >= LV_MAX_MAY_PAIRS) return false;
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
    PirOperand eff = lv_materialize_sym_base(mod, fn, bid, desc->base, bptr_ty, sline);
    if (desc->has_row_off) {
        PirOperand rb = desc->row_off;
        PirType rbt = lv_op_type(fn, rb);
        if (rbt.kind == PIR_TYPE_SCALAR && rbt.u.scalar == PIR_SCALAR_I32) {
            rb = pir_op_val(lv_emit_un(mod, fn, bid, PIR_OP_SEXT, i64_ty, i64_ty, rb, "vr64", sline), i64_ty);
        }
        if (desc->row_neg) {
            rb = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                        pir_op_imm_i(0u, false, i64_ty), rb, "vrn", sline), i64_ty);
        }
        uint32_t rsh = desc->row_is_bytes ? 0u : (shift_amt + (uint32_t)desc->row_shift);
        if (rsh > 0u) {
            rb = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                        rb, pir_op_imm_i((uint64_t)rsh, false, i64_ty), "vrb", sline), i64_ty);
        }
        eff = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty, PIR_FLAG_NONE,
                                     eff, rb, "vrp", sline), bptr_ty);
    }
    if (desc->has_row_off2) {
        PirOperand rb2 = desc->row_off2;
        PirType rbt2 = lv_op_type(fn, rb2);
        if (rbt2.kind == PIR_TYPE_SCALAR && rbt2.u.scalar == PIR_SCALAR_I32) {
            rb2 = pir_op_val(lv_emit_un(mod, fn, bid, PIR_OP_SEXT, i64_ty, i64_ty, rb2, "vr64", sline), i64_ty);
        }
        if (desc->row_neg2) {
            rb2 = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                         pir_op_imm_i(0u, false, i64_ty), rb2, "vrn2", sline), i64_ty);
        }
        uint32_t rsh2 = shift_amt + (uint32_t)desc->row_shift;
        if (rsh2 > 0u) {
            rb2 = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                         rb2, pir_op_imm_i((uint64_t)rsh2, false, i64_ty), "vrb2", sline), i64_ty);
        }
        eff = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty, PIR_FLAG_NONE,
                                     eff, rb2, "vrp2", sline), bptr_ty);
    }
    if (desc->delta != 0) {
        int64_t bd = desc->delta * (int64_t)elem_bytes;
        PirOperand imm = pir_op_imm_i(bd < 0 ? (uint64_t)(-bd) : (uint64_t)bd, bd < 0, i64_ty);
        eff = pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty, PIR_FLAG_NONE,
                                     eff, imm, "vab", sline), bptr_ty);
    }
    return eff;
}

/* Compute the lowest byte address `lo` of the accessed span `[lo, lo + len_op)` for runtime
 * alias checking. Handles forward (`+stride`), reverse (`-stride`), positive constant
 * non-unit byte-stride loads (`byte_stride > 0`), and pointer-IV accesses. */
static PirOperand lv_emit_alias_lo_ptr(PirModule *mod, PirFunction *fn, PirBlockId alias_bid,
                                       const MemAccessDesc *desc, uint32_t loop_stride,
                                       uint32_t iv_step, uint32_t eb, uint32_t sh,
                                       PirOperand init64, PirOperand *init_by_sh, bool *has_init_sh,
                                       PirOperand len_op, const char *tag, uint32_t sline) {
    PirType i64_ty  = pir_type_scalar(PIR_SCALAR_I64);
    PirType ptr0_ty = pir_type_scalar(PIR_SCALAR_PTR);
    if (desc->byte_stride > 0) {
        PirType bptr_ty = base_ptr_type_of(mod, fn, desc->base);
        PirOperand ea = lv_materialize_sym_base(mod, fn, alias_bid, desc->base, bptr_ty, sline);
        if (desc->delta != 0) {
            int64_t bd = desc->delta; /* raw bytes when byte_stride > 0 */
            PirOperand imm = pir_op_imm_i(bd < 0 ? (UINT64_C(0) - (uint64_t)bd) : (uint64_t)bd,
                                          bd < 0, i64_ty);
            ea = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                        PIR_FLAG_NONE, ea, imm, "vab", sline), bptr_ty);
        }
        int64_t init_c = 0;
        if (desc->ptr_iv_plus1 == 0u &&
            !(pir_op_const_i64(fn, init64, &init_c) && init_c == 0)) {
            PirValueId ioff = lv_emit_bin(mod, fn, alias_bid, PIR_OP_MUL, i64_ty, i64_ty,
                                          PIR_FLAG_NONE, init64,
                                          pir_op_imm_i((uint64_t)desc->byte_stride, false, i64_ty),
                                          "vg_si", sline);
            ea = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_PTR_ADD, i64_ty, ptr0_ty,
                                        PIR_FLAG_NONE, ea, pir_op_val(ioff, i64_ty), tag, sline),
                            ptr0_ty);
        }
        return ea;
    }
    uint32_t ish = sh + ((loop_stride == 2u && iv_step == 1u) ? 1u : 0u);
    if (desc->ptr_iv_plus1 == 0u && !has_init_sh[ish]) {
        init_by_sh[ish] = (ish > 0u)
            ? pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                     init64, pir_op_imm_i((uint64_t)ish, false, i64_ty), "vg_ib", sline), i64_ty)
            : init64;
        has_init_sh[ish] = true;
    }
    if (!desc->is_rev) {
        PirOperand ea = emit_vec_eff_base(mod, fn, alias_bid, desc, eb, sh, sline);
        if (desc->ptr_iv_plus1 == 0u) {
            PirValueId pv = lv_emit_bin(mod, fn, alias_bid, PIR_OP_PTR_ADD, i64_ty, ptr0_ty,
                                        PIR_FLAG_NONE, ea, init_by_sh[ish], tag, sline);
            return pir_op_val(pv, ptr0_ty);
        }
        return ea;
    }
    MemAccessDesc d_end = *desc;
    d_end.delta += (loop_stride == 2u && !desc->is_s2_single) ? 2 : 1;
    PirOperand hi = emit_vec_eff_base(mod, fn, alias_bid, &d_end, eb, sh, sline);
    if (desc->ptr_iv_plus1 == 0u) {
        PirValueId ni = lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                    pir_op_imm_i(0u, false, i64_ty), init_by_sh[ish], "vg_ni", sline);
        PirValueId hp = lv_emit_bin(mod, fn, alias_bid, PIR_OP_PTR_ADD, i64_ty, ptr0_ty,
                                    PIR_FLAG_NONE, hi, pir_op_val(ni, i64_ty), "vg_hi", sline);
        hi = pir_op_val(hp, ptr0_ty);
    }
    PirValueId nl = lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                pir_op_imm_i(0u, false, i64_ty), len_op, "vg_nl", sline);
    PirValueId lo = lv_emit_bin(mod, fn, alias_bid, PIR_OP_PTR_ADD, i64_ty, ptr0_ty,
                                PIR_FLAG_NONE, hi, pir_op_val(nl, i64_ty), tag, sline);
    return pir_op_val(lo, ptr0_ty);
}

#define LV_LIN_MAX_TERMS 6u
#define LV_BBOX_MAX_SPAN (INT64_C(1) << 24)

typedef struct {
    PirValueId val;
    int64_t    scale;
    bool       is_sext;
} LvLinTerm;

typedef struct {
    PirOperand root;
    LvLinTerm  terms[LV_LIN_MAX_TERMS];
    uint32_t   nterms;
    int64_t    const_off;
    bool       valid;
} LvPtrKey;

typedef struct {
    MemAccessDesc a;
    MemAccessDesc b;
    uint64_t      extra_a;
    uint64_t      extra_b;
    bool          allow_equal;
} LvAliasBox;

static bool lv_lin_add_const(LvPtrKey *key, int64_t delta) {
    if (delta < -100000000LL || delta > 100000000LL) return false;
    int64_t next = key->const_off + delta;
    if (next < -100000000LL || next > 100000000LL) return false;
    key->const_off = next;
    return true;
}

static bool lv_lin_add_term(LvPtrKey *key, PirValueId val, int64_t scale, bool is_sext) {
    if (scale == 0) return true;
    if (scale < -(INT64_C(1) << 36) || scale > (INT64_C(1) << 36)) return false;
    for (uint32_t i = 0u; i < key->nterms; ++i) {
        if (key->terms[i].val == val && key->terms[i].is_sext == is_sext) {
            int64_t sum = key->terms[i].scale + scale;
            if (sum < -(INT64_C(1) << 36) || sum > (INT64_C(1) << 36)) return false;
            if (sum == 0) {
                for (uint32_t j = i + 1u; j < key->nterms; ++j) {
                    key->terms[j - 1u] = key->terms[j];
                }
                key->nterms--;
            } else {
                key->terms[i].scale = sum;
            }
            return true;
        }
    }
    if (key->nterms >= LV_LIN_MAX_TERMS) return false;
    key->terms[key->nterms].val     = val;
    key->terms[key->nterms].scale   = scale;
    key->terms[key->nterms].is_sext = is_sext;
    key->nterms++;
    return true;
}

static bool lv_decompose_linear_i64(const PirFunction *fn, PirOperand op,
                                    int64_t scale, LvPtrKey *key, uint32_t depth) {
    if (depth > 6u || scale < -(INT64_C(1) << 30) || scale > (INT64_C(1) << 30)) return false;
    int64_t cv = 0;
    if (pir_op_const_i64(fn, op, &cv)) {
        if (cv < -100000000LL || cv > 100000000LL) return false;
        if (scale != 0) {
            int64_t abs_s = (scale < 0) ? -scale : scale;
            int64_t abs_c = (cv < 0) ? -cv : cv;
            if (abs_c > 100000000LL / abs_s) return false;
        }
        return lv_lin_add_const(key, cv * scale);
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) {
        return lv_lin_add_term(key, op.u.val, scale, false);
    }
    const PirInst *ins = &fn->insts.data[did];
    if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return lv_lin_add_term(key, op.u.val, scale, false);
    }
    if (ins->op == PIR_OP_COPY && ins->operand_count == 1u) {
        return lv_decompose_linear_i64(fn, ins->operands[0], scale, key, depth + 1u);
    }
    if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) && ins->operand_count == 2u &&
        ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
        LvPtrKey saved = *key;
        int64_t rhs_scale = (ins->op == PIR_OP_ADD) ? scale : -scale;
        if (lv_decompose_linear_i64(fn, ins->operands[0], scale, key, depth + 1u) &&
            lv_decompose_linear_i64(fn, ins->operands[1], rhs_scale, key, depth + 1u)) {
            return true;
        }
        *key = saved;
        return lv_lin_add_term(key, op.u.val, scale, false);
    }
    if (ins->op == PIR_OP_MUL && ins->operand_count == 2u &&
        ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
        int64_t k = 0;
        PirOperand inner;
        bool has_k = false;
        if (pir_op_const_i64(fn, ins->operands[1], &k)) {
            inner = ins->operands[0]; has_k = true;
        } else if (pir_op_const_i64(fn, ins->operands[0], &k)) {
            inner = ins->operands[1]; has_k = true;
        }
        if (has_k && k >= -1048576LL && k <= 1048576LL) {
            int64_t abs_s = (scale < 0) ? -scale : scale;
            int64_t abs_k = (k < 0) ? -k : k;
            if (abs_k == 0 || abs_s <= (INT64_C(1) << 30) / abs_k) {
                LvPtrKey saved = *key;
                if (lv_decompose_linear_i64(fn, inner, scale * k, key, depth + 1u)) return true;
                *key = saved;
            }
        }
        return lv_lin_add_term(key, op.u.val, scale, false);
    }
    if (ins->op == PIR_OP_SHL && ins->operand_count == 2u &&
        ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
        uint64_t sh = 0u;
        if (op_is_imm_u64(ins->operands[1], &sh) && sh <= 20u) {
            int64_t mul = INT64_C(1) << sh;
            int64_t abs_s = (scale < 0) ? -scale : scale;
            if (abs_s <= (INT64_C(1) << 30) / mul) {
                LvPtrKey saved = *key;
                if (lv_decompose_linear_i64(fn, ins->operands[0], scale * mul, key, depth + 1u)) {
                    return true;
                }
                *key = saved;
            }
        }
        return lv_lin_add_term(key, op.u.val, scale, false);
    }
    if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
        ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
        PirOperand src = ins->operands[0];
        PirType st = lv_op_type(fn, src);
        if (st.kind == PIR_TYPE_SCALAR && st.u.scalar == PIR_SCALAR_I32 &&
            src.kind == PIR_OPER_VAL && src.u.val < fn->values.len) {
            PirInstId sdid = fn->values.data[src.u.val].def_inst;
            if (sdid != PIR_INVALID_ID) {
                const PirInst *sins = &fn->insts.data[sdid];
                if ((sins->op == PIR_OP_ADD || sins->op == PIR_OP_SUB) &&
                    sins->operand_count == 2u &&
                    (sins->flags & (PIR_FLAG_UNSAFE_S | PIR_FLAG_TRAP_S)) != 0u) {
                    int64_t sc = 0;
                    PirOperand su;
                    bool ok_s = false;
                    if (sins->operands[0].kind == PIR_OPER_VAL &&
                        pir_op_const_i64(fn, sins->operands[1], &sc)) {
                        su = sins->operands[0];
                        if (sins->op == PIR_OP_SUB) sc = -sc;
                        ok_s = true;
                    } else if (sins->op == PIR_OP_ADD &&
                               sins->operands[1].kind == PIR_OPER_VAL &&
                               pir_op_const_i64(fn, sins->operands[0], &sc)) {
                        su = sins->operands[1];
                        ok_s = true;
                    }
                    if (ok_s && sc >= -65536LL && sc <= 65536LL) {
                        int64_t abs_s = (scale < 0) ? -scale : scale;
                        int64_t abs_c = (sc < 0) ? -sc : sc;
                        if (abs_c == 0 || abs_s <= 100000000LL / abs_c) {
                            LvPtrKey saved = *key;
                            if (lv_lin_add_const(key, sc * scale) &&
                                lv_lin_add_term(key, su.u.val, scale, true)) {
                                return true;
                            }
                            *key = saved;
                        }
                    }
                }
            }
            return lv_lin_add_term(key, src.u.val, scale, true);
        }
    }
    return lv_lin_add_term(key, op.u.val, scale, false);
}

static bool lv_decompose_mem_ptr_key(const PirFunction *fn, const MemAccessDesc *desc,
                                     LvPtrKey *out) {
    memset(out, 0, sizeof(*out));
    out->root = desc->base;
    for (uint32_t step_i = 0u; step_i < 8u; ++step_i) {
        if (out->root.kind != PIR_OPER_VAL || out->root.u.val >= fn->values.len) break;
        PirInstId did = fn->values.data[out->root.u.val].def_inst;
        if (did == PIR_INVALID_ID) break;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_COPY && ins->operand_count == 1u) {
            out->root = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
            !(ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32)) {
            LvPtrKey saved = *out;
            if (lv_decompose_linear_i64(fn, ins->operands[1], 1, out, 0u)) {
                out->root = ins->operands[0];
                continue;
            }
            *out = saved;
        }
        break;
    }
    if (desc->has_row_off) {
        int64_t rscale = desc->row_is_bytes ? 1 : ((int64_t)desc->elem_bytes << desc->row_shift);
        if (desc->row_neg) rscale = -rscale;
        PirType rbt = lv_op_type(fn, desc->row_off);
        if (rbt.kind == PIR_TYPE_SCALAR && rbt.u.scalar == PIR_SCALAR_I32) {
            int64_t rc = 0;
            if (pir_op_const_i64(fn, desc->row_off, &rc)) {
                if (rc < -65536LL || rc > 65536LL || !lv_lin_add_const(out, rc * rscale)) return false;
            } else if (desc->row_off.kind == PIR_OPER_VAL) {
                if (!lv_lin_add_term(out, desc->row_off.u.val, rscale, true)) return false;
            } else {
                return false;
            }
        } else {
            if (!lv_decompose_linear_i64(fn, desc->row_off, rscale, out, 0u)) return false;
        }
    }
    if (desc->has_row_off2) {
        int64_t rscale2 = (int64_t)desc->elem_bytes << desc->row_shift;
        if (desc->row_neg2) rscale2 = -rscale2;
        PirType rbt2 = lv_op_type(fn, desc->row_off2);
        if (rbt2.kind == PIR_TYPE_SCALAR && rbt2.u.scalar == PIR_SCALAR_I32) {
            int64_t rc2 = 0;
            if (pir_op_const_i64(fn, desc->row_off2, &rc2)) {
                if (rc2 < -65536LL || rc2 > 65536LL || !lv_lin_add_const(out, rc2 * rscale2)) return false;
            } else if (desc->row_off2.kind == PIR_OPER_VAL) {
                if (!lv_lin_add_term(out, desc->row_off2.u.val, rscale2, true)) return false;
            } else {
                return false;
            }
        } else {
            if (!lv_decompose_linear_i64(fn, desc->row_off2, rscale2, out, 0u)) return false;
        }
    }
    int64_t bd = (desc->byte_stride != 0) ? desc->delta : (desc->delta * (int64_t)desc->elem_bytes);
    if (!lv_lin_add_const(out, bd)) return false;

    /* Canonical insertion sort on terms by (val, is_sext). */
    for (uint32_t i = 1u; i < out->nterms; ++i) {
        LvLinTerm cur = out->terms[i];
        uint32_t j = i;
        while (j > 0u &&
               (out->terms[j - 1u].val > cur.val ||
                (out->terms[j - 1u].val == cur.val &&
                 (int)out->terms[j - 1u].is_sext > (int)cur.is_sext))) {
            out->terms[j] = out->terms[j - 1u];
            j--;
        }
        out->terms[j] = cur;
    }
    out->valid = true;
    return true;
}

static bool lv_ptr_key_same_sym(const LvPtrKey *a, const LvPtrKey *b) {
    if (!a->valid || !b->valid || a->nterms != b->nterms) return false;
    if (!op_same_base(a->root, b->root)) return false;
    for (uint32_t i = 0u; i < a->nterms; ++i) {
        if (a->terms[i].val != b->terms[i].val ||
            a->terms[i].scale != b->terms[i].scale ||
            a->terms[i].is_sext != b->terms[i].is_sext) {
            return false;
        }
    }
    return true;
}

/* Detect guaranteed same-row self-overlap between a unit-stride store (e.g. path[i][j]
 * for j = 0..N-1) and a loop-invariant load from the same row with a variable column index
 * (e.g. path[i][k] in Floyd-Warshall, where 0 <= k < N guarantees runtime overlap). */
static bool lv_inv_load_same_row_overlap(const PirFunction *fn,
                                         const MemAccessDesc *st,
                                         const MemAccessDesc *inv,
                                         PirOperand iv_init) {
    if (st->is_rev || st->byte_stride != 0 || st->ptr_iv_plus1 != 0u) return false;
    int64_t iv0_c = 0;
    if (!op_is_imm_i64(fn, iv_init, &iv0_c) || iv0_c + st->delta != 0) return false;

    LvPtrKey ks, ki;
    if (!lv_decompose_mem_ptr_key(fn, st, &ks) || !lv_decompose_mem_ptr_key(fn, inv, &ki)) {
        return false;
    }
    if (!op_same_base(ks.root, ki.root)) return false;
    if (ki.nterms < ks.nterms) return false;

    /* Every symbolic term of the store row must appear identically in the invariant load. */
    uint32_t si = 0u, ii = 0u, extra_cnt = 0u;
    int64_t  extra_scale = 0;
    while (si < ks.nterms && ii < ki.nterms) {
        if (ks.terms[si].val == ki.terms[ii].val &&
            ks.terms[si].is_sext == ki.terms[ii].is_sext) {
            if (ks.terms[si].scale != ki.terms[ii].scale) return false;
            si++;
            ii++;
        } else if (ki.terms[ii].val < ks.terms[si].val ||
                   (ki.terms[ii].val == ks.terms[si].val &&
                    (int)ki.terms[ii].is_sext < (int)ks.terms[si].is_sext)) {
            extra_scale = ki.terms[ii].scale;
            extra_cnt++;
            ii++;
        } else {
            return false;
        }
    }
    if (si < ks.nterms) return false;
    while (ii < ki.nterms) {
        extra_scale = ki.terms[ii].scale;
        extra_cnt++;
        ii++;
    }
    int64_t cdiff = ki.const_off - ks.const_off;
    if (extra_cnt == 0u) {
        return cdiff == 0;
    }
    if (extra_cnt == 1u &&
        (extra_scale == (int64_t)st->elem_bytes || extra_scale == 1) &&
        cdiff >= 0 && cdiff <= 1024) {
        return true;
    }
    return false;
}

static bool lv_alias_desc_mergeable(const MemAccessDesc *x, const MemAccessDesc *y,
                                    const LvPtrKey *kx, const LvPtrKey *ky) {
    return x->byte_stride == 0 && y->byte_stride == 0 &&
           x->elem_bytes == y->elem_bytes &&
           x->is_rev == y->is_rev &&
           x->is_s2_single == y->is_s2_single &&
           x->ptr_iv_plus1 == y->ptr_iv_plus1 &&
           lv_ptr_key_same_sym(kx, ky);
}

/* Merge pairwise runtime alias checks sharing a common base pointer + symbolic offsets
 * (differing only by constant byte offsets, e.g. 7-point 3D stencil loads A[i+/-1][j+/-1][k+/-1])
 * into a single bounding-box overlap check `[min_lo, max_lo + len)`. */
static uint32_t lv_merge_alias_boxes(const PirFunction *fn,
                                     const MayAliasPair *pairs, uint32_t pair_cnt,
                                     LvAliasBox *out_boxes) {
    uint32_t cnt = pair_cnt;
    LvPtrKey ka[LV_MAX_MAY_PAIRS], kb[LV_MAX_MAY_PAIRS];
    for (uint32_t i = 0u; i < cnt; ++i) {
        out_boxes[i].a           = pairs[i].a;
        out_boxes[i].b           = pairs[i].b;
        out_boxes[i].extra_a     = 0u;
        out_boxes[i].extra_b     = 0u;
        out_boxes[i].allow_equal = pairs[i].allow_equal;
        lv_decompose_mem_ptr_key(fn, &out_boxes[i].a, &ka[i]);
        lv_decompose_mem_ptr_key(fn, &out_boxes[i].b, &kb[i]);
    }
    /* Pass A: merge `b` accesses that share an identical `(a, extra_a)`. */
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (!kb[i].valid || out_boxes[i].b.byte_stride != 0) continue;
        for (uint32_t j = i + 1u; j < cnt; ) {
            if (mem_desc_eq(&out_boxes[i].a, &out_boxes[j].a) &&
                out_boxes[i].extra_a == out_boxes[j].extra_a &&
                lv_alias_desc_mergeable(&out_boxes[i].b, &out_boxes[j].b, &kb[i], &kb[j])) {
                int64_t lo_i = kb[i].const_off;
                int64_t hi_i = lo_i + (int64_t)out_boxes[i].extra_b;
                int64_t lo_j = kb[j].const_off;
                int64_t hi_j = lo_j + (int64_t)out_boxes[j].extra_b;
                int64_t nlo  = (lo_i < lo_j) ? lo_i : lo_j;
                int64_t nhi  = (hi_i > hi_j) ? hi_i : hi_j;
                int64_t span = nhi - nlo;
                if (span >= 0 && span <= LV_BBOX_MAX_SPAN) {
                    if (lo_j < lo_i) {
                        out_boxes[i].b = out_boxes[j].b;
                        kb[i]          = kb[j];
                    }
                    out_boxes[i].extra_b     = (uint64_t)span;
                    out_boxes[i].allow_equal = false;
                    for (uint32_t k = j + 1u; k < cnt; ++k) {
                        out_boxes[k - 1u] = out_boxes[k];
                        ka[k - 1u]        = ka[k];
                        kb[k - 1u]        = kb[k];
                    }
                    cnt--;
                    continue;
                }
            }
            j++;
        }
    }
    /* Pass B: symmetrically merge `a` accesses that share an identical `(b, extra_b)`. */
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (!ka[i].valid || out_boxes[i].a.byte_stride != 0) continue;
        for (uint32_t j = i + 1u; j < cnt; ) {
            if (mem_desc_eq(&out_boxes[i].b, &out_boxes[j].b) &&
                out_boxes[i].extra_b == out_boxes[j].extra_b &&
                lv_alias_desc_mergeable(&out_boxes[i].a, &out_boxes[j].a, &ka[i], &ka[j])) {
                int64_t lo_i = ka[i].const_off;
                int64_t hi_i = lo_i + (int64_t)out_boxes[i].extra_a;
                int64_t lo_j = ka[j].const_off;
                int64_t hi_j = lo_j + (int64_t)out_boxes[j].extra_a;
                int64_t nlo  = (lo_i < lo_j) ? lo_i : lo_j;
                int64_t nhi  = (hi_i > hi_j) ? hi_i : hi_j;
                int64_t span = nhi - nlo;
                if (span >= 0 && span <= LV_BBOX_MAX_SPAN) {
                    if (lo_j < lo_i) {
                        out_boxes[i].a = out_boxes[j].a;
                        ka[i]          = ka[j];
                    }
                    out_boxes[i].extra_a     = (uint64_t)span;
                    out_boxes[i].allow_equal = false;
                    for (uint32_t k = j + 1u; k < cnt; ++k) {
                        out_boxes[k - 1u] = out_boxes[k];
                        ka[k - 1u]        = ka[k];
                        kb[k - 1u]        = kb[k];
                    }
                    cnt--;
                    continue;
                }
            }
            j++;
        }
    }
    return cnt;
}

static inline bool lv_tbaa_disjoint_bases(const MemAccessDesc *a, const MemAccessDesc *b,
                                          PirBaseRelation rel) {
    return rel != PIR_BASE_SAME &&
           !op_same_base(a->base, b->base) &&
           pir_tbaa_noalias(a->tbaa, b->tbaa);
}

/* Classify whole-array aliasing between two loop base pointers across ALL iterations.
 * Unlike single-element pir_alias_query(base_a, elem_bytes, base_b, elem_bytes) — which
 * wrongly returns NO for `buf + 4` vs `buf` when checking only i=0 — this decomposes to
 * the underlying base object so inlined overlapping slices (e.g. dst = buf + 1, src = buf)
 * are never mis-vectorized! */
static LoopVecAlias classify_loop_pair(const PirModule *mod,
                                       const PirFunction *fn,
                                       const MemAccessDesc *a,
                                       const MemAccessDesc *b,
                                       uint8_t ptr_bytes) {
    if (a->byte_stride != 0 || b->byte_stride != 0) {
        PirPtrInfo pa = pir_alias_decompose(fn, a->base, ptr_bytes);
        PirPtrInfo pb = pir_alias_decompose(fn, b->base, ptr_bytes);
        PirBaseRelation rel = pir_alias_compare_bases(mod, &pa, &pb);
        if (rel == PIR_BASE_DISJOINT || lv_tbaa_disjoint_bases(a, b, rel)) return LV_ALIAS_NONE;
        if (rel == PIR_BASE_UNKNOWN &&
            ((a->byte_stride == 0 && b->byte_stride > 0) ||
             (a->byte_stride > 0 && b->byte_stride == 0))) {
            return LV_ALIAS_MAY;
        }
        return LV_ALIAS_DIFF_OFF;
    }
    if (a->is_rev != b->is_rev) {
        /* Opposite-direction accesses (e.g. a[k] vs a[n-k-1]) can never be exact same-index RMW;
         * prove disjoint statically or check [lo, hi) range overlap at runtime. */
        PirPtrInfo pa = pir_alias_decompose(fn, a->base, ptr_bytes);
        PirPtrInfo pb = pir_alias_decompose(fn, b->base, ptr_bytes);
        PirBaseRelation rel = pir_alias_compare_bases(mod, &pa, &pb);
        return (rel == PIR_BASE_DISJOINT || lv_tbaa_disjoint_bases(a, b, rel))
               ? LV_ALIAS_NONE : LV_ALIAS_MAY;
    }
    if (a->elem_bytes != b->elem_bytes) {
        if (op_same_base(a->base, b->base)) {
            return mem_desc_same_row(a, b) ? LV_ALIAS_DIFF_OFF : LV_ALIAS_MAY;
        }
        PirPtrInfo pa = pir_alias_decompose(fn, a->base, ptr_bytes);
        PirPtrInfo pb = pir_alias_decompose(fn, b->base, ptr_bytes);
        PirBaseRelation rel = pir_alias_compare_bases(mod, &pa, &pb);
        return (rel == PIR_BASE_DISJOINT || lv_tbaa_disjoint_bases(a, b, rel))
               ? LV_ALIAS_NONE : LV_ALIAS_MAY;
    }
    uint32_t elem_bytes = a->elem_bytes;
    if (op_same_base(a->base, b->base)) {
        if (mem_desc_same_row(a, b)) {
            return (a->delta == b->delta) ? LV_ALIAS_EXACT_SAME : LV_ALIAS_DIFF_OFF;
        }
        return LV_ALIAS_MAY;
    }
    PirPtrInfo pa = pir_alias_decompose(fn, a->base, ptr_bytes);
    PirPtrInfo pb = pir_alias_decompose(fn, b->base, ptr_bytes);
    PirBaseRelation rel = pir_alias_compare_bases(mod, &pa, &pb);
    if (rel == PIR_BASE_SAME) {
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
    if (rel == PIR_BASE_DISJOINT || lv_tbaa_disjoint_bases(a, b, rel)) {
        return LV_ALIAS_NONE;
    }
    return LV_ALIAS_MAY;
}

/* Split a 128-bit vector into two 64-bit halves using pure vector/FP register bitcast +
 * extract.v2f64 + bitcast (100% PIR v1.0.0 valid and endian-safe on all 7 SIMD backends). */
static void lv_emit_split_v128_to_v64(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                      PirValueId v128, PirType v128_ty, PirType half_vty,
                                      PirValueId *out_lo, PirValueId *out_hi, uint32_t sline) {
    PirType v2f64_ty = pir_type_vec(PIR_VEC_V2F64);
    PirType f64_ty   = pir_type_scalar(PIR_SCALAR_F64);
    PirValueId bc = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, v2f64_ty, v2f64_ty,
                               pir_op_val(v128, v128_ty), "vs_bc", sline);
    PirValueId f0 = pir_fn_new_val(mod, fn, "vs_f0", f64_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ex0 = pir_make_inst(PIR_OP_EXTRACT, v2f64_ty, sline, 0u);
    ex0.imm_u64 = 0u;
    ex0.operands = pir_alloc_ops(mod, 1u);
    ex0.operands[0] = pir_op_val(bc, v2f64_ty);
    ex0.operand_count = 1u;
    ex0.results[0] = f0;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ex0);

    PirValueId f1 = pir_fn_new_val(mod, fn, "vs_f1", f64_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ex1 = pir_make_inst(PIR_OP_EXTRACT, v2f64_ty, sline, 0u);
    ex1.imm_u64 = 1u;
    ex1.operands = pir_alloc_ops(mod, 1u);
    ex1.operands[0] = pir_op_val(bc, v2f64_ty);
    ex1.operand_count = 1u;
    ex1.results[0] = f1;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ex1);

    *out_lo = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, half_vty, half_vty,
                         pir_op_val(f0, f64_ty), "vs_lo", sline);
    *out_hi = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, half_vty, half_vty,
                         pir_op_val(f1, f64_ty), "vs_hi", sline);
}

/* Combine two 64-bit vectors into one 128-bit vector via bitcast.f64 + splat/insert.v2f64 +
 * bitcast (100% PIR v1.0.0 valid and endian-safe on all 7 SIMD backends). */
static PirValueId lv_emit_combine_v64_to_v128(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                              PirValueId lo64, PirValueId hi64,
                                              PirType half_vty, PirType v128_ty, uint32_t sline) {
    PirType v2f64_ty = pir_type_vec(PIR_VEC_V2F64);
    PirType f64_ty   = pir_type_scalar(PIR_SCALAR_F64);
    PirValueId f0 = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, f64_ty, f64_ty,
                               pir_op_val(lo64, half_vty), "vc_f0", sline);
    PirValueId f1 = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, f64_ty, f64_ty,
                               pir_op_val(hi64, half_vty), "vc_f1", sline);
    PirValueId p0 = lv_emit_un(mod, fn, bid, PIR_OP_SPLAT, v2f64_ty, v2f64_ty,
                               pir_op_val(f0, f64_ty), "vc_p0", sline);
    PirValueId p1 = pir_fn_new_val(mod, fn, "vc_p1", v2f64_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(PIR_OP_INSERT, v2f64_ty, sline, 0u);
    ins.imm_u64 = 1u;
    ins.operands = pir_alloc_ops(mod, 2u);
    ins.operands[0] = pir_op_val(p0, v2f64_ty);
    ins.operands[1] = pir_op_val(f1, f64_ty);
    ins.operand_count = 2u;
    ins.results[0] = p1;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
    return lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, v128_ty, v128_ty,
                      pir_op_val(p1, v2f64_ty), "vc_v", sline);
}

/* Emit single-step 2x integer vector widening chain (i8->i16->i32->i64) so every backend
 * lowers each cast to a single native SIMD instruction (and RV64GCV matches vwmacc.vv). */
static PirValueId lv_emit_vec_int_ext(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                      PirOpcode ext_op, PirValueId cur_v,
                                      PirScalarType cur_sc, PirScalarType dst_sc,
                                      uint32_t vf, const char *name, uint32_t sline) {
    while (cur_sc != dst_sc) {
        PirScalarType next_sc = (cur_sc == PIR_SCALAR_I8)  ? PIR_SCALAR_I16
                              : (cur_sc == PIR_SCALAR_I16) ? PIR_SCALAR_I32
                                                           : PIR_SCALAR_I64;
        PirType cur_vty  = pir_type_vec(vec_type_for_scalar_lane(cur_sc, vf));
        PirType next_vty = pir_type_vec(vec_type_for_scalar_lane(next_sc, vf));
        cur_v = lv_emit_un(mod, fn, bid, ext_op, next_vty, next_vty,
                           pir_op_val(cur_v, cur_vty), name, sline);
        cur_sc = next_sc;
    }
    return cur_v;
}

/* Emit single-step 2x integer vector narrowing chain (i64->i32->i16->i8) so every backend
 * lowers each trunc to a single native SIMD instruction. */
static PirValueId lv_emit_vec_int_trunc(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                        PirValueId cur_v, PirScalarType cur_sc,
                                        PirScalarType dst_sc, uint32_t vf,
                                        const char *name, uint32_t sline) {
    while (cur_sc != dst_sc) {
        PirScalarType next_sc = (cur_sc == PIR_SCALAR_I64) ? PIR_SCALAR_I32
                              : (cur_sc == PIR_SCALAR_I32) ? PIR_SCALAR_I16
                                                           : PIR_SCALAR_I8;
        PirType cur_vty  = pir_type_vec(vec_type_for_scalar_lane(cur_sc, vf));
        PirType next_vty = pir_type_vec(vec_type_for_scalar_lane(next_sc, vf));
        cur_v = lv_emit_un(mod, fn, bid, PIR_OP_TRUNC, next_vty, next_vty,
                           pir_op_val(cur_v, cur_vty), name, sline);
        cur_sc = next_sc;
    }
    return cur_v;
}

/* Returns true when the target has native per-lane variable vector shifts
 * (vector data << vector shift-amounts) for the given shift op, element size
 * `eb` (1/2/4/8), and vector width `vec_bytes`. Baseline x86-64 SSE2 returns
 * false so it never falls back to scalar lane-emulated shifts. */
static bool lv_has_hw_var_vec_shift(const PirTargetSpec *target, PirOpcode op,
                                    uint32_t eb, uint32_t vec_bytes) {
    if (!target || target->caps.max_simd_bits < 128u) return false;
    if (target->arch == PIR_ARCH_ARM64) {
        return (eb == 1u || eb == 2u || eb == 4u || eb == 8u);
    }
    if (target->arch == PIR_ARCH_X86_64 && target->caps.max_simd_bits >= 256u) {
        /* AVX2/AVX-512 native vpsllv{d,q}, vpsrlv{d,q}, vpsrav{d,q}.
         * x64 ISel lowers 128/256/512-bit vectors natively for 32-bit shifts and
         * 64-bit logical shifts; 64-bit arithmetic right shift (vpsravq) currently
         * lowers natively only at 512-bit (x64_isel.c restricts eb==8 SAR to vb==64
         * and x64_encode.c emits VEX3 for <512-bit low regs, which lacks vpsravq). */
        if (vec_bytes < 16u) return false;
        if (eb == 4u) return true;
        if (eb == 8u) {
            return (op != PIR_OP_SAR ||
                    (vec_bytes >= 64u && target->caps.max_simd_bits >= 512u));
        }
        return false;
    }
    if (target->arch == PIR_ARCH_RV64) {
        return (eb == 1u || eb == 2u || eb == 4u || eb == 8u);
    }
    return false;
}

/* Materialize initial vector IV `{base, base + 1, ..., base + (vf - 1)}` in `bid`
 * using 100% legal PIR `splat` + `insert` (+ `add` when `base` is non-constant or negative). */
static PirValueId lv_emit_vec_iota(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                   PirType vty, PirType el_ty, uint32_t vf,
                                   int64_t base_c, bool has_nonneg_base_c,
                                   PirOperand base_op, uint32_t sline) {
    if (has_nonneg_base_c && base_c >= 0 && base_c <= 1048576) {
        PirValueId cur = lv_emit_un(mod, fn, bid, PIR_OP_SPLAT, vty, vty,
                                    pir_op_imm_i((uint64_t)base_c, false, el_ty),
                                    "rv_ivv", sline);
        for (uint32_t ln = 1u; ln < vf; ++ln) {
            PirValueId nv = pir_fn_new_val(mod, fn, "rv_ivi", vty, bid, PIR_INVALID_ID, 0u);
            PirInst ins_v = pir_make_inst(PIR_OP_INSERT, vty, sline, 0u);
            ins_v.imm_u64 = (uint64_t)ln;
            ins_v.operands = pir_alloc_ops(mod, 2u);
            ins_v.operands[0] = pir_op_val(cur, vty);
            ins_v.operands[1] = pir_op_imm_i((uint64_t)base_c + (uint64_t)ln, false, el_ty);
            ins_v.operand_count = 2u;
            ins_v.results[0] = nv;
            pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins_v);
            cur = nv;
        }
        return cur;
    }
    PirValueId iota = lv_emit_un(mod, fn, bid, PIR_OP_SPLAT, vty, vty,
                                 pir_op_imm_i(0u, false, el_ty), "rv_iot", sline);
    for (uint32_t ln = 1u; ln < vf; ++ln) {
        PirValueId nv = pir_fn_new_val(mod, fn, "rv_ioi", vty, bid, PIR_INVALID_ID, 0u);
        PirInst ins_v = pir_make_inst(PIR_OP_INSERT, vty, sline, 0u);
        ins_v.imm_u64 = (uint64_t)ln;
        ins_v.operands = pir_alloc_ops(mod, 2u);
        ins_v.operands[0] = pir_op_val(iota, vty);
        ins_v.operands[1] = pir_op_imm_i((uint64_t)ln, false, el_ty);
        ins_v.operand_count = 2u;
        ins_v.results[0] = nv;
        pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins_v);
        iota = nv;
    }
    PirValueId vbase = lv_emit_un(mod, fn, bid, PIR_OP_SPLAT, vty, vty,
                                  base_op, "rv_ivb", sline);
    return lv_emit_bin(mod, fn, bid, PIR_OP_ADD, vty, vty, PIR_FLAG_NONE,
                       pir_op_val(vbase, vty), pir_op_val(iota, vty), "rv_ivv", sline);
}

static bool val_is_in_body(const PirFunction *fn, PirBlockId body_bid,
                           const bool *in_body, PirValueId v) {
    if (v >= fn->values.len) return false;
    return in_body ? in_body[v] : (fn->values.data[v].def_block == body_bid);
}

static bool check_no_external_uses(const PirFunction *fn, PirBlockId body_bid, const bool *in_body) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == body_bid) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    val_is_in_body(fn, body_bid, in_body, ins->operands[k].u.val)) {
                    return false;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL &&
                        val_is_in_body(fn, body_bid, in_body, bt->args[k].u.val)) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static void lv_undef_external_dbg_uses(PirFunction *fn, PirBlockId body_bid, const bool *in_body) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == body_bid) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins) && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL &&
                val_is_in_body(fn, body_bid, in_body, ins->operands[0].u.val)) {
                pir_dbg_value_set_undef(ins, fn->values.data[ins->operands[0].u.val].type);
            }
        }
    }
}

static bool lv_val_in_list(PirValueId v, const PirValueId *list, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (list[i] == v) return true;
    }
    return false;
}

static bool lv_has_external_uses_except(const PirFunction *fn, PirBlockId blk1,
                                        PirBlockId blk2, const PirValueId *allowed,
                                        uint32_t n_allowed, bool *out_used_allowed) {
    if (out_used_allowed) *out_used_allowed = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == blk1 || b == blk2) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < fn->values.len) {
                    PirValueId v = ins->operands[k].u.val;
                    PirBlockId db = fn->values.data[v].def_block;
                    if (db == blk1 || db == blk2) {
                        if (lv_val_in_list(v, allowed, n_allowed)) {
                            if (out_used_allowed) *out_used_allowed = true;
                        } else {
                            return true;
                        }
                    }
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < fn->values.len) {
                        PirValueId v = bt->args[k].u.val;
                        PirBlockId db = fn->values.data[v].def_block;
                        if (db == blk1 || db == blk2) {
                            if (lv_val_in_list(v, allowed, n_allowed)) {
                                if (out_used_allowed) *out_used_allowed = true;
                            } else {
                                return true;
                            }
                        }
                    }
                }
            }
        }
    }
    return false;
}

static bool lv_exit_bt_can_bypass_hdr_multi(const PirFunction *fn, const PirBranchTarget *bt,
                                            PirBlockId hdr_bid, PirBlockId body_bid,
                                            const PirValueId *allowed, uint32_t n_allowed) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < fn->values.len) {
            PirValueId v = bt->args[k].u.val;
            if (lv_val_in_list(v, allowed, n_allowed)) continue;
            PirBlockId db = fn->values.data[v].def_block;
            if (db == hdr_bid || db == body_bid) return false;
        }
    }
    return true;
}

static bool lv_is_step_minus1(const PirFunction *fn, PirType iv_ty, PirOperand op) {
    uint64_t raw = 0u;
    if (!pir_op_const_int(fn, op, &raw)) return false;
    uint32_t bits = pir_scalar_int_bits(iv_ty);
    if (bits != 32u && bits != 64u) return false;
    uint64_t mask = pir_mask_bits(bits);
    return (raw & mask) == mask;
}

static bool lv_hdr_has_external_uses(const PirFunction *fn, PirBlockId hdr_bid,
                                     PirBlockId body_bid, PirValueId allowed_val) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == hdr_bid || b == body_bid) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < fn->values.len &&
                    ins->operands[k].u.val != allowed_val &&
                    fn->values.data[ins->operands[k].u.val].def_block == hdr_bid) {
                    return true;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL &&
                        bt->args[k].u.val < fn->values.len &&
                        bt->args[k].u.val != allowed_val &&
                        fn->values.data[bt->args[k].u.val].def_block == hdr_bid) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool lv_exit_bt_can_bypass_hdr(const PirFunction *fn, const PirBranchTarget *bt,
                                      PirBlockId hdr_bid, PirBlockId body_bid,
                                      PirValueId acc_val) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < fn->values.len) {
            PirValueId v = bt->args[k].u.val;
            if (v == acc_val) continue;
            PirBlockId db = fn->values.data[v].def_block;
            if (db == hdr_bid || db == body_bid) return false;
        }
    }
    return true;
}

static void lv_replace_external_val_uses(PirFunction *fn, PirBlockId hdr_bid,
                                         PirBlockId body_bid, PirValueId old_v,
                                         PirValueId new_v) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == hdr_bid || b == body_bid) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == old_v) {
                    ins->operands[k].u.val = new_v;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val == old_v) {
                        bt->args[k].u.val = new_v;
                    }
                }
            }
        }
    }
}

static void lv_undef_external_hdr_dbg_uses(PirFunction *fn, PirBlockId hdr_bid,
                                           PirBlockId body_bid) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == hdr_bid || b == body_bid) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins) && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL &&
                ins->operands[0].u.val < fn->values.len) {
                PirBlockId db = fn->values.data[ins->operands[0].u.val].def_block;
                if (db == hdr_bid || db == body_bid) {
                    pir_dbg_value_set_undef(ins, fn->values.data[ins->operands[0].u.val].type);
                }
            }
        }
    }
}

/* Resolve constant integer even through single-value block params (e.g. unswitched preheaders). */
static bool lv_op_const_int_cfg(const PirFunction *fn, const PirCfg *cfg,
                                PirOperand op, uint64_t *out, uint32_t depth) {
    if (pir_op_const_int(fn, op, out)) return true;
    if (!cfg || depth >= 3u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    const PirValueDef *vd = &fn->values.data[op.u.val];
    if (vd->def_inst != PIR_INVALID_ID || vd->def_block >= fn->blocks.len) return false;
    PirBlockId pb = vd->def_block;
    uint32_t pi = vd->param_index;
    if (cfg->preds[pb].len == 0u) return false;
    bool have = false;
    uint64_t common = 0u;
    for (uint32_t k = 0u; k < cfg->preds[pb].len; ++k) {
        PirBlockId pr = cfg->preds[pb].data[k];
        if (pr == pb) return false;
        const PirBlock *pblk = &fn->blocks.data[pr];
        if (pblk->insts.len == 0u) return false;
        const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(pt);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(pt, ti);
            if (bt->target != pb) continue;
            if (pi >= bt->arg_count) return false;
            uint64_t v = 0u;
            if (!lv_op_const_int_cfg(fn, cfg, bt->args[pi], &v, depth + 1u)) return false;
            if (!have) { common = v; have = true; }
            else if (v != common) return false;
        }
    }
    if (!have) return false;
    *out = common;
    return true;
}

static bool loop_const_trip_count_cfg(const PirFunction *fn, const PirCfg *cfg, PirType iv_ty,
                                      bool is_signed, bool is_inclusive,
                                      PirOperand iv_init, PirOperand limit_op,
                                      bool require_no_inc_wrap, uint64_t *trips_out) {
    uint64_t c_init = 0u, c_lim = 0u;
    if (!lv_op_const_int_cfg(fn, cfg, iv_init, &c_init, 0u) ||
        !lv_op_const_int_cfg(fn, cfg, limit_op, &c_lim, 0u)) {
        return false;
    }
    uint32_t bits = pir_scalar_int_bits(iv_ty);
    if (require_no_inc_wrap ? (bits != 32u && bits != 64u) : (bits == 0u)) return false;
    uint64_t mask = pir_mask_bits(bits);
    uint64_t trips = 0u;
    if (is_signed) {
        int64_t si = pir_sext_bits(c_init & mask, bits);
        int64_t sl = pir_sext_bits(c_lim & mask, bits);
        int64_t smax = (bits == 64u) ? INT64_MAX : (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
        if (require_no_inc_wrap && is_inclusive && sl == smax) return false;
        if (sl > si || (is_inclusive && sl == si)) {
            uint64_t diff = (uint64_t)sl - (uint64_t)si;
            if (is_inclusive && diff == UINT64_MAX) return false;
            trips = diff + (is_inclusive ? 1u : 0u);
        }
    } else {
        uint64_t ui = c_init & mask;
        uint64_t ul = c_lim & mask;
        if (require_no_inc_wrap && is_inclusive && ul == mask) return false;
        if (ul > ui || (is_inclusive && ul == ui)) {
            uint64_t diff = ul - ui;
            if (is_inclusive && diff == UINT64_MAX) return false;
            trips = diff + (is_inclusive ? 1u : 0u);
        }
    }
    *trips_out = trips;
    return true;
}

static bool loop_const_trip_count(const PirFunction *fn, PirType iv_ty,
                                  bool is_signed, bool is_inclusive,
                                  PirOperand iv_init, PirOperand limit_op,
                                  bool require_no_inc_wrap, uint64_t *trips_out) {
    return loop_const_trip_count_cfg(fn, NULL, iv_ty, is_signed, is_inclusive,
                                     iv_init, limit_op, require_no_inc_wrap, trips_out);
}

typedef enum {
    LV_CMP_ASC_LT = 0,  /* iv < lim  (ascending exclusive) */
    LV_CMP_ASC_LE = 1,  /* iv <= lim (ascending inclusive) */
    LV_CMP_DEC_GT = 2,  /* iv > lim  (countdown exclusive) */
    LV_CMP_DEC_GE = 3,  /* iv >= lim (countdown inclusive) */
    LV_CMP_NE     = 4   /* iv != lim (ascending +1 or countdown -1) */
} LvCmpKind;

static bool lv_swap_cmp_op(PirOpcode op, PirOpcode *out_op) {
    if (op == PIR_OP_CMP_LT_S)      { *out_op = PIR_OP_CMP_GT_S; return true; }
    else if (op == PIR_OP_CMP_LE_S) { *out_op = PIR_OP_CMP_GE_S; return true; }
    else if (op == PIR_OP_CMP_GT_S) { *out_op = PIR_OP_CMP_LT_S; return true; }
    else if (op == PIR_OP_CMP_GE_S) { *out_op = PIR_OP_CMP_LE_S; return true; }
    else if (op == PIR_OP_CMP_LT_U) { *out_op = PIR_OP_CMP_GT_U; return true; }
    else if (op == PIR_OP_CMP_LE_U) { *out_op = PIR_OP_CMP_GE_U; return true; }
    else if (op == PIR_OP_CMP_GT_U) { *out_op = PIR_OP_CMP_LT_U; return true; }
    else if (op == PIR_OP_CMP_GE_U) { *out_op = PIR_OP_CMP_LE_U; return true; }
    else if (op == PIR_OP_CMP_EQ)   { *out_op = PIR_OP_CMP_EQ;   return true; }
    else if (op == PIR_OP_CMP_NE)   { *out_op = PIR_OP_CMP_NE;   return true; }
    return false;
}

static bool match_header_cmp_ex(const PirInst *hcmp, const PirInst *hbr, PirBlockId body_bid,
                                uint32_t body_argc,
                                bool *out_signed, bool *out_inclusive, LvCmpKind *out_kind,
                                PirValueId *out_lhs_val, PirOperand *out_rhs_op,
                                PirBlockId *out_exit) {
    if (hbr->op != PIR_OP_BR || hbr->operand_count < 1u ||
        hbr->operands[0].kind != PIR_OPER_VAL || hbr->operands[0].u.val != hcmp->results[0]) {
        return false;
    }
    if (hbr->targets[0].target == hbr->targets[1].target) return false;
    if (hcmp->operand_count != 2u) return false;

    PirOpcode op = hcmp->op;
    PirValueId lhs_v = PIR_INVALID_ID;
    PirOperand rhs_op;
    if (hcmp->operands[0].kind == PIR_OPER_VAL) {
        lhs_v  = hcmp->operands[0].u.val;
        rhs_op = hcmp->operands[1];
    } else if (hcmp->operands[1].kind == PIR_OPER_VAL) {
        if (!lv_swap_cmp_op(op, &op)) return false;
        lhs_v  = hcmp->operands[1].u.val;
        rhs_op = hcmp->operands[0];
    } else {
        return false;
    }

    bool t0_body = (hbr->targets[0].target == body_bid && hbr->targets[0].arg_count == body_argc);
    bool t1_body = (hbr->targets[1].target == body_bid && hbr->targets[1].arg_count == body_argc);
    if (!t0_body && !t1_body) return false;

    *out_lhs_val = lhs_v;
    *out_rhs_op  = rhs_op;
    if ((op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LT_U) && t0_body) {
        *out_signed    = (op == PIR_OP_CMP_LT_S);
        *out_inclusive = false;
        *out_kind      = LV_CMP_ASC_LT;
        *out_exit      = hbr->targets[1].target;
        return true;
    }
    if ((op == PIR_OP_CMP_GE_S || op == PIR_OP_CMP_GE_U) && t1_body) {
        *out_signed    = (op == PIR_OP_CMP_GE_S);
        *out_inclusive = false;
        *out_kind      = LV_CMP_ASC_LT;
        *out_exit      = hbr->targets[0].target;
        return true;
    }
    if ((op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_LE_U) && t0_body) {
        *out_signed    = (op == PIR_OP_CMP_LE_S);
        *out_inclusive = true;
        *out_kind      = LV_CMP_ASC_LE;
        *out_exit      = hbr->targets[1].target;
        return true;
    }
    if ((op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GT_U) && t1_body) {
        *out_signed    = (op == PIR_OP_CMP_GT_S);
        *out_inclusive = true;
        *out_kind      = LV_CMP_ASC_LE;
        *out_exit      = hbr->targets[0].target;
        return true;
    }
    if ((op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GT_U) && t0_body) {
        *out_signed    = (op == PIR_OP_CMP_GT_S);
        *out_inclusive = false;
        *out_kind      = LV_CMP_DEC_GT;
        *out_exit      = hbr->targets[1].target;
        return true;
    }
    if ((op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_LE_U) && t1_body) {
        *out_signed    = (op == PIR_OP_CMP_LE_S);
        *out_inclusive = false;
        *out_kind      = LV_CMP_DEC_GT;
        *out_exit      = hbr->targets[0].target;
        return true;
    }
    if ((op == PIR_OP_CMP_GE_S || op == PIR_OP_CMP_GE_U) && t0_body) {
        *out_signed    = (op == PIR_OP_CMP_GE_S);
        *out_inclusive = true;
        *out_kind      = LV_CMP_DEC_GE;
        *out_exit      = hbr->targets[1].target;
        return true;
    }
    if ((op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LT_U) && t1_body) {
        *out_signed    = (op == PIR_OP_CMP_LT_S);
        *out_inclusive = true;
        *out_kind      = LV_CMP_DEC_GE;
        *out_exit      = hbr->targets[0].target;
        return true;
    }
    if (op == PIR_OP_CMP_NE && t0_body) {
        *out_signed    = false;
        *out_inclusive = false;
        *out_kind      = LV_CMP_NE;
        *out_exit      = hbr->targets[1].target;
        return true;
    }
    if (op == PIR_OP_CMP_EQ && t1_body) {
        *out_signed    = false;
        *out_inclusive = false;
        *out_kind      = LV_CMP_NE;
        *out_exit      = hbr->targets[0].target;
        return true;
    }
    return false;
}

static bool match_header_cmp(const PirInst *hcmp, const PirInst *hbr, PirBlockId body_bid,
                             uint32_t body_argc,
                             bool *out_signed, bool *out_inclusive, PirBlockId *out_exit) {
    if (hcmp->operand_count != 2u || hcmp->operands[0].kind != PIR_OPER_VAL) return false;
    LvCmpKind kind = LV_CMP_ASC_LT;
    PirValueId lhs_v = PIR_INVALID_ID;
    PirOperand rhs_op;
    if (!match_header_cmp_ex(hcmp, hbr, body_bid, body_argc,
                             out_signed, out_inclusive, &kind, &lhs_v, &rhs_op, out_exit)) {
        return false;
    }
    return kind == LV_CMP_ASC_LT || kind == LV_CMP_ASC_LE;
}

static PirValueId get_or_emit_splat(PirModule *mod, PirFunction *fn, PirBlockId pre_bid,
                                    SplatEntry *splats, uint32_t *nsplats, uint32_t max_splats,
                                    PirOperand scalar_op, PirType vec_ty, uint32_t sline) {
    scalar_op.has_explicit_type = false;
    for (uint32_t i = 0u; i < *nsplats; ++i) {
        if (pir_type_eq(splats[i].vec_ty, vec_ty) &&
            pir_operand_eq_exact(splats[i].scalar_op, scalar_op)) {
            return splats[i].splat_val;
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

/* Materialize a loop-invariant/immediate i64 operand of a widening `mul.v2i64` as
 * `sext/zext.v2i64(splat.v2i32(narrow_i32))` so ARM64 NEON fuses it into a single `smull`/`umull`. */
static PirValueId lv_emit_wmul64_inv_vec(PirModule *mod, PirFunction *fn, PirBlockId pre_bid,
                                         PirBlockId body_bid, SplatEntry *splats, uint32_t *nsplats,
                                         uint32_t max_splats, const PirValueId *inv_map,
                                         uint32_t orig_nvals, PirOperand i64_op, bool is_signed,
                                         uint32_t sline) {
    bool cs = false, cu = false;
    PirOperand n_op;
    if (!lv_op_is_ext32_to_i64(fn, i64_op, &cs, &cu, &n_op)) {
        return PIR_INVALID_ID;
    }
    if (n_op.kind == PIR_OPER_VAL && inv_map && n_op.u.val < orig_nvals &&
        inv_map[n_op.u.val] != PIR_INVALID_ID) {
        n_op.u.val = inv_map[n_op.u.val];
    }
    PirType i32_ty   = pir_type_scalar(PIR_SCALAR_I32);
    PirType v2i32_ty = pir_type_vec(PIR_VEC_V2I32);
    PirType v2i64_ty = pir_type_vec(PIR_VEC_V2I64);
    PirOpcode ext_op = is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT;
    PirType nt = lv_op_type(fn, n_op);
    if (nt.kind == PIR_TYPE_SCALAR &&
        (nt.u.scalar == PIR_SCALAR_I8 || nt.u.scalar == PIR_SCALAR_I16)) {
        n_op = pir_op_val(lv_emit_un(mod, fn, pre_bid, ext_op, i32_ty, i32_ty,
                                     n_op, "vw32", sline), i32_ty);
    }
    PirValueId sp32 = get_or_emit_splat(mod, fn, pre_bid, splats, nsplats, max_splats,
                                        n_op, v2i32_ty, sline);
    return lv_emit_un(mod, fn, body_bid, ext_op, v2i64_ty, v2i64_ty,
                      pir_op_val(sp32, v2i32_ty), "vw64", sline);
}

static PirValueId lv_emit_shuffle(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                  PirType vty, PirValueId va, PirValueId vb,
                                  uint32_t vf, uint32_t kind, const char *name,
                                  uint32_t sline, uint32_t loc_idx) {
    /* kind: 0=uzp1, 1=uzp2, 2=zip1, 3=zip2 */
    PirValueId rv = pir_fn_new_val(mod, fn, name, vty, bid, PIR_INVALID_ID, 0u);
    PirInst sh = pir_make_inst(PIR_OP_SHUFFLE, vty, sline, loc_idx);
    sh.operands = pir_alloc_ops(mod, 2u);
    sh.operands[0] = pir_op_val(va, vty);
    sh.operands[1] = pir_op_val(vb, vty);
    sh.operand_count = 2u;
    sh.shuffle_len   = vf;
    sh.shuffle_mask  = (uint8_t *)pir_arena_alloc(&mod->arena, vf);
    uint32_t half = vf >> 1u;
    for (uint32_t l = 0u; l < vf; ++l) {
        if (kind == 0u)      sh.shuffle_mask[l] = (uint8_t)(2u * l);
        else if (kind == 1u) sh.shuffle_mask[l] = (uint8_t)(2u * l + 1u);
        else if (kind == 2u) sh.shuffle_mask[l] = (uint8_t)(((l & 1u) == 0u) ? (l >> 1u) : (vf + (l >> 1u)));
        else                 sh.shuffle_mask[l] = (uint8_t)(((l & 1u) == 0u) ? (half + (l >> 1u)) : (vf + half + (l >> 1u)));
    }
    sh.results[0] = rv;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, sh);
    return rv;
}

static PirValueId lv_emit_shuffle_rev(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                      PirType vty, PirValueId va, uint32_t vf,
                                      const char *name, uint32_t sline, uint32_t loc_idx) {
    PirValueId rv = pir_fn_new_val(mod, fn, name, vty, bid, PIR_INVALID_ID, 0u);
    PirInst sh = pir_make_inst(PIR_OP_SHUFFLE, vty, sline, loc_idx);
    sh.operands = pir_alloc_ops(mod, 2u);
    sh.operands[0] = pir_op_val(va, vty);
    sh.operands[1] = pir_op_val(va, vty);
    sh.operand_count = 2u;
    sh.shuffle_len   = vf;
    sh.shuffle_mask  = (uint8_t *)pir_arena_alloc(&mod->arena, vf);
    for (uint32_t l = 0u; l < vf; ++l) {
        sh.shuffle_mask[l] = (uint8_t)(vf - 1u - l);
    }
    sh.results[0] = rv;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, sh);
    return rv;
}

static bool lv_label_starts_with(const char *lbl, const char *pfx) {
    if (!lbl) return false;
    return strncmp(lbl, pfx, strlen(pfx)) == 0;
}

static bool lv_edge_is_vec_fallback(const PirFunction *fn, PirBlockId src, PirBlockId dst) {
    if (src >= fn->blocks.len || dst >= fn->blocks.len) return false;
    const PirBlock *sblk = &fn->blocks.data[src];
    const char *lbl = sblk->label;
    if (!lbl || sblk->insts.len == 0u) return false;
    const PirInst *sterm = &fn->insts.data[sblk->insts.data[sblk->insts.len - 1u]];
    if (lv_label_starts_with(lbl, "vguard") ||
        lv_label_starts_with(lbl, "valias") ||
        lv_label_starts_with(lbl, "rv_guard") ||
        lv_label_starts_with(lbl, "on_guard")) {
        /* False branch falls back to the scalar loop. */
        return sterm->op == PIR_OP_BR && sterm->targets[1].target == dst;
    }
    if (lv_label_starts_with(lbl, "vtail") ||
        lv_label_starts_with(lbl, "rv_exit") ||
        lv_label_starts_with(lbl, "sad_exit") ||
        lv_label_starts_with(lbl, "on_tail")) {
        /* Unconditional jump or true branch enters the scalar epilogue;
         * false branch is the no-tail exit to post-loop code. */
        if (sterm->op == PIR_OP_JMP) return sterm->targets[0].target == dst;
        if (sterm->op == PIR_OP_BR)  return sterm->targets[0].target == dst;
        return false;
    }
    if (lv_label_starts_with(lbl, "vhdr") || lv_label_starts_with(lbl, "vbody")) {
        /* Direct vector-loop exit into a scalar epilogue passes loop params (arg_count > 0)
         * and targets a non-vector block (elided-tail exits pass 0 args). */
        const char *dlbl = fn->blocks.data[dst].label;
        if (lv_label_starts_with(dlbl, "vhdr") || lv_label_starts_with(dlbl, "vbody")) {
            return false;
        }
        if (sterm->op == PIR_OP_BR) {
            return (sterm->targets[0].target == dst && sterm->targets[0].arg_count > 0u) ||
                   (sterm->targets[1].target == dst && sterm->targets[1].arg_count > 0u);
        }
        return false;
    }
    return false;
}

static bool lv_is_vec_epilogue_or_vec_loop(const PirFunction *fn, const PirCfg *cfg,
                                           PirBlockId hdr_bid, PirBlockId entry_pred) {
    if (hdr_bid >= fn->blocks.len || entry_pred >= fn->blocks.len) return false;
    const char *hlbl = fn->blocks.data[hdr_bid].label;
    if (lv_label_starts_with(hlbl, "vhdr") ||
        lv_label_starts_with(hlbl, "vbody") ||
        lv_label_starts_with(hlbl, "rv_hdr") ||
        lv_label_starts_with(hlbl, "rv_body") ||
        lv_label_starts_with(hlbl, "sad_hdr") ||
        lv_label_starts_with(hlbl, "sad_body") ||
        lv_label_starts_with(hlbl, "on_ohdr") ||
        lv_label_starts_with(hlbl, "on_ihdr") ||
        lv_label_starts_with(hlbl, "on_ibody") ||
        lv_label_starts_with(hlbl, "vtail") ||
        lv_label_starts_with(hlbl, "rv_exit") ||
        lv_label_starts_with(hlbl, "sad_exit") ||
        lv_label_starts_with(hlbl, "on_tail") ||
        lv_label_starts_with(hlbl, "vec_ep")) {
        return true;
    }
    const char *elbl = fn->blocks.data[entry_pred].label;
    if (lv_label_starts_with(elbl, "vpre") ||
        lv_label_starts_with(elbl, "rv_pre") ||
        lv_label_starts_with(elbl, "sad_pre") ||
        lv_label_starts_with(elbl, "on_pre") ||
        lv_label_starts_with(elbl, "on_opre")) {
        return true;
    }
    if (lv_edge_is_vec_fallback(fn, entry_pred, hdr_bid)) return true;
    /* Trace 1 hop through a rotated scalar epilogue guard (e.g. old loop header entered from
     * vguard/valias/vhdr/vbody/vtail/rv_guard/rv_exit) and 2 hops through single-pred JMP stubs. */
    for (uint32_t i = 0u; i < cfg->preds[entry_pred].len; ++i) {
        PirBlockId p = cfg->preds[entry_pred].data[i];
        if (p == hdr_bid || p >= cfg->num_blocks || !cfg->reachable[p]) continue;
        if (lv_edge_is_vec_fallback(fn, p, entry_pred)) return true;
        if (cfg->preds[p].len == 1u && fn->blocks.data[p].insts.len > 0u) {
            const PirBlock *pblk = &fn->blocks.data[p];
            const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            if (pterm->op == PIR_OP_JMP) {
                PirBlockId gp = cfg->preds[p].data[0];
                if (gp != hdr_bid && gp != entry_pred && gp < cfg->num_blocks &&
                    cfg->reachable[gp] && lv_edge_is_vec_fallback(fn, gp, p)) {
                    return true;
                }
            }
        }
    }
    return false;
}

typedef struct {
    PirBlockId      hdr_bid;
    PirBlockId      body_bid;
    PirBlockId      entry_pred;
    PirBlockId      exit_bid;
    PirInstId       ep_term_id;
    uint32_t        ep_tidx;
    uint32_t        hdr_nparams;
    uint32_t        hdr_real;
    uint32_t        body_real;
    uint32_t        hcmp_idx;
    const PirInst  *hcmp;
    const PirInst  *hbr;
    const PirInst  *ep_term;
    const PirInst  *bterm;
    PirValueId      cmp_lhs;
    PirOperand      cmp_rhs;
    LvCmpKind       cmp_kind;
    bool            is_rotated_1blk;
    bool            is_signed;
    bool            is_inclusive;
} LvCountedLoop;

static bool lv_match_counted_loop(const PirFunction *fn, const PirCfg *cfg, const PirLoop *loop,
                                  bool allow_1blk, bool allow_br_entry,
                                  uint32_t min_params, uint32_t max_params,
                                  uint32_t min_hdr_real, uint32_t max_hdr_real,
                                  uint32_t min_body_real, uint32_t max_body_real,
                                  LvCountedLoop *out) {
    memset(out, 0, sizeof(*out));
    if (loop->blocks.len != 2u && !(allow_1blk && loop->blocks.len == 1u)) return false;
    bool is_rot = (loop->blocks.len == 1u);
    PirBlockId hdr_bid  = loop->header;
    PirBlockId body_bid = is_rot
                          ? hdr_bid
                          : ((loop->blocks.data[0] == hdr_bid) ? loop->blocks.data[1] : loop->blocks.data[0]);

    const PirBlock *hdr  = &fn->blocks.data[hdr_bid];
    const PirBlock *body = &fn->blocks.data[body_bid];
    uint32_t nparams   = hdr->params.len;
    uint32_t hdr_real  = pir_block_non_dbg_count(fn, hdr);
    uint32_t body_real = is_rot ? hdr_real : pir_block_non_dbg_count(fn, body);

    if (cfg->preds[hdr_bid].len != 2u) return false;
    if (nparams < min_params || nparams > max_params) return false;
    if (is_rot) {
        uint32_t rot_min = (min_body_real + 1u > 4u) ? (min_body_real + 1u) : 4u;
        uint32_t rot_max = (max_body_real > UINT32_MAX - 2u) ? UINT32_MAX : (max_body_real + 2u);
        if (hdr_real < rot_min || hdr_real > rot_max) return false;
    } else {
        if (hdr_real < min_hdr_real || hdr_real > max_hdr_real) return false;
        if (body->params.len != 0u || body_real < min_body_real || body_real > max_body_real ||
            cfg->preds[body_bid].len != 1u || cfg->preds[body_bid].data[0] != hdr_bid) {
            return false;
        }
    }

    PirBlockId entry_pred = (cfg->preds[hdr_bid].data[0] == body_bid)
                            ? cfg->preds[hdr_bid].data[1]
                            : cfg->preds[hdr_bid].data[0];
    if (entry_pred == body_bid || loop->in_loop[entry_pred]) return false;

    const PirBlock *ep_blk = &fn->blocks.data[entry_pred];
    if (ep_blk->insts.len == 0u || lv_is_vec_epilogue_or_vec_loop(fn, cfg, hdr_bid, entry_pred)) {
        return false;
    }
    PirInstId ep_term_id = ep_blk->insts.data[ep_blk->insts.len - 1u];
    const PirInst *ep_term = &fn->insts.data[ep_term_id];
    uint32_t ep_tidx = 0u;
    if (ep_term->op == PIR_OP_JMP) {
        if (ep_term->targets[0].target != hdr_bid ||
            ep_term->targets[0].arg_count != nparams) return false;
        ep_tidx = 0u;
    } else if (allow_br_entry && ep_term->op == PIR_OP_BR) {
        bool m0 = (ep_term->targets[0].target == hdr_bid);
        bool m1 = (ep_term->targets[1].target == hdr_bid);
        if (m0 == m1) return false;
        ep_tidx = m0 ? 0u : 1u;
        if (ep_term->targets[ep_tidx].arg_count != nparams) return false;
    } else {
        return false;
    }

    const PirInst *bterm = NULL;
    if (!is_rot) {
        bterm = &fn->insts.data[body->insts.data[body->insts.len - 1u]];
        if (bterm->op != PIR_OP_JMP || bterm->targets[0].target != hdr_bid ||
            bterm->targets[0].arg_count != nparams) {
            return false;
        }
    }

    uint32_t hcmp_idx = 0u;
    if (!lv_find_last_non_dbg_before_term(fn, hdr, &hcmp_idx)) return false;
    const PirInst *hcmp = &fn->insts.data[hdr->insts.data[hcmp_idx]];
    const PirInst *hbr  = &fn->insts.data[hdr->insts.data[hdr->insts.len - 1u]];
    bool is_signed = false, is_inclusive = false;
    LvCmpKind cmp_kind = LV_CMP_ASC_LT;
    PirValueId cmp_lhs = PIR_INVALID_ID;
    PirOperand cmp_rhs;
    memset(&cmp_rhs, 0, sizeof(cmp_rhs));
    PirBlockId exit_bid = PIR_INVALID_ID;
    if (!match_header_cmp_ex(hcmp, hbr, body_bid, is_rot ? nparams : 0u,
                             &is_signed, &is_inclusive, &cmp_kind,
                             &cmp_lhs, &cmp_rhs, &exit_bid)) {
        return false;
    }
    if (exit_bid == PIR_INVALID_ID || loop->in_loop[exit_bid]) return false;

    out->hdr_bid         = hdr_bid;
    out->body_bid        = body_bid;
    out->entry_pred      = entry_pred;
    out->exit_bid        = exit_bid;
    out->ep_term_id      = ep_term_id;
    out->ep_tidx         = ep_tidx;
    out->hdr_nparams     = nparams;
    out->hdr_real        = hdr_real;
    out->body_real       = body_real;
    out->hcmp_idx        = hcmp_idx;
    out->hcmp            = hcmp;
    out->hbr             = hbr;
    out->ep_term         = ep_term;
    out->bterm           = bterm;
    out->cmp_lhs         = cmp_lhs;
    out->cmp_rhs         = cmp_rhs;
    out->cmp_kind        = cmp_kind;
    out->is_rotated_1blk = is_rot;
    out->is_signed       = is_signed;
    out->is_inclusive    = is_inclusive;
    return true;
}

#define LV_MAX_PTR_IVS 6u

typedef struct {
    uint32_t   param_idx;
    PirValueId ptr_val;
    PirValueId next_val;
    PirInstId  step_id;
    PirType    ptr_ty;
    PirOperand init_op;
    int64_t    step_bytes;
    PirValueId vptr_cur;
    PirValueId vptr_next;
} LvPtrIv;

static bool lv_match_ptr_iv_access(const PirFunction *fn, const PirLoop *loop, PirBlockId body_bid,
                                   const LvPtrIv *ptr_ivs, uint32_t n_ptr_ivs,
                                   uint32_t elem_bytes, PirOperand ptr_op,
                                   uint32_t *out_pi, uint32_t *out_stride, int64_t *out_delta,
                                   PirOperand *out_row_off, bool *out_has_row,
                                   PirInstId *out_off_pa) {
    *out_off_pa = PIR_INVALID_ID;
    *out_stride = 1u;
    if (out_row_off) memset(out_row_off, 0, sizeof(*out_row_off));
    if (out_has_row) *out_has_row = false;
    if (ptr_op.kind != PIR_OPER_VAL || ptr_op.u.val >= fn->values.len) return false;
    PirValueId pv = ptr_op.u.val;

    /* Direct pointer IV (`*p++`, `*p--`, `p += 2`, `p -= 2`) or pre-stepped (`*++p`, `*--p`). */
    for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
        int64_t abs_s = ptr_ivs[pi].step_bytes < 0 ? -ptr_ivs[pi].step_bytes : ptr_ivs[pi].step_bytes;
        uint32_t st = 0u;
        if (abs_s == (int64_t)elem_bytes) st = 1u;
        else if (elem_bytes >= 2u && abs_s == 2 * (int64_t)elem_bytes) st = 2u;
        else continue;
        if (pv == ptr_ivs[pi].ptr_val) {
            *out_pi     = pi;
            *out_stride = st;
            *out_delta  = 0;
            return true;
        }
        if (pv == ptr_ivs[pi].next_val) {
            *out_pi     = pi;
            *out_stride = st;
            *out_delta  = (ptr_ivs[pi].step_bytes > 0) ? (int64_t)st : -(int64_t)st;
            return true;
        }
    }

    /* Constant element-aligned offset or loop-invariant i64 byte offset from pointer IV:
     * `ptr_add(p | p_next, C * elem_bytes)` or `ptr_add(p | p_next, inv_i64_bytes)`. */
    const PirValueDef *vd = &fn->values.data[pv];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
    const PirInst *pa = &fn->insts.data[vd->def_inst];
    if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) return false;
    if (pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I32) return false;
    if (pa->operands[0].kind != PIR_OPER_VAL) return false;

    int64_t byte_off = 0;
    bool is_const_off = op_is_imm_i64(fn, pa->operands[1], &byte_off);
    bool is_inv_off = false;
    int64_t d = 0;
    if (is_const_off) {
        if ((byte_off % (int64_t)elem_bytes) != 0) return false;
        d = byte_off / (int64_t)elem_bytes;
        if (d < -1048576 || d > 1048576) return false;
    } else if (out_row_off && out_has_row && pa->operands[1].kind == PIR_OPER_VAL &&
               operand_outside_loop(fn, loop, pa->operands[1])) {
        PirType ot = lv_op_type(fn, pa->operands[1]);
        if (ot.kind == PIR_TYPE_SCALAR && ot.u.scalar == PIR_SCALAR_I64) {
            is_inv_off = true;
        } else {
            return false;
        }
    } else {
        return false;
    }

    PirValueId base_v = pa->operands[0].u.val;
    for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
        int64_t abs_s = ptr_ivs[pi].step_bytes < 0 ? -ptr_ivs[pi].step_bytes : ptr_ivs[pi].step_bytes;
        uint32_t st = 0u;
        if (abs_s == (int64_t)elem_bytes) st = 1u;
        else if (elem_bytes >= 2u && abs_s == 2 * (int64_t)elem_bytes) st = 2u;
        else continue;
        if (base_v == ptr_ivs[pi].ptr_val) {
            *out_pi     = pi;
            *out_stride = st;
            *out_delta  = d;
            if (is_inv_off) {
                *out_row_off = pa->operands[1];
                *out_has_row = true;
            }
            *out_off_pa = vd->def_inst;
            return true;
        }
        if (base_v == ptr_ivs[pi].next_val) {
            *out_pi     = pi;
            *out_stride = st;
            *out_delta  = d + ((ptr_ivs[pi].step_bytes > 0) ? (int64_t)st : -(int64_t)st);
            if (is_inv_off) {
                *out_row_off = pa->operands[1];
                *out_has_row = true;
            }
            *out_off_pa = vd->def_inst;
            return true;
        }
    }
    return false;
}

static bool lv_match_ptr_iv_strided_load(const PirFunction *fn, PirBlockId body_bid,
                                         const LvPtrIv *ptr_ivs, uint32_t n_ptr_ivs,
                                         uint32_t elem_bytes, PirOperand ptr_op,
                                         uint32_t *out_pi, int64_t *out_byte_delta,
                                         PirInstId *out_off_pa) {
    *out_off_pa = PIR_INVALID_ID;
    if (ptr_op.kind != PIR_OPER_VAL || ptr_op.u.val >= fn->values.len) return false;
    PirValueId pv = ptr_op.u.val;

    for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
        int64_t sb = ptr_ivs[pi].step_bytes;
        if (sb <= (int64_t)elem_bytes || sb > 65536) continue;
        if (pv == ptr_ivs[pi].ptr_val) {
            *out_pi = pi;
            *out_byte_delta = 0;
            return true;
        }
        if (pv == ptr_ivs[pi].next_val) {
            *out_pi = pi;
            *out_byte_delta = sb;
            return true;
        }
    }

    const PirValueDef *vd = &fn->values.data[pv];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
    const PirInst *pa = &fn->insts.data[vd->def_inst];
    if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) return false;
    if (pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I32) return false;
    if (pa->operands[0].kind != PIR_OPER_VAL) return false;
    int64_t byte_off = 0;
    if (!op_is_imm_i64(fn, pa->operands[1], &byte_off)) return false;
    if (byte_off < -1048576 || byte_off > 1048576) return false;

    PirValueId base_v = pa->operands[0].u.val;
    for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
        int64_t sb = ptr_ivs[pi].step_bytes;
        if (sb <= (int64_t)elem_bytes || sb > 65536) continue;
        if (base_v == ptr_ivs[pi].ptr_val) {
            *out_pi = pi;
            *out_byte_delta = byte_off;
            *out_off_pa = vd->def_inst;
            return true;
        }
        if (base_v == ptr_ivs[pi].next_val) {
            *out_pi = pi;
            *out_byte_delta = byte_off + sb;
            *out_off_pa = vd->def_inst;
            return true;
        }
    }
    return false;
}

/* Recursively match a pure loop-invariant pointer defined inside `body_bid`
 * (e.g. un-hoisted `ptr_add(inv_ptr, const)` or `addr @sym` after invariant unswitching). */
static bool lv_match_inv_in_body_ptr(const PirModule *mod, const PirFunction *fn,
                                     const PirLoop *loop, PirBlockId body_bid,
                                     PirOperand ptr_op, PirInstId *out_iids,
                                     uint32_t *out_n, uint32_t depth) {
    if (depth > 3u || pir_op_is_tls_sym(mod, &ptr_op)) return false;
    if (operand_outside_loop(fn, loop, ptr_op)) return true;
    if (ptr_op.kind != PIR_OPER_VAL || ptr_op.u.val >= fn->values.len) return false;
    const PirValueDef *vd = &fn->values.data[ptr_op.u.val];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != body_bid) return false;
    const PirInst *ins = &fn->insts.data[vd->def_inst];
    if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    if (ins->op == PIR_OP_ADDR && ins->operand_count == 1u &&
        ins->operands[0].kind == PIR_OPER_SYM && !pir_op_is_tls_sym(mod, &ins->operands[0])) {
        if (*out_n < 4u) out_iids[(*out_n)++] = vd->def_inst;
        return true;
    }
    if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
        !(ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32) &&
        operand_outside_loop(fn, loop, ins->operands[1]) &&
        lv_match_inv_in_body_ptr(mod, fn, loop, body_bid, ins->operands[0],
                                 out_iids, out_n, depth + 1u)) {
        if (*out_n < 4u) out_iids[(*out_n)++] = vd->def_inst;
        return true;
    }
    return false;
}

static bool lv_op_i16_rng(const PirFunction *fn, PirOperand op,
                          const bool *has_rng, const int32_t *rlo, const int32_t *rhi,
                          int32_t *out_lo, int32_t *out_hi) {
    int64_t cv = 0;
    if (pir_op_const_i64(fn, op, &cv)) {
        int32_t s32 = (int32_t)(uint32_t)(uint64_t)cv;
        if (s32 < -32768 || s32 > 32767) return false;
        *out_lo = s32;
        *out_hi = s32;
        return true;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len && has_rng[op.u.val]) {
        *out_lo = rlo[op.u.val];
        *out_hi = rhi[op.u.val];
        return true;
    }
    return false;
}

static inline int32_t lv_sar_i32(int32_t x, uint32_t sh) {
    if (sh == 0u) return x;
    if (x >= 0) return (int32_t)((uint32_t)x >> sh);
    return (int32_t)(~((~(uint32_t)x) >> sh));
}

/* Trace a pointer operand to a local PIR_OP_ALLOCA_PTR instruction ID, or PIR_INVALID_ID. */
static PirInstId lv_ptr_alloca_base(const PirFunction *fn, PirOperand op, uint8_t ptr_bytes) {
    PirPtrInfo pi = pir_alias_decompose(fn, op, ptr_bytes);
    if (pi.kind == PIR_PTR_ALLOCA && pi.obj_id < fn->insts.len &&
        fn->insts.data[pi.obj_id].op == PIR_OP_ALLOCA_PTR) {
        return (PirInstId)pi.obj_id;
    }
    return PIR_INVALID_ID;
}

/* Return true if a tiny-trip candidate loop loads or stores a local PIR_OP_ALLOCA_PTR that
 * also has scalar LOAD/STORE accesses outside this loop in the same function. Vectorizing a
 * 1-or-2 vector-iteration loop over such an alloca blocks SROA from promoting the array to
 * scalar registers and triggers scalar<->vector STLF stalls on the stack (e.g. xxHash acc[8]). */
static bool lv_has_tiny_alloca_scalar_bridge(const PirFunction *fn, const PirCfg *cfg,
                                             const PirLoop *loop, PirBlockId body_bid,
                                             uint8_t ptr_bytes) {
    const PirBlock *body = &fn->blocks.data[body_bid];
    PirInstId allocas[16];
    uint32_t  n_allocas = 0u;
    for (uint32_t j = 0u; j < body->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[body->insts.data[j]];
        PirOperand ptr_op;
        if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u) {
            ptr_op = ins->operands[0];
        } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
            ptr_op = ins->operands[1];
        } else {
            continue;
        }
        PirInstId aid = lv_ptr_alloca_base(fn, ptr_op, ptr_bytes);
        if (aid == PIR_INVALID_ID) continue;
        bool dup = false;
        for (uint32_t k = 0u; k < n_allocas; ++k) {
            if (allocas[k] == aid) {
                dup = true;
                break;
            }
        }
        if (!dup && n_allocas < 16u) {
            allocas[n_allocas++] = aid;
        }
    }
    if (n_allocas == 0u) return false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (cfg && b < cfg->num_blocks && !cfg->reachable[b]) continue;
        if (b < loop->num_blocks && loop->in_loop[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            PirOperand ptr_op;
            if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                ins->ty.kind != PIR_TYPE_VECTOR) {
                ptr_op = ins->operands[0];
            } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u &&
                       ins->ty.kind != PIR_TYPE_VECTOR) {
                ptr_op = ins->operands[1];
            } else {
                continue;
            }
            PirInstId aid = lv_ptr_alloca_base(fn, ptr_op, ptr_bytes);
            if (aid == PIR_INVALID_ID) continue;
            for (uint32_t k = 0u; k < n_allocas; ++k) {
                if (allocas[k] == aid) return true;
            }
        }
    }
    return false;
}

typedef enum {
    RED_KIND_OP   = 0, /* ADD / FADD / AND / OR / XOR */
    RED_KIND_SMIN = 1,
    RED_KIND_SMAX = 2,
    RED_KIND_UMIN = 3,
    RED_KIND_UMAX = 4
} LvRedKind;

#define LV_MAX_RED_ACCS 4u

typedef struct {
    uint32_t   param_idx;
    PirValueId acc_param;
    PirValueId acc_next;
    PirType    acc_ty;
    uint32_t   acc_bytes;
    bool       is_float;
    PirOperand acc_init;
    LvRedKind  kind;
    PirOpcode  red_op;
    uint32_t   red_flags;
    bool       is_fma;
    bool       is_cond_red;     /* select(cond, op(acc, delta), acc) or add(acc, zext/sext(cmp)) */
    bool       cond_invert;     /* true when update is on false arm of select */
    bool       cond_is_sub;     /* true when inner op is sub(acc, delta) -> add(acc, 0 - delta) */
    PirOperand cond_op;         /* scalar i8 condition value in body_bid */
    PirOperand rhs;
    PirOperand fma_a;
    PirOperand fma_b;
    PirInstId  red_inst_id;
    PirInstId  red_cmp_id;
    PirInstId  cond_inner_id;
    PirInstId  acc_ext_id;
    PirInstId  red_trunc_id;
    PirInstId  rhs_ext_id;
    PirValueId vinit;
    PirValueId va_cur[4];
    PirValueId va_next[4];
    PirValueId acc_mid;
} LvRedAcc;

static bool red_is_assoc_op(PirOpcode op, uint32_t flags, bool is_float) {
    if ((flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    if (is_float) return op == PIR_OP_FADD && (flags & PIR_FLAG_FAST) != 0u;
    return op == PIR_OP_ADD || op == PIR_OP_XOR || op == PIR_OP_OR || op == PIR_OP_AND;
}

static PirValueId lv_emit_red_bin(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                  LvRedKind kind, PirOpcode red_op, uint32_t red_flags,
                                  PirType ty, PirOperand a, PirOperand b,
                                  const char *name, uint32_t sline) {
    if (kind == RED_KIND_OP) {
        return lv_emit_bin(mod, fn, bid, red_op, ty, ty, red_flags, a, b, name, sline);
    }
    PirOpcode cmp_op = (kind == RED_KIND_SMIN) ? PIR_OP_CMP_LT_S
                     : (kind == RED_KIND_SMAX) ? PIR_OP_CMP_GT_S
                     : (kind == RED_KIND_UMIN) ? PIR_OP_CMP_LT_U
                                               : PIR_OP_CMP_GT_U;
    PirType mask_ty = (ty.kind == PIR_TYPE_VECTOR)
                    ? pir_type_vec(pir_vec_mask_type(ty.u.vec))
                    : pir_type_scalar(PIR_SCALAR_I8);
    PirValueId m = lv_emit_bin(mod, fn, bid, cmp_op, ty, mask_ty, PIR_FLAG_NONE, a, b, "rv_mc", sline);
    return pir_emit_select(mod, fn, bid, ty, pir_op_val(m, mask_ty), a, b, name, sline, 0u);
}

/* Horizontal tree shuffle reduction + lane-0 extract (supports arithmetic/bitwise & min/max). */
static PirValueId lv_emit_horiz_reduce_kind(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                            PirValueId cur_v, PirType vec_ty, PirType elem_ty,
                                            uint32_t vf, uint32_t elem_bytes,
                                            LvRedKind kind, PirOpcode red_op, uint32_t red_flags,
                                            const char *sh_name, const char *rd_name,
                                            const char *ex_name, uint32_t sline) {
    for (uint32_t half = vf / 2u; half >= 1u; half /= 2u) {
        PirValueId shv = pir_fn_new_val(mod, fn, sh_name, vec_ty, bid, PIR_INVALID_ID, 0u);
        PirInst sh = pir_make_inst(PIR_OP_SHUFFLE, vec_ty, sline, 0u);
        sh.operands = pir_alloc_ops(mod, 2u);
        sh.operands[0] = pir_op_val(cur_v, vec_ty);
        sh.operands[1] = pir_op_val(cur_v, vec_ty);
        sh.operand_count = 2u;
        sh.shuffle_len = vf;
        sh.shuffle_mask = (uint8_t *)pir_arena_alloc(&mod->arena, vf);
        uint32_t k_bytes = half * elem_bytes;
        bool use_xor_shuf = (vf * elem_bytes > 16u && k_bytes >= 2u);
        for (uint32_t l = 0u; l < vf; ++l) {
            /* On 256/512-bit vectors, use XOR-butterfly for >= 2-byte strides so AVX-512
             * (vshufi64x2/vpermq/vpshufd/vpshuflw+hw) and AVX2 (vperm2i128/vpermq/vpshufd/vpshuflw+hw)
             * avoid stack spills; on 128-bit vectors, cyclic shift emits 1 op on ARM64 (ext) & SSE2. */
            sh.shuffle_mask[l] = (uint8_t)(use_xor_shuf
                ? (l ^ half)
                : ((l + half) % vf));
        }
        sh.results[0] = shv;
        pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, sh);
        cur_v = lv_emit_red_bin(mod, fn, bid, kind, red_op, red_flags, vec_ty,
                                pir_op_val(cur_v, vec_ty), pir_op_val(shv, vec_ty), rd_name, sline);
    }
    PirValueId hval = pir_fn_new_val(mod, fn, ex_name, elem_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ex = pir_make_inst(PIR_OP_EXTRACT, vec_ty, sline, 0u);
    ex.imm_u64 = 0u;
    ex.operands = pir_alloc_ops(mod, 1u);
    ex.operands[0] = pir_op_val(cur_v, vec_ty);
    ex.operand_count = 1u;
    ex.results[0] = hval;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ex);
    return hval;
}

static PirValueId lv_emit_horiz_reduce(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                       PirValueId cur_v, PirType vec_ty, PirType elem_ty,
                                       uint32_t vf, uint32_t elem_bytes,
                                       PirOpcode red_op, uint32_t red_flags,
                                       const char *sh_name, const char *rd_name,
                                       const char *ex_name, uint32_t sline) {
    return lv_emit_horiz_reduce_kind(mod, fn, bid, cur_v, vec_ty, elem_ty,
                                     vf, elem_bytes, RED_KIND_OP, red_op, red_flags,
                                     sh_name, rd_name, ex_name, sline);
}

static PirValueId lv_emit_red_vinit(PirModule *mod, PirFunction *fn, PirBlockId vpre_bid,
                                    const LvRedAcc *ra, PirType avty, uint32_t sline) {
    PirOperand id_sc;
    memset(&id_sc, 0, sizeof(id_sc));
    if (ra->kind != RED_KIND_OP) {
        /* Min/max is idempotent: splat acc_init into every lane. */
        id_sc = ra->acc_init;
    } else if (ra->is_float) {
        /* IEEE 754 additive identity for fadd is -0.0 (preserves -0.0 + -0.0 == -0.0). */
        id_sc.kind = PIR_OPER_IMM_FLOAT;
        id_sc.type = ra->acc_ty;
        id_sc.u.imm_float.raw_val = -0.0;
        if (ra->acc_ty.u.scalar == PIR_SCALAR_F32) {
            id_sc.u.imm_float.bits         = UINT64_C(0x80000000);
            id_sc.u.imm_float.f32_bits     = 0x80000000u;
            id_sc.u.imm_float.has_f32_bits = true;
        } else {
            id_sc.u.imm_float.bits = UINT64_C(0x8000000000000000);
        }
    } else if (ra->red_op == PIR_OP_AND) {
        id_sc = pir_op_imm_i(1u, true, ra->acc_ty); /* -1 */
    } else {
        id_sc = pir_op_imm_i(0u, false, ra->acc_ty);
    }
    return lv_emit_un(mod, fn, vpre_bid, PIR_OP_SPLAT, avty, avty, id_sc, "rv_init", sline);
}

static PirValueId lv_emit_red_step_vec(PirModule *mod, PirFunction *fn,
                                       PirBlockId vpre_bid, PirBlockId vbody_bid,
                                       const LvRedAcc *ra, PirType avty, uint32_t vf,
                                       uint32_t u, PirValueId *vmap_u,
                                       const PirValueId *inv_map, uint32_t orig_nvals,
                                       SplatEntry *splats, uint32_t *nsplats, uint32_t max_splats,
                                       uint32_t sline) {
    if (ra->is_fma) {
        PirValueId an = pir_fn_new_val(mod, fn, "rv_an", avty, vbody_bid, PIR_INVALID_ID, 0u);
        PirOperand oa = ra->fma_a, ob = ra->fma_b;
        if (inv_map && oa.kind == PIR_OPER_VAL && oa.u.val < orig_nvals && inv_map[oa.u.val] != PIR_INVALID_ID) {
            oa.u.val = inv_map[oa.u.val];
        }
        if (inv_map && ob.kind == PIR_OPER_VAL && ob.u.val < orig_nvals && inv_map[ob.u.val] != PIR_INVALID_ID) {
            ob.u.val = inv_map[ob.u.val];
        }
        PirValueId fa = (ra->fma_a.kind == PIR_OPER_VAL && ra->fma_a.u.val < orig_nvals &&
                         vmap_u[ra->fma_a.u.val] != PIR_INVALID_ID)
            ? vmap_u[ra->fma_a.u.val]
            : get_or_emit_splat(mod, fn, vpre_bid, splats, nsplats, max_splats, oa, avty, sline);
        PirValueId fb = (ra->fma_b.kind == PIR_OPER_VAL && ra->fma_b.u.val < orig_nvals &&
                         vmap_u[ra->fma_b.u.val] != PIR_INVALID_ID)
            ? vmap_u[ra->fma_b.u.val]
            : get_or_emit_splat(mod, fn, vpre_bid, splats, nsplats, max_splats, ob, avty, sline);
        PirInst acc_i = pir_make_inst(PIR_OP_FMA, avty, sline, 0u);
        acc_i.flags = ra->red_flags;
        acc_i.operands = pir_alloc_ops(mod, 3u);
        acc_i.operands[0] = pir_op_val(fa, avty);
        acc_i.operands[1] = pir_op_val(fb, avty);
        acc_i.operands[2] = pir_op_val(ra->va_cur[u], avty);
        acc_i.operand_count = 3u;
        acc_i.results[0] = an;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, acc_i);
        return an;
    }
    if (ra->is_cond_red) {
        PirValueId vm = vmap_u[ra->cond_op.u.val];
        PirType vm_ty = fn->values.data[vm].type;
        PirVecType want_mvt = pir_vec_mask_type(avty.u.vec);
        if (vm_ty.u.vec != want_mvt) {
            PirScalarType c_sc = pir_vec_elem_scalar(vm_ty.u.vec);
            PirScalarType d_sc = pir_vec_elem_scalar(want_mvt);
            if (pir_scalar_bits(c_sc, 8u) < pir_scalar_bits(d_sc, 8u)) {
                vm = lv_emit_vec_int_ext(mod, fn, vbody_bid, PIR_OP_SEXT, vm, c_sc, d_sc,
                                         vf, "rv_mw", sline);
            } else {
                vm = lv_emit_vec_int_trunc(mod, fn, vbody_bid, vm, c_sc, d_sc,
                                           vf, "rv_mt", sline);
            }
            vm_ty = pir_type_vec(want_mvt);
        }
        PirOperand ro = ra->rhs;
        PirValueId vdelta;
        if (ro.kind == PIR_OPER_VAL && ro.u.val < orig_nvals && vmap_u[ro.u.val] != PIR_INVALID_ID) {
            vdelta = vmap_u[ro.u.val];
        } else {
            if (inv_map && ro.kind == PIR_OPER_VAL && ro.u.val < orig_nvals && inv_map[ro.u.val] != PIR_INVALID_ID) {
                ro.u.val = inv_map[ro.u.val];
            }
            vdelta = get_or_emit_splat(mod, fn, vpre_bid, splats, nsplats, max_splats, ro, avty, sline);
        }
        if (ra->cond_is_sub) {
            /* ra->vinit is splat(0) for integer ADD, so 0 - vdelta is exact negation. */
            vdelta = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_SUB, avty, avty, PIR_FLAG_NONE,
                                 pir_op_val(ra->vinit, avty), pir_op_val(vdelta, avty),
                                 "rv_neg", sline);
        }
        PirValueId vmasked = pir_emit_select(
            mod, fn, vbody_bid, avty, pir_op_val(vm, vm_ty),
            pir_op_val(ra->cond_invert ? ra->vinit : vdelta, avty),
            pir_op_val(ra->cond_invert ? vdelta : ra->vinit, avty),
            "rv_md", sline, 0u);
        return lv_emit_red_bin(mod, fn, vbody_bid, RED_KIND_OP, ra->red_op, ra->red_flags, avty,
                               pir_op_val(ra->va_cur[u], avty), pir_op_val(vmasked, avty),
                               "rv_an", sline);
    }
    PirOperand ro = ra->rhs;
    PirValueId vrhs;
    if (ro.kind == PIR_OPER_VAL && ro.u.val < orig_nvals && vmap_u[ro.u.val] != PIR_INVALID_ID) {
        vrhs = vmap_u[ro.u.val];
    } else {
        if (inv_map && ro.kind == PIR_OPER_VAL && ro.u.val < orig_nvals && inv_map[ro.u.val] != PIR_INVALID_ID) {
            ro.u.val = inv_map[ro.u.val];
        }
        vrhs = get_or_emit_splat(mod, fn, vpre_bid, splats, nsplats, max_splats, ro, avty, sline);
    }
    return lv_emit_red_bin(mod, fn, vbody_bid, ra->kind, ra->red_op, ra->red_flags, avty,
                           pir_op_val(ra->va_cur[u], avty), pir_op_val(vrhs, avty),
                           "rv_an", sline);
}

static PirValueId lv_emit_red_epilogue(PirModule *mod, PirFunction *fn, PirBlockId vexit_bid,
                                       const LvRedAcc *ra, PirType avty,
                                       uint32_t vf, uint32_t unroll, uint32_t sline) {
    PirValueId cur_v = ra->va_cur[0];
    if (unroll == 2u) {
        cur_v = lv_emit_red_bin(mod, fn, vexit_bid, ra->kind, ra->red_op,
                                ra->red_flags, avty,
                                pir_op_val(ra->va_cur[0], avty),
                                pir_op_val(ra->va_cur[1], avty),
                                "rv_comb", sline);
    } else if (unroll == 4u) {
        PirValueId comb_a = lv_emit_red_bin(mod, fn, vexit_bid, ra->kind, ra->red_op,
                                            ra->red_flags, avty,
                                            pir_op_val(ra->va_cur[0], avty),
                                            pir_op_val(ra->va_cur[2], avty),
                                            "rv_c0", sline);
        PirValueId comb_b = lv_emit_red_bin(mod, fn, vexit_bid, ra->kind, ra->red_op,
                                            ra->red_flags, avty,
                                            pir_op_val(ra->va_cur[1], avty),
                                            pir_op_val(ra->va_cur[3], avty),
                                            "rv_c1", sline);
        cur_v = lv_emit_red_bin(mod, fn, vexit_bid, ra->kind, ra->red_op,
                                ra->red_flags, avty,
                                pir_op_val(comb_a, avty), pir_op_val(comb_b, avty),
                                "rv_comb", sline);
    }
    PirValueId hval = lv_emit_horiz_reduce_kind(
        mod, fn, vexit_bid, cur_v, avty, ra->acc_ty,
        vf, ra->acc_bytes, ra->kind, ra->red_op, ra->red_flags,
        "rv_sh", "rv_rd", "rv_hval", sline);
    if (ra->kind == RED_KIND_OP) {
        return lv_emit_bin(mod, fn, vexit_bid, ra->red_op,
                           ra->acc_ty, ra->acc_ty, ra->red_flags,
                           ra->acc_init, pir_op_val(hval, ra->acc_ty),
                           "rv_amid", sline);
    }
    /* acc_init was already splatted into every vector lane (idempotent min/max). */
    return hval;
}

/* Estimate peak simultaneous live vector registers for a single unrolled vector
 * stream of `body` (loop-invariant splatted constants/values + reduction accs +
 * peak in-body live vector/mask SSA values). */
static uint32_t lv_estimate_live_vregs(const PirFunction *fn, const PirBlock *body,
                                       uint32_t nb, const BodyInstInfo *binfo,
                                       const bool *is_vec_val, const bool *is_mask_val,
                                       const LvRedAcc *accs, uint32_t n_accs) {
    uint32_t *last_use = (uint32_t *)calloc(fn->values.len + 1u, sizeof(uint32_t));
    if (!last_use) abort();
    PirOperand inv_ops[32];
    uint32_t n_inv = 0u;

    for (uint32_t j = 0u; j < nb; ++j) {
        if (!binfo[j].is_vec_op) continue;
        const PirInst *ins = &fn->insts.data[body->insts.data[j]];
        uint32_t nops = (ins->op == PIR_OP_LOAD)  ? 0u
                      : (ins->op == PIR_OP_STORE) ? 1u : ins->operand_count;
        for (uint32_t k = 0u; k < nops; ++k) {
            PirOperand op = ins->operands[k];
            if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len &&
                (is_vec_val[op.u.val] || is_mask_val[op.u.val])) {
                last_use[op.u.val] = j + 1u;
            } else {
                /* Constant shift counts lower to immediate vector shifts (no splat reg). */
                uint64_t shc = 0u;
                if ((ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) &&
                    k == 1u && pir_op_const_int(fn, op, &shc)) {
                    continue;
                }
                bool seen = false;
                for (uint32_t s = 0u; s < n_inv; ++s) {
                    if (pir_operand_eq_exact(inv_ops[s], op)) { seen = true; break; }
                }
                if (!seen && n_inv < 32u) inv_ops[n_inv++] = op;
            }
        }
    }
    for (uint32_t a = 0u; a < n_accs; ++a) {
        PirOperand rops[3];
        uint32_t nrops = 0u;
        if (accs[a].is_fma) {
            rops[nrops++] = accs[a].fma_a;
            rops[nrops++] = accs[a].fma_b;
        } else {
            rops[nrops++] = accs[a].rhs;
        }
        if (accs[a].is_cond_red) rops[nrops++] = accs[a].cond_op;
        for (uint32_t r = 0u; r < nrops; ++r) {
            PirOperand op = rops[r];
            if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len &&
                (is_vec_val[op.u.val] || is_mask_val[op.u.val])) {
                last_use[op.u.val] = nb + 1u;
            } else {
                bool seen = false;
                for (uint32_t s = 0u; s < n_inv; ++s) {
                    if (pir_operand_eq_exact(inv_ops[s], op)) { seen = true; break; }
                }
                if (!seen && n_inv < 32u) inv_ops[n_inv++] = op;
            }
        }
    }

    uint32_t cur_live = 0u, peak_live = 0u;
    for (uint32_t j = 0u; j < nb; ++j) {
        if (!binfo[j].is_vec_op) continue;
        const PirInst *ins = &fn->insts.data[body->insts.data[j]];
        PirValueId rv = ins->results[0];
        if (rv != PIR_INVALID_ID && rv < fn->values.len &&
            (is_vec_val[rv] || is_mask_val[rv]) && last_use[rv] > j + 1u) {
            cur_live++;
            if (cur_live > peak_live) peak_live = cur_live;
        }
        uint32_t nops = (ins->op == PIR_OP_LOAD)  ? 0u
                      : (ins->op == PIR_OP_STORE) ? 1u : ins->operand_count;
        for (uint32_t k = 0u; k < nops; ++k) {
            PirOperand op = ins->operands[k];
            if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len &&
                last_use[op.u.val] == j + 1u) {
                last_use[op.u.val] = 0u;
                if (cur_live > 0u) cur_live--;
            }
        }
    }
    free(last_use);
    return n_inv + n_accs + peak_live;
}

static bool lv_match_ext_narrow(const PirFunction *fn, PirBlockId body_bid,
                                PirOperand op, PirType acc_ty, PirType wide_ty,
                                PirOpcode *out_ext_op, PirInstId *out_ext_id,
                                PirOperand *out_narrow) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    if (fn->values.data[op.u.val].def_block != body_bid) return false;
    PirInstId eid = fn->values.data[op.u.val].def_inst;
    if (eid == PIR_INVALID_ID) return false;
    const PirInst *eins = &fn->insts.data[eid];
    if ((eins->op != PIR_OP_SEXT && eins->op != PIR_OP_ZEXT) ||
        eins->operand_count != 1u || !pir_type_eq(eins->ty, wide_ty)) {
        return false;
    }
    if (!pir_type_eq(lv_op_type(fn, eins->operands[0]), acc_ty)) return false;
    *out_ext_op = eins->op;
    *out_ext_id = eid;
    *out_narrow = eins->operands[0];
    return true;
}

static bool lv_match_single_red_acc(const PirFunction *fn, const PirTargetSpec *target,
                                    PirBlockId body_bid, LvRedAcc *ra) {
    PirValueId acc = ra->acc_param;
    PirType acc_ty = ra->acc_ty;
    bool acc_is_float = ra->is_float;
    uint32_t acc_bytes = ra->acc_bytes;
    PirInstId an_id = fn->values.data[ra->acc_next].def_inst;
    if (an_id == PIR_INVALID_ID) return false;
    const PirInst *an_ins = &fn->insts.data[an_id];

    ra->kind          = RED_KIND_OP;
    ra->red_op        = PIR_OP_ADD;
    ra->red_flags     = PIR_FLAG_NONE;
    ra->is_fma        = false;
    ra->is_cond_red   = false;
    ra->cond_invert   = false;
    ra->cond_is_sub   = false;
    ra->red_inst_id   = an_id;
    ra->red_cmp_id    = PIR_INVALID_ID;
    ra->cond_inner_id = PIR_INVALID_ID;
    ra->acc_ext_id    = PIR_INVALID_ID;
    ra->red_trunc_id  = PIR_INVALID_ID;
    ra->rhs_ext_id    = PIR_INVALID_ID;
    uint32_t orig_red_flags = PIR_FLAG_NONE;
    const uint32_t trap_mask = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;

    if (acc_is_float && an_ins->op == PIR_OP_FMA &&
        (an_ins->flags & PIR_FLAG_FAST) != 0u &&
        target->caps.has_hw_vec_fma && an_ins->operand_count == 3u &&
        an_ins->operands[2].kind == PIR_OPER_VAL && an_ins->operands[2].u.val == acc) {
        ra->is_fma     = true;
        ra->red_op     = PIR_OP_FADD;
        orig_red_flags = an_ins->flags;
        ra->fma_a      = an_ins->operands[0];
        ra->fma_b      = an_ins->operands[1];
    } else if (red_is_assoc_op(an_ins->op, an_ins->flags, acc_is_float) && an_ins->operand_count == 2u) {
        if (an_ins->operands[0].kind == PIR_OPER_VAL && an_ins->operands[0].u.val == acc) {
            ra->red_op = an_ins->op; orig_red_flags = an_ins->flags; ra->rhs = an_ins->operands[1];
        } else if (an_ins->operands[1].kind == PIR_OPER_VAL && an_ins->operands[1].u.val == acc) {
            ra->red_op = an_ins->op; orig_red_flags = an_ins->flags; ra->rhs = an_ins->operands[0];
        } else {
            return false;
        }
        /* Match threshold-count reduction `add(acc, zext/sext(cmp))` -> conditional +1 reduction. */
        if (!acc_is_float && ra->red_op == PIR_OP_ADD &&
            ra->rhs.kind == PIR_OPER_VAL && ra->rhs.u.val < fn->values.len &&
            fn->values.data[ra->rhs.u.val].def_block == body_bid &&
            fn->values.data[ra->rhs.u.val].def_inst != PIR_INVALID_ID) {
            PirInstId zid = fn->values.data[ra->rhs.u.val].def_inst;
            const PirInst *zins = &fn->insts.data[zid];
            if ((zins->op == PIR_OP_ZEXT || zins->op == PIR_OP_SEXT) &&
                zins->operand_count == 1u &&
                zins->operands[0].kind == PIR_OPER_VAL &&
                zins->operands[0].u.val < fn->values.len &&
                fn->values.data[zins->operands[0].u.val].def_block == body_bid &&
                fn->values.data[zins->operands[0].u.val].def_inst != PIR_INVALID_ID) {
                const PirInst *cins = &fn->insts.data[fn->values.data[zins->operands[0].u.val].def_inst];
                if (lv_is_cmp_op(cins->op)) {
                    ra->is_cond_red   = true;
                    ra->cond_invert   = false;
                    ra->cond_is_sub   = false;
                    ra->cond_op       = zins->operands[0];
                    ra->rhs           = pir_op_imm_i(1u, false, acc_ty);
                    ra->cond_inner_id = zid;
                }
            }
        }
    } else if (!acc_is_float && (an_ins->flags & trap_mask) == 0u && an_ins->operand_count == 2u &&
               (an_ins->op == PIR_OP_MIN_S || an_ins->op == PIR_OP_MAX_S ||
                an_ins->op == PIR_OP_MIN_U || an_ins->op == PIR_OP_MAX_U)) {
        if (an_ins->operands[0].kind == PIR_OPER_VAL && an_ins->operands[0].u.val == acc) {
            ra->rhs = an_ins->operands[1];
        } else if (an_ins->operands[1].kind == PIR_OPER_VAL && an_ins->operands[1].u.val == acc) {
            ra->rhs = an_ins->operands[0];
        } else {
            return false;
        }
        ra->kind = (an_ins->op == PIR_OP_MIN_S) ? RED_KIND_SMIN
                 : (an_ins->op == PIR_OP_MAX_S) ? RED_KIND_SMAX
                 : (an_ins->op == PIR_OP_MIN_U) ? RED_KIND_UMIN
                                                : RED_KIND_UMAX;
        return true;
    } else if (!acc_is_float && (acc_bytes == 1u || acc_bytes == 2u) &&
               an_ins->op == PIR_OP_TRUNC && an_ins->operand_count == 1u &&
               an_ins->operands[0].kind == PIR_OPER_VAL) {
        /* C-promoted narrow reduction:
         *  - trunc.i16(add/and/or/xor.i32(sext/zext(acc), sext/zext(rhs)))
         *  - trunc.i16(min/max.i32(sext/zext(acc), sext/zext(rhs)))
         *  - trunc.i16(select.i32(cmp(ext(acc), ext(rhs)), ext(acc), ext(rhs))) */
        PirValueId wv = an_ins->operands[0].u.val;
        if (wv >= fn->values.len || fn->values.data[wv].def_block != body_bid ||
            fn->values.data[wv].def_inst == PIR_INVALID_ID) return false;
        ra->red_trunc_id = an_id;
        ra->red_inst_id  = fn->values.data[wv].def_inst;
        const PirInst *wins = &fn->insts.data[ra->red_inst_id];
        if (red_is_assoc_op(wins->op, wins->flags, false) && wins->operand_count == 2u) {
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
                        ra->acc_ext_id = eid;
                        break;
                    }
                }
            }
            if (acc_side < 0) return false;
            PirOperand other = wins->operands[1 - acc_side];
            if (other.kind != PIR_OPER_VAL || other.u.val >= fn->values.len ||
                fn->values.data[other.u.val].def_block != body_bid ||
                fn->values.data[other.u.val].def_inst == PIR_INVALID_ID) return false;
            ra->rhs_ext_id = fn->values.data[other.u.val].def_inst;
            const PirInst *reins = &fn->insts.data[ra->rhs_ext_id];
            if ((reins->op != PIR_OP_SEXT && reins->op != PIR_OP_ZEXT) || reins->operand_count != 1u ||
                !pir_type_eq(lv_op_type(fn, reins->operands[0]), acc_ty)) {
                return false;
            }
            ra->red_op = wins->op;
            orig_red_flags = wins->flags;
            ra->rhs = reins->operands[0];
        } else if ((wins->flags & trap_mask) == 0u && wins->operand_count == 2u &&
                   pir_type_is_int(wins->ty) &&
                   pir_scalar_int_bits(wins->ty) > acc_bytes * 8u &&
                   (wins->op == PIR_OP_MIN_S || wins->op == PIR_OP_MAX_S ||
                    wins->op == PIR_OP_MIN_U || wins->op == PIR_OP_MAX_U)) {
            PirOpcode ea_op = PIR_OP_UNREACHABLE, eb_op = PIR_OP_UNREACHABLE;
            PirInstId ea_id = PIR_INVALID_ID, eb_id = PIR_INVALID_ID;
            PirOperand na, nb;
            if (!lv_match_ext_narrow(fn, body_bid, wins->operands[0], acc_ty, wins->ty,
                                     &ea_op, &ea_id, &na) ||
                !lv_match_ext_narrow(fn, body_bid, wins->operands[1], acc_ty, wins->ty,
                                     &eb_op, &eb_id, &nb) ||
                ea_op != eb_op) {
                return false;
            }
            bool op_is_s = (wins->op == PIR_OP_MIN_S || wins->op == PIR_OP_MAX_S);
            bool want_max = (wins->op == PIR_OP_MAX_S || wins->op == PIR_OP_MAX_U);
            bool res_signed = false;
            if (ea_op == PIR_OP_SEXT && op_is_s) {
                res_signed = true;
            } else if (ea_op == PIR_OP_ZEXT) {
                res_signed = false;
            } else {
                return false;
            }
            if (na.kind == PIR_OPER_VAL && na.u.val == acc) {
                ra->acc_ext_id = ea_id;
                ra->rhs_ext_id = eb_id;
                ra->rhs        = nb;
            } else if (nb.kind == PIR_OPER_VAL && nb.u.val == acc) {
                ra->acc_ext_id = eb_id;
                ra->rhs_ext_id = ea_id;
                ra->rhs        = na;
            } else {
                return false;
            }
            ra->kind = res_signed ? (want_max ? RED_KIND_SMAX : RED_KIND_SMIN)
                                  : (want_max ? RED_KIND_UMAX : RED_KIND_UMIN);
            return true;
        } else if (wins->op == PIR_OP_SELECT && wins->operand_count == 3u &&
                   (wins->flags & trap_mask) == 0u &&
                   pir_type_is_int(wins->ty) &&
                   pir_scalar_int_bits(wins->ty) > acc_bytes * 8u &&
                   wins->operands[0].kind == PIR_OPER_VAL &&
                   wins->operands[0].u.val < fn->values.len &&
                   fn->values.data[wins->operands[0].u.val].def_block == body_bid &&
                   fn->values.data[wins->operands[0].u.val].def_inst != PIR_INVALID_ID) {
            PirInstId cid = fn->values.data[wins->operands[0].u.val].def_inst;
            const PirInst *cins = &fn->insts.data[cid];
            if (cins->operand_count != 2u || !pir_type_eq(cins->ty, wins->ty)) return false;
            bool is_s = (cins->op == PIR_OP_CMP_LT_S || cins->op == PIR_OP_CMP_LE_S ||
                         cins->op == PIR_OP_CMP_GT_S || cins->op == PIR_OP_CMP_GE_S);
            bool is_u = (cins->op == PIR_OP_CMP_LT_U || cins->op == PIR_OP_CMP_LE_U ||
                         cins->op == PIR_OP_CMP_GT_U || cins->op == PIR_OP_CMP_GE_U);
            if (!is_s && !is_u) return false;
            bool is_gt = (cins->op == PIR_OP_CMP_GT_S || cins->op == PIR_OP_CMP_GE_S ||
                          cins->op == PIR_OP_CMP_GT_U || cins->op == PIR_OP_CMP_GE_U);
            PirOperand oa = cins->operands[0], ob = cins->operands[1];
            PirOperand ot = wins->operands[1], of_op = wins->operands[2];
            bool sel_a_on_true = false;
            if (pir_operand_eq_exact(ot, oa) && pir_operand_eq_exact(of_op, ob)) {
                sel_a_on_true = true;
            } else if (pir_operand_eq_exact(ot, ob) && pir_operand_eq_exact(of_op, oa)) {
                sel_a_on_true = false;
            } else {
                return false;
            }
            PirOpcode ea_op = PIR_OP_UNREACHABLE, eb_op = PIR_OP_UNREACHABLE;
            PirInstId ea_id = PIR_INVALID_ID, eb_id = PIR_INVALID_ID;
            PirOperand na, nb;
            if (!lv_match_ext_narrow(fn, body_bid, oa, acc_ty, wins->ty, &ea_op, &ea_id, &na) ||
                !lv_match_ext_narrow(fn, body_bid, ob, acc_ty, wins->ty, &eb_op, &eb_id, &nb) ||
                ea_op != eb_op) {
                return false;
            }
            bool res_signed = false;
            if (ea_op == PIR_OP_SEXT && is_s) {
                res_signed = true;
            } else if (ea_op == PIR_OP_ZEXT) {
                res_signed = false;
            } else {
                return false;
            }
            if (na.kind == PIR_OPER_VAL && na.u.val == acc) {
                ra->acc_ext_id = ea_id;
                ra->rhs_ext_id = eb_id;
                ra->rhs        = nb;
            } else if (nb.kind == PIR_OPER_VAL && nb.u.val == acc) {
                ra->acc_ext_id = eb_id;
                ra->rhs_ext_id = ea_id;
                ra->rhs        = na;
            } else {
                return false;
            }
            bool want_max = (is_gt == sel_a_on_true);
            ra->kind       = res_signed ? (want_max ? RED_KIND_SMAX : RED_KIND_SMIN)
                                        : (want_max ? RED_KIND_UMAX : RED_KIND_UMIN);
            ra->red_cmp_id = cid;
            return true;
        } else {
            return false;
        }
    } else if (an_ins->op == PIR_OP_SELECT && an_ins->operand_count == 3u &&
               (an_ins->flags & trap_mask) == 0u &&
               an_ins->operands[0].kind == PIR_OPER_VAL &&
               an_ins->operands[0].u.val < fn->values.len &&
               fn->values.data[an_ins->operands[0].u.val].def_block == body_bid &&
               fn->values.data[an_ins->operands[0].u.val].def_inst != PIR_INVALID_ID) {
        /* 1. Integer min/max reduction:
         *  - select(cmp_{lt,le,gt,ge}_{s,u}(A, B), T, F) on acc_ty
         *  - select.i16(cmp.i32(ext(A), ext(B)), A, B) from if-converted promoted compare */
        PirInstId cid = fn->values.data[an_ins->operands[0].u.val].def_inst;
        const PirInst *cins = &fn->insts.data[cid];
        if (!acc_is_float && cins->operand_count == 2u) {
            bool is_s = (cins->op == PIR_OP_CMP_LT_S || cins->op == PIR_OP_CMP_LE_S ||
                         cins->op == PIR_OP_CMP_GT_S || cins->op == PIR_OP_CMP_GE_S);
            bool is_u = (cins->op == PIR_OP_CMP_LT_U || cins->op == PIR_OP_CMP_LE_U ||
                         cins->op == PIR_OP_CMP_GT_U || cins->op == PIR_OP_CMP_GE_U);
            if (is_s || is_u) {
                bool is_gt = (cins->op == PIR_OP_CMP_GT_S || cins->op == PIR_OP_CMP_GE_S ||
                              cins->op == PIR_OP_CMP_GT_U || cins->op == PIR_OP_CMP_GE_U);
                PirOperand oa = cins->operands[0], ob = cins->operands[1];
                PirOperand ot = an_ins->operands[1], of_op = an_ins->operands[2];
                if (pir_type_eq(cins->ty, acc_ty)) {
                    bool sel_a_on_true = false;
                    bool dir_ok = false;
                    if (pir_operand_eq_exact(ot, oa) && pir_operand_eq_exact(of_op, ob)) {
                        sel_a_on_true = true; dir_ok = true;
                    } else if (pir_operand_eq_exact(ot, ob) && pir_operand_eq_exact(of_op, oa)) {
                        sel_a_on_true = false; dir_ok = true;
                    }
                    if (dir_ok) {
                        if (oa.kind == PIR_OPER_VAL && oa.u.val == acc) {
                            ra->rhs = ob;
                            bool want_max = (is_gt == sel_a_on_true);
                            ra->kind       = is_s ? (want_max ? RED_KIND_SMAX : RED_KIND_SMIN)
                                                  : (want_max ? RED_KIND_UMAX : RED_KIND_UMIN);
                            ra->red_cmp_id = cid;
                            return true;
                        }
                        if (ob.kind == PIR_OPER_VAL && ob.u.val == acc) {
                            ra->rhs = oa;
                            bool want_max = (is_gt == sel_a_on_true);
                            ra->kind       = is_s ? (want_max ? RED_KIND_SMAX : RED_KIND_SMIN)
                                                  : (want_max ? RED_KIND_UMAX : RED_KIND_UMIN);
                            ra->red_cmp_id = cid;
                            return true;
                        }
                    }
                } else if ((acc_bytes == 1u || acc_bytes == 2u) &&
                           pir_type_is_int(cins->ty) &&
                           pir_scalar_int_bits(cins->ty) > acc_bytes * 8u) {
                    PirOpcode ea_op = PIR_OP_UNREACHABLE, eb_op = PIR_OP_UNREACHABLE;
                    PirInstId ea_id = PIR_INVALID_ID, eb_id = PIR_INVALID_ID;
                    PirOperand na, nb;
                    if (lv_match_ext_narrow(fn, body_bid, oa, acc_ty, cins->ty, &ea_op, &ea_id, &na) &&
                        lv_match_ext_narrow(fn, body_bid, ob, acc_ty, cins->ty, &eb_op, &eb_id, &nb) &&
                        ea_op == eb_op &&
                        ((ea_op == PIR_OP_SEXT && is_s) || ea_op == PIR_OP_ZEXT)) {
                        bool res_signed = (ea_op == PIR_OP_SEXT && is_s);
                        bool sel_a_on_true = false;
                        bool dir_ok = false;
                        if (pir_operand_eq_exact(ot, na) && pir_operand_eq_exact(of_op, nb)) {
                            sel_a_on_true = true; dir_ok = true;
                        } else if (pir_operand_eq_exact(ot, nb) && pir_operand_eq_exact(of_op, na)) {
                            sel_a_on_true = false; dir_ok = true;
                        }
                        if (dir_ok) {
                            if (na.kind == PIR_OPER_VAL && na.u.val == acc) {
                                ra->acc_ext_id = ea_id;
                                ra->rhs_ext_id = eb_id;
                                ra->rhs        = nb;
                                bool want_max  = (is_gt == sel_a_on_true);
                                ra->kind       = res_signed ? (want_max ? RED_KIND_SMAX : RED_KIND_SMIN)
                                                            : (want_max ? RED_KIND_UMAX : RED_KIND_UMIN);
                                ra->red_cmp_id = cid;
                                return true;
                            }
                            if (nb.kind == PIR_OPER_VAL && nb.u.val == acc) {
                                ra->acc_ext_id = eb_id;
                                ra->rhs_ext_id = ea_id;
                                ra->rhs        = na;
                                bool want_max  = (is_gt == sel_a_on_true);
                                ra->kind       = res_signed ? (want_max ? RED_KIND_SMAX : RED_KIND_SMIN)
                                                            : (want_max ? RED_KIND_UMAX : RED_KIND_UMIN);
                                ra->red_cmp_id = cid;
                                return true;
                            }
                        }
                    }
                }
            }
        }
        /* 2. Conditional associative reduction:
         *    `acc_next = select(cond, op(acc, delta), acc)` or `select(cond, acc, op(acc, delta))`
         *    (e.g. `if (x[i] < thresh) count++;` or `if (cond) sum += val;`). */
        bool t_is_acc = (an_ins->operands[1].kind == PIR_OPER_VAL && an_ins->operands[1].u.val == acc);
        bool f_is_acc = (an_ins->operands[2].kind == PIR_OPER_VAL && an_ins->operands[2].u.val == acc);
        if (t_is_acc == f_is_acc) return false;
        PirOperand upd_op = t_is_acc ? an_ins->operands[2] : an_ins->operands[1];
        if (upd_op.kind != PIR_OPER_VAL || upd_op.u.val >= fn->values.len ||
            fn->values.data[upd_op.u.val].def_block != body_bid ||
            fn->values.data[upd_op.u.val].def_inst == PIR_INVALID_ID) {
            return false;
        }
        PirInstId inner_id = fn->values.data[upd_op.u.val].def_inst;
        const PirInst *inner = &fn->insts.data[inner_id];
        if (inner->operand_count != 2u || !pir_type_eq(inner->ty, acc_ty) ||
            (inner->flags & trap_mask) != 0u) {
            return false;
        }
        PirOperand delta_op;
        memset(&delta_op, 0, sizeof(delta_op));
        if (red_is_assoc_op(inner->op, inner->flags, acc_is_float)) {
            if (inner->operands[0].kind == PIR_OPER_VAL && inner->operands[0].u.val == acc) {
                delta_op = inner->operands[1];
            } else if (inner->operands[1].kind == PIR_OPER_VAL && inner->operands[1].u.val == acc) {
                delta_op = inner->operands[0];
            } else {
                return false;
            }
            ra->red_op      = inner->op;
            ra->cond_is_sub = false;
            orig_red_flags  = inner->flags;
        } else if (!acc_is_float && inner->op == PIR_OP_SUB &&
                   inner->operands[0].kind == PIR_OPER_VAL && inner->operands[0].u.val == acc) {
            delta_op        = inner->operands[1];
            ra->red_op      = PIR_OP_ADD;
            ra->cond_is_sub = true;
            orig_red_flags  = PIR_FLAG_NONE;
        } else {
            return false;
        }
        if (delta_op.kind == PIR_OPER_VAL && delta_op.u.val == acc) return false;
        ra->is_cond_red   = true;
        ra->cond_invert   = t_is_acc;
        ra->cond_op       = an_ins->operands[0];
        ra->rhs           = delta_op;
        ra->cond_inner_id = inner_id;
    } else {
        return false;
    }

    /* Reassociated integer ADD must wrap (never [unsafe_s]/[unsafe_u]); bitwise ops forbid [wrap].
     * Preserve [contract] alongside [fast] on FP reductions so vector FMA contraction fires. */
    ra->red_flags = (ra->red_op == PIR_OP_ADD)  ? PIR_FLAG_NONE
                  : (ra->red_op == PIR_OP_FADD) ? (orig_red_flags & (PIR_FLAG_FAST | PIR_FLAG_CONTRACT))
                  : PIR_FLAG_NONE;
    return true;
}

static bool try_vectorize_loop(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                               const PirCfg *cfg, const PirLoop *loop) {
    LvCountedLoop cl;
    if (!lv_match_counted_loop(fn, cfg, loop, true, true, 1u, 1u + LV_MAX_PTR_IVS + LV_MAX_RED_ACCS, 2u, 3u, 3u, UINT32_MAX, &cl)) {
        return false;
    }
    bool is_rotated_1blk   = cl.is_rotated_1blk;
    PirBlockId hdr_bid     = cl.hdr_bid;
    PirBlockId body_bid    = cl.body_bid;
    PirBlockId exit_bid    = cl.exit_bid;
    PirInstId  ep_term_id  = cl.ep_term_id;
    uint32_t   ep_tidx     = cl.ep_tidx;
    uint32_t   hdr_nparams = cl.hdr_nparams;
    uint32_t   hcmp_idx    = cl.hcmp_idx;
    const PirBlock *hdr    = &fn->blocks.data[hdr_bid];
    const PirBlock *body   = &fn->blocks.data[body_bid];
    const PirInst  *ep_term = cl.ep_term;
    const PirInst  *hcmp    = cl.hcmp;
    const PirInst  *hbr     = cl.hbr;
    bool is_signed         = cl.is_signed;
    bool is_inclusive      = cl.is_inclusive;
    LvCmpKind cmp_kind     = cl.cmp_kind;
    PirValueId cmp_lhs     = cl.cmp_lhs;

    PirOperand limit_op = cl.cmp_rhs;
    if (!operand_outside_loop(fn, loop, limit_op)) return false;

    uint32_t back_side = is_rotated_1blk ? ((hbr->targets[0].target == hdr_bid) ? 0u : 1u) : 0u;
    uint32_t exit_side = is_rotated_1blk ? (1u - back_side)
                                         : ((hbr->targets[0].target == exit_bid) ? 0u : 1u);
    const PirBranchTarget *back_bt = is_rotated_1blk
                                   ? &hbr->targets[back_side]
                                   : &cl.bterm->targets[0];
    if (back_bt->arg_count != hdr_nparams) return false;

    /* Identify the counted counter IV (iv_idx). */
    uint32_t iv_idx = UINT32_MAX;
    if (is_rotated_1blk) {
        for (uint32_t k = 0u; k < hdr_nparams; ++k) {
            if (back_bt->args[k].kind == PIR_OPER_VAL && back_bt->args[k].u.val == cmp_lhs) {
                PirType t = fn->values.data[hdr->params.data[k]].type;
                if (t.kind == PIR_TYPE_SCALAR &&
                    (t.u.scalar == PIR_SCALAR_I64 || t.u.scalar == PIR_SCALAR_I32)) {
                    iv_idx = k;
                    break;
                }
            }
        }
    } else {
        for (uint32_t k = 0u; k < hdr_nparams; ++k) {
            if (hdr->params.data[k] == cmp_lhs) {
                PirType t = fn->values.data[hdr->params.data[k]].type;
                if (t.kind == PIR_TYPE_SCALAR &&
                    (t.u.scalar == PIR_SCALAR_I64 || t.u.scalar == PIR_SCALAR_I32)) {
                    iv_idx = k;
                    break;
                }
            }
        }
    }
    if (iv_idx == UINT32_MAX) return false;
    PirValueId iv = hdr->params.data[iv_idx];
    PirType iv_ty = fn->values.data[iv].type;
    PirOperand iv_init = ep_term->targets[ep_tidx].args[iv_idx];
    if (back_bt->args[iv_idx].kind != PIR_OPER_VAL) return false;
    PirValueId iv_next = back_bt->args[iv_idx].u.val;

    /* Validate IV step: ascending (+1 / +2) or countdown (-1).
     * For 2-block `while (n--)`, allow `iv_next = sub/add iv, 1/-1` in hdr_bid when hdr_real == 3. */
    if (iv_next >= fn->values.len || fn->values.data[iv_next].def_inst == PIR_INVALID_ID) {
        return false;
    }
    PirBlockId iv_step_blk = fn->values.data[iv_next].def_block;
    PirInstId  iv_step_id  = fn->values.data[iv_next].def_inst;
    if (is_rotated_1blk) {
        if (iv_step_blk != body_bid) return false;
    } else if (cl.hdr_real == 2u) {
        if (iv_step_blk != body_bid) return false;
    } else { /* cl.hdr_real == 3u */
        if (iv_step_blk != hdr_bid) return false;
        for (uint32_t j = 0u; j < hcmp_idx; ++j) {
            PirInstId hid = hdr->insts.data[j];
            if (pir_inst_is_dbg(&fn->insts.data[hid])) continue;
            if (hid != iv_step_id) return false;
        }
    }

    const PirInst *step_ins = &fn->insts.data[iv_step_id];
    if ((step_ins->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        step_ins->operand_count != 2u) {
        return false;
    }

    bool is_countdown = false;
    uint32_t iv_step = 1u;
    {
        uint64_t step_c = 0u;
        bool is_asc_step = (step_ins->op == PIR_OP_ADD) &&
            ((step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
              op_is_imm_u64(step_ins->operands[1], &step_c) &&
              (step_c == 1u || (hdr_nparams == 1u && step_c == 2u))) ||
             (step_ins->operands[1].kind == PIR_OPER_VAL && step_ins->operands[1].u.val == iv &&
              op_is_imm_u64(step_ins->operands[0], &step_c) &&
              (step_c == 1u || (hdr_nparams == 1u && step_c == 2u))));
        bool is_dec_step =
            (step_ins->op == PIR_OP_SUB &&
             step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
             op_is_imm_u64(step_ins->operands[1], &step_c) && step_c == 1u) ||
            (step_ins->op == PIR_OP_ADD &&
             ((step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
               lv_is_step_minus1(fn, iv_ty, step_ins->operands[1])) ||
              (step_ins->operands[1].kind == PIR_OPER_VAL && step_ins->operands[1].u.val == iv &&
               lv_is_step_minus1(fn, iv_ty, step_ins->operands[0]))));

        if (cmp_kind == LV_CMP_ASC_LT || cmp_kind == LV_CMP_ASC_LE) {
            if (!is_asc_step || iv_step_blk != body_bid) return false;
            iv_step = (uint32_t)step_c;
        } else if (cmp_kind == LV_CMP_DEC_GT || cmp_kind == LV_CMP_DEC_GE) {
            if (!is_dec_step) return false;
            int64_t lim_c = 0;
            if (!op_is_imm_i64(fn, limit_op, &lim_c)) return false;
            if (cmp_kind == LV_CMP_DEC_GT && lim_c != 0) return false;
            if (cmp_kind == LV_CMP_DEC_GE && lim_c != 1) return false;
            is_countdown = true;
            is_inclusive = false;
            iv_step      = 1u;
        } else { /* LV_CMP_NE */
            int64_t lim_c = 0;
            if (is_dec_step && op_is_imm_i64(fn, limit_op, &lim_c) && lim_c == 0) {
                is_countdown = true;
                is_signed    = false;
                is_inclusive = false;
                iv_step      = 1u;
            } else if (is_asc_step && step_c == 1u && iv_step_blk == body_bid) {
                is_countdown = false;
                is_signed    = false;
                is_inclusive = false;
                iv_step      = 1u;
            } else {
                return false;
            }
        }
    }

    /* Classify remaining header params: either a single lockstep integer secondary IV
     * or 1..LV_MAX_PTR_IVS affine pointer-stepping IVs (`p_next = ptr_add p, +/-eb`). */
    bool       has_sec_iv  = false;
    uint32_t   sec_idx     = UINT32_MAX;
    PirValueId sec_iv      = PIR_INVALID_ID;
    PirType    sec_ty      = pir_type_scalar(PIR_SCALAR_VOID);
    PirOperand sec_init;
    memset(&sec_init, 0, sizeof(sec_init));
    PirInstId  sec_step_id = PIR_INVALID_ID;

    LvPtrIv  ptr_ivs[LV_MAX_PTR_IVS];
    uint32_t n_ptr_ivs = 0u;
    memset(ptr_ivs, 0, sizeof(ptr_ivs));

    LvRedAcc accs[LV_MAX_RED_ACCS];
    uint32_t n_accs = 0u;
    memset(accs, 0, sizeof(accs));

    for (uint32_t k = 0u; k < hdr_nparams; ++k) {
        if (k == iv_idx) continue;
        PirValueId pv = hdr->params.data[k];
        PirType    pt = fn->values.data[pv].type;
        PirOperand pi_init = ep_term->targets[ep_tidx].args[k];
        if (!operand_outside_loop(fn, loop, pi_init)) return false;
        if (back_bt->args[k].kind != PIR_OPER_VAL) return false;
        PirValueId pn = back_bt->args[k].u.val;
        if (pn >= fn->values.len || fn->values.data[pn].def_block != body_bid ||
            fn->values.data[pn].def_inst == PIR_INVALID_ID) return false;
        PirInstId psid = fn->values.data[pn].def_inst;
        const PirInst *ps = &fn->insts.data[psid];

        if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_PTR) {
            if (has_sec_iv || iv_step != 1u || n_ptr_ivs >= LV_MAX_PTR_IVS) return false;
            if (ps->op != PIR_OP_PTR_ADD || ps->operand_count != 2u ||
                (ps->ty.kind == PIR_TYPE_SCALAR && ps->ty.u.scalar == PIR_SCALAR_I32)) {
                return false;
            }
            int64_t sb = 0;
            if (ps->operands[0].kind != PIR_OPER_VAL || ps->operands[0].u.val != pv ||
                !op_is_imm_i64(fn, ps->operands[1], &sb)) {
                return false;
            }
            int64_t asb = sb < 0 ? -sb : sb;
            if (asb != 1 && asb != 2 && asb != 4 && asb != 8 && asb != 16 &&
                !(sb > 0 && sb <= 65536)) {
                return false;
            }
            ptr_ivs[n_ptr_ivs].param_idx  = k;
            ptr_ivs[n_ptr_ivs].ptr_val    = pv;
            ptr_ivs[n_ptr_ivs].next_val   = pn;
            ptr_ivs[n_ptr_ivs].step_id    = psid;
            ptr_ivs[n_ptr_ivs].ptr_ty     = pt;
            ptr_ivs[n_ptr_ivs].init_op    = pi_init;
            ptr_ivs[n_ptr_ivs].step_bytes = sb;
            ptr_ivs[n_ptr_ivs].vptr_cur   = PIR_INVALID_ID;
            ptr_ivs[n_ptr_ivs].vptr_next  = PIR_INVALID_ID;
            n_ptr_ivs++;
        } else if (!is_rotated_1blk && !is_countdown && hdr_nparams == 2u &&
                   n_ptr_ivs == 0u && n_accs == 0u && !has_sec_iv && iv_step == 1u &&
                   pt.kind == PIR_TYPE_SCALAR &&
                   (pt.u.scalar == PIR_SCALAR_I32 || pt.u.scalar == PIR_SCALAR_I64) &&
                   ps->op == PIR_OP_ADD &&
                   (ps->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                   ((ps->operands[0].kind == PIR_OPER_VAL && ps->operands[0].u.val == pv &&
                     ps->operands[1].kind == PIR_OPER_IMM_INT && !ps->operands[1].u.imm_int.is_negative &&
                     ps->operands[1].u.imm_int.lo == 1u) ||
                    (ps->operands[1].kind == PIR_OPER_VAL && ps->operands[1].u.val == pv &&
                     ps->operands[0].kind == PIR_OPER_IMM_INT && !ps->operands[0].u.imm_int.is_negative &&
                     ps->operands[0].u.imm_int.lo == 1u))) {
            int64_t iv0_c = 0;
            if (!op_is_imm_i64(fn, iv_init, &iv0_c) || iv0_c != 0) return false;
            if (lv_hdr_has_external_uses(fn, hdr_bid, body_bid, PIR_INVALID_ID)) return false;
            has_sec_iv  = true;
            sec_idx     = k;
            sec_iv      = pv;
            sec_ty      = pt;
            sec_init    = pi_init;
            sec_step_id = psid;
        } else if (!is_countdown && !has_sec_iv && iv_step == 1u && n_accs < LV_MAX_RED_ACCS) {
            uint32_t ab = 0u, avf = 0u;
            if (!is_vectorizable_elem_type(target, pt, &ab, &avf)) return false;
            (void)avf;
            LvRedAcc *ra  = &accs[n_accs];
            ra->param_idx = k;
            ra->acc_param = pv;
            ra->acc_next  = pn;
            ra->acc_ty    = pt;
            ra->acc_bytes = ab;
            ra->is_float  = pir_type_is_float(pt);
            ra->acc_init  = pi_init;
            if (!lv_match_single_red_acc(fn, target, body_bid, ra)) return false;
            n_accs++;
        } else {
            return false;
        }
    }
    if (is_countdown && n_ptr_ivs == 0u) return false;

    const PirValueId addr_iv     = has_sec_iv ? sec_iv : iv;
    const bool       addr_signed = has_sec_iv ? true : is_signed;

    /* Analyze all body instructions (excluding terminator, and latch cmp for rotated 1-block). */
    uint32_t nb = is_rotated_1blk ? hcmp_idx : (body->insts.len - 1u);
    uint32_t real_nb = 0u;
    for (uint32_t j = 0u; j < nb; ++j) {
        if (!pir_inst_is_dbg(&fn->insts.data[body->insts.data[j]])) real_nb++;
    }
    if (real_nb == 0u || real_nb > 768u) return false;

    uint32_t max_elem_bytes = 0u, min_elem_bytes = UINT32_MAX, vf = 0u, loop_stride = 0u;
    uint32_t store_cnt = 0u, load_cnt = 0u;
    MemAccessDesc *store_descs = (MemAccessDesc *)calloc(nb, sizeof(MemAccessDesc));
    MemAccessDesc *load_descs  = (MemAccessDesc *)calloc(nb, sizeof(MemAccessDesc));
    uint32_t      *store_bidx  = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t      *load_bidx   = (uint32_t *)calloc(nb, sizeof(uint32_t));
    bool    has_narrow_delta   = false;
    bool    has_narrow_stride2 = false;
    int64_t min_narrow_delta   = 0;
    int64_t max_narrow_delta   = 0;
    bool    has_zext_signed    = false;
    int64_t min_zext_delta     = INT64_MAX;
    typedef struct {
        PirOperand row_off;
        bool       row_neg;
        bool       is_rev;
        uint32_t   scale;
        int64_t    min_d;
        int64_t    max_d;
    } NarrowRowGuard;
    NarrowRowGuard narrow_rows[24];
    uint32_t       narrow_row_cnt = 0u;

    BodyInstInfo *binfo   = (BodyInstInfo *)calloc(nb, sizeof(BodyInstInfo));
    bool *in_body_val     = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    bool *is_addr_inst    = (bool *)calloc(fn->insts.len + 1u, sizeof(bool));
    bool *is_red_inst     = (bool *)calloc(fn->insts.len + 1u, sizeof(bool));
    bool *is_vec_val      = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    bool *is_inv_val      = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    bool *is_mask_val     = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    uint8_t *mask_eb_val  = (uint8_t *)calloc(fn->values.len + 1u, sizeof(uint8_t));
    PirOperand inv_load_ptrs[32];
    uint32_t   inv_load_sizes[32];
    uint8_t    inv_load_tbaa[32];
    bool       inv_load_in_body[32];
    uint32_t   inv_load_cnt = 0u;
    typedef struct {
        MemAccessDesc store_desc;
        PirOperand    inv_ptr;
        uint32_t      inv_bytes;
    } InvMayPair;
    InvMayPair inv_may_pairs[32];
    uint32_t   inv_may_cnt = 0u;
    if (!store_descs || !load_descs || !store_bidx || !load_bidx ||
        !binfo || !in_body_val || !is_addr_inst || !is_red_inst || !is_vec_val ||
        !is_inv_val || !is_mask_val || !mask_eb_val) abort();

    if (sec_step_id != PIR_INVALID_ID) is_addr_inst[sec_step_id] = true;
    for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
        is_addr_inst[ptr_ivs[pi].step_id] = true;
    }
    for (uint32_t a = 0u; a < n_accs; ++a) {
        if (accs[a].red_inst_id   != PIR_INVALID_ID) is_red_inst[accs[a].red_inst_id]   = true;
        if (accs[a].red_cmp_id    != PIR_INVALID_ID) is_red_inst[accs[a].red_cmp_id]    = true;
        if (accs[a].cond_inner_id != PIR_INVALID_ID) is_red_inst[accs[a].cond_inner_id] = true;
        if (accs[a].acc_ext_id    != PIR_INVALID_ID) is_red_inst[accs[a].acc_ext_id]    = true;
        if (accs[a].red_trunc_id  != PIR_INVALID_ID) is_red_inst[accs[a].red_trunc_id]  = true;
        if (accs[a].rhs_ext_id    != PIR_INVALID_ID) {
            /* Only treat rhs_ext_id as private reduction instruction if unused outside reduction. */
            PirValueId rev = fn->insts.data[accs[a].rhs_ext_id].results[0];
            bool used_outside = false;
            for (uint32_t j = 0u; j < nb && !used_outside; ++j) {
                PirInstId iid = body->insts.data[j];
                if (is_red_inst[iid]) continue;
                const PirInst *ins = &fn->insts.data[iid];
                if (pir_inst_is_dbg(ins)) continue;
                for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val == rev) {
                        used_outside = true; break;
                    }
                }
            }
            if (!used_outside) is_red_inst[accs[a].rhs_ext_id] = true;
        }
    }

    bool legal = true;
    bool has_fdiv = false;
    bool has_i8_vec = false;
    bool has_i16_vec = false;
    bool has_iv_mem_access = false;
    bool any_fwd = false;
    bool any_rev = false;
    bool has_s2_single_load = false;
    uint32_t strided_load_cnt = 0u;
    uint32_t unit_mem_cnt     = 0u;

    /* Pass 1: Identify loads/stores, per-access element sizes, and stride-1/2 address chains. */
    for (uint32_t j = 0u; j < nb; ++j) {
        PirInstId iid = body->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins)) continue;
        if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < fn->values.len) {
            if (iid != iv_step_id && iid != sec_step_id) in_body_val[ins->results[0]] = true;
        }
        if (ins->results[1] != PIR_INVALID_ID) { legal = false; break; }

        if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) {
            if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) { legal = false; break; }
            uint32_t eb = 0u, lvf = 0u;
            if (!is_vectorizable_elem_type(target, ins->ty, &eb, &lvf)) { legal = false; break; }
            (void)lvf;
            PirOperand pop = (ins->op == PIR_OP_LOAD) ? ins->operands[0] : ins->operands[1];
            PirOperand base, row_off, row_off2;
            memset(&row_off2, 0, sizeof(row_off2));
            bool has_row_off = false, row_neg = false;
            bool has_row_off2 = false, row_neg2 = false;
            uint8_t row_shift = 0u;
            uint32_t elem_stride = 1u, narrow_scale = 1u;
            bool is_rev = false;
            int64_t delta = 0, narrow_delta = 0, var_delta = 0;
            bool narrow_shift = false, zext_signed = false;
            PirInstId pa_id, pa2_id, pa3_id, pa4_id, off1, off2, off3, off4, off5, off6, off7;
            if (ins->op == PIR_OP_LOAD && operand_outside_loop(fn, loop, pop) &&
                !pir_op_is_tls_sym(mod, &pop)) {
                /* Loop-invariant load: hoist into guarded vpre_bid if disjoint from all loop stores. */
                if (inv_load_cnt >= 32u) { legal = false; break; }
                inv_load_ptrs[inv_load_cnt]    = pop;
                inv_load_sizes[inv_load_cnt]   = eb;
                inv_load_tbaa[inv_load_cnt]    = ins->tbaa;
                inv_load_in_body[inv_load_cnt] = false;
                inv_load_cnt++;
                binfo[j].is_inv_hoist = true;
                continue;
            }
            if (ins->op == PIR_OP_LOAD) {
                PirInstId ip_iids[4];
                uint32_t  nip_iids = 0u;
                if (lv_match_inv_in_body_ptr(mod, fn, loop, body_bid, pop, ip_iids, &nip_iids, 0u)) {
                    if (inv_load_cnt >= 32u) { legal = false; break; }
                    for (uint32_t pi = 0u; pi < nip_iids; ++pi) {
                        for (uint32_t pj = 0u; pj < j; ++pj) {
                            if (body->insts.data[pj] == ip_iids[pi]) {
                                binfo[pj].is_inv_hoist = true;
                                break;
                            }
                        }
                    }
                    inv_load_ptrs[inv_load_cnt]    = pop;
                    inv_load_sizes[inv_load_cnt]   = eb;
                    inv_load_tbaa[inv_load_cnt]    = ins->tbaa;
                    inv_load_in_body[inv_load_cnt] = true;
                    inv_load_cnt++;
                    binfo[j].is_inv_hoist = true;
                    continue;
                }
            }
            if (eb > max_elem_bytes) max_elem_bytes = eb;
            if (eb < min_elem_bytes) min_elem_bytes = eb;
            if (eb == 1u) has_i8_vec  = true;
            if (eb == 2u) has_i16_vec = true;

            /* First try pointer-stepping IV access (`*p++`, `*++p`, `*--p`, `*p--`, `p[C]`, `p += 2`, `p -= 2`). */
            if (n_ptr_ivs > 0u) {
                uint32_t matched_pi = 0u, ptr_stride = 1u;
                int64_t  ptr_delta  = 0;
                PirOperand ptr_row;
                bool ptr_has_row = false;
                PirInstId off_pa = PIR_INVALID_ID;
                if (lv_match_ptr_iv_access(fn, loop, body_bid, ptr_ivs, n_ptr_ivs, eb, pop,
                                           &matched_pi, &ptr_stride, &ptr_delta,
                                           &ptr_row, &ptr_has_row, &off_pa)) {
                    bool ptr_rev = (ptr_ivs[matched_pi].step_bytes < 0);
                    if (ptr_rev) any_rev = true;
                    else         any_fwd = true;
                    if (loop_stride == 0u) loop_stride = ptr_stride;
                    else if (loop_stride != ptr_stride) { legal = false; break; }
                    if (off_pa != PIR_INVALID_ID) is_addr_inst[off_pa] = true;
                    unit_mem_cnt++;
                    binfo[j].is_vec_op        = true;
                    binfo[j].mem_base         = ptr_ivs[matched_pi].init_op;
                    binfo[j].mem_row_off      = ptr_row;
                    binfo[j].has_row_off      = ptr_has_row;
                    binfo[j].row_is_bytes     = ptr_has_row;
                    binfo[j].mem_elem_bytes   = eb;
                    binfo[j].mem_delta        = ptr_delta;
                    binfo[j].is_rev           = ptr_rev;
                    binfo[j].mem_ptr_iv_plus1 = (uint8_t)(matched_pi + 1u);
                    if (ins->op == PIR_OP_STORE) {
                        store_descs[store_cnt].base         = ptr_ivs[matched_pi].init_op;
                        store_descs[store_cnt].row_off      = ptr_row;
                        store_descs[store_cnt].has_row_off  = ptr_has_row;
                        store_descs[store_cnt].row_is_bytes = ptr_has_row;
                        store_descs[store_cnt].elem_bytes   = eb;
                        store_descs[store_cnt].delta        = ptr_delta;
                        store_descs[store_cnt].is_rev       = ptr_rev;
                        store_descs[store_cnt].ptr_iv_plus1 = (uint8_t)(matched_pi + 1u);
                        store_descs[store_cnt].tbaa         = ins->tbaa;
                        store_bidx[store_cnt]               = j;
                        store_cnt++;
                    } else {
                        load_descs[load_cnt].base         = ptr_ivs[matched_pi].init_op;
                        load_descs[load_cnt].row_off      = ptr_row;
                        load_descs[load_cnt].has_row_off  = ptr_has_row;
                        load_descs[load_cnt].row_is_bytes = ptr_has_row;
                        load_descs[load_cnt].elem_bytes   = eb;
                        load_descs[load_cnt].delta        = ptr_delta;
                        load_descs[load_cnt].is_rev       = ptr_rev;
                        load_descs[load_cnt].ptr_iv_plus1 = (uint8_t)(matched_pi + 1u);
                        load_descs[load_cnt].tbaa         = ins->tbaa;
                        load_bidx[load_cnt]               = j;
                        load_cnt++;
                    }
                    continue;
                }
                int64_t ptr_bdelta = 0;
                if (ins->op == PIR_OP_LOAD && iv_step == 1u && !has_sec_iv &&
                    lv_match_ptr_iv_strided_load(fn, body_bid, ptr_ivs, n_ptr_ivs, eb, pop,
                                                 &matched_pi, &ptr_bdelta, &off_pa)) {
                    int64_t bstride = ptr_ivs[matched_pi].step_bytes;
                    any_fwd = true;
                    if (loop_stride == 0u) loop_stride = 1u;
                    else if (loop_stride != 1u) { legal = false; break; }
                    if (off_pa != PIR_INVALID_ID) is_addr_inst[off_pa] = true;
                    binfo[j].is_vec_op        = true;
                    binfo[j].mem_base         = ptr_ivs[matched_pi].init_op;
                    binfo[j].mem_elem_bytes   = eb;
                    binfo[j].mem_delta        = ptr_bdelta;
                    binfo[j].mem_byte_stride  = bstride;
                    binfo[j].mem_ptr_iv_plus1 = (uint8_t)(matched_pi + 1u);
                    load_descs[load_cnt].base         = ptr_ivs[matched_pi].init_op;
                    load_descs[load_cnt].elem_bytes   = eb;
                    load_descs[load_cnt].delta        = ptr_bdelta;
                    load_descs[load_cnt].byte_stride  = bstride;
                    load_descs[load_cnt].ptr_iv_plus1 = (uint8_t)(matched_pi + 1u);
                    load_descs[load_cnt].tbaa         = ins->tbaa;
                    load_bidx[load_cnt]               = j;
                    load_cnt++;
                    strided_load_cnt++;
                    continue;
                }
            }
            if (is_countdown) { legal = false; break; }
            has_iv_mem_access = true;

            bool allow_s2 = (iv_step == 1u) && (eb == 4u || eb == 8u) && (n_ptr_ivs == 0u);
            if (!match_unit_stride_ptr(mod, fn, loop, body_bid, addr_iv, addr_signed, eb,
                                       allow_s2, pop,
                                       &base, &row_off, &has_row_off, &row_neg,
                                       &row_off2, &has_row_off2, &row_neg2, &row_shift, &elem_stride,
                                       &is_rev, &delta, &narrow_delta, &var_delta,
                                       &narrow_shift, &narrow_scale, &zext_signed,
                                       &pa_id, &pa2_id, &pa3_id, &pa4_id,
                                       &off1, &off2, &off3, &off4, &off5, &off6, &off7)) {
                /* Fallback for constant non-unit stride loads (e.g. w_conv1[oc][k][ic], w_dw[c][k]). */
                int64_t bstride = 0, bdelta = 0;
                PirInstId saddrs[16];
                uint32_t nsaddrs = 0u;
                if (ins->op == PIR_OP_LOAD && iv_step == 1u && !has_sec_iv &&
                    match_strided_load_ptr(mod, fn, loop, body_bid, addr_iv, addr_signed, eb,
                                           pop, &base, &bstride, &bdelta, saddrs, &nsaddrs)) {
                    any_fwd = true;
                    if (loop_stride == 0u) loop_stride = 1u;
                    else if (loop_stride != 1u) { legal = false; break; }
                    for (uint32_t si = 0u; si < nsaddrs; ++si) is_addr_inst[saddrs[si]] = true;
                    binfo[j].is_vec_op       = true;
                    binfo[j].mem_base        = base;
                    binfo[j].mem_elem_bytes  = eb;
                    binfo[j].mem_delta       = bdelta; /* raw bytes when mem_byte_stride > 0 */
                    binfo[j].mem_byte_stride = bstride;
                    load_descs[load_cnt].base        = base;
                    load_descs[load_cnt].elem_bytes  = eb;
                    load_descs[load_cnt].delta       = bdelta;
                    load_descs[load_cnt].byte_stride = bstride;
                    load_descs[load_cnt].tbaa        = ins->tbaa;
                    load_bidx[load_cnt]              = j;
                    load_cnt++;
                    strided_load_cnt++;
                    continue;
                }
                legal = false; break;
            }
            if (is_rev) any_rev = true;
            else        any_fwd = true;
            unit_mem_cnt++;
            if (has_sec_iv && (is_rev || narrow_scale > 1u || (narrow_shift && has_row_off))) {
                legal = false; break;
            }
            uint32_t total_stride = iv_step * elem_stride;
            if (total_stride != 1u && total_stride != 2u) { legal = false; break; }
            if (total_stride == 2u && eb != 4u && eb != 8u) { legal = false; break; }
            if (loop_stride == 0u) loop_stride = total_stride;
            else if (loop_stride != total_stride) { legal = false; break; }
            if (zext_signed) {
                has_zext_signed = true;
                int64_t zd = narrow_shift ? narrow_delta : 0;
                if (zd < min_zext_delta) min_zext_delta = zd;
                if (narrow_shift && narrow_delta > 0) {
                    has_narrow_delta = true;
                    if (narrow_delta > max_narrow_delta) max_narrow_delta = narrow_delta;
                }
            }
            PirType rot = lv_op_type(fn, row_off);
            if (narrow_shift &&
                ((has_row_off && rot.kind == PIR_TYPE_SCALAR && rot.u.scalar == PIR_SCALAR_I32) ||
                 (!has_row_off && is_rev && is_signed && iv_ty.u.scalar == PIR_SCALAR_I32))) {
                PirOperand eff_ro = has_row_off ? row_off : pir_op_imm_i(0u, false, pir_type_scalar(PIR_SCALAR_I32));
                uint32_t ri = 0u;
                for (; ri < narrow_row_cnt; ++ri) {
                    if (narrow_rows[ri].row_neg == row_neg &&
                        narrow_rows[ri].is_rev == is_rev &&
                        narrow_rows[ri].scale == narrow_scale &&
                        ((!has_row_off && narrow_rows[ri].row_off.kind == PIR_OPER_IMM_INT) ||
                         (has_row_off && narrow_rows[ri].row_off.kind == PIR_OPER_VAL &&
                          op_same_base(narrow_rows[ri].row_off, eff_ro)))) break;
                }
                if (ri == narrow_row_cnt) {
                    if (narrow_row_cnt >= 24u) { legal = false; break; }
                    narrow_rows[ri].row_off = eff_ro;
                    narrow_rows[ri].row_neg = row_neg;
                    narrow_rows[ri].is_rev  = is_rev;
                    narrow_rows[ri].scale   = narrow_scale;
                    narrow_rows[ri].min_d   = is_rev ? -var_delta : var_delta;
                    narrow_rows[ri].max_d   = is_rev ? -var_delta : var_delta;
                    narrow_row_cnt++;
                }
                int64_t mid_d = is_rev ? -var_delta : var_delta;
                if (mid_d < narrow_rows[ri].min_d) narrow_rows[ri].min_d = mid_d;
                if (mid_d > narrow_rows[ri].max_d) narrow_rows[ri].max_d = mid_d;
                if (narrow_delta < narrow_rows[ri].min_d) narrow_rows[ri].min_d = narrow_delta;
                if (narrow_delta > narrow_rows[ri].max_d) narrow_rows[ri].max_d = narrow_delta;
                if (var_delta != 0 || narrow_scale > 1u) {
                    has_narrow_delta = true;
                    if (narrow_scale > 1u) has_narrow_stride2 = true;
                    if (var_delta < min_narrow_delta) min_narrow_delta = var_delta;
                    if (var_delta > max_narrow_delta) max_narrow_delta = var_delta;
                }
            } else if (narrow_shift && (narrow_delta != 0 || narrow_scale > 1u)) {
                has_narrow_delta = true;
                if (narrow_scale > 1u) has_narrow_stride2 = true;
                if (narrow_delta < min_narrow_delta) min_narrow_delta = narrow_delta;
                if (narrow_delta > max_narrow_delta) max_narrow_delta = narrow_delta;
            }
            is_addr_inst[pa_id] = true;
            if (pa2_id != PIR_INVALID_ID) is_addr_inst[pa2_id] = true;
            if (pa3_id != PIR_INVALID_ID) is_addr_inst[pa3_id] = true;
            if (pa4_id != PIR_INVALID_ID) is_addr_inst[pa4_id] = true;
            if (off1 != PIR_INVALID_ID) is_addr_inst[off1] = true;
            if (off2 != PIR_INVALID_ID) is_addr_inst[off2] = true;
            if (off3 != PIR_INVALID_ID) is_addr_inst[off3] = true;
            if (off4 != PIR_INVALID_ID) is_addr_inst[off4] = true;
            if (off5 != PIR_INVALID_ID) is_addr_inst[off5] = true;
            if (off6 != PIR_INVALID_ID) is_addr_inst[off6] = true;
            if (off7 != PIR_INVALID_ID) is_addr_inst[off7] = true;
            binfo[j].is_vec_op      = true;
            binfo[j].mem_base       = base;
            binfo[j].mem_row_off    = row_off;
            binfo[j].has_row_off    = has_row_off;
            binfo[j].row_neg        = row_neg;
            binfo[j].mem_row_off2   = row_off2;
            binfo[j].has_row_off2   = has_row_off2;
            binfo[j].row_neg2       = row_neg2;
            binfo[j].row_shift      = row_shift;
            binfo[j].mem_elem_bytes = eb;
            binfo[j].mem_delta      = delta;
            binfo[j].is_rev         = is_rev;
            if (ins->op == PIR_OP_STORE) {
                store_descs[store_cnt].base         = base;
                store_descs[store_cnt].row_off      = row_off;
                store_descs[store_cnt].has_row_off  = has_row_off;
                store_descs[store_cnt].row_neg      = row_neg;
                store_descs[store_cnt].row_off2     = row_off2;
                store_descs[store_cnt].has_row_off2 = has_row_off2;
                store_descs[store_cnt].row_neg2     = row_neg2;
                store_descs[store_cnt].row_shift    = row_shift;
                store_descs[store_cnt].elem_bytes   = eb;
                store_descs[store_cnt].delta        = delta;
                store_descs[store_cnt].is_rev       = is_rev;
                store_descs[store_cnt].tbaa         = ins->tbaa;
                store_bidx[store_cnt]               = j;
                store_cnt++;
            } else {
                load_descs[load_cnt].base         = base;
                load_descs[load_cnt].row_off      = row_off;
                load_descs[load_cnt].has_row_off  = has_row_off;
                load_descs[load_cnt].row_neg      = row_neg;
                load_descs[load_cnt].row_off2     = row_off2;
                load_descs[load_cnt].has_row_off2 = has_row_off2;
                load_descs[load_cnt].row_neg2     = row_neg2;
                load_descs[load_cnt].row_shift    = row_shift;
                load_descs[load_cnt].elem_bytes   = eb;
                load_descs[load_cnt].delta        = delta;
                load_descs[load_cnt].is_rev       = is_rev;
                load_descs[load_cnt].tbaa         = ins->tbaa;
                load_bidx[load_cnt]               = j;
                load_cnt++;
            }
        }
    }

    if (!legal || store_cnt == 0u || max_elem_bytes == 0u || loop_stride == 0u) goto cleanup;
    if (n_accs > 0u && loop_stride != 1u) goto cleanup;
    if (loop_stride == 2u && (has_i8_vec || strided_load_cnt > 0u)) goto cleanup;
    if (strided_load_cnt > 0u && !pir_target_has_hw_strided_vec_mem(target)) {
        /* Without native strided vector loads (RVV vlse), only vectorize strided-load loops
         * when unit-stride memory ops and arithmetic outweigh scalar gather cost. */
        if (unit_mem_cnt < 2u || strided_load_cnt > 4u || real_nb < 3u * strided_load_cnt) {
            goto cleanup;
        }
    }

    /* Detect stencil shifted adjacent loads (same base+row, distinct deltas) before pairing. */
    bool has_shifted_adj_loads = false;
    for (uint32_t li = 0u; li < load_cnt && !has_shifted_adj_loads; ++li) {
        for (uint32_t lj = li + 1u; lj < load_cnt; ++lj) {
            if (op_same_base(load_descs[li].base, load_descs[lj].base) &&
                mem_desc_same_row(&load_descs[li], &load_descs[lj]) &&
                load_descs[li].is_rev == load_descs[lj].is_rev &&
                load_descs[li].delta != load_descs[lj].delta) {
                has_shifted_adj_loads = true;
                break;
            }
        }
    }

    /* Pass 1.5 (stride-2): Pair every stride-2 store into adjacent (d0, d0+1) pairs on identical
     * (base, row_off, row_shift, is_rev, elem_bytes). Pair adjacent stride-2 loads when possible;
     * unpaired stride-2 loads become single-lane deinterleave loads (`is_s2_single`), which enforce
     * a +1 scalar tail guard so reading `2*vf` contiguous elements is always 100% in bounds. */
    uint32_t alias_store_cnt = store_cnt;
    uint32_t alias_load_cnt  = load_cnt;
    MemAccessDesc *alias_stores = store_descs;
    MemAccessDesc *alias_loads  = load_descs;
    if (loop_stride == 2u) {
        if ((store_cnt & 1u) != 0u) goto cleanup;
        /* Pair stores */
        uint32_t sp_cnt = 0u;
        for (uint32_t si = 0u; si < store_cnt && legal; ++si) {
            uint32_t bi = store_bidx[si];
            if (binfo[bi].has_pair) continue;
            uint32_t match_sj = UINT32_MAX;
            for (uint32_t sj = si + 1u; sj < store_cnt; ++sj) {
                if (op_same_base(store_descs[si].base, store_descs[sj].base) &&
                    mem_desc_same_row(&store_descs[si], &store_descs[sj]) &&
                    store_descs[si].is_rev == store_descs[sj].is_rev &&
                    store_descs[si].elem_bytes == store_descs[sj].elem_bytes) {
                    if (store_descs[si].delta == store_descs[sj].delta) { legal = false; break; }
                    if (store_descs[sj].delta == store_descs[si].delta + 1 ||
                        store_descs[si].delta == store_descs[sj].delta + 1) {
                        if (binfo[store_bidx[sj]].has_pair || match_sj != UINT32_MAX) {
                            legal = false; break;
                        }
                        match_sj = sj;
                    }
                }
            }
            if (!legal || match_sj == UINT32_MAX) { legal = false; break; }
            uint32_t bj = store_bidx[match_sj];
            bool i_is_lo = (store_descs[si].delta < store_descs[match_sj].delta);
            uint32_t j_lo = i_is_lo ? bi : bj;
            uint32_t j_hi = i_is_lo ? bj : bi;
            binfo[j_lo].has_pair   = true;
            binfo[j_lo].pair_is_hi = false;
            binfo[j_lo].pair_other = j_hi;
            binfo[j_hi].has_pair   = true;
            binfo[j_hi].pair_is_hi = true;
            binfo[j_hi].pair_other = j_lo;
            uint8_t merged_st_tbaa = (store_descs[si].tbaa == store_descs[match_sj].tbaa)
                                   ? store_descs[si].tbaa : (uint8_t)PIR_TBAA_ANY;
            store_descs[sp_cnt]       = i_is_lo ? store_descs[si] : store_descs[match_sj];
            store_descs[sp_cnt].tbaa  = merged_st_tbaa;
            store_bidx[sp_cnt]        = (j_lo < j_hi) ? j_lo : j_hi; /* min body idx of store pair */
            sp_cnt++;
        }
        /* Pair adjacent loads; promote unpaired stride-2 loads to guarded `is_s2_single`. */
        uint32_t lp_cnt = 0u;
        for (uint32_t li = 0u; li < load_cnt && legal; ++li) {
            uint32_t bi = load_bidx[li];
            if (binfo[bi].has_pair) continue;
            uint32_t match_lj = UINT32_MAX;
            bool ambig = false;
            for (uint32_t lj = li + 1u; lj < load_cnt; ++lj) {
                if (binfo[load_bidx[lj]].has_pair) continue;
                if (op_same_base(load_descs[li].base, load_descs[lj].base) &&
                    mem_desc_same_row(&load_descs[li], &load_descs[lj]) &&
                    load_descs[li].is_rev == load_descs[lj].is_rev &&
                    load_descs[li].elem_bytes == load_descs[lj].elem_bytes) {
                    if (load_descs[lj].delta == load_descs[li].delta + 1 ||
                        load_descs[li].delta == load_descs[lj].delta + 1) {
                        if (match_lj != UINT32_MAX) { ambig = true; break; }
                        match_lj = lj;
                    }
                }
            }
            if (!ambig && match_lj != UINT32_MAX) {
                uint32_t bj = load_bidx[match_lj];
                bool i_is_lo = (load_descs[li].delta < load_descs[match_lj].delta);
                uint32_t j_lo = i_is_lo ? bi : bj;
                uint32_t j_hi = i_is_lo ? bj : bi;
                binfo[j_lo].has_pair   = true;
                binfo[j_lo].pair_is_hi = false;
                binfo[j_lo].pair_other = j_hi;
                binfo[j_hi].has_pair   = true;
                binfo[j_hi].pair_is_hi = true;
                binfo[j_hi].pair_other = j_lo;
                uint8_t merged_ld_tbaa = (load_descs[li].tbaa == load_descs[match_lj].tbaa)
                                       ? load_descs[li].tbaa : (uint8_t)PIR_TBAA_ANY;
                load_descs[lp_cnt]     = i_is_lo ? load_descs[li] : load_descs[match_lj];
                load_descs[lp_cnt].tbaa = merged_ld_tbaa;
                load_bidx[lp_cnt]      = (j_lo > j_hi) ? j_lo : j_hi; /* max body idx of load pair */
                lp_cnt++;
            } else if (load_descs[li].elem_bytes >= 2u) {
                binfo[bi].is_s2_single          = true;
                load_descs[li].is_s2_single     = true;
                load_descs[lp_cnt]              = load_descs[li];
                load_bidx[lp_cnt]               = bi;
                lp_cnt++;
                has_s2_single_load = true;
            } else {
                legal = false; break;
            }
        }
        if (!legal) goto cleanup;
        /* Verify in-place RMW pairs load both lanes strictly before storing either lane. */
        for (uint32_t si = 0u; si < sp_cnt && legal; ++si) {
            for (uint32_t li = 0u; li < lp_cnt; ++li) {
                if (mem_desc_eq(&store_descs[si], &load_descs[li]) &&
                    load_bidx[li] >= store_bidx[si]) {
                    legal = false; break;
                }
            }
        }
        if (!legal) goto cleanup;
        alias_store_cnt = sp_cnt;
        alias_load_cnt  = lp_cnt;
    }

    /* Pass 2: Static alias safety check (disjoint bases, exact same-index RMW, or runtime overlap guard). */
    for (uint32_t k = 0u; k < inv_load_cnt && legal; ++k) {
        MemAccessDesc inv_d;
        memset(&inv_d, 0, sizeof(inv_d));
        inv_d.base       = inv_load_ptrs[k];
        inv_d.elem_bytes = inv_load_sizes[k];
        inv_d.tbaa       = inv_load_tbaa[k];
        for (uint32_t si = 0u; si < alias_store_cnt; ++si) {
            if (classify_loop_pair(mod, fn, &alias_stores[si], &inv_d,
                                   target->ptr_bytes) != LV_ALIAS_NONE) {
                /* In-body invariant pointers are not dominated by valias; require static disjointness. */
                if (inv_load_in_body[k]) {
                    legal = false;
                    break;
                }
                /* Reject guaranteed same-row self-overlap (e.g. path[i][k] vs path[i][0..N-1]
                 * in Floyd-Warshall): emitting a doomed valias guard wastes ~28 insns/row and
                 * blocks scalar partial unrolling of the inner loop. */
                if (!has_sec_iv && lv_inv_load_same_row_overlap(fn, &alias_stores[si], &inv_d, iv_init)) {
                    legal = false;
                    break;
                }
                PirType ta = base_ptr_type_of(mod, fn, alias_stores[si].base);
                PirType tb = base_ptr_type_of(mod, fn, inv_load_ptrs[k]);
                if (target->ptr_bytes != 8u || ta.addrspace != 0u || tb.addrspace != 0u) {
                    legal = false;
                    break;
                }
                bool dup = false;
                for (uint32_t im = 0u; im < inv_may_cnt; ++im) {
                    if (mem_desc_eq(&inv_may_pairs[im].store_desc, &alias_stores[si]) &&
                        op_same_base(inv_may_pairs[im].inv_ptr, inv_load_ptrs[k])) {
                        if (inv_load_sizes[k] > inv_may_pairs[im].inv_bytes) {
                            inv_may_pairs[im].inv_bytes = inv_load_sizes[k];
                        }
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    if (inv_may_cnt >= 32u) {
                        legal = false;
                        break;
                    }
                    inv_may_pairs[inv_may_cnt].store_desc = alias_stores[si];
                    inv_may_pairs[inv_may_cnt].inv_ptr    = inv_load_ptrs[k];
                    inv_may_pairs[inv_may_cnt].inv_bytes  = inv_load_sizes[k];
                    inv_may_cnt++;
                }
            }
        }
    }
    if (!legal) goto cleanup;

    MayAliasPair may_pairs[LV_MAX_MAY_PAIRS];
    uint32_t     may_pair_cnt = 0u;

    for (uint32_t si = 0u; si < alias_store_cnt && legal; ++si) {
        for (uint32_t sj = si + 1u; sj < alias_store_cnt; ++sj) {
            LoopVecAlias al = classify_loop_pair(mod, fn, &alias_stores[si], &alias_stores[sj],
                                                 target->ptr_bytes);
            if (al == LV_ALIAS_DIFF_OFF || (loop_stride == 2u && al == LV_ALIAS_EXACT_SAME) ||
                (al == LV_ALIAS_MAY && !lv_add_may_pair(mod, fn, target, may_pairs, &may_pair_cnt,
                                                        &alias_stores[si], &alias_stores[sj], false))) {
                legal = false; break;
            }
        }
        for (uint32_t li = 0u; li < alias_load_cnt && legal; ++li) {
            LoopVecAlias al = classify_loop_pair(mod, fn, &alias_stores[si], &alias_loads[li],
                                                 target->ptr_bytes);
            bool allow_eq = (alias_store_cnt == 1u) &&
                            (alias_stores[si].byte_stride == 0 && alias_loads[li].byte_stride == 0) &&
                            (alias_stores[si].is_rev == alias_loads[li].is_rev) &&
                            (alias_stores[si].elem_bytes == alias_loads[li].elem_bytes) &&
                            (loop_stride == 1u || (!alias_loads[li].is_s2_single && load_bidx[li] < store_bidx[si]));
            if (al == LV_ALIAS_DIFF_OFF ||
                (al == LV_ALIAS_MAY && !lv_add_may_pair(mod, fn, target, may_pairs, &may_pair_cnt,
                                                        &alias_stores[si], &alias_loads[li], allow_eq))) {
                legal = false; break;
            }
        }
    }
    if (!legal) goto cleanup;

    /* Pass 3: Verify every body instruction is either addr-calc, iv-step, red-acc, hoisted-inv, or vectorizable lane op. */
    for (uint32_t j = 0u; j < nb && legal; ++j) {
        PirInstId iid = body->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins)) continue;
        if (iid == iv_step_id || is_addr_inst[iid] || is_red_inst[iid]) continue;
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
        if (!is_vectorizable_lane_op(target, fn, ins)) {
            legal = false; break;
        }
        /* Boolean mask combinators: and/or/xor.i8 on compare masks (and xor.i8 mask, 1 for NOT).
         * Keep their vector lane width equal to the underlying compare mask width (not i8). */
        if (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I8 &&
            (ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) &&
            ins->operand_count == 2u) {
            PirOperand o0 = ins->operands[0], o1 = ins->operands[1];
            bool m0 = (o0.kind == PIR_OPER_VAL && o0.u.val < fn->values.len && is_mask_val[o0.u.val]);
            bool m1 = (o1.kind == PIR_OPER_VAL && o1.u.val < fn->values.len && is_mask_val[o1.u.val]);
            if (m0 && m1) {
                uint8_t eb0 = mask_eb_val[o0.u.val];
                uint8_t eb1 = mask_eb_val[o1.u.val];
                binfo[j].is_vec_op = true;
                is_mask_val[ins->results[0]] = true;
                mask_eb_val[ins->results[0]] = (eb0 >= eb1) ? eb0 : eb1;
                continue;
            }
            if (ins->op == PIR_OP_XOR && (m0 || m1)) {
                PirOperand imm_op = m0 ? o1 : o0;
                uint64_t ic = 0u;
                if (pir_op_const_int(fn, imm_op, &ic) && (ic & 0xFFu) == 1u) {
                    binfo[j].is_vec_op = true;
                    is_mask_val[ins->results[0]] = true;
                    mask_eb_val[ins->results[0]] = m0 ? mask_eb_val[o0.u.val] : mask_eb_val[o1.u.val];
                    continue;
                }
            }
        }
        if (ins->op == PIR_OP_FDIV) has_fdiv = true;
        uint32_t op_eb = pir_scalar_bits(ins->ty.u.scalar, 8u) / 8u;
        if (op_eb > max_elem_bytes) max_elem_bytes = op_eb;
        if (op_eb < min_elem_bytes) min_elem_bytes = op_eb;
        if (op_eb == 1u) has_i8_vec  = true;
        if (op_eb == 2u) has_i16_vec = true;
        if (lv_is_vec_cast_op(ins->op) && ins->operand_count == 1u) {
            PirType st = lv_op_type(fn, ins->operands[0]);
            uint32_t seb = pir_scalar_bits(st.u.scalar, 8u) / 8u;
            if (seb > max_elem_bytes) max_elem_bytes = seb;
            if (seb < min_elem_bytes) min_elem_bytes = seb;
            if (seb == 1u) has_i8_vec  = true;
            if (seb == 2u) has_i16_vec = true;
        }
        /* All operands must be either vectorized body values or loop-invariant / hoisted-invariant scalars!
         * Vector comparison masks (`is_mask_val`) may only be consumed by mask combinators or op 0 of `select`. */
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            PirOperand op = ins->operands[k];
            if (ins->op == PIR_OP_SELECT && k == 0u) {
                if (op.kind != PIR_OPER_VAL || !is_mask_val[op.u.val]) { legal = false; break; }
            } else if (op.kind == PIR_OPER_VAL) {
                if (!operand_outside_loop(fn, loop, op) && !is_vec_val[op.u.val] && !is_inv_val[op.u.val]) {
                    legal = false; break;
                }
            }
        }
        if (legal) {
            binfo[j].is_vec_op = true;
            if (lv_is_cmp_op(ins->op)) {
                is_mask_val[ins->results[0]] = true;
                mask_eb_val[ins->results[0]] = (uint8_t)op_eb;
            } else {
                is_vec_val[ins->results[0]] = true;
            }
        }
    }
    if (!legal) goto cleanup;
    if (loop_stride == 2u && has_i8_vec) goto cleanup;

    /* Validate mixed store+reduction accumulators: no cross-acc or store-to-acc dependences,
     * and every accumulator's input operand(s) must be vectorized or loop-invariant. */
    if (n_accs > 0u) {
        for (uint32_t a = 0u; a < n_accs && legal; ++a) {
            if (accs[a].acc_bytes > max_elem_bytes) max_elem_bytes = accs[a].acc_bytes;
            if (accs[a].acc_bytes < min_elem_bytes) min_elem_bytes = accs[a].acc_bytes;
            if (accs[a].acc_bytes == 1u) has_i8_vec  = true;
            if (accs[a].acc_bytes == 2u) has_i16_vec = true;
            if (accs[a].is_cond_red) {
                if (accs[a].cond_op.kind != PIR_OPER_VAL || accs[a].cond_op.u.val >= fn->values.len ||
                    !is_mask_val[accs[a].cond_op.u.val]) {
                    legal = false; break;
                }
            }
            PirOperand chk[2];
            uint32_t nchk = 0u;
            if (accs[a].is_fma) {
                chk[nchk++] = accs[a].fma_a;
                chk[nchk++] = accs[a].fma_b;
            } else {
                chk[nchk++] = accs[a].rhs;
            }
            for (uint32_t ci = 0u; ci < nchk; ++ci) {
                PirOperand co = chk[ci];
                if (co.kind == PIR_OPER_VAL) {
                    for (uint32_t b = 0u; b < n_accs; ++b) {
                        if (co.u.val == accs[b].acc_param) { legal = false; break; }
                    }
                    if (!legal) break;
                    if (!operand_outside_loop(fn, loop, co) &&
                        !is_vec_val[co.u.val] && !is_inv_val[co.u.val]) {
                        legal = false; break;
                    }
                }
            }
        }
        /* Reject any non-reduction body instruction that reads an accumulator param or private red result. */
        for (uint32_t j = 0u; j < nb && legal; ++j) {
            PirInstId iid = body->insts.data[j];
            if (is_red_inst[iid]) continue;
            const PirInst *ins = &fn->insts.data[iid];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t oi = 0u; oi < ins->operand_count && legal; ++oi) {
                if (ins->operands[oi].kind != PIR_OPER_VAL) continue;
                PirValueId uv = ins->operands[oi].u.val;
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    if (uv == accs[a].acc_param || uv == accs[a].acc_next) { legal = false; break; }
                    if (accs[a].cond_inner_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].cond_inner_id].results[0] == uv) { legal = false; break; }
                    if (accs[a].acc_ext_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].acc_ext_id].results[0] == uv) { legal = false; break; }
                    if (accs[a].red_cmp_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].red_cmp_id].results[0] == uv) { legal = false; break; }
                    if (accs[a].red_inst_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].red_inst_id].results[0] == uv) { legal = false; break; }
                }
            }
        }
        if (!legal) goto cleanup;
    }

    /* Pass 4: No value defined in body (except iv_next on backedge; and for rotated 1-block,
     * pointer-IV next_val, acc_next, and iv_next may escape via exit/vjoin) may escape the loop. */
    bool mixed_dir     = (any_fwd && any_rev);
    PirValueId ext_allowed[LV_MAX_PTR_IVS + LV_MAX_RED_ACCS + 1u];
    uint32_t   n_ext_allowed = 0u;
    for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) ext_allowed[n_ext_allowed++] = ptr_ivs[pi].next_val;
    for (uint32_t a = 0u; a < n_accs; ++a)       ext_allowed[n_ext_allowed++] = accs[a].acc_next;
    ext_allowed[n_ext_allowed++] = iv_next;
    bool has_direct_ptr_ext_use = false;
    if (is_rotated_1blk) {
        in_body_val[iv] = true;
        in_body_val[iv_next] = true;
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            in_body_val[ptr_ivs[pi].ptr_val]  = true;
            in_body_val[ptr_ivs[pi].next_val] = true;
        }
        for (uint32_t a = 0u; a < n_accs; ++a) {
            in_body_val[accs[a].acc_param] = true;
            in_body_val[accs[a].acc_next]  = true;
        }
        if (hcmp->results[0] != PIR_INVALID_ID && hcmp->results[0] < fn->values.len) {
            in_body_val[hcmp->results[0]] = true;
        }
        if (n_ptr_ivs == 0u && n_accs == 0u) {
            if (hbr->targets[exit_side].arg_count != 0u) goto cleanup;
            if (!check_no_external_uses(fn, body_bid, in_body_val)) goto cleanup;
        } else {
            if (!lv_exit_bt_can_bypass_hdr_multi(fn, &hbr->targets[exit_side],
                                                 hdr_bid, body_bid, ext_allowed, n_ext_allowed)) {
                goto cleanup;
            }
            if (lv_has_external_uses_except(fn, hdr_bid, body_bid,
                                            ext_allowed, n_ext_allowed, &has_direct_ptr_ext_use)) {
                goto cleanup;
            }
            if (has_direct_ptr_ext_use && cfg->preds[exit_bid].len != 1u) goto cleanup;
        }
    } else {
        if (!check_no_external_uses(fn, body_bid, in_body_val)) goto cleanup;
    }

    /* Narrow C-promoted i8 -> i32 -> trunc.i8 loops directly to i8 (v16i8) or i16 (v8i16)
     * when every i32 op is provably bit-exact at the narrower width (e.g. PNG/image filters,
     * branchless abs/cmp/select pixel loops). */
    PirScalarType narrow_i32_to = PIR_SCALAR_VOID;
    if (n_accs == 0u && min_elem_bytes == 1u && max_elem_bytes == 4u && loop_stride == 1u &&
        !any_rev && !has_fdiv && strided_load_cnt == 0u) {
        bool all_mem_i8 = true;
        bool ops_eligible = true;
        bool has_i16_only_ops = false;
        for (uint32_t j = 0u; j < nb && all_mem_i8 && ops_eligible; ++j) {
            if (!binfo[j].is_vec_op) continue;
            const PirInst *ins = &fn->insts.data[body->insts.data[j]];
            if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) {
                if (binfo[j].mem_elem_bytes != 1u) all_mem_i8 = false;
                continue;
            }
            if (ins->results[0] != PIR_INVALID_ID && is_mask_val[ins->results[0]]) {
                has_i16_only_ops = true;
                if (mask_eb_val[ins->results[0]] != 4u) {
                    ops_eligible = false;
                } else if (lv_is_cmp_op(ins->op)) {
                    if (ins->ty.u.scalar != PIR_SCALAR_I32) {
                        ops_eligible = false;
                    } else {
                        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                            PirOperand op = ins->operands[k];
                            int64_t cv = 0;
                            if (pir_op_const_i64(fn, op, &cv)) continue;
                            if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len || !is_vec_val[op.u.val]) {
                                ops_eligible = false;
                                break;
                            }
                        }
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) {
                PirType st = lv_op_type(fn, ins->operands[0]);
                if (ins->ty.u.scalar != PIR_SCALAR_I32 ||
                    st.kind != PIR_TYPE_SCALAR || st.u.scalar != PIR_SCALAR_I8) {
                    ops_eligible = false;
                }
            } else if (ins->op == PIR_OP_TRUNC) {
                PirType st = lv_op_type(fn, ins->operands[0]);
                if (ins->ty.u.scalar != PIR_SCALAR_I8 ||
                    st.kind != PIR_TYPE_SCALAR || st.u.scalar != PIR_SCALAR_I32) {
                    ops_eligible = false;
                }
            } else if (ins->op == PIR_OP_SELECT &&
                       (ins->ty.u.scalar == PIR_SCALAR_I32 || ins->ty.u.scalar == PIR_SCALAR_I8)) {
                has_i16_only_ops = true;
                if (ins->operands[0].kind != PIR_OPER_VAL ||
                    mask_eb_val[ins->operands[0].u.val] != 4u) {
                    ops_eligible = false;
                } else {
                    for (uint32_t k = 1u; k < 3u; ++k) {
                        PirOperand op = ins->operands[k];
                        int64_t cv = 0;
                        if (pir_op_const_i64(fn, op, &cv)) continue;
                        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len || !is_vec_val[op.u.val]) {
                            ops_eligible = false;
                            break;
                        }
                    }
                }
            } else if (ins->ty.u.scalar == PIR_SCALAR_I32 &&
                       (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL ||
                        ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  ||
                        ins->op == PIR_OP_XOR || ins->op == PIR_OP_SHL ||
                        ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR)) {
                if (ins->op == PIR_OP_MUL) has_i16_only_ops = true;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    PirOperand op = ins->operands[k];
                    int64_t cv = 0;
                    if (pir_op_const_i64(fn, op, &cv)) continue;
                    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len || !is_vec_val[op.u.val]) {
                        ops_eligible = false;
                        break;
                    }
                }
            } else {
                ops_eligible = false;
            }
        }
        if (all_mem_i8 && ops_eligible) {
            uint8_t *vtag = (uint8_t *)calloc(fn->values.len + 1u, sizeof(uint8_t));
            if (!vtag) abort();
            /* Level 1: exact i8 narrowing (vtag: 1=zext(i8), 2=sext(i8), 3=mod-256 i8). */
            bool ok_i8 = !has_i16_only_ops;
            for (uint32_t j = 0u; j < nb && ok_i8; ++j) {
                if (!binfo[j].is_vec_op) continue;
                const PirInst *ins = &fn->insts.data[body->insts.data[j]];
                if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE || ins->op == PIR_OP_TRUNC) continue;
                if (ins->op == PIR_OP_ZEXT) {
                    vtag[ins->results[0]] = 1u;
                } else if (ins->op == PIR_OP_SEXT) {
                    vtag[ins->results[0]] = 2u;
                } else if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                           ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  ||
                           ins->op == PIR_OP_XOR) {
                    vtag[ins->results[0]] = 3u;
                } else if (ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) {
                    uint64_t shc = 0u;
                    if (target->arch == PIR_ARCH_X86_64 ||
                        !op_is_imm_u64(ins->operands[1], &shc) || shc >= 8u) {
                        ok_i8 = false;
                    } else if (ins->op == PIR_OP_SHR &&
                               (ins->operands[0].kind != PIR_OPER_VAL || vtag[ins->operands[0].u.val] != 1u)) {
                        ok_i8 = false;
                    } else if (ins->op == PIR_OP_SAR &&
                               (ins->operands[0].kind != PIR_OPER_VAL || vtag[ins->operands[0].u.val] != 2u)) {
                        ok_i8 = false;
                    } else {
                        vtag[ins->results[0]] = 3u;
                    }
                }
            }
            if (ok_i8) {
                narrow_i32_to  = PIR_SCALAR_I8;
                max_elem_bytes = 1u;
            } else {
                /* Level 2: exact i16 narrowing via signed [-32768, 32767] interval analysis.
                 * Supports branchless abs/cmp/select/mask-combinators (e.g. PNG Paeth filter). */
                bool    *has_rng = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
                int32_t *rlo     = (int32_t *)calloc(fn->values.len + 1u, sizeof(int32_t));
                int32_t *rhi     = (int32_t *)calloc(fn->values.len + 1u, sizeof(int32_t));
                if (!has_rng || !rlo || !rhi) abort();
                bool ok_i16 = true;
                for (uint32_t j = 0u; j < nb && ok_i16; ++j) {
                    if (!binfo[j].is_vec_op) continue;
                    const PirInst *ins = &fn->insts.data[body->insts.data[j]];
                    if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE || ins->op == PIR_OP_TRUNC) continue;
                    PirValueId rv = ins->results[0];
                    if (ins->op == PIR_OP_ZEXT) {
                        has_rng[rv] = true; rlo[rv] = 0; rhi[rv] = 255;
                    } else if (ins->op == PIR_OP_SEXT) {
                        has_rng[rv] = true; rlo[rv] = -128; rhi[rv] = 127;
                    } else if (is_mask_val[rv]) {
                        if (lv_is_cmp_op(ins->op)) {
                            int32_t lo0 = 0, hi0 = 0, lo1 = 0, hi1 = 0;
                            bool r0 = lv_op_i16_rng(fn, ins->operands[0], has_rng, rlo, rhi, &lo0, &hi0);
                            bool r1 = lv_op_i16_rng(fn, ins->operands[1], has_rng, rlo, rhi, &lo1, &hi1);
                            bool is_u = (ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
                                         ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U);
                            if (!r0 || !r1 || (is_u && (lo0 < 0 || lo1 < 0))) {
                                ok_i16 = false;
                            }
                        }
                    } else if (ins->op == PIR_OP_SELECT) {
                        if (ins->ty.u.scalar == PIR_SCALAR_I32) {
                            int32_t lo1 = 0, hi1 = 0, lo2 = 0, hi2 = 0;
                            if (lv_op_i16_rng(fn, ins->operands[1], has_rng, rlo, rhi, &lo1, &hi1) &&
                                lv_op_i16_rng(fn, ins->operands[2], has_rng, rlo, rhi, &lo2, &hi2)) {
                                has_rng[rv] = true;
                                rlo[rv] = (lo1 < lo2) ? lo1 : lo2;
                                rhi[rv] = (hi1 > hi2) ? hi1 : hi2;
                            }
                        }
                    } else if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) {
                        int32_t lo0 = 0, hi0 = 0, lo1 = 0, hi1 = 0;
                        if (lv_op_i16_rng(fn, ins->operands[0], has_rng, rlo, rhi, &lo0, &hi0) &&
                            lv_op_i16_rng(fn, ins->operands[1], has_rng, rlo, rhi, &lo1, &hi1)) {
                            int64_t nlo = (ins->op == PIR_OP_ADD)
                                        ? ((int64_t)lo0 + (int64_t)lo1)
                                        : ((int64_t)lo0 - (int64_t)hi1);
                            int64_t nhi = (ins->op == PIR_OP_ADD)
                                        ? ((int64_t)hi0 + (int64_t)hi1)
                                        : ((int64_t)hi0 - (int64_t)lo1);
                            if (nlo >= -32768 && nhi <= 32767) {
                                has_rng[rv] = true;
                                rlo[rv] = (int32_t)nlo;
                                rhi[rv] = (int32_t)nhi;
                            }
                        }
                    } else if (ins->op == PIR_OP_MUL) {
                        int32_t lo0 = 0, hi0 = 0, lo1 = 0, hi1 = 0;
                        if (lv_op_i16_rng(fn, ins->operands[0], has_rng, rlo, rhi, &lo0, &hi0) &&
                            lv_op_i16_rng(fn, ins->operands[1], has_rng, rlo, rhi, &lo1, &hi1)) {
                            int64_t p0 = (int64_t)lo0 * (int64_t)lo1;
                            int64_t p1 = (int64_t)lo0 * (int64_t)hi1;
                            int64_t p2 = (int64_t)hi0 * (int64_t)lo1;
                            int64_t p3 = (int64_t)hi0 * (int64_t)hi1;
                            int64_t nlo = p0, nhi = p0;
                            if (p1 < nlo) nlo = p1;
                            if (p2 < nlo) nlo = p2;
                            if (p3 < nlo) nlo = p3;
                            if (p1 > nhi) nhi = p1;
                            if (p2 > nhi) nhi = p2;
                            if (p3 > nhi) nhi = p3;
                            if (nlo >= -32768 && nhi <= 32767) {
                                has_rng[rv] = true;
                                rlo[rv] = (int32_t)nlo;
                                rhi[rv] = (int32_t)nhi;
                            }
                        }
                    } else if (ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR) {
                        int64_t mc = 0;
                        if (ins->op == PIR_OP_AND &&
                            ((pir_op_const_i64(fn, ins->operands[1], &mc) && mc >= 0 && mc <= 32767) ||
                             (pir_op_const_i64(fn, ins->operands[0], &mc) && mc >= 0 && mc <= 32767))) {
                            has_rng[rv] = true; rlo[rv] = 0; rhi[rv] = (int32_t)mc;
                        }
                    } else if (ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) {
                        int64_t shc_s = 0;
                        int32_t lo0 = 0, hi0 = 0;
                        bool r0 = lv_op_i16_rng(fn, ins->operands[0], has_rng, rlo, rhi, &lo0, &hi0);
                        if (!pir_op_const_i64(fn, ins->operands[1], &shc_s) || shc_s < 0 || shc_s >= 16) {
                            ok_i16 = false;
                        } else if (ins->op == PIR_OP_SHL) {
                            if (shc_s >= 8) {
                                ok_i16 = false;
                            } else if (r0) {
                                int64_t nlo = (int64_t)lo0 * (INT64_C(1) << (uint32_t)shc_s);
                                int64_t nhi = (int64_t)hi0 * (INT64_C(1) << (uint32_t)shc_s);
                                if (nlo >= -32768 && nhi <= 32767) {
                                    has_rng[rv] = true;
                                    rlo[rv] = (int32_t)nlo;
                                    rhi[rv] = (int32_t)nhi;
                                }
                            }
                        } else if (ins->op == PIR_OP_SHR) {
                            if (!r0 || lo0 < 0) {
                                ok_i16 = false;
                            } else {
                                has_rng[rv] = true;
                                rlo[rv] = (int32_t)((uint32_t)lo0 >> (uint32_t)shc_s);
                                rhi[rv] = (int32_t)((uint32_t)hi0 >> (uint32_t)shc_s);
                            }
                        } else { /* PIR_OP_SAR */
                            if (!r0) {
                                ok_i16 = false;
                            } else {
                                has_rng[rv] = true;
                                rlo[rv] = lv_sar_i32(lo0, (uint32_t)shc_s);
                                rhi[rv] = lv_sar_i32(hi0, (uint32_t)shc_s);
                            }
                        }
                    }
                }
                free(has_rng);
                free(rlo);
                free(rhi);
                if (ok_i16) {
                    narrow_i32_to  = PIR_SCALAR_I16;
                    max_elem_bytes = 2u;
                }
            }
            free(vtag);
        }
    }

    /* Choose vector factor VF from widest element in the loop; allow split v8i8 <-> 2x v4i32
     * (vf=4, unroll=2, step=8) and split v4i16 <-> 2x v2i32/v2i64 (vf=2, unroll=2, step=4)
     * on 128-bit SIMD. */
    {
        uint16_t pref_bits = pir_target_prefer_vec_bits(target);
        uint32_t vec_bits = (pref_bits >= 512u) ? 512u
                          : (pref_bits >= 256u) ? 256u : 128u;
        vf = vec_bits / (max_elem_bytes * 8u);
        bool split_i8_128  = false;
        bool split_i16_128 = false;
        if (has_i8_vec && vf == 4u) {
            if (max_elem_bytes == 4u && loop_stride == 1u && !any_rev) {
                split_i8_128 = true;
            } else {
                goto cleanup;
            }
        }
        if (has_i16_vec && vf == 2u) {
            if (max_elem_bytes == 8u && !has_i8_vec && strided_load_cnt == 0u) {
                split_i16_128 = true;
            } else {
                goto cleanup;
            }
        }
        for (uint32_t a = 0u; a < n_accs; ++a) {
            if (split_i8_128  && accs[a].acc_bytes == 1u) goto cleanup;
            if (split_i16_128 && accs[a].acc_bytes == 2u) goto cleanup;
            if (accs[a].is_cond_red) {
                uint8_t cmeb = mask_eb_val[accs[a].cond_op.u.val];
                if ((split_i8_128 && cmeb == 1u) || (split_i16_128 && cmeb == 2u)) goto cleanup;
            }
            PirVecType avt = vec_type_for_scalar_lane(accs[a].acc_ty.u.scalar, vf);
            if (avt == PIR_VEC_NONE || pir_vec_bits(avt) > pref_bits) goto cleanup;
        }
        for (uint32_t j = 0u; j < nb; ++j) {
            if (!binfo[j].is_vec_op) continue;
            const PirInst *ins = &fn->insts.data[body->insts.data[j]];
            if (split_i16_128 && (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) &&
                binfo[j].mem_elem_bytes == 2u && binfo[j].has_pair) {
                goto cleanup;
            }
            PirScalarType dsc = ins->ty.u.scalar;
            if (ins->results[0] != PIR_INVALID_ID && is_mask_val[ins->results[0]] &&
                !lv_is_cmp_op(ins->op)) {
                uint8_t meb = mask_eb_val[ins->results[0]];
                dsc = (meb == 1u) ? PIR_SCALAR_I8
                    : (meb == 2u) ? PIR_SCALAR_I16
                    : (meb == 4u) ? PIR_SCALAR_I32 : PIR_SCALAR_I64;
            }
            if (narrow_i32_to != PIR_SCALAR_VOID && dsc == PIR_SCALAR_I32) dsc = narrow_i32_to;
            if (ins->op == PIR_OP_MUL && dsc == PIR_SCALAR_I32 && vf == 2u &&
                target->arch == PIR_ARCH_X86_64 && !target->caps.has_sse4_1) {
                /* Baseline SSE2 lacks pmulld; emulated mul.v2i32 + sext.v2i64 is slower than scalar. */
                goto cleanup;
            }
            PirVecType dvt = vec_type_for_scalar_lane(dsc, vf);
            if (!(split_i8_128 && dsc == PIR_SCALAR_I8) &&
                !(split_i16_128 && dsc == PIR_SCALAR_I16)) {
                if (dvt == PIR_VEC_NONE || pir_vec_bits(dvt) > pref_bits) {
                    goto cleanup;
                }
            }
            if (lv_is_vec_cast_op(ins->op) && ins->operand_count == 1u) {
                PirScalarType ssc = lv_op_type(fn, ins->operands[0]).u.scalar;
                if (narrow_i32_to != PIR_SCALAR_VOID && ssc == PIR_SCALAR_I32) ssc = narrow_i32_to;
                PirVecType svt = vec_type_for_scalar_lane(ssc, vf);
                if (!(split_i8_128 && ssc == PIR_SCALAR_I8) &&
                    !(split_i16_128 && ssc == PIR_SCALAR_I16)) {
                    if (svt == PIR_VEC_NONE || pir_vec_bits(svt) > pref_bits) {
                        goto cleanup;
                    }
                }
            }
            if (ins->op == PIR_OP_SELECT) {
                uint32_t c_eb = (uint32_t)mask_eb_val[ins->operands[0].u.val];
                uint32_t s_eb = pir_scalar_bits(dsc, 8u) / 8u;
                /* Allow i32/i16 compare masks feeding i8 select in split_i8_128 (e.g. requant clamps). */
                if (split_i8_128 && c_eb == 1u && s_eb != 1u) {
                    goto cleanup;
                }
                if (split_i16_128 && (c_eb == 2u || s_eb == 2u)) {
                    goto cleanup;
                }
            }
        }

        /* Target-register-budget and SIMD-width aware interleave/unroll factor.
         * On 256-bit (AVX2) and 512-bit (AVX-512), keep unroll conservative to avoid
         * blowing the 14-reg YMM/ZMM pool or creating huge scalar remainder tails;
         * if a known constant trip count is smaller than step, gracefully step down
         * unroll (4 -> 2 -> 1) and then vector width (512 -> 256 -> 128 bits). */
        uint32_t avail_vregs = (target->caps.alloc_fpr >= 24u)
                             ? (uint32_t)(target->caps.alloc_fpr - 4u)
                             : (target->caps.alloc_fpr > 0u)
                                 ? (uint32_t)target->caps.alloc_fpr : 12u;
        uint32_t est_vregs   = (load_cnt > 0u ? load_cnt : 1u) + 1u;
        bool fits_4x_regs    = (4u * est_vregs + 2u <= avail_vregs);
        if (loop_stride == 2u) {
            uint32_t max_s2 = pir_target_max_stride2_vec_bytes(target);
            if (max_s2 > 0u && vf * max_elem_bytes > max_s2) {
                vf = max_s2 / max_elem_bytes;
            }
        }
        uint32_t init_vec_bytes = vf * max_elem_bytes;
        uint32_t est_live_vregs = lv_estimate_live_vregs(fn, body, nb, binfo,
                                                         is_vec_val, is_mask_val,
                                                         accs, n_accs);
        bool is_stencil_2x = (loop_stride == 1u) && (target->caps.alloc_fpr >= 24u) &&
                             (has_fdiv || has_shifted_adj_loads) &&
                             load_cnt <= 20u && store_cnt <= 6u && real_nb <= 256u;
        uint32_t unroll;
        if (split_i8_128 || split_i16_128) {
            unroll = 2u;
        } else if (n_accs > 0u) {
            /* Mixed store+reduction loops (e.g. silk_LPC_inverse_pred_gain_c): keep step <= 8
             * so 8..16-element loops enter the vector loop while hiding vector add latency. */
            unroll = (n_accs >= 3u || vf >= 8u || real_nb > 40u) ? 1u : 2u;
        } else if (loop_stride == 2u) {
            unroll = (init_vec_bytes <= 16u && load_cnt <= 4u && store_cnt <= 2u && real_nb <= 20u)
                     ? 2u : 1u;
        } else if (init_vec_bytes >= 64u) {
            unroll = (2u * est_vregs + 2u <= avail_vregs && real_nb <= 40u) ? 2u : 1u;
        } else if (init_vec_bytes >= 32u) {
            if (real_nb > 40u || load_cnt > 10u || store_cnt > 4u) {
                unroll = is_stencil_2x ? 2u : 1u;
            } else {
                unroll = (fits_4x_regs && real_nb <= 16u && load_cnt <= 2u && store_cnt <= 1u) ? 4u : 2u;
            }
        } else {
            if (real_nb > 40u || load_cnt > 10u || store_cnt > 4u) {
                unroll = is_stencil_2x ? 2u : 1u;
            } else {
                unroll = (fits_4x_regs &&
                          ((vf >= 4u && real_nb <= 20u) ||
                           (vf == 2u && real_nb <= 14u && load_cnt <= 3u && store_cnt <= 2u)))
                         ? 4u : 2u;
            }
        }
        uint32_t min_vf = 16u / max_elem_bytes;
        if (min_elem_bytes == 2u && !split_i16_128 && min_vf < 4u) min_vf = 4u;
        if (has_i8_vec && !split_i8_128 && min_vf < 8u) min_vf = 8u;
        uint64_t const_trips = 0u;
        bool has_const_trips = false;
        if (is_countdown) {
            uint64_t c_init = 0u;
            if (lv_op_const_int_cfg(fn, cfg, iv_init, &c_init, 0u)) {
                uint32_t bits = pir_scalar_int_bits(iv_ty);
                uint64_t mask = pir_mask_bits(bits);
                if (is_signed) {
                    int64_t si = pir_sext_bits(c_init & mask, bits);
                    const_trips = (si > 0) ? (uint64_t)si : 0u;
                } else {
                    const_trips = c_init & mask;
                }
                has_const_trips = true;
            }
        } else {
            has_const_trips = loop_const_trip_count_cfg(fn, cfg, iv_ty, is_signed, is_inclusive,
                                                        iv_init, limit_op, false, &const_trips);
            if (has_const_trips && iv_step == 2u) {
                const_trips = (const_trips + 1u) / 2u;
            }
        }
        const bool need_tail_guard = has_s2_single_load;
        const uint64_t tail_pad = need_tail_guard ? 1u : 0u;
        if (split_i8_128) {
            if (has_const_trips && const_trips < 8u + tail_pad) goto cleanup;
        } else if (split_i16_128) {
            if (has_const_trips && const_trips < 4u + tail_pad) goto cleanup;
        } else {
            /* Heavy unknown-trip loops (e.g. RGBA pixel blending / image / DSP spans):
             * prefer unroll=1 so the vector entry threshold drops from 2*vf (or 4*vf) to vf
             * (vectorizing short 4..7-element spans immediately) while halving vector
             * register pressure and code size. Keep light loops (real_nb < 20, BLAS/DAXPY/
             * memcpy) and wide-reg stencils/fdiv kernels at their existing interleaving. */
            if (!has_const_trips && !is_stencil_2x && unroll > 1u &&
                (real_nb >= 20u || est_live_vregs >= 10u)) {
                unroll = 1u;
            }
            while (has_const_trips && const_trips < (uint64_t)(vf * unroll) + tail_pad) {
                if (unroll > 1u) {
                    unroll /= 2u;
                } else if (vf > min_vf) {
                    vf /= 2u;
                } else {
                    goto cleanup;
                }
            }
        }
        /* Veto small constant-trip loops (<= 32 trips) over local allocas that are also
         * accessed scalarly outside this loop: full-unroll + SROA promotes the array to
         * scalar regs and avoids scalar<->vector STLF stalls on the stack. */
        if (has_const_trips && const_trips <= 32u &&
            lv_has_tiny_alloca_scalar_bridge(fn, cfg, loop, body_bid, target->ptr_bytes)) {
            goto cleanup;
        }
        PirInstId hdr_term_id = hdr->insts.data[hdr->insts.len - 1u];
        uint32_t hbr_exit_side = exit_side;
        PirBranchTarget h_exit_bt = hbr->targets[hbr_exit_side];
        if (h_exit_bt.arg_count > 0u) {
            PirOperand *ea = pir_alloc_ops(mod, h_exit_bt.arg_count);
            memcpy(ea, h_exit_bt.args, h_exit_bt.arg_count * sizeof(PirOperand));
            h_exit_bt.args = ea;
        }
        uint32_t hbr_exit_argc = h_exit_bt.arg_count;
        uint64_t exact_trips = 0u;
        bool exact_const = false;
        if (is_countdown) {
            exact_const = has_const_trips;
            exact_trips = const_trips;
        } else {
            exact_const = (iv_step == 1u && !has_sec_iv) &&
                          loop_const_trip_count_cfg(fn, cfg, iv_ty, is_signed, is_inclusive,
                                                    iv_init, limit_op, true, &exact_trips);
        }
        bool tail_elidable = (n_accs == 0u && !need_tail_guard && hbr_exit_argc == 0u &&
                              !has_direct_ptr_ext_use &&
                              !lv_hdr_has_external_uses(fn, hdr_bid, body_bid, PIR_INVALID_ID));
        /* For small constant-trip loops (<= 64) divisible by vf but not by vf*unroll
         * (e.g. heat-3d 38 trips with vf=2, unroll=2), step unroll down to the largest
         * divisor of exact_trips/vf so elide_tail eliminates the entire scalar tail loop. */
        if (!split_i8_128 && !split_i16_128 && tail_elidable &&
            exact_const && exact_trips <= 64u && unroll > 1u &&
            (exact_trips % (uint64_t)vf) == 0u &&
            (exact_trips % (uint64_t)(vf * unroll)) != 0u) {
            while (unroll > 1u && (exact_trips % (uint64_t)(vf * unroll)) != 0u) {
                unroll /= 2u;
            }
        }
        const uint32_t step      = vf * unroll;
        const uint32_t iv_inc    = iv_step * step;
        const uint64_t min_diff  = (uint64_t)iv_step * ((uint64_t)(step - 1u) + tail_pad) + 1u;
        const uint64_t vlim_sub  = (uint64_t)iv_step * ((uint64_t)(step - 1u) + tail_pad);
        const bool     rev_lanes = mixed_dir || split_i16_128 || split_i8_128;
        uint32_t sline = hdr->src_line;

        bool exact_mult = (exact_const && exact_trips >= (uint64_t)step &&
                           (exact_trips % (uint64_t)step) == 0u);
        bool elide_tail = (tail_elidable && exact_mult);
        bool elide_guard = (elide_tail && may_pair_cnt == 0u && inv_may_cnt == 0u &&
                            !has_narrow_delta && !has_narrow_stride2 && !has_zext_signed &&
                            narrow_row_cnt == 0u);

        PirBlockId guard_bid = pir_fn_new_block(mod, fn, "vguard", sline);
        PirBlockId vpre_bid  = pir_fn_new_block(mod, fn, "vpre",   sline);
        PirBlockId vhdr_bid  = pir_fn_new_block(mod, fn, "vhdr",   sline);
        PirBlockId vbody_bid = pir_fn_new_block(mod, fn, "vbody",  sline);

        /* Redirect entry_pred's jump from hdr_bid -> guard_bid (0 args). */
        if (is_rotated_1blk) {
            /* vtail -> exit bypasses body_bid, so body_bid no longer dominates exit. */
            lv_undef_external_dbg_uses(fn, body_bid, in_body_val);
        }
        if (elide_tail) {
            lv_undef_external_hdr_dbg_uses(fn, hdr_bid, body_bid);
        }
        fn->insts.data[ep_term_id].targets[ep_tidx].target    = guard_bid;
        fn->insts.data[ep_term_id].targets[ep_tidx].args      = NULL;
        fn->insts.data[ep_term_id].targets[ep_tidx].arg_count = 0u;

        /* Guard block: for ascending, normalize inclusive limit and check (iv_init < excl_limit) &&
         * ((unsigned)(excl_limit - iv_init) >= step); for countdown, check iv_init >= step. */
        PirType i8_ty  = pir_type_scalar(PIR_SCALAR_I8);
        PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);

        PirOperand excl_limit = limit_op;
        PirValueId c_ok = PIR_INVALID_ID;

        if (elide_guard) {
            if (!is_countdown && is_inclusive) {
                PirValueId elim_v = pir_fn_new_val(mod, fn, "vg_elim", iv_ty, guard_bid, PIR_INVALID_ID, 0u);
                PirInst i_elim = pir_make_inst(PIR_OP_ADD, iv_ty, sline, 0u);
                i_elim.flags = PIR_FLAG_NONE;
                i_elim.operands = pir_alloc_ops(mod, 2u);
                i_elim.operands[0] = limit_op;
                i_elim.operands[1] = pir_op_imm_i(1u, false, iv_ty);
                i_elim.operand_count = 2u;
                i_elim.results[0] = elim_v;
                pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_elim);
                excl_limit = pir_op_val(elim_v, iv_ty);
            }
            PirInst gjmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
            gjmp.targets[0].target    = vpre_bid;
            gjmp.targets[0].arg_count = 0u;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gjmp);
        } else {

        PirOperand diff_op;
        memset(&diff_op, 0, sizeof(diff_op));
        if (is_countdown) {
            /* Countdown: trip count is iv_init; check iv_init >=_s/u (step + tail_pad) (implies > 0). */
            diff_op = iv_init;
            c_ok = lv_emit_bin(mod, fn, guard_bid,
                               is_signed ? PIR_OP_CMP_GE_S : PIR_OP_CMP_GE_U,
                               iv_ty, i8_ty, PIR_FLAG_NONE,
                               iv_init, pir_op_imm_i((uint64_t)step + tail_pad, false, iv_ty),
                               "vg_ok", sline);
        } else {
        if (is_inclusive || iv_step == 2u) {
            uint64_t max_val = 0u;
            if (iv_ty.u.scalar == PIR_SCALAR_I32) {
                max_val = is_signed ? 0x7FFFFFFFu : 0xFFFFFFFFu;
            } else {
                max_val = is_signed ? 0x7FFFFFFFFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
            }
            /* When iv_step == 2, viv + 2*step can overshoot excl_limit by 1, so require
             * excl_limit < max_val (i.e. limit < max_val - 1 when also inclusive). */
            uint64_t max_lim = (is_inclusive && iv_step == 2u) ? (max_val - 1u) : max_val;
            PirValueId c_max = pir_fn_new_val(mod, fn, "vg_max", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst i_max = pir_make_inst(is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U, iv_ty, sline, 0u);
            i_max.operands = pir_alloc_ops(mod, 2u);
            i_max.operands[0] = limit_op;
            i_max.operands[1] = pir_op_imm_i(max_lim, false, iv_ty);
            i_max.operand_count = 2u;
            i_max.results[0] = c_max;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_max);
            c_ok = c_max;

            if (is_inclusive) {
                PirValueId elim_v = pir_fn_new_val(mod, fn, "vg_elim", iv_ty, guard_bid, PIR_INVALID_ID, 0u);
                PirInst i_elim = pir_make_inst(PIR_OP_ADD, iv_ty, sline, 0u);
                i_elim.flags = PIR_FLAG_NONE;
                i_elim.operands = pir_alloc_ops(mod, 2u);
                i_elim.operands[0] = limit_op;
                i_elim.operands[1] = pir_op_imm_i(1u, false, iv_ty);
                i_elim.operand_count = 2u;
                i_elim.results[0] = elim_v;
                pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_elim);
                excl_limit = pir_op_val(elim_v, iv_ty);
            }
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
        i_diff.flags = PIR_FLAG_NONE;
        i_diff.operands = pir_alloc_ops(mod, 2u);
        i_diff.operands[0] = excl_limit;
        i_diff.operands[1] = iv_init;
        i_diff.operand_count = 2u;
        i_diff.results[0] = v_diff;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_diff);
        diff_op = pir_op_val(v_diff, iv_ty);

        PirValueId c_ge = pir_fn_new_val(mod, fn, "vg_ge", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
        PirInst i_ge = pir_make_inst(PIR_OP_CMP_GE_U, iv_ty, sline, 0u);
        i_ge.operands = pir_alloc_ops(mod, 2u);
        i_ge.operands[0] = pir_op_val(v_diff, iv_ty);
        i_ge.operands[1] = pir_op_imm_i(min_diff, false, iv_ty);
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

        /* Guard secondary lockstep i32 IV against 32-bit wraparound across [0..diff-1]. */
        if (has_sec_iv && sec_ty.u.scalar == PIR_SCALAR_I32) {
            PirOperand s0_64 = pir_op_val(
                lv_emit_un(mod, fn, guard_bid, PIR_OP_SEXT, i64_ty, i64_ty, sec_init, "vg_s0", sline), i64_ty);
            PirOperand d64 = (iv_ty.u.scalar == PIR_SCALAR_I32)
                ? pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_ZEXT, i64_ty, i64_ty, pir_op_val(v_diff, iv_ty), "vg_sd", sline), i64_ty)
                : pir_op_val(v_diff, i64_ty);
            if (iv_ty.u.scalar == PIR_SCALAR_I64) {
                PirValueId c_smax = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                                d64, pir_op_imm_i(UINT64_C(0x7FFFFFFF), false, i64_ty), "vg_sm", sline);
                c_ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                   pir_op_val(c_ok, i8_ty), pir_op_val(c_smax, i8_ty), "vg_oksm", sline);
            }
            int64_t lo_adj = has_narrow_delta ? min_narrow_delta : 0;
            int64_t hi_adj = (has_narrow_delta ? max_narrow_delta : 0) - 1;
            int64_t lo_lim = has_zext_signed ? (min_zext_delta < lo_adj ? -min_zext_delta : -lo_adj) : (-2147483648LL - lo_adj);
            if (has_zext_signed && -2147483648LL - lo_adj > lo_lim) lo_lim = -2147483648LL - lo_adj;
            PirValueId c_slo = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                           s0_64, pir_op_imm_i(lo_lim < 0 ? (uint64_t)(-lo_lim) : (uint64_t)lo_lim, lo_lim < 0, i64_ty),
                                           "vg_slo", sline);
            PirValueId end_s = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                           s0_64, d64, "vg_send", sline);
            int64_t hi_lim = 2147483647LL - hi_adj;
            PirValueId c_shi = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                           pir_op_val(end_s, i64_ty),
                                           pir_op_imm_i((uint64_t)hi_lim, false, i64_ty), "vg_shi", sline);
            PirValueId c_sb = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                          pir_op_val(c_slo, i8_ty), pir_op_val(c_shi, i8_ty), "vg_sb", sline);
            c_ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                               pir_op_val(c_ok, i8_ty), pir_op_val(c_sb, i8_ty), "vg_oksb", sline);
        }

        /* Guard that signed i32 (scale*iv + delta) >= 0 when matched via zext.i64. */
        if (!has_sec_iv && has_zext_signed && is_signed && iv_ty.u.scalar == PIR_SCALAR_I32) {
            int64_t req_lo = has_narrow_stride2
                ? ((-min_zext_delta >= 0) ? ((-min_zext_delta + 1) / 2) : (-min_zext_delta / 2))
                : -min_zext_delta;
            bool req_neg = (req_lo < 0);
            uint64_t req_mag = req_neg ? (uint64_t)(-req_lo) : (uint64_t)req_lo;
            PirValueId c_zlo = pir_fn_new_val(mod, fn, "vg_zlo", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst i_zlo = pir_make_inst(PIR_OP_CMP_GE_S, iv_ty, sline, 0u);
            i_zlo.operands = pir_alloc_ops(mod, 2u);
            i_zlo.operands[0] = iv_init;
            i_zlo.operands[1] = pir_op_imm_i(req_mag, req_neg, iv_ty);
            i_zlo.operand_count = 2u;
            i_zlo.results[0] = c_zlo;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_zlo);

            PirValueId c_nz = pir_fn_new_val(mod, fn, "vg_okz", i8_ty, guard_bid, PIR_INVALID_ID, 0u);
            PirInst i_nz = pir_make_inst(PIR_OP_AND, i8_ty, sline, 0u);
            i_nz.operands = pir_alloc_ops(mod, 2u);
            i_nz.operands[0] = pir_op_val(c_ok, i8_ty);
            i_nz.operands[1] = pir_op_val(c_zlo, i8_ty);
            i_nz.operand_count = 2u;
            i_nz.results[0] = c_nz;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, i_nz);
            c_ok = c_nz;
        }

        /* Guard against i32 wraparound when `sext(scale*iv + delta)` was hoisted across an i32 shift. */
        if (!has_sec_iv && (has_narrow_delta || has_narrow_stride2) && iv_ty.u.scalar == PIR_SCALAR_I32) {
            if (min_narrow_delta < 0 || has_narrow_stride2) {
                int64_t lo_s = is_signed
                    ? (has_narrow_stride2 ? ((-2147483648LL - min_narrow_delta + 1) / 2)
                                          : (-2147483648LL - min_narrow_delta))
                    : (has_narrow_stride2 ? ((min_narrow_delta < 0) ? ((-min_narrow_delta + 1) / 2) : 0)
                                          : -min_narrow_delta);
                bool lo_neg = is_signed && (lo_s < 0);
                uint64_t lo_mag = lo_neg ? (uint64_t)(-lo_s) : (uint64_t)lo_s;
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
            if (max_narrow_delta > 0 || has_narrow_stride2) {
                uint64_t raw_max = is_signed ? 0x7FFFFFFFu : 0xFFFFFFFFu;
                int64_t adj_max = (int64_t)raw_max - (max_narrow_delta > 0 ? max_narrow_delta : 0);
                uint64_t hi_bound = has_narrow_stride2
                    ? ((uint64_t)(adj_max / 2) + 1u)
                    : ((uint64_t)adj_max + 1u);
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


        /* Guard against i32 wraparound for narrow row_off +/- scale*iv + delta (exact in i64). */
        if (narrow_row_cnt > 0u && iv_ty.u.scalar == PIR_SCALAR_I32) {
            PirOperand init64 = pir_op_val(
                lv_emit_un(mod, fn, guard_bid, PIR_OP_SEXT, i64_ty, i64_ty, iv_init, "vg_ri", sline), i64_ty);
            PirOperand lim64 = pir_op_val(
                lv_emit_un(mod, fn, guard_bid, PIR_OP_SEXT, i64_ty, i64_ty, excl_limit, "vg_rl", sline), i64_ty);
            PirOperand lim_m1 = pir_op_val(
                lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                            lim64, pir_op_imm_i(1u, false, i64_ty), "vg_rlm", sline), i64_ty);
            for (uint32_t ri = 0u; ri < narrow_row_cnt; ++ri) {
                int64_t r_imm = 0;
                PirOperand r64 = op_is_imm_i64(fn, narrow_rows[ri].row_off, &r_imm)
                    ? pir_op_imm_i(r_imm < 0 ? (UINT64_C(0) - (uint64_t)r_imm) : (uint64_t)r_imm,
                                   r_imm < 0, i64_ty)
                    : pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_SEXT, i64_ty, i64_ty,
                                            narrow_rows[ri].row_off, "vg_ro", sline), i64_ty);
                PirOperand s_init = init64;
                PirOperand s_end  = lim_m1;
                if (narrow_rows[ri].scale == 2u) {
                    s_init = pir_op_val(lv_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                    init64, pir_op_imm_i(1u, false, i64_ty), "vg_si", sline), i64_ty);
                    s_end  = pir_op_val(lv_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                    lim_m1, pir_op_imm_i(1u, false, i64_ty), "vg_se", sline), i64_ty);
                }
                PirValueId lo_v, hi_v;
                if (narrow_rows[ri].is_rev) {
                    /* row_off - scale*iv: min at iv = lim - 1, max at iv = init. */
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, s_end, "vg_rlo", sline);
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, s_init, "vg_rhi", sline);
                } else if (narrow_rows[ri].row_neg) {
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       s_init, r64, "vg_rlo", sline);
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       s_end, r64, "vg_rhi", sline);
                } else {
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, s_init, "vg_rlo", sline);
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, s_end, "vg_rhi", sline);
                }
                if (narrow_rows[ri].min_d != 0) {
                    int64_t md = narrow_rows[ri].min_d;
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       pir_op_val(lo_v, i64_ty),
                                       pir_op_imm_i(md < 0 ? (uint64_t)(-md) : (uint64_t)md, md < 0, i64_ty),
                                       "vg_rld", sline);
                }
                if (narrow_rows[ri].max_d != 0) {
                    int64_t hd = narrow_rows[ri].max_d;
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       pir_op_val(hi_v, i64_ty),
                                       pir_op_imm_i(hd < 0 ? (uint64_t)(-hd) : (uint64_t)hd, hd < 0, i64_ty),
                                       "vg_rhd", sline);
                }
                PirValueId c_lo = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                              pir_op_val(lo_v, i64_ty),
                                              pir_op_imm_i(UINT64_C(2147483648), true, i64_ty), "vg_cmin", sline);
                PirValueId c_hi = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                              pir_op_val(hi_v, i64_ty),
                                              pir_op_imm_i(UINT64_C(2147483647), false, i64_ty), "vg_cmax", sline);
                PirValueId c_b = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                             pir_op_val(c_lo, i8_ty), pir_op_val(c_hi, i8_ty), "vg_rok", sline);
                c_ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                   pir_op_val(c_ok, i8_ty), pir_op_val(c_b, i8_ty), "vg_roka", sline);
            }
        }
        } /* end !is_countdown */

        /* Runtime non-overlap guard for may-alias pointer pairs:
         * Split into a dedicated `valias` block gated by the cheap trip-count/bounds `c_ok`
         * so short loops (< step) never pay runtime pointer-overlap check overhead.
         * [a, a+L) and [b, b+L) are disjoint (even across wrap) iff (a-b) >=_u L && (b-a) >=_u L
         * (plus a == b for single-store exact same-index RMW).
         * For descending pointer IVs, range is [p_init + (delta+1)*eb - L, p_init + (delta+1)*eb).
         * For loop-invariant scalar loads [b, b+Lb) vs store range [a, a+L), strict disjointness
         * is (a-b) >=_u Lb && (b-a) >=_u L. */
        PirBlockId end_guard_bid = guard_bid;
        if (may_pair_cnt > 0u || inv_may_cnt > 0u) {
            PirBlockId alias_bid = pir_fn_new_block(mod, fn, "valias", sline);
            PirInst cbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
            cbr.operands = pir_alloc_ops(mod, 1u);
            cbr.operands[0] = pir_op_val(c_ok, i8_ty);
            cbr.operand_count = 1u;
            cbr.targets[0].target    = alias_bid;
            cbr.targets[0].arg_count = 0u;
            cbr.targets[1].target    = hdr_bid;
            cbr.targets[1].args      = pir_alloc_ops(mod, hdr_nparams);
            cbr.targets[1].args[iv_idx] = iv_init;
            if (has_sec_iv) cbr.targets[1].args[sec_idx] = sec_init;
            for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                cbr.targets[1].args[ptr_ivs[pi].param_idx] = ptr_ivs[pi].init_op;
            }
            for (uint32_t a = 0u; a < n_accs; ++a) {
                cbr.targets[1].args[accs[a].param_idx] = accs[a].acc_init;
            }
            cbr.targets[1].arg_count = hdr_nparams;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, cbr);
            end_guard_bid = alias_bid;
            c_ok = PIR_INVALID_ID;

            LvAliasBox boxes[LV_MAX_MAY_PAIRS];
            uint32_t box_cnt = lv_merge_alias_boxes(fn, may_pairs, may_pair_cnt, boxes);
            bool any_strided_may = false;
            for (uint32_t bm = 0u; bm < box_cnt; ++bm) {
                if (boxes[bm].a.byte_stride > 0 || boxes[bm].b.byte_stride > 0) {
                    any_strided_may = true;
                    break;
                }
            }

            PirType ptr0_ty = pir_type_scalar(PIR_SCALAR_PTR);
            PirOperand diff64 = diff_op;
            if (iv_ty.u.scalar == PIR_SCALAR_I32) {
                diff64 = pir_op_val(lv_emit_un(mod, fn, alias_bid, PIR_OP_ZEXT, i64_ty, i64_ty, diff64, "vg_d64", sline), i64_ty);
            } else {
                uint64_t sz_lim = UINT64_C(1) << (any_strided_may ? 48u : 57u);
                PirValueId c_sz = lv_emit_bin(mod, fn, alias_bid, PIR_OP_CMP_LT_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                              diff64, pir_op_imm_i(sz_lim, false, i64_ty), "vg_sz", sline);
                c_ok = c_sz;
            }
            PirOperand trip64 = diff64;
            if (!is_countdown && iv_step == 2u) {
                PirValueId dp1 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                             diff64, pir_op_imm_i(1u, false, i64_ty), "vg_dp1", sline);
                trip64 = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_SHR, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                pir_op_val(dp1, i64_ty), pir_op_imm_i(1u, false, i64_ty),
                                                "vg_trp", sline), i64_ty);
            }
            PirOperand trips_m1;
            memset(&trips_m1, 0, sizeof(trips_m1));
            bool has_trips_m1 = false;
            PirOperand init64;
            memset(&init64, 0, sizeof(init64));
            if (has_iv_mem_access) {
                init64 = has_sec_iv
                    ? ((sec_ty.u.scalar == PIR_SCALAR_I32)
                        ? pir_op_val(lv_emit_un(mod, fn, alias_bid, PIR_OP_SEXT, i64_ty, i64_ty, sec_init, "vg_i64", sline), i64_ty)
                        : sec_init)
                    : ((iv_ty.u.scalar == PIR_SCALAR_I32)
                        ? pir_op_val(lv_emit_un(mod, fn, alias_bid, is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT, i64_ty, i64_ty, iv_init, "vg_i64", sline), i64_ty)
                        : iv_init);
            }
            PirOperand len_by_sh[5];
            PirOperand init_by_sh[5];
            bool has_len_sh[5]  = { false, false, false, false, false };
            bool has_init_sh[5] = { false, false, false, false, false };
            memset(len_by_sh, 0, sizeof(len_by_sh));
            memset(init_by_sh, 0, sizeof(init_by_sh));
            for (uint32_t m = 0u; m < box_cnt; ++m) {
                uint32_t eb_a = boxes[m].a.elem_bytes;
                uint32_t eb_b = boxes[m].b.elem_bytes;
                uint32_t sh_a = lv_elem_shift(eb_a);
                uint32_t sh_b = lv_elem_shift(eb_b);
                PirOperand len_a, len_b;
                if (boxes[m].a.byte_stride > 0) {
                    if (!has_trips_m1) {
                        trips_m1 = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                          trip64, pir_op_imm_i(1u, false, i64_ty), "vg_tm1", sline), i64_ty);
                        has_trips_m1 = true;
                    }
                    PirValueId ss = lv_emit_bin(mod, fn, alias_bid, PIR_OP_MUL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                trips_m1, pir_op_imm_i((uint64_t)boxes[m].a.byte_stride, false, i64_ty),
                                                "vg_ss", sline);
                    len_a = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                   pir_op_val(ss, i64_ty), pir_op_imm_i((uint64_t)eb_a, false, i64_ty),
                                                   "vg_sl", sline), i64_ty);
                } else {
                    uint32_t span_a = sh_a + ((loop_stride == 2u) ? 1u : 0u);
                    if (!has_len_sh[span_a]) {
                        len_by_sh[span_a] = (span_a > 0u)
                            ? pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                     trip64, pir_op_imm_i((uint64_t)span_a, false, i64_ty), "vg_lb", sline), i64_ty)
                            : trip64;
                        has_len_sh[span_a] = true;
                    }
                    len_a = len_by_sh[span_a];
                    if (boxes[m].extra_a > 0u) {
                        len_a = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                       len_a, pir_op_imm_i(boxes[m].extra_a, false, i64_ty),
                                                       "vg_ba", sline), i64_ty);
                    }
                }
                if (boxes[m].b.byte_stride > 0) {
                    if (!has_trips_m1) {
                        trips_m1 = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                          trip64, pir_op_imm_i(1u, false, i64_ty), "vg_tm1", sline), i64_ty);
                        has_trips_m1 = true;
                    }
                    PirValueId ss = lv_emit_bin(mod, fn, alias_bid, PIR_OP_MUL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                trips_m1, pir_op_imm_i((uint64_t)boxes[m].b.byte_stride, false, i64_ty),
                                                "vg_ss", sline);
                    len_b = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                   pir_op_val(ss, i64_ty), pir_op_imm_i((uint64_t)eb_b, false, i64_ty),
                                                   "vg_sl", sline), i64_ty);
                } else {
                    uint32_t span_b = sh_b + ((loop_stride == 2u) ? 1u : 0u);
                    if (!has_len_sh[span_b]) {
                        len_by_sh[span_b] = (span_b > 0u)
                            ? pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                     trip64, pir_op_imm_i((uint64_t)span_b, false, i64_ty), "vg_lb", sline), i64_ty)
                            : trip64;
                        has_len_sh[span_b] = true;
                    }
                    len_b = len_by_sh[span_b];
                    if (boxes[m].extra_b > 0u) {
                        len_b = pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                       len_b, pir_op_imm_i(boxes[m].extra_b, false, i64_ty),
                                                       "vg_bb", sline), i64_ty);
                    }
                }
                PirOperand base_len_a = (boxes[m].a.byte_stride > 0) ? len_a
                                      : len_by_sh[sh_a + ((loop_stride == 2u) ? 1u : 0u)];
                PirOperand base_len_b = (boxes[m].b.byte_stride > 0) ? len_b
                                      : len_by_sh[sh_b + ((loop_stride == 2u) ? 1u : 0u)];
                PirOperand pa_op = lv_emit_alias_lo_ptr(mod, fn, alias_bid, &boxes[m].a,
                                                        loop_stride, iv_step, eb_a, sh_a,
                                                        init64, init_by_sh, has_init_sh,
                                                        base_len_a, "vg_pa", sline);
                PirOperand pb_op = lv_emit_alias_lo_ptr(mod, fn, alias_bid, &boxes[m].b,
                                                        loop_stride, iv_step, eb_b, sh_b,
                                                        init64, init_by_sh, has_init_sh,
                                                        base_len_b, "vg_pb", sline);
                PirOperand ai = pir_op_val(lv_emit_un(mod, fn, alias_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty, pa_op, "vg_ai", sline), i64_ty);
                PirOperand bi_op = pir_op_val(lv_emit_un(mod, fn, alias_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty, pb_op, "vg_bi", sline), i64_ty);
                PirValueId d1 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, ai, bi_op, "vg_d1", sline);
                PirValueId d2 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, bi_op, ai, "vg_d2", sline);
                PirValueId ok1 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(d1, i64_ty), len_b, "vg_a1", sline);
                PirValueId ok2 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(d2, i64_ty), len_a, "vg_a2", sline);
                PirValueId pair_ok = lv_emit_bin(mod, fn, alias_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(ok1, i8_ty), pir_op_val(ok2, i8_ty), "vg_aa", sline);
                if (boxes[m].allow_equal) {
                    PirValueId eq_v = lv_emit_bin(mod, fn, alias_bid, PIR_OP_CMP_EQ, i64_ty, i8_ty, PIR_FLAG_NONE, ai, bi_op, "vg_eq", sline);
                    pair_ok = lv_emit_bin(mod, fn, alias_bid, PIR_OP_OR, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(pair_ok, i8_ty), pir_op_val(eq_v, i8_ty), "vg_ao", sline);
                }
                c_ok = (c_ok == PIR_INVALID_ID)
                    ? pair_ok
                    : lv_emit_bin(mod, fn, alias_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(c_ok, i8_ty), pir_op_val(pair_ok, i8_ty), "vg_oka", sline);
            }
            for (uint32_t im = 0u; im < inv_may_cnt; ++im) {
                uint32_t eb_s   = inv_may_pairs[im].store_desc.elem_bytes;
                uint32_t sh_s   = lv_elem_shift(eb_s);
                uint32_t span_s = sh_s + ((loop_stride == 2u) ? 1u : 0u);
                if (!has_len_sh[span_s]) {
                    len_by_sh[span_s] = (span_s > 0u)
                        ? pir_op_val(lv_emit_bin(mod, fn, alias_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                 trip64, pir_op_imm_i((uint64_t)span_s, false, i64_ty), "vg_lb", sline), i64_ty)
                        : trip64;
                    has_len_sh[span_s] = true;
                }
                PirOperand pa_op = lv_emit_alias_lo_ptr(mod, fn, alias_bid, &inv_may_pairs[im].store_desc,
                                                        loop_stride, iv_step, eb_s, sh_s,
                                                        init64, init_by_sh, has_init_sh,
                                                        len_by_sh[span_s], "vg_isa", sline);
                PirOperand ai = pir_op_val(lv_emit_un(mod, fn, alias_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty, pa_op, "vg_iai", sline), i64_ty);
                PirOperand ip = lv_materialize_sym_base(mod, fn, alias_bid, inv_may_pairs[im].inv_ptr, ptr0_ty, sline);
                PirOperand bi_op = pir_op_val(lv_emit_un(mod, fn, alias_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty, ip, "vg_ibi", sline), i64_ty);
                PirValueId d1 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, ai, bi_op, "vg_id1", sline);
                PirValueId d2 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, bi_op, ai, "vg_id2", sline);
                PirOperand inv_len = pir_op_imm_i((uint64_t)inv_may_pairs[im].inv_bytes, false, i64_ty);
                PirValueId ok1 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(d1, i64_ty), inv_len, "vg_ia1", sline);
                PirValueId ok2 = lv_emit_bin(mod, fn, alias_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(d2, i64_ty), len_by_sh[span_s], "vg_ia2", sline);
                PirValueId pair_ok = lv_emit_bin(mod, fn, alias_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(ok1, i8_ty), pir_op_val(ok2, i8_ty), "vg_iaa", sline);
                c_ok = (c_ok == PIR_INVALID_ID)
                    ? pair_ok
                    : lv_emit_bin(mod, fn, alias_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE, pir_op_val(c_ok, i8_ty), pir_op_val(pair_ok, i8_ty), "vg_iok", sline);
            }
        }

        PirInst gbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        gbr.operands = pir_alloc_ops(mod, 1u);
        gbr.operands[0] = pir_op_val(c_ok, i8_ty);
        gbr.operand_count = 1u;
        gbr.targets[0].target    = vpre_bid;
        gbr.targets[0].arg_count = 0u;
        gbr.targets[1].target    = hdr_bid;
        gbr.targets[1].args      = pir_alloc_ops(mod, hdr_nparams);
        gbr.targets[1].args[iv_idx] = iv_init;
        if (has_sec_iv) gbr.targets[1].args[sec_idx] = sec_init;
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            gbr.targets[1].args[ptr_ivs[pi].param_idx] = ptr_ivs[pi].init_op;
        }
        for (uint32_t a = 0u; a < n_accs; ++a) {
            gbr.targets[1].args[accs[a].param_idx] = accs[a].acc_init;
        }
        gbr.targets[1].arg_count = hdr_nparams;
        pir_fn_append_inst(fn, &fn->blocks.data[end_guard_bid].insts, gbr);
        }

        /* Preheader: compute vlimit = excl_limit - vlim_sub (ascending) and splat loop-invariant operands. */
        PirValueId vlimit = PIR_INVALID_ID;
        if (!is_countdown) {
            vlimit = pir_fn_new_val(mod, fn, "vlim", iv_ty, vpre_bid, PIR_INVALID_ID, 0u);
            PirInst i_vlim = pir_make_inst(PIR_OP_SUB, iv_ty, sline, 0u);
            i_vlim.flags = PIR_FLAG_NONE;
            i_vlim.operands = pir_alloc_ops(mod, 2u);
            i_vlim.operands[0] = excl_limit;
            i_vlim.operands[1] = pir_op_imm_i(vlim_sub, false, iv_ty);
            i_vlim.operand_count = 2u;
            i_vlim.results[0] = vlimit;
            pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, i_vlim);
        }

        /* Pre-emit splats and vector reduction identities into vpre_bid. */
        SplatEntry splats[64];
        uint32_t nsplats = 0u;
        PirType acc_vtys[LV_MAX_RED_ACCS];
        for (uint32_t a = 0u; a < n_accs; ++a) {
            acc_vtys[a]   = pir_type_vec(vec_type_for_scalar_lane(accs[a].acc_ty.u.scalar, vf));
            accs[a].vinit = lv_emit_red_vinit(mod, fn, vpre_bid, &accs[a], acc_vtys[a], sline);
        }

        /* Vector header: .vhdr(%viv: iv_ty [, %vp0.. [, %va[a][u]..]]):
         * ascending: %vc = cmp_ge_s/u %viv, %vlim; countdown: %vc = cmp_lt_u %viv, step;
         * br %vc, .tail/.hdr, .vbody (false target falls through to .vbody). */
        PirValueId viv = pir_fn_new_val(mod, fn, "viv", iv_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, viv);
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            ptr_ivs[pi].vptr_cur = pir_fn_new_val(mod, fn, "vptr", ptr_ivs[pi].ptr_ty,
                                                  vhdr_bid, PIR_INVALID_ID, 1u + pi);
            PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, ptr_ivs[pi].vptr_cur);
        }
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                accs[a].va_cur[u] = pir_fn_new_val(mod, fn, "va_cur", acc_vtys[a], vhdr_bid,
                                                   PIR_INVALID_ID, 1u + n_ptr_ivs + a * unroll + u);
                PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, accs[a].va_cur[u]);
            }
        }

        PirValueId vcond = pir_fn_new_val(mod, fn, "vcmp", i8_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PirInst i_vcmp = pir_make_inst(
            is_countdown ? PIR_OP_CMP_LT_U : (is_signed ? PIR_OP_CMP_GE_S : PIR_OP_CMP_GE_U),
            iv_ty, sline, 0u);
        i_vcmp.operands = pir_alloc_ops(mod, 2u);
        i_vcmp.operands[0] = pir_op_val(viv, iv_ty);
        i_vcmp.operands[1] = is_countdown
                           ? pir_op_imm_i((uint64_t)step + tail_pad, false, iv_ty)
                           : pir_op_val(vlimit, iv_ty);
        i_vcmp.operand_count = 2u;
        i_vcmp.results[0] = vcond;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, i_vcmp);

        PirInst vbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        vbr.operands = pir_alloc_ops(mod, 1u);
        vbr.operands[0] = pir_op_val(vcond, i8_ty);
        vbr.operand_count = 1u;
        if (elide_tail) {
            /* Exact multiple of step: zero scalar remainder, exit directly to exit_bid. */
            vbr.targets[0].target    = exit_bid;
            vbr.targets[0].arg_count = 0u;
            vbr.targets[0].args      = NULL;
        } else if (is_rotated_1blk) {
            /* Bottom-tested 1-block loop executes its body unconditionally on entry, so reduce
             * any vector accumulators ONCE in vtail and check whether scalar tail elements remain. */
            PirBlockId vtail_bid = pir_fn_new_block(mod, fn, "vtail", sline);
            for (uint32_t a = 0u; a < n_accs; ++a) {
                accs[a].acc_mid = lv_emit_red_epilogue(mod, fn, vtail_bid, &accs[a], acc_vtys[a],
                                                       vf, unroll, sline);
            }
            PirBlockId no_tail_target = exit_bid;
            PirValueId join_ptrs[LV_MAX_PTR_IVS];
            PirValueId join_accs[LV_MAX_RED_ACCS];
            PirValueId join_iv = PIR_INVALID_ID;
            for (uint32_t pi = 0u; pi < LV_MAX_PTR_IVS; ++pi) join_ptrs[pi] = PIR_INVALID_ID;
            for (uint32_t a = 0u; a < LV_MAX_RED_ACCS; ++a)  join_accs[a]  = PIR_INVALID_ID;
            if (has_direct_ptr_ext_use) {
                PirBlockId vjoin_bid = pir_fn_new_block(mod, fn, "vjoin", sline);
                for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                    join_ptrs[pi] = pir_fn_new_val(mod, fn, "vjp", ptr_ivs[pi].ptr_ty,
                                                   vjoin_bid, PIR_INVALID_ID, pi);
                    PIR_VEC_PUSH(&fn->blocks.data[vjoin_bid].params, join_ptrs[pi]);
                }
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    join_accs[a] = pir_fn_new_val(mod, fn, "vja", accs[a].acc_ty,
                                                  vjoin_bid, PIR_INVALID_ID, n_ptr_ivs + a);
                    PIR_VEC_PUSH(&fn->blocks.data[vjoin_bid].params, join_accs[a]);
                }
                join_iv = pir_fn_new_val(mod, fn, "vjiv", iv_ty, vjoin_bid, PIR_INVALID_ID, n_ptr_ivs + n_accs);
                PIR_VEC_PUSH(&fn->blocks.data[vjoin_bid].params, join_iv);
                for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                    lv_replace_external_val_uses(fn, hdr_bid, body_bid, ptr_ivs[pi].next_val, join_ptrs[pi]);
                }
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    lv_replace_external_val_uses(fn, hdr_bid, body_bid, accs[a].acc_next, join_accs[a]);
                }
                lv_replace_external_val_uses(fn, hdr_bid, body_bid, iv_next, join_iv);
                /* Redirect hdr_bid's exit edge to vjoin_bid(ptr_nexts..., acc_nexts..., iv_next). */
                uint32_t j_argc = n_ptr_ivs + n_accs + 1u;
                fn->insts.data[hdr_term_id].targets[hbr_exit_side].target    = vjoin_bid;
                fn->insts.data[hdr_term_id].targets[hbr_exit_side].arg_count = j_argc;
                fn->insts.data[hdr_term_id].targets[hbr_exit_side].args      = pir_alloc_ops(mod, j_argc);
                for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                    fn->insts.data[hdr_term_id].targets[hbr_exit_side].args[pi] =
                        pir_op_val(ptr_ivs[pi].next_val, ptr_ivs[pi].ptr_ty);
                }
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    fn->insts.data[hdr_term_id].targets[hbr_exit_side].args[n_ptr_ivs + a] =
                        pir_op_val(accs[a].acc_next, accs[a].acc_ty);
                }
                fn->insts.data[hdr_term_id].targets[hbr_exit_side].args[n_ptr_ivs + n_accs] =
                    pir_op_val(iv_next, iv_ty);
                /* Emit vjoin_bid -> exit_bid(h_exit_bt with next_val -> join_ptrs, acc_next -> join_accs, iv_next -> join_iv). */
                PirInst jj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
                jj.targets[0].target    = exit_bid;
                jj.targets[0].arg_count = h_exit_bt.arg_count;
                if (h_exit_bt.arg_count > 0u) {
                    jj.targets[0].args = pir_alloc_ops(mod, h_exit_bt.arg_count);
                    for (uint32_t k = 0u; k < h_exit_bt.arg_count; ++k) {
                        PirOperand ea = h_exit_bt.args[k];
                        if (ea.kind == PIR_OPER_VAL) {
                            if (ea.u.val == iv_next) {
                                ea = pir_op_val(join_iv, iv_ty);
                            } else {
                                bool remapped = false;
                                for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                                    if (ea.u.val == ptr_ivs[pi].next_val) {
                                        ea = pir_op_val(join_ptrs[pi], ptr_ivs[pi].ptr_ty);
                                        remapped = true;
                                        break;
                                    }
                                }
                                for (uint32_t a = 0u; a < n_accs && !remapped; ++a) {
                                    if (ea.u.val == accs[a].acc_next) {
                                        ea = pir_op_val(join_accs[a], accs[a].acc_ty);
                                        break;
                                    }
                                }
                            }
                        }
                        jj.targets[0].args[k] = ea;
                    }
                }
                pir_fn_append_inst(fn, &fn->blocks.data[vjoin_bid].insts, jj);
                no_tail_target = vjoin_bid;
            }
            vbr.targets[0].target    = vtail_bid;
            vbr.targets[0].arg_count = 0u;
            PirValueId tcond = pir_fn_new_val(mod, fn, "vtc", i8_ty, vtail_bid, PIR_INVALID_ID, 0u);
            PirInst i_tc = pir_make_inst(
                is_countdown ? PIR_OP_CMP_NE : (is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U),
                iv_ty, sline, 0u);
            i_tc.operands = pir_alloc_ops(mod, 2u);
            i_tc.operands[0] = pir_op_val(viv, iv_ty);
            i_tc.operands[1] = is_countdown ? pir_op_imm_i(0u, false, iv_ty) : excl_limit;
            i_tc.operand_count = 2u;
            i_tc.results[0] = tcond;
            pir_fn_append_inst(fn, &fn->blocks.data[vtail_bid].insts, i_tc);

            PirInst tbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
            tbr.operands = pir_alloc_ops(mod, 1u);
            tbr.operands[0] = pir_op_val(tcond, i8_ty);
            tbr.operand_count = 1u;
            tbr.targets[0].target    = hdr_bid;
            tbr.targets[0].args      = pir_alloc_ops(mod, hdr_nparams);
            tbr.targets[0].args[iv_idx] = pir_op_val(viv, iv_ty);
            for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                tbr.targets[0].args[ptr_ivs[pi].param_idx] =
                    pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty);
            }
            for (uint32_t a = 0u; a < n_accs; ++a) {
                tbr.targets[0].args[accs[a].param_idx] =
                    pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
            }
            tbr.targets[0].arg_count = hdr_nparams;
            tbr.targets[1].target    = no_tail_target;
            if (has_direct_ptr_ext_use) {
                uint32_t j_argc = n_ptr_ivs + n_accs + 1u;
                tbr.targets[1].arg_count = j_argc;
                tbr.targets[1].args      = pir_alloc_ops(mod, j_argc);
                for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                    tbr.targets[1].args[pi] = pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty);
                }
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    tbr.targets[1].args[n_ptr_ivs + a] = pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
                }
                tbr.targets[1].args[n_ptr_ivs + n_accs] = pir_op_val(viv, iv_ty);
            } else if (h_exit_bt.arg_count > 0u) {
                tbr.targets[1].arg_count = h_exit_bt.arg_count;
                tbr.targets[1].args      = pir_alloc_ops(mod, h_exit_bt.arg_count);
                for (uint32_t k = 0u; k < h_exit_bt.arg_count; ++k) {
                    PirOperand ea = h_exit_bt.args[k];
                    if (ea.kind == PIR_OPER_VAL) {
                        if (ea.u.val == iv_next) {
                            ea = pir_op_val(viv, iv_ty);
                        } else {
                            bool remapped = false;
                            for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                                if (ea.u.val == ptr_ivs[pi].next_val) {
                                    ea = pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty);
                                    remapped = true;
                                    break;
                                }
                            }
                            for (uint32_t a = 0u; a < n_accs && !remapped; ++a) {
                                if (ea.u.val == accs[a].acc_next) {
                                    ea = pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
                                    break;
                                }
                            }
                        }
                    }
                    tbr.targets[1].args[k] = ea;
                }
            } else {
                tbr.targets[1].arg_count = 0u;
            }
            pir_fn_append_inst(fn, &fn->blocks.data[vtail_bid].insts, tbr);
        } else if (n_accs > 0u) {
            /* Single horizontal reduction in epilogue vtail block before entering scalar tail. */
            PirBlockId vtail_bid = pir_fn_new_block(mod, fn, "vtail", sline);
            vbr.targets[0].target    = vtail_bid;
            vbr.targets[0].arg_count = 0u;
            for (uint32_t a = 0u; a < n_accs; ++a) {
                accs[a].acc_mid = lv_emit_red_epilogue(mod, fn, vtail_bid, &accs[a], acc_vtys[a],
                                                       vf, unroll, sline);
            }
            PirInst tj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
            tj.targets[0].target       = hdr_bid;
            tj.targets[0].args         = pir_alloc_ops(mod, hdr_nparams);
            tj.targets[0].args[iv_idx] = pir_op_val(viv, iv_ty);
            for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                tj.targets[0].args[ptr_ivs[pi].param_idx] =
                    pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty);
            }
            for (uint32_t a = 0u; a < n_accs; ++a) {
                tj.targets[0].args[accs[a].param_idx] =
                    pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
            }
            tj.targets[0].arg_count    = hdr_nparams;
            pir_fn_append_inst(fn, &fn->blocks.data[vtail_bid].insts, tj);
        } else if (has_sec_iv) {
            /* Compute secondary IV tail value = sec_init + (sec_ty)viv before falling into scalar hdr. */
            PirBlockId vtail_bid = pir_fn_new_block(mod, fn, "vtail", sline);
            vbr.targets[0].target    = vtail_bid;
            vbr.targets[0].arg_count = 0u;
            PirOperand viv_s = pir_op_val(viv, iv_ty);
            if (sec_ty.u.scalar == PIR_SCALAR_I32 && iv_ty.u.scalar == PIR_SCALAR_I64) {
                viv_s = pir_op_val(lv_emit_un(mod, fn, vtail_bid, PIR_OP_TRUNC, sec_ty, sec_ty, viv_s, "vts", sline), sec_ty);
            } else if (sec_ty.u.scalar == PIR_SCALAR_I64 && iv_ty.u.scalar == PIR_SCALAR_I32) {
                viv_s = pir_op_val(lv_emit_un(mod, fn, vtail_bid, is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT, sec_ty, sec_ty, viv_s, "vts", sline), sec_ty);
            }
            PirValueId sec_tail = lv_emit_bin(mod, fn, vtail_bid, PIR_OP_ADD, sec_ty, sec_ty, PIR_FLAG_NONE,
                                              sec_init, viv_s, "vtsec", sline);
            PirInst tj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
            tj.targets[0].target        = hdr_bid;
            tj.targets[0].args          = pir_alloc_ops(mod, 2u);
            tj.targets[0].args[iv_idx]  = pir_op_val(viv, iv_ty);
            tj.targets[0].args[sec_idx] = pir_op_val(sec_tail, sec_ty);
            tj.targets[0].arg_count     = 2u;
            pir_fn_append_inst(fn, &fn->blocks.data[vtail_bid].insts, tj);
        } else {
            vbr.targets[0].target       = hdr_bid;
            vbr.targets[0].args         = pir_alloc_ops(mod, hdr_nparams);
            vbr.targets[0].args[iv_idx] = pir_op_val(viv, iv_ty);
            for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                vbr.targets[0].args[ptr_ivs[pi].param_idx] =
                    pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty);
            }
            vbr.targets[0].arg_count    = hdr_nparams;
        }
        vbr.targets[1].target    = vbody_bid;
        vbr.targets[1].arg_count = 0u;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, vbr);

        /* Vector body: compute byte offset = (i64)viv << shift_amt (only if any IV-indexed access). */
        PirValueId viv64 = viv;
        if (has_iv_mem_access && iv_ty.u.scalar == PIR_SCALAR_I32) {
            viv64 = pir_fn_new_val(mod, fn, "viv64", i64_ty, vbody_bid, PIR_INVALID_ID, 0u);
            PirInst ext = pir_make_inst(is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT, i64_ty, sline, 0u);
            ext.operands = pir_alloc_ops(mod, 1u);
            ext.operands[0] = pir_op_val(viv, iv_ty);
            ext.operand_count = 1u;
            ext.results[0] = viv64;
            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ext);
        }

        /* Lazily cache byte offset `viv64 << voff_shift`, negated byte offset (for reverse
         * accesses), and secondary IV byte offset per shift. */
        PirValueId voff_by_sh[5]     = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
        PirValueId voff_neg_by_sh[5] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
        voff_by_sh[0] = viv64;
        PirOperand sec0_64;
        memset(&sec0_64, 0, sizeof(sec0_64));
        PirOperand sec_boff_by_sh[5];
        bool has_sec_boff[5] = { false, false, false, false, false };
        memset(sec_boff_by_sh, 0, sizeof(sec_boff_by_sh));
        if (has_sec_iv) {
            sec0_64 = (sec_ty.u.scalar == PIR_SCALAR_I32)
                ? pir_op_val(lv_emit_un(mod, fn, vpre_bid, PIR_OP_SEXT, i64_ty, i64_ty, sec_init, "vs64", sline), i64_ty)
                : sec_init;
            sec_boff_by_sh[0] = sec0_64;
            has_sec_boff[0]   = true;
        }

        /* Cache `(base + row_off*eb) + voff` once per unique (base, row_off, elem_bytes) tuple,
         * folding per-access `delta*eb + u*(vf*eb)` into a single immediate ptr_add
         * so large stencils reuse base pointers without spilling! */
        MemAccessDesc *uniq_bases = (MemAccessDesc *)calloc(nb, sizeof(MemAccessDesc));
        PirValueId    *base_ptrs  = (PirValueId *)calloc(nb, sizeof(PirValueId));
        PirType       *base_ptr_tys = (PirType *)calloc(nb, sizeof(PirType));
        PirInstId     *body_iids  = (PirInstId *)malloc(nb * sizeof(PirInstId));
        if (!uniq_bases || !base_ptrs || !base_ptr_tys || !body_iids) abort();
        uint32_t nuniq_bases = 0u;

        /* Snapshot body instruction IDs (vectorizing appends new insts to fn->insts). */
        for (uint32_t j = 0u; j < nb; ++j) body_iids[j] = fn->blocks.data[body_bid].insts.data[j];

        uint32_t orig_nvals = fn->values.len;
        PirValueId *inv_map  = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
        PirValueId *vmap_i8  = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
        PirValueId *vmap_i16 = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
        if (!inv_map || !vmap_i8 || !vmap_i16) abort();
        for (uint32_t v = 0u; v < orig_nvals; ++v) {
            inv_map[v]  = PIR_INVALID_ID;
            vmap_i8[v]  = PIR_INVALID_ID;
            vmap_i16[v] = PIR_INVALID_ID;
        }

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
        PirValueId *i8_as_i32[2] = { NULL, NULL };
        for (uint32_t u = 0u; u < unroll; ++u) {
            vmap[u] = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
            if (!vmap[u]) abort();
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[u][v] = PIR_INVALID_ID;
        }
        if (split_i8_128) {
            for (uint32_t u = 0u; u < 2u; ++u) {
                i8_as_i32[u] = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
                if (!i8_as_i32[u]) abort();
                for (uint32_t v = 0u; v < orig_nvals; ++v) i8_as_i32[u][v] = PIR_INVALID_ID;
            }
        }

        /* Cache `viv64 * byte_stride` and `base + viv64 * byte_stride` for strided loads. */
        int64_t    strided_off_key[16];
        PirValueId strided_off_val[16];
        uint32_t   n_strided_offs = 0u;
        PirOperand strided_bp_base[16];
        int64_t    strided_bp_stride[16];
        PirValueId strided_bp_val[16];
        PirType    strided_bp_ty[16];
        uint32_t   n_strided_bps = 0u;

        PirType v8i8_ty  = pir_type_vec(PIR_VEC_V8I8);
        PirType v8i16_ty = pir_type_vec(PIR_VEC_V8I16);
        PirType v4i16_ty = pir_type_vec(PIR_VEC_V4I16);

        /* Interleave unrolled streams across each operation (j outer, u inner) so independent
         * SIMD lanes execute in parallel on out-of-order vector pipes without false reg reuse. */
        for (uint32_t j = 0u; j < nb; ++j) {
            if (!binfo[j].is_vec_op) continue;
            PirInst orig = fn->insts.data[body_iids[j]];

            if (orig.op == PIR_OP_LOAD || orig.op == PIR_OP_STORE) {
                /* Constant non-unit stride load: emit standard PIR splat+insert gather
                 * (fused into native RVV vlse*.v by rv64_isel.c, legal on all SIMD backends). */
                if (orig.op == PIR_OP_LOAD && binfo[j].mem_byte_stride > 0) {
                    int64_t bstride = binfo[j].mem_byte_stride;
                    int64_t bdelta  = binfo[j].mem_delta;
                    uint32_t eb     = binfo[j].mem_elem_bytes;
                    PirType el_ty   = orig.ty;
                    uint32_t s_align = pir_clamp_vec_align(orig.align, eb);

                    PirValueId sbp = PIR_INVALID_ID;
                    PirType sbptr_ty = base_ptr_type_of(mod, fn, binfo[j].mem_base);
                    if (binfo[j].mem_ptr_iv_plus1 > 0u) {
                        uint32_t pi = (uint32_t)(binfo[j].mem_ptr_iv_plus1 - 1u);
                        sbp      = ptr_ivs[pi].vptr_cur;
                        sbptr_ty = ptr_ivs[pi].ptr_ty;
                    } else {
                        PirValueId soff = PIR_INVALID_ID;
                        for (uint32_t si = 0u; si < n_strided_offs; ++si) {
                            if (strided_off_key[si] == bstride) { soff = strided_off_val[si]; break; }
                        }
                        if (soff == PIR_INVALID_ID) {
                            soff = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_MUL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                               pir_op_val(viv64, i64_ty),
                                               pir_op_imm_i((uint64_t)bstride, false, i64_ty),
                                               "vsoff", sline);
                            if (n_strided_offs < 16u) {
                                strided_off_key[n_strided_offs] = bstride;
                                strided_off_val[n_strided_offs] = soff;
                                n_strided_offs++;
                            }
                        }
                        for (uint32_t bi = 0u; bi < n_strided_bps; ++bi) {
                            if (strided_bp_stride[bi] == bstride &&
                                op_same_base(strided_bp_base[bi], binfo[j].mem_base)) {
                                sbp = strided_bp_val[bi];
                                sbptr_ty = strided_bp_ty[bi];
                                break;
                            }
                        }
                        if (sbp == PIR_INVALID_ID) {
                            PirOperand b_mat = lv_materialize_sym_base(mod, fn, vpre_bid,
                                                                       binfo[j].mem_base, sbptr_ty, sline);
                            sbp = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, sbptr_ty,
                                              PIR_FLAG_NONE, b_mat, pir_op_val(soff, i64_ty),
                                              "vsbp", orig.src_line);
                            if (n_strided_bps < 16u) {
                                strided_bp_base[n_strided_bps]   = binfo[j].mem_base;
                                strided_bp_stride[n_strided_bps] = bstride;
                                strided_bp_val[n_strided_bps]    = sbp;
                                strided_bp_ty[n_strided_bps]     = sbptr_ty;
                                n_strided_bps++;
                            }
                        }
                    }

                    uint32_t nchunks = (split_i8_128 && eb == 1u) ? 1u : unroll;
                    uint32_t clanes  = (split_i8_128 && eb == 1u) ? 8u : vf;
                    PirType  cvty    = (split_i8_128 && eb == 1u)
                                     ? v8i8_ty
                                     : pir_type_vec(vec_type_for_scalar_lane(orig.ty.u.scalar, vf));
                    for (uint32_t u = 0u; u < nchunks; ++u) {
                        PirValueId cur_v = PIR_INVALID_ID;
                        for (uint32_t ln = 0u; ln < clanes; ++ln) {
                            int64_t lane_off = bdelta + (int64_t)(u * clanes + ln) * bstride;
                            PirValueId lp = sbp;
                            if (lane_off != 0) {
                                lp = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, sbptr_ty,
                                                 PIR_FLAG_NONE, pir_op_val(sbp, sbptr_ty),
                                                 pir_op_imm_i(lane_off < 0 ? (UINT64_C(0) - (uint64_t)lane_off)
                                                                           : (uint64_t)lane_off,
                                                              lane_off < 0, i64_ty),
                                                 "vslp", orig.src_line);
                            }
                            PirValueId ev = pir_fn_new_val(mod, fn, "vsle", el_ty, vbody_bid, PIR_INVALID_ID, 0u);
                            PirInst sld = pir_make_inst(PIR_OP_LOAD, el_ty, orig.src_line, orig.loc_idx);
                            sld.align = s_align;
                            sld.operands = pir_alloc_ops(mod, 1u);
                            sld.operands[0] = pir_op_val(lp, sbptr_ty);
                            sld.operand_count = 1u;
                            sld.results[0] = ev;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, sld);
                            if (ln == 0u) {
                                cur_v = lv_emit_un(mod, fn, vbody_bid, PIR_OP_SPLAT, cvty, cvty,
                                                   pir_op_val(ev, el_ty), "vsl0", orig.src_line);
                            } else {
                                PirValueId nv = pir_fn_new_val(mod, fn, "vsli", cvty, vbody_bid, PIR_INVALID_ID, 0u);
                                PirInst ins_v = pir_make_inst(PIR_OP_INSERT, cvty, orig.src_line, orig.loc_idx);
                                ins_v.imm_u64 = (uint64_t)ln;
                                ins_v.operands = pir_alloc_ops(mod, 2u);
                                ins_v.operands[0] = pir_op_val(cur_v, cvty);
                                ins_v.operands[1] = pir_op_val(ev, el_ty);
                                ins_v.operand_count = 2u;
                                ins_v.results[0] = nv;
                                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ins_v);
                                cur_v = nv;
                            }
                        }
                        if (split_i8_128 && eb == 1u) vmap_i8[orig.results[0]] = cur_v;
                        else                          vmap[u][orig.results[0]] = cur_v;
                    }
                    continue;
                }
                /* For stride-2 pairs: emit paired load at min(j_lo, j_hi) so both results are
                 * ready before either use, and paired store at max(j_lo, j_hi) after both values
                 * are defined. Unpaired stride-2 loads (is_s2_single) emit directly. */
                if (loop_stride == 2u && !binfo[j].is_s2_single) {
                    if (orig.op == PIR_OP_LOAD && j > binfo[j].pair_other) continue;
                    if (orig.op == PIR_OP_STORE && j < binfo[j].pair_other) continue;
                }
                uint32_t eb = binfo[j].mem_elem_bytes;
                PirValueId base_bp = PIR_INVALID_ID;
                PirType    bptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
                if (binfo[j].mem_ptr_iv_plus1 > 0u) {
                    uint32_t pi = (uint32_t)(binfo[j].mem_ptr_iv_plus1 - 1u);
                    base_bp = ptr_ivs[pi].vptr_cur;
                    bptr_ty = ptr_ivs[pi].ptr_ty;
                    if (binfo[j].has_row_off) {
                        PirOperand rb = binfo[j].mem_row_off;
                        if (rb.kind == PIR_OPER_VAL && rb.u.val < orig_nvals &&
                            inv_map[rb.u.val] != PIR_INVALID_ID) {
                            rb.u.val = inv_map[rb.u.val];
                        }
                        PirType rbt = lv_op_type(fn, rb);
                        if (rbt.kind == PIR_TYPE_SCALAR && rbt.u.scalar == PIR_SCALAR_I32) {
                            rb = pir_op_val(lv_emit_un(mod, fn, vpre_bid, PIR_OP_SEXT, i64_ty, i64_ty,
                                                       rb, "vr64", sline), i64_ty);
                        }
                        if (binfo[j].row_neg) {
                            rb = pir_op_val(lv_emit_bin(mod, fn, vpre_bid, PIR_OP_SUB, i64_ty, i64_ty,
                                                        PIR_FLAG_NONE, pir_op_imm_i(0u, false, i64_ty),
                                                        rb, "vrn", sline), i64_ty);
                        }
                        base_bp = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                              PIR_FLAG_NONE, pir_op_val(base_bp, bptr_ty), rb,
                                              "vpbp", orig.src_line);
                    }
                } else {
                    uint32_t sh = lv_elem_shift(eb);
                    uint32_t voff_sh = sh + ((loop_stride == 2u && iv_step == 1u) ? 1u : 0u);
                    if (voff_by_sh[voff_sh] == PIR_INVALID_ID) {
                        voff_by_sh[voff_sh] = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_SHL, i64_ty, i64_ty,
                                                          PIR_FLAG_NONE, pir_op_val(viv64, i64_ty),
                                                          pir_op_imm_i((uint64_t)voff_sh, false, i64_ty),
                                                          "voff", sline);
                    }
                    if (binfo[j].is_rev && voff_neg_by_sh[voff_sh] == PIR_INVALID_ID) {
                        voff_neg_by_sh[voff_sh] = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_SUB, i64_ty, i64_ty,
                                                              PIR_FLAG_NONE, pir_op_imm_i(0u, false, i64_ty),
                                                              pir_op_val(voff_by_sh[voff_sh], i64_ty),
                                                              "voffn", sline);
                    }
                    if (has_sec_iv && !has_sec_boff[voff_sh]) {
                        sec_boff_by_sh[voff_sh] = pir_op_val(
                            lv_emit_bin(mod, fn, vpre_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                        sec0_64, pir_op_imm_i((uint64_t)voff_sh, false, i64_ty),
                                        "vsb", sline), i64_ty);
                        has_sec_boff[voff_sh] = true;
                    }
                    /* Compute adj_base +/- voff once per unique (base, row_off, row_shift, eb, is_rev) tuple */
                    MemAccessDesc cur_desc;
                    memset(&cur_desc, 0, sizeof(cur_desc));
                    cur_desc.base         = binfo[j].mem_base;
                    cur_desc.row_off      = binfo[j].mem_row_off;
                    cur_desc.has_row_off  = binfo[j].has_row_off;
                    cur_desc.row_neg      = binfo[j].row_neg;
                    cur_desc.row_is_bytes = binfo[j].row_is_bytes;
                    cur_desc.row_off2     = binfo[j].mem_row_off2;
                    cur_desc.has_row_off2 = binfo[j].has_row_off2;
                    cur_desc.row_neg2     = binfo[j].row_neg2;
                    cur_desc.row_shift    = binfo[j].row_shift;
                    cur_desc.is_rev       = binfo[j].is_rev;
                    cur_desc.elem_bytes   = eb;
                    cur_desc.delta        = 0;
                    uint32_t bi = nuniq_bases;
                    for (uint32_t k = 0u; k < nuniq_bases; ++k) {
                        if (mem_desc_eq(&uniq_bases[k], &cur_desc)) {
                            bi = k; break;
                        }
                    }
                    if (bi == nuniq_bases) {
                        bptr_ty = base_ptr_type_of(mod, fn, cur_desc.base);
                        PirOperand eff_base = emit_vec_eff_base(mod, fn, vpre_bid, &cur_desc,
                                                                eb, sh, sline);
                        if (has_sec_iv) {
                            PirOperand sboff = sec_boff_by_sh[voff_sh];
                            if (cur_desc.is_rev) {
                                sboff = pir_op_val(lv_emit_bin(mod, fn, vpre_bid, PIR_OP_SUB, i64_ty, i64_ty,
                                                               PIR_FLAG_NONE, pir_op_imm_i(0u, false, i64_ty),
                                                               sboff, "vsbn", sline), i64_ty);
                            }
                            eff_base = pir_op_val(lv_emit_bin(mod, fn, vpre_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                                              PIR_FLAG_NONE, eff_base, sboff, "vsbp", sline), bptr_ty);
                        }
                        PirValueId bp = pir_fn_new_val(mod, fn, "vbp", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                        /* Never fabricate [inbounds]: base may have been pre-shifted out of bounds
                         * (e.g. negative mem_delta or caller-provided pre-shifted base + positive offset). */
                        pa.flags = PIR_FLAG_NONE;
                        pa.operands = pir_alloc_ops(mod, 2u);
                        pa.operands[0] = eff_base;
                        pa.operands[1] = pir_op_val(cur_desc.is_rev ? voff_neg_by_sh[voff_sh]
                                                                    : voff_by_sh[voff_sh], i64_ty);
                        pa.operand_count = 2u;
                        pa.results[0] = bp;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, pa);
                        uniq_bases[bi]   = cur_desc;
                        base_ptrs[bi]    = bp;
                        base_ptr_tys[bi] = bptr_ty;
                        nuniq_bases++;
                    }
                    base_bp = base_ptrs[bi];
                    bptr_ty = base_ptr_tys[bi];
                }

                /* Scalar align == 0 means scalar natural alignment (eb), never 16-byte
                 * vector alignment; scalar align > eb also cannot hold across adjacent
                 * unit-stride elements without runtime peeling, so clamp to eb. */
                uint32_t vec_align = pir_clamp_vec_align(orig.align, eb);

                if (split_i8_128 && eb == 1u) {
                    bool acc_rev = binfo[j].is_rev;
                    PirValueId mem_ptr = base_bp;
                    int64_t delta_bytes = acc_rev ? (binfo[j].mem_delta - 7) : binfo[j].mem_delta;
                    if (delta_bytes != 0) {
                        mem_ptr = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                              PIR_FLAG_NONE, pir_op_val(mem_ptr, bptr_ty),
                                              pir_op_imm_i(delta_bytes < 0 ? (UINT64_C(0) - (uint64_t)delta_bytes)
                                                                           : (uint64_t)delta_bytes,
                                                           delta_bytes < 0, i64_ty),
                                              "vbp", orig.src_line);
                    }
                    if (orig.op == PIR_OP_LOAD) {
                        PirValueId rv = pir_fn_new_val(mod, fn, "vld8", v8i8_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, v8i8_ty, orig.src_line, orig.loc_idx);
                        ld.align = vec_align;
                        ld.operands = pir_alloc_ops(mod, 1u);
                        ld.operands[0] = pir_op_val(mem_ptr, bptr_ty);
                        ld.operand_count = 1u;
                        ld.results[0] = rv;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld);
                        if (rev_lanes && acc_rev) {
                            rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, v8i8_ty, rv, 8u,
                                                     "vrev8", orig.src_line, orig.loc_idx);
                        }
                        vmap_i8[orig.results[0]] = rv;
                    } else {
                        PirOperand sv = orig.operands[0];
                        PirValueId vsv = PIR_INVALID_ID;
                        bool is_splat_sv = false;
                        if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && vmap_i8[sv.u.val] != PIR_INVALID_ID) {
                            vsv = vmap_i8[sv.u.val];
                        } else {
                            if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && inv_map[sv.u.val] != PIR_INVALID_ID) {
                                sv.u.val = inv_map[sv.u.val];
                            }
                            vsv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sv, v8i8_ty, sline);
                            is_splat_sv = true;
                        }
                        if (rev_lanes && acc_rev && !is_splat_sv) {
                            vsv = lv_emit_shuffle_rev(mod, fn, vbody_bid, v8i8_ty, vsv, 8u,
                                                      "vrev8", orig.src_line, orig.loc_idx);
                        }
                        PirInst st = pir_make_inst(PIR_OP_STORE, v8i8_ty, orig.src_line, orig.loc_idx);
                        st.align = vec_align;
                        st.operands = pir_alloc_ops(mod, 2u);
                        st.operands[0] = pir_op_val(vsv, v8i8_ty);
                        st.operands[1] = pir_op_val(mem_ptr, bptr_ty);
                        st.operand_count = 2u;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, st);
                    }
                    continue;
                }

                if (split_i16_128 && eb == 2u) {
                    if (loop_stride == 2u && binfo[j].is_s2_single) {
                        bool acc_rev = binfo[j].is_rev;
                        int64_t delta_bytes = binfo[j].mem_delta * 2;
                        int64_t off0 = acc_rev ? (delta_bytes - 14) : delta_bytes;
                        int64_t off1 = off0 + 8;
                        PirValueId p0 = base_bp;
                        if (off0 != 0) {
                            p0 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                             PIR_FLAG_NONE, pir_op_val(p0, bptr_ty),
                                             pir_op_imm_i(off0 < 0 ? (UINT64_C(0) - (uint64_t)off0) : (uint64_t)off0,
                                                          off0 < 0, i64_ty),
                                             "vbp", orig.src_line);
                        }
                        PirValueId p1 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                                    PIR_FLAG_NONE, pir_op_val(base_bp, bptr_ty),
                                                    pir_op_imm_i(off1 < 0 ? (UINT64_C(0) - (uint64_t)off1) : (uint64_t)off1,
                                                                 off1 < 0, i64_ty),
                                                    "vbp", orig.src_line);
                        PirValueId v0 = pir_fn_new_val(mod, fn, "vld16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst ld0 = pir_make_inst(PIR_OP_LOAD, v4i16_ty, orig.src_line, orig.loc_idx);
                        ld0.align = vec_align; ld0.operands = pir_alloc_ops(mod, 1u);
                        ld0.operands[0] = pir_op_val(p0, bptr_ty); ld0.operand_count = 1u; ld0.results[0] = v0;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld0);

                        PirValueId v1 = pir_fn_new_val(mod, fn, "vld16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst ld1 = pir_make_inst(PIR_OP_LOAD, v4i16_ty, orig.src_line, orig.loc_idx);
                        ld1.align = vec_align; ld1.operands = pir_alloc_ops(mod, 1u);
                        ld1.operands[0] = pir_op_val(p1, bptr_ty); ld1.operand_count = 1u; ld1.results[0] = v1;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld1);

                        PirValueId rv = lv_emit_shuffle(mod, fn, vbody_bid, v4i16_ty, v0, v1,
                                                        4u, acc_rev ? 1u : 0u, acc_rev ? "vuzp2" : "vuzp1",
                                                        orig.src_line, orig.loc_idx);
                        if (rev_lanes && acc_rev) {
                            rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, rv, 4u,
                                                     "vrev16", orig.src_line, orig.loc_idx);
                        }
                        vmap_i16[orig.results[0]] = rv;
                    } else if (loop_stride == 2u) {
                        uint32_t j_lo = binfo[j].pair_is_hi ? binfo[j].pair_other : j;
                        uint32_t j_hi = binfo[j].pair_is_hi ? j : binfo[j].pair_other;
                        PirInst orig_lo = fn->insts.data[body_iids[j_lo]];
                        PirInst orig_hi = fn->insts.data[body_iids[j_hi]];
                        bool acc_rev = binfo[j_lo].is_rev;
                        int64_t delta_bytes = binfo[j_lo].mem_delta * 2;
                        uint32_t pair_align = pir_clamp_vec_align(orig_lo.align, 2u);
                        int64_t off0 = acc_rev ? (delta_bytes - 12) : delta_bytes;
                        int64_t off1 = off0 + 8;
                        PirValueId p0 = base_bp;
                        if (off0 != 0) {
                            p0 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                             PIR_FLAG_NONE, pir_op_val(p0, bptr_ty),
                                             pir_op_imm_i(off0 < 0 ? (UINT64_C(0) - (uint64_t)off0) : (uint64_t)off0,
                                                          off0 < 0, i64_ty),
                                             "vbp", orig.src_line);
                        }
                        PirValueId p1 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                                    PIR_FLAG_NONE, pir_op_val(base_bp, bptr_ty),
                                                    pir_op_imm_i(off1 < 0 ? (UINT64_C(0) - (uint64_t)off1) : (uint64_t)off1,
                                                                 off1 < 0, i64_ty),
                                                    "vbp", orig.src_line);
                        if (orig.op == PIR_OP_LOAD) {
                            PirValueId v0 = pir_fn_new_val(mod, fn, "vld16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                            PirInst ld0 = pir_make_inst(PIR_OP_LOAD, v4i16_ty, orig_lo.src_line, orig_lo.loc_idx);
                            ld0.align = pair_align; ld0.operands = pir_alloc_ops(mod, 1u);
                            ld0.operands[0] = pir_op_val(p0, bptr_ty); ld0.operand_count = 1u; ld0.results[0] = v0;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld0);

                            PirValueId v1 = pir_fn_new_val(mod, fn, "vld16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                            PirInst ld1 = pir_make_inst(PIR_OP_LOAD, v4i16_ty, orig_hi.src_line, orig_hi.loc_idx);
                            ld1.align = pair_align; ld1.operands = pir_alloc_ops(mod, 1u);
                            ld1.operands[0] = pir_op_val(p1, bptr_ty); ld1.operand_count = 1u; ld1.results[0] = v1;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld1);

                            PirValueId u0 = lv_emit_shuffle(mod, fn, vbody_bid, v4i16_ty, v0, v1,
                                                            4u, 0u, "vuzp1", orig_lo.src_line, orig_lo.loc_idx);
                            PirValueId u1 = lv_emit_shuffle(mod, fn, vbody_bid, v4i16_ty, v0, v1,
                                                            4u, 1u, "vuzp2", orig_hi.src_line, orig_hi.loc_idx);
                            if (rev_lanes && acc_rev) {
                                u0 = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, u0, 4u,
                                                         "vrev16", orig_lo.src_line, orig_lo.loc_idx);
                                u1 = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, u1, 4u,
                                                         "vrev16", orig_hi.src_line, orig_hi.loc_idx);
                            }
                            vmap_i16[orig_lo.results[0]] = u0;
                            vmap_i16[orig_hi.results[0]] = u1;
                        } else {
                            PirOperand sv_lo = orig_lo.operands[0];
                            PirOperand sv_hi = orig_hi.operands[0];
                            PirValueId vlo_in = PIR_INVALID_ID, vhi_in = PIR_INVALID_ID;
                            if (sv_lo.kind == PIR_OPER_VAL && sv_lo.u.val < orig_nvals && vmap_i16[sv_lo.u.val] != PIR_INVALID_ID) {
                                vlo_in = vmap_i16[sv_lo.u.val];
                            } else {
                                if (sv_lo.kind == PIR_OPER_VAL && sv_lo.u.val < orig_nvals && inv_map[sv_lo.u.val] != PIR_INVALID_ID) {
                                    sv_lo.u.val = inv_map[sv_lo.u.val];
                                }
                                vlo_in = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sv_lo, v4i16_ty, sline);
                            }
                            if (sv_hi.kind == PIR_OPER_VAL && sv_hi.u.val < orig_nvals && vmap_i16[sv_hi.u.val] != PIR_INVALID_ID) {
                                vhi_in = vmap_i16[sv_hi.u.val];
                            } else {
                                if (sv_hi.kind == PIR_OPER_VAL && sv_hi.u.val < orig_nvals && inv_map[sv_hi.u.val] != PIR_INVALID_ID) {
                                    sv_hi.u.val = inv_map[sv_hi.u.val];
                                }
                                vhi_in = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sv_hi, v4i16_ty, sline);
                            }
                            if (rev_lanes && acc_rev) {
                                vlo_in = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, vlo_in, 4u,
                                                             "vrev16", orig_lo.src_line, orig_lo.loc_idx);
                                vhi_in = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, vhi_in, 4u,
                                                             "vrev16", orig_hi.src_line, orig_hi.loc_idx);
                            }
                            PirValueId z0 = lv_emit_shuffle(mod, fn, vbody_bid, v4i16_ty, vlo_in, vhi_in,
                                                            4u, 2u, "vzip1", orig_lo.src_line, orig_lo.loc_idx);
                            PirValueId z1 = lv_emit_shuffle(mod, fn, vbody_bid, v4i16_ty, vlo_in, vhi_in,
                                                            4u, 3u, "vzip2", orig_hi.src_line, orig_hi.loc_idx);
                            PirInst st0 = pir_make_inst(PIR_OP_STORE, v4i16_ty, orig_lo.src_line, orig_lo.loc_idx);
                            st0.align = pair_align; st0.operands = pir_alloc_ops(mod, 2u);
                            st0.operands[0] = pir_op_val(z0, v4i16_ty); st0.operands[1] = pir_op_val(p0, bptr_ty);
                            st0.operand_count = 2u;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, st0);

                            PirInst st1 = pir_make_inst(PIR_OP_STORE, v4i16_ty, orig_hi.src_line, orig_hi.loc_idx);
                            st1.align = pair_align; st1.operands = pir_alloc_ops(mod, 2u);
                            st1.operands[0] = pir_op_val(z1, v4i16_ty); st1.operands[1] = pir_op_val(p1, bptr_ty);
                            st1.operand_count = 2u;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, st1);
                        }
                    } else {
                        bool acc_rev = binfo[j].is_rev;
                        PirValueId mem_ptr = base_bp;
                        int64_t delta_bytes = binfo[j].mem_delta * 2 - (acc_rev ? 6 : 0);
                        if (delta_bytes != 0) {
                            mem_ptr = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                                  PIR_FLAG_NONE, pir_op_val(mem_ptr, bptr_ty),
                                                  pir_op_imm_i(delta_bytes < 0 ? (UINT64_C(0) - (uint64_t)delta_bytes)
                                                                               : (uint64_t)delta_bytes,
                                                               delta_bytes < 0, i64_ty),
                                                  "vbp", orig.src_line);
                        }
                        if (orig.op == PIR_OP_LOAD) {
                            PirValueId rv = pir_fn_new_val(mod, fn, "vld16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                            PirInst ld = pir_make_inst(PIR_OP_LOAD, v4i16_ty, orig.src_line, orig.loc_idx);
                            ld.align = vec_align; ld.operands = pir_alloc_ops(mod, 1u);
                            ld.operands[0] = pir_op_val(mem_ptr, bptr_ty); ld.operand_count = 1u; ld.results[0] = rv;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld);
                            if (rev_lanes && acc_rev) {
                                rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, rv, 4u,
                                                         "vrev16", orig.src_line, orig.loc_idx);
                            }
                            vmap_i16[orig.results[0]] = rv;
                        } else {
                            PirOperand sv = orig.operands[0];
                            PirValueId vsv = PIR_INVALID_ID;
                            bool is_splat_sv = false;
                            if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && vmap_i16[sv.u.val] != PIR_INVALID_ID) {
                                vsv = vmap_i16[sv.u.val];
                            } else {
                                if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && inv_map[sv.u.val] != PIR_INVALID_ID) {
                                    sv.u.val = inv_map[sv.u.val];
                                }
                                vsv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sv, v4i16_ty, sline);
                                is_splat_sv = true;
                            }
                            if (rev_lanes && acc_rev && !is_splat_sv) {
                                vsv = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, vsv, 4u,
                                                          "vrev16", orig.src_line, orig.loc_idx);
                            }
                            PirInst st = pir_make_inst(PIR_OP_STORE, v4i16_ty, orig.src_line, orig.loc_idx);
                            st.align = vec_align; st.operands = pir_alloc_ops(mod, 2u);
                            st.operands[0] = pir_op_val(vsv, v4i16_ty); st.operands[1] = pir_op_val(mem_ptr, bptr_ty);
                            st.operand_count = 2u;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, st);
                        }
                    }
                    continue;
                }

                PirType vty = pir_type_vec(vec_type_for_scalar_lane(orig.ty.u.scalar, vf));
                uint32_t chunk_bytes = vf * eb;

                if (loop_stride == 2u && binfo[j].is_s2_single) {
                    bool acc_rev = binfo[j].is_rev;
                    int64_t delta_bytes = binfo[j].mem_delta * (int64_t)eb;
                    for (uint32_t u = 0u; u < unroll; ++u) {
                        int64_t off0 = acc_rev
                            ? (delta_bytes - (int64_t)((2u * vf - 1u) * eb) - (int64_t)(u * 2u * chunk_bytes))
                            : (delta_bytes + (int64_t)(u * 2u * chunk_bytes));
                        int64_t off1 = off0 + (int64_t)chunk_bytes;
                        PirValueId p0 = base_bp;
                        if (off0 != 0) {
                            p0 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                             PIR_FLAG_NONE, pir_op_val(p0, bptr_ty),
                                             pir_op_imm_i(off0 < 0 ? (UINT64_C(0) - (uint64_t)off0) : (uint64_t)off0,
                                                          off0 < 0, i64_ty),
                                             "vbp", orig.src_line);
                        }
                        PirValueId p1 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                                    PIR_FLAG_NONE, pir_op_val(base_bp, bptr_ty),
                                                    pir_op_imm_i(off1 < 0 ? (UINT64_C(0) - (uint64_t)off1) : (uint64_t)off1,
                                                                 off1 < 0, i64_ty),
                                                    "vbp", orig.src_line);
                        PirValueId v0 = pir_fn_new_val(mod, fn, "vld", vty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst ld0 = pir_make_inst(PIR_OP_LOAD, vty, orig.src_line, orig.loc_idx);
                        ld0.align = vec_align; ld0.operands = pir_alloc_ops(mod, 1u);
                        ld0.operands[0] = pir_op_val(p0, bptr_ty); ld0.operand_count = 1u; ld0.results[0] = v0;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld0);

                        PirValueId v1 = pir_fn_new_val(mod, fn, "vld", vty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst ld1 = pir_make_inst(PIR_OP_LOAD, vty, orig.src_line, orig.loc_idx);
                        ld1.align = vec_align; ld1.operands = pir_alloc_ops(mod, 1u);
                        ld1.operands[0] = pir_op_val(p1, bptr_ty); ld1.operand_count = 1u; ld1.results[0] = v1;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld1);

                        PirValueId rv = lv_emit_shuffle(mod, fn, vbody_bid, vty, v0, v1,
                                                        vf, acc_rev ? 1u : 0u, acc_rev ? "vuzp2" : "vuzp1",
                                                        orig.src_line, orig.loc_idx);
                        if (rev_lanes && acc_rev) {
                            rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, rv, vf,
                                                     "vrev", orig.src_line, orig.loc_idx);
                        }
                        vmap[u][orig.results[0]] = rv;
                    }
                    continue;
                }

                if (loop_stride == 2u) {
                    uint32_t j_lo = binfo[j].pair_is_hi ? binfo[j].pair_other : j;
                    uint32_t j_hi = binfo[j].pair_is_hi ? j : binfo[j].pair_other;
                    PirInst orig_lo = fn->insts.data[body_iids[j_lo]];
                    PirInst orig_hi = fn->insts.data[body_iids[j_hi]];
                    bool acc_rev = binfo[j_lo].is_rev;
                    int64_t delta_bytes = binfo[j_lo].mem_delta * (int64_t)eb;
                    uint32_t pair_align = pir_clamp_vec_align(orig_lo.align, eb);
                    for (uint32_t u = 0u; u < unroll; ++u) {
                        int64_t off0 = acc_rev
                            ? (delta_bytes - (int64_t)(2u * (vf - 1u) * eb) - (int64_t)(u * 2u * chunk_bytes))
                            : (delta_bytes + (int64_t)(u * 2u * chunk_bytes));
                        int64_t off1 = off0 + (int64_t)chunk_bytes;
                        PirValueId p0 = base_bp;
                        if (off0 != 0) {
                            p0 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                             PIR_FLAG_NONE, pir_op_val(p0, bptr_ty),
                                             pir_op_imm_i(off0 < 0 ? (UINT64_C(0) - (uint64_t)off0) : (uint64_t)off0,
                                                          off0 < 0, i64_ty),
                                             "vbp", orig.src_line);
                        }
                        PirValueId p1 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                                    PIR_FLAG_NONE, pir_op_val(base_bp, bptr_ty),
                                                    pir_op_imm_i(off1 < 0 ? (UINT64_C(0) - (uint64_t)off1) : (uint64_t)off1,
                                                                 off1 < 0, i64_ty),
                                                    "vbp", orig.src_line);
                        if (orig.op == PIR_OP_LOAD) {
                            PirValueId v0 = pir_fn_new_val(mod, fn, "vld", vty, vbody_bid, PIR_INVALID_ID, 0u);
                            PirInst ld0 = pir_make_inst(PIR_OP_LOAD, vty, orig_lo.src_line, orig_lo.loc_idx);
                            ld0.align = pair_align; ld0.operands = pir_alloc_ops(mod, 1u);
                            ld0.operands[0] = pir_op_val(p0, bptr_ty); ld0.operand_count = 1u; ld0.results[0] = v0;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld0);

                            PirValueId v1 = pir_fn_new_val(mod, fn, "vld", vty, vbody_bid, PIR_INVALID_ID, 0u);
                            PirInst ld1 = pir_make_inst(PIR_OP_LOAD, vty, orig_hi.src_line, orig_hi.loc_idx);
                            ld1.align = pair_align; ld1.operands = pir_alloc_ops(mod, 1u);
                            ld1.operands[0] = pir_op_val(p1, bptr_ty); ld1.operand_count = 1u; ld1.results[0] = v1;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld1);

                            PirValueId u0 = lv_emit_shuffle(mod, fn, vbody_bid, vty, v0, v1,
                                                            vf, 0u, "vuzp1", orig_lo.src_line, orig_lo.loc_idx);
                            PirValueId u1 = lv_emit_shuffle(mod, fn, vbody_bid, vty, v0, v1,
                                                            vf, 1u, "vuzp2", orig_hi.src_line, orig_hi.loc_idx);
                            if (rev_lanes && acc_rev) {
                                u0 = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, u0, vf,
                                                         "vrev", orig_lo.src_line, orig_lo.loc_idx);
                                u1 = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, u1, vf,
                                                         "vrev", orig_hi.src_line, orig_hi.loc_idx);
                            }
                            vmap[u][orig_lo.results[0]] = u0;
                            vmap[u][orig_hi.results[0]] = u1;
                        } else {
                            PirOperand sv_lo = orig_lo.operands[0];
                            PirOperand sv_hi = orig_hi.operands[0];
                            PirValueId vlo_in = PIR_INVALID_ID, vhi_in = PIR_INVALID_ID;
                            if (sv_lo.kind == PIR_OPER_VAL && sv_lo.u.val < orig_nvals && vmap[u][sv_lo.u.val] != PIR_INVALID_ID) {
                                vlo_in = vmap[u][sv_lo.u.val];
                            } else {
                                if (sv_lo.kind == PIR_OPER_VAL && sv_lo.u.val < orig_nvals && inv_map[sv_lo.u.val] != PIR_INVALID_ID) {
                                    sv_lo.u.val = inv_map[sv_lo.u.val];
                                }
                                vlo_in = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sv_lo, vty, sline);
                            }
                            if (sv_hi.kind == PIR_OPER_VAL && sv_hi.u.val < orig_nvals && vmap[u][sv_hi.u.val] != PIR_INVALID_ID) {
                                vhi_in = vmap[u][sv_hi.u.val];
                            } else {
                                if (sv_hi.kind == PIR_OPER_VAL && sv_hi.u.val < orig_nvals && inv_map[sv_hi.u.val] != PIR_INVALID_ID) {
                                    sv_hi.u.val = inv_map[sv_hi.u.val];
                                }
                                vhi_in = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sv_hi, vty, sline);
                            }
                            if (rev_lanes && acc_rev) {
                                vlo_in = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, vlo_in, vf,
                                                             "vrev", orig_lo.src_line, orig_lo.loc_idx);
                                vhi_in = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, vhi_in, vf,
                                                             "vrev", orig_hi.src_line, orig_hi.loc_idx);
                            }
                            PirValueId z0 = lv_emit_shuffle(mod, fn, vbody_bid, vty, vlo_in, vhi_in,
                                                            vf, 2u, "vzip1", orig_lo.src_line, orig_lo.loc_idx);
                            PirValueId z1 = lv_emit_shuffle(mod, fn, vbody_bid, vty, vlo_in, vhi_in,
                                                            vf, 3u, "vzip2", orig_hi.src_line, orig_hi.loc_idx);

                            PirInst st0 = pir_make_inst(PIR_OP_STORE, vty, orig_lo.src_line, orig_lo.loc_idx);
                            st0.align = pair_align; st0.operands = pir_alloc_ops(mod, 2u);
                            st0.operands[0] = pir_op_val(z0, vty); st0.operands[1] = pir_op_val(p0, bptr_ty);
                            st0.operand_count = 2u;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, st0);

                            PirInst st1 = pir_make_inst(PIR_OP_STORE, vty, orig_hi.src_line, orig_hi.loc_idx);
                            st1.align = pair_align; st1.operands = pir_alloc_ops(mod, 2u);
                            st1.operands[0] = pir_op_val(z1, vty); st1.operands[1] = pir_op_val(p1, bptr_ty);
                            st1.operand_count = 2u;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, st1);
                        }
                    }
                    continue;
                }

                bool acc_rev = binfo[j].is_rev;
                int64_t delta_bytes = binfo[j].mem_delta * (int64_t)eb;
                for (uint32_t u = 0u; u < unroll; ++u) {
                    PirValueId mem_ptr = base_bp;
                    int64_t total_off = acc_rev
                        ? (delta_bytes - (int64_t)((vf - 1u) * eb) - (int64_t)(u * chunk_bytes))
                        : (delta_bytes + (int64_t)(u * chunk_bytes));
                    if (total_off != 0) {
                        PirValueId bp2 = pir_fn_new_val(mod, fn, "vbp", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst pa2 = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                        pa2.flags = PIR_FLAG_NONE;
                        pa2.operands = pir_alloc_ops(mod, 2u);
                        pa2.operands[0] = pir_op_val(mem_ptr, bptr_ty);
                        pa2.operands[1] = pir_op_imm_i(
                            total_off < 0 ? (UINT64_C(0) - (uint64_t)total_off) : (uint64_t)total_off,
                            total_off < 0, i64_ty);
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
                        if (rev_lanes && acc_rev) {
                            rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, rv, vf,
                                                     "vrev", orig.src_line, orig.loc_idx);
                        }
                        vmap[u][orig.results[0]] = rv;
                    } else {
                        PirOperand sv = orig.operands[0];
                        PirValueId vsv = PIR_INVALID_ID;
                        bool is_splat_sv = false;
                        if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && vmap[u][sv.u.val] != PIR_INVALID_ID) {
                            vsv = vmap[u][sv.u.val];
                        } else {
                            if (sv.kind == PIR_OPER_VAL && sv.u.val < orig_nvals && inv_map[sv.u.val] != PIR_INVALID_ID) {
                                sv.u.val = inv_map[sv.u.val];
                            }
                            vsv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sv, vty, sline);
                            is_splat_sv = true;
                        }
                        if (rev_lanes && acc_rev && !is_splat_sv) {
                            vsv = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, vsv, vf,
                                                      "vrev", orig.src_line, orig.loc_idx);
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

            /* Cast instructions (including split-i8 128-bit transitions and 2x step chains) */
            if (lv_is_vec_cast_op(orig.op)) {
                PirScalarType dsc = orig.ty.u.scalar;
                PirType sty_orig  = lv_op_type(fn, orig.operands[0]);
                PirScalarType ssc = sty_orig.u.scalar;
                PirOperand src_op = orig.operands[0];
                if (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals && inv_map[src_op.u.val] != PIR_INVALID_ID) {
                    src_op.u.val = inv_map[src_op.u.val];
                }
                if (narrow_i32_to != PIR_SCALAR_VOID) {
                    if (dsc == PIR_SCALAR_I32) dsc = narrow_i32_to;
                    if (ssc == PIR_SCALAR_I32) ssc = narrow_i32_to;
                    if (dsc == ssc) {
                        PirType nvty = pir_type_vec(vec_type_for_scalar_lane(dsc, vf));
                        for (uint32_t u = 0u; u < unroll; ++u) {
                            PirValueId sv = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                             vmap[u][src_op.u.val] != PIR_INVALID_ID)
                                          ? vmap[u][src_op.u.val]
                                          : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, src_op, nvty, sline);
                            vmap[u][orig.results[0]] = sv;
                        }
                        continue;
                    }
                }
                if (split_i8_128 && ssc == PIR_SCALAR_I8) {
                    PirValueId v8 = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                     vmap_i8[src_op.u.val] != PIR_INVALID_ID)
                                  ? vmap_i8[src_op.u.val]
                                  : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, src_op, v8i8_ty, sline);
                    PirOpcode ext_op = (orig.op == PIR_OP_ZEXT || orig.op == PIR_OP_UITOFP)
                                     ? PIR_OP_ZEXT : PIR_OP_SEXT;
                    PirValueId w16 = lv_emit_un(mod, fn, vbody_bid, ext_op, v8i16_ty, v8i16_ty,
                                                pir_op_val(v8, v8i8_ty), "vw16", orig.src_line);
                    PirValueId h16[2];
                    lv_emit_split_v128_to_v64(mod, fn, vbody_bid, w16, v8i16_ty, v4i16_ty,
                                              &h16[0], &h16[1], orig.src_line);
                    if (dsc == PIR_SCALAR_I16) {
                        vmap[0][orig.results[0]] = h16[0];
                        vmap[1][orig.results[0]] = h16[1];
                    } else if (dsc == PIR_SCALAR_I32) {
                        PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                        vmap[0][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                              pir_op_val(h16[0], v4i16_ty), "vw32", orig.src_line);
                        vmap[1][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                              pir_op_val(h16[1], v4i16_ty), "vw32", orig.src_line);
                    } else { /* PIR_SCALAR_F32 via sitofp/uitofp */
                        PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                        PirType v4f32_ty = pir_type_vec(PIR_VEC_V4F32);
                        for (uint32_t u = 0u; u < 2u; ++u) {
                            PirValueId w32 = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                        pir_op_val(h16[u], v4i16_ty), "vw32", orig.src_line);
                            vmap[u][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, orig.op, v4f32_ty, v4f32_ty,
                                                                  pir_op_val(w32, v4i32_ty), "vcf", orig.src_line);
                        }
                    }
                    continue;
                }
                if (split_i8_128 && dsc == PIR_SCALAR_I8) {
                    /* trunc from i16 or i32 pair (u=0,1) -> v4i16 pair -> v8i16 -> trunc.v8i8 */
                    PirType svty = pir_type_vec(vec_type_for_scalar_lane(ssc, 4u));
                    PirValueId h16[2];
                    for (uint32_t u = 0u; u < 2u; ++u) {
                        PirValueId sv = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                         vmap[u][src_op.u.val] != PIR_INVALID_ID)
                                      ? vmap[u][src_op.u.val]
                                      : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, src_op, svty, sline);
                        if (ssc == PIR_SCALAR_I32) {
                            i8_as_i32[u][orig.results[0]] = sv;
                        }
                        h16[u] = (ssc == PIR_SCALAR_I16)
                               ? sv
                               : lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v4i16_ty, v4i16_ty,
                                            pir_op_val(sv, svty), "vtr16", orig.src_line);
                    }
                    PirValueId w16 = lv_emit_combine_v64_to_v128(mod, fn, vbody_bid, h16[0], h16[1],
                                                                 v4i16_ty, v8i16_ty, orig.src_line);
                    vmap_i8[orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v8i8_ty, v8i8_ty,
                                                          pir_op_val(w16, v8i16_ty), "vtr8", orig.src_line);
                    continue;
                }
                if (split_i16_128 && ssc == PIR_SCALAR_I16) {
                    PirValueId v4 = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                     vmap_i16[src_op.u.val] != PIR_INVALID_ID)
                                  ? vmap_i16[src_op.u.val]
                                  : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, src_op, v4i16_ty, sline);
                    PirOpcode ext_op = (orig.op == PIR_OP_ZEXT || orig.op == PIR_OP_UITOFP)
                                     ? PIR_OP_ZEXT : PIR_OP_SEXT;
                    PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                    PirType v2i32_ty = pir_type_vec(PIR_VEC_V2I32);
                    PirValueId w32 = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                pir_op_val(v4, v4i16_ty), "vw32", orig.src_line);
                    PirValueId h32[2];
                    lv_emit_split_v128_to_v64(mod, fn, vbody_bid, w32, v4i32_ty, v2i32_ty,
                                              &h32[0], &h32[1], orig.src_line);
                    if (dsc == PIR_SCALAR_I32) {
                        vmap[0][orig.results[0]] = h32[0];
                        vmap[1][orig.results[0]] = h32[1];
                    } else if (dsc == PIR_SCALAR_I64) {
                        PirType v2i64_ty = pir_type_vec(PIR_VEC_V2I64);
                        vmap[0][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v2i64_ty, v2i64_ty,
                                                              pir_op_val(h32[0], v2i32_ty), "vw64", orig.src_line);
                        vmap[1][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v2i64_ty, v2i64_ty,
                                                              pir_op_val(h32[1], v2i32_ty), "vw64", orig.src_line);
                    } else if (dsc == PIR_SCALAR_F32) {
                        PirType v2f32_ty = pir_type_vec(PIR_VEC_V2F32);
                        for (uint32_t u = 0u; u < 2u; ++u) {
                            vmap[u][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, orig.op, v2f32_ty, v2f32_ty,
                                                                  pir_op_val(h32[u], v2i32_ty), "vcf", orig.src_line);
                        }
                    } else { /* PIR_SCALAR_F64 */
                        PirType v2i64_ty = pir_type_vec(PIR_VEC_V2I64);
                        PirType v2f64_ty = pir_type_vec(PIR_VEC_V2F64);
                        for (uint32_t u = 0u; u < 2u; ++u) {
                            PirValueId w64 = lv_emit_un(mod, fn, vbody_bid, ext_op, v2i64_ty, v2i64_ty,
                                                        pir_op_val(h32[u], v2i32_ty), "vw64", orig.src_line);
                            vmap[u][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, orig.op, v2f64_ty, v2f64_ty,
                                                                  pir_op_val(w64, v2i64_ty), "vcf", orig.src_line);
                        }
                    }
                    continue;
                }
                if (split_i16_128 && dsc == PIR_SCALAR_I16) {
                    PirType svty     = pir_type_vec(vec_type_for_scalar_lane(ssc, 2u));
                    PirType v2i32_ty = pir_type_vec(PIR_VEC_V2I32);
                    PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                    PirValueId h32[2];
                    for (uint32_t u = 0u; u < 2u; ++u) {
                        PirValueId sv = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                         vmap[u][src_op.u.val] != PIR_INVALID_ID)
                                      ? vmap[u][src_op.u.val]
                                      : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, src_op, svty, sline);
                        h32[u] = (ssc == PIR_SCALAR_I32)
                               ? sv
                               : lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v2i32_ty, v2i32_ty,
                                            pir_op_val(sv, svty), "vtr32", orig.src_line);
                    }
                    PirValueId w32 = lv_emit_combine_v64_to_v128(mod, fn, vbody_bid, h32[0], h32[1],
                                                                 v2i32_ty, v4i32_ty, orig.src_line);
                    vmap_i16[orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v4i16_ty, v4i16_ty,
                                                           pir_op_val(w32, v4i32_ty), "vtr16", orig.src_line);
                    continue;
                }
                PirType svty = pir_type_vec(vec_type_for_scalar_lane(ssc, vf));
                PirType dvty = pir_type_vec(vec_type_for_scalar_lane(dsc, vf));
                for (uint32_t u = 0u; u < unroll; ++u) {
                    PirValueId sv = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                     vmap[u][src_op.u.val] != PIR_INVALID_ID)
                                  ? vmap[u][src_op.u.val]
                                  : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, src_op, svty, sline);
                    PirValueId rv;
                    if (orig.op == PIR_OP_SEXT || orig.op == PIR_OP_ZEXT) {
                        rv = lv_emit_vec_int_ext(mod, fn, vbody_bid, orig.op, sv, ssc, dsc, vf, "vext", orig.src_line);
                    } else if (orig.op == PIR_OP_TRUNC) {
                        rv = lv_emit_vec_int_trunc(mod, fn, vbody_bid, sv, ssc, dsc, vf, "vtr", orig.src_line);
                    } else if ((orig.op == PIR_OP_SITOFP || orig.op == PIR_OP_UITOFP) &&
                               dsc == PIR_SCALAR_F32 && (ssc == PIR_SCALAR_I8 || ssc == PIR_SCALAR_I16)) {
                        PirOpcode ext_op = (orig.op == PIR_OP_SITOFP) ? PIR_OP_SEXT : PIR_OP_ZEXT;
                        PirValueId w32 = lv_emit_vec_int_ext(mod, fn, vbody_bid, ext_op, sv, ssc, PIR_SCALAR_I32,
                                                             vf, "vcw", orig.src_line);
                        PirType w32_ty = pir_type_vec(vec_type_for_scalar_lane(PIR_SCALAR_I32, vf));
                        rv = lv_emit_un(mod, fn, vbody_bid, orig.op, dvty, dvty,
                                        pir_op_val(w32, w32_ty), "vcf", orig.src_line);
                    } else {
                        PirInst vi = pir_make_inst(orig.op, dvty, orig.src_line, orig.loc_idx);
                        vi.flags = orig.flags;
                        vi.operands = pir_alloc_ops(mod, 1u);
                        vi.operands[0] = pir_op_val(sv, svty);
                        vi.operand_count = 1u;
                        rv = pir_fn_new_val(mod, fn, "vcvt", dvty, vbody_bid, PIR_INVALID_ID, 0u);
                        vi.results[0] = rv;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                    }
                    vmap[u][orig.results[0]] = rv;
                }
                continue;
            }

            /* Pure i8 lane op in split_i8_128 mode (runs once on v8i8 covering both halves).
             * Special case: select.i8 with i32/i16 compare mask (e.g. requant/ReLU6 clamps).
             * Mask combinators on wider (>1B) masks use the general lane-wise path below. */
            if (split_i8_128 && orig.ty.u.scalar == PIR_SCALAR_I8 &&
                !(is_mask_val[orig.results[0]] && mask_eb_val[orig.results[0]] > 1u)) {
                if (orig.op == PIR_OP_SELECT && orig.operands[0].kind == PIR_OPER_VAL &&
                    orig.operands[0].u.val < orig_nvals &&
                    mask_eb_val[orig.operands[0].u.val] > 1u) {
                    PirValueId cond_v = orig.operands[0].u.val;
                    uint32_t c_eb = (uint32_t)mask_eb_val[cond_v];
                    /* Fast path: promote select.i8(cmp.i32, const|trunc(v32), const|trunc(v32))
                     * directly into select.v4i32 so RVV/NEON/x64 emit native vmin/vmax, then trunc once! */
                    if (c_eb == 4u) {
                        PirOperand tv_op = orig.operands[1];
                        PirOperand fv_op = orig.operands[2];
                        int64_t tv_c = 0, fv_c = 0;
                        bool tv_has32 = (tv_op.kind == PIR_OPER_VAL && tv_op.u.val < orig_nvals &&
                                         i8_as_i32[0][tv_op.u.val] != PIR_INVALID_ID);
                        bool fv_has32 = (fv_op.kind == PIR_OPER_VAL && fv_op.u.val < orig_nvals &&
                                         i8_as_i32[0][fv_op.u.val] != PIR_INVALID_ID);
                        bool tv_isc = !tv_has32 && op_is_imm_i64(fn, tv_op, &tv_c);
                        bool fv_isc = !fv_has32 && op_is_imm_i64(fn, fv_op, &fv_c);
                        if ((tv_has32 || tv_isc) && (fv_has32 || fv_isc)) {
                            PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                            PirType i32_ty   = pir_type_scalar(PIR_SCALAR_I32);
                            PirValueId tv32[2], fv32[2], sel32[2], h16[2];
                            for (uint32_t u = 0u; u < 2u; ++u) {
                                if (tv_has32) {
                                    tv32[u] = i8_as_i32[u][tv_op.u.val];
                                } else {
                                    int64_t sv = (int64_t)(int8_t)(tv_c & 0xFF);
                                    PirOperand sop = pir_op_imm_i(sv < 0 ? (UINT64_C(0) - (uint64_t)sv) : (uint64_t)sv,
                                                                  sv < 0, i32_ty);
                                    tv32[u] = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sop, v4i32_ty, sline);
                                }
                                if (fv_has32) {
                                    fv32[u] = i8_as_i32[u][fv_op.u.val];
                                } else {
                                    int64_t sv = (int64_t)(int8_t)(fv_c & 0xFF);
                                    PirOperand sop = pir_op_imm_i(sv < 0 ? (UINT64_C(0) - (uint64_t)sv) : (uint64_t)sv,
                                                                  sv < 0, i32_ty);
                                    fv32[u] = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, sop, v4i32_ty, sline);
                                }
                                sel32[u] = pir_emit_select(mod, fn, vbody_bid, v4i32_ty,
                                                           pir_op_val(vmap[u][cond_v], v4i32_ty),
                                                           pir_op_val(tv32[u], v4i32_ty),
                                                           pir_op_val(fv32[u], v4i32_ty),
                                                           "vsel32", orig.src_line, orig.loc_idx);
                                i8_as_i32[u][orig.results[0]] = sel32[u];
                                h16[u] = lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v4i16_ty, v4i16_ty,
                                                    pir_op_val(sel32[u], v4i32_ty), "vs16", orig.src_line);
                            }
                            PirValueId w16 = lv_emit_combine_v64_to_v128(mod, fn, vbody_bid, h16[0], h16[1],
                                                                         v4i16_ty, v8i16_ty, orig.src_line);
                            vmap_i8[orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v8i8_ty, v8i8_ty,
                                                                  pir_op_val(w16, v8i16_ty), "vs8", orig.src_line);
                            continue;
                        }
                    }
                    /* General path: narrow pair of i32/i16 masks to v8i8 mask and select.v8i8. */
                    PirType cm_ty = (c_eb == 4u) ? pir_type_vec(PIR_VEC_V4I32) : v4i16_ty;
                    PirValueId mh16[2];
                    for (uint32_t u = 0u; u < 2u; ++u) {
                        mh16[u] = (c_eb == 2u)
                                ? vmap[u][cond_v]
                                : lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v4i16_ty, v4i16_ty,
                                             pir_op_val(vmap[u][cond_v], cm_ty), "vm16", orig.src_line);
                    }
                    PirValueId mw16 = lv_emit_combine_v64_to_v128(mod, fn, vbody_bid, mh16[0], mh16[1],
                                                                  v4i16_ty, v8i16_ty, orig.src_line);
                    PirValueId m8 = lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v8i8_ty, v8i8_ty,
                                               pir_op_val(mw16, v8i16_ty), "vm8", orig.src_line);
                    PirOperand tv_op = orig.operands[1], fv_op = orig.operands[2];
                    PirValueId tv8 = (tv_op.kind == PIR_OPER_VAL && tv_op.u.val < orig_nvals && vmap_i8[tv_op.u.val] != PIR_INVALID_ID)
                                   ? vmap_i8[tv_op.u.val]
                                   : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, tv_op, v8i8_ty, sline);
                    PirValueId fv8 = (fv_op.kind == PIR_OPER_VAL && fv_op.u.val < orig_nvals && vmap_i8[fv_op.u.val] != PIR_INVALID_ID)
                                   ? vmap_i8[fv_op.u.val]
                                   : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, fv_op, v8i8_ty, sline);
                    vmap_i8[orig.results[0]] = pir_emit_select(mod, fn, vbody_bid, v8i8_ty,
                                                               pir_op_val(m8, v8i8_ty),
                                                               pir_op_val(tv8, v8i8_ty),
                                                               pir_op_val(fv8, v8i8_ty),
                                                               "vsel8", orig.src_line, orig.loc_idx);
                    continue;
                }
                PirInst vi = pir_make_inst(orig.op, v8i8_ty, orig.src_line, orig.loc_idx);
                vi.flags = orig.flags;
                vi.operands = pir_alloc_ops(mod, orig.operand_count);
                vi.operand_count = orig.operand_count;
                for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                    PirOperand op = orig.operands[k];
                    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap_i8[op.u.val] != PIR_INVALID_ID) {
                        vi.operands[k] = pir_op_val(vmap_i8[op.u.val], v8i8_ty);
                    } else {
                        if (is_mask_val[orig.results[0]] && !lv_is_cmp_op(orig.op)) {
                            /* Scalar mask NOT `xor.i8 %m, 1` -> vector mask NOT `xor.v8i8 %vm, -1`. */
                            op = pir_op_imm_i(1u, true, i8_ty);
                        } else if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && inv_map[op.u.val] != PIR_INVALID_ID) {
                            op.u.val = inv_map[op.u.val];
                        }
                        PirValueId spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, op, v8i8_ty, sline);
                        vi.operands[k] = pir_op_val(spv, v8i8_ty);
                    }
                }
                PirValueId rv = pir_fn_new_val(mod, fn, "vop8", v8i8_ty, vbody_bid, PIR_INVALID_ID, 0u);
                vi.results[0] = rv;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                vmap_i8[orig.results[0]] = rv;
                continue;
            }

            /* Pure i16 lane op in split_i16_128 mode (runs once on v4i16 covering both halves). */
            if (split_i16_128 && orig.ty.u.scalar == PIR_SCALAR_I16 &&
                !(is_mask_val[orig.results[0]] && mask_eb_val[orig.results[0]] > 2u)) {
                if (orig.op == PIR_OP_SELECT && orig.operands[0].kind == PIR_OPER_VAL &&
                    orig.operands[0].u.val < orig_nvals &&
                    mask_eb_val[orig.operands[0].u.val] > 2u) {
                    PirValueId cond_v = orig.operands[0].u.val;
                    uint32_t c_eb = (uint32_t)mask_eb_val[cond_v];
                    PirType cm_ty = (c_eb == 8u) ? pir_type_vec(PIR_VEC_V2I64) : pir_type_vec(PIR_VEC_V2I32);
                    PirType v2i32_ty = pir_type_vec(PIR_VEC_V2I32);
                    PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                    PirValueId mh32[2];
                    for (uint32_t u = 0u; u < 2u; ++u) {
                        mh32[u] = (c_eb == 4u)
                                ? vmap[u][cond_v]
                                : lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v2i32_ty, v2i32_ty,
                                             pir_op_val(vmap[u][cond_v], cm_ty), "vm32", orig.src_line);
                    }
                    PirValueId mw32 = lv_emit_combine_v64_to_v128(mod, fn, vbody_bid, mh32[0], mh32[1],
                                                                  v2i32_ty, v4i32_ty, orig.src_line);
                    PirValueId m16 = lv_emit_un(mod, fn, vbody_bid, PIR_OP_TRUNC, v4i16_ty, v4i16_ty,
                                                pir_op_val(mw32, v4i32_ty), "vm16", orig.src_line);
                    PirOperand tv_op = orig.operands[1], fv_op = orig.operands[2];
                    PirValueId tv16 = (tv_op.kind == PIR_OPER_VAL && tv_op.u.val < orig_nvals && vmap_i16[tv_op.u.val] != PIR_INVALID_ID)
                                    ? vmap_i16[tv_op.u.val]
                                    : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, tv_op, v4i16_ty, sline);
                    PirValueId fv16 = (fv_op.kind == PIR_OPER_VAL && fv_op.u.val < orig_nvals && vmap_i16[fv_op.u.val] != PIR_INVALID_ID)
                                    ? vmap_i16[fv_op.u.val]
                                    : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, fv_op, v4i16_ty, sline);
                    vmap_i16[orig.results[0]] = pir_emit_select(mod, fn, vbody_bid, v4i16_ty,
                                                                pir_op_val(m16, v4i16_ty),
                                                                pir_op_val(tv16, v4i16_ty),
                                                                pir_op_val(fv16, v4i16_ty),
                                                                "vsel16", orig.src_line, orig.loc_idx);
                    continue;
                }
                PirInst vi = pir_make_inst(orig.op, v4i16_ty, orig.src_line, orig.loc_idx);
                vi.flags = orig.flags;
                vi.operands = pir_alloc_ops(mod, orig.operand_count);
                vi.operand_count = orig.operand_count;
                for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                    PirOperand op = orig.operands[k];
                    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap_i16[op.u.val] != PIR_INVALID_ID) {
                        vi.operands[k] = pir_op_val(vmap_i16[op.u.val], v4i16_ty);
                    } else {
                        if (is_mask_val[orig.results[0]] && !lv_is_cmp_op(orig.op)) {
                            op = pir_op_imm_i(1u, true, pir_type_scalar(PIR_SCALAR_I16));
                        } else if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && inv_map[op.u.val] != PIR_INVALID_ID) {
                            op.u.val = inv_map[op.u.val];
                        }
                        PirValueId spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, op, v4i16_ty, sline);
                        vi.operands[k] = pir_op_val(spv, v4i16_ty);
                    }
                }
                PirValueId rv = pir_fn_new_val(mod, fn, "vop16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                vi.results[0] = rv;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                vmap_i16[orig.results[0]] = rv;
                continue;
            }

            /* Lane-wise vector op interleaved across all unrolled streams */
            bool is_mask_comb = (is_mask_val[orig.results[0]] && !lv_is_cmp_op(orig.op));
            bool is_narrowed  = false;
            PirScalarType eff_sc;
            if (is_mask_comb) {
                uint8_t meb = mask_eb_val[orig.results[0]];
                eff_sc = (meb == 1u) ? PIR_SCALAR_I8
                       : (meb == 2u) ? PIR_SCALAR_I16
                       : (meb == 4u) ? PIR_SCALAR_I32 : PIR_SCALAR_I64;
                if (narrow_i32_to != PIR_SCALAR_VOID && eff_sc == PIR_SCALAR_I32) {
                    eff_sc = narrow_i32_to;
                    is_narrowed = true;
                }
            } else {
                is_narrowed = (narrow_i32_to != PIR_SCALAR_VOID && orig.ty.u.scalar == PIR_SCALAR_I32);
                eff_sc = is_narrowed ? narrow_i32_to : orig.ty.u.scalar;
            }
            PirVecType vvt = vec_type_for_scalar_lane(eff_sc, vf);
            PirType vop_ty = pir_type_vec(vvt);
            PirType vres_ty = lv_is_cmp_op(orig.op)
                            ? pir_type_vec(pir_vec_mask_type(vvt))
                            : vop_ty;
            PirVecType sel_mask_vt = (orig.op == PIR_OP_SELECT) ? pir_vec_mask_type(vvt) : PIR_VEC_NONE;
            bool wmul64_signed = false;
            bool is_wmul64 = (orig.op == PIR_OP_MUL && vvt == PIR_VEC_V2I64 &&
                              target && !target->caps.has_hw_vec_i64_mul &&
                              lv_is_widening_i64_mul(fn, &orig, &wmul64_signed));
            for (uint32_t u = 0u; u < unroll; ++u) {
                PirInst vi = pir_make_inst(orig.op, vop_ty, orig.src_line, orig.loc_idx);
                vi.flags = is_narrowed ? PIR_FLAG_NONE : orig.flags;
                vi.operands = pir_alloc_ops(mod, orig.operand_count);
                vi.operand_count = orig.operand_count;
                for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                    PirOperand op = orig.operands[k];
                    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap[u][op.u.val] != PIR_INVALID_ID) {
                        PirValueId mv = vmap[u][op.u.val];
                        PirType mty = fn->values.data[mv].type;
                        if (orig.op == PIR_OP_SELECT && k == 0u && mty.u.vec != sel_mask_vt) {
                            PirScalarType c_sc = pir_vec_elem_scalar(mty.u.vec);
                            PirScalarType d_sc = pir_vec_elem_scalar(sel_mask_vt);
                            if (pir_scalar_bits(c_sc, 8u) < pir_scalar_bits(d_sc, 8u)) {
                                mv = lv_emit_vec_int_ext(mod, fn, vbody_bid, PIR_OP_SEXT, mv, c_sc, d_sc,
                                                         vf, "vmw", orig.src_line);
                            } else {
                                mv = lv_emit_vec_int_trunc(mod, fn, vbody_bid, mv, c_sc, d_sc,
                                                           vf, "vmt", orig.src_line);
                            }
                            mty = pir_type_vec(sel_mask_vt);
                        } else if (is_mask_comb && mty.u.vec != vvt) {
                            PirScalarType c_sc = pir_vec_elem_scalar(mty.u.vec);
                            mv = lv_emit_vec_int_ext(mod, fn, vbody_bid, PIR_OP_SEXT, mv, c_sc, eff_sc,
                                                     vf, "vmw", orig.src_line);
                            mty = vop_ty;
                        }
                        vi.operands[k] = pir_op_val(mv, mty);
                    } else {
                        PirValueId spv = PIR_INVALID_ID;
                        if (is_wmul64) {
                            spv = lv_emit_wmul64_inv_vec(mod, fn, vpre_bid, vbody_bid, splats, &nsplats, 64u,
                                                         inv_map, orig_nvals, orig.operands[k], wmul64_signed, sline);
                        }
                        if (spv == PIR_INVALID_ID) {
                            if (is_mask_comb) {
                                /* Scalar mask NOT `xor.i8 %m, 1` -> vector mask NOT `xor.<vty> %vm, -1`. */
                                op = pir_op_imm_i(1u, true, pir_type_scalar(eff_sc));
                            } else if (is_narrowed) {
                                int64_t cv = 0;
                                if (pir_op_const_i64(fn, op, &cv)) {
                                    uint64_t raw = (uint64_t)cv;
                                    uint64_t nmask = (eff_sc == PIR_SCALAR_I8) ? UINT64_C(0xFF) : UINT64_C(0xFFFF);
                                    op = pir_op_imm_i(raw & nmask, false, pir_type_scalar(eff_sc));
                                } else if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && inv_map[op.u.val] != PIR_INVALID_ID) {
                                    op.u.val = inv_map[op.u.val];
                                }
                            } else if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && inv_map[op.u.val] != PIR_INVALID_ID) {
                                op.u.val = inv_map[op.u.val];
                            }
                            spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 64u, op, vop_ty, sline);
                        }
                        vi.operands[k] = pir_op_val(spv, vop_ty);
                    }
                }
                PirValueId rv = pir_fn_new_val(mod, fn, "vop", vres_ty, vbody_bid, PIR_INVALID_ID, 0u);
                vi.results[0] = rv;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                vmap[u][orig.results[0]] = rv;
            }
        }

        /* Accumulate any mixed vector reduction PHIs across all unrolled streams (no horiz reduce in loop!). */
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                accs[a].va_next[u] = lv_emit_red_step_vec(
                    mod, fn, vpre_bid, vbody_bid, &accs[a], acc_vtys[a], vf, u,
                    vmap[u], inv_map, orig_nvals, splats, &nsplats, 64u, sline);
            }
        }

        for (uint32_t u = 0u; u < unroll; ++u) free(vmap[u]);
        free(i8_as_i32[0]);
        free(i8_as_i32[1]);
        free(inv_map);
        free(vmap_i8);
        free(vmap_i16);

        /* Terminate vpre_bid -> jmp vhdr_bid(iv_init [, ptr_init... [, vinit...]]) (after all splats!). */
        uint32_t vhdr_argc = 1u + n_ptr_ivs + n_accs * unroll;
        PirInst pre_jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        pre_jmp.targets[0].target    = vhdr_bid;
        pre_jmp.targets[0].args      = pir_alloc_ops(mod, vhdr_argc);
        pre_jmp.targets[0].args[0]   = iv_init;
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            pre_jmp.targets[0].args[1u + pi] = ptr_ivs[pi].init_op;
        }
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                pre_jmp.targets[0].args[1u + n_ptr_ivs + a * unroll + u] =
                    pir_op_val(accs[a].vinit, acc_vtys[a]);
            }
        }
        pre_jmp.targets[0].arg_count = vhdr_argc;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, pre_jmp);

        /* Advance viv (+= iv_inc or -= step) and pointer IVs (+= step * step_bytes), then jump to vhdr_bid. */
        PirValueId viv_next = pir_fn_new_val(mod, fn, "viv1", iv_ty, vbody_bid, PIR_INVALID_ID, 0u);
        PirInst i_step = pir_make_inst(is_countdown ? PIR_OP_SUB : PIR_OP_ADD, iv_ty, sline, 0u);
        i_step.flags = PIR_FLAG_NONE;
        i_step.operands = pir_alloc_ops(mod, 2u);
        i_step.operands[0] = pir_op_val(viv, iv_ty);
        i_step.operands[1] = pir_op_imm_i((uint64_t)(is_countdown ? step : iv_inc), false, iv_ty);
        i_step.operand_count = 2u;
        i_step.results[0] = viv_next;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, i_step);

        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            int64_t p_inc = (int64_t)step * ptr_ivs[pi].step_bytes;
            ptr_ivs[pi].vptr_next = lv_emit_bin(
                mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, ptr_ivs[pi].ptr_ty, PIR_FLAG_NONE,
                pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty),
                pir_op_imm_i(p_inc < 0 ? (UINT64_C(0) - (uint64_t)p_inc) : (uint64_t)p_inc,
                             p_inc < 0, i64_ty),
                "vptr1", sline);
        }

        PirInst back_jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
        back_jmp.targets[0].target    = vhdr_bid;
        back_jmp.targets[0].args      = pir_alloc_ops(mod, vhdr_argc);
        back_jmp.targets[0].args[0]   = pir_op_val(viv_next, iv_ty);
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            back_jmp.targets[0].args[1u + pi] = pir_op_val(ptr_ivs[pi].vptr_next, ptr_ivs[pi].ptr_ty);
        }
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                back_jmp.targets[0].args[1u + n_ptr_ivs + a * unroll + u] =
                    pir_op_val(accs[a].va_next[u], acc_vtys[a]);
            }
        }
        back_jmp.targets[0].arg_count = vhdr_argc;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, back_jmp);
        free(uniq_bases);
        free(base_ptrs);
        free(base_ptr_tys);
        free(body_iids);
    }

    free(store_descs);
    free(load_descs);
    free(store_bidx);
    free(load_bidx);
    free(binfo);
    free(in_body_val);
    free(is_addr_inst);
    free(is_red_inst);
    free(is_vec_val);
    free(is_inv_val);
    free(is_mask_val);
    free(mask_eb_val);
    return true;

cleanup:
    free(store_descs);
    free(load_descs);
    free(store_bidx);
    free(load_bidx);
    free(binfo);
    free(in_body_val);
    free(is_addr_inst);
    free(is_red_inst);
    free(is_vec_val);
    free(is_inv_val);
    free(is_mask_val);
    free(mask_eb_val);
    return false;
}

/* =========================================================================
 * General 128-bit SIMD Reduction Auto-Vectorizer (sum / dot / bitwise)
 * ========================================================================= */

static bool red_is_u16_bounded(const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_IMM_INT) {
        return !op.u.imm_int.is_negative && op.u.imm_int.hi == 0u && op.u.imm_int.lo <= 65535u;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *dins = &fn->insts.data[did];
            if (dins->op == PIR_OP_ZEXT && dins->operand_count == 1u) {
                PirType st = lv_op_type(fn, dins->operands[0]);
                if (st.kind == PIR_TYPE_SCALAR &&
                    (st.u.scalar == PIR_SCALAR_I16 || st.u.scalar == PIR_SCALAR_I8)) {
                    return true;
                }
            }
        }
    }
    return false;
}

static PirOperand red_widen_to_i64(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                   PirOperand op, PirType src_ty, bool sign_ext,
                                   const char *name, uint32_t sline) {
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    if (src_ty.kind == PIR_TYPE_SCALAR && src_ty.u.scalar == PIR_SCALAR_I64) {
        return op;
    }
    if (op.kind == PIR_OPER_IMM_INT) {
        uint32_t bits = pir_scalar_int_bits(src_ty);
        if (bits > 0u) {
            uint64_t raw = op.u.imm_int.is_negative ? (UINT64_C(0) - op.u.imm_int.lo) : op.u.imm_int.lo;
            raw &= pir_mask_bits(bits);
            if (sign_ext) {
                int64_t sv = pir_sext_bits(raw, bits);
                return pir_op_imm_i(sv < 0 ? (UINT64_C(0) - (uint64_t)sv) : (uint64_t)sv, sv < 0, i64_ty);
            }
            return pir_op_imm_i(raw, false, i64_ty);
        }
    }
    PirValueId v = lv_emit_un(mod, fn, bid, sign_ext ? PIR_OP_SEXT : PIR_OP_ZEXT,
                              i64_ty, i64_ty, op, name, sline);
    return pir_op_val(v, i64_ty);
}

static bool red_match_load_ptr(const PirModule *mod, const PirFunction *fn, const PirLoop *loop,
                               PirBlockId body_bid, PirValueId iv, bool iv_is_u16,
                               bool is_signed, uint32_t elem_bytes, PirOperand ptr_op,
                               PirOperand *out_base) {
    if (ptr_op.kind != PIR_OPER_VAL || ptr_op.u.val >= fn->values.len) return false;
    PirInstId pa_id = fn->values.data[ptr_op.u.val].def_inst;
    if (pa_id == PIR_INVALID_ID || fn->values.data[ptr_op.u.val].def_block != body_bid) return false;
    const PirInst *pa = &fn->insts.data[pa_id];
    if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) return false;
    /* Reject ptr_add.i32 (offset wraps/sign-extends in 32-bit) and TLS symbol bases. */
    if (pa->ty.kind != PIR_TYPE_SCALAR ||
        (pa->ty.u.scalar != PIR_SCALAR_I64 && pa->ty.u.scalar != PIR_SCALAR_IPTR)) {
        return false;
    }
    if (pir_op_is_tls_sym(mod, &pa->operands[0])) return false;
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
        if ((sins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
        uint64_t c = 0u;
        if (sins->op == PIR_OP_SHL && sins->operand_count == 2u &&
            op_is_imm_u64(sins->operands[1], &c) && c == shift_want) {
            off = sins->operands[0];
        } else if (sins->op == PIR_OP_MUL && sins->operand_count == 2u) {
            if (op_is_imm_u64(sins->operands[1], &c) && c == elem_bytes) {
                off = sins->operands[0];
            } else if (op_is_imm_u64(sins->operands[0], &c) && c == elem_bytes) {
                off = sins->operands[1];
            } else {
                return false;
            }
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
                                         const PirTargetSpec *target,
                                         const PirCfg *cfg, const PirLoop *loop) {
    LvCountedLoop cl;
    if (!lv_match_counted_loop(fn, cfg, loop, true, true, 2u, 2u + LV_MAX_RED_ACCS + 4u,
                               2u, 5u, 4u, 96u, &cl)) {
        return false;
    }
    if (cl.cmp_kind == LV_CMP_DEC_GT || cl.cmp_kind == LV_CMP_DEC_GE) return false;
    bool is_rotated_1blk   = cl.is_rotated_1blk;
    PirBlockId hdr_bid     = cl.hdr_bid;
    PirBlockId body_bid    = cl.body_bid;
    PirBlockId exit_bid    = cl.exit_bid;
    PirInstId  ep_term_id  = cl.ep_term_id;
    uint32_t   ep_tidx     = cl.ep_tidx;
    uint32_t   hdr_nparams = cl.hdr_nparams;
    uint32_t   hcmp_idx    = cl.hcmp_idx;
    const PirBlock *hdr    = &fn->blocks.data[hdr_bid];
    const PirBlock *body   = &fn->blocks.data[body_bid];
    const PirInst  *ep_term = cl.ep_term;
    const PirInst  *bterm   = cl.bterm;
    const PirInst  *hbr     = cl.hbr;
    const PirInst  *hcmp    = cl.hcmp;
    bool is_signed         = (cl.cmp_kind == LV_CMP_NE) ? false : cl.is_signed;
    bool is_inclusive      = (cl.cmp_kind == LV_CMP_NE) ? false : cl.is_inclusive;

    uint32_t back_side = is_rotated_1blk ? ((hbr->targets[0].target == hdr_bid) ? 0u : 1u) : 0u;
    uint32_t h_exit_side = is_rotated_1blk ? (1u - back_side)
                                           : ((hbr->targets[0].target == exit_bid) ? 0u : 1u);
    const PirBranchTarget *back_bt = is_rotated_1blk
                                   ? &hbr->targets[back_side]
                                   : &bterm->targets[0];
    if (back_bt->arg_count != hdr_nparams) return false;

    /* Identify which header param is the IV and whether it's a counted u16 IV or i32/i64 IV. */
    PirValueId cmp_lhs  = cl.cmp_lhs;
    PirOperand limit_op = cl.cmp_rhs;
    uint32_t iv_idx = UINT32_MAX;
    bool iv_is_u16 = false;
    PirValueId iv_hdr_ext = PIR_INVALID_ID;
    PirInstId  hdr_limit_zext_id = PIR_INVALID_ID;

    if (is_rotated_1blk) {
        for (uint32_t k = 0u; k < hdr_nparams; ++k) {
            if (back_bt->args[k].kind == PIR_OPER_VAL && back_bt->args[k].u.val == cmp_lhs) {
                PirType t = fn->values.data[hdr->params.data[k]].type;
                if (t.kind == PIR_TYPE_SCALAR &&
                    (t.u.scalar == PIR_SCALAR_I32 || t.u.scalar == PIR_SCALAR_I64)) {
                    iv_idx = k;
                    break;
                }
            }
        }
    } else {
        for (uint32_t k = 0u; k < hdr_nparams; ++k) {
            if (hdr->params.data[k] == cmp_lhs) {
                PirType t = fn->values.data[cmp_lhs].type;
                if (t.kind == PIR_TYPE_SCALAR &&
                    (t.u.scalar == PIR_SCALAR_I32 || t.u.scalar == PIR_SCALAR_I64)) {
                    iv_idx = k;
                    break;
                }
            }
        }
        if (iv_idx == UINT32_MAX && hdr_nparams == 2u) {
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
    }
    if (iv_idx == UINT32_MAX) return false;

    /* Check limit_op is outside loop (or is a zext inside hdr of a loop-invariant u16/u8). */
    PirOperand limit_outside_op = limit_op;
    if (!operand_outside_loop(fn, loop, limit_op)) {
        if (!is_rotated_1blk && iv_is_u16 && limit_op.kind == PIR_OPER_VAL &&
            limit_op.u.val < fn->values.len &&
            fn->values.data[limit_op.u.val].def_block == hdr_bid &&
            fn->values.data[limit_op.u.val].def_inst != PIR_INVALID_ID) {
            PirInstId lz = fn->values.data[limit_op.u.val].def_inst;
            const PirInst *lzins = &fn->insts.data[lz];
            PirType lzt = (lzins->operand_count == 1u)
                          ? lv_op_type(fn, lzins->operands[0])
                          : pir_type_scalar(PIR_SCALAR_VOID);
            if (lzins->op == PIR_OP_ZEXT && lzins->operand_count == 1u &&
                operand_outside_loop(fn, loop, lzins->operands[0]) &&
                lzt.kind == PIR_TYPE_SCALAR &&
                (lzt.u.scalar == PIR_SCALAR_I16 ||
                 lzt.u.scalar == PIR_SCALAR_I8)) {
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

    /* For 2-block loop, verify no unexpected header instructions beyond optional u16 zexts, cmp, br. */
    if (!is_rotated_1blk) {
        for (uint32_t j = 0u; j < hcmp_idx; ++j) {
            PirInstId hid = hdr->insts.data[j];
            if (pir_inst_is_dbg(&fn->insts.data[hid])) continue;
            if (iv_is_u16 && (fn->insts.data[hid].results[0] == iv_hdr_ext || hid == hdr_limit_zext_id)) {
                continue;
            }
            return false;
        }
    }

    PirValueId iv      = hdr->params.data[iv_idx];
    PirType    iv_ty   = fn->values.data[iv].type;
    PirOperand iv_init = ep_term->targets[ep_tidx].args[iv_idx];
    if (back_bt->args[iv_idx].kind != PIR_OPER_VAL) return false;
    PirValueId iv_next = back_bt->args[iv_idx].u.val;
    if (iv_next >= fn->values.len || fn->values.data[iv_next].def_block != body_bid) return false;

    /* Verify IV step in body: +1 (direct add or trunc.i16(add.i32(zext(iv), 1))). */
    PirInstId iv_step_id  = fn->values.data[iv_next].def_inst;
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

    /* Classify remaining header params into optional 1 lockstep secondary IV,
     * up to 4 pointer-stepping IVs (`*p++` / `*p--`), and 1..4 reduction accumulators. */
    bool       has_sec_iv  = false;
    uint32_t   sec_idx     = UINT32_MAX;
    PirValueId sec_iv      = PIR_INVALID_ID;
    PirType    sec_ty      = pir_type_scalar(PIR_SCALAR_VOID);
    PirOperand sec_init;
    memset(&sec_init, 0, sizeof(sec_init));
    PirInstId  sec_step_id = PIR_INVALID_ID;

    LvPtrIv  ptr_ivs[4];
    uint32_t n_ptr_ivs = 0u;
    memset(ptr_ivs, 0, sizeof(ptr_ivs));

    LvRedAcc accs[LV_MAX_RED_ACCS];
    uint32_t n_accs = 0u;
    uint32_t acc_bytes = 0u, vf = 0u;
    bool     any_float = false;
    memset(accs, 0, sizeof(accs));

    int64_t iv0_c = 0;
    bool iv0_is_imm     = op_is_imm_i64(fn, iv_init, &iv0_c);
    bool iv_starts_zero = iv0_is_imm && (iv0_c == 0);
    bool iv0_nonneg     = iv0_is_imm && (iv0_c >= 0);

    for (uint32_t k = 0u; k < hdr_nparams; ++k) {
        if (k == iv_idx) continue;
        PirValueId cv = hdr->params.data[k];
        PirType    ct = fn->values.data[cv].type;
        if (back_bt->args[k].kind != PIR_OPER_VAL) return false;
        PirValueId cn = back_bt->args[k].u.val;
        if (cn >= fn->values.len || fn->values.data[cn].def_block != body_bid ||
            fn->values.data[cn].def_inst == PIR_INVALID_ID) return false;
        PirOperand cinit = ep_term->targets[ep_tidx].args[k];
        if (!operand_outside_loop(fn, loop, cinit)) return false;

        /* Pointer-stepping IV: `p_next = ptr_add p, +/-elem_bytes` (e.g. `*p-- * *b++`). */
        if (ct.kind == PIR_TYPE_SCALAR && ct.u.scalar == PIR_SCALAR_PTR) {
            if (has_sec_iv || iv_is_u16 || n_ptr_ivs >= 4u) return false;
            PirInstId psid = fn->values.data[cn].def_inst;
            const PirInst *ps = &fn->insts.data[psid];
            int64_t sb = 0;
            if (ps->op != PIR_OP_PTR_ADD || ps->operand_count != 2u ||
                (ps->ty.kind == PIR_TYPE_SCALAR && ps->ty.u.scalar == PIR_SCALAR_I32) ||
                ps->operands[0].kind != PIR_OPER_VAL || ps->operands[0].u.val != cv ||
                !op_is_imm_i64(fn, ps->operands[1], &sb)) {
                return false;
            }
            int64_t asb = sb < 0 ? -sb : sb;
            if (asb != 1 && asb != 2 && asb != 4 && asb != 8) return false;
            ptr_ivs[n_ptr_ivs].param_idx  = k;
            ptr_ivs[n_ptr_ivs].ptr_val    = cv;
            ptr_ivs[n_ptr_ivs].next_val   = cn;
            ptr_ivs[n_ptr_ivs].step_id    = psid;
            ptr_ivs[n_ptr_ivs].ptr_ty     = ct;
            ptr_ivs[n_ptr_ivs].init_op    = cinit;
            ptr_ivs[n_ptr_ivs].step_bytes = sb;
            ptr_ivs[n_ptr_ivs].vptr_cur   = PIR_INVALID_ID;
            ptr_ivs[n_ptr_ivs].vptr_next  = PIR_INVALID_ID;
            n_ptr_ivs++;
            continue;
        }

        /* Check if this param is a lockstep +1 secondary IV (at most one, 2-block, iv0 == 0). */
        if (!has_sec_iv && n_ptr_ivs == 0u && !iv_is_u16 && !is_rotated_1blk && iv_starts_zero &&
            ct.kind == PIR_TYPE_SCALAR &&
            (ct.u.scalar == PIR_SCALAR_I32 || ct.u.scalar == PIR_SCALAR_I64)) {
            PirInstId sid = fn->values.data[cn].def_inst;
            const PirInst *ss = &fn->insts.data[sid];
            uint64_t sc = 0u;
            if (ss->op == PIR_OP_ADD && (ss->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                ((ss->operands[0].kind == PIR_OPER_VAL && ss->operands[0].u.val == cv &&
                  op_is_imm_u64(ss->operands[1], &sc) && sc == 1u) ||
                 (ss->operands[1].kind == PIR_OPER_VAL && ss->operands[1].u.val == cv &&
                  op_is_imm_u64(ss->operands[0], &sc) && sc == 1u))) {
                has_sec_iv  = true;
                sec_idx     = k;
                sec_iv      = cv;
                sec_ty      = ct;
                sec_init    = cinit;
                sec_step_id = sid;
                continue;
            }
        }

        if (n_accs >= LV_MAX_RED_ACCS) return false;
        uint32_t ab = 0u, avf = 0u;
        if (!is_vectorizable_elem_type(target, ct, &ab, &avf)) return false;
        if (n_accs == 0u) {
            acc_bytes = ab;
            vf        = avf;
        } else if (ab != acc_bytes || avf != vf) {
            return false;
        }
        LvRedAcc *ra  = &accs[n_accs];
        ra->param_idx = k;
        ra->acc_param = cv;
        ra->acc_next  = cn;
        ra->acc_ty    = ct;
        ra->acc_bytes = ab;
        ra->is_float  = pir_type_is_float(ct);
        ra->acc_init  = cinit;
        if (ra->is_float) any_float = true;
        if (!lv_match_single_red_acc(fn, target, body_bid, ra)) return false;
        n_accs++;
    }
    if (n_accs == 0u) return false;

    const PirValueId addr_iv     = has_sec_iv ? sec_iv : iv;
    const bool       addr_signed = has_sec_iv ? true : is_signed;

    /* Snapshot hdr -> exit edge & check external uses before mutating fn->insts / fn->blocks. */
    PirInstId hdr_term_id = hdr->insts.data[hdr->insts.len - 1u];
    PirBranchTarget h_exit_bt = hbr->targets[h_exit_side];
    if (h_exit_bt.arg_count > 0u) {
        PirOperand *ea = pir_alloc_ops(mod, h_exit_bt.arg_count);
        memcpy(ea, h_exit_bt.args, h_exit_bt.arg_count * sizeof(PirOperand));
        h_exit_bt.args = ea;
    }

    PirValueId orig_exit_accs[LV_MAX_RED_ACCS];
    for (uint32_t a = 0u; a < n_accs; ++a) {
        orig_exit_accs[a] = is_rotated_1blk ? accs[a].acc_next : accs[a].acc_param;
    }
    bool has_direct_acc_ext_use = false;
    if (is_rotated_1blk) {
        if (!lv_exit_bt_can_bypass_hdr_multi(fn, &h_exit_bt, hdr_bid, body_bid,
                                             orig_exit_accs, n_accs)) {
            return false;
        }
        if (lv_has_external_uses_except(fn, hdr_bid, body_bid,
                                        orig_exit_accs, n_accs, &has_direct_acc_ext_use)) {
            return false;
        }
        if (has_direct_acc_ext_use && cfg->preds[exit_bid].len != 1u) return false;
    } else {
        if (!check_no_external_uses(fn, body_bid, NULL)) return false;
        if (has_sec_iv && lv_has_external_uses_except(fn, hdr_bid, body_bid,
                                                      orig_exit_accs, n_accs, NULL)) {
            return false;
        }
    }

    /* Mark the pure body DAG feeding all accumulators (in_dag: 0=none, 1=val, 2=cmp/bool mask). */
    uint32_t nb = is_rotated_1blk ? hcmp_idx : (body->insts.len - 1u);
    uint8_t       *in_dag    = (uint8_t *)calloc(nb + 1u, sizeof(uint8_t));
    uint8_t       *mask_eb   = (uint8_t *)calloc(nb + 1u, sizeof(uint8_t));
    MemAccessDesc *load_desc = (MemAccessDesc *)calloc(nb + 1u, sizeof(MemAccessDesc));
    uint32_t      *load_eb   = (uint32_t *)calloc(nb + 1u, sizeof(uint32_t));
    bool    has_narrow_delta = false;
    int64_t min_narrow_delta = 0;
    int64_t max_narrow_delta = 0;
    bool    has_zext_signed  = false;
    int64_t min_zext_delta   = INT64_MAX;
    typedef struct { PirOperand row_off; bool row_neg; bool is_rev; int64_t min_d; int64_t max_d; } RedNarrowRow;
    RedNarrowRow narrow_rows[24];
    uint32_t     narrow_row_cnt = 0u;
    bool    dag_has_i8        = false;
    bool    dag_has_split_i8  = false;
    bool    dag_has_i16       = false;
    bool    dag_has_split_i16 = false;
    bool    any_red_fwd       = false;
    bool    any_red_rev       = false;
    bool    dag_uses_iv       = false;
    bool    dag_iv_has_direct = false;
    bool    dag_iv_has_ext64  = false;
    bool    dag_iv_has_trunc32 = false;
    const bool eff_signed     = !iv_is_u16 && is_signed;
    const uint16_t pref_bits  = pir_target_prefer_vec_bits(target);
    typedef enum {
        LV_RED_VIV_NONE = 0,
        LV_RED_VIV_DIRECT,
        LV_RED_VIV_EXT64,
        LV_RED_VIV_TRUNC32
    } LvRedVivMode;
    LvRedVivMode  v_iv_mode = LV_RED_VIV_NONE;
    PirScalarType v_iv_sc   = PIR_SCALAR_I64;
    if (!in_dag || !mask_eb || !load_desc || !load_eb) abort();

    {
        /* Seed DAG roots from every accumulator; reject cross-accumulator dependences. */
        for (uint32_t a = 0u; a < n_accs; ++a) {
            LvRedAcc *ra = &accs[a];
            bool found_root = false;
            if (ra->is_fma) {
                PirOperand roots[2] = { ra->fma_a, ra->fma_b };
                for (int r = 0; r < 2; ++r) {
                    if (roots[r].kind == PIR_OPER_VAL) {
                        for (uint32_t b = 0u; b < n_accs; ++b) {
                            if (roots[r].u.val == accs[b].acc_param) goto red_fail;
                        }
                    }
                    if (operand_outside_loop(fn, loop, roots[r])) continue;
                    if (roots[r].kind != PIR_OPER_VAL || roots[r].u.val >= fn->values.len ||
                        fn->values.data[roots[r].u.val].def_block != body_bid) goto red_fail;
                    bool f = false;
                    for (uint32_t j = 0u; j < nb; ++j) {
                        if (fn->insts.data[body->insts.data[j]].results[0] == roots[r].u.val) {
                            if (in_dag[j] == 2u) goto red_fail;
                            in_dag[j] = 1u; f = true; found_root = true; break;
                        }
                    }
                    if (!f) goto red_fail;
                }
            } else if (ra->is_cond_red) {
                if (ra->cond_op.kind != PIR_OPER_VAL || ra->cond_op.u.val >= fn->values.len ||
                    fn->values.data[ra->cond_op.u.val].def_block != body_bid) goto red_fail;
                for (uint32_t b = 0u; b < n_accs; ++b) {
                    if (ra->cond_op.u.val == accs[b].acc_param) goto red_fail;
                }
                for (uint32_t j = 0u; j < nb; ++j) {
                    if (fn->insts.data[body->insts.data[j]].results[0] == ra->cond_op.u.val) {
                        if (in_dag[j] == 1u) goto red_fail;
                        in_dag[j] = 2u;
                        found_root = true;
                        break;
                    }
                }
                if (!found_root) goto red_fail;
                if (ra->rhs.kind == PIR_OPER_VAL) {
                    for (uint32_t b = 0u; b < n_accs; ++b) {
                        if (ra->rhs.u.val == accs[b].acc_param) goto red_fail;
                    }
                }
                if (!operand_outside_loop(fn, loop, ra->rhs)) {
                    if (ra->rhs.kind != PIR_OPER_VAL || ra->rhs.u.val >= fn->values.len ||
                        fn->values.data[ra->rhs.u.val].def_block != body_bid) goto red_fail;
                    bool rf = false;
                    for (uint32_t j = 0u; j < nb; ++j) {
                        if (fn->insts.data[body->insts.data[j]].results[0] == ra->rhs.u.val) {
                            if (in_dag[j] == 2u) goto red_fail;
                            in_dag[j] = 1u; rf = true; break;
                        }
                    }
                    if (!rf) goto red_fail;
                }
            } else {
                if (ra->rhs.kind != PIR_OPER_VAL || ra->rhs.u.val >= fn->values.len ||
                    fn->values.data[ra->rhs.u.val].def_block != body_bid) goto red_fail;
                for (uint32_t b = 0u; b < n_accs; ++b) {
                    if (ra->rhs.u.val == accs[b].acc_param) goto red_fail;
                }
                for (uint32_t j = 0u; j < nb; ++j) {
                    if (fn->insts.data[body->insts.data[j]].results[0] == ra->rhs.u.val) {
                        if (in_dag[j] == 2u) goto red_fail;
                        in_dag[j] = 1u;
                        found_root = true;
                        break;
                    }
                }
            }
            if (!found_root) goto red_fail;
        }

        /* Backward closure over DAG operands */
        uint32_t load_cnt = 0u;
        for (int j = (int)nb - 1; j >= 0; --j) {
            if (!in_dag[j]) continue;
            const PirInst *ins = &fn->insts.data[body->insts.data[j]];
            if (ins->results[1] != PIR_INVALID_ID) goto red_fail;
            if ((ins->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                goto red_fail;
            }
            if (ins->ty.kind != PIR_TYPE_SCALAR) goto red_fail;
            PirScalarType dsc = ins->ty.u.scalar;
            if (in_dag[j] == 2u) {
                /* Mask node: vectorizable CMP or FCMP, or boolean combinator and/or/xor.i8 on masks. */
                if (lv_is_cmp_op(ins->op) && ins->operand_count == 2u) {
                    if (dsc == PIR_SCALAR_I8)  dag_has_i8  = true;
                    if (dsc == PIR_SCALAR_I16) dag_has_i16 = true;
                    PirVecType cvt = vec_type_for_scalar_lane(dsc, vf);
                    if (cvt == PIR_VEC_NONE || pir_vec_bits(cvt) > pref_bits) goto red_fail;
                    if ((dsc == PIR_SCALAR_I8 && vf == 4u) || (dsc == PIR_SCALAR_I16 && vf == 2u)) goto red_fail;
                    if (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U) {
                        if (!pir_type_is_int(ins->ty)) goto red_fail;
                    } else {
                        if (!pir_type_is_float(ins->ty) ||
                            (dsc == PIR_SCALAR_F32 && target && !target->caps.has_hw_vec_f32)) {
                            goto red_fail;
                        }
                    }
                    mask_eb[j] = (uint8_t)(pir_scalar_bits(dsc, 8u) / 8u);
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        PirOperand op = ins->operands[k];
                        if (op.kind == PIR_OPER_VAL) {
                            for (uint32_t b = 0u; b < n_accs; ++b) {
                                if (op.u.val == accs[b].acc_param) goto red_fail;
                            }
                            if (has_sec_iv && op.u.val == sec_iv) goto red_fail;
                            if (op.u.val == iv) {
                                if (iv_is_u16) goto red_fail;
                                dag_uses_iv = true;
                                dag_iv_has_direct = true;
                                continue;
                            }
                        }
                        if (operand_outside_loop(fn, loop, op)) continue;
                        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len ||
                            fn->values.data[op.u.val].def_block != body_bid) goto red_fail;
                        bool found = false;
                        for (uint32_t p = 0u; p < (uint32_t)j; ++p) {
                            if (fn->insts.data[body->insts.data[p]].results[0] == op.u.val) {
                                if (in_dag[p] == 2u) goto red_fail;
                                in_dag[p] = 1u;
                                found = true;
                                break;
                            }
                        }
                        if (!found) goto red_fail;
                    }
                    continue;
                }
                if (dsc == PIR_SCALAR_I8 && ins->operand_count == 2u &&
                    (ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR)) {
                    uint32_t n_mask_ops = 0u;
                    bool has_not_imm1 = false;
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        PirOperand op = ins->operands[k];
                        uint64_t ic = 0u;
                        if (ins->op == PIR_OP_XOR && !has_not_imm1 &&
                            pir_op_const_int(fn, op, &ic) && (ic & 0xFFu) == 1u) {
                            has_not_imm1 = true;
                            continue;
                        }
                        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len ||
                            fn->values.data[op.u.val].def_block != body_bid) goto red_fail;
                        bool found = false;
                        for (uint32_t p = 0u; p < (uint32_t)j; ++p) {
                            if (fn->insts.data[body->insts.data[p]].results[0] == op.u.val) {
                                if (in_dag[p] == 1u) goto red_fail;
                                in_dag[p] = 2u;
                                found = true;
                                n_mask_ops++;
                                break;
                            }
                        }
                        if (!found) goto red_fail;
                    }
                    if (n_mask_ops == 0u) goto red_fail;
                    continue;
                }
                goto red_fail;
            }

            if (dsc == PIR_SCALAR_I8)  dag_has_i8  = true;
            if (dsc == PIR_SCALAR_I16) dag_has_i16 = true;
            PirVecType vt = vec_type_for_scalar_lane(dsc, vf);
            if (vt != PIR_VEC_NONE && pir_vec_bits(vt) > pref_bits) {
                goto red_fail;
            }
            if (vt == PIR_VEC_NONE) {
                if (dsc == PIR_SCALAR_I8 && vf == 4u && acc_bytes == 4u) {
                    dag_has_split_i8 = true;
                } else if (dsc == PIR_SCALAR_I16 && vf == 2u && acc_bytes == 8u) {
                    dag_has_split_i16 = true;
                } else {
                    goto red_fail;
                }
            }

            if (lv_is_cmp_op(ins->op)) goto red_fail; /* cmp mask used as non-select value */

            if (ins->op == PIR_OP_LOAD) {
                uint32_t eb = pir_scalar_bits(dsc, 8u) / 8u;
                bool matched_ptr_iv = false;
                if (n_ptr_ivs > 0u) {
                    uint32_t matched_pi = 0u, ptr_stride = 1u;
                    int64_t  ptr_delta  = 0;
                    PirOperand ptr_row;
                    bool ptr_has_row = false;
                    PirInstId off_pa = PIR_INVALID_ID;
                    if (lv_match_ptr_iv_access(fn, loop, body_bid, ptr_ivs, n_ptr_ivs, eb,
                                               ins->operands[0], &matched_pi, &ptr_stride,
                                               &ptr_delta, &ptr_row, &ptr_has_row, &off_pa) &&
                        ptr_stride == 1u && !ptr_has_row) {
                        bool ptr_rev = (ptr_ivs[matched_pi].step_bytes < 0);
                        if (ptr_rev) any_red_rev = true;
                        else         any_red_fwd = true;
                        load_desc[j].base         = ptr_ivs[matched_pi].init_op;
                        load_desc[j].is_rev       = ptr_rev;
                        load_desc[j].delta        = ptr_delta;
                        load_desc[j].ptr_iv_plus1 = (uint8_t)(matched_pi + 1u);
                        matched_ptr_iv = true;
                    }
                }
                if (matched_ptr_iv) {
                    /* handled via pointer-stepping IV */
                } else if (iv_is_u16) {
                    if (!red_match_load_ptr(mod, fn, loop, body_bid, iv, true, is_signed, eb,
                                            ins->operands[0], &load_desc[j].base)) {
                        goto red_fail;
                    }
                    any_red_fwd = true;
                } else {
                    PirOperand base, row_off, row_off2;
                    memset(&row_off2, 0, sizeof(row_off2));
                    bool has_row_off = false, row_neg = false, narrow_shift = false, zext_signed = false;
                    bool has_row_off2 = false, row_neg2 = false, is_rev = false;
                    uint8_t row_shift = 0u;
                    uint32_t elem_stride = 1u, narrow_scale = 1u;
                    int64_t delta = 0, narrow_delta = 0, var_delta = 0;
                    PirInstId pa_id, pa2_id, pa3_id, pa4_id, off1, off2, off3, off4, off5, off6, off7;
                    if (!match_unit_stride_ptr(mod, fn, loop, body_bid, addr_iv, addr_signed, eb,
                                               false, ins->operands[0],
                                               &base, &row_off, &has_row_off, &row_neg,
                                               &row_off2, &has_row_off2, &row_neg2, &row_shift, &elem_stride,
                                               &is_rev, &delta, &narrow_delta, &var_delta,
                                               &narrow_shift, &narrow_scale,
                                               &zext_signed, &pa_id, &pa2_id, &pa3_id, &pa4_id,
                                               &off1, &off2, &off3, &off4, &off5, &off6, &off7)) {
                        goto red_fail;
                    }
                    (void)pa3_id; (void)pa4_id; (void)off7;
                    if (elem_stride != 1u || narrow_scale > 1u) goto red_fail;
                    if (is_rev && has_sec_iv) goto red_fail;
                    if (is_rev) any_red_rev = true;
                    else        any_red_fwd = true;
                    PirType rot = lv_op_type(fn, row_off);
                    if (narrow_shift && (has_row_off || is_rev)) {
                        if (has_sec_iv || iv_is_u16 || !is_signed || zext_signed ||
                            iv_ty.u.scalar != PIR_SCALAR_I32 ||
                            (has_row_off && (rot.kind != PIR_TYPE_SCALAR || rot.u.scalar != PIR_SCALAR_I32))) {
                            goto red_fail;
                        }
                        if (var_delta != 0) {
                            has_narrow_delta = true;
                            if (var_delta < min_narrow_delta) min_narrow_delta = var_delta;
                            if (var_delta > max_narrow_delta) max_narrow_delta = var_delta;
                        }
                        PirOperand eff_ro = has_row_off
                            ? row_off
                            : pir_op_imm_i(0u, false, pir_type_scalar(PIR_SCALAR_I32));
                        uint32_t ri = 0u;
                        for (; ri < narrow_row_cnt; ++ri) {
                            if (narrow_rows[ri].row_neg == row_neg &&
                                narrow_rows[ri].is_rev == is_rev &&
                                ((!has_row_off && narrow_rows[ri].row_off.kind == PIR_OPER_IMM_INT) ||
                                 (has_row_off && narrow_rows[ri].row_off.kind == PIR_OPER_VAL &&
                                  op_same_base(narrow_rows[ri].row_off, eff_ro)))) break;
                        }
                        if (ri == narrow_row_cnt) {
                            if (narrow_row_cnt >= 24u) goto red_fail;
                            narrow_rows[ri].row_off = eff_ro;
                            narrow_rows[ri].row_neg = row_neg;
                            narrow_rows[ri].is_rev  = is_rev;
                            narrow_rows[ri].min_d   = 0;
                            narrow_rows[ri].max_d   = 0;
                            narrow_row_cnt++;
                        }
                        if (narrow_delta < narrow_rows[ri].min_d) narrow_rows[ri].min_d = narrow_delta;
                        if (narrow_delta > narrow_rows[ri].max_d) narrow_rows[ri].max_d = narrow_delta;
                    } else {
                        if (is_rev && zext_signed) goto red_fail;
                        if (zext_signed) {
                            has_zext_signed = true;
                            int64_t zd = narrow_shift ? narrow_delta : 0;
                            if (zd < min_zext_delta) min_zext_delta = zd;
                            if (narrow_shift && narrow_delta > 0) {
                                has_narrow_delta = true;
                                if (narrow_delta > max_narrow_delta) max_narrow_delta = narrow_delta;
                            }
                        }
                        if (narrow_shift && narrow_delta != 0) {
                            has_narrow_delta = true;
                            if (narrow_delta < min_narrow_delta) min_narrow_delta = narrow_delta;
                            if (narrow_delta > max_narrow_delta) max_narrow_delta = narrow_delta;
                        }
                    }
                    load_desc[j].base         = base;
                    load_desc[j].row_off      = row_off;
                    load_desc[j].has_row_off  = has_row_off;
                    load_desc[j].row_neg      = row_neg;
                    load_desc[j].row_off2     = row_off2;
                    load_desc[j].has_row_off2 = has_row_off2;
                    load_desc[j].row_neg2     = row_neg2;
                    load_desc[j].row_shift    = row_shift;
                    load_desc[j].is_rev       = is_rev;
                    load_desc[j].delta        = delta;
                }
                load_desc[j].elem_bytes = eb;
                load_eb[j] = eb;
                load_cnt++;
                continue;
            }
            bool ok_op = false;
            if (ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) {
                PirType st = (ins->operand_count == 1u)
                             ? lv_op_type(fn, ins->operands[0])
                             : pir_type_scalar(PIR_SCALAR_VOID);
                if (ins->operand_count == 1u && st.kind == PIR_TYPE_SCALAR &&
                    pir_type_is_int(st) && pir_type_is_int(ins->ty)) {
                    if (st.u.scalar == PIR_SCALAR_I8)  dag_has_i8  = true;
                    if (st.u.scalar == PIR_SCALAR_I16) dag_has_i16 = true;
                    PirVecType svt = vec_type_for_scalar_lane(st.u.scalar, vf);
                    if (svt != PIR_VEC_NONE && pir_vec_bits(svt) <= pref_bits) {
                        ok_op = true;
                    } else if (st.u.scalar == PIR_SCALAR_I8 && vf == 4u && acc_bytes == 4u &&
                               (dsc == PIR_SCALAR_I16 || dsc == PIR_SCALAR_I32)) {
                        dag_has_split_i8 = true;
                        ok_op = true;
                    } else if (st.u.scalar == PIR_SCALAR_I16 && vf == 2u && acc_bytes == 8u &&
                               (dsc == PIR_SCALAR_I32 || dsc == PIR_SCALAR_I64)) {
                        dag_has_split_i16 = true;
                        ok_op = true;
                    }
                }
            } else if (ins->op == PIR_OP_TRUNC) {
                PirType st = (ins->operand_count == 1u)
                             ? lv_op_type(fn, ins->operands[0])
                             : pir_type_scalar(PIR_SCALAR_VOID);
                if (ins->operand_count == 1u && st.kind == PIR_TYPE_SCALAR &&
                    pir_type_is_int(st) && pir_type_is_int(ins->ty) &&
                    !(dsc == PIR_SCALAR_I8 && vf == 4u) &&
                    !(dsc == PIR_SCALAR_I16 && vf == 2u)) {
                    PirVecType svt = vec_type_for_scalar_lane(st.u.scalar, vf);
                    PirVecType dvt = vec_type_for_scalar_lane(dsc, vf);
                    bool is_iv_tr32 = (!iv_is_u16 && iv_ty.u.scalar == PIR_SCALAR_I64 &&
                                       dsc == PIR_SCALAR_I32 &&
                                       ins->operands[0].kind == PIR_OPER_VAL &&
                                       ins->operands[0].u.val == iv);
                    if ((svt != PIR_VEC_NONE && pir_vec_bits(svt) <= pref_bits &&
                         dvt != PIR_VEC_NONE && pir_vec_bits(dvt) <= pref_bits) ||
                        (is_iv_tr32 && dvt != PIR_VEC_NONE && pir_vec_bits(dvt) <= pref_bits)) {
                        ok_op = true;
                    }
                }
            } else if (ins->op == PIR_OP_SITOFP || ins->op == PIR_OP_UITOFP) {
                PirType st = (ins->operand_count == 1u)
                             ? lv_op_type(fn, ins->operands[0])
                             : pir_type_scalar(PIR_SCALAR_VOID);
                if (ins->operand_count == 1u && st.kind == PIR_TYPE_SCALAR &&
                    pir_type_is_int(st) && pir_type_is_float(ins->ty) &&
                    !(dsc == PIR_SCALAR_F32 && target && !target->caps.has_hw_vec_f32)) {
                    uint32_t sbits = pir_scalar_bits(st.u.scalar, 8u);
                    uint32_t dbits = pir_scalar_bits(dsc, 8u);
                    if (st.u.scalar == PIR_SCALAR_I8)  dag_has_i8  = true;
                    if (st.u.scalar == PIR_SCALAR_I16) dag_has_i16 = true;
                    if ((sbits == dbits && (dbits == 32u || dbits == 64u)) ||
                        (dbits == 32u && (sbits == 8u || sbits == 16u))) {
                        PirVecType svt = vec_type_for_scalar_lane(st.u.scalar, vf);
                        if (svt != PIR_VEC_NONE && pir_vec_bits(svt) <= pref_bits) {
                            ok_op = true;
                        } else if (st.u.scalar == PIR_SCALAR_I8 && vf == 4u && acc_bytes == 4u) {
                            dag_has_split_i8 = true;
                            ok_op = true;
                        }
                    }
                }
            } else if (ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) {
                if (pir_type_is_int(ins->ty) && ins->operand_count == 2u) {
                    if (operand_outside_loop(fn, loop, ins->operands[1])) {
                        ok_op = true;
                    } else {
                        uint32_t sh_eb = pir_scalar_bits(dsc, 8u) / 8u;
                        uint32_t sh_vb = (vt != PIR_VEC_NONE) ? (pir_vec_bits(vt) / 8u) : 8u;
                        if (lv_has_hw_var_vec_shift(target, ins->op, sh_eb, sh_vb)) {
                            ok_op = true;
                        }
                    }
                }
            } else if (ins->op == PIR_OP_SELECT) {
                if (ins->operand_count == 3u &&
                    (pir_type_is_int(ins->ty) || pir_type_is_float(ins->ty)) &&
                    !(dsc == PIR_SCALAR_F32 && target && !target->caps.has_hw_vec_f32) &&
                    !(dsc == PIR_SCALAR_I8 && vf == 4u) &&
                    !(dsc == PIR_SCALAR_I16 && vf == 2u)) {
                    ok_op = true;
                }
            } else if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL ||
                       ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR ||
                       ins->op == PIR_OP_FADD || ins->op == PIR_OP_FSUB || ins->op == PIR_OP_FMUL ||
                       ins->op == PIR_OP_FNEG ||
                       (ins->op == PIR_OP_FABS && target && target->caps.has_hw_vec_fabs) ||
                       (ins->op == PIR_OP_FMA && target->caps.has_hw_vec_fma)) {
                if (ins->op == PIR_OP_MUL) {
                    if (dsc == PIR_SCALAR_I8) {
                        ok_op = false;
                    } else if (dsc == PIR_SCALAR_I64 && target && !target->caps.has_hw_vec_i64_mul) {
                        ok_op = (target->arch == PIR_ARCH_ARM64 && vf == 2u &&
                                 lv_is_widening_i64_mul(fn, ins, NULL));
                    } else if (dsc == PIR_SCALAR_I32 && vf == 2u && target &&
                               target->arch == PIR_ARCH_X86_64 && !target->caps.has_sse4_1) {
                        /* Baseline SSE2 lacks pmulld; emulated mul.v2i32 + sext.v2i64 in i64
                         * reductions (e.g. i16*i16 -> i64 FIR/MAC) costs ~28 insns per 4 MACs. */
                        ok_op = false;
                    } else {
                        ok_op = true;
                    }
                } else {
                    ok_op = true;
                }
            }
            if (!ok_op) goto red_fail;

            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                PirOperand op = ins->operands[k];
                bool is_sel_cond = (ins->op == PIR_OP_SELECT && k == 0u);
                if (op.kind == PIR_OPER_VAL) {
                    for (uint32_t b = 0u; b < n_accs; ++b) {
                        if (op.u.val == accs[b].acc_param) goto red_fail; /* extra acc dependence */
                    }
                    if (has_sec_iv && op.u.val == sec_iv) goto red_fail;
                    if (op.u.val == iv) {
                        if (iv_is_u16 || is_sel_cond) goto red_fail;
                        dag_uses_iv = true;
                        bool is_exact_ext64 =
                            (iv_ty.u.scalar == PIR_SCALAR_I32 &&
                             (ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) &&
                             ins->operand_count == 1u &&
                             dsc == PIR_SCALAR_I64 &&
                             (ins->op == PIR_OP_SEXT ? eff_signed : (!eff_signed || iv0_nonneg)));
                        bool is_tr32 =
                            (iv_ty.u.scalar == PIR_SCALAR_I64 &&
                             ins->op == PIR_OP_TRUNC &&
                             ins->operand_count == 1u &&
                             dsc == PIR_SCALAR_I32);
                        if (is_exact_ext64)  dag_iv_has_ext64   = true;
                        else if (is_tr32)    dag_iv_has_trunc32 = true;
                        else                 dag_iv_has_direct  = true;
                        continue;
                    }
                }
                if (!is_sel_cond && operand_outside_loop(fn, loop, op)) continue;
                if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len ||
                    fn->values.data[op.u.val].def_block != body_bid) goto red_fail;
                bool found = false;
                for (uint32_t p = 0u; p < (uint32_t)j; ++p) {
                    if (fn->insts.data[body->insts.data[p]].results[0] == op.u.val) {
                        uint8_t want = is_sel_cond ? 2u : 1u;
                        if (in_dag[p] != 0u && in_dag[p] != want) goto red_fail;
                        in_dag[p] = want;
                        found = true;
                        break;
                    }
                }
                if (!found) goto red_fail;
            }
        }
        if (load_cnt == 0u || load_cnt > 8u) goto red_fail;
        /* Compute mask element byte widths bottom-up for boolean mask combinators. */
        for (uint32_t j = 0u; j < nb; ++j) {
            if (in_dag[j] != 2u || mask_eb[j] != 0u) continue;
            const PirInst *ins = &fn->insts.data[body->insts.data[j]];
            uint8_t meb = 0u;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                PirOperand op = ins->operands[k];
                if (op.kind != PIR_OPER_VAL) continue;
                for (uint32_t p = 0u; p < j; ++p) {
                    if (fn->insts.data[body->insts.data[p]].results[0] == op.u.val) {
                        if (mask_eb[p] > meb) meb = mask_eb[p];
                        break;
                    }
                }
            }
            if (meb == 0u) goto red_fail;
            mask_eb[j] = meb;
        }
        if (dag_uses_iv) {
            if (dag_iv_has_ext64 && !dag_iv_has_direct && !dag_iv_has_trunc32) {
                v_iv_mode = LV_RED_VIV_EXT64;
                v_iv_sc   = PIR_SCALAR_I64;
            } else if (dag_iv_has_trunc32 && !dag_iv_has_direct && !dag_iv_has_ext64) {
                v_iv_mode = LV_RED_VIV_TRUNC32;
                v_iv_sc   = PIR_SCALAR_I32;
            } else {
                v_iv_mode = LV_RED_VIV_DIRECT;
                v_iv_sc   = iv_ty.u.scalar;
            }
            PirVecType iv_vt = vec_type_for_scalar_lane(v_iv_sc, vf);
            if (iv_vt == PIR_VEC_NONE || pir_vec_bits(iv_vt) > pref_bits) {
                goto red_fail;
            }
        }

        /* Strict allowlist over every instruction in body: reject any untracked side effect,
         * trapping op, non-DAG memory op, atomic, fence, call, alloca, va_*, stack*, or assume. */
        for (uint32_t j = 0u; j < nb; ++j) {
            PirInstId iid = body->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->results[1] != PIR_INVALID_ID) goto red_fail;
            if ((ins->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                goto red_fail;
            }
            if (pir_inst_is_dbg(ins)) continue;
            bool is_acc_inst = false;
            for (uint32_t a = 0u; a < n_accs; ++a) {
                if (iid == accs[a].red_inst_id || iid == accs[a].red_cmp_id ||
                    iid == accs[a].cond_inner_id ||
                    iid == accs[a].acc_ext_id  || iid == accs[a].red_trunc_id ||
                    iid == accs[a].rhs_ext_id) {
                    is_acc_inst = true;
                    break;
                }
            }
            if (is_acc_inst) {
                if (in_dag[j] != 0u) goto red_fail;
                continue;
            }
            /* No non-reduction body instruction may read an accumulator param or private red result. */
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind != PIR_OPER_VAL) continue;
                PirValueId uv = ins->operands[oi].u.val;
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    if (uv == accs[a].acc_param || uv == accs[a].acc_next) goto red_fail;
                    if (accs[a].cond_inner_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].cond_inner_id].results[0] == uv) goto red_fail;
                    if (accs[a].acc_ext_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].acc_ext_id].results[0] == uv) goto red_fail;
                    if (accs[a].red_cmp_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].red_cmp_id].results[0] == uv) goto red_fail;
                    if (accs[a].red_inst_id != PIR_INVALID_ID &&
                        fn->insts.data[accs[a].red_inst_id].results[0] == uv) goto red_fail;
                }
            }
            if (in_dag[j] ||
                iid == iv_step_id || iid == iv_trunc_id || iid == sec_step_id) {
                continue;
            }
            bool is_ptr_step = false;
            for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                if (iid == ptr_ivs[pi].step_id) { is_ptr_step = true; break; }
            }
            if (is_ptr_step) continue;
            if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) == 0u) {
                goto red_fail;
            }
        }
    }

    /* Emit vectorized 1x/2x/4x-unrolled reduction loop: guard -> vpre -> vhdr -> vbody -> vexit -> orig hdr! */
    {
        bool wide_regs = (target && target->caps.alloc_fpr >= 24u);
        uint32_t unroll;
        if (dag_has_split_i8 || dag_has_split_i16) {
            if (n_accs > 2u && !wide_regs) goto red_fail;
            unroll = 2u;
        } else if (n_accs >= 3u) {
            unroll = (wide_regs && cl.body_real <= 32u) ? 2u : 1u;
        } else if (n_accs == 2u) {
            unroll = 2u;
        } else if (any_red_rev || (dag_has_i16 && acc_bytes == 4u && !any_float)) {
            /* Reverse-indexed FIR & widening i16->i32 dot-products (e.g. 8/10/12/16-tap DSP
             * filters) use step=8 so short runtime-order FIR loops enter the vector loop and
             * lower cleanly to NEON rev64 + smlal / AVX2 vpmovsxwd + vpaddd. */
            unroll = (vf <= 4u) ? 2u : 1u;
        } else if (any_float && vf * acc_bytes <= 16u && target && target->caps.has_hw_vec_fma) {
            /* 128-bit FP reductions use 4 independent accumulators to hide FMA latency. */
            unroll = 4u;
        } else if (!any_float && wide_regs &&
                   ((cl.body_real <= 16u && vf >= 4u) ||
                    (dag_uses_iv && cl.body_real <= 20u && vf * acc_bytes <= 16u))) {
            /* Small integer reductions (and 128-bit IV-dependent reductions such as ZFP
             * bit-plane packing) use 4 independent accumulators to hide shift/mul/add latency. */
            unroll = 4u;
        } else {
            unroll = 2u;
        }

        /* Step down unroll (4 -> 2 -> 1) and vector width (512 -> 256 -> 128 bits) if constant trip
         * count is < unroll*vf, provided all DAG ops remain representable at the narrower width. */
        uint32_t min_vf = 16u / acc_bytes;
        uint64_t const_trips = 0u;
        bool has_const_trips = loop_const_trip_count(fn, iv_ty, eff_signed, is_inclusive,
                                                     iv_init, limit_outside_op, false, &const_trips);
        while (has_const_trips && const_trips < (uint64_t)(unroll * vf)) {
            if (!dag_has_split_i8 && !dag_has_split_i16 && unroll > 1u) {
                unroll /= 2u;
                continue;
            }
            if (vf <= min_vf) goto red_fail;
            uint32_t next_vf = vf / 2u;
            bool next_split_i8  = (dag_has_i8  && next_vf == 4u && acc_bytes == 4u);
            bool next_split_i16 = (dag_has_i16 && next_vf == 2u && acc_bytes == 8u);
            if ((next_split_i8 || next_split_i16) && unroll != 2u) goto red_fail;
            bool dag_ok = true;
            if (dag_uses_iv) {
                PirVecType next_iv_vt = vec_type_for_scalar_lane(v_iv_sc, next_vf);
                if (next_iv_vt == PIR_VEC_NONE || pir_vec_bits(next_iv_vt) > pref_bits) {
                    dag_ok = false;
                }
            }
            for (uint32_t a = 0u; a < n_accs && dag_ok; ++a) {
                if (vec_type_for_scalar_lane(accs[a].acc_ty.u.scalar, next_vf) == PIR_VEC_NONE) {
                    dag_ok = false;
                }
            }
            for (uint32_t j = 0u; j < nb && dag_ok; ++j) {
                if (!in_dag[j]) continue;
                const PirInst *dins = &fn->insts.data[body->insts.data[j]];
                PirScalarType dsc = dins->ty.u.scalar;
                PirVecType nvt = vec_type_for_scalar_lane(dsc, next_vf);
                if (in_dag[j] == 2u) {
                    PirScalarType msc = (mask_eb[j] == 1u) ? PIR_SCALAR_I8
                                      : (mask_eb[j] == 2u) ? PIR_SCALAR_I16
                                      : (mask_eb[j] == 4u) ? PIR_SCALAR_I32 : PIR_SCALAR_I64;
                    PirVecType mvt = vec_type_for_scalar_lane(msc, next_vf);
                    if (mvt == PIR_VEC_NONE || pir_vec_bits(mvt) > pref_bits) {
                        dag_ok = false;
                    }
                    continue;
                }
                if ((next_split_i8 && dsc == PIR_SCALAR_I8 &&
                     (dins->op == PIR_OP_SELECT || dins->op == PIR_OP_TRUNC)) ||
                    (next_split_i16 && dsc == PIR_SCALAR_I16 &&
                     (dins->op == PIR_OP_SELECT || dins->op == PIR_OP_TRUNC))) {
                    dag_ok = false;
                } else if (nvt == PIR_VEC_NONE &&
                    !(next_split_i8 && dsc == PIR_SCALAR_I8) &&
                    !(next_split_i16 && dsc == PIR_SCALAR_I16)) {
                    dag_ok = false;
                } else if ((dins->op == PIR_OP_SHL || dins->op == PIR_OP_SHR || dins->op == PIR_OP_SAR) &&
                           !operand_outside_loop(fn, loop, dins->operands[1])) {
                    uint32_t sh_eb = pir_scalar_bits(dsc, 8u) / 8u;
                    uint32_t next_sh_vb = (nvt != PIR_VEC_NONE) ? (pir_vec_bits(nvt) / 8u) : 8u;
                    if (!lv_has_hw_var_vec_shift(target, dins->op, sh_eb, next_sh_vb)) {
                        dag_ok = false;
                    }
                } else if (dins->op == PIR_OP_SEXT || dins->op == PIR_OP_ZEXT ||
                           dins->op == PIR_OP_TRUNC ||
                           dins->op == PIR_OP_SITOFP || dins->op == PIR_OP_UITOFP) {
                    bool fused_iv_cast =
                        (dins->operands[0].kind == PIR_OPER_VAL && dins->operands[0].u.val == iv &&
                         ((v_iv_mode == LV_RED_VIV_EXT64 &&
                           (dins->op == PIR_OP_SEXT || dins->op == PIR_OP_ZEXT) &&
                           dsc == PIR_SCALAR_I64) ||
                          (v_iv_mode == LV_RED_VIV_TRUNC32 &&
                           dins->op == PIR_OP_TRUNC &&
                           dsc == PIR_SCALAR_I32)));
                    if (!fused_iv_cast) {
                        PirType st = lv_op_type(fn, dins->operands[0]);
                        if (st.kind != PIR_TYPE_SCALAR ||
                            (vec_type_for_scalar_lane(st.u.scalar, next_vf) == PIR_VEC_NONE &&
                             !(next_split_i8 && st.u.scalar == PIR_SCALAR_I8) &&
                             !(next_split_i16 && st.u.scalar == PIR_SCALAR_I16))) {
                            dag_ok = false;
                        }
                    }
                }
            }
            if (!dag_ok) goto red_fail;
            vf = next_vf;
            if (next_split_i8)  dag_has_split_i8  = true;
            if (next_split_i16) dag_has_split_i16 = true;
        }
        if (has_const_trips && const_trips <= 32u &&
            lv_has_tiny_alloca_scalar_bridge(fn, cfg, loop, body_bid,
                                             target ? target->ptr_bytes : 8u)) {
            goto red_fail;
        }
        uint64_t exact_trips = 0u;
        bool exact_const = (!iv_is_u16 && !has_sec_iv && n_ptr_ivs == 0u &&
                            !has_narrow_delta && !has_zext_signed &&
                            narrow_row_cnt == 0u &&
                            loop_const_trip_count(fn, iv_ty, eff_signed, is_inclusive,
                                                  iv_init, limit_outside_op, true, &exact_trips));
        if (!dag_has_split_i8 && !dag_has_split_i16 &&
            exact_const && exact_trips <= 64u && unroll > 1u &&
            (exact_trips % (uint64_t)vf) == 0u &&
            (exact_trips % (uint64_t)(vf * unroll)) != 0u) {
            while (unroll > 1u && (exact_trips % (uint64_t)(vf * unroll)) != 0u) {
                unroll /= 2u;
            }
        }
        const uint32_t step = unroll * vf;
        const bool red_rev_lanes = any_red_rev &&
            (any_red_fwd || dag_has_split_i8 || dag_has_split_i16 || dag_uses_iv);

        const uint32_t sline  = hcmp->src_line;
        PirType i64_ty  = pir_type_scalar(PIR_SCALAR_I64);
        PirType i8_ty   = pir_type_scalar(PIR_SCALAR_I8);
        PirType void_ty = pir_type_scalar(PIR_SCALAR_VOID);
        PirType acc_vtys[LV_MAX_RED_ACCS];
        for (uint32_t a = 0u; a < n_accs; ++a) {
            acc_vtys[a] = pir_type_vec(vec_type_for_scalar_lane(accs[a].acc_ty.u.scalar, vf));
        }

        bool bypass_hdr = (exact_const && exact_trips >= (uint64_t)step &&
                           (exact_trips % (uint64_t)step) == 0u &&
                           !lv_has_external_uses_except(fn, hdr_bid, body_bid, orig_exit_accs, n_accs, NULL) &&
                           lv_exit_bt_can_bypass_hdr_multi(fn, &h_exit_bt, hdr_bid, body_bid,
                                                           orig_exit_accs, n_accs));

        PirInstId *body_iids = (PirInstId *)malloc((nb > 0u ? nb : 1u) * sizeof(PirInstId));
        if (!body_iids) abort();
        for (uint32_t j = 0u; j < nb; ++j) body_iids[j] = body->insts.data[j];
        uint32_t orig_nvals = fn->values.len;

        PirBlockId guard_bid = pir_fn_new_block(mod, fn, "rv_guard", sline);
        PirBlockId vpre_bid  = pir_fn_new_block(mod, fn, "rv_pre", sline);
        PirBlockId vhdr_bid  = pir_fn_new_block(mod, fn, "rv_hdr", sline);
        PirBlockId vbody_bid = pir_fn_new_block(mod, fn, "rv_body", sline);
        PirBlockId vexit_bid = pir_fn_new_block(mod, fn, bypass_hdr ? "rv_done" : "rv_exit", sline);

        /* Redirect entry_pred -> guard_bid */
        fn->insts.data[ep_term_id].targets[ep_tidx].target    = guard_bid;
        fn->insts.data[ep_term_id].targets[ep_tidx].arg_count = 0u;
        fn->insts.data[ep_term_id].targets[ep_tidx].args      = NULL;

        /* Promote iv_init to i64 in guard_bid */
        PirOperand iv0_64 = red_widen_to_i64(mod, fn, guard_bid, iv_init, iv_ty, eff_signed, "rv_iv0", sline);
        PirValueId vend    = PIR_INVALID_ID;
        PirValueId rem_cnt = PIR_INVALID_ID;
        PirValueId nvec    = PIR_INVALID_ID;
        if (bypass_hdr) {
            PirInst gj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
            gj.targets[0].target    = vpre_bid;
            gj.targets[0].arg_count = 0u;
            pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gj);

            vend = lv_emit_bin(mod, fn, vpre_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                               iv0_64, pir_op_imm_i(exact_trips, false, i64_ty), "rv_end", sline);
        } else {
        PirType lim_src_ty = lv_op_type(fn, limit_outside_op);
        PirOperand lim_64 = red_widen_to_i64(mod, fn, guard_bid, limit_outside_op, lim_src_ty, eff_signed, "rv_lim", sline);

        /* Check ordering (iv0_64 < lim_64, or <= for inclusive), inclusive MAX_VAL guard, and count >= step. */
        PirValueId c_ord = lv_emit_bin(mod, fn, guard_bid,
                                       eff_signed
                                           ? (is_inclusive ? PIR_OP_CMP_LE_S : PIR_OP_CMP_LT_S)
                                           : (is_inclusive ? PIR_OP_CMP_LE_U : PIR_OP_CMP_LT_U),
                                       i64_ty, i8_ty, PIR_FLAG_NONE, iv0_64, lim_64, "rv_ord", sline);

        PirValueId diff = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                      lim_64, iv0_64, "rv_diff", sline);

        rem_cnt = diff;
        PirValueId c_max = PIR_INVALID_ID;
        if (is_inclusive) {
            uint64_t max_val = 0u;
            if (iv_is_u16) {
                max_val = 0xFFFFULL;
            } else if (iv_ty.u.scalar == PIR_SCALAR_I32) {
                max_val = eff_signed ? 0x7FFFFFFFULL : 0xFFFFFFFFULL;
            } else {
                max_val = eff_signed ? 0x7FFFFFFFFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
            }
            c_max = lv_emit_bin(mod, fn, guard_bid,
                                eff_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U,
                                i64_ty, i8_ty, PIR_FLAG_NONE,
                                lim_64, pir_op_imm_i(max_val, false, i64_ty), "rv_max", sline);
            rem_cnt = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                  pir_op_val(diff, i64_ty), pir_op_imm_i(1u, false, i64_ty), "rv_cnt", sline);
        }

        PirValueId c_ge = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(rem_cnt, i64_ty), pir_op_imm_i((uint64_t)step, false, i64_ty),
                                      "rv_ge", sline);

        PirValueId c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(c_ord, i8_ty), pir_op_val(c_ge, i8_ty), "rv_go", sline);
        if (c_max != PIR_INVALID_ID) {
            c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                               pir_op_val(c_go, i8_ty), pir_op_val(c_max, i8_ty), "rv_gom", sline);
        }

        /* Guard against i32 wraparound for narrow delta / zext / secondary lockstep i32 IV. */
        if (has_sec_iv && sec_ty.u.scalar == PIR_SCALAR_I32) {
            PirOperand s0_64 = pir_op_val(
                lv_emit_un(mod, fn, guard_bid, PIR_OP_SEXT, i64_ty, i64_ty, sec_init, "rv_s0", sline), i64_ty);
            PirValueId c_sm = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                          pir_op_val(rem_cnt, i64_ty),
                                          pir_op_imm_i(UINT64_C(0x7FFFFFFF), false, i64_ty), "rv_sm", sline);
            int64_t lo_adj = has_narrow_delta ? min_narrow_delta : 0;
            int64_t hi_adj = (has_narrow_delta ? max_narrow_delta : 0) - 1;
            int64_t lo_lim = -2147483648LL - lo_adj;
            if (has_zext_signed && -min_zext_delta > lo_lim) lo_lim = -min_zext_delta;
            PirValueId c_slo = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                           s0_64, pir_op_imm_i(lo_lim < 0 ? (uint64_t)(-lo_lim) : (uint64_t)lo_lim, lo_lim < 0, i64_ty),
                                           "rv_slo", sline);
            PirValueId end_s = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                           s0_64, pir_op_val(rem_cnt, i64_ty), "rv_send", sline);
            PirValueId c_shi = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                           pir_op_val(end_s, i64_ty),
                                           pir_op_imm_i((uint64_t)(2147483647LL - hi_adj), false, i64_ty), "rv_shi", sline);
            PirValueId c_s1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                          pir_op_val(c_sm, i8_ty), pir_op_val(c_slo, i8_ty), "rv_s1", sline);
            PirValueId c_s2 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                          pir_op_val(c_s1, i8_ty), pir_op_val(c_shi, i8_ty), "rv_s2", sline);
            c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                               pir_op_val(c_go, i8_ty), pir_op_val(c_s2, i8_ty), "rv_gos", sline);
        } else if (!has_sec_iv && (has_narrow_delta || has_zext_signed) && iv_ty.u.scalar == PIR_SCALAR_I32) {
            int64_t lo_adj = has_narrow_delta ? min_narrow_delta : 0;
            int64_t hi_adj = (has_narrow_delta ? max_narrow_delta : 0) - 1;
            int64_t lo_lim = eff_signed ? (-2147483648LL - lo_adj) : (-lo_adj);
            if (eff_signed && has_zext_signed && -min_zext_delta > lo_lim) lo_lim = -min_zext_delta;
            int64_t hi_lim = (eff_signed ? 2147483647LL : 4294967295LL) - hi_adj;
            PirValueId c_dlo = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                           iv0_64, pir_op_imm_i(lo_lim < 0 ? (uint64_t)(-lo_lim) : (uint64_t)lo_lim, lo_lim < 0, i64_ty),
                                           "rv_dlo", sline);
            PirValueId end_i = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                           iv0_64, pir_op_val(rem_cnt, i64_ty), "rv_iend", sline);
            PirValueId c_dhi = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                           pir_op_val(end_i, i64_ty),
                                           pir_op_imm_i((uint64_t)hi_lim, false, i64_ty), "rv_dhi", sline);
            PirValueId c_db = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                          pir_op_val(c_dlo, i8_ty), pir_op_val(c_dhi, i8_ty), "rv_db", sline);
            c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                               pir_op_val(c_go, i8_ty), pir_op_val(c_db, i8_ty), "rv_god", sline);
        }
        if (narrow_row_cnt > 0u && iv_ty.u.scalar == PIR_SCALAR_I32) {
            PirValueId end_i = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                           iv0_64, pir_op_val(rem_cnt, i64_ty), "rv_rend", sline);
            PirValueId end_m1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                            pir_op_val(end_i, i64_ty), pir_op_imm_i(1u, false, i64_ty), "rv_rm1", sline);
            for (uint32_t ri = 0u; ri < narrow_row_cnt; ++ri) {
                int64_t rimm = 0;
                PirOperand r64 = op_is_imm_i64(fn, narrow_rows[ri].row_off, &rimm)
                    ? pir_op_imm_i(rimm < 0 ? (UINT64_C(0) - (uint64_t)rimm) : (uint64_t)rimm,
                                   rimm < 0, i64_ty)
                    : pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_SEXT, i64_ty, i64_ty,
                                            narrow_rows[ri].row_off, "rv_ro", sline), i64_ty);
                PirValueId lo_v, hi_v;
                if (narrow_rows[ri].is_rev) {
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, pir_op_val(end_m1, i64_ty), "rv_rlo", sline);
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, iv0_64, "rv_rhi", sline);
                } else if (narrow_rows[ri].row_neg) {
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       iv0_64, r64, "rv_rlo", sline);
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       pir_op_val(end_m1, i64_ty), r64, "rv_rhi", sline);
                } else {
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, iv0_64, "rv_rlo", sline);
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       r64, pir_op_val(end_m1, i64_ty), "rv_rhi", sline);
                }
                if (narrow_rows[ri].min_d != 0) {
                    int64_t md = narrow_rows[ri].min_d;
                    lo_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       pir_op_val(lo_v, i64_ty),
                                       pir_op_imm_i(md < 0 ? (uint64_t)(-md) : (uint64_t)md, md < 0, i64_ty),
                                       "rv_rld", sline);
                }
                if (narrow_rows[ri].max_d != 0) {
                    int64_t hd = narrow_rows[ri].max_d;
                    hi_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                       pir_op_val(hi_v, i64_ty),
                                       pir_op_imm_i(hd < 0 ? (uint64_t)(-hd) : (uint64_t)hd, hd < 0, i64_ty),
                                       "rv_rhd", sline);
                }
                PirValueId c_lo = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                              pir_op_val(lo_v, i64_ty),
                                              pir_op_imm_i(UINT64_C(2147483648), true, i64_ty), "rv_cmin", sline);
                PirValueId c_hi = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                              pir_op_val(hi_v, i64_ty),
                                              pir_op_imm_i(UINT64_C(2147483647), false, i64_ty), "rv_cmax", sline);
                PirValueId c_b = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                             pir_op_val(c_lo, i8_ty), pir_op_val(c_hi, i8_ty), "rv_rok", sline);
                c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                   pir_op_val(c_go, i8_ty), pir_op_val(c_b, i8_ty), "rv_roka", sline);
            }
        }

        PirInst gbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        gbr.operands = pir_alloc_ops(mod, 1u); gbr.operands[0] = pir_op_val(c_go, i8_ty); gbr.operand_count = 1u;
        gbr.targets[0].target = vpre_bid;
        gbr.targets[1].target = hdr_bid;
        gbr.targets[1].args   = pir_alloc_ops(mod, hdr_nparams);
        gbr.targets[1].args[iv_idx] = iv_init;
        for (uint32_t a = 0u; a < n_accs; ++a) {
            gbr.targets[1].args[accs[a].param_idx] = accs[a].acc_init;
        }
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            gbr.targets[1].args[ptr_ivs[pi].param_idx] = ptr_ivs[pi].init_op;
        }
        if (has_sec_iv) gbr.targets[1].args[sec_idx] = sec_init;
        gbr.targets[1].arg_count = hdr_nparams;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gbr);

        /* vpre: compute vend = iv0_64 + (rem_cnt & ~(step - 1)), splat identity vectors */
        nvec = lv_emit_bin(mod, fn, vpre_bid, PIR_OP_AND, i64_ty, i64_ty, PIR_FLAG_NONE,
                           pir_op_val(rem_cnt, i64_ty), pir_op_imm_i(~((uint64_t)step - 1u), false, i64_ty),
                           "rv_nvec", sline);
        vend = lv_emit_bin(mod, fn, vpre_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                           iv0_64, pir_op_val(nvec, i64_ty), "rv_end", sline);
        }

        for (uint32_t a = 0u; a < n_accs; ++a) {
            accs[a].vinit = lv_emit_red_vinit(mod, fn, vpre_bid, &accs[a], acc_vtys[a], sline);
        }

        PirType    v_iv_el_ty = pir_type_scalar(v_iv_sc);
        PirType    v_iv_ty    = dag_uses_iv
                                ? pir_type_vec(vec_type_for_scalar_lane(v_iv_sc, vf))
                                : pir_type_scalar(PIR_SCALAR_VOID);
        PirValueId v_iv_init  = PIR_INVALID_ID;
        if (dag_uses_iv) {
            PirOperand iv_base_op = iv_init;
            if (v_iv_mode == LV_RED_VIV_EXT64) {
                iv_base_op = iv0_64;
            } else if (v_iv_mode == LV_RED_VIV_TRUNC32 && !iv0_nonneg) {
                iv_base_op = pir_op_val(
                    lv_emit_un(mod, fn, vpre_bid, PIR_OP_TRUNC, v_iv_el_ty, v_iv_el_ty,
                               iv_init, "rv_iv0t", sline),
                    v_iv_el_ty);
            }
            v_iv_init = lv_emit_vec_iota(mod, fn, vpre_bid, v_iv_ty, v_iv_el_ty, vf,
                                         iv0_c, iv0_nonneg, iv_base_op, sline);
        }

        /* vhdr(%viv: i64, %va[a][0..unroll-1]: acc_vtys[a] [, %v_iv: v_iv_ty] [, %vptr[pi]: ptr]):
         * loop while viv != vend. */
        PirValueId viv = pir_fn_new_val(mod, fn, "rv_iv", i64_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, viv);
        uint32_t vhdr_pidx = 1u;
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                accs[a].va_cur[u] = pir_fn_new_val(mod, fn, "rv_a", acc_vtys[a], vhdr_bid,
                                                   PIR_INVALID_ID, vhdr_pidx++);
                PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, accs[a].va_cur[u]);
            }
        }
        PirValueId v_iv_cur = PIR_INVALID_ID;
        if (dag_uses_iv) {
            v_iv_cur = pir_fn_new_val(mod, fn, "rv_viv", v_iv_ty, vhdr_bid,
                                      PIR_INVALID_ID, vhdr_pidx++);
            PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, v_iv_cur);
        }
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            ptr_ivs[pi].vptr_cur = pir_fn_new_val(mod, fn, "rv_vp", ptr_ivs[pi].ptr_ty, vhdr_bid,
                                                  PIR_INVALID_ID, vhdr_pidx++);
            PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, ptr_ivs[pi].vptr_cur);
        }

        PirValueId vcmp = lv_emit_bin(mod, fn, vhdr_bid, PIR_OP_CMP_NE, i64_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(viv, i64_ty), pir_op_val(vend, i64_ty), "rv_cmp", sline);

        PirInst vbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        vbr.operands = pir_alloc_ops(mod, 1u); vbr.operands[0] = pir_op_val(vcmp, i8_ty); vbr.operand_count = 1u;
        vbr.targets[0].target = vbody_bid;
        vbr.targets[1].target = vexit_bid;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, vbr);

        /* vbody: emit DAG ops for u = 0..unroll-1 (and v8i8 split halves when dag_has_split_i8) */
        SplatEntry splats[48];
        uint32_t nsplats = 0u;
        PirValueId *vmap[4] = { NULL, NULL, NULL, NULL };
        for (uint32_t u = 0u; u < unroll; ++u) {
            vmap[u] = (PirValueId *)malloc((orig_nvals + 1u) * sizeof(PirValueId));
            if (!vmap[u]) abort();
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[u][v] = PIR_INVALID_ID;
        }
        PirValueId v_iv_u[4] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
        if (dag_uses_iv) {
            v_iv_u[0] = v_iv_cur;
            for (uint32_t u = 1u; u < unroll; ++u) {
                PirValueId v_off = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 48u,
                                                     pir_op_imm_i((uint64_t)(u * vf), false, v_iv_el_ty),
                                                     v_iv_ty, sline);
                v_iv_u[u] = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_ADD, v_iv_ty, v_iv_ty, PIR_FLAG_NONE,
                                        pir_op_val(v_iv_cur, v_iv_ty), pir_op_val(v_off, v_iv_ty),
                                        "rv_ivu", sline);
            }
            if (v_iv_mode == LV_RED_VIV_DIRECT) {
                for (uint32_t u = 0u; u < unroll; ++u) {
                    vmap[u][iv] = v_iv_u[u];
                }
            }
        }
        PirValueId *vmap_i8  = (PirValueId *)malloc((orig_nvals + 1u) * sizeof(PirValueId));
        PirValueId *vmap_i16 = (PirValueId *)malloc((orig_nvals + 1u) * sizeof(PirValueId));
        if (!vmap_i8 || !vmap_i16) abort();
        for (uint32_t v = 0u; v < orig_nvals; ++v) {
            vmap_i8[v]  = PIR_INVALID_ID;
            vmap_i16[v] = PIR_INVALID_ID;
        }

        PirOperand sec0_64;
        memset(&sec0_64, 0, sizeof(sec0_64));
        if (has_sec_iv) {
            sec0_64 = (sec_ty.u.scalar == PIR_SCALAR_I32)
                ? pir_op_val(lv_emit_un(mod, fn, vpre_bid, PIR_OP_SEXT, i64_ty, i64_ty, sec_init, "rv_s64", sline), i64_ty)
                : sec_init;
        }

        PirType v8i8_ty  = pir_type_vec(PIR_VEC_V8I8);
        PirType v8i16_ty = pir_type_vec(PIR_VEC_V8I16);
        PirType v4i16_ty = pir_type_vec(PIR_VEC_V4I16);

        /* Pre-scan split_i8_128 reduction DAG for exact widening i8*i8 -> i16 -> i32 multiplies. */
        uint8_t    *wmul8_kind = NULL;
        PirOperand *wmul8_a    = NULL;
        PirOperand *wmul8_b    = NULL;
        bool       *skip_ext8  = NULL;
        if (dag_has_split_i8 && nb > 0u) {
            wmul8_kind = (uint8_t *)calloc(nb, sizeof(uint8_t));
            wmul8_a    = (PirOperand *)calloc(nb, sizeof(PirOperand));
            wmul8_b    = (PirOperand *)calloc(nb, sizeof(PirOperand));
            skip_ext8  = (bool *)calloc(nb, sizeof(bool));
            if (!wmul8_kind || !wmul8_a || !wmul8_b || !skip_ext8) abort();
            for (uint32_t j = 0u; j < nb; ++j) {
                if (in_dag[j] != 1u) continue;
                const PirInst *mi = &fn->insts.data[body_iids[j]];
                if (mi->op != PIR_OP_MUL || mi->operand_count != 2u ||
                    mi->ty.kind != PIR_TYPE_SCALAR || mi->ty.u.scalar != PIR_SCALAR_I32 ||
                    (mi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                    continue;
                }
                if (mi->operands[0].kind != PIR_OPER_VAL || mi->operands[1].kind != PIR_OPER_VAL ||
                    mi->operands[0].u.val >= orig_nvals || mi->operands[1].u.val >= orig_nvals) {
                    continue;
                }
                PirInstId d0 = fn->values.data[mi->operands[0].u.val].def_inst;
                PirInstId d1 = fn->values.data[mi->operands[1].u.val].def_inst;
                if (d0 == PIR_INVALID_ID || d1 == PIR_INVALID_ID) continue;
                const PirInst *e0 = &fn->insts.data[d0];
                const PirInst *e1 = &fn->insts.data[d1];
                bool both_s = (e0->op == PIR_OP_SEXT && e1->op == PIR_OP_SEXT);
                bool both_u = (e0->op == PIR_OP_ZEXT && e1->op == PIR_OP_ZEXT);
                if (!both_s && !both_u) continue;
                if (e0->operand_count != 1u || e1->operand_count != 1u) continue;
                PirType t0 = lv_op_type(fn, e0->operands[0]);
                PirType t1 = lv_op_type(fn, e1->operands[0]);
                if (t0.kind != PIR_TYPE_SCALAR || t0.u.scalar != PIR_SCALAR_I8 ||
                    t1.kind != PIR_TYPE_SCALAR || t1.u.scalar != PIR_SCALAR_I8) {
                    continue;
                }
                wmul8_kind[j] = both_s ? 1u : 2u;
                wmul8_a[j]    = e0->operands[0];
                wmul8_b[j]    = e1->operands[0];
            }
            for (uint32_t j = 0u; j < nb; ++j) {
                if (in_dag[j] != 1u) continue;
                const PirInst *ei = &fn->insts.data[body_iids[j]];
                if ((ei->op != PIR_OP_SEXT && ei->op != PIR_OP_ZEXT) ||
                    ei->ty.kind != PIR_TYPE_SCALAR || ei->ty.u.scalar != PIR_SCALAR_I32 ||
                    ei->results[0] == PIR_INVALID_ID) {
                    continue;
                }
                PirType st0 = lv_op_type(fn, ei->operands[0]);
                if (st0.kind != PIR_TYPE_SCALAR || st0.u.scalar != PIR_SCALAR_I8) continue;
                PirValueId ev = ei->results[0];
                bool used_elsewhere = false;
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    if (!accs[a].is_fma && accs[a].rhs.kind == PIR_OPER_VAL && accs[a].rhs.u.val == ev) {
                        used_elsewhere = true;
                    } else if (accs[a].is_fma &&
                               ((accs[a].fma_a.kind == PIR_OPER_VAL && accs[a].fma_a.u.val == ev) ||
                                (accs[a].fma_b.kind == PIR_OPER_VAL && accs[a].fma_b.u.val == ev))) {
                        used_elsewhere = true;
                    }
                }
                bool used_by_wmul   = false;
                for (uint32_t k = 0u; k < nb && !used_elsewhere; ++k) {
                    if (!in_dag[k]) continue;
                    const PirInst *ui = &fn->insts.data[body_iids[k]];
                    for (uint32_t oi = 0u; oi < ui->operand_count; ++oi) {
                        if (ui->operands[oi].kind == PIR_OPER_VAL && ui->operands[oi].u.val == ev) {
                            if (wmul8_kind[k] != 0u) used_by_wmul = true;
                            else                     used_elsewhere = true;
                        }
                    }
                }
                if (used_by_wmul && !used_elsewhere) skip_ext8[j] = true;
            }
        }

        for (uint32_t j = 0u; j < nb; ++j) {
            if (!in_dag[j]) continue;
            if (skip_ext8 && skip_ext8[j]) continue;
            PirInst orig = fn->insts.data[body_iids[j]];
            PirScalarType dsc = orig.ty.u.scalar;

            if (wmul8_kind && wmul8_kind[j] != 0u) {
                PirOpcode ext_op = (wmul8_kind[j] == 1u) ? PIR_OP_SEXT : PIR_OP_ZEXT;
                PirOperand oa = wmul8_a[j];
                PirOperand ob = wmul8_b[j];
                PirValueId v8a = (oa.kind == PIR_OPER_VAL && oa.u.val < orig_nvals &&
                                  vmap_i8[oa.u.val] != PIR_INVALID_ID)
                               ? vmap_i8[oa.u.val]
                               : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 48u, oa, v8i8_ty, sline);
                PirValueId v8b = (ob.kind == PIR_OPER_VAL && ob.u.val < orig_nvals &&
                                  vmap_i8[ob.u.val] != PIR_INVALID_ID)
                               ? vmap_i8[ob.u.val]
                               : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 48u, ob, v8i8_ty, sline);
                PirValueId wa16 = lv_emit_un(mod, fn, vbody_bid, ext_op, v8i16_ty, v8i16_ty,
                                             pir_op_val(v8a, v8i8_ty), "rv_wa16", orig.src_line);
                PirValueId wb16 = lv_emit_un(mod, fn, vbody_bid, ext_op, v8i16_ty, v8i16_ty,
                                             pir_op_val(v8b, v8i8_ty), "rv_wb16", orig.src_line);
                PirValueId p16 = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_MUL, v8i16_ty, v8i16_ty,
                                             PIR_FLAG_NONE, pir_op_val(wa16, v8i16_ty),
                                             pir_op_val(wb16, v8i16_ty), "rv_wp16", orig.src_line);
                PirValueId h16[2];
                lv_emit_split_v128_to_v64(mod, fn, vbody_bid, p16, v8i16_ty, v4i16_ty,
                                          &h16[0], &h16[1], orig.src_line);
                PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                vmap[0][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                      pir_op_val(h16[0], v4i16_ty), "rv_wp32", orig.src_line);
                vmap[1][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                      pir_op_val(h16[1], v4i16_ty), "rv_wp32", orig.src_line);
                continue;
            }

            if (orig.op == PIR_OP_LOAD) {
                uint32_t eb = load_eb[j];
                uint32_t sh = lv_elem_shift(eb);
                bool acc_rev = load_desc[j].is_rev;
                PirType bptr_ty;
                PirValueId bp;
                if (load_desc[j].ptr_iv_plus1 > 0u) {
                    uint32_t pi = (uint32_t)load_desc[j].ptr_iv_plus1 - 1u;
                    bptr_ty = ptr_ivs[pi].ptr_ty;
                    bp = ptr_ivs[pi].vptr_cur;
                    if (load_desc[j].delta != 0) {
                        int64_t bo = load_desc[j].delta * (int64_t)eb;
                        bp = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                         PIR_FLAG_NONE, pir_op_val(bp, bptr_ty),
                                         pir_op_imm_i(bo < 0 ? (UINT64_C(0) - (uint64_t)bo) : (uint64_t)bo,
                                                      bo < 0, i64_ty),
                                         "rv_pbd", orig.src_line);
                    }
                } else {
                    PirValueId boff = viv;
                    if (sh > 0u) {
                        boff = pir_fn_new_val(mod, fn, "rv_off", i64_ty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst is = pir_make_inst(PIR_OP_SHL, i64_ty, orig.src_line, orig.loc_idx);
                        is.flags = PIR_FLAG_NONE;
                        is.operands = pir_alloc_ops(mod, 2u);
                        is.operands[0] = pir_op_val(viv, i64_ty);
                        is.operands[1] = pir_op_imm_i((uint64_t)sh, false, i64_ty);
                        is.operand_count = 2u; is.results[0] = boff;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, is);
                    }
                    if (acc_rev) {
                        boff = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                           pir_op_imm_i(0u, false, i64_ty), pir_op_val(boff, i64_ty),
                                           "rv_offn", orig.src_line);
                    }
                    bptr_ty = base_ptr_type_of(mod, fn, load_desc[j].base);
                    PirOperand eff_base = emit_vec_eff_base(mod, fn, vpre_bid, &load_desc[j], eb, sh, orig.src_line);
                    if (has_sec_iv) {
                        PirOperand sb = (sh > 0u)
                            ? pir_op_val(lv_emit_bin(mod, fn, vpre_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                                     sec0_64, pir_op_imm_i((uint64_t)sh, false, i64_ty), "rv_sb", orig.src_line), i64_ty)
                            : sec0_64;
                        eff_base = pir_op_val(lv_emit_bin(mod, fn, vpre_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty,
                                                          PIR_FLAG_NONE, eff_base, sb, "rv_sbp", orig.src_line), bptr_ty);
                    }
                    bp = pir_fn_new_val(mod, fn, "rv_bp", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                    pa.operands = pir_alloc_ops(mod, 2u);
                    pa.operands[0] = eff_base; pa.operands[1] = pir_op_val(boff, i64_ty);
                    pa.operand_count = 2u; pa.results[0] = bp;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, pa);
                }

                uint32_t vec_align = pir_clamp_vec_align(orig.align, eb);
                if (dag_has_split_i8 && dsc == PIR_SCALAR_I8) {
                    PirValueId mp = bp;
                    if (acc_rev) {
                        mp = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty, PIR_FLAG_NONE,
                                         pir_op_val(bp, bptr_ty), pir_op_imm_i(7u, true, i64_ty),
                                         "rv_bp2", orig.src_line);
                    }
                    PirValueId rv = pir_fn_new_val(mod, fn, "rv_ld8", v8i8_ty, vbody_bid, PIR_INVALID_ID, 0u);
                    PirInst ld = pir_make_inst(PIR_OP_LOAD, v8i8_ty, orig.src_line, orig.loc_idx);
                    ld.align = vec_align;
                    ld.operands = pir_alloc_ops(mod, 1u); ld.operands[0] = pir_op_val(mp, bptr_ty);
                    ld.operand_count = 1u; ld.results[0] = rv;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld);
                    if (red_rev_lanes && acc_rev) {
                        rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, v8i8_ty, rv, 8u,
                                                 "rv_rev8", orig.src_line, orig.loc_idx);
                    }
                    vmap_i8[orig.results[0]] = rv;
                } else if (dag_has_split_i16 && dsc == PIR_SCALAR_I16) {
                    PirValueId mp = bp;
                    if (acc_rev) {
                        mp = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, bptr_ty, PIR_FLAG_NONE,
                                         pir_op_val(bp, bptr_ty), pir_op_imm_i(6u, true, i64_ty),
                                         "rv_bp2", orig.src_line);
                    }
                    PirValueId rv = pir_fn_new_val(mod, fn, "rv_ld16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                    PirInst ld = pir_make_inst(PIR_OP_LOAD, v4i16_ty, orig.src_line, orig.loc_idx);
                    ld.align = vec_align;
                    ld.operands = pir_alloc_ops(mod, 1u); ld.operands[0] = pir_op_val(mp, bptr_ty);
                    ld.operand_count = 1u; ld.results[0] = rv;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld);
                    if (red_rev_lanes && acc_rev) {
                        rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, v4i16_ty, rv, 4u,
                                                 "rv_rev16", orig.src_line, orig.loc_idx);
                    }
                    vmap_i16[orig.results[0]] = rv;
                } else {
                    PirType vty = pir_type_vec(vec_type_for_scalar_lane(dsc, vf));
                    uint64_t chunk_bytes = (uint64_t)vf * (uint64_t)eb;
                    for (uint32_t u = 0u; u < unroll; ++u) {
                        PirValueId mp = bp;
                        int64_t uoff = acc_rev
                            ? (-(int64_t)((vf - 1u) * eb) - (int64_t)((uint64_t)u * chunk_bytes))
                            : (int64_t)((uint64_t)u * chunk_bytes);
                        if (uoff != 0) {
                            mp = pir_fn_new_val(mod, fn, "rv_bp2", bptr_ty, vbody_bid, PIR_INVALID_ID, 0u);
                            PirInst pa2 = pir_make_inst(PIR_OP_PTR_ADD, i64_ty, orig.src_line, orig.loc_idx);
                            pa2.operands = pir_alloc_ops(mod, 2u);
                            pa2.operands[0] = pir_op_val(bp, bptr_ty);
                            pa2.operands[1] = pir_op_imm_i(
                                uoff < 0 ? (UINT64_C(0) - (uint64_t)uoff) : (uint64_t)uoff,
                                uoff < 0, i64_ty);
                            pa2.operand_count = 2u; pa2.results[0] = mp;
                            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, pa2);
                        }
                        PirValueId rv = pir_fn_new_val(mod, fn, "rv_ld", vty, vbody_bid, PIR_INVALID_ID, 0u);
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, vty, orig.src_line, orig.loc_idx);
                        ld.align = vec_align;
                        ld.operands = pir_alloc_ops(mod, 1u); ld.operands[0] = pir_op_val(mp, bptr_ty);
                        ld.operand_count = 1u; ld.results[0] = rv;
                        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ld);
                        if (red_rev_lanes && acc_rev) {
                            rv = lv_emit_shuffle_rev(mod, fn, vbody_bid, vty, rv, vf,
                                                     "rv_rev", orig.src_line, orig.loc_idx);
                        }
                        vmap[u][orig.results[0]] = rv;
                    }
                }
            } else if (dag_has_split_i8 && dsc == PIR_SCALAR_I8) {
                PirInst vi = pir_make_inst(orig.op, v8i8_ty, orig.src_line, orig.loc_idx);
                vi.flags = orig.flags;
                vi.operands = pir_alloc_ops(mod, orig.operand_count);
                vi.operand_count = orig.operand_count;
                for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                    PirOperand op = orig.operands[k];
                    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap_i8[op.u.val] != PIR_INVALID_ID) {
                        vi.operands[k] = pir_op_val(vmap_i8[op.u.val], v8i8_ty);
                    } else {
                        PirValueId spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 32u, op, v8i8_ty, sline);
                        vi.operands[k] = pir_op_val(spv, v8i8_ty);
                    }
                }
                PirValueId rv = pir_fn_new_val(mod, fn, "rv_op8", v8i8_ty, vbody_bid, PIR_INVALID_ID, 0u);
                vi.results[0] = rv;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                vmap_i8[orig.results[0]] = rv;
            } else if (dag_has_split_i16 && dsc == PIR_SCALAR_I16) {
                PirInst vi = pir_make_inst(orig.op, v4i16_ty, orig.src_line, orig.loc_idx);
                vi.flags = orig.flags;
                vi.operands = pir_alloc_ops(mod, orig.operand_count);
                vi.operand_count = orig.operand_count;
                for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                    PirOperand op = orig.operands[k];
                    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap_i16[op.u.val] != PIR_INVALID_ID) {
                        vi.operands[k] = pir_op_val(vmap_i16[op.u.val], v4i16_ty);
                    } else {
                        PirValueId spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 32u, op, v4i16_ty, sline);
                        vi.operands[k] = pir_op_val(spv, v4i16_ty);
                    }
                }
                PirValueId rv = pir_fn_new_val(mod, fn, "rv_op16", v4i16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                vi.results[0] = rv;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                vmap_i16[orig.results[0]] = rv;
            } else if (orig.op == PIR_OP_SEXT || orig.op == PIR_OP_ZEXT ||
                       orig.op == PIR_OP_TRUNC ||
                       orig.op == PIR_OP_SITOFP || orig.op == PIR_OP_UITOFP) {
                PirOperand src_op = orig.operands[0];
                PirScalarType ssc = lv_op_type(fn, src_op).u.scalar;
                if (v_iv_mode == LV_RED_VIV_EXT64 &&
                    (orig.op == PIR_OP_SEXT || orig.op == PIR_OP_ZEXT) &&
                    dsc == PIR_SCALAR_I64 &&
                    src_op.kind == PIR_OPER_VAL && src_op.u.val == iv) {
                    for (uint32_t u = 0u; u < unroll; ++u) {
                        vmap[u][orig.results[0]] = v_iv_u[u];
                    }
                } else if (v_iv_mode == LV_RED_VIV_TRUNC32 &&
                           orig.op == PIR_OP_TRUNC &&
                           dsc == PIR_SCALAR_I32 &&
                           src_op.kind == PIR_OPER_VAL && src_op.u.val == iv) {
                    for (uint32_t u = 0u; u < unroll; ++u) {
                        vmap[u][orig.results[0]] = v_iv_u[u];
                    }
                } else if (dag_has_split_i8 && ssc == PIR_SCALAR_I8) {
                    PirValueId v8 = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                     vmap_i8[src_op.u.val] != PIR_INVALID_ID)
                                  ? vmap_i8[src_op.u.val]
                                  : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 32u, src_op, v8i8_ty, sline);
                    PirOpcode ext_op = (orig.op == PIR_OP_ZEXT || orig.op == PIR_OP_UITOFP)
                                     ? PIR_OP_ZEXT : PIR_OP_SEXT;
                    PirValueId w16 = lv_emit_un(mod, fn, vbody_bid, ext_op, v8i16_ty, v8i16_ty,
                                                pir_op_val(v8, v8i8_ty), "rv_w16", orig.src_line);
                    PirValueId h16[2];
                    lv_emit_split_v128_to_v64(mod, fn, vbody_bid, w16, v8i16_ty, v4i16_ty,
                                              &h16[0], &h16[1], orig.src_line);
                    if (dsc == PIR_SCALAR_I16) {
                        vmap[0][orig.results[0]] = h16[0];
                        vmap[1][orig.results[0]] = h16[1];
                    } else if (dsc == PIR_SCALAR_I32) {
                        PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                        vmap[0][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                              pir_op_val(h16[0], v4i16_ty), "rv_w32", orig.src_line);
                        vmap[1][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                              pir_op_val(h16[1], v4i16_ty), "rv_w32", orig.src_line);
                    } else {
                        PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                        PirType v4f32_ty = pir_type_vec(PIR_VEC_V4F32);
                        for (uint32_t u = 0u; u < 2u; ++u) {
                            PirValueId w32 = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                        pir_op_val(h16[u], v4i16_ty), "rv_w32", orig.src_line);
                            vmap[u][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, orig.op, v4f32_ty, v4f32_ty,
                                                                  pir_op_val(w32, v4i32_ty), "rv_cf", orig.src_line);
                        }
                    }
                } else if (dag_has_split_i16 && ssc == PIR_SCALAR_I16) {
                    PirValueId v4 = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                     vmap_i16[src_op.u.val] != PIR_INVALID_ID)
                                  ? vmap_i16[src_op.u.val]
                                  : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 32u, src_op, v4i16_ty, sline);
                    PirOpcode ext_op = (orig.op == PIR_OP_ZEXT || orig.op == PIR_OP_UITOFP)
                                     ? PIR_OP_ZEXT : PIR_OP_SEXT;
                    PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
                    PirType v2i32_ty = pir_type_vec(PIR_VEC_V2I32);
                    PirValueId w32 = lv_emit_un(mod, fn, vbody_bid, ext_op, v4i32_ty, v4i32_ty,
                                                pir_op_val(v4, v4i16_ty), "rv_w32", orig.src_line);
                    PirValueId h32[2];
                    lv_emit_split_v128_to_v64(mod, fn, vbody_bid, w32, v4i32_ty, v2i32_ty,
                                              &h32[0], &h32[1], orig.src_line);
                    if (dsc == PIR_SCALAR_I32) {
                        vmap[0][orig.results[0]] = h32[0];
                        vmap[1][orig.results[0]] = h32[1];
                    } else { /* PIR_SCALAR_I64 */
                        PirType v2i64_ty = pir_type_vec(PIR_VEC_V2I64);
                        vmap[0][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v2i64_ty, v2i64_ty,
                                                              pir_op_val(h32[0], v2i32_ty), "rv_w64", orig.src_line);
                        vmap[1][orig.results[0]] = lv_emit_un(mod, fn, vbody_bid, ext_op, v2i64_ty, v2i64_ty,
                                                              pir_op_val(h32[1], v2i32_ty), "rv_w64", orig.src_line);
                    }
                } else {
                    PirType svty = pir_type_vec(vec_type_for_scalar_lane(ssc, vf));
                    PirType dvty = pir_type_vec(vec_type_for_scalar_lane(dsc, vf));
                    for (uint32_t u = 0u; u < unroll; ++u) {
                        PirValueId sv = (src_op.kind == PIR_OPER_VAL && src_op.u.val < orig_nvals &&
                                         vmap[u][src_op.u.val] != PIR_INVALID_ID)
                                      ? vmap[u][src_op.u.val]
                                      : get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 32u, src_op, svty, sline);
                        PirValueId rv;
                        if (orig.op == PIR_OP_SEXT || orig.op == PIR_OP_ZEXT) {
                            rv = lv_emit_vec_int_ext(mod, fn, vbody_bid, orig.op, sv, ssc, dsc, vf, "rv_ext", orig.src_line);
                        } else if (orig.op == PIR_OP_TRUNC) {
                            rv = lv_emit_vec_int_trunc(mod, fn, vbody_bid, sv, ssc, dsc, vf, "rv_tr", orig.src_line);
                        } else if (dsc == PIR_SCALAR_F32 && (ssc == PIR_SCALAR_I8 || ssc == PIR_SCALAR_I16)) {
                            PirOpcode ext_op = (orig.op == PIR_OP_SITOFP) ? PIR_OP_SEXT : PIR_OP_ZEXT;
                            PirValueId w32 = lv_emit_vec_int_ext(mod, fn, vbody_bid, ext_op, sv, ssc, PIR_SCALAR_I32,
                                                                 vf, "rv_cw", orig.src_line);
                            PirType w32_ty = pir_type_vec(vec_type_for_scalar_lane(PIR_SCALAR_I32, vf));
                            rv = lv_emit_un(mod, fn, vbody_bid, orig.op, dvty, dvty,
                                            pir_op_val(w32, w32_ty), "rv_cf", orig.src_line);
                        } else {
                            rv = lv_emit_un(mod, fn, vbody_bid, orig.op, dvty, dvty,
                                            pir_op_val(sv, svty), "rv_cf", orig.src_line);
                        }
                        vmap[u][orig.results[0]] = rv;
                    }
                }
            } else if (in_dag[j] == 2u && !lv_is_cmp_op(orig.op)) {
                /* Boolean mask combinator: and/or/xor on vector compare masks (or xor mask, 1 -> xor mask, -1). */
                PirScalarType m_sc = (mask_eb[j] == 1u) ? PIR_SCALAR_I8
                                   : (mask_eb[j] == 2u) ? PIR_SCALAR_I16
                                   : (mask_eb[j] == 4u) ? PIR_SCALAR_I32
                                                        : PIR_SCALAR_I64;
                PirVecType mvt = pir_vec_mask_type(vec_type_for_scalar_lane(m_sc, vf));
                PirType mty = pir_type_vec(mvt);
                PirScalarType dst_m_sc = pir_vec_elem_scalar(mvt);
                for (uint32_t u = 0u; u < unroll; ++u) {
                    PirInst vi = pir_make_inst(orig.op, mty, orig.src_line, orig.loc_idx);
                    vi.flags = PIR_FLAG_NONE;
                    vi.operands = pir_alloc_ops(mod, 2u);
                    vi.operand_count = 2u;
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        PirOperand op = orig.operands[k];
                        if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap[u][op.u.val] != PIR_INVALID_ID) {
                            PirValueId mv = vmap[u][op.u.val];
                            PirType cur_mty = fn->values.data[mv].type;
                            if (cur_mty.u.vec != mvt) {
                                PirScalarType c_sc = pir_vec_elem_scalar(cur_mty.u.vec);
                                mv = lv_emit_vec_int_ext(mod, fn, vbody_bid, PIR_OP_SEXT, mv, c_sc, dst_m_sc,
                                                         vf, "rv_mw", orig.src_line);
                            }
                            vi.operands[k] = pir_op_val(mv, mty);
                        } else {
                            /* xor mask, 1 -> bitwise invert with all-ones mask vector (-1). */
                            PirValueId ones = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 48u,
                                                                pir_op_imm_i(1u, true, pir_type_scalar(dst_m_sc)),
                                                                mty, sline);
                            vi.operands[k] = pir_op_val(ones, mty);
                        }
                    }
                    PirValueId rv = pir_fn_new_val(mod, fn, "rv_mb", mty, vbody_bid, PIR_INVALID_ID, 0u);
                    vi.results[0] = rv;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                    vmap[u][orig.results[0]] = rv;
                }
            } else {
                PirVecType vvt = vec_type_for_scalar_lane(dsc, vf);
                PirType vop_ty = pir_type_vec(vvt);
                PirType vres_ty = (in_dag[j] == 2u)
                                ? pir_type_vec(pir_vec_mask_type(vvt))
                                : vop_ty;
                PirVecType sel_mask_vt = (orig.op == PIR_OP_SELECT) ? pir_vec_mask_type(vvt) : PIR_VEC_NONE;
                bool wmul64_signed = false;
                bool is_wmul64 = (orig.op == PIR_OP_MUL && vvt == PIR_VEC_V2I64 &&
                                  target && !target->caps.has_hw_vec_i64_mul &&
                                  lv_is_widening_i64_mul(fn, &orig, &wmul64_signed));
                for (uint32_t u = 0u; u < unroll; ++u) {
                    PirInst vi = pir_make_inst(orig.op, vop_ty, orig.src_line, orig.loc_idx);
                    vi.flags = orig.flags;
                    vi.operands = pir_alloc_ops(mod, orig.operand_count);
                    vi.operand_count = orig.operand_count;
                    for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                        PirOperand op = orig.operands[k];
                        if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap[u][op.u.val] != PIR_INVALID_ID) {
                            PirValueId mv = vmap[u][op.u.val];
                            PirType mty = fn->values.data[mv].type;
                            if (orig.op == PIR_OP_SELECT && k == 0u && mty.u.vec != sel_mask_vt) {
                                PirScalarType c_sc = pir_vec_elem_scalar(mty.u.vec);
                                PirScalarType d_sc = pir_vec_elem_scalar(sel_mask_vt);
                                if (pir_scalar_bits(c_sc, 8u) < pir_scalar_bits(d_sc, 8u)) {
                                    mv = lv_emit_vec_int_ext(mod, fn, vbody_bid, PIR_OP_SEXT, mv, c_sc, d_sc,
                                                             vf, "rv_mw", orig.src_line);
                                } else {
                                    mv = lv_emit_vec_int_trunc(mod, fn, vbody_bid, mv, c_sc, d_sc,
                                                               vf, "rv_mt", orig.src_line);
                                }
                                mty = pir_type_vec(sel_mask_vt);
                            }
                            vi.operands[k] = pir_op_val(mv, mty);
                        } else {
                            PirValueId spv = PIR_INVALID_ID;
                            if (is_wmul64) {
                                spv = lv_emit_wmul64_inv_vec(mod, fn, vpre_bid, vbody_bid, splats, &nsplats, 48u,
                                                             NULL, orig_nvals, orig.operands[k], wmul64_signed, sline);
                            }
                            if (spv == PIR_INVALID_ID) {
                                spv = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 48u, op, vop_ty, sline);
                            }
                            vi.operands[k] = pir_op_val(spv, vop_ty);
                        }
                    }
                    PirValueId rv = pir_fn_new_val(mod, fn, "rv_op", vres_ty, vbody_bid, PIR_INVALID_ID, 0u);
                    vi.results[0] = rv;
                    pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, vi);
                    vmap[u][orig.results[0]] = rv;
                }
            }
        }

        /* Accumulate all accs[0..n_accs-1] across u = 0..unroll-1 (in vector registers!). */
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                accs[a].va_next[u] = lv_emit_red_step_vec(
                    mod, fn, vpre_bid, vbody_bid, &accs[a], acc_vtys[a], vf, u, vmap[u],
                    NULL, orig_nvals, splats, &nsplats, 48u, sline);
            }
        }
        for (uint32_t u = 0u; u < unroll; ++u) free(vmap[u]);
        free(wmul8_kind);
        free(wmul8_a);
        free(wmul8_b);
        free(skip_ext8);
        free(vmap_i8);
        free(vmap_i16);
        free(body_iids);

        /* Advance v_iv += splat(step) and pointer IVs before terminating vpre_bid / vbody_bid. */
        PirValueId v_iv_next = PIR_INVALID_ID;
        if (dag_uses_iv) {
            PirValueId v_step = get_or_emit_splat(mod, fn, vpre_bid, splats, &nsplats, 48u,
                                                  pir_op_imm_i((uint64_t)step, false, v_iv_el_ty),
                                                  v_iv_ty, sline);
            v_iv_next = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_ADD, v_iv_ty, v_iv_ty, PIR_FLAG_NONE,
                                    pir_op_val(v_iv_cur, v_iv_ty), pir_op_val(v_step, v_iv_ty),
                                    "rv_ivn", sline);
        }
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            int64_t pb = (int64_t)step * ptr_ivs[pi].step_bytes;
            ptr_ivs[pi].vptr_next = lv_emit_bin(
                mod, fn, vbody_bid, PIR_OP_PTR_ADD, i64_ty, ptr_ivs[pi].ptr_ty, PIR_FLAG_NONE,
                pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty),
                pir_op_imm_i(pb < 0 ? (UINT64_C(0) - (uint64_t)pb) : (uint64_t)pb, pb < 0, i64_ty),
                "rv_vpn", sline);
        }

        /* Terminate vpre -> vhdr(iv0_64, vinit[0..n_accs-1]... [, v_iv_init] [, ptr_init...]) */
        uint32_t vhdr_argc = 1u + n_accs * unroll + (dag_uses_iv ? 1u : 0u) + n_ptr_ivs;
        PirInst pre_j = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        pre_j.targets[0].target = vhdr_bid;
        pre_j.targets[0].args   = pir_alloc_ops(mod, vhdr_argc);
        uint32_t arg_i = 0u;
        pre_j.targets[0].args[arg_i++] = iv0_64;
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                pre_j.targets[0].args[arg_i++] = pir_op_val(accs[a].vinit, acc_vtys[a]);
            }
        }
        if (dag_uses_iv) {
            pre_j.targets[0].args[arg_i++] = pir_op_val(v_iv_init, v_iv_ty);
        }
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            pre_j.targets[0].args[arg_i++] = ptr_ivs[pi].init_op;
        }
        pre_j.targets[0].arg_count = vhdr_argc;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, pre_j);

        /* Advance viv += step and jump back to vhdr */
        PirValueId viv1 = pir_fn_new_val(mod, fn, "rv_iv1", i64_ty, vbody_bid, PIR_INVALID_ID, 0u);
        PirInst i_st = pir_make_inst(PIR_OP_ADD, i64_ty, sline, 0u);
        i_st.flags = PIR_FLAG_NONE;
        i_st.operands = pir_alloc_ops(mod, 2u);
        i_st.operands[0] = pir_op_val(viv, i64_ty);
        i_st.operands[1] = pir_op_imm_i((uint64_t)step, false, i64_ty);
        i_st.operand_count = 2u; i_st.results[0] = viv1;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, i_st);

        PirInst bj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        bj.targets[0].target = vhdr_bid;
        bj.targets[0].args   = pir_alloc_ops(mod, vhdr_argc);
        arg_i = 0u;
        bj.targets[0].args[arg_i++] = pir_op_val(viv1, i64_ty);
        for (uint32_t a = 0u; a < n_accs; ++a) {
            for (uint32_t u = 0u; u < unroll; ++u) {
                bj.targets[0].args[arg_i++] = pir_op_val(accs[a].va_next[u], acc_vtys[a]);
            }
        }
        if (dag_uses_iv) {
            bj.targets[0].args[arg_i++] = pir_op_val(v_iv_next, v_iv_ty);
        }
        for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
            bj.targets[0].args[arg_i++] = pir_op_val(ptr_ivs[pi].vptr_next, ptr_ivs[pi].ptr_ty);
        }
        bj.targets[0].arg_count = vhdr_argc;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, bj);

        /* vexit: single horizontal reduction per accumulator in the loop epilogue. */
        for (uint32_t a = 0u; a < n_accs; ++a) {
            accs[a].acc_mid = lv_emit_red_epilogue(mod, fn, vexit_bid, &accs[a], acc_vtys[a],
                                                   vf, unroll, sline);
        }

        if (bypass_hdr) {
            for (uint32_t a = 0u; a < n_accs; ++a) {
                lv_replace_external_val_uses(fn, hdr_bid, body_bid, orig_exit_accs[a], accs[a].acc_mid);
            }
            lv_undef_external_hdr_dbg_uses(fn, hdr_bid, body_bid);
            PirInst ej = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
            ej.targets[0].target    = exit_bid;
            ej.targets[0].arg_count = h_exit_bt.arg_count;
            if (h_exit_bt.arg_count > 0u) {
                ej.targets[0].args = pir_alloc_ops(mod, h_exit_bt.arg_count);
                for (uint32_t k = 0u; k < h_exit_bt.arg_count; ++k) {
                    PirOperand ea = h_exit_bt.args[k];
                    if (ea.kind == PIR_OPER_VAL) {
                        for (uint32_t a = 0u; a < n_accs; ++a) {
                            if (ea.u.val == orig_exit_accs[a]) {
                                ea = pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
                                break;
                            }
                        }
                    }
                    ej.targets[0].args[k] = ea;
                }
            }
            pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ej);
        } else {
            PirOperand iv_tail = pir_op_val(viv, i64_ty);
            if (iv_ty.u.scalar != PIR_SCALAR_I64) {
                PirValueId tv = pir_fn_new_val(mod, fn, "rv_ivt", iv_ty, vexit_bid, PIR_INVALID_ID, 0u);
                PirInst tr = pir_make_inst(PIR_OP_TRUNC, iv_ty, sline, 0u);
                tr.operands = pir_alloc_ops(mod, 1u); tr.operands[0] = pir_op_val(viv, i64_ty);
                tr.operand_count = 1u; tr.results[0] = tv;
                pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, tr);
                iv_tail = pir_op_val(tv, iv_ty);
            }
            PirOperand sec_tail_op;
            memset(&sec_tail_op, 0, sizeof(sec_tail_op));
            if (has_sec_iv) {
                PirOperand viv_s = pir_op_val(viv, i64_ty);
                if (sec_ty.u.scalar == PIR_SCALAR_I32) {
                    viv_s = pir_op_val(lv_emit_un(mod, fn, vexit_bid, PIR_OP_TRUNC, sec_ty, sec_ty, viv_s, "rv_st", sline), sec_ty);
                }
                PirValueId sec_tail = lv_emit_bin(mod, fn, vexit_bid, PIR_OP_ADD, sec_ty, sec_ty, PIR_FLAG_NONE,
                                                  sec_init, viv_s, "rv_sect", sline);
                sec_tail_op = pir_op_val(sec_tail, sec_ty);
            }

            if (is_rotated_1blk) {
                /* 1-block rotated do-while executes unconditionally on entry, so check if any
                 * scalar tail iterations remain (nvec != rem_cnt) before entering hdr_bid. */
                lv_undef_external_hdr_dbg_uses(fn, hdr_bid, body_bid);
                PirBlockId no_tail_target = exit_bid;
                PirValueId acc_j[LV_MAX_RED_ACCS];
                for (uint32_t a = 0u; a < LV_MAX_RED_ACCS; ++a) acc_j[a] = PIR_INVALID_ID;
                if (has_direct_acc_ext_use) {
                    PirBlockId rv_join_bid = pir_fn_new_block(mod, fn, "rv_join", sline);
                    for (uint32_t a = 0u; a < n_accs; ++a) {
                        acc_j[a] = pir_fn_new_val(mod, fn, "rv_ja", accs[a].acc_ty,
                                                  rv_join_bid, PIR_INVALID_ID, a);
                        PIR_VEC_PUSH(&fn->blocks.data[rv_join_bid].params, acc_j[a]);
                    }
                    for (uint32_t a = 0u; a < n_accs; ++a) {
                        lv_replace_external_val_uses(fn, hdr_bid, body_bid, accs[a].acc_next, acc_j[a]);
                    }
                    fn->insts.data[hdr_term_id].targets[h_exit_side].target    = rv_join_bid;
                    fn->insts.data[hdr_term_id].targets[h_exit_side].arg_count = n_accs;
                    fn->insts.data[hdr_term_id].targets[h_exit_side].args      = pir_alloc_ops(mod, n_accs);
                    for (uint32_t a = 0u; a < n_accs; ++a) {
                        fn->insts.data[hdr_term_id].targets[h_exit_side].args[a] =
                            pir_op_val(accs[a].acc_next, accs[a].acc_ty);
                    }
                    PirInst jj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
                    jj.targets[0].target    = exit_bid;
                    jj.targets[0].arg_count = h_exit_bt.arg_count;
                    if (h_exit_bt.arg_count > 0u) {
                        jj.targets[0].args = pir_alloc_ops(mod, h_exit_bt.arg_count);
                        for (uint32_t k = 0u; k < h_exit_bt.arg_count; ++k) {
                            PirOperand ea = h_exit_bt.args[k];
                            if (ea.kind == PIR_OPER_VAL) {
                                for (uint32_t a = 0u; a < n_accs; ++a) {
                                    if (ea.u.val == accs[a].acc_next) {
                                        ea = pir_op_val(acc_j[a], accs[a].acc_ty);
                                        break;
                                    }
                                }
                            }
                            jj.targets[0].args[k] = ea;
                        }
                    }
                    pir_fn_append_inst(fn, &fn->blocks.data[rv_join_bid].insts, jj);
                    no_tail_target = rv_join_bid;
                }
                PirValueId has_tail = lv_emit_bin(mod, fn, vexit_bid, PIR_OP_CMP_NE, i64_ty, i8_ty,
                                                  PIR_FLAG_NONE, pir_op_val(nvec, i64_ty),
                                                  pir_op_val(rem_cnt, i64_ty), "rv_ht", sline);
                PirInst ebr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
                ebr.operands = pir_alloc_ops(mod, 1u);
                ebr.operands[0] = pir_op_val(has_tail, i8_ty);
                ebr.operand_count = 1u;
                ebr.targets[0].target = hdr_bid;
                ebr.targets[0].args   = pir_alloc_ops(mod, hdr_nparams);
                ebr.targets[0].args[iv_idx] = iv_tail;
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    ebr.targets[0].args[accs[a].param_idx] = pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
                }
                for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                    ebr.targets[0].args[ptr_ivs[pi].param_idx] =
                        pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty);
                }
                if (has_sec_iv) ebr.targets[0].args[sec_idx] = sec_tail_op;
                ebr.targets[0].arg_count = hdr_nparams;

                ebr.targets[1].target = no_tail_target;
                if (has_direct_acc_ext_use) {
                    ebr.targets[1].arg_count = n_accs;
                    ebr.targets[1].args      = pir_alloc_ops(mod, n_accs);
                    for (uint32_t a = 0u; a < n_accs; ++a) {
                        ebr.targets[1].args[a] = pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
                    }
                } else if (h_exit_bt.arg_count > 0u) {
                    ebr.targets[1].arg_count = h_exit_bt.arg_count;
                    ebr.targets[1].args      = pir_alloc_ops(mod, h_exit_bt.arg_count);
                    for (uint32_t k = 0u; k < h_exit_bt.arg_count; ++k) {
                        PirOperand ea = h_exit_bt.args[k];
                        if (ea.kind == PIR_OPER_VAL) {
                            for (uint32_t a = 0u; a < n_accs; ++a) {
                                if (ea.u.val == accs[a].acc_next) {
                                    ea = pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
                                    break;
                                }
                            }
                        }
                        ebr.targets[1].args[k] = ea;
                    }
                } else {
                    ebr.targets[1].arg_count = 0u;
                }
                pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ebr);
            } else {
                PirInst ej = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
                ej.targets[0].target = hdr_bid;
                ej.targets[0].args   = pir_alloc_ops(mod, hdr_nparams);
                ej.targets[0].args[iv_idx] = iv_tail;
                for (uint32_t a = 0u; a < n_accs; ++a) {
                    ej.targets[0].args[accs[a].param_idx] = pir_op_val(accs[a].acc_mid, accs[a].acc_ty);
                }
                for (uint32_t pi = 0u; pi < n_ptr_ivs; ++pi) {
                    ej.targets[0].args[ptr_ivs[pi].param_idx] =
                        pir_op_val(ptr_ivs[pi].vptr_cur, ptr_ivs[pi].ptr_ty);
                }
                if (has_sec_iv) ej.targets[0].args[sec_idx] = sec_tail_op;
                ej.targets[0].arg_count = hdr_nparams;
                pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ej);
            }
        }

        (void)iv_trunc_id;
    }

    free(in_dag);
    free(mask_eb);
    free(load_desc);
    free(load_eb);
    return true;

red_fail:
    free(in_dag);
    free(mask_eb);
    free(load_desc);
    free(load_eb);
    return false;
}

/* =========================================================================
 * Multi-Accumulator Unrolled Sliding-Window i16x16->i32 Cross-Correlation /
 * FIR Dot-Product Vectorizer (e.g. Opus celt_pitch_xcorr_c / xcorr_kernel_c)
 * ========================================================================= */

#define XC_MAX_ACCS    4u
#define XC_MAX_UNROLL  4u
#define XC_MAX_CARRIES 6u
#define XC_MAX_FLAGS   4u
#define XC_MAX_PARAMS  16u

typedef struct {
    uint8_t tag;       /* 0=none, 1=stream_elem, 2=prod, 3=acc */
    uint8_t ptr_id;    /* tag==1: 0 or 1 */
    uint8_t acc_idx;   /* tag==3: 0..XC_MAX_ACCS-1 */
    uint8_t nterms;    /* tag==3: 0..XC_MAX_UNROLL */
    int32_t off0;      /* tag==1: elem_off; tag==2: ptr0 elem_off */
    int32_t off1;      /* tag==2: ptr1 elem_off */
    int32_t t_off0[XC_MAX_UNROLL];
    int32_t t_off1[XC_MAX_UNROLL];
} XcValInfo;

typedef struct {
    uint32_t   param_idx;
    PirValueId ptr_val;
    PirValueId next_val;
    PirInstId  step_id;
    PirType    ptr_ty;
    PirOperand init_op;
} XcPtrIv;

typedef struct {
    uint32_t   param_idx;
    PirValueId val;
    PirValueId back_val;
    PirOperand init_op;
    uint8_t    ptr_id;
    int32_t    elem_off;   /* relative to ptr_cur: in [-U, -1] */
    bool       used_in_body;
} XcCarry;

typedef struct {
    int64_t    slot_off;
    uint32_t   align;
    PirValueId cur_val;
    bool       stored;
} XcMemAcc;

typedef struct {
    uint32_t   param_idx;
    PirValueId val;
    PirValueId back_val;
    PirOperand init_op;
} XcSsaAcc;

typedef struct {
    uint32_t   param_idx;
    PirOperand back_op;
} XcFlag;

/* Return true if `pv` has any non-debug use inside `hdr_bid` (other than exit-edge args
 * to `exit_bid`) or anywhere inside `body_bid` (including its terminator args). */
static bool xc_val_used_in_loop(const PirFunction *fn, PirBlockId hdr_bid,
                                PirBlockId body_bid, PirBlockId exit_bid,
                                PirValueId pv) {
    const PirBlock *hdr = &fn->blocks.data[hdr_bid];
    for (uint32_t j = 0u; j < hdr->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[hdr->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
            if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val == pv) {
                return true;
            }
        }
        uint32_t nt = pir_inst_target_count(ins);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
            if (bt->target == exit_bid) continue;
            for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val == pv) {
                    return true;
                }
            }
        }
    }
    const PirBlock *body = &fn->blocks.data[body_bid];
    for (uint32_t j = 0u; j < body->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[body->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
            if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val == pv) {
                return true;
            }
        }
        uint32_t nt = pir_inst_target_count(ins);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
            for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val == pv) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* Peel up to 6 constant-offset ptr_add.i64 hops, stopping early if `stop0` or `stop1` is hit. */
static bool xc_peel_ptr(const PirFunction *fn, PirOperand ptr,
                        PirValueId stop0, PirValueId stop1,
                        PirOperand *out_root, int64_t *out_off) {
    int64_t off = 0;
    PirOperand cur = ptr;
    for (uint32_t hop = 0u; hop < 6u; ++hop) {
        if (cur.kind == PIR_OPER_VAL &&
            ((stop0 != PIR_INVALID_ID && cur.u.val == stop0) ||
             (stop1 != PIR_INVALID_ID && cur.u.val == stop1))) {
            *out_root = cur;
            *out_off  = off;
            return true;
        }
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) break;
        PirInstId did = fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID) break;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
            !(d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I32)) {
            int64_t delta = 0;
            if (op_is_imm_i64(fn, d->operands[1], &delta)) {
                if ((delta > 0 && off > INT64_MAX - delta) ||
                    (delta < 0 && off < INT64_MIN - delta)) {
                    return false;
                }
                off += delta;
                cur = d->operands[0];
                continue;
            }
        }
        break;
    }
    *out_root = cur;
    *out_off  = off;
    return true;
}

static bool xc_decomp_stream_ptr(const PirFunction *fn, const XcPtrIv ptrs[2],
                                 int64_t step_bytes, PirOperand ptr,
                                 uint8_t *out_pi, int64_t *out_byte_off) {
    PirOperand root;
    int64_t off = 0;
    if (!xc_peel_ptr(fn, ptr, ptrs[0].ptr_val, ptrs[1].ptr_val, &root, &off)) return false;
    if (root.kind != PIR_OPER_VAL) return false;
    for (uint8_t pi = 0u; pi < 2u; ++pi) {
        if (root.u.val == ptrs[pi].ptr_val) {
            *out_pi = pi;
            *out_byte_off = off;
            return true;
        }
    }
    /* Also allow addressing via p_next + const (e.g. pre-GVN post-increment). */
    if (!xc_peel_ptr(fn, ptr, ptrs[0].next_val, ptrs[1].next_val, &root, &off)) return false;
    if (root.kind == PIR_OPER_VAL) {
        for (uint8_t pi = 0u; pi < 2u; ++pi) {
            if (root.u.val == ptrs[pi].next_val) {
                *out_pi = pi;
                *out_byte_off = off + step_bytes;
                return true;
            }
        }
    }
    return false;
}

static bool xc_ptr_diff(const PirFunction *fn, PirOperand a, PirOperand b, int64_t *out_diff) {
    PirOperand ra, rb;
    int64_t oa = 0, ob = 0;
    if (!xc_peel_ptr(fn, a, PIR_INVALID_ID, PIR_INVALID_ID, &ra, &oa)) return false;
    if (!xc_peel_ptr(fn, b, PIR_INVALID_ID, PIR_INVALID_ID, &rb, &ob)) return false;
    if (!op_same_base(ra, rb)) return false;
    *out_diff = oa - ob;
    return true;
}

static PirOperand xc_emit_ptr_off(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                  PirOperand base, PirType pty, int64_t byte_off,
                                  const char *name, uint32_t sline) {
    if (byte_off == 0) return base;
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    PirOperand imm = pir_op_imm_i(byte_off < 0 ? (UINT64_C(0) - (uint64_t)byte_off) : (uint64_t)byte_off,
                                  byte_off < 0, i64_ty);
    PirValueId pv = lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, pty,
                                PIR_FLAG_NONE, base, imm, name, sline);
    return pir_op_val(pv, pty);
}

static bool try_vectorize_xcorr_loop(PirModule *mod, PirFunction *fn,
                                     const PirTargetSpec *target,
                                     const PirCfg *cfg, const PirLoop *loop) {
    LvCountedLoop cl;
    if (!lv_match_counted_loop(fn, cfg, loop, false, true, 3u, XC_MAX_PARAMS, 2u, 2u, 8u, 180u, &cl)) {
        return false;
    }
    if (cl.cmp_kind != LV_CMP_ASC_LT && cl.cmp_kind != LV_CMP_ASC_LE) return false;
    if (!operand_outside_loop(fn, loop, cl.cmp_rhs)) return false;

    PirBlockId hdr_bid    = cl.hdr_bid;
    PirBlockId body_bid   = cl.body_bid;
    PirBlockId entry_pred = cl.entry_pred;
    PirInstId  ep_term_id = cl.ep_term_id;
    uint32_t   ep_tidx    = cl.ep_tidx;
    uint32_t   hdr_nparams = cl.hdr_nparams;
    const PirBlock *hdr   = &fn->blocks.data[hdr_bid];
    const PirBlock *body  = &fn->blocks.data[body_bid];
    const PirInst  *ep_term = cl.ep_term;
    const PirInst  *bterm   = cl.bterm;
    const PirInst  *hcmp    = cl.hcmp;
    const PirBranchTarget *back_bt = &bterm->targets[0];
    if (back_bt->arg_count != hdr_nparams) return false;

    if (!check_no_external_uses(fn, body_bid, NULL)) return false;

    /* Find counter IV stepped by U in {2, 4}. */
    uint32_t iv_idx = UINT32_MAX;
    for (uint32_t k = 0u; k < hdr_nparams; ++k) {
        if (hdr->params.data[k] == cl.cmp_lhs) {
            PirType t = fn->values.data[cl.cmp_lhs].type;
            if (t.kind == PIR_TYPE_SCALAR &&
                (t.u.scalar == PIR_SCALAR_I32 || t.u.scalar == PIR_SCALAR_I64)) {
                iv_idx = k;
                break;
            }
        }
    }
    if (iv_idx == UINT32_MAX) return false;

    PirValueId iv      = hdr->params.data[iv_idx];
    PirType    iv_ty   = fn->values.data[iv].type;
    PirOperand iv_init = ep_term->targets[ep_tidx].args[iv_idx];
    if (!operand_outside_loop(fn, loop, iv_init)) return false;
    if (back_bt->args[iv_idx].kind != PIR_OPER_VAL) return false;
    PirValueId iv_next = back_bt->args[iv_idx].u.val;
    if (iv_next >= fn->values.len || fn->values.data[iv_next].def_block != body_bid ||
        fn->values.data[iv_next].def_inst == PIR_INVALID_ID) {
        return false;
    }
    PirInstId iv_step_id = fn->values.data[iv_next].def_inst;
    const PirInst *step_ins = &fn->insts.data[iv_step_id];
    if (step_ins->op != PIR_OP_ADD || step_ins->operand_count != 2u ||
        (step_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    uint64_t u_step64 = 0u;
    bool step_ok = (step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
                    op_is_imm_u64(step_ins->operands[1], &u_step64)) ||
                   (step_ins->operands[1].kind == PIR_OPER_VAL && step_ins->operands[1].u.val == iv &&
                    op_is_imm_u64(step_ins->operands[0], &u_step64));
    if (!step_ok || (u_step64 != 2u && u_step64 != 4u)) return false;
    const uint32_t U = (uint32_t)u_step64;
    const int64_t  step_bytes = (int64_t)(U * 2u); /* i16 stream: 2 bytes/elem */

    /* Classify remaining header params into 2 pointer IVs, i16 sliding carries,
     * i32 SSA accs, or exit-only constant-set scalar-int flags (e.g. LICM dirty flags). */
    XcPtrIv  ptrs[2];
    uint32_t n_ptrs = 0u;
    XcCarry  carries[XC_MAX_CARRIES];
    uint32_t n_carries = 0u;
    XcSsaAcc ssa_accs[XC_MAX_ACCS];
    uint32_t n_ssa_accs = 0u;
    XcFlag   flags[XC_MAX_FLAGS];
    uint32_t n_flags = 0u;
    memset(ptrs, 0, sizeof(ptrs));
    memset(carries, 0, sizeof(carries));
    memset(ssa_accs, 0, sizeof(ssa_accs));
    memset(flags, 0, sizeof(flags));

    for (uint32_t k = 0u; k < hdr_nparams; ++k) {
        if (k == iv_idx) continue;
        PirValueId pv = hdr->params.data[k];
        PirType    pt = fn->values.data[pv].type;
        PirOperand pi_init = ep_term->targets[ep_tidx].args[k];
        if (!operand_outside_loop(fn, loop, pi_init)) return false;

        PirOperand back_imm;
        if (pt.kind == PIR_TYPE_SCALAR &&
            (pt.u.scalar == PIR_SCALAR_I8 || pt.u.scalar == PIR_SCALAR_I16 ||
             pt.u.scalar == PIR_SCALAR_I32 || pt.u.scalar == PIR_SCALAR_I64) &&
            pir_op_const_int_op(fn, back_bt->args[k], &back_imm) &&
            back_imm.u.imm_int.hi == 0u) {
            if (n_flags >= XC_MAX_FLAGS ||
                xc_val_used_in_loop(fn, hdr_bid, body_bid, cl.exit_bid, pv)) {
                return false;
            }
            flags[n_flags].param_idx = k;
            flags[n_flags].back_op   = pir_op_imm_i(back_imm.u.imm_int.lo,
                                                    back_imm.u.imm_int.is_negative, pt);
            n_flags++;
            continue;
        }

        if (back_bt->args[k].kind != PIR_OPER_VAL) return false;
        PirValueId pn = back_bt->args[k].u.val;
        if (pn >= fn->values.len || fn->values.data[pn].def_block != body_bid ||
            fn->values.data[pn].def_inst == PIR_INVALID_ID) {
            return false;
        }
        PirInstId pn_id = fn->values.data[pn].def_inst;
        const PirInst *pni = &fn->insts.data[pn_id];

        if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_PTR && pt.addrspace == 0u) {
            if (n_ptrs >= 2u || pir_op_is_tls_sym(mod, &pi_init)) return false;
            if (pni->op != PIR_OP_PTR_ADD || pni->operand_count != 2u ||
                (pni->ty.kind == PIR_TYPE_SCALAR && pni->ty.u.scalar == PIR_SCALAR_I32)) {
                return false;
            }
            int64_t sb = 0;
            if (pni->operands[0].kind != PIR_OPER_VAL || pni->operands[0].u.val != pv ||
                !op_is_imm_i64(fn, pni->operands[1], &sb) || sb != step_bytes) {
                return false;
            }
            ptrs[n_ptrs].param_idx = k;
            ptrs[n_ptrs].ptr_val   = pv;
            ptrs[n_ptrs].next_val  = pn;
            ptrs[n_ptrs].step_id   = pn_id;
            ptrs[n_ptrs].ptr_ty    = pt;
            ptrs[n_ptrs].init_op   = pi_init;
            n_ptrs++;
        } else if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_I16) {
            if (n_carries >= XC_MAX_CARRIES) return false;
            carries[n_carries].param_idx = k;
            carries[n_carries].val       = pv;
            carries[n_carries].back_val  = pn;
            carries[n_carries].init_op   = pi_init;
            n_carries++;
        } else if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_I32) {
            if (n_ssa_accs >= XC_MAX_ACCS) return false;
            ssa_accs[n_ssa_accs].param_idx = k;
            ssa_accs[n_ssa_accs].val       = pv;
            ssa_accs[n_ssa_accs].back_val  = pn;
            ssa_accs[n_ssa_accs].init_op   = pi_init;
            n_ssa_accs++;
        } else {
            return false;
        }
    }
    if (n_ptrs != 2u) return false;

    uint32_t nb = body->insts.len - 1u;

    /* Validate sliding-window i16 carry params (both active carries and exit-only carries). */
    for (uint32_t c = 0u; c < n_carries; ++c) {
        PirValueId cv = carries[c].val;
        bool used = false;
        for (uint32_t j = 0u; j < nb && !used; ++j) {
            const PirInst *bi = &fn->insts.data[body->insts.data[j]];
            if (pir_inst_is_dbg(bi)) continue;
            for (uint32_t oi = 0u; oi < bi->operand_count; ++oi) {
                if (bi->operands[oi].kind == PIR_OPER_VAL && bi->operands[oi].u.val == cv) {
                    used = true;
                    break;
                }
            }
        }
        carries[c].used_in_body = used;

        const PirInst *bni = &fn->insts.data[fn->values.data[carries[c].back_val].def_inst];
        if (bni->op != PIR_OP_LOAD || bni->operand_count < 1u ||
            (bni->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP)) != 0u ||
            bni->ty.kind != PIR_TYPE_SCALAR || bni->ty.u.scalar != PIR_SCALAR_I16) {
            return false;
        }
        uint8_t pi = 0u;
        int64_t off_back = 0;
        if (!xc_decomp_stream_ptr(fn, ptrs, step_bytes, bni->operands[0], &pi, &off_back)) {
            return false;
        }
        if ((off_back & 1) != 0 || off_back < 0 || off_back >= step_bytes) return false;
        int32_t elem_off = (int32_t)(off_back / 2) - (int32_t)U;
        carries[c].ptr_id   = pi;
        carries[c].elem_off = elem_off;

        if (used) {
            if (carries[c].init_op.kind != PIR_OPER_VAL ||
                carries[c].init_op.u.val >= fn->values.len) {
                return false;
            }
            const PirValueDef *ivd = &fn->values.data[carries[c].init_op.u.val];
            if (ivd->def_inst == PIR_INVALID_ID || ivd->def_block == PIR_INVALID_ID) return false;
            const PirInst *ini = &fn->insts.data[ivd->def_inst];
            if (ini->op != PIR_OP_LOAD || ini->operand_count < 1u ||
                (ini->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP)) != 0u ||
                ini->ty.kind != PIR_TYPE_SCALAR || ini->ty.u.scalar != PIR_SCALAR_I16) {
                return false;
            }
            int64_t diff_b = 0;
            if (!xc_ptr_diff(fn, ini->operands[0], ptrs[pi].init_op, &diff_b) ||
                diff_b != (int64_t)elem_off * 2) {
                return false;
            }
            /* Walk up at most 3 single-predecessor preheader blocks from entry_pred to
             * ivd->def_block, verifying no aliasing memory write/barrier/call intervenes. */
            PirBlockId cur_b = entry_pred;
            bool found_def_blk = false;
            for (uint32_t hop = 0u; hop < 4u; ++hop) {
                const PirBlock *cb = &fn->blocks.data[cur_b];
                uint32_t start_j = 0u;
                if (cur_b == ivd->def_block) {
                    bool saw = false;
                    for (uint32_t ej = 0u; ej + 1u < cb->insts.len; ++ej) {
                        if (cb->insts.data[ej] == ivd->def_inst) {
                            start_j = ej + 1u;
                            saw = true;
                            break;
                        }
                    }
                    if (!saw) return false;
                    found_def_blk = true;
                }
                for (uint32_t ej = start_j; ej + 1u < cb->insts.len; ++ej) {
                    const PirInst *ei = &fn->insts.data[cb->insts.data[ej]];
                    uint32_t eff = pir_inst_effects(mod, fn, ei);
                    if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) return false;
                    if ((eff & PIR_EFF_MAY_WRITE_MEM) != 0u) {
                        if (ei->op != PIR_OP_STORE || ei->operand_count < 2u) return false;
                        uint32_t ssz = pir_type_bits(ei->ty, target->ptr_bytes) / 8u;
                        if (ssz == 0u) ssz = 8u;
                        PirPtrInfo pe_st = pir_alias_decompose(fn, ei->operands[1], target->ptr_bytes);
                        PirPtrInfo pi_ld = pir_alias_decompose(fn, ini->operands[0], target->ptr_bytes);
                        PirAliasResult ar = pir_alias_query_cached(mod, ei->operands[1], &pe_st, ssz,
                                                                   ini->operands[0], &pi_ld, 2u,
                                                                   target->ptr_bytes);
                        if (ar != PIR_ALIAS_NO &&
                            !(ar == PIR_ALIAS_MAY && (ei->flags & PIR_FLAG_VOLATILE) == 0u &&
                              pir_alias_compare_bases(mod, &pe_st, &pi_ld) != PIR_BASE_SAME &&
                              pir_tbaa_noalias(ei->tbaa, ini->tbaa))) {
                            return false;
                        }
                    }
                }
                if (found_def_blk) break;
                if (cfg->preds[cur_b].len != 1u) return false;
                cur_b = cfg->preds[cur_b].data[0];
                if (loop->in_loop[cur_b]) return false;
            }
            if (!found_def_blk) return false;
        }
    }

    /* Symbolically analyze body_bid to verify exact multi-accumulator i16x16->i32 MAC structure. */
    uint32_t orig_nvals = fn->values.len;
    int32_t  *val_slot = (int32_t *)malloc((orig_nvals + 1u) * sizeof(int32_t));
    uint32_t  info_cap = hdr_nparams + nb + 1u;
    XcValInfo *vinfo   = (XcValInfo *)calloc(info_cap, sizeof(XcValInfo));
    if (!val_slot || !vinfo) abort();
    for (uint32_t v = 0u; v <= orig_nvals; ++v) val_slot[v] = -1;
    uint32_t n_vinfo = 0u;

    for (uint32_t c = 0u; c < n_carries; ++c) {
        if (!carries[c].used_in_body) continue;
        uint32_t s = n_vinfo++;
        val_slot[carries[c].val] = (int32_t)s;
        vinfo[s].tag    = 1u;
        vinfo[s].ptr_id = carries[c].ptr_id;
        vinfo[s].off0   = carries[c].elem_off;
    }
    for (uint32_t a = 0u; a < n_ssa_accs; ++a) {
        uint32_t s = n_vinfo++;
        val_slot[ssa_accs[a].val] = (int32_t)s;
        vinfo[s].tag     = 3u;
        vinfo[s].acc_idx = (uint8_t)a;
        vinfo[s].nterms  = 0u;
    }

    PirOperand sum_base;
    memset(&sum_base, 0, sizeof(sum_base));
    bool     has_sum_base = false;
    uint8_t  sum_tbaa = (uint8_t)PIR_TBAA_ANY;
    bool     has_sum_tbaa = false;
    uint8_t  stream_tbaa[2] = { (uint8_t)PIR_TBAA_ANY, (uint8_t)PIR_TBAA_ANY };
    bool     has_stream_tbaa[2] = { false, false };
    for (uint32_t c = 0u; c < n_carries; ++c) {
        const PirInst *bni_c = &fn->insts.data[fn->values.data[carries[c].back_val].def_inst];
        uint8_t cpi = carries[c].ptr_id;
        if (!has_stream_tbaa[cpi]) {
            stream_tbaa[cpi] = bni_c->tbaa;
            has_stream_tbaa[cpi] = true;
        } else if (stream_tbaa[cpi] != bni_c->tbaa) {
            stream_tbaa[cpi] = (uint8_t)PIR_TBAA_ANY;
        }
        if (carries[c].used_in_body) {
            const PirInst *ini_c = &fn->insts.data[fn->values.data[carries[c].init_op.u.val].def_inst];
            if (stream_tbaa[cpi] != ini_c->tbaa) {
                stream_tbaa[cpi] = (uint8_t)PIR_TBAA_ANY;
            }
        }
    }
    XcMemAcc mem_accs[XC_MAX_ACCS];
    uint32_t n_mem_accs = 0u;
    memset(mem_accs, 0, sizeof(mem_accs));
    for (uint32_t m = 0u; m < XC_MAX_ACCS; ++m) mem_accs[m].cur_val = PIR_INVALID_ID;

    uint32_t x_align = 2u, y_align = 2u;
    bool body_ok = true;
    for (uint32_t j = 0u; j < nb && body_ok; ++j) {
        PirInstId iid = body->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins)) continue;
        if (ins->results[1] != PIR_INVALID_ID ||
            (ins->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            body_ok = false;
            break;
        }
        if (iid == iv_step_id || iid == ptrs[0].step_id || iid == ptrs[1].step_id) continue;

        if (ins->op == PIR_OP_LOAD) {
            if (ins->operand_count < 1u || ins->results[0] == PIR_INVALID_ID) {
                body_ok = false;
                break;
            }
            if (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I16) {
                uint8_t pi = 0u;
                int64_t boff = 0;
                if (!xc_decomp_stream_ptr(fn, ptrs, step_bytes, ins->operands[0], &pi, &boff) ||
                    (boff & 1) != 0 || boff < -32 || boff > 32) {
                    body_ok = false;
                    break;
                }
                uint32_t la = pir_clamp_vec_align(ins->align, 2u);
                if (pi == 0u && la < x_align) x_align = la;
                if (pi == 1u && la < y_align) y_align = la;
                if (!has_stream_tbaa[pi]) {
                    stream_tbaa[pi] = ins->tbaa;
                    has_stream_tbaa[pi] = true;
                } else if (stream_tbaa[pi] != ins->tbaa) {
                    stream_tbaa[pi] = (uint8_t)PIR_TBAA_ANY;
                }
                uint32_t s = n_vinfo++;
                val_slot[ins->results[0]] = (int32_t)s;
                vinfo[s].tag    = 1u;
                vinfo[s].ptr_id = pi;
                vinfo[s].off0   = (int32_t)(boff / 2);
            } else if (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32 &&
                       n_ssa_accs == 0u) {
                PirOperand root;
                int64_t soff = 0;
                if (!xc_peel_ptr(fn, ins->operands[0], PIR_INVALID_ID, PIR_INVALID_ID, &root, &soff) ||
                    !operand_outside_loop(fn, loop, root) || pir_op_is_tls_sym(mod, &root) ||
                    base_ptr_type_of(mod, fn, root).addrspace != 0u ||
                    (soff & 3) != 0 || soff < -4096 || soff > 4096) {
                    body_ok = false;
                    break;
                }
                if (!has_sum_base) {
                    sum_base = root;
                    has_sum_base = true;
                } else if (!op_same_base(sum_base, root)) {
                    body_ok = false;
                    break;
                }
                if (!has_sum_tbaa) {
                    sum_tbaa = ins->tbaa;
                    has_sum_tbaa = true;
                } else if (sum_tbaa != ins->tbaa) {
                    sum_tbaa = (uint8_t)PIR_TBAA_ANY;
                }
                uint32_t mi = n_mem_accs;
                for (uint32_t m = 0u; m < n_mem_accs; ++m) {
                    if (mem_accs[m].slot_off == soff) { mi = m; break; }
                }
                if (mi == n_mem_accs) {
                    if (n_mem_accs >= XC_MAX_ACCS) { body_ok = false; break; }
                    mem_accs[mi].slot_off = soff;
                    mem_accs[mi].align    = pir_clamp_vec_align(ins->align, 4u);
                    mem_accs[mi].cur_val  = PIR_INVALID_ID;
                    mem_accs[mi].stored   = false;
                    n_mem_accs++;
                }
                uint32_t s = n_vinfo++;
                val_slot[ins->results[0]] = (int32_t)s;
                if (mem_accs[mi].cur_val != PIR_INVALID_ID && val_slot[mem_accs[mi].cur_val] >= 0) {
                    vinfo[s] = vinfo[val_slot[mem_accs[mi].cur_val]];
                } else {
                    vinfo[s].tag     = 3u;
                    vinfo[s].acc_idx = (uint8_t)mi;
                    vinfo[s].nterms  = 0u;
                }
            } else {
                body_ok = false;
                break;
            }
            continue;
        }

        if (ins->op == PIR_OP_STORE) {
            if (n_ssa_accs > 0u || !has_sum_base || ins->operand_count < 2u ||
                ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I32 ||
                ins->operands[0].kind != PIR_OPER_VAL) {
                body_ok = false;
                break;
            }
            PirOperand root;
            int64_t soff = 0;
            if (!xc_peel_ptr(fn, ins->operands[1], PIR_INVALID_ID, PIR_INVALID_ID, &root, &soff) ||
                !op_same_base(sum_base, root)) {
                body_ok = false;
                break;
            }
            uint32_t mi = UINT32_MAX;
            for (uint32_t m = 0u; m < n_mem_accs; ++m) {
                if (mem_accs[m].slot_off == soff) { mi = m; break; }
            }
            PirValueId sv = ins->operands[0].u.val;
            if (mi == UINT32_MAX || sv >= orig_nvals || val_slot[sv] < 0 ||
                vinfo[val_slot[sv]].tag != 3u || vinfo[val_slot[sv]].acc_idx != (uint8_t)mi) {
                body_ok = false;
                break;
            }
            uint32_t sa = pir_clamp_vec_align(ins->align, 4u);
            if (sa < mem_accs[mi].align) mem_accs[mi].align = sa;
            if (!has_sum_tbaa) {
                sum_tbaa = ins->tbaa;
                has_sum_tbaa = true;
            } else if (sum_tbaa != ins->tbaa) {
                sum_tbaa = (uint8_t)PIR_TBAA_ANY;
            }
            mem_accs[mi].cur_val = sv;
            mem_accs[mi].stored  = true;
            continue;
        }

        if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
            ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32 &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < orig_nvals) {
            int32_t cs = val_slot[ins->operands[0].u.val];
            if (cs >= 0 && vinfo[cs].tag == 1u) {
                uint32_t s = n_vinfo++;
                val_slot[ins->results[0]] = (int32_t)s;
                vinfo[s] = vinfo[cs];
                continue;
            }
        }

        if (ins->op == PIR_OP_MUL && ins->operand_count == 2u &&
            ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32 &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_VAL &&
            ins->operands[0].u.val < orig_nvals && ins->operands[1].u.val < orig_nvals) {
            int32_t s0 = val_slot[ins->operands[0].u.val];
            int32_t s1 = val_slot[ins->operands[1].u.val];
            if (s0 >= 0 && s1 >= 0 && vinfo[s0].tag == 1u && vinfo[s1].tag == 1u &&
                vinfo[s0].ptr_id != vinfo[s1].ptr_id) {
                uint32_t s = n_vinfo++;
                val_slot[ins->results[0]] = (int32_t)s;
                vinfo[s].tag  = 2u;
                vinfo[s].off0 = (vinfo[s0].ptr_id == 0u) ? vinfo[s0].off0 : vinfo[s1].off0;
                vinfo[s].off1 = (vinfo[s0].ptr_id == 0u) ? vinfo[s1].off0 : vinfo[s0].off0;
                continue;
            }
        }

        if (ins->op == PIR_OP_ADD && ins->operand_count == 2u &&
            ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32 &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_VAL &&
            ins->operands[0].u.val < orig_nvals && ins->operands[1].u.val < orig_nvals) {
            int32_t s0 = val_slot[ins->operands[0].u.val];
            int32_t s1 = val_slot[ins->operands[1].u.val];
            if (s0 >= 0 && s1 >= 0 &&
                ((vinfo[s0].tag == 3u && vinfo[s1].tag == 2u) ||
                 (vinfo[s1].tag == 3u && vinfo[s0].tag == 2u))) {
                int32_t sa = (vinfo[s0].tag == 3u) ? s0 : s1;
                int32_t sp = (vinfo[s0].tag == 3u) ? s1 : s0;
                if (vinfo[sa].nterms >= U) { body_ok = false; break; }
                uint32_t s = n_vinfo++;
                val_slot[ins->results[0]] = (int32_t)s;
                vinfo[s] = vinfo[sa];
                vinfo[s].t_off0[vinfo[s].nterms] = vinfo[sp].off0;
                vinfo[s].t_off1[vinfo[s].nterms] = vinfo[sp].off1;
                vinfo[s].nterms++;
                continue;
            }
        }

        /* Only allow pure hoistable address/constant helpers beyond tracked ops. */
        if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) == 0u) {
            body_ok = false;
            break;
        }
    }

    const bool use_mem_accs = (n_ssa_accs == 0u);
    const uint32_t n_accs = use_mem_accs ? n_mem_accs : n_ssa_accs;
    if (!body_ok || n_accs < 2u || n_accs > XC_MAX_ACCS) goto xc_fail;

    /* Verify every accumulator sums exactly U consecutive (x[x_base+t] * y[lag[m]+t]) terms. */
    uint8_t x_pi = 0u, y_pi = 1u;
    int32_t x_base_off = 0;
    int32_t lags[XC_MAX_ACCS];
    bool matched_orient = false;

    for (uint8_t try_xpi = 0u; try_xpi < 2u && !matched_orient; ++try_xpi) {
        uint8_t try_ypi = (uint8_t)(1u - try_xpi);
        bool ok = true;
        int32_t cand_xbase = 0;
        int32_t cand_lags[XC_MAX_ACCS];

        for (uint32_t m = 0u; m < n_accs && ok; ++m) {
            PirValueId fv = use_mem_accs ? mem_accs[m].cur_val : ssa_accs[m].back_val;
            if ((use_mem_accs && !mem_accs[m].stored) ||
                fv == PIR_INVALID_ID || fv >= orig_nvals || val_slot[fv] < 0) {
                ok = false;
                break;
            }
            const XcValInfo *fi = &vinfo[val_slot[fv]];
            if (fi->tag != 3u || fi->acc_idx != (uint8_t)m || fi->nterms != (uint8_t)U) {
                ok = false;
                break;
            }
            int32_t min_xo = INT32_MAX;
            for (uint32_t t = 0u; t < U; ++t) {
                int32_t xo = (try_xpi == 0u) ? fi->t_off0[t] : fi->t_off1[t];
                if (xo < min_xo) min_xo = xo;
            }
            if (m == 0u) cand_xbase = min_xo;
            else if (min_xo != cand_xbase) { ok = false; break; }

            uint32_t seen_mask = 0u;
            int32_t  lag_m = 0;
            for (uint32_t t = 0u; t < U; ++t) {
                int32_t xo = (try_xpi == 0u) ? fi->t_off0[t] : fi->t_off1[t];
                int32_t yo = (try_xpi == 0u) ? fi->t_off1[t] : fi->t_off0[t];
                int32_t rel = xo - cand_xbase;
                if (rel < 0 || rel >= (int32_t)U || (seen_mask & (1u << (uint32_t)rel)) != 0u) {
                    ok = false;
                    break;
                }
                seen_mask |= (1u << (uint32_t)rel);
                int32_t d = yo - rel;
                if (t == 0u) lag_m = d;
                else if (d != lag_m) { ok = false; break; }
            }
            if (seen_mask != ((1u << U) - 1u)) ok = false;
            cand_lags[m] = lag_m;
        }
        if (ok) {
            x_pi       = try_xpi;
            y_pi       = try_ypi;
            x_base_off = cand_xbase;
            for (uint32_t m = 0u; m < n_accs; ++m) lags[m] = cand_lags[m];
            matched_orient = true;
        }
    }
    if (!matched_orient) goto xc_fail;

    /* Choose SIMD width and unroll factor (vf must be a multiple of U). */
    const uint32_t vf = (pir_target_prefer_vec_bits(target) >= 256u) ? 8u : 4u;
    if ((vf % U) != 0u) goto xc_fail;
    const uint32_t unroll = (vf == 4u) ? 2u : 1u;
    const uint32_t elems_per_iter = vf * unroll; /* 8 elements = 32 MACs on 4-acc */

    /* Determine static vs runtime alias safety between sum_base and x/y streams. */
    bool need_x_alias = false, need_y_alias = false;
    int64_t min_slot_off = 0, max_slot_end = 0;
    if (use_mem_accs) {
        min_slot_off = mem_accs[0].slot_off;
        max_slot_end = mem_accs[0].slot_off + 4;
        for (uint32_t m = 1u; m < n_accs; ++m) {
            if (mem_accs[m].slot_off < min_slot_off) min_slot_off = mem_accs[m].slot_off;
            if (mem_accs[m].slot_off + 4 > max_slot_end) max_slot_end = mem_accs[m].slot_off + 4;
        }
        PirPtrInfo p_sum = pir_alias_decompose(fn, sum_base, target->ptr_bytes);
        PirPtrInfo p_x   = pir_alias_decompose(fn, ptrs[x_pi].init_op, target->ptr_bytes);
        PirPtrInfo p_y   = pir_alias_decompose(fn, ptrs[y_pi].init_op, target->ptr_bytes);
        PirBaseRelation rel_x = pir_alias_compare_bases(mod, &p_sum, &p_x);
        PirBaseRelation rel_y = pir_alias_compare_bases(mod, &p_sum, &p_y);
        need_x_alias = (rel_x != PIR_BASE_DISJOINT) &&
                       !(rel_x != PIR_BASE_SAME && !op_same_base(sum_base, ptrs[x_pi].init_op) &&
                         pir_tbaa_noalias(sum_tbaa, stream_tbaa[x_pi]));
        need_y_alias = (rel_y != PIR_BASE_DISJOINT) &&
                       !(rel_y != PIR_BASE_SAME && !op_same_base(sum_base, ptrs[y_pi].init_op) &&
                         pir_tbaa_noalias(sum_tbaa, stream_tbaa[y_pi]));
    }

    int32_t min_lag = lags[0], max_lag = lags[0];
    for (uint32_t m = 1u; m < n_accs; ++m) {
        if (lags[m] < min_lag) min_lag = lags[m];
        if (lags[m] > max_lag) max_lag = lags[m];
    }

    /* Emit rv_guard -> rv_pre -> rv_hdr -> rv_body -> rv_exit -> hdr_bid. */
    {
        const uint32_t sline = hcmp->src_line;
        const bool is_signed    = cl.is_signed;
        const bool is_inclusive = cl.is_inclusive;
        PirType i64_ty  = pir_type_scalar(PIR_SCALAR_I64);
        PirType i32_ty  = pir_type_scalar(PIR_SCALAR_I32);
        PirType i16_ty  = pir_type_scalar(PIR_SCALAR_I16);
        PirType i8_ty   = pir_type_scalar(PIR_SCALAR_I8);
        PirType void_ty = pir_type_scalar(PIR_SCALAR_VOID);
        PirType ptr0_ty = pir_type_scalar(PIR_SCALAR_PTR);
        PirType v16_ty  = pir_type_vec(vec_type_for_scalar_lane(PIR_SCALAR_I16, vf));
        PirType v32_ty  = pir_type_vec(vec_type_for_scalar_lane(PIR_SCALAR_I32, vf));

        /* Snapshot entry args before mutating entry_pred terminator. */
        PirOperand entry_args[XC_MAX_PARAMS];
        for (uint32_t k = 0u; k < hdr_nparams; ++k) {
            entry_args[k] = ep_term->targets[ep_tidx].args[k];
        }

        PirBlockId guard_bid = pir_fn_new_block(mod, fn, "rv_guard", sline);
        PirBlockId vpre_bid  = pir_fn_new_block(mod, fn, "rv_pre", sline);
        PirBlockId vhdr_bid  = pir_fn_new_block(mod, fn, "rv_hdr", sline);
        PirBlockId vbody_bid = pir_fn_new_block(mod, fn, "rv_body", sline);
        PirBlockId vexit_bid = pir_fn_new_block(mod, fn, "rv_exit", sline);

        fn->insts.data[ep_term_id].targets[ep_tidx].target    = guard_bid;
        fn->insts.data[ep_term_id].targets[ep_tidx].arg_count = 0u;
        fn->insts.data[ep_term_id].targets[ep_tidx].args      = NULL;

        /* rv_guard: verify iv0 < limit (or <=), count >= elems_per_iter, and optional alias checks. */
        PirOperand iv0_64 = red_widen_to_i64(mod, fn, guard_bid, iv_init, iv_ty, is_signed, "xc_iv0", sline);
        PirOperand lim_64 = red_widen_to_i64(mod, fn, guard_bid, cl.cmp_rhs, lv_op_type(fn, cl.cmp_rhs),
                                             is_signed, "xc_lim", sline);
        PirValueId c_ord = lv_emit_bin(mod, fn, guard_bid,
                                       is_signed
                                           ? (is_inclusive ? PIR_OP_CMP_LE_S : PIR_OP_CMP_LT_S)
                                           : (is_inclusive ? PIR_OP_CMP_LE_U : PIR_OP_CMP_LT_U),
                                       i64_ty, i8_ty, PIR_FLAG_NONE, iv0_64, lim_64, "xc_ord", sline);
        PirValueId diff = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE,
                                      lim_64, iv0_64, "xc_diff", sline);
        PirValueId rem_cnt = diff;
        PirValueId c_max = PIR_INVALID_ID;
        if (is_inclusive) {
            uint64_t max_val = (iv_ty.u.scalar == PIR_SCALAR_I32)
                             ? (is_signed ? 0x7FFFFFFFULL : 0xFFFFFFFFULL)
                             : (is_signed ? 0x7FFFFFFFFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL);
            c_max = lv_emit_bin(mod, fn, guard_bid,
                                is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U,
                                i64_ty, i8_ty, PIR_FLAG_NONE,
                                lim_64, pir_op_imm_i(max_val, false, i64_ty), "xc_max", sline);
            rem_cnt = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                  pir_op_val(diff, i64_ty), pir_op_imm_i(1u, false, i64_ty), "xc_cnt", sline);
        }
        PirValueId c_ge = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(rem_cnt, i64_ty),
                                      pir_op_imm_i((uint64_t)elems_per_iter, false, i64_ty),
                                      "xc_ge", sline);
        PirValueId c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(c_ord, i8_ty), pir_op_val(c_ge, i8_ty), "xc_go", sline);
        if (c_max != PIR_INVALID_ID) {
            c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                               pir_op_val(c_go, i8_ty), pir_op_val(c_max, i8_ty), "xc_gom", sline);
        }
        PirValueId nvec = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i64_ty, i64_ty, PIR_FLAG_NONE,
                                      pir_op_val(rem_cnt, i64_ty),
                                      pir_op_imm_i(~((uint64_t)elems_per_iter - 1u), false, i64_ty),
                                      "xc_nvec", sline);

        if (need_x_alias || need_y_alias) {
            if (iv_ty.u.scalar == PIR_SCALAR_I64) {
                PirValueId c_sz = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LT_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                              pir_op_val(nvec, i64_ty),
                                              pir_op_imm_i(UINT64_C(1) << 56u, false, i64_ty),
                                              "xc_sz", sline);
                c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                   pir_op_val(c_go, i8_ty), pir_op_val(c_sz, i8_ty), "xc_gosz", sline);
            }
            PirOperand s_mat = lv_materialize_sym_base(mod, fn, guard_bid, sum_base, ptr0_ty, sline);
            PirOperand s_lo  = xc_emit_ptr_off(mod, fn, guard_bid, s_mat, ptr0_ty, min_slot_off, "xc_slo", sline);
            PirOperand s_int = pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty,
                                                     s_lo, "xc_si", sline), i64_ty);
            PirOperand s_len = pir_op_imm_i((uint64_t)(max_slot_end - min_slot_off), false, i64_ty);
            if (need_x_alias) {
                PirOperand x_lo  = xc_emit_ptr_off(mod, fn, guard_bid, ptrs[x_pi].init_op, ptr0_ty,
                                                   (int64_t)x_base_off * 2, "xc_xlo", sline);
                PirOperand x_int = pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty,
                                                         x_lo, "xc_xi", sline), i64_ty);
                PirValueId x_len = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                               pir_op_val(nvec, i64_ty), pir_op_imm_i(1u, false, i64_ty),
                                               "xc_xl", sline);
                PirValueId d1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, s_int, x_int, "xc_xd1", sline);
                PirValueId d2 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, x_int, s_int, "xc_xd2", sline);
                PirValueId k1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                            pir_op_val(d1, i64_ty), pir_op_val(x_len, i64_ty), "xc_xk1", sline);
                PirValueId k2 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                            pir_op_val(d2, i64_ty), s_len, "xc_xk2", sline);
                PirValueId ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                            pir_op_val(k1, i8_ty), pir_op_val(k2, i8_ty), "xc_xok", sline);
                c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                   pir_op_val(c_go, i8_ty), pir_op_val(ok, i8_ty), "xc_gox", sline);
            }
            if (need_y_alias) {
                PirOperand y_lo  = xc_emit_ptr_off(mod, fn, guard_bid, ptrs[y_pi].init_op, ptr0_ty,
                                                   (int64_t)min_lag * 2, "xc_ylo", sline);
                PirOperand y_int = pir_op_val(lv_emit_un(mod, fn, guard_bid, PIR_OP_PTRTOINT, i64_ty, i64_ty,
                                                         y_lo, "xc_yi", sline), i64_ty);
                PirValueId y_el  = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                               pir_op_val(nvec, i64_ty),
                                               pir_op_imm_i((uint64_t)(max_lag - min_lag), false, i64_ty),
                                               "xc_ye", sline);
                PirValueId y_len = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, i64_ty, i64_ty, PIR_FLAG_NONE,
                                               pir_op_val(y_el, i64_ty), pir_op_imm_i(1u, false, i64_ty),
                                               "xc_yl", sline);
                PirValueId d1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, s_int, y_int, "xc_yd1", sline);
                PirValueId d2 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, i64_ty, i64_ty, PIR_FLAG_NONE, y_int, s_int, "xc_yd2", sline);
                PirValueId k1 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                            pir_op_val(d1, i64_ty), pir_op_val(y_len, i64_ty), "xc_yk1", sline);
                PirValueId k2 = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, i64_ty, i8_ty, PIR_FLAG_NONE,
                                            pir_op_val(d2, i64_ty), s_len, "xc_yk2", sline);
                PirValueId ok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                            pir_op_val(k1, i8_ty), pir_op_val(k2, i8_ty), "xc_yok", sline);
                c_go = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                   pir_op_val(c_go, i8_ty), pir_op_val(ok, i8_ty), "xc_goy", sline);
            }
        }

        PirInst gbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        gbr.operands = pir_alloc_ops(mod, 1u);
        gbr.operands[0] = pir_op_val(c_go, i8_ty);
        gbr.operand_count = 1u;
        gbr.targets[0].target = vpre_bid;
        gbr.targets[1].target = hdr_bid;
        gbr.targets[1].args   = pir_alloc_ops(mod, hdr_nparams);
        for (uint32_t k = 0u; k < hdr_nparams; ++k) gbr.targets[1].args[k] = entry_args[k];
        gbr.targets[1].arg_count = hdr_nparams;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gbr);

        /* rv_pre: splat zero accumulator vector, jump to rv_hdr(0, x_init, y_init, vzero...). */
        PirValueId vzero = lv_emit_un(mod, fn, vpre_bid, PIR_OP_SPLAT, v32_ty, v32_ty,
                                      pir_op_imm_i(0u, false, i32_ty), "xc_z", sline);

        uint32_t vhdr_argc = 3u + n_accs;
        PirValueId vk = pir_fn_new_val(mod, fn, "xc_k", i64_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PirValueId vx_cur = pir_fn_new_val(mod, fn, "xc_xp", ptr0_ty, vhdr_bid, PIR_INVALID_ID, 1u);
        PirValueId vy_cur = pir_fn_new_val(mod, fn, "xc_yp", ptr0_ty, vhdr_bid, PIR_INVALID_ID, 2u);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, vk);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, vx_cur);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, vy_cur);
        PirValueId va_cur[XC_MAX_ACCS];
        for (uint32_t m = 0u; m < n_accs; ++m) {
            va_cur[m] = pir_fn_new_val(mod, fn, "xc_a", v32_ty, vhdr_bid, PIR_INVALID_ID, 3u + m);
            PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, va_cur[m]);
        }

        PirInst pre_j = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        pre_j.targets[0].target    = vhdr_bid;
        pre_j.targets[0].args      = pir_alloc_ops(mod, vhdr_argc);
        pre_j.targets[0].args[0]   = pir_op_imm_i(0u, false, i64_ty);
        pre_j.targets[0].args[1]   = ptrs[x_pi].init_op;
        pre_j.targets[0].args[2]   = ptrs[y_pi].init_op;
        for (uint32_t m = 0u; m < n_accs; ++m) {
            pre_j.targets[0].args[3u + m] = pir_op_val(vzero, v32_ty);
        }
        pre_j.targets[0].arg_count = vhdr_argc;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, pre_j);

        /* rv_hdr: loop while vk != nvec. */
        PirValueId vcmp = lv_emit_bin(mod, fn, vhdr_bid, PIR_OP_CMP_NE, i64_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(vk, i64_ty), pir_op_val(nvec, i64_ty), "xc_cmp", sline);
        PirInst vbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        vbr.operands = pir_alloc_ops(mod, 1u);
        vbr.operands[0] = pir_op_val(vcmp, i8_ty);
        vbr.operand_count = 1u;
        vbr.targets[0].target = vbody_bid;
        vbr.targets[1].target = vexit_bid;
        pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, vbr);

        /* rv_body: unroll x (load.v{vf}i16 x, M x (load.v{vf}i16 y[lag], sext, mul, add)) -> smlal/pmaddwd. */
        PirValueId va_run[XC_MAX_ACCS];
        for (uint32_t m = 0u; m < n_accs; ++m) va_run[m] = va_cur[m];

        uint32_t load_x_al = (x_pi == 0u) ? x_align : y_align;
        uint32_t load_y_al = (y_pi == 0u) ? x_align : y_align;

        for (uint32_t u = 0u; u < unroll; ++u) {
            int64_t x_off_b = ((int64_t)x_base_off + (int64_t)(u * vf)) * 2;
            PirOperand xp = xc_emit_ptr_off(mod, fn, vbody_bid, pir_op_val(vx_cur, ptr0_ty),
                                            ptr0_ty, x_off_b, "xc_xp", sline);
            PirValueId vx16 = pir_fn_new_val(mod, fn, "xc_lx", v16_ty, vbody_bid, PIR_INVALID_ID, 0u);
            PirInst ldx = pir_make_inst(PIR_OP_LOAD, v16_ty, sline, 0u);
            ldx.align = load_x_al;
            ldx.operands = pir_alloc_ops(mod, 1u);
            ldx.operands[0] = xp;
            ldx.operand_count = 1u;
            ldx.results[0] = vx16;
            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ldx);

            PirValueId vx32 = lv_emit_un(mod, fn, vbody_bid, PIR_OP_SEXT, v32_ty, v32_ty,
                                         pir_op_val(vx16, v16_ty), "xc_wx", sline);

            for (uint32_t m = 0u; m < n_accs; ++m) {
                int64_t y_off_b = ((int64_t)lags[m] + (int64_t)(u * vf)) * 2;
                PirOperand yp = xc_emit_ptr_off(mod, fn, vbody_bid, pir_op_val(vy_cur, ptr0_ty),
                                                ptr0_ty, y_off_b, "xc_yp", sline);
                PirValueId vy16 = pir_fn_new_val(mod, fn, "xc_ly", v16_ty, vbody_bid, PIR_INVALID_ID, 0u);
                PirInst ldy = pir_make_inst(PIR_OP_LOAD, v16_ty, sline, 0u);
                ldy.align = load_y_al;
                ldy.operands = pir_alloc_ops(mod, 1u);
                ldy.operands[0] = yp;
                ldy.operand_count = 1u;
                ldy.results[0] = vy16;
                pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, ldy);

                PirValueId vy32 = lv_emit_un(mod, fn, vbody_bid, PIR_OP_SEXT, v32_ty, v32_ty,
                                             pir_op_val(vy16, v16_ty), "xc_wy", sline);
                PirValueId prod = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_MUL, v32_ty, v32_ty,
                                              PIR_FLAG_NONE, pir_op_val(vx32, v32_ty),
                                              pir_op_val(vy32, v32_ty), "xc_mul", sline);
                va_run[m] = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_ADD, v32_ty, v32_ty,
                                        PIR_FLAG_NONE, pir_op_val(va_run[m], v32_ty),
                                        pir_op_val(prod, v32_ty), "xc_acc", sline);
            }
        }

        PirValueId vk_next = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                         pir_op_val(vk, i64_ty),
                                         pir_op_imm_i((uint64_t)elems_per_iter, false, i64_ty),
                                         "xc_kn", sline);
        PirOperand vx_next = xc_emit_ptr_off(mod, fn, vbody_bid, pir_op_val(vx_cur, ptr0_ty),
                                             ptr0_ty, (int64_t)(elems_per_iter * 2u), "xc_xpn", sline);
        PirOperand vy_next = xc_emit_ptr_off(mod, fn, vbody_bid, pir_op_val(vy_cur, ptr0_ty),
                                             ptr0_ty, (int64_t)(elems_per_iter * 2u), "xc_ypn", sline);

        PirInst bj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        bj.targets[0].target    = vhdr_bid;
        bj.targets[0].args      = pir_alloc_ops(mod, vhdr_argc);
        bj.targets[0].args[0]   = pir_op_val(vk_next, i64_ty);
        bj.targets[0].args[1]   = vx_next;
        bj.targets[0].args[2]   = vy_next;
        for (uint32_t m = 0u; m < n_accs; ++m) {
            bj.targets[0].args[3u + m] = pir_op_val(va_run[m], v32_ty);
        }
        bj.targets[0].arg_count = vhdr_argc;
        pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, bj);

        /* rv_exit: horizontal reduce each accumulator, update sum slots or SSA accs,
         * reload exit window carries from end pointers, and jump to scalar hdr_bid. */
        PirValueId acc_mid[XC_MAX_ACCS];
        PirOperand sum_mat;
        memset(&sum_mat, 0, sizeof(sum_mat));
        if (use_mem_accs) {
            sum_mat = lv_materialize_sym_base(mod, fn, vexit_bid, sum_base, ptr0_ty, sline);
        }
        for (uint32_t m = 0u; m < n_accs; ++m) {
            PirValueId hval = lv_emit_horiz_reduce(mod, fn, vexit_bid, va_cur[m], v32_ty, i32_ty,
                                                   vf, 4u, PIR_OP_ADD, PIR_FLAG_NONE,
                                                   "xc_sh", "xc_rd", "xc_hv", sline);
            if (use_mem_accs) {
                PirOperand sp = xc_emit_ptr_off(mod, fn, vexit_bid, sum_mat, ptr0_ty,
                                                mem_accs[m].slot_off, "xc_sp", sline);
                PirValueId oldv = pir_fn_new_val(mod, fn, "xc_so", i32_ty, vexit_bid, PIR_INVALID_ID, 0u);
                PirInst lds = pir_make_inst(PIR_OP_LOAD, i32_ty, sline, 0u);
                lds.align = mem_accs[m].align;
                lds.operands = pir_alloc_ops(mod, 1u);
                lds.operands[0] = sp;
                lds.operand_count = 1u;
                lds.results[0] = oldv;
                pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, lds);

                PirValueId newv = lv_emit_bin(mod, fn, vexit_bid, PIR_OP_ADD, i32_ty, i32_ty,
                                              PIR_FLAG_NONE, pir_op_val(oldv, i32_ty),
                                              pir_op_val(hval, i32_ty), "xc_sn", sline);
                PirInst sts = pir_make_inst(PIR_OP_STORE, i32_ty, sline, 0u);
                sts.align = mem_accs[m].align;
                sts.operands = pir_alloc_ops(mod, 2u);
                sts.operands[0] = pir_op_val(newv, i32_ty);
                sts.operands[1] = sp;
                sts.operand_count = 2u;
                pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, sts);
                acc_mid[m] = newv;
            } else {
                acc_mid[m] = lv_emit_bin(mod, fn, vexit_bid, PIR_OP_ADD, i32_ty, i32_ty,
                                         PIR_FLAG_NONE, ssa_accs[m].init_op,
                                         pir_op_val(hval, i32_ty), "xc_am", sline);
            }
        }

        PirValueId iv_end64 = lv_emit_bin(mod, fn, vexit_bid, PIR_OP_ADD, i64_ty, i64_ty,
                                          PIR_FLAG_NONE, iv0_64, pir_op_val(nvec, i64_ty),
                                          "xc_ie64", sline);
        PirOperand iv_tail = pir_op_val(iv_end64, i64_ty);
        if (iv_ty.u.scalar != PIR_SCALAR_I64) {
            PirValueId iv_t = lv_emit_un(mod, fn, vexit_bid, PIR_OP_TRUNC, iv_ty, iv_ty,
                                         iv_tail, "xc_iet", sline);
            iv_tail = pir_op_val(iv_t, iv_ty);
        }

        PirInst ej = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        ej.targets[0].target    = hdr_bid;
        ej.targets[0].args      = pir_alloc_ops(mod, hdr_nparams);
        ej.targets[0].arg_count = hdr_nparams;
        ej.targets[0].args[iv_idx]            = iv_tail;
        ej.targets[0].args[ptrs[x_pi].param_idx] = pir_op_val(vx_cur, ptr0_ty);
        ej.targets[0].args[ptrs[y_pi].param_idx] = pir_op_val(vy_cur, ptr0_ty);
        for (uint32_t c = 0u; c < n_carries; ++c) {
            PirValueId end_p = (carries[c].ptr_id == x_pi) ? vx_cur : vy_cur;
            PirOperand cp = xc_emit_ptr_off(mod, fn, vexit_bid, pir_op_val(end_p, ptr0_ty),
                                            ptr0_ty, (int64_t)carries[c].elem_off * 2,
                                            "xc_cp", sline);
            PirValueId cv = pir_fn_new_val(mod, fn, "xc_cv", i16_ty, vexit_bid, PIR_INVALID_ID, 0u);
            PirInst ldc = pir_make_inst(PIR_OP_LOAD, i16_ty, sline, 0u);
            ldc.align = (carries[c].ptr_id == 0u) ? x_align : y_align;
            ldc.operands = pir_alloc_ops(mod, 1u);
            ldc.operands[0] = cp;
            ldc.operand_count = 1u;
            ldc.results[0] = cv;
            pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ldc);
            ej.targets[0].args[carries[c].param_idx] = pir_op_val(cv, i16_ty);
        }
        for (uint32_t m = 0u; m < n_ssa_accs; ++m) {
            ej.targets[0].args[ssa_accs[m].param_idx] = pir_op_val(acc_mid[m], i32_ty);
        }
        for (uint32_t f = 0u; f < n_flags; ++f) {
            ej.targets[0].args[flags[f].param_idx] = flags[f].back_op;
        }
        pir_fn_append_inst(fn, &fn->blocks.data[vexit_bid].insts, ej);
    }

    free(val_slot);
    free(vinfo);
    return true;

xc_fail:
    free(val_slot);
    free(vinfo);
    return false;
}

/* Emit one sad_vf-wide u8->u16 absolute-difference vector chunk in `bid`. */
static PirValueId lv_emit_u8_sad_chunk(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                       PirOperand base_a, PirType pty_a,
                                       PirOperand base_b, PirType pty_b,
                                       PirOperand idx_op, bool has_off,
                                       PirType v8i8_ty, PirType v8i16_ty, PirType vmask_ty,
                                       PirValueId vzero, uint32_t sline) {
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    PirOperand pa_op = has_off
        ? pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, pty_a, PIR_FLAG_NONE,
                                 base_a, idx_op, "sad_pa", sline), pty_a)
        : base_a;
    PirValueId la8 = pir_fn_new_val(mod, fn, "sad_a8", v8i8_ty, bid, PIR_INVALID_ID, 0u);
    PirInst lda = pir_make_inst(PIR_OP_LOAD, v8i8_ty, sline, 0u);
    lda.align = 1u; lda.operands = pir_alloc_ops(mod, 1u); lda.operands[0] = pa_op;
    lda.operand_count = 1u; lda.results[0] = la8;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, lda);
    PirValueId wa = lv_emit_un(mod, fn, bid, PIR_OP_ZEXT, v8i16_ty, v8i16_ty,
                               pir_op_val(la8, v8i8_ty), "sad_wa", sline);

    PirOperand pb_op = has_off
        ? pir_op_val(lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, pty_b, PIR_FLAG_NONE,
                                 base_b, idx_op, "sad_pb", sline), pty_b)
        : base_b;
    PirValueId lb8 = pir_fn_new_val(mod, fn, "sad_b8", v8i8_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ldb = pir_make_inst(PIR_OP_LOAD, v8i8_ty, sline, 0u);
    ldb.align = 1u; ldb.operands = pir_alloc_ops(mod, 1u); ldb.operands[0] = pb_op;
    ldb.operand_count = 1u; ldb.results[0] = lb8;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ldb);
    PirValueId wb = lv_emit_un(mod, fn, bid, PIR_OP_ZEXT, v8i16_ty, v8i16_ty,
                               pir_op_val(lb8, v8i8_ty), "sad_wb", sline);

    PirValueId vd = lv_emit_bin(mod, fn, bid, PIR_OP_SUB, v8i16_ty, v8i16_ty, PIR_FLAG_NONE,
                                pir_op_val(wa, v8i16_ty), pir_op_val(wb, v8i16_ty), "sad_d", sline);
    PirValueId vn = lv_emit_bin(mod, fn, bid, PIR_OP_SUB, v8i16_ty, v8i16_ty, PIR_FLAG_NONE,
                                pir_op_val(vzero, v8i16_ty), pir_op_val(vd, v8i16_ty), "sad_n", sline);
    PirValueId vm = lv_emit_bin(mod, fn, bid, PIR_OP_CMP_LT_S, v8i16_ty, vmask_ty, PIR_FLAG_NONE,
                                pir_op_val(vd, v8i16_ty), pir_op_val(vzero, v8i16_ty), "sad_m", sline);
    return pir_emit_select(mod, fn, bid, v8i16_ty, pir_op_val(vm, vmask_ty),
                           pir_op_val(vn, v8i16_ty), pir_op_val(vd, v8i16_ty), "sad_abs", sline, 0u);
}

/* Vectorize 8-wide unsigned byte SAD reduction loops:
 *   for (i = 0; i < N; ++i) sum += abs((int)a[i] - (int)b[i]);
 * with constant 8 <= N <= 256 (guaranteed zero u16 lane/horizontal overflow: 256*255 <= 65535). */
static bool try_vectorize_u8_sad_loop(PirModule *mod, PirFunction *fn,
                                      const PirTargetSpec *target,
                                      const PirCfg *cfg, const PirLoop *loop) {
    LvCountedLoop cl;
    if (!lv_match_counted_loop(fn, cfg, loop, false, false, 2u, 2u, 2u, 2u, 8u, 28u, &cl)) {
        return false;
    }
    if (cl.cmp_kind != LV_CMP_ASC_LT && cl.cmp_kind != LV_CMP_ASC_LE) return false;
    PirBlockId hdr_bid     = cl.hdr_bid;
    PirBlockId body_bid    = cl.body_bid;
    PirBlockId exit_bid    = cl.exit_bid;
    PirInstId  ep_term_id  = cl.ep_term_id;
    const PirBlock *hdr    = &fn->blocks.data[hdr_bid];
    const PirBlock *body   = &fn->blocks.data[body_bid];
    const PirInst  *ep_term = cl.ep_term;
    const PirInst  *bterm   = cl.bterm;
    const PirInst  *hbr     = cl.hbr;
    const PirInst  *hcmp    = cl.hcmp;
    bool is_signed         = cl.is_signed;
    bool is_inclusive      = cl.is_inclusive;

    uint32_t iv_idx = UINT32_MAX;
    for (uint32_t k = 0u; k < 2u; ++k) {
        if (hdr->params.data[k] == hcmp->operands[0].u.val) {
            PirType t = fn->values.data[hdr->params.data[k]].type;
            if (t.kind == PIR_TYPE_SCALAR &&
                (t.u.scalar == PIR_SCALAR_I32 || t.u.scalar == PIR_SCALAR_I64)) {
                iv_idx = k;
                break;
            }
        }
    }
    if (iv_idx == UINT32_MAX) return false;
    uint32_t acc_idx = 1u - iv_idx;
    PirValueId iv  = hdr->params.data[iv_idx];
    PirValueId acc = hdr->params.data[acc_idx];
    PirType iv_ty  = fn->values.data[iv].type;
    PirType acc_ty = fn->values.data[acc].type;
    if (acc_ty.kind != PIR_TYPE_SCALAR || acc_ty.u.scalar != PIR_SCALAR_I32) return false;

    int64_t init_i64 = 0, lim_i64 = 0;
    if (!op_is_imm_i64(fn, ep_term->targets[0].args[iv_idx], &init_i64) || init_i64 != 0) return false;
    if (!op_is_imm_i64(fn, hcmp->operands[1], &lim_i64)) return false;
    if (lim_i64 < 0 || lim_i64 > 256) return false;
    int64_t trips = is_inclusive ? (lim_i64 + 1) : lim_i64;
    if (trips < 8 || trips > 256) return false;
    uint16_t pref_bits = pir_target_prefer_vec_bits(target);
    uint32_t sad_vf = 8u;
    if (pref_bits >= 512u && trips >= 32)      sad_vf = 32u;
    else if (pref_bits >= 256u && trips >= 16) sad_vf = 16u;
    int64_t vlimit = (trips / (int64_t)sad_vf) * (int64_t)sad_vf;

    PirOperand iv_back  = bterm->targets[0].args[iv_idx];
    PirOperand acc_back = bterm->targets[0].args[acc_idx];
    if (iv_back.kind != PIR_OPER_VAL || acc_back.kind != PIR_OPER_VAL) return false;
    PirInstId step_id = fn->values.data[iv_back.u.val].def_inst;
    PirInstId acc_id  = fn->values.data[acc_back.u.val].def_inst;
    if (step_id == PIR_INVALID_ID || acc_id == PIR_INVALID_ID) return false;
    if (fn->values.data[iv_back.u.val].def_block != body_bid ||
        fn->values.data[acc_back.u.val].def_block != body_bid) return false;

    const PirInst *step_ins = &fn->insts.data[step_id];
    uint64_t step_c = 0u;
    if (step_ins->op != PIR_OP_ADD ||
        (step_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    bool step_ok = (step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == iv &&
                    op_is_imm_u64(step_ins->operands[1], &step_c) && step_c == 1u) ||
                   (step_ins->operands[1].kind == PIR_OPER_VAL && step_ins->operands[1].u.val == iv &&
                    op_is_imm_u64(step_ins->operands[0], &step_c) && step_c == 1u);
    if (!step_ok) return false;

    /* Match acc_next = add.i32 acc, abs_v */
    const PirInst *add_ins = &fn->insts.data[acc_id];
    if (add_ins->op != PIR_OP_ADD || add_ins->operand_count != 2u ||
        (add_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;
    PirOperand abs_op;
    if (add_ins->operands[0].kind == PIR_OPER_VAL && add_ins->operands[0].u.val == acc) abs_op = add_ins->operands[1];
    else if (add_ins->operands[1].kind == PIR_OPER_VAL && add_ins->operands[1].u.val == acc) abs_op = add_ins->operands[0];
    else return false;
    if (abs_op.kind != PIR_OPER_VAL || fn->values.data[abs_op.u.val].def_block != body_bid) return false;
    PirInstId sel_id = fn->values.data[abs_op.u.val].def_inst;
    if (sel_id == PIR_INVALID_ID) return false;
    const PirInst *sel = &fn->insts.data[sel_id];
    if (sel->op != PIR_OP_SELECT || sel->operand_count != 3u ||
        sel->operands[0].kind != PIR_OPER_VAL || sel->operands[1].kind != PIR_OPER_VAL ||
        sel->operands[2].kind != PIR_OPER_VAL) return false;

    PirInstId cmp_id = fn->values.data[sel->operands[0].u.val].def_inst;
    if (cmp_id == PIR_INVALID_ID || fn->values.data[sel->operands[0].u.val].def_block != body_bid) return false;
    const PirInst *acmp = &fn->insts.data[cmp_id];
    uint64_t zc = 1u;
    if (acmp->operand_count != 2u || acmp->operands[0].kind != PIR_OPER_VAL ||
        !op_is_imm_u64(acmp->operands[1], &zc) || zc != 0u) return false;
    PirValueId diff_v = acmp->operands[0].u.val;
    bool neg_is_true = (acmp->op == PIR_OP_CMP_LT_S || acmp->op == PIR_OP_CMP_LE_S);
    bool neg_is_false = (acmp->op == PIR_OP_CMP_GT_S || acmp->op == PIR_OP_CMP_GE_S);
    if (!neg_is_true && !neg_is_false) return false;
    PirValueId neg_v = neg_is_true ? sel->operands[1].u.val : sel->operands[2].u.val;
    PirValueId pos_v = neg_is_true ? sel->operands[2].u.val : sel->operands[1].u.val;
    if (pos_v != diff_v) return false;
    if (fn->values.data[neg_v].def_block != body_bid || fn->values.data[diff_v].def_block != body_bid) return false;

    PirInstId neg_id  = fn->values.data[neg_v].def_inst;
    PirInstId diff_id = fn->values.data[diff_v].def_inst;
    if (neg_id == PIR_INVALID_ID || diff_id == PIR_INVALID_ID) return false;
    const PirInst *neg_ins  = &fn->insts.data[neg_id];
    const PirInst *diff_ins = &fn->insts.data[diff_id];
    uint64_t nzc = 1u;
    if (neg_ins->op != PIR_OP_SUB || neg_ins->operand_count != 2u ||
        (neg_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !op_is_imm_u64(neg_ins->operands[0], &nzc) || nzc != 0u ||
        neg_ins->operands[1].kind != PIR_OPER_VAL || neg_ins->operands[1].u.val != diff_v) return false;
    if (diff_ins->op != PIR_OP_SUB || diff_ins->operand_count != 2u ||
        (diff_ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        diff_ins->operands[0].kind != PIR_OPER_VAL || diff_ins->operands[1].kind != PIR_OPER_VAL) return false;

    PirValueId za_v = diff_ins->operands[0].u.val;
    PirValueId zb_v = diff_ins->operands[1].u.val;
    if (fn->values.data[za_v].def_block != body_bid || fn->values.data[zb_v].def_block != body_bid) return false;
    PirInstId za_id = fn->values.data[za_v].def_inst;
    PirInstId zb_id = fn->values.data[zb_v].def_inst;
    if (za_id == PIR_INVALID_ID || zb_id == PIR_INVALID_ID) return false;
    const PirInst *za = &fn->insts.data[za_id];
    const PirInst *zb = &fn->insts.data[zb_id];
    if (za->op != PIR_OP_ZEXT || zb->op != PIR_OP_ZEXT ||
        za->operands[0].kind != PIR_OPER_VAL || zb->operands[0].kind != PIR_OPER_VAL) return false;

    PirValueId la_v = za->operands[0].u.val;
    PirValueId lb_v = zb->operands[0].u.val;
    if (fn->values.data[la_v].def_block != body_bid || fn->values.data[lb_v].def_block != body_bid) return false;
    PirInstId la_id = fn->values.data[la_v].def_inst;
    PirInstId lb_id = fn->values.data[lb_v].def_inst;
    if (la_id == PIR_INVALID_ID || lb_id == PIR_INVALID_ID) return false;
    const PirInst *la = &fn->insts.data[la_id];
    const PirInst *lb = &fn->insts.data[lb_id];
    if (la->op != PIR_OP_LOAD || lb->op != PIR_OP_LOAD ||
        (la->flags & PIR_FLAG_VOLATILE) != 0u || (lb->flags & PIR_FLAG_VOLATILE) != 0u ||
        la->ty.kind != PIR_TYPE_SCALAR || la->ty.u.scalar != PIR_SCALAR_I8 ||
        lb->ty.kind != PIR_TYPE_SCALAR || lb->ty.u.scalar != PIR_SCALAR_I8) return false;

    PirOperand base_a, base_b;
    if (!red_match_load_ptr(mod, fn, loop, body_bid, iv, false, is_signed, 1u, la->operands[0], &base_a) ||
        !red_match_load_ptr(mod, fn, loop, body_bid, iv, false, is_signed, 1u, lb->operands[0], &base_b)) {
        return false;
    }

    /* Ensure no other side-effecting instructions exist in body and nothing escapes. */
    uint32_t nb = body->insts.len - 1u;
    if (!check_no_external_uses(fn, body_bid, NULL)) return false;
    for (uint32_t j = 0u; j < nb; ++j) {
        PirInstId iid = body->insts.data[j];
        if (iid == la_id || iid == lb_id || iid == step_id || iid == acc_id ||
            iid == sel_id || iid == cmp_id || iid == neg_id || iid == diff_id ||
            iid == za_id || iid == zb_id) continue;
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins)) continue;
        if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) == 0u) return false;
    }

    /* Emit sad_vf-wide (8/16/32) v*i8 -> v*i16 SAD (straight-line for 1..2 exact chunks,
     * otherwise a vector loop), bypassing the dead scalar epilogue when trips == vlimit! */
    uint32_t sline = hcmp->src_line;
    PirOperand acc_init = ep_term->targets[0].args[acc_idx];
    uint32_t h_exit_side = (hbr->targets[0].target == exit_bid) ? 0u : 1u;
    PirBranchTarget h_exit_bt = hbr->targets[h_exit_side];
    if (h_exit_bt.arg_count > 0u) {
        PirOperand *ea = pir_alloc_ops(mod, h_exit_bt.arg_count);
        memcpy(ea, h_exit_bt.args, h_exit_bt.arg_count * sizeof(PirOperand));
        h_exit_bt.args = ea;
    }
    bool bypass_hdr = (trips == vlimit &&
                       !lv_hdr_has_external_uses(fn, hdr_bid, body_bid, acc) &&
                       lv_exit_bt_can_bypass_hdr(fn, &h_exit_bt, hdr_bid, body_bid, acc));

    PirType void_ty  = pir_type_scalar(PIR_SCALAR_VOID);
    PirType i8_ty    = pir_type_scalar(PIR_SCALAR_I8);
    PirType i16_ty   = pir_type_scalar(PIR_SCALAR_I16);
    PirType i64_ty   = pir_type_scalar(PIR_SCALAR_I64);
    PirType pty_a    = base_ptr_type_of(mod, fn, base_a);
    PirType pty_b    = base_ptr_type_of(mod, fn, base_b);
    PirVecType v_i8_vt  = (sad_vf == 32u) ? PIR_VEC_V32I8  : (sad_vf == 16u) ? PIR_VEC_V16I8  : PIR_VEC_V8I8;
    PirVecType v_i16_vt = (sad_vf == 32u) ? PIR_VEC_V32I16 : (sad_vf == 16u) ? PIR_VEC_V16I16 : PIR_VEC_V8I16;
    PirType v8i8_ty  = pir_type_vec(v_i8_vt);
    PirType v8i16_ty = pir_type_vec(v_i16_vt);
    PirType vmask_ty = pir_type_vec(pir_vec_mask_type(v_i16_vt));

    PirBlockId epilogue_bid;
    PirValueId final_vacc = PIR_INVALID_ID;
    if (trips == vlimit && trips <= (int64_t)(2u * sad_vf)) {
        uint32_t nchunks = (uint32_t)(trips / (int64_t)sad_vf);
        PirBlockId vpre_bid = pir_fn_new_block(mod, fn, bypass_hdr ? "sad_done" : "sad_exit", sline);
        fn->insts.data[ep_term_id].targets[0].target    = vpre_bid;
        fn->insts.data[ep_term_id].targets[0].arg_count = 0u;
        fn->insts.data[ep_term_id].targets[0].args      = NULL;

        base_a = lv_materialize_sym_base(mod, fn, vpre_bid, base_a, pty_a, sline);
        base_b = lv_materialize_sym_base(mod, fn, vpre_bid, base_b, pty_b, sline);
        PirValueId vzero = lv_emit_un(mod, fn, vpre_bid, PIR_OP_SPLAT, v8i16_ty, v8i16_ty,
                                      pir_op_imm_i(0u, false, i16_ty), "sad_z", sline);
        for (uint32_t c = 0u; c < nchunks; ++c) {
            uint64_t off = (uint64_t)c * (uint64_t)sad_vf;
            PirValueId vs = lv_emit_u8_sad_chunk(mod, fn, vpre_bid, base_a, pty_a, base_b, pty_b,
                                                 pir_op_imm_i(off, false, i64_ty), off > 0u,
                                                 v8i8_ty, v8i16_ty, vmask_ty, vzero, sline);
            final_vacc = (c == 0u)
                ? vs
                : lv_emit_bin(mod, fn, vpre_bid, PIR_OP_ADD, v8i16_ty, v8i16_ty, PIR_FLAG_NONE,
                              pir_op_val(final_vacc, v8i16_ty), pir_op_val(vs, v8i16_ty),
                              "sad_na", sline);
        }
        epilogue_bid = vpre_bid;
    } else {
        PirBlockId vpre_bid  = pir_fn_new_block(mod, fn, "sad_pre", sline);
        PirBlockId vhdr_bid  = pir_fn_new_block(mod, fn, "sad_hdr", sline);
        PirBlockId vbody_bid = pir_fn_new_block(mod, fn, "sad_body", sline);
        PirBlockId vexit_bid = pir_fn_new_block(mod, fn, bypass_hdr ? "sad_done" : "sad_exit", sline);

        fn->insts.data[ep_term_id].targets[0].target    = vpre_bid;
        fn->insts.data[ep_term_id].targets[0].arg_count = 0u;
        fn->insts.data[ep_term_id].targets[0].args      = NULL;

        /* vpre: splat zero v*i16, materialize addrspace bases, and jump to vhdr(0, vzero) */
        base_a = lv_materialize_sym_base(mod, fn, vpre_bid, base_a, pty_a, sline);
        base_b = lv_materialize_sym_base(mod, fn, vpre_bid, base_b, pty_b, sline);
        PirValueId vzero = lv_emit_un(mod, fn, vpre_bid, PIR_OP_SPLAT, v8i16_ty, v8i16_ty,
                                      pir_op_imm_i(0u, false, i16_ty), "sad_z", sline);
        {
            PirInst j = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
            j.targets[0].target = vhdr_bid;
            j.targets[0].args   = pir_alloc_ops(mod, 2u);
            j.targets[0].args[0] = pir_op_imm_i(0u, false, i64_ty);
            j.targets[0].args[1] = pir_op_val(vzero, v8i16_ty);
            j.targets[0].arg_count = 2u;
            pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, j);
        }

        /* vhdr(%viv: i64, %vacc: v*i16): if %viv < vlimit goto vbody else vexit */
        PirValueId viv  = pir_fn_new_val(mod, fn, "sad_iv", i64_ty, vhdr_bid, PIR_INVALID_ID, 0u);
        PirValueId vacc = pir_fn_new_val(mod, fn, "sad_acc", v8i16_ty, vhdr_bid, PIR_INVALID_ID, 1u);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, viv);
        PIR_VEC_PUSH(&fn->blocks.data[vhdr_bid].params, vacc);
        {
            PirValueId vc = lv_emit_bin(mod, fn, vhdr_bid, PIR_OP_CMP_LT_S, i64_ty, i8_ty, PIR_FLAG_NONE,
                                        pir_op_val(viv, i64_ty), pir_op_imm_i((uint64_t)vlimit, false, i64_ty),
                                        "sad_c", sline);
            PirInst br = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
            br.operands = pir_alloc_ops(mod, 1u); br.operands[0] = pir_op_val(vc, i8_ty);
            br.operand_count = 1u;
            br.targets[0].target = vbody_bid;
            br.targets[1].target = vexit_bid;
            pir_fn_append_inst(fn, &fn->blocks.data[vhdr_bid].insts, br);
        }

        /* vbody: load a & b, zext, abs(a-b), add to vacc, step +sad_vf */
        {
            PirValueId vs = lv_emit_u8_sad_chunk(mod, fn, vbody_bid, base_a, pty_a, base_b, pty_b,
                                                 pir_op_val(viv, i64_ty), true,
                                                 v8i8_ty, v8i16_ty, vmask_ty, vzero, sline);
            PirValueId vnacc = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_ADD, v8i16_ty, v8i16_ty, PIR_FLAG_NONE,
                                           pir_op_val(vacc, v8i16_ty), pir_op_val(vs, v8i16_ty), "sad_na", sline);
            PirValueId vniv  = lv_emit_bin(mod, fn, vbody_bid, PIR_OP_ADD, i64_ty, i64_ty, PIR_FLAG_NONE,
                                           pir_op_val(viv, i64_ty), pir_op_imm_i((uint64_t)sad_vf, false, i64_ty),
                                           "sad_ni", sline);
            PirInst bj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
            bj.targets[0].target = vhdr_bid;
            bj.targets[0].args   = pir_alloc_ops(mod, 2u);
            bj.targets[0].args[0] = pir_op_val(vniv, i64_ty);
            bj.targets[0].args[1] = pir_op_val(vnacc, v8i16_ty);
            bj.targets[0].arg_count = 2u;
            pir_fn_append_inst(fn, &fn->blocks.data[vbody_bid].insts, bj);
        }
        epilogue_bid = vexit_bid;
        final_vacc   = vacc;
    }

    /* epilogue: tree horizontal sum of sad_vf u16 lanes (guaranteed <= 65280) + zext -> exit/hdr */
    {
        PirValueId h16 = lv_emit_horiz_reduce(mod, fn, epilogue_bid, final_vacc, v8i16_ty, i16_ty,
                                              sad_vf, 2u, PIR_OP_ADD, PIR_FLAG_NONE,
                                              "sad_sh", "sad_rd", "sad_h16", sline);
        PirValueId h32 = lv_emit_un(mod, fn, epilogue_bid, PIR_OP_ZEXT, acc_ty, acc_ty,
                                    pir_op_val(h16, i16_ty), "sad_h32", sline);
        PirValueId acc_mid = lv_emit_bin(mod, fn, epilogue_bid, PIR_OP_ADD, acc_ty, acc_ty, PIR_FLAG_NONE,
                                         acc_init, pir_op_val(h32, acc_ty), "sad_mid", sline);

        if (bypass_hdr) {
            lv_replace_external_val_uses(fn, hdr_bid, body_bid, acc, acc_mid);
            lv_undef_external_hdr_dbg_uses(fn, hdr_bid, body_bid);
            PirInst ej = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
            ej.targets[0].target    = exit_bid;
            ej.targets[0].arg_count = h_exit_bt.arg_count;
            if (h_exit_bt.arg_count > 0u) {
                ej.targets[0].args = pir_alloc_ops(mod, h_exit_bt.arg_count);
                for (uint32_t k = 0u; k < h_exit_bt.arg_count; ++k) {
                    PirOperand ea = h_exit_bt.args[k];
                    if (ea.kind == PIR_OPER_VAL && ea.u.val == acc) {
                        ea = pir_op_val(acc_mid, acc_ty);
                    }
                    ej.targets[0].args[k] = ea;
                }
            }
            pir_fn_append_inst(fn, &fn->blocks.data[epilogue_bid].insts, ej);
        } else {
            PirInst ej = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
            ej.targets[0].target = hdr_bid;
            ej.targets[0].args   = pir_alloc_ops(mod, 2u);
            ej.targets[0].args[iv_idx]  = pir_op_imm_i((uint64_t)vlimit, false, iv_ty);
            ej.targets[0].args[acc_idx] = pir_op_val(acc_mid, acc_ty);
            ej.targets[0].arg_count = 2u;
            pir_fn_append_inst(fn, &fn->blocks.data[epilogue_bid].insts, ej);
        }
    }

    return true;
}

/* =========================================================================
 * Stage C4: Generalized 2-Level Outer-Loop Reduction-Nest Vectorization
 *
 * Matches canonical 5-block reduction nests:
 *   outer_hdr(%oh) -> outer_pre -> inner_hdr(%it, %iacc) <-> inner_body -> outer_epi -> outer_hdr(%oh+1)
 *
 * Vectorizes across VF lanes of the outer IV %oh:
 *   - Unit-stride in %oh inside inner_body (e.g. col-sum / global_avg_pool act[t][h]):
 *     emits contiguous vector loads across ALL SIMD targets (RVV/NEON/x64/VSX/VX/LSX/MSA).
 *   - Constant-stride in %oh inside inner_body (e.g. GEMV / 1x1 pointwise conv w[oc][ic]):
 *     on targets with hardware strided vector loads (RVV vlse*.v), eliminates horizontal
 *     reductions and vectorizes the entire outer epilogue (requant/clamp/residual).
 *   - Supports both Mode A (fully vectorized outer epilogue) and Mode B (scalar-unrolled
 *     epilogue when outer_epi has non-vectorizable pure ops like integer div/magic-mul).
 * ========================================================================= */

typedef struct {
    PirOperand root_base;
    PirOperand inner_offs[4];
    uint32_t   n_inner_offs;
    int64_t    coeff_h;
    int64_t    const_off;
} OnPtrDesc;

static bool on_val_in_outer(const PirFunction *fn, const PirLoop *outer, PirValueId v) {
    if (v >= fn->values.len) return false;
    PirBlockId db = fn->values.data[v].def_block;
    return db < fn->blocks.len && outer->in_loop[db];
}

static bool on_op_in_outer(const PirFunction *fn, const PirLoop *outer, PirOperand op) {
    return op.kind == PIR_OPER_VAL && on_val_in_outer(fn, outer, op.u.val);
}

static bool on_match_oh_linear(const PirFunction *fn, const PirLoop *outer,
                               PirValueId oh, bool oh_signed, PirOperand op,
                               int64_t *out_coeff, int64_t *out_const, uint32_t depth) {
    if (depth > 5u) return false;
    int64_t cv = 0;
    if (op_is_imm_i64(fn, op, &cv)) {
        *out_coeff = 0;
        *out_const = cv;
        return true;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirValueId v = op.u.val;
    if (v == oh) {
        *out_coeff = 1;
        *out_const = 0;
        return true;
    }
    if (!on_val_in_outer(fn, outer, v)) return false;
    PirInstId id = fn->values.data[v].def_inst;
    if (id == PIR_INVALID_ID) return false;
    const PirInst *ins = &fn->insts.data[id];
    if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return false;

    PirOpcode expect_ext = oh_signed ? PIR_OP_SEXT : PIR_OP_ZEXT;
    if (ins->op == expect_ext && ins->operand_count == 1u &&
        ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64 &&
        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == oh) {
        *out_coeff = 1;
        *out_const = 0;
        return true;
    }
    if (ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I64 ||
        ins->operand_count != 2u) return false;

    if (ins->op == PIR_OP_SHL) {
        uint64_t sh = 0u;
        if (!op_is_imm_u64(ins->operands[1], &sh) || sh > 10u) return false;
        int64_t c0 = 0, d0 = 0;
        if (!on_match_oh_linear(fn, outer, oh, oh_signed, ins->operands[0], &c0, &d0, depth + 1u)) {
            return false;
        }
        if (c0 < -4096 || c0 > 4096 || d0 < -1048576 || d0 > 1048576) return false;
        *out_coeff = c0 << sh;
        *out_const = d0 << sh;
        return true;
    }
    if (ins->op == PIR_OP_MUL) {
        int64_t k = 0;
        PirOperand inner_op;
        if (op_is_imm_i64(fn, ins->operands[1], &k))      inner_op = ins->operands[0];
        else if (op_is_imm_i64(fn, ins->operands[0], &k)) inner_op = ins->operands[1];
        else return false;
        if (k < -4096 || k > 4096) return false;
        int64_t c0 = 0, d0 = 0;
        if (!on_match_oh_linear(fn, outer, oh, oh_signed, inner_op, &c0, &d0, depth + 1u)) {
            return false;
        }
        if (c0 < -4096 || c0 > 4096 || d0 < -1048576 || d0 > 1048576) return false;
        *out_coeff = c0 * k;
        *out_const = d0 * k;
        return true;
    }
    if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) {
        int64_t c0 = 0, d0 = 0, c1 = 0, d1 = 0;
        if (on_match_oh_linear(fn, outer, oh, oh_signed, ins->operands[0], &c0, &d0, depth + 1u) &&
            on_match_oh_linear(fn, outer, oh, oh_signed, ins->operands[1], &c1, &d1, depth + 1u)) {
            int64_t cc = (ins->op == PIR_OP_ADD) ? (c0 + c1) : (c0 - c1);
            int64_t dd = (ins->op == PIR_OP_ADD) ? (d0 + d1) : (d0 - d1);
            if (cc >= -4096 && cc <= 4096 && dd >= -1048576 && dd <= 1048576) {
                *out_coeff = cc;
                *out_const = dd;
                return true;
            }
        }
    }
    return false;
}

/* Decompose a pointer in opre/ibody/oepi into root_base + inner_offs + coeff_h*ext(oh) + const_off. */
static bool on_decompose_ptr(const PirFunction *fn, const PirLoop *outer,
                             PirValueId oh, bool oh_signed, const uint8_t *dep_oh,
                             PirOperand ptr_op, OnPtrDesc *out) {
    memset(out, 0, sizeof(*out));
    PirOperand cur = ptr_op;
    for (uint32_t hop = 0u; hop < 6u; ++hop) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) break;
        if (!on_val_in_outer(fn, outer, cur.u.val)) break;
        PirInstId id = fn->values.data[cur.u.val].def_inst;
        if (id == PIR_INVALID_ID) return false;
        const PirInst *ins = &fn->insts.data[id];
        if (ins->op == PIR_OP_ADDR) {
            out->root_base = cur;
            return true;
        }
        if (ins->op != PIR_OP_PTR_ADD || ins->operand_count != 2u ||
            ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I64) {
            return false;
        }
        int64_t cc = 0, dd = 0;
        if (on_match_oh_linear(fn, outer, oh, oh_signed, ins->operands[1], &cc, &dd, 0u)) {
            out->coeff_h   += cc;
            out->const_off += dd;
        } else {
            /* Must be an oh-independent offset (e.g. inner IV t * stride or ic). */
            if (ins->operands[1].kind == PIR_OPER_VAL &&
                ins->operands[1].u.val < fn->values.len && dep_oh[ins->operands[1].u.val]) {
                return false;
            }
            if (out->n_inner_offs >= 4u) return false;
            out->inner_offs[out->n_inner_offs++] = ins->operands[1];
        }
        cur = ins->operands[0];
    }
    /* Root base must be outside outer (or an addr inst inside outer handled above). */
    if (on_op_in_outer(fn, outer, cur)) return false;
    out->root_base = cur;
    return true;
}

static bool on_same_root_base(const PirFunction *fn, PirOperand a, PirOperand b) {
    if (pir_operand_eq_exact(a, b)) return true;
    if (a.kind == PIR_OPER_VAL && b.kind == PIR_OPER_VAL &&
        a.u.val < fn->values.len && b.u.val < fn->values.len) {
        PirInstId ia = fn->values.data[a.u.val].def_inst;
        PirInstId ib = fn->values.data[b.u.val].def_inst;
        if (ia != PIR_INVALID_ID && ib != PIR_INVALID_ID) {
            const PirInst *da = &fn->insts.data[ia];
            const PirInst *db = &fn->insts.data[ib];
            if (da->op == PIR_OP_ADDR && db->op == PIR_OP_ADDR &&
                da->operand_count == 1u && db->operand_count == 1u &&
                pir_operand_eq_exact(da->operands[0], db->operands[0])) {
                return true;
            }
        }
    }
    return false;
}

static PirOperand on_imm_i64(int64_t v) {
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    if (v < 0) return pir_op_imm_i((uint64_t)(-(v + 1)) + 1u, true, i64_ty);
    return pir_op_imm_i((uint64_t)v, false, i64_ty);
}

static bool on_bases_disjoint(const PirModule *mod, const PirFunction *fn,
                              PirOperand a, uint8_t tbaa_a,
                              PirOperand b, uint8_t tbaa_b) {
    if (on_same_root_base(fn, a, b)) return false;
    PirPtrInfo pa = pir_alias_decompose(fn, a, 8u);
    PirPtrInfo pb = pir_alias_decompose(fn, b, 8u);
    PirBaseRelation rel = pir_alias_compare_bases(mod, &pa, &pb);
    if (rel == PIR_BASE_DISJOINT) return true;
    return rel != PIR_BASE_SAME && pir_tbaa_noalias(tbaa_a, tbaa_b);
}

/* Materialize root_base + inner_offs (remapped via smap_v) + coeff_h*oh64 + const_off in `dst_bid`. */
static PirOperand on_emit_ptr_base(PirModule *mod, PirFunction *fn, PirBlockId dst_bid,
                                   const OnPtrDesc *pd, PirValueId oh64,
                                   const PirValueId *smap_v, uint32_t orig_nvals,
                                   uint32_t sline) {
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    PirOperand base = pd->root_base;
    if (base.kind == PIR_OPER_VAL && base.u.val < orig_nvals &&
        smap_v && smap_v[base.u.val] != PIR_INVALID_ID) {
        PirValueId mv = smap_v[base.u.val];
        base = pir_op_val(mv, fn->values.data[mv].type);
    } else if (base.kind == PIR_OPER_VAL && base.u.val < fn->values.len) {
        PirInstId di = fn->values.data[base.u.val].def_inst;
        if (di != PIR_INVALID_ID && fn->insts.data[di].op == PIR_OP_ADDR &&
            fn->insts.data[di].operand_count == 1u) {
            PirType pty = fn->values.data[base.u.val].type;
            PirOperand sym = fn->insts.data[di].operands[0];
            PirValueId av = lv_emit_un(mod, fn, dst_bid, PIR_OP_ADDR, pty, pty,
                                       sym, "on_ad", sline);
            base = pir_op_val(av, pty);
        }
    }
    PirType pty = lv_op_type(fn, base);
    /* Apply oh linear offset first: base + coeff_h * oh64 */
    if (pd->coeff_h != 0) {
        PirOperand hoff = pir_op_val(oh64, i64_ty);
        if (pd->coeff_h > 0 && ((uint64_t)pd->coeff_h & ((uint64_t)pd->coeff_h - 1u)) == 0u) {
            uint32_t sh = 0u;
            uint64_t v = (uint64_t)pd->coeff_h;
            while (v > 1u) { v >>= 1u; sh++; }
            if (sh > 0u) {
                PirValueId sv = lv_emit_bin(mod, fn, dst_bid, PIR_OP_SHL, i64_ty, i64_ty,
                                            PIR_FLAG_NONE, hoff,
                                            pir_op_imm_i((uint64_t)sh, false, i64_ty),
                                            "on_hs", sline);
                hoff = pir_op_val(sv, i64_ty);
            }
        } else if (pd->coeff_h != 1) {
            PirValueId mv = lv_emit_bin(mod, fn, dst_bid, PIR_OP_MUL, i64_ty, i64_ty,
                                        PIR_FLAG_NONE, hoff, on_imm_i64(pd->coeff_h),
                                        "on_hm", sline);
            hoff = pir_op_val(mv, i64_ty);
        }
        PirValueId pv = lv_emit_bin(mod, fn, dst_bid, PIR_OP_PTR_ADD, i64_ty, pty,
                                    PIR_FLAG_NONE, base, hoff, "on_hp", sline);
        base = pir_op_val(pv, pty);
    }
    /* Apply inner offsets (in reverse order as collected from outer-most ptr_add inward). */
    for (uint32_t k = pd->n_inner_offs; k > 0u; --k) {
        PirOperand ioff = pd->inner_offs[k - 1u];
        if (ioff.kind == PIR_OPER_VAL && ioff.u.val < orig_nvals &&
            smap_v && smap_v[ioff.u.val] != PIR_INVALID_ID) {
            PirValueId mv = smap_v[ioff.u.val];
            ioff = pir_op_val(mv, fn->values.data[mv].type);
        }
        PirValueId pv = lv_emit_bin(mod, fn, dst_bid, PIR_OP_PTR_ADD, i64_ty, pty,
                                    PIR_FLAG_NONE, base, ioff, "on_ip", sline);
        base = pir_op_val(pv, pty);
    }
    if (pd->const_off != 0) {
        PirValueId pv = lv_emit_bin(mod, fn, dst_bid, PIR_OP_PTR_ADD, i64_ty, pty,
                                    PIR_FLAG_NONE, base, on_imm_i64(pd->const_off),
                                    "on_cp", sline);
        base = pir_op_val(pv, pty);
    }
    return base;
}

/* Emit a contiguous or strided vector load of `vf` elements of `elem_ty` starting at `base_ptr`. */
static PirValueId on_emit_vec_load(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                   PirOperand base_ptr, PirType elem_ty, PirType vec_ty,
                                   uint32_t vf, int64_t stride_bytes, uint32_t elem_bytes,
                                   uint32_t align, uint32_t sline) {
    if (stride_bytes == (int64_t)elem_bytes) {
        PirValueId lv = pir_fn_new_val(mod, fn, "on_vl", vec_ty, bid, PIR_INVALID_ID, 0u);
        PirInst ld = pir_make_inst(PIR_OP_LOAD, vec_ty, sline, 0u);
        ld.operands = pir_alloc_ops(mod, 1u);
        ld.operands[0] = base_ptr;
        ld.operand_count = 1u;
        ld.align = align;
        ld.results[0] = lv;
        pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ld);
        return lv;
    }
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);
    PirType pty    = lv_op_type(fn, base_ptr);
    PirValueId acc_v = PIR_INVALID_ID;
    for (uint32_t l = 0u; l < vf; ++l) {
        PirOperand lp = base_ptr;
        if (l > 0u) {
            PirValueId lpv = lv_emit_bin(mod, fn, bid, PIR_OP_PTR_ADD, i64_ty, pty, PIR_FLAG_NONE,
                                         base_ptr, on_imm_i64((int64_t)l * stride_bytes),
                                         "on_sp", sline);
            lp = pir_op_val(lpv, pty);
        }
        PirValueId ev = pir_fn_new_val(mod, fn, "on_se", elem_ty, bid, PIR_INVALID_ID, 0u);
        PirInst ld = pir_make_inst(PIR_OP_LOAD, elem_ty, sline, 0u);
        ld.operands = pir_alloc_ops(mod, 1u);
        ld.operands[0] = lp;
        ld.operand_count = 1u;
        ld.align = align;
        ld.results[0] = ev;
        pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ld);
        if (l == 0u) {
            acc_v = lv_emit_un(mod, fn, bid, PIR_OP_SPLAT, vec_ty, vec_ty,
                               pir_op_val(ev, elem_ty), "on_s0", sline);
        } else {
            PirValueId iv = pir_fn_new_val(mod, fn, "on_si", vec_ty, bid, PIR_INVALID_ID, 0u);
            PirInst ins = pir_make_inst(PIR_OP_INSERT, vec_ty, sline, 0u);
            ins.operands = pir_alloc_ops(mod, 2u);
            ins.operands[0] = pir_op_val(acc_v, vec_ty);
            ins.operands[1] = pir_op_val(ev, elem_ty);
            ins.operand_count = 2u;
            ins.imm_u64 = (uint64_t)l;
            ins.results[0] = iv;
            pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
            acc_v = iv;
        }
    }
    return acc_v;
}

/* Widen v8i8 -> 2x v4i32 (sext or zext) via v8i16 + 2x v4i16 half-extract (matches RVV vwadd/vwmacc!). */
static void on_emit_widen_v8i8_to_2xv4i32(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                          PirValueId v8, bool is_signed,
                                          PirValueId out_v4[2], uint32_t sline) {
    PirOpcode ext_op = is_signed ? PIR_OP_SEXT : PIR_OP_ZEXT;
    PirType v8i8_ty  = pir_type_vec(PIR_VEC_V8I8);
    PirType v8i16_ty = pir_type_vec(PIR_VEC_V8I16);
    PirType v2f64_ty = pir_type_vec(PIR_VEC_V2F64);
    PirType f64_ty   = pir_type_scalar(PIR_SCALAR_F64);
    PirType v4i16_ty = pir_type_vec(PIR_VEC_V4I16);
    PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);

    PirValueId w16 = lv_emit_un(mod, fn, bid, ext_op, v8i16_ty, v8i16_ty,
                                pir_op_val(v8, v8i8_ty), "on_w16", sline);
    PirValueId bc  = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, v2f64_ty, v2f64_ty,
                                pir_op_val(w16, v8i16_ty), "on_bc", sline);
    PirValueId f0  = pir_fn_new_val(mod, fn, "on_f0", f64_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ex0 = pir_make_inst(PIR_OP_EXTRACT, v2f64_ty, sline, 0u);
    ex0.operands = pir_alloc_ops(mod, 1u); ex0.operands[0] = pir_op_val(bc, v2f64_ty);
    ex0.operand_count = 1u; ex0.imm_u64 = 0u; ex0.results[0] = f0;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ex0);

    PirValueId f1  = pir_fn_new_val(mod, fn, "on_f1", f64_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ex1 = pir_make_inst(PIR_OP_EXTRACT, v2f64_ty, sline, 0u);
    ex1.operands = pir_alloc_ops(mod, 1u); ex1.operands[0] = pir_op_val(bc, v2f64_ty);
    ex1.operand_count = 1u; ex1.imm_u64 = 1u; ex1.results[0] = f1;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ex1);

    PirValueId lo16 = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, v4i16_ty, v4i16_ty,
                                 pir_op_val(f0, f64_ty), "on_lo", sline);
    PirValueId hi16 = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, v4i16_ty, v4i16_ty,
                                 pir_op_val(f1, f64_ty), "on_hi", sline);
    out_v4[0] = lv_emit_un(mod, fn, bid, ext_op, v4i32_ty, v4i32_ty,
                           pir_op_val(lo16, v4i16_ty), "on_w0", sline);
    out_v4[1] = lv_emit_un(mod, fn, bid, ext_op, v4i32_ty, v4i32_ty,
                           pir_op_val(hi16, v4i16_ty), "on_w1", sline);
}

/* Pack 2x v4i32 -> v8i8 via trunc.v4i16 + v2f64 + trunc.v8i8. */
static PirValueId on_emit_pack_2xv4i32_to_v8i8(PirModule *mod, PirFunction *fn, PirBlockId bid,
                                               const PirValueId in_v4[2], uint32_t sline) {
    PirType v4i32_ty = pir_type_vec(PIR_VEC_V4I32);
    PirType v4i16_ty = pir_type_vec(PIR_VEC_V4I16);
    PirType f64_ty   = pir_type_scalar(PIR_SCALAR_F64);
    PirType v2f64_ty = pir_type_vec(PIR_VEC_V2F64);
    PirType v8i16_ty = pir_type_vec(PIR_VEC_V8I16);
    PirType v8i8_ty  = pir_type_vec(PIR_VEC_V8I8);

    PirValueId t0 = lv_emit_un(mod, fn, bid, PIR_OP_TRUNC, v4i16_ty, v4i16_ty,
                               pir_op_val(in_v4[0], v4i32_ty), "on_t0", sline);
    PirValueId t1 = lv_emit_un(mod, fn, bid, PIR_OP_TRUNC, v4i16_ty, v4i16_ty,
                               pir_op_val(in_v4[1], v4i32_ty), "on_t1", sline);
    PirValueId f0 = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, f64_ty, f64_ty,
                               pir_op_val(t0, v4i16_ty), "on_pf0", sline);
    PirValueId f1 = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, f64_ty, f64_ty,
                               pir_op_val(t1, v4i16_ty), "on_pf1", sline);
    PirValueId p0 = lv_emit_un(mod, fn, bid, PIR_OP_SPLAT, v2f64_ty, v2f64_ty,
                               pir_op_val(f0, f64_ty), "on_pp0", sline);
    PirValueId p1 = pir_fn_new_val(mod, fn, "on_pp1", v2f64_ty, bid, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(PIR_OP_INSERT, v2f64_ty, sline, 0u);
    ins.operands = pir_alloc_ops(mod, 2u);
    ins.operands[0] = pir_op_val(p0, v2f64_ty);
    ins.operands[1] = pir_op_val(f1, f64_ty);
    ins.operand_count = 2u; ins.imm_u64 = 1u; ins.results[0] = p1;
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, ins);
    PirValueId v16 = lv_emit_un(mod, fn, bid, PIR_OP_BITCAST, v8i16_ty, v8i16_ty,
                                pir_op_val(p1, v2f64_ty), "on_p16", sline);
    return lv_emit_un(mod, fn, bid, PIR_OP_TRUNC, v8i8_ty, v8i8_ty,
                      pir_op_val(v16, v8i16_ty), "on_p8", sline);
}

static bool on_is_pure_vec_binop(PirOpcode op, bool is_fp) {
    if (is_fp) {
        return op == PIR_OP_FADD || op == PIR_OP_FSUB || op == PIR_OP_FMUL || op == PIR_OP_FDIV;
    }
    return op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
           op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR ||
           op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
           (op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U);
}

static bool try_vectorize_outer_reduction_nest(PirModule *mod, PirFunction *fn,
                                               const PirTargetSpec *target,
                                               const PirCfg *cfg, const PirLoopInfo *li,
                                               const PirLoop *outer) {
    if (outer->blocks.len != 5u) return false;
    PirBlockId ohdr_bid = outer->header;
    const PirBlock *ohdr = &fn->blocks.data[ohdr_bid];
    if (ohdr->params.len != 1u || cfg->preds[ohdr_bid].len != 2u ||
        pir_block_non_dbg_count(fn, ohdr) != 2u) {
        return false;
    }

    /* Find unique immediate inner 2-block loop inside `outer`. */
    const PirLoop *inner = NULL;
    for (uint32_t k = 0u; k < li->loops.len; ++k) {
        const PirLoop *cand = &li->loops.data[k];
        if (cand == outer || cand->header == ohdr_bid) continue;
        if (!outer->in_loop[cand->header]) continue;
        if (inner != NULL) return false; /* multiple inner loops */
        inner = cand;
    }
    if (!inner || inner->blocks.len != 2u) return false;

    PirBlockId ihdr_bid  = inner->header;
    PirBlockId ibody_bid = (inner->blocks.data[0] == ihdr_bid) ? inner->blocks.data[1] : inner->blocks.data[0];
    if (!outer->in_loop[ibody_bid]) return false;

    const PirBlock *ihdr  = &fn->blocks.data[ihdr_bid];
    const PirBlock *ibody = &fn->blocks.data[ibody_bid];
    if (ihdr->params.len != 2u || cfg->preds[ihdr_bid].len != 2u ||
        pir_block_non_dbg_count(fn, ihdr) != 2u) {
        return false;
    }
    if (ibody->params.len != 0u || cfg->preds[ibody_bid].len != 1u ||
        cfg->preds[ibody_bid].data[0] != ihdr_bid ||
        pir_block_non_dbg_count(fn, ibody) < 3u) {
        return false;
    }

    /* Match outer header cmp + br -> (opre_bid, oexit_bid). */
    uint32_t ohcmp_idx = 0u;
    if (!lv_find_last_non_dbg_before_term(fn, ohdr, &ohcmp_idx)) return false;
    const PirInst *ohcmp = &fn->insts.data[ohdr->insts.data[ohcmp_idx]];
    const PirInst *ohbr  = &fn->insts.data[ohdr->insts.data[ohdr->insts.len - 1u]];
    if (ohbr->op != PIR_OP_BR || ohbr->operand_count < 1u) return false;

    PirBlockId opre_bid = PIR_INVALID_ID;
    PirBlockId oexit_bid = PIR_INVALID_ID;
    if (outer->in_loop[ohbr->targets[0].target] && !outer->in_loop[ohbr->targets[1].target]) {
        opre_bid  = ohbr->targets[0].target;
        oexit_bid = ohbr->targets[1].target;
    } else if (outer->in_loop[ohbr->targets[1].target] && !outer->in_loop[ohbr->targets[0].target]) {
        opre_bid  = ohbr->targets[1].target;
        oexit_bid = ohbr->targets[0].target;
    } else {
        return false;
    }
    bool oh_signed = false, oh_inclusive = false;
    PirBlockId chk_oexit = PIR_INVALID_ID;
    if (!match_header_cmp(ohcmp, ohbr, opre_bid, 0u, &oh_signed, &oh_inclusive, &chk_oexit) ||
        chk_oexit != oexit_bid) {
        return false;
    }
    PirValueId oh = ohdr->params.data[0];
    if (ohcmp->operands[0].kind != PIR_OPER_VAL || ohcmp->operands[0].u.val != oh) return false;
    PirType oh_ty = fn->values.data[oh].type;
    if (oh_ty.kind != PIR_TYPE_SCALAR ||
        (oh_ty.u.scalar != PIR_SCALAR_I32 && oh_ty.u.scalar != PIR_SCALAR_I64)) return false;
    PirOperand oh_limit = ohcmp->operands[1];
    if (!operand_outside_loop(fn, outer, oh_limit)) return false;

    /* Check opre_bid -> ihdr_bid. */
    if (opre_bid == ohdr_bid || opre_bid == ihdr_bid || opre_bid == ibody_bid) return false;
    const PirBlock *opre = &fn->blocks.data[opre_bid];
    if (opre->params.len != 0u || cfg->preds[opre_bid].len != 1u ||
        cfg->preds[opre_bid].data[0] != ohdr_bid || opre->insts.len == 0u) return false;
    const PirInst *opre_term = &fn->insts.data[opre->insts.data[opre->insts.len - 1u]];
    if (opre_term->op != PIR_OP_JMP || opre_term->targets[0].target != ihdr_bid ||
        opre_term->targets[0].arg_count != 2u) return false;

    /* Match inner header cmp + br -> (ibody_bid, oepi_bid). */
    uint32_t ihcmp_idx = 0u;
    if (!lv_find_last_non_dbg_before_term(fn, ihdr, &ihcmp_idx)) return false;
    const PirInst *ihcmp = &fn->insts.data[ihdr->insts.data[ihcmp_idx]];
    const PirInst *ihbr  = &fn->insts.data[ihdr->insts.data[ihdr->insts.len - 1u]];
    bool it_signed = false, it_inclusive = false;
    PirBlockId oepi_bid = PIR_INVALID_ID;
    if (!match_header_cmp(ihcmp, ihbr, ibody_bid, 0u, &it_signed, &it_inclusive, &oepi_bid)) {
        return false;
    }
    if (oepi_bid == PIR_INVALID_ID || !outer->in_loop[oepi_bid] || inner->in_loop[oepi_bid] ||
        oepi_bid == ohdr_bid || oepi_bid == opre_bid) {
        return false;
    }
    uint32_t ih_exit_side = (ihbr->targets[0].target == oepi_bid) ? 0u : 1u;
    if (ihbr->targets[ih_exit_side].arg_count != 0u) return false;

    uint32_t it_idx = 0u;
    if (ihcmp->operands[0].kind == PIR_OPER_VAL && ihcmp->operands[0].u.val == ihdr->params.data[0]) {
        it_idx = 0u;
    } else if (ihcmp->operands[0].kind == PIR_OPER_VAL && ihcmp->operands[0].u.val == ihdr->params.data[1]) {
        it_idx = 1u;
    } else {
        return false;
    }
    uint32_t acc_idx = 1u - it_idx;
    PirValueId it   = ihdr->params.data[it_idx];
    PirValueId iacc = ihdr->params.data[acc_idx];
    PirType it_ty   = fn->values.data[it].type;
    PirType acc_ty  = fn->values.data[iacc].type;
    if (it_ty.kind != PIR_TYPE_SCALAR ||
        (it_ty.u.scalar != PIR_SCALAR_I32 && it_ty.u.scalar != PIR_SCALAR_I64)) return false;
    if (acc_ty.kind != PIR_TYPE_SCALAR ||
        (acc_ty.u.scalar != PIR_SCALAR_I32 && acc_ty.u.scalar != PIR_SCALAR_F32 &&
         acc_ty.u.scalar != PIR_SCALAR_F64)) return false;
    bool acc_is_fp = (acc_ty.u.scalar == PIR_SCALAR_F32 || acc_ty.u.scalar == PIR_SCALAR_F64);

    PirOperand it_limit = ihcmp->operands[1];
    PirOperand it_init  = opre_term->targets[0].args[it_idx];
    PirOperand acc_init = opre_term->targets[0].args[acc_idx];
    if (!operand_outside_loop(fn, outer, it_limit) ||
        !operand_outside_loop(fn, outer, it_init)) return false;

    /* Check oepi_bid -> ohdr_bid(oh_next) and outer entry pred. */
    const PirBlock *oepi = &fn->blocks.data[oepi_bid];
    if (oepi->params.len != 0u || cfg->preds[oepi_bid].len != 1u ||
        cfg->preds[oepi_bid].data[0] != ihdr_bid || oepi->insts.len == 0u) return false;
    const PirInst *oepi_term = &fn->insts.data[oepi->insts.data[oepi->insts.len - 1u]];
    if (oepi_term->op != PIR_OP_JMP || oepi_term->targets[0].target != ohdr_bid ||
        oepi_term->targets[0].arg_count != 1u ||
        oepi_term->targets[0].args[0].kind != PIR_OPER_VAL) return false;
    PirValueId oh_next = oepi_term->targets[0].args[0].u.val;
    if (oh_next >= fn->values.len || fn->values.data[oh_next].def_block != oepi_bid ||
        fn->values.data[oh_next].def_inst == PIR_INVALID_ID) return false;
    PirInstId oh_step_id = fn->values.data[oh_next].def_inst;
    const PirInst *oh_step = &fn->insts.data[oh_step_id];
    uint64_t step_c = 0u;
    if (oh_step->op != PIR_OP_ADD || oh_step->operand_count != 2u ||
        (oh_step->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !((oh_step->operands[0].kind == PIR_OPER_VAL && oh_step->operands[0].u.val == oh &&
           op_is_imm_u64(oh_step->operands[1], &step_c) && step_c == 1u) ||
          (oh_step->operands[1].kind == PIR_OPER_VAL && oh_step->operands[1].u.val == oh &&
           op_is_imm_u64(oh_step->operands[0], &step_c) && step_c == 1u))) {
        return false;
    }

    PirBlockId entry_pred = (cfg->preds[ohdr_bid].data[0] == oepi_bid)
                            ? cfg->preds[ohdr_bid].data[1]
                            : cfg->preds[ohdr_bid].data[0];
    if (entry_pred == oepi_bid || outer->in_loop[entry_pred]) return false;
    const PirBlock *ep_blk = &fn->blocks.data[entry_pred];
    if (ep_blk->insts.len == 0u) return false;
    if (lv_is_vec_epilogue_or_vec_loop(fn, cfg, ohdr_bid, entry_pred)) {
        return false;
    }
    PirInstId ep_term_id = ep_blk->insts.data[ep_blk->insts.len - 1u];
    const PirInst *ep_term = &fn->insts.data[ep_term_id];
    uint32_t ep_tidx = 0u;
    if (ep_term->op == PIR_OP_JMP) {
        if (ep_term->targets[0].target != ohdr_bid || ep_term->targets[0].arg_count != 1u) return false;
        ep_tidx = 0u;
    } else if (ep_term->op == PIR_OP_BR) {
        bool m0 = (ep_term->targets[0].target == ohdr_bid);
        bool m1 = (ep_term->targets[1].target == ohdr_bid);
        if (m0 == m1) return false;
        ep_tidx = m0 ? 0u : 1u;
        if (ep_term->targets[ep_tidx].arg_count != 1u) return false;
    } else {
        return false;
    }
    PirOperand oh_init = ep_term->targets[ep_tidx].args[0];
    if (!operand_outside_loop(fn, outer, oh_init)) return false;

    /* Verify ibody backedge: it_next = it + 1, iacc_next = add/fadd(iacc, term). */
    const PirInst *ib_term = &fn->insts.data[ibody->insts.data[ibody->insts.len - 1u]];
    if (ib_term->op != PIR_OP_JMP || ib_term->targets[0].target != ihdr_bid ||
        ib_term->targets[0].arg_count != 2u ||
        ib_term->targets[0].args[it_idx].kind != PIR_OPER_VAL ||
        ib_term->targets[0].args[acc_idx].kind != PIR_OPER_VAL) return false;
    PirValueId it_next   = ib_term->targets[0].args[it_idx].u.val;
    PirValueId iacc_next = ib_term->targets[0].args[acc_idx].u.val;
    if (it_next >= fn->values.len || iacc_next >= fn->values.len ||
        fn->values.data[it_next].def_block != ibody_bid ||
        fn->values.data[iacc_next].def_block != ibody_bid ||
        fn->values.data[it_next].def_inst == PIR_INVALID_ID ||
        fn->values.data[iacc_next].def_inst == PIR_INVALID_ID) return false;
    PirInstId it_step_id   = fn->values.data[it_next].def_inst;
    PirInstId iacc_step_id = fn->values.data[iacc_next].def_inst;
    const PirInst *it_step = &fn->insts.data[it_step_id];
    if (it_step->op != PIR_OP_ADD || it_step->operand_count != 2u ||
        (it_step->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !((it_step->operands[0].kind == PIR_OPER_VAL && it_step->operands[0].u.val == it &&
           op_is_imm_u64(it_step->operands[1], &step_c) && step_c == 1u) ||
          (it_step->operands[1].kind == PIR_OPER_VAL && it_step->operands[1].u.val == it &&
           op_is_imm_u64(it_step->operands[0], &step_c) && step_c == 1u))) {
        return false;
    }
    const PirInst *iacc_step = &fn->insts.data[iacc_step_id];
    PirOpcode want_red_op = acc_is_fp ? PIR_OP_FADD : PIR_OP_ADD;
    if (iacc_step->op != want_red_op || iacc_step->operand_count != 2u ||
        (iacc_step->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return false;
    }
    PirOperand term_op;
    if (iacc_step->operands[0].kind == PIR_OPER_VAL && iacc_step->operands[0].u.val == iacc) {
        term_op = iacc_step->operands[1];
    } else if (iacc_step->operands[1].kind == PIR_OPER_VAL && iacc_step->operands[1].u.val == iacc) {
        term_op = iacc_step->operands[0];
    } else {
        return false;
    }

    /* No value defined inside `outer` may be used outside `outer`. */
    uint32_t orig_nvals = fn->values.len;
    for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
        if (outer->in_loop[bi]) continue;
        const PirBlock *blk = &fn->blocks.data[bi];
        for (uint32_t ji = 0u; ji < blk->insts.len; ++ji) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[ji]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (on_op_in_outer(fn, outer, ins->operands[oi])) return false;
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (on_op_in_outer(fn, outer, bt->args[ai])) return false;
                }
            }
        }
    }

    /* Check `iacc` is not used in `ibody` anywhere except `iacc_step_id`, and `oh_next` not used elsewhere. */
    for (uint32_t ji = 0u; ji + 1u < ibody->insts.len; ++ji) {
        PirInstId iid = ibody->insts.data[ji];
        if (iid == iacc_step_id) continue;
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins)) continue;
        for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
            if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val == iacc) {
                return false;
            }
        }
    }
    uint32_t ohbr_exit_side = (ohbr->targets[0].target == oexit_bid) ? 0u : 1u;
    if (ohbr->targets[ohbr_exit_side].arg_count != 0u) return false;

    /* Compute per-value dependence on `oh` across opre, ibody, oepi. */
    uint8_t *dep_oh = (uint8_t *)calloc((size_t)orig_nvals + 1u, 1u);
    if (!dep_oh) return false;
    dep_oh[oh] = 1u;
    bool ok = false;

    /* Collect load/store bases for alias analysis and classify opre + ibody. */
    PirOperand pre_in_loads[16];
    uint8_t    pre_in_load_tbaa[16];
    uint32_t   n_pre_in_loads = 0u;
    bool has_i8_load     = false;
    bool has_unit_in_h   = false;
    bool has_strided_in_h = false;
    bool acc_init_is_load = false;
    OnPtrDesc acc_init_pd;
    uint32_t  acc_init_align = 4u;
    memset(&acc_init_pd, 0, sizeof(acc_init_pd));

    /* Walk opre: only pure address ops, constants, and optional unit-stride acc_init load. */
    for (uint32_t ji = 0u; ji + 1u < opre->insts.len; ++ji) {
        PirInstId iid = opre->insts.data[ji];
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins)) continue;
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
            goto on_fail;
        }
        bool d = false;
        for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
            if (ins->operands[oi].kind == PIR_OPER_VAL &&
                ins->operands[oi].u.val < orig_nvals && dep_oh[ins->operands[oi].u.val]) {
                d = true;
            }
        }
        if (ins->results[0] != PIR_INVALID_ID && d) dep_oh[ins->results[0]] = 1u;

        if (ins->op == PIR_OP_LOAD) {
            /* Only allow acc_init to be a unit-stride load of acc_ty in opre. */
            if (acc_init.kind != PIR_OPER_VAL || ins->results[0] != acc_init.u.val ||
                !pir_type_eq(ins->ty, acc_ty)) {
                goto on_fail;
            }
            if (!on_decompose_ptr(fn, outer, oh, oh_signed, dep_oh, ins->operands[0], &acc_init_pd)) {
                goto on_fail;
            }
            uint32_t acc_eb = pir_scalar_bits(acc_ty.u.scalar, 8u) / 8u;
            if (acc_init_pd.n_inner_offs != 0u || acc_init_pd.coeff_h != (int64_t)acc_eb) {
                goto on_fail;
            }
            acc_init_is_load = true;
            acc_init_align   = ins->align;
            if (n_pre_in_loads >= 16u) goto on_fail;
            pre_in_load_tbaa[n_pre_in_loads] = ins->tbaa;
            pre_in_loads[n_pre_in_loads++] = acc_init_pd.root_base;
        } else if (ins->op == PIR_OP_ADDR || ins->op == PIR_OP_CONST || ins->op == PIR_OP_COPY ||
                   ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT ||
                   ins->op == PIR_OP_SHL || ins->op == PIR_OP_MUL ||
                   ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) {
            /* Pure address/setup helper. */
        } else {
            goto on_fail;
        }
    }
    if (!acc_init_is_load && !operand_outside_loop(fn, outer, acc_init)) {
        /* Allow const in opre as acc_init too. */
        uint64_t dummy_c = 0u;
        if (!pir_op_const_int(fn, acc_init, &dummy_c)) goto on_fail;
    }

    /* Walk ibody: classify each inst as inner-only, addr-helper, oh-load, or oh-vec-op. */
    typedef struct {
        PirInstId iid;
        uint8_t   kind; /* 0=skip/addr, 1=inner_only, 2=oh_load, 3=oh_vec_op */
        OnPtrDesc pd;
        uint32_t  elem_bytes;
    } OnInstInfo;
    OnInstInfo *ib_info = (OnInstInfo *)calloc((size_t)ibody->insts.len + 1u, sizeof(OnInstInfo));
    OnInstInfo *oe_info = (OnInstInfo *)calloc((size_t)oepi->insts.len + 1u, sizeof(OnInstInfo));
    if (!ib_info || !oe_info) { free(ib_info); free(oe_info); goto on_fail; }

    for (uint32_t ji = 0u; ji + 1u < ibody->insts.len; ++ji) {
        PirInstId iid = ibody->insts.data[ji];
        ib_info[ji].iid = iid;
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins) || iid == it_step_id || iid == iacc_step_id) continue;
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
            goto on_fail2;
        }
        bool d = false;
        for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
            if (ins->operands[oi].kind == PIR_OPER_VAL &&
                ins->operands[oi].u.val < orig_nvals && dep_oh[ins->operands[oi].u.val]) {
                d = true;
            }
        }
        if (ins->results[0] != PIR_INVALID_ID && d) dep_oh[ins->results[0]] = 1u;

        if (!d) {
            /* Inner-only instruction (depends only on `it` and outer-invariants): allowed if no store/call. */
            if (ins->op == PIR_OP_LOAD) {
                OnPtrDesc lpd;
                if (!on_decompose_ptr(fn, outer, oh, oh_signed, dep_oh, ins->operands[0], &lpd)) {
                    goto on_fail2;
                }
                if (n_pre_in_loads >= 16u) goto on_fail2;
                pre_in_load_tbaa[n_pre_in_loads] = ins->tbaa;
                pre_in_loads[n_pre_in_loads++] = lpd.root_base;
                ib_info[ji].kind = 1u;
            } else if (ins->op == PIR_OP_STORE || ins->op == PIR_OP_CALL ||
                       ins->op == PIR_OP_CALL_INDIRECT || ins->op == PIR_OP_MEMCPY ||
                       ins->op == PIR_OP_MEMMOVE || ins->op == PIR_OP_MEMSET ||
                       ins->op == PIR_OP_FENCE ||
                       (ins->op >= PIR_OP_ATOMIC_LOAD && ins->op <= PIR_OP_ATOMIC_CMPXCHG)) {
                goto on_fail2;
            } else {
                ib_info[ji].kind = 1u;
            }
            continue;
        }

        /* oh-dependent instruction inside ibody. */
        if (ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_ADDR) {
            ib_info[ji].kind = 0u; /* absorbed into on_decompose_ptr */
            continue;
        }
        if (ins->op == PIR_OP_LOAD) {
            if (ins->ty.kind != PIR_TYPE_SCALAR) goto on_fail2;
            PirScalarType st = ins->ty.u.scalar;
            uint32_t eb = 0u;
            if (!acc_is_fp && st == PIR_SCALAR_I8)       { eb = 1u; has_i8_load = true; }
            else if (!acc_is_fp && st == PIR_SCALAR_I32) { eb = 4u; }
            else if (acc_is_fp && st == acc_ty.u.scalar) { eb = pir_scalar_bits(st, 8u) / 8u; }
            else goto on_fail2;

            OnPtrDesc lpd;
            if (!on_decompose_ptr(fn, outer, oh, oh_signed, dep_oh, ins->operands[0], &lpd)) {
                goto on_fail2;
            }
            if (lpd.coeff_h == 0) goto on_fail2;
            if (lpd.coeff_h == (int64_t)eb) has_unit_in_h = true;
            else                            has_strided_in_h = true;
            if (n_pre_in_loads >= 16u) goto on_fail2;
            pre_in_load_tbaa[n_pre_in_loads] = ins->tbaa;
            pre_in_loads[n_pre_in_loads++] = lpd.root_base;
            ib_info[ji].kind       = 2u;
            ib_info[ji].pd         = lpd;
            ib_info[ji].elem_bytes = eb;
            continue;
        }
        if ((ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) && ins->operand_count == 1u) {
            if (!acc_is_fp && ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32 &&
                ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                ins->operands[0].type.u.scalar == PIR_SCALAR_I8) {
                ib_info[ji].kind = 3u;
                continue;
            }
            /* Address-width sext/zext (i32->i64) is absorbed by pointer decomposition. */
            if (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64) {
                ib_info[ji].kind = 0u;
                continue;
            }
            goto on_fail2;
        }
        if (on_is_pure_vec_binop(ins->op, acc_is_fp) && ins->operand_count == 2u &&
            pir_type_eq(ins->ty, acc_ty)) {
            ib_info[ji].kind = 3u;
            continue;
        }
        if (ins->op == PIR_OP_FMA && acc_is_fp && ins->operand_count == 3u &&
            pir_type_eq(ins->ty, acc_ty)) {
            ib_info[ji].kind = 3u;
            continue;
        }
        /* Address arithmetic on i64 (shl/mul/add/sub) absorbed by pointer decomposition. */
        if (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64 &&
            (ins->op == PIR_OP_SHL || ins->op == PIR_OP_MUL ||
             ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB)) {
            ib_info[ji].kind = 0u;
            continue;
        }
        goto on_fail2;
    }

    if (!has_unit_in_h && !has_strided_in_h) goto on_fail2;
    if (has_strided_in_h && !pir_target_has_hw_strided_vec_mem(target)) goto on_fail2;
    if (term_op.kind != PIR_OPER_VAL || term_op.u.val >= orig_nvals || !dep_oh[term_op.u.val]) {
        goto on_fail2;
    }

    /* Mark `iacc` as oh-dependent for epilogue analysis (each lane of oh has its own iacc!). */
    dep_oh[iacc] = 1u;

    /* Analyze oepi for Mode A (Vectorized) vs Mode B (Scalar-Unrolled). */
    bool epi_vec_ok    = true;
    uint32_t epi_comp_ops = 0u;
    uint32_t epi_real_cnt = 0u;
    uint32_t epi_store_cnt = 0u;
    uint32_t epi_load_cnt  = 0u;
    OnPtrDesc epi_stores[4];
    uint32_t  epi_store_eb[4];
    uint8_t   epi_store_tbaa[4];
    OnPtrDesc epi_loads[8];
    uint32_t  epi_load_eb[8];
    uint8_t   epi_load_tbaa[8];
    bool      epi_mode_b_ok = true;

    for (uint32_t ji = 0u; ji + 1u < oepi->insts.len; ++ji) {
        PirInstId iid = oepi->insts.data[ji];
        oe_info[ji].iid = iid;
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins) || iid == oh_step_id) continue;
        epi_real_cnt++;
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
            goto on_fail2;
        }
        if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
            ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE || ins->op == PIR_OP_MEMSET ||
            ins->op == PIR_OP_FENCE ||
            (ins->op >= PIR_OP_ATOMIC_LOAD && ins->op <= PIR_OP_ATOMIC_CMPXCHG)) {
            goto on_fail2;
        }
        bool d = false;
        for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
            if (ins->operands[oi].kind == PIR_OPER_VAL &&
                ins->operands[oi].u.val < orig_nvals && dep_oh[ins->operands[oi].u.val]) {
                d = true;
            }
        }
        if (ins->results[0] != PIR_INVALID_ID && d) dep_oh[ins->results[0]] = 1u;

        if (ins->op == PIR_OP_STORE) {
            if (ins->ty.kind != PIR_TYPE_SCALAR) goto on_fail2;
            PirScalarType st = ins->ty.u.scalar;
            uint32_t eb = 0u;
            if (!acc_is_fp && st == PIR_SCALAR_I8)       eb = 1u;
            else if (!acc_is_fp && st == PIR_SCALAR_I32) eb = 4u;
            else if (acc_is_fp && st == acc_ty.u.scalar) eb = pir_scalar_bits(st, 8u) / 8u;
            else goto on_fail2;

            OnPtrDesc spd;
            if (!on_decompose_ptr(fn, outer, oh, oh_signed, dep_oh, ins->operands[1], &spd) ||
                spd.n_inner_offs != 0u || spd.coeff_h != (int64_t)eb) {
                goto on_fail2;
            }
            if (epi_store_cnt >= 4u) goto on_fail2;
            epi_stores[epi_store_cnt]     = spd;
            epi_store_eb[epi_store_cnt]   = eb;
            epi_store_tbaa[epi_store_cnt] = ins->tbaa;
            epi_store_cnt++;
            oe_info[ji].kind       = 4u; /* store */
            oe_info[ji].pd         = spd;
            oe_info[ji].elem_bytes = eb;
            if (st == PIR_SCALAR_I8 && !has_i8_load) epi_vec_ok = false;
            continue;
        }
        if (ins->op == PIR_OP_LOAD) {
            epi_mode_b_ok = false; /* keep Mode B simple: no loads in epilogue */
            if (ins->ty.kind != PIR_TYPE_SCALAR) { epi_vec_ok = false; continue; }
            PirScalarType st = ins->ty.u.scalar;
            uint32_t eb = 0u;
            if (!acc_is_fp && st == PIR_SCALAR_I8 && has_i8_load) eb = 1u;
            else if (!acc_is_fp && st == PIR_SCALAR_I32)          eb = 4u;
            else if (acc_is_fp && st == acc_ty.u.scalar)          eb = pir_scalar_bits(st, 8u) / 8u;
            else { epi_vec_ok = false; continue; }
            OnPtrDesc lpd;
            if (!on_decompose_ptr(fn, outer, oh, oh_signed, dep_oh, ins->operands[0], &lpd) ||
                lpd.n_inner_offs != 0u || lpd.coeff_h != (int64_t)eb) {
                epi_vec_ok = false;
                continue;
            }
            if (epi_load_cnt >= 8u) { epi_vec_ok = false; continue; }
            epi_loads[epi_load_cnt]     = lpd;
            epi_load_eb[epi_load_cnt]   = eb;
            epi_load_tbaa[epi_load_cnt] = ins->tbaa;
            epi_load_cnt++;
            oe_info[ji].kind       = 2u; /* unit-stride load */
            oe_info[ji].pd         = lpd;
            oe_info[ji].elem_bytes = eb;
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_ADDR || ins->op == PIR_OP_CONST) {
            oe_info[ji].kind = 0u;
            continue;
        }
        if (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I64 &&
            (ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SHL ||
             ins->op == PIR_OP_MUL || ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB)) {
            oe_info[ji].kind = 0u; /* address helper */
            continue;
        }
        /* Check if vectorizable in Mode A. */
        if (d) {
            if (on_is_pure_vec_binop(ins->op, acc_is_fp) && ins->operand_count == 2u &&
                pir_type_eq(ins->ty, acc_ty)) {
                oe_info[ji].kind = 3u;
                epi_comp_ops++;
            } else if (!acc_is_fp && (ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) &&
                       ins->operand_count == 1u &&
                       ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I32 &&
                       ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                       ins->operands[0].type.u.scalar == PIR_SCALAR_I8) {
                oe_info[ji].kind = 3u;
            } else if (!acc_is_fp && ins->op == PIR_OP_TRUNC && ins->operand_count == 1u &&
                       ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I8 &&
                       ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                       ins->operands[0].type.u.scalar == PIR_SCALAR_I32) {
                oe_info[ji].kind = 3u;
            } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u &&
                       (pir_type_eq(ins->ty, acc_ty) ||
                        (!acc_is_fp && has_i8_load && ins->ty.kind == PIR_TYPE_SCALAR &&
                         ins->ty.u.scalar == PIR_SCALAR_I8))) {
                /* Condition must be an oh-dependent compare of acc_ty. */
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < orig_nvals && dep_oh[ins->operands[0].u.val]) {
                    PirInstId ci = fn->values.data[ins->operands[0].u.val].def_inst;
                    if (ci != PIR_INVALID_ID &&
                        fn->insts.data[ci].op >= PIR_OP_CMP_EQ &&
                        fn->insts.data[ci].op <= PIR_OP_CMP_GE_U &&
                        pir_type_eq(fn->insts.data[ci].ty, acc_ty)) {
                        oe_info[ji].kind = 3u;
                        epi_comp_ops++;
                    } else {
                        epi_vec_ok = false;
                    }
                } else {
                    epi_vec_ok = false;
                }
            } else {
                epi_vec_ok = false;
            }
        } else {
            /* Outer-invariant pure op inside oepi: ok for both modes. */
            oe_info[ji].kind = 0u;
        }
    }

    if (epi_store_cnt == 0u) goto on_fail2;
    if (!epi_vec_ok && (!epi_mode_b_ok || epi_real_cnt > 16u || epi_store_cnt > 1u)) {
        goto on_fail2;
    }

    /* Alias safety: every store in oepi must not alias any load in opre/ibody,
     * and must not alias any other store/load in oepi unless exact same-index RMW. */
    for (uint32_t s = 0u; s < epi_store_cnt; ++s) {
        for (uint32_t l = 0u; l < n_pre_in_loads; ++l) {
            if (!on_bases_disjoint(mod, fn, epi_stores[s].root_base, epi_store_tbaa[s],
                                   pre_in_loads[l], pre_in_load_tbaa[l])) {
                goto on_fail2;
            }
        }
        for (uint32_t s2 = s + 1u; s2 < epi_store_cnt; ++s2) {
            if (!on_bases_disjoint(mod, fn, epi_stores[s].root_base, epi_store_tbaa[s],
                                   epi_stores[s2].root_base, epi_store_tbaa[s2])) {
                goto on_fail2;
            }
        }
        for (uint32_t l = 0u; l < epi_load_cnt; ++l) {
            bool exact_rmw = on_same_root_base(fn, epi_stores[s].root_base, epi_loads[l].root_base) &&
                             epi_stores[s].coeff_h == epi_loads[l].coeff_h &&
                             epi_stores[s].const_off == epi_loads[l].const_off &&
                             epi_store_eb[s] == epi_load_eb[l];
            if (!exact_rmw &&
                !on_bases_disjoint(mod, fn, epi_stores[s].root_base, epi_store_tbaa[s],
                                   epi_loads[l].root_base, epi_load_tbaa[l])) {
                goto on_fail2;
            }
        }
    }

    /* Profitability gate:
     * - Unit-stride in outer IV inside inner loop (e.g. col-sum / global_avg_pool): always profitable!
     * - Strided in outer IV inside inner loop (RVV vlse): profitable when Mode A vectorizes a
     *   non-trivial epilogue (>= 4 ops, e.g. requant+clamp+residual), beating inner reduction. */
    if (has_strided_in_h && (!epi_vec_ok || epi_comp_ops < 4u)) {
        goto on_fail2;
    }

    /* Choose vector width VF and accumulator vector type. */
    bool     split_2x4 = (!acc_is_fp && has_i8_load);
    uint32_t simd_bytes = (pir_target_prefer_vec_bits(target) >= 256u) ? 32u : 16u;
    if (split_2x4) simd_bytes = 16u;
    uint32_t acc_eb = pir_scalar_bits(acc_ty.u.scalar, 8u) / 8u;
    uint32_t vf     = split_2x4 ? 8u : (simd_bytes / acc_eb);
    uint32_t nvecs  = split_2x4 ? 2u : 1u;
    PirType  vacc_ty;
    if (split_2x4) {
        vacc_ty = pir_type_vec(PIR_VEC_V4I32);
    } else if (acc_ty.u.scalar == PIR_SCALAR_I32) {
        vacc_ty = pir_type_vec((vf == 8u) ? PIR_VEC_V8I32 : PIR_VEC_V4I32);
    } else if (acc_ty.u.scalar == PIR_SCALAR_F32) {
        vacc_ty = pir_type_vec((vf == 8u) ? PIR_VEC_V8F32 : PIR_VEC_V4F32);
    } else {
        vacc_ty = pir_type_vec((vf == 4u) ? PIR_VEC_V4F64 : PIR_VEC_V2F64);
    }
    PirType vcmp_ty = pir_type_vec((vacc_ty.u.vec == PIR_VEC_V8I32 || vacc_ty.u.vec == PIR_VEC_V8F32) ? PIR_VEC_V8I32
                                   : (vacc_ty.u.vec == PIR_VEC_V4F64) ? PIR_VEC_V4I64
                                   : (vacc_ty.u.vec == PIR_VEC_V2F64) ? PIR_VEC_V2I64
                                   : PIR_VEC_V4I32);

    /* Trip count check on outer loop `oh`. */
    uint64_t exact_trips = 0u;
    bool has_const_trips = loop_const_trip_count_cfg(fn, cfg, oh_ty, oh_signed, oh_inclusive,
                                                     oh_init, oh_limit, true, &exact_trips);
    if (has_const_trips && exact_trips < (uint64_t)vf) goto on_fail2;
    bool elide_tail = (has_const_trips && exact_trips >= (uint64_t)vf &&
                       (exact_trips % (uint64_t)vf) == 0u);

    /* === EMIT VECTORIZED OUTER-LOOP REDUCTION NEST === */
    uint32_t sline = ohdr->src_line;
    PirType void_ty = pir_type_scalar(PIR_SCALAR_VOID);
    PirType i8_ty   = pir_type_scalar(PIR_SCALAR_I8);
    PirType i32_ty  = pir_type_scalar(PIR_SCALAR_I32);
    PirType i64_ty  = pir_type_scalar(PIR_SCALAR_I64);
    PirType v8i8_ty = pir_type_vec(PIR_VEC_V8I8);

    PirBlockId guard_bid  = elide_tail ? PIR_INVALID_ID : pir_fn_new_block(mod, fn, "on_guard", sline);
    PirBlockId vpre_bid   = pir_fn_new_block(mod, fn, "on_pre", sline);
    PirBlockId vohdr_bid  = pir_fn_new_block(mod, fn, "on_ohdr", sline);
    PirBlockId vopre_bid  = pir_fn_new_block(mod, fn, "on_opre", sline);
    PirBlockId vihdr_bid  = pir_fn_new_block(mod, fn, "on_ihdr", sline);
    PirBlockId vibody_bid = pir_fn_new_block(mod, fn, "on_ibody", sline);
    PirBlockId voepi_bid  = pir_fn_new_block(mod, fn, "on_oepi", sline);
    PirBlockId vtail_bid  = elide_tail ? PIR_INVALID_ID : pir_fn_new_block(mod, fn, "on_tail", sline);

    /* Redirect entry_pred -> (elide_tail ? vpre_bid : guard_bid). */
    fn->insts.data[ep_term_id].targets[ep_tidx].target    = elide_tail ? vpre_bid : guard_bid;
    fn->insts.data[ep_term_id].targets[ep_tidx].arg_count = 0u;
    fn->insts.data[ep_term_id].targets[ep_tidx].args      = NULL;

    PirOperand excl_limit = oh_limit;
    if (!elide_tail) {
        if (oh_inclusive) {
            PirValueId elim_v = lv_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, oh_ty, oh_ty, PIR_FLAG_NONE,
                                            oh_limit, pir_op_imm_i(1u, false, oh_ty), "on_elim", sline);
            excl_limit = pir_op_val(elim_v, oh_ty);
        }
        PirValueId c_lt = lv_emit_bin(mod, fn, guard_bid, oh_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U,
                                      oh_ty, i8_ty, PIR_FLAG_NONE, oh_init, excl_limit, "on_glt", sline);
        PirValueId diff = lv_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, oh_ty, oh_ty, PIR_FLAG_NONE,
                                      excl_limit, oh_init, "on_gdf", sline);
        PirValueId c_ge = lv_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, oh_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(diff, oh_ty), pir_op_imm_i((uint64_t)vf, false, oh_ty),
                                      "on_gge", sline);
        PirValueId gok = lv_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                     pir_op_val(c_lt, i8_ty), pir_op_val(c_ge, i8_ty), "on_gok", sline);
        PirInst gbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        gbr.operands = pir_alloc_ops(mod, 1u); gbr.operands[0] = pir_op_val(gok, i8_ty);
        gbr.operand_count = 1u;
        gbr.targets[0].target = vpre_bid;
        gbr.targets[1].target = ohdr_bid;
        gbr.targets[1].args   = pir_alloc_ops(mod, 1u);
        gbr.targets[1].args[0] = oh_init;
        gbr.targets[1].arg_count = 1u;
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gbr);
    } else if (oh_inclusive) {
        PirValueId elim_v = lv_emit_bin(mod, fn, vpre_bid, PIR_OP_ADD, oh_ty, oh_ty, PIR_FLAG_NONE,
                                        oh_limit, pir_op_imm_i(1u, false, oh_ty), "on_elim", sline);
        excl_limit = pir_op_val(elim_v, oh_ty);
    }

    /* vpre: compute vlimit = excl_limit - (vf - 1), jump to vohdr(oh_init). */
    PirValueId vlimit = lv_emit_bin(mod, fn, vpre_bid, PIR_OP_SUB, oh_ty, oh_ty, PIR_FLAG_NONE,
                                    excl_limit, pir_op_imm_i((uint64_t)(vf - 1u), false, oh_ty),
                                    "on_vlim", sline);
    {
        PirInst pj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        pj.targets[0].target = vohdr_bid;
        pj.targets[0].args   = pir_alloc_ops(mod, 1u);
        pj.targets[0].args[0] = oh_init;
        pj.targets[0].arg_count = 1u;
        pir_fn_append_inst(fn, &fn->blocks.data[vpre_bid].insts, pj);
    }

    /* vohdr(%vh): cmp_lt %vh, %vlimit -> vopre / (elide_tail ? oexit_bid : vtail_bid). */
    PirValueId vh = pir_fn_new_val(mod, fn, "on_vh", oh_ty, vohdr_bid, PIR_INVALID_ID, 0u);
    PIR_VEC_PUSH(&fn->blocks.data[vohdr_bid].params, vh);
    {
        PirValueId vc = lv_emit_bin(mod, fn, vohdr_bid, oh_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U,
                                    oh_ty, i8_ty, PIR_FLAG_NONE,
                                    pir_op_val(vh, oh_ty), pir_op_val(vlimit, oh_ty), "on_oc", sline);
        PirInst br = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        br.operands = pir_alloc_ops(mod, 1u); br.operands[0] = pir_op_val(vc, i8_ty);
        br.operand_count = 1u;
        br.targets[0].target = vopre_bid;
        br.targets[1].target = elide_tail ? oexit_bid : vtail_bid;
        pir_fn_append_inst(fn, &fn->blocks.data[vohdr_bid].insts, br);
    }

    if (!elide_tail) {
        PirValueId tc = lv_emit_bin(mod, fn, vtail_bid, oh_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U,
                                    oh_ty, i8_ty, PIR_FLAG_NONE,
                                    pir_op_val(vh, oh_ty), excl_limit, "on_tc", sline);
        PirInst tbr = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        tbr.operands = pir_alloc_ops(mod, 1u); tbr.operands[0] = pir_op_val(tc, i8_ty);
        tbr.operand_count = 1u;
        tbr.targets[0].target = ohdr_bid;
        tbr.targets[0].args   = pir_alloc_ops(mod, 1u);
        tbr.targets[0].args[0] = pir_op_val(vh, oh_ty);
        tbr.targets[0].arg_count = 1u;
        tbr.targets[1].target = oexit_bid;
        pir_fn_append_inst(fn, &fn->blocks.data[vtail_bid].insts, tbr);
    }

    /* vopre: compute vh64, load or splat initial vector accumulators vacc_init[0..nvecs-1]. */
    PirValueId vh64 = (oh_ty.u.scalar == PIR_SCALAR_I64)
        ? vh
        : lv_emit_un(mod, fn, vopre_bid, oh_signed ? PIR_OP_SEXT : PIR_OP_ZEXT, i64_ty, i64_ty,
                     pir_op_val(vh, oh_ty), "on_h64", sline);

    PirValueId vacc_init[2] = { PIR_INVALID_ID, PIR_INVALID_ID };
    if (acc_init_is_load) {
        PirOperand bp0 = on_emit_ptr_base(mod, fn, vopre_bid, &acc_init_pd, vh64, NULL, orig_nvals, sline);
        PirType pty0 = lv_op_type(fn, bp0);
        for (uint32_t k = 0u; k < nvecs; ++k) {
            PirOperand bpk = bp0;
            if (k > 0u) {
                PirValueId pv = lv_emit_bin(mod, fn, vopre_bid, PIR_OP_PTR_ADD, i64_ty, pty0,
                                            PIR_FLAG_NONE, bp0,
                                            pir_op_imm_i(16u, false, i64_ty), "on_bp1", sline);
                bpk = pir_op_val(pv, pty0);
            }
            vacc_init[k] = on_emit_vec_load(mod, fn, vopre_bid, bpk, acc_ty, vacc_ty,
                                            split_2x4 ? 4u : vf, (int64_t)acc_eb, acc_eb,
                                            acc_init_align, sline);
        }
    } else {
        PirOperand a0 = acc_init;
        uint64_t cv = 0u;
        if (pir_op_const_int(fn, a0, &cv) && a0.kind == PIR_OPER_VAL) {
            a0 = pir_op_imm_i(cv, false, acc_ty);
        }
        PirValueId sp = lv_emit_un(mod, fn, vopre_bid, PIR_OP_SPLAT, vacc_ty, vacc_ty,
                                   a0, "on_az", sline);
        vacc_init[0] = sp;
        if (nvecs == 2u) vacc_init[1] = sp;
    }

    /* Jump vopre -> vihdr(it_init, vacc_init[0..nvecs-1]). */
    {
        PirInst j = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        j.targets[0].target = vihdr_bid;
        j.targets[0].args   = pir_alloc_ops(mod, 1u + nvecs);
        j.targets[0].args[0] = it_init;
        for (uint32_t k = 0u; k < nvecs; ++k) {
            j.targets[0].args[1u + k] = pir_op_val(vacc_init[k], vacc_ty);
        }
        j.targets[0].arg_count = 1u + nvecs;
        pir_fn_append_inst(fn, &fn->blocks.data[vopre_bid].insts, j);
    }

    /* vihdr(%vt, %vacc0[, %vacc1]): cmp on %vt -> vibody / voepi. */
    PirValueId vt = pir_fn_new_val(mod, fn, "on_vt", it_ty, vihdr_bid, PIR_INVALID_ID, 0u);
    PIR_VEC_PUSH(&fn->blocks.data[vihdr_bid].params, vt);
    PirValueId vacc[2] = { PIR_INVALID_ID, PIR_INVALID_ID };
    for (uint32_t k = 0u; k < nvecs; ++k) {
        vacc[k] = pir_fn_new_val(mod, fn, (k == 0u) ? "on_va0" : "on_va1",
                                 vacc_ty, vihdr_bid, PIR_INVALID_ID, 1u + k);
        PIR_VEC_PUSH(&fn->blocks.data[vihdr_bid].params, vacc[k]);
    }
    {
        PirOpcode icop = it_signed ? (it_inclusive ? PIR_OP_CMP_LE_S : PIR_OP_CMP_LT_S)
                                   : (it_inclusive ? PIR_OP_CMP_LE_U : PIR_OP_CMP_LT_U);
        PirValueId ic = lv_emit_bin(mod, fn, vihdr_bid, icop, it_ty, i8_ty, PIR_FLAG_NONE,
                                    pir_op_val(vt, it_ty), it_limit, "on_ic", sline);
        PirInst br = pir_make_inst(PIR_OP_BR, void_ty, sline, 0u);
        br.operands = pir_alloc_ops(mod, 1u); br.operands[0] = pir_op_val(ic, i8_ty);
        br.operand_count = 1u;
        br.targets[0].target = vibody_bid;
        br.targets[1].target = voepi_bid;
        pir_fn_append_inst(fn, &fn->blocks.data[vihdr_bid].insts, br);
    }

    /* Value maps for vibody & voepi (index handles only; never hold pointers across appends). */
    PirValueId *smap_v    = (PirValueId *)malloc(((size_t)orig_nvals + 1u) * sizeof(PirValueId));
    PirValueId (*vmap)[2] = (PirValueId (*)[2])malloc(((size_t)orig_nvals + 1u) * sizeof(PirValueId[2]));
    PirValueId *vmap_i8   = (PirValueId *)malloc(((size_t)orig_nvals + 1u) * sizeof(PirValueId));
    uint8_t    *is_i8_32  = (uint8_t *)calloc((size_t)orig_nvals + 1u, 1u);
    if (!smap_v || !vmap || !vmap_i8 || !is_i8_32) {
        free(smap_v); free(vmap); free(vmap_i8); free(is_i8_32);
        goto on_fail2;
    }
    for (uint32_t vi = 0u; vi <= orig_nvals; ++vi) {
        smap_v[vi]  = PIR_INVALID_ID;
        vmap[vi][0] = PIR_INVALID_ID;
        vmap[vi][1] = PIR_INVALID_ID;
        vmap_i8[vi] = PIR_INVALID_ID;
    }
    smap_v[it] = vt;
    vmap[iacc][0] = vacc[0];
    if (nvecs == 2u) vmap[iacc][1] = vacc[1];

    uint32_t ib_len = fn->blocks.data[ibody_bid].insts.len;
    uint32_t oe_len = fn->blocks.data[oepi_bid].insts.len;
    uint32_t op_len = fn->blocks.data[opre_bid].insts.len;
    uint32_t red_flags = fn->insts.data[iacc_step_id].flags;

    /* 2x unroll the inner reduction loop when its trip count is a compile-time even constant >= 4
     * and the body is small (halves loop/vsetvli overhead and improves load-to-use ILP). */
    uint64_t inner_trips = 0u;
    bool inner_const = loop_const_trip_count_cfg(fn, cfg, it_ty, it_signed, it_inclusive,
                                                 it_init, it_limit, true, &inner_trips);
    uint32_t inner_unroll = (inner_const && inner_trips >= 4u && (inner_trips % 2u) == 0u &&
                             ib_len <= 18u) ? 2u : 1u;

    /* Emit vibody (1x or 2x unrolled, interleaving loads/widens before accumulations so RVV
     * shares a single vsetivli across both unrolled steps!). */
    PirValueId u_term[2][2];
    u_term[0][0] = u_term[0][1] = u_term[1][0] = u_term[1][1] = PIR_INVALID_ID;
    PirValueId u_vt[2] = { vt, PIR_INVALID_ID };
    if (inner_unroll == 2u) {
        u_vt[1] = lv_emit_bin(mod, fn, vibody_bid, PIR_OP_ADD, it_ty, it_ty, PIR_FLAG_NONE,
                              pir_op_val(vt, it_ty), pir_op_imm_i(1u, false, it_ty),
                              "on_t1", sline);
    }

    /* Phase 1: emit inner-only scalar ops, outer-indexed loads, and widenings for all unrolled steps. */
    PirValueId *u_smap[2]     = { smap_v, NULL };
    PirValueId (*u_vmap[2])[2] = { vmap, NULL };
    PirValueId *u_vmap_i8[2]  = { vmap_i8, NULL };
    if (inner_unroll == 2u) {
        u_smap[1]    = (PirValueId *)malloc(((size_t)orig_nvals + 1u) * sizeof(PirValueId));
        u_vmap[1]    = (PirValueId (*)[2])malloc(((size_t)orig_nvals + 1u) * sizeof(PirValueId[2]));
        u_vmap_i8[1] = (PirValueId *)malloc(((size_t)orig_nvals + 1u) * sizeof(PirValueId));
        if (!u_smap[1] || !u_vmap[1] || !u_vmap_i8[1]) {
            free(u_smap[1]); free(u_vmap[1]); free(u_vmap_i8[1]);
            u_smap[1] = NULL; u_vmap[1] = NULL; u_vmap_i8[1] = NULL;
            inner_unroll = 1u;
        } else {
            for (uint32_t vi = 0u; vi <= orig_nvals; ++vi) {
                u_smap[1][vi]    = PIR_INVALID_ID;
                u_vmap[1][vi][0] = PIR_INVALID_ID;
                u_vmap[1][vi][1] = PIR_INVALID_ID;
                u_vmap_i8[1][vi] = PIR_INVALID_ID;
            }
            u_smap[1][it] = u_vt[1];
        }
    }

    /* Emit kind==1 (inner-only), kind==2 (loads), and widenings (sext/zext of v8i8) for each step first. */
    for (uint32_t u = 0u; u < inner_unroll; ++u) {
        for (uint32_t ji = 0u; ji + 1u < ib_len; ++ji) {
            uint8_t kind = ib_info[ji].kind;
            if (kind == 0u) continue;
            PirInst ins_copy = fn->insts.data[ib_info[ji].iid];
            PirValueId r0 = ins_copy.results[0];
            if (kind == 1u) {
                PirInst cl = ins_copy;
                cl.operands = (ins_copy.operand_count > 0u) ? pir_alloc_ops(mod, ins_copy.operand_count) : NULL;
                for (uint32_t oi = 0u; oi < ins_copy.operand_count; ++oi) {
                    PirOperand o = ins_copy.operands[oi];
                    if (o.kind == PIR_OPER_VAL && o.u.val < orig_nvals && u_smap[u][o.u.val] != PIR_INVALID_ID) {
                        PirValueId mv = u_smap[u][o.u.val];
                        o = pir_op_val(mv, fn->values.data[mv].type);
                    }
                    cl.operands[oi] = o;
                }
                if (r0 != PIR_INVALID_ID) {
                    PirType rt = fn->values.data[r0].type;
                    PirValueId nv = pir_fn_new_val(mod, fn, "on_in", rt, vibody_bid, PIR_INVALID_ID, 0u);
                    cl.results[0] = nv;
                    u_smap[u][r0] = nv;
                }
                pir_fn_append_inst(fn, &fn->blocks.data[vibody_bid].insts, cl);
            } else if (kind == 2u) {
                PirOperand bp = on_emit_ptr_base(mod, fn, vibody_bid, &ib_info[ji].pd, vh64,
                                                 u_smap[u], orig_nvals, sline);
                if (split_2x4 && ib_info[ji].elem_bytes == 1u) {
                    u_vmap_i8[u][r0] = on_emit_vec_load(mod, fn, vibody_bid, bp, i8_ty, v8i8_ty, 8u,
                                                        ib_info[ji].pd.coeff_h, 1u, ins_copy.align, sline);
                } else if (split_2x4 && ib_info[ji].elem_bytes == 4u) {
                    PirType pty = lv_op_type(fn, bp);
                    u_vmap[u][r0][0] = on_emit_vec_load(mod, fn, vibody_bid, bp, i32_ty, vacc_ty, 4u,
                                                        ib_info[ji].pd.coeff_h, 4u, ins_copy.align, sline);
                    PirValueId bp1 = lv_emit_bin(mod, fn, vibody_bid, PIR_OP_PTR_ADD, i64_ty, pty,
                                                 PIR_FLAG_NONE, bp,
                                                 on_imm_i64(4 * ib_info[ji].pd.coeff_h),
                                                 "on_p1", sline);
                    u_vmap[u][r0][1] = on_emit_vec_load(mod, fn, vibody_bid, pir_op_val(bp1, pty), i32_ty, vacc_ty, 4u,
                                                        ib_info[ji].pd.coeff_h, 4u, ins_copy.align, sline);
                } else {
                    u_vmap[u][r0][0] = on_emit_vec_load(mod, fn, vibody_bid, bp, acc_ty, vacc_ty, vf,
                                                        ib_info[ji].pd.coeff_h, ib_info[ji].elem_bytes,
                                                        ins_copy.align, sline);
                }
            } else if (kind == 3u && (ins_copy.op == PIR_OP_SEXT || ins_copy.op == PIR_OP_ZEXT) && split_2x4) {
                PirValueId sv = ins_copy.operands[0].u.val;
                on_emit_widen_v8i8_to_2xv4i32(mod, fn, vibody_bid, u_vmap_i8[u][sv],
                                              ins_copy.op == PIR_OP_SEXT, u_vmap[u][r0], sline);
            }
        }
    }

    /* Phase 2: emit remaining vector arithmetic (e.g. mul) and accumulate all unrolled steps! */
    PirValueId cur_acc[2] = { vacc[0], vacc[1] };
    for (uint32_t u = 0u; u < inner_unroll; ++u) {
        for (uint32_t ji = 0u; ji + 1u < ib_len; ++ji) {
            if (ib_info[ji].kind != 3u) continue;
            PirInst ins_copy = fn->insts.data[ib_info[ji].iid];
            if ((ins_copy.op == PIR_OP_SEXT || ins_copy.op == PIR_OP_ZEXT) && split_2x4) continue;
            PirValueId r0 = ins_copy.results[0];
            PirValueId sp_cache[3] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
            for (uint32_t k = 0u; k < nvecs; ++k) {
                PirOperand vops[3];
                for (uint32_t oi = 0u; oi < ins_copy.operand_count; ++oi) {
                    PirOperand o = ins_copy.operands[oi];
                    if (o.kind == PIR_OPER_VAL && o.u.val < orig_nvals &&
                        u_vmap[u][o.u.val][k] != PIR_INVALID_ID) {
                        vops[oi] = pir_op_val(u_vmap[u][o.u.val][k], vacc_ty);
                    } else {
                        if (sp_cache[oi] == PIR_INVALID_ID) {
                            if (o.kind == PIR_OPER_VAL && o.u.val < orig_nvals &&
                                u_smap[u][o.u.val] != PIR_INVALID_ID) {
                                PirValueId mv = u_smap[u][o.u.val];
                                o = pir_op_val(mv, fn->values.data[mv].type);
                            }
                            sp_cache[oi] = lv_emit_un(mod, fn, vibody_bid, PIR_OP_SPLAT,
                                                      vacc_ty, vacc_ty, o, "on_sp", sline);
                        }
                        vops[oi] = pir_op_val(sp_cache[oi], vacc_ty);
                    }
                }
                PirValueId rv = pir_fn_new_val(mod, fn, "on_vo", vacc_ty, vibody_bid, PIR_INVALID_ID, 0u);
                PirInst vi_ins = pir_make_inst(ins_copy.op, vacc_ty, sline, 0u);
                vi_ins.flags = ins_copy.flags;
                vi_ins.operands = pir_alloc_ops(mod, ins_copy.operand_count);
                for (uint32_t oi = 0u; oi < ins_copy.operand_count; ++oi) vi_ins.operands[oi] = vops[oi];
                vi_ins.operand_count = ins_copy.operand_count;
                vi_ins.results[0] = rv;
                pir_fn_append_inst(fn, &fn->blocks.data[vibody_bid].insts, vi_ins);
                u_vmap[u][r0][k] = rv;
            }
        }
        for (uint32_t k = 0u; k < nvecs; ++k) {
            u_term[u][k] = u_vmap[u][term_op.u.val][k];
            cur_acc[k] = lv_emit_bin(mod, fn, vibody_bid, want_red_op, vacc_ty, vacc_ty,
                                     red_flags, pir_op_val(cur_acc[k], vacc_ty),
                                     pir_op_val(u_term[u][k], vacc_ty), "on_an", sline);
        }
    }
    if (inner_unroll == 2u) {
        free(u_smap[1]); free(u_vmap[1]); free(u_vmap_i8[1]);
    }

    PirValueId vacc_next[2] = { cur_acc[0], cur_acc[1] };
    PirValueId vt_next = lv_emit_bin(mod, fn, vibody_bid, PIR_OP_ADD, it_ty, it_ty, PIR_FLAG_NONE,
                                     pir_op_val(vt, it_ty),
                                     pir_op_imm_i((uint64_t)inner_unroll, false, it_ty),
                                     "on_tn", sline);
    {
        PirInst bj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        bj.targets[0].target = vihdr_bid;
        bj.targets[0].args   = pir_alloc_ops(mod, 1u + nvecs);
        bj.targets[0].args[0] = pir_op_val(vt_next, it_ty);
        for (uint32_t k = 0u; k < nvecs; ++k) {
            bj.targets[0].args[1u + k] = pir_op_val(vacc_next[k], vacc_ty);
        }
        bj.targets[0].arg_count = 1u + nvecs;
        pir_fn_append_inst(fn, &fn->blocks.data[vibody_bid].insts, bj);
    }

    /* Emit voepi: Mode A (vectorized) OR Mode B (scalar-unrolled). */
    if (epi_vec_ok) {
        for (uint32_t ji = 0u; ji + 1u < oe_len; ++ji) {
            uint8_t kind = oe_info[ji].kind;
            if (kind == 0u) continue;
            PirInst ins_copy = fn->insts.data[oe_info[ji].iid];
            PirValueId r0 = ins_copy.results[0];
            if (kind == 2u) {
                /* Unit-stride load in oepi. */
                PirOperand bp = on_emit_ptr_base(mod, fn, voepi_bid, &oe_info[ji].pd, vh64,
                                                 NULL, orig_nvals, sline);
                if (split_2x4 && oe_info[ji].elem_bytes == 1u) {
                    vmap_i8[r0] = on_emit_vec_load(mod, fn, voepi_bid, bp, i8_ty, v8i8_ty, 8u,
                                                   1, 1u, ins_copy.align, sline);
                } else if (split_2x4 && oe_info[ji].elem_bytes == 4u) {
                    PirType pty = lv_op_type(fn, bp);
                    vmap[r0][0] = on_emit_vec_load(mod, fn, voepi_bid, bp, i32_ty, vacc_ty, 4u,
                                                   4, 4u, ins_copy.align, sline);
                    PirValueId bp1 = lv_emit_bin(mod, fn, voepi_bid, PIR_OP_PTR_ADD, i64_ty, pty,
                                                 PIR_FLAG_NONE, bp, pir_op_imm_i(16u, false, i64_ty),
                                                 "on_ep1", sline);
                    vmap[r0][1] = on_emit_vec_load(mod, fn, voepi_bid, pir_op_val(bp1, pty), i32_ty, vacc_ty, 4u,
                                                   4, 4u, ins_copy.align, sline);
                } else {
                    vmap[r0][0] = on_emit_vec_load(mod, fn, voepi_bid, bp, acc_ty, vacc_ty, vf,
                                                   (int64_t)acc_eb, acc_eb, ins_copy.align, sline);
                }
            } else if (kind == 3u) {
                if (split_2x4 && (ins_copy.op == PIR_OP_SEXT || ins_copy.op == PIR_OP_ZEXT)) {
                    PirValueId sv = ins_copy.operands[0].u.val;
                    if (vmap_i8[sv] != PIR_INVALID_ID) {
                        on_emit_widen_v8i8_to_2xv4i32(mod, fn, voepi_bid, vmap_i8[sv],
                                                      ins_copy.op == PIR_OP_SEXT, vmap[r0], sline);
                    } else if (is_i8_32[sv]) {
                        PirValueId c24 = (ins_copy.op == PIR_OP_SEXT)
                            ? lv_emit_un(mod, fn, voepi_bid, PIR_OP_SPLAT, vacc_ty, vacc_ty,
                                         pir_op_imm_i(24u, false, i32_ty), "on_c24", sline)
                            : lv_emit_un(mod, fn, voepi_bid, PIR_OP_SPLAT, vacc_ty, vacc_ty,
                                         pir_op_imm_i(255u, false, i32_ty), "on_cff", sline);
                        for (uint32_t k = 0u; k < 2u; ++k) {
                            if (ins_copy.op == PIR_OP_SEXT) {
                                PirValueId shl = lv_emit_bin(mod, fn, voepi_bid, PIR_OP_SHL, vacc_ty, vacc_ty,
                                                             PIR_FLAG_NONE, pir_op_val(vmap[sv][k], vacc_ty),
                                                             pir_op_val(c24, vacc_ty), "on_sl", sline);
                                vmap[r0][k] = lv_emit_bin(mod, fn, voepi_bid, PIR_OP_SAR, vacc_ty, vacc_ty,
                                                          PIR_FLAG_NONE, pir_op_val(shl, vacc_ty),
                                                          pir_op_val(c24, vacc_ty), "on_sr", sline);
                            } else {
                                vmap[r0][k] = lv_emit_bin(mod, fn, voepi_bid, PIR_OP_AND, vacc_ty, vacc_ty,
                                                          PIR_FLAG_NONE, pir_op_val(vmap[sv][k], vacc_ty),
                                                          pir_op_val(c24, vacc_ty), "on_az", sline);
                            }
                        }
                    }
                } else if (split_2x4 && ins_copy.op == PIR_OP_TRUNC) {
                    PirValueId sv = ins_copy.operands[0].u.val;
                    vmap[r0][0] = vmap[sv][0];
                    vmap[r0][1] = vmap[sv][1];
                    is_i8_32[r0] = 1u;
                } else if (ins_copy.op == PIR_OP_SELECT) {
                    bool res_is_i8 = (!acc_is_fp && ins_copy.ty.kind == PIR_TYPE_SCALAR &&
                                      ins_copy.ty.u.scalar == PIR_SCALAR_I8);
                    PirValueId cv = ins_copy.operands[0].u.val;
                    PirValueId arm_sp[2] = { PIR_INVALID_ID, PIR_INVALID_ID };
                    for (uint32_t k = 0u; k < nvecs; ++k) {
                        PirOperand sel_ops[2];
                        for (uint32_t arm = 0u; arm < 2u; ++arm) {
                            PirOperand ao = ins_copy.operands[1u + arm];
                            if (ao.kind == PIR_OPER_VAL && ao.u.val < orig_nvals &&
                                vmap[ao.u.val][k] != PIR_INVALID_ID) {
                                sel_ops[arm] = pir_op_val(vmap[ao.u.val][k], vacc_ty);
                            } else {
                                if (arm_sp[arm] == PIR_INVALID_ID) {
                                    uint64_t imm = 0u;
                                    if (res_is_i8 && pir_op_const_int(fn, ao, &imm)) {
                                        int64_t se = (int64_t)(int8_t)(imm & 0xFFu);
                                        ao = pir_op_imm_i((uint64_t)(uint32_t)(int32_t)se, false, i32_ty);
                                    } else if (res_is_i8) {
                                        PirValueId ext = lv_emit_un(mod, fn, voepi_bid, PIR_OP_SEXT,
                                                                    i32_ty, i32_ty, ao, "on_se", sline);
                                        ao = pir_op_val(ext, i32_ty);
                                    }
                                    arm_sp[arm] = lv_emit_un(mod, fn, voepi_bid, PIR_OP_SPLAT,
                                                             vacc_ty, vacc_ty, ao, "on_ss", sline);
                                }
                                sel_ops[arm] = pir_op_val(arm_sp[arm], vacc_ty);
                            }
                        }
                        PirValueId sv = pir_fn_new_val(mod, fn, "on_sel", vacc_ty, voepi_bid, PIR_INVALID_ID, 0u);
                        PirInst si = pir_make_inst(PIR_OP_SELECT, vacc_ty, sline, 0u);
                        si.operands = pir_alloc_ops(mod, 3u);
                        si.operands[0] = pir_op_val(vmap[cv][k], vcmp_ty);
                        si.operands[1] = sel_ops[0];
                        si.operands[2] = sel_ops[1];
                        si.operand_count = 3u;
                        si.results[0] = sv;
                        pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, si);
                        vmap[r0][k] = sv;
                    }
                    if (res_is_i8) is_i8_32[r0] = 1u;
                } else {
                    bool is_cmp = (ins_copy.op >= PIR_OP_CMP_EQ && ins_copy.op <= PIR_OP_CMP_GE_U);
                    PirType rty = is_cmp ? vcmp_ty : vacc_ty;
                    PirValueId sp_c[2] = { PIR_INVALID_ID, PIR_INVALID_ID };
                    for (uint32_t k = 0u; k < nvecs; ++k) {
                        PirOperand bops[2];
                        for (uint32_t oi = 0u; oi < 2u; ++oi) {
                            PirOperand o = ins_copy.operands[oi];
                            if (o.kind == PIR_OPER_VAL && o.u.val < orig_nvals &&
                                vmap[o.u.val][k] != PIR_INVALID_ID) {
                                bops[oi] = pir_op_val(vmap[o.u.val][k], vacc_ty);
                            } else {
                                if (sp_c[oi] == PIR_INVALID_ID) {
                                    sp_c[oi] = lv_emit_un(mod, fn, voepi_bid, PIR_OP_SPLAT,
                                                          vacc_ty, vacc_ty, o, "on_es", sline);
                                }
                                bops[oi] = pir_op_val(sp_c[oi], vacc_ty);
                            }
                        }
                        vmap[r0][k] = lv_emit_bin(mod, fn, voepi_bid, ins_copy.op, vacc_ty, rty,
                                                  ins_copy.flags, bops[0], bops[1], "on_eo", sline);
                    }
                }
            } else if (kind == 4u) {
                /* Unit-stride store in oepi. */
                PirOperand bp = on_emit_ptr_base(mod, fn, voepi_bid, &oe_info[ji].pd, vh64,
                                                 NULL, orig_nvals, sline);
                PirValueId sv = ins_copy.operands[0].u.val;
                if (split_2x4 && oe_info[ji].elem_bytes == 1u) {
                    PirValueId v8 = (vmap_i8[sv] != PIR_INVALID_ID)
                        ? vmap_i8[sv]
                        : on_emit_pack_2xv4i32_to_v8i8(mod, fn, voepi_bid, vmap[sv], sline);
                    PirInst st = pir_make_inst(PIR_OP_STORE, v8i8_ty, sline, 0u);
                    st.operands = pir_alloc_ops(mod, 2u);
                    st.operands[0] = pir_op_val(v8, v8i8_ty);
                    st.operands[1] = bp;
                    st.operand_count = 2u; st.align = ins_copy.align;
                    pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, st);
                } else if (split_2x4 && oe_info[ji].elem_bytes == 4u) {
                    PirType pty = lv_op_type(fn, bp);
                    for (uint32_t k = 0u; k < 2u; ++k) {
                        PirOperand bpk = bp;
                        if (k > 0u) {
                            PirValueId pv = lv_emit_bin(mod, fn, voepi_bid, PIR_OP_PTR_ADD, i64_ty, pty,
                                                        PIR_FLAG_NONE, bp, pir_op_imm_i(16u, false, i64_ty),
                                                        "on_sp1", sline);
                            bpk = pir_op_val(pv, pty);
                        }
                        PirInst st = pir_make_inst(PIR_OP_STORE, vacc_ty, sline, 0u);
                        st.operands = pir_alloc_ops(mod, 2u);
                        st.operands[0] = pir_op_val(vmap[sv][k], vacc_ty);
                        st.operands[1] = bpk;
                        st.operand_count = 2u; st.align = ins_copy.align;
                        pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, st);
                    }
                } else {
                    PirInst st = pir_make_inst(PIR_OP_STORE, vacc_ty, sline, 0u);
                    st.operands = pir_alloc_ops(mod, 2u);
                    st.operands[0] = pir_op_val(vmap[sv][0], vacc_ty);
                    st.operands[1] = bp;
                    st.operand_count = 2u; st.align = ins_copy.align;
                    pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, st);
                }
            }
        }
    } else {
        /* Mode B: scalar-unrolled epilogue (extract VF lane sums & clone oepi for l = 0..vf-1). */
        uint32_t sub_lanes = split_2x4 ? 4u : vf;
        PirValueId *lmap_v = (PirValueId *)malloc(((size_t)orig_nvals + 1u) * sizeof(PirValueId));
        for (uint32_t l = 0u; lmap_v && l < vf; ++l) {
            for (uint32_t vi = 0u; vi <= orig_nvals; ++vi) lmap_v[vi] = PIR_INVALID_ID;
            PirValueId hl = (l == 0u)
                ? vh
                : lv_emit_bin(mod, fn, voepi_bid, PIR_OP_ADD, oh_ty, oh_ty, PIR_FLAG_NONE,
                              pir_op_val(vh, oh_ty), pir_op_imm_i((uint64_t)l, false, oh_ty),
                              "on_hl", sline);
            lmap_v[oh] = hl;

            /* Extract lane l of vacc -> iacc for this lane. */
            PirValueId src_v = vacc[l / sub_lanes];
            uint32_t   sub_i = l % sub_lanes;
            PirValueId acc_l = pir_fn_new_val(mod, fn, "on_ex", acc_ty, voepi_bid, PIR_INVALID_ID, 0u);
            PirInst ex = pir_make_inst(PIR_OP_EXTRACT, vacc_ty, sline, 0u);
            ex.operands = pir_alloc_ops(mod, 1u); ex.operands[0] = pir_op_val(src_v, vacc_ty);
            ex.operand_count = 1u; ex.imm_u64 = (uint64_t)sub_i; ex.results[0] = acc_l;
            pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, ex);
            lmap_v[iacc] = acc_l;

            /* Clone any pure opre instructions (like sext.i64(oh)) that oepi might reference. */
            for (uint32_t ji = 0u; ji + 1u < op_len; ++ji) {
                PirInst pins = fn->insts.data[fn->blocks.data[opre_bid].insts.data[ji]];
                if (pir_inst_is_dbg(&pins) || pins.op == PIR_OP_LOAD) continue;
                PirInst cl = pins;
                cl.operands = (pins.operand_count > 0u) ? pir_alloc_ops(mod, pins.operand_count) : NULL;
                for (uint32_t oi = 0u; oi < pins.operand_count; ++oi) {
                    PirOperand o = pins.operands[oi];
                    if (o.kind == PIR_OPER_VAL && o.u.val < orig_nvals && lmap_v[o.u.val] != PIR_INVALID_ID) {
                        PirValueId mv = lmap_v[o.u.val];
                        o = pir_op_val(mv, fn->values.data[mv].type);
                    }
                    cl.operands[oi] = o;
                }
                if (pins.results[0] != PIR_INVALID_ID) {
                    PirType rt = fn->values.data[pins.results[0]].type;
                    PirValueId nv = pir_fn_new_val(mod, fn, "on_ph", rt, voepi_bid, PIR_INVALID_ID, 0u);
                    cl.results[0] = nv;
                    lmap_v[pins.results[0]] = nv;
                }
                pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, cl);
            }
            /* Clone oepi instructions for lane l. */
            for (uint32_t ji = 0u; ji + 1u < oe_len; ++ji) {
                PirInstId iid = fn->blocks.data[oepi_bid].insts.data[ji];
                if (iid == oh_step_id) continue;
                PirInst eins = fn->insts.data[iid];
                if (pir_inst_is_dbg(&eins)) continue;
                PirInst cl = eins;
                cl.operands = (eins.operand_count > 0u) ? pir_alloc_ops(mod, eins.operand_count) : NULL;
                for (uint32_t oi = 0u; oi < eins.operand_count; ++oi) {
                    PirOperand o = eins.operands[oi];
                    if (o.kind == PIR_OPER_VAL && o.u.val < orig_nvals && lmap_v[o.u.val] != PIR_INVALID_ID) {
                        PirValueId mv = lmap_v[o.u.val];
                        o = pir_op_val(mv, fn->values.data[mv].type);
                    }
                    cl.operands[oi] = o;
                }
                uint32_t rc = pir_inst_result_count(&eins);
                for (uint32_t ri = 0u; ri < rc; ++ri) {
                    if (eins.results[ri] != PIR_INVALID_ID) {
                        PirType rt = fn->values.data[eins.results[ri]].type;
                        PirValueId nv = pir_fn_new_val(mod, fn, "on_er", rt, voepi_bid, PIR_INVALID_ID, 0u);
                        cl.results[ri] = nv;
                        lmap_v[eins.results[ri]] = nv;
                    }
                }
                pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, cl);
            }
        }
        free(lmap_v);
    }

    /* Step vh += vf and jump back to vohdr. */
    {
        PirValueId vh_next = lv_emit_bin(mod, fn, voepi_bid, PIR_OP_ADD, oh_ty, oh_ty, PIR_FLAG_NONE,
                                         pir_op_val(vh, oh_ty), pir_op_imm_i((uint64_t)vf, false, oh_ty),
                                         "on_hn", sline);
        PirInst oj = pir_make_inst(PIR_OP_JMP, void_ty, sline, 0u);
        oj.targets[0].target = vohdr_bid;
        oj.targets[0].args   = pir_alloc_ops(mod, 1u);
        oj.targets[0].args[0] = pir_op_val(vh_next, oh_ty);
        oj.targets[0].arg_count = 1u;
        pir_fn_append_inst(fn, &fn->blocks.data[voepi_bid].insts, oj);
    }

    free(smap_v); free(vmap); free(vmap_i8); free(is_i8_32);
    ok = true;
on_fail2:
    free(ib_info);
    free(oe_info);
on_fail:
    free(dep_oh);
    return ok;
}

static bool lv_is_innermost_loop(const PirLoopInfo *li, const PirLoop *loop) {
    for (uint32_t k = 0u; k < li->loops.len; ++k) {
        const PirLoop *other = &li->loops.data[k];
        if (other == loop || other->header == loop->header) continue;
        if (other->header < loop->num_blocks && loop->in_loop[other->header]) return false;
    }
    return true;
}

static void lv_make_block_unreachable(PirModule *mod, PirFunction *fn, PirBlockId bid) {
    PirBlock *blk = &fn->blocks.data[bid];
    uint32_t sline = blk->src_line;
    blk->params.len = 0u;
    blk->insts.len  = 0u;
    PirInst un = pir_make_inst(PIR_OP_UNREACHABLE, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
    pir_fn_append_inst(fn, &fn->blocks.data[bid].insts, un);
    (void)mod;
}

static void lv_replace_val_with_op(PirFunction *fn, const PirBlockId *blocks, uint32_t nblocks,
                                   PirValueId old_v, PirOperand new_op) {
    uint32_t nb = blocks ? nblocks : fn->blocks.len;
    PirType old_ty = (old_v < fn->values.len) ? fn->values.data[old_v].type : pir_type_scalar(PIR_SCALAR_I32);
    for (uint32_t bi = 0u; bi < nb; ++bi) {
        PirBlockId bid = blocks ? blocks[bi] : bi;
        const PirBlock *blk = &fn->blocks.data[bid];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) {
                if (ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == old_v) {
                    if (new_op.kind == PIR_OPER_VAL) ins->operands[0] = new_op;
                    else pir_dbg_value_set_undef(ins, old_ty);
                }
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == old_v) {
                    ins->operands[k] = new_op;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val == old_v) {
                        bt->args[k] = new_op;
                    }
                }
            }
        }
    }
}

static void lv_move_insts_to_block(PirFunction *fn, PirBlockId dst_bid, PirBlockId src_bid,
                                   uint32_t count, bool clear_spec) {
    for (uint32_t j = 0u; j < count; ++j) {
        PirInstId iid = fn->blocks.data[src_bid].insts.data[j];
        PirInst *ins  = &fn->insts.data[iid];
        if (clear_spec) pir_inst_clear_spec_flags(ins);
        uint32_t rc = pir_inst_result_count(ins);
        for (uint32_t r = 0u; r < rc; ++r) {
            if (ins->results[r] != PIR_INVALID_ID && ins->results[r] < fn->values.len) {
                fn->values.data[ins->results[r]].def_block = dst_bid;
            }
        }
        PIR_VEC_PUSH(&fn->blocks.data[dst_bid].insts, iid);
    }
}

static bool lv_is_pure_ifc_inst(const PirInst *ins) {
    if (pir_inst_is_dbg(ins)) return true;
    if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
        return false;
    }
    if (ins->ty.kind != PIR_TYPE_SCALAR) return false;
    PirOpcode op = ins->op;
    return op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
           op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR ||
           op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
           op == PIR_OP_SEXT || op == PIR_OP_ZEXT || op == PIR_OP_TRUNC ||
           op == PIR_OP_FADD || op == PIR_OP_FSUB || op == PIR_OP_FMUL ||
           op == PIR_OP_FNEG || op == PIR_OP_FABS ||
           op == PIR_OP_SITOFP || op == PIR_OP_UITOFP ||
           op == PIR_OP_FPEXT  || op == PIR_OP_FPTRUNC ||
           op == PIR_OP_CONST || op == PIR_OP_COPY || op == PIR_OP_SELECT ||
           lv_is_cmp_op(op);
}

static bool lv_is_bool01_op(const PirFunction *fn, PirOperand op, uint32_t depth) {
    if (depth > 3u) return false;
    uint64_t c = 0u;
    if (pir_op_const_int(fn, op, &c)) return c <= 1u;
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (lv_is_cmp_op(d->op)) return true;
    if ((d->op == PIR_OP_AND || d->op == PIR_OP_OR || d->op == PIR_OP_XOR) && d->operand_count == 2u) {
        return lv_is_bool01_op(fn, d->operands[0], depth + 1u) &&
               lv_is_bool01_op(fn, d->operands[1], depth + 1u);
    }
    return false;
}

static bool lv_block_pure_ifc_prefix(const PirFunction *fn, PirBlockId bid,
                                     uint32_t max_real, uint32_t *out_n_before_term) {
    const PirBlock *blk = &fn->blocks.data[bid];
    if (blk->params.len != 0u || blk->insts.len == 0u) return false;
    uint32_t n = blk->insts.len - 1u;
    uint32_t real = 0u;
    for (uint32_t j = 0u; j < n; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (!lv_is_pure_ifc_inst(ins)) return false;
        if (!pir_inst_is_dbg(ins)) real++;
    }
    if (real > max_real) return false;
    *out_n_before_term = n;
    return true;
}

/* Flatten pure short-circuit `&&` / `||` diamonds AND single-condition pure triangles/diamonds
 * inside an innermost loop into branchless `select` (never speculating loads, stores, calls, or
 * trapping ops), unlocking vectorization of conditional reductions (e.g. `if (x[i] > T) sum += v`)
 * and branchy byte/pixel loops (e.g. PNG Paeth filter). */
static bool lv_try_if_convert_inner_loop(PirModule *mod, PirFunction *fn,
                                         const PirTargetSpec *target,
                                         const PirCfg *cfg, const PirLoopInfo *li,
                                         const PirLoop *loop) {
    if (!lv_is_innermost_loop(li, loop)) return false;
    bool has_cmov = pir_target_has_hw_cmov(target);
    uint32_t max_ifc_blks = has_cmov ? 12u : 6u;
    if (loop->blocks.len < 3u || loop->blocks.len > max_ifc_blks) return false;

    /* Skip already-vectorized loops, call-bearing loops, and memory-less scalar loops
     * (which cannot vectorize and would only degrade on targets without hardware cmov). */
    bool has_load = false;
    for (uint32_t bi = 0u; bi < loop->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[loop->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->ty.kind == PIR_TYPE_VECTOR) return false;
            if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_INVOKE) {
                return false;
            }
            if (ins->op == PIR_OP_LOAD) has_load = true;
        }
    }
    if (!has_load) return false;

    for (uint32_t bi = 0u; bi < loop->blocks.len; ++bi) {
        PirBlockId b0 = loop->blocks.data[bi];
        const PirBlock *blk0 = &fn->blocks.data[b0];
        if (blk0->insts.len == 0u) continue;
        const PirInst *term0 = &fn->insts.data[blk0->insts.data[blk0->insts.len - 1u]];
        if (term0->op != PIR_OP_BR || term0->operand_count < 1u) continue;
        PirBlockId t0 = term0->targets[0].target;
        PirBlockId t1 = term0->targets[1].target;
        if (t0 == t1 || t0 >= loop->num_blocks || t1 >= loop->num_blocks) continue;
        if (!loop->in_loop[t0] || !loop->in_loop[t1]) continue;
        if (t0 == loop->header || t1 == loop->header) continue;
        if (term0->targets[0].arg_count != 0u || term0->targets[1].arg_count != 0u) continue;

        for (uint32_t side = 0u; side < 2u; ++side) {
            PirBlockId b1       = (side == 0u) ? t0 : t1;
            PirBlockId b_shared = (side == 0u) ? t1 : t0;
            bool b1_on_true     = (side == 0u);

            if (b1 == b0 || b_shared == b0) continue;
            if (cfg->preds[b1].len != 1u || cfg->preds[b1].data[0] != b0) continue;
            if (cfg->preds[b_shared].len != 2u) continue;
            bool sh_preds_ok =
                (cfg->preds[b_shared].data[0] == b0 && cfg->preds[b_shared].data[1] == b1) ||
                (cfg->preds[b_shared].data[0] == b1 && cfg->preds[b_shared].data[1] == b0);
            if (!sh_preds_ok) continue;

            uint32_t n1 = 0u, nsh = 0u, noth = 0u;
            if (!lv_block_pure_ifc_prefix(fn, b1, 4u, &n1)) continue;
            if (!lv_block_pure_ifc_prefix(fn, b_shared, 6u, &nsh)) continue;

            const PirInst *term1 = &fn->insts.data[fn->blocks.data[b1].insts.data[n1]];
            if (term1->op != PIR_OP_BR || term1->operand_count < 1u) continue;
            PirBlockId s0 = term1->targets[0].target;
            PirBlockId s1 = term1->targets[1].target;
            if (s0 == s1 || s0 >= loop->num_blocks || s1 >= loop->num_blocks) continue;
            if (!loop->in_loop[s0] || !loop->in_loop[s1]) continue;
            if (s0 == loop->header || s1 == loop->header) continue;
            if (s0 != b_shared && s1 != b_shared) continue;

            bool other_on_true = (s1 == b_shared);
            PirBlockId b_other = other_on_true ? s0 : s1;
            const PirBranchTarget *sh_term_bt_from_b1 = other_on_true ? &term1->targets[1] : &term1->targets[0];
            if (sh_term_bt_from_b1->arg_count != 0u) continue;

            const PirInst *sh_term = &fn->insts.data[fn->blocks.data[b_shared].insts.data[nsh]];
            if (sh_term->op != PIR_OP_JMP) continue;
            PirBlockId mblk = sh_term->targets[0].target;
            if (mblk >= loop->num_blocks || !loop->in_loop[mblk] || mblk == loop->header) continue;
            if (mblk == b0 || mblk == b1 || mblk == b_shared) continue;

            uint32_t nparams = fn->blocks.data[mblk].params.len;
            if (nparams == 0u || nparams > 4u) continue;
            if (sh_term->targets[0].arg_count != nparams) continue;

            const PirBranchTarget *other_bt = NULL;
            bool other_is_mblk = (b_other == mblk);
            if (other_is_mblk) {
                other_bt = other_on_true ? &term1->targets[0] : &term1->targets[1];
                if (other_bt->arg_count != nparams) continue;
            } else {
                const PirBranchTarget *to_other_bt = other_on_true ? &term1->targets[0] : &term1->targets[1];
                if (to_other_bt->arg_count != 0u) continue;
                if (b_other == b0 || b_other == b1 || b_other == b_shared) continue;
                if (cfg->preds[b_other].len != 1u || cfg->preds[b_other].data[0] != b1) continue;
                if (!lv_block_pure_ifc_prefix(fn, b_other, 6u, &noth)) continue;
                const PirInst *oth_term = &fn->insts.data[fn->blocks.data[b_other].insts.data[noth]];
                if (oth_term->op != PIR_OP_JMP || oth_term->targets[0].target != mblk ||
                    oth_term->targets[0].arg_count != nparams) continue;
                other_bt = &oth_term->targets[0];
            }

            /* Validate merge param types and argument operands. */
            bool args_ok = true;
            for (uint32_t k = 0u; k < nparams; ++k) {
                PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
                if (pty.kind != PIR_TYPE_SCALAR ||
                    (!pir_type_is_int(pty) && !pir_type_is_float(pty))) {
                    args_ok = false; break;
                }
                if (other_bt->args[k].kind == PIR_OPER_SYM ||
                    sh_term->targets[0].args[k].kind == PIR_OPER_SYM) {
                    args_ok = false; break;
                }
            }
            if (!args_ok) continue;

            /* Snapshot operands/args before emitting new instructions. */
            PirOperand c1 = term0->operands[0];
            PirOperand c2 = term1->operands[0];
            uint32_t sline = term0->src_line;
            uint32_t sloc  = term0->loc_idx;
            PirOperand other_args[4], shared_args[4];
            for (uint32_t k = 0u; k < nparams; ++k) {
                other_args[k]  = other_bt->args[k];
                shared_args[k] = sh_term->targets[0].args[k];
            }

            /* Check whether all predecessors of mblk come strictly from this diamond. */
            bool merge_mblk = true;
            for (uint32_t pi = 0u; pi < cfg->preds[mblk].len; ++pi) {
                PirBlockId mp = cfg->preds[mblk].data[pi];
                if (mp != b_shared && mp != (other_is_mblk ? b1 : b_other)) {
                    merge_mblk = false;
                    break;
                }
            }

            /* Pop b0's branch and hoist pure instructions from b1, b_other, b_shared. */
            fn->blocks.data[b0].insts.len--;
            lv_move_insts_to_block(fn, b0, b1, n1, true);
            if (!other_is_mblk) lv_move_insts_to_block(fn, b0, b_other, noth, true);
            lv_move_insts_to_block(fn, b0, b_shared, nsh, true);

            PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
            if (!lv_is_bool01_op(fn, c1, 0u)) {
                PirType c1_ty = lv_op_type(fn, c1);
                PirValueId cv = lv_emit_bin(mod, fn, b0, PIR_OP_CMP_NE, c1_ty, i8_ty, PIR_FLAG_NONE,
                                            c1, pir_op_imm_i(0u, false, c1_ty), "lvc1", sline);
                c1 = pir_op_val(cv, i8_ty);
            }
            if (!lv_is_bool01_op(fn, c2, 0u)) {
                PirType c2_ty = lv_op_type(fn, c2);
                PirValueId cv = lv_emit_bin(mod, fn, b0, PIR_OP_CMP_NE, c2_ty, i8_ty, PIR_FLAG_NONE,
                                            c2, pir_op_imm_i(0u, false, c2_ty), "lvc2", sline);
                c2 = pir_op_val(cv, i8_ty);
            }
            if (!b1_on_true) {
                PirValueId nv = lv_emit_bin(mod, fn, b0, PIR_OP_XOR, i8_ty, i8_ty, PIR_FLAG_NONE,
                                            c1, pir_op_imm_i(1u, false, i8_ty), "lvn1", sline);
                c1 = pir_op_val(nv, i8_ty);
            }
            if (!other_on_true) {
                PirValueId nv = lv_emit_bin(mod, fn, b0, PIR_OP_XOR, i8_ty, i8_ty, PIR_FLAG_NONE,
                                            c2, pir_op_imm_i(1u, false, i8_ty), "lvn2", sline);
                c2 = pir_op_val(nv, i8_ty);
            }
            PirValueId cond_v = lv_emit_bin(mod, fn, b0, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                            c1, c2, "lvca", sline);
            PirOperand cond_op = pir_op_val(cond_v, i8_ty);

            PirOperand sel_ops[4];
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (pir_operand_eq_exact(other_args[k], shared_args[k])) {
                    sel_ops[k] = other_args[k];
                } else {
                    PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
                    PirValueId sv = pir_emit_select(mod, fn, b0, pty, cond_op,
                                                    other_args[k], shared_args[k],
                                                    "lvcs", sline, sloc);
                    sel_ops[k] = pir_op_val(sv, pty);
                }
            }

            lv_make_block_unreachable(mod, fn, b1);
            if (!other_is_mblk) lv_make_block_unreachable(mod, fn, b_other);
            lv_make_block_unreachable(mod, fn, b_shared);

            if (merge_mblk) {
                PirValueId mparams[4];
                for (uint32_t k = 0u; k < nparams; ++k) {
                    mparams[k] = fn->blocks.data[mblk].params.data[k];
                }
                for (uint32_t k = 0u; k < nparams; ++k) {
                    lv_replace_val_with_op(fn, NULL, 0u, mparams[k], sel_ops[k]);
                }
                uint32_t mlen = fn->blocks.data[mblk].insts.len;
                lv_move_insts_to_block(fn, b0, mblk, mlen, false);
                lv_make_block_unreachable(mod, fn, mblk);
            } else {
                PirInst mj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
                mj.targets[0].target    = mblk;
                mj.targets[0].args      = pir_alloc_ops(mod, nparams);
                mj.targets[0].arg_count = nparams;
                for (uint32_t k = 0u; k < nparams; ++k) mj.targets[0].args[k] = sel_ops[k];
                pir_fn_append_inst(fn, &fn->blocks.data[b0].insts, mj);
            }
            pir_fn_sanitize_dbg_refs(fn);
            return true;
        }
    }

    /* Second pass: single-condition pure triangle (`b0 -> b_arm / mblk`, `b_arm -> jmp mblk`)
     * or pure diamond (`b0 -> t0 / t1`, both `-> jmp mblk`). Allows `mblk == loop->header`
     * (without merging `mblk`) so backedge-updating conditional reductions flatten cleanly. */
    for (uint32_t bi = 0u; bi < loop->blocks.len; ++bi) {
        PirBlockId b0 = loop->blocks.data[bi];
        const PirBlock *blk0 = &fn->blocks.data[b0];
        if (blk0->insts.len == 0u) continue;
        const PirInst *term0 = &fn->insts.data[blk0->insts.data[blk0->insts.len - 1u]];
        if (term0->op != PIR_OP_BR || term0->operand_count < 1u) continue;
        PirBlockId t0 = term0->targets[0].target;
        PirBlockId t1 = term0->targets[1].target;
        if (t0 == t1 || t0 == b0 || t1 == b0) continue;
        if (t0 >= loop->num_blocks || t1 >= loop->num_blocks) continue;
        if (!loop->in_loop[t0] || !loop->in_loop[t1]) continue;

        /* Case A: Triangle (`b0 -> b_arm / mblk`, `b_arm -> jmp mblk`). */
        for (uint32_t side = 0u; side < 2u; ++side) {
            PirBlockId b_arm = (side == 0u) ? t0 : t1;
            PirBlockId mblk  = (side == 0u) ? t1 : t0;
            if (b_arm == loop->header) continue;
            if (term0->targets[side].arg_count != 0u) continue;
            if (cfg->preds[b_arm].len != 1u || cfg->preds[b_arm].data[0] != b0) continue;
            uint32_t n_arm = 0u;
            if (!lv_block_pure_ifc_prefix(fn, b_arm, 8u, &n_arm)) continue;
            const PirInst *arm_term = &fn->insts.data[fn->blocks.data[b_arm].insts.data[n_arm]];
            if (arm_term->op != PIR_OP_JMP || arm_term->targets[0].target != mblk) continue;

            uint32_t nparams = fn->blocks.data[mblk].params.len;
            if (nparams == 0u || nparams > 8u) continue;
            if (arm_term->targets[0].arg_count != nparams ||
                term0->targets[1u - side].arg_count != nparams) {
                continue;
            }
            const PirBranchTarget *t_bt = (side == 0u) ? &arm_term->targets[0] : &term0->targets[0];
            const PirBranchTarget *f_bt = (side == 0u) ? &term0->targets[1]    : &arm_term->targets[0];
            bool args_ok = true;
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (pir_operand_eq_exact(t_bt->args[k], f_bt->args[k])) continue;
                PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
                if (pty.kind != PIR_TYPE_SCALAR ||
                    (!pir_type_is_int(pty) && !pir_type_is_float(pty)) ||
                    t_bt->args[k].kind == PIR_OPER_SYM || f_bt->args[k].kind == PIR_OPER_SYM) {
                    args_ok = false; break;
                }
            }
            if (!args_ok) continue;

            PirOperand cond_op = term0->operands[0];
            uint32_t sline = term0->src_line;
            uint32_t sloc  = term0->loc_idx;
            PirOperand t_args[8], f_args[8];
            for (uint32_t k = 0u; k < nparams; ++k) {
                t_args[k] = t_bt->args[k];
                f_args[k] = f_bt->args[k];
            }

            bool merge_mblk = (mblk != loop->header);
            for (uint32_t pi = 0u; pi < cfg->preds[mblk].len && merge_mblk; ++pi) {
                PirBlockId mp = cfg->preds[mblk].data[pi];
                if (mp != b0 && mp != b_arm) merge_mblk = false;
            }

            fn->blocks.data[b0].insts.len--;
            lv_move_insts_to_block(fn, b0, b_arm, n_arm, true);

            PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
            if (!lv_is_bool01_op(fn, cond_op, 0u)) {
                PirType cty = lv_op_type(fn, cond_op);
                PirValueId cv = lv_emit_bin(mod, fn, b0, PIR_OP_CMP_NE, cty, i8_ty, PIR_FLAG_NONE,
                                            cond_op, pir_op_imm_i(0u, false, cty), "lvt_c", sline);
                cond_op = pir_op_val(cv, i8_ty);
            }

            PirOperand sel_ops[8];
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (pir_operand_eq_exact(t_args[k], f_args[k])) {
                    sel_ops[k] = t_args[k];
                } else {
                    PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
                    PirValueId sv = pir_emit_select(mod, fn, b0, pty, cond_op,
                                                    t_args[k], f_args[k], "lvt_s", sline, sloc);
                    sel_ops[k] = pir_op_val(sv, pty);
                }
            }

            lv_make_block_unreachable(mod, fn, b_arm);
            if (merge_mblk) {
                PirValueId mparams[8];
                for (uint32_t k = 0u; k < nparams; ++k) mparams[k] = fn->blocks.data[mblk].params.data[k];
                for (uint32_t k = 0u; k < nparams; ++k) lv_replace_val_with_op(fn, NULL, 0u, mparams[k], sel_ops[k]);
                uint32_t mlen = fn->blocks.data[mblk].insts.len;
                lv_move_insts_to_block(fn, b0, mblk, mlen, false);
                lv_make_block_unreachable(mod, fn, mblk);
            } else {
                PirInst mj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
                mj.targets[0].target    = mblk;
                mj.targets[0].args      = pir_alloc_ops(mod, nparams);
                mj.targets[0].arg_count = nparams;
                for (uint32_t k = 0u; k < nparams; ++k) mj.targets[0].args[k] = sel_ops[k];
                pir_fn_append_inst(fn, &fn->blocks.data[b0].insts, mj);
            }
            pir_fn_sanitize_dbg_refs(fn);
            return true;
        }

        /* Case B: Diamond (`b0 -> t0 / t1`, both `-> jmp mblk`). */
        if (t0 == loop->header || t1 == loop->header) continue;
        if (term0->targets[0].arg_count != 0u || term0->targets[1].arg_count != 0u) continue;
        if (cfg->preds[t0].len != 1u || cfg->preds[t0].data[0] != b0) continue;
        if (cfg->preds[t1].len != 1u || cfg->preds[t1].data[0] != b0) continue;
        uint32_t n0 = 0u, n1 = 0u;
        if (!lv_block_pure_ifc_prefix(fn, t0, 8u, &n0)) continue;
        if (!lv_block_pure_ifc_prefix(fn, t1, 8u, &n1)) continue;
        const PirInst *trm0 = &fn->insts.data[fn->blocks.data[t0].insts.data[n0]];
        const PirInst *trm1 = &fn->insts.data[fn->blocks.data[t1].insts.data[n1]];
        if (trm0->op != PIR_OP_JMP || trm1->op != PIR_OP_JMP) continue;
        PirBlockId mblk = trm0->targets[0].target;
        if (trm1->targets[0].target != mblk) continue;
        if (mblk >= loop->num_blocks || !loop->in_loop[mblk]) continue;
        if (mblk == b0 || mblk == t0 || mblk == t1) continue;

        uint32_t nparams = fn->blocks.data[mblk].params.len;
        if (nparams == 0u || nparams > 8u) continue;
        if (trm0->targets[0].arg_count != nparams || trm1->targets[0].arg_count != nparams) continue;
        bool args_ok = true;
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (pir_operand_eq_exact(trm0->targets[0].args[k], trm1->targets[0].args[k])) continue;
            PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
            if (pty.kind != PIR_TYPE_SCALAR ||
                (!pir_type_is_int(pty) && !pir_type_is_float(pty)) ||
                trm0->targets[0].args[k].kind == PIR_OPER_SYM ||
                trm1->targets[0].args[k].kind == PIR_OPER_SYM) {
                args_ok = false; break;
            }
        }
        if (!args_ok) continue;

        PirOperand cond_op = term0->operands[0];
        uint32_t sline = term0->src_line;
        uint32_t sloc  = term0->loc_idx;
        PirOperand t_args[8], f_args[8];
        for (uint32_t k = 0u; k < nparams; ++k) {
            t_args[k] = trm0->targets[0].args[k];
            f_args[k] = trm1->targets[0].args[k];
        }

        bool merge_mblk = (mblk != loop->header);
        for (uint32_t pi = 0u; pi < cfg->preds[mblk].len && merge_mblk; ++pi) {
            PirBlockId mp = cfg->preds[mblk].data[pi];
            if (mp != t0 && mp != t1) merge_mblk = false;
        }

        fn->blocks.data[b0].insts.len--;
        lv_move_insts_to_block(fn, b0, t0, n0, true);
        lv_move_insts_to_block(fn, b0, t1, n1, true);

        PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
        if (!lv_is_bool01_op(fn, cond_op, 0u)) {
            PirType cty = lv_op_type(fn, cond_op);
            PirValueId cv = lv_emit_bin(mod, fn, b0, PIR_OP_CMP_NE, cty, i8_ty, PIR_FLAG_NONE,
                                        cond_op, pir_op_imm_i(0u, false, cty), "lvd_c", sline);
            cond_op = pir_op_val(cv, i8_ty);
        }

        PirOperand sel_ops[8];
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (pir_operand_eq_exact(t_args[k], f_args[k])) {
                sel_ops[k] = t_args[k];
            } else {
                PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
                PirValueId sv = pir_emit_select(mod, fn, b0, pty, cond_op,
                                                t_args[k], f_args[k], "lvd_s", sline, sloc);
                sel_ops[k] = pir_op_val(sv, pty);
            }
        }

        lv_make_block_unreachable(mod, fn, t0);
        lv_make_block_unreachable(mod, fn, t1);
        if (merge_mblk) {
            PirValueId mparams[8];
            for (uint32_t k = 0u; k < nparams; ++k) mparams[k] = fn->blocks.data[mblk].params.data[k];
            for (uint32_t k = 0u; k < nparams; ++k) lv_replace_val_with_op(fn, NULL, 0u, mparams[k], sel_ops[k]);
            uint32_t mlen = fn->blocks.data[mblk].insts.len;
            lv_move_insts_to_block(fn, b0, mblk, mlen, false);
            lv_make_block_unreachable(mod, fn, mblk);
        } else {
            PirInst mj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
            mj.targets[0].target    = mblk;
            mj.targets[0].args      = pir_alloc_ops(mod, nparams);
            mj.targets[0].arg_count = nparams;
            for (uint32_t k = 0u; k < nparams; ++k) mj.targets[0].args[k] = sel_ops[k];
            pir_fn_append_inst(fn, &fn->blocks.data[b0].insts, mj);
        }
        pir_fn_sanitize_dbg_refs(fn);
        return true;
    }
    return false;
}

/* Prune unreachable blocks and fold single-predecessor JMP chains inside a freshly unswitched
 * loop region so multi-branch loops collapse directly into 1- or 2-block vectorizable loops. */
static void lv_simplify_loop_region(PirModule *mod, PirFunction *fn,
                                    const PirBlockId *reg_blks, uint32_t nblks,
                                    PirBlockId hdr_bid) {
    bool alive[16];
    uint32_t preds[16];
    if (nblks > 16u) return;

    /* 1. Reachability from hdr_bid within reg_blks. */
    memset(alive, 0, sizeof(alive));
    for (uint32_t i = 0u; i < nblks; ++i) {
        if (reg_blks[i] == hdr_bid) alive[i] = true;
    }
    bool grow = true;
    while (grow) {
        grow = false;
        for (uint32_t i = 0u; i < nblks; ++i) {
            if (!alive[i]) continue;
            const PirBlock *blk = &fn->blocks.data[reg_blks[i]];
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(term);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId dst = pir_inst_target_const(term, ti)->target;
                for (uint32_t j = 0u; j < nblks; ++j) {
                    if (reg_blks[j] == dst && !alive[j]) {
                        alive[j] = true;
                        grow = true;
                    }
                }
            }
        }
    }
    for (uint32_t i = 0u; i < nblks; ++i) {
        if (!alive[i]) lv_make_block_unreachable(mod, fn, reg_blks[i]);
    }

    /* 2. Merge single-predecessor JMP targets within reg_blks (excluding hdr_bid). */
    for (uint32_t iter = 0u; iter < nblks; ++iter) {
        memset(preds, 0, sizeof(preds));
        for (uint32_t i = 0u; i < nblks; ++i) {
            if (!alive[i]) continue;
            const PirBlock *blk = &fn->blocks.data[reg_blks[i]];
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(term);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId dst = pir_inst_target_const(term, ti)->target;
                for (uint32_t j = 0u; j < nblks; ++j) {
                    if (reg_blks[j] == dst) preds[j]++;
                }
            }
        }
        bool merged = false;
        for (uint32_t i = 0u; i < nblks && !merged; ++i) {
            if (!alive[i]) continue;
            PirBlockId pb = reg_blks[i];
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            if (pterm->op != PIR_OP_JMP) continue;
            PirBlockId sb = pterm->targets[0].target;
            if (sb == hdr_bid || sb == pb) continue;
            uint32_t si = UINT32_MAX;
            for (uint32_t j = 0u; j < nblks; ++j) {
                if (reg_blks[j] == sb && alive[j]) { si = j; break; }
            }
            if (si == UINT32_MAX || preds[si] != 1u) continue;

            uint32_t nparams = fn->blocks.data[sb].params.len;
            if (pterm->targets[0].arg_count != nparams || nparams > 8u) continue;
            PirValueId sparam[8];
            PirOperand sarg[8];
            for (uint32_t k = 0u; k < nparams; ++k) {
                sparam[k] = fn->blocks.data[sb].params.data[k];
                sarg[k]   = pterm->targets[0].args[k];
            }
            fn->blocks.data[pb].insts.len--;
            for (uint32_t k = 0u; k < nparams; ++k) {
                lv_replace_val_with_op(fn, reg_blks, nblks, sparam[k], sarg[k]);
            }
            uint32_t slen = fn->blocks.data[sb].insts.len;
            lv_move_insts_to_block(fn, pb, sb, slen, false);
            lv_make_block_unreachable(mod, fn, sb);
            alive[si] = false;
            merged = true;
        }
        if (!merged) break;
    }
}

/* Vectorizer-local invariant-branch unswitching for small innermost vectorizable loops
 * when earlier global unswitching skipped the function (e.g. after earlier vectorizations
 * expanded the function above pir_opt_loop_unswitch's global instruction cap). */
static bool lv_try_unswitch_inner_loop(PirModule *mod, PirFunction *fn,
                                       const PirTargetSpec *target,
                                       const PirCfg *cfg, const PirLoopInfo *li,
                                       const PirLoop *loop) {
    if (!lv_is_innermost_loop(li, loop)) return false;
    if (loop->blocks.len < 3u || loop->blocks.len > 10u) return false;
    if (fn->insts.len > 16384u) return false;

    PirBlockId hdr_bid = loop->header;
    const PirBlock *hdr = &fn->blocks.data[hdr_bid];
    uint32_t hdr_nparams = hdr->params.len;
    if (hdr_nparams == 0u || hdr_nparams > 1u + LV_MAX_PTR_IVS) return false;

    bool has_int_param = false;
    for (uint32_t k = 0u; k < hdr_nparams; ++k) {
        PirType pt = fn->values.data[hdr->params.data[k]].type;
        if (pt.kind == PIR_TYPE_SCALAR &&
            (pt.u.scalar == PIR_SCALAR_I32 || pt.u.scalar == PIR_SCALAR_I64)) {
            has_int_param = true;
        }
    }
    if (!has_int_param) return false;

    /* Require a single outside-loop entry predecessor and a single backedge. */
    PirBlockId entry_pred = PIR_INVALID_ID;
    uint32_t n_outside = 0u, n_back = 0u;
    for (uint32_t pi = 0u; pi < cfg->preds[hdr_bid].len; ++pi) {
        PirBlockId p = cfg->preds[hdr_bid].data[pi];
        if (!cfg->reachable[p]) continue;
        if (loop->in_loop[p]) {
            n_back++;
        } else {
            entry_pred = p;
            n_outside++;
        }
    }
    if (n_outside != 1u || n_back != 1u || entry_pred == PIR_INVALID_ID) return false;

    const PirBlock *ep_blk = &fn->blocks.data[entry_pred];
    if (ep_blk->insts.len == 0u || lv_is_vec_epilogue_or_vec_loop(fn, cfg, hdr_bid, entry_pred)) {
        return false;
    }
    PirInstId ep_tid = ep_blk->insts.data[ep_blk->insts.len - 1u];
    const PirInst *ep_term = &fn->insts.data[ep_tid];
    uint32_t ep_tidx = 0u;
    if (ep_term->op == PIR_OP_JMP) {
        if (ep_term->targets[0].target != hdr_bid ||
            ep_term->targets[0].arg_count != hdr_nparams) return false;
        ep_tidx = 0u;
    } else if (ep_term->op == PIR_OP_BR) {
        bool m0 = (ep_term->targets[0].target == hdr_bid);
        bool m1 = (ep_term->targets[1].target == hdr_bid);
        if (m0 == m1) return false;
        ep_tidx = m0 ? 0u : 1u;
        if (ep_term->targets[ep_tidx].arg_count != hdr_nparams) return false;
    } else {
        return false;
    }

    /* Validate loop body: small, pure vectorizable ops + at least 1 store, no calls/atomics,
     * loop-invariant exit args, and locate a loop-invariant internal conditional branch. */
    uint32_t total_real = 0u, n_stores = 0u;
    PirBlockId br_blk = PIR_INVALID_ID;
    for (uint32_t bi = 0u; bi < loop->blocks.len; ++bi) {
        PirBlockId ob = loop->blocks.data[bi];
        const PirBlock *blk = &fn->blocks.data[ob];
        if (blk->insts.len == 0u) return false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            total_real++;
            if (total_real > 256u) return false;
            if ((ins->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                return false;
            }
            if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE || ins->op == PIR_OP_MEMSET ||
                ins->op == PIR_OP_FENCE || ins->op == PIR_OP_SWITCH ||
                ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
                ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_DIV_U ||
                ins->op == PIR_OP_REM_S || ins->op == PIR_OP_REM_U ||
                (ins->op >= PIR_OP_ATOMIC_LOAD && ins->op <= PIR_OP_ATOMIC_CMPXCHG)) {
                return false;
            }
            if (ins->op == PIR_OP_STORE || ins->op == PIR_OP_LOAD) {
                uint32_t deb = 0u, dvf = 0u;
                if (!is_vectorizable_elem_type(target, ins->ty, &deb, &dvf)) return false;
                if (ins->op == PIR_OP_STORE) n_stores++;
            }
            if (j + 1u == blk->insts.len) {
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    if (bt->target < loop->num_blocks && !loop->in_loop[bt->target]) {
                        for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                            if (!operand_outside_loop(fn, loop, bt->args[ai])) return false;
                        }
                    }
                }
                if (ins->op == PIR_OP_BR && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    operand_outside_loop(fn, loop, ins->operands[0])) {
                    PirBlockId t0 = ins->targets[0].target;
                    PirBlockId t1 = ins->targets[1].target;
                    if (t0 != t1 && t0 < loop->num_blocks && t1 < loop->num_blocks &&
                        loop->in_loop[t0] && loop->in_loop[t1] &&
                        t0 != hdr_bid && t1 != hdr_bid) {
                        if (br_blk == PIR_INVALID_ID || ob == hdr_bid) {
                            br_blk = ob;
                        }
                    }
                }
            }
        }
    }
    if (n_stores == 0u || br_blk == PIR_INVALID_ID) return false;

    /* Ensure no value defined inside `loop` is used outside `loop` (non-dbg). */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b < loop->num_blocks && loop->in_loop[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (!operand_outside_loop(fn, loop, ins->operands[k])) return false;
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (!operand_outside_loop(fn, loop, bt->args[k])) return false;
                }
            }
        }
    }

    /* Snapshot loop blocks, branch terminator, and entry init args before mutating fn. */
    uint32_t orig_nblks = fn->blocks.len;
    uint32_t orig_nvals = fn->values.len;
    uint32_t nlb = loop->blocks.len;
    PirBlockId orig_blks[16], clone_blks[16];
    for (uint32_t i = 0u; i < nlb; ++i) orig_blks[i] = loop->blocks.data[i];

    PirOperand init_args[1u + LV_MAX_PTR_IVS];
    for (uint32_t k = 0u; k < hdr_nparams; ++k) {
        init_args[k] = ep_term->targets[ep_tidx].args[k];
    }

    PirInstId br_tid = fn->blocks.data[br_blk].insts.data[fn->blocks.data[br_blk].insts.len - 1u];
    PirInst br_snap  = fn->insts.data[br_tid];
    PirOperand cond_op = br_snap.operands[0];
    PirBranchTarget bt_true  = br_snap.targets[0];
    PirBranchTarget bt_false = br_snap.targets[1];
    if (bt_true.arg_count > 0u) {
        PirOperand *a = pir_alloc_ops(mod, bt_true.arg_count);
        memcpy(a, bt_true.args, bt_true.arg_count * sizeof(PirOperand));
        bt_true.args = a;
    }
    if (bt_false.arg_count > 0u) {
        PirOperand *a = pir_alloc_ops(mod, bt_false.arg_count);
        memcpy(a, bt_false.args, bt_false.arg_count * sizeof(PirOperand));
        bt_false.args = a;
    }

    PirBlockId *blk_map = (PirBlockId *)malloc(orig_nblks * sizeof(PirBlockId));
    PirValueId *val_map = (PirValueId *)malloc(orig_nvals * sizeof(PirValueId));
    if (!blk_map || !val_map) abort();
    for (uint32_t b = 0u; b < orig_nblks; ++b) blk_map[b] = PIR_INVALID_ID;
    for (uint32_t v = 0u; v < orig_nvals; ++v) val_map[v] = PIR_INVALID_ID;

    /* Create cloned blocks and cloned block params. */
    for (uint32_t i = 0u; i < nlb; ++i) {
        PirBlockId ob = orig_blks[i];
        PirBlockId cb = pir_fn_new_block(mod, fn, "lvu_b", fn->blocks.data[ob].src_line);
        blk_map[ob]   = cb;
        clone_blks[i] = cb;
        uint32_t np = fn->blocks.data[ob].params.len;
        for (uint32_t k = 0u; k < np; ++k) {
            PirValueId opv = fn->blocks.data[ob].params.data[k];
            PirType pty    = fn->values.data[opv].type;
            PirValueId npv = pir_fn_new_val(mod, fn, "lvu_p", pty, cb, PIR_INVALID_ID, k);
            PIR_VEC_PUSH(&fn->blocks.data[cb].params, npv);
            val_map[opv] = npv;
        }
    }

    /* Pre-allocate cloned result values so intra-loop references remap in one pass. */
    for (uint32_t i = 0u; i < nlb; ++i) {
        PirBlockId ob = orig_blks[i];
        PirBlockId cb = clone_blks[i];
        uint32_t ilen = fn->blocks.data[ob].insts.len;
        for (uint32_t j = 0u; j < ilen; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[ob].insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId orv = ins->results[r];
                if (orv != PIR_INVALID_ID && orv < orig_nvals) {
                    PirType rty = fn->values.data[orv].type;
                    val_map[orv] = pir_fn_new_val(mod, fn, "lvu_v", rty, cb, PIR_INVALID_ID, r);
                }
            }
        }
    }

    /* Emit cloned instructions into clone_blks (specializing br_blk -> jmp bt_false). */
    for (uint32_t i = 0u; i < nlb; ++i) {
        PirBlockId ob = orig_blks[i];
        PirBlockId cb = clone_blks[i];
        uint32_t ilen = fn->blocks.data[ob].insts.len;
        for (uint32_t j = 0u; j < ilen; ++j) {
            PirInst orig = fn->insts.data[fn->blocks.data[ob].insts.data[j]];
            if (pir_inst_is_dbg(&orig)) continue;
            if (ob == br_blk && j + 1u == ilen) {
                PirInst fj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                           orig.src_line, orig.loc_idx);
                PirBlockId ft = bt_false.target;
                fj.targets[0].target    = (ft < orig_nblks && blk_map[ft] != PIR_INVALID_ID) ? blk_map[ft] : ft;
                fj.targets[0].arg_count = bt_false.arg_count;
                if (bt_false.arg_count > 0u) {
                    fj.targets[0].args = pir_alloc_ops(mod, bt_false.arg_count);
                    for (uint32_t k = 0u; k < bt_false.arg_count; ++k) {
                        PirOperand ao = bt_false.args[k];
                        if (ao.kind == PIR_OPER_VAL && ao.u.val < orig_nvals && val_map[ao.u.val] != PIR_INVALID_ID) {
                            ao.u.val = val_map[ao.u.val];
                        }
                        fj.targets[0].args[k] = ao;
                    }
                }
                pir_fn_append_inst(fn, &fn->blocks.data[cb].insts, fj);
                continue;
            }
            PirInst cl = orig;
            if (orig.operand_count > 0u) {
                cl.operands = pir_alloc_ops(mod, orig.operand_count);
                for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                    PirOperand ao = orig.operands[k];
                    if (ao.kind == PIR_OPER_VAL && ao.u.val < orig_nvals && val_map[ao.u.val] != PIR_INVALID_ID) {
                        ao.u.val = val_map[ao.u.val];
                    }
                    cl.operands[k] = ao;
                }
            }
            uint32_t nt = pir_inst_target_count(&orig);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *obt = pir_inst_target_const(&orig, ti);
                PirBranchTarget *cbt       = pir_inst_target(&cl, ti);
                cbt->target = (obt->target < orig_nblks && blk_map[obt->target] != PIR_INVALID_ID)
                              ? blk_map[obt->target] : obt->target;
                cbt->arg_count = obt->arg_count;
                if (obt->arg_count > 0u) {
                    cbt->args = pir_alloc_ops(mod, obt->arg_count);
                    for (uint32_t k = 0u; k < obt->arg_count; ++k) {
                        PirOperand ao = obt->args[k];
                        if (ao.kind == PIR_OPER_VAL && ao.u.val < orig_nvals && val_map[ao.u.val] != PIR_INVALID_ID) {
                            ao.u.val = val_map[ao.u.val];
                        }
                        cbt->args[k] = ao;
                    }
                } else {
                    cbt->args = NULL;
                }
            }
            uint32_t rc = pir_inst_result_count(&orig);
            for (uint32_t r = 0u; r < rc; ++r) {
                if (orig.results[r] != PIR_INVALID_ID && orig.results[r] < orig_nvals) {
                    cl.results[r] = val_map[orig.results[r]];
                }
            }
            pir_fn_append_inst(fn, &fn->blocks.data[cb].insts, cl);
        }
    }

    /* Specialize original br_blk terminator -> jmp bt_true. */
    {
        PirInst *ct = &fn->insts.data[br_tid];
        ct->op                 = PIR_OP_JMP;
        ct->ty                 = pir_type_scalar(PIR_SCALAR_VOID);
        ct->flags              = PIR_FLAG_NONE;
        ct->operands           = NULL;
        ct->operand_count      = 0u;
        ct->targets[0]         = bt_true;
        ct->targets[1].target    = PIR_INVALID_ID;
        ct->targets[1].args      = NULL;
        ct->targets[1].arg_count = 0u;
    }

    /* Emit dispatch + dedicated preheader blocks so further unswitching & vectorization
     * each see a clean single-predecessor JMP preheader. */
    uint32_t sline = fn->blocks.data[hdr_bid].src_line;
    PirBlockId disp_bid = pir_fn_new_block(mod, fn, "lvu_d",  sline);
    PirBlockId pt_bid   = pir_fn_new_block(mod, fn, "lvu_pt", sline);
    PirBlockId pf_bid   = pir_fn_new_block(mod, fn, "lvu_pf", sline);
    PirBlockId clone_hdr = blk_map[hdr_bid];

    PirInst dbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
    dbr.operands = pir_alloc_ops(mod, 1u);
    dbr.operands[0] = cond_op;
    dbr.operand_count = 1u;
    dbr.targets[0].target    = pt_bid;
    dbr.targets[0].arg_count = 0u;
    dbr.targets[1].target    = pf_bid;
    dbr.targets[1].arg_count = 0u;
    pir_fn_append_inst(fn, &fn->blocks.data[disp_bid].insts, dbr);

    PirInst jpt = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
    jpt.targets[0].target    = hdr_bid;
    jpt.targets[0].args      = pir_alloc_ops(mod, hdr_nparams);
    jpt.targets[0].arg_count = hdr_nparams;
    memcpy(jpt.targets[0].args, init_args, hdr_nparams * sizeof(PirOperand));
    pir_fn_append_inst(fn, &fn->blocks.data[pt_bid].insts, jpt);

    PirInst jpf = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, 0u);
    jpf.targets[0].target    = clone_hdr;
    jpf.targets[0].args      = pir_alloc_ops(mod, hdr_nparams);
    jpf.targets[0].arg_count = hdr_nparams;
    memcpy(jpf.targets[0].args, init_args, hdr_nparams * sizeof(PirOperand));
    pir_fn_append_inst(fn, &fn->blocks.data[pf_bid].insts, jpf);

    fn->insts.data[ep_tid].targets[ep_tidx].target    = disp_bid;
    fn->insts.data[ep_tid].targets[ep_tidx].args      = NULL;
    fn->insts.data[ep_tid].targets[ep_tidx].arg_count = 0u;

    /* Immediately collapse dead blocks and single-pred JMP chains in both specialized copies. */
    lv_simplify_loop_region(mod, fn, orig_blks, nlb, hdr_bid);
    lv_simplify_loop_region(mod, fn, clone_blks, nlb, clone_hdr);

    free(blk_map);
    free(val_map);
    pir_fn_sanitize_dbg_refs(fn);
    return true;
}

bool pir_opt_loop_vec_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool o3) {
    if (fn->blocks.len < 2u) return false;
    if (!target || target->ptr_bytes != 8u || pir_target_prefer_vec_bits(target) < 128u) return false;

    bool any_changed = false;
    uint32_t ifc_cnt  = 0u;
    uint32_t unsw_cnt = 0u;
    /* Vectorize up to 32 loops per function (+ bounded pre-transforms; rebuild CFG/loops cleanly). */
    for (uint32_t round = 0u; round < 48u; ++round) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }
        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        bool changed = false;
        /* First pass: prefer 2-level outer-loop reduction-nest vectorization over inner reduction
         * when profitable (unit-stride outer loads across all SIMD targets, or strided outer loads
         * with a vectorizable epilogue on hardware strided-mem targets like RVV). */
        for (uint32_t i = 0u; i < li.loops.len; ++i) {
            if (try_vectorize_outer_reduction_nest(mod, fn, target, &cfg, &li, &li.loops.data[i])) {
                changed = true;
                any_changed = true;
                break;
            }
        }
        if (!changed) {
            for (uint32_t i = 0u; i < li.loops.len; ++i) {
                if (try_vectorize_loop(mod, fn, target, &cfg, &li.loops.data[i]) ||
                    try_vectorize_u8_sad_loop(mod, fn, target, &cfg, &li.loops.data[i]) ||
                    try_vectorize_reduction_loop(mod, fn, target, &cfg, &li.loops.data[i]) ||
                    try_vectorize_xcorr_loop(mod, fn, target, &cfg, &li.loops.data[i])) {
                    changed = true;
                    any_changed = true;
                    break;
                }
            }
        }
        if (!changed && ifc_cnt < 16u) {
            for (uint32_t i = 0u; i < li.loops.len; ++i) {
                if (lv_try_if_convert_inner_loop(mod, fn, target, &cfg, &li, &li.loops.data[i])) {
                    ifc_cnt++;
                    changed = true;
                    any_changed = true;
                    break;
                }
            }
        }
        if (!changed && o3 && unsw_cnt < 4u) {
            for (uint32_t i = 0u; i < li.loops.len; ++i) {
                if (lv_try_unswitch_inner_loop(mod, fn, target, &cfg, &li, &li.loops.data[i])) {
                    unsw_cnt++;
                    changed = true;
                    any_changed = true;
                    break;
                }
            }
        }

        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        if (!changed) break;
    }
    return any_changed;
}
