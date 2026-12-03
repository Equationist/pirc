/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * LoongArch64 (LP64D, 64-bit Little-Endian) Direct ELF64 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "obj/obj.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard LoongArch64 ELF64 relocations */
#define R_LARCH_B26           66u
#define R_LARCH_PCALA_HI20    71u
#define R_LARCH_PCALA_LO12    72u
#define R_LARCH_GOT_PC_HI20   75u
#define R_LARCH_GOT_PC_LO12   76u
#define R_LARCH_TLS_LE_HI20_R 121u
#define R_LARCH_TLS_LE_ADD_R  122u
#define R_LARCH_TLS_LE_LO12_R 123u

/* LoongArch64 reserved asm/encoder temps */
#define LA_ZERO 0u
#define LA_RA   1u
#define LA_TP   2u
#define LA_SP   3u
#define LA_A5   9u
#define LA_T7   19u
#define LA_T8   20u
#define LA_FT12 20u
#define LA_FT13 21u

typedef enum {
    LA64_FIX_B16 = 0,
    LA64_FIX_B26,
    LA64_FIX_JT_REL32,
} La64FixKind;

typedef struct {
    La64FixKind kind;
    uint32_t    sec_idx;
    uint64_t    pos;
    uint32_t    target_b;
    uint32_t    jt_sym;
} La64Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    const PirModule     *mod;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    La64Fixup           *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} La64EncCtx;

/* Map RV32 physical slot indices onto LoongArch64 LP64D architectural register numbers */
static uint32_t gp_num(MPReg r) {
    static const uint8_t MAP[32] = {
        /* 0:zero 1:ra 2:sp 3:u0 4:tp 5..7:t0..t2 */
        0u, 1u, 3u, 21u, 2u, 12u, 13u, 14u,
        /* 8:fp 9:s0 10..17:a0..a7 */
        22u, 23u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u,
        /* 18..25:s1..s8 26..27:s8 28..31:t3..t6 */
        24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u, 31u, 31u, 15u, 16u, 17u, 18u
    };
    return MAP[rv32_reg_num(r) & 31u];
}

static uint32_t fp_num(MPReg r) {
    static const uint8_t MAP[32] = {
        /* 0..7:ft0..ft7(8..15) */
        8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u,
        /* 8..9:fs0..fs1(24..25) 10..17:fa0..fa7(0..7) */
        24u, 25u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u,
        /* 18..23:fs2..fs7(26..31) 24..27:fs7(31) 28..31:ft8..ft11(16..19) */
        26u, 27u, 28u, 29u, 30u, 31u, 31u, 31u, 31u, 31u, 16u, 17u, 18u, 19u
    };
    return MAP[rv32_reg_num(r) & 31u];
}

static uint32_t redir_blk(const La64EncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const La64EncCtx *ctx) { return ctx->obj->secs[ctx->cur_sec].len; }
static void emit32(La64EncCtx *ctx, uint32_t w) { pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, w); }

static void add_fixup(La64EncCtx *ctx, La64FixKind k, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b, uint32_t jt_sym) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        La64Fixup *nf = (La64Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(La64Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    La64Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->jt_sym   = jt_sym;
}

/* ---- Core LoongArch64 instruction format builders ---- */

static uint32_t la_3r(uint32_t op, uint32_t rd, uint32_t rj, uint32_t rk) {
    return op | ((rk & 31u) << 10u) | ((rj & 31u) << 5u) | (rd & 31u);
}
static uint32_t la_4r(uint32_t op, uint32_t vd, uint32_t vj, uint32_t vk, uint32_t va) {
    return op | ((va & 31u) << 15u) | ((vk & 31u) << 10u) | ((vj & 31u) << 5u) | (vd & 31u);
}
static uint32_t la_2r(uint32_t op, uint32_t rd, uint32_t rj) {
    return op | ((rj & 31u) << 5u) | (rd & 31u);
}
static uint32_t la_2ri12(uint32_t op, uint32_t rd, uint32_t rj, int32_t imm12) {
    return op | (((uint32_t)imm12 & 0xFFFu) << 10u) | ((rj & 31u) << 5u) | (rd & 31u);
}
static uint32_t la_vori_b(uint32_t vd, uint32_t vj, uint32_t ui8) {
    return 0x73D40000u | ((ui8 & 0xFFu) << 10u) | ((vj & 31u) << 5u) | (vd & 31u);
}
static uint32_t la_vec_elem_idx(MVecArr arr) {
    uint8_t eb = pir_isel_vec_arr_elem_bytes(arr);
    if (eb == 1u) return 0u;
    if (eb == 2u) return 1u;
    if (eb == 8u) return 3u;
    return 2u;
}
static uint32_t la_vec_lane_mask(uint32_t eidx) {
    static const uint32_t M[4] = { 15u, 7u, 3u, 1u };
    return M[eidx & 3u];
}
static uint32_t la_1ri20(uint32_t op, uint32_t rd, uint32_t imm20) {
    return op | ((imm20 & 0xFFFFFu) << 5u) | (rd & 31u);
}
static uint32_t la_b16(uint32_t op, uint32_t rj, uint32_t rd, int32_t byte_delta) {
    uint32_t offs = ((uint32_t)byte_delta >> 2u) & 0xFFFFu;
    return op | (offs << 10u) | ((rj & 31u) << 5u) | (rd & 31u);
}
static uint32_t la_beqz(uint32_t rj, int32_t byte_delta) {
    uint32_t offs = ((uint32_t)byte_delta >> 2u) & 0x1FFFFFu;
    return 0x40000000u | ((offs & 0xFFFFu) << 10u) | ((rj & 31u) << 5u) | ((offs >> 16u) & 0x1Fu);
}
static uint32_t la_bcnez(uint32_t cj, int32_t byte_delta) {
    uint32_t offs = ((uint32_t)byte_delta >> 2u) & 0x1FFFFFu;
    return 0x48000000u | ((offs & 0xFFFFu) << 10u) | (1u << 8u) | ((cj & 7u) << 5u) | ((offs >> 16u) & 0x1Fu);
}
static uint32_t la_b26(uint32_t op, int32_t byte_delta) {
    uint32_t offs = ((uint32_t)byte_delta >> 2u) & 0x3FFFFFFu;
    return op | ((offs & 0xFFFFu) << 10u) | ((offs >> 16u) & 0x3FFu);
}
static uint32_t la_bstrpick_d(uint32_t rd, uint32_t rj, uint32_t msbd, uint32_t lsbd) {
    return 0x00C00000u | ((msbd & 63u) << 16u) | ((lsbd & 63u) << 10u) | ((rj & 31u) << 5u) | (rd & 31u);
}

static void enc_li_d(La64EncCtx *ctx, uint32_t rd, int64_t val) {
    if (val >= -2048 && val <= 2047) {
        emit32(ctx, la_2ri12(0x02C00000u, rd, LA_ZERO, (int32_t)val)); /* addi.d rd, $zero, val */
        return;
    }
    if (val >= 0 && val <= 4095) {
        emit32(ctx, la_2ri12(0x03800000u, rd, LA_ZERO, (int32_t)val)); /* ori rd, $zero, val */
        return;
    }
    uint64_t u = (uint64_t)val;
    uint32_t lo12  = (uint32_t)(u & 0xFFFu);
    uint32_t mid20 = (uint32_t)((u >> 12u) & 0xFFFFFu);
    uint32_t hi20  = (uint32_t)((u >> 32u) & 0xFFFFFu);
    uint32_t top12 = (uint32_t)((u >> 52u) & 0xFFFu);

    /* Materialize low 32 bits (sign-extended to 64 bits) */
    emit32(ctx, la_1ri20(0x14000000u, rd, mid20)); /* lu12i.w rd, mid20 */
    if (lo12 != 0u) {
        emit32(ctx, la_2ri12(0x03800000u, rd, rd, (int32_t)lo12)); /* ori rd, rd, lo12 */
    }
    if (val >= INT32_MIN && val <= INT32_MAX) {
        return;
    }
    /* Upper 32 bits needed */
    uint64_t sext32 = (uint64_t)(int64_t)(int32_t)(u & 0xFFFFFFFFu);
    if (((u ^ sext32) & UINT64_C(0x000FFFFF00000000)) != 0u) {
        emit32(ctx, la_1ri20(0x16000000u, rd, hi20)); /* lu32i.d rd, hi20 */
        sext32 = (u & UINT64_C(0x000FFFFFFFFFFFFF))
               | ((u & (UINT64_C(1) << 51u)) ? UINT64_C(0xFFF0000000000000) : 0u);
    }
    if (((u ^ sext32) >> 52u) != 0u) {
        emit32(ctx, la_2ri12(0x03000000u, rd, rd, (int32_t)top12)); /* lu52i.d rd, rd, top12 */
    }
}

static uint32_t la_bcc_op(MCond c, bool *out_swap) {
    *out_swap = false;
    switch ((unsigned)c) {
        case MCOND_EQ: return 0x58000000u;
        case MCOND_NE: return 0x5C000000u;
        case MCOND_LT: return 0x60000000u;
        case MCOND_GE: return 0x64000000u;
        case MCOND_GT: *out_swap = true; return 0x60000000u;
        case MCOND_LE: *out_swap = true; return 0x64000000u;
        case MCOND_CC: return 0x68000000u;
        case MCOND_CS: return 0x6C000000u;
        case MCOND_HI: *out_swap = true; return 0x68000000u;
        case MCOND_LS: *out_swap = true; return 0x6C000000u;
        default:       return 0x58000000u;
    }
}

static void enc_bcc_block(La64EncCtx *ctx, uint32_t r1, uint32_t r2, MCond cc, uint32_t tgt_blk) {
    bool swap = false;
    if (!ctx->need_branch_relax) {
        uint32_t op = la_bcc_op(cc, &swap);
        uint32_t a = swap ? r2 : r1;
        uint32_t b = swap ? r1 : r2;
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, la_b16(op, a, b, 0));
        add_fixup(ctx, LA64_FIX_B16, ctx->cur_sec, pos, tgt_blk, 0u);
    } else {
        uint32_t op = la_bcc_op(pir_asm_invert_cond(cc), &swap);
        uint32_t a = swap ? r2 : r1;
        uint32_t b = swap ? r1 : r2;
        emit32(ctx, la_b16(op, a, b, 8));
        uint64_t bpos = cur_pos(ctx);
        emit32(ctx, la_b26(0x50000000u, 0));
        add_fixup(ctx, LA64_FIX_B26, ctx->cur_sec, bpos, tgt_blk, 0u);
    }
}

static void enc_la_local(La64EncCtx *ctx, uint32_t rd, uint32_t sym) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, la_1ri20(0x1A000000u, rd, 0u));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_LARCH_PCALA_HI20, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, la_2ri12(0x02C00000u, rd, rd, 0));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_LARCH_PCALA_LO12, 0);
}

static void enc_la_global(La64EncCtx *ctx, uint32_t rd, uint32_t sym) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, la_1ri20(0x1A000000u, rd, 0u));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_LARCH_GOT_PC_HI20, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, la_2ri12(0x28C00000u, rd, rd, 0)); /* ld.d rd, rd, 0 */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_LARCH_GOT_PC_LO12, 0);
}

static bool encode_inst(La64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_RV32_LI:
            enc_li_d(ctx, gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV:
        case MI_RV32_MOV_SP: {
            uint32_t d = gp_num(ins->ops[0].u.preg), s = gp_num(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, la_3r(0x00150000u, d, s, LA_ZERO)); /* or d, s, $zero */
            return true;
        }

        case MI_RV32_SYM_ADDR: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            int64_t off = ins->ops[1].u.sym.offset;
            PirSymMeta sm = pir_isel_lookup_sym(ctx->mod, ins->ops[1].u.sym.name);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            if (sm.use_got && pir_os_is_elf_unix(target->os)) enc_la_global(ctx, d, sym);
            else                                              enc_la_local(ctx, d, sym);
            if (off != 0) {
                if (off >= -2048 && off <= 2047) {
                    emit32(ctx, la_2ri12(0x02C00000u, d, d, (int32_t)off));
                } else {
                    enc_li_d(ctx, LA_T7, off);
                    emit32(ctx, la_3r(0x00108000u, d, d, LA_T7));
                }
            }
            return true;
        }

        case MI_RV32_TLS_ADDR: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            if (pir_os_is_elf_unix(target->os)) {
                uint64_t p0 = cur_pos(ctx);
                emit32(ctx, la_1ri20(0x14000000u, d, 0u));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_LARCH_TLS_LE_HI20_R, 0);
                uint64_t p1 = cur_pos(ctx);
                emit32(ctx, la_3r(0x00108000u, d, d, LA_TP));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_LARCH_TLS_LE_ADD_R, 0);
                uint64_t p2 = cur_pos(ctx);
                emit32(ctx, la_2ri12(0x02C00000u, d, d, 0));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p2, sym, R_LARCH_TLS_LE_LO12_R, 0);
            } else {
                enc_la_local(ctx, d, sym);
            }
            return true;
        }

        case MI_RV32_LD: {
            uint32_t op = (ins->width == 1u) ? (ins->is_signed ? 0x28000000u : 0x2A000000u)
                        : (ins->width == 2u) ? (ins->is_signed ? 0x28400000u : 0x2A400000u)
                        : (ins->width == 4u) ? (ins->is_signed ? 0x28800000u : 0x2A800000u)
                                             : 0x28C00000u;
            emit32(ctx, la_2ri12(op, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_RV32_ST: {
            uint32_t op = (ins->width == 1u) ? 0x29000000u
                        : (ins->width == 2u) ? 0x29400000u
                        : (ins->width == 4u) ? 0x29800000u : 0x29C00000u;
            emit32(ctx, la_2ri12(op, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_RV32_FLD:
            emit32(ctx, la_2ri12((ins->width == 4u) ? 0x2B000000u : 0x2B800000u,
                                 fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_RV32_FST:
            emit32(ctx, la_2ri12((ins->width == 4u) ? 0x2B400000u : 0x2BC00000u,
                                 fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_RV32_ADD:   emit32(ctx, la_3r((ins->width == 4u) ? 0x00100000u : 0x00108000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_ADDI:  emit32(ctx, la_2ri12((ins->width == 4u) ? 0x02800000u : 0x02C00000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_SUB:   emit32(ctx, la_3r((ins->width == 4u) ? 0x00110000u : 0x00118000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_MUL:   emit32(ctx, la_3r((ins->width == 4u) ? 0x001C0000u : 0x001D8000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_MULH:  emit32(ctx, la_3r(0x001E0000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_MULHU: emit32(ctx, la_3r(0x001E8000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_DIV:   emit32(ctx, la_3r((ins->width == 4u) ? 0x00200000u : 0x00220000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_DIVU:  emit32(ctx, la_3r((ins->width == 4u) ? 0x00210000u : 0x00230000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_REM:   emit32(ctx, la_3r((ins->width == 4u) ? 0x00208000u : 0x00228000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_REMU:  emit32(ctx, la_3r((ins->width == 4u) ? 0x00218000u : 0x00238000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;

        case MI_RV32_AND:   emit32(ctx, la_3r(0x00148000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_OR:    emit32(ctx, la_3r(0x00150000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_XOR:   emit32(ctx, la_3r(0x00158000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;

        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            int64_t imm = ins->ops[2].u.imm;
            uint32_t d = gp_num(ins->ops[0].u.preg), s = gp_num(ins->ops[1].u.preg);
            if (imm >= 0 && imm <= 4095) {
                uint32_t op = (ins->op == MI_RV32_ANDI) ? 0x03400000u
                            : (ins->op == MI_RV32_ORI)  ? 0x03800000u : 0x03C00000u;
                emit32(ctx, la_2ri12(op, d, s, (int32_t)imm));
            } else {
                uint32_t op = (ins->op == MI_RV32_ANDI) ? 0x00148000u
                            : (ins->op == MI_RV32_ORI)  ? 0x00150000u : 0x00158000u;
                enc_li_d(ctx, LA_T7, imm);
                emit32(ctx, la_3r(op, d, s, LA_T7));
            }
            return true;
        }

        case MI_RV32_SLL:  emit32(ctx, la_3r((ins->width == 4u) ? 0x00170000u : 0x00188000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_SRL:  emit32(ctx, la_3r((ins->width == 4u) ? 0x00178000u : 0x00190000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_SRA:  emit32(ctx, la_3r((ins->width == 4u) ? 0x00180000u : 0x00198000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_SLLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & ((ins->width == 4u) ? 31u : 63u);
            emit32(ctx, ((ins->width == 4u) ? 0x00408000u : 0x00410000u) | (sh << 10u) | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }
        case MI_RV32_SRLI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & ((ins->width == 4u) ? 31u : 63u);
            emit32(ctx, ((ins->width == 4u) ? 0x00448000u : 0x00450000u) | (sh << 10u) | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }
        case MI_RV32_SRAI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & ((ins->width == 4u) ? 31u : 63u);
            emit32(ctx, ((ins->width == 4u) ? 0x00488000u : 0x00490000u) | (sh << 10u) | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_RV32_SLT:   emit32(ctx, la_3r(0x00120000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_SLTI:  emit32(ctx, la_2ri12(0x02000000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_SLTU:  emit32(ctx, la_3r(0x00128000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_SLTIU: emit32(ctx, la_2ri12(0x02400000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm)); return true;
        case MI_RV32_SEQZ:  emit32(ctx, la_2ri12(0x02400000u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 1)); return true;
        case MI_RV32_SNEZ:  emit32(ctx, la_3r(0x00128000u, gp_num(ins->ops[0].u.preg), LA_ZERO, gp_num(ins->ops[1].u.preg))); return true;

        case MI_RV32_FMV_RR:  emit32(ctx, la_2r((ins->width == 4u) ? 0x01149400u : 0x01149800u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg))); return true;
        case MI_RV32_FMV_W_X: emit32(ctx, la_2r((ins->width == 4u) ? 0x0114A400u : 0x0114A800u, fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg))); return true;
        case MI_RV32_FMV_X_W: emit32(ctx, la_2r((ins->width == 4u) ? 0x0114B400u : 0x0114B800u, gp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg))); return true;

        case MI_RV32_FADD: emit32(ctx, la_3r((ins->width == 4u) ? 0x01008000u : 0x01010000u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_FSUB: emit32(ctx, la_3r((ins->width == 4u) ? 0x01028000u : 0x01030000u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_FMUL: emit32(ctx, la_3r((ins->width == 4u) ? 0x01048000u : 0x01050000u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_FDIV: emit32(ctx, la_3r((ins->width == 4u) ? 0x01068000u : 0x01070000u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg))); return true;
        case MI_RV32_FNEG:  emit32(ctx, la_2r((ins->width == 4u) ? 0x01141400u : 0x01141800u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg))); return true;
        case MI_RV32_FABS:  emit32(ctx, la_2r((ins->width == 4u) ? 0x01140400u : 0x01140800u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg))); return true;
        case MI_RV32_FSQRT: emit32(ctx, la_2r((ins->width == 4u) ? 0x01144400u : 0x01144800u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg))); return true;

        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE: {
            uint32_t base = (ins->width == 4u) ? 0x0C100000u : 0x0C200000u;
            uint32_t cond = (ins->op == MI_RV32_FEQ) ? 4u : (ins->op == MI_RV32_FLT) ? 2u : 6u;
            emit32(ctx, base | (cond << 15u) | (fp_num(ins->ops[2].u.preg) << 10u) | (fp_num(ins->ops[1].u.preg) << 5u));
            emit32(ctx, 0x0114DC00u | gp_num(ins->ops[0].u.preg)); /* movcf2gr rd, $fcc0 */
            return true;
        }

        case MI_RV32_FCVT_S_D: emit32(ctx, la_2r(0x01191800u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg))); return true;
        case MI_RV32_FCVT_D_S: emit32(ctx, la_2r(0x01192400u, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg))); return true;

        case MI_RV32_FCVT_F_W:
        case MI_RV32_FCVT_F_WU: {
            uint32_t fd = fp_num(ins->ops[0].u.preg);
            uint32_t rs = gp_num(ins->ops[1].u.preg);
            bool is_s = (ins->width == 4u);
            uint32_t ffint_l = is_s ? 0x011D1800u : 0x011D2800u;
            uint32_t ffint_w = is_s ? 0x011D1000u : 0x011D2000u;
            if (ins->op == MI_RV32_FCVT_F_W) {
                if (ins->aux_width == 8u) {
                    emit32(ctx, la_2r(0x0114A800u, LA_FT12, rs));
                    emit32(ctx, la_2r(ffint_l, fd, LA_FT12));
                } else {
                    emit32(ctx, la_2r(0x0114A400u, LA_FT12, rs));
                    emit32(ctx, la_2r(ffint_w, fd, LA_FT12));
                }
            } else if (ins->aux_width == 4u) {
                emit32(ctx, la_bstrpick_d(LA_T7, rs, 31u, 0u));
                emit32(ctx, la_2r(0x0114A800u, LA_FT12, LA_T7));
                emit32(ctx, la_2r(ffint_l, fd, LA_FT12));
            } else {
                /* u64 -> f32/f64 with exact round-to-nearest-even */
                uint64_t bge_pos = cur_pos(ctx);
                emit32(ctx, la_b16(0x64000000u, rs, LA_ZERO, 0)); /* bge rs, $zero, pos */
                emit32(ctx, 0x00450000u | (1u << 10u) | (rs << 5u) | LA_T7); /* srli.d $t7, rs, 1 */
                emit32(ctx, la_2ri12(0x03400000u, LA_T8, rs, 1));             /* andi $t8, rs, 1 */
                emit32(ctx, la_3r(0x00150000u, LA_T7, LA_T7, LA_T8));         /* or $t7, $t7, $t8 */
                emit32(ctx, la_2r(0x0114A800u, LA_FT12, LA_T7));
                emit32(ctx, la_2r(ffint_l, fd, LA_FT12));
                emit32(ctx, la_3r(is_s ? 0x01008000u : 0x01010000u, fd, fd, fd));
                emit32(ctx, la_b26(0x50000000u, 12)); /* b done (+3 insns) */
                uint64_t pos_lbl = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bge_pos,
                                     la_b16(0x64000000u, rs, LA_ZERO, (int32_t)((int64_t)pos_lbl - (int64_t)bge_pos)));
                emit32(ctx, la_2r(0x0114A800u, LA_FT12, rs));
                emit32(ctx, la_2r(ffint_l, fd, LA_FT12));
            }
            return true;
        }

        case MI_RV32_FCVT_W_F:
        case MI_RV32_FCVT_WU_F: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t fs = fp_num(ins->ops[1].u.preg);
            bool is_s = (ins->width == 4u);
            uint32_t ftint_l = is_s ? 0x011AA400u : 0x011AA800u;
            uint32_t ftint_w = is_s ? 0x011A8400u : 0x011A8800u;
            if (ins->op == MI_RV32_FCVT_W_F) {
                if (ins->aux_width == 8u) {
                    emit32(ctx, la_2r(ftint_l, LA_FT12, fs));
                    emit32(ctx, la_2r(0x0114B800u, rd, LA_FT12));
                } else {
                    emit32(ctx, la_2r(ftint_w, LA_FT12, fs));
                    emit32(ctx, la_2r(0x0114B400u, rd, LA_FT12));
                }
            } else if (ins->aux_width == 4u) {
                emit32(ctx, la_2r(ftint_l, LA_FT12, fs));
                emit32(ctx, la_2r(0x0114B800u, rd, LA_FT12));
                emit32(ctx, la_3r(0x00120000u, LA_T7, rd, LA_ZERO));   /* slt $t7, rd, $zero */
                emit32(ctx, la_3r(0x00138000u, rd, rd, LA_T7));        /* masknez rd, rd, $t7 */
                enc_li_d(ctx, LA_T7, INT64_C(4294967295));
                emit32(ctx, la_3r(0x00128000u, LA_T8, LA_T7, rd));     /* sltu $t8, $t7, rd */
                emit32(ctx, la_3r(0x00138000u, rd, rd, LA_T8));        /* masknez rd, rd, $t8 */
                emit32(ctx, la_3r(0x00130000u, LA_T7, LA_T7, LA_T8));  /* maskeqz $t7, $t7, $t8 */
                emit32(ctx, la_3r(0x00150000u, rd, rd, LA_T7));        /* or rd, rd, $t7 */
                emit32(ctx, la_2ri12(0x02800000u, rd, rd, 0));         /* addi.w rd, rd, 0 */
            } else {
                uint32_t fcmp_base = is_s ? 0x0C100000u : 0x0C200000u;
                uint32_t mov_g2f   = is_s ? 0x0114A400u : 0x0114A800u;
                emit32(ctx, la_2r(mov_g2f, LA_FT13, LA_ZERO));
                emit32(ctx, fcmp_base | (6u << 15u) | (LA_FT13 << 10u) | (fs << 5u)); /* cle */
                uint64_t bz1 = cur_pos(ctx); emit32(ctx, la_bcnez(0u, 0));
                emit32(ctx, fcmp_base | (8u << 15u) | (fs << 10u) | (fs << 5u));      /* cun */
                uint64_t bz2 = cur_pos(ctx); emit32(ctx, la_bcnez(0u, 0));
                enc_li_d(ctx, LA_T7, is_s ? (int64_t)(int32_t)0x5F800000u : (int64_t)UINT64_C(0x43F0000000000000));
                emit32(ctx, la_2r(mov_g2f, LA_FT13, LA_T7));
                emit32(ctx, fcmp_base | (6u << 15u) | (fs << 10u) | (LA_FT13 << 5u));
                uint64_t bm  = cur_pos(ctx); emit32(ctx, la_bcnez(0u, 0));
                enc_li_d(ctx, LA_T7, is_s ? (int64_t)(int32_t)0x5F000000u : (int64_t)UINT64_C(0x43E0000000000000));
                emit32(ctx, la_2r(mov_g2f, LA_FT13, LA_T7));
                emit32(ctx, fcmp_base | (6u << 15u) | (fs << 10u) | (LA_FT13 << 5u));
                uint64_t bh  = cur_pos(ctx); emit32(ctx, la_bcnez(0u, 0));
                emit32(ctx, la_2r(ftint_l, LA_FT12, fs));
                emit32(ctx, la_2r(0x0114B800u, rd, LA_FT12));
                uint64_t bd1 = cur_pos(ctx); emit32(ctx, la_b26(0x50000000u, 0));
                uint64_t h_pos = cur_pos(ctx);
                emit32(ctx, la_3r(is_s ? 0x01028000u : 0x01030000u, LA_FT12, fs, LA_FT13));
                emit32(ctx, la_2r(ftint_l, LA_FT12, LA_FT12));
                emit32(ctx, la_2r(0x0114B800u, rd, LA_FT12));
                emit32(ctx, la_2ri12(0x03000000u, LA_T7, LA_ZERO, -2048)); /* lu52i.d $t7, $zero, -2048 */
                emit32(ctx, la_3r(0x00158000u, rd, rd, LA_T7));
                uint64_t bd2 = cur_pos(ctx); emit32(ctx, la_b26(0x50000000u, 0));
                uint64_t z_pos = cur_pos(ctx);
                emit32(ctx, la_3r(0x00150000u, rd, LA_ZERO, LA_ZERO));
                uint64_t bd3 = cur_pos(ctx); emit32(ctx, la_b26(0x50000000u, 0));
                uint64_t m_pos = cur_pos(ctx);
                emit32(ctx, la_2ri12(0x02C00000u, rd, LA_ZERO, -1));
                uint64_t d_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bz1, la_bcnez(0u, (int32_t)((int64_t)z_pos - (int64_t)bz1)));
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bz2, la_bcnez(0u, (int32_t)((int64_t)z_pos - (int64_t)bz2)));
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bm,  la_bcnez(0u, (int32_t)((int64_t)m_pos - (int64_t)bm)));
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bh,  la_bcnez(0u, (int32_t)((int64_t)h_pos - (int64_t)bh)));
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bd1, la_b26(0x50000000u, (int32_t)((int64_t)d_pos - (int64_t)bd1)));
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bd2, la_b26(0x50000000u, (int32_t)((int64_t)d_pos - (int64_t)bd2)));
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bd3, la_b26(0x50000000u, (int32_t)((int64_t)d_pos - (int64_t)bd3)));
            }
            return true;
        }

        case MI_RV32_FENCE:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED:
                    break;
                case PIR_ORDER_ACQUIRE:
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST:
                    emit32(ctx, 0x38720000u); /* dbar 0 */
                    break;
            }
            return true;

        case MI_RV32_ATOMIC_RMW: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t p = gp_num(ins->ops[1].u.preg);
            uint32_t v = gp_num(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (ins->width == 4u || ins->width == 8u) {
                bool is_w = (ins->width == 4u);
                if (rop == PIR_RMW_SUB) {
                    emit32(ctx, la_3r(is_w ? 0x00110000u : 0x00118000u, LA_T8, LA_ZERO, v));
                    emit32(ctx, la_3r(is_w ? 0x386A0000u : 0x386A8000u, LA_T7, p, LA_T8));
                } else {
                    uint32_t base = (rop == PIR_RMW_XCHG) ? 0x38690000u
                                  : (rop == PIR_RMW_ADD)  ? 0x386A0000u
                                  : (rop == PIR_RMW_AND)  ? 0x386B0000u
                                  : (rop == PIR_RMW_OR)   ? 0x386C0000u : 0x386D0000u;
                    emit32(ctx, la_3r(base | (is_w ? 0u : 0x8000u), LA_T7, p, v));
                }
                emit32(ctx, la_3r(0x00150000u, d, LA_T7, LA_ZERO));
            } else {
                uint32_t t_al = gp_num(RV32_SCRATCH_GP0);
                uint32_t t_sh = gp_num(RV32_SCRATCH_GP1);
                uint32_t t_mk = gp_num(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, la_2ri12(0x02C00000u, LA_SP, LA_SP, -16));
                emit32(ctx, la_2ri12(0x29C00000u, LA_A5, LA_SP, 0));
                enc_li_d(ctx, LA_T7, -4);
                emit32(ctx, la_3r(0x00148000u, t_al, p, LA_T7));
                emit32(ctx, la_2ri12(0x03400000u, t_sh, p, 3));
                emit32(ctx, 0x00410000u | (3u << 10u) | (t_sh << 5u) | t_sh);
                enc_li_d(ctx, t_mk, (int64_t)raw_mask);
                emit32(ctx, la_3r(0x00170000u, t_mk, t_mk, t_sh));
                emit32(ctx, 0x38720000u);
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, 0x20000000u | (t_al << 5u) | LA_T7); /* ll.w $t7, t_al, 0 */
                emit32(ctx, la_3r(0x00178000u, LA_A5, LA_T7, t_sh));
                enc_li_d(ctx, LA_T8, (int64_t)raw_mask);
                emit32(ctx, la_3r(0x00148000u, LA_A5, LA_A5, LA_T8));
                switch ((unsigned)rop) {
                    case PIR_RMW_XCHG: emit32(ctx, la_3r(0x00150000u, LA_T8, v, LA_ZERO)); break;
                    case PIR_RMW_ADD:  emit32(ctx, la_3r(0x00100000u, LA_T8, LA_A5, v)); break;
                    case PIR_RMW_SUB:  emit32(ctx, la_3r(0x00110000u, LA_T8, LA_A5, v)); break;
                    case PIR_RMW_AND:  emit32(ctx, la_3r(0x00148000u, LA_T8, LA_A5, v)); break;
                    case PIR_RMW_OR:   emit32(ctx, la_3r(0x00150000u, LA_T8, LA_A5, v)); break;
                    case PIR_RMW_XOR:  emit32(ctx, la_3r(0x00158000u, LA_T8, LA_A5, v)); break;
                    default: break;
                }
                if (raw_mask == 0xFFu) emit32(ctx, la_2ri12(0x03400000u, LA_T8, LA_T8, 255));
                else                   emit32(ctx, la_bstrpick_d(LA_T8, LA_T8, 15u, 0u));
                emit32(ctx, la_3r(0x00170000u, LA_T8, LA_T8, t_sh));
                emit32(ctx, la_3r(0x00168000u, LA_T7, LA_T7, t_mk)); /* andn */
                emit32(ctx, la_3r(0x00150000u, LA_T8, LA_T7, LA_T8));
                emit32(ctx, 0x21000000u | (t_al << 5u) | LA_T8);     /* sc.w $t8, t_al, 0 */
                emit32(ctx, la_beqz(LA_T8, (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx))));
                emit32(ctx, 0x38720000u);
                emit32(ctx, la_3r(0x00150000u, d, LA_A5, LA_ZERO));
                emit32(ctx, la_2ri12(0x28C00000u, LA_A5, LA_SP, 0));
                emit32(ctx, la_2ri12(0x02C00000u, LA_SP, LA_SP, 16));
            }
            return true;
        }

        case MI_RV32_ATOMIC_CAS: {
            uint32_t d_old = gp_num(ins->ops[0].u.preg);
            uint32_t d_ok  = gp_num(ins->ops[1].u.preg);
            uint32_t p     = gp_num(ins->ops[2].u.preg);
            uint32_t exp   = gp_num(ins->ops[3].u.preg);
            uint32_t des   = gp_num(ins->ops[4].u.preg);
            if (ins->width == 4u || ins->width == 8u) {
                uint32_t ll_op = (ins->width == 4u) ? 0x20000000u : 0x22000000u;
                uint32_t sc_op = (ins->width == 4u) ? 0x21000000u : 0x23000000u;
                emit32(ctx, 0x38720000u);
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, ll_op | (p << 5u) | d_old);
                uint64_t bne_pos = cur_pos(ctx);
                emit32(ctx, la_b16(0x5C000000u, d_old, exp, 0));
                emit32(ctx, la_3r(0x00150000u, LA_T7, des, LA_ZERO));
                emit32(ctx, sc_op | (p << 5u) | LA_T7);
                emit32(ctx, la_beqz(LA_T7, (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx))));
                emit32(ctx, 0x38720000u);
                emit32(ctx, la_2ri12(0x02C00000u, d_ok, LA_ZERO, 1));
                emit32(ctx, la_b26(0x50000000u, 12));
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_pos,
                                     la_b16(0x5C000000u, d_old, exp, (int32_t)((int64_t)fail_pos - (int64_t)bne_pos)));
                emit32(ctx, 0x38720000u);
                emit32(ctx, la_3r(0x00150000u, d_ok, LA_ZERO, LA_ZERO));
            } else {
                uint32_t t_al = gp_num(RV32_SCRATCH_GP0);
                uint32_t t_sh = gp_num(RV32_SCRATCH_GP1);
                uint32_t t_mk = gp_num(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                enc_li_d(ctx, LA_T7, -4);
                emit32(ctx, la_3r(0x00148000u, t_al, p, LA_T7));
                emit32(ctx, la_2ri12(0x03400000u, t_sh, p, 3));
                emit32(ctx, 0x00410000u | (3u << 10u) | (t_sh << 5u) | t_sh);
                enc_li_d(ctx, t_mk, (int64_t)raw_mask);
                emit32(ctx, la_3r(0x00170000u, t_mk, t_mk, t_sh));
                emit32(ctx, 0x38720000u);
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, 0x20000000u | (t_al << 5u) | LA_T7);
                emit32(ctx, la_3r(0x00178000u, d_old, LA_T7, t_sh));
                if (raw_mask == 0xFFu) emit32(ctx, la_2ri12(0x03400000u, d_old, d_old, 255));
                else                   emit32(ctx, la_bstrpick_d(d_old, d_old, 15u, 0u));
                uint64_t bne_pos = cur_pos(ctx);
                emit32(ctx, la_b16(0x5C000000u, d_old, exp, 0));
                if (raw_mask == 0xFFu) emit32(ctx, la_2ri12(0x03400000u, LA_T8, des, 255));
                else                   emit32(ctx, la_bstrpick_d(LA_T8, des, 15u, 0u));
                emit32(ctx, la_3r(0x00170000u, LA_T8, LA_T8, t_sh));
                emit32(ctx, la_3r(0x00168000u, LA_T7, LA_T7, t_mk));
                emit32(ctx, la_3r(0x00150000u, LA_T8, LA_T7, LA_T8));
                emit32(ctx, 0x21000000u | (t_al << 5u) | LA_T8);
                emit32(ctx, la_beqz(LA_T8, (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx))));
                emit32(ctx, 0x38720000u);
                emit32(ctx, la_2ri12(0x02C00000u, d_ok, LA_ZERO, 1));
                emit32(ctx, la_b26(0x50000000u, 12));
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_pos,
                                     la_b16(0x5C000000u, d_old, exp, (int32_t)((int64_t)fail_pos - (int64_t)bne_pos)));
                emit32(ctx, 0x38720000u);
                emit32(ctx, la_3r(0x00150000u, d_ok, LA_ZERO, LA_ZERO));
            }
            return true;
        }

        case MI_RV32_J: {
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, la_b26(0x50000000u, 0));
            add_fixup(ctx, LA64_FIX_B26, ctx->cur_sec, pos, redir_blk(ctx, ins->ops[0].u.block_id), 0u);
            return true;
        }

        case MI_RV32_BCC:
            enc_bcc_block(ctx, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                          ins->ops[2].u.cond, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;

        case MI_RV32_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, 0x54000000u); /* bl 0 */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_LARCH_B26, 0);
            return true;
        }

        case MI_RV32_CALL_IND:
            emit32(ctx, 0x4C000000u | (gp_num(ins->ops[0].u.preg) << 5u) | LA_RA); /* jirl $ra, rs, 0 */
            return true;

        case MI_RV32_SWITCH_TBL: {
            uint32_t idx = gp_num(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            enc_li_d(ctx, LA_T7, (int64_t)jt->num_entries);
            emit32(ctx, la_b16(0x68000000u, idx, LA_T7, 8)); /* bltu idx, $t7, +8 */
            uint64_t def_pos = cur_pos(ctx);
            emit32(ctx, la_b26(0x50000000u, 0));
            add_fixup(ctx, LA64_FIX_B26, ctx->cur_sec, def_pos, def_b, 0u);

            uint32_t ro = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
            pir_obj_sec_align(ctx->obj, ro, 4u);
            uint64_t jt_off = ctx->obj->secs[ro].len;
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".LJT_%u_%u", ctx->cur_fn_idx, jtid);
            uint32_t jt_sym = pir_obj_define_sym(ctx->obj, jt_name, true, ro, jt_off,
                                                 (uint64_t)jt->num_entries * 4u,
                                                 PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = ctx->obj->secs[ro].len;
                pir_obj_emit_u32_le(ctx->obj, ro, 0u);
                add_fixup(ctx, LA64_FIX_JT_REL32, ro, ep, redir_blk(ctx, jt->targets[k]), jt_sym);
            }

            emit32(ctx, 0x00410000u | (2u << 10u) | (idx << 5u) | LA_T7); /* slli.d $t7, idx, 2 */
            enc_la_local(ctx, LA_T8, jt_sym);
            emit32(ctx, la_3r(0x00108000u, LA_T7, LA_T8, LA_T7));
            emit32(ctx, la_2ri12(0x28800000u, LA_T7, LA_T7, 0)); /* ld.w $t7, $t7, 0 */
            emit32(ctx, la_3r(0x00108000u, LA_T7, LA_T8, LA_T7));
            emit32(ctx, 0x4C000000u | (LA_T7 << 5u));            /* jr $t7 */
            return true;
        }

        case MI_RV32_RET:
            emit32(ctx, 0x4C000020u); /* jirl $zero, $ra, 0 */
            return true;

        case MI_RV32_UNIMP:
            emit32(ctx, 0x002A0000u); /* break 0 */
            return true;

        /* ---- LoongArch64 128-bit LSX SIMD ---- */
        case MI_COPY:
            if (ins->width == 16u) {
                uint32_t vd = fp_num(ins->ops[0].u.preg), vs = fp_num(ins->ops[1].u.preg);
                if (vd != vs) emit32(ctx, la_vori_b(vd, vs, 0u));
                return true;
            }
            return false;

        case MI_VEC_LD: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (disp < -2048 || disp > 2047) {
                enc_li_d(ctx, LA_T7, disp);
                emit32(ctx, la_3r(0x00108000u, LA_T7, base, LA_T7));
                base = LA_T7;
                disp = 0;
            }
            emit32(ctx, la_2ri12((ins->width == 8u) ? 0x2B800000u : 0x2C000000u,
                                 vd, base, (int32_t)disp));
            return true;
        }

        case MI_VEC_ST: {
            uint32_t vs = fp_num(ins->ops[0].u.preg);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (disp < -2048 || disp > 2047) {
                enc_li_d(ctx, LA_T7, disp);
                emit32(ctx, la_3r(0x00108000u, LA_T7, base, LA_T7));
                base = LA_T7;
                disp = 0;
            }
            emit32(ctx, la_2ri12((ins->width == 8u) ? 0x2BC00000u : 0x2C400000u,
                                 vs, base, (int32_t)disp));
            return true;
        }

        case MI_VEC_ZERO: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            emit32(ctx, la_3r(0x71270000u, vd, vd, vd)); /* vxor.v vd, vd, vd */
            return true;
        }

        case MI_VEC_SPLAT: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t ei = la_vec_elem_idx(ins->arr);
            if (ins->aux_id != 0u) {
                uint32_t vs = fp_num(ins->ops[1].u.preg);
                uint32_t op = (ei == 3u) ? 0x72F7F000u : 0x72F7E000u; /* vreplvei.{d,w} vd, vs, 0 */
                emit32(ctx, la_2r(op, vd, vs));
            } else {
                static const uint32_t OP[4] = { 0x729F0000u, 0x729F0400u, 0x729F0800u, 0x729F0C00u };
                emit32(ctx, la_2r(OP[ei], vd, gp_num(ins->ops[1].u.preg)));
            }
            return true;
        }

        case MI_VEC_EXTRACT: {
            uint32_t ei = la_vec_elem_idx(ins->arr);
            uint32_t lane = (uint32_t)ins->ops[2].u.imm & la_vec_lane_mask(ei);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            if (ins->aux_id != 0u) {
                uint32_t vd = fp_num(ins->ops[0].u.preg);
                uint32_t op = (ei == 3u) ? 0x72F7F000u : 0x72F7E000u;
                emit32(ctx, op | (lane << 10u) | (vs << 5u) | vd);
            } else {
                static const uint32_t OP_S[4] = { 0x72EF8000u, 0x72EFC000u, 0x72EFE000u, 0x72EFF000u };
                static const uint32_t OP_U[4] = { 0x72F38000u, 0x72F3C000u, 0x72F3E000u, 0x72F3F000u };
                uint32_t rd = gp_num(ins->ops[0].u.preg);
                uint32_t op = ins->is_signed ? OP_S[ei] : OP_U[ei];
                emit32(ctx, op | (lane << 10u) | (vs << 5u) | rd);
            }
            return true;
        }

        case MI_VEC_INSERT: {
            static const uint32_t INS_OP[4] = { 0x72EB8000u, 0x72EBC000u, 0x72EBE000u, 0x72EBF000u };
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            uint32_t ei = la_vec_elem_idx(ins->arr);
            uint32_t lane = (uint32_t)ins->ops[3].u.imm & la_vec_lane_mask(ei);
            if (ins->aux_id != 0u) {
                uint32_t fe = fp_num(ins->ops[2].u.preg);
                emit32(ctx, la_2r((ei == 3u) ? 0x0114B800u : 0x0114B400u, LA_T7, fe)); /* movfr2gr.{d,s} */
                if (vd != vs) emit32(ctx, la_vori_b(vd, vs, 0u));
                emit32(ctx, INS_OP[(ei == 3u) ? 3u : 2u] | (lane << 10u) | (LA_T7 << 5u) | vd);
            } else {
                uint32_t re = gp_num(ins->ops[2].u.preg);
                if (vd != vs) emit32(ctx, la_vori_b(vd, vs, 0u));
                emit32(ctx, INS_OP[ei] | (lane << 10u) | (re << 5u) | vd);
            }
            return true;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            enc_li_d(ctx, LA_T7, ins->ops[3].u.imm);
            emit32(ctx, 0x72EBF000u | (0u << 10u) | (LA_T7 << 5u) | LA_FT12); /* vinsgr2vr.d $vr20, $t7, 0 */
            enc_li_d(ctx, LA_T7, ins->ops[4].u.imm);
            emit32(ctx, 0x72EBF000u | (1u << 10u) | (LA_T7 << 5u) | LA_FT12); /* vinsgr2vr.d $vr20, $t7, 1 */
            emit32(ctx, la_4r(0x0D500000u, vd, vb, va, LA_FT12));             /* vshuf.b vd, vb, va, $vr20 */
            return true;
        }

        case MI_VEC_ADD:
        case MI_VEC_SUB:
        case MI_VEC_MUL:
        case MI_VEC_SHL:
        case MI_VEC_SHR:
        case MI_VEC_SAR: {
            static const uint32_t ADD_OP[4] = { 0x700A0000u, 0x700A8000u, 0x700B0000u, 0x700B8000u };
            static const uint32_t SUB_OP[4] = { 0x700C0000u, 0x700C8000u, 0x700D0000u, 0x700D8000u };
            static const uint32_t MUL_OP[4] = { 0x70840000u, 0x70848000u, 0x70850000u, 0x70858000u };
            static const uint32_t SLL_OP[4] = { 0x70E80000u, 0x70E88000u, 0x70E90000u, 0x70E98000u };
            static const uint32_t SRL_OP[4] = { 0x70EA0000u, 0x70EA8000u, 0x70EB0000u, 0x70EB8000u };
            static const uint32_t SRA_OP[4] = { 0x70EC0000u, 0x70EC8000u, 0x70ED0000u, 0x70ED8000u };
            uint32_t ei = la_vec_elem_idx(ins->arr);
            const uint32_t *tab = (ins->op == MI_VEC_ADD) ? ADD_OP
                                : (ins->op == MI_VEC_SUB) ? SUB_OP
                                : (ins->op == MI_VEC_MUL) ? MUL_OP
                                : (ins->op == MI_VEC_SHL) ? SLL_OP
                                : (ins->op == MI_VEC_SHR) ? SRL_OP : SRA_OP;
            emit32(ctx, la_3r(tab[ei], fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg)));
            return true;
        }

        case MI_VEC_NEG: {
            static const uint32_t NEG_OP[4] = { 0x729C3000u, 0x729C3400u, 0x729C3800u, 0x729C3C00u };
            emit32(ctx, la_2r(NEG_OP[la_vec_elem_idx(ins->arr)],
                              fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)));
            return true;
        }

        case MI_VEC_AND:
            emit32(ctx, la_3r(0x71260000u, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg)));
            return true;

        case MI_VEC_OR:
            emit32(ctx, la_3r(0x71268000u, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg)));
            return true;

        case MI_VEC_XOR:
            emit32(ctx, la_3r(0x71270000u, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg)));
            return true;

        case MI_VEC_CMP: {
            static const uint32_t SEQ_OP[4]  = { 0x70000000u, 0x70008000u, 0x70010000u, 0x70018000u };
            static const uint32_t SLT_OP[4]  = { 0x70060000u, 0x70068000u, 0x70070000u, 0x70078000u };
            static const uint32_t SLTU_OP[4] = { 0x70080000u, 0x70088000u, 0x70090000u, 0x70098000u };
            static const uint32_t SLE_OP[4]  = { 0x70020000u, 0x70028000u, 0x70030000u, 0x70038000u };
            static const uint32_t SLEU_OP[4] = { 0x70040000u, 0x70048000u, 0x70050000u, 0x70058000u };
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            uint32_t ei = la_vec_elem_idx(ins->arr);
            const uint32_t *tab = SEQ_OP;
            bool swap = false, invert = false;
            switch ((unsigned)ins->ops[3].u.cond) {
                case MCOND_EQ: tab = SEQ_OP; break;
                case MCOND_NE: tab = SEQ_OP; invert = true; break;
                case MCOND_LT: tab = SLT_OP; break;
                case MCOND_LE: tab = SLE_OP; break;
                case MCOND_GT: tab = SLT_OP; swap = true; break;
                case MCOND_GE: tab = SLE_OP; swap = true; break;
                case MCOND_CC: tab = SLTU_OP; break;
                case MCOND_LS: tab = SLEU_OP; break;
                case MCOND_HI: tab = SLTU_OP; swap = true; break;
                case MCOND_CS: tab = SLEU_OP; swap = true; break;
                default: break;
            }
            emit32(ctx, la_3r(tab[ei], vd, swap ? vb : va, swap ? va : vb));
            if (invert) {
                emit32(ctx, la_3r(0x71278000u, vd, vd, vd)); /* vnor.v vd, vd, vd */
            }
            return true;
        }

        case MI_VEC_SELECT:
            /* vbitsel.v vd, vj(fv), vk(tv), va(mask) */
            emit32(ctx, la_4r(0x0D100000u, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[3].u.preg), fp_num(ins->ops[2].u.preg),
                              fp_num(ins->ops[1].u.preg)));
            return true;

        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV: {
            bool is_d = (pir_isel_vec_arr_elem_bytes(ins->arr) == 8u);
            uint32_t op = (ins->op == MI_VEC_FADD) ? (is_d ? 0x71310000u : 0x71308000u)
                        : (ins->op == MI_VEC_FSUB) ? (is_d ? 0x71330000u : 0x71328000u)
                        : (ins->op == MI_VEC_FMUL) ? (is_d ? 0x71390000u : 0x71388000u)
                                                   : (is_d ? 0x713B0000u : 0x713A8000u);
            emit32(ctx, la_3r(op, fp_num(ins->ops[0].u.preg),
                              fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg)));
            return true;
        }

        case MI_VEC_FNEG: {
            bool is_d = (pir_isel_vec_arr_elem_bytes(ins->arr) == 8u);
            emit32(ctx, la_2r(is_d ? 0x7319FC00u : 0x7318FC00u,
                              fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)));
            return true;
        }

        case MI_VEC_FABS: {
            bool is_d = (pir_isel_vec_arr_elem_bytes(ins->arr) == 8u);
            emit32(ctx, la_2r(is_d ? 0x7311FC00u : 0x7310FC00u,
                              fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)));
            return true;
        }

        case MI_VEC_FSQRT: {
            bool is_d = (pir_isel_vec_arr_elem_bytes(ins->arr) == 8u);
            emit32(ctx, la_2r(is_d ? 0x729CE800u : 0x729CE400u,
                              fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)));
            return true;
        }

        case MI_VEC_FCMP: {
            bool is_d = (pir_isel_vec_arr_elem_bytes(ins->arr) == 8u);
            uint32_t base = is_d ? 0x0C600000u : 0x0C500000u;
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            bool unord = (ins->aux_id != 0u);
            bool swap = false;
            uint32_t cond = 0x04u;
            switch ((unsigned)ins->ops[3].u.cond) {
                case MCOND_EQ: cond = unord ? 0x0Cu : 0x04u; break;
                case MCOND_NE: cond = unord ? 0x18u : 0x10u; break;
                case MCOND_LT: cond = unord ? 0x0Au : 0x02u; break;
                case MCOND_LE: cond = unord ? 0x0Eu : 0x06u; break;
                case MCOND_GT: cond = unord ? 0x0Au : 0x02u; swap = true; break;
                case MCOND_GE: cond = unord ? 0x0Eu : 0x06u; swap = true; break;
                default: break;
            }
            uint32_t vj = swap ? vb : va;
            uint32_t vk = swap ? va : vb;
            emit32(ctx, base | (cond << 15u) | (vk << 10u) | (vj << 5u) | vd);
            return true;
        }

        case MI_VEC_CVT: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            switch ((PirVecCvtKind)ins->aux_id) {
                case PIR_VCVT_SEXT_B2H:    emit32(ctx, la_2r(0x73082000u, vd, vs)); break;
                case PIR_VCVT_SEXT_H2W:    emit32(ctx, la_2r(0x73084000u, vd, vs)); break;
                case PIR_VCVT_SEXT_W2D:    emit32(ctx, la_2r(0x73088000u, vd, vs)); break;
                case PIR_VCVT_ZEXT_B2H:    emit32(ctx, la_2r(0x730C2000u, vd, vs)); break;
                case PIR_VCVT_ZEXT_H2W:    emit32(ctx, la_2r(0x730C4000u, vd, vs)); break;
                case PIR_VCVT_ZEXT_W2D:    emit32(ctx, la_2r(0x730C8000u, vd, vs)); break;
                case PIR_VCVT_TRUNC_H2B:   emit32(ctx, la_3r(0x711E0000u, vd, vs, vs)); break;
                case PIR_VCVT_TRUNC_W2H:   emit32(ctx, la_3r(0x711E8000u, vd, vs, vs)); break;
                case PIR_VCVT_TRUNC_D2W:   emit32(ctx, la_3r(0x711F0000u, vd, vs, vs)); break;
                case PIR_VCVT_SITOFP_W2S:  emit32(ctx, la_2r(0x729E0000u, vd, vs)); break;
                case PIR_VCVT_UITOFP_W2S:  emit32(ctx, la_2r(0x729E0400u, vd, vs)); break;
                case PIR_VCVT_SITOFP_D2D:  emit32(ctx, la_2r(0x729E0800u, vd, vs)); break;
                case PIR_VCVT_UITOFP_D2D:  emit32(ctx, la_2r(0x729E0C00u, vd, vs)); break;
                case PIR_VCVT_FPTOSI_S2W:  emit32(ctx, la_2r(0x729E4800u, vd, vs)); break;
                case PIR_VCVT_FPTOUI_S2W:  emit32(ctx, la_2r(0x729E7000u, vd, vs)); break;
                case PIR_VCVT_FPTOSI_D2D:  emit32(ctx, la_2r(0x729E4C00u, vd, vs)); break;
                case PIR_VCVT_FPTOUI_D2D:  emit32(ctx, la_2r(0x729E7400u, vd, vs)); break;
                case PIR_VCVT_FPEXT_S2D:   emit32(ctx, la_2r(0x729DF000u, vd, vs)); break;
                case PIR_VCVT_FPTRUNC_D2S: emit32(ctx, la_3r(0x71468000u, vd, vs, vs)); break;
                case PIR_VCVT_NONE:        break;
            }
            return true;
        }

        case MI_VEC_FROM_GP: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t rlo = gp_num(ins->ops[1].u.preg);
            emit32(ctx, la_2r(0x729F0C00u, vd, rlo)); /* vreplgr2vr.d vd, rlo */
            if (ins->width == 16u && ins->op_count >= 3u) {
                uint32_t rhi = gp_num(ins->ops[2].u.preg);
                emit32(ctx, 0x72EBF000u | (1u << 10u) | (rhi << 5u) | vd); /* vinsgr2vr.d vd, rhi, 1 */
            }
            return true;
        }

        case MI_VEC_TO_GP: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            uint32_t w  = (uint32_t)ins->ops[2].u.imm & 1u;
            emit32(ctx, 0x72EFF000u | (w << 10u) | (vs << 5u) | rd); /* vpickve2gr.d rd, vs, w */
            return true;
        }

        case MI_VEC_ABI_COPY: {
            uint32_t vr = fp_num(ins->ops[0].u.preg);
            uint32_t av = ins->aux_id & 31u;
            if (ins->aux_width == 0u) emit32(ctx, la_vori_b(vr, av, 0u));
            else                      emit32(ctx, la_vori_b(av, vr, 0u));
            return true;
        }

        default:
            return false;
    }
}

static PirObjSymBind la64_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool la64_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    La64EncCtx *ctx = (La64EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static uint32_t la64_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
        case MI_RV32_FCVT_WU_F:
            return 32u;
        case MI_RV32_SWITCH_TBL:
        case MI_VEC_SHUFFLE:
            return 12u;
        case MI_RV32_FCVT_F_WU:
            return 10u;
        case MI_VEC_LD:
        case MI_VEC_ST:
            return 6u;
        case MI_VEC_INSERT:
            return 3u;
        case MI_RV32_SYM_ADDR: {
            int64_t off = ins->ops[1].u.sym.offset;
            if (off == 0) return 2u;
            if (off >= -2048 && off <= 2047) return 3u;
            return 7u;
        }
        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            int64_t imm = ins->ops[2].u.imm;
            return (imm >= 0 && imm <= 4095) ? 1u : 5u;
        }
        case MI_RV32_LI:
            return 4u;
        case MI_RV32_TLS_ADDR:
            return 3u;
        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE:
        case MI_RV32_FCVT_F_W:
        case MI_RV32_FCVT_W_F:
        case MI_RV32_BCC:
        case MI_VEC_CMP:
        case MI_VEC_FROM_GP:
            return 2u;
        default:
            return 1u;
    }
}

static bool la64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    La64EncCtx *ctx = (La64EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->mod        = mod;
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint64_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += la64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 20000u);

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

    uint32_t fn_sym = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                         fn_start, 0u, la64_bind(fn->linkage), PIR_SYM_FUNC);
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

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
            const La64Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = blk_off[fx->target_b];
            switch (fx->kind) {
                case LA64_FIX_B16: {
                    int64_t delta64 = (int64_t)dst - (int64_t)fx->pos;
                    if ((delta64 & 3) != 0 || delta64 < -131072 || delta64 > 131068) {
                        if (!ctx->need_branch_relax && attempt == 0) {
                            need_retry = true;
                            break;
                        }
                        fprintf(stderr,
                                "error: loongarch64 branch fixup out of range (%" PRId64 ") in '%s'\n",
                                delta64, fn->name);
                        ok = false;
                        break;
                    }
                    const uint8_t *p = ctx->obj->secs[fx->sec_idx].data + fx->pos;
                    uint32_t orig = (uint32_t)p[0] | ((uint32_t)p[1] << 8u)
                                  | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
                    uint32_t op = orig & 0xFC000000u;
                    uint32_t rj = (orig >> 5u) & 31u;
                    uint32_t rd = orig & 31u;
                    pir_obj_patch_u32_le(ctx->obj, fx->sec_idx, fx->pos,
                                         la_b16(op, rj, rd, (int32_t)delta64));
                    break;
                }
                case LA64_FIX_B26: {
                    int64_t delta64 = (int64_t)dst - (int64_t)fx->pos;
                    if ((delta64 & 3) != 0 || delta64 < -134217728 || delta64 > 134217724) {
                        fprintf(stderr,
                                "error: loongarch64 jump fixup out of range (%" PRId64 ") in '%s'\n",
                                delta64, fn->name);
                        ok = false;
                        break;
                    }
                    pir_obj_patch_u32_le(ctx->obj, fx->sec_idx, fx->pos,
                                         la_b26(0x50000000u, (int32_t)delta64));
                    break;
                }
                case LA64_FIX_JT_REL32: {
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
    ctx->mod       = NULL;
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool la64_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    La64EncCtx *ctx = (La64EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool la64_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    La64EncCtx *ctx = (La64EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_loongarch64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    La64EncCtx *ctx = (La64EncCtx *)calloc(1u, sizeof(La64EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = la64_obj_emit_header;
    em->emit_function      = la64_obj_emit_function;
    em->emit_globals       = la64_obj_emit_globals;
    em->emit_module_footer = la64_obj_emit_footer;
}
