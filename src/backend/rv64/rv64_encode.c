/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) Direct ELF64 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard RISC-V ELF64 relocation types */
#define R_RISCV_CALL_PLT     19u
#define R_RISCV_GOT_HI20     20u
#define R_RISCV_PCREL_HI20   23u
#define R_RISCV_PCREL_LO12_I 24u
#define R_RISCV_TPREL_HI20   29u
#define R_RISCV_TPREL_LO12_I 30u
#define R_RISCV_TPREL_ADD    32u

typedef enum {
    RV64_FIX_B12 = 0,
    RV64_FIX_J20,
    RV64_FIX_JT_ENTRY_REL32,
} Rv64FixKind;

typedef struct {
    Rv64FixKind kind;
    uint32_t    sec_idx;
    uint64_t    pos;
    uint32_t    target_b;
    uint32_t    jt_sym;   /* for REL32 jump tables in .rodata */
} Rv64Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    uint32_t             local_seq;
    Rv64Fixup           *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} Rv64EncCtx;

static uint32_t rnum(MPReg r) { return rv32_reg_num(r) & 31u; }
static uint32_t redir_blk(const Rv64EncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const Rv64EncCtx *ctx) { return ctx->obj->secs[ctx->cur_sec].len; }
static void emit32(Rv64EncCtx *ctx, uint32_t w) { pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, w); }

static void add_fixup(Rv64EncCtx *ctx, Rv64FixKind k, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b, uint32_t jt_sym) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Rv64Fixup *nf = (Rv64Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Rv64Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Rv64Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->jt_sym   = jt_sym;
}

/* ---- Core RISC-V instruction encoders ---- */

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
static uint32_t rv_r4(uint32_t rs3, uint32_t fmt, uint32_t rs2, uint32_t rs1,
                      uint32_t rm, uint32_t rd, uint32_t op) {
    return (rs3 << 27u) | (fmt << 25u) | (rs2 << 20u) | (rs1 << 15u)
         | (rm << 12u) | (rd << 7u) | op;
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
    char lbl[64];
    snprintf(lbl, sizeof(lbl), ".Lpcrel_%u_%u", ctx->cur_fn_idx, ctx->local_seq++);
    return pir_obj_define_sym(ctx->obj, lbl, true, ctx->cur_sec, pos, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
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

static void enc_bcc_block(Rv64EncCtx *ctx, uint32_t rs1, uint32_t rs2, MCond cc, uint32_t tgt_blk) {
    uint32_t f3 = 0u;
    bool swap = false;
    if (!ctx->need_branch_relax) {
        enc_bcc_info(cc, &f3, &swap);
        uint32_t a = swap ? rs2 : rs1;
        uint32_t b = swap ? rs1 : rs2;
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, rv_b(0, b, a, f3));
        add_fixup(ctx, RV64_FIX_B12, ctx->cur_sec, pos, tgt_blk, 0u);
    } else {
        enc_bcc_info(pir_asm_invert_cond(cc), &f3, &swap);
        uint32_t a = swap ? rs2 : rs1;
        uint32_t b = swap ? rs1 : rs2;
        emit32(ctx, rv_b(8, b, a, f3)); /* skip over jal (4B) -> +8 */
        uint64_t jpos = cur_pos(ctx);
        emit32(ctx, rv_j(0, 0u));
        add_fixup(ctx, RV64_FIX_J20, ctx->cur_sec, jpos, tgt_blk, 0u);
    }
}

static bool encode_inst(Rv64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_RV32_LI:
            enc_li64(ctx, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV:
        case MI_RV32_MOV_SP: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, rv_i(0, s, 0u, d, 0x13u));
            return true;
        }

        case MI_RV32_SYM_ADDR: {
            MPReg dr = ins->ops[0].u.preg;
            uint32_t d = rnum(dr);
            int64_t off = ins->ops[1].u.sym.offset;
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            if (pir_os_is_elf_unix(target->os)) {
                /* la d, sym -> auipc d, %got_pcrel_hi(sym); ld d, %pcrel_lo(anchor)(d) */
                uint64_t ap = cur_pos(ctx);
                uint32_t anc = make_pcrel_anchor(ctx, ap);
                emit32(ctx, rv_u(0u, d, 0x17u));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, ap, sym, R_RISCV_GOT_HI20, 0);
                uint64_t lp2 = cur_pos(ctx);
                emit32(ctx, rv_i(0, d, 3u, d, 0x03u)); /* ld d, 0(d) */
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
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
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, ap, sym, R_RISCV_PCREL_HI20, off);
                uint64_t lp2 = cur_pos(ctx);
                emit32(ctx, rv_i(0, d, 0u, d, 0x13u));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
            }
            return true;
        }

        case MI_RV32_TLS_ADDR: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            uint64_t p0 = cur_pos(ctx);
            emit32(ctx, rv_u(0u, d, 0x37u)); /* lui d, %tprel_hi(sym) */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_RISCV_TPREL_HI20, 0);
            uint64_t p1 = cur_pos(ctx);
            emit32(ctx, rv_r(0u, 4u, d, 0u, d, 0x33u)); /* add d, d, tp */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_RISCV_TPREL_ADD, 0);
            uint64_t p2 = cur_pos(ctx);
            emit32(ctx, rv_i(0, d, 0u, d, 0x13u)); /* addi d, d, %tprel_lo(sym) */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p2, sym, R_RISCV_TPREL_LO12_I, 0);
            return true;
        }

        case MI_RV32_LD: {
            uint32_t f3 = (ins->width == 1u) ? (ins->is_signed ? 0u : 4u)
                        : (ins->width == 2u) ? (ins->is_signed ? 1u : 5u)
                        : (ins->width == 4u) ? (ins->is_signed ? 2u : 6u) : 3u;
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg),
                             f3, rnum(ins->ops[0].u.preg), 0x03u));
            return true;
        }

        case MI_RV32_ST: {
            uint32_t f3 = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u : (ins->width == 4u) ? 2u : 3u;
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

        case MI_RV32_ADD:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             0u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_ADDI:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg),
                             0u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x1Bu : 0x13u));
            return true;
        case MI_RV32_SUB:
            emit32(ctx, rv_r(0x20u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             0u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_MUL:
            emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             0u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_MULH:
            emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             1u, rnum(ins->ops[0].u.preg), 0x33u));
            return true;
        case MI_RV32_MULHU:
            emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             3u, rnum(ins->ops[0].u.preg), 0x33u));
            return true;
        case MI_RV32_DIV:
            emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             4u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_DIVU:
            emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             5u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_REM:
            emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             6u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_REMU:
            emit32(ctx, rv_r(0x01u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                             7u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;

        case MI_RV32_AND:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x33u));
            return true;
        case MI_RV32_ANDI:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x13u));
            return true;
        case MI_RV32_OR:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 6u, rnum(ins->ops[0].u.preg), 0x33u));
            return true;
        case MI_RV32_ORI:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 6u, rnum(ins->ops[0].u.preg), 0x13u));
            return true;
        case MI_RV32_XOR:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 4u, rnum(ins->ops[0].u.preg), 0x33u));
            return true;
        case MI_RV32_XORI:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 4u, rnum(ins->ops[0].u.preg), 0x13u));
            return true;

        case MI_RV32_SLL:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 1u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_SLLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & ((ins->width == 4u) ? 31u : 63u);
            emit32(ctx, rv_i((int32_t)sh, rnum(ins->ops[1].u.preg), 1u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x1Bu : 0x13u));
            return true;
        }
        case MI_RV32_SRL:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_SRLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & ((ins->width == 4u) ? 31u : 63u);
            emit32(ctx, rv_i((int32_t)sh, rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x1Bu : 0x13u));
            return true;
        }
        case MI_RV32_SRA:
            emit32(ctx, rv_r(0x20u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x3Bu : 0x33u));
            return true;
        case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & ((ins->width == 4u) ? 31u : 63u);
            emit32(ctx, rv_i((int32_t)(0x400u | sh), rnum(ins->ops[1].u.preg), 5u, rnum(ins->ops[0].u.preg), (ins->width == 4u) ? 0x1Bu : 0x13u));
            return true;
        }

        case MI_RV32_SLT:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 2u, rnum(ins->ops[0].u.preg), 0x33u));
            return true;
        case MI_RV32_SLTI:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 2u, rnum(ins->ops[0].u.preg), 0x13u));
            return true;
        case MI_RV32_SLTU:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x33u));
            return true;
        case MI_RV32_SLTIU:
            emit32(ctx, rv_i((int32_t)ins->ops[2].u.imm, rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x13u));
            return true;
        case MI_RV32_SEQZ:
            emit32(ctx, rv_i(1, rnum(ins->ops[1].u.preg), 3u, rnum(ins->ops[0].u.preg), 0x13u)); /* sltiu d, s, 1 */
            return true;
        case MI_RV32_SNEZ:
            emit32(ctx, rv_r(0x00u, rnum(ins->ops[1].u.preg), 0u, 3u, rnum(ins->ops[0].u.preg), 0x33u)); /* sltu d, x0, s */
            return true;

        case MI_RV32_FMV_RR: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, rv_r(0x10u | ((ins->width == 4u) ? 0u : 1u), s, s, 0u, d, 0x53u));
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
            uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
            if (ins->op == MI_RV32_FADD && ins->op_count == 4u) {
                uint32_t op = (ins->aux_id == 2u) ? 0x47u
                            : (ins->aux_id == 3u) ? 0x4Bu
                            : (ins->aux_id == 4u) ? 0x4Fu : 0x43u;
                emit32(ctx, rv_r4(rnum(ins->ops[3].u.preg), fmt, rnum(ins->ops[2].u.preg),
                                  rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), op));
                return true;
            }
            uint32_t f7 = (ins->op == MI_RV32_FADD) ? 0x00u
                        : (ins->op == MI_RV32_FSUB) ? 0x04u
                        : (ins->op == MI_RV32_FMUL) ? 0x08u : 0x0Cu;
            emit32(ctx, rv_r(f7 | fmt, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 7u, rnum(ins->ops[0].u.preg), 0x53u));
            return true;
        }

        case MI_RV32_FNEG:
        case MI_RV32_FABS:
        case MI_RV32_FSQRT: {
            uint32_t fmt = (ins->width == 4u) ? 0u : 1u;
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (ins->op == MI_RV32_FSQRT) {
                emit32(ctx, rv_r(0x2Cu | fmt, 0u, s, 7u, d, 0x53u));
            } else {
                uint32_t f3 = (ins->op == MI_RV32_FNEG) ? 1u : 2u;
                emit32(ctx, rv_r(0x10u | fmt, s, s, f3, d, 0x53u));
            }
            return true;
        }

        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE: {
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
                switch ((unsigned)rop) {
                    case PIR_RMW_XCHG: emit32(ctx, rv_i(0, v, 0u, 17u, 0x13u)); break;
                    case PIR_RMW_ADD:  emit32(ctx, rv_r(0x00u, v, 15u, 0u, 17u, 0x3Bu)); break;
                    case PIR_RMW_SUB:  emit32(ctx, rv_r(0x20u, v, 15u, 0u, 17u, 0x3Bu)); break;
                    case PIR_RMW_AND:  emit32(ctx, rv_r(0x00u, v, 15u, 7u, 17u, 0x33u)); break;
                    case PIR_RMW_OR:   emit32(ctx, rv_r(0x00u, v, 15u, 6u, 17u, 0x33u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, rv_r(0x00u, v, 15u, 4u, 17u, 0x33u)); break;
                    default: break;
                }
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
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_pos,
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
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_pos,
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
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t p = cur_pos(ctx);
            emit32(ctx, rv_u(0u, 1u, 0x17u));      /* auipc ra, 0 */
            emit32(ctx, rv_i(0, 1u, 0u, 1u, 0x67u)); /* jalr ra, 0(ra) */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p, sym, R_RISCV_CALL_PLT, 0);
            return true;
        }

        case MI_RV32_CALL_IND:
            emit32(ctx, rv_i(0, rnum(ins->ops[0].u.preg), 0u, 1u, 0x67u)); /* jalr ra, 0(rs1) */
            return true;

        case MI_RV32_SWITCH_TBL: {
            MPReg idx_reg = ins->ops[0].u.preg;
            uint32_t idx  = rnum(idx_reg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            /* Avoid RV32_SCRATCH_GP0 (t4), which regalloc uses to reload a spilled switch index. */
            uint32_t t0 = rnum((idx_reg == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP1);
            uint32_t t1 = rnum((idx_reg == RV32_SCRATCH_GP2) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP2);
            enc_li64(ctx, t0, (int64_t)jt->num_entries);
            enc_bcc_block(ctx, idx, t0, MCOND_CS, def_b);

            /* Emit jump table in .rodata using 32-bit PC-relative entries (PIC-safe on all OSes!) */
            uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
            pir_obj_sec_align(ctx->obj, ro_sec, 4u);
            uint64_t jt_off = ctx->obj->secs[ro_sec].len;
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".LJT_%u_%u", ctx->cur_fn_idx, jtid);
            uint32_t jt_sym = pir_obj_define_sym(ctx->obj, jt_name, true, ro_sec, jt_off,
                                                 (uint64_t)jt->num_entries * 4u,
                                                 PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = ctx->obj->secs[ro_sec].len;
                pir_obj_emit_u32_le(ctx->obj, ro_sec, 0u);
                add_fixup(ctx, RV64_FIX_JT_ENTRY_REL32, ro_sec, ep,
                          redir_blk(ctx, jt->targets[k]), jt_sym);
            }

            /* slli t0, idx, 2; lla t1, jt_sym; add t0, t1, t0; lw t0, 0(t0); add t0, t1, t0; jr t0 */
            emit32(ctx, rv_i(2, idx, 1u, t0, 0x13u));
            uint64_t ap = cur_pos(ctx);
            uint32_t anc = make_pcrel_anchor(ctx, ap);
            emit32(ctx, rv_u(0u, t1, 0x17u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, ap, jt_sym, R_RISCV_PCREL_HI20, 0);
            uint64_t lp2 = cur_pos(ctx);
            emit32(ctx, rv_i(0, t1, 0u, t1, 0x13u));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, lp2, anc, R_RISCV_PCREL_LO12_I, 0);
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

        default:
            return false;
    }
}

static PirObjSymBind rv64_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool rv64_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Rv64EncCtx *ctx = (Rv64EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static uint32_t rv64_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
            return 32u;
        case MI_RV32_SWITCH_TBL:
            return 12u;
        case MI_RV32_LI: {
            int64_t v = ins->ops[1].u.imm;
            if (v >= -2048 && v <= 2047) return 1u;
            if (v >= INT32_MIN && v <= INT32_MAX) return 2u;
            return 8u;
        }
        case MI_RV32_SYM_ADDR: {
            int64_t off = ins->ops[1].u.sym.offset;
            if (off == 0) return 2u;
            if (off >= -2048 && off <= 2047) return 3u;
            return 11u;
        }
        case MI_RV32_TLS_ADDR:
        case MI_RV32_CALL:
            return 3u;
        case MI_RV32_BCC:
            return 2u;
        default:
            return 1u;
    }
}

static bool rv64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Rv64EncCtx *ctx = (Rv64EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint64_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += rv64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 900u);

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

    uint32_t fn_sym = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                         fn_start, 0u, rv64_bind(fn->linkage), PIR_SYM_FUNC);
    /* Private non-preemptible local anchor for cross-section .rodata jump-table relocs. */
    uint32_t fn_anchor_sym = fn_sym;
    if (mf->jtables.len > 0u) {
        char anchor_name[64];
        snprintf(anchor_name, sizeof(anchor_name), ".Lfn_base_%u", mf->fn_index);
        fn_anchor_sym = pir_obj_define_sym(ctx->obj, anchor_name, true, ctx->cur_sec,
                                           fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
    }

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

        /* Resolve intra-function branch fixups and .rodata jump-table relocations */
        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
            const Rv64Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = blk_off[fx->target_b];
            switch (fx->kind) {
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
                    const uint8_t *p = ctx->obj->secs[fx->sec_idx].data + fx->pos;
                    uint32_t orig = (uint32_t)p[0] | ((uint32_t)p[1] << 8u)
                                  | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
                    uint32_t rs2 = (orig >> 20u) & 31u;
                    uint32_t rs1 = (orig >> 15u) & 31u;
                    uint32_t f3  = (orig >> 12u) & 7u;
                    pir_obj_patch_u32_le(ctx->obj, fx->sec_idx, fx->pos,
                                         rv_b((int32_t)delta64, rs2, rs1, f3));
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
                    pir_obj_patch_u32_le(ctx->obj, fx->sec_idx, fx->pos,
                                         rv_j((int32_t)delta64, 0u));
                    break;
                }
                case RV64_FIX_JT_ENTRY_REL32: {
                    /* Emit cross-section REL32: (fn_anchor_sym + (dst - fn_start)) - jt_sym */
                    int64_t add = (int64_t)(dst - fn_start);
                    pir_obj_add_reloc_sub(ctx->obj, fx->sec_idx, fx->pos,
                                          fn_anchor_sym, fx->jt_sym, PIR_REL_REL32, add);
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
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool rv64_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Rv64EncCtx *ctx = (Rv64EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool rv64_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Rv64EncCtx *ctx = (Rv64EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_rv64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Rv64EncCtx *ctx = (Rv64EncCtx *)calloc(1u, sizeof(Rv64EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = rv64_obj_emit_header;
    em->emit_function      = rv64_obj_emit_function;
    em->emit_globals       = rv64_obj_emit_globals;
    em->emit_module_footer = rv64_obj_emit_footer;
}
