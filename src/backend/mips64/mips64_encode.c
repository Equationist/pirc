/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified MIPS32 (ELF32 SHT_REL) & MIPS64 (ELF64 SHT_RELA + MSA) Direct Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/mips64/mips64_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard MIPS ELF relocation types */
#define R_MIPS_26             4u
#define R_MIPS_HI16           5u
#define R_MIPS_LO16           6u
#define R_MIPS_TLS_TPREL_HI16 49u
#define R_MIPS_TLS_TPREL_LO16 50u

typedef enum {
    MIPS_FIX_BR16 = 0,
    MIPS_FIX_J26,
    MIPS_FIX_JT_ENTRY,
} MipsFixKind;

typedef struct {
    PirObjBaseCtx   base;
    bool            is_64;
    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirObjFixupVec  fixups;
    uint32_t       *jt_syms;
    uint32_t        jt_count;
    PirObjConstPool f64_pool;
} MipsEncCtx;

static uint32_t rnum(MPReg p) { return mips_reg_num(p) & 31u; }
static uint32_t redir_blk(const MipsEncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const MipsEncCtx *ctx) { return ctx->base.obj->secs[ctx->cur_sec].len; }
static void emit32(MipsEncCtx *ctx, uint32_t w) { pir_obj_emit_u32(ctx->base.obj, ctx->cur_sec, w); }

static void patch32(MipsEncCtx *ctx, uint64_t pos, uint32_t w) {
    PirObjSec *sec = &ctx->base.obj->secs[ctx->cur_sec];
    (void)pir_obj_patch_sec_u32(sec, sec->data, pos, w, ctx->base.target->is_big_endian);
}

static uint32_t read32(const MipsEncCtx *ctx, uint64_t pos) {
    const PirObjSec *sec = &ctx->base.obj->secs[ctx->cur_sec];
    uint32_t w = 0u;
    (void)pir_obj_sec_read_u32(sec, sec->data, pos, ctx->base.target->is_big_endian, &w);
    return w;
}

static void add_fixup(MipsEncCtx *ctx, MipsFixKind k, uint64_t pos, uint32_t target_b, uint64_t jt_base) {
    pir_obj_fixup_push(&ctx->fixups, (uint32_t)k, ctx->cur_sec, pos, target_b, jt_base);
}

static uint32_t intern_f64_const(MipsEncCtx *ctx, uint64_t bits) {
    return pir_obj_const_pool_intern(&ctx->f64_pool, ctx->base.obj, bits, 8u, 8u);
}

/* ---- Core MIPS instruction encoders ---- */

static uint32_t m_r(uint32_t op, uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa, uint32_t fn) {
    return (op << 26u) | ((rs & 31u) << 21u) | ((rt & 31u) << 16u)
         | ((rd & 31u) << 11u) | ((sa & 31u) << 6u) | (fn & 63u);
}

static uint32_t m_i(uint32_t op, uint32_t rs, uint32_t rt, int32_t imm16) {
    return (op << 26u) | ((rs & 31u) << 21u) | ((rt & 31u) << 16u) | ((uint32_t)imm16 & 0xFFFFu);
}

static uint32_t m_fp(uint32_t fmt, uint32_t ft, uint32_t fs, uint32_t fd, uint32_t fn) {
    return (17u << 26u) | ((fmt & 31u) << 21u) | ((ft & 31u) << 16u)
         | ((fs & 31u) << 11u) | ((fd & 31u) << 6u) | (fn & 63u);
}

/* ---- MIPS64 MSA instruction encoders ---- */

static uint32_t m_msa_mi10(bool is_st, uint32_t df, uint32_t wd, uint32_t rs, int64_t disp) {
    int64_t scale = (int64_t)1 << df;
    uint32_t s10 = (uint32_t)(int32_t)(disp / scale) & 0x3FFu;
    return (0x1Eu << 26u) | (s10 << 16u) | ((rs & 31u) << 11u) | ((wd & 31u) << 6u)
         | ((is_st ? 0x24u : 0x20u) | (df & 3u));
}

static uint32_t m_msa_3r(uint32_t sub, uint32_t df, uint32_t wt, uint32_t ws, uint32_t wd, uint32_t fn) {
    return (0x1Eu << 26u) | ((sub & 7u) << 23u) | ((df & 3u) << 21u)
         | ((wt & 31u) << 16u) | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | (fn & 63u);
}

static uint32_t m_msa_vec(uint32_t op5, uint32_t wt, uint32_t ws, uint32_t wd) {
    return (0x1Eu << 26u) | ((op5 & 31u) << 21u)
         | ((wt & 31u) << 16u) | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | 0x1Eu;
}

static uint32_t m_msa_3rf(uint32_t sub4, uint32_t df1, uint32_t wt, uint32_t ws, uint32_t wd, uint32_t fn) {
    return (0x1Eu << 26u) | ((sub4 & 15u) << 22u) | ((df1 & 1u) << 21u)
         | ((wt & 31u) << 16u) | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | (fn & 63u);
}

static uint32_t m_msa_2r(uint32_t code10, uint32_t src, uint32_t wd) {
    return (0x1Eu << 26u) | ((code10 & 0x3FFu) << 16u)
         | ((src & 31u) << 11u) | ((wd & 31u) << 6u) | 0x1Eu;
}

static uint32_t m_msa_df_n(uint32_t df, uint32_t n) {
    if (df == 0u) return n & 15u;
    if (df == 1u) return 0x20u | (n & 7u);
    if (df == 2u) return 0x30u | (n & 3u);
    return 0x38u | (n & 1u);
}

static uint32_t m_msa_elm(uint32_t sub4, uint32_t df, uint32_t n, uint32_t ws, uint32_t wd) {
    return (0x1Eu << 26u) | ((sub4 & 15u) << 22u) | (m_msa_df_n(df, n) << 16u)
         | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | 0x19u;
}

static uint32_t m_msa_move_v(uint32_t wd, uint32_t ws) {
    return (0x1Eu << 26u) | (0x0BEu << 16u) | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | 0x19u;
}

static uint32_t m_msa_ldi_b(uint32_t wd, int32_t s10) {
    return (0x1Eu << 26u) | (6u << 23u) | (((uint32_t)s10 & 0x3FFu) << 11u) | ((wd & 31u) << 6u) | 0x07u;
}

static uint32_t m_msa_clti_s(uint32_t df, uint32_t wd, uint32_t ws, int32_t s5) {
    return (0x1Eu << 26u) | (2u << 23u) | ((df & 3u) << 21u)
         | (((uint32_t)s5 & 31u) << 16u) | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | 0x07u;
}

static uint32_t m_msa_shf(uint32_t df, uint32_t wd, uint32_t ws, uint32_t i8) {
    return (0x1Eu << 26u) | ((df & 3u) << 24u) | ((i8 & 0xFFu) << 16u)
         | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | 0x02u;
}

static uint32_t m_msa_bit_sign(uint32_t sub3, bool is_d, uint32_t wd, uint32_t ws) {
    uint32_t df_m = is_d ? 0x3Fu : 0x5Fu;
    return (0x1Eu << 26u) | ((sub3 & 7u) << 23u) | (df_m << 16u)
         | ((ws & 31u) << 11u) | ((wd & 31u) << 6u) | 0x09u;
}

static void enc_msa_be_swap(MipsEncCtx *ctx, MVecArr arr, uint32_t wd, uint32_t ws) {
    switch (arr) {
        case MARR_2S: case MARR_4S: case MARR_8S: case MARR_16S:
            emit32(ctx, m_msa_shf(2u, wd, ws, 0xB1u));
            break;
        case MARR_4H: case MARR_8H: case MARR_16H: case MARR_32H:
            emit32(ctx, m_msa_shf(1u, wd, ws, 0x1Bu));
            break;
        case MARR_8B: case MARR_16B: case MARR_32B: case MARR_64B:
            emit32(ctx, m_msa_shf(0u, wd, ws, 0x1Bu));
            emit32(ctx, m_msa_shf(2u, wd, wd, 0xB1u));
            break;
        case MARR_2D: case MARR_4D: case MARR_8D: case MARR_NONE:
            if (wd != ws) emit32(ctx, m_msa_move_v(wd, ws));
            break;
    }
}

/* Split a signed 32-bit offset into paired MIPS32 SHT_REL HI16/LO16 implicit addends. */
static void split_rel_hi_lo(int64_t off, int32_t *out_hi, int32_t *out_lo) {
    uint32_t u = (uint32_t)(int32_t)off;
    *out_lo = (int32_t)(int16_t)(u & 0xFFFFu);
    *out_hi = (int32_t)(int16_t)(((u + 0x8000u) >> 16u) & 0xFFFFu);
}

static void enc_sym_hi_lo(MipsEncCtx *ctx, uint32_t rd, uint32_t sym, int64_t off,
                          uint32_t hi_rtype, uint32_t lo_rtype) {
    if (ctx->is_64) {
        uint64_t p0 = cur_pos(ctx);
        emit32(ctx, m_i(0x0Fu, 0u, rd, 0));
        pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p0, sym, hi_rtype, off);
        uint64_t p1 = cur_pos(ctx);
        emit32(ctx, m_i(0x19u, rd, rd, 0));
        pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p1, sym, lo_rtype, off);
    } else {
        int32_t hi16 = 0, lo16 = 0;
        split_rel_hi_lo(off, &hi16, &lo16);
        uint64_t p0 = cur_pos(ctx);
        emit32(ctx, m_i(0x0Fu, 0u, rd, hi16));
        pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p0, sym, hi_rtype, 0);
        uint64_t p1 = cur_pos(ctx);
        emit32(ctx, m_i(0x09u, rd, rd, lo16));
        pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p1, sym, lo_rtype, 0);
    }
}

static void enc_ldc1_sym(MipsEncCtx *ctx, uint32_t fd, uint32_t sym) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, m_i(0x0Fu, 0u, 1u, 0));
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p0, sym, R_MIPS_HI16, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, m_i(0x35u, 1u, fd, 0));
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p1, sym, R_MIPS_LO16, 0);
}

static void enc_li32(MipsEncCtx *ctx, uint32_t rd, int64_t val) {
    uint32_t u = (uint32_t)val;
    int32_t  s = (int32_t)u;
    if (u == 0u) {
        emit32(ctx, m_r(0u, 0u, 0u, rd, 0u, 0x21u));
    } else if (s >= -32768 && s <= 32767) {
        emit32(ctx, m_i(0x09u, 0u, rd, s));
    } else if (u <= 0xFFFFu) {
        emit32(ctx, m_i(0x0Du, 0u, rd, (int32_t)u));
    } else if ((u & 0xFFFFu) == 0u) {
        emit32(ctx, m_i(0x0Fu, 0u, rd, (int32_t)(u >> 16u)));
    } else {
        emit32(ctx, m_i(0x0Fu, 0u, rd, (int32_t)(u >> 16u)));
        emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)(u & 0xFFFFu)));
    }
}

static void enc_li64(MipsEncCtx *ctx, uint32_t rd, int64_t val) {
    uint64_t u = (uint64_t)val;
    if (val == 0) {
        emit32(ctx, m_r(0u, 0u, 0u, rd, 0u, 0x2Du));
        return;
    }
    if (val >= -32768 && val <= 32767) {
        emit32(ctx, m_i(0x19u, 0u, rd, (int32_t)val));
        return;
    }
    if (u <= 0xFFFFu) {
        emit32(ctx, m_i(0x0Du, 0u, rd, (int32_t)u));
        return;
    }
    if (u <= 0x7FFFFFFFu) {
        emit32(ctx, m_i(0x0Fu, 0u, rd, (int32_t)(u >> 16u)));
        if ((u & 0xFFFFu) != 0u) emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)(u & 0xFFFFu)));
        return;
    }
    if (u <= 0xFFFFFFFFULL) {
        emit32(ctx, m_i(0x0Du, 0u, rd, (int32_t)(u >> 16u)));
        emit32(ctx, m_r(0u, 0u, rd, rd, 16u, 0x38u));
        if ((u & 0xFFFFu) != 0u) emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)(u & 0xFFFFu)));
        return;
    }
    if ((u >> 31u) == UINT64_C(0x1FFFFFFFF)) {
        emit32(ctx, m_i(0x0Fu, 0u, rd, (int32_t)((u >> 16u) & 0xFFFFu)));
        if ((u & 0xFFFFu) != 0u) emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)(u & 0xFFFFu)));
        return;
    }
    uint32_t c3 = (uint32_t)((u >> 48u) & 0xFFFFu);
    uint32_t c2 = (uint32_t)((u >> 32u) & 0xFFFFu);
    uint32_t c1 = (uint32_t)((u >> 16u) & 0xFFFFu);
    uint32_t c0 = (uint32_t)(u & 0xFFFFu);
    if (c3 != 0u) {
        emit32(ctx, m_i(0x0Du, 0u, rd, (int32_t)c3));
        if (c2 == 0u && c1 == 0u && c0 == 0u) {
            emit32(ctx, m_r(0u, 0u, rd, rd, 16u, 0x3Cu));
            return;
        }
        if (c2 == 0u && c1 == 0u) {
            emit32(ctx, m_r(0u, 0u, rd, rd, 16u, 0x3Cu));
            emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)c0));
            return;
        }
        if (c2 == 0u) {
            emit32(ctx, m_r(0u, 0u, rd, rd, 0u, 0x3Cu));
            emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)c1));
            emit32(ctx, m_r(0u, 0u, rd, rd, 16u, 0x38u));
            if (c0 != 0u) emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)c0));
            return;
        }
        emit32(ctx, m_r(0u, 0u, rd, rd, 16u, 0x38u));
        emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)c2));
    } else {
        emit32(ctx, m_i(0x0Du, 0u, rd, (int32_t)c2));
    }
    if (c1 == 0u) {
        emit32(ctx, m_r(0u, 0u, rd, rd, 0u, 0x3Cu));
        if (c0 != 0u) emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)c0));
        return;
    }
    emit32(ctx, m_r(0u, 0u, rd, rd, 16u, 0x38u));
    emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)c1));
    emit32(ctx, m_r(0u, 0u, rd, rd, 16u, 0x38u));
    if (c0 != 0u) emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)c0));
}

static void enc_br16_block(MipsEncCtx *ctx, uint32_t br_word, uint32_t inv_word, uint32_t dst_blk) {
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, br_word);
        emit32(ctx, 0u);
        add_fixup(ctx, MIPS_FIX_BR16, pos, dst_blk, 0u);
    } else {
        emit32(ctx, (inv_word & 0xFFFF0000u) | 3u);
        emit32(ctx, 0u);
        uint64_t jpos = cur_pos(ctx);
        emit32(ctx, 0x08000000u);
        emit32(ctx, 0u);
        add_fixup(ctx, MIPS_FIX_J26, jpos, dst_blk, 0u);
    }
}

static void enc_bcc(MipsEncCtx *ctx, MCond c, uint32_t rs1, uint32_t rs2, uint32_t dst_blk) {
    if (rs2 == 0u && (c == MCOND_LT || c == MCOND_GE || c == MCOND_GT || c == MCOND_LE)) {
        uint32_t br  = (c == MCOND_LT) ? m_i(1u, rs1, 0u, 0)
                     : (c == MCOND_GE) ? m_i(1u, rs1, 1u, 0)
                     : (c == MCOND_GT) ? m_i(7u, rs1, 0u, 0)
                                       : m_i(6u, rs1, 0u, 0);
        uint32_t inv = (c == MCOND_LT) ? m_i(1u, rs1, 1u, 0)
                     : (c == MCOND_GE) ? m_i(1u, rs1, 0u, 0)
                     : (c == MCOND_GT) ? m_i(6u, rs1, 0u, 0)
                                       : m_i(7u, rs1, 0u, 0);
        enc_br16_block(ctx, br, inv, dst_blk);
        return;
    }
    if (c == MCOND_EQ || c == MCOND_NE) {
        uint32_t br  = m_i((c == MCOND_EQ) ? 4u : 5u, rs1, rs2, 0);
        uint32_t inv = m_i((c == MCOND_EQ) ? 5u : 4u, rs1, rs2, 0);
        enc_br16_block(ctx, br, inv, dst_blk);
        return;
    }
    bool is_u  = (c == MCOND_CC || c == MCOND_CS || c == MCOND_HI || c == MCOND_LS);
    bool swap  = (c == MCOND_GT || c == MCOND_LE || c == MCOND_HI || c == MCOND_LS);
    bool br_nz = (c == MCOND_LT || c == MCOND_GT || c == MCOND_CC || c == MCOND_HI);
    uint32_t a = swap ? rs2 : rs1;
    uint32_t b = swap ? rs1 : rs2;
    emit32(ctx, m_r(0u, a, b, 1u, 0u, is_u ? 0x2Bu : 0x2Au));
    uint32_t br  = m_i(br_nz ? 5u : 4u, 1u, 0u, 0);
    uint32_t inv = m_i(br_nz ? 4u : 5u, 1u, 0u, 0);
    enc_br16_block(ctx, br, inv, dst_blk);
}

static bool encode_inst(MipsEncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->base.target;
    bool is_64 = ctx->is_64;
    uint32_t add_fn  = is_64 ? 0x2Du : 0x21u;
    uint32_t addi_op = is_64 ? 0x19u : 0x09u;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_RV32_LI:
            if (is_64) enc_li64(ctx, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm);
            else       enc_li32(ctx, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, m_r(0u, s, 0u, d, 0u, add_fn));
            return true;
        }

        case MI_RV32_MOV_SP: {
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) emit32(ctx, m_r(0u, 29u, 0u, r, 0u, add_fn));
            else                   emit32(ctx, m_r(0u, r, 0u, 29u, 0u, add_fn));
            return true;
        }

        case MI_RV32_SYM_ADDR: {
            uint32_t rd  = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[1].u.sym.name, false);
            enc_sym_hi_lo(ctx, rd, sym, ins->ops[1].u.sym.offset, R_MIPS_HI16, R_MIPS_LO16);
            return true;
        }

        case MI_RV32_TLS_ADDR: {
            uint32_t rd  = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[1].u.sym.name, false);
            if (target->os == PIR_OS_BAREMETAL) {
                enc_sym_hi_lo(ctx, rd, sym, ins->ops[1].u.sym.offset, R_MIPS_HI16, R_MIPS_LO16);
            } else {
                emit32(ctx, 0x7C01E83Bu); /* rdhwr $1, $29 */
                enc_sym_hi_lo(ctx, rd, sym, ins->ops[1].u.sym.offset,
                              R_MIPS_TLS_TPREL_HI16, R_MIPS_TLS_TPREL_LO16);
                emit32(ctx, m_r(0u, rd, 1u, rd, 0u, add_fn));
            }
            return true;
        }

        case MI_RV32_LD: {
            uint32_t op = (ins->width == 1u) ? (ins->is_signed ? 0x20u : 0x24u)
                        : (ins->width == 2u) ? (ins->is_signed ? 0x21u : 0x25u)
                        : (is_64 && ins->width == 8u) ? 0x37u
                        : (is_64 && !ins->is_signed)  ? 0x27u : 0x23u;
            emit32(ctx, m_i(op, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_RV32_ST: {
            uint32_t op = (ins->width == 1u) ? 0x28u
                        : (ins->width == 2u) ? 0x29u
                        : (is_64 && ins->width == 8u) ? 0x3Fu : 0x2Bu;
            emit32(ctx, m_i(op, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_RV32_FLD:
            if (is_64 && ins->width == 16u) {
                emit32(ctx, m_msa_mi10(false, 3u, rnum(ins->ops[0].u.preg),
                                       rnum(ins->ops[1].u.preg), ins->ops[2].u.imm));
            } else {
                emit32(ctx, m_i(ins->width == 4u ? 0x31u : 0x35u, rnum(ins->ops[1].u.preg),
                                rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            }
            return true;

        case MI_RV32_FST:
            if (is_64 && ins->width == 16u) {
                emit32(ctx, m_msa_mi10(true, 3u, rnum(ins->ops[0].u.preg),
                                       rnum(ins->ops[1].u.preg), ins->ops[2].u.imm));
            } else {
                emit32(ctx, m_i(ins->width == 4u ? 0x39u : 0x3Du, rnum(ins->ops[1].u.preg),
                                rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            }
            return true;

        case MI_RV32_ADD:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, (is_64 && ins->width != 4u) ? 0x2Du : 0x21u));
            return true;
        case MI_RV32_SUB:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, (is_64 && ins->width != 4u) ? 0x2Fu : 0x23u));
            return true;
        case MI_RV32_ADDI:
            emit32(ctx, m_i((is_64 && ins->width != 4u) ? 0x19u : 0x09u, rnum(ins->ops[1].u.preg),
                            rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_RV32_MUL:
            if (!is_64 || ins->width == 4u) {
                emit32(ctx, m_r(0x1Cu, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                                rnum(ins->ops[0].u.preg), 0u, 0x02u));
            } else {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, 0x1Cu));
                emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x12u));
            }
            return true;
        case MI_RV32_MULH:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, is_64 ? 0x1Cu : 0x18u));
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u));
            return true;
        case MI_RV32_MULHU:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, is_64 ? 0x1Du : 0x19u));
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u));
            return true;
        case MI_RV32_DIV:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u,
                                (is_64 && ins->width != 4u) ? 0x1Eu : 0x1Au));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x12u));
            return true;
        case MI_RV32_DIVU:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u,
                                (is_64 && ins->width != 4u) ? 0x1Fu : 0x1Bu));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x12u));
            return true;
        case MI_RV32_REM:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u,
                                (is_64 && ins->width != 4u) ? 0x1Eu : 0x1Au));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u));
            return true;
        case MI_RV32_REMU:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u,
                                (is_64 && ins->width != 4u) ? 0x1Fu : 0x1Bu));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u));
            return true;

        case MI_RV32_AND:  emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), rnum(ins->ops[0].u.preg), 0u, 0x24u)); return true;
        case MI_RV32_OR:   emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), rnum(ins->ops[0].u.preg), 0u, 0x25u)); return true;
        case MI_RV32_XOR:  emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), rnum(ins->ops[0].u.preg), 0u, 0x26u)); return true;
        case MI_RV32_SLT:  emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), rnum(ins->ops[0].u.preg), 0u, 0x2Au)); return true;
        case MI_RV32_SLTU: emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), rnum(ins->ops[0].u.preg), 0u, 0x2Bu)); return true;

        case MI_RV32_SLL:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            0u, (is_64 && ins->width != 4u) ? 0x14u : 0x04u));
            return true;
        case MI_RV32_SRL:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            ins->aux_id == 1u ? 1u : 0u, (is_64 && ins->width != 4u) ? 0x16u : 0x06u));
            return true;
        case MI_RV32_SRA:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            0u, (is_64 && ins->width != 4u) ? 0x17u : 0x07u));
            return true;

        case MI_RV32_SLLI:
        case MI_RV32_SRLI:
        case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm;
            uint32_t rd = rnum(ins->ops[0].u.preg), rt = rnum(ins->ops[1].u.preg);
            uint32_t rs = (ins->op == MI_RV32_SRLI && ins->aux_id == 1u) ? 1u : 0u;
            if (!is_64 || ins->width == 4u) {
                uint32_t fn = (ins->op == MI_RV32_SLLI) ? 0x00u : (ins->op == MI_RV32_SRLI) ? 0x02u : 0x03u;
                emit32(ctx, m_r(0u, rs, rt, rd, sh & 31u, fn));
            } else {
                sh &= 63u;
                bool hi = (sh >= 32u);
                uint32_t fn = (ins->op == MI_RV32_SLLI) ? (hi ? 0x3Cu : 0x38u)
                            : (ins->op == MI_RV32_SRLI) ? (hi ? 0x3Eu : 0x3Au)
                                                        : (hi ? 0x3Fu : 0x3Bu);
                emit32(ctx, m_r(0u, rs, rt, rd, sh & 31u, fn));
            }
            return true;
        }

        case MI_T2_BITOP: {
            uint32_t rd = rnum(ins->ops[0].u.preg);
            uint32_t rs = rnum(ins->ops[1].u.preg);
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0x1Cu, rs, rd, rd, 0u, (is_64 && ins->width != 4u) ? 0x24u : 0x20u));
            } else if (ins->aux_id == 2u) {
                if (is_64 && ins->width == 8u) {
                    emit32(ctx, m_r(0x1Fu, 0u, rs, rd, 0x02u, 0x24u));
                    emit32(ctx, m_r(0x1Fu, 0u, rd, rd, 0x05u, 0x24u));
                } else {
                    emit32(ctx, m_r(0x1Fu, 0u, rs, rd, 0x02u, 0x20u));
                    if (ins->width == 4u) emit32(ctx, m_r(0u, 1u, rd, rd, 16u, 0x02u));
                }
            }
            return true;
        }

        case MI_RV32_ANDI:  emit32(ctx, m_i(0x0Cu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_ORI:   emit32(ctx, m_i(0x0Du, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_XORI:  emit32(ctx, m_i(0x0Eu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_SLTI:  emit32(ctx, m_i(0x0Au, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_SLTIU: emit32(ctx, m_i(0x0Bu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_SEQZ:  emit32(ctx, m_i(0x0Bu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 1)); return true;
        case MI_RV32_SNEZ:  emit32(ctx, m_r(0u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0u, 0x2Bu)); return true;

        case MI_RV32_FENCE:
            if ((PirMemOrder)ins->aux_id != PIR_ORDER_NONE && (PirMemOrder)ins->aux_id != PIR_ORDER_RELAXED) {
                emit32(ctx, 0x0000000Fu);
            }
            return true;

        case MI_RV32_ATOMIC_RMW: {
            uint32_t rd  = rnum(ins->ops[0].u.preg);
            uint32_t ptr = rnum(ins->ops[1].u.preg);
            uint32_t val = rnum(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            emit32(ctx, 0x0000000Fu);
            if ((is_64 && ins->width == 8u) || ins->width == 4u) {
                bool w64 = (is_64 && ins->width == 8u);
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, m_i(w64 ? 0x34u : 0x30u, ptr, rd, 0));
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, w64 ? 0x2Du : 0x21u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, w64 ? 0x2Fu : 0x23u)); break;
                    case PIR_RMW_AND:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x24u)); break;
                    case PIR_RMW_OR:   emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x25u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x26u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, m_r(0u, val, 0u, 24u, 0u, add_fn)); break;
                    default: break;
                }
                emit32(ctx, m_i(w64 ? 0x3Cu : 0x38u, ptr, 24u, 0));
                int32_t offs = (int32_t)(((int64_t)lp - (int64_t)(cur_pos(ctx) + 4u)) >> 2);
                emit32(ctx, m_i(4u, 24u, 0u, offs));
                emit32(ctx, 0u);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, m_i(addi_op, 0u, 1u, -4));
                emit32(ctx, m_r(0u, ptr, 1u, 14u, 0u, 0x24u));
                emit32(ctx, m_i(0x0Cu, ptr, 15u, 3));
                if (target->is_big_endian) emit32(ctx, m_i(0x0Eu, 15u, 15u, (int32_t)(4u - ins->width)));
                emit32(ctx, m_r(0u, 0u, 15u, 15u, 3u, 0x00u));
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, m_i(0x30u, 14u, rd, 0));
                emit32(ctx, m_r(0u, 15u, rd, 24u, 0u, 0x06u));
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x21u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x23u)); break;
                    case PIR_RMW_AND:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x24u)); break;
                    case PIR_RMW_OR:   emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x25u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x26u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, m_r(0u, val, 0u, 24u, 0u, 0x21u)); break;
                    default: break;
                }
                emit32(ctx, m_i(0x0Cu, 24u, 24u, (int32_t)wmask));
                emit32(ctx, m_r(0u, 15u, 24u, 24u, 0u, 0x04u));
                emit32(ctx, m_r(0u, 24u, rd, 24u, 0u, 0x26u));
                emit32(ctx, m_r(0u, 15u, 24u, 24u, 0u, 0x06u));
                emit32(ctx, m_i(0x0Cu, 24u, 24u, (int32_t)wmask));
                emit32(ctx, m_r(0u, 15u, 24u, 24u, 0u, 0x04u));
                emit32(ctx, m_r(0u, 24u, rd, 24u, 0u, 0x26u));
                emit32(ctx, m_i(0x38u, 14u, 24u, 0));
                int32_t offs = (int32_t)(((int64_t)lp - (int64_t)(cur_pos(ctx) + 4u)) >> 2);
                emit32(ctx, m_i(4u, 24u, 0u, offs));
                emit32(ctx, 0u);
                emit32(ctx, m_r(0u, 15u, rd, rd, 0u, 0x06u));
                emit32(ctx, m_i(0x0Cu, rd, rd, (int32_t)wmask));
            }
            emit32(ctx, 0x0000000Fu);
            return true;
        }

        case MI_RV32_ATOMIC_CAS: {
            uint32_t r_old = rnum(ins->ops[0].u.preg);
            uint32_t r_ok  = rnum(ins->ops[1].u.preg);
            uint32_t ptr   = rnum(ins->ops[2].u.preg);
            uint32_t exp   = rnum(ins->ops[3].u.preg);
            uint32_t des   = rnum(ins->ops[4].u.preg);
            emit32(ctx, 0x0000000Fu);
            if ((is_64 && ins->width == 8u) || ins->width == 4u) {
                bool w64 = (is_64 && ins->width == 8u);
                uint32_t cmp_exp = exp;
                if (is_64 && !w64) {
                    emit32(ctx, m_r(0u, 0u, exp, 25u, 0u, 0x00u));
                    cmp_exp = 25u;
                }
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, m_i(w64 ? 0x34u : 0x30u, ptr, r_old, 0));
                uint64_t bne_p = cur_pos(ctx);
                emit32(ctx, m_i(5u, r_old, cmp_exp, 0));
                emit32(ctx, 0u);
                emit32(ctx, m_r(0u, des, 0u, 24u, 0u, add_fn));
                emit32(ctx, m_i(w64 ? 0x3Cu : 0x38u, ptr, 24u, 0));
                emit32(ctx, m_i(4u, 24u, 0u, (int32_t)(((int64_t)lp - (int64_t)(cur_pos(ctx) + 4u)) >> 2)));
                emit32(ctx, 0u);
                emit32(ctx, m_i(addi_op, 0u, r_ok, 1));
                emit32(ctx, m_i(4u, 0u, 0u, 2));
                emit32(ctx, 0u);
                uint64_t fail_p = cur_pos(ctx);
                patch32(ctx, bne_p, m_i(5u, r_old, cmp_exp,
                                        (int32_t)(((int64_t)fail_p - (int64_t)(bne_p + 4u)) >> 2)));
                emit32(ctx, m_r(0u, 0u, 0u, r_ok, 0u, add_fn));
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, m_i(addi_op, 0u, 1u, -4));
                emit32(ctx, m_r(0u, ptr, 1u, 14u, 0u, 0x24u));
                emit32(ctx, m_i(0x0Cu, ptr, 15u, 3));
                if (target->is_big_endian) emit32(ctx, m_i(0x0Eu, 15u, 15u, (int32_t)(4u - ins->width)));
                emit32(ctx, m_r(0u, 0u, 15u, 15u, 3u, 0x00u));
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, m_i(0x30u, 14u, r_old, 0));
                emit32(ctx, m_r(0u, 15u, r_old, 24u, 0u, 0x06u));
                emit32(ctx, m_i(0x0Cu, 24u, 24u, (int32_t)wmask));
                emit32(ctx, m_i(0x0Cu, exp, r_ok, (int32_t)wmask));
                uint64_t bne_p = cur_pos(ctx);
                emit32(ctx, m_i(5u, 24u, r_ok, 0));
                emit32(ctx, 0u);
                emit32(ctx, m_r(0u, 24u, des, 24u, 0u, 0x26u));
                emit32(ctx, m_i(0x0Cu, 24u, 24u, (int32_t)wmask));
                emit32(ctx, m_r(0u, 15u, 24u, 24u, 0u, 0x04u));
                emit32(ctx, m_r(0u, 24u, r_old, 24u, 0u, 0x26u));
                emit32(ctx, m_i(0x38u, 14u, 24u, 0));
                emit32(ctx, m_i(4u, 24u, 0u, (int32_t)(((int64_t)lp - (int64_t)(cur_pos(ctx) + 4u)) >> 2)));
                emit32(ctx, 0u);
                emit32(ctx, m_r(0u, 15u, r_old, r_old, 0u, 0x06u));
                emit32(ctx, m_i(0x0Cu, r_old, r_old, (int32_t)wmask));
                emit32(ctx, m_i(addi_op, 0u, r_ok, 1));
                emit32(ctx, m_i(4u, 0u, 0u, 3));
                emit32(ctx, 0u);
                uint64_t fail_p = cur_pos(ctx);
                patch32(ctx, bne_p, m_i(5u, 24u, r_ok,
                                        (int32_t)(((int64_t)fail_p - (int64_t)(bne_p + 4u)) >> 2)));
                emit32(ctx, m_r(0u, 24u, 0u, r_old, 0u, add_fn));
                emit32(ctx, m_r(0u, 0u, 0u, r_ok, 0u, add_fn));
            }
            emit32(ctx, 0x0000000Fu);
            return true;
        }

        case MI_RV32_FMV_RR: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) {
                if (is_64 && ins->width == 16u) emit32(ctx, m_msa_move_v(d, s));
                else                            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, s, d, 0x06u));
            }
            return true;
        }
        case MI_RV32_FMV_W_X:
            emit32(ctx, m_fp((!is_64 || ins->width == 4u) ? 4u : 5u,
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0u, 0u));
            return true;
        case MI_RV32_FMV_X_W:
            emit32(ctx, m_fp((!is_64 || ins->width == 4u) ? 0u : 1u,
                             rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg), 0u, 0u));
            return true;
        case MI_RV32_LOAD_IMM_F64: {
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint32_t fd   = rnum(ins->ops[0].u.preg);
            if (is_64) {
                if (bits == 0u) {
                    emit32(ctx, m_fp(5u, 0u, fd, 0u, 0u));
                } else {
                    enc_li64(ctx, 1u, ins->ops[1].u.imm);
                    emit32(ctx, m_fp(5u, 1u, fd, 0u, 0u));
                }
            } else {
                if (bits == 0u) {
                    emit32(ctx, m_fp(4u, 0u, fd, 0u, 0u));
                    emit32(ctx, m_fp(7u, 0u, fd, 0u, 0u));
                } else {
                    uint32_t csym = intern_f64_const(ctx, bits);
                    enc_ldc1_sym(ctx, fd, csym);
                }
            }
            return true;
        }

        case MI_T2_MUL_WIDE:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[3].u.preg), 0u, 0u,
                            is_64 ? (ins->is_signed ? 0x1Cu : 0x1Du)
                                  : (ins->is_signed ? 0x18u : 0x19u)));
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x12u));
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[1].u.preg), 0u, 0x10u));
            return true;

        case MI_T2_EXT: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (ins->is_signed && ins->width == 1u)                emit32(ctx, m_r(0x1Fu, 0u, s, d, 0x10u, 0x20u));
            else if (ins->is_signed && ins->width == 2u)           emit32(ctx, m_r(0x1Fu, 0u, s, d, 0x18u, 0x20u));
            else if (is_64 && !ins->is_signed && ins->width == 4u) emit32(ctx, m_r(0x1Fu, s, d, 31u, 0u, 0x03u));
            else emit32(ctx, m_i(0x0Cu, s, d, (int32_t)(ins->width == 1u ? 0xFFu : 0xFFFFu)));
            return true;
        }

        case MI_T2_SELECT: {
            uint32_t d = rnum(ins->ops[0].u.preg), c = rnum(ins->ops[1].u.preg);
            uint32_t tv = rnum(ins->ops[2].u.preg), fv = rnum(ins->ops[3].u.preg);
            if (d == tv) {
                if (d != fv) emit32(ctx, m_r(0u, fv, c, d, 0u, 0x0Au));
            } else if (d == fv) {
                emit32(ctx, m_r(0u, tv, c, d, 0u, 0x0Bu));
            } else if (d == c) {
                emit32(ctx, m_r(0u, c, 0u, 1u, 0u, add_fn));
                emit32(ctx, m_r(0u, fv, 0u, d, 0u, add_fn));
                emit32(ctx, m_r(0u, tv, 1u, d, 0u, 0x0Bu));
            } else {
                emit32(ctx, m_r(0u, fv, 0u, d, 0u, add_fn));
                emit32(ctx, m_r(0u, tv, c, d, 0u, 0x0Bu));
            }
            return true;
        }

        case MI_T2_FSELECT: {
            uint32_t d = rnum(ins->ops[0].u.preg), c = rnum(ins->ops[1].u.preg);
            uint32_t tv = rnum(ins->ops[2].u.preg), fv = rnum(ins->ops[3].u.preg);
            uint32_t fmt = (ins->width == 4u) ? 16u : 17u;
            if (d == tv) {
                if (d != fv) emit32(ctx, m_fp(fmt, c, fv, d, 0x12u));
            } else if (d == fv) {
                emit32(ctx, m_fp(fmt, c, tv, d, 0x13u));
            } else {
                emit32(ctx, m_fp(fmt, 0u, fv, d, 0x06u));
                emit32(ctx, m_fp(fmt, c, tv, d, 0x13u));
            }
            return true;
        }

        case MI_T2_BCI: {
            uint32_t rs1 = rnum(ins->ops[0].u.preg);
            int32_t imm = (int32_t)ins->ops[1].u.imm;
            MCond mc = ins->ops[2].u.cond;
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            bool is_u = (mc == MCOND_CC || mc == MCOND_CS);
            bool want_ne = (mc == MCOND_LT || mc == MCOND_CC);
            emit32(ctx, m_i(is_u ? 0x0Bu : 0x0Au, rs1, 1u, imm));
            enc_bcc(ctx, want_ne ? MCOND_NE : MCOND_EQ, 1u, 0u, dst_b);
            return true;
        }

        case MI_T2_FBC: {
            static const uint32_t FCMP_FN[4] = { 0x32u, 0x33u, 0x34u, 0x36u };
            uint32_t fa = rnum(ins->ops[0].u.preg), fb = rnum(ins->ops[1].u.preg);
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            uint32_t fmt = (ins->width == 4u) ? 16u : 17u;
            MipsFbcPlan fp = mips_plan_fbc(ins->ops[2].u.cond, ins->aux_id != 0u);
            emit32(ctx, m_fp(fmt, fp.swap ? fa : fb, fp.swap ? fb : fa, 0u, FCMP_FN[fp.op]));
            uint32_t br  = fp.on_true ? 0x45010000u : 0x45000000u;
            uint32_t inv = fp.on_true ? 0x45000000u : 0x45010000u;
            enc_br16_block(ctx, br, inv, dst_b);
            return true;
        }

        case MI_RV32_FADD:  emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x00u)); return true;
        case MI_RV32_FSUB:  emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x01u)); return true;
        case MI_RV32_FMUL:  emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x02u)); return true;
        case MI_RV32_FDIV:  emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x03u)); return true;
        case MI_RV32_FSQRT: emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x04u)); return true;
        case MI_RV32_FABS:  emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x05u)); return true;
        case MI_RV32_FNEG:  emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x07u)); return true;

        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE: {
            uint32_t fn = ((ins->aux_id & 2u) != 0u) ? 0x33u
                        : (ins->op == MI_RV32_FEQ) ? 0x32u
                        : (ins->op == MI_RV32_FLT) ? 0x34u : 0x36u;
            uint32_t rd = rnum(ins->ops[0].u.preg);
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), 0u, fn));
            emit32(ctx, m_r(0u, 0u, 0u, rd, 0u, add_fn));
            emit32(ctx, m_i(addi_op, 0u, 1u, 1));
            emit32(ctx, m_r(0u, 1u, ((ins->aux_id & 1u) != 0u) ? 0u : 1u, rd, 0u, 0x01u));
            return true;
        }

        case MI_RV32_FCVT_S_D: emit32(ctx, m_fp(17u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x20u)); return true;
        case MI_RV32_FCVT_D_S: emit32(ctx, m_fp(16u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x21u)); return true;

        case MI_RV32_FCVT_F_W: {
            uint32_t fd = rnum(ins->ops[0].u.preg), rs = rnum(ins->ops[1].u.preg);
            if (is_64) {
                bool i64 = (ins->aux_width == 8u);
                emit32(ctx, m_fp(i64 ? 5u : 4u, rs, 23u, 0u, 0u));
                emit32(ctx, m_fp(i64 ? 21u : 20u, 0u, 23u, fd, ins->width == 4u ? 0x20u : 0x21u));
            } else {
                emit32(ctx, m_fp(4u, rs, 18u, 0u, 0u));
                emit32(ctx, m_fp(20u, 0u, 18u, fd, ins->width == 4u ? 0x20u : 0x21u));
            }
            return true;
        }

        case MI_RV32_FCVT_F_WU: {
            uint32_t fd = rnum(ins->ops[0].u.preg), rs = rnum(ins->ops[1].u.preg);
            if (is_64) {
                uint32_t cvt_fn = (ins->width == 4u) ? 0x20u : 0x21u;
                uint32_t fmt = (ins->width == 4u) ? 16u : 17u;
                if (ins->aux_width != 8u) {
                    emit32(ctx, m_r(0x1Fu, rs, 1u, 31u, 0u, 0x03u));
                    emit32(ctx, m_fp(5u, 1u, 23u, 0u, 0u));
                    emit32(ctx, m_fp(21u, 0u, 23u, fd, cvt_fn));
                } else {
                    uint64_t bgez_p = cur_pos(ctx);
                    emit32(ctx, m_i(1u, rs, 1u, 0));
                    emit32(ctx, 0u);
                    emit32(ctx, m_r(0u, 0u, rs, 1u, 1u, 0x3Au));
                    emit32(ctx, m_i(0x0Cu, rs, 24u, 1));
                    emit32(ctx, m_r(0u, 1u, 24u, 1u, 0u, 0x25u));
                    emit32(ctx, m_fp(5u, 1u, 23u, 0u, 0u));
                    emit32(ctx, m_fp(21u, 0u, 23u, fd, cvt_fn));
                    emit32(ctx, m_fp(fmt, fd, fd, fd, 0x00u));
                    emit32(ctx, m_i(4u, 0u, 0u, 3));
                    emit32(ctx, 0u);
                    uint64_t pos_lbl = cur_pos(ctx);
                    patch32(ctx, bgez_p, m_i(1u, rs, 1u, (int32_t)(((int64_t)pos_lbl - (int64_t)(bgez_p + 4u)) >> 2)));
                    emit32(ctx, m_fp(5u, rs, 23u, 0u, 0u));
                    emit32(ctx, m_fp(21u, 0u, 23u, fd, cvt_fn));
                }
            } else {
                uint32_t csym = intern_f64_const(ctx, UINT64_C(0x41F0000000000000));
                emit32(ctx, m_fp(4u, rs, 18u, 0u, 0u));
                emit32(ctx, m_fp(20u, 0u, 18u, fd, 0x21u));
                uint64_t bgez_p = cur_pos(ctx);
                emit32(ctx, m_i(1u, rs, 1u, 0));
                emit32(ctx, 0u);
                enc_ldc1_sym(ctx, 18u, csym);
                emit32(ctx, m_fp(17u, 18u, fd, fd, 0x00u));
                uint64_t skip_p = cur_pos(ctx);
                patch32(ctx, bgez_p, m_i(1u, rs, 1u, (int32_t)(((int64_t)skip_p - (int64_t)(bgez_p + 4u)) >> 2)));
                if (ins->width == 4u) emit32(ctx, m_fp(17u, 0u, fd, fd, 0x20u));
            }
            return true;
        }

        case MI_RV32_FCVT_W_F: {
            uint32_t rd = rnum(ins->ops[0].u.preg), fs = rnum(ins->ops[1].u.preg);
            if (is_64) {
                bool i64 = (ins->aux_width == 8u);
                emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, fs, 23u, i64 ? 0x09u : 0x0Du));
                emit32(ctx, m_fp(i64 ? 1u : 0u, rd, 23u, 0u, 0u));
            } else {
                emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, fs, 18u, 0x0Du));
                emit32(ctx, m_fp(0u, rd, 18u, 0u, 0u));
            }
            return true;
        }

        case MI_RV32_FCVT_WU_F: {
            uint32_t rd = rnum(ins->ops[0].u.preg), fs = rnum(ins->ops[1].u.preg);
            if (is_64) {
                if (ins->aux_width != 8u) {
                    emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, fs, 23u, 0x09u));
                    emit32(ctx, m_fp(1u, rd, 23u, 0u, 0u));
                    emit32(ctx, m_r(0u, 0u, rd, rd, 0u, 0x00u));
                } else {
                    if (ins->width == 4u) emit32(ctx, m_fp(16u, 0u, fs, 23u, 0x21u));
                    else                  emit32(ctx, m_fp(17u, 0u, fs, 23u, 0x06u));
                    enc_li64(ctx, 1u, (int64_t)UINT64_C(0x43E0000000000000));
                    emit32(ctx, m_fp(5u, 1u, 22u, 0u, 0u));
                    emit32(ctx, m_fp(17u, 22u, 23u, 0u, 0x34u));
                    uint64_t bc_p = cur_pos(ctx);
                    emit32(ctx, 0x45010000u);
                    emit32(ctx, 0u);
                    emit32(ctx, m_fp(17u, 22u, 23u, 23u, 0x01u));
                    emit32(ctx, m_fp(17u, 0u, 23u, 23u, 0x09u));
                    emit32(ctx, m_fp(1u, rd, 23u, 0u, 0u));
                    emit32(ctx, m_i(0x19u, 0u, 1u, 1));
                    emit32(ctx, m_r(0u, 0u, 1u, 1u, 31u, 0x3Cu));
                    emit32(ctx, m_r(0u, rd, 1u, rd, 0u, 0x26u));
                    emit32(ctx, m_i(4u, 0u, 0u, 3));
                    emit32(ctx, 0u);
                    uint64_t lo_p = cur_pos(ctx);
                    patch32(ctx, bc_p, 0x45010000u | ((uint32_t)(((int64_t)lo_p - (int64_t)(bc_p + 4u)) >> 2) & 0xFFFFu));
                    emit32(ctx, m_fp(17u, 0u, 23u, 23u, 0x09u));
                    emit32(ctx, m_fp(1u, rd, 23u, 0u, 0u));
                }
            } else {
                uint32_t csym = intern_f64_const(ctx, UINT64_C(0x41E0000000000000));
                if (ins->width == 4u) emit32(ctx, m_fp(16u, 0u, fs, 18u, 0x21u));
                else                  emit32(ctx, m_fp(17u, 0u, fs, 18u, 0x06u));
                enc_ldc1_sym(ctx, 16u, csym);
                emit32(ctx, m_fp(17u, 16u, 18u, 0u, 0x34u));
                uint64_t bc_p = cur_pos(ctx);
                emit32(ctx, 0x45010000u);
                emit32(ctx, 0u);
                emit32(ctx, m_fp(17u, 16u, 18u, 18u, 0x01u));
                emit32(ctx, m_fp(17u, 0u, 18u, 18u, 0x0Du));
                emit32(ctx, m_fp(0u, rd, 18u, 0u, 0u));
                emit32(ctx, m_i(0x0Fu, 0u, 1u, (int32_t)0x8000u));
                emit32(ctx, m_r(0u, rd, 1u, rd, 0u, 0x26u));
                uint64_t done_b = cur_pos(ctx);
                emit32(ctx, m_i(4u, 0u, 0u, 0));
                emit32(ctx, 0u);
                uint64_t lo_p = cur_pos(ctx);
                patch32(ctx, bc_p, 0x45010000u | ((uint32_t)(((int64_t)lo_p - (int64_t)(bc_p + 4u)) >> 2) & 0xFFFFu));
                emit32(ctx, m_fp(17u, 0u, 18u, 18u, 0x0Du));
                emit32(ctx, m_fp(0u, rd, 18u, 0u, 0u));
                uint64_t done_p = cur_pos(ctx);
                patch32(ctx, done_b, m_i(4u, 0u, 0u, (int32_t)(((int64_t)done_p - (int64_t)(done_b + 4u)) >> 2)));
            }
            return true;
        }

        case MI_RV32_J: {
            uint32_t tgt = redir_blk(ctx, ins->ops[0].u.block_id);
            if (!ctx->need_branch_relax) {
                uint64_t pos = cur_pos(ctx);
                emit32(ctx, m_i(4u, 0u, 0u, 0));
                emit32(ctx, 0u);
                add_fixup(ctx, MIPS_FIX_BR16, pos, tgt, 0u);
            } else {
                uint64_t pos = cur_pos(ctx);
                emit32(ctx, 0x08000000u);
                emit32(ctx, 0u);
                add_fixup(ctx, MIPS_FIX_J26, pos, tgt, 0u);
            }
            return true;
        }

        case MI_RV32_BCC:
            enc_bcc(ctx, ins->ops[0].u.cond, rnum(ins->ops[1].u.preg),
                    rnum(ins->ops[2].u.preg), redir_blk(ctx, ins->ops[3].u.block_id));
            return true;

        case MI_RV32_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[0].u.sym.name, false);
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, 0x0C000000u);
            pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos, sym, R_MIPS_26, 0);
            emit32(ctx, 0u);
            return true;
        }

        case MI_RV32_CALL_IND:
            emit32(ctx, m_r(0u, rnum(ins->ops[0].u.preg), 0u, 31u, 0u, 0x09u));
            emit32(ctx, 0u);
            return true;

        case MI_RV32_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            uint32_t rv    = rnum(ins->ops[0].u.preg);
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            if (!is_64) {
                uint32_t idx_r = 24u;
                if (jt->min_val == 0) {
                    idx_r = rv;
                } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                    emit32(ctx, m_i(0x09u, rv, 24u, (int32_t)(-jt->min_val)));
                } else {
                    enc_li32(ctx, 25u, jt->min_val);
                    emit32(ctx, m_r(0u, rv, 25u, 24u, 0u, 0x23u));
                }
                if (!ctx->need_branch_relax && jt->num_entries <= 32767u) {
                    emit32(ctx, m_i(0x0Bu, idx_r, 1u, (int32_t)jt->num_entries));
                    uint64_t beq_p = cur_pos(ctx);
                    emit32(ctx, m_i(4u, 1u, 0u, 0));
                    emit32(ctx, m_r(0u, 0u, idx_r, 24u, 2u, 0x00u));
                    add_fixup(ctx, MIPS_FIX_BR16, beq_p, def_b, 0u);
                } else {
                    if (jt->min_val == 0) emit32(ctx, m_r(0u, rv, 0u, 24u, 0u, 0x21u));
                    enc_li32(ctx, 25u, (int64_t)jt->num_entries);
                    enc_bcc(ctx, MCOND_CS, 24u, 25u, def_b);
                    emit32(ctx, m_r(0u, 0u, 24u, 24u, 2u, 0x00u));
                }
                enc_sym_hi_lo(ctx, 25u, ctx->jt_syms[jt_id], 0, R_MIPS_HI16, R_MIPS_LO16);
                emit32(ctx, m_r(0u, 25u, 24u, 24u, 0u, 0x21u));
                emit32(ctx, m_i(0x23u, 24u, 1u, 0));
                emit32(ctx, m_r(0u, 25u, 1u, 1u, 0u, 0x21u));
                emit32(ctx, m_r(0u, 1u, 0u, 0u, 0u, 0x08u));
                emit32(ctx, 0u);
            } else {
                if (jt->min_val == 0) {
                    emit32(ctx, m_r(0u, rv, 0u, 24u, 0u, 0x2Du));
                } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                    emit32(ctx, m_i(0x19u, rv, 24u, (int32_t)(-jt->min_val)));
                } else {
                    enc_li64(ctx, 25u, jt->min_val);
                    emit32(ctx, m_r(0u, rv, 25u, 24u, 0u, 0x2Fu));
                }
                enc_li64(ctx, 25u, (int64_t)jt->num_entries);
                enc_bcc(ctx, MCOND_CS, 24u, 25u, def_b);
                enc_sym_hi_lo(ctx, 25u, ctx->jt_syms[jt_id], 0, R_MIPS_HI16, R_MIPS_LO16);
                emit32(ctx, m_r(0u, 0u, 24u, 24u, 2u, 0x38u));
                emit32(ctx, m_r(0u, 25u, 24u, 24u, 0u, 0x2Du));
                emit32(ctx, m_i(0x23u, 24u, 1u, 0));
                emit32(ctx, m_r(0u, 25u, 1u, 1u, 0u, 0x2Du));
                emit32(ctx, m_r(0u, 1u, 0u, 0u, 0u, 0x08u));
                emit32(ctx, 0u);
            }
            return true;
        }

        case MI_RV32_RET:
            emit32(ctx, 0x03E00008u);
            emit32(ctx, 0u);
            return true;

        case MI_RV32_UNIMP:
            emit32(ctx, 0x0000000Du);
            return true;

        case MI_VEC_LD:
            if (!is_64) return false;
            {
                uint32_t wd = rnum(ins->ops[0].u.preg);
                uint32_t base = rnum(ins->ops[1].u.preg);
                int64_t disp = ins->ops[2].u.imm;
                if (ins->width == 8u) {
                    uint32_t breg = base;
                    int64_t d = disp;
                    if (ins->aux_id != 0u) {
                        if (!mips64_unaligned_8b_disp_fits(d)) {
                            if (d >= -32768 && d <= 32767) {
                                emit32(ctx, m_i(0x19u, base, 24u, (int32_t)d));
                            } else {
                                enc_li64(ctx, 24u, d);
                                emit32(ctx, m_r(0u, base, 24u, 24u, 0u, 0x2Du));
                            }
                            breg = 24u;
                            d = 0;
                        }
                        int64_t l_off = 0, r_off = 0;
                        mips64_unaligned_8b_offsets(target->is_big_endian, d, &l_off, &r_off);
                        emit32(ctx, m_i(0x1Au, breg, 1u, (int32_t)l_off));
                        emit32(ctx, m_i(0x1Bu, breg, 1u, (int32_t)r_off));
                    } else {
                        if (d < -32768 || d > 32767) {
                            enc_li64(ctx, 1u, d);
                            emit32(ctx, m_r(0u, base, 1u, 1u, 0u, 0x2Du));
                            breg = 1u;
                            d = 0;
                        }
                        emit32(ctx, m_i(0x37u, breg, 1u, (int32_t)d));
                    }
                    emit32(ctx, m_msa_elm(4u, 3u, 0u, 1u, wd));
                    if (target->is_big_endian && ins->arr != MARR_2D) {
                        enc_msa_be_swap(ctx, ins->arr, wd, wd);
                    }
                } else {
                    uint32_t df = mips64_msa_arr_df(ins->arr);
                    if (mips64_msa_mi10_fits(disp, df)) {
                        emit32(ctx, m_msa_mi10(false, df, wd, base, disp));
                    } else {
                        if (disp >= -32768 && disp <= 32767) {
                            emit32(ctx, m_i(0x19u, base, 1u, (int32_t)disp));
                        } else {
                            enc_li64(ctx, 1u, disp);
                            emit32(ctx, m_r(0u, base, 1u, 1u, 0u, 0x2Du));
                        }
                        emit32(ctx, m_msa_mi10(false, df, wd, 1u, 0));
                    }
                }
                return true;
            }

        case MI_VEC_ST:
            if (!is_64) return false;
            {
                uint32_t ws = rnum(ins->ops[0].u.preg);
                uint32_t base = rnum(ins->ops[1].u.preg);
                int64_t disp = ins->ops[2].u.imm;
                if (ins->width == 8u) {
                    uint32_t breg = base;
                    int64_t d = disp;
                    bool disp_ok = (ins->aux_id != 0u)
                                   ? mips64_unaligned_8b_disp_fits(d)
                                   : (d >= -32768 && d <= 32767);
                    if (!disp_ok) {
                        if (d >= -32768 && d <= 32767) {
                            emit32(ctx, m_i(0x19u, base, 24u, (int32_t)d));
                        } else {
                            enc_li64(ctx, 24u, d);
                            emit32(ctx, m_r(0u, base, 24u, 24u, 0u, 0x2Du));
                        }
                        breg = 24u;
                        d = 0;
                    }
                    if (target->is_big_endian && ins->arr != MARR_2D) {
                        enc_msa_be_swap(ctx, ins->arr, 23u, ws);
                        emit32(ctx, m_msa_elm(2u, 3u, 0u, 23u, 1u));
                    } else {
                        emit32(ctx, m_msa_elm(2u, 3u, 0u, ws, 1u));
                    }
                    if (ins->aux_id != 0u) {
                        int64_t l_off = 0, r_off = 0;
                        mips64_unaligned_8b_offsets(target->is_big_endian, d, &l_off, &r_off);
                        emit32(ctx, m_i(0x2Cu, breg, 1u, (int32_t)l_off));
                        emit32(ctx, m_i(0x2Du, breg, 1u, (int32_t)r_off));
                    } else {
                        emit32(ctx, m_i(0x3Fu, breg, 1u, (int32_t)d));
                    }
                } else {
                    uint32_t df = mips64_msa_arr_df(ins->arr);
                    if (mips64_msa_mi10_fits(disp, df)) {
                        emit32(ctx, m_msa_mi10(true, df, ws, base, disp));
                    } else {
                        if (disp >= -32768 && disp <= 32767) {
                            emit32(ctx, m_i(0x19u, base, 1u, (int32_t)disp));
                        } else {
                            enc_li64(ctx, 1u, disp);
                            emit32(ctx, m_r(0u, base, 1u, 1u, 0u, 0x2Du));
                        }
                        emit32(ctx, m_msa_mi10(true, df, ws, 1u, 0));
                    }
                }
                return true;
            }

        case MI_VEC_ZERO:
            if (!is_64) return false;
            emit32(ctx, m_msa_ldi_b(rnum(ins->ops[0].u.preg), 0));
            return true;

        case MI_VEC_SPLAT:
            if (!is_64) return false;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                uint32_t wd = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
                if (ins->aux_id != 0u) emit32(ctx, m_msa_elm(1u, df, 0u, s, wd));
                else                   emit32(ctx, m_msa_2r(0x300u + df, s, wd));
                return true;
            }

        case MI_VEC_EXTRACT:
            if (!is_64) return false;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
                uint32_t lane = (uint32_t)ins->ops[2].u.imm;
                if (ins->aux_id != 0u)               emit32(ctx, m_msa_elm(1u, df, lane, s, d));
                else if (df == 3u || ins->is_signed) emit32(ctx, m_msa_elm(2u, df, lane, s, d));
                else                                 emit32(ctx, m_msa_elm(3u, df, lane, s, d));
                return true;
            }

        case MI_VEC_INSERT:
            if (!is_64) return false;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg), e = rnum(ins->ops[2].u.preg);
                uint32_t lane = (uint32_t)ins->ops[3].u.imm;
                if (ins->aux_id != 0u) {
                    emit32(ctx, m_fp(df == 3u ? 1u : 0u, 1u, e, 0u, 0u));
                    if (d != s) emit32(ctx, m_msa_move_v(d, s));
                    emit32(ctx, m_msa_elm(4u, df, lane, 1u, d));
                } else {
                    if (d != s) emit32(ctx, m_msa_move_v(d, s));
                    emit32(ctx, m_msa_elm(4u, df, lane, e, d));
                }
                return true;
            }

        case MI_VEC_SHUFFLE:
            if (!is_64) return false;
            enc_li64(ctx, 1u, ins->ops[3].u.imm);
            emit32(ctx, m_msa_elm(4u, 3u, 0u, 1u, 23u));
            enc_li64(ctx, 1u, ins->ops[4].u.imm);
            emit32(ctx, m_msa_elm(4u, 3u, 1u, 1u, 23u));
            emit32(ctx, m_msa_3r(0u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 23u, 0x15u));
            emit32(ctx, m_msa_move_v(rnum(ins->ops[0].u.preg), 23u));
            return true;

        case MI_VEC_ADD:
            if (!is_64) return false;
            emit32(ctx, m_msa_3r(0u, mips64_msa_arr_df(ins->arr), rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x0Eu));
            return true;
        case MI_VEC_SUB:
            if (!is_64) return false;
            emit32(ctx, m_msa_3r(1u, mips64_msa_arr_df(ins->arr), rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x0Eu));
            return true;
        case MI_VEC_MUL:
            if (!is_64) return false;
            emit32(ctx, m_msa_3r(0u, mips64_msa_arr_df(ins->arr), rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x12u));
            return true;
        case MI_VEC_NEG:
            if (!is_64) return false;
            emit32(ctx, m_msa_ldi_b(23u, 0));
            emit32(ctx, m_msa_3r(1u, mips64_msa_arr_df(ins->arr), rnum(ins->ops[1].u.preg), 23u, rnum(ins->ops[0].u.preg), 0x0Eu));
            return true;

        case MI_VEC_AND: if (!is_64) return false; emit32(ctx, m_msa_vec(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg))); return true;
        case MI_VEC_OR:  if (!is_64) return false; emit32(ctx, m_msa_vec(1u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg))); return true;
        case MI_VEC_XOR: if (!is_64) return false; emit32(ctx, m_msa_vec(3u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg))); return true;

        case MI_VEC_SHL: if (!is_64) return false; emit32(ctx, m_msa_3r(0u, mips64_msa_arr_df(ins->arr), rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x0Du)); return true;
        case MI_VEC_SAR: if (!is_64) return false; emit32(ctx, m_msa_3r(1u, mips64_msa_arr_df(ins->arr), rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x0Du)); return true;
        case MI_VEC_SHR: if (!is_64) return false; emit32(ctx, m_msa_3r(2u, mips64_msa_arr_df(ins->arr), rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x0Du)); return true;

        case MI_VEC_CMP:
            if (!is_64) return false;
            {
                uint32_t df = mips64_msa_arr_df(ins->arr);
                uint32_t wd = rnum(ins->ops[0].u.preg);
                uint32_t wa = rnum(ins->ops[1].u.preg);
                uint32_t wb = rnum(ins->ops[2].u.preg);
                switch ((unsigned)ins->ops[3].u.cond) {
                    case MCOND_EQ: emit32(ctx, m_msa_3r(0u, df, wb, wa, wd, 0x0Fu)); break;
                    case MCOND_NE:
                        emit32(ctx, m_msa_3r(0u, df, wb, wa, wd, 0x0Fu));
                        emit32(ctx, m_msa_vec(2u, wd, wd, wd));
                        break;
                    case MCOND_LT: emit32(ctx, m_msa_3r(2u, df, wb, wa, wd, 0x0Fu)); break;
                    case MCOND_LE: emit32(ctx, m_msa_3r(4u, df, wb, wa, wd, 0x0Fu)); break;
                    case MCOND_GT: emit32(ctx, m_msa_3r(2u, df, wa, wb, wd, 0x0Fu)); break;
                    case MCOND_GE: emit32(ctx, m_msa_3r(4u, df, wa, wb, wd, 0x0Fu)); break;
                    case MCOND_CC: emit32(ctx, m_msa_3r(3u, df, wb, wa, wd, 0x0Fu)); break;
                    case MCOND_LS: emit32(ctx, m_msa_3r(5u, df, wb, wa, wd, 0x0Fu)); break;
                    case MCOND_HI: emit32(ctx, m_msa_3r(3u, df, wa, wb, wd, 0x0Fu)); break;
                    case MCOND_CS: emit32(ctx, m_msa_3r(5u, df, wa, wb, wd, 0x0Fu)); break;
                    default:       emit32(ctx, m_msa_3r(0u, df, wb, wa, wd, 0x0Fu)); break;
                }
                return true;
            }

        case MI_VEC_SELECT:
            if (!is_64) return false;
            {
                uint32_t d = rnum(ins->ops[0].u.preg), mk = rnum(ins->ops[1].u.preg);
                uint32_t tv = rnum(ins->ops[2].u.preg), fv = rnum(ins->ops[3].u.preg);
                if (d != fv && d != tv) {
                    if (d != mk) emit32(ctx, m_msa_move_v(d, mk));
                    emit32(ctx, m_msa_vec(6u, tv, fv, d));
                } else {
                    emit32(ctx, m_msa_move_v(23u, mk));
                    emit32(ctx, m_msa_vec(6u, tv, fv, 23u));
                    emit32(ctx, m_msa_move_v(d, 23u));
                }
                return true;
            }

        case MI_VEC_FADD:  if (!is_64) return false; emit32(ctx, m_msa_3rf(0u, ins->arr == MARR_2D ? 1u : 0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x1Bu)); return true;
        case MI_VEC_FSUB:  if (!is_64) return false; emit32(ctx, m_msa_3rf(1u, ins->arr == MARR_2D ? 1u : 0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x1Bu)); return true;
        case MI_VEC_FMUL:  if (!is_64) return false; emit32(ctx, m_msa_3rf(2u, ins->arr == MARR_2D ? 1u : 0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x1Bu)); return true;
        case MI_VEC_FDIV:  if (!is_64) return false; emit32(ctx, m_msa_3rf(3u, ins->arr == MARR_2D ? 1u : 0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x1Bu)); return true;
        case MI_VEC_FNEG:  if (!is_64) return false; emit32(ctx, m_msa_bit_sign(5u, ins->arr == MARR_2D, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg))); return true;
        case MI_VEC_FABS:  if (!is_64) return false; emit32(ctx, m_msa_bit_sign(3u, ins->arr == MARR_2D, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg))); return true;
        case MI_VEC_FSQRT: if (!is_64) return false; emit32(ctx, m_msa_2r(ins->arr == MARR_2D ? 0x327u : 0x326u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg))); return true;

        case MI_VEC_FCMP:
            if (!is_64) return false;
            {
                static const uint32_t VFCMP_SUB4[8] = { 2u, 3u, 3u, 2u, 4u, 5u, 6u, 7u };
                static const uint32_t VFCMP_FN[8]   = { 0x1Au, 0x1Au, 0x1Cu, 0x1Cu, 0x1Au, 0x1Au, 0x1Au, 0x1Au };
                uint32_t df1 = (ins->arr == MARR_2D) ? 1u : 0u;
                uint32_t wd = rnum(ins->ops[0].u.preg);
                uint32_t wa = rnum(ins->ops[1].u.preg);
                uint32_t wb = rnum(ins->ops[2].u.preg);
                Mips64VecFcmpPlan vp = mips64_plan_vec_fcmp(ins->ops[3].u.cond, ins->aux_id != 0u);
                emit32(ctx, m_msa_3rf(VFCMP_SUB4[vp.op], df1, vp.swap ? wa : wb, vp.swap ? wb : wa, wd, VFCMP_FN[vp.op]));
                return true;
            }

        case MI_VEC_CVT:
            if (!is_64) return false;
            {
                uint32_t wd = rnum(ins->ops[0].u.preg), ws = rnum(ins->ops[1].u.preg);
                switch ((PirVecCvtKind)ins->aux_id) {
                    case PIR_VCVT_SEXT_B2H: emit32(ctx, m_msa_clti_s(0u, 23u, ws, 0)); emit32(ctx, m_msa_3r(5u, 0u, ws, 23u, wd, 0x14u)); break;
                    case PIR_VCVT_SEXT_H2W: emit32(ctx, m_msa_clti_s(1u, 23u, ws, 0)); emit32(ctx, m_msa_3r(5u, 1u, ws, 23u, wd, 0x14u)); break;
                    case PIR_VCVT_SEXT_W2D: emit32(ctx, m_msa_clti_s(2u, 23u, ws, 0)); emit32(ctx, m_msa_3r(5u, 2u, ws, 23u, wd, 0x14u)); break;
                    case PIR_VCVT_ZEXT_B2H: emit32(ctx, m_msa_ldi_b(23u, 0));          emit32(ctx, m_msa_3r(5u, 0u, ws, 23u, wd, 0x14u)); break;
                    case PIR_VCVT_ZEXT_H2W: emit32(ctx, m_msa_ldi_b(23u, 0));          emit32(ctx, m_msa_3r(5u, 1u, ws, 23u, wd, 0x14u)); break;
                    case PIR_VCVT_ZEXT_W2D: emit32(ctx, m_msa_ldi_b(23u, 0));          emit32(ctx, m_msa_3r(5u, 2u, ws, 23u, wd, 0x14u)); break;
                    case PIR_VCVT_TRUNC_H2B:   emit32(ctx, m_msa_3r(2u, 0u, ws, ws, wd, 0x14u)); break;
                    case PIR_VCVT_TRUNC_W2H:   emit32(ctx, m_msa_3r(2u, 1u, ws, ws, wd, 0x14u)); break;
                    case PIR_VCVT_TRUNC_D2W:   emit32(ctx, m_msa_3r(2u, 2u, ws, ws, wd, 0x14u)); break;
                    case PIR_VCVT_SITOFP_W2S:  emit32(ctx, m_msa_2r(0x33Cu, ws, wd)); break;
                    case PIR_VCVT_UITOFP_W2S:  emit32(ctx, m_msa_2r(0x33Eu, ws, wd)); break;
                    case PIR_VCVT_SITOFP_D2D:  emit32(ctx, m_msa_2r(0x33Du, ws, wd)); break;
                    case PIR_VCVT_UITOFP_D2D:  emit32(ctx, m_msa_2r(0x33Fu, ws, wd)); break;
                    case PIR_VCVT_FPTOSI_S2W:  emit32(ctx, m_msa_2r(0x322u, ws, wd)); break;
                    case PIR_VCVT_FPTOUI_S2W:  emit32(ctx, m_msa_2r(0x324u, ws, wd)); break;
                    case PIR_VCVT_FPTOSI_D2D:  emit32(ctx, m_msa_2r(0x323u, ws, wd)); break;
                    case PIR_VCVT_FPTOUI_D2D:  emit32(ctx, m_msa_2r(0x325u, ws, wd)); break;
                    case PIR_VCVT_FPEXT_S2D:   emit32(ctx, m_msa_2r(0x333u, ws, wd)); break;
                    case PIR_VCVT_FPTRUNC_D2S: emit32(ctx, m_msa_3rf(8u, 1u, ws, ws, wd, 0x1Bu)); break;
                    case PIR_VCVT_NONE:        break;
                }
                return true;
            }

        case MI_VEC_FROM_GP:
            if (!is_64) return false;
            {
                uint32_t wd = rnum(ins->ops[0].u.preg);
                emit32(ctx, m_msa_elm(4u, 3u, 0u, rnum(ins->ops[1].u.preg), wd));
                if (ins->op_count >= 3u) {
                    emit32(ctx, m_msa_elm(4u, 3u, 1u, rnum(ins->ops[2].u.preg), wd));
                }
                if (target->is_big_endian && ins->arr != MARR_2D) {
                    enc_msa_be_swap(ctx, ins->arr, wd, wd);
                }
                return true;
            }

        case MI_VEC_TO_GP:
            if (!is_64) return false;
            {
                uint32_t rd = rnum(ins->ops[0].u.preg);
                uint32_t ws = rnum(ins->ops[1].u.preg);
                uint32_t word = (uint32_t)ins->ops[2].u.imm & 1u;
                if (target->is_big_endian && ins->arr != MARR_2D) {
                    enc_msa_be_swap(ctx, ins->arr, 23u, ws);
                    emit32(ctx, m_msa_elm(2u, 3u, word, 23u, rd));
                } else {
                    emit32(ctx, m_msa_elm(2u, 3u, word, ws, rd));
                }
                return true;
            }

        case MI_VEC_ABI_COPY:
            if (!is_64) return false;
            {
                uint32_t vr = rnum(ins->ops[0].u.preg);
                uint32_t ar = ins->aux_id & 31u;
                if (ins->aux_width == 0u) {
                    if (vr != ar) emit32(ctx, m_msa_move_v(vr, ar));
                } else {
                    if (ar != vr) emit32(ctx, m_msa_move_v(ar, vr));
                }
                return true;
            }

        default:
            return false;
    }
}

static bool mips_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    if (!pir_obj_std_emit_header(em, mod, target)) return false;
    MipsEncCtx *ctx = (MipsEncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->base.obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool mips_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    MipsEncCtx *ctx = (MipsEncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;

    ctx->cur_sec    = pir_obj_begin_func_section(obj, fn, false, 4u);
    ctx->cur_fn_idx = mf->fn_index;
    pir_obj_fixup_clear(&ctx->fixups);

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += mips_max_inst_words(&blk->insts.data[j], ctx->is_64);
        }
    }
    ctx->need_branch_relax = (total_words > MIPS_BRANCH_RELAX_WORDS);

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
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir = blk_redir;

    PirObjSecSnap snap = pir_obj_snap_take(obj, ctx->cur_sec);
    uint64_t fn_start  = snap.text_len;
    uint32_t fn_sym    = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec,
                                            fn_start, 0u,
                                            pir_obj_bind_from_linkage(fn->linkage), PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    uint32_t *blk_sym = (uint32_t *)malloc((mf->blocks.len + 1u) * sizeof(uint32_t));
    if (!blk_off || !blk_sym) abort();

    bool ok = true;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            pir_obj_snap_restore(obj, &snap);
            if (!ctx->is_64) pir_obj_const_pool_clear(&ctx->f64_pool);
            ctx->need_branch_relax = true;
        }
        for (uint32_t b = 0u; b <= mf->blocks.len; ++b) blk_sym[b] = UINT32_MAX;
        pir_obj_fixup_clear(&ctx->fixups);
        ok = true;

        for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
            if (b > 0u && blk_skip && blk_skip[b]) continue;
            blk_off[b] = cur_pos(ctx);
            uint32_t nl = next_live ? next_live[b] : mf->blocks.len;
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_RV32_J && j + 1u == blk->insts.len &&
                    redir_blk(ctx, ins->ops[0].u.block_id) == nl) {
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
                add_fixup(ctx, MIPS_FIX_JT_ENTRY, ep, redir_blk(ctx, jt->targets[k]), jt_base);
            }
        }

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
            const PirObjFixup *fx = &ctx->fixups.data[fi];
            uint64_t dst = blk_off[fx->target];
            if (fx->kind == (uint32_t)MIPS_FIX_BR16) {
                int64_t diff_bytes = (int64_t)dst - (int64_t)(fx->pos + 4u);
                int64_t diff_words = diff_bytes >> 2;
                if ((diff_bytes & 3) != 0 || diff_words < -32768 || diff_words > 32767) {
                    if (!ctx->need_branch_relax && attempt == 0) {
                        need_retry = true;
                        break;
                    }
                    ok = false;
                    break;
                }
                uint32_t orig = read32(ctx, fx->pos);
                patch32(ctx, fx->pos, (orig & 0xFFFF0000u) | ((uint32_t)(int32_t)diff_words & 0xFFFFu));
            } else if (fx->kind == (uint32_t)MIPS_FIX_J26) {
                if (blk_sym[fx->target] == UINT32_MAX) {
                    char bn[64];
                    snprintf(bn, sizeof(bn), ".LBB_%u_%u", mf->fn_index, fx->target);
                    blk_sym[fx->target] = pir_obj_define_sym(obj, bn, true, ctx->cur_sec,
                                                             dst, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
                }
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, fx->pos, blk_sym[fx->target], R_MIPS_26, 0);
            } else if (fx->kind == (uint32_t)MIPS_FIX_JT_ENTRY) {
                int32_t delta = (int32_t)((int64_t)dst - (int64_t)fx->aux);
                patch32(ctx, fx->pos, (uint32_t)delta);
            }
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(obj, fn_sym, cur_pos(ctx) - fn_start);

    free(blk_off);
    free(blk_sym);
    free(ctx->jt_syms);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir = NULL;
    free(next_live);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool mips_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    MipsEncCtx *ctx = (MipsEncCtx *)em->ctx;
    pir_obj_fixup_free(&ctx->fixups);
    pir_obj_const_pool_free(&ctx->f64_pool);
    return pir_obj_std_emit_footer(em, mod, target);
}

static void mips_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target,
                                  bool is_64) {
    MipsEncCtx *ctx = (MipsEncCtx *)calloc(1u, sizeof(MipsEncCtx));
    if (!ctx) abort();
    ctx->is_64 = is_64;
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, mips_obj_emit_function);
    em->emit_module_header = mips_obj_emit_header;
    em->emit_module_footer = mips_obj_emit_footer;
}

void pir_mips32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    mips_obj_emitter_init(em, obj, target, false);
}

void pir_mips64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    mips_obj_emitter_init(em, obj, target, true);
}
