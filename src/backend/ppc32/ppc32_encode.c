/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PowerPC 32-bit Big-Endian (SysV SVR4) Direct ELF32 Machine-Code Encoder.
 *
 * Mirrors src/backend/ppc32/ppc32_asm.c including post-RA GP+FP liveness,
 * dead pure-instruction elimination, local load-use hazard scheduling,
 * indexed load/store fusion, record-form CR0 elision, rlwinm shift-and-mask
 * fusion, branch inversion / fallthrough elision, single-predecessor copy
 * trampoline inlining, branch relaxation, .rodata FP constant pools, and
 * PC-relative .rodata switch jump tables.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard PowerPC 32-bit ELF32 RELA relocation types (EM_PPC = 20) */
#define R_PPC_ADDR16_LO   4u
#define R_PPC_ADDR16_HA   6u
#define R_PPC_REL24       10u
#define R_PPC_TPREL16_LO  70u
#define R_PPC_TPREL16_HA  72u

typedef enum {
    PPC32_FIX_BC14 = 0,
    PPC32_FIX_B24,
    PPC32_FIX_JT_ENTRY_REL32,
} Ppc32FixKind;

typedef struct {
    Ppc32FixKind kind;
    uint32_t     sec_idx;
    uint64_t     pos;
    uint32_t     target_b;
    uint32_t     jt_sym; /* .rodata jump table symbol for REL32 entries */
} Ppc32Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    Ppc32Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    PirConstPool         cpool;
    uint32_t            *cpool_syms;
    uint32_t             cpool_syms_cap;
} Ppc32EncCtx;

static uint32_t gp_num(MPReg p) { return (uint32_t)(ppc_reg_num(p) & 31u); }
static uint32_t fp_num(MPReg p) { return (uint32_t)(ppc_reg_num(p) & 31u); }
static uint32_t redir_blk(const Ppc32EncCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}
static uint64_t cur_pos(const Ppc32EncCtx *ctx) { return ctx->obj->secs[ctx->cur_sec].len; }
static void emit32(Ppc32EncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32_be(ctx->obj, ctx->cur_sec, w);
}

static void add_fixup(Ppc32EncCtx *ctx, Ppc32FixKind k, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b, uint32_t jt_sym) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Ppc32Fixup *nf = (Ppc32Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Ppc32Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Ppc32Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->jt_sym   = jt_sym;
}

/* =========================================================================
 * Core PowerPC 32-bit Instruction Encoders (32-bit Big-Endian words)
 * ========================================================================= */

static uint32_t ppc_d(uint32_t op, uint32_t rd_rs, uint32_t ra, int32_t imm16) {
    return ((op & 0x3Fu) << 26u)
         | ((rd_rs & 0x1Fu) << 21u)
         | ((ra & 0x1Fu) << 16u)
         | ((uint32_t)imm16 & 0xFFFFu);
}

static uint32_t ppc_x(uint32_t op, uint32_t a, uint32_t b, uint32_t c,
                      uint32_t xo, uint32_t rc) {
    return ((op & 0x3Fu) << 26u)
         | ((a & 0x1Fu) << 21u)
         | ((b & 0x1Fu) << 16u)
         | ((c & 0x1Fu) << 11u)
         | ((xo & 0x3FFu) << 1u)
         | (rc & 1u);
}

static uint32_t ppc_m(uint32_t rs, uint32_t ra, uint32_t sh,
                      uint32_t mb, uint32_t me, uint32_t rc) {
    return (21u << 26u)
         | ((rs & 0x1Fu) << 21u)
         | ((ra & 0x1Fu) << 16u)
         | ((sh & 0x1Fu) << 11u)
         | ((mb & 0x1Fu) << 6u)
         | ((me & 0x1Fu) << 1u)
         | (rc & 1u);
}

static uint32_t ppc_a(uint32_t op, uint32_t frd, uint32_t fra, uint32_t frb,
                      uint32_t frc, uint32_t xo, uint32_t rc) {
    return ((op & 0x3Fu) << 26u)
         | ((frd & 0x1Fu) << 21u)
         | ((fra & 0x1Fu) << 16u)
         | ((frb & 0x1Fu) << 11u)
         | ((frc & 0x1Fu) << 6u)
         | ((xo & 0x1Fu) << 1u)
         | (rc & 1u);
}

static uint32_t ppc_i(int32_t delta, uint32_t lk) {
    return (18u << 26u) | ((uint32_t)delta & 0x03FFFFFCu) | (lk & 1u);
}

static uint32_t ppc_b(uint32_t bo, uint32_t bi, int32_t delta) {
    return (16u << 26u)
         | ((bo & 0x1Fu) << 21u)
         | ((bi & 0x1Fu) << 16u)
         | ((uint32_t)delta & 0xFFFCu);
}

/* Common fixed-word encodings */
#define PPC_INSN_SYNC      0x7C0004ACu
#define PPC_INSN_LWSYNC    0x7C2004ACu
#define PPC_INSN_ISYNC     0x4C00012Cu
#define PPC_INSN_BLR       0x4E800020u
#define PPC_INSN_BCTR      0x4E800420u
#define PPC_INSN_BCTRL     0x4E800421u
#define PPC_INSN_TRAP      0x7FE00008u /* tw 31, 0, 0 */
#define PPC_INSN_CRXOR_6   0x4CC63182u /* crxor 6, 6, 6 */
#define PPC_INSN_CREQV_6   0x4CC63242u /* creqv 6, 6, 6 */

static void enc_li32(Ppc32EncCtx *ctx, uint32_t rd, int32_t v) {
    if (v >= -32768 && v <= 32767) {
        emit32(ctx, ppc_d(14u, rd, 0u, v)); /* li rd, v */
    } else {
        uint32_t u = (uint32_t)v;
        int32_t hi = (int32_t)(int16_t)(u >> 16u);
        uint32_t lo = u & 0xFFFFu;
        emit32(ctx, ppc_d(15u, rd, 0u, hi)); /* lis rd, hi */
        if (lo != 0u) {
            emit32(ctx, ppc_d(24u, rd, rd, (int32_t)lo)); /* ori rd, rd, lo */
        }
    }
}

static void ppc_cond_bo_bi(MCond c, uint32_t *out_bo, uint32_t *out_bi) {
    switch (c) {
        case MCOND_EQ:                               *out_bo = 12u; *out_bi = 2u; return;
        case MCOND_NE:                               *out_bo = 4u;  *out_bi = 2u; return;
        case MCOND_LT: case MCOND_CC: case MCOND_MI: *out_bo = 12u; *out_bi = 0u; return;
        case MCOND_GE: case MCOND_CS: case MCOND_PL: *out_bo = 4u;  *out_bi = 0u; return;
        case MCOND_GT: case MCOND_HI:                *out_bo = 12u; *out_bi = 1u; return;
        case MCOND_LE: case MCOND_LS:                *out_bo = 4u;  *out_bi = 1u; return;
        case MCOND_VS: case MCOND_P:                 *out_bo = 12u; *out_bi = 3u; return;
        case MCOND_VC: case MCOND_NP:                *out_bo = 4u;  *out_bi = 3u; return;
    }
    *out_bo = 12u;
    *out_bi = 2u;
}

static void enc_b_blk(Ppc32EncCtx *ctx, uint32_t dst_blk) {
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, ppc_i(0, 0u));
    add_fixup(ctx, PPC32_FIX_B24, ctx->cur_sec, pos, dst_blk, 0u);
}

static void enc_bc_blk(Ppc32EncCtx *ctx, MCond c, uint32_t dst_blk) {
    uint32_t bo = 12u, bi = 2u;
    ppc_cond_bo_bi(c, &bo, &bi);
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, ppc_b(bo, bi, 0));
        add_fixup(ctx, PPC32_FIX_BC14, ctx->cur_sec, pos, dst_blk, 0u);
    } else {
        /* Inverted conditional branch skipping over unconditional 4-byte `b dst_blk` (+8). */
        emit32(ctx, ppc_b(bo ^ 8u, bi, 8));
        enc_b_blk(ctx, dst_blk);
    }
}

static void enc_bdnz_blk(Ppc32EncCtx *ctx, uint32_t dst_blk) {
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, ppc_b(16u, 0u, 0)); /* bdnz */
        add_fixup(ctx, PPC32_FIX_BC14, ctx->cur_sec, pos, dst_blk, 0u);
    } else {
        emit32(ctx, ppc_b(18u, 0u, 8)); /* bdz +8 */
        enc_b_blk(ctx, dst_blk);
    }
}

static uint32_t get_fp_const_sym(Ppc32EncCtx *ctx, uint64_t bits, uint8_t width) {
    uint32_t old_len = ctx->cpool.len;
    uint32_t cid = pir_const_pool_add(&ctx->cpool, bits, width);
    if (cid < old_len) {
        return ctx->cpool_syms[cid];
    }
    if (cid >= ctx->cpool_syms_cap) {
        uint32_t nc = ctx->cpool_syms_cap ? ctx->cpool_syms_cap * 2u : 16u;
        while (nc <= cid) nc *= 2u;
        uint32_t *ns = (uint32_t *)realloc(ctx->cpool_syms, (size_t)nc * sizeof(uint32_t));
        if (!ns) abort();
        ctx->cpool_syms     = ns;
        ctx->cpool_syms_cap = nc;
    }
    uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
    uint32_t align  = (width == 4u) ? 4u : 8u;
    pir_obj_sec_align(ctx->obj, ro_sec, align);
    uint64_t off = ctx->obj->secs[ro_sec].len;
    if (width == 4u) {
        pir_obj_emit_u32_be(ctx->obj, ro_sec, (uint32_t)(bits & 0xFFFFFFFFu));
    } else {
        pir_obj_emit_u64_be(ctx->obj, ro_sec, bits);
    }
    char lbl[64];
    snprintf(lbl, sizeof(lbl), ".LFC%u_%u", ctx->cur_fn_idx, cid);
    uint32_t sym = pir_obj_define_sym(ctx->obj, lbl, true, ro_sec, off,
                                      (uint64_t)width, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
    ctx->cpool_syms[cid] = sym;
    return sym;
}

/* =========================================================================
 * Exact Post-RA GP + FP Liveness Analysis (matches ppc32_asm.c)
 * ========================================================================= */

typedef struct {
    uint32_t gp;
    uint32_t fp;
} PpcLiveMask;

#define PPC_CALLEE_GP_MASK (0xFFFFC000u | (1u << 1u))
#define PPC_CALLEE_FP_MASK (0xFFFFC000u)
#define PPC_CALL_CLOB_GP   ((1u << 0u) | 0x00001FF8u)
#define PPC_CALL_CLOB_FP   (0x00003FFFu)
#define PPC_CALL_ARG_GP    (0x000007F8u | (1u << 1u))
#define PPC_CALL_ARG_FP    (0x000001FEu)

static PpcLiveMask ppc32_ret_live_mask(const MFunc *mf) {
    PpcLiveMask m;
    m.gp = PPC_CALLEE_GP_MASK;
    m.fp = PPC_CALLEE_FP_MASK;
    if (!mf->pir_fn) {
        m.gp |= (1u << 3u) | (1u << 4u);
        m.fp |= (1u << 1u);
        return m;
    }
    if (mf->pir_fn->ret_count >= 2u || mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        m.gp |= 0x000007F8u;
        m.fp |= (1u << 1u) | (1u << 2u);
        return m;
    }
    PirType rt = mf->pir_fn->ret_type;
    if (rt.kind == PIR_TYPE_SCALAR) {
        switch (rt.u.scalar) {
            case PIR_SCALAR_VOID:
                return m;
            case PIR_SCALAR_F16:
            case PIR_SCALAR_F32:
            case PIR_SCALAR_F64:
                m.fp |= (1u << 1u);
                return m;
            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_I32:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_VALIST:
                m.gp |= (1u << 3u);
                return m;
            case PIR_SCALAR_I64:
                m.gp |= (1u << 3u) | (1u << 4u);
                return m;
            case PIR_SCALAR_I128:
                m.gp |= 0x00000078u;
                return m;
        }
    }
    m.gp |= 0x000007F8u;
    m.fp |= (1u << 1u) | (1u << 2u);
    return m;
}

static bool ppc32_inst_reads_cr0(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_BC:
            return ins->aux_id == 0u;
        case MI_PPC_SETCC:
        case MI_PPC_CROR:
            return true;
        default:
            return false;
    }
}

static bool ppc32_inst_writes_cr0(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_ANDI:
        case MI_PPC_CMPW:
        case MI_PPC_CMPWI:
        case MI_PPC_CMPLW:
        case MI_PPC_CMPLWI:
        case MI_PPC_FCMPU:
        case MI_PPC_CROR:
        case MI_PPC_CALL:
        case MI_PPC_CALL_IND:
        case MI_PPC_ATOMIC_RMW:
        case MI_PPC_ATOMIC_CAS:
        case MI_PPC_SWITCH_TBL:
            return true;
        default:
            return false;
    }
}

static void ppc32_inst_use_def(const MInst *ins, const MFunc *mf,
                               PpcLiveMask *out_use, PpcLiveMask *out_def) {
    uint32_t ugp = 0u, ufp = 0u, dgp = 0u, dfp = 0u;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_PPC_B:
        case MI_PPC_BC:
        case MI_PPC_CROR:
        case MI_PPC_SYNC:
        case MI_PPC_TRAP:
            break;

        case MI_PPC_RET: {
            PpcLiveMask rm = ppc32_ret_live_mask(mf);
            ugp = rm.gp;
            ufp = rm.fp;
            break;
        }

        case MI_PPC_LI:
        case MI_PPC_MFLR:
        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR:
        case MI_PPC_SETCC:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MTLR:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MOV_SP:
            if (ins->aux_id == 0u) {
                dgp |= (1u << gp_num(ins->ops[0].u.preg));
                ugp |= (1u << 1u);
            } else {
                ugp |= (1u << gp_num(ins->ops[0].u.preg));
                dgp |= (1u << 1u);
            }
            break;

        case MI_PPC_STWU:
            ugp |= (1u << 1u);
            dgp |= (1u << 1u);
            break;

        case MI_PPC_MR:
        case MI_PPC_NEG:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ADDI:
        case MI_PPC_MULLI:
        case MI_PPC_ANDI:
        case MI_PPC_ORI:
        case MI_PPC_XORI:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ADD:   case MI_PPC_SUB:   case MI_PPC_MULLW:
        case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW:  case MI_PPC_DIVWU:
        case MI_PPC_AND:   case MI_PPC_OR:    case MI_PPC_XOR: case MI_PPC_NOR:
        case MI_PPC_SLW:   case MI_PPC_SRW:   case MI_PPC_SRAW:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            ugp |= (1u << gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_CMPW:
        case MI_PPC_CMPLW:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CMPWI:
        case MI_PPC_CMPLWI:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_LD:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            if (ins->aux_id == 2u) {
                dgp |= (1u << gp_num(ins->ops[1].u.preg));
            }
            break;

        case MI_PPC_ST:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            if (ins->aux_id == 2u) {
                dgp |= (1u << gp_num(ins->ops[1].u.preg));
            }
            break;

        case MI_PPC_FLD:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_FST:
            ufp |= (1u << fp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_FMR:
        case MI_PPC_FNEG:
        case MI_PPC_FABS:
        case MI_PPC_FSQRT:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            ufp |= (1u << fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_LOAD_IMM_FP:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            dgp |= (1u << 12u);
            break;

        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            ufp |= (1u << fp_num(ins->ops[1].u.preg));
            ufp |= (1u << fp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_FCMPU:
            ufp |= (1u << fp_num(ins->ops[0].u.preg));
            ufp |= (1u << fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CALL:
            ugp |= PPC_CALL_ARG_GP;
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_CALL_IND:
            ugp |= PPC_CALL_ARG_GP | (1u << gp_num(ins->ops[0].u.preg));
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_ATOMIC_RMW:
            dgp |= (1u << gp_num(ins->ops[0].u.preg)) | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << gp_num(ins->ops[1].u.preg)) | (1u << gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_ATOMIC_CAS:
            dgp |= (1u << gp_num(ins->ops[0].u.preg)) | (1u << gp_num(ins->ops[1].u.preg))
                 | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << gp_num(ins->ops[2].u.preg)) | (1u << gp_num(ins->ops[3].u.preg))
                 | (1u << gp_num(ins->ops[4].u.preg));
            break;

        case MI_PPC_SWITCH_TBL:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            dgp |= (1u << 11u) | (1u << 12u);
            break;

        default:
            ugp = 0xFFFFFFFFu;
            ufp = 0xFFFFFFFFu;
            break;
    }
    out_use->gp = ugp;
    out_use->fp = ufp;
    out_def->gp = dgp;
    out_def->fp = dfp;
}

static bool ppc32_inst_is_pure(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_LI:
        case MI_PPC_MR:
        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR:
        case MI_PPC_ADD:
        case MI_PPC_SUB:
        case MI_PPC_NEG:
        case MI_PPC_MULLI:
        case MI_PPC_MULLW:
        case MI_PPC_MULHW:
        case MI_PPC_MULHWU:
        case MI_PPC_AND:
        case MI_PPC_OR:
        case MI_PPC_XOR:
        case MI_PPC_NOR:
        case MI_PPC_SLW:
        case MI_PPC_SRW:
        case MI_PPC_SRAW:
        case MI_PPC_ADDI:
        case MI_PPC_ORI:
        case MI_PPC_XORI:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
        case MI_PPC_FMR:
        case MI_PPC_FNEG:
        case MI_PPC_FABS:
        case MI_PPC_FADD:
        case MI_PPC_FSUB:
        case MI_PPC_FMUL:
        case MI_PPC_FRSP:
            return true;
        default:
            return false;
    }
}

static void ppc32_compute_live_in(const MFunc *mf, PpcLiveMask *live_in, PpcLiveMask *live_out) {
    uint32_t nb = mf->blocks.len;
    memset(live_in,  0, (size_t)nb * sizeof(PpcLiveMask));
    memset(live_out, 0, (size_t)nb * sizeof(PpcLiveMask));

    PpcLiveMask *blk_use = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    PpcLiveMask *blk_def = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    if (!blk_use || !blk_def) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t ugp = 0u, ufp = 0u, dgp = 0u, dfp = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PpcLiveMask iu, id;
            ppc32_inst_use_def(&blk->insts.data[j], mf, &iu, &id);
            ugp |= (iu.gp & ~dgp);
            ufp |= (iu.fp & ~dfp);
            dgp |= id.gp;
            dfp |= id.fp;
        }
        blk_use[b].gp = ugp;
        blk_use[b].fp = ufp;
        blk_def[b].gp = dgp;
        blk_def[b].fp = dfp;
        live_in[b] = blk_use[b];
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t bi = nb; bi > 0u; --bi) {
            uint32_t b = bi - 1u;
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t ogp = 0u, ofp = 0u;
            for (uint32_t s = 0u; s < blk->succs.len; ++s) {
                uint32_t sb = blk->succs.data[s];
                if (sb < nb) {
                    ogp |= live_in[sb].gp;
                    ofp |= live_in[sb].fp;
                }
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_PPC_B && ins->ops[0].u.block_id < nb) {
                    uint32_t sb = ins->ops[0].u.block_id;
                    ogp |= live_in[sb].gp;
                    ofp |= live_in[sb].fp;
                } else if (ins->op == MI_PPC_BC && ins->ops[1].u.block_id < nb) {
                    uint32_t sb = ins->ops[1].u.block_id;
                    ogp |= live_in[sb].gp;
                    ofp |= live_in[sb].fp;
                } else if (ins->op == MI_PPC_SWITCH_TBL) {
                    uint32_t db = ins->ops[2].u.block_id;
                    if (db < nb) {
                        ogp |= live_in[db].gp;
                        ofp |= live_in[db].fp;
                    }
                    uint32_t jid = ins->ops[1].u.jtable_id;
                    if (jid < mf->jtables.len) {
                        const MJTable *jt = &mf->jtables.data[jid];
                        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                            uint32_t tb = jt->targets[e];
                            if (tb < nb) {
                                ogp |= live_in[tb].gp;
                                ofp |= live_in[tb].fp;
                            }
                        }
                    }
                }
            }
            uint32_t igp = blk_use[b].gp | (ogp & ~blk_def[b].gp);
            uint32_t ifp = blk_use[b].fp | (ofp & ~blk_def[b].fp);
            if (ogp != live_out[b].gp || ofp != live_out[b].fp ||
                igp != live_in[b].gp  || ifp != live_in[b].fp) {
                live_out[b].gp = ogp;
                live_out[b].fp = ofp;
                live_in[b].gp  = igp;
                live_in[b].fp  = ifp;
                changed = true;
            }
        }
    }

    free(blk_use);
    free(blk_def);
}

static bool ppc32_cr0_live_after(const MInst *insts, uint32_t len, uint32_t idx) {
    for (uint32_t k = idx + 1u; k < len; ++k) {
        if (ppc32_inst_reads_cr0(&insts[k])) return true;
        if (ppc32_inst_writes_cr0(&insts[k])) return false;
        if (insts[k].op == MI_PPC_B || insts[k].op == MI_PPC_RET ||
            insts[k].op == MI_PPC_TRAP) {
            return false;
        }
    }
    return true;
}

/* =========================================================================
 * Local Load-Use Hazard Scheduler (matches ppc32_asm.c)
 * ========================================================================= */

static bool ppc32_is_load_op(const MInst *ins) {
    return ins->op == MI_PPC_LD || ins->op == MI_PPC_FLD;
}

static bool ppc32_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_LD: case MI_PPC_ST:
        case MI_PPC_FLD: case MI_PPC_FST:
        case MI_PPC_STWU:
        case MI_PPC_SYNC:
        case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS:
            return true;
        default:
            return false;
    }
}

static bool ppc32_is_barrier_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_B: case MI_PPC_BC: case MI_PPC_RET: case MI_PPC_TRAP:
        case MI_PPC_CALL: case MI_PPC_CALL_IND:
        case MI_PPC_SWITCH_TBL:
        case MI_PPC_SYNC: case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS:
        case MI_PPC_MFLR: case MI_PPC_MTLR: case MI_PPC_MOV_SP: case MI_PPC_STWU:
            return true;
        default:
            return false;
    }
}

static bool ppc32_is_schedulable_filler(const MInst *ins) {
    if (ppc32_is_barrier_op(ins)) return false;
    if (ppc32_is_mem_op(ins)) return false;
    if (ppc32_inst_reads_cr0(ins) || ppc32_inst_writes_cr0(ins)) return false;
    if (ins->op == MI_PPC_LOAD_IMM_FP || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_DIVW || ins->op == MI_PPC_DIVWU) {
        return false;
    }
    return true;
}

static void ppc32_schedule_load_use(const MFunc *mf, MInst *arr, uint32_t len) {
    if (len < 3u) return;
    for (uint32_t i = 0u; i + 2u < len; ++i) {
        if (!ppc32_is_load_op(&arr[i])) continue;
        PpcLiveMask ld_u, ld_d;
        ppc32_inst_use_def(&arr[i], mf, &ld_u, &ld_d);

        PpcLiveMask nxt_u, nxt_d;
        ppc32_inst_use_def(&arr[i + 1u], mf, &nxt_u, &nxt_d);
        if (((ld_d.gp & nxt_u.gp) | (ld_d.fp & nxt_u.fp)) == 0u) continue;
        if (arr[i].op == MI_PPC_LD && arr[i].width == 2u && !arr[i].is_signed &&
            arr[i + 1u].op == MI_PPC_EXTSH &&
            gp_num(arr[i + 1u].ops[1].u.preg) == gp_num(arr[i].ops[0].u.preg)) {
            continue;
        }

        uint32_t max_k = i + 5u;
        if (max_k >= len) max_k = len - 1u;

        PpcLiveMask inter_u = nxt_u;
        PpcLiveMask inter_d = nxt_d;

        for (uint32_t k = i + 2u; k <= max_k; ++k) {
            if (ppc32_is_barrier_op(&arr[k])) break;

            PpcLiveMask ku, kd;
            ppc32_inst_use_def(&arr[k], mf, &ku, &kd);

            bool can_hoist = ppc32_is_schedulable_filler(&arr[k]);
            if (((ld_d.gp & ku.gp) | (ld_d.fp & ku.fp)) != 0u) can_hoist = false;
            if (((inter_d.gp & ku.gp) | (inter_d.fp & ku.fp)) != 0u) can_hoist = false;
            if (((inter_u.gp & kd.gp) | (inter_u.fp & kd.fp)) != 0u) can_hoist = false;
            if (((inter_d.gp & kd.gp) | (inter_d.fp & kd.fp)) != 0u) can_hoist = false;
            if (can_hoist && arr[k].op == MI_PPC_ADD && k + 1u < len &&
                (arr[k + 1u].op == MI_PPC_LD || arr[k + 1u].op == MI_PPC_ST ||
                 arr[k + 1u].op == MI_PPC_FLD || arr[k + 1u].op == MI_PPC_FST) &&
                arr[k + 1u].ops[2].u.imm == 0 &&
                gp_num(arr[k + 1u].ops[1].u.preg) == gp_num(arr[k].ops[0].u.preg)) {
                can_hoist = false;
            }
            if (can_hoist && arr[k].op == MI_PPC_SLWI && k > i + 1u &&
                arr[k - 1u].op == MI_PPC_ANDI) {
                can_hoist = false;
            }

            if (can_hoist) {
                MInst tmp = arr[k];
                for (uint32_t m = k; m > i + 1u; --m) {
                    arr[m] = arr[m - 1u];
                }
                arr[i + 1u] = tmp;
                break;
            }

            inter_u.gp |= ku.gp;
            inter_u.fp |= ku.fp;
            inter_d.gp |= kd.gp;
            inter_d.fp |= kd.fp;
        }
    }
}

/* =========================================================================
 * Instruction Encoding (with optional record-form '.' Rc=1)
 * ========================================================================= */

static bool ppc32_can_record_form(const MInst *ins, uint32_t *out_rd) {
    switch ((unsigned)ins->op) {
        case MI_PPC_ADDI:
            if (gp_num(ins->ops[1].u.preg) == 0u) return false;
            *out_rd = gp_num(ins->ops[0].u.preg);
            return true;
        case MI_PPC_ADD:
        case MI_PPC_SUB:
        case MI_PPC_NEG:
        case MI_PPC_MULLW:
        case MI_PPC_AND:
        case MI_PPC_OR:
        case MI_PPC_XOR:
        case MI_PPC_NOR:
        case MI_PPC_SLW:
        case MI_PPC_SRW:
        case MI_PPC_SRAW:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
            *out_rd = gp_num(ins->ops[0].u.preg);
            return true;
        default:
            return false;
    }
}

static void encode_indexed_mem(Ppc32EncCtx *ctx, const MInst *mem,
                               uint32_t ra, uint32_t rb, bool force_lha) {
    /* On PowerPC, indexed forms treat rA == 0 as literal 0, so swap if ra == 0. */
    if (ra == 0u) {
        uint32_t tmp = ra;
        ra = rb;
        rb = tmp;
    }
    if (mem->op == MI_PPC_LD) {
        uint32_t rd = gp_num(mem->ops[0].u.preg);
        if (mem->width == 1u) {
            emit32(ctx, ppc_x(31u, rd, ra, rb, 87u, 0u)); /* lbzx rd, ra, rb */
            if (mem->is_signed) {
                emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u)); /* extsb rd, rd */
            }
        } else if (mem->width == 2u) {
            uint32_t xo = (mem->is_signed || force_lha) ? 343u : 279u; /* lhax / lhzx */
            emit32(ctx, ppc_x(31u, rd, ra, rb, xo, 0u));
        } else {
            emit32(ctx, ppc_x(31u, rd, ra, rb, 23u, 0u)); /* lwzx rd, ra, rb */
        }
    } else if (mem->op == MI_PPC_ST) {
        uint32_t rs = gp_num(mem->ops[0].u.preg);
        uint32_t xo = (mem->width == 1u) ? 215u /* stbx */
                    : (mem->width == 2u) ? 407u /* sthx */
                                         : 151u /* stwx */;
        emit32(ctx, ppc_x(31u, rs, ra, rb, xo, 0u));
    } else if (mem->op == MI_PPC_FLD) {
        uint32_t fd = fp_num(mem->ops[0].u.preg);
        uint32_t xo = (mem->width == 4u) ? 535u : 599u; /* lfsx / lfdx */
        emit32(ctx, ppc_x(31u, fd, ra, rb, xo, 0u));
    } else {
        uint32_t fs = fp_num(mem->ops[0].u.preg);
        uint32_t xo = (mem->width == 4u) ? 663u : 727u; /* stfsx / stfdx */
        emit32(ctx, ppc_x(31u, fs, ra, rb, xo, 0u));
    }
}

static bool encode_inst_rec(Ppc32EncCtx *ctx, const MFunc *mf, const MInst *ins, bool record_dot) {
    uint32_t rc = record_dot ? 1u : 0u;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_PPC_LI:
            enc_li32(ctx, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return true;

        case MI_PPC_MR: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t rs = gp_num(ins->ops[1].u.preg);
            if (rd != rs || record_dot) {
                emit32(ctx, ppc_x(31u, rs, rd, rs, 444u, rc)); /* or[.] rd, rs, rs */
            }
            return true;
        }

        case MI_PPC_MOV_SP: {
            uint32_t r = gp_num(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) {
                emit32(ctx, ppc_x(31u, 1u, r, 1u, 444u, 0u)); /* mr r, 1 */
            } else {
                emit32(ctx, ppc_x(31u, r, 1u, r, 444u, 0u)); /* mr 1, r */
            }
            return true;
        }

        case MI_PPC_MFLR:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 8u, 0u, 339u, 0u)); /* mflr rd */
            return true;

        case MI_PPC_MTLR: {
            uint32_t spr = (ins->aux_id == 1u) ? 9u : 8u; /* CTR=9, LR=8 */
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), spr, 0u, 467u, 0u));
            return true;
        }

        case MI_PPC_STWU:
            emit32(ctx, ppc_d(37u, 1u, 1u, (int32_t)ins->ops[0].u.imm)); /* stwu 1, disp(1) */
            return true;

        case MI_PPC_SYM_ADDR: {
            uint32_t rd  = gp_num(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            int64_t  add = ins->ops[1].u.sym.offset;
            uint64_t p0  = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, rd, 0u, 0)); /* lis rd, sym@ha */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0 + 2u, sym, R_PPC_ADDR16_HA, add);
            uint64_t p1  = cur_pos(ctx);
            emit32(ctx, ppc_d(14u, rd, rd, 0)); /* addi rd, rd, sym@l */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1 + 2u, sym, R_PPC_ADDR16_LO, add);
            return true;
        }

        case MI_PPC_TLS_ADDR: {
            uint32_t rd  = gp_num(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            int64_t  add = ins->ops[1].u.sym.offset;
            uint64_t p0  = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, rd, 2u, 0)); /* addis rd, 2, sym@tprel@ha */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0 + 2u, sym, R_PPC_TPREL16_HA, add);
            uint64_t p1  = cur_pos(ctx);
            emit32(ctx, ppc_d(14u, rd, rd, 0)); /* addi rd, rd, sym@tprel@l */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1 + 2u, sym, R_PPC_TPREL16_LO, add);
            return true;
        }

        case MI_PPC_LD: {
            uint32_t rd  = gp_num(ins->ops[0].u.preg);
            uint32_t rb  = gp_num(ins->ops[1].u.preg);
            int32_t  d   = (int32_t)ins->ops[2].u.imm;
            uint32_t upd = (ins->aux_id == 2u) ? 1u : 0u;
            if (ins->width == 1u) {
                emit32(ctx, ppc_d(34u + upd, rd, rb, d)); /* lbz / lbzu */
                if (ins->is_signed) {
                    emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u)); /* extsb rd, rd */
                }
            } else if (ins->width == 2u) {
                uint32_t base_op = ins->is_signed ? 42u : 40u; /* lha / lhz */
                emit32(ctx, ppc_d(base_op + upd, rd, rb, d));
            } else {
                emit32(ctx, ppc_d(32u + upd, rd, rb, d)); /* lwz / lwzu */
            }
            return true;
        }

        case MI_PPC_ST: {
            uint32_t rs  = gp_num(ins->ops[0].u.preg);
            uint32_t rb  = gp_num(ins->ops[1].u.preg);
            int32_t  d   = (int32_t)ins->ops[2].u.imm;
            uint32_t upd = (ins->aux_id == 2u) ? 1u : 0u;
            uint32_t base_op = (ins->width == 1u) ? 38u /* stb */
                             : (ins->width == 2u) ? 44u /* sth */
                                                  : 36u /* stw */;
            emit32(ctx, ppc_d(base_op + upd, rs, rb, d));
            return true;
        }

        case MI_PPC_FLD: {
            uint32_t op = (ins->width == 4u) ? 48u : 50u; /* lfs / lfd */
            emit32(ctx, ppc_d(op, fp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_PPC_FST: {
            uint32_t op = (ins->width == 4u) ? 52u : 54u; /* stfs / stfd */
            emit32(ctx, ppc_d(op, fp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_PPC_SUB:
            /* subf[.] rD, rA, rB computes rB - rA; ops[1]=lhs, ops[2]=rhs -> lhs - rhs */
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[2].u.preg), gp_num(ins->ops[1].u.preg),
                              40u, rc));
            return true;

        case MI_PPC_NEG:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), 0u, 104u, rc));
            return true;

        case MI_PPC_MULLI:
            emit32(ctx, ppc_d(7u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        /* XO-form arithmetic (rD in bits 6..10, rA in bits 11..15, rB in bits 16..20) */
        case MI_PPC_ADD:   case MI_PPC_MULLW: case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW:  case MI_PPC_DIVWU: {
            uint32_t xo = (ins->op == MI_PPC_ADD)    ? 266u
                        : (ins->op == MI_PPC_MULLW)  ? 235u
                        : (ins->op == MI_PPC_MULHW)  ? 75u
                        : (ins->op == MI_PPC_MULHWU) ? 11u
                        : (ins->op == MI_PPC_DIVW)   ? 491u
                                                     : 459u;
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg),
                              xo, rc));
            return true;
        }

        /* X-form logical & shift (rS in bits 6..10, rA [dest] in bits 11..15, rB in bits 16..20) */
        case MI_PPC_AND: case MI_PPC_OR:  case MI_PPC_XOR: case MI_PPC_NOR:
        case MI_PPC_SLW: case MI_PPC_SRW: case MI_PPC_SRAW: {
            uint32_t xo = (ins->op == MI_PPC_AND)  ? (ins->aux_id == 1u ? 60u : 28u)
                        : (ins->op == MI_PPC_OR)   ? 444u
                        : (ins->op == MI_PPC_XOR)  ? 316u
                        : (ins->op == MI_PPC_NOR)  ? 124u
                        : (ins->op == MI_PPC_SLW)  ? 24u
                        : (ins->op == MI_PPC_SRW)  ? 536u
                                                   : 792u;
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg),
                              xo, rc));
            return true;
        }

        case MI_PPC_ADDI: {
            uint32_t op = record_dot ? 13u : 14u; /* addic. / addi */
            emit32(ctx, ppc_d(op, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_PPC_SLWI: {
            uint32_t ra = gp_num(ins->ops[0].u.preg);
            uint32_t rs = gp_num(ins->ops[1].u.preg);
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            if (ins->aux_id == 1u) {
                emit32(ctx, ppc_m(rs, ra, sh,
                                  (uint32_t)ins->aux_width & 31u,
                                  (uint32_t)ins->aux_lane2 & 31u, rc));
            } else {
                emit32(ctx, ppc_m(rs, ra, sh, 0u, 31u - sh, rc));
            }
            return true;
        }

        case MI_PPC_SRWI: {
            uint32_t ra = gp_num(ins->ops[0].u.preg);
            uint32_t rs = gp_num(ins->ops[1].u.preg);
            uint32_t n  = (uint32_t)ins->ops[2].u.imm & 31u;
            emit32(ctx, ppc_m(rs, ra, (32u - n) & 31u, n, 31u, rc));
            return true;
        }

        case MI_PPC_SRAWI: {
            uint32_t ra = gp_num(ins->ops[0].u.preg);
            uint32_t rs = gp_num(ins->ops[1].u.preg);
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            emit32(ctx, ppc_x(31u, rs, ra, sh, 824u, rc));
            return true;
        }

        /* Logical immediates: rS in bits 6..10, rA (dest) in bits 11..15 */
        case MI_PPC_ANDI:
            emit32(ctx, ppc_d(28u, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_ORI:
            emit32(ctx, ppc_d(24u, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_XORI:
            emit32(ctx, ppc_d(26u, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_EXTSB:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), 0u, 954u, rc));
            return true;

        case MI_PPC_EXTSH:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), 0u, 922u, rc));
            return true;

        case MI_PPC_CMPW:
            emit32(ctx, ppc_x(31u, 0u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), 0u, 0u));
            return true;

        case MI_PPC_CMPWI:
            emit32(ctx, ppc_d(11u, 0u, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm));
            return true;

        case MI_PPC_CMPLW:
            emit32(ctx, ppc_x(31u, 0u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), 32u, 0u));
            return true;

        case MI_PPC_CMPLWI:
            emit32(ctx, ppc_d(10u, 0u, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm));
            return true;

        case MI_PPC_CROR:
            emit32(ctx, ppc_x(19u, (ins->aux_id >> 16u) & 31u,
                              (ins->aux_id >> 8u) & 31u, ins->aux_id & 31u, 449u, 0u));
            return true;

        case MI_PPC_SETCC: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            MCond c = ins->ops[1].u.cond;
            uint32_t rot = 3u;
            bool inv = false;
            switch (c) {
                case MCOND_LT: case MCOND_CC: case MCOND_MI: rot = 1u; inv = false; break;
                case MCOND_GE: case MCOND_CS: case MCOND_PL: rot = 1u; inv = true;  break;
                case MCOND_GT: case MCOND_HI:                rot = 2u; inv = false; break;
                case MCOND_LE: case MCOND_LS:                rot = 2u; inv = true;  break;
                case MCOND_EQ:                               rot = 3u; inv = false; break;
                case MCOND_NE:                               rot = 3u; inv = true;  break;
                case MCOND_VS: case MCOND_P:                 rot = 4u; inv = false; break;
                case MCOND_VC: case MCOND_NP:                rot = 4u; inv = true;  break;
            }
            emit32(ctx, ppc_x(31u, rd, 0u, 0u, 19u, 0u)); /* mfcr rd */
            emit32(ctx, ppc_m(rd, rd, rot, 31u, 31u, 0u)); /* rlwinm rd, rd, rot, 31, 31 */
            if (inv) {
                emit32(ctx, ppc_d(26u, rd, rd, 1)); /* xori rd, rd, 1 */
            }
            return true;
        }

        case MI_PPC_SYNC:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED:
                    break;
                case PIR_ORDER_ACQUIRE:
                    emit32(ctx, PPC_INSN_LWSYNC);
                    break;
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST:
                    emit32(ctx, PPC_INSN_SYNC);
                    break;
            }
            return true;

        case MI_PPC_ATOMIC_RMW: {
            uint32_t rd  = gp_num(ins->ops[0].u.preg);
            uint32_t ptr = gp_num(ins->ops[1].u.preg);
            uint32_t val = gp_num(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;

            emit32(ctx, PPC_INSN_SYNC);
            if (ins->width == 4u) {
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, rd, 0u, ptr, 20u, 0u)); /* lwarx rd, 0, ptr */
                switch (rop) {
                    case PIR_RMW_ADD:  emit32(ctx, ppc_x(31u, 11u, rd, val, 266u, 0u));  break;
                    case PIR_RMW_SUB:  emit32(ctx, ppc_x(31u, 11u, val, rd, 40u, 0u));   break;
                    case PIR_RMW_AND:  emit32(ctx, ppc_x(31u, rd, 11u, val, 28u, 0u));   break;
                    case PIR_RMW_OR:   emit32(ctx, ppc_x(31u, rd, 11u, val, 444u, 0u));  break;
                    case PIR_RMW_XOR:  emit32(ctx, ppc_x(31u, rd, 11u, val, 316u, 0u));  break;
                    case PIR_RMW_XCHG: emit32(ctx, ppc_x(31u, val, 11u, val, 444u, 0u)); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                emit32(ctx, ppc_x(31u, 11u, 0u, ptr, 150u, 1u)); /* stwcx. 11, 0, ptr */
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back)); /* bne- lp_pos */
                emit32(ctx, PPC_INSN_ISYNC);
            } else {
                uint32_t wmask   = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_m(ptr, 11u, 0u, 0u, 29u, 0u));             /* rlwinm 11, ptr, 0, 0, 29 */
                emit32(ctx, ppc_d(28u, ptr, 12u, (int32_t)offmask));       /* andi. 12, ptr, offmask */
                emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask));       /* xori 12, 12, offmask */
                emit32(ctx, ppc_m(12u, 12u, 3u, 0u, 28u, 0u));             /* slwi 12, 12, 3 */
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, rd, 0u, 11u, 20u, 0u));             /* lwarx rd, 0, 11 */
                emit32(ctx, ppc_x(31u, rd, 0u, 12u, 536u, 0u));            /* srw 0, rd, 12 */
                switch (rop) {
                    case PIR_RMW_ADD:  emit32(ctx, ppc_x(31u, 0u, 0u, val, 266u, 0u));   break;
                    case PIR_RMW_SUB:  emit32(ctx, ppc_x(31u, 0u, val, 0u, 40u, 0u));    break;
                    case PIR_RMW_AND:  emit32(ctx, ppc_x(31u, 0u, 0u, val, 28u, 0u));    break;
                    case PIR_RMW_OR:   emit32(ctx, ppc_x(31u, 0u, 0u, val, 444u, 0u));   break;
                    case PIR_RMW_XOR:  emit32(ctx, ppc_x(31u, 0u, 0u, val, 316u, 0u));   break;
                    case PIR_RMW_XCHG: emit32(ctx, ppc_x(31u, val, 0u, val, 444u, 0u));  break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));           /* andi. 0, 0, wmask */
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));             /* slw 0, 0, 12 */
                emit32(ctx, ppc_x(31u, 0u, 0u, rd, 316u, 0u));             /* xor 0, 0, rd */
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 536u, 0u));            /* srw 0, 0, 12 */
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));           /* andi. 0, 0, wmask */
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));             /* slw 0, 0, 12 */
                emit32(ctx, ppc_x(31u, 0u, 0u, rd, 316u, 0u));             /* xor 0, 0, rd */
                emit32(ctx, ppc_x(31u, 0u, 0u, 11u, 150u, 1u));            /* stwcx. 0, 0, 11 */
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back));                          /* bne- lp_pos */
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_x(31u, rd, rd, 12u, 536u, 0u));            /* srw rd, rd, 12 */
                emit32(ctx, ppc_d(28u, rd, rd, (int32_t)wmask));           /* andi. rd, rd, wmask */
            }
            return true;
        }

        case MI_PPC_ATOMIC_CAS: {
            uint32_t r_old = gp_num(ins->ops[0].u.preg);
            uint32_t r_ok  = gp_num(ins->ops[1].u.preg);
            uint32_t ptr   = gp_num(ins->ops[2].u.preg);
            uint32_t exp   = gp_num(ins->ops[3].u.preg);
            uint32_t des   = gp_num(ins->ops[4].u.preg);

            emit32(ctx, PPC_INSN_SYNC);
            if (ins->width == 4u) {
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, r_old, 0u, ptr, 20u, 0u)); /* lwarx r_old, 0, ptr */
                emit32(ctx, ppc_x(31u, 0u, r_old, exp, 0u, 0u));  /* cmpw 0, r_old, exp */
                uint64_t bne_fail_pos = cur_pos(ctx);
                emit32(ctx, 0u);                                  /* bne- fail (patched below) */
                emit32(ctx, ppc_x(31u, des, 0u, ptr, 150u, 1u));  /* stwcx. des, 0, ptr */
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back));                 /* bne- lp_pos */
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));             /* li r_ok, 1 */
                uint64_t b_done_pos = cur_pos(ctx);
                emit32(ctx, 0u);                                  /* b done (patched below) */
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, bne_fail_pos,
                                     ppc_b(4u, 2u, (int32_t)((int64_t)fail_pos - (int64_t)bne_fail_pos)));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));             /* li r_ok, 0 */
                uint64_t done_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, b_done_pos,
                                     ppc_i((int32_t)((int64_t)done_pos - (int64_t)b_done_pos), 0u));
            } else {
                uint32_t wmask   = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_m(ptr, 11u, 0u, 0u, 29u, 0u));             /* rlwinm 11, ptr, 0, 0, 29 */
                emit32(ctx, ppc_d(28u, ptr, 12u, (int32_t)offmask));       /* andi. 12, ptr, offmask */
                emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask));       /* xori 12, 12, offmask */
                emit32(ctx, ppc_m(12u, 12u, 3u, 0u, 28u, 0u));             /* slwi 12, 12, 3 */
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, r_old, 0u, 11u, 20u, 0u));          /* lwarx r_old, 0, 11 */
                emit32(ctx, ppc_x(31u, r_old, 0u, 12u, 536u, 0u));         /* srw 0, r_old, 12 */
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));           /* andi. 0, 0, wmask */
                emit32(ctx, ppc_d(28u, exp, r_ok, (int32_t)wmask));        /* andi. r_ok, exp, wmask */
                emit32(ctx, ppc_x(31u, 0u, 0u, r_ok, 0u, 0u));             /* cmpw 0, 0, r_ok */
                uint64_t bne_fail_pos = cur_pos(ctx);
                emit32(ctx, 0u);                                           /* bne- fail */
                emit32(ctx, ppc_x(31u, 0u, 0u, des, 316u, 0u));            /* xor 0, 0, des */
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));           /* andi. 0, 0, wmask */
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));             /* slw 0, 0, 12 */
                emit32(ctx, ppc_x(31u, 0u, 0u, r_old, 316u, 0u));          /* xor 0, 0, r_old */
                emit32(ctx, ppc_x(31u, 0u, 0u, 11u, 150u, 1u));            /* stwcx. 0, 0, 11 */
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back));                          /* bne- lp_pos */
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_x(31u, r_old, r_old, 12u, 536u, 0u));      /* srw r_old, r_old, 12 */
                emit32(ctx, ppc_d(28u, r_old, r_old, (int32_t)wmask));     /* andi. r_old, r_old, wmask */
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));                      /* li r_ok, 1 */
                uint64_t b_done_pos = cur_pos(ctx);
                emit32(ctx, 0u);                                           /* b done */
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, bne_fail_pos,
                                     ppc_b(4u, 2u, (int32_t)((int64_t)fail_pos - (int64_t)bne_fail_pos)));
                emit32(ctx, ppc_x(31u, 0u, r_old, 0u, 444u, 0u));          /* mr r_old, 0 */
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));                      /* li r_ok, 0 */
                uint64_t done_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, b_done_pos,
                                     ppc_i((int32_t)((int64_t)done_pos - (int64_t)b_done_pos), 0u));
            }
            return true;
        }

        case MI_PPC_FMR: {
            uint32_t fd = fp_num(ins->ops[0].u.preg);
            uint32_t fs = fp_num(ins->ops[1].u.preg);
            if (fd != fs) {
                emit32(ctx, ppc_x(63u, fd, 0u, fs, 72u, 0u)); /* fmr fd, fs */
            }
            return true;
        }

        case MI_PPC_LOAD_IMM_FP: {
            uint32_t fd = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint8_t  w = (ins->width == 4u) ? 4u : 8u;
            uint32_t sym = get_fp_const_sym(ctx, bits, w);
            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, 12u, 0u, 0)); /* lis 12, sym@ha */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0 + 2u, sym, R_PPC_ADDR16_HA, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, ppc_d((w == 4u) ? 48u : 50u, fd, 12u, 0)); /* lfs/lfd fd, sym@l(12) */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1 + 2u, sym, R_PPC_ADDR16_LO, 0);
            return true;
        }

        case MI_PPC_FADD:
        case MI_PPC_FSUB:
        case MI_PPC_FMUL:
        case MI_PPC_FDIV: {
            uint32_t op  = (ins->width == 4u) ? 59u : 63u;
            uint32_t frd = fp_num(ins->ops[0].u.preg);
            uint32_t fra = fp_num(ins->ops[1].u.preg);
            uint32_t fr2 = fp_num(ins->ops[2].u.preg);
            if (ins->op == MI_PPC_FMUL) {
                /* fmul/fmuls uses frC (bits 21..25), not frB! */
                emit32(ctx, ppc_a(op, frd, fra, 0u, fr2, 25u, 0u));
            } else {
                uint32_t xo = (ins->op == MI_PPC_FADD) ? 21u
                            : (ins->op == MI_PPC_FSUB) ? 20u
                                                       : 18u;
                emit32(ctx, ppc_a(op, frd, fra, fr2, 0u, xo, 0u));
            }
            return true;
        }

        case MI_PPC_FNEG:
            emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u,
                              fp_num(ins->ops[1].u.preg), 40u, 0u));
            return true;

        case MI_PPC_FABS:
            emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u,
                              fp_num(ins->ops[1].u.preg), 264u, 0u));
            return true;

        case MI_PPC_FSQRT:
            emit32(ctx, ppc_a((ins->width == 4u) ? 59u : 63u,
                              fp_num(ins->ops[0].u.preg), 0u,
                              fp_num(ins->ops[1].u.preg), 0u, 22u, 0u));
            return true;

        case MI_PPC_FRSP:
            emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u,
                              fp_num(ins->ops[1].u.preg), 12u, 0u));
            return true;

        case MI_PPC_FCMPU:
            emit32(ctx, ppc_x(63u, 0u, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), 0u, 0u));
            return true;

        case MI_PPC_FCTIWZ:
            emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u,
                              fp_num(ins->ops[1].u.preg), 15u, 0u));
            return true;

        case MI_PPC_B:
            enc_b_blk(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_PPC_BC:
            if (ins->aux_id == 1u) {
                enc_bdnz_blk(ctx, redir_blk(ctx, ins->ops[1].u.block_id));
            } else {
                enc_bc_blk(ctx, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            }
            return true;

        case MI_PPC_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            if (ins->aux_id == 1u)      emit32(ctx, PPC_INSN_CRXOR_6);
            else if (ins->aux_id >= 2u) emit32(ctx, PPC_INSN_CREQV_6);
            uint64_t p = cur_pos(ctx);
            emit32(ctx, ppc_i(0, 1u)); /* bl 0 */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p, sym, R_PPC_REL24, 0);
            return true;
        }

        case MI_PPC_CALL_IND:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 9u, 0u, 467u, 0u)); /* mtctr rs */
            if (ins->aux_id == 1u)      emit32(ctx, PPC_INSN_CRXOR_6);
            else if (ins->aux_id >= 2u) emit32(ctx, PPC_INSN_CREQV_6);
            emit32(ctx, PPC_INSN_BCTRL);
            return true;

        case MI_PPC_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            uint32_t rv    = gp_num(ins->ops[0].u.preg);
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);

            if (jt->min_val == 0) {
                emit32(ctx, ppc_x(31u, rv, 11u, rv, 444u, 0u)); /* mr 11, rv */
            } else if (rv != 0u && jt->min_val >= -32767 && jt->min_val <= 32768) {
                emit32(ctx, ppc_d(14u, 11u, rv, (int32_t)(-jt->min_val))); /* addi 11, rv, -min */
            } else {
                enc_li32(ctx, 12u, (int32_t)jt->min_val);
                emit32(ctx, ppc_x(31u, 11u, 12u, rv, 40u, 0u)); /* subf 11, 12, rv */
            }
            if (jt->num_entries <= 65535u) {
                emit32(ctx, ppc_d(10u, 0u, 11u, (int32_t)jt->num_entries)); /* cmplwi 0, 11, N */
            } else {
                enc_li32(ctx, 12u, (int32_t)jt->num_entries);
                emit32(ctx, ppc_x(31u, 0u, 11u, 12u, 32u, 0u)); /* cmplw 0, 11, 12 */
            }
            enc_bc_blk(ctx, MCOND_GE, def_b);

            /* Emit PC-relative jump table in .rodata (32-bit BE offsets from jt_sym). */
            uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
            pir_obj_sec_align(ctx->obj, ro_sec, 4u);
            uint64_t jt_off = ctx->obj->secs[ro_sec].len;
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".LJT%u_%u", ctx->cur_fn_idx, jt_id);
            uint32_t jt_sym = pir_obj_define_sym(ctx->obj, jt_name, true, ro_sec, jt_off,
                                                 (uint64_t)jt->num_entries * 4u,
                                                 PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                uint64_t ep = ctx->obj->secs[ro_sec].len;
                pir_obj_emit_u32_be(ctx->obj, ro_sec, 0u);
                add_fixup(ctx, PPC32_FIX_JT_ENTRY_REL32, ro_sec, ep,
                          redir_blk(ctx, jt->targets[e]), jt_sym);
            }

            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, 12u, 0u, 0)); /* lis 12, jt_sym@ha */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0 + 2u, jt_sym, R_PPC_ADDR16_HA, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, ppc_d(14u, 12u, 12u, 0)); /* addi 12, 12, jt_sym@l */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1 + 2u, jt_sym, R_PPC_ADDR16_LO, 0);
            emit32(ctx, ppc_m(11u, 11u, 2u, 0u, 29u, 0u));     /* slwi 11, 11, 2 */
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 23u, 0u));   /* lwzx 11, 12, 11 */
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 266u, 0u));  /* add 11, 12, 11 */
            emit32(ctx, ppc_x(31u, 11u, 9u, 0u, 467u, 0u));    /* mtctr 11 */
            emit32(ctx, PPC_INSN_BCTR);                        /* bctr */
            return true;
        }

        case MI_PPC_RET:
            emit32(ctx, PPC_INSN_BLR);
            return true;

        case MI_PPC_TRAP:
            emit32(ctx, PPC_INSN_TRAP);
            return true;

        default:
            return false;
    }
}

/* =========================================================================
 * Peephole Helpers & Function Emission
 * ========================================================================= */

static bool ppc32_is_copy_trampoline(const MBlock *blk, uint32_t *out_target) {
    if (blk->insts.len < 2u || blk->insts.len > 6u) return false;
    const MInst *last = &blk->insts.data[blk->insts.len - 1u];
    if (last->op != MI_PPC_B) return false;
    for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
        MOpcode op = blk->insts.data[j].op;
        if (op != MI_PPC_MR && op != MI_PPC_FMR && op != MI_PPC_LI && op != MI_NOP) {
            return false;
        }
    }
    *out_target = last->ops[0].u.block_id;
    return true;
}

static uint32_t ppc32_max_inst_words(const MInst *ins) {
    if (ins->op == MI_PPC_ATOMIC_CAS) return 26u;
    if (ins->op == MI_PPC_ATOMIC_RMW) return 24u;
    if (ins->op == MI_PPC_SWITCH_TBL) return 14u;
    if (ins->op == MI_PPC_SETCC || ins->op == MI_PPC_CALL_IND) return 3u;
    if (ins->op == MI_PPC_LI || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_LOAD_IMM_FP ||
        ins->op == MI_PPC_LD || ins->op == MI_PPC_CALL || ins->op == MI_PPC_BC) {
        return 2u;
    }
    return 1u;
}

static bool ppc32_mask_is_low_ones(int64_t imm, uint32_t *out_w) {
    if (imm <= 0 || imm > 65535) return false;
    uint32_t m = (uint32_t)imm;
    if ((m & (m + 1u)) != 0u) return false;
    uint32_t w = 0u;
    while (m != 0u) {
        m >>= 1u;
        ++w;
    }
    *out_w = w;
    return w >= 1u && w <= 16u;
}

static PirObjSymBind ppc32_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool ppc32_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool ppc32_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb = mf->blocks.len;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;
    ctx->cpool.len  = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += ppc32_max_inst_words(&blk->insts.data[j]);
        }
    }
    /* PowerPC conditional branch displacement is +-32 KiB (+-8192 words); relax above 6000. */
    ctx->need_branch_relax = (total_words > 6000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *pred_cnt      = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    bool     *is_jt_tgt     = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    bool     *tramp_inlined = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    if (!pred_cnt || !is_jt_tgt || !tramp_inlined) abort();

    for (uint32_t jid = 0u; jid < mf->jtables.len; ++jid) {
        const MJTable *jt = &mf->jtables.data[jid];
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = blk_redir[jt->targets[e]];
            if (tb < nb) {
                is_jt_tgt[tb] = true;
                pred_cnt[tb] += 2u;
            }
        }
    }
    if (nb > 0u) pred_cnt[0u] += 1u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        bool falls_through = true;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_PPC_B) {
                uint32_t tb = blk_redir[ins->ops[0].u.block_id];
                if (tb < nb) pred_cnt[tb]++;
                falls_through = false;
            } else if (ins->op == MI_PPC_BC) {
                uint32_t tb = blk_redir[ins->ops[1].u.block_id];
                if (tb < nb) pred_cnt[tb]++;
            } else if (ins->op == MI_PPC_SWITCH_TBL) {
                uint32_t db = blk_redir[ins->ops[2].u.block_id];
                if (db < nb) pred_cnt[db]++;
                falls_through = false;
            } else if (ins->op == MI_PPC_RET || ins->op == MI_PPC_TRAP) {
                falls_through = false;
            }
        }
        if (falls_through) {
            uint32_t nb2 = b + 1u;
            while (nb2 < nb && blk_skip[nb2]) ++nb2;
            if (nb2 < nb) pred_cnt[nb2]++;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const MInst *last = &blk->insts.data[blk->insts.len - 1u];
        if (last->op == MI_PPC_B) {
            uint32_t tb = blk_redir[last->ops[0].u.block_id];
            uint32_t dummy_tgt = 0u;
            if (tb < nb && tb != b && !blk_skip[tb] && !is_jt_tgt[tb] &&
                pred_cnt[tb] == 1u && ppc32_is_copy_trampoline(&mf->blocks.data[tb], &dummy_tgt)) {
                tramp_inlined[tb] = true;
                blk_skip[tb] = true;
            }
        }
    }

    PpcLiveMask *live_in  = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    PpcLiveMask *live_out = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    uint64_t    *blk_off  = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!live_in || !live_out || !blk_off) abort();
    ppc32_compute_live_in(mf, live_in, live_out);

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, ppc32_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t fn_local_sym = fn_sym;
    if (mf->jtables.len > 0u) {
        char fn_loc_name[64];
        snprintf(fn_loc_name, sizeof(fn_loc_name), ".Lfn%u", mf->fn_index);
        fn_local_sym = pir_obj_define_sym(ctx->obj, fn_loc_name, true, ctx->cur_sec,
                                          fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
    }

    MInst       *buf = NULL;
    PpcLiveMask *la  = NULL;
    uint32_t     cap = 0u;
    bool         ok  = true;

    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        blk_off[b] = cur_pos(ctx);

        uint32_t next_blk = nb;
        for (uint32_t k = b + 1u; k < nb; ++k) {
            if (!blk_skip[k]) {
                next_blk = k;
                break;
            }
        }

        /* Follow any chain of inlined copy trampolines starting at `b`. */
        uint32_t blen = blk->insts.len;
        uint32_t chain_extra = 0u;
        uint32_t last_inlined = b;
        if (blen > 0u && blk->insts.data[blen - 1u].op == MI_PPC_B) {
            uint32_t cur_tb = blk_redir[blk->insts.data[blen - 1u].ops[0].u.block_id];
            uint32_t hops = 0u;
            while (cur_tb < nb && tramp_inlined[cur_tb] && hops < nb) {
                const MBlock *tblk = &mf->blocks.data[cur_tb];
                chain_extra += tblk->insts.len;
                last_inlined = cur_tb;
                ++hops;
                if (tblk->insts.len == 0u ||
                    tblk->insts.data[tblk->insts.len - 1u].op != MI_PPC_B) {
                    break;
                }
                cur_tb = blk_redir[tblk->insts.data[tblk->insts.len - 1u].ops[0].u.block_id];
            }
        }
        uint32_t need = blen + chain_extra + 4u;
        if (need > cap) {
            cap = need * 2u;
            buf = (MInst *)realloc(buf, (size_t)cap * sizeof(MInst));
            la  = (PpcLiveMask *)realloc(la, (size_t)cap * sizeof(PpcLiveMask));
            if (!buf || !la) abort();
        }
        uint32_t len = 0u;
        for (uint32_t j = 0u; j < blen; ++j) {
            if (last_inlined != b && j + 1u == blen) break;
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PPC_MR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            if (ins->op == MI_PPC_FMR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            buf[len++] = *ins;
        }
        if (last_inlined != b) {
            uint32_t cur_tb = blk_redir[blk->insts.data[blen - 1u].ops[0].u.block_id];
            uint32_t hops = 0u;
            while (cur_tb < nb && tramp_inlined[cur_tb] && hops < nb) {
                const MBlock *tblk = &mf->blocks.data[cur_tb];
                uint32_t next_tb = nb;
                if (tblk->insts.len > 0u &&
                    tblk->insts.data[tblk->insts.len - 1u].op == MI_PPC_B) {
                    next_tb = blk_redir[tblk->insts.data[tblk->insts.len - 1u].ops[0].u.block_id];
                }
                bool more = (next_tb < nb && tramp_inlined[next_tb] && hops + 1u < nb);
                for (uint32_t j = 0u; j < tblk->insts.len; ++j) {
                    if (more && j + 1u == tblk->insts.len) break;
                    const MInst *ins = &tblk->insts.data[j];
                    if (ins->op == MI_NOP) continue;
                    if (ins->op == MI_PPC_MR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
                    if (ins->op == MI_PPC_FMR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
                    buf[len++] = *ins;
                }
                ++hops;
                cur_tb = next_tb;
            }
        }

        /* Compute per-instruction live_after backwards and strip dead pure instructions. */
        PpcLiveMask cur_live = live_out[last_inlined];
        if (len > 0u) {
            for (int pass = 0; pass < 2; ++pass) {
                PpcLiveMask lv = cur_live;
                uint32_t dead_cnt = 0u;
                for (uint32_t ji = len; ji > 0u; --ji) {
                    uint32_t j = ji - 1u;
                    if (buf[j].op == MI_PPC_BC) {
                        uint32_t tb = buf[j].ops[1].u.block_id;
                        if (tb < nb) {
                            lv.gp |= live_in[tb].gp;
                            lv.fp |= live_in[tb].fp;
                        }
                    }
                    la[j] = lv;
                    PpcLiveMask iu, id;
                    ppc32_inst_use_def(&buf[j], mf, &iu, &id);
                    if (ppc32_inst_is_pure(&buf[j]) &&
                        ((id.gp & (1u << 1u)) == 0u) &&
                        ((id.gp & lv.gp) == 0u) && ((id.fp & lv.fp) == 0u)) {
                        buf[j].op = MI_NOP;
                        ++dead_cnt;
                        continue;
                    }
                    lv.gp = (lv.gp & ~id.gp) | iu.gp;
                    lv.fp = (lv.fp & ~id.fp) | iu.fp;
                }
                if (dead_cnt == 0u) break;
                uint32_t nlen = 0u;
                for (uint32_t j = 0u; j < len; ++j) {
                    if (buf[j].op != MI_NOP) buf[nlen++] = buf[j];
                }
                len = nlen;
            }
        }

        ppc32_schedule_load_use(mf, buf, len);

        {
            PpcLiveMask lv = cur_live;
            for (uint32_t ji = len; ji > 0u; --ji) {
                uint32_t j = ji - 1u;
                if (buf[j].op == MI_PPC_BC) {
                    uint32_t tb = buf[j].ops[1].u.block_id;
                    if (tb < nb) {
                        lv.gp |= live_in[tb].gp;
                        lv.fp |= live_in[tb].fp;
                    }
                }
                la[j] = lv;
                PpcLiveMask iu, id;
                ppc32_inst_use_def(&buf[j], mf, &iu, &id);
                lv.gp = (lv.gp & ~id.gp) | iu.gp;
                lv.fp = (lv.fp & ~id.fp) | iu.fp;
            }
        }

        bool     cr0_valid  = false;
        bool     cr0_nonneg = false;
        uint32_t cr0_reg    = 32u;

        for (uint32_t j = 0u; j < len && ok; ++j) {
            const MInst *ins = &buf[j];

            /* 1) Branch inversion + fallthrough elision at block tail. */
            if (j + 2u == len && ins->op == MI_PPC_BC && ins->aux_id == 0u &&
                buf[j + 1u].op == MI_PPC_B) {
                uint32_t t1 = redir_blk(ctx, ins->ops[1].u.block_id);
                uint32_t t2 = redir_blk(ctx, buf[j + 1u].ops[0].u.block_id);
                MCond    cc = ins->ops[0].u.cond;
                if (t1 == t2) {
                    if (t1 != next_blk) enc_b_blk(ctx, t1);
                    j += 1u;
                    continue;
                }
                if (t1 == next_blk) {
                    enc_bc_blk(ctx, pir_asm_invert_cond(cc), t2);
                    j += 1u;
                    continue;
                }
                if (t2 == next_blk) {
                    enc_bc_blk(ctx, cc, t1);
                    j += 1u;
                    continue;
                }
                if (t2 <= b && (t1 > b || t2 == b)) {
                    enc_bc_blk(ctx, pir_asm_invert_cond(cc), t2);
                    enc_b_blk(ctx, t1);
                    j += 1u;
                    continue;
                }
            }
            if (j + 1u == len && ins->op == MI_PPC_B) {
                uint32_t t1 = redir_blk(ctx, ins->ops[0].u.block_id);
                if (t1 == next_blk) continue;
            }

            /* 2) Redundant cmpwi/cmplwi against 0 after andi. or record-form op. */
            if (cr0_valid &&
                ((ins->op == MI_PPC_CMPWI && ins->ops[1].u.imm == 0 &&
                  gp_num(ins->ops[0].u.preg) == cr0_reg) ||
                 (cr0_nonneg && ins->op == MI_PPC_CMPLWI && ins->ops[1].u.imm == 0 &&
                  gp_num(ins->ops[0].u.preg) == cr0_reg))) {
                continue;
            }

            /* 3) 5-insn post-increment peephole. */
            if (j + 4u < len &&
                ins->op == MI_PPC_ANDI && ins->ops[2].u.imm == 65535 &&
                buf[j + 1u].op == MI_PPC_ADDI && buf[j + 1u].ops[2].u.imm == 1 &&
                buf[j + 2u].op == MI_PPC_MR &&
                buf[j + 3u].op == MI_PPC_ADDI && buf[j + 3u].ops[2].u.imm == -1 &&
                buf[j + 4u].op == MI_PPC_ANDI && buf[j + 4u].ops[2].u.imm == 65535) {
                uint32_t t = gp_num(ins->ops[0].u.preg);
                uint32_t s = gp_num(ins->ops[1].u.preg);
                if (t != s && t != 0u &&
                    gp_num(buf[j + 1u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 1u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 2u].ops[0].u.preg) == s &&
                    gp_num(buf[j + 2u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 4u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 4u].ops[1].u.preg) == t) {
                    emit32(ctx, ppc_d(28u, s, t, 65535)); /* andi. t, s, 65535 */
                    emit32(ctx, ppc_d(14u, s, t, 1));     /* addi s, t, 1 */
                    cr0_valid  = true;
                    cr0_nonneg = true;
                    cr0_reg    = t;
                    j += 4u;
                    continue;
                }
            }

            /* 3b) 4-insn post-increment peephole (preserves all 32 bits of s). */
            if (j + 3u < len &&
                ins->op == MI_PPC_ADDI && ins->ops[2].u.imm == 1 &&
                buf[j + 1u].op == MI_PPC_MR &&
                buf[j + 2u].op == MI_PPC_ADDI && buf[j + 2u].ops[2].u.imm == -1 &&
                buf[j + 3u].op == MI_PPC_ANDI && buf[j + 3u].ops[2].u.imm == 65535) {
                uint32_t t = gp_num(ins->ops[0].u.preg);
                uint32_t s = gp_num(ins->ops[1].u.preg);
                if (t != s && s != 0u && t != 0u &&
                    gp_num(buf[j + 1u].ops[0].u.preg) == s &&
                    gp_num(buf[j + 1u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 2u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 2u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[1].u.preg) == t) {
                    emit32(ctx, ppc_d(28u, s, t, 65535)); /* andi. t, s, 65535 */
                    emit32(ctx, ppc_d(14u, s, s, 1));     /* addi s, s, 1 */
                    cr0_valid  = true;
                    cr0_nonneg = true;
                    cr0_reg    = t;
                    j += 3u;
                    continue;
                }
            }

            /* 4) `li r, 32768..65535; extsh d, r` -> `li d, (int16_t)v`. */
            if (j + 1u < len && ins->op == MI_PPC_LI &&
                ins->ops[1].u.imm >= 32768 && ins->ops[1].u.imm <= 65535 &&
                buf[j + 1u].op == MI_PPC_EXTSH) {
                uint32_t r = gp_num(ins->ops[0].u.preg);
                uint32_t d = gp_num(buf[j + 1u].ops[0].u.preg);
                uint32_t s = gp_num(buf[j + 1u].ops[1].u.preg);
                if (s == r && (d == r || (la[j + 1u].gp & (1u << r)) == 0u)) {
                    int16_t sv = (int16_t)(uint16_t)ins->ops[1].u.imm;
                    emit32(ctx, ppc_d(14u, d, 0u, (int32_t)sv)); /* li d, sv */
                    if (cr0_valid && cr0_reg == d) cr0_valid = false;
                    j += 1u;
                    continue;
                }
            }

            /* 5) `andi. r, s, (1<<w)-1; slwi d, r, sh` -> `rlwinm d, s, sh, 32-w-sh, 31-sh`. */
            if (j + 1u < len && ins->op == MI_PPC_ANDI &&
                buf[j + 1u].op == MI_PPC_SLWI && buf[j + 1u].aux_id == 0u) {
                uint32_t w  = 0u;
                uint32_t r  = gp_num(ins->ops[0].u.preg);
                uint32_t s  = gp_num(ins->ops[1].u.preg);
                uint32_t d  = gp_num(buf[j + 1u].ops[0].u.preg);
                uint32_t s2 = gp_num(buf[j + 1u].ops[1].u.preg);
                int64_t  sh = buf[j + 1u].ops[2].u.imm;
                if (s2 == r && ppc32_mask_is_low_ones(ins->ops[2].u.imm, &w) &&
                    sh >= 1 && sh <= 31 && (uint32_t)sh + w <= 32u &&
                    (d == r || (la[j + 1u].gp & (1u << r)) == 0u) &&
                    !ppc32_cr0_live_after(buf, len, j + 1u)) {
                    uint32_t mb = 32u - w - (uint32_t)sh;
                    uint32_t me = 31u - (uint32_t)sh;
                    emit32(ctx, ppc_m(s, d, (uint32_t)sh, mb, me, 0u));
                    if (cr0_valid && cr0_reg == d) cr0_valid = false;
                    j += 1u;
                    continue;
                }
            }

            /* 6) Indexed load/store fusion. */
            if (j + 1u < len && ins->op == MI_PPC_ADD) {
                uint32_t t    = gp_num(ins->ops[0].u.preg);
                uint32_t a    = gp_num(ins->ops[1].u.preg);
                uint32_t breg = gp_num(ins->ops[2].u.preg);
                const MInst *mem = &buf[j + 1u];
                if (t != 1u && (a != 0u || breg != 0u) &&
                    (mem->op == MI_PPC_LD || mem->op == MI_PPC_ST ||
                     mem->op == MI_PPC_FLD || mem->op == MI_PPC_FST) &&
                    mem->aux_id == 0u && mem->ops[2].u.imm == 0 &&
                    gp_num(mem->ops[1].u.preg) == t) {
                    bool t_dead = (la[j + 1u].gp & (1u << t)) == 0u;
                    bool can_fuse = false;
                    if (mem->op == MI_PPC_LD) {
                        can_fuse = t_dead || gp_num(mem->ops[0].u.preg) == t;
                    } else if (mem->op == MI_PPC_ST) {
                        can_fuse = t_dead && gp_num(mem->ops[0].u.preg) != t;
                    } else {
                        can_fuse = t_dead;
                    }
                    if (can_fuse) {
                        if (j + 2u < len && mem->op == MI_PPC_LD &&
                            mem->width == 2u && !mem->is_signed &&
                            buf[j + 2u].op == MI_PPC_EXTSH &&
                            gp_num(buf[j + 2u].ops[1].u.preg) == gp_num(mem->ops[0].u.preg)) {
                            uint32_t lr = gp_num(mem->ops[0].u.preg);
                            uint32_t ed = gp_num(buf[j + 2u].ops[0].u.preg);
                            if (ed == lr || (la[j + 2u].gp & (1u << lr)) == 0u) {
                                MInst lha_m = *mem;
                                lha_m.ops[0].u.preg = buf[j + 2u].ops[0].u.preg;
                                encode_indexed_mem(ctx, &lha_m, a, breg, true);
                                if (cr0_valid && cr0_reg == ed) cr0_valid = false;
                                j += 2u;
                                continue;
                            }
                        }
                        encode_indexed_mem(ctx, mem, a, breg, false);
                        if (mem->op == MI_PPC_LD && cr0_valid &&
                            cr0_reg == gp_num(mem->ops[0].u.preg)) {
                            cr0_valid = false;
                        }
                        j += 1u;
                        continue;
                    }
                }
            }

            /* 7) `lhz r, d(b); extsh dst, r` -> `lha dst, d(b)`. */
            if (j + 1u < len && ins->op == MI_PPC_LD && ins->width == 2u && !ins->is_signed &&
                buf[j + 1u].op == MI_PPC_EXTSH) {
                uint32_t r      = gp_num(ins->ops[0].u.preg);
                uint32_t d      = gp_num(buf[j + 1u].ops[0].u.preg);
                uint32_t s      = gp_num(buf[j + 1u].ops[1].u.preg);
                uint32_t base_r = gp_num(ins->ops[1].u.preg);
                if (s == r && (d == r || (la[j + 1u].gp & (1u << r)) == 0u) &&
                    !(ins->aux_id == 2u && d == base_r)) {
                    MInst lha_m = *ins;
                    lha_m.ops[0].u.preg = buf[j + 1u].ops[0].u.preg;
                    lha_m.is_signed = true;
                    ok = encode_inst_rec(ctx, mf, &lha_m, false);
                    if (cr0_valid && (cr0_reg == d || (ins->aux_id == 2u && cr0_reg == base_r))) {
                        cr0_valid = false;
                    }
                    j += 1u;
                    continue;
                }
            }

            /* 8) Record-form ALU + `cmpwi 0, rd, 0` elision. */
            {
                uint32_t rd = 32u;
                if (j + 1u < len && ppc32_can_record_form(ins, &rd) &&
                    buf[j + 1u].op == MI_PPC_CMPWI && buf[j + 1u].ops[1].u.imm == 0 &&
                    gp_num(buf[j + 1u].ops[0].u.preg) == rd) {
                    ok = encode_inst_rec(ctx, mf, ins, true);
                    cr0_valid  = true;
                    cr0_nonneg = false;
                    cr0_reg    = rd;
                    j += 1u;
                    continue;
                }
            }

            /* Default encoding. */
            ok = encode_inst_rec(ctx, mf, ins, false);

            /* Update CR0 tracking. */
            if (ins->op == MI_PPC_ANDI) {
                cr0_valid  = true;
                cr0_nonneg = true;
                cr0_reg    = gp_num(ins->ops[0].u.preg);
            } else if (ins->op == MI_PPC_CMPWI && ins->ops[1].u.imm == 0) {
                cr0_valid  = true;
                cr0_nonneg = false;
                cr0_reg    = gp_num(ins->ops[0].u.preg);
            } else if (ppc32_inst_writes_cr0(ins)) {
                cr0_valid = false;
            } else if (cr0_valid) {
                PpcLiveMask iu, id;
                ppc32_inst_use_def(ins, mf, &iu, &id);
                if ((id.gp & (1u << cr0_reg)) != 0u) {
                    cr0_valid = false;
                }
            }
        }
    }

    /* Resolve intra-function branch fixups and .rodata jump-table relocations. */
    for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
        const Ppc32Fixup *fx = &ctx->fixups[fi];
        uint64_t dst = blk_off[fx->target_b];
        if (fx->kind == PPC32_FIX_BC14) {
            int64_t delta = (int64_t)dst - (int64_t)fx->pos;
            if (delta < -32768 || delta > 32764 || (delta & 3) != 0) {
                ok = false;
                break;
            }
            const uint8_t *p = ctx->obj->secs[fx->sec_idx].data + fx->pos;
            uint32_t orig = ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u)
                          | ((uint32_t)p[2] << 8u)  | (uint32_t)p[3];
            uint32_t patched = (orig & 0xFFFF0003u) | ((uint32_t)(int32_t)delta & 0xFFFCu);
            pir_obj_patch_u32_be(ctx->obj, fx->sec_idx, fx->pos, patched);
        } else if (fx->kind == PPC32_FIX_B24) {
            int64_t delta = (int64_t)dst - (int64_t)fx->pos;
            if (delta < -33554432 || delta > 33554428 || (delta & 3) != 0) {
                ok = false;
                break;
            }
            const uint8_t *p = ctx->obj->secs[fx->sec_idx].data + fx->pos;
            uint32_t orig = ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u)
                          | ((uint32_t)p[2] << 8u)  | (uint32_t)p[3];
            uint32_t patched = (orig & 0xFC000003u) | ((uint32_t)(int32_t)delta & 0x03FFFFFCu);
            pir_obj_patch_u32_be(ctx->obj, fx->sec_idx, fx->pos, patched);
        } else if (fx->kind == PPC32_FIX_JT_ENTRY_REL32) {
            int64_t add = (int64_t)(dst - fn_start);
            pir_obj_add_reloc_sub(ctx->obj, fx->sec_idx, fx->pos,
                                  fn_local_sym, fx->jt_sym, PIR_REL_REL32, add);
        }
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(buf);
    free(la);
    free(blk_off);
    free(live_in);
    free(live_out);
    free(pred_cnt);
    free(is_jt_tgt);
    free(tramp_inlined);
    pir_const_pool_free(&ctx->cpool);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool ppc32_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                   const PirTargetSpec *target) {
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool ppc32_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    pir_const_pool_free(&ctx->cpool);
    free(ctx->cpool_syms);
    ctx->cpool_syms     = NULL;
    ctx->cpool_syms_cap = 0u;
    return true;
}

void pir_ppc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_ppc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)calloc(1u, sizeof(Ppc32EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = ppc32_obj_emit_header;
    em->emit_function      = ppc32_obj_emit_function;
    em->emit_globals       = ppc32_obj_emit_globals;
    em->emit_module_footer = ppc32_obj_emit_footer;
}
