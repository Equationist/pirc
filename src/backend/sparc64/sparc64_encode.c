/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified SPARC32 (SPARCv8, ELF32) + SPARC64 (SPARCv9, ELF64)
 * Big-Endian Direct Machine-Code Encoder.
 *
 * Targets:
 *   32-bit: sparc-unknown-elf, sparcv8-unknown-elf, sparc-unknown-linux-gnu
 *   64-bit: sparc64-unknown-elf, sparcv9-unknown-elf, sparc64-unknown-linux-gnu,
 *           sparc64-unknown-openbsd, sparc64-unknown-freebsd, sparc64-unknown-netbsd
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/sparc64/sparc_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard SPARC ELF32/ELF64 relocation types (SHT_RELA) */
#define R_SPARC_WDISP30      7u
#define R_SPARC_HI22         9u
#define R_SPARC_LO10         12u
#define R_SPARC_TLS_LE_HIX22 72u
#define R_SPARC_TLS_LE_LOX10 73u

/* SPARC GP register indices */
#define SP_G0 0u
#define SP_G1 1u
#define SP_G2 2u
#define SP_G3 3u
#define SP_G4 4u
#define SP_G7 7u
#define SP_SP 14u /* %o6 */
#define SP_O7 15u /* %o7 */
#define SP_FP 30u /* %i6 */
#define SP_I7 31u /* %i7 */

/* SPARCv9 condition code selector fields for BPcc / MOVcc */
#define SP_CC_ICC 0u
#define SP_CC_XCC 2u

/* SPARC integer branch/mov condition codes */
#define SP_ICOND_N   0u
#define SP_ICOND_E   1u
#define SP_ICOND_LE  2u
#define SP_ICOND_L   3u
#define SP_ICOND_LEU 4u
#define SP_ICOND_CS  5u  /* blu / bcs */
#define SP_ICOND_NEG 6u
#define SP_ICOND_VS  7u
#define SP_ICOND_A   8u
#define SP_ICOND_NE  9u
#define SP_ICOND_G   10u
#define SP_ICOND_GE  11u
#define SP_ICOND_GU  12u
#define SP_ICOND_CC  13u /* bgeu / bcc */
#define SP_ICOND_POS 14u
#define SP_ICOND_VC  15u

/* SPARC FP branch condition codes (FBfcc / FBPfcc) */
#define SP_FCOND_NE  1u
#define SP_FCOND_LG  2u
#define SP_FCOND_UL  3u
#define SP_FCOND_L   4u
#define SP_FCOND_UG  5u
#define SP_FCOND_G   6u
#define SP_FCOND_U   7u
#define SP_FCOND_E   9u
#define SP_FCOND_UE  10u
#define SP_FCOND_GE  11u
#define SP_FCOND_UGE 12u
#define SP_FCOND_LE  13u
#define SP_FCOND_ULE 14u
#define SP_FCOND_O   15u

/* Fixed SPARC instruction encodings */
#define SP_NOP          0x01000000u /* sethi 0, %g0 */
#define SP_STBAR        0x8143C000u /* stbar (SPARCv8) */
#define SP_MEMBAR       0x8143E00Fu /* membar #LoadLoad|#LoadStore|#StoreLoad|#StoreStore */
#define SP_RET          0x81C7E008u /* jmpl %i7 + 8, %g0 */
#define SP_RET_SRET     0x81C7E00Cu /* jmpl %i7 + 12, %g0 (SPARCv8 sret skip unimp) */
#define SP_RESTORE_NONE 0x81E80000u /* restore %g0, %g0, %g0 */
#define SP_UNIMP_0      0x00000000u /* unimp 0 (SPARCv8 trap) */
#define SP_TA5          0x91D02005u /* ta %icc, 5 (SPARCv9 trap) */

typedef enum {
    SP_FIX_BR22 = 0,
    SP_FIX_BP19,
    SP_FIX_JT_ABS,
} SpFixKind;

typedef struct {
    PirObjBaseCtx   base;
    bool            is_64;
    uint32_t        cur_sec;
    uint32_t        cur_fn_idx;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirObjFixupVec  fixups;
    PirObjConstPool pool;
    uint32_t       *jt_syms;
    uint32_t        jt_count;
} SparcEncCtx;

static uint32_t gp_num(MPReg r) { return (uint32_t)r & 31u; }

static uint32_t fp_num32(MPReg r) {
    return (r >= 32u) ? ((uint32_t)(r - 32u) & 31u) : ((uint32_t)r & 31u);
}

static uint32_t fp_lo32(MPReg r) {
    return (fp_num32(r) + 1u) & 31u;
}

static uint32_t fp_enc(MPReg r, bool is_double, bool is_64) {
    uint32_t n = (r >= 32u) ? (uint32_t)(r - 32u) : (uint32_t)r;
    if (is_64 && is_double) {
        return (n & 30u) | ((n >> 5u) & 1u);
    }
    return n & 31u;
}

static uint32_t redir_blk(const SparcEncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const SparcEncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}

static void emit32(SparcEncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32_be(ctx->base.obj, ctx->cur_sec, w);
}

static uint32_t pool_get_sym(SparcEncCtx *ctx, uint64_t bits, uint8_t width) {
    return pir_obj_const_pool_intern(&ctx->pool, ctx->base.obj, bits, width, width);
}

/* ---- Core SPARC 32-bit Big-Endian Instruction Encoders ---- */

static uint32_t sp_unimp(uint32_t imm22) {
    return imm22 & 0x3FFFFFu;
}

static uint32_t sp_sethi(uint32_t imm22, uint32_t rd) {
    return ((rd & 31u) << 25u) | (4u << 22u) | (imm22 & 0x3FFFFFu);
}

static uint32_t sp_bicc(uint32_t cond, int32_t disp22_words) {
    return ((cond & 15u) << 25u) | (2u << 22u) | ((uint32_t)disp22_words & 0x3FFFFFu);
}

static uint32_t sp_ba(int32_t disp22_words) {
    return sp_bicc(SP_ICOND_A, disp22_words);
}

static uint32_t sp_fbfcc(uint32_t fcond, int32_t disp22_words) {
    return ((fcond & 15u) << 25u) | (6u << 22u) | ((uint32_t)disp22_words & 0x3FFFFFu);
}

static uint32_t sp_bpcc(uint32_t cond, uint32_t cc, int32_t disp19_words) {
    return ((cond & 15u) << 25u) | (1u << 22u) | ((cc & 3u) << 20u)
         | (1u << 19u) | ((uint32_t)disp19_words & 0x7FFFFu);
}

static uint32_t sp_fbpfcc(uint32_t fcond, int32_t disp19_words) {
    return ((fcond & 15u) << 25u) | (5u << 22u)
         | (1u << 19u) | ((uint32_t)disp19_words & 0x7FFFFu);
}

static uint32_t sp_f3_r(uint32_t op, uint32_t rd, uint32_t op3, uint32_t rs1, uint32_t rs2) {
    return ((op & 3u) << 30u) | ((rd & 31u) << 25u) | ((op3 & 63u) << 19u)
         | ((rs1 & 31u) << 14u) | (rs2 & 31u);
}

static uint32_t sp_f3_i(uint32_t op, uint32_t rd, uint32_t op3, uint32_t rs1, int32_t simm13) {
    return ((op & 3u) << 30u) | ((rd & 31u) << 25u) | ((op3 & 63u) << 19u)
         | ((rs1 & 31u) << 14u) | (1u << 13u) | ((uint32_t)simm13 & 0x1FFFu);
}

static uint32_t sp_shift_r(uint32_t rd, uint32_t op3, uint32_t rs1, uint32_t rs2, bool is64) {
    return (2u << 30u) | ((rd & 31u) << 25u) | ((op3 & 63u) << 19u)
         | ((rs1 & 31u) << 14u) | (is64 ? (1u << 12u) : 0u) | (rs2 & 31u);
}

static uint32_t sp_shift_i(uint32_t rd, uint32_t op3, uint32_t rs1, uint32_t shcnt, bool is64) {
    uint32_t mask = is64 ? 63u : 31u;
    return (2u << 30u) | ((rd & 31u) << 25u) | ((op3 & 63u) << 19u)
         | ((rs1 & 31u) << 14u) | (1u << 13u) | (is64 ? (1u << 12u) : 0u) | (shcnt & mask);
}

static uint32_t sp_movcc_i(uint32_t cond, uint32_t cc, int32_t simm11, uint32_t rd) {
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x2Cu << 19u)
         | (1u << 18u) | ((cond & 15u) << 14u) | (1u << 13u)
         | ((cc & 3u) << 11u) | ((uint32_t)simm11 & 0x7FFu);
}

static uint32_t sp_movcc_r(uint32_t cond, uint32_t cc, uint32_t rs2, uint32_t rd) {
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x2Cu << 19u)
         | (1u << 18u) | ((cond & 15u) << 14u)
         | ((cc & 3u) << 11u) | (rs2 & 31u);
}

static uint32_t sp_fmovcc(uint32_t cond, bool is_double, uint32_t rs2, uint32_t rd) {
    uint32_t opf_low = is_double ? 2u : 1u;
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x35u << 19u)
         | ((cond & 15u) << 14u) | (6u << 11u) | (opf_low << 5u) | (rs2 & 31u);
}

static uint32_t sp_fpop1(uint32_t rd, uint32_t rs1, uint32_t opf, uint32_t rs2) {
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x34u << 19u)
         | ((rs1 & 31u) << 14u) | ((opf & 0x1FFu) << 5u) | (rs2 & 31u);
}

static uint32_t sp_fcmp(bool is_double, uint32_t rs1, uint32_t rs2) {
    uint32_t opf = is_double ? 0x52u : 0x51u;
    return (2u << 30u) | (0x35u << 19u)
         | ((rs1 & 31u) << 14u) | (opf << 5u) | (rs2 & 31u);
}

static uint32_t sp_cas(bool is64, uint32_t rs1, uint32_t rs2, uint32_t rd) {
    uint32_t op3 = is64 ? 0x3Eu : 0x3Cu;
    return (3u << 30u) | ((rd & 31u) << 25u) | (op3 << 19u)
         | ((rs1 & 31u) << 14u) | (0x80u << 5u) | (rs2 & 31u);
}

static uint32_t sp_mov_i(int32_t simm13, uint32_t rd) {
    return sp_f3_i(2u, rd, 0x02u, SP_G0, simm13);
}

static uint32_t sp_mov_r(uint32_t rs2, uint32_t rd) {
    return sp_f3_r(2u, rd, 0x02u, SP_G0, rs2);
}

static uint32_t sp_cmp_r(uint32_t rs1, uint32_t rs2) {
    return sp_f3_r(2u, SP_G0, 0x14u, rs1, rs2);
}

static uint32_t sp_cmp_i(uint32_t rs1, int32_t simm13) {
    return sp_f3_i(2u, SP_G0, 0x14u, rs1, simm13);
}

static uint32_t sp_icond(MCond c) {
    static const uint8_t COND[16] = {
        [MCOND_EQ] = SP_ICOND_E,   [MCOND_NE] = SP_ICOND_NE,
        [MCOND_LT] = SP_ICOND_L,   [MCOND_LE] = SP_ICOND_LE,
        [MCOND_GT] = SP_ICOND_G,   [MCOND_GE] = SP_ICOND_GE,
        [MCOND_CC] = SP_ICOND_CS,  [MCOND_LS] = SP_ICOND_LEU,
        [MCOND_HI] = SP_ICOND_GU,  [MCOND_CS] = SP_ICOND_CC,
        [MCOND_MI] = SP_ICOND_NEG, [MCOND_PL] = SP_ICOND_POS,
        [MCOND_VS] = SP_ICOND_VS,  [MCOND_VC] = SP_ICOND_VC,
        [MCOND_P]  = SP_ICOND_A,   [MCOND_NP] = SP_ICOND_N,
    };
    return ((unsigned)c < 16u) ? (uint32_t)COND[(unsigned)c] : SP_ICOND_E;
}

static uint32_t sp_fcond(MCond c, uint32_t unord) {
    if (c == MCOND_VC) return SP_FCOND_O;
    if (c == MCOND_VS) return SP_FCOND_U;
    if (unord != 0u) {
        switch (c) {
            case MCOND_EQ: return SP_FCOND_UE;
            case MCOND_NE: return SP_FCOND_NE;
            case MCOND_LT: return SP_FCOND_UL;
            case MCOND_LE: return SP_FCOND_ULE;
            case MCOND_GT: return SP_FCOND_UG;
            case MCOND_GE: return SP_FCOND_UGE;
            case MCOND_CS: case MCOND_CC: case MCOND_MI: case MCOND_PL:
            case MCOND_VS: case MCOND_VC: case MCOND_HI: case MCOND_LS:
            case MCOND_P:  case MCOND_NP: break;
        }
        return SP_FCOND_UE;
    }
    switch (c) {
        case MCOND_EQ: return SP_FCOND_E;
        case MCOND_NE: return SP_FCOND_LG;
        case MCOND_LT: return SP_FCOND_L;
        case MCOND_LE: return SP_FCOND_LE;
        case MCOND_GT: return SP_FCOND_G;
        case MCOND_GE: return SP_FCOND_GE;
        case MCOND_CS: case MCOND_CC: case MCOND_MI: case MCOND_PL:
        case MCOND_VS: case MCOND_VC: case MCOND_HI: case MCOND_LS:
        case MCOND_P:  case MCOND_NP: break;
    }
    return SP_FCOND_E;
}

static uint32_t sp_ld_op3(uint8_t width, bool is_signed, bool is_64) {
    if (width == 1u) return is_signed ? 0x09u : 0x01u;
    if (width == 2u) return is_signed ? 0x0Au : 0x02u;
    if (width == 4u) return (is_64 && is_signed) ? 0x08u : 0x00u;
    return 0x0Bu; /* ldx */
}

static uint32_t sp_st_op3(uint8_t width) {
    if (width == 1u) return 0x05u; /* stb */
    if (width == 2u) return 0x06u; /* sth */
    if (width == 4u) return 0x04u; /* st / stw */
    return 0x0Eu;                  /* stx */
}

/* ---- Local Branch Patching Helpers (Big-Endian) ---- */

static void patch_disp(SparcEncCtx *ctx, uint64_t br_pos, uint64_t target_pos, uint32_t mask) {
    PirObjSec *sec = &ctx->base.obj->secs[ctx->cur_sec];
    int64_t dw = ((int64_t)target_pos - (int64_t)br_pos) / 4;
    uint32_t orig = 0u;
    if (!pir_obj_sec_read_u32(sec, sec->data, br_pos, true, &orig)) abort();
    uint32_t patched = (orig & ~mask) | ((uint32_t)(int32_t)dw & mask);
    if (!pir_obj_patch_sec_u32(sec, sec->data, br_pos, patched, true)) abort();
}

static void patch_disp19(SparcEncCtx *ctx, uint64_t br_pos, uint64_t target_pos) {
    patch_disp(ctx, br_pos, target_pos, 0x7FFFFu);
}

static void patch_disp22(SparcEncCtx *ctx, uint64_t br_pos, uint64_t target_pos) {
    patch_disp(ctx, br_pos, target_pos, 0x3FFFFFu);
}

/* ---- Compound Emit Helpers ---- */

static void enc_li(SparcEncCtx *ctx, uint32_t rd, uint64_t val) {
    if (!ctx->is_64) {
        uint32_t u = (uint32_t)val;
        int32_t sv = (int32_t)u;
        if (sv >= -4096 && sv <= 4095) {
            emit32(ctx, sp_mov_i(sv, rd));
        } else {
            uint32_t hi = u >> 10u;
            uint32_t lo = u & 0x3FFu;
            emit32(ctx, sp_sethi(hi, rd));
            if (lo != 0u) emit32(ctx, sp_f3_i(2u, rd, 0x02u, rd, (int32_t)lo));
        }
        return;
    }
    int64_t sv = (int64_t)val;
    if (sparc_fits_simm13(sv)) {
        emit32(ctx, sp_mov_i((int32_t)sv, rd));
        return;
    }
    if (val <= 0xFFFFFFFFu) {
        uint32_t hi = (uint32_t)(val >> 10u);
        uint32_t lo = (uint32_t)(val & 0x3FFu);
        emit32(ctx, sp_sethi(hi, rd));
        if (lo != 0u) emit32(ctx, sp_f3_i(2u, rd, 0x02u, rd, (int32_t)lo));
        return;
    }
    if (sv >= -0x80000000LL && sv < 0) {
        uint32_t nval = (uint32_t)(~val);
        uint32_t hi   = nval >> 10u;
        int32_t  lo   = (int32_t)(val & 0x3FFu) - 1024;
        emit32(ctx, sp_sethi(hi, rd));
        emit32(ctx, sp_f3_i(2u, rd, 0x03u, rd, lo));
        return;
    }
    uint32_t tmp  = (rd == SP_G1) ? SP_G2 : SP_G1;
    uint32_t hi32 = (uint32_t)(val >> 32u);
    uint32_t lo32 = (uint32_t)(val & 0xFFFFFFFFu);
    emit32(ctx, sp_sethi(hi32 >> 10u, tmp));
    if ((hi32 & 0x3FFu) != 0u) emit32(ctx, sp_f3_i(2u, tmp, 0x02u, tmp, (int32_t)(hi32 & 0x3FFu)));
    emit32(ctx, sp_shift_i(tmp, 0x25u, tmp, 32u, true));
    emit32(ctx, sp_sethi(lo32 >> 10u, rd));
    if ((lo32 & 0x3FFu) != 0u) emit32(ctx, sp_f3_i(2u, rd, 0x02u, rd, (int32_t)(lo32 & 0x3FFu)));
    emit32(ctx, sp_f3_r(2u, rd, 0x02u, rd, tmp));
}

static void enc_sym_addr(SparcEncCtx *ctx, uint32_t rd, uint32_t sym, int64_t off) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, sp_sethi(0u, rd));
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p0, sym, R_SPARC_HI22, off);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, sp_f3_i(2u, rd, 0x02u, rd, 0));
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p1, sym, R_SPARC_LO10, off);
}

static uint32_t enc_addr_g1(SparcEncCtx *ctx, uint32_t base, int64_t disp, int64_t *out_imm) {
    if (sparc_fits_simm13(disp)) {
        *out_imm = disp;
        return base;
    }
    enc_li(ctx, SP_G1, (uint64_t)disp);
    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
    *out_imm = 0;
    return SP_G1;
}

static void enc_br22_block(SparcEncCtx *ctx, uint32_t br_word, uint32_t tgt_blk, bool emit_nop) {
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, br_word);
    pir_obj_fixup_push(&ctx->fixups, SP_FIX_BR22, ctx->cur_sec, pos, tgt_blk, 0u);
    if (emit_nop) emit32(ctx, SP_NOP);
}

static void enc_bpcc_block(SparcEncCtx *ctx, uint32_t cond, uint32_t cc,
                           uint32_t tgt_blk, bool emit_nop) {
    if (!ctx->is_64) {
        enc_br22_block(ctx, sp_bicc(cond, 0), tgt_blk, emit_nop);
        return;
    }
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, sp_bpcc(cond, cc, 0));
        pir_obj_fixup_push(&ctx->fixups, SP_FIX_BP19, ctx->cur_sec, pos, tgt_blk, 0u);
        if (emit_nop) emit32(ctx, SP_NOP);
    } else {
        emit32(ctx, sp_bpcc(cond ^ 8u, cc, 4));
        emit32(ctx, SP_NOP);
        enc_br22_block(ctx, sp_ba(0), tgt_blk, true);
    }
}

static void enc_fb_block(SparcEncCtx *ctx, uint32_t fcond, uint32_t tgt_blk, bool emit_nop) {
    if (!ctx->is_64) {
        enc_br22_block(ctx, sp_fbfcc(fcond, 0), tgt_blk, emit_nop);
        return;
    }
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, sp_fbpfcc(fcond, 0));
        pir_obj_fixup_push(&ctx->fixups, SP_FIX_BP19, ctx->cur_sec, pos, tgt_blk, 0u);
        if (emit_nop) emit32(ctx, SP_NOP);
    } else {
        emit32(ctx, sp_fbpfcc(fcond ^ 8u, 4));
        emit32(ctx, SP_NOP);
        enc_br22_block(ctx, sp_ba(0), tgt_blk, true);
    }
}

/* ---- Instruction Encoder ---- */

static bool encode_inst(SparcEncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->base.target;
    PirObj *obj = ctx->base.obj;
    bool is_64 = ctx->is_64;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI:
            enc_li(ctx, gp_num(ins->ops[0].u.preg), (uint64_t)ins->ops[1].u.imm);
            return true;

        case MI_T2_MOV: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, sp_mov_r(s, d));
            return true;
        }

        case MI_T2_SYM_ADDR: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            int64_t  off = ins->ops[1].u.sym.offset;
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[1].u.sym.name, false);
            if (ins->ops[1].u.sym.is_tls && pir_os_is_elf_unix(target->os)) {
                if (!obj->syms[sym].is_defined) obj->syms[sym].type = PIR_SYM_TLS;
                uint64_t p0 = cur_pos(ctx);
                emit32(ctx, sp_sethi(0u, d));
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, p0, sym, R_SPARC_TLS_LE_HIX22, 0);
                uint64_t p1 = cur_pos(ctx);
                emit32(ctx, sp_f3_i(2u, d, 0x03u, d, 0));
                pir_obj_add_elf_reloc(obj, ctx->cur_sec, p1, sym, R_SPARC_TLS_LE_LOX10, 0);
                emit32(ctx, sp_f3_r(2u, d, 0x00u, SP_G7, d));
                if (off != 0) {
                    if (sparc_fits_simm13(off)) {
                        emit32(ctx, sp_f3_i(2u, d, 0x00u, d, (int32_t)off));
                    } else {
                        uint32_t tmp = (d == SP_G1) ? SP_G2 : SP_G1;
                        enc_li(ctx, tmp, (uint64_t)off);
                        emit32(ctx, sp_f3_r(2u, d, 0x00u, d, tmp));
                    }
                }
            } else {
                enc_sym_addr(ctx, d, sym, off);
            }
            return true;
        }

        case MI_T2_PUSH: {
            int64_t neg_fsz = ins->ops[0].u.imm;
            if (sparc_fits_simm13(neg_fsz)) {
                emit32(ctx, sp_f3_i(2u, SP_SP, 0x3Cu, SP_SP, (int32_t)neg_fsz));
            } else {
                enc_li(ctx, SP_G1, (uint64_t)neg_fsz);
                emit32(ctx, sp_f3_r(2u, SP_SP, 0x3Cu, SP_SP, SP_G1));
            }
            return true;
        }

        case MI_T2_RET:
            emit32(ctx, (!is_64 && ins->aux_id == 1u) ? SP_RET_SRET : SP_RET);
            if (ins->op_count == 3u) {
                uint32_t rd  = gp_num(ins->ops[0].u.preg);
                uint32_t rs1 = gp_num(ins->ops[1].u.preg);
                if (ins->ops[2].kind == MOP_IMM) {
                    emit32(ctx, sp_f3_i(2u, rd, 0x3Du, rs1, (int32_t)ins->ops[2].u.imm));
                } else {
                    emit32(ctx, sp_f3_r(2u, rd, 0x3Du, rs1, gp_num(ins->ops[2].u.preg)));
                }
            } else {
                emit32(ctx, SP_RESTORE_NONE);
            }
            return true;

        case MI_T2_LD: {
            uint32_t d    = gp_num(ins->ops[0].u.preg);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width > 1u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                uint32_t msb_op3 = (ins->is_signed && ins->width < (is_64 ? 8u : 4u)) ? 0x09u : 0x01u;
                emit32(ctx, sp_f3_i(3u, SP_G2, msb_op3, br, (int32_t)imm));
                for (uint8_t k = 1u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G3, 0x01u, br, (int32_t)(imm + (int64_t)k)));
                    emit32(ctx, sp_shift_i(SP_G2, 0x25u, SP_G2, 8u, is_64));
                    emit32(ctx, sp_f3_r(2u, (k + 1u == ins->width) ? d : SP_G2, 0x02u, SP_G2, SP_G3));
                }
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, d, sp_ld_op3(ins->width, ins->is_signed, is_64),
                                    br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_ST: {
            MPReg    sreg = ins->ops[0].u.preg;
            uint32_t s    = gp_num(sreg);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width > 1u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                if (sreg == SPARC_G0) {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u, br, (int32_t)(imm + (int64_t)k)));
                    }
                } else {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        uint32_t sh = (uint32_t)(ins->width - 1u - k) * 8u;
                        if (sh > 0u) {
                            emit32(ctx, sp_shift_i(SP_G2, 0x26u, s, sh, is_64));
                            emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u, br, (int32_t)(imm + (int64_t)k)));
                        } else {
                            emit32(ctx, sp_f3_i(3u, s, 0x05u, br, (int32_t)(imm + (int64_t)k)));
                        }
                    }
                }
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, s, sp_st_op3(ins->width), br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_LD_IDX: {
            MPReg    dr    = ins->ops[0].u.preg;
            uint32_t base  = gp_num(ins->ops[1].u.preg);
            uint32_t idx   = gp_num(ins->ops[2].u.preg);
            bool     is_fp = (ins->aux_id == 1u || dr >= 32u);
            if (is_fp) {
                bool is_d = (ins->width == 8u);
                if (!is_64 && is_d) {
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, idx));
                    emit32(ctx, sp_f3_i(3u, fp_num32(dr), 0x20u, SP_G1, 0));
                    emit32(ctx, sp_f3_i(3u, fp_lo32(dr), 0x20u, SP_G1, 4));
                } else {
                    emit32(ctx, sp_f3_r(3u, fp_enc(dr, is_d, is_64),
                                        (is_64 && is_d) ? 0x23u : 0x20u, base, idx));
                }
            } else {
                emit32(ctx, sp_f3_r(3u, gp_num(dr),
                                    sp_ld_op3(ins->width, ins->is_signed, is_64), base, idx));
            }
            return true;
        }

        case MI_T2_ST_IDX: {
            MPReg    sr    = ins->ops[0].u.preg;
            uint32_t base  = gp_num(ins->ops[1].u.preg);
            uint32_t idx   = gp_num(ins->ops[2].u.preg);
            bool     is_fp = (ins->aux_id == 1u || sr >= 32u);
            if (is_fp) {
                bool is_d = (ins->width == 8u);
                if (!is_64 && is_d) {
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, idx));
                    emit32(ctx, sp_f3_i(3u, fp_num32(sr), 0x24u, SP_G1, 0));
                    emit32(ctx, sp_f3_i(3u, fp_lo32(sr), 0x24u, SP_G1, 4));
                } else {
                    emit32(ctx, sp_f3_r(3u, fp_enc(sr, is_d, is_64),
                                        (is_64 && is_d) ? 0x27u : 0x24u, base, idx));
                }
            } else {
                emit32(ctx, sp_f3_r(3u, gp_num(sr), sp_st_op3(ins->width), base, idx));
            }
            return true;
        }

        case MI_T2_VLD: {
            MPReg    dr   = ins->ops[0].u.preg;
            bool     is_d = (ins->width == 8u);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = is_64 ? (ins->aux_width > 0u && ins->aux_width < ins->width)
                                   : (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                int32_t conv = is_64 ? SPARC64_CONV_OFF : SPARC32_CONV_OFF;
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x01u, br, (int32_t)(imm + (int64_t)k)));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u, SP_FP, conv + (int32_t)k));
                }
                if (is_64) {
                    emit32(ctx, sp_f3_i(3u, fp_enc(dr, is_d, true), is_d ? 0x23u : 0x20u, SP_FP, conv));
                } else {
                    emit32(ctx, sp_f3_i(3u, fp_num32(dr), 0x20u, SP_FP, conv));
                    if (is_d) emit32(ctx, sp_f3_i(3u, fp_lo32(dr), 0x20u, SP_FP, conv + 4));
                }
            } else if (!is_64 && is_d) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!sparc_fits_simm13(imm + 4)) {
                    enc_li(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                emit32(ctx, sp_f3_i(3u, fp_num32(dr), 0x20u, br, (int32_t)imm));
                emit32(ctx, sp_f3_i(3u, fp_lo32(dr), 0x20u, br, (int32_t)(imm + 4)));
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, fp_enc(dr, is_d, is_64),
                                    (is_64 && is_d) ? 0x23u : 0x20u, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_VST: {
            MPReg    sr   = ins->ops[0].u.preg;
            bool     is_d = (ins->width == 8u);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = is_64 ? (ins->aux_width > 0u && ins->aux_width < ins->width)
                                   : (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                int32_t conv = is_64 ? SPARC64_CONV_OFF : SPARC32_CONV_OFF;
                if (is_64) {
                    emit32(ctx, sp_f3_i(3u, fp_enc(sr, is_d, true), is_d ? 0x27u : 0x24u, SP_FP, conv));
                } else {
                    emit32(ctx, sp_f3_i(3u, fp_num32(sr), 0x24u, SP_FP, conv));
                    if (is_d) emit32(ctx, sp_f3_i(3u, fp_lo32(sr), 0x24u, SP_FP, conv + 4));
                }
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!sparc_fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x01u, SP_FP, conv + (int32_t)k));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u, br, (int32_t)(imm + (int64_t)k)));
                }
            } else if (!is_64 && is_d) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!sparc_fits_simm13(imm + 4)) {
                    enc_li(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                emit32(ctx, sp_f3_i(3u, fp_num32(sr), 0x24u, br, (int32_t)imm));
                emit32(ctx, sp_f3_i(3u, fp_lo32(sr), 0x24u, br, (int32_t)(imm + 4)));
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, fp_enc(sr, is_d, is_64),
                                    (is_64 && is_d) ? 0x27u : 0x24u, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_ADD: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            uint32_t op3 = (ins->op == MI_T2_ADD) ? 0x00u
                         : (ins->op == MI_T2_AND) ? 0x01u
                         : (ins->op == MI_T2_OR)  ? 0x02u : 0x03u;
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[0].u.preg), op3,
                                gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg)));
            return true;
        }

        case MI_T2_SUB:
        case MI_T2_MUL: {
            uint32_t op3 = (ins->op == MI_T2_SUB) ? 0x04u : (is_64 ? 0x09u /* mulx */ : 0x0Bu /* smul */);
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t l   = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
                if (sparc_fits_simm13(imm)) {
                    emit32(ctx, sp_f3_i(2u, d, op3, l, (int32_t)imm));
                } else {
                    enc_li(ctx, SP_G1, (uint64_t)imm);
                    emit32(ctx, sp_f3_r(2u, d, op3, l, SP_G1));
                }
            } else {
                emit32(ctx, sp_f3_r(2u, d, op3, l, gp_num(ins->ops[2].u.preg)));
            }
            return true;
        }

        case MI_T2_NEG:
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[0].u.preg), 0x04u,
                                SP_G0, gp_num(ins->ops[1].u.preg)));
            return true;

        case MI_T2_MUL_WIDE: {
            uint32_t op3 = ins->is_signed ? 0x0Bu /* smul */ : 0x0Au /* umul */;
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[0].u.preg), op3,
                                gp_num(ins->ops[2].u.preg), gp_num(ins->ops[3].u.preg)));
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[1].u.preg), 0x28u /* rd %y */, SP_G0, SP_G0));
            return true;
        }

        case MI_T2_DIV: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t l = gp_num(ins->ops[1].u.preg);
            uint32_t r = gp_num(ins->ops[2].u.preg);
            if (is_64) {
                emit32(ctx, sp_f3_r(2u, d, ins->is_signed ? 0x2Du : 0x0Du, l, r));
            } else if (ins->is_signed) {
                emit32(ctx, sp_shift_i(SP_G1, 0x27u, l, 31u, false));
                emit32(ctx, sp_f3_r(2u, SP_G0, 0x30u /* wr %y */, SP_G0, SP_G1));
                emit32(ctx, SP_NOP); emit32(ctx, SP_NOP); emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_r(2u, d, 0x0Fu /* sdiv */, l, r));
            } else {
                emit32(ctx, sp_f3_r(2u, SP_G0, 0x30u /* wr %y */, SP_G0, SP_G0));
                emit32(ctx, SP_NOP); emit32(ctx, SP_NOP); emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_r(2u, d, 0x0Eu /* udiv */, l, r));
            }
            return true;
        }

        case MI_T2_ADDI: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t s   = gp_num(ins->ops[1].u.preg);
            int64_t  imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
            if (imm == 0) {
                if (d != s) emit32(ctx, sp_mov_r(s, d));
            } else if (sparc_fits_simm13(imm)) {
                emit32(ctx, sp_f3_i(2u, d, 0x00u, s, (int32_t)imm));
            } else {
                enc_li(ctx, SP_G1, (uint64_t)imm);
                emit32(ctx, sp_f3_r(2u, d, 0x00u, s, SP_G1));
            }
            return true;
        }

        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            uint32_t op3 = (ins->op == MI_T2_ANDI) ? 0x01u
                         : (ins->op == MI_T2_ORI)  ? 0x02u : 0x03u;
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t s   = gp_num(ins->ops[1].u.preg);
            int64_t  imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
            if (sparc_fits_simm13(imm)) {
                emit32(ctx, sp_f3_i(2u, d, op3, s, (int32_t)imm));
            } else {
                enc_li(ctx, SP_G1, (uint64_t)imm);
                emit32(ctx, sp_f3_r(2u, d, op3, s, SP_G1));
            }
            return true;
        }

        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR: {
            uint32_t op3 = (ins->op == MI_T2_SHL) ? 0x25u
                         : (ins->op == MI_T2_LSR) ? 0x26u : 0x27u;
            emit32(ctx, sp_shift_r(gp_num(ins->ops[0].u.preg), op3,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg),
                                   is_64 && ins->width != 4u));
            return true;
        }

        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            uint32_t op3 = (ins->op == MI_T2_SHLI) ? 0x25u
                         : (ins->op == MI_T2_LSRI) ? 0x26u : 0x27u;
            bool s64 = is_64 && (ins->width != 4u);
            emit32(ctx, sp_shift_i(gp_num(ins->ops[0].u.preg), op3,
                                   gp_num(ins->ops[1].u.preg),
                                   (uint32_t)ins->ops[2].u.imm & (s64 ? 63u : 31u), s64));
            return true;
        }

        case MI_T2_EXT: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            if (!is_64) {
                if (ins->width == 1u) {
                    if (ins->is_signed) {
                        emit32(ctx, sp_shift_i(d, 0x25u, s, 24u, false));
                        emit32(ctx, sp_shift_i(d, 0x27u, d, 24u, false));
                    } else {
                        emit32(ctx, sp_f3_i(2u, d, 0x01u, s, 255));
                    }
                } else if (ins->width == 2u) {
                    emit32(ctx, sp_shift_i(d, 0x25u, s, 16u, false));
                    emit32(ctx, sp_shift_i(d, ins->is_signed ? 0x27u : 0x26u, d, 16u, false));
                } else if (d != s) {
                    emit32(ctx, sp_mov_r(s, d));
                }
            } else if (ins->is_signed) {
                if (ins->width == 1u) {
                    emit32(ctx, sp_shift_i(d, 0x25u, s, 56u, true));
                    emit32(ctx, sp_shift_i(d, 0x27u, d, 56u, true));
                } else if (ins->width == 2u) {
                    emit32(ctx, sp_shift_i(d, 0x25u, s, 48u, true));
                    emit32(ctx, sp_shift_i(d, 0x27u, d, 48u, true));
                } else if (ins->width == 4u) {
                    emit32(ctx, sp_shift_i(d, 0x27u, s, 0u, false));
                } else if (d != s) {
                    emit32(ctx, sp_mov_r(s, d));
                }
            } else {
                if (ins->width == 1u) {
                    emit32(ctx, sp_f3_i(2u, d, 0x01u, s, 255));
                } else if (ins->width == 2u) {
                    emit32(ctx, sp_shift_i(d, 0x25u, s, 48u, true));
                    emit32(ctx, sp_shift_i(d, 0x26u, d, 48u, true));
                } else if (ins->width == 4u) {
                    emit32(ctx, sp_shift_i(d, 0x26u, s, 0u, false));
                } else if (d != s) {
                    emit32(ctx, sp_mov_r(s, d));
                }
            }
            return true;
        }

        case MI_T2_CMP_SET:
        case MI_T2_CMPI_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint32_t c = sp_icond(ins->ops[3].u.cond);
            if (ins->op == MI_T2_CMP_SET) {
                emit32(ctx, sp_cmp_r(a, gp_num(ins->ops[2].u.preg)));
            } else {
                int64_t imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
                if (sparc_fits_simm13(imm)) {
                    emit32(ctx, sp_cmp_i(a, (int32_t)imm));
                } else {
                    enc_li(ctx, SP_G1, (uint64_t)imm);
                    emit32(ctx, sp_cmp_r(a, SP_G1));
                }
            }
            if (is_64) {
                uint32_t cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
                emit32(ctx, sp_mov_i(0, d));
                emit32(ctx, sp_movcc_i(c, cc, 1, d));
            } else {
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bicc(c, 0));
                emit32(ctx, sp_mov_i(1, d));
                emit32(ctx, sp_mov_i(0, d));
                patch_disp22(ctx, br_pos, cur_pos(ctx));
            }
            return true;
        }

        case MI_T2_SELECT: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t c  = gp_num(ins->ops[1].u.preg);
            uint32_t tv = gp_num(ins->ops[2].u.preg);
            uint32_t fv = gp_num(ins->ops[3].u.preg);
            if (tv == fv) {
                if (d != tv) emit32(ctx, sp_mov_r(tv, d));
                return true;
            }
            if (is_64) {
                emit32(ctx, sp_f3_i(2u, SP_G0, 0x11u, c, 255));
                if (d == tv) {
                    emit32(ctx, sp_movcc_r(SP_ICOND_E, SP_CC_XCC, fv, d));
                } else if (d == fv) {
                    emit32(ctx, sp_movcc_r(SP_ICOND_NE, SP_CC_XCC, tv, d));
                } else {
                    emit32(ctx, sp_mov_r(fv, d));
                    emit32(ctx, sp_movcc_r(SP_ICOND_NE, SP_CC_XCC, tv, d));
                }
            } else {
                emit32(ctx, sp_cmp_i(c, 0));
                uint64_t br_pos = cur_pos(ctx);
                if (d == tv) {
                    emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                    emit32(ctx, SP_NOP);
                    emit32(ctx, sp_mov_r(fv, d));
                } else if (d == fv) {
                    emit32(ctx, sp_bicc(SP_ICOND_E, 0));
                    emit32(ctx, SP_NOP);
                    emit32(ctx, sp_mov_r(tv, d));
                } else {
                    emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                    emit32(ctx, sp_mov_r(tv, d));
                    emit32(ctx, sp_mov_r(fv, d));
                }
                patch_disp22(ctx, br_pos, cur_pos(ctx));
            }
            return true;
        }

        case MI_T2_CMP_SELECT: {
            MPReg    dr      = ins->ops[0].u.preg;
            uint32_t d       = gp_num(dr);
            uint32_t l       = gp_num(ins->ops[1].u.preg);
            MCond    cc      = (MCond)ins->aux_id;
            MCond    inv     = pir_asm_invert_cond(cc);
            uint32_t cc_enc  = sp_icond(cc);
            uint32_t inv_enc = sp_icond(inv);
            bool     tv_imm  = (ins->ops[3].kind == MOP_IMM);
            bool     fv_imm  = (ins->ops[4].kind == MOP_IMM);
            int64_t  tv_v    = tv_imm ? sparc_imm_for_mode(ins->ops[3].u.imm, is_64) : 0;
            int64_t  fv_v    = fv_imm ? sparc_imm_for_mode(ins->ops[4].u.imm, is_64) : 0;
            MPReg    tv_r    = tv_imm ? MREG_NONE : ins->ops[3].u.preg;
            MPReg    fv_r    = fv_imm ? MREG_NONE : ins->ops[4].u.preg;

            if ((!tv_imm && !fv_imm && tv_r == fv_r) || (tv_imm && fv_imm && tv_v == fv_v)) {
                if (tv_imm) enc_li(ctx, d, (uint64_t)tv_v);
                else if (dr != tv_r) emit32(ctx, sp_mov_r(gp_num(tv_r), d));
                return true;
            }
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t cimm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
                if (sparc_fits_simm13(cimm)) {
                    emit32(ctx, sp_cmp_i(l, (int32_t)cimm));
                } else {
                    enc_li(ctx, SP_G1, (uint64_t)cimm);
                    emit32(ctx, sp_cmp_r(l, SP_G1));
                }
            } else {
                emit32(ctx, sp_cmp_r(l, gp_num(ins->ops[2].u.preg)));
            }
            if (is_64) {
                uint32_t sp_cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
                if (!tv_imm && dr == tv_r) {
                    if (fv_imm) {
                        if (sparc_fits_simm11(fv_v)) emit32(ctx, sp_movcc_i(inv_enc, sp_cc, (int32_t)fv_v, d));
                        else { enc_li(ctx, SP_G1, (uint64_t)fv_v); emit32(ctx, sp_movcc_r(inv_enc, sp_cc, SP_G1, d)); }
                    } else {
                        emit32(ctx, sp_movcc_r(inv_enc, sp_cc, gp_num(fv_r), d));
                    }
                } else if (!fv_imm && dr == fv_r) {
                    if (tv_imm) {
                        if (sparc_fits_simm11(tv_v)) emit32(ctx, sp_movcc_i(cc_enc, sp_cc, (int32_t)tv_v, d));
                        else { enc_li(ctx, SP_G1, (uint64_t)tv_v); emit32(ctx, sp_movcc_r(cc_enc, sp_cc, SP_G1, d)); }
                    } else {
                        emit32(ctx, sp_movcc_r(cc_enc, sp_cc, gp_num(tv_r), d));
                    }
                } else {
                    if (fv_imm) enc_li(ctx, d, (uint64_t)fv_v);
                    else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
                    if (tv_imm) {
                        if (sparc_fits_simm11(tv_v)) emit32(ctx, sp_movcc_i(cc_enc, sp_cc, (int32_t)tv_v, d));
                        else { enc_li(ctx, SP_G1, (uint64_t)tv_v); emit32(ctx, sp_movcc_r(cc_enc, sp_cc, SP_G1, d)); }
                    } else {
                        emit32(ctx, sp_movcc_r(cc_enc, sp_cc, gp_num(tv_r), d));
                    }
                }
            } else {
                uint64_t br_pos = 0u;
                if (!tv_imm && dr == tv_r) {
                    br_pos = cur_pos(ctx);
                    emit32(ctx, sp_bicc(cc_enc, 0));
                    emit32(ctx, SP_NOP);
                    if (fv_imm) enc_li(ctx, d, (uint64_t)fv_v);
                    else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
                } else if (!fv_imm && dr == fv_r) {
                    br_pos = cur_pos(ctx);
                    emit32(ctx, sp_bicc(inv_enc, 0));
                    emit32(ctx, SP_NOP);
                    if (tv_imm) enc_li(ctx, d, (uint64_t)tv_v);
                    else        emit32(ctx, sp_mov_r(gp_num(tv_r), d));
                } else if (!tv_imm || sparc_fits_simm13(tv_v)) {
                    br_pos = cur_pos(ctx);
                    emit32(ctx, sp_bicc(cc_enc, 0));
                    if (tv_imm) emit32(ctx, sp_mov_i((int32_t)tv_v, d));
                    else        emit32(ctx, sp_mov_r(gp_num(tv_r), d));
                    if (fv_imm) enc_li(ctx, d, (uint64_t)fv_v);
                    else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
                } else {
                    if (fv_imm) enc_li(ctx, d, (uint64_t)fv_v);
                    else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
                    br_pos = cur_pos(ctx);
                    emit32(ctx, sp_bicc(inv_enc, 0));
                    emit32(ctx, SP_NOP);
                    enc_li(ctx, d, (uint64_t)tv_v);
                }
                patch_disp22(ctx, br_pos, cur_pos(ctx));
            }
            return true;
        }

        case MI_T2_FSELECT: {
            bool  is_d = (ins->width == 8u);
            MPReg dr = ins->ops[0].u.preg, tvr = ins->ops[2].u.preg, fvr = ins->ops[3].u.preg;
            uint32_t c = gp_num(ins->ops[1].u.preg);
            if (is_64) {
                uint32_t d = fp_enc(dr, is_d, true), tv = fp_enc(tvr, is_d, true), fv = fp_enc(fvr, is_d, true);
                uint32_t fmov_opf = is_d ? 0x002u : 0x001u;
                if (tvr == fvr) {
                    if (dr != tvr) emit32(ctx, sp_fpop1(d, 0u, fmov_opf, tv));
                    return true;
                }
                emit32(ctx, sp_f3_i(2u, SP_G0, 0x11u, c, 255));
                if (dr == tvr) {
                    emit32(ctx, sp_fmovcc(SP_ICOND_E, is_d, fv, d));
                } else if (dr == fvr) {
                    emit32(ctx, sp_fmovcc(SP_ICOND_NE, is_d, tv, d));
                } else {
                    emit32(ctx, sp_fpop1(d, 0u, fmov_opf, fv));
                    emit32(ctx, sp_fmovcc(SP_ICOND_NE, is_d, tv, d));
                }
            } else {
                uint32_t d = fp_num32(dr), d_lo = fp_lo32(dr);
                uint32_t tv = fp_num32(tvr), tv_lo = fp_lo32(tvr);
                uint32_t fv = fp_num32(fvr), fv_lo = fp_lo32(fvr);
                if (tvr == fvr) {
                    if (dr != tvr) {
                        emit32(ctx, sp_fpop1(d, 0u, 0x001u, tv));
                        if (is_d) emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, tv_lo));
                    }
                    return true;
                }
                emit32(ctx, sp_cmp_i(c, 0));
                if (dr == tvr) {
                    uint64_t br_done = cur_pos(ctx);
                    emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                    emit32(ctx, SP_NOP);
                    emit32(ctx, sp_fpop1(d, 0u, 0x001u, fv));
                    if (is_d) emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, fv_lo));
                    patch_disp22(ctx, br_done, cur_pos(ctx));
                } else if (dr == fvr) {
                    uint64_t br_done = cur_pos(ctx);
                    emit32(ctx, sp_bicc(SP_ICOND_E, 0));
                    emit32(ctx, SP_NOP);
                    emit32(ctx, sp_fpop1(d, 0u, 0x001u, tv));
                    if (is_d) emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, tv_lo));
                    patch_disp22(ctx, br_done, cur_pos(ctx));
                } else if (!is_d) {
                    uint64_t br_done = cur_pos(ctx);
                    emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                    emit32(ctx, sp_fpop1(d, 0u, 0x001u, tv));
                    emit32(ctx, sp_fpop1(d, 0u, 0x001u, fv));
                    patch_disp22(ctx, br_done, cur_pos(ctx));
                } else {
                    uint64_t br_true = cur_pos(ctx);
                    emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                    emit32(ctx, sp_fpop1(d, 0u, 0x001u, tv));
                    emit32(ctx, sp_fpop1(d, 0u, 0x001u, fv));
                    uint64_t br_done = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, fv_lo));
                    patch_disp22(ctx, br_true, cur_pos(ctx));
                    emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, tv_lo));
                    patch_disp22(ctx, br_done, cur_pos(ctx));
                }
            }
            return true;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg    dr   = ins->ops[0].u.preg;
            uint8_t  w    = (ins->width == 8u) ? 8u : 4u;
            bool     is_d = (w == 8u);
            uint32_t csym = pool_get_sym(ctx, (uint64_t)ins->ops[1].u.imm, w);
            enc_sym_addr(ctx, SP_G1, csym, 0);
            if (is_64) {
                emit32(ctx, sp_f3_i(3u, fp_enc(dr, is_d, true), is_d ? 0x23u : 0x20u, SP_G1, 0));
            } else {
                emit32(ctx, sp_f3_i(3u, fp_num32(dr), 0x20u, SP_G1, 0));
                if (is_d) emit32(ctx, sp_f3_i(3u, fp_lo32(dr), 0x20u, SP_G1, 4));
            }
            return true;
        }

        case MI_T2_VMOV_F: {
            bool  is_d = (ins->width == 8u);
            MPReg dr = ins->ops[0].u.preg, sr = ins->ops[1].u.preg;
            if (dr != sr) {
                if (is_64) {
                    emit32(ctx, sp_fpop1(fp_enc(dr, is_d, true), 0u,
                                         is_d ? 0x002u : 0x001u, fp_enc(sr, is_d, true)));
                } else {
                    emit32(ctx, sp_fpop1(fp_num32(dr), 0u, 0x001u, fp_num32(sr)));
                    if (is_d) emit32(ctx, sp_fpop1(fp_lo32(dr), 0u, 0x001u, fp_lo32(sr)));
                }
            }
            return true;
        }

        case MI_T2_VMOV_S2G: {
            bool is_d = is_64 && (ins->width == 8u);
            int32_t conv = is_64 ? SPARC64_CONV_OFF : SPARC32_CONV_OFF;
            emit32(ctx, sp_f3_i(3u, fp_enc(ins->ops[1].u.preg, is_d, is_64),
                                is_d ? 0x27u : 0x24u, SP_FP, conv));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[0].u.preg),
                                is_d ? 0x0Bu : 0x00u, SP_FP, conv));
            return true;
        }

        case MI_T2_VMOV_G2S: {
            bool is_d = is_64 && (ins->width == 8u);
            int32_t conv = is_64 ? SPARC64_CONV_OFF : SPARC32_CONV_OFF;
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[1].u.preg),
                                is_d ? 0x0Eu : 0x04u, SP_FP, conv));
            emit32(ctx, sp_f3_i(3u, fp_enc(ins->ops[0].u.preg, is_d, is_64),
                                is_d ? 0x23u : 0x20u, SP_FP, conv));
            return true;
        }

        case MI_T2_VMOV_G2D: {
            MPReg dr = ins->ops[0].u.preg;
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[1].u.preg), 0x04u, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[2].u.preg), 0x04u, SP_FP, -4));
            emit32(ctx, sp_f3_i(3u, fp_num32(dr), 0x20u, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, fp_lo32(dr), 0x20u, SP_FP, -4));
            return true;
        }

        case MI_T2_VMOV_D2G: {
            MPReg sr = ins->ops[2].u.preg;
            emit32(ctx, sp_f3_i(3u, fp_num32(sr), 0x24u, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, fp_lo32(sr), 0x24u, SP_FP, -4));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[0].u.preg), 0x00u, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[1].u.preg), 0x00u, SP_FP, -4));
            return true;
        }

        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV: {
            bool     is_d = (ins->width == 8u);
            uint32_t opf  = (ins->op == MI_T2_FADD) ? (is_d ? 0x042u : 0x041u)
                          : (ins->op == MI_T2_FSUB) ? (is_d ? 0x046u : 0x045u)
                          : (ins->op == MI_T2_FMUL) ? (is_d ? 0x04Au : 0x049u)
                                                    : (is_d ? 0x04Eu : 0x04Du);
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, is_d, is_64),
                                 fp_enc(ins->ops[1].u.preg, is_d, is_64),
                                 opf,
                                 fp_enc(ins->ops[2].u.preg, is_d, is_64)));
            return true;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS: {
            bool  is_d   = (ins->width == 8u);
            bool  is_neg = (ins->op == MI_T2_FNEG);
            MPReg dr = ins->ops[0].u.preg, sr = ins->ops[1].u.preg;
            if (is_64) {
                uint32_t opf = is_neg ? (is_d ? 0x006u : 0x005u) : (is_d ? 0x00Au : 0x009u);
                emit32(ctx, sp_fpop1(fp_enc(dr, is_d, true), 0u, opf, fp_enc(sr, is_d, true)));
            } else {
                emit32(ctx, sp_fpop1(fp_num32(dr), 0u, is_neg ? 0x005u : 0x009u, fp_num32(sr)));
                if (is_d && dr != sr) {
                    emit32(ctx, sp_fpop1(fp_lo32(dr), 0u, 0x001u, fp_lo32(sr)));
                }
            }
            return true;
        }

        case MI_T2_FSQRT: {
            bool is_d = (ins->width == 8u);
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, is_d, is_64), 0u,
                                 is_d ? 0x02Au : 0x029u,
                                 fp_enc(ins->ops[1].u.preg, is_d, is_64)));
            return true;
        }

        case MI_T2_FCVT_F2F: {
            bool to_d = (ins->width == 8u);
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, to_d, is_64), 0u,
                                 to_d ? 0x0C9u : 0x0C6u,
                                 fp_enc(ins->ops[1].u.preg, !to_d, is_64)));
            return true;
        }

        case MI_T2_FCVT_I2F: {
            bool     is_d = (ins->width == 8u);
            MPReg    dr   = ins->ops[0].u.preg;
            uint32_t d    = fp_enc(dr, is_d, is_64);
            uint32_t s    = gp_num(ins->ops[1].u.preg);
            if (is_64) {
                uint32_t fxt = is_d ? 0x088u : 0x084u;
                if (ins->is_signed) {
                    emit32(ctx, sp_f3_i(3u, s, 0x0Eu, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_f3_i(3u, 30u, 0x23u, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_fpop1(d, 0u, fxt, 30u));
                } else {
                    emit32(ctx, sp_cmp_i(s, 0));
                    uint64_t br_hi = cur_pos(ctx);
                    emit32(ctx, sp_bpcc(SP_ICOND_L, SP_CC_XCC, 0));
                    emit32(ctx, SP_NOP);
                    emit32(ctx, sp_f3_i(3u, s, 0x0Eu, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_f3_i(3u, 30u, 0x23u, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_fpop1(d, 0u, fxt, 30u));
                    uint64_t ba_done = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                    patch_disp19(ctx, br_hi, cur_pos(ctx));
                    emit32(ctx, sp_shift_i(SP_G1, 0x26u, s, 1u, true));
                    emit32(ctx, sp_f3_i(2u, SP_G2, 0x01u, s, 1));
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x02u, SP_G1, SP_G2));
                    emit32(ctx, sp_f3_i(3u, SP_G1, 0x0Eu, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_f3_i(3u, 30u, 0x23u, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_fpop1(d, 0u, fxt, 30u));
                    emit32(ctx, sp_fpop1(d, d, is_d ? 0x042u : 0x041u, d));
                    patch_disp22(ctx, ba_done, cur_pos(ctx));
                }
            } else if (ins->is_signed) {
                emit32(ctx, sp_f3_i(3u, s, 0x04u, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x20u, SP_FP, -8));
                emit32(ctx, sp_fpop1(d, 0u, is_d ? 0x0C8u : 0x0C4u, d));
            } else {
                uint32_t sym_2p32 = pool_get_sym(ctx, UINT64_C(0x41F0000000000000), 8u);
                MPReg    tmpr     = (dr == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u);
                emit32(ctx, sp_f3_i(3u, s, 0x04u, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x20u, SP_FP, -8));
                emit32(ctx, sp_fpop1(d, 0u, 0x0C8u, d));
                emit32(ctx, sp_cmp_i(s, 0));
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_GE, 0));
                emit32(ctx, SP_NOP);
                enc_sym_addr(ctx, SP_G1, sym_2p32, 0);
                emit32(ctx, sp_f3_i(3u, fp_num32(tmpr), 0x20u, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, fp_lo32(tmpr), 0x20u, SP_G1, 4));
                emit32(ctx, sp_fpop1(d, d, 0x042u, fp_num32(tmpr)));
                patch_disp22(ctx, br_pos, cur_pos(ctx));
                if (!is_d) emit32(ctx, sp_fpop1(d, 0u, 0x0C6u, d));
            }
            return true;
        }

        case MI_T2_FCVT_F2I: {
            uint32_t     d     = gp_num(ins->ops[0].u.preg);
            MPReg        sr    = ins->ops[1].u.preg;
            uint8_t      dw    = ins->width ? ins->width : (is_64 ? 8u : 4u);
            bool         src_d = (ins->aux_width == 8u);
            PirFptoiMode mode  = (PirFptoiMode)ins->aux_id;

            MPReg    fvr = is_64 ? SPARC_F(30u) : ((sr == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u));
            MPReg    btr = is_64 ? SPARC_F(28u) : ((fvr == SPARC_F(28u)) ? SPARC_F(26u) : SPARC_F(28u));
            if (!is_64 && btr == sr) btr = SPARC_F(26u);
            uint32_t fv = fp_enc(fvr, true, is_64);
            uint32_t bt = fp_enc(btr, true, is_64);

            if (!src_d) {
                emit32(ctx, sp_fpop1(fv, 0u, 0x0C9u, fp_enc(sr, false, is_64)));
            } else if (is_64) {
                emit32(ctx, sp_fpop1(fv, 0u, 0x002u, fp_enc(sr, true, true)));
            } else {
                emit32(ctx, sp_fpop1(fv, 0u, 0x001u, fp_num32(sr)));
                emit32(ctx, sp_fpop1(fp_lo32(fvr), 0u, 0x001u, fp_lo32(sr)));
            }

            uint64_t done_ba[4];
            uint32_t n_done = 0u;

            if (mode != PIR_FPTOI_UNSAFE) {
                PirFptoiBounds bnd = pir_isel_fptoi_bounds(ins->is_signed, dw);
                uint32_t sym_min = pool_get_sym(ctx, bnd.lo_f64_bits, 8u);
                uint32_t sym_max = pool_get_sym(ctx, bnd.hi_f64_bits, 8u);
                uint32_t trap_w  = is_64 ? SP_TA5 : SP_UNIMP_0;

                emit32(ctx, sp_fcmp(true, fv, fv));
                if (!is_64) emit32(ctx, SP_NOP);
                uint64_t br_nan = cur_pos(ctx);
                emit32(ctx, is_64 ? sp_fbpfcc(SP_FCOND_U, 0) : sp_fbfcc(SP_FCOND_U, 0));
                emit32(ctx, SP_NOP);

                enc_sym_addr(ctx, SP_G1, sym_min, 0);
                if (is_64) emit32(ctx, sp_f3_i(3u, bt, 0x23u, SP_G1, 0));
                else {
                    emit32(ctx, sp_f3_i(3u, bt, 0x20u, SP_G1, 0));
                    emit32(ctx, sp_f3_i(3u, fp_lo32(btr), 0x20u, SP_G1, 4));
                }
                emit32(ctx, sp_fcmp(true, fv, bt));
                if (!is_64) emit32(ctx, SP_NOP);
                uint32_t lo_fc = bnd.lo_use_lt ? SP_FCOND_L : SP_FCOND_LE;
                uint64_t br_min = cur_pos(ctx);
                emit32(ctx, is_64 ? sp_fbpfcc(lo_fc, 0) : sp_fbfcc(lo_fc, 0));
                emit32(ctx, SP_NOP);

                enc_sym_addr(ctx, SP_G1, sym_max, 0);
                if (is_64) emit32(ctx, sp_f3_i(3u, bt, 0x23u, SP_G1, 0));
                else {
                    emit32(ctx, sp_f3_i(3u, bt, 0x20u, SP_G1, 0));
                    emit32(ctx, sp_f3_i(3u, fp_lo32(btr), 0x20u, SP_G1, 4));
                }
                emit32(ctx, sp_fcmp(true, fv, bt));
                if (!is_64) emit32(ctx, SP_NOP);
                uint64_t br_max = cur_pos(ctx);
                emit32(ctx, is_64 ? sp_fbpfcc(SP_FCOND_GE, 0) : sp_fbfcc(SP_FCOND_GE, 0));
                emit32(ctx, SP_NOP);

                uint64_t ba_ok = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, SP_NOP);

                if (is_64) patch_disp19(ctx, br_nan, cur_pos(ctx));
                else       patch_disp22(ctx, br_nan, cur_pos(ctx));
                if (mode == PIR_FPTOI_TRAP) {
                    emit32(ctx, trap_w);
                } else {
                    emit32(ctx, sp_mov_i(0, d));
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                if (is_64) patch_disp19(ctx, br_min, cur_pos(ctx));
                else       patch_disp22(ctx, br_min, cur_pos(ctx));
                if (mode == PIR_FPTOI_TRAP) {
                    emit32(ctx, trap_w);
                } else {
                    enc_li(ctx, d, bnd.sat_min);
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                if (is_64) patch_disp19(ctx, br_max, cur_pos(ctx));
                else       patch_disp22(ctx, br_max, cur_pos(ctx));
                if (mode == PIR_FPTOI_TRAP) {
                    emit32(ctx, trap_w);
                } else {
                    enc_li(ctx, d, bnd.sat_max);
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                patch_disp22(ctx, ba_ok, cur_pos(ctx));
            }

            if (is_64) {
                if (!ins->is_signed && dw == 8u) {
                    uint32_t sym_63 = pool_get_sym(ctx, UINT64_C(0x43E0000000000000), 8u);
                    enc_sym_addr(ctx, SP_G1, sym_63, 0);
                    emit32(ctx, sp_f3_i(3u, bt, 0x23u, SP_G1, 0));
                    emit32(ctx, sp_fcmp(true, fv, bt));
                    uint64_t br_big = cur_pos(ctx);
                    emit32(ctx, sp_fbpfcc(SP_FCOND_GE, 0));
                    emit32(ctx, SP_NOP);
                    emit32(ctx, sp_fpop1(fv, 0u, 0x082u, fv));
                    emit32(ctx, sp_f3_i(3u, fv, 0x27u, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_f3_i(3u, d, 0x0Bu, SP_FP, SPARC64_CONV_OFF));
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                    patch_disp19(ctx, br_big, cur_pos(ctx));
                    emit32(ctx, sp_fpop1(fv, fv, 0x046u, bt));
                    emit32(ctx, sp_fpop1(fv, 0u, 0x082u, fv));
                    emit32(ctx, sp_f3_i(3u, fv, 0x27u, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_f3_i(3u, d, 0x0Bu, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_mov_i(1, SP_G1));
                    emit32(ctx, sp_shift_i(SP_G1, 0x25u, SP_G1, 63u, true));
                    emit32(ctx, sp_f3_r(2u, d, 0x03u, d, SP_G1));
                } else {
                    emit32(ctx, sp_fpop1(fv, 0u, 0x082u, fv));
                    emit32(ctx, sp_f3_i(3u, fv, 0x27u, SP_FP, SPARC64_CONV_OFF));
                    emit32(ctx, sp_f3_i(3u, d, 0x0Bu, SP_FP, SPARC64_CONV_OFF));
                }
            } else if (ins->is_signed || dw < 4u) {
                emit32(ctx, sp_fpop1(fv, 0u, 0x0D2u, fv));
                emit32(ctx, sp_f3_i(3u, fv, 0x24u, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x00u, SP_FP, -8));
            } else {
                uint32_t sym_31 = pool_get_sym(ctx, UINT64_C(0x41E0000000000000), 8u);
                enc_sym_addr(ctx, SP_G1, sym_31, 0);
                emit32(ctx, sp_f3_i(3u, bt, 0x20u, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, fp_lo32(btr), 0x20u, SP_G1, 4));
                emit32(ctx, sp_fcmp(true, fv, bt));
                emit32(ctx, SP_NOP);
                uint64_t br_big = cur_pos(ctx);
                emit32(ctx, sp_fbfcc(SP_FCOND_GE, 0));
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_fpop1(fv, 0u, 0x0D2u, fv));
                emit32(ctx, sp_f3_i(3u, fv, 0x24u, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x00u, SP_FP, -8));
                done_ba[n_done++] = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, SP_NOP);
                patch_disp22(ctx, br_big, cur_pos(ctx));
                emit32(ctx, sp_fpop1(fv, fv, 0x046u, bt));
                emit32(ctx, sp_fpop1(fv, 0u, 0x0D2u, fv));
                emit32(ctx, sp_f3_i(3u, fv, 0x24u, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x00u, SP_FP, -8));
                emit32(ctx, sp_sethi(0x200000u, SP_G1));
                emit32(ctx, sp_f3_r(2u, d, 0x03u, d, SP_G1));
            }

            uint64_t done_pos = cur_pos(ctx);
            for (uint32_t i = 0u; i < n_done; ++i) {
                patch_disp22(ctx, done_ba[i], done_pos);
            }
            return true;
        }

        case MI_T2_FCMP_SET: {
            bool     is_d = (ins->width == 8u);
            uint32_t d    = gp_num(ins->ops[0].u.preg);
            uint32_t a    = fp_enc(ins->ops[1].u.preg, is_d, is_64);
            uint32_t b    = fp_enc(ins->ops[2].u.preg, is_d, is_64);
            uint32_t fc   = sp_fcond(ins->ops[3].u.cond, ins->aux_id);
            emit32(ctx, sp_fcmp(is_d, a, b));
            if (!is_64) emit32(ctx, SP_NOP);
            uint64_t br_pos = cur_pos(ctx);
            emit32(ctx, is_64 ? sp_fbpfcc(fc, 0) : sp_fbfcc(fc, 0));
            emit32(ctx, sp_mov_i(1, d));
            emit32(ctx, sp_mov_i(0, d));
            if (is_64) patch_disp19(ctx, br_pos, cur_pos(ctx));
            else       patch_disp22(ctx, br_pos, cur_pos(ctx));
            return true;
        }

        case MI_T2_B:
            enc_br22_block(ctx, sp_ba(0), redir_blk(ctx, ins->ops[0].u.block_id), true);
            return true;

        case MI_T2_BC: {
            uint32_t cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            emit32(ctx, sp_cmp_r(gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg)));
            enc_bpcc_block(ctx, sp_icond(ins->ops[2].u.cond), cc,
                           redir_blk(ctx, ins->ops[3].u.block_id), true);
            return true;
        }

        case MI_T2_BCI: {
            uint32_t a   = gp_num(ins->ops[0].u.preg);
            int64_t  imm = sparc_imm_for_mode(ins->ops[1].u.imm, is_64);
            uint32_t cc  = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            if (sparc_fits_simm13(imm)) {
                emit32(ctx, sp_cmp_i(a, (int32_t)imm));
            } else {
                enc_li(ctx, SP_G1, (uint64_t)imm);
                emit32(ctx, sp_cmp_r(a, SP_G1));
            }
            enc_bpcc_block(ctx, sp_icond(ins->ops[2].u.cond), cc,
                           redir_blk(ctx, ins->ops[3].u.block_id), true);
            return true;
        }

        case MI_T2_FBC: {
            bool is_d = (ins->width == 8u);
            emit32(ctx, sp_fcmp(is_d, fp_enc(ins->ops[0].u.preg, is_d, is_64),
                                fp_enc(ins->ops[1].u.preg, is_d, is_64)));
            if (!is_64) emit32(ctx, SP_NOP);
            enc_fb_block(ctx, sp_fcond(ins->ops[2].u.cond, ins->aux_id),
                         redir_blk(ctx, ins->ops[3].u.block_id), true);
            return true;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            uint32_t c  = (ins->op == MI_T2_BR_NZ) ? SP_ICOND_NE : SP_ICOND_E;
            uint32_t cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg), 0));
            enc_bpcc_block(ctx, c, cc, redir_blk(ctx, ins->ops[1].u.block_id), true);
            return true;
        }

        case MI_T2_SWITCH_TBL: {
            uint32_t       idx    = gp_num(ins->ops[0].u.preg);
            uint32_t       jtid   = ins->ops[1].u.jtable_id;
            const MJTable *jt     = &mf->jtables.data[jtid];
            uint32_t       jt_sym = (jtid < ctx->jt_count) ? ctx->jt_syms[jtid] : UINT32_MAX;
            if (jt_sym == UINT32_MAX) {
                uint32_t ro_sec = pir_obj_get_section(obj, PIR_SEC_RODATA, NULL);
                uint32_t ew     = is_64 ? 8u : 4u;
                pir_obj_sec_align(obj, ro_sec, ew);
                uint64_t jt_off = obj->secs[ro_sec].len;
                char jt_name[64];
                snprintf(jt_name, sizeof(jt_name), ".Ljt_%u_%u", ctx->cur_fn_idx, jtid);
                jt_sym = pir_obj_define_sym(obj, jt_name, true, ro_sec, jt_off,
                                            (uint64_t)jt->num_entries * ew,
                                            PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    uint64_t ep = obj->secs[ro_sec].len;
                    if (is_64) pir_obj_emit_u64_be(obj, ro_sec, 0u);
                    else       pir_obj_emit_u32_be(obj, ro_sec, 0u);
                    pir_obj_fixup_push(&ctx->fixups, SP_FIX_JT_ABS, ro_sec, ep,
                                       redir_blk(ctx, jt->targets[e]), 0u);
                }
                if (jtid < ctx->jt_count) ctx->jt_syms[jtid] = jt_sym;
            }
            enc_sym_addr(ctx, SP_G1, jt_sym, 0);
            emit32(ctx, sp_shift_i(SP_G2, 0x25u, idx, is_64 ? 3u : 2u, is_64));
            emit32(ctx, sp_f3_r(3u, SP_G1, is_64 ? 0x0Bu : 0x00u, SP_G1, SP_G2));
            emit32(ctx, sp_f3_r(2u, SP_G0, 0x38u, SP_G1, SP_G0));
            emit32(ctx, SP_NOP);
            return true;
        }

        case MI_T2_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(obj, ins->ops[0].u.sym.name, false);
            uint64_t p   = cur_pos(ctx);
            emit32(ctx, 0x40000000u);
            pir_obj_add_elf_reloc(obj, ctx->cur_sec, p, sym, R_SPARC_WDISP30, 0);
            emit32(ctx, SP_NOP);
            if (!is_64 && ins->aux_id > 0u) emit32(ctx, sp_unimp(ins->aux_id - 1u));
            return true;
        }

        case MI_T2_CALL_IND:
            emit32(ctx, sp_f3_r(2u, SP_O7, 0x38u, gp_num(ins->ops[0].u.preg), SP_G0));
            emit32(ctx, SP_NOP);
            if (!is_64 && ins->aux_id > 0u) emit32(ctx, sp_unimp(ins->aux_id - 1u));
            return true;

        case MI_T2_DMB:
            emit32(ctx, is_64 ? SP_MEMBAR : SP_STBAR);
            return true;

        case MI_T2_ATOMIC_LD:
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[0].u.preg),
                                sp_ld_op3(ins->width, false, false),
                                gp_num(ins->ops[1].u.preg), 0));
            emit32(ctx, SP_STBAR);
            return true;

        case MI_T2_ATOMIC_ST:
            emit32(ctx, SP_STBAR);
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[0].u.preg), sp_st_op3(ins->width),
                                gp_num(ins->ops[1].u.preg), 0));
            emit32(ctx, SP_STBAR);
            return true;

        case MI_T2_ATOMIC_RMW: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t p   = gp_num(ins->ops[1].u.preg);
            uint32_t v   = gp_num(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (!is_64) {
                uint32_t lock_sym = pir_obj_find_or_add_sym(obj, "__pir_sparc32_lock", false);
                enc_sym_addr(ctx, SP_G1, lock_sym, 0);
                uint64_t l_spin = cur_pos(ctx);
                emit32(ctx, sp_f3_r(3u, SP_G2, 0x0Du, SP_G1, SP_G0));
                emit32(ctx, sp_cmp_i(SP_G2, 0));
                uint64_t br_spin = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                patch_disp22(ctx, br_spin, l_spin);
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_i(3u, SP_G2, sp_ld_op3(ins->width, false, false), p, 0));
                switch (rop) {
                    case PIR_RMW_XCHG: emit32(ctx, sp_mov_r(v, SP_G3)); break;
                    case PIR_RMW_ADD:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G2, v)); break;
                    case PIR_RMW_SUB:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_G2, v)); break;
                    case PIR_RMW_AND:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x01u, SP_G2, v)); break;
                    case PIR_RMW_OR:   emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G2, v)); break;
                    case PIR_RMW_XOR:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x03u, SP_G2, v)); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                emit32(ctx, sp_f3_i(3u, SP_G3, sp_st_op3(ins->width), p, 0));
                emit32(ctx, SP_STBAR);
                emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u, SP_G1, 0));
                emit32(ctx, sp_mov_r(SP_G2, d));
                return true;
            }
            emit32(ctx, SP_MEMBAR);
            if (ins->width == 8u || ins->width == 4u) {
                bool is8 = (ins->width == 8u);
                uint64_t l_retry = cur_pos(ctx);
                emit32(ctx, sp_f3_i(3u, SP_G2, is8 ? 0x0Bu : 0x00u, p, 0));
                if (rop == PIR_RMW_ADD)      emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G2, v));
                else if (rop == PIR_RMW_SUB) emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_G2, v));
                else if (rop == PIR_RMW_AND) emit32(ctx, sp_f3_r(2u, SP_G3, 0x01u, SP_G2, v));
                else if (rop == PIR_RMW_OR)  emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G2, v));
                else if (rop == PIR_RMW_XOR) emit32(ctx, sp_f3_r(2u, SP_G3, 0x03u, SP_G2, v));
                else                         emit32(ctx, sp_mov_r(v, SP_G3));
                emit32(ctx, sp_cas(is8, p, SP_G2, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_NE, is8 ? SP_CC_XCC : SP_CC_ICC, 0));
                patch_disp19(ctx, br_pos, l_retry);
                emit32(ctx, SP_NOP);
                if (is8) emit32(ctx, sp_mov_r(SP_G2, d));
                else     emit32(ctx, sp_shift_i(d, 0x26u, SP_G2, 0u, false));
            } else {
                bool is_byte = (ins->width == 1u);
                emit32(ctx, sp_f3_i(2u, SP_G1, 0x05u, p, 3));
                emit32(ctx, sp_f3_i(2u, SP_G4, 0x01u, p, 3));
                emit32(ctx, sp_mov_i((int32_t)(4u - ins->width), SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G4, 0x04u, SP_G2, SP_G4));
                emit32(ctx, sp_shift_i(SP_G4, 0x25u, SP_G4, 3u, true));
                uint64_t l_retry = cur_pos(ctx);
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x00u, SP_G1, 0));
                emit32(ctx, sp_shift_r(SP_G3, 0x26u, SP_G2, SP_G4, false));
                if (is_byte) emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, SP_G3, 255));
                else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 48u, true));
                }
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x04u, SP_FP, SPARC64_CONV_OFF));
                if (rop == PIR_RMW_ADD)      emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G3, v));
                else if (rop == PIR_RMW_SUB) emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_G3, v));
                else if (rop == PIR_RMW_AND) emit32(ctx, sp_f3_r(2u, SP_G3, 0x01u, SP_G3, v));
                else if (rop == PIR_RMW_OR)  emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G3, v));
                else if (rop == PIR_RMW_XOR) emit32(ctx, sp_f3_r(2u, SP_G3, 0x03u, SP_G3, v));
                else                         emit32(ctx, sp_mov_r(v, SP_G3));
                if (is_byte) emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, SP_G3, 255));
                else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 48u, true));
                }
                emit32(ctx, sp_shift_r(SP_G3, 0x25u, SP_G3, SP_G4, false));
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x04u, SP_FP, SPARC64_CONV_OFF + 4));
                if (is_byte) emit32(ctx, sp_mov_i(255, SP_G2));
                else { emit32(ctx, sp_sethi(64u, SP_G2)); emit32(ctx, sp_f3_i(2u, SP_G2, 0x04u, SP_G2, 1)); }
                emit32(ctx, sp_shift_r(SP_G2, 0x25u, SP_G2, SP_G4, false));
                emit32(ctx, sp_f3_i(3u, SP_G4, 0x00u, SP_FP, SPARC64_CONV_OFF + 4));
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x05u, SP_G4, SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G2, SP_G3));
                emit32(ctx, sp_cas(false, SP_G1, SP_G4, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G4));
                uint64_t br_ok = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_E, SP_CC_ICC, 0));
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_i(2u, SP_G4, 0x01u, p, 3));
                emit32(ctx, sp_mov_i((int32_t)(4u - ins->width), SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G4, 0x04u, SP_G2, SP_G4));
                uint64_t ba_retry = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                patch_disp22(ctx, ba_retry, l_retry);
                emit32(ctx, sp_shift_i(SP_G4, 0x25u, SP_G4, 3u, true));
                patch_disp19(ctx, br_ok, cur_pos(ctx));
                emit32(ctx, sp_f3_i(3u, d, 0x00u, SP_FP, SPARC64_CONV_OFF));
            }
            emit32(ctx, SP_MEMBAR);
            return true;
        }

        case MI_T2_ATOMIC_CAS: {
            uint32_t old_r = gp_num(ins->ops[0].u.preg);
            uint32_t ok_r  = gp_num(ins->ops[1].u.preg);
            uint32_t p     = gp_num(ins->ops[2].u.preg);
            uint32_t exp_r = gp_num(ins->ops[3].u.preg);
            uint32_t des_r = gp_num(ins->ops[4].u.preg);
            if (!is_64) {
                uint32_t lock_sym = pir_obj_find_or_add_sym(obj, "__pir_sparc32_lock", false);
                enc_sym_addr(ctx, SP_G1, lock_sym, 0);
                uint64_t l_spin = cur_pos(ctx);
                emit32(ctx, sp_f3_r(3u, SP_G2, 0x0Du, SP_G1, SP_G0));
                emit32(ctx, sp_cmp_i(SP_G2, 0));
                uint64_t br_spin = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                patch_disp22(ctx, br_spin, l_spin);
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_i(3u, SP_G2, sp_ld_op3(ins->width, false, false), p, 0));
                if (ins->width == 1u) {
                    emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, exp_r, 255));
                } else if (ins->width == 2u) {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, exp_r, 16u, false));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 16u, false));
                } else {
                    emit32(ctx, sp_mov_r(exp_r, SP_G3));
                }
                emit32(ctx, sp_mov_i(0, SP_G4));
                emit32(ctx, sp_cmp_r(SP_G2, SP_G3));
                uint64_t br_miss = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_i(3u, des_r, sp_st_op3(ins->width), p, 0));
                emit32(ctx, sp_mov_i(1, SP_G4));
                patch_disp22(ctx, br_miss, cur_pos(ctx));
                emit32(ctx, SP_STBAR);
                emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u, SP_G1, 0));
                emit32(ctx, sp_mov_r(SP_G2, old_r));
                emit32(ctx, sp_mov_r(SP_G4, ok_r));
                return true;
            }
            emit32(ctx, SP_MEMBAR);
            if (ins->width == 8u || ins->width == 4u) {
                bool is8 = (ins->width == 8u);
                if (is8) {
                    emit32(ctx, sp_mov_r(des_r, SP_G3));
                    emit32(ctx, sp_mov_r(exp_r, SP_G2));
                    emit32(ctx, sp_cas(true, p, SP_G2, SP_G3));
                    emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                    emit32(ctx, sp_mov_r(SP_G3, old_r));
                } else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, des_r, 0u, false));
                    emit32(ctx, sp_shift_i(SP_G2, 0x26u, exp_r, 0u, false));
                    emit32(ctx, sp_cas(false, p, SP_G2, SP_G3));
                    emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                    emit32(ctx, sp_shift_i(old_r, 0x26u, SP_G3, 0u, false));
                }
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_E, is8 ? SP_CC_XCC : SP_CC_ICC, 0));
                emit32(ctx, sp_mov_i(1, ok_r));
                emit32(ctx, sp_mov_i(0, ok_r));
                patch_disp19(ctx, br_pos, cur_pos(ctx));
            } else {
                bool is_byte = (ins->width == 1u);
                emit32(ctx, sp_f3_i(2u, SP_G1, 0x05u, p, 3));
                uint64_t l_retry = cur_pos(ctx);
                emit32(ctx, sp_f3_i(2u, SP_G4, 0x01u, p, 3));
                emit32(ctx, sp_mov_i((int32_t)(4u - ins->width), SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G4, 0x04u, SP_G2, SP_G4));
                emit32(ctx, sp_shift_i(SP_G4, 0x25u, SP_G4, 3u, true));
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x00u, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x04u, SP_FP, SPARC64_CONV_OFF + 4));
                emit32(ctx, sp_shift_r(SP_G3, 0x26u, SP_G2, SP_G4, false));
                if (is_byte) {
                    emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, SP_G3, 255));
                    emit32(ctx, sp_f3_i(2u, SP_G2, 0x01u, exp_r, 255));
                } else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G2, 0x25u, exp_r, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G2, 0x26u, SP_G2, 48u, true));
                }
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x04u, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                uint64_t br_fail = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_NE, SP_CC_ICC, 0));
                emit32(ctx, SP_NOP);
                if (is_byte) {
                    emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, des_r, 255));
                    emit32(ctx, sp_mov_i(255, SP_G2));
                } else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, des_r, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 48u, true));
                    emit32(ctx, sp_sethi(64u, SP_G2));
                    emit32(ctx, sp_f3_i(2u, SP_G2, 0x04u, SP_G2, 1));
                }
                emit32(ctx, sp_shift_r(SP_G3, 0x25u, SP_G3, SP_G4, false));
                emit32(ctx, sp_shift_r(SP_G2, 0x25u, SP_G2, SP_G4, false));
                emit32(ctx, sp_f3_i(3u, SP_G4, 0x00u, SP_FP, SPARC64_CONV_OFF + 4));
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x05u, SP_G4, SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G2, SP_G3));
                emit32(ctx, sp_cas(false, SP_G1, SP_G4, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G4));
                uint64_t br_retry = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_NE, SP_CC_ICC, 0));
                patch_disp19(ctx, br_retry, l_retry);
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_i(3u, old_r, 0x00u, SP_FP, SPARC64_CONV_OFF));
                uint64_t ba_done = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, sp_mov_i(1, ok_r));
                patch_disp19(ctx, br_fail, cur_pos(ctx));
                emit32(ctx, sp_f3_i(3u, old_r, 0x00u, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_mov_i(0, ok_r));
                patch_disp22(ctx, ba_done, cur_pos(ctx));
            }
            emit32(ctx, SP_MEMBAR);
            return true;
        }

        case MI_T2_ADJ_SP: {
            uint32_t d       = gp_num(ins->ops[0].u.preg);
            uint32_t s       = gp_num(ins->ops[1].u.preg);
            uint64_t min_al  = is_64 ? 16u : 8u;
            uint64_t al      = (uint64_t)ins->ops[2].u.imm;
            if (al < min_al) al = min_al;
            uint64_t out_off = (uint64_t)ins->aux_id;
            enc_li(ctx, SP_G1, al - 1u);
            emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u, s, SP_G1));
            emit32(ctx, sp_f3_r(2u, SP_G2, 0x05u, SP_G2, SP_G1));
            if (is_64) {
                if (al > 16u) {
                    enc_li(ctx, SP_G1, al);
                    emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u, SP_G2, SP_G1));
                }
                emit32(ctx, sp_f3_r(2u, SP_SP, 0x04u, SP_SP, SP_G2));
                if (sparc_fits_simm13((int64_t)out_off)) {
                    emit32(ctx, sp_f3_i(2u, d, 0x00u, SP_SP, (int32_t)out_off));
                } else {
                    enc_li(ctx, SP_G1, out_off);
                    emit32(ctx, sp_f3_r(2u, d, 0x00u, SP_SP, SP_G1));
                }
                if (al > 16u) {
                    enc_li(ctx, SP_G1, al - 1u);
                    emit32(ctx, sp_f3_r(2u, d, 0x00u, d, SP_G1));
                    emit32(ctx, sp_f3_r(2u, d, 0x05u, d, SP_G1));
                }
            } else {
                if (al > 8u) {
                    emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u, SP_G2, SP_G1));
                    emit32(ctx, sp_f3_i(2u, SP_G2, 0x05u, SP_G2, 7));
                }
                emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_SP, SP_G2));
                emit32(ctx, sp_f3_i(2u, SP_SP, 0x05u, SP_G3, 7));
                if (sparc_fits_simm13((int64_t)out_off)) {
                    emit32(ctx, sp_f3_i(2u, SP_G3, 0x00u, SP_SP, (int32_t)out_off));
                } else {
                    enc_li(ctx, SP_G3, out_off);
                    emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_SP, SP_G3));
                }
                if (al > 8u) {
                    emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G3, SP_G1));
                    emit32(ctx, sp_f3_r(2u, d, 0x05u, SP_G3, SP_G1));
                } else {
                    emit32(ctx, sp_mov_r(SP_G3, d));
                }
            }
            return true;
        }

        case MI_VA_START: {
            uint32_t ap     = gp_num(ins->ops[0].u.preg);
            int64_t  va_off = ins->ops[1].u.imm;
            if (sparc_fits_simm13(va_off)) {
                emit32(ctx, sp_f3_i(2u, SP_G2, 0x00u, SP_FP, (int32_t)va_off));
            } else {
                enc_li(ctx, SP_G1, (uint64_t)va_off);
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u, SP_FP, SP_G1));
            }
            emit32(ctx, sp_f3_i(3u, SP_G2, is_64 ? 0x0Eu : 0x04u, ap, 0));
            return true;
        }

        case MI_T2_TRAP:
            emit32(ctx, is_64 ? SP_TA5 : SP_UNIMP_0);
            return true;

        default:
            return false;
    }
}

/* ---- Block Encoder with Indexed-Mem Fusion & Delay-Slot Filling ---- */

static void enc_idx_mem(SparcEncCtx *ctx, const MInst *add, const MInst *mem) {
    uint32_t b1 = gp_num(add->ops[1].u.preg);
    uint32_t b2 = gp_num(add->ops[2].u.preg);
    if (mem->op == MI_T2_LD) {
        emit32(ctx, sp_f3_r(3u, gp_num(mem->ops[0].u.preg),
                            sp_ld_op3(mem->width, mem->is_signed, ctx->is_64), b1, b2));
    } else if (mem->op == MI_T2_ST) {
        emit32(ctx, sp_f3_r(3u, gp_num(mem->ops[0].u.preg), sp_st_op3(mem->width), b1, b2));
    } else if (mem->op == MI_T2_VLD) {
        bool is_d = (mem->width == 8u);
        emit32(ctx, sp_f3_r(3u, fp_enc(mem->ops[0].u.preg, is_d, true),
                            is_d ? 0x23u : 0x20u, b1, b2));
    } else {
        bool is_d = (mem->width == 8u);
        emit32(ctx, sp_f3_r(3u, fp_enc(mem->ops[0].u.preg, is_d, true),
                            is_d ? 0x27u : 0x24u, b1, b2));
    }
}

static bool encode_blocks_opt(SparcEncCtx *ctx, const MFunc *mf,
                              const uint32_t *blk_redir, const bool *blk_skip,
                              const uint32_t *next_live, uint64_t *blk_off,
                              int32_t *ds_idx, uint8_t *ds_consumed,
                              uint8_t *idx_mem_src, uint8_t *idx_mem_dst) {
    uint32_t nb    = mf->blocks.len;
    bool     is_64 = ctx->is_64;
    bool     ok    = true;

    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        blk_off[b] = cur_pos(ctx);

        const MBlock *mb = &mf->blocks.data[b];
        uint32_t n = mb->insts.len;
        if (n == 0u) continue;
        uint32_t nl = next_live[b];

        sparc_plan_block_opt(mb, is_64, is_64 && ctx->need_branch_relax,
                             blk_redir, nl, ds_idx, ds_consumed, idx_mem_src, idx_mem_dst);

        for (uint32_t j = 0u; j < n && ok; ++j) {
            if (ds_consumed[j] || idx_mem_src[j]) continue;
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                redir_blk(ctx, ins->ops[0].u.block_id) == nl) {
                continue;
            }
            if (idx_mem_dst[j]) {
                enc_idx_mem(ctx, &mb->insts.data[j - 1u], ins);
                continue;
            }
            if (ds_idx[j] >= 0) {
                const MInst *ds = &mb->insts.data[(uint32_t)ds_idx[j]];
                uint32_t cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
                switch ((unsigned)ins->op) {
                    case MI_T2_B:
                        enc_br22_block(ctx, sp_ba(0),
                                       redir_blk(ctx, ins->ops[0].u.block_id), false);
                        break;
                    case MI_T2_BC:
                        emit32(ctx, sp_cmp_r(gp_num(ins->ops[0].u.preg),
                                             gp_num(ins->ops[1].u.preg)));
                        enc_bpcc_block(ctx, sp_icond(ins->ops[2].u.cond), cc,
                                       redir_blk(ctx, ins->ops[3].u.block_id), false);
                        break;
                    case MI_T2_BCI:
                        emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg),
                                             (int32_t)sparc_imm_for_mode(ins->ops[1].u.imm, is_64)));
                        enc_bpcc_block(ctx, sp_icond(ins->ops[2].u.cond), cc,
                                       redir_blk(ctx, ins->ops[3].u.block_id), false);
                        break;
                    case MI_T2_FBC: {
                        bool is_d = (ins->width == 8u);
                        emit32(ctx, sp_fcmp(is_d, fp_enc(ins->ops[0].u.preg, is_d, is_64),
                                            fp_enc(ins->ops[1].u.preg, is_d, is_64)));
                        enc_fb_block(ctx, sp_fcond(ins->ops[2].u.cond, ins->aux_id),
                                     redir_blk(ctx, ins->ops[3].u.block_id), false);
                        break;
                    }
                    case MI_T2_BR_Z:
                    case MI_T2_BR_NZ:
                        emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg), 0));
                        enc_bpcc_block(ctx,
                                       (ins->op == MI_T2_BR_NZ) ? SP_ICOND_NE : SP_ICOND_E, cc,
                                       redir_blk(ctx, ins->ops[1].u.block_id), false);
                        break;
                    case MI_T2_CALL: {
                        uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj,
                                                               ins->ops[0].u.sym.name, false);
                        uint64_t p   = cur_pos(ctx);
                        emit32(ctx, 0x40000000u);
                        pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p, sym, R_SPARC_WDISP30, 0);
                        break;
                    }
                    case MI_T2_CALL_IND:
                        emit32(ctx, sp_f3_r(2u, SP_O7, 0x38u, gp_num(ins->ops[0].u.preg), SP_G0));
                        break;
                    default:
                        break;
                }
                ok = encode_inst(ctx, mf, ds);
                continue;
            }
            ok = encode_inst(ctx, mf, ins);
        }
    }

    return ok;
}

/* ---- Emitter Vtable ---- */

static bool sparc_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    SparcEncCtx *ctx = (SparcEncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;
    bool is_64 = ctx->is_64;

    ctx->cur_sec           = pir_obj_begin_func_section(obj, fn, false, 4u);
    ctx->cur_fn_idx        = mf->fn_index;
    ctx->need_branch_relax = is_64 && (sparc64_estimate_words(mf) > 200000u);
    pir_obj_fixup_clear(&ctx->fixups);
    pir_obj_const_pool_clear(&ctx->pool);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir = blk_redir;

    uint64_t      fn_start = cur_pos(ctx);
    PirObjSecSnap snap     = pir_obj_snap_take(obj, ctx->cur_sec);

    uint32_t fn_sym = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec,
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
    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)malloc((size_t)ctx->jt_count * sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();

    /* Hoist delay-slot / indexed-mem scratch arrays to function scope (1 alloc per function). */
    uint32_t max_n = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        if (mf->blocks.data[b].insts.len > max_n) max_n = mf->blocks.data[b].insts.len;
    }
    int32_t *ds_idx      = max_n ? (int32_t *)malloc((size_t)max_n * sizeof(int32_t)) : NULL;
    uint8_t *ds_consumed = max_n ? (uint8_t *)malloc((size_t)max_n * sizeof(uint8_t)) : NULL;
    uint8_t *idx_mem_src = max_n ? (uint8_t *)malloc((size_t)max_n * sizeof(uint8_t)) : NULL;
    uint8_t *idx_mem_dst = max_n ? (uint8_t *)malloc((size_t)max_n * sizeof(uint8_t)) : NULL;
    if (max_n && (!ds_idx || !ds_consumed || !idx_mem_src || !idx_mem_dst)) abort();

    int  max_attempts = is_64 ? 2 : 1;
    bool ok = true;
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        if (attempt > 0) {
            pir_obj_snap_restore(obj, &snap);
            pir_obj_const_pool_clear(&ctx->pool);
            ctx->need_branch_relax = true;
        }
        for (uint32_t j = 0u; j < ctx->jt_count; ++j) ctx->jt_syms[j] = UINT32_MAX;
        pir_obj_fixup_clear(&ctx->fixups);

        ok = encode_blocks_opt(ctx, mf, blk_redir, blk_skip, next_live, blk_off,
                               ds_idx, ds_consumed, idx_mem_src, idx_mem_dst);

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
            const PirObjFixup *fx = &ctx->fixups.data[fi];
            uint64_t dst = blk_off[fx->target];
            if (fx->kind == SP_FIX_BR22) {
                int64_t dw = ((int64_t)dst - (int64_t)fx->pos) / 4;
                if (dw < -2097152 || dw > 2097151) { ok = false; break; }
                patch_disp22(ctx, fx->pos, dst);
            } else if (fx->kind == SP_FIX_BP19) {
                int64_t dw = ((int64_t)dst - (int64_t)fx->pos) / 4;
                if (dw < -262144 || dw > 262143) {
                    if (!ctx->need_branch_relax && attempt == 0) { need_retry = true; break; }
                    ok = false;
                    break;
                }
                patch_disp19(ctx, fx->pos, dst);
            } else if (fx->kind == SP_FIX_JT_ABS) {
                int64_t add = (int64_t)(dst - fn_start);
                pir_obj_add_reloc(obj, fx->sec_idx, fx->pos, jt_base_sym,
                                  is_64 ? PIR_REL_ABS64 : PIR_REL_ABS32, add);
            }
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(obj, fn_sym, cur_pos(ctx) - fn_start);

    free(ds_idx);
    free(ds_consumed);
    free(idx_mem_src);
    free(idx_mem_dst);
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

static bool sparc_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    SparcEncCtx *ctx = (SparcEncCtx *)em->ctx;
    pir_obj_fixup_free(&ctx->fixups);
    pir_obj_const_pool_free(&ctx->pool);
    return pir_obj_std_emit_footer(em, mod, target);
}

static void sparc_obj_emitter_init(PirCodeEmitter *em, PirObj *obj,
                                   const PirTargetSpec *target, bool is_64) {
    SparcEncCtx *ctx = (SparcEncCtx *)calloc(1u, sizeof(SparcEncCtx));
    if (!ctx) abort();
    ctx->is_64 = is_64;
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, sparc_obj_emit_function);
    em->emit_module_footer = sparc_obj_emit_footer;
}

void pir_sparc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    sparc_obj_emitter_init(em, obj, target, false);
}

void pir_sparc64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    sparc_obj_emitter_init(em, obj, target, true);
}
