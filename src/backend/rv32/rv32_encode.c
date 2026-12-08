/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 32-bit (RV32IMAFD / ILP32D) Direct ELF32 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R_RISCV_CALL_PLT     19u
#define R_RISCV_GOT_HI20     20u
#define R_RISCV_PCREL_HI20   23u
#define R_RISCV_PCREL_LO12_I 24u
#define R_RISCV_TPREL_HI20   29u
#define R_RISCV_TPREL_LO12_I 30u
#define R_RISCV_TPREL_ADD    32u

typedef enum {
    RV32_FIX_B12 = 0,
    RV32_FIX_J20,
    RV32_FIX_JT_ENTRY,
} Rv32FixKind;

typedef struct {
    Rv32FixKind kind;
    uint64_t    pos;
    uint32_t    target_b;
    uint64_t    jt_base;
} Rv32Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    const uint64_t      *blk_est_word;
    uint32_t             nblocks;
    uint32_t             cur_blk;
    bool                 need_branch_relax;
    uint32_t             local_seq;
    Rv32Fixup           *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
} Rv32EncCtx;

static uint32_t rnum(MPReg r) { return rv32_reg_num(r) & 31u; }
static uint32_t redir_blk(const Rv32EncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const Rv32EncCtx *ctx) { return ctx->obj->secs[ctx->cur_sec].len; }
static void emit32(Rv32EncCtx *ctx, uint32_t w) { pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, w); }

static void add_fixup(Rv32EncCtx *ctx, Rv32FixKind k, uint64_t pos, uint32_t target_b, uint64_t jt_base) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Rv32Fixup *nf = (Rv32Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Rv32Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Rv32Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->jt_base  = jt_base;
}

static uint32_t rv_r(uint32_t f7, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (f7 << 25u) | (rs2 << 20u) | (rs1 << 15u) | (f3 << 12u) | (rd << 7u) | op;
}
static uint32_t rv_i(int32_t imm12, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (((uint32_t)imm12 & 0xFFFu) << 20u) | (rs1 << 15u) | (f3 << 12u) | (rd << 7u) | op;
}
static uint32_t rv_s(int32_t imm12, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t op) {
    uint32_t u = (uint32_t)imm12 & 0xFFFu;
    return ((u >> 5u) << 25u) | (rs2 << 20u) | (rs1 << 15u) | (f3 << 12u) | ((u & 0x1Fu) << 7u) | op;
}
static uint32_t rv_b(int32_t imm13, uint32_t rs2, uint32_t rs1, uint32_t f3) {
    uint32_t u = (uint32_t)imm13;
    return (((u >> 12u) & 1u) << 31u)
         | (((u >> 5u) & 0x3Fu) << 25u)
         | (rs2 << 20u) | (rs1 << 15u) | (f3 << 12u)
         | (((u >> 1u) & 0xFu) << 8u)
         | (((u >> 11u) & 1u) << 7u)
         | 0x63u;
}
static uint32_t rv_u(uint32_t imm20, uint32_t rd, uint32_t op) {
    return (imm20 << 12u) | (rd << 7u) | op;
}
static uint32_t rv_j(int32_t imm21, uint32_t rd) {
    uint32_t u = (uint32_t)imm21;
    return (((u >> 20u) & 1u) << 31u)
         | (((u >> 1u) & 0x3FFu) << 21u)
         | (((u >> 11u) & 1u) << 20u)
         | (((u >> 12u) & 0xFFu) << 12u)
         | (rd << 7u) | 0x6Fu;
}
static uint32_t rv_amo(uint32_t f5, uint32_t aq, uint32_t rl, uint32_t rs2,
                       uint32_t rs1, uint32_t f3, uint32_t rd) {
    return (f5 << 27u) | (aq << 26u) | (rl << 25u) | (rs2 << 20u)
         | (rs1 << 15u) | (f3 << 12u) | (rd << 7u) | 0x2Fu;
}

static void enc_li32(Rv32EncCtx *ctx, uint32_t rd, int64_t val) {
    int32_t v = (int32_t)val;
    if (v >= -2048 && v <= 2047) {
        emit32(ctx, rv_i(v, 0u, 0u, rd, 0x13u));
        return;
    }
    int32_t lo = v & 0xFFF;
    if (lo >= 2048) lo -= 4096;
    uint32_t hi20 = ((uint32_t)v - (uint32_t)lo) >> 12u;
    emit32(ctx, rv_u(hi20, rd, 0x37u));
    if (lo != 0) emit32(ctx, rv_i(lo, rd, 0u, rd, 0x13u));
}

static uint32_t make_pcrel_anchor(Rv32EncCtx *ctx, uint64_t pos) {
    char lbl[64];
    snprintf(lbl, sizeof(lbl), ".Lpcrel_%u_%u", ctx->cur_fn_idx, ctx->local_seq++);
    return pir_obj_define_sym(ctx->obj, lbl, true, ctx->cur_sec, pos, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
}

static void enc_mask_subword(Rv32EncCtx *ctx, uint32_t dst, uint32_t src, uint32_t wmask) {
    if (wmask == 0xFFu) {
        emit32(ctx, rv_i(255, src, 7u, dst, 0x13u));
    } else {
        emit32(ctx, rv_i(16, src, 1u, dst, 0x13u));
        emit32(ctx, rv_i(16, dst, 5u, dst, 0x13u));
    }
}

static void enc_bcc_info(MCond c, uint32_t *out_f3, bool *out_swap) {
    *out_swap = false;
    switch ((unsigned)c) {
        case MCOND_EQ: *out_f3 = 0u; break;
        case MCOND_NE: *out_f3 = 1u; break;
        case MCOND_LT: *out_f3 = 4u; break;
        case MCOND_GE: *out_f3 = 5u; break;
        case MCOND_GT: *out_f3 = 4u; *out_swap = true; break;
        case MCOND_LE: *out_f3 = 5u; *out_swap = true; break;
        case MCOND_CC: *out_f3 = 6u; break;
        case MCOND_CS: *out_f3 = 7u; break;
        case MCOND_HI: *out_f3 = 6u; *out_swap = true; break;
        case MCOND_LS: *out_f3 = 7u; *out_swap = true; break;
        default:       *out_f3 = 0u; break;
    }
}

static bool rv32_enc_branch_needs_relax(const Rv32EncCtx *ctx, uint32_t tgt_blk) {
    if (ctx->need_branch_relax || !ctx->blk_est_word ||
        ctx->cur_blk >= ctx->nblocks || tgt_blk >= ctx->nblocks) {
        return true;
    }
    uint64_t dist = (tgt_blk > ctx->cur_blk)
        ? (ctx->blk_est_word[tgt_blk] - ctx->blk_est_word[ctx->cur_blk])
        : (ctx->blk_est_word[ctx->cur_blk + 1u] - ctx->blk_est_word[tgt_blk]);
    return dist > 750u;
}

static void enc_bcc_block(Rv32EncCtx *ctx, uint32_t rs1, uint32_t rs2, MCond cc, uint32_t tgt_blk) {
    uint32_t f3 = 0u;
    bool swap = false;
    if (!rv32_enc_branch_needs_relax(ctx, tgt_blk)) {
        enc_bcc_info(cc, &f3, &swap);
        uint32_t a = swap ? rs2 : rs1;
        uint32_t b = swap ? rs1 : rs2;
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, rv_b(0, b, a, f3));
        add_fixup(ctx, RV32_FIX_B12, pos, tgt_blk, 0u);
    } else {
        enc_bcc_info(pir_asm_invert_cond(cc), &f3, &swap);
        uint32_t a = swap ? rs2 : rs1;
        uint32_t b = swap ? rs1 : rs2;
        emit32(ctx, rv_b(8, b, a, f3));
        uint64_t jpos = cur_pos(ctx);
        emit32(ctx, rv_j(0, 0u));
        add_fixup(ctx, RV32_FIX_J20, jpos, tgt_blk, 0u);
    }
}

static bool encode_inst(Rv32EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_RV32_LI:
            enc_li32(ctx, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, rv_i(0, s, 0u, d, 0x13u));
            return true;
        }

        case MI_RV32_MOV_SP: {
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) emit32(ctx, rv_i(0, 2u, 0u, r, 0x13u));
            else                   emit32(ctx, rv_i(0, r, 0u, 2u, 0x13u));
            return true;
        }

        case MI_RV32_SYM_ADDR: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            bool use_got = ins->ops[1].u.sym.use_got && pir_os_is_elf_unix(target->os);
            uint64_t ap = cur_pos(ctx);
            uint32_t anc = make_pcrel_anchor(ctx, ap);
            emit32(ctx, rv_u(0u, d, 0x17u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, ap, sym,
                                  use_got ? R_RISCV_GOT_HI20 : R_RISCV_PCREL_HI20, 0);
            uint64_t lp2 = cur_pos(ctx);
            if (use_got) emit32(ctx, rv_i(0, d, 2u, d, 0x03u)); /* lw d, 0(d) */
            else         emit32(ctx, rv_i(0, d, 0u, d, 0x13u)); /* addi d, d, 0 */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
            return true;
        }

        case MI_RV32_TLS_ADDR: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, rv_u(0u, d, 0x37u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_RISCV_TPREL_HI20, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, rv_r(0u, 4u, d, 0u, d, 0x33u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_RISCV_TPREL_ADD, 0);
            uint64_t p2 = cur_pos(ctx);
            emit32(ctx, rv_i(0, d, 0u, d, 0x13u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p2, sym, R_RISCV_TPREL_LO12_I, 0);
            return true;
        }

        case MI_RV32_LD: {
            uint32_t f3 = (ins->width == 1u) ? (ins->is_signed ? 0u : 4u)
                        : (ins->width == 2u) ? (ins->is_signed ? 1u : 5u) : 2u;
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg),
                             f3, rnum(ins->ops[0].u.preg), 0x03u));
            return true;
        }

        case MI_RV32_ST: {
            uint32_t f3 = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u : 2u;
            emit32(ctx, rv_s((int32_t)ins->ops[2].u.imm, rnum(ins->ops[0].u.preg),
                             rnum(ins->ops[1].u.preg), f3, 0x23u));
            return true;
        }

        case MI_RV32_FLD:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg),
                             (ins->width == 4u) ? 2u : 3u, rnum(ins->ops[0].u.preg), 0x07u));
            return true;

        case MI_RV32_FST:
            emit32(ctx, rv_s((int32_t)ins->ops[2].u.imm, rnum(ins->ops[0].u.preg),
                             rnum(ins->ops[1].u.preg), (ins->width == 4u) ? 2u : 3u, 0x27u));
            return true;

        case MI_RV32_ADD:   emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_SUB:   emit32(ctx, rv_r(0x20u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_MUL:   emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_MULH:  emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 1u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_MULHU: emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_DIV:   emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 4u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_DIVU:  emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_REM:   emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 6u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_REMU:  emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_AND:   emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_OR:    emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 6u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_XOR:   emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 4u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_SLL:   emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 1u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_SRL:   emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_SRA:   emit32(ctx, rv_r(0x20u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_SLT:   emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 2u, rnum(ins->ops[0].u.preg), 0x33u)); return true;
        case MI_RV32_SLTU:  emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x33u)); return true;

        case MI_RV32_ADDI:  emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_ANDI:  emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_ORI:   emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 6u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_XORI:  emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 4u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_SLLI:  emit32(ctx, rv_i((int32_t)(ins->ops[2].u.imm & 31), rnum(ins->ops[1].u.preg), 1u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_SRLI:  emit32(ctx, rv_i((int32_t)(ins->ops[2].u.imm & 31), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_SRAI:  emit32(ctx, rv_i((int32_t)(0x400 | (ins->ops[2].u.imm & 31)), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_SLTI:  emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 2u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_SLTIU: emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_SEQZ:  emit32(ctx, rv_i(1, rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x13u)); return true;
        case MI_RV32_SNEZ:  emit32(ctx, rv_r(0x00u, rnum(ins->ops[1].u.preg), 0u, 3u, rnum(ins->ops[0].u.preg), 0x33u)); return true;

        case MI_RV32_FENCE:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_ACQUIRE: emit32(ctx, 0x0230000Fu); break;
                case PIR_ORDER_RELEASE: emit32(ctx, 0x0310000Fu); break;
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED: break;
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST: emit32(ctx, 0x0330000Fu); break;
            }
            return true;

        case MI_RV32_ATOMIC_RMW: {
            uint32_t rd  = rnum(ins->ops[0].u.preg);
            uint32_t ptr = rnum(ins->ops[1].u.preg);
            uint32_t val = rnum(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            /* t4=29, t5=30, t6=31 */
            if (ins->width == 4u) {
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, rv_amo(0x02u, 1u, 1u, 0u, ptr, 2u, rd));
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, rv_r(0x00u, val, rd, 0u, 30u, 0x33u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, rv_r(0x20u, val, rd, 0u, 30u, 0x33u)); break;
                    case PIR_RMW_AND:  emit32(ctx, rv_r(0x00u, val, rd, 7u, 30u, 0x33u)); break;
                    case PIR_RMW_OR:   emit32(ctx, rv_r(0x00u, val, rd, 6u, 30u, 0x33u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, rv_r(0x00u, val, rd, 4u, 30u, 0x33u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, rv_i(0, val, 0u, 30u, 0x13u)); break;
                    default: break;
                }
                emit32(ctx, rv_amo(0x03u, 1u, 1u, 30u, ptr, 2u, 31u));
                emit32(ctx, rv_b((int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx)), 0u, 31u, 1u));
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, rv_i(-4, ptr, 7u, 30u, 0x13u));
                emit32(ctx, rv_i(3, ptr, 7u, 31u, 0x13u));
                emit32(ctx, rv_i(3, 31u, 1u, 31u, 0x13u));
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, rv_amo(0x02u, 1u, 1u, 0u, 30u, 2u, rd));
                emit32(ctx, rv_r(0x00u, 31u, rd, 5u, 29u, 0x33u));
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, rv_r(0x00u, val, 29u, 0u, 29u, 0x33u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, rv_r(0x20u, val, 29u, 0u, 29u, 0x33u)); break;
                    case PIR_RMW_AND:  emit32(ctx, rv_r(0x00u, val, 29u, 7u, 29u, 0x33u)); break;
                    case PIR_RMW_OR:   emit32(ctx, rv_r(0x00u, val, 29u, 6u, 29u, 0x33u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, rv_r(0x00u, val, 29u, 4u, 29u, 0x33u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, rv_i(0, val, 0u, 29u, 0x13u)); break;
                    default: break;
                }
                enc_mask_subword(ctx, 29u, 29u, wmask);
                emit32(ctx, rv_r(0x00u, 31u, 29u, 1u, 29u, 0x33u));
                emit32(ctx, rv_r(0x00u, rd, 29u, 4u, 29u, 0x33u));
                emit32(ctx, rv_r(0x00u, 31u, 29u, 5u, 29u, 0x33u));
                enc_mask_subword(ctx, 29u, 29u, wmask);
                emit32(ctx, rv_r(0x00u, 31u, 29u, 1u, 29u, 0x33u));
                emit32(ctx, rv_r(0x00u, rd, 29u, 4u, 29u, 0x33u));
                emit32(ctx, rv_amo(0x03u, 1u, 1u, 29u, 30u, 2u, 29u));
                emit32(ctx, rv_b((int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx)), 0u, 29u, 1u));
                emit32(ctx, rv_r(0x00u, 31u, rd, 5u, rd, 0x33u));
                enc_mask_subword(ctx, rd, rd, wmask);
            }
            return true;
        }

        case MI_RV32_ATOMIC_CAS: {
            uint32_t r_old = rnum(ins->ops[0].u.preg);
            uint32_t r_ok  = rnum(ins->ops[1].u.preg);
            uint32_t ptr   = rnum(ins->ops[2].u.preg);
            uint32_t exp   = rnum(ins->ops[3].u.preg);
            uint32_t des   = rnum(ins->ops[4].u.preg);
            if (ins->width == 4u) {
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, rv_amo(0x02u, 1u, 1u, 0u, ptr, 2u, r_old));
                uint64_t bne_pos = cur_pos(ctx);
                emit32(ctx, rv_b(0, exp, r_old, 1u));
                emit32(ctx, rv_amo(0x03u, 1u, 1u, des, ptr, 2u, 30u));
                emit32(ctx, rv_b((int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx)), 0u, 30u, 1u));
                emit32(ctx, rv_i(1, 0u, 0u, r_ok, 0x13u));
                emit32(ctx, rv_j(8, 0u));
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_pos,
                                     rv_b((int32_t)((int64_t)fail_pos - (int64_t)bne_pos), exp, r_old, 1u));
                emit32(ctx, rv_i(0, 0u, 0u, r_ok, 0x13u));
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, rv_i(-4, ptr, 7u, 30u, 0x13u));
                emit32(ctx, rv_i(3, ptr, 7u, 31u, 0x13u));
                emit32(ctx, rv_i(3, 31u, 1u, 31u, 0x13u));
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, rv_amo(0x02u, 1u, 1u, 0u, 30u, 2u, r_old));
                emit32(ctx, rv_r(0x00u, 31u, r_old, 5u, 29u, 0x33u));
                enc_mask_subword(ctx, 29u, 29u, wmask);
                enc_mask_subword(ctx, r_ok, exp, wmask);
                uint64_t bne_pos = cur_pos(ctx);
                emit32(ctx, rv_b(0, r_ok, 29u, 1u));
                emit32(ctx, rv_r(0x00u, des, 29u, 4u, 29u, 0x33u));
                enc_mask_subword(ctx, 29u, 29u, wmask);
                emit32(ctx, rv_r(0x00u, 31u, 29u, 1u, 29u, 0x33u));
                emit32(ctx, rv_r(0x00u, r_old, 29u, 4u, 29u, 0x33u));
                emit32(ctx, rv_amo(0x03u, 1u, 1u, 29u, 30u, 2u, 29u));
                emit32(ctx, rv_b((int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx)), 0u, 29u, 1u));
                emit32(ctx, rv_r(0x00u, 31u, r_old, 5u, r_old, 0x33u));
                enc_mask_subword(ctx, r_old, r_old, wmask);
                emit32(ctx, rv_i(1, 0u, 0u, r_ok, 0x13u));
                emit32(ctx, rv_j(12, 0u));
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_pos,
                                     rv_b((int32_t)((int64_t)fail_pos - (int64_t)bne_pos), r_ok, 29u, 1u));
                emit32(ctx, rv_i(0, 29u, 0u, r_old, 0x13u));
                emit32(ctx, rv_i(0, 0u, 0u, r_ok, 0x13u));
            }
            return true;
        }

        case MI_RV32_FMV_RR: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, rv_r(0x10u | ((ins->width == 4u) ? 0u : 1u), s, s, 0u, d, 0x53u));
            return true;
        }
        case MI_RV32_FMV_W_X:
            emit32(ctx, rv_r(0x78u, 0u, rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FMV_X_W:
            emit32(ctx, rv_r(0x70u, 0u, rnum(ins->ops[1].u.preg), 0u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;

        case MI_RV32_LOAD_IMM_F64: {
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint32_t fd = rnum(ins->ops[0].u.preg);
            if (bits == 0u) {
                emit32(ctx, rv_r(0x69u, 0u, 0u, 7u, fd, 0x53u)); /* fcvt.d.w fd, zero */
            } else {
                uint32_t ro = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
                pir_obj_sec_align(ctx->obj, ro, 8u);
                uint64_t co = ctx->obj->secs[ro].len;
                char cn[64];
                snprintf(cn, sizeof(cn), ".LFC_%u_%u", ctx->cur_fn_idx, ctx->local_seq++);
                uint32_t csym = pir_obj_define_sym(ctx->obj, cn, true, ro, co, 8u, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                pir_obj_emit_u64_le(ctx->obj, ro, bits);
                uint64_t ap = cur_pos(ctx);
                uint32_t anc = make_pcrel_anchor(ctx, ap);
                emit32(ctx, rv_u(0u, 30u, 0x17u)); /* auipc t5, %pcrel_hi(csym) */
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, ap, csym, R_RISCV_PCREL_HI20, 0);
                uint64_t lp2 = cur_pos(ctx);
                emit32(ctx, rv_i(0, 30u, 3u, fd, 0x07u)); /* fld fd, %pcrel_lo(anc)(t5) */
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
            }
            return true;
        }

        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL: case MI_RV32_FDIV: {
            uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
            uint32_t f7 = (ins->op == MI_RV32_FADD) ? 0x00u
                        : (ins->op == MI_RV32_FSUB) ? 0x04u
                        : (ins->op == MI_RV32_FMUL) ? 0x08u : 0x0Cu;
            emit32(ctx, rv_r(f7 | fmt, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        }

        case MI_RV32_FNEG: case MI_RV32_FABS: case MI_RV32_FSQRT: {
            uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (ins->op == MI_RV32_FSQRT) {
                emit32(ctx, rv_r(0x2Cu | fmt, 0u, s, 7u, d, 0x53u));
            } else {
                emit32(ctx, rv_r(0x10u | fmt, s, s, (ins->op == MI_RV32_FNEG) ? 1u : 2u, d, 0x53u));
            }
            return true;
        }

        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE: {
            uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
            uint32_t f3 = (ins->op == MI_RV32_FEQ) ? 2u : (ins->op == MI_RV32_FLT) ? 1u : 0u;
            emit32(ctx, rv_r(0x50u | fmt, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), f3, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        }

        case MI_RV32_FCVT_S_D:
            emit32(ctx, rv_r(0x20u, 1u, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FCVT_D_S:
            emit32(ctx, rv_r(0x21u, 0u, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FCVT_F_W:
            emit32(ctx, rv_r(0x68u | ((ins->width == 4u) ? 0u : 1u), 0u, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FCVT_F_WU:
            emit32(ctx, rv_r(0x68u | ((ins->width == 4u) ? 0u : 1u), 1u, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FCVT_W_F:
            emit32(ctx, rv_r(0x60u | ((ins->width == 4u) ? 0u : 1u), 0u, rnum(ins->ops[1].u.preg), 1u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        case MI_RV32_FCVT_WU_F:
            emit32(ctx, rv_r(0x60u | ((ins->width == 4u) ? 0u : 1u), 1u, rnum(ins->ops[1].u.preg), 1u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;

        case MI_RV32_J: {
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, rv_j(0, 0u));
            add_fixup(ctx, RV32_FIX_J20, pos, redir_blk(ctx, ins->ops[0].u.block_id), 0u);
            return true;
        }

        case MI_RV32_BCC:
            enc_bcc_block(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                          ins->ops[0].u.cond, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;

        case MI_RV32_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t p = cur_pos(ctx);
            emit32(ctx, rv_u(0u, 1u, 0x17u));
            emit32(ctx, rv_i(0, 1u, 0u, 1u, 0x67u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p, sym, R_RISCV_CALL_PLT, 0);
            return true;
        }

        case MI_RV32_CALL_IND:
            emit32(ctx, rv_i(0, rnum(ins->ops[0].u.preg), 0u, 1u, 0x67u));
            return true;

        case MI_RV32_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            uint32_t rv = rnum(ins->ops[0].u.preg);
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            uint32_t idx_r = rv;
            if (jt->min_val != 0) {
                idx_r = 30u; /* t5 */
                if (jt->min_val >= -2047 && jt->min_val <= 2048) {
                    emit32(ctx, rv_i((int32_t)(-jt->min_val), rv, 0u, 30u, 0x13u));
                } else {
                    enc_li32(ctx, 31u, jt->min_val);
                    emit32(ctx, rv_r(0x20u, 31u, rv, 0u, 30u, 0x33u));
                }
            }
            enc_li32(ctx, 31u, (int64_t)jt->num_entries);
            enc_bcc_block(ctx, idx_r, 31u, MCOND_CS, def_b);
            uint64_t ap = cur_pos(ctx);
            uint32_t anc = make_pcrel_anchor(ctx, ap);
            emit32(ctx, rv_u(0u, 31u, 0x17u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, ap, ctx->jt_syms[jt_id], R_RISCV_PCREL_HI20, 0);
            uint64_t lp2 = cur_pos(ctx);
            emit32(ctx, rv_i(0, 31u, 0u, 31u, 0x13u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
            emit32(ctx, rv_i(2, idx_r, 1u, 30u, 0x13u));
            emit32(ctx, rv_r(0x00u, 30u, 31u, 0u, 30u, 0x33u));
            emit32(ctx, rv_i(0, 30u, 2u, 30u, 0x03u));
            emit32(ctx, rv_r(0x00u, 30u, 31u, 0u, 30u, 0x33u));
            emit32(ctx, rv_i(0, 30u, 0u, 0u, 0x67u));
            return true;
        }

        case MI_RV32_RET:
            emit32(ctx, rv_i(0, 1u, 0u, 0u, 0x67u));
            return true;

        case MI_RV32_UNIMP:
            emit32(ctx, 0xC0001073u);
            return true;

        default:
            return false;
    }
}

static PirObjSymBind rv32_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool rv32_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Rv32EncCtx *ctx = (Rv32EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static uint32_t rv32_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_CAS:
            return 24u;
        case MI_RV32_ATOMIC_RMW:
            return 20u;
        case MI_RV32_SWITCH_TBL:
            return 14u;
        case MI_RV32_TLS_ADDR:
        case MI_RV32_CALL:
            return 3u;
        case MI_RV32_LI:
        case MI_RV32_SYM_ADDR:
        case MI_RV32_LOAD_IMM_F64:
        case MI_RV32_BCC:
            return 2u;
        default:
            return 1u;
    }
}

static bool rv32_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Rv32EncCtx *ctx = (Rv32EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint64_t *blk_est_word = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_est_word) abort();
    uint64_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        blk_est_word[b] = total_words;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += rv32_max_inst_words(&blk->insts.data[j]);
        }
    }
    blk_est_word[mf->blocks.len] = total_words;
    ctx->blk_est_word      = blk_est_word;
    ctx->nblocks           = mf->blocks.len;
    ctx->cur_blk           = 0u;
    ctx->need_branch_relax = false;

    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)calloc(ctx->jt_count, sizeof(uint32_t)) : NULL;
    for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
        char jn[64];
        snprintf(jn, sizeof(jn), ".LJT_%u_%u", mf->fn_index, j);
        ctx->jt_syms[j] = pir_obj_find_or_add_sym(ctx->obj, jn, true);
    }

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t cur_sec_reloc_snap = ctx->obj->secs[ctx->cur_sec].reloc_len;
    uint32_t ro_sec_snap = UINT32_MAX;
    uint64_t ro_len_snap = 0u;
    uint32_t ro_reloc_snap = 0u;
    for (uint32_t si = 0u; si < ctx->obj->sec_len; ++si) {
        if (ctx->obj->secs[si].kind == PIR_SEC_RODATA) {
            ro_sec_snap   = si;
            ro_len_snap   = ctx->obj->secs[si].len;
            ro_reloc_snap = ctx->obj->secs[si].reloc_len;
            break;
        }
    }
    uint32_t local_seq_snap = ctx->local_seq;

    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, rv32_bind(fn->linkage), PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            ctx->obj->secs[ctx->cur_sec].len       = fn_start;
            ctx->obj->secs[ctx->cur_sec].reloc_len = cur_sec_reloc_snap;
            if (ro_sec_snap != UINT32_MAX) {
                ctx->obj->secs[ro_sec_snap].len       = ro_len_snap;
                ctx->obj->secs[ro_sec_snap].reloc_len = ro_reloc_snap;
            } else {
                for (uint32_t si = 0u; si < ctx->obj->sec_len; ++si) {
                    if (ctx->obj->secs[si].kind == PIR_SEC_RODATA) {
                        ctx->obj->secs[si].len       = 0u;
                        ctx->obj->secs[si].reloc_len = 0u;
                        break;
                    }
                }
            }
            ctx->local_seq         = local_seq_snap;
            ctx->need_branch_relax = true;
        }
        ctx->fix_len = 0u;
        ok = true;

        for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
            if (blk_skip && blk_skip[b]) continue;
            ctx->cur_blk = b;
            blk_off[b] = cur_pos(ctx);
            uint32_t next_live = UINT32_MAX;
            for (uint32_t nb = b + 1u; nb < mf->blocks.len; ++nb) {
                if (!blk_skip || !blk_skip[nb]) { next_live = nb; break; }
            }
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (j + 1u == blk->insts.len && ins->op == MI_RV32_J &&
                    redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                    continue;
                }
                ok = encode_inst(ctx, mf, ins);
            }
        }

        /* Emit PC-relative switch jump tables right after function */
        for (uint32_t j = 0u; j < ctx->jt_count && ok; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
            uint64_t jt_base = cur_pos(ctx);
            char jn[64];
            snprintf(jn, sizeof(jn), ".LJT_%u_%u", mf->fn_index, j);
            pir_obj_define_sym(ctx->obj, jn, true, ctx->cur_sec, jt_base,
                               (uint64_t)jt->num_entries * 4u, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = cur_pos(ctx);
                emit32(ctx, 0u);
                add_fixup(ctx, RV32_FIX_JT_ENTRY, ep, redir_blk(ctx, jt->targets[k]), jt_base);
            }
        }

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
            const Rv32Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = blk_off[fx->target_b];
            switch (fx->kind) {
                case RV32_FIX_B12: {
                    int64_t delta64 = (int64_t)dst - (int64_t)fx->pos;
                    if ((delta64 & 1) != 0 || delta64 < -4096 || delta64 > 4094) {
                        if (!ctx->need_branch_relax && attempt == 0) {
                            need_retry = true;
                            break;
                        }
                        fprintf(stderr,
                                "error: rv32 branch fixup out of range (%" PRId64 ") in '%s'\n",
                                delta64, fn->name);
                        ok = false;
                        break;
                    }
                    const uint8_t *p = ctx->obj->secs[ctx->cur_sec].data + fx->pos;
                    uint32_t orig = (uint32_t)p[0] | ((uint32_t)p[1] << 8u)
                                  | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
                    uint32_t rs2 = (orig >> 20u) & 31u;
                    uint32_t rs1 = (orig >> 15u) & 31u;
                    uint32_t f3  = (orig >> 12u) & 7u;
                    pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, fx->pos,
                                         rv_b((int32_t)delta64, rs2, rs1, f3));
                    break;
                }
                case RV32_FIX_J20: {
                    int64_t delta64 = (int64_t)dst - (int64_t)fx->pos;
                    if ((delta64 & 1) != 0 || delta64 < -1048576 || delta64 > 1048574) {
                        fprintf(stderr,
                                "error: rv32 jump fixup out of range (%" PRId64 ") in '%s'\n",
                                delta64, fn->name);
                        ok = false;
                        break;
                    }
                    pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, fx->pos,
                                         rv_j((int32_t)delta64, 0u));
                    break;
                }
                case RV32_FIX_JT_ENTRY: {
                    int64_t delta64 = (int64_t)dst - (int64_t)fx->jt_base;
                    if (delta64 < INT32_MIN || delta64 > INT32_MAX) {
                        fprintf(stderr,
                                "error: rv32 jump-table entry out of range (%" PRId64 ") in '%s'\n",
                                delta64, fn->name);
                        ok = false;
                        break;
                    }
                    pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, fx->pos,
                                         (uint32_t)(int32_t)delta64);
                    break;
                }
            }
            if (need_retry) break;
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(ctx->fixups);
    ctx->fixups    = NULL;
    ctx->fix_len   = 0u;
    ctx->fix_cap   = 0u;
    free(blk_off);
    free(ctx->jt_syms);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir    = NULL;
    ctx->blk_est_word = NULL;
    free(blk_est_word);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool rv32_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Rv32EncCtx *ctx = (Rv32EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool rv32_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Rv32EncCtx *ctx = (Rv32EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_rv32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Rv32EncCtx *ctx = (Rv32EncCtx *)calloc(1u, sizeof(Rv32EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = rv32_obj_emit_header;
    em->emit_function      = rv32_obj_emit_function;
    em->emit_globals       = rv32_obj_emit_globals;
    em->emit_module_footer = rv32_obj_emit_footer;
}
