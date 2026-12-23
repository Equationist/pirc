/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 32-bit Big-Endian (SysV SVR4) Direct ELF32 Machine-Code Encoder.
 *
 * Mirrors src/backend/ppc32/ppc32_asm.c: MIR-level optimizations run once in
 * pir_ppc32_frame_lower(); emission applies shared CR0 record-form elision,
 * branch relaxation, .rodata FP constant pools, and PC-relative jump tables.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/ppc32/ppc32_common.h"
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
    PPC32_FIX_BC14 = 0u,
    PPC32_FIX_B24,
    PPC32_FIX_JT_ENTRY_REL32,
} Ppc32FixKind;

typedef struct {
    PirObjBaseCtx   base;
    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirObjFixupVec  fixups;
    PirObjConstPool cpool;
    uint32_t       *jt_syms;
    uint32_t        jt_count;
} Ppc32EncCtx;

static uint32_t gp_num(MPReg p) { return ppc32_gp_num(p); }
static uint32_t fp_num(MPReg p) { return ppc32_fp_num(p); }
static uint32_t redir_blk(const Ppc32EncCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}
static uint64_t cur_pos(const Ppc32EncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}
static void emit32(Ppc32EncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32_be(ctx->base.obj, ctx->cur_sec, w);
}

static void enc_li32(Ppc32EncCtx *ctx, uint32_t rd, int32_t v) {
    if (v >= -32768 && v <= 32767) {
        emit32(ctx, ppc_d(14u, rd, 0u, v)); /* li rd, v */
    } else {
        uint32_t u = (uint32_t)v;
        int32_t hi = (int32_t)(int16_t)(u >> 16u);
        uint32_t lo = u & 0xFFFFu;
        emit32(ctx, ppc_d(15u, rd, 0u, hi)); /* lis rd, hi */
        if (lo != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)lo)); /* ori rd, rd, lo */
    }
}

static void enc_b_blk(Ppc32EncCtx *ctx, uint32_t dst_blk) {
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, ppc_i(0, 0u));
    pir_obj_fixup_push(&ctx->fixups, PPC32_FIX_B24, ctx->cur_sec, pos, dst_blk, 0u);
}

static void enc_bc_blk(Ppc32EncCtx *ctx, MCond c, uint32_t dst_blk) {
    uint32_t bo = 12u, bi = 2u;
    ppc_cond_bo_bi(c, &bo, &bi);
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, ppc_b(bo, bi, 0));
        pir_obj_fixup_push(&ctx->fixups, PPC32_FIX_BC14, ctx->cur_sec, pos, dst_blk, 0u);
    } else {
        emit32(ctx, ppc_b(bo ^ 8u, bi, 8));
        enc_b_blk(ctx, dst_blk);
    }
}

static void enc_bdnz_blk(Ppc32EncCtx *ctx, uint32_t dst_blk) {
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, ppc_b(16u, 0u, 0)); /* bdnz */
        pir_obj_fixup_push(&ctx->fixups, PPC32_FIX_BC14, ctx->cur_sec, pos, dst_blk, 0u);
    } else {
        emit32(ctx, ppc_b(18u, 0u, 8)); /* bdz +8 */
        enc_b_blk(ctx, dst_blk);
    }
}

static bool encode_inst_rec(Ppc32EncCtx *ctx, const MFunc *mf, const MInst *ins, bool record_dot) {
    PirObj *obj = ctx->base.obj;
    uint32_t rc = record_dot ? 1u : 0u;

    const PpcAlu3Desc *alu = ppc_lookup_alu3(ins);
    if (alu) {
        uint32_t r0 = gp_num(ins->ops[0].u.preg);
        uint32_t r1 = gp_num(ins->ops[1].u.preg);
        uint32_t r2 = gp_num(ins->ops[2].u.preg);
        if (alu->is_xo_form) emit32(ctx, ppc_x(31u, r0, r1, r2, alu->xo32, rc));
        else                 emit32(ctx, ppc_x(31u, r1, r0, r2, alu->xo32, rc));
        return true;
    }

    const PpcFpBinDesc *fpb = ppc_lookup_fp_bin(ins->op);
    if (fpb) {
        uint32_t op  = (ins->width == 4u) ? 59u : 63u;
        uint32_t frd = fp_num(ins->ops[0].u.preg);
        uint32_t fra = fp_num(ins->ops[1].u.preg);
        uint32_t fr2 = fp_num(ins->ops[2].u.preg);
        if (fpb->uses_frc) emit32(ctx, ppc_a(op, frd, fra, 0u, fr2, fpb->xo, 0u));
        else               emit32(ctx, ppc_a(op, frd, fra, fr2, 0u, fpb->xo, 0u));
        return true;
    }

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_PPC_LI:
            enc_li32(ctx, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return true;

        case MI_PPC_MR: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t rs = gp_num(ins->ops[1].u.preg);
            if (rd != rs || record_dot) emit32(ctx, ppc_x(31u, rs, rd, rs, 444u, rc));
            return true;
        }

        case MI_PPC_MOV_SP: {
            uint32_t r = gp_num(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) emit32(ctx, ppc_x(31u, 1u, r, 1u, 444u, 0u));
            else                   emit32(ctx, ppc_x(31u, r, 1u, r, 444u, 0u));
            return true;
        }

        case MI_PPC_MFLR:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 8u, 0u, 339u, 0u));
            return true;

        case MI_PPC_MTLR:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg),
                              (ins->aux_id == 1u) ? 9u : 8u, 0u, 467u, 0u));
            return true;

        case MI_PPC_STWU:
            emit32(ctx, ppc_d(37u, 1u, 1u, (int32_t)ins->ops[0].u.imm));
            return true;

        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR: {
            bool is_tls = (ins->op == MI_PPC_TLS_ADDR);
            uint32_t rd  = gp_num(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[1].u.sym.name, false);
            int64_t  add = ins->ops[1].u.sym.offset;
            uint64_t p0  = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, rd, is_tls ? 2u : 0u, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0 + 2u, sym,
                                  is_tls ? R_PPC_TPREL16_HA : R_PPC_ADDR16_HA, add);
            uint64_t p1  = cur_pos(ctx);
            emit32(ctx, ppc_d(14u, rd, rd, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1 + 2u, sym,
                                  is_tls ? R_PPC_TPREL16_LO : R_PPC_ADDR16_LO, add);
            return true;
        }

        case MI_PPC_LD: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t rb = gp_num(ins->ops[2].u.preg);
                if (ra == 0u) { uint32_t t = ra; ra = rb; rb = t; }
                if (ins->width == 1u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, 87u, 0u)); /* lbzx */
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u));
                } else if (ins->width == 2u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, ins->is_signed ? 343u : 279u, 0u));
                } else {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, 23u, 0u)); /* lwzx */
                }
                return true;
            }
            int32_t  d   = (int32_t)ins->ops[2].u.imm;
            uint32_t upd = (ins->aux_id == 2u) ? 1u : 0u;
            if (ins->width == 1u) {
                emit32(ctx, ppc_d(34u + upd, rd, ra, d));
                if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u));
            } else if (ins->width == 2u) {
                emit32(ctx, ppc_d((ins->is_signed ? 42u : 40u) + upd, rd, ra, d));
            } else {
                emit32(ctx, ppc_d(32u + upd, rd, ra, d));
            }
            return true;
        }

        case MI_PPC_ST: {
            uint32_t rs = gp_num(ins->ops[0].u.preg);
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t rb = gp_num(ins->ops[2].u.preg);
                if (ra == 0u) { uint32_t t = ra; ra = rb; rb = t; }
                uint32_t xo = (ins->width == 1u) ? 215u : (ins->width == 2u) ? 407u : 151u;
                emit32(ctx, ppc_x(31u, rs, ra, rb, xo, 0u));
                return true;
            }
            uint32_t base_op = (ins->width == 1u) ? 38u : (ins->width == 2u) ? 44u : 36u;
            emit32(ctx, ppc_d(base_op + ((ins->aux_id == 2u) ? 1u : 0u),
                              rs, ra, (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_PPC_FLD:
        case MI_PPC_FST: {
            uint32_t fr = fp_num(ins->ops[0].u.preg);
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t rb = gp_num(ins->ops[2].u.preg);
                if (ra == 0u) { uint32_t t = ra; ra = rb; rb = t; }
                uint32_t xo = (ins->op == MI_PPC_FLD)
                            ? ((ins->width == 4u) ? 535u : 599u)
                            : ((ins->width == 4u) ? 663u : 727u);
                emit32(ctx, ppc_x(31u, fr, ra, rb, xo, 0u));
                return true;
            }
            uint32_t op = (ins->op == MI_PPC_FLD)
                        ? ((ins->width == 4u) ? 48u : 50u)
                        : ((ins->width == 4u) ? 52u : 54u);
            emit32(ctx, ppc_d(op, fr, ra, (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_PPC_SUB:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[2].u.preg), gp_num(ins->ops[1].u.preg), 40u, rc));
            return true;

        case MI_PPC_NEG:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), 0u, 104u, rc));
            return true;

        case MI_PPC_MULLI:
            emit32(ctx, ppc_d(7u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_SLW:
            /* aux_id == 1: rlwnm (regular slw handled by ppc_lookup_alu3) */
            emit32(ctx, ppc_m(23u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[2].u.preg), 0u, 31u, rc));
            return true;

        case MI_PPC_ADDI:
            emit32(ctx, ppc_d(record_dot ? 13u : 14u, gp_num(ins->ops[0].u.preg),
                              gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_SLWI:
        case MI_PPC_SRWI: {
            uint32_t ra = gp_num(ins->ops[0].u.preg);
            uint32_t rs = gp_num(ins->ops[1].u.preg);
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            if (ins->aux_id == 1u) {
                emit32(ctx, ppc_m(21u, rs, ra, sh,
                                  (uint32_t)ins->aux_width & 31u,
                                  (uint32_t)ins->aux_lane2 & 31u, rc));
            } else if (ins->op == MI_PPC_SLWI) {
                emit32(ctx, ppc_m(21u, rs, ra, sh, 0u, 31u - sh, rc));
            } else {
                emit32(ctx, ppc_m(21u, rs, ra, (32u - sh) & 31u, sh, 31u, rc));
            }
            return true;
        }

        case MI_PPC_SRAWI:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg),
                              (uint32_t)ins->ops[2].u.imm & 31u, 824u, rc));
            return true;

        case MI_PPC_ANDI:
        case MI_PPC_ORI:
        case MI_PPC_XORI: {
            uint32_t op = (ins->op == MI_PPC_ANDI) ? 28u : (ins->op == MI_PPC_ORI) ? 24u : 26u;
            emit32(ctx, ppc_d(op, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg),
                              0u, (ins->op == MI_PPC_EXTSB) ? 954u : 922u, rc));
            return true;

        case MI_T2_BITOP:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[0].u.preg), 0u, 26u, 0u));
            return true;

        case MI_PPC_CMPW:
        case MI_PPC_CMPLW:
            emit32(ctx, ppc_x(31u, 0u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                              (ins->op == MI_PPC_CMPW) ? 0u : 32u, 0u));
            return true;

        case MI_PPC_CMPWI:
        case MI_PPC_CMPLWI:
            emit32(ctx, ppc_d((ins->op == MI_PPC_CMPWI) ? 11u : 10u, 0u,
                              gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm));
            return true;

        case MI_PPC_CROR:
            emit32(ctx, ppc_x(19u, (ins->aux_id >> 16u) & 31u,
                              (ins->aux_id >> 8u) & 31u, ins->aux_id & 31u, 449u, 0u));
            return true;

        case MI_PPC_SETCC: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t rot = 3u;
            bool inv = false;
            ppc_setcc_rot_inv(ins->ops[1].u.cond, &rot, &inv);
            emit32(ctx, ppc_x(31u, rd, 0u, 0u, 19u, 0u));     /* mfcr rd */
            emit32(ctx, ppc_m(21u, rd, rd, rot, 31u, 31u, 0u)); /* rlwinm rd, rd, rot, 31, 31 */
            if (inv) emit32(ctx, ppc_d(26u, rd, rd, 1));      /* xori rd, rd, 1 */
            return true;
        }

        case MI_PPC_SYNC:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED: break;
                case PIR_ORDER_ACQUIRE: emit32(ctx, PPC_INSN_LWSYNC); break;
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST: emit32(ctx, PPC_INSN_SYNC); break;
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
                emit32(ctx, ppc_x(31u, rd, 0u, ptr, 20u, 0u));
                uint32_t alu_w = ppc_rmw_alu_word(rop, 11u, rd, val);
                if (alu_w != 0u) emit32(ctx, alu_w);
                emit32(ctx, ppc_x(31u, 11u, 0u, ptr, 150u, 1u));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back));
                emit32(ctx, PPC_INSN_ISYNC);
            } else {
                uint32_t wmask   = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_m(21u, ptr, 11u, 0u, 0u, 29u, 0u));
                emit32(ctx, ppc_d(28u, ptr, 12u, (int32_t)offmask));
                emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask));
                emit32(ctx, ppc_m(21u, 12u, 12u, 3u, 0u, 28u, 0u));
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, rd, 0u, 11u, 20u, 0u));
                emit32(ctx, ppc_x(31u, rd, 0u, 12u, 536u, 0u));
                uint32_t alu_w = ppc_rmw_alu_word(rop, 0u, 0u, val);
                if (alu_w != 0u) emit32(ctx, alu_w);
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, rd, 316u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, rd, 316u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, 11u, 150u, 1u));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back));
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_x(31u, rd, rd, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, rd, rd, (int32_t)wmask));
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
                emit32(ctx, ppc_x(31u, r_old, 0u, ptr, 20u, 0u));
                emit32(ctx, ppc_x(31u, 0u, r_old, exp, 0u, 0u));
                uint64_t bne_fail_pos = cur_pos(ctx);
                emit32(ctx, 0u);
                emit32(ctx, ppc_x(31u, des, 0u, ptr, 150u, 1u));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back));
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));
                uint64_t b_done_pos = cur_pos(ctx);
                emit32(ctx, 0u);
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(obj, ctx->cur_sec, bne_fail_pos,
                                     ppc_b(4u, 2u, (int32_t)((int64_t)fail_pos - (int64_t)bne_fail_pos)));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));
                uint64_t done_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(obj, ctx->cur_sec, b_done_pos,
                                     ppc_i((int32_t)((int64_t)done_pos - (int64_t)b_done_pos), 0u));
            } else {
                uint32_t wmask   = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_m(21u, ptr, 11u, 0u, 0u, 29u, 0u));
                emit32(ctx, ppc_d(28u, ptr, 12u, (int32_t)offmask));
                emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask));
                emit32(ctx, ppc_m(21u, 12u, 12u, 3u, 0u, 28u, 0u));
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, r_old, 0u, 11u, 20u, 0u));
                emit32(ctx, ppc_x(31u, r_old, 0u, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_d(28u, exp, r_ok, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, r_ok, 0u, 0u));
                uint64_t bne_fail_pos = cur_pos(ctx);
                emit32(ctx, 0u);
                emit32(ctx, ppc_x(31u, 0u, 0u, des, 316u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, r_old, 316u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, 11u, 150u, 1u));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, ppc_b(6u, 2u, back));
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_x(31u, r_old, r_old, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, r_old, r_old, (int32_t)wmask));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));
                uint64_t b_done_pos = cur_pos(ctx);
                emit32(ctx, 0u);
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(obj, ctx->cur_sec, bne_fail_pos,
                                     ppc_b(4u, 2u, (int32_t)((int64_t)fail_pos - (int64_t)bne_fail_pos)));
                emit32(ctx, ppc_x(31u, 0u, r_old, 0u, 444u, 0u));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));
                uint64_t done_pos = cur_pos(ctx);
                pir_obj_patch_u32_be(obj, ctx->cur_sec, b_done_pos,
                                     ppc_i((int32_t)((int64_t)done_pos - (int64_t)b_done_pos), 0u));
            }
            return true;
        }

        case MI_PPC_FMR: {
            uint32_t fd = fp_num(ins->ops[0].u.preg);
            uint32_t fs = fp_num(ins->ops[1].u.preg);
            if (fd != fs) emit32(ctx, ppc_x(63u, fd, 0u, fs, 72u, 0u));
            return true;
        }

        case MI_PPC_LOAD_IMM_FP: {
            uint32_t fd   = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint8_t  w    = (ins->width == 4u) ? 4u : 8u;
            uint32_t sym  = pir_obj_const_pool_intern(&ctx->cpool, obj, bits, w, w);
            uint64_t p0   = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, 12u, 0u, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0 + 2u, sym, R_PPC_ADDR16_HA, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, ppc_d((w == 4u) ? 48u : 50u, fd, 12u, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1 + 2u, sym, R_PPC_ADDR16_LO, 0);
            return true;
        }

        case MI_T2_FMADD: {
            const PpcFmaddDesc *fd = ppc_lookup_fmadd(ins->aux_id);
            uint32_t op = (ins->width == 4u) ? 59u : 63u;
            emit32(ctx, ppc_a(op, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg),
                              fp_num(ins->ops[3].u.preg), fp_num(ins->ops[2].u.preg), fd->xo, 0u));
            return true;
        }

        case MI_PPC_FNEG:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ: {
            uint32_t xo = (ins->op == MI_PPC_FNEG) ? 40u : (ins->op == MI_PPC_FRSP) ? 12u : 15u;
            emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u,
                              fp_num(ins->ops[1].u.preg), xo, 0u));
            return true;
        }

        case MI_PPC_FCMPU:
            emit32(ctx, ppc_x(63u, 0u, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), 0u, 0u));
            return true;

        case MI_PPC_B:
            enc_b_blk(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_PPC_BC:
            if (ins->aux_id == 1u) enc_bdnz_blk(ctx, redir_blk(ctx, ins->ops[1].u.block_id));
            else enc_bc_blk(ctx, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            return true;

        case MI_PPC_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[0].u.sym.name, false);
            if (ins->aux_id == 1u)      emit32(ctx, PPC_INSN_CRXOR_6);
            else if (ins->aux_id >= 2u) emit32(ctx, PPC_INSN_CREQV_6);
            uint64_t p = cur_pos(ctx);
            emit32(ctx, ppc_i(0, 1u));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p, sym, R_PPC_REL24, 0);
            return true;
        }

        case MI_PPC_CALL_IND:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 9u, 0u, 467u, 0u));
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
                emit32(ctx, ppc_x(31u, rv, 11u, rv, 444u, 0u));
            } else if (rv != 0u && jt->min_val >= -32767 && jt->min_val <= 32768) {
                emit32(ctx, ppc_d(14u, 11u, rv, (int32_t)(-jt->min_val)));
            } else {
                enc_li32(ctx, 12u, (int32_t)jt->min_val);
                emit32(ctx, ppc_x(31u, 11u, 12u, rv, 40u, 0u));
            }
            if (jt->num_entries <= 65535u) {
                emit32(ctx, ppc_d(10u, 0u, 11u, (int32_t)jt->num_entries));
            } else {
                enc_li32(ctx, 12u, (int32_t)jt->num_entries);
                emit32(ctx, ppc_x(31u, 0u, 11u, 12u, 32u, 0u));
            }
            enc_bc_blk(ctx, MCOND_GE, def_b);

            uint32_t jt_sym = (jt_id < ctx->jt_count) ? ctx->jt_syms[jt_id] : UINT32_MAX;
            if (jt_sym == UINT32_MAX) {
                uint32_t ro_sec = pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);
                pir_obj_sec_align(obj, ro_sec, 4u);
                uint64_t jt_off = obj->secs[ro_sec].len;
                char jt_name[64];
                snprintf(jt_name, sizeof(jt_name), ".LJT%u_%u", ctx->cur_fn_idx, jt_id);
                jt_sym = pir_obj_define_sym(obj, jt_name, true, ro_sec, jt_off,
                                            (uint64_t)jt->num_entries * 4u,
                                            PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    uint64_t ep = obj->secs[ro_sec].len;
                    pir_obj_emit_u32_be(obj, ro_sec, 0u);
                    pir_obj_fixup_push(&ctx->fixups, PPC32_FIX_JT_ENTRY_REL32, ro_sec, ep,
                                       redir_blk(ctx, jt->targets[e]), jt_sym);
                }
                if (jt_id < ctx->jt_count) ctx->jt_syms[jt_id] = jt_sym;
            }

            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, 12u, 0u, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0 + 2u, jt_sym, R_PPC_ADDR16_HA, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, ppc_d(14u, 12u, 12u, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1 + 2u, jt_sym, R_PPC_ADDR16_LO, 0);
            emit32(ctx, ppc_m(21u, 11u, 11u, 2u, 0u, 29u, 0u));
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 23u, 0u));
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 266u, 0u));
            emit32(ctx, ppc_x(31u, 11u, 9u, 0u, 467u, 0u));
            emit32(ctx, PPC_INSN_BCTR);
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

static bool ppc32_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;
    uint32_t nb = mf->blocks.len;

    ctx->cur_sec    = pir_obj_begin_func_section(obj, fn, false, 4u);
    ctx->cur_fn_idx = mf->fn_index;
    pir_obj_fixup_clear(&ctx->fixups);
    pir_obj_const_pool_clear(&ctx->cpool);

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += ppc32_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 6000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir = blk_redir;

    uint64_t *blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    uint64_t fn_start = cur_pos(ctx);
    PirObjSecSnap snap = pir_obj_snap_take(obj, ctx->cur_sec);

    uint32_t fn_sym = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec,
                                         fn_start, 0u, pir_obj_bind_from_linkage(fn->linkage),
                                         PIR_SYM_FUNC);
    uint32_t fn_local_sym = fn_sym;
    if (mf->jtables.len > 0u) {
        char fn_loc_name[64];
        snprintf(fn_loc_name, sizeof(fn_loc_name), ".Lfn%u", mf->fn_index);
        fn_local_sym = pir_obj_define_sym(obj, fn_loc_name, true, ctx->cur_sec,
                                          fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
    }

    bool ok = true;
    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)malloc((size_t)ctx->jt_count * sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            pir_obj_snap_restore(obj, &snap);
            pir_obj_const_pool_clear(&ctx->cpool);
            ctx->need_branch_relax = true;
        }
        for (uint32_t j = 0u; j < ctx->jt_count; ++j) ctx->jt_syms[j] = UINT32_MAX;
        pir_obj_fixup_clear(&ctx->fixups);
        ok = true;

        for (uint32_t b = 0u; b < nb && ok; ++b) {
            if (blk_skip[b]) continue;
            const MBlock *blk = &mf->blocks.data[b];
            blk_off[b] = cur_pos(ctx);
            uint32_t next_blk = next_live[b];

            const MInst *insts = blk->insts.data;
            uint32_t len = blk->insts.len;
            Ppc32Cr0State cr0 = { false, false, 32u };

            for (uint32_t j = 0u; j < len && ok; ++j) {
                const MInst *ins = &insts[j];

                if (j + 2u == len && ins->op == MI_PPC_BC && ins->aux_id == 0u &&
                    insts[j + 1u].op == MI_PPC_B) {
                    uint32_t t1 = redir_blk(ctx, ins->ops[1].u.block_id);
                    uint32_t t2 = redir_blk(ctx, insts[j + 1u].ops[0].u.block_id);
                    MCond cc = ins->ops[0].u.cond;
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
                }
                if (j + 1u == len && ins->op == MI_PPC_B) {
                    if (redir_blk(ctx, ins->ops[0].u.block_id) == next_blk) continue;
                }

                bool record_dot = false;
                if (ppc32_step_cr0_peephole(mf, insts, len, &j, &cr0, &record_dot)) continue;
                ok = encode_inst_rec(ctx, mf, ins, record_dot);
            }
        }

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
            const PirObjFixup *fx = &ctx->fixups.data[fi];
            uint64_t dst = blk_off[fx->target];
            PirObjSec *sec = &obj->secs[fx->sec_idx];
            if (fx->kind == PPC32_FIX_BC14) {
                int64_t delta = (int64_t)dst - (int64_t)fx->pos;
                if (delta < -32768 || delta > 32764 || (delta & 3) != 0) {
                    if (!ctx->need_branch_relax && attempt == 0) { need_retry = true; break; }
                    ok = false;
                    break;
                }
                uint32_t orig = 0u;
                if (!pir_obj_sec_read_u32(sec, sec->data, fx->pos, true, &orig)) { ok = false; break; }
                uint32_t patched = (orig & 0xFFFF0003u) | ((uint32_t)(int32_t)delta & 0xFFFCu);
                if (!pir_obj_patch_sec_u32(sec, sec->data, fx->pos, patched, true)) { ok = false; break; }
            } else if (fx->kind == PPC32_FIX_B24) {
                int64_t delta = (int64_t)dst - (int64_t)fx->pos;
                if (delta < -33554432 || delta > 33554428 || (delta & 3) != 0) { ok = false; break; }
                uint32_t orig = 0u;
                if (!pir_obj_sec_read_u32(sec, sec->data, fx->pos, true, &orig)) { ok = false; break; }
                uint32_t patched = (orig & 0xFC000003u) | ((uint32_t)(int32_t)delta & 0x03FFFFFCu);
                if (!pir_obj_patch_sec_u32(sec, sec->data, fx->pos, patched, true)) { ok = false; break; }
            } else if (fx->kind == PPC32_FIX_JT_ENTRY_REL32) {
                int64_t add = (int64_t)(dst - fn_start);
                pir_obj_add_reloc_sub(obj, fx->sec_idx, fx->pos,
                                      fn_local_sym, (uint32_t)fx->aux, PIR_REL_REL32, add);
            }
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(obj, fn_sym, cur_pos(ctx) - fn_start);

    free(ctx->jt_syms);
    ctx->jt_syms  = NULL;
    ctx->jt_count = 0u;
    free(blk_off);
    ctx->blk_redir = NULL;
    free(next_live);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool ppc32_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)em->ctx;
    pir_obj_fixup_free(&ctx->fixups);
    pir_obj_const_pool_free(&ctx->cpool);
    return true;
}

void pir_ppc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_ppc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Ppc32EncCtx *ctx = (Ppc32EncCtx *)calloc(1u, sizeof(Ppc32EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, ppc32_obj_emit_function);
    em->emit_module_footer = ppc32_obj_emit_footer;
}
