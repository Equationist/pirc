/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 64-bit LE/BE (ELFv2 / POWER8) Direct ELF64 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/ppc32/ppc32_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard PPC64 ELFv2 ELF64 RELA relocations */
#define R_PPC64_REL24      10u
#define R_PPC64_TOC16_LO   48u
#define R_PPC64_TOC16_HA   50u
#define R_PPC64_TPREL16_LO 70u
#define R_PPC64_TPREL16_HA 72u
#define R_PPC64_REL16_LO   250u
#define R_PPC64_REL16_HA   252u

/* ELFv2 STO_PPC64_LOCAL_BIT for 2-instruction (+8 byte) local entry point */
#define STO_PPC64_LOCAL_8  0x60u

typedef enum {
    PPC64_FIX_B24 = 0u,
    PPC64_FIX_BC14,
    PPC64_FIX_JT_ENTRY,
} Ppc64FixKind;

typedef struct {
    PirObjBaseCtx   base;
    uint32_t        cur_sec;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirObjFixupVec  fixups;
    PirObjConstPool cpool;
    uint32_t       *jt_syms;
    uint32_t        jt_count;
} Ppc64EncCtx;

static uint32_t gp_num(MPReg p) { return ppc32_gp_num(p); }
static uint32_t fp_num(MPReg p) { return ppc32_fp_num(p); }
static uint32_t redir_blk(const Ppc64EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}
static uint64_t cur_pos(const Ppc64EncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}
static void emit32(Ppc64EncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32(ctx->base.obj, ctx->cur_sec, w);
}

static bool patch32(Ppc64EncCtx *ctx, uint64_t pos, uint32_t w) {
    PirObjSec *sec = &ctx->base.obj->secs[ctx->cur_sec];
    return pir_obj_patch_sec_u32(sec, sec->data, pos, w, ctx->base.target->is_big_endian);
}

static bool read32(const Ppc64EncCtx *ctx, uint64_t pos, uint32_t *out) {
    const PirObjSec *sec = &ctx->base.obj->secs[ctx->cur_sec];
    return pir_obj_sec_read_u32(sec, sec->data, pos, ctx->base.target->is_big_endian, out);
}

static uint64_t reloc16_off(const Ppc64EncCtx *ctx) {
    return ctx->base.target->is_big_endian ? 2u : 0u;
}

static void enc_li64(Ppc64EncCtx *ctx, uint32_t rd, int64_t v) {
    if (v >= -32768 && v <= 32767) {
        emit32(ctx, ppc_d(14u, rd, 0u, (int32_t)v));
        return;
    }
    if (v >= INT32_MIN && v <= INT32_MAX) {
        uint32_t u = (uint32_t)(int32_t)v;
        int16_t hi = (int16_t)(u >> 16u);
        uint32_t lo = u & 0xFFFFu;
        emit32(ctx, ppc_d(15u, rd, 0u, (int32_t)hi));
        if (lo != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)lo));
        return;
    }
    uint64_t u = (uint64_t)v;
    int16_t  w3 = (int16_t)((u >> 48u) & 0xFFFFu);
    uint32_t w2 = (uint32_t)((u >> 32u) & 0xFFFFu);
    uint32_t w1 = (uint32_t)((u >> 16u) & 0xFFFFu);
    uint32_t w0 = (uint32_t)(u & 0xFFFFu);
    if (w3 == 0 && w2 == 0) {
        emit32(ctx, ppc_d(14u, rd, 0u, 0));
        if (w1 != 0u) emit32(ctx, ppc_d(25u, rd, rd, (int32_t)w1));
        if (w0 != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)w0));
        return;
    }
    if (w3 == 0 && w2 < 32768u) {
        emit32(ctx, ppc_d(14u, rd, 0u, (int32_t)w2));
    } else if (w3 == -1 && w2 >= 32768u) {
        emit32(ctx, ppc_d(14u, rd, 0u, (int32_t)(int16_t)w2));
    } else {
        emit32(ctx, ppc_d(15u, rd, 0u, (int32_t)w3));
        if (w2 != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)w2));
    }
    emit32(ctx, ppc_md(rd, rd, 32u, 31u, 1u));
    if (w1 != 0u) emit32(ctx, ppc_d(25u, rd, rd, (int32_t)w1));
    if (w0 != 0u) emit32(ctx, ppc_d(24u, rd, rd, (int32_t)w0));
}

static void enc_bc_block(Ppc64EncCtx *ctx, MCond c, uint32_t dst_blk) {
    uint32_t bo = 12u, bi = 2u;
    ppc_cond_bo_bi(c, &bo, &bi);
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, ppc_b(bo, bi, 0));
        pir_obj_fixup_push(&ctx->fixups, PPC64_FIX_BC14, ctx->cur_sec, pos, dst_blk, 0u);
    } else {
        emit32(ctx, ppc_b(bo ^ 8u, bi, 8));
        uint64_t bpos = cur_pos(ctx);
        emit32(ctx, ppc_i(0, 0u));
        pir_obj_fixup_push(&ctx->fixups, PPC64_FIX_B24, ctx->cur_sec, bpos, dst_blk, 0u);
    }
}

static void enc_toc_addr(Ppc64EncCtx *ctx, uint32_t rd, uint32_t sym) {
    PirObj *obj = ctx->base.obj;
    uint64_t roff = reloc16_off(ctx);
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, ppc_d(15u, rd, 2u, 0));
    pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0 + roff, sym, R_PPC64_TOC16_HA, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, ppc_d(14u, rd, rd, 0));
    pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1 + roff, sym, R_PPC64_TOC16_LO, 0);
}

static bool encode_inst(Ppc64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    PirObj *obj = ctx->base.obj;
    const PirTargetSpec *target = ctx->base.target;

    const PpcAlu3Desc *alu = ppc_lookup_alu3(ins);
    if (alu) {
        uint32_t r0 = gp_num(ins->ops[0].u.preg);
        uint32_t r1 = gp_num(ins->ops[1].u.preg);
        uint32_t r2 = gp_num(ins->ops[2].u.preg);
        uint32_t xo = (ins->width == 8u) ? alu->xo64 : alu->xo32;
        if (alu->is_xo_form) emit32(ctx, ppc_x(31u, r0, r1, r2, xo, 0u));
        else                 emit32(ctx, ppc_x(31u, r1, r0, r2, xo, 0u));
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

    const Ppc64VecOpDesc *vx3 = ppc64_lookup_vec_vx3(ins->op, pir_isel_vec_arr_elem_bytes(ins->arr));
    if (vx3) {
        emit32(ctx, ppc_vx(fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg),
                           fp_num(ins->ops[2].u.preg), vx3->xo));
        return true;
    }

    const Ppc64VecFpDesc *vfp = ppc64_lookup_vec_fp(ins->op, ins->arr == MARR_2D);
    if (vfp) {
        if (vfp->is_xx2) {
            emit32(ctx, ppc_xx2(32u + fp_num(ins->ops[0].u.preg),
                                32u + fp_num(ins->ops[1].u.preg), vfp->xo));
        } else {
            emit32(ctx, ppc_xx3(32u + fp_num(ins->ops[0].u.preg),
                                32u + fp_num(ins->ops[1].u.preg),
                                32u + fp_num(ins->ops[2].u.preg), vfp->xo));
        }
        return true;
    }

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_PPC_LI:
            enc_li64(ctx, gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_PPC_MR: {
            uint32_t d = gp_num(ins->ops[0].u.preg), s = gp_num(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, ppc_x(31u, s, d, s, 444u, 0u));
            return true;
        }

        case MI_PPC_MOV_SP: {
            uint32_t r = gp_num(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) emit32(ctx, ppc_x(31u, 1u, r, 1u, 444u, 0u));
            else                   emit32(ctx, ppc_x(31u, r, 1u, r, 444u, 0u));
            return true;
        }

        case MI_PPC_MFLR: emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 8u, 0u, 339u, 0u)); return true;
        case MI_PPC_MTLR: emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), 8u, 0u, 467u, 0u)); return true;
        case MI_PPC_STWU: emit32(ctx, ppc_ds(62u, 1u, 1u, (int32_t)ins->ops[0].u.imm, 1u)); return true;

        case MI_PPC_SYM_ADDR:
            enc_toc_addr(ctx, gp_num(ins->ops[0].u.preg),
                         pir_obj_find_or_add_sym(obj, ins->ops[1].u.sym.name, false));
            return true;

        case MI_PPC_TLS_ADDR: {
            uint32_t rd  = gp_num(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[1].u.sym.name, false);
            if (target->os == PIR_OS_BAREMETAL) {
                enc_toc_addr(ctx, rd, sym);
            } else {
                uint64_t roff = reloc16_off(ctx);
                uint64_t p0 = cur_pos(ctx);
                emit32(ctx, ppc_d(15u, rd, 13u, 0));
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0 + roff, sym, R_PPC64_TPREL16_HA, 0);
                uint64_t p1 = cur_pos(ctx);
                emit32(ctx, ppc_d(14u, rd, rd, 0));
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1 + roff, sym, R_PPC64_TPREL16_LO, 0);
            }
            return true;
        }

        case MI_PPC_LD: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t rb = gp_num(ins->ops[2].u.preg);
                if (ins->width == 1u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, 87u, 0u));
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u));
                } else if (ins->width == 2u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, ins->is_signed ? 343u : 279u, 0u));
                } else if (ins->width == 4u) {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, ins->is_signed ? 341u : 23u, 0u));
                } else {
                    emit32(ctx, ppc_x(31u, rd, ra, rb, 21u, 0u));
                }
                return true;
            }
            int32_t d = (int32_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                emit32(ctx, ppc_d(34u, rd, ra, d));
                if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u));
            } else if (ins->width == 2u) {
                emit32(ctx, ppc_d(ins->is_signed ? 42u : 40u, rd, ra, d));
            } else if (ins->width == 4u) {
                if (ins->is_signed && (d & 3) == 0) {
                    emit32(ctx, ppc_ds(58u, rd, ra, d, 2u));
                } else {
                    emit32(ctx, ppc_d(32u, rd, ra, d));
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 986u, 0u));
                }
            } else {
                emit32(ctx, ppc_ds(58u, rd, ra, d, 0u));
            }
            return true;
        }

        case MI_PPC_ST: {
            uint32_t rs = gp_num(ins->ops[0].u.preg);
            uint32_t ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t xo = (ins->width == 1u) ? 215u : (ins->width == 2u) ? 407u
                            : (ins->width == 4u) ? 151u : 149u;
                emit32(ctx, ppc_x(31u, rs, ra, gp_num(ins->ops[2].u.preg), xo, 0u));
                return true;
            }
            int32_t d = (int32_t)ins->ops[2].u.imm;
            if (ins->width == 1u)      emit32(ctx, ppc_d(38u, rs, ra, d));
            else if (ins->width == 2u) emit32(ctx, ppc_d(44u, rs, ra, d));
            else if (ins->width == 4u) emit32(ctx, ppc_d(36u, rs, ra, d));
            else                       emit32(ctx, ppc_ds(62u, rs, ra, d, 0u));
            return true;
        }

        case MI_PPC_FLD:
        case MI_PPC_FST: {
            uint32_t fr = fp_num(ins->ops[0].u.preg), ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                uint32_t xo = (ins->op == MI_PPC_FLD)
                            ? (ins->width == 4u ? 535u : 599u)
                            : (ins->width == 4u ? 663u : 727u);
                emit32(ctx, ppc_x(31u, fr, ra, gp_num(ins->ops[2].u.preg), xo, 0u));
                return true;
            }
            uint32_t op = (ins->op == MI_PPC_FLD)
                        ? (ins->width == 4u ? 48u : 50u)
                        : (ins->width == 4u ? 52u : 54u);
            emit32(ctx, ppc_d(op, fr, ra, (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_PPC_SUB:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg),
                              gp_num(ins->ops[1].u.preg), 40u, 0u));
            return true;
        case MI_PPC_NEG:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0u, 104u, 0u));
            return true;
        case MI_PPC_MULLI:
            emit32(ctx, ppc_d(7u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                              (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_PPC_SLW: {
            /* aux_id == 1: rotate-left (regular slw/sld handled by ppc_lookup_alu3) */
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg),
                     rb = gp_num(ins->ops[2].u.preg);
            if (ins->width == 8u) {
                emit32(ctx, (30u << 26u) | (rs << 21u) | (ra << 16u) | (rb << 11u) | (8u << 1u));
            } else {
                emit32(ctx, ppc_m(23u, rs, ra, rb, 0u, 31u, 0u));
            }
            return true;
        }

        case MI_PPC_ADDI: emit32(ctx, ppc_d(14u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_PPC_ANDI: emit32(ctx, ppc_d(28u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_PPC_ORI:  emit32(ctx, ppc_d(24u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_PPC_XORI: emit32(ctx, ppc_d(26u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;

        case MI_PPC_SLWI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->width == 8u) emit32(ctx, ppc_md(rs, ra, sh & 63u, 63u - (sh & 63u), 1u));
            else                  emit32(ctx, ppc_m(21u, rs, ra, sh & 31u, 0u, 31u - (sh & 31u), 0u));
            return true;
        }
        case MI_PPC_SRWI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->aux_id == 1u) {
                if (ins->width == 8u) emit32(ctx, ppc_md(rs, ra, sh & 63u, 0u, 0u));
                else                  emit32(ctx, ppc_m(21u, rs, ra, sh & 31u, 0u, 31u, 0u));
            } else if (ins->width == 8u) {
                emit32(ctx, ppc_md(rs, ra, (64u - (sh & 63u)) & 63u, sh & 63u, 0u));
            } else {
                emit32(ctx, ppc_m(21u, rs, ra, (32u - (sh & 31u)) & 31u, sh & 31u, 31u, 0u));
            }
            return true;
        }
        case MI_PPC_SRAWI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->width == 8u) {
                uint32_t s5 = sh & 31u, s1 = (sh >> 5u) & 1u;
                emit32(ctx, (31u << 26u) | (rs << 21u) | (ra << 16u) | (s5 << 11u) | (413u << 2u) | (s1 << 1u));
            } else {
                emit32(ctx, ppc_x(31u, rs, ra, sh & 31u, 824u, 0u));
            }
            return true;
        }

        case MI_PPC_EXTSB: {
            uint32_t ra = gp_num(ins->ops[0].u.preg), rs = gp_num(ins->ops[1].u.preg);
            if (ins->aux_id == 1u) emit32(ctx, ppc_md(rs, ra, 0u, 32u, 0u));
            else                   emit32(ctx, ppc_x(31u, rs, ra, 0u, 954u, 0u));
            return true;
        }
        case MI_PPC_EXTSH:
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), 0u,
                              ins->width == 8u ? 986u : 922u, 0u));
            return true;

        case MI_PPC_CMPW:   emit32(ctx, ppc_x(31u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0u, 0u)); return true;
        case MI_PPC_CMPWI:  emit32(ctx, ppc_d(11u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm)); return true;
        case MI_PPC_CMPLW:  emit32(ctx, ppc_x(31u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 32u, 0u)); return true;
        case MI_PPC_CMPLWI: emit32(ctx, ppc_d(10u, ins->width == 8u ? 1u : 0u, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm)); return true;

        case MI_PPC_CROR:
            emit32(ctx, ppc_x(19u, (ins->aux_id >> 16u) & 31u, (ins->aux_id >> 8u) & 31u,
                              ins->aux_id & 31u, 449u, 0u));
            return true;

        case MI_PPC_ISEL:
            emit32(ctx, ppc_a(31u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                              gp_num(ins->ops[2].u.preg), ins->aux_id & 31u, 15u, 0u));
            return true;

        case MI_PPC_SETCC: {
            uint32_t rd = gp_num(ins->ops[0].u.preg), rot = 3u;
            bool inv = false;
            ppc_setcc_rot_inv(ins->ops[1].u.cond, &rot, &inv);
            emit32(ctx, ppc_x(31u, rd, 0u, 0u, 19u, 0u));
            emit32(ctx, ppc_m(21u, rd, rd, rot, 31u, 31u, 0u));
            if (inv) emit32(ctx, ppc_d(26u, rd, rd, 1));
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
            if (ins->width == 8u || ins->width == 4u) {
                uint32_t ldx = (ins->width == 8u) ? 84u : 20u;
                uint32_t stx = (ins->width == 8u) ? 214u : 150u;
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, rd, 0u, ptr, ldx, 0u));
                uint32_t alu_w = ppc_rmw_alu_word(rop, 0u, rd, val);
                if (alu_w != 0u) emit32(ctx, alu_w);
                emit32(ctx, ppc_x(31u, 0u, 0u, ptr, stx, 1u));
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx))));
                emit32(ctx, PPC_INSN_ISYNC);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_x(31u, ptr, 0u, ptr, 444u, 0u));
                emit32(ctx, ppc_md(0u, 11u, 0u, 61u, 1u));
                emit32(ctx, ppc_d(28u, 0u, 12u, (int32_t)offmask));
                if (target->is_big_endian) emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask));
                emit32(ctx, ppc_m(21u, 12u, 12u, 3u, 0u, 28u, 0u));
                uint64_t lp = cur_pos(ctx);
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
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx))));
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
            if (ins->width == 8u || ins->width == 4u) {
                uint32_t ldx = (ins->width == 8u) ? 84u : 20u;
                uint32_t stx = (ins->width == 8u) ? 214u : 150u;
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, r_old, 0u, ptr, ldx, 0u));
                emit32(ctx, ppc_x(31u, ins->width == 8u ? 1u : 0u, r_old, exp, 0u, 0u));
                uint64_t bne_p = cur_pos(ctx);
                emit32(ctx, ppc_b(4u, 2u, 0));
                emit32(ctx, ppc_x(31u, des, 0u, ptr, stx, 1u));
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx))));
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));
                emit32(ctx, ppc_i(8, 0u));
                uint64_t fail_p = cur_pos(ctx);
                if (!patch32(ctx, bne_p, ppc_b(4u, 2u, (int32_t)((int64_t)fail_p - (int64_t)bne_p)))) return false;
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));
            } else {
                uint32_t wmask = (ins->width == 1u) ? 255u : 65535u;
                uint32_t offmask = (ins->width == 1u) ? 3u : 2u;
                emit32(ctx, ppc_x(31u, ptr, 0u, ptr, 444u, 0u));
                emit32(ctx, ppc_md(0u, 11u, 0u, 61u, 1u));
                emit32(ctx, ppc_d(28u, 0u, 12u, (int32_t)offmask));
                if (target->is_big_endian) emit32(ctx, ppc_d(26u, 12u, 12u, (int32_t)offmask));
                emit32(ctx, ppc_m(21u, 12u, 12u, 3u, 0u, 28u, 0u));
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, ppc_x(31u, r_old, 0u, 11u, 20u, 0u));
                emit32(ctx, ppc_x(31u, r_old, 0u, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_d(28u, exp, r_ok, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, r_ok, 0u, 0u));
                uint64_t bne_p = cur_pos(ctx);
                emit32(ctx, ppc_b(4u, 2u, 0));
                emit32(ctx, ppc_x(31u, 0u, 0u, des, 316u, 0u));
                emit32(ctx, ppc_d(28u, 0u, 0u, (int32_t)wmask));
                emit32(ctx, ppc_x(31u, 0u, 0u, 12u, 24u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, r_old, 316u, 0u));
                emit32(ctx, ppc_x(31u, 0u, 0u, 11u, 150u, 1u));
                emit32(ctx, ppc_b(4u, 2u, (int32_t)((int64_t)lp - (int64_t)cur_pos(ctx))));
                emit32(ctx, PPC_INSN_ISYNC);
                emit32(ctx, ppc_x(31u, r_old, r_old, 12u, 536u, 0u));
                emit32(ctx, ppc_d(28u, r_old, r_old, (int32_t)wmask));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 1));
                emit32(ctx, ppc_i(12, 0u));
                uint64_t fail_p = cur_pos(ctx);
                if (!patch32(ctx, bne_p, ppc_b(4u, 2u, (int32_t)((int64_t)fail_p - (int64_t)bne_p)))) return false;
                emit32(ctx, ppc_x(31u, 0u, r_old, 0u, 444u, 0u));
                emit32(ctx, ppc_d(14u, r_ok, 0u, 0));
            }
            return true;
        }

        case MI_PPC_FMR: {
            uint32_t d = fp_num(ins->ops[0].u.preg), s = fp_num(ins->ops[1].u.preg);
            if (d != s) {
                if (ins->width == 16u) emit32(ctx, ppc_vx(d, s, s, 1156u));
                else                   emit32(ctx, ppc_x(63u, d, 0u, s, 72u, 0u));
            }
            return true;
        }

        case MI_PPC_LOAD_IMM_FP: {
            uint32_t fd = fp_num(ins->ops[0].u.preg);
            uint8_t  w  = (ins->width == 4u) ? 4u : 8u;
            uint32_t csym = pir_obj_const_pool_intern(&ctx->cpool, obj, (uint64_t)ins->ops[1].u.imm, w, w);
            uint64_t roff = reloc16_off(ctx);
            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, ppc_d(15u, 12u, 2u, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0 + roff, csym, R_PPC64_TOC16_HA, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, ppc_d(w == 4u ? 48u : 50u, fd, 12u, 0));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1 + roff, csym, R_PPC64_TOC16_LO, 0);
            return true;
        }

        case MI_T2_FMADD: {
            const PpcFmaddDesc *fd = ppc_lookup_fmadd(ins->aux_id);
            emit32(ctx, ppc_a((ins->width == 4u) ? 59u : 63u, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), fp_num(ins->ops[3].u.preg),
                              fp_num(ins->ops[2].u.preg), fd->xo, 0u));
            return true;
        }

        case MI_T2_BITOP: {
            uint32_t xo = (ins->aux_id == 4u)
                        ? (ins->width == 8u ? 506u : 378u)
                        : (ins->width == 8u ? 58u  : 26u);
            emit32(ctx, ppc_x(31u, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), 0u, xo, 0u));
            return true;
        }

        case MI_PPC_FNEG:  emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 40u, 0u)); return true;
        case MI_PPC_FABS:  emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 264u, 0u)); return true;
        case MI_PPC_FSQRT: emit32(ctx, ppc_a(ins->width == 4u ? 59u : 63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 0u, 22u, 0u)); return true;
        case MI_PPC_FRSP:  emit32(ctx, ppc_x(63u, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), 12u, 0u)); return true;
        case MI_PPC_FCMPU: emit32(ctx, ppc_x(63u, 0u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), 0u, 0u)); return true;

        case MI_PPC_FCTIWZ: {
            const PpcFctiwzDesc *fd = ppc64_lookup_fctiwz(ins->aux_id);
            if (fd->reg_mode == 1u) {
                emit32(ctx, ppc_x(fd->op, fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0u, fd->xo, 0u));
            } else if (fd->reg_mode == 2u) {
                emit32(ctx, ppc_x(fd->op, fp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), 0u, fd->xo, 0u));
            } else {
                emit32(ctx, ppc_x(fd->op, fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), fd->xo, 0u));
            }
            return true;
        }

        case MI_PPC_B: {
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, ppc_i(0, 0u));
            pir_obj_fixup_push(&ctx->fixups, PPC64_FIX_B24, ctx->cur_sec, pos,
                               redir_blk(ctx, ins->ops[0].u.block_id), 0u);
            return true;
        }

        case MI_PPC_BC:
            enc_bc_block(ctx, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            return true;

        case MI_PPC_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[0].u.sym.name, false);
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, ppc_i(0, 1u));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, pos, sym, R_PPC64_REL24, 0);
            emit32(ctx, PPC_INSN_NOP);
            return true;
        }

        case MI_PPC_CALL_IND: {
            uint32_t r = gp_num(ins->ops[0].u.preg);
            emit32(ctx, ppc_ds(62u, 2u, 1u, 24, 0u));
            if (r != 12u) emit32(ctx, ppc_x(31u, r, 12u, r, 444u, 0u));
            emit32(ctx, ppc_x(31u, 12u, 9u, 0u, 467u, 0u));
            emit32(ctx, PPC_INSN_BCTRL);
            emit32(ctx, ppc_ds(58u, 2u, 1u, 24, 0u));
            return true;
        }

        case MI_PPC_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            uint32_t rv = gp_num(ins->ops[0].u.preg);
            if (jt->min_val == 0) {
                emit32(ctx, ppc_x(31u, rv, 11u, rv, 444u, 0u));
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                emit32(ctx, ppc_d(14u, 11u, rv, (int32_t)(-jt->min_val)));
            } else {
                enc_li64(ctx, 12u, jt->min_val);
                emit32(ctx, ppc_x(31u, 11u, 12u, rv, 40u, 0u));
            }
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
                if (jt->num_entries <= 65535u) {
                    emit32(ctx, ppc_d(10u, 1u, 11u, (int32_t)jt->num_entries));
                } else {
                    enc_li64(ctx, 12u, (int64_t)jt->num_entries);
                    emit32(ctx, ppc_x(31u, 1u, 11u, 12u, 32u, 0u));
                }
                enc_bc_block(ctx, MCOND_GE, def_b);
            }
            enc_toc_addr(ctx, 12u, ctx->jt_syms[jt_id]);
            emit32(ctx, ppc_md(11u, 11u, 2u, 61u, 1u));
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 341u, 0u));
            emit32(ctx, ppc_x(31u, 11u, 12u, 11u, 266u, 0u));
            emit32(ctx, ppc_x(31u, 11u, 9u, 0u, 467u, 0u));
            emit32(ctx, PPC_INSN_BCTR);
            return true;
        }

        case MI_PPC_RET:  emit32(ctx, PPC_INSN_BLR);  return true;
        case MI_PPC_TRAP: emit32(ctx, PPC_INSN_TRAP); return true;

        /* =================================================================
         * POWER8 128-bit VMX/VSX Vector SIMD Instructions (MI_VEC_*)
         * ================================================================= */
        case MI_VEC_LD: {
            uint32_t vd = 32u + fp_num(ins->ops[0].u.preg), ra = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 8u) {
                if (disp >= -32768 && disp <= 32767) emit32(ctx, ppc_d(50u, 0u, ra, (int32_t)disp));
                else { enc_li64(ctx, 0u, disp); emit32(ctx, ppc_x(31u, 0u, ra, 0u, 599u, 0u)); }
                emit32(ctx, ppc_xxpermdi(vd, 0u, 0u, 0u));
            } else {
                if (disp == 0) emit32(ctx, ppc_xx1(vd, 0u, ra, 844u));
                else { enc_li64(ctx, 0u, disp); emit32(ctx, ppc_xx1(vd, ra, 0u, 844u)); }
                if (!target->is_big_endian) emit32(ctx, ppc_xxpermdi(vd, vd, vd, 2u));
            }
            return true;
        }

        case MI_VEC_ST: {
            uint32_t vs = 32u + fp_num(ins->ops[0].u.preg), ra = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 8u) {
                if (target->is_big_endian) emit32(ctx, ppc_xx3(0u, vs, vs, 146u));
                else emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u));
                if (disp >= -32768 && disp <= 32767) emit32(ctx, ppc_d(54u, 0u, ra, (int32_t)disp));
                else { enc_li64(ctx, 0u, disp); emit32(ctx, ppc_x(31u, 0u, ra, 0u, 727u, 0u)); }
            } else {
                uint32_t st_src = vs;
                if (!target->is_big_endian) { emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); st_src = 0u; }
                if (disp == 0) emit32(ctx, ppc_xx1(st_src, 0u, ra, 972u));
                else { enc_li64(ctx, 0u, disp); emit32(ctx, ppc_xx1(st_src, ra, 0u, 972u)); }
            }
            return true;
        }

        case MI_VEC_ZERO: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            emit32(ctx, ppc_vx(d, d, d, 1220u));
            return true;
        }

        case MI_VEC_SPLAT: {
            uint32_t d = fp_num(ins->ops[0].u.preg), vd = 32u + d;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            if (ins->aux_id == 1u) {
                uint32_t fs = fp_num(ins->ops[1].u.preg);
                if (eb == 8u) emit32(ctx, ppc_xxpermdi(vd, fs, fs, 0u));
                else { emit32(ctx, ppc_xx2(vd, fs, 267u)); emit32(ctx, ppc_vx(d, 0u, d, 652u)); }
            } else {
                uint32_t rs = gp_num(ins->ops[1].u.preg);
                if (eb == 8u)      { emit32(ctx, ppc_xx1(vd, rs, 0u, 179u)); emit32(ctx, ppc_xxpermdi(vd, vd, vd, 0u)); }
                else if (eb == 4u) { emit32(ctx, ppc_xx1(vd, rs, 0u, 243u)); emit32(ctx, ppc_vx(d, 1u, d, 652u)); }
                else if (eb == 2u) { emit32(ctx, ppc_xx1(vd, rs, 0u, 179u)); emit32(ctx, ppc_vx(d, 3u, d, 588u)); }
                else               { emit32(ctx, ppc_xx1(vd, rs, 0u, 179u)); emit32(ctx, ppc_vx(d, 7u, d, 524u)); }
            }
            return true;
        }

        case MI_VEC_EXTRACT: {
            uint32_t s = fp_num(ins->ops[1].u.preg), vs = 32u + s;
            uint32_t lane = (uint32_t)ins->ops[2].u.imm;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            bool be = target->is_big_endian;
            if (ins->aux_id == 1u) {
                uint32_t fd = fp_num(ins->ops[0].u.preg);
                if (eb == 8u) {
                    uint32_t dm = be ? ((lane & 1u) ? 3u : 0u) : ((lane & 1u) ? 0u : 3u);
                    emit32(ctx, ppc_xxpermdi(fd, vs, vs, dm));
                } else {
                    emit32(ctx, ppc_vx(0u, be ? (lane & 3u) : (3u - (lane & 3u)), s, 652u));
                    emit32(ctx, ppc_xx2(fd, 32u, 331u));
                }
            } else {
                uint32_t rd = gp_num(ins->ops[0].u.preg);
                if (eb == 8u) {
                    bool in_dw0 = be ? ((lane & 1u) == 0u) : ((lane & 1u) != 0u);
                    if (in_dw0) emit32(ctx, ppc_xx1(vs, rd, 0u, 51u));
                    else { emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); emit32(ctx, ppc_xx1(0u, rd, 0u, 51u)); }
                } else if (eb == 4u) {
                    emit32(ctx, ppc_vx(0u, be ? (lane & 3u) : (3u - (lane & 3u)), s, 652u));
                    emit32(ctx, ppc_xx1(32u, rd, 0u, 115u));
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 986u, 0u));
                } else if (eb == 2u) {
                    emit32(ctx, ppc_vx(0u, be ? (lane & 7u) : (7u - (lane & 7u)), s, 588u));
                    emit32(ctx, ppc_xx1(32u, rd, 0u, 51u));
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 922u, 0u));
                    else                emit32(ctx, ppc_md(rd, rd, 0u, 48u, 0u));
                } else {
                    emit32(ctx, ppc_vx(0u, be ? (lane & 15u) : (15u - (lane & 15u)), s, 524u));
                    emit32(ctx, ppc_xx1(32u, rd, 0u, 51u));
                    if (ins->is_signed) emit32(ctx, ppc_x(31u, rd, rd, 0u, 954u, 0u));
                    else                emit32(ctx, ppc_md(rd, rd, 0u, 56u, 0u));
                }
            }
            return true;
        }

        case MI_VEC_INSERT: {
            uint32_t vd = 32u + fp_num(ins->ops[0].u.preg), vs = 32u + fp_num(ins->ops[1].u.preg);
            uint32_t lane = (uint32_t)ins->ops[3].u.imm;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            bool be = target->is_big_endian;
            if (eb == 8u) {
                uint32_t nv = 0u;
                if (ins->aux_id == 1u) nv = fp_num(ins->ops[2].u.preg);
                else emit32(ctx, ppc_xx1(0u, gp_num(ins->ops[2].u.preg), 0u, 179u));
                bool put_dw0 = be ? ((lane & 1u) == 0u) : ((lane & 1u) != 0u);
                if (!put_dw0) emit32(ctx, ppc_xxpermdi(vd, vs, nv, 0u));
                else          emit32(ctx, ppc_xxpermdi(vd, nv, vs, 1u));
            } else if (ins->aux_id == 1u) {
                emit32(ctx, ppc_xx2(32u, fp_num(ins->ops[2].u.preg), 267u));
                emit32(ctx, ppc_vx(0u, 0u, 0u, 652u));
                uint32_t le_w = be ? (3u - (lane & 3u)) : (lane & 3u);
                switch (le_w) {
                    case 0u: emit32(ctx, ppc_xx3(0u, vs, 32u, 50u)); emit32(ctx, ppc_xxpermdi(vd, vs, 0u, 0u)); break;
                    case 1u: emit32(ctx, ppc_xx3(0u, 32u, vs, 50u)); emit32(ctx, ppc_xxpermdi(vd, vs, 0u, 1u)); break;
                    case 2u: emit32(ctx, ppc_xx3(0u, vs, 32u, 18u)); emit32(ctx, ppc_xxpermdi(vd, 0u, vs, 1u)); break;
                    default: emit32(ctx, ppc_xx3(0u, 32u, vs, 18u)); emit32(ctx, ppc_xxpermdi(vd, 0u, vs, 3u)); break;
                }
            } else {
                uint32_t rs = gp_num(ins->ops[2].u.preg);
                uint32_t byte_pos = (lane * (uint32_t)eb) & 15u, nbits = (uint32_t)eb * 8u;
                bool in_dw0 = be ? (byte_pos < 8u) : (byte_pos >= 8u);
                uint32_t mb = be ? (byte_pos & 7u) * 8u : (64u - ((byte_pos & 7u) * 8u) - nbits);
                uint32_t sh = be ? ((64u - mb - nbits) & 63u) : ((byte_pos & 7u) * 8u);
                if (!in_dw0) {
                    emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u));
                    emit32(ctx, ppc_xx1(0u, 0u, 0u, 51u));
                    emit32(ctx, ppc_md(rs, 0u, sh, mb, 3u));
                    emit32(ctx, ppc_xx1(0u, 0u, 0u, 179u));
                    emit32(ctx, ppc_xxpermdi(vd, vs, 0u, 0u));
                } else {
                    emit32(ctx, ppc_xx1(vs, 0u, 0u, 51u));
                    emit32(ctx, ppc_md(rs, 0u, sh, mb, 3u));
                    emit32(ctx, ppc_xx1(0u, 0u, 0u, 179u));
                    emit32(ctx, ppc_xxpermdi(vd, 0u, vs, 1u));
                }
            }
            return true;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t d = fp_num(ins->ops[0].u.preg), a = fp_num(ins->ops[1].u.preg),
                     b = fp_num(ins->ops[2].u.preg);
            uint64_t lo = (uint64_t)ins->ops[3].u.imm, hi = (uint64_t)ins->ops[4].u.imm;
            uint64_t vm_dw0 = 0u, vm_dw1 = 0u;
            if (target->is_big_endian) {
                for (uint32_t k = 0u; k < 8u; ++k) {
                    vm_dw0 |= (((lo >> (k * 8u)) & 0xFFu) << ((7u - k) * 8u));
                    vm_dw1 |= (((hi >> (k * 8u)) & 0xFFu) << ((7u - k) * 8u));
                }
            } else {
                for (uint32_t k = 0u; k < 8u; ++k) {
                    vm_dw0 |= ((31u - ((hi >> (k * 8u)) & 31u)) << (k * 8u));
                    vm_dw1 |= ((31u - ((lo >> (k * 8u)) & 31u)) << (k * 8u));
                }
            }
            enc_li64(ctx, 0u, (int64_t)vm_dw0);
            emit32(ctx, ppc_xx1(32u, 0u, 0u, 179u));
            enc_li64(ctx, 0u, (int64_t)vm_dw1);
            emit32(ctx, ppc_xx1(0u, 0u, 0u, 179u));
            emit32(ctx, ppc_xxpermdi(32u, 32u, 0u, 0u));
            emit32(ctx, ppc_va(d, target->is_big_endian ? a : b,
                               target->is_big_endian ? b : a, 0u, 43u));
            return true;
        }

        case MI_VEC_NEG: {
            const Ppc64VecOpDesc *sub = ppc64_lookup_vec_vx3(MI_VEC_SUB, pir_isel_vec_arr_elem_bytes(ins->arr));
            emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u));
            emit32(ctx, ppc_vx(fp_num(ins->ops[0].u.preg), 0u, fp_num(ins->ops[1].u.preg), sub->xo));
            return true;
        }

        case MI_VEC_MUL: {
            uint32_t d = fp_num(ins->ops[0].u.preg), a = fp_num(ins->ops[1].u.preg),
                     b = fp_num(ins->ops[2].u.preg);
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            if (eb == 4u) {
                emit32(ctx, ppc_vx(d, a, b, 137u));
            } else if (eb == 2u) {
                emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u));
                emit32(ctx, ppc_va(d, a, b, 0u, 34u));
            } else if (eb == 1u) {
                emit32(ctx, ppc_vx(0u, a, b, 520u));
                emit32(ctx, ppc_vx(d, a, b, 8u));
                emit32(ctx, ppc_vx(0u, 0u, d, 14u));
                emit32(ctx, ppc_xxpermdi(32u + d, 32u, 32u, 2u));
                emit32(ctx, ppc_vx(d, 0u, d, 12u));
            } else {
                uint32_t vd = 32u + d, vb = 32u + b;
                emit32(ctx, ppc_xxsldwi(32u, vb, vb, 1u));
                emit32(ctx, ppc_vx(0u, a, 0u, 137u));
                emit32(ctx, ppc_xx3(0u, 32u, 32u, 146u));
                emit32(ctx, ppc_xxsldwi(32u, vb, vb, 3u));
                emit32(ctx, ppc_vx(0u, a, 0u, 137u));
                emit32(ctx, ppc_xxsldwi(32u, 32u, 32u, 1u));
                emit32(ctx, ppc_vx(d, a, b, 136u));
                emit32(ctx, ppc_vx(0u, d, 0u, 128u));
                emit32(ctx, ppc_vx(d, d, d, 1102u));
                emit32(ctx, ppc_xx1(vd, 0u, 0u, 51u));
                emit32(ctx, ppc_xx3(vd, 0u, 0u, 146u));
                emit32(ctx, ppc_vx(0u, 0u, d, 128u));
                emit32(ctx, ppc_xx1(vd, 0u, 0u, 179u));
                emit32(ctx, ppc_xx3(vd, vd, vd, 18u));
                emit32(ctx, ppc_vx(d, 0u, d, 1932u));
            }
            return true;
        }

        case MI_VEC_CMP: {
            uint32_t d = fp_num(ins->ops[0].u.preg), a = fp_num(ins->ops[1].u.preg),
                     b = fp_num(ins->ops[2].u.preg);
            Ppc64VecCmpDesc cd = ppc64_vec_cmp_desc(ins->ops[3].u.cond, pir_isel_vec_arr_elem_bytes(ins->arr));
            emit32(ctx, ppc_vx(d, cd.swap_ab ? b : a, cd.swap_ab ? a : b, cd.xo));
            if (cd.invert) emit32(ctx, ppc_vx(d, d, d, 1284u));
            return true;
        }

        case MI_VEC_SELECT:
            emit32(ctx, ppc_xx4(32u + fp_num(ins->ops[0].u.preg), 32u + fp_num(ins->ops[3].u.preg),
                                32u + fp_num(ins->ops[2].u.preg), 32u + fp_num(ins->ops[1].u.preg)));
            return true;

        case MI_VEC_FCMP: {
            uint32_t vd = 32u + fp_num(ins->ops[0].u.preg);
            uint32_t va = 32u + fp_num(ins->ops[1].u.preg);
            uint32_t vb = 32u + fp_num(ins->ops[2].u.preg);
            Ppc64VecFcmpDesc fd = ppc64_vec_fcmp_desc(ins->ops[3].u.cond, ins->aux_id != 0u,
                                                      ins->arr == MARR_2D);
            if (fd.mode <= 1u) {
                emit32(ctx, ppc_xx3(vd, fd.swap_ab ? vb : va, fd.swap_ab ? va : vb, fd.xo));
                if (fd.mode == 1u) emit32(ctx, ppc_xx3(vd, vd, vd, 162u));
            } else {
                emit32(ctx, ppc_xx3(0u, va, vb, fd.xo));
                emit32(ctx, ppc_xx3(vd, vb, va, fd.xo));
                emit32(ctx, ppc_xx3(vd, vd, 0u, fd.mode == 2u ? 146u : 162u));
            }
            return true;
        }

        case MI_VEC_CVT: {
            uint32_t d = fp_num(ins->ops[0].u.preg), s = fp_num(ins->ops[1].u.preg);
            uint32_t vd = 32u + d, vs = 32u + s;
            bool be = target->is_big_endian;
            const Ppc64VecCvtDesc *cd = ppc64_lookup_vec_cvt((PirVecCvtKind)ins->aux_id);
            uint32_t xo = be ? cd->xo_be : cd->xo_le;
            switch (cd->form) {
                case PPC64_VCVT_NONE:     break;
                case PPC64_VCVT_VX_UNARY: emit32(ctx, ppc_vx(d, 0u, s, xo)); break;
                case PPC64_VCVT_VX_ZEXT:  emit32(ctx, ppc_vx(0u, 0u, 0u, 1220u)); emit32(ctx, ppc_vx(d, 0u, s, xo)); break;
                case PPC64_VCVT_VX_TRUNC: emit32(ctx, ppc_vx(d, s, s, xo)); break;
                case PPC64_VCVT_XX2:      emit32(ctx, ppc_xx2(vd, vs, xo)); break;
                case PPC64_VCVT_FPEXT:
                    emit32(ctx, ppc_xx3(0u, vs, vs, xo));
                    emit32(ctx, ppc_xx2(vd, 0u, 457u));
                    break;
                case PPC64_VCVT_FPTRUNC:
                    emit32(ctx, ppc_xx2(0u, vs, 393u));
                    emit32(ctx, ppc_xxsldwi(32u, 0u, 0u, 2u));
                    emit32(ctx, ppc_xx3(0u, 0u, 32u, 18u));
                    emit32(ctx, ppc_xxpermdi(vd, 0u, 0u, 0u));
                    break;
            }
            return true;
        }

        case MI_VEC_FROM_GP: {
            uint32_t vd = 32u + fp_num(ins->ops[0].u.preg), rlo = gp_num(ins->ops[1].u.preg);
            if (ins->op_count >= 3u) {
                uint32_t rhi = gp_num(ins->ops[2].u.preg);
                emit32(ctx, ppc_xx1(vd, target->is_big_endian ? rlo : rhi, 0u, 179u));
                emit32(ctx, ppc_xx1(0u, target->is_big_endian ? rhi : rlo, 0u, 179u));
                emit32(ctx, ppc_xxpermdi(vd, vd, 0u, 0u));
            } else {
                emit32(ctx, ppc_xx1(0u, rlo, 0u, 179u));
                emit32(ctx, ppc_xxpermdi(vd, 0u, 0u, 0u));
            }
            return true;
        }

        case MI_VEC_TO_GP: {
            uint32_t rd = gp_num(ins->ops[0].u.preg), vs = 32u + fp_num(ins->ops[1].u.preg);
            uint32_t widx = (uint32_t)ins->ops[2].u.imm;
            bool in_dw0 = target->is_big_endian ? ((widx & 1u) == 0u) : ((widx & 1u) != 0u);
            if (in_dw0) emit32(ctx, ppc_xx1(vs, rd, 0u, 51u));
            else { emit32(ctx, ppc_xxpermdi(0u, vs, vs, 2u)); emit32(ctx, ppc_xx1(0u, rd, 0u, 51u)); }
            return true;
        }

        default:
            return false;
    }
}

static bool ppc64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;

    ctx->cur_sec = pir_obj_begin_func_section(obj, fn, false, 16u);
    pir_obj_fixup_clear(&ctx->fixups);
    pir_obj_const_pool_clear(&ctx->cpool);

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += ppc64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 6000u);

    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)calloc(ctx->jt_count, sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();
    for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
        char jn[64];
        snprintf(jn, sizeof(jn), ".LJT_%u_%u", mf->fn_index, j);
        ctx->jt_syms[j] = pir_obj_find_or_add_sym(obj, jn, true);
    }

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);
    for (uint32_t b = 0u; b + 1u < mf->blocks.len; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        MOpcode last_op = MI_NOP;
        for (uint32_t j = blk->insts.len; j > 0u; --j) {
            if (blk->insts.data[j - 1u].op != MI_NOP) {
                last_op = blk->insts.data[j - 1u].op;
                break;
            }
        }
        bool ends_uncond = (last_op == MI_PPC_B || last_op == MI_PPC_RET ||
                            last_op == MI_PPC_TRAP || last_op == MI_PPC_SWITCH_TBL);
        if (!ends_uncond && blk_skip && blk_skip[b + 1u]) blk_skip[b + 1u] = false;
    }
    ctx->blk_redir = blk_redir;

    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, pir_obj_bind_from_linkage(fn->linkage),
                                           PIR_SYM_FUNC);
    pir_obj_set_sym_other(obj, fn_sym, STO_PPC64_LOCAL_8);

    /* ELFv2 Global Entry Point (GEP) -> Local Entry Point (LEP = GEP + 8) */
    uint32_t toc_sym = pir_obj_find_or_add_sym(obj, ".TOC.", true);
    uint64_t roff = reloc16_off(ctx);
    uint64_t g0 = cur_pos(ctx);
    emit32(ctx, ppc_d(15u, 2u, 12u, 0));
    pir_obj_add_elf_reloc(obj, ctx->cur_sec, g0 + roff, toc_sym, R_PPC64_REL16_HA, (int64_t)roff);
    uint64_t g1 = cur_pos(ctx);
    emit32(ctx, ppc_d(14u, 2u, 2u, 0));
    pir_obj_add_elf_reloc(obj, ctx->cur_sec, g1 + roff, toc_sym, R_PPC64_REL16_LO, 4 + (int64_t)roff);

    PirObjSecSnap snap = pir_obj_snap_take(obj, ctx->cur_sec);

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            pir_obj_snap_restore(obj, &snap);
            pir_obj_const_pool_clear(&ctx->cpool);
            ctx->need_branch_relax = true;
        }
        pir_obj_fixup_clear(&ctx->fixups);
        ok = true;

        for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
            if (blk_skip && blk_skip[b]) continue;
            blk_off[b] = cur_pos(ctx);
            uint32_t next_live = UINT32_MAX;
            for (uint32_t nb = b + 1u; nb < mf->blocks.len; ++nb) {
                if (!blk_skip || !blk_skip[nb]) { next_live = nb; break; }
            }
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_PPC_B && j + 1u == blk->insts.len &&
                    redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                    continue;
                }
                ok = encode_inst(ctx, mf, ins);
            }
        }

        for (uint32_t j = 0u; j < ctx->jt_count && ok; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            pir_obj_sec_align(obj, ctx->cur_sec, 4u);
            uint64_t jt_base = cur_pos(ctx);
            char jn[64];
            snprintf(jn, sizeof(jn), ".LJT_%u_%u", mf->fn_index, j);
            pir_obj_define_sym(obj, jn, true, ctx->cur_sec, jt_base,
                               (uint64_t)jt->num_entries * 4u, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = cur_pos(ctx);
                emit32(ctx, 0u);
                pir_obj_fixup_push(&ctx->fixups, PPC64_FIX_JT_ENTRY, ctx->cur_sec, ep,
                                   redir_blk(ctx, jt->targets[k]), jt_base);
            }
        }

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
            const PirObjFixup *fx = &ctx->fixups.data[fi];
            uint64_t dst = blk_off[fx->target];
            if (fx->kind == PPC64_FIX_B24) {
                int64_t delta = (int64_t)dst - (int64_t)fx->pos;
                if (delta < -33554432 || delta > 33554428 || (delta & 3) != 0) { ok = false; break; }
                ok = patch32(ctx, fx->pos, ppc_i((int32_t)delta, 0u));
            } else if (fx->kind == PPC64_FIX_BC14) {
                int64_t delta = (int64_t)dst - (int64_t)fx->pos;
                if (delta < -32768 || delta > 32764 || (delta & 3) != 0) {
                    if (!ctx->need_branch_relax && attempt == 0) { need_retry = true; break; }
                    ok = false;
                    break;
                }
                uint32_t orig = 0u;
                if (!read32(ctx, fx->pos, &orig)) { ok = false; break; }
                ok = patch32(ctx, fx->pos, (orig & 0xFFFF0003u) | ((uint32_t)(int32_t)delta & 0xFFFCu));
            } else if (fx->kind == PPC64_FIX_JT_ENTRY) {
                int32_t delta = (int32_t)((int64_t)dst - (int64_t)fx->aux);
                ok = patch32(ctx, fx->pos, (uint32_t)delta);
            }
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(obj, fn_sym, cur_pos(ctx) - fn_start);

    free(blk_off);
    free(ctx->jt_syms);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool ppc64_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)em->ctx;
    pir_obj_fixup_free(&ctx->fixups);
    pir_obj_const_pool_free(&ctx->cpool);
    return true;
}

void pir_ppc64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Ppc64EncCtx *ctx = (Ppc64EncCtx *)calloc(1u, sizeof(Ppc64EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, ppc64_obj_emit_function);
    em->emit_module_footer = ppc64_obj_emit_footer;
}
