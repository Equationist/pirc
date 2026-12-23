/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * IBM s390x (SystemZ z13, 64-bit Big-Endian) Direct ELF64 Machine-Code Encoder.
 *
 * Targets: s390x-unknown-linux-gnu, s390x-unknown-elf.
 * Note: %r0 is NEVER used as a base or index register (z/Architecture treats B=0/X=0 as literal 0).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/s390x/s390x_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard IBM s390x ELF64 relocation types */
#define R_390_PC32DBL  19u /* 32-bit PC-relative halfword disp (S + A - P) >> 1; A = +2 for inst+2 */
#define R_390_TLS_LE64 51u /* 64-bit Local-Exec TLS offset (@NTPOFF) */

/* Fixed GP register indices */
#define Z_R0  0u
#define Z_R1  1u
#define Z_R11 11u /* Frame pointer */
#define Z_R14 14u /* Link register */
#define Z_R15 15u /* Stack pointer */

typedef struct {
    PirObjBaseCtx   base;
    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    const uint32_t *blk_redir;
    PirObjFixupVec  fixups;
    PirObjConstPool cpool;
    S390SymPool     spool;
    bool            use_short_cb;
} S390EncCtx;

/* ---- Register & Range Helpers ---- */

static uint32_t gp_num(MPReg p) {
    return (p < 16u) ? (uint32_t)p : 0u;
}

static uint32_t fp_num(MPReg p) {
    return (p >= 32u && p < 48u) ? (uint32_t)(p - 32u) : 0u;
}

static uint32_t redir_blk(const S390EncCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static uint64_t cur_pos(const S390EncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}

/* ---- Raw Big-Endian Instruction Stream Emitters ---- */

static void emit16(S390EncCtx *ctx, uint16_t v) {
    pir_obj_emit_u16_be(ctx->base.obj, ctx->cur_sec, v);
}

static void emit32(S390EncCtx *ctx, uint32_t v) {
    pir_obj_emit_u32_be(ctx->base.obj, ctx->cur_sec, v);
}

static void emit48(S390EncCtx *ctx, uint16_t hi16, uint32_t lo32) {
    pir_obj_emit_u16_be(ctx->base.obj, ctx->cur_sec, hi16);
    pir_obj_emit_u32_be(ctx->base.obj, ctx->cur_sec, lo32);
}

/* ---- z/Architecture Instruction Format Encoders ---- */

/* RR (2B): op8 | r1:4 | r2:4 */
static void enc_rr(S390EncCtx *ctx, uint8_t op, uint32_t r1, uint32_t r2) {
    emit16(ctx, (uint16_t)(((uint32_t)op << 8u) | ((r1 & 15u) << 4u) | (r2 & 15u)));
}

/* RRE (4B): op16 | 0x00 | r1:4 | r2:4 */
static void enc_rre(S390EncCtx *ctx, uint16_t op16, uint32_t r1, uint32_t r2) {
    emit32(ctx, ((uint32_t)op16 << 16u) | ((r1 & 15u) << 4u) | (r2 & 15u));
}

/* RRF (4B): op16 | f3:4 | f4:4 | r1:4 | r2:4 */
static void enc_rrf(S390EncCtx *ctx, uint16_t op16, uint32_t f3, uint32_t f4,
                    uint32_t r1, uint32_t r2) {
    emit32(ctx, ((uint32_t)op16 << 16u) | ((f3 & 15u) << 12u) | ((f4 & 15u) << 8u) |
                ((r1 & 15u) << 4u) | (r2 & 15u));
}

/* RI (4B): op1:8 | r1:4 | op2:4 | imm16 */
static void enc_ri(S390EncCtx *ctx, uint8_t op1, uint32_t r1, uint8_t op2, uint16_t imm16) {
    emit32(ctx, ((uint32_t)op1 << 24u) | ((r1 & 15u) << 20u) |
                (((uint32_t)op2 & 15u) << 16u) | (uint32_t)imm16);
}

/* RIL (6B): op1:8 | r1:4 | op2:4 | imm32 */
static void enc_ril(S390EncCtx *ctx, uint8_t op1, uint32_t r1, uint8_t op2, uint32_t imm32) {
    uint16_t hi = (uint16_t)(((uint32_t)op1 << 8u) | ((r1 & 15u) << 4u) | ((uint32_t)op2 & 15u));
    emit48(ctx, hi, imm32);
}

/* RX / RS (4B): op8 | r1:4 | x2_or_r3:4 | b2:4 | d2:12 */
static void enc_rx_rs(S390EncCtx *ctx, uint8_t op, uint32_t r1, uint32_t f2,
                      uint32_t b2, uint32_t d12) {
    emit32(ctx, ((uint32_t)op << 24u) | ((r1 & 15u) << 20u) | ((f2 & 15u) << 16u) |
                ((b2 & 15u) << 12u) | (d12 & 0xFFFu));
}

/* RXY / RSY / RXE (6B): op1:8 | r1:4 | x2_or_r3:4 | b2:4 | dl12:12 | dh8:8 | op2:8 */
static void enc_rxy_rsy(S390EncCtx *ctx, uint8_t op1, uint32_t r1, uint32_t f2,
                        uint32_t b2, int64_t disp20, uint8_t op2) {
    uint32_t u  = (uint32_t)disp20 & 0xFFFFFu;
    uint32_t dl = u & 0xFFFu;
    uint32_t dh = (u >> 12u) & 0xFFu;
    uint16_t hi = (uint16_t)(((uint32_t)op1 << 8u) | ((r1 & 15u) << 4u) | (f2 & 15u));
    uint32_t lo = ((b2 & 15u) << 28u) | (dl << 16u) | (dh << 8u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
}

/* RIE-d / RIE-g (6B): op1:8 | r1:4 | f3:4 | imm16 | 0x00 | op2:8 */
static void enc_rie(S390EncCtx *ctx, uint8_t op1, uint32_t r1, uint32_t f3,
                    uint16_t imm16, uint8_t op2) {
    uint16_t hi = (uint16_t)(((uint32_t)op1 << 8u) | ((r1 & 15u) << 4u) | (f3 & 15u));
    uint32_t lo = ((uint32_t)imm16 << 16u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
}

/* ---- z13 Vector Facility (0xE7) 6-Byte Format Encoders ---- */

static uint32_t v_rxb(uint32_t v1, uint32_t v2, uint32_t v3, uint32_t v4) {
    return (((v1 >> 4u) & 1u) << 3u)
         | (((v2 >> 4u) & 1u) << 2u)
         | (((v3 >> 4u) & 1u) << 1u)
         | (((v4 >> 4u) & 1u));
}

/* VRX: 0xE7 | V1:4 | X2:4 | B2:4 | D2:12 | M3:4 | RXB:4 | op2:8 */
static void enc_vrx(S390EncCtx *ctx, uint32_t v1, uint32_t x2, uint32_t b2,
                    uint32_t d12, uint32_t m3, uint8_t op2) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u) | (x2 & 15u));
    uint32_t lo = ((b2 & 15u) << 28u) | ((d12 & 0xFFFu) << 16u) | ((m3 & 15u) << 12u)
                | (v_rxb(v1, 0u, 0u, 0u) << 8u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
}

/* VRR-a: 0xE7 | V1:4 | V2:4 | 0:8 | M5:4 | M4:4 | M3:4 | RXB:4 | op2:8 */
static void enc_vrr_a(S390EncCtx *ctx, uint32_t v1, uint32_t v2,
                      uint32_t m3, uint32_t m4, uint32_t m5, uint8_t op2) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u) | (v2 & 15u));
    uint32_t lo = ((m5 & 15u) << 20u) | ((m4 & 15u) << 16u) | ((m3 & 15u) << 12u)
                | (v_rxb(v1, v2, 0u, 0u) << 8u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
}

/* VRR-b / VRR-c: 0xE7 | V1:4 | V2:4 | V3:4 | 0:4 | M6:4 | M5:4 | M4:4 | RXB:4 | op2:8 */
static void enc_vrr_c(S390EncCtx *ctx, uint32_t v1, uint32_t v2, uint32_t v3,
                      uint32_t m4, uint32_t m5, uint32_t m6, uint8_t op2) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u) | (v2 & 15u));
    uint32_t lo = ((v3 & 15u) << 28u) | ((m6 & 15u) << 20u) | ((m5 & 15u) << 16u)
                | ((m4 & 15u) << 12u) | (v_rxb(v1, v2, v3, 0u) << 8u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
}

/* VRR-e (vperm / vsel): 0xE7 | V1:4 | V2:4 | V3:4 | 0:12 | V4:4 | RXB:4 | op2:8 */
static void enc_vrr_e(S390EncCtx *ctx, uint32_t v1, uint32_t v2, uint32_t v3,
                      uint32_t v4, uint8_t op2) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u) | (v2 & 15u));
    uint32_t lo = ((v3 & 15u) << 28u) | ((v4 & 15u) << 12u)
                | (v_rxb(v1, v2, v3, v4) << 8u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
}

/* VRR-f (vlvgp): 0xE7 | V1:4 | R2:4 | R3:4 | 0:16 | RXB:4 | 0x62 */
static void enc_vlvgp(S390EncCtx *ctx, uint32_t v1, uint32_t r2, uint32_t r3) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u) | (r2 & 15u));
    uint32_t lo = ((r3 & 15u) << 28u) | (v_rxb(v1, 0u, 0u, 0u) << 8u) | 0x62u;
    emit48(ctx, hi, lo);
}

/* VRS-b (vlvg): 0xE7 | V1:4 | R3:4 | B2:4(=0) | D2:12 | M4:4 | RXB:4 | 0x22 */
static void enc_vlvg(S390EncCtx *ctx, uint32_t v1, uint32_t r3, uint32_t idx12, uint32_t m4) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u) | (r3 & 15u));
    uint32_t lo = ((idx12 & 0xFFFu) << 16u) | ((m4 & 15u) << 12u)
                | (v_rxb(v1, 0u, 0u, 0u) << 8u) | 0x22u;
    emit48(ctx, hi, lo);
}

/* VRS-c (vlgv): 0xE7 | R1:4 | V3:4 | B2:4(=0) | D2:12 | M4:4 | RXB:4 | 0x21 */
static void enc_vlgv(S390EncCtx *ctx, uint32_t r1, uint32_t v3, uint32_t idx12, uint32_t m4) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((r1 & 15u) << 4u) | (v3 & 15u));
    uint32_t lo = ((idx12 & 0xFFFu) << 16u) | ((m4 & 15u) << 12u)
                | (v_rxb(0u, v3, 0u, 0u) << 8u) | 0x21u;
    emit48(ctx, hi, lo);
}

/* VRI-a / VRI-b (vgbm/vzero/vgm): 0xE7 | V1:4 | 0:4 | imm16 | M3:4 | RXB:4 | op2:8 */
static void enc_vri_a(S390EncCtx *ctx, uint32_t v1, uint16_t imm16, uint32_t m3, uint8_t op2) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u));
    uint32_t lo = ((uint32_t)imm16 << 16u) | ((m3 & 15u) << 12u)
                | (v_rxb(v1, 0u, 0u, 0u) << 8u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
}

/* VRI-c (vrep): 0xE7 | V1:4 | V3:4 | I2:16 | M4:4 | RXB:4 | 0x4D */
static void enc_vrep(S390EncCtx *ctx, uint32_t v1, uint32_t v3, uint16_t idx16, uint32_t m4) {
    uint16_t hi = (uint16_t)((0xE7u << 8u) | ((v1 & 15u) << 4u) | (v3 & 15u));
    uint32_t lo = ((uint32_t)idx16 << 16u) | ((m4 & 15u) << 12u)
                | (v_rxb(v1, v3, 0u, 0u) << 8u) | 0x4Du;
    emit48(ctx, hi, lo);
}

/* ---- PC-Relative & Branch Helpers ---- */

static uint64_t enc_brcl_placeholder(S390EncCtx *ctx, uint32_t mask) {
    uint64_t pos = cur_pos(ctx);
    enc_ril(ctx, 0xC0u, mask, 0x4u, 0u);
    return pos;
}

static void patch_brcl(S390EncCtx *ctx, uint64_t br_pos, uint64_t dst_pos) {
    int64_t diff = (int64_t)dst_pos - (int64_t)br_pos;
    int32_t ri32 = (int32_t)(diff / 2);
    pir_obj_patch_u32_be(ctx->base.obj, ctx->cur_sec, br_pos + 2u, (uint32_t)ri32);
}

static void add_fixup(S390EncCtx *ctx, uint64_t pos, uint32_t target_b, bool is_ri16) {
    pir_obj_fixup_push(&ctx->fixups, is_ri16 ? 1u : 0u, ctx->cur_sec, pos, target_b, 0u);
}

static void enc_brcl_block(S390EncCtx *ctx, uint32_t mask, uint32_t target_b) {
    uint64_t pos = enc_brcl_placeholder(ctx, mask);
    add_fixup(ctx, pos, redir_blk(ctx, target_b), false);
}

static void enc_cb_rr_block(S390EncCtx *ctx, bool is_32, bool is_u,
                            uint32_t a, uint32_t b, uint32_t mask, uint32_t target_b) {
    uint64_t pos = cur_pos(ctx);
    uint8_t op2  = is_32 ? (is_u ? 0x77u : 0x76u) : (is_u ? 0x65u : 0x64u);
    uint16_t hi  = (uint16_t)((0xECu << 8u) | ((a & 15u) << 4u) | (b & 15u));
    uint32_t lo  = ((mask & 15u) << 12u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
    add_fixup(ctx, pos, redir_blk(ctx, target_b), true);
}

static void enc_cb_ri_block(S390EncCtx *ctx, bool is_32, bool is_u,
                            uint32_t a, uint8_t imm8, uint32_t mask, uint32_t target_b) {
    uint64_t pos = cur_pos(ctx);
    uint8_t op2  = is_32 ? (is_u ? 0x7Fu : 0x7Eu) : (is_u ? 0x7Du : 0x7Cu);
    uint16_t hi  = (uint16_t)((0xECu << 8u) | ((a & 15u) << 4u) | (mask & 15u));
    uint32_t lo  = ((uint32_t)imm8 << 8u) | (uint32_t)op2;
    emit48(ctx, hi, lo);
    add_fixup(ctx, pos, redir_blk(ctx, target_b), true);
}

static void enc_lgrl_sym(S390EncCtx *ctx, uint32_t r1, uint32_t sym_idx) {
    uint64_t pos = cur_pos(ctx);
    enc_ril(ctx, 0xC4u, r1, 0x8u, 0u);
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos + 2u, sym_idx, R_390_PC32DBL, 2);
}

static void enc_larl_sym(S390EncCtx *ctx, uint32_t r1, uint32_t sym_idx) {
    uint64_t pos = cur_pos(ctx);
    enc_ril(ctx, 0xC0u, r1, 0x0u, 0u);
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos + 2u, sym_idx, R_390_PC32DBL, 2);
}

static void enc_brasl_sym(S390EncCtx *ctx, uint32_t r1, uint32_t sym_idx, int64_t sym_off) {
    uint64_t pos = cur_pos(ctx);
    enc_ril(ctx, 0xC0u, r1, 0x5u, 0u);
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos + 2u, sym_idx, R_390_PC32DBL, sym_off + 2);
}

/* ---- O(1) Constant & Symbol Literal Pools ---- */

static uint32_t cpool_get_sym(S390EncCtx *ctx, uint64_t bits, uint8_t width) {
    return pir_obj_const_pool_intern(&ctx->cpool, ctx->base.obj, bits, width, width);
}

static uint32_t spool_get_sym(S390EncCtx *ctx, const char *name, int64_t offset, bool is_tls) {
    bool is_new = false;
    uint32_t id = s390_sym_pool_intern(&ctx->spool, name, offset, is_tls, &is_new);
    if (is_new) {
        char lname[64];
        snprintf(lname, sizeof(lname), ".Lsy_%u_%u", ctx->cur_fn_idx, id);
        ctx->spool.data[id].sym_idx = pir_obj_find_or_add_sym(ctx->base.obj, lname, true);
    }
    return ctx->spool.data[id].sym_idx;
}

/* ---- Immediate & Address Helpers ---- */

static void enc_li64(S390EncCtx *ctx, uint32_t reg, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (s390_fits_s16(sv)) {
        enc_ri(ctx, 0xA7u, reg, 0x9u, (uint16_t)(int16_t)sv);           /* lghi */
    } else if (s390_fits_s32(sv)) {
        enc_ril(ctx, 0xC0u, reg, 0x1u, (uint32_t)(int32_t)sv);          /* lgfi */
    } else if (val <= 0xFFFFFFFFu) {
        enc_ril(ctx, 0xC0u, reg, 0xFu, (uint32_t)val);                  /* llilf */
    } else {
        enc_ril(ctx, 0xC0u, reg, 0x8u, (uint32_t)(val >> 32u));         /* iihf */
        enc_ril(ctx, 0xC0u, reg, 0x9u, (uint32_t)(val & 0xFFFFFFFFu));  /* iilf */
    }
}

static void enc_add_imm_inplace(S390EncCtx *ctx, uint32_t reg, int64_t imm, uint32_t scratch) {
    if (s390_fits_s16(imm)) {
        enc_ri(ctx, 0xA7u, reg, 0xBu, (uint16_t)(int16_t)imm);          /* aghi */
    } else if (s390_fits_s32(imm)) {
        enc_ril(ctx, 0xC2u, reg, 0x8u, (uint32_t)(int32_t)imm);         /* agfi */
    } else {
        enc_li64(ctx, scratch, (uint64_t)imm);
        enc_rre(ctx, 0xB908u, reg, scratch);                            /* agr */
    }
}

static uint32_t enc_addr_r1(S390EncCtx *ctx, MPReg base, int64_t disp, int64_t *out_disp) {
    uint32_t br = gp_num(base);
    if (s390_fits_s20(disp)) {
        *out_disp = disp;
        return br;
    }
    enc_li64(ctx, Z_R1, (uint64_t)disp);
    enc_rre(ctx, 0xB908u, Z_R1, br);                                    /* agr %r1, br */
    *out_disp = 0;
    return Z_R1;
}

static uint32_t enc_addr_r1_u12(S390EncCtx *ctx, MPReg base, int64_t disp, int64_t *out_disp) {
    uint32_t br = gp_num(base);
    if (disp >= 0 && disp <= 4095) {
        *out_disp = disp;
        return br;
    }
    if (s390_fits_s20(disp)) {
        enc_rxy_rsy(ctx, 0xE3u, Z_R1, 0u, br, disp, 0x71u);             /* lay %r1, disp(br) */
    } else {
        enc_li64(ctx, Z_R1, (uint64_t)disp);
        enc_rre(ctx, 0xB908u, Z_R1, br);                                /* agr %r1, br */
    }
    *out_disp = 0;
    return Z_R1;
}

static void enc_cmpr(S390EncCtx *ctx, uint32_t a, uint32_t b, bool is_u, uint8_t width) {
    if (width == 4u) {
        enc_rr(ctx, is_u ? 0x15u /* clr */ : 0x19u /* cr */, a, b);
    } else {
        enc_rre(ctx, is_u ? 0xB921u /* clgr */ : 0xB920u /* cgr */, a, b);
    }
}

static void enc_cmpi(S390EncCtx *ctx, uint32_t reg, int64_t imm, bool is_u, uint8_t width) {
    bool is_32 = (width == 4u);
    if (!is_u) {
        if (imm == 0) {
            if (is_32) enc_rr(ctx, 0x12u, reg, reg);                    /* ltr */
            else       enc_rre(ctx, 0xB902u, reg, reg);                 /* ltgr */
        } else if (s390_fits_s16(imm)) {
            enc_ri(ctx, 0xA7u, reg, is_32 ? 0xEu : 0xFu, (uint16_t)(int16_t)imm); /* chi/cghi */
        } else if (s390_fits_s32(imm)) {
            enc_ril(ctx, 0xC2u, reg, is_32 ? 0xDu : 0xCu, (uint32_t)(int32_t)imm); /* cfi/cgfi */
        } else {
            enc_li64(ctx, Z_R0, (uint64_t)imm);
            enc_cmpr(ctx, reg, Z_R0, false, width);
        }
    } else {
        uint64_t u = (uint64_t)imm;
        if (u <= 0xFFFFFFFFULL) {
            enc_ril(ctx, 0xC2u, reg, is_32 ? 0xFu : 0xEu, (uint32_t)u); /* clfi/clgfi */
        } else {
            enc_li64(ctx, Z_R0, u);
            enc_cmpr(ctx, reg, Z_R0, true, width);
        }
    }
}

/* ---- MIR Instruction Encoder ---- */

static bool encode_inst(S390EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    (void)mf;

    switch ((unsigned)ins->op) {
        case MI_T2_LI:
            enc_li64(ctx, gp_num(ins->ops[0].u.preg), (uint64_t)ins->ops[1].u.imm);
            return true;

        case MI_T2_MOV: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            if (d != s) enc_rre(ctx, 0xB904u, d, s);                    /* lgr */
            return true;
        }

        case MI_T2_SYM_ADDR: {
            uint32_t d      = gp_num(ins->ops[0].u.preg);
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off     = ins->ops[1].u.sym.offset;
            bool is_tls     = ins->ops[1].u.sym.is_tls && pir_os_is_elf_unix(ctx->base.target->os);
            if (is_tls) {
                uint32_t lsym = spool_get_sym(ctx, sym, 0, true);
                enc_rre(ctx, 0xB24Fu, Z_R0, 0u);                        /* ear %r0, %a0 */
                enc_rxy_rsy(ctx, 0xEBu, Z_R0, Z_R0, 0u, 32, 0x0Du);     /* sllg %r0, %r0, 32 */
                enc_rre(ctx, 0xB24Fu, Z_R0, 1u);                        /* ear %r0, %a1 */
                enc_lgrl_sym(ctx, d, lsym);                             /* lgrl d, .Lsy */
                enc_rre(ctx, 0xB908u, d, Z_R0);                         /* agr d, %r0 */
                if (off != 0) enc_add_imm_inplace(ctx, d, off, Z_R0);
            } else {
                uint32_t lsym = spool_get_sym(ctx, sym, off, false);
                enc_lgrl_sym(ctx, d, lsym);                             /* lgrl d, .Lsy */
            }
            return true;
        }

        case MI_T2_PUSH: {
            int64_t  fsz       = ins->ops[0].u.imm;
            uint32_t first_gp  = (ins->op_count >= 3u) ? (uint32_t)ins->ops[1].u.imm : 6u;
            uint32_t last_gp   = (ins->op_count >= 3u) ? (uint32_t)ins->ops[2].u.imm : 15u;
            bool     is_var    = (ins->aux_id & 1u) != 0u;
            bool     use_fp    = (ins->aux_id & 2u) != 0u;
            bool     has_calls = (ins->aux_id & 4u) != 0u;
            if (is_var) {
                enc_rxy_rsy(ctx, 0xEBu, 2u, 15u, Z_R15, 16, 0x24u);     /* stmg %r2, %r15, 16(%r15) */
                enc_rx_rs(ctx, 0x60u, 0u, 0u, Z_R15, 128u);             /* std %f0, 128(%r15) */
                enc_rx_rs(ctx, 0x60u, 2u, 0u, Z_R15, 136u);             /* std %f2, 136(%r15) */
                enc_rx_rs(ctx, 0x60u, 4u, 0u, Z_R15, 144u);             /* std %f4, 144(%r15) */
                enc_rx_rs(ctx, 0x60u, 6u, 0u, Z_R15, 152u);             /* std %f6, 152(%r15) */
            } else if (first_gp <= last_gp) {
                int64_t disp = 48 + ((int64_t)first_gp - 6) * 8;
                if (first_gp == last_gp) {
                    enc_rxy_rsy(ctx, 0xE3u, first_gp, 0u, Z_R15, disp, 0x24u); /* stg */
                } else {
                    enc_rxy_rsy(ctx, 0xEBu, first_gp, last_gp, Z_R15, disp, 0x24u); /* stmg */
                }
            }
            if (use_fp) {
                enc_rre(ctx, 0xB904u, Z_R11, Z_R15);                    /* lgr %r11, %r15 */
            } else if (has_calls && fsz > 0) {
                enc_rre(ctx, 0xB904u, Z_R0, Z_R15);                     /* lgr %r0, %r15 */
            }
            if (fsz > 0) {
                enc_add_imm_inplace(ctx, Z_R15, -fsz, Z_R1);
            }
            if (use_fp) {
                enc_rxy_rsy(ctx, 0xE3u, Z_R11, 0u, Z_R15, 0, 0x24u);    /* stg %r11, 0(%r15) */
            } else if (has_calls && fsz > 0) {
                enc_rxy_rsy(ctx, 0xE3u, Z_R0, 0u, Z_R15, 0, 0x24u);     /* stg %r0, 0(%r15) */
            }
            return true;
        }

        case MI_T2_POP: {
            int64_t  fsz      = (ins->op_count >= 1u) ? ins->ops[0].u.imm : 0;
            uint32_t first_gp = (ins->op_count >= 3u) ? (uint32_t)ins->ops[1].u.imm : 6u;
            uint32_t last_gp  = (ins->op_count >= 3u) ? (uint32_t)ins->ops[2].u.imm : 15u;
            bool     use_fp   = (ins->op_count >= 3u) ? ((ins->aux_id & 2u) != 0u) : true;
            uint32_t rf       = (first_gp < 6u) ? 6u : first_gp;
            if (use_fp) {
                int64_t disp = 48 + ((int64_t)rf - 6) * 8;
                enc_rxy_rsy(ctx, 0xEBu, rf, Z_R15, Z_R11, disp, 0x04u); /* lmg */
            } else if (rf <= last_gp && last_gp == 15u && fsz > 0 &&
                       s390_fits_s20(fsz + 48 + ((int64_t)rf - 6) * 8)) {
                int64_t disp = fsz + 48 + ((int64_t)rf - 6) * 8;
                enc_rxy_rsy(ctx, 0xEBu, rf, Z_R15, Z_R15, disp, 0x04u); /* lmg */
            } else {
                if (fsz > 0) {
                    enc_add_imm_inplace(ctx, Z_R15, fsz, Z_R1);
                }
                if (rf <= last_gp) {
                    uint32_t re  = (last_gp == 15u) ? 14u : last_gp;
                    int64_t disp = 48 + ((int64_t)rf - 6) * 8;
                    if (rf == re) {
                        enc_rxy_rsy(ctx, 0xE3u, rf, 0u, Z_R15, disp, 0x04u); /* lg */
                    } else if (rf < re) {
                        enc_rxy_rsy(ctx, 0xEBu, rf, re, Z_R15, disp, 0x04u); /* lmg */
                    }
                }
            }
            return true;
        }

        case MI_T2_RET:
            enc_rr(ctx, 0x07u, 15u, Z_R14);                             /* br %r14 */
            return true;

        case MI_T2_LD:
        case MI_T2_LD_IDX: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            S390LoadDesc ld = s390_load_desc(ins->width, ins->is_signed);
            if (ins->op == MI_T2_LD) {
                int64_t imm = 0;
                uint32_t br = enc_addr_r1(ctx, ins->ops[1].u.preg, ins->ops[2].u.imm, &imm);
                enc_rxy_rsy(ctx, 0xE3u, d, 0u, br, imm, ld.op2);
            } else {
                enc_rxy_rsy(ctx, 0xE3u, d, gp_num(ins->ops[2].u.preg),
                            gp_num(ins->ops[1].u.preg), ins->ops[3].u.imm, ld.op2);
            }
            return true;
        }

        case MI_T2_ST:
        case MI_T2_ST_IDX: {
            uint32_t s = gp_num(ins->ops[0].u.preg);
            S390StoreDesc sd = s390_store_desc(ins->width);
            uint32_t xr = 0u, br;
            int64_t imm = 0;
            if (ins->op == MI_T2_ST) {
                br = enc_addr_r1(ctx, ins->ops[1].u.preg, ins->ops[2].u.imm, &imm);
            } else {
                br  = gp_num(ins->ops[1].u.preg);
                xr  = gp_num(ins->ops[2].u.preg);
                imm = ins->ops[3].u.imm;
            }
            if (sd.mn_rx && imm >= 0 && imm <= 4095) {
                enc_rx_rs(ctx, sd.op_rx, s, xr, br, (uint32_t)imm);
            } else {
                enc_rxy_rsy(ctx, 0xE3u, s, xr, br, imm, sd.op_rxy);
            }
            return true;
        }

        case MI_T2_VLD:
        case MI_T2_VST: {
            uint32_t r  = fp_num(ins->ops[0].u.preg);
            int64_t imm = 0;
            uint32_t br = enc_addr_r1(ctx, ins->ops[1].u.preg, ins->ops[2].u.imm, &imm);
            bool is_ld  = (ins->op == MI_T2_VLD);
            bool is_d   = (ins->width == 8u);
            if (imm >= 0 && imm <= 4095) {
                uint8_t op = is_ld ? (is_d ? 0x68u : 0x78u) : (is_d ? 0x60u : 0x70u);
                enc_rx_rs(ctx, op, r, 0u, br, (uint32_t)imm);
            } else {
                uint8_t op2 = is_ld ? (is_d ? 0x65u : 0x64u) : (is_d ? 0x67u : 0x66u);
                enc_rxy_rsy(ctx, 0xEDu, r, 0u, br, imm, op2);
            }
            return true;
        }

        case MI_T2_ADD:
        case MI_T2_SUB:
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            const S390AluDesc *ad = s390_alu_desc(ins->op);
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint32_t b = gp_num(ins->ops[2].u.preg);
            if (d == a)                  enc_rre(ctx, ad->op2, d, b);
            else if (d == b && ad->comm) enc_rre(ctx, ad->op2, d, a);
            else                         enc_rrf(ctx, ad->op3, b, 0u, d, a);
            return true;
        }

        case MI_T2_NEG:
            enc_rre(ctx, 0xB903u, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg)); /* lcgr */
            return true;

        case MI_T2_ANDI: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint64_t u = (uint64_t)ins->ops[2].u.imm;
            uint32_t ri3 = 0u, ri4 = 0u;
            if (u == 0xFFu) {
                enc_rre(ctx, 0xB984u, d, a);                            /* llgcr */
            } else if (u == 0xFFFFu) {
                enc_rre(ctx, 0xB985u, d, a);                            /* llghr */
            } else if (u == 0xFFFFFFFFULL) {
                enc_rre(ctx, 0xB916u, d, a);                            /* llgfr */
            } else if (s390_risbgn_and_mask(u, &ri3, &ri4)) {
                uint16_t hi = (uint16_t)((0xECu << 8u) | ((d & 15u) << 4u) | (a & 15u));
                uint32_t lo = ((ri3 & 0xFFu) << 24u) | ((ri4 & 0xFFu) << 16u) | 0x59u; /* risbgn */
                emit48(ctx, hi, lo);
            } else if ((u & ~UINT64_C(0xFFFF)) == ~UINT64_C(0xFFFF)) {
                if (d != a) enc_rre(ctx, 0xB904u, d, a);                /* lgr */
                enc_ri(ctx, 0xA5u, d, 0x7u, (uint16_t)(u & 0xFFFFu));   /* nill */
            } else if ((u & ~UINT64_C(0xFFFFFFFF)) == ~UINT64_C(0xFFFFFFFF)) {
                if (d != a) enc_rre(ctx, 0xB904u, d, a);                /* lgr */
                enc_ril(ctx, 0xC0u, d, 0xBu, (uint32_t)(u & 0xFFFFFFFFu)); /* nilf */
            } else if (u <= 0xFFFFu) {
                enc_rre(ctx, 0xB985u, d, a);                            /* llghr */
                enc_ri(ctx, 0xA5u, d, 0x7u, (uint16_t)u);               /* nill */
            } else if (u <= 0xFFFFFFFFULL) {
                enc_rre(ctx, 0xB916u, d, a);                            /* llgfr */
                enc_ril(ctx, 0xC0u, d, 0xBu, (uint32_t)u);              /* nilf */
            } else {
                enc_li64(ctx, Z_R0, u);
                if (d == a) enc_rre(ctx, 0xB980u, d, Z_R0);             /* ngr */
                else        enc_rrf(ctx, 0xB9E4u, Z_R0, 0u, d, a);      /* ngrk */
            }
            return true;
        }

        case MI_T2_ORI: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint64_t u = (uint64_t)ins->ops[2].u.imm;
            if (d != a) enc_rre(ctx, 0xB904u, d, a);                    /* lgr */
            if (u <= 0xFFFFu) {
                enc_ri(ctx, 0xA5u, d, 0xBu, (uint16_t)u);               /* oill */
            } else if (u <= 0xFFFFFFFFULL) {
                enc_ril(ctx, 0xC0u, d, 0xDu, (uint32_t)u);              /* oilf */
            } else {
                enc_li64(ctx, Z_R0, u);
                enc_rre(ctx, 0xB981u, d, Z_R0);                         /* ogr */
            }
            return true;
        }

        case MI_T2_XORI: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint64_t u = (uint64_t)ins->ops[2].u.imm;
            if (d != a) enc_rre(ctx, 0xB904u, d, a);                    /* lgr */
            if (u <= 0xFFFFFFFFULL) {
                enc_ril(ctx, 0xC0u, d, 0x7u, (uint32_t)u);              /* xilf */
            } else {
                enc_li64(ctx, Z_R0, u);
                enc_rre(ctx, 0xB982u, d, Z_R0);                         /* xgr */
            }
            return true;
        }

        case MI_T2_MUL: {
            if (ins->aux_id == 1u || ins->aux_id == 2u) {
                /* 64x64 -> 128-bit wide multiply: ops = (lo, hi, a, b). */
                uint32_t lo = gp_num(ins->ops[0].u.preg);
                uint32_t hi = gp_num(ins->ops[1].u.preg);
                uint32_t a  = gp_num(ins->ops[2].u.preg);
                uint32_t b  = gp_num(ins->ops[3].u.preg);
                enc_rre(ctx, 0xB904u, Z_R1, a);                         /* lgr %r1, a */
                enc_rre(ctx, 0xB986u, Z_R0, b);                         /* mlgr %r0, b */
                if (ins->aux_id == 2u) {
                    enc_rre(ctx, 0xB902u, a, a);                        /* ltgr a, a */
                    uint64_t br1 = enc_brcl_placeholder(ctx, 10u);      /* jghe l1 */
                    enc_rre(ctx, 0xB909u, Z_R0, b);                     /* sgr %r0, b */
                    patch_brcl(ctx, br1, cur_pos(ctx));
                    enc_rre(ctx, 0xB902u, b, b);                        /* ltgr b, b */
                    uint64_t br2 = enc_brcl_placeholder(ctx, 10u);      /* jghe l2 */
                    enc_rre(ctx, 0xB909u, Z_R0, a);                     /* sgr %r0, a */
                    patch_brcl(ctx, br2, cur_pos(ctx));
                }
                enc_rre(ctx, 0xB904u, hi, Z_R0);                        /* lgr hi, %r0 */
                enc_rre(ctx, 0xB904u, lo, Z_R1);                        /* lgr lo, %r1 */
            } else if (ins->ops[2].kind == MOP_IMM) {
                uint32_t d  = gp_num(ins->ops[0].u.preg);
                uint32_t a  = gp_num(ins->ops[1].u.preg);
                int64_t imm = ins->ops[2].u.imm;
                if (d != a) enc_rre(ctx, 0xB904u, d, a);                /* lgr */
                if (s390_fits_s16(imm)) {
                    enc_ri(ctx, 0xA7u, d, 0xDu, (uint16_t)(int16_t)imm); /* mghi */
                } else if (s390_fits_s32(imm)) {
                    enc_ril(ctx, 0xC2u, d, 0x0u, (uint32_t)(int32_t)imm); /* msgfi */
                } else {
                    enc_li64(ctx, Z_R0, (uint64_t)imm);
                    enc_rre(ctx, 0xB90Cu, d, Z_R0);                     /* msgr */
                }
            } else {
                uint32_t d = gp_num(ins->ops[0].u.preg);
                uint32_t a = gp_num(ins->ops[1].u.preg);
                uint32_t b = gp_num(ins->ops[2].u.preg);
                if (d == a) {
                    enc_rre(ctx, 0xB90Cu, d, b);                        /* msgr */
                } else if (d == b) {
                    enc_rre(ctx, 0xB90Cu, d, a);                        /* msgr */
                } else {
                    enc_rre(ctx, 0xB904u, d, a);                        /* lgr */
                    enc_rre(ctx, 0xB90Cu, d, b);                        /* msgr */
                }
            }
            return true;
        }

        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR: {
            S390LoadDesc sd = s390_shift_desc(ins->op, ins->aux_id, ins->width);
            enc_rxy_rsy(ctx, 0xEBu, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                        gp_num(ins->ops[2].u.preg), 0, sd.op2);
            return true;
        }

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            if (ins->op == MI_T2_LSRI && ins->aux_id == 0u && ins->width < 8u) {
                uint32_t bits = (uint32_t)ins->width * 8u;
                uint32_t sh   = (uint32_t)(ins->ops[2].u.imm & (int64_t)(bits - 1u));
                uint32_t i3   = (64u - bits) + sh;
                uint32_t i4   = 63u | 128u;
                uint32_t i5   = (64u - sh) & 63u;
                uint16_t hi   = (uint16_t)((0xECu << 8u) |
                                           (gp_num(ins->ops[0].u.preg) << 4u) |
                                           gp_num(ins->ops[1].u.preg));
                uint32_t lo   = ((i3 & 0xFFu) << 24u) | ((i4 & 0xFFu) << 16u) |
                                ((i5 & 0xFFu) << 8u) | 0x59u; /* risbgn */
                emit48(ctx, hi, lo);
                return true;
            }
            S390LoadDesc sd = s390_shift_desc(ins->op, ins->aux_id, ins->width);
            enc_rxy_rsy(ctx, 0xEBu, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                        0u, ins->ops[2].u.imm & 63, sd.op2);
            return true;
        }

        case MI_T2_DIV: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint32_t b = gp_num(ins->ops[2].u.preg);
            if (ins->is_signed) {
                /* Guard INT64_MIN / -1 (dsgr raises Fixed-Point Divide Exception). */
                enc_ri(ctx, 0xA7u, b, 0xFu, 0xFFFFu);                   /* cghi b, -1 */
                uint64_t br_div1 = enc_brcl_placeholder(ctx, 7u);       /* jgne l_div */
                enc_ril(ctx, 0xC0u, Z_R0, 0x8u, 0x80000000u);           /* iihf %r0, 0x80000000 */
                enc_ril(ctx, 0xC0u, Z_R0, 0x9u, 0u);                    /* iilf %r0, 0 */
                enc_rre(ctx, 0xB920u, a, Z_R0);                         /* cgr a, %r0 */
                uint64_t br_div2 = enc_brcl_placeholder(ctx, 7u);       /* jgne l_div */
                if (ins->aux_id != 0u) enc_ri(ctx, 0xA7u, d, 0x9u, 0u); /* lghi d, 0 */
                else if (d != a)       enc_rre(ctx, 0xB904u, d, a);     /* lgr d, a */
                uint64_t br_done = enc_brcl_placeholder(ctx, 15u);      /* jg l_done */
                uint64_t l_div   = cur_pos(ctx);
                patch_brcl(ctx, br_div1, l_div);
                patch_brcl(ctx, br_div2, l_div);
                enc_rre(ctx, 0xB904u, Z_R1, a);                         /* lgr %r1, a */
                enc_rre(ctx, 0xB90Du, Z_R0, b);                         /* dsgr %r0, b */
                enc_rre(ctx, 0xB904u, d, (ins->aux_id != 0u) ? Z_R0 : Z_R1);
                patch_brcl(ctx, br_done, cur_pos(ctx));
            } else {
                enc_ri(ctx, 0xA7u, Z_R0, 0x9u, 0u);                     /* lghi %r0, 0 */
                enc_rre(ctx, 0xB904u, Z_R1, a);                         /* lgr %r1, a */
                enc_rre(ctx, 0xB987u, Z_R0, b);                         /* dlgr %r0, b */
                enc_rre(ctx, 0xB904u, d, (ins->aux_id != 0u) ? Z_R0 : Z_R1);
            }
            return true;
        }

        case MI_T2_ADDI: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t s  = gp_num(ins->ops[1].u.preg);
            int64_t imm = ins->ops[2].u.imm;
            if (imm == 0) {
                if (d != s) enc_rre(ctx, 0xB904u, d, s);                /* lgr */
            } else if (d == s && s390_fits_s16(imm)) {
                enc_ri(ctx, 0xA7u, d, 0xBu, (uint16_t)(int16_t)imm);    /* aghi */
            } else if (s != 0u && imm >= 0 && imm <= 4095) {
                enc_rx_rs(ctx, 0x41u, d, 0u, s, (uint32_t)imm);         /* la */
            } else if (s390_fits_s16(imm)) {
                enc_rie(ctx, 0xECu, d, s, (uint16_t)(int16_t)imm, 0xD9u); /* aghik */
            } else if (s != 0u && s390_fits_s20(imm)) {
                enc_rxy_rsy(ctx, 0xE3u, d, 0u, s, imm, 0x71u);          /* lay */
            } else if (d == s && s390_fits_s32(imm)) {
                enc_ril(ctx, 0xC2u, d, 0x8u, (uint32_t)(int32_t)imm);   /* agfi */
            } else {
                enc_li64(ctx, Z_R0, (uint64_t)imm);
                if (d == s) enc_rre(ctx, 0xB908u, d, Z_R0);             /* agr */
                else        enc_rrf(ctx, 0xB9E8u, Z_R0, 0u, d, s);      /* agrk */
            }
            return true;
        }

        case MI_T2_EXT: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            S390ExtDesc ed = s390_ext_desc(ins->width, ins->is_signed);
            if (ed.op)       enc_rre(ctx, ed.op, d, s);
            else if (d != s) enc_rre(ctx, 0xB904u, d, s);               /* lgr */
            return true;
        }

        case MI_T2_CMP_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint32_t b = gp_num(ins->ops[2].u.preg);
            MCond mc   = ins->ops[3].u.cond;
            enc_cmpr(ctx, a, b, s390_cond_is_unsigned(mc), ins->width);
            enc_ri(ctx, 0xA7u, d, 0x9u, 0u);                            /* lghi d, 0 */
            enc_rie(ctx, 0xECu, d, s390_int_mask(mc), 1u, 0x46u);       /* locghi d, 1, m */
            return true;
        }

        case MI_T2_CMPI_SET: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t a  = gp_num(ins->ops[1].u.preg);
            int64_t imm = ins->ops[2].u.imm;
            MCond mc    = ins->ops[3].u.cond;
            enc_cmpi(ctx, a, imm, s390_cond_is_unsigned(mc), ins->width);
            enc_ri(ctx, 0xA7u, d, 0x9u, 0u);                            /* lghi d, 0 */
            enc_rie(ctx, 0xECu, d, s390_int_mask(mc), 1u, 0x46u);       /* locghi d, 1, m */
            return true;
        }

        case MI_T2_CMP_SELECT: {
            MPReg    dr = ins->ops[0].u.preg;
            uint32_t d  = gp_num(dr);
            MCond    mc = (MCond)ins->aux_id;
            uint32_t m;
            if (ins->aux_id2 != 0u) {
                enc_rre(ctx, ins->aux_width == 8u ? 0xB319u /* cdbr */ : 0xB309u /* cebr */,
                        fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg));
                m = s390_fp_mask(mc, ins->is_signed ? 1u : 0u);
            } else {
                uint32_t a = gp_num(ins->ops[1].u.preg);
                if (ins->ops[2].kind == MOP_IMM) {
                    enc_cmpi(ctx, a, ins->ops[2].u.imm, s390_cond_is_unsigned(mc), ins->width);
                } else {
                    enc_cmpr(ctx, a, gp_num(ins->ops[2].u.preg), s390_cond_is_unsigned(mc), ins->width);
                }
                m = s390_int_mask(mc);
            }
            uint32_t inv_m = 15u ^ m;
            bool tv_imm    = (ins->ops[3].kind == MOP_IMM);
            bool fv_imm    = (ins->ops[4].kind == MOP_IMM);
            if (!tv_imm && dr == ins->ops[3].u.preg) {
                if (fv_imm) {
                    enc_rie(ctx, 0xECu, d, inv_m, (uint16_t)(int16_t)ins->ops[4].u.imm, 0x46u);
                } else if (dr != ins->ops[4].u.preg) {
                    enc_rrf(ctx, 0xB9E2u, inv_m, 0u, d, gp_num(ins->ops[4].u.preg)); /* locgr */
                }
            } else if (!fv_imm && dr == ins->ops[4].u.preg) {
                if (tv_imm) {
                    enc_rie(ctx, 0xECu, d, m, (uint16_t)(int16_t)ins->ops[3].u.imm, 0x46u);
                } else {
                    enc_rrf(ctx, 0xB9E2u, m, 0u, d, gp_num(ins->ops[3].u.preg)); /* locgr */
                }
            } else {
                if (fv_imm) {
                    enc_ri(ctx, 0xA7u, d, 0x9u, (uint16_t)(int16_t)ins->ops[4].u.imm); /* lghi */
                } else {
                    enc_rre(ctx, 0xB904u, d, gp_num(ins->ops[4].u.preg));              /* lgr  */
                }
                if (tv_imm) {
                    enc_rie(ctx, 0xECu, d, m, (uint16_t)(int16_t)ins->ops[3].u.imm, 0x46u);
                } else {
                    enc_rrf(ctx, 0xB9E2u, m, 0u, d, gp_num(ins->ops[3].u.preg)); /* locgr */
                }
            }
            return true;
        }

        case MI_T2_SELECT: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t cn = gp_num(ins->ops[1].u.preg);
            uint32_t t  = gp_num(ins->ops[2].u.preg);
            uint32_t f  = gp_num(ins->ops[3].u.preg);
            enc_ri(ctx, 0xA7u, cn, 0x1u, 255u);                         /* tmll cn, 255 */
            if (d == t) {
                if (d != f) enc_rrf(ctx, 0xB9E2u, 8u, 0u, d, f);        /* locgr d, f, 8 */
            } else if (d == f) {
                enc_rrf(ctx, 0xB9E2u, 7u, 0u, d, t);                    /* locgr d, t, 7 */
            } else {
                enc_rre(ctx, 0xB904u, d, f);                            /* lgr d, f */
                enc_rrf(ctx, 0xB9E2u, 7u, 0u, d, t);                    /* locgr d, t, 7 */
            }
            return true;
        }

        case MI_T2_FSELECT: {
            uint32_t d  = fp_num(ins->ops[0].u.preg);
            uint32_t cn = gp_num(ins->ops[1].u.preg);
            uint32_t t  = fp_num(ins->ops[2].u.preg);
            uint32_t f  = fp_num(ins->ops[3].u.preg);
            enc_ri(ctx, 0xA7u, cn, 0x1u, 255u);                         /* tmll cn, 255 */
            uint64_t br_f = enc_brcl_placeholder(ctx, 8u);              /* jge l_f */
            if (d != t) enc_rr(ctx, 0x28u, d, t);                       /* ldr d, t */
            uint64_t br_e = enc_brcl_placeholder(ctx, 15u);             /* jg l_e */
            patch_brcl(ctx, br_f, cur_pos(ctx));
            if (d != f) enc_rr(ctx, 0x28u, d, f);                       /* ldr d, f */
            patch_brcl(ctx, br_e, cur_pos(ctx));
            return true;
        }

        case MI_T2_LOAD_IMM_FP: {
            uint32_t d    = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint64_t val  = (ins->width == 4u) ? ((bits & 0xFFFFFFFFu) << 32u) : bits;
            if (val == 0u) {
                enc_rre(ctx, 0xB375u, d, 0u);                           /* lzdr d */
            } else {
                uint32_t csym = cpool_get_sym(ctx, val, 8u);
                enc_lgrl_sym(ctx, Z_R0, csym);                          /* lgrl %r0, .Lfc */
                enc_rre(ctx, 0xB3C1u, d, Z_R0);                         /* ldgr d, %r0 */
            }
            return true;
        }

        case MI_T2_VMOV_F: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t s = fp_num(ins->ops[1].u.preg);
            if (d != s) {
                if (ins->width == 16u) enc_vrr_a(ctx, d, s, 0u, 0u, 0u, 0x56u); /* vlr */
                else                   enc_rr(ctx, 0x28u, d, s);                /* ldr */
            }
            return true;
        }

        case MI_T2_VMOV_S2G: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = fp_num(ins->ops[1].u.preg);
            enc_rre(ctx, 0xB3CDu, d, s);                                /* lgdr */
            if (ins->width == 4u) {
                enc_rxy_rsy(ctx, 0xEBu, d, d, 0u, 32, 0x0Cu);           /* srlg d, d, 32 */
            }
            return true;
        }

        case MI_T2_VMOV_G2S: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            if (ins->width == 4u) {
                enc_rxy_rsy(ctx, 0xEBu, Z_R0, s, 0u, 32, 0x0Du);        /* sllg %r0, s, 32 */
                enc_rre(ctx, 0xB3C1u, d, Z_R0);                         /* ldgr d, %r0 */
            } else {
                enc_rre(ctx, 0xB3C1u, d, s);                            /* ldgr d, s */
            }
            return true;
        }

        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV: {
            const S390FpBinDesc *fd = s390_fp_bin_desc(ins->op);
            uint16_t op2 = (ins->width == 8u) ? fd->op_d : fd->op_s;
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t a = fp_num(ins->ops[1].u.preg);
            uint32_t b = fp_num(ins->ops[2].u.preg);
            if (d == a) {
                enc_rre(ctx, op2, d, b);
            } else if (d == b && fd->comm) {
                enc_rre(ctx, op2, d, a);
            } else {
                enc_rr(ctx, 0x28u, d, a);                               /* ldr d, a */
                enc_rre(ctx, op2, d, b);
            }
            return true;
        }

        case MI_T2_FMADD: {
            bool is_d = (ins->width == 8u);
            uint16_t op16 = (ins->aux_id == 1u) ? (is_d ? 0xB31Fu /* msdbr */ : 0xB30Fu /* msebr */)
                                                : (is_d ? 0xB31Eu /* madbr */ : 0xB30Eu /* maebr */);
            enc_rrf(ctx, op16, fp_num(ins->ops[0].u.preg), 0u,
                    fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg));
            return true;
        }

        case MI_T2_BITOP: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            if (ins->aux_id == 0u) {
                /* CLZ via flogr %r0, rs (clobbers %r0:%r1) */
                S390ExtDesc zed = s390_ext_desc(ins->width, false);
                if (!zed.op) {
                    enc_rre(ctx, 0xB983u, Z_R0, s);                              /* flogr %r0, s */
                } else {
                    int16_t adj = (int16_t)(-64 + (int)ins->width * 8);
                    enc_rre(ctx, zed.op, Z_R0, s);
                    enc_rre(ctx, 0xB983u, Z_R0, Z_R0);                           /* flogr %r0, %r0 */
                    enc_ri(ctx, 0xA7u, Z_R0, 0xBu, (uint16_t)adj);               /* aghi %r0, adj */
                }
                enc_rre(ctx, 0xB904u, d, Z_R0);                                  /* lgr d, %r0 */
            } else if (ins->aux_id == 4u) {
                /* POPCNT via z13 per-byte popcnt + horizontal byte sum */
                S390ExtDesc zed = s390_ext_desc(ins->width, false);
                if (zed.op) {
                    enc_rre(ctx, zed.op, Z_R0, s);
                    enc_rre(ctx, 0xB9E1u, Z_R0, Z_R0);                           /* popcnt %r0, %r0 */
                } else {
                    enc_rre(ctx, 0xB9E1u, Z_R0, s);                              /* popcnt %r0, s */
                }
                if (ins->width > 1u) {
                    for (uint32_t sh = (uint32_t)ins->width * 4u; sh >= 8u; sh >>= 1u) {
                        enc_rxy_rsy(ctx, 0xEBu, Z_R1, Z_R0, 0u, (int64_t)sh, 0x0Cu); /* srlg %r1, %r0, sh */
                        enc_rre(ctx, 0xB90Au, Z_R0, Z_R1);                           /* algr %r0, %r1 */
                    }
                    enc_rre(ctx, 0xB984u, Z_R0, Z_R0);                           /* llgcr %r0, %r0 */
                }
                enc_rre(ctx, 0xB904u, d, Z_R0);                                  /* lgr d, %r0 */
            } else {
                /* BSWAP via lrvgr / lrvr (+ srl 16 for i16) */
                enc_rre(ctx, (ins->width == 8u) ? 0xB90Fu : 0xB91Fu, d, s);
                if (ins->width == 2u) enc_rx_rs(ctx, 0x88u, d, 0u, 0u, 16u);     /* srl d, 16 */
            }
            return true;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT:
        case MI_T2_FCVT_F2F: {
            const S390FpUnaryDesc *ud = s390_fp_unary_desc(ins->op);
            enc_rre(ctx, (ins->width == 8u) ? ud->op_d : ud->op_s,
                    fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return true;
        }

        case MI_T2_FCVT_I2F: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            bool is_d  = (ins->width == 8u);
            if (ins->is_signed) {
                enc_rre(ctx, is_d ? 0xB3A5u /* cdgbr */ : 0xB3A4u /* cegbr */, d, s);
            } else {
                enc_rrf(ctx, is_d ? 0xB3A1u /* cdlgbr */ : 0xB3A0u /* celgbr */, 0u, 0u, d, s);
            }
            return true;
        }

        case MI_T2_FCVT_F2I: {
            uint32_t d        = gp_num(ins->ops[0].u.preg);
            uint32_t s        = fp_num(ins->ops[1].u.preg);
            bool src_d        = (ins->aux_width == 8u);
            uint8_t dw        = ins->width;
            PirFptoiMode mode = (PirFptoiMode)ins->aux_id;
            uint16_t cvt_op   = ins->is_signed
                              ? (src_d ? 0xB3A9u /* cgdbr  */ : 0xB3A8u /* cgebr  */)
                              : (src_d ? 0xB3ADu /* clgdbr */ : 0xB3ACu /* clgebr */);

            if (mode == PIR_FPTOI_UNSAFE) {
                enc_rrf(ctx, cvt_op, 5u, 0u, d, s);
                return true;
            }

            uint16_t cmpr_op = src_d ? 0xB319u /* cdbr */ : 0xB309u /* cebr */;
            uint8_t  cmpm_op = src_d ? 0x19u   /* cdb  */ : 0x09u   /* ceb  */;
            PirFptoiBounds b = pir_isel_fptoi_bounds_for_src(ins->is_signed, dw, src_d);

            uint32_t sym_min = cpool_get_sym(ctx, b.lo_f64_bits, src_d ? 8u : 4u);
            uint32_t sym_max = cpool_get_sym(ctx, b.hi_f64_bits, src_d ? 8u : 4u);

            enc_rre(ctx, cmpr_op, s, s);
            uint64_t br_nan = enc_brcl_placeholder(ctx, 1u);            /* jgo l_nan */
            enc_larl_sym(ctx, Z_R1, sym_min);                           /* larl %r1, cmin */
            enc_rxy_rsy(ctx, 0xEDu, s, 0u, Z_R1, 0, cmpm_op);           /* cdb/ceb s, 0(%r1) */
            uint64_t br_min = enc_brcl_placeholder(ctx, b.lo_use_lt ? 4u : 12u); /* jgl/jgle l_min */
            enc_larl_sym(ctx, Z_R1, sym_max);                           /* larl %r1, cmax */
            enc_rxy_rsy(ctx, 0xEDu, s, 0u, Z_R1, 0, cmpm_op);           /* cdb/ceb s, 0(%r1) */
            uint64_t br_max = enc_brcl_placeholder(ctx, 10u);           /* jghe l_max */
            enc_rrf(ctx, cvt_op, 5u, 0u, d, s);
            uint64_t br_done[3];
            uint32_t n_done = 0u;
            br_done[n_done++] = enc_brcl_placeholder(ctx, 15u);         /* jg l_done */

            patch_brcl(ctx, br_nan, cur_pos(ctx));
            if (mode == PIR_FPTOI_TRAP) {
                emit16(ctx, 0x0000u);
            } else {
                enc_ri(ctx, 0xA7u, d, 0x9u, 0u);                        /* lghi d, 0 */
                br_done[n_done++] = enc_brcl_placeholder(ctx, 15u);
            }

            patch_brcl(ctx, br_min, cur_pos(ctx));
            if (mode == PIR_FPTOI_TRAP) {
                emit16(ctx, 0x0000u);
            } else {
                enc_li64(ctx, d, b.sat_min);
                br_done[n_done++] = enc_brcl_placeholder(ctx, 15u);
            }

            patch_brcl(ctx, br_max, cur_pos(ctx));
            if (mode == PIR_FPTOI_TRAP) {
                emit16(ctx, 0x0000u);
            } else {
                enc_li64(ctx, d, b.sat_max);
            }

            uint64_t done_pos = cur_pos(ctx);
            for (uint32_t i = 0u; i < n_done; ++i) {
                patch_brcl(ctx, br_done[i], done_pos);
            }
            return true;
        }

        case MI_T2_FCMP_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = fp_num(ins->ops[1].u.preg);
            uint32_t b = fp_num(ins->ops[2].u.preg);
            MCond mc   = ins->ops[3].u.cond;
            enc_rre(ctx, ins->width == 8u ? 0xB319u /* cdbr */ : 0xB309u /* cebr */, a, b);
            enc_ri(ctx, 0xA7u, d, 0x9u, 0u);                            /* lghi d, 0 */
            enc_rie(ctx, 0xECu, d, s390_fp_mask(mc, ins->aux_id), 1u, 0x46u); /* locghi d, 1, m */
            return true;
        }

        case MI_T2_B:
            enc_brcl_block(ctx, 15u, ins->ops[0].u.block_id);
            return true;

        case MI_T2_BC: {
            uint32_t a = gp_num(ins->ops[0].u.preg);
            uint32_t b = gp_num(ins->ops[1].u.preg);
            MCond mc   = ins->ops[2].u.cond;
            bool is_32 = (ins->width == 4u);
            bool is_u  = s390_cond_is_unsigned(mc);
            if (ctx->use_short_cb) {
                enc_cb_rr_block(ctx, is_32, is_u, a, b, s390_int_mask(mc), ins->ops[3].u.block_id);
            } else {
                enc_cmpr(ctx, a, b, is_u, ins->width);
                enc_brcl_block(ctx, s390_int_mask(mc), ins->ops[3].u.block_id);
            }
            return true;
        }

        case MI_T2_BCI: {
            uint32_t a  = gp_num(ins->ops[0].u.preg);
            int64_t imm = ins->ops[1].u.imm;
            MCond mc    = ins->ops[2].u.cond;
            bool is_32  = (ins->width == 4u);
            bool is_u   = s390_cond_is_unsigned(mc);
            if (ctx->use_short_cb && !is_u && imm >= -128 && imm <= 127) {
                enc_cb_ri_block(ctx, is_32, false, a, (uint8_t)(int8_t)imm,
                                s390_int_mask(mc), ins->ops[3].u.block_id);
            } else if (ctx->use_short_cb && is_u && (uint64_t)imm <= 255u) {
                enc_cb_ri_block(ctx, is_32, true, a, (uint8_t)imm,
                                s390_int_mask(mc), ins->ops[3].u.block_id);
            } else {
                enc_cmpi(ctx, a, imm, is_u, ins->width);
                enc_brcl_block(ctx, s390_int_mask(mc), ins->ops[3].u.block_id);
            }
            return true;
        }

        case MI_T2_FBC: {
            uint32_t a = fp_num(ins->ops[0].u.preg);
            uint32_t b = fp_num(ins->ops[1].u.preg);
            MCond mc   = ins->ops[2].u.cond;
            enc_rre(ctx, ins->width == 8u ? 0xB319u : 0xB309u, a, b);
            enc_brcl_block(ctx, s390_fp_mask(mc, ins->aux_id), ins->ops[3].u.block_id);
            return true;
        }

        case MI_T2_BR_NZ:
            enc_ri(ctx, 0xA7u, gp_num(ins->ops[0].u.preg), 0x1u, 255u); /* tmll */
            enc_brcl_block(ctx, 7u, ins->ops[1].u.block_id);            /* jgne */
            return true;

        case MI_T2_BR_Z:
            enc_ri(ctx, 0xA7u, gp_num(ins->ops[0].u.preg), 0x1u, 255u); /* tmll */
            enc_brcl_block(ctx, 8u, ins->ops[1].u.block_id);            /* jge */
            return true;

        case MI_T2_SWITCH_TBL: {
            uint32_t idx  = gp_num(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".Ljt_%u_%u", ctx->cur_fn_idx, jtid);
            uint32_t jt_sym = pir_obj_find_or_add_sym(ctx->base.obj, jt_name, true);
            enc_rxy_rsy(ctx, 0xEBu, Z_R1, idx, 0u, 3, 0x0Du);           /* sllg %r1, idx, 3 */
            enc_larl_sym(ctx, Z_R0, jt_sym);                            /* larl %r0, .Ljt */
            enc_rre(ctx, 0xB908u, Z_R1, Z_R0);                          /* agr %r1, %r0 */
            enc_rxy_rsy(ctx, 0xE3u, Z_R1, 0u, Z_R1, 0, 0x04u);          /* lg %r1, 0(%r1) */
            enc_rr(ctx, 0x07u, 15u, Z_R1);                              /* br %r1 */
            return true;
        }

        case MI_T2_CALL: {
            uint32_t csym = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[0].u.sym.name, false);
            enc_brasl_sym(ctx, Z_R14, csym, ins->ops[0].u.sym.offset);  /* brasl %r14, sym */
            return true;
        }

        case MI_T2_CALL_IND:
            enc_rr(ctx, 0x0Du, Z_R14, gp_num(ins->ops[0].u.preg));      /* basr %r14, r */
            return true;

        case MI_T2_DMB:
            enc_rr(ctx, 0x07u, 14u, 0u);                                /* bcr 14, 0 */
            return true;

        case MI_T2_ATOMIC_RMW: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t p  = gp_num(ins->ops[1].u.preg);
            uint32_t v  = gp_num(ins->ops[2].u.preg);
            const S390AluDesc *ad = s390_alu_desc_by_idx(ins->aux_id);
            enc_rr(ctx, 0x07u, 14u, 0u);                                /* bcr 14, 0 */
            enc_rxy_rsy(ctx, 0xE3u, Z_R0, 0u, p, 0, (ins->width == 8u) ? 0x04u : 0x16u);
            uint64_t l_retry = cur_pos(ctx);
            if (ad) enc_rrf(ctx, ad->op3, v, 0u, Z_R1, Z_R0);
            else    enc_rre(ctx, 0xB904u, Z_R1, v);                     /* lgr */
            if (ins->width == 8u) enc_rxy_rsy(ctx, 0xEBu, Z_R0, Z_R1, p, 0, 0x30u); /* csg */
            else                  enc_rx_rs(ctx, 0xBAu, Z_R0, Z_R1, p, 0u);         /* cs  */
            uint64_t br_retry = enc_brcl_placeholder(ctx, 7u);          /* jgne l_retry */
            patch_brcl(ctx, br_retry, l_retry);
            enc_rre(ctx, (ins->width == 8u) ? 0xB904u : 0xB916u, d, Z_R0);
            enc_rr(ctx, 0x07u, 14u, 0u);                                /* bcr 14, 0 */
            return true;
        }

        case MI_T2_ATOMIC_CAS: {
            uint32_t old_r = gp_num(ins->ops[0].u.preg);
            uint32_t ok_r  = gp_num(ins->ops[1].u.preg);
            uint32_t p     = gp_num(ins->ops[2].u.preg);
            uint32_t exp_r = gp_num(ins->ops[3].u.preg);
            uint32_t des_r = gp_num(ins->ops[4].u.preg);
            enc_rr(ctx, 0x07u, 14u, 0u);                                /* bcr 14, 0 */
            enc_rre(ctx, 0xB904u, Z_R0, exp_r);                         /* lgr %r0, exp */
            enc_rre(ctx, 0xB904u, Z_R1, des_r);                         /* lgr %r1, des */
            if (ins->width == 8u) {
                enc_rxy_rsy(ctx, 0xEBu, Z_R0, Z_R1, p, 0, 0x30u);       /* csg %r0, %r1, 0(p) */
                enc_rre(ctx, 0xB904u, old_r, Z_R0);                     /* lgr old, %r0 */
            } else {
                enc_rx_rs(ctx, 0xBAu, Z_R0, Z_R1, p, 0u);               /* cs %r0, %r1, 0(p) */
                enc_rre(ctx, 0xB916u, old_r, Z_R0);                     /* llgfr old, %r0 */
            }
            enc_ri(ctx, 0xA7u, ok_r, 0x9u, 0u);                         /* lghi ok, 0 */
            enc_rie(ctx, 0xECu, ok_r, 8u, 1u, 0x46u);                   /* locghi ok, 1, 8 */
            enc_rr(ctx, 0x07u, 14u, 0u);                                /* bcr 14, 0 */
            return true;
        }

        case MI_T2_ADJ_SP: {
            uint32_t d        = gp_num(ins->ops[0].u.preg);
            uint32_t s        = gp_num(ins->ops[1].u.preg);
            uint64_t al       = (uint64_t)ins->ops[2].u.imm;
            if (al < 16u) al  = 16u;
            uint64_t out_area = (uint64_t)ins->aux_id;
            enc_li64(ctx, Z_R0, al - 1u);
            enc_rrf(ctx, 0xB9E8u, Z_R0, 0u, Z_R1, s);                   /* agrk %r1, s, %r0 */
            enc_li64(ctx, Z_R0, ~(al - 1u));
            enc_rre(ctx, 0xB980u, Z_R1, Z_R0);                          /* ngr %r1, %r0 */
            if (al > 16u) {
                enc_li64(ctx, Z_R0, al);
                enc_rre(ctx, 0xB908u, Z_R1, Z_R0);                      /* agr %r1, %r0 */
            }
            enc_rre(ctx, 0xB909u, Z_R15, Z_R1);                         /* sgr %r15, %r1 */
            enc_rxy_rsy(ctx, 0xE3u, Z_R11, 0u, Z_R15, 0, 0x24u);        /* stg %r11, 0(%r15) */
            if (s390_fits_s16((int64_t)out_area)) {
                enc_rie(ctx, 0xECu, d, Z_R15, (uint16_t)(int16_t)out_area, 0xD9u); /* aghik */
            } else {
                enc_li64(ctx, Z_R0, out_area);
                enc_rrf(ctx, 0xB9E8u, Z_R0, 0u, d, Z_R15);              /* agrk d, %r15, %r0 */
            }
            if (al > 16u) {
                enc_li64(ctx, Z_R0, al - 1u);
                enc_rre(ctx, 0xB908u, d, Z_R0);                         /* agr d, %r0 */
                enc_li64(ctx, Z_R0, ~(al - 1u));
                enc_rre(ctx, 0xB980u, d, Z_R0);                         /* ngr d, %r0 */
            }
            return true;
        }

        case MI_VA_START: {
            uint32_t ap = gp_num(ins->ops[0].u.preg);
            int64_t gpr = ins->ops[1].u.imm;
            int64_t fpr = ins->ops[2].u.imm;
            int64_t oaa = ins->ops[3].u.imm;
            enc_ri(ctx, 0xA7u, Z_R0, 0x9u, (uint16_t)(int16_t)gpr);     /* lghi %r0, gpr */
            enc_rxy_rsy(ctx, 0xE3u, Z_R0, 0u, ap, 0, 0x24u);            /* stg %r0, 0(ap) */
            enc_ri(ctx, 0xA7u, Z_R0, 0x9u, (uint16_t)(int16_t)fpr);     /* lghi %r0, fpr */
            enc_rxy_rsy(ctx, 0xE3u, Z_R0, 0u, ap, 8, 0x24u);            /* stg %r0, 8(ap) */
            if (s390_fits_s20(oaa)) {
                enc_rxy_rsy(ctx, 0xE3u, Z_R0, 0u, Z_R11, oaa, 0x71u);   /* lay %r0, oaa(%r11) */
            } else {
                enc_li64(ctx, Z_R0, (uint64_t)oaa);
                enc_rre(ctx, 0xB908u, Z_R0, Z_R11);                     /* agr %r0, %r11 */
            }
            enc_rxy_rsy(ctx, 0xE3u, Z_R0, 0u, ap, 16, 0x24u);           /* stg %r0, 16(ap) */
            enc_rxy_rsy(ctx, 0xE3u, Z_R11, 0u, ap, 24, 0x24u);          /* stg %r11, 24(ap) */
            return true;
        }

        case MI_VEC_LD: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            int64_t imm = 0;
            uint32_t br = enc_addr_r1_u12(ctx, ins->ops[1].u.preg, ins->ops[2].u.imm, &imm);
            if (ins->width == 8u) {
                enc_vrx(ctx, vd, 0u, br, (uint32_t)imm, 0u, 0x02u);             /* vleg vd, imm(br), 0 */
            } else {
                enc_vrx(ctx, vd, 0u, br, (uint32_t)imm, 0u, 0x06u);             /* vl vd, imm(br) */
            }
            return true;
        }

        case MI_VEC_ST: {
            uint32_t vs = fp_num(ins->ops[0].u.preg);
            int64_t imm = 0;
            uint32_t br = enc_addr_r1_u12(ctx, ins->ops[1].u.preg, ins->ops[2].u.imm, &imm);
            if (ins->width == 8u) {
                enc_vrx(ctx, vs, 0u, br, (uint32_t)imm, 0u, 0x0Au);             /* vsteg vs, imm(br), 0 */
            } else {
                enc_vrx(ctx, vs, 0u, br, (uint32_t)imm, 0u, 0x0Eu);             /* vst vs, imm(br) */
            }
            return true;
        }

        case MI_VEC_ZERO:
            enc_vri_a(ctx, fp_num(ins->ops[0].u.preg), 0u, 0u, 0x44u);          /* vzero */
            return true;

        case MI_VEC_SPLAT: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t es = s390_arr_es(ins->arr);
            if (ins->aux_id != 0u) {
                uint32_t vs = fp_num(ins->ops[1].u.preg);
                enc_vrep(ctx, vd, vs, 0u, (ins->arr == MARR_2D) ? 3u : 2u);     /* vrepg/vrepf */
            } else {
                uint32_t sr = gp_num(ins->ops[1].u.preg);
                enc_vlvg(ctx, vd, sr, 0u, es);                                  /* vlvg* vd, sr, 0 */
                enc_vrep(ctx, vd, vd, 0u, es);                                  /* vrep* vd, vd, 0 */
            }
            return true;
        }

        case MI_VEC_EXTRACT: {
            uint32_t vs   = fp_num(ins->ops[1].u.preg);
            uint32_t lane = (uint32_t)ins->ops[2].u.imm;
            if (ins->aux_id != 0u) {
                uint32_t vd = fp_num(ins->ops[0].u.preg);
                if (lane == 0u) {
                    if (vd != vs) enc_vrr_a(ctx, vd, vs, 0u, 0u, 0u, 0x56u);    /* vlr */
                } else {
                    enc_vrep(ctx, vd, vs, (uint16_t)lane, (ins->arr == MARR_2D) ? 3u : 2u);
                }
            } else {
                uint32_t dr = gp_num(ins->ops[0].u.preg);
                uint32_t es = s390_arr_es(ins->arr);
                enc_vlgv(ctx, dr, vs, lane, es);                                /* vlgv* dr, vs, lane */
                if (ins->is_signed) {
                    if (es == 0u)      enc_rre(ctx, 0xB906u, dr, dr);           /* lgbr */
                    else if (es == 1u) enc_rre(ctx, 0xB907u, dr, dr);           /* lghr */
                    else if (es == 2u) enc_rre(ctx, 0xB914u, dr, dr);           /* lgfr */
                }
            }
            return true;
        }

        case MI_VEC_INSERT: {
            uint32_t vd   = fp_num(ins->ops[0].u.preg);
            uint32_t vs   = fp_num(ins->ops[1].u.preg);
            uint32_t lane = (uint32_t)ins->ops[3].u.imm;
            if (ins->aux_id != 0u) {
                uint32_t fe = fp_num(ins->ops[2].u.preg);
                enc_rre(ctx, 0xB3CDu, Z_R0, fe);                                /* lgdr %r0, fe */
                if (ins->arr != MARR_2D) {
                    enc_rxy_rsy(ctx, 0xEBu, Z_R0, Z_R0, 0u, 32, 0x0Cu);         /* srlg %r0, %r0, 32 */
                }
                if (vd != vs) enc_vrr_a(ctx, vd, vs, 0u, 0u, 0u, 0x56u);        /* vlr */
                enc_vlvg(ctx, vd, Z_R0, lane, (ins->arr == MARR_2D) ? 3u : 2u); /* vlvgg/vlvgf */
            } else {
                uint32_t er = gp_num(ins->ops[2].u.preg);
                uint32_t es = s390_arr_es(ins->arr);
                if (vd != vs) enc_vrr_a(ctx, vd, vs, 0u, 0u, 0u, 0x56u);        /* vlr */
                enc_vlvg(ctx, vd, er, lane, es);                                /* vlvg* */
            }
            return true;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            uint64_t be_lo = s390_bswap64((uint64_t)ins->ops[3].u.imm);
            uint64_t be_hi = s390_bswap64((uint64_t)ins->ops[4].u.imm);
            enc_li64(ctx, Z_R0, be_lo);
            enc_li64(ctx, Z_R1, be_hi);
            enc_vlvgp(ctx, 16u, Z_R0, Z_R1);                                    /* vlvgp %v16, %r0, %r1 */
            enc_vrr_e(ctx, vd, va, vb, 16u, 0x8Cu);                             /* vperm vd, va, vb, %v16 */
            return true;
        }

        case MI_VEC_ADD:
        case MI_VEC_SUB:
        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR:
        case MI_VEC_SHL:
        case MI_VEC_SHR:
        case MI_VEC_SAR: {
            const S390Vec3Desc *vd3 = s390_vec3_desc(ins->op);
            enc_vrr_c(ctx, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg),
                      fp_num(ins->ops[2].u.preg), vd3->has_es ? s390_arr_es(ins->arr) : 0u,
                      0u, 0u, vd3->op2);
            return true;
        }

        case MI_VEC_MUL: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            uint32_t es = s390_arr_es(ins->arr);
            if (es < 3u) {
                enc_vrr_c(ctx, vd, va, vb, es, 0u, 0u, 0xA2u);                  /* vmlb/vmlhw/vmlf */
            } else {
                enc_vlgv(ctx, Z_R0, va, 0u, 3u);                                /* vlgvg %r0, va, 0 */
                enc_vlgv(ctx, Z_R1, vb, 0u, 3u);                                /* vlgvg %r1, vb, 0 */
                enc_rre(ctx, 0xB90Cu, Z_R0, Z_R1);                              /* msgr %r0, %r1 */
                enc_vlvg(ctx, 16u, Z_R0, 0u, 3u);                               /* vlvgg %v16, %r0, 0 */
                enc_vlgv(ctx, Z_R0, va, 1u, 3u);                                /* vlgvg %r0, va, 1 */
                enc_vlgv(ctx, Z_R1, vb, 1u, 3u);                                /* vlgvg %r1, vb, 1 */
                enc_rre(ctx, 0xB90Cu, Z_R0, Z_R1);                              /* msgr %r0, %r1 */
                enc_vlvg(ctx, 16u, Z_R0, 1u, 3u);                               /* vlvgg %v16, %r0, 1 */
                enc_vrr_a(ctx, vd, 16u, 0u, 0u, 0u, 0x56u);                     /* vlr vd, %v16 */
            }
            return true;
        }

        case MI_VEC_NEG:
            enc_vrr_a(ctx, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg),
                      s390_arr_es(ins->arr), 0u, 0u, 0xDEu);                    /* vlc* */
            return true;

        case MI_VEC_CMP: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            uint32_t es = s390_arr_es(ins->arr);
            S390VecIcmpDesc cd = s390_vec_icmp_desc(ins->ops[3].u.cond);
            uint32_t lhs = cd.swap ? vb : va;
            uint32_t rhs = cd.swap ? va : vb;
            if (cd.invert) {
                enc_vrr_c(ctx, 16u, lhs, rhs, es, 0u, 0u, cd.op2);
                enc_vrr_c(ctx, vd, 16u, 16u, 0u, 0u, 0u, 0x6Bu);                /* vno */
            } else {
                enc_vrr_c(ctx, vd, lhs, rhs, es, 0u, 0u, cd.op2);
            }
            return true;
        }

        case MI_VEC_SELECT:
            enc_vrr_e(ctx, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[2].u.preg),
                      fp_num(ins->ops[3].u.preg), fp_num(ins->ops[1].u.preg), 0x8Du); /* vsel */
            return true;

        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV: {
            const S390FpBinDesc *fd = s390_fp_bin_desc(ins->op);
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            if (ins->arr == MARR_2D) {
                enc_vrr_c(ctx, vd, va, vb, 3u, 0u, 0u, fd->vop_d);
            } else {
                uint16_t sop = fd->op_s;
                enc_vrr_a(ctx, 16u, va, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, 17u, vb, 0u, 0u, 0u, 0x56u);
                if (vd != 0u) enc_vrr_a(ctx, 18u, 0u, 0u, 0u, 0u, 0x56u);
                if (vd != 1u) enc_vrr_a(ctx, 19u, 1u, 0u, 0u, 0u, 0x56u);
                enc_vrep(ctx, 0u, 16u, 0u, 2u); enc_vrep(ctx, 1u, 17u, 0u, 2u);
                enc_rre(ctx, sop, 0u, 1u);
                enc_vrr_a(ctx, 20u, 0u, 0u, 0u, 0u, 0x56u);
                enc_vrep(ctx, 0u, 16u, 1u, 2u); enc_vrep(ctx, 1u, 17u, 1u, 2u);
                enc_rre(ctx, sop, 0u, 1u);
                enc_vrr_c(ctx, 20u, 20u, 0u, 2u, 0u, 0u, 0x61u);                /* vmrhf */
                if (ins->arr == MARR_4S) {
                    enc_vrep(ctx, 0u, 16u, 2u, 2u); enc_vrep(ctx, 1u, 17u, 2u, 2u);
                    enc_rre(ctx, sop, 0u, 1u);
                    enc_vrr_a(ctx, 21u, 0u, 0u, 0u, 0u, 0x56u);
                    enc_vrep(ctx, 0u, 16u, 3u, 2u); enc_vrep(ctx, 1u, 17u, 3u, 2u);
                    enc_rre(ctx, sop, 0u, 1u);
                    enc_vrr_c(ctx, 21u, 21u, 0u, 2u, 0u, 0u, 0x61u);            /* vmrhf */
                    enc_vrr_c(ctx, 20u, 20u, 21u, 3u, 0u, 0u, 0x61u);           /* vmrhg */
                }
                if (vd != 0u) enc_vrr_a(ctx, 0u, 18u, 0u, 0u, 0u, 0x56u);
                if (vd != 1u) enc_vrr_a(ctx, 1u, 19u, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, vd, 20u, 0u, 0u, 0u, 0x56u);
            }
            return true;
        }

        case MI_VEC_FMA: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            if (ins->arr == MARR_2D) {
                /* vfmadb vd, va, vb, vd (VRR-e with m6=3: 0xE7 | V1:4 | V2:4 | V3:4 | M6:4 | 0:8 | V4:4 | RXB:4 | 0x8F) */
                uint16_t hi = (uint16_t)((0xE7u << 8u) | ((vd & 15u) << 4u) | (va & 15u));
                uint32_t lo = ((vb & 15u) << 28u) | (3u << 24u) | ((vd & 15u) << 12u)
                            | (v_rxb(vd, va, vb, vd) << 8u) | 0x8Fu;
                emit48(ctx, hi, lo);
            } else {
                /* Strict z13 (no z14 vfmasb): lane-wise scalar maebr via vrepf + vmrhf/vmrhg. */
                enc_vrr_a(ctx, 16u, va, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, 17u, vb, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, 23u, vd, 0u, 0u, 0u, 0x56u);
                if (vd != 0u) enc_vrr_a(ctx, 18u, 0u, 0u, 0u, 0u, 0x56u);
                if (vd != 1u) enc_vrr_a(ctx, 19u, 1u, 0u, 0u, 0u, 0x56u);
                if (vd != 2u) enc_vrr_a(ctx, 22u, 2u, 0u, 0u, 0u, 0x56u);
                enc_vrep(ctx, 0u, 23u, 0u, 2u); enc_vrep(ctx, 1u, 16u, 0u, 2u); enc_vrep(ctx, 2u, 17u, 0u, 2u);
                enc_rrf(ctx, 0xB30Eu, 0u, 0u, 1u, 2u); /* maebr %f0, %f1, %f2 */
                enc_vrr_a(ctx, 20u, 0u, 0u, 0u, 0u, 0x56u);
                enc_vrep(ctx, 0u, 23u, 1u, 2u); enc_vrep(ctx, 1u, 16u, 1u, 2u); enc_vrep(ctx, 2u, 17u, 1u, 2u);
                enc_rrf(ctx, 0xB30Eu, 0u, 0u, 1u, 2u);
                enc_vrr_c(ctx, 20u, 20u, 0u, 2u, 0u, 0u, 0x61u); /* vmrhf */
                if (ins->arr == MARR_4S) {
                    enc_vrep(ctx, 0u, 23u, 2u, 2u); enc_vrep(ctx, 1u, 16u, 2u, 2u); enc_vrep(ctx, 2u, 17u, 2u, 2u);
                    enc_rrf(ctx, 0xB30Eu, 0u, 0u, 1u, 2u);
                    enc_vrr_a(ctx, 21u, 0u, 0u, 0u, 0u, 0x56u);
                    enc_vrep(ctx, 0u, 23u, 3u, 2u); enc_vrep(ctx, 1u, 16u, 3u, 2u); enc_vrep(ctx, 2u, 17u, 3u, 2u);
                    enc_rrf(ctx, 0xB30Eu, 0u, 0u, 1u, 2u);
                    enc_vrr_c(ctx, 21u, 21u, 0u, 2u, 0u, 0u, 0x61u); /* vmrhf */
                    enc_vrr_c(ctx, 20u, 20u, 21u, 3u, 0u, 0u, 0x61u); /* vmrhg */
                }
                if (vd != 0u) enc_vrr_a(ctx, 0u, 18u, 0u, 0u, 0u, 0x56u);
                if (vd != 1u) enc_vrr_a(ctx, 1u, 19u, 0u, 0u, 0u, 0x56u);
                if (vd != 2u) enc_vrr_a(ctx, 2u, 22u, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, vd, 20u, 0u, 0u, 0u, 0x56u);
            }
            return true;
        }

        case MI_VEC_FNEG: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            if (ins->arr == MARR_2D) {
                enc_vrr_a(ctx, vd, vs, 3u, 0u, 0u, 0xCCu);                      /* vflcdb */
            } else {
                enc_vri_a(ctx, 16u, 0x0000u, 2u, 0x46u);                        /* vgmf %v16, 0, 0 */
                enc_vrr_c(ctx, vd, vs, 16u, 0u, 0u, 0u, 0x6Du);                 /* vx */
            }
            return true;
        }

        case MI_VEC_FABS: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            if (ins->arr == MARR_2D) {
                enc_vrr_a(ctx, vd, vs, 3u, 0u, 2u, 0xCCu);                      /* vflpdb */
            } else {
                enc_vri_a(ctx, 16u, 0x011Fu, 2u, 0x46u);                        /* vgmf %v16, 1, 31 */
                enc_vrr_c(ctx, vd, vs, 16u, 0u, 0u, 0u, 0x68u);                 /* vn */
            }
            return true;
        }

        case MI_VEC_FSQRT: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            if (ins->arr == MARR_2D) {
                enc_vrr_a(ctx, vd, vs, 3u, 0u, 0u, 0xCEu);                      /* vfsqdb */
            } else {
                enc_vrr_a(ctx, 16u, vs, 0u, 0u, 0u, 0x56u);
                if (vd != 0u) enc_vrr_a(ctx, 18u, 0u, 0u, 0u, 0u, 0x56u);
                enc_vrep(ctx, 0u, 16u, 0u, 2u); enc_rre(ctx, 0xB314u, 0u, 0u);  /* sqebr */
                enc_vrr_a(ctx, 20u, 0u, 0u, 0u, 0u, 0x56u);
                enc_vrep(ctx, 0u, 16u, 1u, 2u); enc_rre(ctx, 0xB314u, 0u, 0u);
                enc_vrr_c(ctx, 20u, 20u, 0u, 2u, 0u, 0u, 0x61u);                /* vmrhf */
                if (ins->arr == MARR_4S) {
                    enc_vrep(ctx, 0u, 16u, 2u, 2u); enc_rre(ctx, 0xB314u, 0u, 0u);
                    enc_vrr_a(ctx, 21u, 0u, 0u, 0u, 0u, 0x56u);
                    enc_vrep(ctx, 0u, 16u, 3u, 2u); enc_rre(ctx, 0xB314u, 0u, 0u);
                    enc_vrr_c(ctx, 21u, 21u, 0u, 2u, 0u, 0u, 0x61u);            /* vmrhf */
                    enc_vrr_c(ctx, 20u, 20u, 21u, 3u, 0u, 0u, 0x61u);           /* vmrhg */
                }
                if (vd != 0u) enc_vrr_a(ctx, 0u, 18u, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, vd, 20u, 0u, 0u, 0u, 0x56u);
            }
            return true;
        }

        case MI_VEC_FCMP: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t va = fp_num(ins->ops[1].u.preg);
            uint32_t vb = fp_num(ins->ops[2].u.preg);
            MCond mc    = ins->ops[3].u.cond;
            if (ins->arr == MARR_2D) {
                S390VecFcmpDesc fd = s390_vec_fcmp_desc(mc, ins->aux_id != 0u);
                uint32_t lhs = fd.swap ? vb : va;
                uint32_t rhs = fd.swap ? va : vb;
                switch (fd.mode) {
                    case S390_VFCMP_DIRECT:
                        enc_vrr_c(ctx, vd, lhs, rhs, 3u, 0u, 0u, fd.op2);
                        break;
                    case S390_VFCMP_NOT:
                        enc_vrr_c(ctx, 16u, lhs, rhs, 3u, 0u, 0u, fd.op2);
                        enc_vrr_c(ctx, vd, 16u, 16u, 0u, 0u, 0u, 0x6Bu);        /* vno */
                        break;
                    case S390_VFCMP_OR_BOTH:
                    case S390_VFCMP_NOR_BOTH:
                        enc_vrr_c(ctx, 16u, va, vb, 3u, 0u, 0u, fd.op2);
                        enc_vrr_c(ctx, 17u, vb, va, 3u, 0u, 0u, fd.op2);
                        enc_vrr_c(ctx, vd, 16u, 17u, 0u, 0u, 0u,
                                  (fd.mode == S390_VFCMP_OR_BOTH) ? 0x6Au : 0x6Bu);
                        break;
                }
            } else {
                uint32_t m  = s390_fp_mask(mc, ins->aux_id);
                uint32_t nl = (ins->arr == MARR_4S) ? 4u : 2u;
                enc_vrr_a(ctx, 16u, va, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, 17u, vb, 0u, 0u, 0u, 0x56u);
                if (vd != 0u) enc_vrr_a(ctx, 18u, 0u, 0u, 0u, 0u, 0x56u);
                if (vd != 1u) enc_vrr_a(ctx, 19u, 1u, 0u, 0u, 0u, 0x56u);
                for (uint32_t l = 0u; l < nl; ++l) {
                    enc_vrep(ctx, 0u, 16u, (uint16_t)l, 2u);
                    enc_vrep(ctx, 1u, 17u, (uint16_t)l, 2u);
                    enc_rre(ctx, 0xB309u, 0u, 1u);                              /* cebr %f0, %f1 */
                    enc_ri(ctx, 0xA7u, Z_R0, 0x9u, 0u);                         /* lghi %r0, 0 */
                    enc_rie(ctx, 0xECu, Z_R0, m, 0xFFFFu, 0x46u);               /* locghi %r0, -1, m */
                    enc_vlvg(ctx, 20u, Z_R0, l, 2u);                            /* vlvgf %v20, %r0, l */
                }
                if (vd != 0u) enc_vrr_a(ctx, 0u, 18u, 0u, 0u, 0u, 0x56u);
                if (vd != 1u) enc_vrr_a(ctx, 1u, 19u, 0u, 0u, 0u, 0x56u);
                enc_vrr_a(ctx, vd, 20u, 0u, 0u, 0u, 0x56u);
            }
            return true;
        }

        case MI_VEC_CVT: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            uint32_t vs = fp_num(ins->ops[1].u.preg);
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            const S390VecCvtDesc *cd = s390_vec_cvt_desc(ck);
            if (cd->kind == S390_VCVT_VRR_A || cd->kind == S390_VCVT_VRR_A_FP) {
                enc_vrr_a(ctx, vd, vs, cd->m, 0u, cd->m5, cd->op2);
                return true;
            }
            if (cd->kind == S390_VCVT_VRR_C_DUP) {
                enc_vrr_c(ctx, vd, vs, vs, cd->m, 0u, 0u, cd->op2);
                return true;
            }
            switch (ck) {
                case PIR_VCVT_FPEXT_S2D:
                    enc_vrr_c(ctx, 16u, vs, vs, 2u, 0u, 0u, 0x61u);             /* vmrhf */
                    enc_vrr_a(ctx, vd, 16u, 2u, 0u, 0u, 0xC4u);                 /* vldeb */
                    break;
                case PIR_VCVT_FPTRUNC_D2S:
                    enc_vrr_a(ctx, 16u, vs, 3u, 0u, 0u, 0xC5u);                 /* vledb */
                    enc_vrep(ctx, 17u, 16u, 2u, 2u);                            /* vrepf %v17, %v16, 2 */
                    enc_vrr_c(ctx, vd, 16u, 17u, 2u, 0u, 0u, 0x61u);            /* vmrhf */
                    break;
                case PIR_VCVT_SITOFP_W2S:
                case PIR_VCVT_UITOFP_W2S: {
                    bool is_s = (ck == PIR_VCVT_SITOFP_W2S);
                    uint8_t cvop = is_s ? 0xC3u : 0xC1u;                        /* vcdgb / vcdlgb */
                    enc_vrr_a(ctx, 16u, vs, 2u, 0u, 0u, is_s ? 0xD7u : 0xD5u);  /* vuphf / vuplhf */
                    enc_vrr_a(ctx, 16u, 16u, 3u, 0u, 0u, cvop);
                    enc_vrr_a(ctx, 16u, 16u, 3u, 0u, 0u, 0xC5u);                /* vledb */
                    enc_vrep(ctx, 17u, 16u, 2u, 2u);
                    enc_vrr_c(ctx, 16u, 16u, 17u, 2u, 0u, 0u, 0x61u);           /* vmrhf */
                    if (ins->arr == MARR_4S) {
                        enc_vrr_a(ctx, 17u, vs, 2u, 0u, 0u, is_s ? 0xD6u : 0xD4u); /* vuplf / vupllf */
                        enc_vrr_a(ctx, 17u, 17u, 3u, 0u, 0u, cvop);
                        enc_vrr_a(ctx, 17u, 17u, 3u, 0u, 0u, 0xC5u);            /* vledb */
                        enc_vrep(ctx, 18u, 17u, 2u, 2u);
                        enc_vrr_c(ctx, 17u, 17u, 18u, 2u, 0u, 0u, 0x61u);       /* vmrhf */
                        enc_vrr_c(ctx, vd, 16u, 17u, 3u, 0u, 0u, 0x61u);        /* vmrhg */
                    } else {
                        enc_vrr_a(ctx, vd, 16u, 0u, 0u, 0u, 0x56u);             /* vlr */
                    }
                    break;
                }
                case PIR_VCVT_FPTOSI_S2W:
                case PIR_VCVT_FPTOUI_S2W: {
                    bool is_s = (ck == PIR_VCVT_FPTOSI_S2W);
                    uint8_t cvop = is_s ? 0xC2u : 0xC0u;                        /* vcgdb / vclgdb */
                    enc_vrr_c(ctx, 16u, vs, vs, 2u, 0u, 0u, 0x61u);             /* vmrhf */
                    enc_vrr_a(ctx, 16u, 16u, 2u, 0u, 0u, 0xC4u);                /* vldeb */
                    enc_vrr_a(ctx, 16u, 16u, 3u, 0u, 5u, cvop);
                    if (ins->arr == MARR_4S) {
                        enc_vrr_c(ctx, 17u, vs, vs, 2u, 0u, 0u, 0x60u);         /* vmrlf */
                        enc_vrr_a(ctx, 17u, 17u, 2u, 0u, 0u, 0xC4u);            /* vldeb */
                        enc_vrr_a(ctx, 17u, 17u, 3u, 0u, 5u, cvop);
                        enc_vrr_c(ctx, vd, 16u, 17u, 3u, 0u, 0u, 0x94u);        /* vpkg */
                    } else {
                        enc_vrr_c(ctx, vd, 16u, 16u, 3u, 0u, 0u, 0x94u);        /* vpkg */
                    }
                    break;
                }
                case PIR_VCVT_NONE:
                    if (vd != vs) enc_vrr_a(ctx, vd, vs, 0u, 0u, 0u, 0x56u);
                    break;
                case PIR_VCVT_SEXT_B2H: case PIR_VCVT_SEXT_H2W: case PIR_VCVT_SEXT_W2D:
                case PIR_VCVT_ZEXT_B2H: case PIR_VCVT_ZEXT_H2W: case PIR_VCVT_ZEXT_W2D:
                case PIR_VCVT_TRUNC_H2B: case PIR_VCVT_TRUNC_W2H: case PIR_VCVT_TRUNC_D2W:
                case PIR_VCVT_SITOFP_D2D: case PIR_VCVT_UITOFP_D2D:
                case PIR_VCVT_FPTOSI_D2D: case PIR_VCVT_FPTOUI_D2D:
                    break;
            }
            return true;
        }

        case MI_VEC_FROM_GP: {
            uint32_t vd = fp_num(ins->ops[0].u.preg);
            if (ins->op_count >= 3u) {
                enc_vlvgp(ctx, vd, gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
            } else {
                enc_vlvg(ctx, vd, gp_num(ins->ops[1].u.preg), 0u, 3u);          /* vlvgg vd, r, 0 */
            }
            return true;
        }

        case MI_VEC_TO_GP:
            enc_vlgv(ctx, gp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg),
                     (uint32_t)ins->ops[2].u.imm, 3u);                          /* vlgvg */
            return true;

        case MI_VEC_ABI_COPY: {
            uint32_t vr  = fp_num(ins->ops[0].u.preg);
            uint32_t abi = ins->aux_id;
            if (ins->aux_width == 0u) enc_vrr_a(ctx, vr, abi, 0u, 0u, 0u, 0x56u);
            else                      enc_vrr_a(ctx, abi, vr, 0u, 0u, 0u, 0x56u);
            return true;
        }

        case MI_T2_TRAP:
            emit16(ctx, 0x0000u);
            return true;

        case MI_NOP:
            return true;

        default:
            return false;
    }
}

/* ---- Emitter Vtable ---- */

static bool s390x_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    S390EncCtx *ctx = (S390EncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;

    ctx->cur_sec    = pir_obj_begin_func_section(obj, fn, false, 8u);
    ctx->cur_fn_idx = mf->fn_index;
    pir_obj_fixup_clear(&ctx->fixups);
    ctx->spool.len      = 0u;
    ctx->spool.htab_len = 0u;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir    = blk_redir;
    ctx->use_short_cb = (s390_est_func_bytes(mf, blk_skip) < 60000u);

    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, pir_obj_bind_from_linkage(fn->linkage),
                                           PIR_SYM_FUNC);
    uint32_t jt_base_sym = fn_sym;
    if (mf->jtables.len > 0u) {
        char base_name[64];
        snprintf(base_name, sizeof(base_name), ".Lfn_jt_%u", mf->fn_index);
        jt_base_sym = pir_obj_define_sym(obj, base_name, true, ctx->cur_sec,
                                         fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
    }

    uint64_t *blk_off = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
    for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        blk_off[b] = cur_pos(ctx);
        uint32_t nl = next_live[b];
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (j + 1u == blk->insts.len && ins->op == MI_T2_B &&
                redir_blk(ctx, ins->ops[0].u.block_id) == nl) {
                continue;
            }
            ok = encode_inst(ctx, mf, ins);
        }
    }

    /* Resolve intra-function brcl (ri32) and compare-and-branch (ri16) fixups */
    for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
        const PirObjFixup *fx = &ctx->fixups.data[fi];
        uint64_t dst = blk_off[fx->target];
        int64_t diff = (int64_t)dst - (int64_t)fx->pos;
        if (fx->kind != 0u) {
            if ((diff & 1) != 0 || (diff / 2) < -32768 || (diff / 2) > 32767) {
                ok = false;
                break;
            }
            pir_obj_patch_u16_be(obj, ctx->cur_sec, fx->pos + 2u, (uint16_t)(int16_t)(diff / 2));
        } else {
            if ((diff & 1) != 0 || (diff / 2) < -2147483648LL || (diff / 2) > 2147483647LL) {
                ok = false;
                break;
            }
            patch_brcl(ctx, fx->pos, dst);
        }
    }

    pir_obj_set_sym_size(obj, fn_sym, cur_pos(ctx) - fn_start);

    /* Emit per-function .rodata symbol literal pool and switch jump tables
     * (FP constants were already emitted & interned directly via PirObjConstPool). */
    if (ok && (ctx->spool.len > 0u || mf->jtables.len > 0u)) {
        uint32_t ro_sec = pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);

        for (uint32_t i = 0u; i < ctx->spool.len; ++i) {
            const S390SymLit *sl = &ctx->spool.data[i];
            pir_obj_sec_align(obj, ro_sec, 8u);
            uint64_t off = obj->secs[ro_sec].len;
            char lname[64];
            snprintf(lname, sizeof(lname), ".Lsy_%u_%u", mf->fn_index, i);
            pir_obj_define_sym(obj, lname, true, ro_sec, off, 8u,
                               PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            uint32_t target_sym = pir_obj_find_or_add_sym(obj, sl->name, false);
            pir_obj_emit_u64_be(obj, ro_sec, 0u);
            if (sl->is_tls) {
                if (!obj->syms[target_sym].is_defined) {
                    obj->syms[target_sym].type = PIR_SYM_TLS;
                }
                pir_obj_add_elf_reloc(obj, ro_sec, off, target_sym, R_390_TLS_LE64, 0);
            } else {
                pir_obj_add_reloc(obj, ro_sec, off, target_sym, PIR_REL_ABS64, sl->offset);
            }
        }

        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            pir_obj_sec_align(obj, ro_sec, 8u);
            uint64_t jt_off = obj->secs[ro_sec].len;
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".Ljt_%u_%u", mf->fn_index, j);
            pir_obj_define_sym(obj, jt_name, true, ro_sec, jt_off,
                               (uint64_t)jt->num_entries * 8u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                uint32_t tgt       = redir_blk(ctx, jt->targets[e]);
                uint64_t entry_off = obj->secs[ro_sec].len;
                pir_obj_emit_u64_be(obj, ro_sec, 0u);
                pir_obj_add_reloc(obj, ro_sec, entry_off, jt_base_sym, PIR_REL_ABS64,
                                  (int64_t)(blk_off[tgt] - fn_start));
            }
        }
    }

    free(blk_off);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    free(next_live);
    return ok;
}

static bool s390x_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    S390EncCtx *ctx = (S390EncCtx *)em->ctx;
    pir_obj_fixup_free(&ctx->fixups);
    pir_obj_const_pool_free(&ctx->cpool);
    s390_sym_pool_free(&ctx->spool);
    return true;
}

void pir_s390x_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    S390EncCtx *ctx = (S390EncCtx *)calloc(1u, sizeof(S390EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, s390x_obj_emit_function);
    em->emit_module_footer = s390x_obj_emit_footer;
}
