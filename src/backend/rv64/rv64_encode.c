/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) Direct ELF64 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/rv64/rv_encode_common.h"
#include "backend/rv64/rv64_internal.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    RV64_FIX_B12 = 0,
    RV64_FIX_J20,
    RV64_FIX_JT_ENTRY_REL32,
} Rv64FixKind;

typedef struct {
    PirObjBaseCtx        base;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    const uint64_t      *blk_est_word;
    uint32_t             nblocks;
    uint32_t             cur_blk;
    bool                 need_branch_relax;
    uint32_t             local_seq;
    PirObjFixupVec       fixups;
    Rv64VState           vstate;
    const Rv64VState    *blk_in_vstate;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
} Rv64EncCtx;

static uint32_t rnum(MPReg r) { return rv_rnum(r); }
static uint32_t redir_blk(const Rv64EncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const Rv64EncCtx *ctx) { return ctx->base.obj->secs[ctx->cur_sec].len; }
static void emit32(Rv64EncCtx *ctx, uint32_t w) { pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, w); }

static void add_fixup(Rv64EncCtx *ctx, Rv64FixKind k, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b, uint32_t jt_sym) {
    pir_obj_fixup_push(&ctx->fixups, (uint32_t)k, sec_idx, pos, target_b, (uint64_t)jt_sym);
}

/* ---- RVV 1.0 (Vector Extension) 32-bit instruction encoders ---- */

static uint32_t rv_vtype_zimm(uint32_t sew_bits, uint8_t lmul, bool mu) {
    uint32_t vsew  = (sew_bits == 8u) ? 0u : (sew_bits == 16u) ? 1u : (sew_bits == 32u) ? 2u : 3u;
    uint32_t vlmul = (uint32_t)(lmul & 7u);
    uint32_t vma   = mu ? 0u : 1u;
    return (vma << 7u) | (1u << 6u) | (vsew << 3u) | vlmul;
}

static uint32_t rv_vsetivli(uint32_t vl, uint32_t sew_bits, uint8_t lmul, bool mu) {
    uint32_t zimm = rv_vtype_zimm(sew_bits, lmul, mu);
    return (3u << 30u) | (zimm << 20u) | ((vl & 31u) << 15u) | (7u << 12u) | 0x57u;
}

static uint32_t rv_vsetvli(uint32_t rs1, uint32_t sew_bits, uint8_t lmul, bool mu) {
    uint32_t zimm = rv_vtype_zimm(sew_bits, lmul, mu);
    return (zimm << 20u) | ((rs1 & 31u) << 15u) | (7u << 12u) | 0x57u;
}

static void enc_vsetvl2(Rv64EncCtx *ctx, uint32_t vl, uint32_t sew_bits, uint8_t lmul, bool mu,
                        MPReg avoid_gp0, MPReg avoid_gp1) {
    if (!rv64_vstate_need_emit(&ctx->vstate, vl, sew_bits, lmul, mu)) return;
    if (vl <= 31u) {
        emit32(ctx, rv_vsetivli(vl, sew_bits, lmul, mu));
    } else {
        uint32_t tmp = rnum(rv64_pick_gp_tmp(avoid_gp0, avoid_gp1));
        emit32(ctx, rv_i((int32_t)vl, 0u, 0u, tmp, 0x13u)); /* addi tmp, zero, vl */
        emit32(ctx, rv_vsetvli(tmp, sew_bits, lmul, mu));
    }
}

static void enc_vsetvl(Rv64EncCtx *ctx, uint32_t vl, uint32_t sew_bits, uint8_t lmul, bool mu,
                       MPReg avoid_gp) {
    enc_vsetvl2(ctx, vl, sew_bits, lmul, mu, avoid_gp, MREG_NONE);
}

static uint32_t rv_vle(uint32_t vd, uint32_t rs1, uint32_t width_f3) {
    return (1u << 25u) | ((rs1 & 31u) << 15u) | ((width_f3 & 7u) << 12u) | ((vd & 31u) << 7u) | 0x07u;
}

static uint32_t rv_vse(uint32_t vs3, uint32_t rs1, uint32_t width_f3) {
    return (1u << 25u) | ((rs1 & 31u) << 15u) | ((width_f3 & 7u) << 12u) | ((vs3 & 31u) << 7u) | 0x27u;
}

static uint32_t rv_vlse(uint32_t vd, uint32_t rs1, uint32_t rs2, uint32_t width_f3) {
    return (2u << 26u) | (1u << 25u) | ((rs2 & 31u) << 20u) | ((rs1 & 31u) << 15u)
         | ((width_f3 & 7u) << 12u) | ((vd & 31u) << 7u) | 0x07u;
}

static uint32_t rv_vsse(uint32_t vs3, uint32_t rs1, uint32_t rs2, uint32_t width_f3) {
    return (2u << 26u) | (1u << 25u) | ((rs2 & 31u) << 20u) | ((rs1 & 31u) << 15u)
         | ((width_f3 & 7u) << 12u) | ((vs3 & 31u) << 7u) | 0x27u;
}

static uint32_t rv_vle8(uint32_t vd, uint32_t rs1) { return rv_vle(vd, rs1, 0u); }
static uint32_t rv_vse8(uint32_t vs3, uint32_t rs1) { return rv_vse(vs3, rs1, 0u); }

static uint32_t rv_v(uint32_t f6, uint32_t vm, uint32_t vs2, uint32_t vs1,
                     uint32_t f3, uint32_t vd) {
    return (f6 << 26u) | (vm << 25u) | ((vs2 & 31u) << 20u)
         | ((vs1 & 31u) << 15u) | (f3 << 12u) | ((vd & 31u) << 7u) | 0x57u;
}

static uint32_t rv_vmv1r(uint32_t vd, uint32_t vs2) {
    return rv_v(0x27u, 1u, vs2, 0u, 3u, vd);
}

static uint32_t rv_vmv2r(uint32_t vd, uint32_t vs2) {
    return rv_v(0x27u, 1u, vs2, 1u, 3u, vd);
}

static int64_t asr64(uint64_t u, uint32_t shift) {
    uint64_t r = u >> shift;
    if ((u & (UINT64_C(1) << 63u)) != 0u) {
        r |= (~UINT64_C(0) << (64u - shift));
    }
    return (int64_t)r;
}

static void enc_li64(Rv64EncCtx *ctx, uint32_t rd, int64_t val) {
    if (val >= -2048 && val <= 2047) {
        emit32(ctx, rv_i((int32_t)val, 0u, 0u, rd, 0x13u)); /* addi rd, x0, imm */
        return;
    }
    if (val >= INT32_MIN && val <= INT32_MAX) {
        int32_t lo = (int32_t)((uint64_t)val & 0xFFFu);
        if (lo >= 2048) lo -= 4096;
        uint64_t hi_u = (uint64_t)val - (uint64_t)(int64_t)lo;
        uint32_t hi20 = (uint32_t)(hi_u >> 12u) & 0xFFFFFu;
        emit32(ctx, rv_u(hi20, rd, 0x37u)); /* lui rd, hi20 */
        if (lo != 0) emit32(ctx, rv_i(lo, rd, 0u, rd, 0x1Bu)); /* addiw rd, rd, lo */
        return;
    }
    /* General 64-bit constant: split low 12 bits, recurse on upper bits, shift left.
     * Compute subtraction in unsigned arithmetic to avoid signed overflow UB for
     * values in [INT64_MAX - 2047, INT64_MAX]. */
    int32_t lo = (int32_t)((uint64_t)val & 0xFFFu);
    if (lo >= 2048) lo -= 4096;
    uint64_t hi_u = (uint64_t)val - (uint64_t)(int64_t)lo;
    /* Factor out extra trailing zeros from hi_u to minimize shifts */
    uint32_t sh = 12u;
    while (sh < 63u && ((hi_u >> sh) & 1u) == 0u) {
        sh++;
    }
    int64_t hi = asr64(hi_u, sh);
    enc_li64(ctx, rd, hi);
    emit32(ctx, rv_i((int32_t)sh, rd, 1u, rd, 0x13u)); /* slli rd, rd, sh */
    if (lo != 0) {
        emit32(ctx, rv_i(lo, rd, 0u, rd, 0x13u)); /* addi rd, rd, lo */
    }
}

static uint32_t make_pcrel_anchor(Rv64EncCtx *ctx, uint64_t pos) {
    return rv_make_pcrel_anchor(ctx->base.obj, ctx->cur_sec, ctx->cur_fn_idx, &ctx->local_seq, pos);
}

static void enc_bcc_block(Rv64EncCtx *ctx, uint32_t rs1, uint32_t rs2, MCond cc, uint32_t tgt_blk) {
    uint32_t f3 = 0u;
    bool swap = false;
    if (!rv64_branch_needs_relax(ctx->blk_est_word, ctx->nblocks, ctx->cur_blk, tgt_blk,
                                 ctx->need_branch_relax)) {
        rv_bcc_info(cc, &f3, &swap);
        uint32_t a = swap ? rs2 : rs1;
        uint32_t b = swap ? rs1 : rs2;
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, rv_b(0, b, a, f3));
        add_fixup(ctx, RV64_FIX_B12, ctx->cur_sec, pos, tgt_blk, 0u);
    } else {
        rv_bcc_info(pir_asm_invert_cond(cc), &f3, &swap);
        uint32_t a = swap ? rs2 : rs1;
        uint32_t b = swap ? rs1 : rs2;
        emit32(ctx, rv_b(8, b, a, f3)); /* skip over jal (4B) -> +8 */
        uint64_t jpos = cur_pos(ctx);
        emit32(ctx, rv_j(0, 0u));
        add_fixup(ctx, RV64_FIX_J20, ctx->cur_sec, jpos, tgt_blk, 0u);
    }
}

static bool encode_inst(Rv64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    PirObj *obj = ctx->base.obj;
    const PirTargetSpec *target = ctx->base.target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_COPY: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->width >= 16u) {
                uint32_t vd = rv64_vnum(d), vs = rv64_vnum(s);
                if (vd != vs) {
                    emit32(ctx, rv64_is_lmul2_arr(mf, ins->arr, ins->width)
                                ? rv_vmv2r(vd, vs) : rv_vmv1r(vd, vs));
                }
            } else if (d != s) {
                if (rv32_is_fp_preg(d)) {
                    uint32_t df = rnum(d), sf = rnum(s);
                    emit32(ctx, rv_r(0x10u | ((ins->width == 4u) ? 0u : 1u), sf, sf, 0u, df, 0x53u));
                } else {
                    emit32(ctx, rv_i(0, rnum(s), 0u, rnum(d), 0x13u));
                }
            }
            return true;
        }

        case MI_RV32_LI:
            enc_li64(ctx, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV:
            if (ins->op_count == 5u) {
                uint32_t d = rnum(ins->ops[0].u.preg);
                if (ins->aux_id == 0u && ins->ops[1].kind == MOP_PREG && d == rnum(ins->ops[1].u.preg)) return true;
                MCond inv_cc = pir_asm_invert_cond(ins->ops[4].u.cond);
                uint32_t rs1 = rnum(ins->ops[2].u.preg);
                uint32_t rs2 = rnum(ins->ops[3].u.preg);
                uint32_t f3 = 0u;
                bool swap = false;
                rv_bcc_info(inv_cc, &f3, &swap);
                uint32_t ba = swap ? rs2 : rs1;
                uint32_t bb = swap ? rs1 : rs2;
                uint64_t b_pos = cur_pos(ctx);
                emit32(ctx, rv_b(0, bb, ba, f3));
                if (ins->aux_id == 1u) {
                    emit32(ctx, rv_r(0x20u, rnum(ins->ops[1].u.preg), 0u, 0u, d,
                                     (ins->width == 4u) ? 0x3Bu : 0x33u)); /* subw/sub d, zero, s */
                } else if (ins->ops[1].kind == MOP_IMM) {
                    enc_li64(ctx, d, ins->ops[1].u.imm);
                } else {
                    emit32(ctx, rv_i(0, rnum(ins->ops[1].u.preg), 0u, d, 0x13u));
                }
                int32_t delta = (int32_t)((int64_t)cur_pos(ctx) - (int64_t)b_pos);
                pir_obj_patch_u32_le(obj, ctx->cur_sec, b_pos, rv_b(delta, bb, ba, f3));
                return true;
            }
            /* fallthrough */
        case MI_RV32_MOV_SP: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, rv_i(0, s, 0u, d, 0x13u));
            return true;
        }

        case MI_RV32_SYM_ADDR: {
            MPReg dr = ins->ops[0].u.preg;
            uint32_t d = rnum(dr);
            int64_t off = ins->ops[1].u.sym.offset;
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[1].u.sym.name, false);
            if (pir_os_is_elf_unix(target->os)) {
                /* la d, sym -> auipc d, %got_pcrel_hi(sym); ld d, %pcrel_lo(anchor)(d) */
                uint64_t ap = cur_pos(ctx);
                uint32_t anc = make_pcrel_anchor(ctx, ap);
                emit32(ctx, rv_u(0u, d, 0x17u));
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, ap, sym, R_RISCV_GOT_HI20, 0);
                uint64_t lp2 = cur_pos(ctx);
                emit32(ctx, rv_i(0, d, 3u, d, 0x03u)); /* ld d, 0(d) */
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
                if (off != 0) {
                    if (off >= -2048 && off <= 2047) {
                        emit32(ctx, rv_i((int32_t)off, d, 0u, d, 0x13u));
                    } else {
                        uint32_t sc = rnum((dr == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1);
                        enc_li64(ctx, sc, off);
                        emit32(ctx, rv_r(0u, sc, d, 0u, d, 0x33u));
                    }
                }
            } else {
                /* lla d, sym+off -> auipc d, %pcrel_hi(sym+off); addi d, d, %pcrel_lo(anchor) */
                uint64_t ap = cur_pos(ctx);
                uint32_t anc = make_pcrel_anchor(ctx, ap);
                emit32(ctx, rv_u(0u, d, 0x17u));
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, ap, sym, R_RISCV_PCREL_HI20, off);
                uint64_t lp2 = cur_pos(ctx);
                emit32(ctx, rv_i(0, d, 0u, d, 0x13u));
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
            }
            return true;
        }

        case MI_RV32_TLS_ADDR: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[1].u.sym.name, false);
            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, rv_u(0u, d, 0x37u)); /* lui d, %tprel_hi(sym) */
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0, sym, R_RISCV_TPREL_HI20, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, rv_r(0u, 4u, d, 0u, d, 0x33u)); /* add d, d, tp */
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1, sym, R_RISCV_TPREL_ADD, 0);
            uint64_t p2 = cur_pos(ctx);
            emit32(ctx, rv_i(0, d, 0u, d, 0x13u)); /* addi d, d, %tprel_lo(sym) */
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p2, sym, R_RISCV_TPREL_LO12_I, 0);
            return true;
        }

        case MI_RV32_LD:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg),
                             rv_ld_f3(ins->width, ins->is_signed, true),
                             rnum(ins->ops[0].u.preg), 0x03u));
            return true;

        case MI_RV32_ST:
            emit32(ctx, rv_s((int32_t)ins->ops[2].u.imm, rnum(ins->ops[0].u.preg),
                             rnum(ins->ops[1].u.preg), rv_st_f3(ins->width), 0x23u));
            return true;

        case MI_RV32_FLD:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg),
                             (ins->width == 4u) ? 2u : 3u, rnum(ins->ops[0].u.preg), 0x07u));
            return true;

        case MI_RV32_FST:
            emit32(ctx, rv_s((int32_t)ins->ops[2].u.imm, rnum(ins->ops[0].u.preg),
                             rnum(ins->ops[1].u.preg), (ins->width == 4u) ? 2u : 3u, 0x27u));
            return true;

        case MI_RV32_ADD:   case MI_RV32_ADDI:  case MI_RV32_SUB:
        case MI_RV32_MUL:   case MI_RV32_MULH:  case MI_RV32_MULHU:
        case MI_RV32_DIV:   case MI_RV32_DIVU:  case MI_RV32_REM:   case MI_RV32_REMU:
        case MI_RV32_AND:   case MI_RV32_ANDI:  case MI_RV32_OR:    case MI_RV32_ORI:
        case MI_RV32_XOR:   case MI_RV32_XORI:  case MI_RV32_SLL:   case MI_RV32_SLLI:
        case MI_RV32_SRL:   case MI_RV32_SRLI:  case MI_RV32_SRA:   case MI_RV32_SRAI:
        case MI_RV32_SLT:   case MI_RV32_SLTI:  case MI_RV32_SLTU:  case MI_RV32_SLTIU: {
            const RvAluDesc *d = rv_alu_desc(ins->op);
            uint32_t rhs = d->is_imm ? (uint32_t)(int32_t)ins->ops[2].u.imm : rnum(ins->ops[2].u.preg);
            emit32(ctx, rv_enc_alu_word(d, true, ins->width, rnum(ins->ops[0].u.preg),
                                        rnum(ins->ops[1].u.preg), rhs));
            return true;
        }
        case MI_RV32_SEQZ:
            emit32(ctx, rv_i(1, rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x13u)); /* sltiu d, s, 1 */
            return true;
        case MI_RV32_SNEZ:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[1].u.preg), 0u, 3u, rnum(ins->ops[0].u.preg), 0x33u)); /* sltu d, x0, s */
            return true;

        case MI_RV32_FMV_RR: {
            if (ins->width >= 16u) {
                uint32_t vd = rv64_vnum(ins->ops[0].u.preg), vs = rv64_vnum(ins->ops[1].u.preg);
                if (vd != vs) {
                    emit32(ctx, rv64_is_lmul2_arr(mf, ins->arr, ins->width)
                                ? rv_vmv2r(vd, vs) : rv_vmv1r(vd, vs));
                }
            } else {
                uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
                if (d != s) emit32(ctx, rv_fp_fmv(ins->width, d, s));
            }
            return true;
        }
        case MI_RV32_FMV_W_X:
            emit32(ctx, rv_r(0x78u | ((ins->width == 4u) ? 0u : 1u), 0u, rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FMV_X_W:
            emit32(ctx, rv_r(0x70u | ((ins->width == 4u) ? 0u : 1u), 0u, rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;

        case MI_RV32_FADD:
        case MI_RV32_FSUB:
        case MI_RV32_FMUL:
        case MI_RV32_FDIV: {
            if (ins->op == MI_RV32_FADD && ins->op_count == 4u) {
                uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
                emit32(ctx, rv_r4(rnum(ins->ops[3].u.preg), fmt, rnum(ins->ops[2].u.preg),
                                  rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg),
                                  rv_fma_opcode(ins->aux_id)));
                return true;
            }
            emit32(ctx, rv_fp_arith(ins->op, ins->width, rnum(ins->ops[0].u.preg),
                                    rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg)));
            return true;
        }

        case MI_RV32_FNEG:
        case MI_RV32_FABS:
        case MI_RV32_FSQRT:
            emit32(ctx, rv_fp_unary(ins->op, ins->width, rnum(ins->ops[0].u.preg),
                                    rnum(ins->ops[1].u.preg)));
            return true;

        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE:
            emit32(ctx, rv_fp_cmp(ins->op, ins->width, rnum(ins->ops[0].u.preg),
                                  rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg)));
            return true;

        case MI_RV32_FCVT_S_D:
            emit32(ctx, rv_r(0x20u, 1u, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FCVT_D_S:
            emit32(ctx, rv_r(0x21u, 0u, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FCVT_F_W:
        case MI_RV32_FCVT_F_WU: {
            uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
            uint32_t rs2 = ((ins->aux_width == 8u) ? 2u : 0u) | ((ins->op == MI_RV32_FCVT_F_WU) ? 1u : 0u);
            emit32(ctx, rv_r(0x68u | fmt, rs2, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        }
        case MI_RV32_FCVT_W_F:
        case MI_RV32_FCVT_WU_F: {
            uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
            uint32_t rs2 = ((ins->aux_width == 8u) ? 2u : 0u) | ((ins->op == MI_RV32_FCVT_WU_F) ? 1u : 0u);
            emit32(ctx, rv_r(0x60u | fmt, rs2, rnum(ins->ops[1].u.preg), 1u /* RTZ */, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        }

        case MI_RV32_FENCE:
            rv64_vstate_reset(&ctx->vstate); {
            uint32_t fw = rv_fence_word((PirMemOrder)ins->aux_id);
            if (fw != 0u) emit32(ctx, fw);
            return true;
        }

        case MI_RV32_ATOMIC_RMW: {
            rv64_vstate_reset(&ctx->vstate);
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t p = rnum(ins->ops[1].u.preg);
            uint32_t v = rnum(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (ins->width == 4u || ins->width == 8u) {
                uint32_t f3 = (ins->width == 4u) ? 2u : 3u;
                if (rop == PIR_RMW_SUB) {
                    uint32_t sc = rnum(RV32_SCRATCH_GP0);
                    emit32(ctx, rv_r(0x20u, v, 0u, 0u, sc, 0x33u)); /* neg sc, v */
                    emit32(ctx, rv_amo(0x00u, 1u, 1u, sc, p, f3, d));
                } else {
                    uint32_t f5 = (rop == PIR_RMW_XCHG) ? 0x01u
                                : (rop == PIR_RMW_ADD)  ? 0x00u
                                : (rop == PIR_RMW_AND)  ? 0x0Cu
                                : (rop == PIR_RMW_OR)   ? 0x08u : 0x04u;
                    emit32(ctx, rv_amo(f5, 1u, 1u, v, p, f3, d));
                }
            } else {
                uint32_t t_al = rnum(RV32_SCRATCH_GP0);
                uint32_t t_sh = rnum(RV32_SCRATCH_GP1);
                uint32_t t_mk = rnum(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, rv_i(-32, 2u, 0u, 2u, 0x13u));
                emit32(ctx, rv_s(0, 15u, 2u, 3u, 0x23u));  /* sd a5, 0(sp) */
                emit32(ctx, rv_s(8, 16u, 2u, 3u, 0x23u));  /* sd a6, 8(sp) */
                emit32(ctx, rv_s(16, 17u, 2u, 3u, 0x23u)); /* sd a7, 16(sp) */
                emit32(ctx, rv_i(-4, p, 7u, t_al, 0x13u));
                emit32(ctx, rv_i(3, p, 7u, t_sh, 0x13u));
                emit32(ctx, rv_i(3, t_sh, 1u, t_sh, 0x13u));
                enc_li64(ctx, t_mk, (int64_t)raw_mask);
                emit32(ctx, rv_r(0x00u, t_sh, t_mk, 1u, t_mk, 0x3Bu)); /* sllw */
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, rv_amo(0x02u, 1u, 1u, 0u, t_al, 2u, d)); /* lr.w.aqrl d, (t_al) */
                emit32(ctx, rv_r(0x00u, t_sh, d, 5u, 15u, 0x3Bu));   /* srlw a5, d, t_sh */
                enc_li64(ctx, 16u, (int64_t)raw_mask);               /* li a6, raw_mask */
                emit32(ctx, rv_r(0x00u, 16u, 15u, 7u, 15u, 0x33u));  /* and a5, a5, a6 */
                uint32_t rw = rv_rmw_alu_word(rop, true, 17u, 15u, v);
                if (rw != 0u) emit32(ctx, rw);
                emit32(ctx, rv_r(0x00u, 16u, 17u, 7u, 17u, 0x33u));  /* and a7, a7, a6 */
                emit32(ctx, rv_r(0x00u, t_sh, 17u, 1u, 17u, 0x3Bu)); /* sllw a7, a7, t_sh */
                emit32(ctx, rv_i(-1, t_mk, 4u, 16u, 0x13u));         /* not a6, t_mk */
                emit32(ctx, rv_r(0x00u, 16u, d, 7u, 16u, 0x33u));    /* and a6, d, a6 */
                emit32(ctx, rv_r(0x00u, 17u, 16u, 6u, 17u, 0x33u));  /* or a7, a6, a7 */
                emit32(ctx, rv_amo(0x03u, 1u, 1u, 17u, t_al, 2u, 16u)); /* sc.w.aqrl a6, a7, (t_al) */
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, rv_b(back, 0u, 16u, 1u));                /* bne a6, x0, lp_pos */
                emit32(ctx, rv_i(0, 15u, 0u, d, 0x13u));             /* mv d, a5 */
                emit32(ctx, rv_i(0, 2u, 3u, 15u, 0x03u));
                emit32(ctx, rv_i(8, 2u, 3u, 16u, 0x03u));
                emit32(ctx, rv_i(16, 2u, 3u, 17u, 0x03u));
                emit32(ctx, rv_i(32, 2u, 0u, 2u, 0x13u));
            }
            return true;
        }

        case MI_RV32_ATOMIC_CAS: {
            rv64_vstate_reset(&ctx->vstate);
            uint32_t d_old = rnum(ins->ops[0].u.preg);
            uint32_t d_ok  = rnum(ins->ops[1].u.preg);
            uint32_t p     = rnum(ins->ops[2].u.preg);
            uint32_t exp   = rnum(ins->ops[3].u.preg);
            uint32_t des   = rnum(ins->ops[4].u.preg);
            if (ins->width == 4u || ins->width == 8u) {
                uint32_t f3 = (ins->width == 4u) ? 2u : 3u;
                uint32_t sc = rnum(RV32_SCRATCH_GP0);
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, rv_amo(0x02u, 1u, 1u, 0u, p, f3, d_old));
                uint64_t bne_pos = cur_pos(ctx);
                emit32(ctx, rv_b(0, exp, d_old, 1u)); /* bne d_old, exp, fail */
                emit32(ctx, rv_amo(0x03u, 1u, 1u, des, p, f3, sc));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, rv_b(back, 0u, sc, 1u));  /* bnez sc, lp_pos */
                emit32(ctx, rv_i(1, 0u, 0u, d_ok, 0x13u));
                emit32(ctx, rv_j(8, 0u));             /* j done (+8) */
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(obj, ctx->cur_sec, bne_pos,
                                     rv_b((int32_t)((int64_t)fail_pos - (int64_t)bne_pos), exp, d_old, 1u));
                emit32(ctx, rv_i(0, 0u, 0u, d_ok, 0x13u));
            } else {
                uint32_t t_al = rnum(RV32_SCRATCH_GP0);
                uint32_t t_sh = rnum(RV32_SCRATCH_GP1);
                uint32_t t_mk = rnum(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, rv_i(-32, 2u, 0u, 2u, 0x13u));
                emit32(ctx, rv_s(0, 15u, 2u, 3u, 0x23u));
                emit32(ctx, rv_s(8, 16u, 2u, 3u, 0x23u));
                emit32(ctx, rv_s(16, 17u, 2u, 3u, 0x23u));
                emit32(ctx, rv_i(-4, p, 7u, t_al, 0x13u));
                emit32(ctx, rv_i(3, p, 7u, t_sh, 0x13u));
                emit32(ctx, rv_i(3, t_sh, 1u, t_sh, 0x13u));
                enc_li64(ctx, t_mk, (int64_t)raw_mask);
                emit32(ctx, rv_r(0x00u, t_sh, t_mk, 1u, t_mk, 0x3Bu));
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, rv_amo(0x02u, 1u, 1u, 0u, t_al, 2u, 15u));
                emit32(ctx, rv_r(0x00u, t_sh, 15u, 5u, d_old, 0x3Bu));
                enc_li64(ctx, 16u, (int64_t)raw_mask);
                emit32(ctx, rv_r(0x00u, 16u, d_old, 7u, d_old, 0x33u));
                uint64_t bne_pos = cur_pos(ctx);
                emit32(ctx, rv_b(0, exp, d_old, 1u));
                emit32(ctx, rv_r(0x00u, 16u, des, 7u, 17u, 0x33u));
                emit32(ctx, rv_r(0x00u, t_sh, 17u, 1u, 17u, 0x3Bu));
                emit32(ctx, rv_i(-1, t_mk, 4u, 16u, 0x13u));
                emit32(ctx, rv_r(0x00u, 16u, 15u, 7u, 15u, 0x33u));
                emit32(ctx, rv_r(0x00u, 17u, 15u, 6u, 17u, 0x33u));
                emit32(ctx, rv_amo(0x03u, 1u, 1u, 17u, t_al, 2u, 16u));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, rv_b(back, 0u, 16u, 1u));
                emit32(ctx, rv_i(1, 0u, 0u, d_ok, 0x13u));
                emit32(ctx, rv_j(8, 0u));
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(obj, ctx->cur_sec, bne_pos,
                                     rv_b((int32_t)((int64_t)fail_pos - (int64_t)bne_pos), exp, d_old, 1u));
                emit32(ctx, rv_i(0, 0u, 0u, d_ok, 0x13u));
                emit32(ctx, rv_i(0, 2u, 3u, 15u, 0x03u));
                emit32(ctx, rv_i(8, 2u, 3u, 16u, 0x03u));
                emit32(ctx, rv_i(16, 2u, 3u, 17u, 0x03u));
                emit32(ctx, rv_i(32, 2u, 0u, 2u, 0x13u));
            }
            return true;
        }

        case MI_RV32_J: {
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, rv_j(0, 0u));
            add_fixup(ctx, RV64_FIX_J20, ctx->cur_sec, pos, redir_blk(ctx, ins->ops[0].u.block_id), 0u);
            return true;
        }

        case MI_RV32_BCC:
            enc_bcc_block(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg),
                          ins->ops[2].u.cond, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;

        case MI_RV32_CALL: {
            rv64_vstate_reset(&ctx->vstate);
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[0].u.sym.name, false);
            uint64_t p = cur_pos(ctx);
            emit32(ctx, rv_u(0u, 1u, 0x17u));      /* auipc ra, 0 */
            emit32(ctx, rv_i(0, 1u, 0u, 1u, 0x67u)); /* jalr ra, 0(ra) */
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p, sym, R_RISCV_CALL_PLT, 0);
            return true;
        }

        case MI_RV32_CALL_IND:
            rv64_vstate_reset(&ctx->vstate);
            emit32(ctx, rv_i(0, rnum(ins->ops[0].u.preg), 0u, 1u, 0x67u)); /* jalr ra, 0(rs1) */
            return true;

        case MI_RV32_SWITCH_TBL: {
            MPReg idx_reg = ins->ops[0].u.preg;
            uint32_t idx  = rnum(idx_reg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            /* Avoid RV32_SCRATCH_GP0 (t4), which regalloc uses to reload a spilled switch index. */
            uint32_t t0 = rnum((idx_reg == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP1);
            uint32_t t1 = rnum((idx_reg == RV32_SCRATCH_GP2) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP2);
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, jt->default_blk);
                enc_li64(ctx, t0, (int64_t)jt->num_entries);
                enc_bcc_block(ctx, idx, t0, MCOND_CS, def_b);
            }

            /* Emit jump table in .rodata once per jtid (32-bit PC-relative entries, PIC-safe) */
            uint32_t jt_sym = (jtid < ctx->jt_count) ? ctx->jt_syms[jtid] : UINT32_MAX;
            if (jt_sym == UINT32_MAX) {
                uint32_t ro_sec = pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);
                pir_obj_sec_align(obj, ro_sec, 4u);
                uint64_t jt_off = obj->secs[ro_sec].len;
                char jt_name[64];
                snprintf(jt_name, sizeof(jt_name), ".LJT_%u_%u", ctx->cur_fn_idx, jtid);
                jt_sym = pir_obj_define_sym(obj, jt_name, true, ro_sec, jt_off,
                                            (uint64_t)jt->num_entries * 4u,
                                            PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint64_t ep = obj->secs[ro_sec].len;
                    pir_obj_emit_u32_le(obj, ro_sec, 0u);
                    add_fixup(ctx, RV64_FIX_JT_ENTRY_REL32, ro_sec, ep,
                              redir_blk(ctx, jt->targets[k]), jt_sym);
                }
                if (jtid < ctx->jt_count) ctx->jt_syms[jtid] = jt_sym;
            }

            /* slli t0, idx, 2; lla t1, jt_sym; add t0, t1, t0; lw t0, 0(t0); add t0, t1, t0; jr t0 */
            emit32(ctx, rv_i(2, idx, 1u, t0, 0x13u));
            uint64_t ap = cur_pos(ctx);
            uint32_t anc = make_pcrel_anchor(ctx, ap);
            emit32(ctx, rv_u(0u, t1, 0x17u));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, ap, jt_sym, R_RISCV_PCREL_HI20, 0);
            uint64_t lp2 = cur_pos(ctx);
            emit32(ctx, rv_i(0, t1, 0u, t1, 0x13u));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
            emit32(ctx, rv_r(0x00u, t0, t1, 0u, t0, 0x33u));
            emit32(ctx, rv_i(0, t0, 2u, t0, 0x03u)); /* lw t0, 0(t0) (sign-extends 32->64) */
            emit32(ctx, rv_r(0x00u, t0, t1, 0u, t0, 0x33u));
            emit32(ctx, rv_i(0, t0, 0u, 0u, 0x67u)); /* jr t0 */
            return true;
        }

        case MI_RV32_RET:
            emit32(ctx, rv_i(0, 1u, 0u, 0u, 0x67u)); /* jalr x0, 0(ra) */
            return true;

        case MI_RV32_UNIMP:
            emit32(ctx, 0xC0001073u); /* unimp (csrrw x0, cycle, x0) */
            return true;

        /* ---- RVV 1.0 (VLEN=128/256/512 fixed-width vector instructions) ---- */

        case MI_VEC_LD:
        case MI_VEC_ST: {
            bool is_ld = (ins->op == MI_VEC_LD);
            uint32_t vr = rv64_vnum(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            MPReg stride_reg = (ins->op_count >= 4u && ins->ops[3].kind == MOP_PREG)
                               ? ins->ops[3].u.preg : MREG_NONE;
            MPReg addr_p = base;
            if (disp != 0) {
                MPReg sc_p = rv64_pick_gp_tmp(base, stride_reg);
                uint32_t sc = rnum(sc_p);
                if (disp >= -2048 && disp <= 2047) {
                    emit32(ctx, rv_i((int32_t)disp, rnum(base), 0u, sc, 0x13u));
                } else {
                    enc_li64(ctx, sc, disp);
                    emit32(ctx, rv_r(0x00u, sc, rnum(base), 0u, sc, 0x33u));
                }
                addr_p = sc_p;
            }
            uint32_t vl = 0u, sew = 0u, wf3 = 0u;
            uint8_t lmul = RV64_LMUL_M1;
            bool reused = false;
            rv64_vec_ldst_resolve(mf, ins, &ctx->vstate, &reused, &vl, &sew, &lmul, &wf3);
            if (!reused) {
                enc_vsetvl2(ctx, vl, sew, lmul, false, addr_p, stride_reg);
            }
            if (ins->op_count >= 4u) {
                uint32_t sc_st;
                if (stride_reg != MREG_NONE) {
                    sc_st = rnum(stride_reg);
                } else {
                    int64_t stride = ins->ops[3].u.imm;
                    MPReg sc_st_p = rv64_pick_gp_tmp(addr_p, base);
                    sc_st = rnum(sc_st_p);
                    enc_li64(ctx, sc_st, stride);
                }
                emit32(ctx, is_ld ? rv_vlse(vr, rnum(addr_p), sc_st, wf3)
                                  : rv_vsse(vr, rnum(addr_p), sc_st, wf3));
                return true;
            }
            emit32(ctx, is_ld ? rv_vle(vr, rnum(addr_p), wf3) : rv_vse(vr, rnum(addr_p), wf3));
            return true;
        }

        case MI_VEC_ZERO: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            if (rv64_is_lmul2_arr(mf, ins->arr, ins->width)) {
                enc_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
            } else {
                uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
                enc_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
            }
            emit32(ctx, rv_v(0x17u, 1u, 0u, 0u, 3u, vd)); /* vmv.v.i vd, 0 */
            return true;
        }

        case MI_VEC_SPLAT: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            MPReg avoid = (ins->aux_id == 0u) ? ins->ops[1].u.preg : MREG_NONE;
            enc_vsetvl(ctx, vl, sew, lmul, false, avoid);
            if (ins->aux_id != 0u) {
                emit32(ctx, rv_v(0x17u, 1u, 0u, rnum(ins->ops[1].u.preg), 5u, vd)); /* vfmv.v.f */
            } else {
                emit32(ctx, rv_v(0x17u, 1u, 0u, rnum(ins->ops[1].u.preg), 4u, vd)); /* vmv.v.x */
            }
            return true;
        }

        case MI_VEC_EXTRACT: {
            uint32_t vs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t lane = (uint32_t)ins->ops[2].u.imm;
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t sew = (uint32_t)eb * 8u;
            enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            if (ins->aux_id >= 2u && ins->aux_id <= 5u) {
                /* Fused integer horizontal vector reduction: vred{sum,and,or,xor}.vs + vmv.x.s */
                uint32_t acc_v = (vs != 0u) ? 0u : 30u;
                uint32_t rd = rnum(ins->ops[0].u.preg);
                uint32_t rf6 = (ins->aux_id == 2u) ? 0x00u
                             : (ins->aux_id == 3u) ? 0x01u
                             : (ins->aux_id == 4u) ? 0x02u : 0x03u;
                if (ins->aux_id == 3u) {
                    emit32(ctx, rv_v(0x17u, 1u, 0u, 31u, 3u, acc_v)); /* vmv.v.i acc_v, -1 */
                } else {
                    emit32(ctx, rv_v(0x10u, 1u, 0u, 0u, 6u, acc_v));  /* vmv.s.x acc_v, zero */
                }
                emit32(ctx, rv_v(rf6, 1u, vs, acc_v, 2u, acc_v));     /* vred*.vs acc_v, vs, acc_v */
                emit32(ctx, rv_v(0x10u, 1u, acc_v, 0u, 2u, rd));      /* vmv.x.s rd, acc_v */
                if (!ins->is_signed) {
                    if (eb == 1u) {
                        emit32(ctx, rv_i(255, rd, 7u, rd, 0x13u));
                    } else if (eb == 2u) {
                        emit32(ctx, rv_i(48, rd, 1u, rd, 0x13u));
                        emit32(ctx, rv_i(48, rd, 5u, rd, 0x13u));
                    } else if (eb == 4u) {
                        emit32(ctx, rv_i(32, rd, 1u, rd, 0x13u));
                        emit32(ctx, rv_i(32, rd, 5u, rd, 0x13u));
                    }
                }
                return true;
            }
            uint32_t src_v = vs;
            if (lane > 0u) {
                if (lane <= 31u) {
                    emit32(ctx, rv_v(0x0Fu, 1u, vs, lane, 3u, 0u)); /* vslidedown.vi v0, vs, lane */
                } else {
                    uint32_t tmp = rnum(rv64_pick_gp_tmp(MREG_NONE, MREG_NONE));
                    emit32(ctx, rv_i((int32_t)lane, 0u, 0u, tmp, 0x13u));
                    emit32(ctx, rv_v(0x0Fu, 1u, vs, tmp, 4u, 0u)); /* vslidedown.vx v0, vs, tmp */
                }
                src_v = 0u;
            }
            if (ins->aux_id == 1u) {
                emit32(ctx, rv_v(0x10u, 1u, src_v, 0u, 1u, rnum(ins->ops[0].u.preg))); /* vfmv.f.s */
            } else {
                uint32_t rd = rnum(ins->ops[0].u.preg);
                emit32(ctx, rv_v(0x10u, 1u, src_v, 0u, 2u, rd)); /* vmv.x.s */
                if (!ins->is_signed) {
                    if (eb == 1u) {
                        emit32(ctx, rv_i(255, rd, 7u, rd, 0x13u)); /* andi rd, rd, 255 */
                    } else if (eb == 2u) {
                        emit32(ctx, rv_i(48, rd, 1u, rd, 0x13u)); /* slli rd, rd, 48 */
                        emit32(ctx, rv_i(48, rd, 5u, rd, 0x13u)); /* srli rd, rd, 48 */
                    } else if (eb == 4u) {
                        emit32(ctx, rv_i(32, rd, 1u, rd, 0x13u)); /* slli rd, rd, 32 */
                        emit32(ctx, rv_i(32, rd, 5u, rd, 0x13u)); /* srli rd, rd, 32 */
                    }
                }
            }
            return true;
        }

        case MI_VEC_INSERT: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs = rv64_vnum(ins->ops[1].u.preg);
            MPReg elem = ins->ops[2].u.preg;
            uint32_t lane = (uint32_t)ins->ops[3].u.imm;
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            MPReg avoid = (ins->aux_id == 0u) ? elem : MREG_NONE;
            uint32_t tmp_gp = rnum(rv64_pick_gp_tmp(avoid, MREG_NONE));
            uint64_t mask_bit = UINT64_C(1) << (lane & 63u);
            enc_li64(ctx, tmp_gp, (int64_t)mask_bit);
            enc_vsetvl(ctx, 1u, 64u, RV64_LMUL_M1, false, avoid);
            emit32(ctx, rv_v(0x10u, 1u, 0u, tmp_gp, 6u, 0u)); /* vmv.s.x v0, tmp_gp */
            enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, avoid);
            if (ins->aux_id != 0u) {
                emit32(ctx, rv_v(0x17u, 0u, vs, rnum(elem), 5u, vd)); /* vfmerge.vfm vd, vs, fs, v0 */
            } else {
                emit32(ctx, rv_v(0x17u, 0u, vs, rnum(elem), 4u, vd)); /* vmerge.vxm vd, vs, rs, v0 */
            }
            return true;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t dst = rv64_vnum(ins->ops[0].u.preg);
            uint32_t va  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vb  = rv64_vnum(ins->ops[2].u.preg);
            uint32_t nb  = (ins->width > 16u) ? (uint32_t)ins->width : 16u;
            uint32_t gp_t = rnum(RV32_SCRATCH_GP2);

            /* Direct pure slide-up or slide-down (mirrors rv64_asm.c). */
            if (ins->aux_width > 0u) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                uint32_t k   = ins->aux_width;
                if (ins->aux_id == 2u) {
                    /* RVV LMUL=m2 pair merge: (lo=va, hi=vb) -> even-pair dst (vl=8, e32, m2). */
                    if (dst != 30u) {
                        uint32_t src_hi = vb;
                        if (vb == dst || vb == dst + 1u || (vb & 1u) != 0u) {
                            uint32_t tmp_hi = (va != 30u) ? 30u : 0u;
                            emit32(ctx, rv_vmv1r(tmp_hi, vb));
                            src_hi = tmp_hi;
                        }
                        if (dst != va) emit32(ctx, rv_vmv1r(dst, va));
                        enc_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
                        emit32(ctx, rv_v(0x0Eu, 1u, src_hi, 4u, 3u, dst)); /* vslideup.vi dst, src_hi, 4 */
                    } else {
                        if (dst != va) emit32(ctx, rv_vmv1r(30u, va));
                        uint32_t src_hi = vb;
                        if ((vb & 1u) != 0u) {
                            emit32(ctx, rv_vmv1r(0u, vb));
                            src_hi = 0u;
                        }
                        enc_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
                        emit32(ctx, rv_v(0x0Eu, 1u, src_hi, 4u, 3u, 30u)); /* vslideup.vi v30, src_hi, 4 */
                    }
                    return true;
                }
                if (ins->aux_id == 3u) {
                    /* RVV LMUL=m2 pair half extract: aux_width==1 -> lo[0..3], aux_width==4 -> hi[4..7]. */
                    if (k == 1u) {
                        if (dst != va) emit32(ctx, rv_vmv1r(dst, va));
                    } else {
                        enc_vsetvl(ctx, 4u, 32u, RV64_LMUL_M2, false, MREG_NONE);
                        emit32(ctx, rv_v(0x0Fu, 1u, va, 4u, 3u, 30u)); /* vslidedown.vi v30, va, 4 */
                        if (dst != 30u) emit32(ctx, rv_vmv1r(dst, 30u));
                    }
                    return true;
                }
                if (ins->aux_id == 1u) {
                    uint32_t src = va;
                    if (dst == src) {
                        uint32_t tmp = (0u != dst) ? 0u : 30u;
                        emit32(ctx, rv_vmv1r(tmp, src));
                        src = tmp;
                    }
                    enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (k <= 31u) {
                        emit32(ctx, rv_v(0x0Eu, 1u, src, k, 3u, dst));    /* vslideup.vi dst, src, k */
                    } else {
                        emit32(ctx, rv_i((int32_t)k, 0u, 0u, gp_t, 0x13u));
                        emit32(ctx, rv_v(0x0Eu, 1u, src, gp_t, 4u, dst)); /* vslideup.vx dst, src, gp_t */
                    }
                    return true;
                }
                enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                if (k <= 31u) {
                    emit32(ctx, rv_v(0x0Fu, 1u, va, k, 3u, dst));    /* vslidedown.vi dst, va, k */
                } else {
                    emit32(ctx, rv_i((int32_t)k, 0u, 0u, gp_t, 0x13u));
                    emit32(ctx, rv_v(0x0Fu, 1u, va, gp_t, 4u, dst)); /* vslidedown.vx dst, va, gp_t */
                }
                return true;
            }

            /* Fast path: register-only RVV identity, broadcast, and cyclic rotate / concat-slide. */
            uint32_t skind = 0u, seb = 0u, slanes = 0u, sk = 0u;
            bool sa_vb = false, sb_vb = false;
            if (rv64_match_slide_shuffle(mf, ins, &skind, &seb, &slanes, &sk, &sa_vb, &sb_vb)) {
                uint32_t sa  = sa_vb ? vb : va;
                uint32_t sb  = sb_vb ? vb : va;
                uint32_t sew = seb * 8u;
                if (skind == 1u) {
                    if (dst != sa) emit32(ctx, rv_vmv1r(dst, sa));
                    return true;
                }
                if (skind == 2u) {
                    uint32_t d = dst;
                    if (d == sa) {
                        if (0u != sa) d = 0u;
                        else if (30u != sa) d = 30u;
                        else d = 31u;
                    }
                    enc_vsetvl(ctx, slanes, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (sk <= 31u) {
                        emit32(ctx, rv_v(0x0Cu, 1u, sa, sk, 3u, d));    /* vrgather.vi d, sa, sk */
                    } else {
                        emit32(ctx, rv_i((int32_t)sk, 0u, 0u, gp_t, 0x13u));
                        emit32(ctx, rv_v(0x0Cu, 1u, sa, gp_t, 4u, d));  /* vrgather.vx d, sa, gp_t */
                    }
                    if (d != dst) emit32(ctx, rv_vmv1r(dst, d));
                    return true;
                }
                uint32_t up = slanes - sk;
                uint32_t d  = dst;
                if (d == sb) {
                    if (0u != va && 0u != vb) d = 0u;
                    else if (30u != va && 30u != vb) d = 30u;
                    else d = 31u;
                }
                enc_vsetvl(ctx, slanes, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                if (sk <= 31u) {
                    emit32(ctx, rv_v(0x0Fu, 1u, sa, sk, 3u, d));    /* vslidedown.vi d, sa, sk */
                } else {
                    emit32(ctx, rv_i((int32_t)sk, 0u, 0u, gp_t, 0x13u));
                    emit32(ctx, rv_v(0x0Fu, 1u, sa, gp_t, 4u, d));  /* vslidedown.vx d, sa, gp_t */
                }
                if (up <= 31u) {
                    emit32(ctx, rv_v(0x0Eu, 1u, sb, up, 3u, d));    /* vslideup.vi d, sb, up */
                } else {
                    emit32(ctx, rv_i((int32_t)up, 0u, 0u, gp_t, 0x13u));
                    emit32(ctx, rv_v(0x0Eu, 1u, sb, gp_t, 4u, d));  /* vslideup.vx d, sb, gp_t */
                }
                if (d != dst) emit32(ctx, rv_vmv1r(dst, d));
                return true;
            }

            /* Fast path: register-only RVV interleave/deinterleave (mirrors rv64_asm.c). */
            uint32_t ikind = 0u, ieb = 0u, ilanes = 0u;
            bool iswap = false;
            if (dst > 0u && dst < 30u && va > 0u && va < 30u && vb > 0u && vb < 30u &&
                rv64_match_interleave_shuffle(mf, ins, &ikind, &ieb, &ilanes, &iswap)) {
                uint32_t sa = iswap ? vb : va;
                uint32_t sb = iswap ? va : vb;
                uint32_t sew = ieb * 8u;
                uint32_t half = ilanes >> 1u;
                if (ieb == 8u) {
                    enc_vsetvl(ctx, 2u, 64u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    uint32_t d = (dst != sb) ? dst : 30u;
                    if (ikind == 1u) {
                        if (d != sa) emit32(ctx, rv_vmv1r(d, sa));
                        emit32(ctx, rv_v(0x0Eu, 1u, sb, 1u, 3u, d)); /* vslideup.vi d, sb, 1 */
                    } else {
                        emit32(ctx, rv_v(0x0Fu, 1u, sa, 1u, 3u, d));    /* vslidedown.vi d, sa, 1 */
                        emit32(ctx, rv_v(0x0Fu, 1u, sb, 1u, 3u, 31u));  /* vslidedown.vi v31, sb, 1 */
                        emit32(ctx, rv_v(0x0Eu, 1u, 31u, 1u, 3u, d));   /* vslideup.vi d, v31, 1 */
                    }
                    if (d != dst) emit32(ctx, rv_vmv1r(dst, d));
                    return true;
                }
                if (ikind == 1u || ikind == 2u) {
                    uint32_t d = (dst != sb) ? dst : 30u;
                    enc_vsetvl(ctx, half, sew, RV64_LMUL_MF2, false, RV32_SCRATCH_GP2);
                    if (ikind == 1u) {
                        emit32(ctx, rv_v(0x2Cu, 1u, sa, 0u, 3u, d));    /* vnsrl.wi d, sa, 0 */
                        emit32(ctx, rv_v(0x2Cu, 1u, sb, 0u, 3u, 31u));  /* vnsrl.wi v31, sb, 0 */
                    } else if (sew <= 16u) {
                        emit32(ctx, rv_v(0x2Cu, 1u, sa, sew, 3u, d));   /* vnsrl.wi d, sa, sew */
                        emit32(ctx, rv_v(0x2Cu, 1u, sb, sew, 3u, 31u)); /* vnsrl.wi v31, sb, sew */
                    } else {
                        emit32(ctx, rv_i(32, 0u, 0u, gp_t, 0x13u));
                        emit32(ctx, rv_v(0x2Cu, 1u, sa, gp_t, 4u, d));   /* vnsrl.wx d, sa, gp_t */
                        emit32(ctx, rv_v(0x2Cu, 1u, sb, gp_t, 4u, 31u)); /* vnsrl.wx v31, sb, gp_t */
                    }
                    enc_vsetvl(ctx, ilanes, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (half <= 31u) {
                        emit32(ctx, rv_v(0x0Eu, 1u, 31u, half, 3u, d)); /* vslideup.vi d, v31, half */
                    } else {
                        emit32(ctx, rv_i((int32_t)half, 0u, 0u, gp_t, 0x13u));
                        emit32(ctx, rv_v(0x0Eu, 1u, 31u, gp_t, 4u, d)); /* vslideup.vx d, v31, gp_t */
                    }
                    if (d != dst) emit32(ctx, rv_vmv1r(dst, d));
                    return true;
                }
                uint32_t lo_reg = 30u;
                if (ikind == 4u) {
                    enc_vsetvl(ctx, half, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (half <= 31u) {
                        emit32(ctx, rv_v(0x0Fu, 1u, sa, half, 3u, 30u)); /* vslidedown.vi v30, sa, half */
                        emit32(ctx, rv_v(0x0Fu, 1u, sb, half, 3u, 0u));  /* vslidedown.vi v0, sb, half */
                    } else {
                        emit32(ctx, rv_i((int32_t)half, 0u, 0u, gp_t, 0x13u));
                        emit32(ctx, rv_v(0x0Fu, 1u, sa, gp_t, 4u, 30u)); /* vslidedown.vx v30, sa, gp_t */
                        emit32(ctx, rv_v(0x0Fu, 1u, sb, gp_t, 4u, 0u));  /* vslidedown.vx v0, sb, gp_t */
                    }
                    enc_vsetvl(ctx, half, sew * 2u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    emit32(ctx, rv_v(0x12u, 1u, 0u, 6u, 2u, 31u));  /* vzext.vf2 v31, v0 */
                    emit32(ctx, rv_v(0x12u, 1u, 30u, 6u, 2u, 0u));  /* vzext.vf2 v0, v30 */
                    lo_reg = 0u;
                } else {
                    enc_vsetvl(ctx, half, sew * 2u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    emit32(ctx, rv_v(0x12u, 1u, sa, 6u, 2u, 30u));  /* vzext.vf2 v30, sa */
                    emit32(ctx, rv_v(0x12u, 1u, sb, 6u, 2u, 31u));  /* vzext.vf2 v31, sb */
                }
                if (sew <= 16u) {
                    emit32(ctx, rv_v(0x25u, 1u, 31u, sew, 3u, 31u)); /* vsll.vi v31, v31, sew */
                } else {
                    emit32(ctx, rv_i(32, 0u, 0u, gp_t, 0x13u));
                    emit32(ctx, rv_v(0x25u, 1u, 31u, gp_t, 4u, 31u)); /* vsll.vx v31, v31, gp_t */
                }
                emit32(ctx, rv_v(0x0Au, 1u, lo_reg, 31u, 0u, dst)); /* vor.vv dst, lo_reg, v31 */
                return true;
            }

            uint32_t t_res = 0u, t_idx = 0u;
            bool save_res = false, save_idx = false;
            rv64_pick_shuffle_tmps(dst, va, vb, &t_res, &t_idx, &save_res, &save_idx);

            /* Emit 16/32/64-byte shuffle index table in .rodata */
            uint32_t ro_sec = pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);
            pir_obj_sec_align(obj, ro_sec, 16u);
            uint64_t vs_off = obj->secs[ro_sec].len;
            char vs_name[64];
            snprintf(vs_name, sizeof(vs_name), ".LVS_%u_%u", ctx->cur_fn_idx, ctx->local_seq++);
            uint32_t vs_sym = pir_obj_define_sym(obj, vs_name, true, ro_sec, vs_off,
                                                 nb, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            if (nb <= 16u) {
                uint64_t lo = (uint64_t)ins->ops[3].u.imm;
                uint64_t hi = (uint64_t)ins->ops[4].u.imm;
                pir_obj_emit_u64_le(obj, ro_sec, lo);
                pir_obj_emit_u64_le(obj, ro_sec, hi);
            } else {
                const MVecShufMask *sm = &mf->vec_shuf_masks.data[ins->aux_id];
                pir_obj_emit_bytes(obj, ro_sec, sm->bytes, nb);
            }

            enc_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
            if (save_res || save_idx) {
                emit32(ctx, rv_i(-(int32_t)(nb * 2u), 2u, 0u, 2u, 0x13u));
                if (save_res) emit32(ctx, rv_vse8(t_res, 2u));
                if (save_idx) {
                    emit32(ctx, rv_i((int32_t)nb, 2u, 0u, gp_t, 0x13u));
                    emit32(ctx, rv_vse8(t_idx, gp_t));
                }
            }
            /* lla gp_t, vs_sym -> auipc + addi */
            uint64_t ap = cur_pos(ctx);
            uint32_t anc = make_pcrel_anchor(ctx, ap);
            emit32(ctx, rv_u(0u, gp_t, 0x17u));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, ap, vs_sym, R_RISCV_PCREL_HI20, 0);
            uint64_t lp2 = cur_pos(ctx);
            emit32(ctx, rv_i(0, gp_t, 0u, gp_t, 0x13u));
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);

            emit32(ctx, rv_vle8(t_idx, gp_t));
            emit32(ctx, rv_v(0x0Cu, 1u, va, t_idx, 0u, t_res));    /* vrgather.vv t_res, va, t_idx */
            if (nb <= 16u) {
                emit32(ctx, rv_v(0x1Eu, 1u, t_idx, 15u, 3u, 0u));      /* vmsgtu.vi v0, t_idx, 15 */
                emit32(ctx, rv_v(0x00u, 1u, t_idx, 16u, 3u, t_idx));   /* vadd.vi t_idx, t_idx, -16 */
            } else {
                emit32(ctx, rv_i((int32_t)(nb - 1u), 0u, 0u, gp_t, 0x13u));
                emit32(ctx, rv_v(0x1Eu, 1u, t_idx, gp_t, 4u, 0u));     /* vmsgtu.vx v0, t_idx, gp_t */
                emit32(ctx, rv_i((int32_t)nb, 0u, 0u, gp_t, 0x13u));
                emit32(ctx, rv_v(0x02u, 1u, t_idx, gp_t, 4u, t_idx));  /* vsub.vx t_idx, t_idx, gp_t */
            }
            enc_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, true, MREG_NONE);           /* ta, mu */
            emit32(ctx, rv_v(0x0Cu, 0u, vb, t_idx, 0u, t_res));        /* vrgather.vv t_res, vb, t_idx, v0.t */
            if (t_res != dst) {
                emit32(ctx, rv_vmv1r(dst, t_res));
            }
            if (save_res || save_idx) {
                if (save_res) emit32(ctx, rv_vle8(t_res, 2u));
                if (save_idx) {
                    emit32(ctx, rv_i((int32_t)nb, 2u, 0u, gp_t, 0x13u));
                    emit32(ctx, rv_vle8(t_idx, gp_t));
                }
                emit32(ctx, rv_i((int32_t)(nb * 2u), 2u, 0u, 2u, 0x13u));
            }
            return true;
        }

        case MI_VEC_FMA: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs2 = rv64_vnum(ins->ops[2].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            if (ins->aux_id == 2u) {
                MPReg rs1_p = ins->ops[1].u.preg;
                enc_vsetvl(ctx, vl, sew, lmul, false, rs1_p);
                emit32(ctx, rv_v(0x2Du, 1u, vs2, rnum(rs1_p), 6u, vd)); /* vmacc.vx vd, rs1, vs2 */
                return true;
            }
            uint32_t vs1 = rv64_vnum(ins->ops[1].u.preg);
            enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            if (ins->aux_id == 1u) {
                emit32(ctx, rv_v(0x2Du, 1u, vs2, vs1, 2u, vd)); /* vmacc.vv vd, vs1, vs2 */
            } else {
                emit32(ctx, rv_v(0x2Cu, 1u, vs2, vs1, 1u, vd)); /* vfmacc.vv vd, vs1, vs2 */
            }
            return true;
        }

        case MI_VEC_WMACC: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs2 = rv64_vnum(ins->ops[2].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 4u; /* narrow SEW = wide/2 */
            bool is_m2   = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            uint8_t lmul = is_m2 ? RV64_LMUL_M1 : RV64_LMUL_MF2;
            if (ins->aux_id == 4u || ins->aux_id == 5u) {
                MPReg rs1_p = ins->ops[1].u.preg;
                if (vd == vs2 || (is_m2 && vd + 1u == vs2)) {
                    uint32_t tmp = (0u != vd) ? 0u : 30u;
                    emit32(ctx, rv_vmv1r(tmp, vs2));
                    vs2 = tmp;
                }
                enc_vsetvl(ctx, vl, sew, lmul, false, rs1_p);
                /* RVV 1.0 OPMVX (funct3=110, vm=1):
                 *   vwmacc.vx=0x3D, vwmaccu.vx=0x3C, vwmul.vx=0x3B, vwmulu.vx=0x38 */
                uint32_t f6 = (ins->aux_id == 5u) ? (ins->is_signed ? 0x3Bu : 0x38u)
                                                  : (ins->is_signed ? 0x3Du : 0x3Cu);
                emit32(ctx, rv_v(f6, 1u, vs2, rnum(rs1_p), 6u, vd));
                return true;
            }
            uint32_t vs1 = rv64_vnum(ins->ops[1].u.preg);
            bool is_wv = (ins->aux_id == 3u);
            bool ov1 = (vd == vs1 || (is_m2 && vd + 1u == vs1));
            bool ov2 = (!is_wv && (vd == vs2 || (is_m2 && vd + 1u == vs2)));
            if (ov1) {
                uint32_t tmp1 = (0u != vd && (!is_m2 || 0u != vd + 1u) && 0u != vs1 && 0u != vs2) ? 0u
                              : (30u != vd && (!is_m2 || 30u != vd + 1u) && 30u != vs1 && 30u != vs2) ? 30u : 31u;
                emit32(ctx, rv_vmv1r(tmp1, vs1));
                if (!is_wv && vs2 == vs1) { vs2 = tmp1; ov2 = false; }
                vs1 = tmp1;
            }
            if (ov2) {
                uint32_t tmp2 = (0u != vd && (!is_m2 || 0u != vd + 1u) && 0u != vs1 && 0u != vs2) ? 0u
                              : (30u != vd && (!is_m2 || 30u != vd + 1u) && 30u != vs1 && 30u != vs2) ? 30u : 31u;
                emit32(ctx, rv_vmv1r(tmp2, vs2));
                vs2 = tmp2;
            }
            enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            /* RVV 1.0 OPMVV (funct3=010, vm=1):
             *   vwmacc.vv=0x3D, vwmaccu.vv=0x3C, vwmul.vv=0x3B, vwmulu.vv=0x38,
             *   vwadd.vv=0x31,  vwaddu.vv=0x30,  vwadd.wv=0x35, vwaddu.wv=0x34 */
            uint32_t f6 = (ins->aux_id == 1u) ? (ins->is_signed ? 0x3Bu : 0x38u)
                        : (ins->aux_id == 2u) ? (ins->is_signed ? 0x31u : 0x30u)
                        : (ins->aux_id == 3u) ? (ins->is_signed ? 0x35u : 0x34u)
                        : (ins->is_signed ? 0x3Du : 0x3Cu);
            emit32(ctx, rv_v(f6, 1u, vs2, vs1, 2u, vd));
            return true;
        }

        case MI_VEC_ADD:
        case MI_VEC_SUB:
        case MI_VEC_MUL:
        case MI_VEC_SHL:
        case MI_VEC_SHR:
        case MI_VEC_SAR:
        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            if (rv64_vec_op_is_imm(ins)) {
                Rv64VecBinopDesc bd = rv64_vec_int_vi_desc(ins->op, ins->aux_id, NULL);
                enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                emit32(ctx, rv_v(bd.f6, 1u, lhs, (uint32_t)ins->ops[2].u.imm & 31u, bd.f3, vd));
                return true;
            }
            if (rv64_vec_op_is_vx(ins)) {
                MPReg rs1_p = ins->ops[2].u.preg;
                Rv64VecBinopDesc bd = rv64_vec_int_vx_desc(ins->op, ins->aux_id);
                enc_vsetvl(ctx, vl, sew, lmul, false, rs1_p);
                emit32(ctx, rv_v(bd.f6, 1u, lhs, rnum(rs1_p), bd.f3, vd));
                return true;
            }
            uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
            Rv64VecBinopDesc bd = rv64_vec_binop_desc(ins->op);
            enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            emit32(ctx, rv_v(bd.f6, 1u, lhs, rhs, bd.f3, vd));
            return true;
        }

        case MI_VEC_NEG: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            emit32(ctx, rv_v(0x03u, 1u, vs, 0u, 3u, vd)); /* vrsub.vi vd, vs, 0 */
            return true;
        }

        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
            bool is_m2   = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            uint8_t lmul = is_m2 ? RV64_LMUL_M2 : RV64_LMUL_M1;
            if (rv64_vec_op_is_imm(ins)) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                Rv64VecBinopDesc bd = rv64_vec_int_vi_desc(ins->op, ins->aux_id, NULL);
                enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                emit32(ctx, rv_v(bd.f6, 1u, lhs, (uint32_t)ins->ops[2].u.imm & 31u, bd.f3, vd));
                return true;
            }
            if (rv64_vec_op_is_vx(ins)) {
                MPReg rs1_p = ins->ops[2].u.preg;
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                Rv64VecBinopDesc bd = rv64_vec_int_vx_desc(ins->op, ins->aux_id);
                enc_vsetvl(ctx, vl, sew, lmul, false, rs1_p);
                emit32(ctx, rv_v(bd.f6, 1u, lhs, rnum(rs1_p), bd.f3, vd));
                return true;
            }
            uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
            uint32_t f6  = (ins->op == MI_VEC_AND) ? 0x09u
                         : (ins->op == MI_VEC_OR)  ? 0x0Au : 0x0Bu;
            if (is_m2) {
                enc_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
            } else {
                uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
                enc_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
            }
            emit32(ctx, rv_v(f6, 1u, lhs, rhs, 0u, vd));
            return true;
        }

        case MI_VEC_FNEG:
        case MI_VEC_FABS:
        case MI_VEC_FSQRT: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            if (ins->op == MI_VEC_FSQRT) {
                emit32(ctx, rv_v(0x13u, 1u, vs, 0u, 1u, vd)); /* vfsqrt.v */
            } else {
                uint32_t f6 = (ins->op == MI_VEC_FNEG) ? 0x09u : 0x0Au;
                emit32(ctx, rv_v(f6, 1u, vs, vs, 1u, vd)); /* vfsgnjn.vv / vfsgnjx.vv */
            }
            return true;
        }

        case MI_VEC_CMP: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            Rv64VecCmpDesc cd = rv64_vec_icmp_desc(ins->ops[3].u.cond);
            uint32_t a = cd.swap ? rhs : lhs;
            uint32_t b = cd.swap ? lhs : rhs;
            enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            emit32(ctx, rv_v(cd.f6, 1u, a, b, 0u, 0u));    /* vms*.vv v0, a, b */
            emit32(ctx, rv_v(0x17u, 1u, 0u, 0u, 3u, vd));  /* vmv.v.i vd, 0 */
            emit32(ctx, rv_v(0x17u, 0u, vd, 31u, 3u, vd)); /* vmerge.vim vd, vd, -1, v0 */
            return true;
        }

        case MI_VEC_SELECT: {
            bool is_m2 = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            if (ins->aux_id >= 1u && ins->aux_id <= 4u) {
                uint32_t dst = rv64_vnum(ins->ops[0].u.preg);
                uint32_t vs2 = rv64_vnum(ins->ops[1].u.preg);
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
                uint8_t lmul = is_m2 ? RV64_LMUL_M2
                             : (eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
                uint32_t f6  = (ins->aux_id == 1u) ? 0x05u
                             : (ins->aux_id == 2u) ? 0x07u
                             : (ins->aux_id == 3u) ? 0x04u : 0x06u;
                if (rv64_vec_op_is_vx(ins)) {
                    MPReg rs1_p = ins->ops[2].u.preg;
                    enc_vsetvl(ctx, vl, eb * 8u, lmul, false, rs1_p);
                    emit32(ctx, rv_v(f6, 1u, vs2, rnum(rs1_p), 4u, dst));
                    return true;
                }
                uint32_t vs1 = rv64_vnum(ins->ops[2].u.preg);
                enc_vsetvl(ctx, vl, eb * 8u, lmul, false, MREG_NONE);
                emit32(ctx, rv_v(f6, 1u, vs2, vs1, 0u, dst));
                return true;
            }
            if (ins->aux_id == 5u) {
                uint32_t dst = rv64_vnum(ins->ops[0].u.preg);
                uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
                uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
                MCond cc     = ins->ops[3].u.cond;
                uint32_t tv  = rv64_vnum(ins->ops[4].u.preg);
                uint32_t fv  = rv64_vnum(ins->ops[5].u.preg);
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
                uint8_t lmul = is_m2 ? RV64_LMUL_M2
                             : (eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
                Rv64VecCmpDesc cd = rv64_vec_icmp_desc(cc);
                uint32_t a = cd.swap ? rhs : lhs;
                uint32_t b = cd.swap ? lhs : rhs;
                enc_vsetvl(ctx, vl, eb * 8u, lmul, false, MREG_NONE);
                emit32(ctx, rv_v(cd.f6, 1u, a, b, 0u, 0u));    /* vms*.vv v0, a, b */
                emit32(ctx, rv_v(0x17u, 0u, fv, tv, 0u, dst)); /* vmerge.vvm dst, fv, tv, v0 */
                return true;
            }
            uint32_t dst  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t mask = rv64_vnum(ins->ops[1].u.preg);
            uint32_t tv   = rv64_vnum(ins->ops[2].u.preg);
            uint32_t fv   = rv64_vnum(ins->ops[3].u.preg);
            if (tv == fv) {
                if (dst != fv) emit32(ctx, is_m2 ? rv_vmv2r(dst, fv) : rv_vmv1r(dst, fv));
                return true;
            }
            uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
            enc_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
            if (dst != mask && dst != fv) {
                emit32(ctx, rv_v(0x0Bu, 1u, tv, fv, 0u, dst));
                emit32(ctx, rv_v(0x09u, 1u, dst, mask, 0u, dst));
                emit32(ctx, rv_v(0x0Bu, 1u, dst, fv, 0u, dst));
            } else {
                uint32_t tmp = tv;
                if (0u != dst && 0u != mask && 0u != fv && 0u != tv) tmp = 0u;
                else if (31u != dst && 31u != mask && 31u != fv && 31u != tv) tmp = 31u;
                else if (30u != dst && 30u != mask && 30u != fv && 30u != tv) tmp = 30u;
                emit32(ctx, rv_v(0x0Bu, 1u, tv, fv, 0u, tmp));
                emit32(ctx, rv_v(0x09u, 1u, tmp, mask, 0u, tmp));
                emit32(ctx, rv_v(0x0Bu, 1u, fv, tmp, 0u, dst));
            }
            return true;
        }

        case MI_VEC_FCMP: {
            uint32_t vd   = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t rhs  = rv64_vnum(ins->ops[2].u.preg);
            MCond cc      = ins->ops[3].u.cond;
            bool unord    = (ins->aux_id != 0u);
            uint32_t vl   = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew  = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint32_t nb   = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;

            if ((!unord && cc == MCOND_NE) || (unord && cc == MCOND_EQ)) {
                uint32_t base_imm = unord ? 31u : 0u; /* -1 or 0 */
                uint32_t fill_imm = unord ? 0u : 31u; /* 0 or -1 */
                if (lhs == rhs) {
                    enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                    emit32(ctx, rv_v(0x17u, 1u, 0u, base_imm, 3u, vd));
                    return true;
                }
                uint32_t t_res = vd;
                bool save_tmp = false;
                if (vd == lhs || vd == rhs) {
                    if (31u != lhs && 31u != rhs) t_res = 31u;
                    else if (30u != lhs && 30u != rhs) t_res = 30u;
                    else { t_res = 1u; save_tmp = true; }
                }
                bool reuse_sew = (vl * (sew / 8u) == nb);
                uint32_t save_wf3 = reuse_sew ? ((sew == 64u) ? 7u : 6u) : 0u;
                if (reuse_sew) {
                    enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                }
                if (save_tmp) {
                    if (!reuse_sew) enc_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
                    emit32(ctx, rv_i(-(int32_t)nb, 2u, 0u, 2u, 0x13u));
                    emit32(ctx, rv_vse(t_res, 2u, save_wf3));
                }
                if (!reuse_sew) {
                    enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                }
                emit32(ctx, rv_v(0x1Bu, 1u, lhs, rhs, 1u, 0u));          /* vmflt.vv v0, lhs, rhs */
                emit32(ctx, rv_v(0x17u, 1u, 0u, base_imm, 3u, t_res));   /* vmv.v.i t_res, base */
                emit32(ctx, rv_v(0x17u, 0u, t_res, fill_imm, 3u, t_res));/* vmerge.vim t_res, t_res, fill, v0 */
                emit32(ctx, rv_v(0x1Bu, 1u, rhs, lhs, 1u, 0u));          /* vmflt.vv v0, rhs, lhs */
                emit32(ctx, rv_v(0x17u, 0u, t_res, fill_imm, 3u, t_res));/* vmerge.vim t_res, t_res, fill, v0 */
                if (t_res != vd) {
                    emit32(ctx, rv_vmv1r(vd, t_res));
                }
                if (save_tmp) {
                    if (!reuse_sew) enc_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
                    emit32(ctx, rv_vle(t_res, 2u, save_wf3));
                    emit32(ctx, rv_i((int32_t)nb, 2u, 0u, 2u, 0x13u));
                }
                return true;
            }

            Rv64VecCmpDesc cd = rv64_vec_fcmp_desc(cc, unord);
            uint32_t a = cd.swap ? rhs : lhs;
            uint32_t b = cd.swap ? lhs : rhs;
            enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            emit32(ctx, rv_v(cd.f6, 1u, a, b, 1u, 0u));
            emit32(ctx, rv_v(0x17u, 1u, 0u, cd.inv ? 31u : 0u, 3u, vd));
            emit32(ctx, rv_v(0x17u, 0u, vd, cd.inv ? 0u : 31u, 3u, vd));
            return true;
        }

        case MI_VEC_CVT: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            switch (ck) {
                case PIR_VCVT_NONE:
                    return true;
                case PIR_VCVT_SEXT_B2H:
                case PIR_VCVT_SEXT_H2W:
                case PIR_VCVT_SEXT_W2D:
                case PIR_VCVT_ZEXT_B2H:
                case PIR_VCVT_ZEXT_H2W:
                case PIR_VCVT_ZEXT_W2D: {
                    bool is_s = (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_SEXT_W2D);
                    uint32_t sew = (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_ZEXT_B2H) ? 16u
                                 : (ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_ZEXT_H2W) ? 32u : 64u;
                    bool is_m2 = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
                    uint8_t lmul = is_m2 ? RV64_LMUL_M2 : RV64_LMUL_M1;
                    uint32_t src_v = vs;
                    if (vd == vs || (is_m2 && vd + 1u == vs)) {
                        uint32_t tmp = (0u != vd && (!is_m2 || 0u != vd + 1u) && 0u != vs) ? 0u : 30u;
                        emit32(ctx, rv_vmv1r(tmp, vs));
                        src_v = tmp;
                    }
                    enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                    uint32_t vs1_enc = (ins->aux_width == 4u) ? (is_s ? 5u : 4u)
                                     : (ins->aux_width == 8u) ? (is_s ? 3u : 2u)
                                                              : (is_s ? 7u : 6u);
                    emit32(ctx, rv_v(0x12u, 1u, src_v, vs1_enc, 2u, vd)); /* vsext/vzext.vf{2,4,8} */
                    return true;
                }
                case PIR_VCVT_TRUNC_H2B:
                case PIR_VCVT_TRUNC_W2H:
                case PIR_VCVT_TRUNC_D2W: {
                    uint32_t sew = (ck == PIR_VCVT_TRUNC_H2B) ? 8u
                                 : (ck == PIR_VCVT_TRUNC_W2H) ? 16u : 32u;
                    bool is_m2_src = (mf && mf->target &&
                                      mf->target->caps.max_simd_bits == 128u &&
                                      vl * (sew / 8u) == 16u);
                    uint8_t lmul = is_m2_src ? RV64_LMUL_M1 : RV64_LMUL_MF2;
                    enc_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                    if (is_m2_src && vd == vs + 1u) {
                        /* RVV 1.0 §5.2: narrowing EMUL_dest(m1) < EMUL_src(m2) forbids vd
                         * overlapping the upper register (vs+1) of vs2 (vd == vs is legal). */
                        uint32_t tmp = (vs != 30u) ? 30u : 0u;
                        emit32(ctx, rv_v(0x2Cu, 1u, vs, 0u, 3u, tmp)); /* vnsrl.wi tmp, vs, 0 */
                        emit32(ctx, rv_vmv1r(vd, tmp));
                    } else {
                        emit32(ctx, rv_v(0x2Cu, 1u, vs, 0u, 3u, vd)); /* vnsrl.wi vd, vs, 0 */
                    }
                    return true;
                }
                case PIR_VCVT_SITOFP_W2S:
                case PIR_VCVT_UITOFP_W2S:
                case PIR_VCVT_SITOFP_D2D:
                case PIR_VCVT_UITOFP_D2D: {
                    bool is_s = (ck == PIR_VCVT_SITOFP_W2S || ck == PIR_VCVT_SITOFP_D2D);
                    uint32_t sew = (ck == PIR_VCVT_SITOFP_W2S || ck == PIR_VCVT_UITOFP_W2S) ? 32u : 64u;
                    enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                    emit32(ctx, rv_v(0x12u, 1u, vs, is_s ? 3u : 2u, 1u, vd)); /* vfcvt.f.x.v / vfcvt.f.xu.v */
                    return true;
                }
                case PIR_VCVT_FPTOSI_S2W:
                case PIR_VCVT_FPTOUI_S2W:
                case PIR_VCVT_FPTOSI_D2D:
                case PIR_VCVT_FPTOUI_D2D: {
                    bool is_s = (ck == PIR_VCVT_FPTOSI_S2W || ck == PIR_VCVT_FPTOSI_D2D);
                    uint32_t sew = (ck == PIR_VCVT_FPTOSI_S2W || ck == PIR_VCVT_FPTOUI_S2W) ? 32u : 64u;
                    enc_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                    emit32(ctx, rv_v(0x12u, 1u, vs, is_s ? 7u : 6u, 1u, vd)); /* vfcvt.rtz.x.f.v / xu.f.v */
                    return true;
                }
                case PIR_VCVT_FPEXT_S2D: {
                    uint32_t src_v = vs;
                    if (vd == vs) {
                        uint32_t tmp = (0u != vs) ? 0u : 30u;
                        emit32(ctx, rv_vmv1r(tmp, vs));
                        src_v = tmp;
                    }
                    enc_vsetvl(ctx, vl, 32u, RV64_LMUL_MF2, false, MREG_NONE);
                    emit32(ctx, rv_v(0x12u, 1u, src_v, 12u, 1u, vd)); /* vfwcvt.f.f.v */
                    return true;
                }
                case PIR_VCVT_FPTRUNC_D2S:
                    enc_vsetvl(ctx, vl, 32u, RV64_LMUL_MF2, false, MREG_NONE);
                    emit32(ctx, rv_v(0x12u, 1u, vs, 20u, 1u, vd)); /* vfncvt.f.f.w */
                    return true;
            }
            return true;
        }

        case MI_VEC_FROM_GP: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lo = rnum(ins->ops[1].u.preg);
            if (ins->op_count < 3u || ins->width == 8u) {
                enc_vsetvl(ctx, 1u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                emit32(ctx, rv_v(0x10u, 1u, 0u, lo, 6u, vd)); /* vmv.s.x vd, lo */
            } else {
                uint32_t hi = rnum(ins->ops[2].u.preg);
                enc_vsetvl(ctx, 2u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                emit32(ctx, rv_v(0x17u, 1u, 0u, lo, 4u, vd)); /* vmv.v.x vd, lo */
                emit32(ctx, rv_v(0x0Fu, 1u, vd, hi, 6u, vd)); /* vslide1down.vx vd, vd, hi */
            }
            return true;
        }

        case MI_VEC_TO_GP: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t vs  = rv64_vnum(ins->ops[1].u.preg);
            int64_t word = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
            if (word == 0) {
                enc_vsetvl(ctx, 1u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                emit32(ctx, rv_v(0x10u, 1u, vs, 0u, 2u, dst)); /* vmv.x.s dst, vs */
            } else {
                enc_vsetvl(ctx, 2u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                emit32(ctx, rv_v(0x0Fu, 1u, vs, 1u, 3u, 0u)); /* vslidedown.vi v0, vs, 1 */
                emit32(ctx, rv_v(0x10u, 1u, 0u, 0u, 2u, dst));/* vmv.x.s dst, v0 */
            }
            return true;
        }

        case MI_VEC_ABI_COPY: {
            uint32_t vr  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t abi = ins->aux_id & 31u;
            uint32_t vd  = (ins->aux_width == 0u) ? vr : abi;
            uint32_t vs  = (ins->aux_width == 0u) ? abi : vr;
            if (vd != vs) {
                emit32(ctx, rv_vmv1r(vd, vs));
            }
            return true;
        }

        default:
            return false;
    }
}

static void rv64_vstate_step_inst_ex(const MFunc *mf, const MInst *ins, Rv64VState *st) {
    switch ((unsigned)ins->op) {
        case MI_VEC_FMA:
        case MI_VEC_ADD:  case MI_VEC_SUB:  case MI_VEC_MUL:  case MI_VEC_NEG:
        case MI_VEC_SHL:  case MI_VEC_SHR:  case MI_VEC_SAR:
        case MI_VEC_FADD: case MI_VEC_FSUB: case MI_VEC_FMUL: case MI_VEC_FDIV: {
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            return;
        }
        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR: {
            bool is_m2 = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            if (rv64_vec_op_is_imm(ins) || rv64_vec_op_is_vx(ins)) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                (void)rv64_vstate_need_emit(st, vl, sew, is_m2 ? RV64_LMUL_M2 : RV64_LMUL_M1, false);
            } else if (is_m2) {
                (void)rv64_vstate_need_emit(st, 8u, 32u, RV64_LMUL_M2, false);
            } else {
                uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
                (void)rv64_vstate_need_emit(st, nb, 8u, RV64_LMUL_M1, false);
            }
            return;
        }
        case MI_VEC_SELECT:
            if (ins->aux_id >= 1u && ins->aux_id <= 5u) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
                uint32_t sew = eb * 8u;
                uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2
                             : (eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
                (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            } else {
                rv64_vstate_reset(st);
            }
            return;
        case MI_VEC_CVT: {
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            if (ck == PIR_VCVT_TRUNC_H2B || ck == PIR_VCVT_TRUNC_W2H || ck == PIR_VCVT_TRUNC_D2W) {
                uint32_t sew = (ck == PIR_VCVT_TRUNC_H2B) ? 8u
                             : (ck == PIR_VCVT_TRUNC_W2H) ? 16u : 32u;
                bool is_m2_src = (mf && mf->target &&
                                  mf->target->caps.max_simd_bits == 128u &&
                                  vl * (sew / 8u) == 16u);
                (void)rv64_vstate_need_emit(st, vl, sew, is_m2_src ? RV64_LMUL_M1 : RV64_LMUL_MF2, false);
                return;
            }
            if (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_SEXT_W2D ||
                ck == PIR_VCVT_ZEXT_B2H || ck == PIR_VCVT_ZEXT_H2W || ck == PIR_VCVT_ZEXT_W2D) {
                uint32_t sew = (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_ZEXT_B2H) ? 16u
                             : (ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_ZEXT_H2W) ? 32u : 64u;
                uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
                (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
                return;
            }
            rv64_vstate_step_inst(mf, ins, st);
            return;
        }
        default:
            rv64_vstate_step_inst(mf, ins, st);
            return;
    }
}

static Rv64VState *rv64_vstate_compute_entry_ex(const MFunc *mf, const uint32_t *blk_redir) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return NULL;
    Rv64VState *in_st      = (Rv64VState *)calloc(nb, sizeof(Rv64VState));
    Rv64VState *out_st     = (Rv64VState *)calloc(nb, sizeof(Rv64VState));
    uint8_t    *in_init    = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t    *pinned_bot = (uint8_t *)calloc(nb, sizeof(uint8_t));
    if (!in_st || !out_st || !in_init || !pinned_bot) abort();

    pinned_bot[0] = 1u;
    in_init[0]    = 1u;
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        if (jt->default_blk < nb) {
            uint32_t db = blk_redir ? blk_redir[jt->default_blk] : jt->default_blk;
            if (db < nb) { pinned_bot[db] = 1u; in_init[db] = 1u; }
        }
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = jt->targets[e];
            if (tb < nb) {
                if (blk_redir) tb = blk_redir[tb];
                if (tb < nb) { pinned_bot[tb] = 1u; in_init[tb] = 1u; }
            }
        }
    }

    for (uint32_t iter = 0u; iter < nb * 2u + 4u; ++iter) {
        bool changed = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!in_init[b]) continue;
            Rv64VState st = in_st[b];
            const MBlock *blk = &mf->blocks.data[b];
            bool fallthrough = true;
            uint32_t succs[4];
            uint32_t nsucc = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                rv64_vstate_step_inst_ex(mf, ins, &st);
                if (ins->op == MI_RV32_J) {
                    uint32_t tb = ins->ops[0].u.block_id;
                    if (blk_redir && tb < nb) tb = blk_redir[tb];
                    if (tb < nb && nsucc < 4u) succs[nsucc++] = tb;
                    fallthrough = false;
                } else if (ins->op == MI_RV32_BCC) {
                    uint32_t tb = ins->ops[3].u.block_id;
                    if (blk_redir && tb < nb) tb = blk_redir[tb];
                    if (tb < nb && nsucc < 4u) succs[nsucc++] = tb;
                } else if (ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
                           ins->op == MI_RV32_SWITCH_TBL) {
                    fallthrough = false;
                }
            }
            if (fallthrough && b + 1u < nb && nsucc < 4u) {
                uint32_t fb = blk_redir ? blk_redir[b + 1u] : (b + 1u);
                if (fb < nb) succs[nsucc++] = fb;
            }
            out_st[b] = st;
            for (uint32_t s = 0u; s < nsucc; ++s) {
                uint32_t tb = succs[s];
                if (pinned_bot[tb]) continue;
                if (!in_init[tb]) {
                    in_init[tb] = 1u;
                    in_st[tb]   = st;
                    changed     = true;
                } else if (in_st[tb].valid) {
                    if (!rv64_vstate_eq(&in_st[tb], &st)) {
                        rv64_vstate_reset(&in_st[tb]);
                        changed = true;
                    }
                }
            }
        }
        if (!changed) break;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        if (!in_init[b] || pinned_bot[b]) rv64_vstate_reset(&in_st[b]);
    }
    free(out_st);
    free(in_init);
    free(pinned_bot);
    return in_st;
}

static bool rv64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Rv64EncCtx *ctx = (Rv64EncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;

    ctx->cur_sec    = pir_obj_begin_func_section(obj, fn, false, 4u);
    ctx->cur_fn_idx = mf->fn_index;
    pir_obj_fixup_clear(&ctx->fixups);

    uint64_t *blk_est_word = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_est_word) abort();
    uint64_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        blk_est_word[b] = total_words;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += rv64_max_inst_words(&blk->insts.data[j]);
        }
    }
    blk_est_word[mf->blocks.len] = total_words;
    ctx->blk_est_word      = blk_est_word;
    ctx->nblocks           = mf->blocks.len;
    ctx->cur_blk           = 0u;
    ctx->need_branch_relax = false;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir = blk_redir;

    bool has_vec = mf->has_vec;
    for (uint32_t b = 0u; !has_vec && b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (rv64_inst_is_vec(&blk->insts.data[j])) { has_vec = true; break; }
        }
    }
    Rv64VState *blk_in_vstate = has_vec ? rv64_vstate_compute_entry_ex(mf, blk_redir) : NULL;
    ctx->blk_in_vstate = blk_in_vstate;

    uint64_t fn_start = cur_pos(ctx);
    PirObjSecSnap snap = pir_obj_snap_take(obj, ctx->cur_sec);
    uint32_t local_seq_snap = ctx->local_seq;

    uint32_t fn_sym = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec,
                                         fn_start, 0u, pir_obj_bind_from_linkage(fn->linkage), PIR_SYM_FUNC);
    /* Private non-preemptible local anchor for cross-section .rodata jump-table relocs. */
    uint32_t fn_anchor_sym = fn_sym;
    if (mf->jtables.len > 0u) {
        char anchor_name[64];
        snprintf(anchor_name, sizeof(anchor_name), ".Lfn_base_%u", mf->fn_index);
        fn_anchor_sym = pir_obj_define_sym(obj, anchor_name, true, ctx->cur_sec,
                                           fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
    }

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();
    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)malloc((size_t)ctx->jt_count * sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();

    bool ok = true;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            pir_obj_snap_restore(obj, &snap);
            ctx->local_seq         = local_seq_snap;
            ctx->need_branch_relax = true;
        }
        for (uint32_t j = 0u; j < ctx->jt_count; ++j) ctx->jt_syms[j] = UINT32_MAX;
        pir_obj_fixup_clear(&ctx->fixups);
        ok = true;

        for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
            if (blk_skip && blk_skip[b]) continue;
            ctx->cur_blk = b;
            if (ctx->blk_in_vstate && b < ctx->nblocks) {
                ctx->vstate = ctx->blk_in_vstate[b];
            } else {
                rv64_vstate_reset(&ctx->vstate);
            }
            blk_off[b] = cur_pos(ctx);
            uint32_t nl = next_live ? next_live[b] : mf->blocks.len;
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (j + 1u == blk->insts.len && ins->op == MI_RV32_J &&
                    redir_blk(ctx, ins->ops[0].u.block_id) == nl) {
                    continue;
                }
                ok = encode_inst(ctx, mf, ins);
            }
        }

        /* Resolve intra-function branch fixups and .rodata jump-table relocations */
        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
            const PirObjFixup *fx = &ctx->fixups.data[fi];
            uint64_t dst = blk_off[fx->target];
            switch ((Rv64FixKind)fx->kind) {
                case RV64_FIX_B12: {
                    int64_t delta64 = (int64_t)dst - (int64_t)fx->pos;
                    if ((delta64 & 1) != 0 || delta64 < -4096 || delta64 > 4094) {
                        if (!ctx->need_branch_relax && attempt == 0) {
                            need_retry = true;
                            break;
                        }
                        fprintf(stderr,
                                "error: rv64 branch fixup out of range (%" PRId64 ") in '%s'\n",
                                delta64, fn->name);
                        ok = false;
                        break;
                    }
                    rv_patch_b12(obj, fx->sec_idx, fx->pos, (int32_t)delta64);
                    break;
                }
                case RV64_FIX_J20: {
                    int64_t delta64 = (int64_t)dst - (int64_t)fx->pos;
                    if ((delta64 & 1) != 0 || delta64 < -1048576 || delta64 > 1048574) {
                        fprintf(stderr,
                                "error: rv64 jump fixup out of range (%" PRId64 ") in '%s'\n",
                                delta64, fn->name);
                        ok = false;
                        break;
                    }
                    pir_obj_patch_u32_le(obj, fx->sec_idx, fx->pos,
                                         rv_j((int32_t)delta64, 0u));
                    break;
                }
                case RV64_FIX_JT_ENTRY_REL32: {
                    /* Emit cross-section REL32: (fn_anchor_sym + (dst - fn_start)) - jt_sym */
                    int64_t add = (int64_t)(dst - fn_start);
                    pir_obj_add_reloc_sub(obj, fx->sec_idx, fx->pos,
                                          fn_anchor_sym, (uint32_t)fx->aux, PIR_REL_REL32, add);
                    break;
                }
            }
            if (need_retry) break;
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(obj, fn_sym, cur_pos(ctx) - fn_start);

    pir_obj_fixup_free(&ctx->fixups);
    free(ctx->jt_syms);
    ctx->jt_syms  = NULL;
    ctx->jt_count = 0u;
    free(blk_off);
    ctx->blk_in_vstate = NULL;
    free(blk_in_vstate);
    ctx->blk_redir    = NULL;
    ctx->blk_est_word = NULL;
    free(blk_est_word);
    free(next_live);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

void pir_rv64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Rv64EncCtx *ctx = (Rv64EncCtx *)calloc(1u, sizeof(Rv64EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, rv64_obj_emit_function);
}
