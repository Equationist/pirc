/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Lightweight Bottom-Up SLP (Superword-Level Parallelism) Vectorizer.
 *
 * Operates per basic block on straight-line scalar code (e.g. unrolled small
 * butterflies, 3D/4D vector math, contiguous struct field updates, horizontal
 * reductions) after loop unrolling and GVN/DSE/DCE.
 *
 * Seeds:
 *   1. Contiguous scalar stores (f64/i64, f32/i32, i16, i8 across 64/128/256-bit SIMD).
 *   2. Horizontal associative ADD / FADD [fast] / AND / OR / XOR / MIN / MAX reduction
 *      chains of >= vf leaves.
 *
 * Strictly emits legal LIR vector instructions and verifies alias safety,
 * SSA dominance, and net cost reduction before transforming a block.
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "lower/lower.h"
#include "target/target.h"

#define SLP_MAX_VF          32u
#define SLP_MAX_NODES       192u
#define SLP_MAX_DEPTH       16u
#define SLP_MAX_STORE_ROOTS 16u
#define SLP_MAX_STORE_GRPS  64u

typedef enum {
    SLP_RED_NONE = 0,
    SLP_RED_ADD,
    SLP_RED_FADD,
    SLP_RED_AND,
    SLP_RED_OR,
    SLP_RED_XOR,
    SLP_RED_MIN_S,
    SLP_RED_MAX_S,
    SLP_RED_MIN_U,
    SLP_RED_MAX_U
} SlpRedKind;

typedef struct {
    bool       valid;
    bool       is_sym;
    PirValueId base_val;
    const char *sym_name;
    int64_t    offset;
} SlpAddr;

typedef enum {
    SLP_NODE_SPLAT = 0,
    SLP_NODE_LOAD,
    SLP_NODE_OP,
    SLP_NODE_ALTOP,        /* mixed add/sub or fadd/fsub lanes -> neg + shuffle + add */
    SLP_NODE_PARTIAL_FNEG, /* mixed fneg(x)/x lanes -> fneg + shuffle */
    SLP_NODE_SHUF,         /* permutation/broadcast of an existing SLP node */
    SLP_NODE_GATHER
} SlpNodeKind;

typedef struct {
    SlpNodeKind kind;
    bool        is_mask;
    PirType     scalar_ty;
    PirType     vec_ty;
    PirType     res_vec_ty;
    PirOpcode   op;
    uint32_t    flags;
    uint32_t    vf;
    uint32_t    op_count;
    PirOperand  lanes[SLP_MAX_VF];
    PirInstId   insts[SLP_MAX_VF];
    uint32_t    pos[SLP_MAX_VF];
    uint8_t     lane_mask[SLP_MAX_VF]; /* ALTOP/PARTIAL_FNEG: 1=sub/neg; SHUF: src lane */
    int32_t     children[3];
    uint32_t    load_align;
    uint32_t    emit_pos;
    PirValueId  vec_val;
    bool        emitted;
    bool        building;
} SlpNode;

typedef struct {
    PirModule           *mod;
    PirFunction         *fn;
    const PirTargetSpec *target;
    PirBlockId           bid;
    uint32_t             ninst;
    uint32_t             nvals;
    int32_t             *val_def_pos;  /* PirValueId -> pos in block, or -1 */
    uint32_t            *use_cnt;      /* PirValueId -> total uses in fn */
    SlpNode             *nodes;        /* SLP_MAX_NODES entries, owned by SlpFnBufs */
    uint32_t             nnodes;
    bool                *pos_in_tree;
    bool                *pos_replaced;
    bool                *lane_ext;     /* SLP_MAX_NODES * SLP_MAX_VF entries, owned by SlpFnBufs */
} SlpCtx;

static PirType slp_operand_type(const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        return fn->values.data[op.u.val].type;
    }
    return op.type;
}

static bool slp_vec_type_for_lane(const PirTargetSpec *target, PirType ty,
                                  uint32_t vf, uint32_t *out_eb, PirVecType *out_vt) {
    if (!target || ty.kind != PIR_TYPE_SCALAR) return false;
    PirVecType vt = PIR_VEC_NONE;
    uint32_t eb = 0u;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:
            eb = 1u;
            if (vf == 8u)       vt = PIR_VEC_V8I8;
            else if (vf == 16u) vt = PIR_VEC_V16I8;
            else if (vf == 32u) vt = PIR_VEC_V32I8;
            break;
        case PIR_SCALAR_I16:
            eb = 2u;
            if (vf == 4u)       vt = PIR_VEC_V4I16;
            else if (vf == 8u)  vt = PIR_VEC_V8I16;
            else if (vf == 16u) vt = PIR_VEC_V16I16;
            break;
        case PIR_SCALAR_I32:
            eb = 4u;
            if (vf == 2u)       vt = PIR_VEC_V2I32;
            else if (vf == 4u)  vt = PIR_VEC_V4I32;
            else if (vf == 8u)  vt = PIR_VEC_V8I32;
            break;
        case PIR_SCALAR_I64:
            eb = 8u;
            if (vf == 2u)       vt = PIR_VEC_V2I64;
            else if (vf == 4u)  vt = PIR_VEC_V4I64;
            break;
        case PIR_SCALAR_F32:
            if (!target->caps.has_hw_vec_f32) return false;
            eb = 4u;
            if (vf == 2u)       vt = PIR_VEC_V2F32;
            else if (vf == 4u)  vt = PIR_VEC_V4F32;
            else if (vf == 8u)  vt = PIR_VEC_V8F32;
            break;
        case PIR_SCALAR_F64:
            eb = 8u;
            if (vf == 2u)       vt = PIR_VEC_V2F64;
            else if (vf == 4u)  vt = PIR_VEC_V4F64;
            break;
        case PIR_SCALAR_VOID:
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR:
        case PIR_SCALAR_F16:
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
            return false;
    }
    if (vt == PIR_VEC_NONE || pir_vec_bits(vt) > pir_target_prefer_vec_bits(target)) {
        return false;
    }
    if (out_eb) *out_eb = eb;
    if (out_vt) *out_vt = vt;
    return true;
}

static bool slp_vec_for_scalar_bits(const PirTargetSpec *target, PirType ty,
                                    uint32_t vec_bits, uint32_t *out_vf,
                                    uint32_t *out_eb, PirVecType *out_vt) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    if (vec_bits == 256u) {
        if (!target || pir_target_prefer_vec_bits(target) < 256u) return false;
        if (ty.u.scalar == PIR_SCALAR_F64) { *out_vf = 4u;  *out_eb = 8u; *out_vt = PIR_VEC_V4F64;  return true; }
        if (ty.u.scalar == PIR_SCALAR_F32) {
            if (!target->caps.has_hw_vec_f32) return false;
            *out_vf = 8u; *out_eb = 4u; *out_vt = PIR_VEC_V8F32; return true;
        }
        if (ty.u.scalar == PIR_SCALAR_I64) { *out_vf = 4u;  *out_eb = 8u; *out_vt = PIR_VEC_V4I64;  return true; }
        if (ty.u.scalar == PIR_SCALAR_I32) { *out_vf = 8u;  *out_eb = 4u; *out_vt = PIR_VEC_V8I32;  return true; }
        if (ty.u.scalar == PIR_SCALAR_I16) { *out_vf = 16u; *out_eb = 2u; *out_vt = PIR_VEC_V16I16; return true; }
        if (ty.u.scalar == PIR_SCALAR_I8)  { *out_vf = 32u; *out_eb = 1u; *out_vt = PIR_VEC_V32I8;  return true; }
        return false;
    }
    if (vec_bits == 64u) {
        if (ty.u.scalar == PIR_SCALAR_F32 && target && target->caps.has_hw_vec_f32) {
            *out_vf = 2u; *out_eb = 4u; *out_vt = PIR_VEC_V2F32; return true;
        }
        if (ty.u.scalar == PIR_SCALAR_I16) { *out_vf = 4u; *out_eb = 2u; *out_vt = PIR_VEC_V4I16; return true; }
        if (ty.u.scalar == PIR_SCALAR_I8)  { *out_vf = 8u; *out_eb = 1u; *out_vt = PIR_VEC_V8I8;  return true; }
        return false;
    }
    if (vec_bits != 128u) return false;
    if (ty.u.scalar == PIR_SCALAR_F64) {
        *out_vf = 2u; *out_eb = 8u; *out_vt = PIR_VEC_V2F64; return true;
    }
    if (ty.u.scalar == PIR_SCALAR_F32) {
        if (target && !target->caps.has_hw_vec_f32) return false;
        *out_vf = 4u; *out_eb = 4u; *out_vt = PIR_VEC_V4F32; return true;
    }
    if (ty.u.scalar == PIR_SCALAR_I32) {
        *out_vf = 4u; *out_eb = 4u; *out_vt = PIR_VEC_V4I32; return true;
    }
    if (ty.u.scalar == PIR_SCALAR_I64) {
        *out_vf = 2u; *out_eb = 8u; *out_vt = PIR_VEC_V2I64; return true;
    }
    if (ty.u.scalar == PIR_SCALAR_I16) {
        *out_vf = 8u; *out_eb = 2u; *out_vt = PIR_VEC_V8I16; return true;
    }
    if (ty.u.scalar == PIR_SCALAR_I8) {
        *out_vf = 16u; *out_eb = 1u; *out_vt = PIR_VEC_V16I8; return true;
    }
    return false;
}

static bool slp_decompose_addr(const PirModule *mod, const PirFunction *fn,
                               PirOperand ptr, SlpAddr *out) {
    memset(out, 0, sizeof(*out));
    if (ptr.type.kind == PIR_TYPE_SCALAR && ptr.type.u.scalar == PIR_SCALAR_PTR &&
        ptr.type.addrspace != 0u) {
        return false;
    }
    int64_t off = 0;
    PirOperand cur = ptr;
    for (uint32_t hop = 0u; hop < 10u; ++hop) {
        if (cur.kind == PIR_OPER_SYM) {
            if (pir_op_is_tls_sym(mod, &cur) || !cur.u.sym.name ||
                pir_mod_global_addrspace(mod, &cur) != 0u) {
                return false;
            }
            int64_t so = cur.u.sym.offset;
            if ((so > 0 && off > INT64_MAX - so) || (so < 0 && off < INT64_MIN - so)) return false;
            out->valid    = true;
            out->is_sym   = true;
            out->sym_name = cur.u.sym.name;
            out->offset   = off + so;
            return true;
        }
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) return false;
        if (fn->values.data[cur.u.val].type.addrspace != 0u) return false;
        PirInstId did = fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID) {
            out->valid    = true;
            out->is_sym   = false;
            out->base_val = cur.u.val;
            out->offset   = off;
            return true;
        }
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u &&
            !(d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I32)) {
            int64_t delta = 0;
            if (pir_op_const_i64(fn, d->operands[1], &delta)) {
                if ((delta > 0 && off > INT64_MAX - delta) ||
                    (delta < 0 && off < INT64_MIN - delta)) {
                    return false;
                }
                off += delta;
                cur = d->operands[0];
                continue;
            }
        }
        out->valid    = true;
        out->is_sym   = false;
        out->base_val = cur.u.val;
        out->offset   = off;
        return true;
    }
    return false;
}

static bool slp_same_base(const SlpAddr *a, const SlpAddr *b) {
    if (!a->valid || !b->valid || a->is_sym != b->is_sym) return false;
    if (a->is_sym) return strcmp(a->sym_name, b->sym_name) == 0;
    return a->base_val == b->base_val;
}

static bool slp_op_is_legal(const PirTargetSpec *target, const PirInst *ins,
                            PirType scalar_ty, PirVecType vt, bool is_mask_op) {
    uint32_t trap_flags = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    if ((ins->flags & trap_flags) != 0u) return false;
    if (pir_inst_result_count(ins) != 1u) return false;

    PirOpcode op = ins->op;
    if (is_mask_op) {
        if (!pir_type_eq(ins->ty, scalar_ty)) return false;
        if (pir_type_is_float(scalar_ty)) {
            return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
        }
        return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
    }
    if (!pir_type_eq(ins->ty, scalar_ty)) return false;
    if (pir_type_is_float(scalar_ty)) {
        return op == PIR_OP_FADD || op == PIR_OP_FSUB || op == PIR_OP_FMUL ||
               op == PIR_OP_FDIV || op == PIR_OP_FNEG || op == PIR_OP_SELECT ||
               (op == PIR_OP_FMA && target && target->caps.has_hw_vec_fma);
    }
    if (op == PIR_OP_MUL) {
        if (scalar_ty.u.scalar == PIR_SCALAR_I8) return false;
        if ((vt == PIR_VEC_V2I64 || vt == PIR_VEC_V4I64) && target && !target->caps.has_hw_vec_i64_mul) return false;
        return true;
    }
    if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
        /* x86 SSE2/AVX2 lack native byte shifts (spill to stack); i16 shifts are native
         * 1-instruction psllw/psrlw/psraw only when RHS is an immediate constant. */
        if (target && target->arch == PIR_ARCH_X86_64) {
            if (scalar_ty.u.scalar == PIR_SCALAR_I8) return false;
            if (scalar_ty.u.scalar == PIR_SCALAR_I16 &&
                (ins->operand_count < 2u || ins->operands[1].kind != PIR_OPER_IMM_INT)) {
                return false;
            }
        }
        return true;
    }
    return op == PIR_OP_ADD || op == PIR_OP_SUB ||
           op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR ||
           op == PIR_OP_SELECT;
}

static bool slp_is_commutative(PirOpcode op, uint32_t flags) {
    if (op == PIR_OP_FADD || op == PIR_OP_FMUL) {
        return (flags & PIR_FLAG_FAST) != 0u;
    }
    return op == PIR_OP_ADD || op == PIR_OP_MUL ||
           op == PIR_OP_AND || op == PIR_OP_OR  || op == PIR_OP_XOR;
}

static uint32_t slp_vec_flags(PirOpcode op, uint32_t flags) {
    if (op == PIR_OP_FADD || op == PIR_OP_FSUB || op == PIR_OP_FMUL || op == PIR_OP_FMA) {
        return flags & (PIR_FLAG_FAST | PIR_FLAG_CONTRACT);
    }
    if (op == PIR_OP_FDIV) {
        return flags & PIR_FLAG_FAST;
    }
    return PIR_FLAG_NONE;
}

static bool slp_mem_range_no_write_alias(const SlpCtx *ctx, uint32_t min_p, uint32_t max_p,
                                         const PirOperand *ptrs, const uint32_t *lane_pos,
                                         uint32_t vf, uint32_t eb) {
    const PirBlock *blk = &ctx->fn->blocks.data[ctx->bid];
    for (uint32_t p = min_p; p <= max_p; ++p) {
        bool is_self = false;
        for (uint32_t s = 0u; s < vf; ++s) {
            if (lane_pos[s] == p) { is_self = true; break; }
        }
        if (is_self) continue;
        const PirInst *ins = &ctx->fn->insts.data[blk->insts.data[p]];
        uint32_t eff = pir_inst_effects(ctx->mod, ctx->fn, ins);
        if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
            return false;
        }
        if ((eff & PIR_EFF_MAY_WRITE_MEM) != 0u) {
            if (ins->op != PIR_OP_STORE || ins->operand_count < 2u) return false;
            uint32_t ssz = pir_type_bits(ins->ty, ctx->target->ptr_bytes) / 8u;
            if (ssz == 0u) ssz = 8u;
            /* If this store is one of the seed stores being sunk to root_pos (>= max_p),
             * it only conflicts with lanes that originally executed AFTER p. */
            bool is_sunk_seed_store = ctx->pos_replaced[p];
            for (uint32_t k = 0u; k < vf; ++k) {
                if (is_sunk_seed_store && lane_pos[k] < p) continue;
                if (pir_alias_query_mod(ctx->mod, ctx->fn, ins->operands[1], ssz,
                                        ptrs[k], eb, ctx->target->ptr_bytes) != PIR_ALIAS_NO) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool slp_mem_range_no_rw_alias(const SlpCtx *ctx, uint32_t min_p, uint32_t max_p,
                                      PirOperand store_ptr, uint32_t eb,
                                      const uint32_t *self_pos, uint32_t nself) {
    const PirBlock *blk = &ctx->fn->blocks.data[ctx->bid];
    for (uint32_t p = min_p; p <= max_p; ++p) {
        bool is_self = false;
        for (uint32_t s = 0u; s < nself; ++s) {
            if (self_pos[s] == p) { is_self = true; break; }
        }
        if (is_self) continue;
        const PirInst *ins = &ctx->fn->insts.data[blk->insts.data[p]];
        uint32_t eff = pir_inst_effects(ctx->mod, ctx->fn, ins);
        if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
            return false;
        }
        if ((eff & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
            PirOperand mp;
            uint32_t msz = 0u;
            if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u) {
                mp  = ins->operands[0];
                msz = pir_type_bits(ins->ty, ctx->target->ptr_bytes) / 8u;
            } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
                mp  = ins->operands[1];
                msz = pir_type_bits(ins->ty, ctx->target->ptr_bytes) / 8u;
            } else {
                return false;
            }
            if (msz == 0u) msz = 8u;
            if (pir_alias_query_mod(ctx->mod, ctx->fn, mp, msz,
                                    store_ptr, eb, ctx->target->ptr_bytes) != PIR_ALIAS_NO) {
                return false;
            }
        }
    }
    return true;
}

static int32_t slp_find_existing_node(const SlpCtx *ctx, const PirOperand *ops,
                                      uint32_t vf, PirType scalar_ty, bool is_mask) {
    for (uint32_t i = 0u; i < ctx->nnodes; ++i) {
        const SlpNode *n = &ctx->nodes[i];
        if (n->building) continue;
        if (n->vf != vf || n->is_mask != is_mask) continue;
        if (!is_mask && !pir_type_eq(n->scalar_ty, scalar_ty)) continue;
        bool eq = true;
        for (uint32_t k = 0u; k < vf; ++k) {
            if (!pir_operand_eq_exact(n->lanes[k], ops[k])) { eq = false; break; }
        }
        if (eq) return (int32_t)i;
    }
    return -1;
}

static bool slp_node_has_insts(SlpNodeKind k) {
    return k == SLP_NODE_LOAD || k == SLP_NODE_OP || k == SLP_NODE_ALTOP;
}

/* Check if all `vf` lanes in `ops` already exist as lanes of a previously built
 * vector node (in any order or with duplication, e.g. [b.i, b.r] or [a.r, a.r]). */
static int32_t slp_find_perm_node(SlpCtx *ctx, const PirOperand *ops, uint32_t vf,
                                  PirType scalar_ty, PirType vty, bool is_mask) {
    if (is_mask || ctx->nnodes >= SLP_MAX_NODES) return -1;
    for (uint32_t i = 0u; i < ctx->nnodes; ++i) {
        const SlpNode *src = &ctx->nodes[i];
        if (src->building) continue;
        if (src->vf != vf || src->is_mask || !pir_type_eq(src->vec_ty, vty)) continue;
        if (src->kind != SLP_NODE_LOAD && src->kind != SLP_NODE_OP &&
            src->kind != SLP_NODE_ALTOP && src->kind != SLP_NODE_PARTIAL_FNEG) {
            continue;
        }
        uint8_t perm[SLP_MAX_VF];
        bool ok = true;
        for (uint32_t k = 0u; k < vf; ++k) {
            bool found = false;
            for (uint32_t m = 0u; m < vf; ++m) {
                if (pir_operand_eq_exact(ops[k], src->lanes[m])) {
                    perm[k] = (uint8_t)m;
                    found = true;
                    break;
                }
            }
            if (!found) { ok = false; break; }
        }
        if (ok) {
            uint32_t nid = ctx->nnodes++;
            SlpNode *n = &ctx->nodes[nid];
            memset(n, 0, sizeof(*n));
            n->kind        = SLP_NODE_SHUF;
            n->is_mask     = false;
            n->scalar_ty   = scalar_ty;
            n->vec_ty      = vty;
            n->res_vec_ty  = vty;
            n->op          = PIR_OP_SHUFFLE;
            n->vf          = vf;
            n->op_count    = 1u;
            n->children[0] = (int32_t)i;
            n->children[1] = n->children[2] = -1;
            for (uint32_t k = 0u; k < vf; ++k) {
                n->lanes[k]     = ops[k];
                n->lane_mask[k] = perm[k];
            }
            return (int32_t)nid;
        }
    }
    return -1;
}

static void slp_rollback_nodes(SlpCtx *ctx, uint32_t saved_nnodes) {
    for (uint32_t r = saved_nnodes; r < ctx->nnodes; ++r) {
        if (slp_node_has_insts(ctx->nodes[r].kind)) {
            for (uint32_t k = 0u; k < ctx->nodes[r].vf; ++k) {
                ctx->pos_in_tree[ctx->nodes[r].pos[k]] = false;
            }
        } else if (ctx->nodes[r].kind == SLP_NODE_PARTIAL_FNEG) {
            for (uint32_t k = 0u; k < ctx->nodes[r].vf; ++k) {
                if (ctx->nodes[r].lane_mask[k]) {
                    ctx->pos_in_tree[ctx->nodes[r].pos[k]] = false;
                }
            }
        }
    }
    ctx->nnodes = saved_nnodes;
}

static int32_t slp_build_node(SlpCtx *ctx, const PirOperand *ops, uint32_t vf,
                              uint32_t eb, PirType scalar_ty, PirVecType vt,
                              bool is_mask, uint32_t depth) {
    int32_t existing = slp_find_existing_node(ctx, ops, vf, scalar_ty, is_mask);
    if (existing >= 0) return existing;
    if (ctx->nnodes >= SLP_MAX_NODES) return -1;

    PirType vty = pir_type_vec(vt);

    /* 0. Permutation/broadcast of an already-built vector node (e.g. [b.i, b.r] or [a.r, a.r]). */
    int32_t perm_id = slp_find_perm_node(ctx, ops, vf, scalar_ty, vty, is_mask);
    if (perm_id >= 0) return perm_id;

    /* 1. All identical -> SPLAT (not valid for i8 mask ops unless we splat scalar). */
    bool all_same = !is_mask;
    for (uint32_t k = 1u; k < vf && all_same; ++k) {
        if (!pir_operand_eq_exact(ops[0], ops[k])) all_same = false;
    }
    if (all_same) {
        uint32_t nid = ctx->nnodes++;
        SlpNode *n = &ctx->nodes[nid];
        memset(n, 0, sizeof(*n));
        n->kind       = SLP_NODE_SPLAT;
        n->is_mask    = false;
        n->scalar_ty  = scalar_ty;
        n->vec_ty     = vty;
        n->res_vec_ty = vty;
        n->vf         = vf;
        for (uint32_t k = 0u; k < vf; ++k) n->lanes[k] = ops[k];
        n->children[0] = n->children[1] = n->children[2] = -1;
        return (int32_t)nid;
    }

    /* Check if all lanes are distinct values defined in this block. */
    bool all_local_insts = (depth < SLP_MAX_DEPTH);
    PirInstId lane_iids[SLP_MAX_VF] = { 0 };
    uint32_t  lane_pos[SLP_MAX_VF] = { 0 };
    for (uint32_t k = 0u; k < vf && all_local_insts; ++k) {
        if (ops[k].kind != PIR_OPER_VAL || ops[k].u.val >= ctx->nvals) {
            all_local_insts = false;
            break;
        }
        int32_t dp = ctx->val_def_pos[ops[k].u.val];
        if (dp < 0 || ctx->pos_in_tree[dp]) {
            all_local_insts = false;
            break;
        }
        for (uint32_t p = 0u; p < k; ++p) {
            if (lane_pos[p] == (uint32_t)dp) { all_local_insts = false; break; }
        }
        if (!all_local_insts) break;
        lane_pos[k]  = (uint32_t)dp;
        lane_iids[k] = ctx->fn->blocks.data[ctx->bid].insts.data[dp];
    }

    /* 2. Contiguous loads (in-order or permuted) -> VEC_LOAD [+ SHUF]. */
    if (all_local_insts && !is_mask) {
        bool all_ld = true;
        SlpAddr addrs[SLP_MAX_VF];
        PirOperand ptrs[SLP_MAX_VF];
        uint32_t min_p = lane_pos[0], max_p = lane_pos[0];
        uint32_t min_al = eb;
        int64_t  min_off = 0;
        for (uint32_t k = 0u; k < vf; ++k) {
            const PirInst *li = &ctx->fn->insts.data[lane_iids[k]];
            if (li->op != PIR_OP_LOAD || (li->flags & PIR_FLAG_VOLATILE) != 0u ||
                !pir_type_eq(li->ty, scalar_ty) || li->operand_count < 1u) {
                all_ld = false; break;
            }
            ptrs[k] = li->operands[0];
            if (!slp_decompose_addr(ctx->mod, ctx->fn, ptrs[k], &addrs[k])) {
                all_ld = false; break;
            }
            if (k == 0u) {
                min_off = addrs[0].offset;
            } else {
                if (!slp_same_base(&addrs[0], &addrs[k])) { all_ld = false; break; }
                if (addrs[k].offset < min_off) min_off = addrs[k].offset;
            }
            if (lane_pos[k] < min_p) min_p = lane_pos[k];
            if (lane_pos[k] > max_p) max_p = lane_pos[k];
            uint32_t al = pir_clamp_vec_align(li->align, eb);
            if (al < min_al) min_al = al;
        }
        if (all_ld) {
            uint64_t seen_mask = 0u;
            uint64_t full_mask = (UINT64_C(1) << vf) - 1u;
            uint8_t  perm[SLP_MAX_VF];
            uint32_t ord_idx[SLP_MAX_VF];
            bool is_identity = true;
            for (uint32_t k = 0u; k < vf; ++k) {
                uint64_t diff = (uint64_t)addrs[k].offset - (uint64_t)min_off;
                if ((diff % (uint64_t)eb) != 0u) { all_ld = false; break; }
                uint64_t slot = diff / (uint64_t)eb;
                if (slot >= (uint64_t)vf || (seen_mask & (UINT64_C(1) << slot)) != 0u) {
                    all_ld = false; break;
                }
                seen_mask |= (UINT64_C(1) << slot);
                perm[k] = (uint8_t)slot;
                ord_idx[slot] = k;
                if (slot != k) is_identity = false;
            }
            if (all_ld && seen_mask == full_mask &&
                slp_mem_range_no_write_alias(ctx, min_p, max_p, ptrs, lane_pos, vf, eb) &&
                (is_identity || ctx->nnodes + 2u <= SLP_MAX_NODES)) {
                uint32_t ld_nid = ctx->nnodes++;
                SlpNode *n = &ctx->nodes[ld_nid];
                memset(n, 0, sizeof(*n));
                n->kind       = SLP_NODE_LOAD;
                n->is_mask    = false;
                n->scalar_ty  = scalar_ty;
                n->vec_ty     = vty;
                n->res_vec_ty = vty;
                n->op         = PIR_OP_LOAD;
                n->vf         = vf;
                n->load_align = min_al;
                n->children[0] = n->children[1] = n->children[2] = -1;
                for (uint32_t s = 0u; s < vf; ++s) {
                    uint32_t k = ord_idx[s];
                    n->lanes[s] = ops[k];
                    n->insts[s] = lane_iids[k];
                    n->pos[s]   = lane_pos[k];
                    ctx->pos_in_tree[lane_pos[k]] = true;
                }
                if (is_identity) return (int32_t)ld_nid;
                uint32_t sh_nid = ctx->nnodes++;
                SlpNode *sn = &ctx->nodes[sh_nid];
                memset(sn, 0, sizeof(*sn));
                sn->kind        = SLP_NODE_SHUF;
                sn->is_mask     = false;
                sn->scalar_ty   = scalar_ty;
                sn->vec_ty      = vty;
                sn->res_vec_ty  = vty;
                sn->op          = PIR_OP_SHUFFLE;
                sn->vf          = vf;
                sn->op_count    = 1u;
                sn->children[0] = (int32_t)ld_nid;
                sn->children[1] = sn->children[2] = -1;
                for (uint32_t k = 0u; k < vf; ++k) {
                    sn->lanes[k]     = ops[k];
                    sn->lane_mask[k] = perm[k];
                }
                return (int32_t)sh_nid;
            }
        }
    }

    /* 3. Isomorphic pure vectorizable ops -> SLP_OP (including cross-width SELECT cmp masks). */
    if (all_local_insts) {
        const PirInst *i0 = &ctx->fn->insts.data[lane_iids[0]];
        PirType    op_sc_ty = scalar_ty;
        uint32_t   op_eb    = eb;
        PirVecType op_vt    = vt;
        bool       op_ty_ok = true;
        if (is_mask && !pir_type_eq(i0->ty, scalar_ty)) {
            op_sc_ty = i0->ty;
            op_ty_ok = slp_vec_type_for_lane(ctx->target, op_sc_ty, vf, &op_eb, &op_vt);
        }
        bool iso = op_ty_ok &&
                   slp_op_is_legal(ctx->target, i0, op_sc_ty, op_vt, is_mask) &&
                   i0->operand_count >= 1u && i0->operand_count <= 3u;
        uint32_t shared_flags = slp_vec_flags(i0->op, i0->flags);
        for (uint32_t k = 1u; k < vf && iso; ++k) {
            const PirInst *ik = &ctx->fn->insts.data[lane_iids[k]];
            if (ik->op != i0->op || !pir_type_eq(ik->ty, i0->ty) ||
                ik->operand_count != i0->operand_count ||
                !slp_op_is_legal(ctx->target, ik, op_sc_ty, op_vt, is_mask)) {
                iso = false;
                break;
            }
            uint32_t ik_flags = slp_vec_flags(ik->op, ik->flags);
            if ((ik_flags & PIR_FLAG_FAST) != (shared_flags & PIR_FLAG_FAST)) {
                iso = false;
                break;
            }
            shared_flags &= ik_flags;
        }
        /* For shifts, require uniform RHS across all lanes (safe on SSE2 & NEON). */
        if (iso && (i0->op == PIR_OP_SHL || i0->op == PIR_OP_SHR || i0->op == PIR_OP_SAR)) {
            for (uint32_t k = 1u; k < vf; ++k) {
                const PirInst *ik = &ctx->fn->insts.data[lane_iids[k]];
                if (!pir_operand_eq_exact(i0->operands[1], ik->operands[1])) {
                    iso = false;
                    break;
                }
            }
        }
        if (iso) {
            PirType op_vty     = pir_type_vec(op_vt);
            PirType op_res_vty = is_mask ? pir_type_vec(pir_vec_mask_type(op_vt)) : op_vty;
            uint32_t saved_nnodes = ctx->nnodes;
            uint32_t nid = ctx->nnodes++;
            SlpNode *n = &ctx->nodes[nid];
            memset(n, 0, sizeof(*n));
            n->kind       = SLP_NODE_OP;
            n->is_mask    = is_mask;
            n->scalar_ty  = op_sc_ty;
            n->vec_ty     = op_vty;
            n->res_vec_ty = op_res_vty;
            n->op         = i0->op;
            n->flags      = shared_flags;
            n->vf         = vf;
            n->op_count   = i0->operand_count;
            n->children[0] = n->children[1] = n->children[2] = -1;
            for (uint32_t k = 0u; k < vf; ++k) {
                n->lanes[k] = ops[k];
                n->insts[k] = lane_iids[k];
                n->pos[k]   = lane_pos[k];
                ctx->pos_in_tree[lane_pos[k]] = true;
            }

            /* Prepare child operand tuples; align commutative binary operands when helpful. */
            PirOperand child_ops[3][SLP_MAX_VF];
            for (uint32_t oi = 0u; oi < n->op_count; ++oi) {
                for (uint32_t k = 0u; k < vf; ++k) {
                    child_ops[oi][k] = ctx->fn->insts.data[lane_iids[k]].operands[oi];
                }
            }
            if (n->op_count == 2u && slp_is_commutative(n->op, n->flags)) {
                /* If lane 0's rhs matches another lane's lhs (splat candidate), align it. */
                for (uint32_t k = 1u; k < vf; ++k) {
                    if (!pir_operand_eq_exact(child_ops[1][k], child_ops[1][0]) &&
                        pir_operand_eq_exact(child_ops[0][k], child_ops[1][0])) {
                        PirOperand t = child_ops[0][k];
                        child_ops[0][k] = child_ops[1][k];
                        child_ops[1][k] = t;
                    } else if (!pir_operand_eq_exact(child_ops[0][k], child_ops[0][0]) &&
                               pir_operand_eq_exact(child_ops[1][k], child_ops[0][0])) {
                        PirOperand t = child_ops[0][k];
                        child_ops[0][k] = child_ops[1][k];
                        child_ops[1][k] = t;
                    }
                }
            }

            ctx->nodes[nid].building = true;
            bool ok_children = true;
            for (uint32_t oi = 0u; oi < n->op_count; ++oi) {
                bool child_mask = (n->op == PIR_OP_SELECT && oi == 0u);
                int32_t cid = slp_build_node(ctx, child_ops[oi], vf, op_eb, op_sc_ty, op_vt,
                                             child_mask, depth + 1u);
                if (cid < 0) { ok_children = false; break; }
                ctx->nodes[nid].children[oi] = cid;
            }
            ctx->nodes[nid].building = false;
            if (ok_children) return (int32_t)nid;

            slp_rollback_nodes(ctx, saved_nnodes);
        }
    }

    /* 3a. Isomorphic numeric casts (SEXT/ZEXT/TRUNC/SITOFP/UITOFP/FPEXT/FPTRUNC/FPTOSI[unsafe]/
     *     FPTOUI[unsafe]) -> SLP_OP with a child vector node of the source scalar type (same vf). */
    if (all_local_insts && !is_mask) {
        const PirInst *i0 = &ctx->fn->insts.data[lane_iids[0]];
        uint32_t trap_flags = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
        PirOpcode cop = i0->op;
        bool is_cast_op = (cop == PIR_OP_SEXT   || cop == PIR_OP_ZEXT   || cop == PIR_OP_TRUNC   ||
                           cop == PIR_OP_SITOFP || cop == PIR_OP_UITOFP ||
                           cop == PIR_OP_FPEXT  || cop == PIR_OP_FPTRUNC ||
                           cop == PIR_OP_FPTOSI || cop == PIR_OP_FPTOUI);
        bool cast_ok = is_cast_op &&
                       i0->operand_count == 1u &&
                       (i0->flags & trap_flags) == 0u &&
                       pir_inst_result_count(i0) == 1u &&
                       pir_type_eq(i0->ty, scalar_ty);
        uint32_t cast_flags = PIR_FLAG_NONE;
        PirType src_ty = cast_ok ? slp_operand_type(ctx->fn, i0->operands[0])
                                 : pir_type_scalar(PIR_SCALAR_VOID);
        uint32_t src_eb = 0u;
        PirVecType src_vt = PIR_VEC_NONE;
        if (cast_ok) {
            if (src_ty.kind != PIR_TYPE_SCALAR ||
                !slp_vec_type_for_lane(ctx->target, src_ty, vf, &src_eb, &src_vt)) {
                cast_ok = false;
            } else {
                uint32_t sb = pir_scalar_bits(src_ty.u.scalar, 8u);
                uint32_t db = pir_scalar_bits(scalar_ty.u.scalar, 8u);
                if (cop == PIR_OP_SEXT || cop == PIR_OP_ZEXT || cop == PIR_OP_TRUNC) {
                    bool dir_ok = (cop == PIR_OP_TRUNC) ? (db < sb) : (db > sb);
                    if (!pir_type_is_int(src_ty) || !pir_type_is_int(scalar_ty) || !dir_ok) {
                        cast_ok = false;
                    }
                } else if (cop == PIR_OP_SITOFP || cop == PIR_OP_UITOFP) {
                    bool w_ok = (sb == db && (db == 32u || db == 64u)) ||
                                (db == 32u && (sb == 8u || sb == 16u) &&
                                 slp_vec_type_for_lane(ctx->target, pir_type_scalar(PIR_SCALAR_I32),
                                                       vf, NULL, NULL));
                    if (!pir_type_is_int(src_ty) || !pir_type_is_float(scalar_ty) || !w_ok) {
                        cast_ok = false;
                    }
                } else if (cop == PIR_OP_FPEXT || cop == PIR_OP_FPTRUNC) {
                    bool fp_ok = (cop == PIR_OP_FPEXT)
                               ? (src_ty.u.scalar == PIR_SCALAR_F32 && scalar_ty.u.scalar == PIR_SCALAR_F64)
                               : (src_ty.u.scalar == PIR_SCALAR_F64 && scalar_ty.u.scalar == PIR_SCALAR_F32);
                    if (!fp_ok) cast_ok = false;
                } else { /* PIR_OP_FPTOSI / PIR_OP_FPTOUI */
                    if (!pir_type_is_float(src_ty) || !pir_type_is_int(scalar_ty) ||
                        sb != db || (db != 32u && db != 64u) ||
                        (i0->flags & PIR_FLAG_UNSAFE) == 0u) {
                        cast_ok = false;
                    } else {
                        cast_flags = PIR_FLAG_UNSAFE;
                    }
                }
            }
        }
        for (uint32_t k = 1u; k < vf && cast_ok; ++k) {
            const PirInst *ik = &ctx->fn->insts.data[lane_iids[k]];
            if (ik->op != cop || ik->operand_count != 1u ||
                (ik->flags & trap_flags) != 0u ||
                (cast_flags != PIR_FLAG_NONE && (ik->flags & cast_flags) != cast_flags) ||
                pir_inst_result_count(ik) != 1u ||
                !pir_type_eq(ik->ty, scalar_ty) ||
                !pir_type_eq(slp_operand_type(ctx->fn, ik->operands[0]), src_ty)) {
                cast_ok = false;
            }
        }
        if (cast_ok) {
            uint32_t saved_nnodes = ctx->nnodes;
            uint32_t nid = ctx->nnodes++;
            SlpNode *n = &ctx->nodes[nid];
            memset(n, 0, sizeof(*n));
            n->kind       = SLP_NODE_OP;
            n->is_mask    = false;
            n->scalar_ty  = scalar_ty;
            n->vec_ty     = vty;
            n->res_vec_ty = vty;
            n->op         = cop;
            n->flags      = cast_flags;
            n->vf         = vf;
            n->op_count   = 1u;
            n->children[0] = n->children[1] = n->children[2] = -1;
            PirOperand child_ops[SLP_MAX_VF];
            for (uint32_t k = 0u; k < vf; ++k) {
                n->lanes[k]  = ops[k];
                n->insts[k]  = lane_iids[k];
                n->pos[k]    = lane_pos[k];
                child_ops[k] = ctx->fn->insts.data[lane_iids[k]].operands[0];
                ctx->pos_in_tree[lane_pos[k]] = true;
            }
            ctx->nodes[nid].building = true;
            int32_t cid = slp_build_node(ctx, child_ops, vf, src_eb, src_ty, src_vt,
                                         false, depth + 1u);
            ctx->nodes[nid].building = false;
            if (cid >= 0) {
                ctx->nodes[nid].children[0] = cid;
                return (int32_t)nid;
            }
            slp_rollback_nodes(ctx, saved_nnodes);
        }
    }

    /* 3b. Alternating FP fadd/fsub or integer add/sub lanes (butterflies, IDCT/DCT) -> ALTOP. */
    if (all_local_insts && !is_mask && (pir_type_is_float(scalar_ty) || pir_type_is_int(scalar_ty))) {
        const PirInst *i0 = &ctx->fn->insts.data[lane_iids[0]];
        bool is_fp = pir_type_is_float(scalar_ty);
        PirOpcode add_op = is_fp ? PIR_OP_FADD : PIR_OP_ADD;
        PirOpcode sub_op = is_fp ? PIR_OP_FSUB : PIR_OP_SUB;
        uint32_t trap_flags = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
        bool alt_ok = (i0->op == add_op || i0->op == sub_op) &&
                      (i0->flags & trap_flags) == 0u &&
                      i0->operand_count == 2u && pir_type_eq(i0->ty, scalar_ty);
        uint32_t shared_flags = slp_vec_flags(i0->op, i0->flags);
        uint32_t n_add = 0u, n_sub = 0u;
        uint8_t  sub_mask[SLP_MAX_VF] = { 0 };
        for (uint32_t k = 0u; k < vf && alt_ok; ++k) {
            const PirInst *ik = &ctx->fn->insts.data[lane_iids[k]];
            if ((ik->op != add_op && ik->op != sub_op) ||
                (ik->flags & trap_flags) != 0u ||
                ik->operand_count != 2u || !pir_type_eq(ik->ty, scalar_ty)) {
                alt_ok = false;
                break;
            }
            uint32_t ik_flags = slp_vec_flags(ik->op, ik->flags);
            if ((ik_flags & PIR_FLAG_FAST) != (shared_flags & PIR_FLAG_FAST)) {
                alt_ok = false;
                break;
            }
            shared_flags &= ik_flags;
            if (ik->op == sub_op) { sub_mask[k] = 1u; n_sub++; }
            else                  { sub_mask[k] = 0u; n_add++; }
        }
        if (alt_ok && n_add > 0u && n_sub > 0u) {
            uint32_t saved_nnodes = ctx->nnodes;
            uint32_t nid = ctx->nnodes++;
            SlpNode *n = &ctx->nodes[nid];
            memset(n, 0, sizeof(*n));
            n->kind       = SLP_NODE_ALTOP;
            n->is_mask    = false;
            n->scalar_ty  = scalar_ty;
            n->vec_ty     = vty;
            n->res_vec_ty = vty;
            n->op         = add_op;
            n->flags      = shared_flags;
            n->vf         = vf;
            n->op_count   = 2u;
            n->children[0] = n->children[1] = n->children[2] = -1;
            PirOperand child_ops[2][SLP_MAX_VF];
            for (uint32_t k = 0u; k < vf; ++k) {
                n->lanes[k]     = ops[k];
                n->insts[k]     = lane_iids[k];
                n->pos[k]       = lane_pos[k];
                n->lane_mask[k] = sub_mask[k];
                ctx->pos_in_tree[lane_pos[k]] = true;
                child_ops[0][k] = ctx->fn->insts.data[lane_iids[k]].operands[0];
                child_ops[1][k] = ctx->fn->insts.data[lane_iids[k]].operands[1];
            }
            ctx->nodes[nid].building = true;
            int32_t c0 = slp_build_node(ctx, child_ops[0], vf, eb, scalar_ty, vt, false, depth + 1u);
            int32_t c1 = (c0 >= 0) ? slp_build_node(ctx, child_ops[1], vf, eb, scalar_ty, vt, false, depth + 1u) : -1;
            ctx->nodes[nid].building = false;
            if (c0 >= 0 && c1 >= 0) {
                ctx->nodes[nid].children[0] = c0;
                ctx->nodes[nid].children[1] = c1;
                return (int32_t)nid;
            }
            slp_rollback_nodes(ctx, saved_nnodes);
        }
    }

    /* 3c. Partial fneg lanes (e.g. [fneg(a.i*b.i), a.i*b.r] feeding complex fma) -> PARTIAL_FNEG. */
    if (!is_mask && pir_type_is_float(scalar_ty) && depth < SLP_MAX_DEPTH) {
        uint8_t    neg_mask[SLP_MAX_VF] = { 0 };
        PirInstId  neg_iids[SLP_MAX_VF] = { 0 };
        uint32_t   neg_pos[SLP_MAX_VF]  = { 0 };
        PirOperand inner_ops[SLP_MAX_VF];
        uint32_t   n_neg = 0u;
        bool       dup_neg = false;
        for (uint32_t k = 0u; k < vf; ++k) {
            inner_ops[k] = ops[k];
            if (ops[k].kind == PIR_OPER_VAL && ops[k].u.val < ctx->nvals) {
                int32_t dp = ctx->val_def_pos[ops[k].u.val];
                if (dp >= 0 && !ctx->pos_in_tree[dp]) {
                    PirInstId iid = ctx->fn->blocks.data[ctx->bid].insts.data[dp];
                    const PirInst *ins = &ctx->fn->insts.data[iid];
                    if (ins->op == PIR_OP_FNEG && ins->operand_count == 1u &&
                        pir_type_eq(ins->ty, scalar_ty)) {
                        for (uint32_t p = 0u; p < k; ++p) {
                            if (neg_mask[p] && neg_pos[p] == (uint32_t)dp) dup_neg = true;
                        }
                        neg_mask[k]  = 1u;
                        neg_iids[k]  = iid;
                        neg_pos[k]   = (uint32_t)dp;
                        inner_ops[k] = ins->operands[0];
                        n_neg++;
                    }
                }
            }
        }
        if (!dup_neg && n_neg > 0u && n_neg < vf) {
            uint32_t saved_nnodes = ctx->nnodes;
            uint32_t nid = ctx->nnodes++;
            SlpNode *n = &ctx->nodes[nid];
            memset(n, 0, sizeof(*n));
            n->kind       = SLP_NODE_PARTIAL_FNEG;
            n->is_mask    = false;
            n->scalar_ty  = scalar_ty;
            n->vec_ty     = vty;
            n->res_vec_ty = vty;
            n->op         = PIR_OP_FNEG;
            n->vf         = vf;
            n->op_count   = 1u;
            n->children[0] = n->children[1] = n->children[2] = -1;
            for (uint32_t k = 0u; k < vf; ++k) {
                n->lanes[k]     = ops[k];
                n->lane_mask[k] = neg_mask[k];
                if (neg_mask[k]) {
                    n->insts[k] = neg_iids[k];
                    n->pos[k]   = neg_pos[k];
                    ctx->pos_in_tree[neg_pos[k]] = true;
                }
            }
            ctx->nodes[nid].building = true;
            int32_t cid = slp_build_node(ctx, inner_ops, vf, eb, scalar_ty, vt, false, depth + 1u);
            ctx->nodes[nid].building = false;
            if (cid >= 0 && ctx->nodes[cid].kind != SLP_NODE_GATHER &&
                ctx->nodes[cid].kind != SLP_NODE_SPLAT) {
                ctx->nodes[nid].children[0] = cid;
                return (int32_t)nid;
            }
            slp_rollback_nodes(ctx, saved_nnodes);
        }
    }

    /* Mask nodes cannot fall back to scalar i8 gather (vector masks have elem_bytes width). */
    if (is_mask) return -1;

    /* 4. Fallback GATHER (build vector from scalar lanes via splat + insert). */
    uint32_t nid = ctx->nnodes++;
    SlpNode *n = &ctx->nodes[nid];
    memset(n, 0, sizeof(*n));
    n->kind       = SLP_NODE_GATHER;
    n->is_mask    = false;
    n->scalar_ty  = scalar_ty;
    n->vec_ty     = vty;
    n->res_vec_ty = vty;
    n->vf         = vf;
    for (uint32_t k = 0u; k < vf; ++k) n->lanes[k] = ops[k];
    n->children[0] = n->children[1] = n->children[2] = -1;
    return (int32_t)nid;
}

static bool slp_dag_dfs_cycle(const SlpCtx *ctx, uint32_t u, uint8_t *color) {
    color[u] = 1u;
    const SlpNode *n = &ctx->nodes[u];
    for (uint32_t oi = 0u; oi < n->op_count; ++oi) {
        int32_t cid = n->children[oi];
        if (cid < 0) continue;
        uint32_t v = (uint32_t)cid;
        if (v >= ctx->nnodes) return true;
        if (color[v] == 1u) return true;
        if (color[v] == 0u && slp_dag_dfs_cycle(ctx, v, color)) return true;
    }
    color[u] = 2u;
    return false;
}

static bool slp_dag_has_cycle(const SlpCtx *ctx) {
    uint8_t color[SLP_MAX_NODES];
    memset(color, 0, ctx->nnodes * sizeof(uint8_t));
    for (uint32_t i = 0u; i < ctx->nnodes; ++i) {
        if (color[i] == 0u && slp_dag_dfs_cycle(ctx, i, color)) return true;
    }
    return false;
}

static bool slp_compute_schedule_and_cost(SlpCtx *ctx, const int32_t *root_ids, uint32_t nroots,
                                          uint32_t root_pos,
                                          uint32_t seed_scalar_cost, uint32_t seed_vec_cost,
                                          bool is_int_red, bool *lane_ext_out) {
    if (slp_dag_has_cycle(ctx)) return false;
    /* Compute bottom-up emit_pos for every node (fixpoint handles shared DAG nodes). */
    for (uint32_t i = 0u; i < ctx->nnodes; ++i) {
        SlpNode *n = &ctx->nodes[i];
        uint32_t ep = 0u;
        if (n->kind == SLP_NODE_LOAD) {
            uint32_t min_p = n->pos[0];
            for (uint32_t k = 1u; k < n->vf; ++k) {
                if (n->pos[k] < min_p) min_p = n->pos[k];
            }
            ep = min_p;
            const PirInst *ld0 = &ctx->fn->insts.data[n->insts[0]];
            if (ld0->operand_count >= 1u && ld0->operands[0].kind == PIR_OPER_VAL &&
                ld0->operands[0].u.val < ctx->nvals) {
                int32_t pdp = ctx->val_def_pos[ld0->operands[0].u.val];
                if (pdp >= 0 && (uint32_t)pdp > ep) ep = (uint32_t)pdp;
            }
        } else if (slp_node_has_insts(n->kind)) {
            for (uint32_t k = 0u; k < n->vf; ++k) {
                if (n->pos[k] > ep) ep = n->pos[k];
            }
        } else if (n->kind == SLP_NODE_PARTIAL_FNEG) {
            for (uint32_t k = 0u; k < n->vf; ++k) {
                if (n->lane_mask[k] && n->pos[k] > ep) ep = n->pos[k];
            }
        } else if (n->kind == SLP_NODE_SHUF) {
            ep = 0u; /* derived from child emit_pos in fixpoint loop */
        } else {
            for (uint32_t k = 0u; k < n->vf; ++k) {
                if (n->lanes[k].kind == PIR_OPER_VAL && n->lanes[k].u.val < ctx->nvals) {
                    int32_t dp = ctx->val_def_pos[n->lanes[k].u.val];
                    if (dp >= 0 && (uint32_t)dp > ep) ep = (uint32_t)dp;
                }
            }
        }
        n->emit_pos = ep;
    }
    for (uint32_t pass = 0u; pass < ctx->nnodes; ++pass) {
        bool changed = false;
        for (uint32_t i = 0u; i < ctx->nnodes; ++i) {
            SlpNode *n = &ctx->nodes[i];
            for (uint32_t oi = 0u; oi < n->op_count; ++oi) {
                int32_t cid = n->children[oi];
                if (cid >= 0 && ctx->nodes[cid].emit_pos > n->emit_pos) {
                    n->emit_pos = ctx->nodes[cid].emit_pos;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }
    for (uint32_t r = 0u; r < nroots; ++r) {
        if (ctx->nodes[root_ids[r]].emit_pos > root_pos) return false;
    }

    /* Count internal uses of each tree-defined scalar value to detect external uses. */
    const PirBlock *blk = &ctx->fn->blocks.data[ctx->bid];
    const PirInst *blk_term = (ctx->ninst > 0u)
                              ? &ctx->fn->insts.data[blk->insts.data[ctx->ninst - 1u]]
                              : NULL;
    uint32_t sc_cost = seed_scalar_cost;
    uint32_t vc_cost = seed_vec_cost;
    uint32_t vec_work_nodes = 0u;
    bool     has_int_gather = false;
    uint32_t int_gather_val_lanes = 0u;
    uint32_t n_int_ext      = 0u;
    bool     has_v2f32      = false;

    for (uint32_t i = 0u; i < ctx->nnodes; ++i) {
        const SlpNode *n = &ctx->nodes[i];
        bool is_v2f32 = (n->vf == 2u && n->scalar_ty.kind == PIR_TYPE_SCALAR &&
                         n->scalar_ty.u.scalar == PIR_SCALAR_F32);
        if (is_v2f32) has_v2f32 = true;
        if (n->kind == SLP_NODE_SPLAT) {
            /* Runtime integer splat crosses GP->SIMD domain; immediates/floats cost 1. */
            vc_cost += (pir_type_is_int(n->scalar_ty) && n->lanes[0].kind == PIR_OPER_VAL) ? 2u : 1u;
        } else if (n->kind == SLP_NODE_GATHER) {
            if (pir_type_is_int(n->scalar_ty)) {
                /* Each gathered runtime GP scalar lane needs a scalar producer + cross-domain
                 * GP->SIMD dup/insert (~2 cycles/lane on ARM64 & x86-64); immediates cost 1. */
                uint32_t gcost = 0u;
                uint32_t gvals = 0u;
                for (uint32_t k = 0u; k < n->vf; ++k) {
                    if (n->lanes[k].kind == PIR_OPER_VAL) {
                        gcost += 2u;
                        gvals++;
                    } else {
                        gcost += 1u;
                    }
                }
                vc_cost += gcost;
                if (gvals > 0u) {
                    has_int_gather = true;
                    int_gather_val_lanes += gvals;
                }
            } else if (is_v2f32) {
                /* 64-bit v2f32 packing from 2 non-contiguous scalar floats rarely beats
                 * 2-wide superscalar FP execution; price gather accurately at 4. */
                vc_cost += 4u;
            } else {
                vc_cost += n->vf + 1u;
            }
        } else if (n->kind == SLP_NODE_LOAD) {
            sc_cost += n->vf;
            vc_cost += 1u;
            vec_work_nodes++;
        } else if (n->kind == SLP_NODE_OP) {
            if (n->op == PIR_OP_SEXT || n->op == PIR_OP_ZEXT || n->op == PIR_OP_TRUNC) {
                const SlpNode *cn = &ctx->nodes[n->children[0]];
                uint32_t sb = pir_scalar_bits(cn->scalar_ty.u.scalar, 8u);
                uint32_t db = pir_scalar_bits(n->scalar_ty.u.scalar, 8u);
                uint32_t ratio = (db > sb) ? (db / sb) : (sb / db);
                uint32_t steps = (ratio >= 8u) ? 3u : (ratio >= 4u) ? 2u : 1u;
                /* On ARM64/x86-64, scalar sext/zext of gathered scalar loads folds into
                 * ldrsh/ldrh/movsx/movzx for free; avoid crediting phantom scalar ext savings. */
                bool fused_scalar_load_ext = false;
                if ((n->op == PIR_OP_SEXT || n->op == PIR_OP_ZEXT) &&
                    cn->kind == SLP_NODE_GATHER) {
                    uint32_t n_ld = 0u;
                    for (uint32_t k = 0u; k < cn->vf; ++k) {
                        if (cn->lanes[k].kind == PIR_OPER_VAL && cn->lanes[k].u.val < ctx->nvals) {
                            int32_t ldp = ctx->val_def_pos[cn->lanes[k].u.val];
                            if (ldp >= 0 &&
                                ctx->fn->insts.data[blk->insts.data[ldp]].op == PIR_OP_LOAD) {
                                n_ld++;
                            }
                        }
                    }
                    if (n_ld * 2u >= cn->vf) fused_scalar_load_ext = true;
                }
                if (!fused_scalar_load_ext) sc_cost += n->vf;
                vc_cost += steps;
                vec_work_nodes++;
            } else if (n->op == PIR_OP_SITOFP || n->op == PIR_OP_UITOFP) {
                uint32_t sb = pir_scalar_bits(ctx->nodes[n->children[0]].scalar_ty.u.scalar, 8u);
                uint32_t db = pir_scalar_bits(n->scalar_ty.u.scalar, 8u);
                uint32_t ext_steps = (sb < db) ? ((db / sb >= 4u) ? 2u : 1u) : 0u;
                sc_cost += n->vf;
                vc_cost += 1u + ext_steps;
                vec_work_nodes++;
            } else {
                uint32_t w = (n->op == PIR_OP_FDIV || n->op == PIR_OP_FMA) ? 2u : 1u;
                uint32_t mask_cast = 0u;
                if (n->op == PIR_OP_SELECT && n->children[0] >= 0) {
                    PirVecType c_mvt = ctx->nodes[n->children[0]].res_vec_ty.u.vec;
                    PirVecType w_mvt = pir_vec_mask_type(n->vec_ty.u.vec);
                    if (c_mvt != w_mvt) {
                        uint32_t cb = pir_scalar_bits(pir_vec_elem_scalar(c_mvt), 8u);
                        uint32_t wb = pir_scalar_bits(pir_vec_elem_scalar(w_mvt), 8u);
                        uint32_t ratio = (cb > wb) ? (cb / wb) : (wb / cb);
                        mask_cast = (ratio >= 8u) ? 3u : (ratio >= 4u) ? 2u : 1u;
                    }
                }
                sc_cost += n->vf * w;
                vc_cost += w + mask_cast;
                vec_work_nodes++;
            }
        } else if (n->kind == SLP_NODE_ALTOP) {
            sc_cost += n->vf;
            vc_cost += is_v2f32 ? 4u : (pir_type_is_float(n->scalar_ty) ? 2u : 3u);
            vec_work_nodes++;
        } else if (n->kind == SLP_NODE_PARTIAL_FNEG) {
            uint32_t nneg = 0u;
            for (uint32_t k = 0u; k < n->vf; ++k) {
                if (n->lane_mask[k]) nneg++;
            }
            sc_cost += nneg;
            vc_cost += is_v2f32 ? 3u : 2u; /* fneg + shuffle */
        } else if (n->kind == SLP_NODE_SHUF) {
            /* Cross-lane 2-element v2f32 shuffles add serial latency vs scalar FMA. */
            vc_cost += is_v2f32 ? 2u : 1u;
        }

        if (n->kind == SLP_NODE_SPLAT || n->kind == SLP_NODE_GATHER) {
            for (uint32_t k = 0u; k < n->vf; ++k) {
                if (n->lanes[k].kind == PIR_OPER_VAL && n->lanes[k].u.val < ctx->nvals) {
                    int32_t dp = ctx->val_def_pos[n->lanes[k].u.val];
                    if (dp >= 0 && (ctx->pos_in_tree[dp] || ctx->pos_replaced[dp])) {
                        return false;
                    }
                }
            }
            continue;
        }
        if (!slp_node_has_insts(n->kind) && n->kind != SLP_NODE_PARTIAL_FNEG) continue;
        for (uint32_t k = 0u; k < n->vf; ++k) {
            if (n->kind == SLP_NODE_PARTIAL_FNEG && !n->lane_mask[k]) continue;
            PirValueId lv = ctx->fn->insts.data[n->insts[k]].results[0];
            /* Count how many uses of lv are inside replaced/in-tree instructions. */
            uint32_t in_uses = 0u;
            for (uint32_t p = n->pos[k] + 1u; p < ctx->ninst; ++p) {
                const PirInst *u = &ctx->fn->insts.data[blk->insts.data[p]];
                if (pir_inst_is_dbg(u)) continue;
                uint32_t ucnt = 0u;
                for (uint32_t oi = 0u; oi < u->operand_count; ++oi) {
                    if (u->operands[oi].kind == PIR_OPER_VAL && u->operands[oi].u.val == lv) {
                        ucnt++;
                    }
                }
                if (ucnt > 0u) {
                    if (ctx->pos_in_tree[p] || ctx->pos_replaced[p]) {
                        in_uses += ucnt;
                    } else {
                        /* External in-block use MUST occur strictly after n->emit_pos! */
                        if (p <= n->emit_pos) return false;
                    }
                }
            }
            if (lv < ctx->nvals && ctx->use_cnt[lv] > in_uses) {
                if (n->is_mask) return false; /* Never extract vector mask back to i8. */
                lane_ext_out[i * SLP_MAX_VF + k] = true;
                if (pir_type_is_int(n->scalar_ty)) {
                    /* Integer vector->GP lane extract crosses SIMD->GP domain; penalize
                     * further when feeding a branch-target PHI (e.g. loop-carried recurrence). */
                    uint32_t ext_cost = 2u;
                    if (blk_term && (blk_term->op == PIR_OP_JMP || blk_term->op == PIR_OP_BR)) {
                        uint32_t nt = (blk_term->op == PIR_OP_BR) ? 2u : 1u;
                        for (uint32_t ti = 0u; ti < nt; ++ti) {
                            for (uint32_t ai = 0u; ai < blk_term->targets[ti].arg_count; ++ai) {
                                if (blk_term->targets[ti].args[ai].kind == PIR_OPER_VAL &&
                                    blk_term->targets[ti].args[ai].u.val == lv) {
                                    ext_cost = 3u;
                                    break;
                                }
                            }
                            if (ext_cost == 3u) break;
                        }
                    }
                    vc_cost += ext_cost;
                    n_int_ext++;
                } else {
                    vc_cost += is_v2f32 ? 2u : 1u;
                }
            }
        }
    }

    /* Penalize scalar->SIMD->scalar integer round-trips (gather + extract or horizontal reduce):
     * cross-domain gather serialization + horizontal addv/umov overhead (~3 cycles + 1/lane). */
    if (has_int_gather && (n_int_ext > 0u || is_int_red)) {
        vc_cost += 3u + int_gather_val_lanes;
    }

    uint32_t min_gain = has_v2f32 ? 2u : 1u;
    return vec_work_nodes >= 1u && vc_cost + min_gain <= sc_cost;
}

static PirValueId slp_emit_vec_int_cast_chain(SlpCtx *ctx, PirInstIdVec *out, PirOpcode op,
                                              PirValueId cur_v, PirType cur_vty,
                                              PirScalarType cur_sc, PirScalarType dst_sc,
                                              PirType dst_vty, uint32_t vf,
                                              uint32_t sline, uint32_t sloc) {
    while (cur_sc != dst_sc) {
        PirScalarType next_sc;
        if (op == PIR_OP_TRUNC) {
            next_sc = (cur_sc == PIR_SCALAR_I64) ? PIR_SCALAR_I32
                    : (cur_sc == PIR_SCALAR_I32) ? PIR_SCALAR_I16 : PIR_SCALAR_I8;
        } else {
            next_sc = (cur_sc == PIR_SCALAR_I8)  ? PIR_SCALAR_I16
                    : (cur_sc == PIR_SCALAR_I16) ? PIR_SCALAR_I32 : PIR_SCALAR_I64;
        }
        PirVecType next_vt = PIR_VEC_NONE;
        PirType next_vty = dst_vty;
        if (next_sc != dst_sc &&
            slp_vec_type_for_lane(ctx->target, pir_type_scalar(next_sc), vf, NULL, &next_vt)) {
            next_vty = pir_type_vec(next_vt);
        } else {
            next_sc  = dst_sc;
            next_vty = dst_vty;
        }
        PirValueId nv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_cv", next_vty,
                                       ctx->bid, PIR_INVALID_ID, 0u);
        PirInst cv = pir_make_inst(op, next_vty, sline, sloc);
        cv.operand_count = 1u;
        cv.operands      = pir_alloc_ops(ctx->mod, 1u);
        cv.operands[0]   = pir_op_val(cur_v, cur_vty);
        cv.results[0]    = nv;
        pir_fn_append_inst(ctx->fn, out, cv);
        cur_v   = nv;
        cur_vty = next_vty;
        cur_sc  = next_sc;
    }
    return cur_v;
}

static PirValueId slp_emit_node_rec(SlpCtx *ctx, int32_t nid, PirInstIdVec *out,
                                    const bool *lane_ext, PirValueId *val_remap,
                                    uint32_t sline, uint32_t sloc) {
    SlpNode *n = &ctx->nodes[nid];
    if (n->emitted) return n->vec_val;

    PirValueId cvals[3] = { PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID };
    for (uint32_t oi = 0u; oi < n->op_count; ++oi) {
        if (n->children[oi] >= 0) {
            cvals[oi] = slp_emit_node_rec(ctx, n->children[oi], out, lane_ext, val_remap, sline, sloc);
        }
    }

    PirValueId vv = PIR_INVALID_ID;
    if (n->kind == SLP_NODE_SPLAT) {
        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_sp", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst sp = pir_make_inst(PIR_OP_SPLAT, n->vec_ty, sline, sloc);
        sp.operand_count = 1u;
        sp.operands      = pir_alloc_ops(ctx->mod, 1u);
        sp.operands[0]   = n->lanes[0];
        sp.results[0]    = vv;
        pir_fn_append_inst(ctx->fn, out, sp);
    } else if (n->kind == SLP_NODE_GATHER) {
        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_g0", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst sp = pir_make_inst(PIR_OP_SPLAT, n->vec_ty, sline, sloc);
        sp.operand_count = 1u;
        sp.operands      = pir_alloc_ops(ctx->mod, 1u);
        sp.operands[0]   = n->lanes[0];
        sp.results[0]    = vv;
        pir_fn_append_inst(ctx->fn, out, sp);
        for (uint32_t k = 1u; k < n->vf; ++k) {
            PirValueId nv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_gi", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
            PirInst ins = pir_make_inst(PIR_OP_INSERT, n->vec_ty, sline, sloc);
            ins.imm_u64       = (uint64_t)k;
            ins.operand_count = 2u;
            ins.operands      = pir_alloc_ops(ctx->mod, 2u);
            ins.operands[0]   = pir_op_val(vv, n->vec_ty);
            ins.operands[1]   = n->lanes[k];
            ins.results[0]    = nv;
            pir_fn_append_inst(ctx->fn, out, ins);
            vv = nv;
        }
    } else if (n->kind == SLP_NODE_LOAD) {
        const PirInst *ld0 = &ctx->fn->insts.data[n->insts[0]];
        PirOperand p0 = ld0->operands[0];
        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_ld", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst vld = pir_make_inst(PIR_OP_LOAD, n->vec_ty, ld0->src_line, ld0->loc_idx);
        vld.align         = n->load_align;
        vld.operand_count = 1u;
        vld.operands      = pir_alloc_ops(ctx->mod, 1u);
        vld.operands[0]   = p0;
        vld.results[0]    = vv;
        pir_fn_append_inst(ctx->fn, out, vld);
    } else if (n->kind == SLP_NODE_SHUF) {
        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_sh", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst sh = pir_make_inst(PIR_OP_SHUFFLE, n->vec_ty, sline, sloc);
        sh.operand_count = 2u;
        sh.operands      = pir_alloc_ops(ctx->mod, 2u);
        sh.operands[0]   = pir_op_val(cvals[0], n->vec_ty);
        sh.operands[1]   = pir_op_val(cvals[0], n->vec_ty);
        sh.shuffle_len   = (uint8_t)n->vf;
        sh.shuffle_mask  = (uint8_t *)pir_arena_alloc(&ctx->mod->arena, n->vf);
        for (uint32_t k = 0u; k < n->vf; ++k) sh.shuffle_mask[k] = n->lane_mask[k];
        sh.results[0]    = vv;
        pir_fn_append_inst(ctx->fn, out, sh);
    } else if (n->kind == SLP_NODE_PARTIAL_FNEG) {
        PirValueId vneg = pir_fn_new_val(ctx->mod, ctx->fn, "slp_ng", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst ng = pir_make_inst(PIR_OP_FNEG, n->vec_ty, sline, sloc);
        ng.operand_count = 1u;
        ng.operands      = pir_alloc_ops(ctx->mod, 1u);
        ng.operands[0]   = pir_op_val(cvals[0], n->vec_ty);
        ng.results[0]    = vneg;
        pir_fn_append_inst(ctx->fn, out, ng);

        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_pn", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst sh = pir_make_inst(PIR_OP_SHUFFLE, n->vec_ty, sline, sloc);
        sh.operand_count = 2u;
        sh.operands      = pir_alloc_ops(ctx->mod, 2u);
        sh.operands[0]   = pir_op_val(cvals[0], n->vec_ty);
        sh.operands[1]   = pir_op_val(vneg, n->vec_ty);
        sh.shuffle_len   = (uint8_t)n->vf;
        sh.shuffle_mask  = (uint8_t *)pir_arena_alloc(&ctx->mod->arena, n->vf);
        for (uint32_t k = 0u; k < n->vf; ++k) {
            sh.shuffle_mask[k] = (uint8_t)(n->lane_mask[k] ? (n->vf + k) : k);
        }
        sh.results[0] = vv;
        pir_fn_append_inst(ctx->fn, out, sh);
    } else if (n->kind == SLP_NODE_ALTOP) {
        uint32_t aln = ctx->fn->insts.data[n->insts[0]].src_line;
        uint32_t alc = ctx->fn->insts.data[n->insts[0]].loc_idx;
        PirValueId vneg = PIR_INVALID_ID;
        if (pir_type_is_float(n->scalar_ty)) {
            vneg = pir_fn_new_val(ctx->mod, ctx->fn, "slp_ng", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
            PirInst ng = pir_make_inst(PIR_OP_FNEG, n->vec_ty, aln, alc);
            ng.operand_count = 1u;
            ng.operands      = pir_alloc_ops(ctx->mod, 1u);
            ng.operands[0]   = pir_op_val(cvals[1], n->vec_ty);
            ng.results[0]    = vneg;
            pir_fn_append_inst(ctx->fn, out, ng);
        } else {
            PirValueId vzero = pir_fn_new_val(ctx->mod, ctx->fn, "slp_z0", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
            PirInst zsp = pir_make_inst(PIR_OP_SPLAT, n->vec_ty, aln, alc);
            zsp.operand_count = 1u;
            zsp.operands      = pir_alloc_ops(ctx->mod, 1u);
            zsp.operands[0]   = pir_op_imm_i(0u, false, n->scalar_ty);
            zsp.results[0]    = vzero;
            pir_fn_append_inst(ctx->fn, out, zsp);

            vneg = pir_fn_new_val(ctx->mod, ctx->fn, "slp_ng", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
            PirInst ng = pir_make_inst(PIR_OP_SUB, n->vec_ty, aln, alc);
            ng.flags         = PIR_FLAG_NONE;
            ng.operand_count = 2u;
            ng.operands      = pir_alloc_ops(ctx->mod, 2u);
            ng.operands[0]   = pir_op_val(vzero, n->vec_ty);
            ng.operands[1]   = pir_op_val(cvals[1], n->vec_ty);
            ng.results[0]    = vneg;
            pir_fn_append_inst(ctx->fn, out, ng);
        }

        PirValueId vrhs = pir_fn_new_val(ctx->mod, ctx->fn, "slp_as", n->vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst sh = pir_make_inst(PIR_OP_SHUFFLE, n->vec_ty, aln, alc);
        sh.operand_count = 2u;
        sh.operands      = pir_alloc_ops(ctx->mod, 2u);
        sh.operands[0]   = pir_op_val(cvals[1], n->vec_ty);
        sh.operands[1]   = pir_op_val(vneg, n->vec_ty);
        sh.shuffle_len   = (uint8_t)n->vf;
        sh.shuffle_mask  = (uint8_t *)pir_arena_alloc(&ctx->mod->arena, n->vf);
        for (uint32_t k = 0u; k < n->vf; ++k) {
            sh.shuffle_mask[k] = (uint8_t)(n->lane_mask[k] ? (n->vf + k) : k);
        }
        sh.results[0] = vrhs;
        pir_fn_append_inst(ctx->fn, out, sh);

        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_ao", n->res_vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst vi = pir_make_inst(n->op, n->vec_ty, aln, alc);
        vi.flags         = n->flags;
        vi.operand_count = 2u;
        vi.operands      = pir_alloc_ops(ctx->mod, 2u);
        vi.operands[0]   = pir_op_val(cvals[0], n->vec_ty);
        vi.operands[1]   = pir_op_val(vrhs, n->vec_ty);
        vi.results[0]    = vv;
        pir_fn_append_inst(ctx->fn, out, vi);
    } else if (n->op == PIR_OP_SEXT || n->op == PIR_OP_ZEXT || n->op == PIR_OP_TRUNC) {
        /* Emit single-step 2x cast chain (i8<->i16<->i32<->i64) so every SIMD backend
         * lowers each cast natively without scalar extract/insert fallback. */
        const PirInst *i0 = &ctx->fn->insts.data[n->insts[0]];
        vv = slp_emit_vec_int_cast_chain(ctx, out, n->op, cvals[0],
                                         ctx->nodes[n->children[0]].res_vec_ty,
                                         ctx->nodes[n->children[0]].scalar_ty.u.scalar,
                                         n->scalar_ty.u.scalar, n->res_vec_ty, n->vf,
                                         i0->src_line, i0->loc_idx);
    } else if ((n->op == PIR_OP_SITOFP || n->op == PIR_OP_UITOFP) &&
               n->scalar_ty.u.scalar == PIR_SCALAR_F32 &&
               (ctx->nodes[n->children[0]].scalar_ty.u.scalar == PIR_SCALAR_I8 ||
                ctx->nodes[n->children[0]].scalar_ty.u.scalar == PIR_SCALAR_I16)) {
        const PirInst *i0 = &ctx->fn->insts.data[n->insts[0]];
        PirVecType w32_vt = PIR_VEC_NONE;
        slp_vec_type_for_lane(ctx->target, pir_type_scalar(PIR_SCALAR_I32), n->vf, NULL, &w32_vt);
        PirType w32_vty = pir_type_vec(w32_vt);
        PirOpcode ext_op = (n->op == PIR_OP_SITOFP) ? PIR_OP_SEXT : PIR_OP_ZEXT;
        PirValueId w32 = slp_emit_vec_int_cast_chain(ctx, out, ext_op, cvals[0],
                                                     ctx->nodes[n->children[0]].res_vec_ty,
                                                     ctx->nodes[n->children[0]].scalar_ty.u.scalar,
                                                     PIR_SCALAR_I32, w32_vty, n->vf,
                                                     i0->src_line, i0->loc_idx);
        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_cf", n->res_vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst cv = pir_make_inst(n->op, n->vec_ty, i0->src_line, i0->loc_idx);
        cv.operand_count = 1u;
        cv.operands      = pir_alloc_ops(ctx->mod, 1u);
        cv.operands[0]   = pir_op_val(w32, w32_vty);
        cv.results[0]    = vv;
        pir_fn_append_inst(ctx->fn, out, cv);
    } else {
        const PirInst *i0 = &ctx->fn->insts.data[n->insts[0]];
        if (n->op == PIR_OP_SELECT && n->children[0] >= 0) {
            PirType c0_ty   = ctx->nodes[n->children[0]].res_vec_ty;
            PirVecType w_vt = pir_vec_mask_type(n->vec_ty.u.vec);
            if (c0_ty.u.vec != w_vt) {
                PirScalarType c_sc = pir_vec_elem_scalar(c0_ty.u.vec);
                PirScalarType w_sc = pir_vec_elem_scalar(w_vt);
                PirOpcode mop = (pir_scalar_bits(c_sc, 8u) < pir_scalar_bits(w_sc, 8u))
                              ? PIR_OP_SEXT : PIR_OP_TRUNC;
                cvals[0] = slp_emit_vec_int_cast_chain(ctx, out, mop, cvals[0], c0_ty,
                                                       c_sc, w_sc, pir_type_vec(w_vt), n->vf,
                                                       i0->src_line, i0->loc_idx);
            }
        }
        vv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_op", n->res_vec_ty, ctx->bid, PIR_INVALID_ID, 0u);
        PirInst vi = pir_make_inst(n->op, n->vec_ty, i0->src_line, i0->loc_idx);
        vi.flags         = n->flags;
        vi.operand_count = n->op_count;
        vi.operands      = pir_alloc_ops(ctx->mod, n->op_count);
        for (uint32_t oi = 0u; oi < n->op_count; ++oi) {
            PirType cty = (n->op == PIR_OP_SELECT && oi == 0u)
                        ? pir_type_vec(pir_vec_mask_type(n->vec_ty.u.vec))
                        : ctx->nodes[n->children[oi]].res_vec_ty;
            vi.operands[oi] = pir_op_val(cvals[oi], cty);
        }
        vi.results[0] = vv;
        pir_fn_append_inst(ctx->fn, out, vi);
    }

    n->vec_val = vv;
    n->emitted = true;

    if (slp_node_has_insts(n->kind) || n->kind == SLP_NODE_PARTIAL_FNEG) {
        for (uint32_t k = 0u; k < n->vf; ++k) {
            if (n->kind == SLP_NODE_PARTIAL_FNEG && !n->lane_mask[k]) continue;
            if (lane_ext[(uint32_t)nid * SLP_MAX_VF + k]) {
                PirValueId old_v = ctx->fn->insts.data[n->insts[k]].results[0];
                PirValueId ev = pir_fn_new_val(ctx->mod, ctx->fn, "slp_ex", n->scalar_ty,
                                               ctx->bid, PIR_INVALID_ID, 0u);
                PirInst ex = pir_make_inst(PIR_OP_EXTRACT, n->vec_ty, sline, sloc);
                ex.imm_u64       = (uint64_t)k;
                ex.operand_count = 1u;
                ex.operands      = pir_alloc_ops(ctx->mod, 1u);
                ex.operands[0]   = pir_op_val(vv, n->vec_ty);
                ex.results[0]    = ev;
                pir_fn_append_inst(ctx->fn, out, ex);
                val_remap[old_v] = ev;
            }
        }
    }
    return vv;
}

static bool slp_red_is_minmax(SlpRedKind rk) {
    return rk == SLP_RED_MIN_S || rk == SLP_RED_MAX_S ||
           rk == SLP_RED_MIN_U || rk == SLP_RED_MAX_U;
}

static PirOpcode slp_red_bin_op(SlpRedKind rk) {
    switch (rk) {
        case SLP_RED_ADD:   return PIR_OP_ADD;
        case SLP_RED_FADD:  return PIR_OP_FADD;
        case SLP_RED_AND:   return PIR_OP_AND;
        case SLP_RED_OR:    return PIR_OP_OR;
        case SLP_RED_XOR:   return PIR_OP_XOR;
        case SLP_RED_NONE:
        case SLP_RED_MIN_S:
        case SLP_RED_MAX_S:
        case SLP_RED_MIN_U:
        case SLP_RED_MAX_U:
            abort();
    }
    abort();
}

static PirOpcode slp_red_cmp_op(SlpRedKind rk) {
    switch (rk) {
        case SLP_RED_MIN_S: return PIR_OP_CMP_LT_S;
        case SLP_RED_MAX_S: return PIR_OP_CMP_GT_S;
        case SLP_RED_MIN_U: return PIR_OP_CMP_LT_U;
        case SLP_RED_MAX_U: return PIR_OP_CMP_GT_U;
        case SLP_RED_NONE:
        case SLP_RED_ADD:
        case SLP_RED_FADD:
        case SLP_RED_AND:
        case SLP_RED_OR:
        case SLP_RED_XOR:
            abort();
    }
    abort();
}

static PirValueId slp_emit_red_step(SlpCtx *ctx, PirInstIdVec *out, SlpRedKind rk,
                                    uint32_t red_flags, PirType ty, PirValueId a,
                                    PirValueId b, PirValueId dst_preset,
                                    uint32_t sline, uint32_t sloc) {
    PirValueId dst = (dst_preset != PIR_INVALID_ID)
                     ? dst_preset
                     : pir_fn_new_val(ctx->mod, ctx->fn, "slp_rd", ty,
                                      ctx->bid, PIR_INVALID_ID, 0u);
    if (slp_red_is_minmax(rk)) {
        PirType cty = (ty.kind == PIR_TYPE_VECTOR)
                      ? pir_type_vec(pir_vec_mask_type(ty.u.vec))
                      : pir_type_scalar(PIR_SCALAR_I8);
        PirValueId cv = pir_fn_new_val(ctx->mod, ctx->fn, "slp_rc", cty,
                                       ctx->bid, PIR_INVALID_ID, 0u);
        PirInst cmp = pir_make_inst(slp_red_cmp_op(rk), ty, sline, sloc);
        cmp.operand_count = 2u;
        cmp.operands      = pir_alloc_ops(ctx->mod, 2u);
        cmp.operands[0]   = pir_op_val(a, ty);
        cmp.operands[1]   = pir_op_val(b, ty);
        cmp.results[0]    = cv;
        pir_fn_append_inst(ctx->fn, out, cmp);

        PirInst sel = pir_make_inst(PIR_OP_SELECT, ty, sline, sloc);
        sel.operand_count = 3u;
        sel.operands      = pir_alloc_ops(ctx->mod, 3u);
        sel.operands[0]   = pir_op_val(cv, cty);
        sel.operands[1]   = pir_op_val(a, ty);
        sel.operands[2]   = pir_op_val(b, ty);
        sel.results[0]    = dst;
        pir_fn_append_inst(ctx->fn, out, sel);
    } else {
        PirInst bi = pir_make_inst(slp_red_bin_op(rk), ty, sline, sloc);
        bi.flags         = red_flags;
        bi.operand_count = 2u;
        bi.operands      = pir_alloc_ops(ctx->mod, 2u);
        bi.operands[0]   = pir_op_val(a, ty);
        bi.operands[1]   = pir_op_val(b, ty);
        bi.results[0]    = dst;
        pir_fn_append_inst(ctx->fn, out, bi);
    }
    return dst;
}

static bool slp_commit_block(SlpCtx *ctx, const int32_t *root_ids, uint32_t nroots,
                             uint32_t root_pos, const bool *lane_ext, bool is_store_seed,
                             const PirOperand *store_ptrs, const uint32_t *store_aligns,
                             PirValueId red_dst_val, SlpRedKind red_kind, uint32_t red_flags) {
    PirValueId *val_remap = (PirValueId *)malloc(ctx->nvals * sizeof(PirValueId));
    bool       *val_elim  = (bool *)calloc(ctx->nvals > 0u ? ctx->nvals : 1u, sizeof(bool));
    if (!val_remap || !val_elim) abort();
    for (uint32_t v = 0u; v < ctx->nvals; ++v) val_remap[v] = PIR_INVALID_ID;

    PirInstIdVec out = {NULL, 0u, 0u};
    const PirBlock *blk = &ctx->fn->blocks.data[ctx->bid];
    for (uint32_t p = 0u; p < ctx->ninst; ++p) {
        if (!ctx->pos_in_tree[p] && !ctx->pos_replaced[p]) continue;
        const PirInst *ins = &ctx->fn->insts.data[blk->insts.data[p]];
        for (uint32_t r = 0u; r < pir_inst_result_count(ins); ++r) {
            PirValueId rv = pir_inst_result(ins, r);
            if (rv != PIR_INVALID_ID && rv < ctx->nvals &&
                (is_store_seed || rv != red_dst_val)) {
                val_elim[rv] = true;
            }
        }
    }
    uint32_t sline = ctx->fn->insts.data[blk->insts.data[root_pos]].src_line;
    uint32_t sloc  = ctx->fn->insts.data[blk->insts.data[root_pos]].loc_idx;

    for (uint32_t p = 0u; p < ctx->ninst; ++p) {
        PirInstId iid = blk->insts.data[p];
        if (!ctx->pos_in_tree[p] && !ctx->pos_replaced[p]) {
            PirInst *kept = &ctx->fn->insts.data[iid];
            if (kept->op == PIR_OP_DBG_VALUE && kept->operand_count >= 1u &&
                kept->operands[0].kind == PIR_OPER_VAL) {
                PirValueId dv = kept->operands[0].u.val;
                if (dv < ctx->nvals && val_elim[dv] && val_remap[dv] == PIR_INVALID_ID) {
                    pir_dbg_value_set_undef(kept, ctx->fn->values.data[dv].type);
                }
            }
            PIR_VEC_PUSH(&out, iid);
        }
        /* Emit all SLP nodes scheduled at position `p`. */
        for (uint32_t nid = 0u; nid < ctx->nnodes; ++nid) {
            if (!ctx->nodes[nid].emitted && ctx->nodes[nid].emit_pos == p) {
                (void)slp_emit_node_rec(ctx, (int32_t)nid, &out, lane_ext, val_remap, sline, sloc);
            }
        }
        if (p == root_pos) {
            const SlpNode *rn = &ctx->nodes[root_ids[0]];
            if (is_store_seed) {
                for (uint32_t r = 0u; r < nroots; ++r) {
                    const SlpNode *srn = &ctx->nodes[root_ids[r]];
                    PirValueId rvec = slp_emit_node_rec(ctx, root_ids[r], &out, lane_ext, val_remap, sline, sloc);
                    PirInst vst = pir_make_inst(PIR_OP_STORE, srn->vec_ty, sline, sloc);
                    vst.align         = store_aligns[r];
                    vst.operand_count = 2u;
                    vst.operands      = pir_alloc_ops(ctx->mod, 2u);
                    vst.operands[0]   = pir_op_val(rvec, srn->vec_ty);
                    vst.operands[1]   = store_ptrs[r];
                    pir_fn_append_inst(ctx->fn, &out, vst);
                }
            } else {
                /* Combine all root vectors first, then horizontal extract + pairwise reduction. */
                PirValueId vsum = slp_emit_node_rec(ctx, root_ids[0], &out, lane_ext, val_remap, sline, sloc);
                for (uint32_t r = 1u; r < nroots; ++r) {
                    PirValueId rv = slp_emit_node_rec(ctx, root_ids[r], &out, lane_ext, val_remap, sline, sloc);
                    vsum = slp_emit_red_step(ctx, &out, red_kind, red_flags, rn->vec_ty,
                                             vsum, rv, PIR_INVALID_ID, sline, sloc);
                }
                PirValueId lanes_v[SLP_MAX_VF];
                for (uint32_t k = 0u; k < rn->vf; ++k) {
                    lanes_v[k] = pir_fn_new_val(ctx->mod, ctx->fn, "slp_rx", rn->scalar_ty,
                                                ctx->bid, PIR_INVALID_ID, 0u);
                    PirInst ex = pir_make_inst(PIR_OP_EXTRACT, rn->vec_ty, sline, sloc);
                    ex.imm_u64       = (uint64_t)k;
                    ex.operand_count = 1u;
                    ex.operands      = pir_alloc_ops(ctx->mod, 1u);
                    ex.operands[0]   = pir_op_val(vsum, rn->vec_ty);
                    ex.results[0]    = lanes_v[k];
                    pir_fn_append_inst(ctx->fn, &out, ex);
                }
                PirValueId acc = lanes_v[0];
                for (uint32_t k = 1u; k < rn->vf; ++k) {
                    bool is_last = (k + 1u == rn->vf);
                    acc = slp_emit_red_step(ctx, &out, red_kind, red_flags, rn->scalar_ty,
                                            acc, lanes_v[k],
                                            is_last ? red_dst_val : PIR_INVALID_ID, sline, sloc);
                }
            }
        }
    }

    PIR_VEC_FREE(&ctx->fn->blocks.data[ctx->bid].insts);
    ctx->fn->blocks.data[ctx->bid].insts = out;
    /* Downgrade any .dbg_value in other blocks referencing eliminated lanes/reduction adds. */
    for (uint32_t b = 0u; b < ctx->fn->blocks.len; ++b) {
        if (b == ctx->bid) continue;
        const PirBlock *ob = &ctx->fn->blocks.data[b];
        for (uint32_t j = 0u; j < ob->insts.len; ++j) {
            PirInst *ins = &ctx->fn->insts.data[ob->insts.data[j]];
            if (ins->op == PIR_OP_DBG_VALUE && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId dv = ins->operands[0].u.val;
                if (dv < ctx->nvals && val_elim[dv] && val_remap[dv] == PIR_INVALID_ID) {
                    pir_dbg_value_set_undef(ins, ctx->fn->values.data[dv].type);
                }
            }
        }
    }
    pir_fn_apply_val_alias(ctx->fn, val_remap, ctx->nvals);
    free(val_elim);
    free(val_remap);
    return true;
}

typedef struct {
    PirType    ty;
    uint32_t   vf;
    uint32_t   eb;
    PirVecType vt;
    uint32_t   min_al;
    uint32_t   min_p;
    uint32_t   max_p;
    uint32_t   spos[SLP_MAX_VF];
    PirOperand svals[SLP_MAX_VF];
    PirOperand sptrs[SLP_MAX_VF];
} SlpStoreGrp;

/* Collect up to 8 local SSA values feeding `op` within 2 instruction hops in `ctx->bid`. */
static void slp_collect_seed_ancestors(const SlpCtx *ctx, PirOperand op, uint32_t depth,
                                       PirValueId *out, uint32_t *nout) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= ctx->nvals || *nout >= 8u) return;
    PirValueId v = op.u.val;
    for (uint32_t i = 0u; i < *nout; ++i) {
        if (out[i] == v) return;
    }
    out[(*nout)++] = v;
    if (depth == 0u) return;
    int32_t dp = ctx->val_def_pos[v];
    if (dp < 0) return;
    const PirInst *ins = &ctx->fn->insts.data[ctx->fn->blocks.data[ctx->bid].insts.data[dp]];
    for (uint32_t oi = 0u; oi < ins->operand_count && oi < 3u; ++oi) {
        slp_collect_seed_ancestors(ctx, ins->operands[oi], depth - 1u, out, nout);
    }
}

static bool slp_store_grps_related(const SlpCtx *ctx, const SlpStoreGrp *a,
                                   const SlpStoreGrp *b) {
    if (a->vf != b->vf || a->eb != b->eb || !pir_type_eq(a->ty, b->ty)) return false;
    /* Overlapping block spans capture interleaved column stores (e.g. 4-wide DCT/IDCT columns). */
    if (a->min_p <= b->max_p && b->min_p <= a->max_p) return true;
    /* Shared immediate/2-hop DAG ancestors capture sequential butterfly pairs (a+b, a-b). */
    PirValueId anca[8], ancb[8];
    uint32_t na = 0u, nb = 0u;
    slp_collect_seed_ancestors(ctx, a->svals[0], 2u, anca, &na);
    slp_collect_seed_ancestors(ctx, b->svals[0], 2u, ancb, &nb);
    for (uint32_t i = 0u; i < na; ++i) {
        for (uint32_t j = 0u; j < nb; ++j) {
            if (anca[i] == ancb[j]) return true;
        }
    }
    return false;
}

static bool slp_store_grps_disjoint(const SlpCtx *ctx, const SlpStoreGrp *a,
                                    const SlpStoreGrp *b) {
    for (uint32_t i = 0u; i < a->vf; ++i) {
        for (uint32_t j = 0u; j < b->vf; ++j) {
            if (pir_alias_query_mod(ctx->mod, ctx->fn, a->sptrs[i], a->eb,
                                    b->sptrs[j], b->eb, ctx->target->ptr_bytes) != PIR_ALIAS_NO) {
                return false;
            }
        }
    }
    return true;
}

static bool slp_try_store_bundle(SlpCtx *ctx, const SlpStoreGrp *grps,
                                 const uint32_t *bidx, uint32_t nroots) {
    uint32_t vf = grps[bidx[0]].vf;
    uint32_t eb = grps[bidx[0]].eb;
    PirType  ty = grps[bidx[0]].ty;
    PirVecType vt = grps[bidx[0]].vt;

    uint32_t bundle_max_p = 0u;
    uint32_t all_spos[SLP_MAX_STORE_ROOTS * SLP_MAX_VF];
    uint32_t n_all_spos = 0u;
    for (uint32_t r = 0u; r < nroots; ++r) {
        const SlpStoreGrp *g = &grps[bidx[r]];
        if (g->max_p > bundle_max_p) bundle_max_p = g->max_p;
        for (uint32_t k = 0u; k < vf; ++k) {
            all_spos[n_all_spos++] = g->spos[k];
        }
    }

    /* Verify every store in the bundle can be safely sunk to bundle_max_p. */
    for (uint32_t r = 0u; r < nroots; ++r) {
        const SlpStoreGrp *g = &grps[bidx[r]];
        for (uint32_t k = 0u; k < vf; ++k) {
            if (!slp_mem_range_no_rw_alias(ctx, g->spos[k], bundle_max_p,
                                           g->sptrs[k], eb, all_spos, n_all_spos)) {
                return false;
            }
        }
    }

    /* Reset per-candidate tree state and build shared multi-root bottom-up SLP DAG. */
    ctx->nnodes = 0u;
    memset(ctx->pos_in_tree,  0, ctx->ninst * sizeof(bool));
    memset(ctx->pos_replaced, 0, ctx->ninst * sizeof(bool));
    for (uint32_t i = 0u; i < n_all_spos; ++i) ctx->pos_replaced[all_spos[i]] = true;

    int32_t root_ids[SLP_MAX_STORE_ROOTS];
    for (uint32_t r = 0u; r < nroots; ++r) {
        int32_t rid = slp_build_node(ctx, grps[bidx[r]].svals, vf, eb, ty, vt, false, 0u);
        if (rid < 0) return false;
        if (nroots > 1u && ctx->nodes[rid].kind == SLP_NODE_GATHER) return false;
        root_ids[r] = rid;
    }

    /* Ensure no VEC_LOAD lane that originally executed after any bundle store aliases it. */
    for (uint32_t i = 0u; i < ctx->nnodes; ++i) {
        if (ctx->nodes[i].kind != SLP_NODE_LOAD) continue;
        uint32_t ld_eb = pir_type_bits(ctx->nodes[i].scalar_ty, ctx->target->ptr_bytes) / 8u;
        if (ld_eb == 0u) ld_eb = 8u;
        for (uint32_t r = 0u; r < nroots; ++r) {
            const SlpStoreGrp *g = &grps[bidx[r]];
            for (uint32_t s = 0u; s < vf; ++s) {
                for (uint32_t k = 0u; k < vf; ++k) {
                    if (g->spos[s] < ctx->nodes[i].pos[k]) {
                        const PirInst *lik = &ctx->fn->insts.data[ctx->nodes[i].insts[k]];
                        if (pir_alias_query_mod(ctx->mod, ctx->fn, g->sptrs[s], eb,
                                                lik->operands[0], ld_eb,
                                                ctx->target->ptr_bytes) != PIR_ALIAS_NO) {
                            return false;
                        }
                    }
                }
            }
        }
    }

    memset(ctx->lane_ext, 0, (size_t)SLP_MAX_NODES * (size_t)SLP_MAX_VF * sizeof(bool));
    if (!slp_compute_schedule_and_cost(ctx, root_ids, nroots, bundle_max_p,
                                       nroots * vf, nroots, false, ctx->lane_ext)) {
        return false;
    }
    PirOperand store_ptrs[SLP_MAX_STORE_ROOTS];
    uint32_t   store_aligns[SLP_MAX_STORE_ROOTS];
    for (uint32_t r = 0u; r < nroots; ++r) {
        store_ptrs[r]   = grps[bidx[r]].sptrs[0];
        store_aligns[r] = grps[bidx[r]].min_al;
    }
    return slp_commit_block(ctx, root_ids, nroots, bundle_max_p, ctx->lane_ext, true,
                            store_ptrs, store_aligns, PIR_INVALID_ID, SLP_RED_ADD, PIR_FLAG_NONE);
}

static bool slp_try_store_seeds_width(SlpCtx *ctx, uint32_t vec_bits) {
    const PirBlock *blk = &ctx->fn->blocks.data[ctx->bid];

    /* 1. Discover all disjoint contiguous vf-wide store groups in block order. */
    SlpStoreGrp *grps = (SlpStoreGrp *)malloc(SLP_MAX_STORE_GRPS * sizeof(SlpStoreGrp));
    bool *claimed     = (bool *)calloc(ctx->ninst > 0u ? ctx->ninst : 1u, sizeof(bool));
    if (!grps || !claimed) abort();
    uint32_t ngrps = 0u;

    for (uint32_t p0 = 0u; p0 < ctx->ninst && ngrps < SLP_MAX_STORE_GRPS; ++p0) {
        if (claimed[p0]) continue;
        const PirInst *s0 = &ctx->fn->insts.data[blk->insts.data[p0]];
        if (s0->op != PIR_OP_STORE || (s0->flags & PIR_FLAG_VOLATILE) != 0u ||
            s0->operand_count < 2u) {
            continue;
        }
        uint32_t vf = 0u, eb = 0u;
        PirVecType vt = PIR_VEC_NONE;
        if (!slp_vec_for_scalar_bits(ctx->target, s0->ty, vec_bits, &vf, &eb, &vt)) continue;

        SlpAddr a0;
        if (!slp_decompose_addr(ctx->mod, ctx->fn, s0->operands[1], &a0)) continue;

        SlpStoreGrp *g = &grps[ngrps];
        g->ty       = s0->ty;
        g->vf       = vf;
        g->eb       = eb;
        g->vt       = vt;
        g->spos[0]  = p0;
        g->svals[0] = s0->operands[0];
        g->sptrs[0] = s0->operands[1];
        uint64_t found_mask = UINT64_C(1);
        uint64_t full_mask  = (UINT64_C(1) << vf) - 1u;
        uint32_t min_al = pir_clamp_vec_align(s0->align, eb);

        for (uint32_t p = 0u; p < ctx->ninst && found_mask != full_mask; ++p) {
            if (p == p0 || claimed[p]) continue;
            const PirInst *sp = &ctx->fn->insts.data[blk->insts.data[p]];
            if (sp->op != PIR_OP_STORE || (sp->flags & PIR_FLAG_VOLATILE) != 0u ||
                !pir_type_eq(sp->ty, s0->ty) || sp->operand_count < 2u) {
                continue;
            }
            SlpAddr ap;
            if (!slp_decompose_addr(ctx->mod, ctx->fn, sp->operands[1], &ap) ||
                !slp_same_base(&a0, &ap)) {
                continue;
            }
            if (ap.offset <= a0.offset) continue;
            uint64_t diff = (uint64_t)ap.offset - (uint64_t)a0.offset;
            if ((diff % (uint64_t)eb) != 0u) continue;
            uint64_t lane64 = diff / (uint64_t)eb;
            if (lane64 >= (uint64_t)vf) continue;
            uint32_t lane = (uint32_t)lane64;
            if ((found_mask & (UINT64_C(1) << lane)) != 0u) continue;
            g->spos[lane]  = p;
            g->svals[lane] = sp->operands[0];
            g->sptrs[lane] = sp->operands[1];
            found_mask |= (UINT64_C(1) << lane);
            uint32_t al = pir_clamp_vec_align(sp->align, eb);
            if (al < min_al) min_al = al;
        }
        if (found_mask != full_mask) continue;

        uint32_t min_p = g->spos[0], max_p = g->spos[0];
        for (uint32_t k = 1u; k < vf; ++k) {
            if (g->spos[k] < min_p) min_p = g->spos[k];
            if (g->spos[k] > max_p) max_p = g->spos[k];
        }
        g->min_al = min_al;
        g->min_p  = min_p;
        g->max_p  = max_p;
        for (uint32_t k = 0u; k < vf; ++k) claimed[g->spos[k]] = true;
        ngrps++;
    }
    free(claimed);

    /* 2. For each anchor group, first try multi-root butterfly/column bundle (sharing all
     *    internal DAG nodes with zero spurious extracts), then fall back to single-root. */
    bool committed = false;
    for (uint32_t g0 = 0u; g0 < ngrps && !committed; ++g0) {
        uint32_t bidx[SLP_MAX_STORE_ROOTS];
        bool in_bundle[SLP_MAX_STORE_GRPS];
        memset(in_bundle, 0, sizeof(in_bundle));
        uint32_t nb = 0u;
        bidx[nb++] = g0;
        in_bundle[g0] = true;

        bool grew = true;
        while (grew && nb < SLP_MAX_STORE_ROOTS) {
            grew = false;
            for (uint32_t g = 0u; g < ngrps && nb < SLP_MAX_STORE_ROOTS; ++g) {
                if (in_bundle[g]) continue;
                bool rel = false;
                for (uint32_t r = 0u; r < nb; ++r) {
                    if (slp_store_grps_related(ctx, &grps[bidx[r]], &grps[g])) {
                        rel = true;
                        break;
                    }
                }
                if (!rel) continue;
                bool disj = true;
                for (uint32_t r = 0u; r < nb; ++r) {
                    if (!slp_store_grps_disjoint(ctx, &grps[bidx[r]], &grps[g])) {
                        disj = false;
                        break;
                    }
                }
                if (!disj) continue;
                bidx[nb++] = g;
                in_bundle[g] = true;
                grew = true;
            }
        }

        if (nb > 1u && slp_try_store_bundle(ctx, grps, bidx, nb)) {
            committed = true;
            break;
        }
        if (slp_try_store_bundle(ctx, grps, &g0, 1u)) {
            committed = true;
            break;
        }
    }

    free(grps);
    return committed;
}

static bool slp_try_store_seeds(SlpCtx *ctx) {
    if (ctx->target && pir_target_prefer_vec_bits(ctx->target) >= 256u) {
        if (slp_try_store_seeds_width(ctx, 256u)) return true;
    }
    if (slp_try_store_seeds_width(ctx, 128u)) return true;
    return slp_try_store_seeds_width(ctx, 64u);
}

/* Match a single reduction step at block position `dp` (either an associative binary
 * ADD/FADD[fast]/AND/OR/XOR or an LIR integer MIN/MAX idiom `select(cmp(a, b), a, b)`). */
static bool slp_match_red_inst(const SlpCtx *ctx, uint32_t dp, SlpRedKind expect_kind,
                               PirType expect_ty, bool check_ty,
                               SlpRedKind *out_kind, PirOperand *out_a, PirOperand *out_b,
                               uint32_t *out_cmp_pos) {
    const PirBlock *blk = &ctx->fn->blocks.data[ctx->bid];
    const PirInst *ins = &ctx->fn->insts.data[blk->insts.data[dp]];
    uint32_t trap_flags = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    if ((ins->flags & trap_flags) != 0u || ins->results[0] == PIR_INVALID_ID) return false;
    if (check_ty && !pir_type_eq(ins->ty, expect_ty)) return false;

    SlpRedKind rk = SLP_RED_NONE;
    if (ins->op == PIR_OP_ADD && ins->operand_count == 2u && pir_type_is_int(ins->ty)) {
        rk = SLP_RED_ADD;
    } else if (ins->op == PIR_OP_FADD && ins->operand_count == 2u &&
               (ins->flags & PIR_FLAG_FAST) != 0u && pir_type_is_float(ins->ty)) {
        rk = SLP_RED_FADD;
    } else if (ins->op == PIR_OP_AND && ins->operand_count == 2u && pir_type_is_int(ins->ty)) {
        rk = SLP_RED_AND;
    } else if (ins->op == PIR_OP_OR && ins->operand_count == 2u && pir_type_is_int(ins->ty)) {
        rk = SLP_RED_OR;
    } else if (ins->op == PIR_OP_XOR && ins->operand_count == 2u && pir_type_is_int(ins->ty)) {
        rk = SLP_RED_XOR;
    }

    if (rk != SLP_RED_NONE) {
        if (expect_kind != SLP_RED_NONE && rk != expect_kind) return false;
        *out_kind    = rk;
        *out_a       = ins->operands[0];
        *out_b       = ins->operands[1];
        *out_cmp_pos = UINT32_MAX;
        return true;
    }

    if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u && pir_type_is_int(ins->ty) &&
        ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->nvals) {
        PirValueId cv = ins->operands[0].u.val;
        int32_t cdp = ctx->val_def_pos[cv];
        if (cdp < 0 || ctx->use_cnt[cv] != 1u) return false;
        const PirInst *cins = &ctx->fn->insts.data[blk->insts.data[cdp]];
        if (cins->operand_count != 2u || !pir_type_eq(cins->ty, ins->ty)) return false;

        PirOperand ca = cins->operands[0];
        PirOperand cb = cins->operands[1];
        PirOperand tv = ins->operands[1];
        PirOperand fv = ins->operands[2];
        bool match_dir  = pir_operand_eq_exact(tv, ca) && pir_operand_eq_exact(fv, cb);
        bool match_swap = !match_dir && pir_operand_eq_exact(tv, cb) && pir_operand_eq_exact(fv, ca);
        if (!match_dir && !match_swap) return false;

        if (cins->op == PIR_OP_CMP_LT_S || cins->op == PIR_OP_CMP_LE_S) {
            rk = match_dir ? SLP_RED_MIN_S : SLP_RED_MAX_S;
        } else if (cins->op == PIR_OP_CMP_GT_S || cins->op == PIR_OP_CMP_GE_S) {
            rk = match_dir ? SLP_RED_MAX_S : SLP_RED_MIN_S;
        } else if (cins->op == PIR_OP_CMP_LT_U || cins->op == PIR_OP_CMP_LE_U) {
            rk = match_dir ? SLP_RED_MIN_U : SLP_RED_MAX_U;
        } else if (cins->op == PIR_OP_CMP_GT_U || cins->op == PIR_OP_CMP_GE_U) {
            rk = match_dir ? SLP_RED_MAX_U : SLP_RED_MIN_U;
        } else {
            return false;
        }
        if (expect_kind != SLP_RED_NONE && rk != expect_kind) return false;
        *out_kind    = rk;
        *out_a       = ca;
        *out_b       = cb;
        *out_cmp_pos = (uint32_t)cdp;
        return true;
    }
    return false;
}

/* Collect leaves of an associative reduction tree rooted at `val` inside block `bid`.
 * Returns false if the tree exceeds max_leaves or max_int so we never truncate terms. */
static bool slp_collect_red_leaves(const SlpCtx *ctx, PirValueId val, SlpRedKind rk,
                                   PirType ty, PirOperand *leaves, uint32_t *nleaves,
                                   uint32_t max_leaves, uint32_t *internal_pos,
                                   uint32_t *nint, uint32_t max_int, uint32_t *nsteps,
                                   bool is_root) {
    bool is_mm = slp_red_is_minmax(rk);
    uint32_t req_uses = is_mm ? 2u : 1u;
    if (val < ctx->nvals) {
        int32_t dp = ctx->val_def_pos[val];
        if (dp >= 0 && (is_root || ctx->use_cnt[val] == req_uses)) {
            SlpRedKind matched = SLP_RED_NONE;
            PirOperand oa, ob;
            uint32_t cmp_pos = UINT32_MAX;
            if (slp_match_red_inst(ctx, (uint32_t)dp, rk, ty, true,
                                   &matched, &oa, &ob, &cmp_pos)) {
                uint32_t need_int = (cmp_pos != UINT32_MAX) ? 2u : 1u;
                if (*nint + need_int > max_int) return false;
                internal_pos[(*nint)++] = (uint32_t)dp;
                if (cmp_pos != UINT32_MAX) {
                    internal_pos[(*nint)++] = cmp_pos;
                }
                (*nsteps)++;
                bool same_ops = pir_operand_eq_exact(oa, ob);
                PirOperand kids[2] = { oa, ob };
                for (uint32_t k = 0u; k < 2u; ++k) {
                    if (!same_ops && kids[k].kind == PIR_OPER_VAL) {
                        if (!slp_collect_red_leaves(ctx, kids[k].u.val, rk, ty,
                                                    leaves, nleaves, max_leaves,
                                                    internal_pos, nint, max_int, nsteps, false)) {
                            return false;
                        }
                    } else {
                        if (*nleaves >= max_leaves) return false;
                        leaves[(*nleaves)++] = kids[k];
                    }
                }
                return true;
            }
        }
    }
    if (*nleaves >= max_leaves) return false;
    leaves[(*nleaves)++] = pir_op_val(val, ty);
    return true;
}

static bool slp_try_reduction_seeds(SlpCtx *ctx) {
    const PirBlock *blk = &ctx->fn->blocks.data[ctx->bid];

    for (int p = (int)ctx->ninst - 1; p >= 0; --p) {
        SlpRedKind rk = SLP_RED_NONE;
        PirOperand dummy_a, dummy_b;
        uint32_t dummy_cmp = UINT32_MAX;
        if (!slp_match_red_inst(ctx, (uint32_t)p, SLP_RED_NONE, pir_type_scalar(PIR_SCALAR_VOID),
                                false, &rk, &dummy_a, &dummy_b, &dummy_cmp)) {
            continue;
        }
        const PirInst *ins = &ctx->fn->insts.data[blk->insts.data[p]];
        bool is_mm = slp_red_is_minmax(rk);

        uint32_t vf = 0u, eb = 0u;
        PirVecType vt = PIR_VEC_NONE;
        uint32_t try_bits[3] = { 256u, 128u, 64u };
        uint32_t bstart = (ctx->target && pir_target_prefer_vec_bits(ctx->target) >= 256u) ? 0u : 1u;
        for (uint32_t bi = bstart; bi < 3u; ++bi) {
        if (!slp_vec_for_scalar_bits(ctx->target, ins->ty, try_bits[bi], &vf, &eb, &vt)) continue;

        PirOperand leaves[64];
        uint32_t   nleaves = 0u;
        uint32_t   ipos[128];
        uint32_t   nint = 0u;
        uint32_t   nsteps = 0u;
        if (!slp_collect_red_leaves(ctx, ins->results[0], rk, ins->ty,
                                    leaves, &nleaves, 64u, ipos, &nint, 128u, &nsteps, true)) {
            continue;
        }
        if (nleaves < vf || (nleaves % vf) != 0u || nleaves > 64u || nsteps + 1u != nleaves) continue;
        uint32_t ngroups = nleaves / vf;
        if (ngroups == 0u || ngroups > 16u) continue;

        /* Try strided grouping (matches unrolled multi-term loops like 4x4 SATD) then contiguous. */
        uint32_t try_strides[2] = { ngroups, 1u };
        uint32_t nstrides = (ngroups > 1u) ? 2u : 1u;
        for (uint32_t si = 0u; si < nstrides; ++si) {
            uint32_t stride = try_strides[si];
            ctx->nnodes = 0u;
            memset(ctx->pos_in_tree,  0, ctx->ninst * sizeof(bool));
            memset(ctx->pos_replaced, 0, ctx->ninst * sizeof(bool));
            for (uint32_t i = 0u; i < nint; ++i) ctx->pos_replaced[ipos[i]] = true;

            int32_t root_ids[16];
            bool all_ok = true;
            for (uint32_t g = 0u; g < ngroups; ++g) {
                PirOperand grp[SLP_MAX_VF];
                for (uint32_t k = 0u; k < vf; ++k) {
                    uint32_t idx = (stride == 1u) ? (g * vf + k) : (g + k * ngroups);
                    grp[k] = leaves[idx];
                }
                int32_t rid = slp_build_node(ctx, grp, vf, eb, ins->ty, vt, false, 0u);
                if (rid < 0 || ctx->nodes[rid].kind == SLP_NODE_GATHER ||
                    ctx->nodes[rid].kind == SLP_NODE_SPLAT) {
                    all_ok = false;
                    break;
                }
                root_ids[g] = rid;
            }
            if (!all_ok) continue;

            memset(ctx->lane_ext, 0, (size_t)SLP_MAX_NODES * (size_t)SLP_MAX_VF * sizeof(bool));
            uint32_t step_w = is_mm ? 2u : 1u;
            uint32_t ext_w  = pir_type_is_int(ins->ty) ? 2u : 1u;
            uint32_t red_sc = (nleaves - 1u) * step_w;
            uint32_t red_vc = (ngroups - 1u) * step_w + vf * ext_w + (vf - 1u) * step_w;
            if (!slp_compute_schedule_and_cost(ctx, root_ids, ngroups, (uint32_t)p,
                                               red_sc, red_vc, pir_type_is_int(ins->ty),
                                               ctx->lane_ext)) {
                continue;
            }
            uint32_t rflags = (rk == SLP_RED_FADD)
                            ? (ins->flags & (PIR_FLAG_FAST | PIR_FLAG_CONTRACT))
                            : PIR_FLAG_NONE;
            return slp_commit_block(ctx, root_ids, ngroups, (uint32_t)p, ctx->lane_ext, false,
                                    NULL, NULL, ins->results[0], rk, rflags);
        }
        }
    }
    return false;
}

static bool slp_block_has_candidates(const PirFunction *fn, const PirBlock *blk,
                                     bool *has_store_out, bool *has_red_out) {
    uint32_t real_ninst = 0u;
    uint32_t n_store = 0u;
    uint32_t n_red = 0u;
    uint32_t n_red64_both_val = 0u;
    for (uint32_t p = 0u; p < blk->insts.len; ++p) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[p]];
        if (pir_inst_is_dbg(ins)) continue;
        real_ninst++;
        if (ins->op == PIR_OP_STORE && (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
            n_store++;
        } else if (ins->op == PIR_OP_ADD ||
                   ins->op == PIR_OP_AND || ins->op == PIR_OP_OR || ins->op == PIR_OP_XOR ||
                   (ins->op == PIR_OP_FADD && (ins->flags & PIR_FLAG_FAST) != 0u)) {
            n_red++;
            if (ins->operand_count == 2u &&
                ins->operands[0].kind == PIR_OPER_VAL &&
                ins->operands[1].kind == PIR_OPER_VAL &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                (ins->ty.u.scalar == PIR_SCALAR_F64 || ins->ty.u.scalar == PIR_SCALAR_I64)) {
                n_red64_both_val++;
            }
        } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u &&
                   ins->ty.kind == PIR_TYPE_SCALAR && pir_type_is_int(ins->ty)) {
            n_red++;
            if (ins->operands[1].kind == PIR_OPER_VAL &&
                ins->operands[2].kind == PIR_OPER_VAL &&
                ins->ty.u.scalar == PIR_SCALAR_I64) {
                n_red64_both_val++;
            }
        }
    }
    if (real_ninst < 4u || real_ninst > 1536u) {
        *has_store_out = false;
        *has_red_out   = false;
        return false;
    }
    *has_store_out = (n_store >= 2u);
    *has_red_out   = (n_red >= 2u || n_red64_both_val >= 1u);
    return *has_store_out || *has_red_out;
}

typedef struct {
    int32_t  *val_def_pos;
    uint32_t  val_def_cap;
    uint32_t *use_cnt;
    bool      use_cnt_valid;
    SlpNode  *nodes;
    bool     *lane_ext;
    bool     *pos_in_tree;
    bool     *pos_replaced;
    uint32_t  pos_cap;
} SlpFnBufs;

static bool slp_optimize_block(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                               PirBlockId bid, SlpFnBufs *bufs) {
    bool any = false;
    for (uint32_t iter = 0u; iter < 24u; ++iter) {
        const PirBlock *blk = &fn->blocks.data[bid];
        bool has_store = false, has_red = false;
        if (!slp_block_has_candidates(fn, blk, &has_store, &has_red)) break;

        uint32_t ninst = blk->insts.len;
        uint32_t nvals = fn->values.len;
        if (!bufs->nodes) {
            bufs->nodes = (SlpNode *)malloc(SLP_MAX_NODES * sizeof(SlpNode));
            if (!bufs->nodes) abort();
        }
        if (!bufs->lane_ext) {
            bufs->lane_ext = (bool *)malloc((size_t)SLP_MAX_NODES * (size_t)SLP_MAX_VF * sizeof(bool));
            if (!bufs->lane_ext) abort();
        }
        if (nvals + 1u > bufs->val_def_cap) {
            uint32_t new_cap = nvals + 1u;
            int32_t *nv = (int32_t *)realloc(bufs->val_def_pos, new_cap * sizeof(int32_t));
            if (!nv) abort();
            for (uint32_t v = bufs->val_def_cap; v < new_cap; ++v) nv[v] = -1;
            bufs->val_def_pos = nv;
            bufs->val_def_cap = new_cap;
        }
        if (!bufs->use_cnt_valid) {
            free(bufs->use_cnt);
            bufs->use_cnt       = pir_fn_build_use_counts(fn);
            bufs->use_cnt_valid = true;
        }
        if (ninst > bufs->pos_cap) {
            free(bufs->pos_in_tree);
            free(bufs->pos_replaced);
            bufs->pos_in_tree  = (bool *)malloc(ninst * sizeof(bool));
            bufs->pos_replaced = (bool *)malloc(ninst * sizeof(bool));
            if (!bufs->pos_in_tree || !bufs->pos_replaced) abort();
            bufs->pos_cap = ninst;
        }

        SlpCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.mod          = mod;
        ctx.fn           = fn;
        ctx.target       = target;
        ctx.bid          = bid;
        ctx.ninst        = ninst;
        ctx.nvals        = nvals;
        ctx.val_def_pos  = bufs->val_def_pos;
        ctx.use_cnt      = bufs->use_cnt;
        ctx.nodes        = bufs->nodes;
        ctx.lane_ext     = bufs->lane_ext;
        ctx.pos_in_tree  = bufs->pos_in_tree;
        ctx.pos_replaced = bufs->pos_replaced;

        for (uint32_t p = 0u; p < ninst; ++p) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[p]];
            for (uint32_t r = 0u; r < pir_inst_result_count(ins); ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv != PIR_INVALID_ID && rv < nvals) {
                    ctx.val_def_pos[rv] = (int32_t)p;
                }
            }
        }

        bool changed = false;
        if (has_store) {
            changed = slp_try_store_seeds(&ctx);
        }
        if (!changed && has_red) {
            changed = slp_try_reduction_seeds(&ctx);
        }

        if (changed) {
            for (uint32_t v = 0u; v < bufs->val_def_cap; ++v) bufs->val_def_pos[v] = -1;
            bufs->use_cnt_valid = false;
            any = true;
        } else {
            for (uint32_t p = 0u; p < ninst; ++p) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[p]];
                for (uint32_t r = 0u; r < pir_inst_result_count(ins); ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv != PIR_INVALID_ID && rv < nvals) {
                        bufs->val_def_pos[rv] = -1;
                    }
                }
            }
            break;
        }
    }
    return any;
}

bool pir_opt_slp_vec(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!target || target->ptr_bytes != 8u || pir_target_prefer_vec_bits(target) < 128u) {
        return false;
    }
    if (fn->blocks.len == 0u || fn->values.len == 0u) return false;

    SlpFnBufs bufs;
    memset(&bufs, 0, sizeof(bufs));
    bool any = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (slp_optimize_block(mod, fn, target, b, &bufs)) {
            any = true;
        }
    }
    free(bufs.val_def_pos);
    free(bufs.use_cnt);
    free(bufs.nodes);
    free(bufs.lane_ext);
    free(bufs.pos_in_tree);
    free(bufs.pos_replaced);
    return any;
}
