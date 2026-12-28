/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_ISEL_COMMON_H
#define PIR_BACKEND_ISEL_COMMON_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "analysis/cfg.h"
#include "backend/mir.h"
#include "ir/ir.h"
#include "target/target.h"

/* =========================================================================
 * Scalar Type & MIR Emit Convenience Helpers
 * ========================================================================= */

static inline bool pir_isel_is_fp_type(PirType ty) {
    return ty.kind == PIR_TYPE_SCALAR &&
           (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64);
}

static inline PirOperand pir_isel_undef_to_zero_op(const PirOperand *op) {
    PirOperand z = *op;
    memset(&z.u, 0, sizeof(z.u));
    z.kind = (op->type.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(op->type.u.scalar))
             ? PIR_OPER_IMM_FLOAT : PIR_OPER_IMM_INT;
    return z;
}

/* =========================================================================
 * Immediate Evaluation
 * ========================================================================= */

uint64_t pir_isel_eval_imm_u64(const PirOperand *op);

static inline uint32_t pir_isel_eval_imm_u32(const PirOperand *op) {
    return (uint32_t)(pir_isel_eval_imm_u64(op) & 0xFFFFFFFFu);
}

static inline uint16_t pir_isel_eval_imm_u16(const PirOperand *op) {
    return (uint16_t)(pir_isel_eval_imm_u64(op) & 0xFFFFu);
}

/* =========================================================================
 * Float-to-Integer Mode & Exact IEEE-754 f64 Bounds (Single Source of Truth)
 * ========================================================================= */

typedef enum {
    PIR_FPTOI_SAT = 0,    /* Default (flagless): NaN->0, clamp to [sat_min, sat_max] */
    PIR_FPTOI_TRAP,       /* [trap]: trap on NaN or truncated value outside [min, max] */
    PIR_FPTOI_UNSAFE      /* [unsafe]: raw hardware conversion */
} PirFptoiMode;

typedef struct {
    uint64_t lo_f64_bits; /* Exact IEEE-754 f64 lower bound (excl if !lo_use_lt, incl if lo_use_lt) */
    uint64_t hi_f64_bits; /* Exact IEEE-754 f64 exclusive upper bound (out-of-range when x >= hi) */
    bool     lo_use_lt;   /* true => out-of-range when x < lo (signed i64 -2^63); false => x <= lo */
    uint64_t sat_min;     /* Sign-extended saturated minimum (0 for unsigned) */
    uint64_t sat_max;     /* Saturated maximum */
} PirFptoiBounds;

PirFptoiMode   pir_isel_fptoi_mode(uint32_t inst_flags);
PirFptoiBounds pir_isel_fptoi_bounds(bool is_signed, uint8_t dst_width);
/* Return exact IEEE-754 bounds in source FP format (f64 or f32). When src_is_f64 is false,
 * lo_f64_bits/hi_f64_bits hold zero-extended f32 bit patterns and lo_use_lt is adjusted
 * for f32->i32 (-2^31 exact). */
PirFptoiBounds pir_isel_fptoi_bounds_for_src(bool is_signed, uint8_t dst_w, bool src_is_f64);

/* =========================================================================
 * Comparison Opcode -> MCond Tables
 * ========================================================================= */

MCond pir_isel_icmp_to_mcond(PirOpcode op);
/* Maps PIR_OP_FCMP_* to (MCond, *out_unord: 0 = ordered, 1 = unordered). */
MCond pir_isel_fcmp_to_mcond(PirOpcode op, uint32_t *out_unord);

/* =========================================================================
 * Pre-Pass Analysis: Pure-DCE, Demanded-Bits (32-bit), & DIV/REM Pairing
 * ========================================================================= */

/* True if `inst` may trap at runtime (explicit trap flags or trapping DIV/REM/TRAP). */
static inline bool pir_isel_inst_can_trap(const PirInst *inst) {
    if ((inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
        return true;
    }
    switch ((unsigned)inst->op) {
        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            return (inst->flags & PIR_FLAG_UNSAFE) == 0u;
        case PIR_OP_TRAP:
            return true;
        default:
            return false;
    }
}

/* True if `inst` is pure and non-trapping so ISel pre-pass DCE may skip it when unused. */
bool pir_isel_is_pure_dce_op(const PirInst *inst);

/* Convergent backward 32-bit demanded-bits analysis.
 * Writes demanded bitmask per value in [0, fn->values.len) into `out_demanded`.
 * `val_alias` (optional) maps aliased values; `inst_skip` (optional) skips dead/aliased insts.
 * Falls back conservatively to 0xFFFFFFFFu for all values if the safety cap is exceeded. */
void pir_isel_compute_demanded_bits32(const PirFunction *fn,
                                      const PirValueId *val_alias,
                                      const uint8_t *inst_skip,
                                      uint32_t *out_demanded);

static inline bool pir_isel_demanded_within_bytes(const uint32_t *val_demanded,
                                                  uint32_t nv, PirValueId v,
                                                  uint8_t byte_width) {
    if (!val_demanded || v >= nv) return false;
    if (byte_width >= 4u) return true;
    uint32_t wmask = (byte_width == 1u) ? 0xFFu : (byte_width == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
    return (val_demanded[v] & ~wmask) == 0u;
}

/* True if an earlier DIV (`div_flags`) enforced at least as strong trap guards
 * (div-by-zero and signed INT_MIN/-1 overflow) as a later REM (`rem_flags`). */
bool pir_isel_div_rem_flags_compat(bool is_signed, uint32_t div_flags, uint32_t rem_flags);

/* =========================================================================
 * Call Signature & Multi-Return Helpers
 * ========================================================================= */

typedef struct {
    bool                  is_ind;
    uint32_t              nargs;
    bool                  is_variadic;
    uint32_t              fixed_count;
    PirType               ret_type;
    const PirParamDecl   *params;
    uint32_t              param_count;
    PirCabiRetInfo        cabi_ret;
    const PirFunction    *callee_fn;
    const PirSigDef      *callee_sig;
} PirCallSigInfo;

void     pir_isel_collect_call_sig(const PirModule *mod, const PirInst *inst,
                                   PirCallSigInfo *out);

/* =========================================================================
 * Per-Function Map Initialization (val_vreg, blk_map, RPO order, allocas)
 * ========================================================================= */

typedef enum {
    PIR_ISEL_ALLOCA_NONE = 0,
    PIR_ISEL_ALLOCA_BY_VAL,
    PIR_ISEL_ALLOCA_BY_INST
} PirIselAllocaMode;

/* Callback describing the MIR register class and byte width for a PIR value type.
 * Set *out_bytes = 0 to leave val_vreg[v] = MVREG_NONE (e.g., PIR_SCALAR_VOID). */
typedef void (*PirIselVregSpecFn)(PirType ty, MRegClass *out_rc, uint8_t *out_bytes);

typedef struct {
    MVReg    *val_vreg;
    uint32_t *alloca_slot;
    uint32_t *blk_map;
    uint32_t *blk_order;
    uint32_t  blk_order_len;
    uint32_t  rpo_len;
} PirIselFuncMaps;

void pir_isel_reorder_cfg_hot_cold(const PirModule *mod, const PirFunction *fn, PirCfg *cfg);

void pir_isel_init_func_maps(MFunc *mf, const PirFunction *fn,
                             PirIselVregSpecFn vreg_spec, bool use_rpo,
                             PirIselAllocaMode alloca_mode, uint32_t default_alloca_align,
                             PirIselFuncMaps *out);
void pir_isel_free_func_maps(PirIselFuncMaps *maps);

/* =========================================================================
 * Symbol Metadata Lookup (Single Source of Truth across all 17 ISels)
 * ========================================================================= */

typedef struct {
    bool is_func;
    bool is_tls;
    bool use_got;   /* EXTERN, WEAK, or unknown symbol */
    bool is_local;  /* PIR_LINK_INTERNAL */
} PirSymMeta;

PirSymMeta pir_isel_lookup_sym(const PirModule *mod, const char *name);

/* =========================================================================
 * Switch Case Decoding & Jump-Table Construction
 * (Switch planning policy lives in target/target.h: pir_target_plan_switch)
 * ========================================================================= */

uint64_t pir_isel_switch_case_u64(const PirSwitchCase *sc, PirType ty);
int64_t  pir_isel_switch_case_s64(const PirSwitchCase *sc, PirType ty);

/* Allocate, populate, and register an MJTable in mf from pre-resolved case_mblks. */
uint32_t pir_isel_build_jtable(MFunc *mf, const PirInst *inst, const PirSwitchPlan *plan,
                               uint32_t def_mblk, const uint32_t *case_mblks);

/* =========================================================================
 * Parallel-Copy Branch Argument Lowering
 * ========================================================================= */

typedef MVReg (*PirIselMatOpFn)(void *ctx, const PirOperand *op, uint32_t loc);

void     pir_isel_emit_branch_pcopy(MFunc *mf, const PirFunction *fn, uint32_t cur_mblk,
                                    const MVReg *val_vreg, const PirBranchTarget *bt,
                                    uint32_t loc, PirIselMatOpFn mat_op, void *mat_ctx);

uint32_t pir_isel_resolve_edge_target(MFunc *mf, const PirFunction *fn,
                                      const uint32_t *blk_map, uint32_t *cur_mblk,
                                      const MVReg *val_vreg, const PirBranchTarget *bt,
                                      MOpcode jmp_op, uint32_t loc,
                                      PirIselMatOpFn mat_op, void *mat_ctx);

/* =========================================================================
 * Shared Frame Lowering Utilities
 * ========================================================================= */

static inline uint64_t pir_frame_align_up_u64(uint64_t v, uint64_t a) {
    if (a <= 1u) return v;
    return (v + (a - 1u)) & ~(a - 1u);
}

static inline uint32_t pir_frame_popcount_u32(uint32_t x) {
    uint32_t c = 0u;
    while (x != 0u) {
        c += (x & 1u);
        x >>= 1u;
    }
    return c;
}

void pir_frame_layout_slots_neg(MFunc *mf, uint64_t *cur_depth, int64_t fp_bias,
                                uint32_t default_align, uint32_t max_align,
                                uint64_t small_first_bytes);

/* Shared post-RA frame CFG helpers (trampoline resolution, dominators, loop block weights). */
uint32_t pir_frame_resolve_tramp(const MFunc *mf, MOpcode op_jmp, uint32_t bid);
bool     pir_frame_blk_dominates(const MFunc *mf, MOpcode op_jmp, MOpcode op_ret,
                                 MOpcode op_trap, MOpcode op_switch,
                                 uint32_t dom_b, uint32_t target_b);
void     pir_frame_compute_blk_weights(const MFunc *mf, MOpcode op_jmp, MOpcode op_ret,
                                       MOpcode op_trap, MOpcode op_switch,
                                       uint32_t *weights);

/* Shared RV/MIPS frame-offset address & load/store helpers (MI_RV32_* opcodes). */
void pir_frame_emit_rv_add_off(MInstVec *out, uint8_t ptr_w, int64_t simm_min, int64_t simm_max,
                               MPReg dst, MPReg base, int64_t off, MPReg scratch, uint32_t loc);
void pir_frame_emit_rv_mem_off(MInstVec *out, uint8_t ptr_w, int64_t simm_min, int64_t simm_max,
                               bool is_load, bool is_fp, MPReg reg, MPReg base, int64_t off,
                               uint8_t width, bool is_signed, MPReg addr_scratch, uint32_t loc);

/* Shared SPARCv8 (32-bit) / SPARCv9 (64-bit) register-window frame lowering. */
bool pir_frame_lower_sparc(MFunc *mf, bool is_64);

/* Shared ARM64 movz/movn + movk immediate materialization (works for vregs or pregs). */
void pir_a64_emit_mov_imm(MInstVec *out, MOperand dst_def, MOperand dst_defuse,
                          uint64_t val, uint8_t width, uint32_t loc);

/* Shared Tier-1 fast-path leaf shrink-wrapping (ARM64, x86-64, RV64). */
#define PIR_SW_MPREG_NONE ((MPReg)0xFFu)
#define PIR_SW_MAX_B0     32u
#define PIR_SW_MAX_EARLY  8u
#define PIR_SW_MAX_COPIES 10u
#define PIR_SW_MAX_CHAIN  4u

typedef struct PirShrinkWrapSpec {
    const void *ctx;
    uint32_t    max_b0;
    uint32_t    max_early;
    uint32_t    max_copies;
    uint32_t    max_chain;
    uint32_t    max_gp_regs;
    MOpcode     mov_rr_op;
    bool        check_copy_width;
    MOpcode     uncond_br_op;
    uint8_t     uncond_br_width;
    MOpcode     li_retarget_op;
    MPReg       li_retarget_scratch;

    bool     (*is_fp_preg)(MPReg p);
    uint32_t (*reg_num)(MPReg p);
    bool     (*is_cs_gp)(MPReg p, const void *ctx);
    bool     (*is_cs_fp)(MPReg p, const void *ctx);
    bool     (*is_safe_arg_gp)(MPReg p, const void *ctx);
    bool     (*check_gp_reg)(MPReg p, bool is_def, MOpcode op, const void *ctx);
    bool     (*op_needs_64)(const MInst *ins, uint32_t op_idx);
    bool     (*inst_allowed)(const MInst *ins, bool allow_branch);
    bool     (*match_cond_br)(const MInst *ins, uint32_t *out_tgt_op_idx);
    bool     (*is_early_term)(const MInst *ins);
    bool     (*is_uncond_term)(MOpcode op);
    bool     (*reject_func_inst)(const MInst *ins);
    bool     (*reg_dead_on_entry)(const MFunc *mf, uint32_t blk_id, MPReg reg);
} PirShrinkWrapSpec;

bool pir_frame_try_shrink_wrap(MFunc *mf, const PirShrinkWrapSpec *spec,
                               uint32_t *out_prologue_blk, uint32_t *out_first_early_blk);

/* =========================================================================
 * Shared Integer Value-Extension & Signed-Load Analysis (64-bit / 32-bit ISel)
 * ========================================================================= */

enum {
    PIR_VPROP_ZEXT8       = 1u << 0, /* bits 8..63 known 0 */
    PIR_VPROP_ZEXT16      = 1u << 1, /* bits 16..63 known 0 */
    PIR_VPROP_ZEXT32      = 1u << 2, /* bits 32..63 known 0 */
    PIR_VPROP_SEXT8       = 1u << 3, /* bits 8..63 equal bit 7 */
    PIR_VPROP_SEXT16      = 1u << 4, /* bits 16..63 equal bit 15 */
    PIR_VPROP_SEXT32      = 1u << 5, /* bits 32..63 equal bit 31 */
    PIR_VPROP_U16_BOUNDED = 1u << 6  /* value known in [0, 65535] */
};

static inline bool pir_vprop_has_zext(uint8_t p, uint8_t w) {
    if (w == 1u) return (p & PIR_VPROP_ZEXT8)  != 0u;
    if (w == 2u) return (p & PIR_VPROP_ZEXT16) != 0u;
    if (w == 4u) return (p & PIR_VPROP_ZEXT32) != 0u;
    return true;
}

static inline bool pir_vprop_has_sext(uint8_t p, uint8_t w) {
    if (w == 1u) return (p & PIR_VPROP_SEXT8)  != 0u;
    if (w == 2u) return (p & PIR_VPROP_SEXT16) != 0u;
    if (w == 4u) return (p & PIR_VPROP_SEXT32) != 0u;
    return true;
}

/* Unified pre-ISel integer analysis bundle:
 *   - signed-load fusion (load_signed_ext[])
 *   - counted non-wrapping u8/i8/u16/i16 IV trunc/ext elimination & parallel IV dedup
 *   - demanded-bits dead subword sext/zext elision
 *   - fixed-point ZEXT/SEXT/U16_BOUNDED propagation
 * Callers map val_vreg[v] -> val_vreg[a.val_alias[v]], skip a.inst_fused[iid],
 * and check pir_vprop_has_{zext,sext}(a.props[a.val_alias[v]], w). */
typedef struct {
    uint32_t    nv;
    uint32_t    ni;
    PirValueId *val_alias;
    uint8_t    *inst_fused;
    uint8_t    *load_signed_ext;
    uint8_t    *props;
    uint32_t   *demanded;
} PirIselIntAnalysis;

void pir_isel_int_analysis_run(const PirFunction *fn, bool native_32bit_sext,
                               PirIselIntAnalysis *out);
void pir_isel_int_analysis_free(PirIselIntAnalysis *a);

/* =========================================================================
 * Shared Pre-RA MIR Counted-Loop Strength Reduction (32-bit & 64-bit)
 * ========================================================================= */

typedef struct {
    MOpcode op_j;          /* Unconditional jump (MI_RV32_J, MI_T2_B, MI_PPC_B) */
    MOpcode op_bcc;        /* Reg-reg conditional branch (MI_RV32_BCC, MI_T2_BC, MI_PPC_BC) */
    MOpcode op_bci;        /* Reg-imm conditional branch (MI_T2_BCI or MI_NOP) */
    MOpcode op_br_z;       /* Branch-if-zero (MI_T2_BR_Z or MI_NOP) */
    MOpcode op_br_nz;      /* Branch-if-nonzero (MI_T2_BR_NZ or MI_NOP) */
    MOpcode op_switch_tbl; /* Switch jump table (MI_RV32_SWITCH_TBL, MI_T2_SWITCH_TBL, MI_PPC_SWITCH_TBL) */
    MOpcode op_li;         /* Load immediate (MI_RV32_LI, MI_T2_LI, MI_PPC_LI) */
    MOpcode op_add;        /* Pointer-width reg+reg add */
    MOpcode op_addi;       /* Pointer-width reg+imm add */
    MOpcode op_slli;       /* Pointer-width shift-left imm */
    MOpcode op_mul;        /* Pointer-width reg*reg mul */
    MOpcode op_seqz;       /* Set-if-zero (MI_RV32_SEQZ or MI_NOP) */
    MOpcode op_cmpi_set;   /* Compare-imm-and-set (MI_T2_CMPI_SET or MI_NOP) */
    MPReg   zero_preg;     /* Hardwired zero preg for op_bcc guard (RV32_ZERO/MIPS_ZERO/MREG_NONE) */
    uint8_t bcc_cond_op;   /* Operand index of MCond in op_bcc (0 for RV32/MIPS/PPC, 2 for SPARC/s390x) */
    uint8_t bcc_lhs_op;    /* Operand index of LHS vreg in op_bcc (1 for RV32/MIPS, 0 for SPARC/s390x) */
    uint8_t bcc_rhs_op;    /* Operand index of RHS vreg in op_bcc (2 for RV32/MIPS, 1 for SPARC/s390x) */
    uint8_t ptr_width;     /* Pointer width in bytes (0 => 4u for legacy 32-bit callers, 8u for 64-bit) */
    MOpcode op_cmp;        /* Optional separate compare op immediately before op_bcc (MI_PPC_CMPW or MI_NOP) */
    MOpcode op_cmpi;       /* Optional separate compare-imm op before op_bcc (MI_PPC_CMPWI or MI_NOP) */
    MOpcode op_cmpl;       /* Optional separate unsigned compare op before op_bcc (MI_PPC_CMPLW or MI_NOP) */
    MOpcode op_cmpli;      /* Optional separate unsigned compare-imm op before op_bcc (MI_PPC_CMPLWI or MI_NOP) */
} PirMirLsr32Ops;

void pir_mir_opt_lsr32(MFunc *mf, const PirMirLsr32Ops *ops,
                       const uint8_t *vreg_u16_bounded, uint32_t init_vregs);

/* =========================================================================
 * Shared Post-RA Local Peephole & Branch-Inversion Pass
 * ========================================================================= */

typedef bool (*PirPostRaIsPureFn)(const MInst *ins);

typedef struct {
    MOpcode           op_j;           /* Unconditional jump */
    MOpcode           op_bcc;         /* Conditional branch (reg-reg or CC-based) */
    uint8_t           bcc_cond_op;    /* MCond operand index in op_bcc */
    uint8_t           bcc_tgt_op;     /* MOP_BLOCK operand index in op_bcc */
    MOpcode           op_bci;         /* Optional reg-imm cond branch (or MI_NOP) */
    uint8_t           bci_cond_op;    /* MCond operand index in op_bci */
    uint8_t           bci_tgt_op;     /* MOP_BLOCK operand index in op_bci */
    MOpcode           op_br_z;        /* Optional branch-if-zero (or MI_NOP) */
    MOpcode           op_br_nz;       /* Optional branch-if-nonzero (or MI_NOP) */
    MOpcode           op_mov;         /* GP reg-to-reg move */
    MOpcode           op_addi;        /* GP reg+imm add (0-imm folding when width == ptr_width) */
    uint8_t           ptr_width;      /* Pointer width in bytes (4u or 8u) */
    PirPostRaIsPureFn is_pure;        /* Returns true if ins has no side effects and only defines ops[0] */
} PirPostRaOps;

void pir_mir_post_ra_opt(MFunc *mf, const PirPostRaOps *ops);

/* Post-RA intra-block bidirectional redundant-move elimination (regalloc2-style).
 * Eliminates redundant forward, reverse round-trip, and transitive reg-to-reg
 * moves on ARM64, x86-64, RV64, RV32, and Thumb-2 (excludes Thumb-1). */
void pir_mir_elim_redundant_moves(MFunc *mf, PirArch arch);

/* =========================================================================
 * Shared Target-Independent 128-bit Vector SIMD ISel Helpers (MI_VEC_*)
 * ========================================================================= */

static inline MVecArr pir_isel_vec_to_arr(PirVecType v) {
    switch (v) {
        case PIR_VEC_V8I8:   return MARR_8B;
        case PIR_VEC_V4I16:  return MARR_4H;
        case PIR_VEC_V2I32:
        case PIR_VEC_V2F32:  return MARR_2S;
        case PIR_VEC_V16I8:  return MARR_16B;
        case PIR_VEC_V8I16:  return MARR_8H;
        case PIR_VEC_V4I32:
        case PIR_VEC_V4F32:  return MARR_4S;
        case PIR_VEC_V2I64:
        case PIR_VEC_V2F64:  return MARR_2D;
        case PIR_VEC_V32I8:  return MARR_32B;
        case PIR_VEC_V16I16: return MARR_16H;
        case PIR_VEC_V8I32:
        case PIR_VEC_V8F32:  return MARR_8S;
        case PIR_VEC_V4I64:
        case PIR_VEC_V4F64:  return MARR_4D;
        case PIR_VEC_V64I8:  return MARR_64B;
        case PIR_VEC_V32I16: return MARR_32H;
        case PIR_VEC_V16I32:
        case PIR_VEC_V16F32: return MARR_16S;
        case PIR_VEC_V8I64:
        case PIR_VEC_V8F64:  return MARR_8D;
        case PIR_VEC_NONE:   return MARR_NONE;
    }
    return MARR_NONE;
}

static inline uint8_t pir_isel_vec_arr_elem_bytes(MVecArr arr) {
    switch (arr) {
        case MARR_8B:  case MARR_16B: case MARR_32B: case MARR_64B: return 1u;
        case MARR_4H:  case MARR_8H:  case MARR_16H: case MARR_32H: return 2u;
        case MARR_2S:  case MARR_4S:  case MARR_8S:  case MARR_16S: return 4u;
        case MARR_2D:  case MARR_4D:  case MARR_8D:                 return 8u;
        case MARR_NONE:                                             return 4u;
    }
    return 4u;
}

static inline uint8_t pir_isel_vec_arr_lanes(MVecArr arr) {
    switch (arr) {
        case MARR_8B:   return 8u;
        case MARR_4H:   return 4u;
        case MARR_2S:   return 2u;
        case MARR_16B:  return 16u;
        case MARR_8H:   return 8u;
        case MARR_4S:   return 4u;
        case MARR_2D:   return 2u;
        case MARR_32B:  return 32u;
        case MARR_16H:  return 16u;
        case MARR_8S:   return 8u;
        case MARR_4D:   return 4u;
        case MARR_64B:  return 64u;
        case MARR_32H:  return 32u;
        case MARR_16S:  return 16u;
        case MARR_8D:   return 8u;
        case MARR_NONE: return 4u;
    }
    return 4u;
}

static inline uint8_t pir_isel_vec_arr_mem_bytes(MVecArr arr) {
    switch (arr) {
        case MARR_8B:  case MARR_4H:  case MARR_2S:
            return 8u;
        case MARR_16B: case MARR_8H:  case MARR_4S: case MARR_2D: case MARR_NONE:
            return 16u;
        case MARR_32B: case MARR_16H: case MARR_8S: case MARR_4D:
            return 32u;
        case MARR_64B: case MARR_32H: case MARR_16S: case MARR_8D:
            return 64u;
    }
    return 16u;
}

typedef void (*PirVecScalarDivRemFn)(void *ctx, PirOpcode op, PirType el_ty, uint32_t flags,
                                     MVReg la, MVReg lb, MVReg dst, uint32_t loc);
typedef void (*PirVecScalarFptoiFn)(void *ctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                    uint32_t flags, MVReg src, MVReg dst, uint32_t loc);
typedef void (*PirVecScalarItofpFn)(void *ctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                    MVReg src, MVReg dst, uint32_t loc);

typedef struct {
    MFunc               *mf;
    const PirFunction   *fn;
    uint32_t            *cur_mblk;
    void                *ctx;
    PirIselMatOpFn       mat_op;
    PirVecScalarDivRemFn emit_scalar_div_rem;
    PirVecScalarFptoiFn  emit_scalar_fptoi;
    PirVecScalarItofpFn  emit_scalar_itofp;
} PirVecIselHooks;

/* Lower any PIR instruction involving PIR_TYPE_VECTOR (except LOAD/STORE/CALL/RET) into MI_VEC_*.
 * Returns true if handled, false if caller should handle as scalar. */
bool pir_isel_emit_vec_inst(const PirVecIselHooks *h, const PirInst *inst,
                            MVReg dst0, uint32_t loc);

/* Shared PIR pattern matchers (ARM64 & x86-64 ISel). */
bool pir_isel_is_already_zext_subword(const PirFunction *fn, const uint8_t *load_sign_ext,
                                      const PirOperand *op, PirType ty);
bool pir_isel_try_match_vec_abs(const PirFunction *fn, const uint32_t *val_uses,
                                PirBlockId bid, const PirInst *sel, uint32_t allowed_vt_mask,
                                PirInstId *out_cmp_id, PirInstId *out_neg_id,
                                PirOperand *out_d);
bool pir_isel_try_match_vec_u8_sad(const PirFunction *fn, const uint32_t *val_uses,
                                   PirBlockId bid, const PirOperand *d_op,
                                   PirInstId *out_sub_id, PirInstId *out_za_id,
                                   PirInstId *out_zb_id, PirOperand *out_a8,
                                   PirOperand *out_b8);

/* =========================================================================
 * Shared Cross-Block Constant ptr_add Chain Decomposition
 * ========================================================================= */

#define PIR_ISEL_PTR_CHAIN_MAX 8u

typedef struct {
    PirValueId base_val;                        /* Root SSA pointer value after peeling */
    int64_t    disp;                            /* Accumulated constant byte displacement */
    uint32_t   steps;                           /* Number of const ptr_add instructions peeled */
    PirInstId  chain_iids[PIR_ISEL_PTR_CHAIN_MAX]; /* Peeled ptr_add IDs, outermost [0] to innermost */
} PirIselConstPtrChain;

typedef bool (*PirIselPtrStopFn)(PirValueId v, void *user);
typedef bool (*PirIselDispFitsFn)(int64_t disp, void *user);

/* Evaluate PIR_OP_PTR_ADD constant immediate offset with PIR sign-extension semantics. */
int64_t pir_isel_eval_ptr_add_imm(const PirInst *pa);

/* Trace a chain of dominating `ptr_add(val, const_imm)` instructions across blocks,
 * finding the deepest prefix whose accumulated displacement satisfies [min_disp, max_disp]
 * (and optional `fits_fn`) and whose root `base_val` is safe to reference.
 * Optional `val_alias` canonicalizes aliased values; optional `val_def_inst` overrides
 * `fn->values.data[v].def_inst`; optional `stop_at` stops peeling before `v`. */
void pir_isel_trace_const_ptr_chain(const PirFunction *fn,
                                    const PirValueId *val_alias,
                                    const PirInstId *val_def_inst,
                                    PirValueId ptr_val,
                                    int64_t min_disp, int64_t max_disp,
                                    PirIselPtrStopFn stop_at,
                                    PirIselDispFitsFn fits_fn,
                                    void *user,
                                    PirIselConstPtrChain *out);

/* =========================================================================
 * Shared Shifted-Operand & Bitwise-Complement ALU Fusion Matchers
 * (Used by Thumb-2, ARM32, ARM64, LoongArch64, etc.)
 * ========================================================================= */

typedef enum {
    PIR_ISEL_SHIFT_NONE = 0,
    PIR_ISEL_SHIFT_LSL  = 1,
    PIR_ISEL_SHIFT_LSR  = 2,
    PIR_ISEL_SHIFT_ASR  = 3,
    PIR_ISEL_SHIFT_ROR  = 4
} PirIselShiftKind;

enum {
    PIR_ISEL_SH_LSL = 1u << 1,
    PIR_ISEL_SH_LSR = 1u << 2,
    PIR_ISEL_SH_ASR = 1u << 3,
    PIR_ISEL_SH_ROR = 1u << 4
};

typedef struct {
    PirIselShiftKind kind;
    uint8_t          amount;
    PirInstId        shift_iid;
    PirOperand       src_op;
} PirIselShiftMatch;

typedef struct {
    PirInstId  or_iid;
    PirInstId  shr_iid;
    PirInstId  shl_iid;
    PirOperand shr_src;
    PirOperand shl_src;
    uint8_t    shr_amt;
    uint8_t    shl_amt;
} PirIselDisjointOrMatch;

/* Match single-use same-block bitwise complement: `xor(y, -1)` or `not(y)`.
 * Optional `inst_fused`/`is_fusion_root` (as uint8_t or bool via byte arrays)
 * enforce single-owner fusion when `check_fused == false`, or verify committed
 * fusion when `check_fused == true`. */
bool pir_isel_match_bitnot_operand(const PirFunction *fn,
                                   const uint32_t *val_uses,
                                   const uint8_t *inst_fused,
                                   const uint8_t *is_fusion_root,
                                   bool check_fused,
                                   PirBlockId bid,
                                   const PirOperand *op,
                                   PirType expected_ty,
                                   PirInstId *out_not_iid,
                                   PirOperand *out_src);

/* Match same-block constant shift/rotate (`shl`/`shr`/`sar`/`rotr`/`rotl`, normalizing
 * `rotl(x, k)` to `ROR(bits - k)`) with shift amount in `[1, bits - 1]`. */
bool pir_isel_match_const_shift_operand(const PirFunction *fn,
                                        const uint32_t *val_uses,
                                        const uint8_t *inst_fused,
                                        const uint8_t *is_fusion_root,
                                        bool check_fused,
                                        PirBlockId bid,
                                        const PirOperand *op,
                                        PirType expected_ty,
                                        uint32_t max_uses,
                                        uint32_t allowed_mask,
                                        PirIselShiftMatch *out);

/* Match single-use same-block disjoint shift-OR: `or(shr(u, k), shl(v, m))` where
 * `1 <= k < bits`, `1 <= m < bits`, `k + m >= bits` (bits are strictly disjoint, so
 * `z ^ (shr(u, k) | shl(v, m)) == (z ^ shr(u, k)) ^ shl(v, m)`). */
bool pir_isel_match_disjoint_shift_or(const PirFunction *fn,
                                      const uint32_t *val_uses,
                                      const uint8_t *inst_fused,
                                      const uint8_t *is_fusion_root,
                                      bool check_fused,
                                      PirBlockId bid,
                                      const PirOperand *op,
                                      PirType expected_ty,
                                      PirIselDisjointOrMatch *out);

/* =========================================================================
 * Generalized Post-RA Machine Switch Dispatch Tail-Duplication
 * ========================================================================= */

typedef struct {
    MOpcode  op_jmp;        /* Unconditional branch with ops[0] = MOP_BLOCK */
    MOpcode  op_switch_tbl; /* Jump-table indirect dispatch opcode */
    bool     (*is_forbidden_disp)(const MInst *ins);
    bool     (*is_forbidden_guard)(const MInst *ins);
    bool     (*is_cond_br)(const MInst *ins, uint32_t *tgt_op_idx);
    void     (*invert_cond_br)(MInst *ins);
    uint32_t max_disp_insts;        /* Default 16 if 0 */
    uint32_t max_guard_insts;       /* Default 6 if 0 */
    uint32_t max_func_cloned_insts; /* Default 2400 (64-bit) / 1024 (32-bit) if 0 */
    bool     allow_cond_br_dup;     /* Also invert `cond_br target [; jmp other]` into fallthrough dup */
    bool     allow_two_guards;      /* Also recognize 2-guard chains G1 -> G2 -> D */
} PirMirTailDupOps;

/* Tail-duplicate small straight-line switch-table dispatch blocks (optionally
 * preceded by 1 or 2 tiny guard blocks) into unconditional `jmp` and optional
 * conditional-branch predecessors on out-of-line shared-jtable backends. */
void pir_mir_tail_dup_switches(MFunc *mf, const PirMirTailDupOps *ops);

#endif /* PIR_BACKEND_ISEL_COMMON_H */
