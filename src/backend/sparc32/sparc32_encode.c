/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 32-bit Big-Endian (SPARCv8) Direct ELF32 Machine-Code Encoder.
 *
 * Targets: sparc-unknown-elf, sparcv8-unknown-elf, sparc-unknown-linux-gnu.
 *
 * Register discipline:
 *   - %g0 = hardwired zero.
 *   - %g1, %g2, %g3, %g4 = dedicated assembly temporaries NEVER allocated by regalloc.
 *   - %g7 = ELF thread pointer (TLS base on Linux/Unix).
 *   - %o0..%o5 = caller-saved allocatable; %o6 = %sp; %o7 = call link.
 *   - %l0..%l4, %i0..%i5 = window-saved allocatable; %l5..%l7 = window-saved regalloc scratches.
 *   - %i6 = %fp; %i7 = return link.
 *   - %f0,%f2..%f24 = caller-saved FP pairs; %f26,%f28,%f30 = FP regalloc scratches.
 *   - [%fp - 8] = dedicated 8-byte aligned GP<->FP transfer scratch slot.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard SPARCv8 ELF32 relocation types (SHT_RELA) */
#define R_SPARC_WDISP30      7u
#define R_SPARC_HI22         9u
#define R_SPARC_LO10         12u
#define R_SPARC_TLS_LE_HIX22 72u
#define R_SPARC_TLS_LE_LOX10 73u

/* SPARCv8 GP register indices */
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

/* SPARCv8 integer branch condition codes (Bicc cond field) */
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

/* SPARCv8 FP branch condition codes (FBfcc cond field) */
#define SP_FCOND_N   0u
#define SP_FCOND_NE  1u
#define SP_FCOND_LG  2u
#define SP_FCOND_UL  3u
#define SP_FCOND_L   4u
#define SP_FCOND_UG  5u
#define SP_FCOND_G   6u
#define SP_FCOND_U   7u
#define SP_FCOND_A   8u
#define SP_FCOND_E   9u
#define SP_FCOND_UE  10u
#define SP_FCOND_GE  11u
#define SP_FCOND_UGE 12u
#define SP_FCOND_LE  13u
#define SP_FCOND_ULE 14u
#define SP_FCOND_O   15u

/* Fixed SPARCv8 instruction encodings */
#define SP_NOP          0x01000000u /* sethi 0, %g0 */
#define SP_STBAR        0x8143C000u /* stbar (rd %asr15, %g0) */
#define SP_RET          0x81C7E008u /* jmpl %i7 + 8, %g0 */
#define SP_RET_SRET     0x81C7E00Cu /* jmpl %i7 + 12, %g0 (sret skip unimp) */
#define SP_RESTORE_NONE 0x81E80000u /* restore %g0, %g0, %g0 */
#define SP_UNIMP_0      0x00000000u /* unimp 0 */

typedef enum {
    SP32_FIX_BR22 = 0,
    SP32_FIX_JT_ABS32,
} Sp32FixKind;

typedef struct {
    Sp32FixKind kind;
    uint32_t    sec_idx;
    uint64_t    pos;
    uint32_t    target_b;
} Sp32Fixup;

typedef struct {
    uint64_t bits;
    uint8_t  width;
    uint32_t sym_idx;
} Sp32PoolEntry;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    Sp32Fixup           *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    Sp32PoolEntry       *pool;
    uint32_t             pool_len;
    uint32_t             pool_cap;
} Sparc32EncCtx;

void pir_sparc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

static uint32_t gp_num(MPReg r) { return (uint32_t)r & 31u; }

static uint32_t fp_num(MPReg r) {
    return (r >= 32u) ? ((uint32_t)(r - 32u) & 31u) : ((uint32_t)r & 31u);
}

static uint32_t fp_lo_num(MPReg r) {
    /* Odd register %f(2k+1) of double pair %f(2k):%f(2k+1). */
    return (fp_num(r) + 1u) & 31u;
}

static uint32_t redir_blk(const Sparc32EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const Sparc32EncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit32(Sparc32EncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32_be(ctx->obj, ctx->cur_sec, w);
}

static bool fits_simm13(int64_t v) { return v >= -4096 && v <= 4095; }

static void add_fixup(Sparc32EncCtx *ctx, Sp32FixKind k, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Sp32Fixup *nf = (Sp32Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Sp32Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Sp32Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->target_b = target_b;
}

static uint32_t pool_get_sym(Sparc32EncCtx *ctx, uint64_t bits, uint8_t width) {
    for (uint32_t i = 0u; i < ctx->pool_len; ++i) {
        if (ctx->pool[i].bits == bits && ctx->pool[i].width == width) {
            return ctx->pool[i].sym_idx;
        }
    }
    if (ctx->pool_len == ctx->pool_cap) {
        uint32_t nc = ctx->pool_cap ? ctx->pool_cap * 2u : 16u;
        Sp32PoolEntry *np = (Sp32PoolEntry *)realloc(ctx->pool, (size_t)nc * sizeof(Sp32PoolEntry));
        if (!np) abort();
        ctx->pool     = np;
        ctx->pool_cap = nc;
    }
    uint32_t cid    = ctx->pool_len;
    uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
    pir_obj_sec_align(ctx->obj, ro_sec, 8u);
    uint64_t off = ctx->obj->secs[ro_sec].len;
    if (width == 8u) {
        pir_obj_emit_u64_be(ctx->obj, ro_sec, bits);
    } else {
        pir_obj_emit_u32_be(ctx->obj, ro_sec, (uint32_t)(bits & 0xFFFFFFFFu));
    }
    char sym_name[64];
    snprintf(sym_name, sizeof(sym_name), ".Lfc_%u_%u", ctx->cur_fn_idx, cid);
    uint32_t sym = pir_obj_define_sym(ctx->obj, sym_name, true, ro_sec, off,
                                      (uint64_t)width, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
    Sp32PoolEntry *e = &ctx->pool[ctx->pool_len++];
    e->bits    = bits;
    e->width   = width;
    e->sym_idx = sym;
    return sym;
}

/* ---- Core SPARCv8 32-bit Big-Endian Instruction Encoders ---- */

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

static uint32_t sp_f3_r(uint32_t op, uint32_t rd, uint32_t op3, uint32_t rs1, uint32_t rs2) {
    return ((op & 3u) << 30u) | ((rd & 31u) << 25u) | ((op3 & 63u) << 19u)
         | ((rs1 & 31u) << 14u) | (rs2 & 31u);
}

static uint32_t sp_f3_i(uint32_t op, uint32_t rd, uint32_t op3, uint32_t rs1, int32_t simm13) {
    return ((op & 3u) << 30u) | ((rd & 31u) << 25u) | ((op3 & 63u) << 19u)
         | ((rs1 & 31u) << 14u) | (1u << 13u) | ((uint32_t)simm13 & 0x1FFFu);
}

static uint32_t sp_shift_r(uint32_t rd, uint32_t op3, uint32_t rs1, uint32_t rs2) {
    return sp_f3_r(2u, rd, op3, rs1, rs2);
}

static uint32_t sp_shift_i(uint32_t rd, uint32_t op3, uint32_t rs1, uint32_t shcnt) {
    return (2u << 30u) | ((rd & 31u) << 25u) | ((op3 & 63u) << 19u)
         | ((rs1 & 31u) << 14u) | (1u << 13u) | (shcnt & 31u);
}

static uint32_t sp_fpop1(uint32_t rd, uint32_t rs1, uint32_t opf, uint32_t rs2) {
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x34u << 19u)
         | ((rs1 & 31u) << 14u) | ((opf & 0x1FFu) << 5u) | (rs2 & 31u);
}

static uint32_t sp_fcmp(bool is_double, uint32_t rs1, uint32_t rs2) {
    /* fcmp{s,d} rs1, rs2: op=2, rd=0, op3=0x35, opf=0x51(s)/0x52(d) */
    uint32_t opf = is_double ? 0x52u : 0x51u;
    return (2u << 30u) | (0x35u << 19u)
         | ((rs1 & 31u) << 14u) | (opf << 5u) | (rs2 & 31u);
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

static uint32_t sp_fp_pred_cond(uint32_t pred) {
    /* Exact SPARCv8 FP branch predicates for PIR_OP_FCMP_OEQ..PIR_OP_FCMP_UGE (0..11):
     * 0:OEQ(fbe) 1:ONE(fblg) 2:OLT(fbl) 3:OLE(fble) 4:OGT(fbg) 5:OGE(fbge)
     * 6:UEQ(fbue) 7:UNE(fbne) 8:ULT(fbul) 9:ULE(fbule) 10:UGT(fbug) 11:UGE(fbuge) */
    static const uint8_t FCOND[12] = {
        SP_FCOND_E,  SP_FCOND_LG, SP_FCOND_L,  SP_FCOND_LE,  SP_FCOND_G,  SP_FCOND_GE,
        SP_FCOND_UE, SP_FCOND_NE, SP_FCOND_UL, SP_FCOND_ULE, SP_FCOND_UG, SP_FCOND_UGE
    };
    return (pred < 12u) ? (uint32_t)FCOND[pred] : SP_FCOND_E;
}

/* ---- Local Branch Patching Helpers (Big-Endian) ---- */

static uint32_t read_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u)
         | ((uint32_t)p[2] << 8u)  | (uint32_t)p[3];
}

static void patch_disp22(Sparc32EncCtx *ctx, uint64_t br_pos, uint64_t target_pos) {
    int64_t dw = ((int64_t)target_pos - (int64_t)br_pos) / 4;
    uint32_t orig = read_u32_be(ctx->obj->secs[ctx->cur_sec].data + br_pos);
    uint32_t patched = (orig & ~0x3FFFFFu) | ((uint32_t)(int32_t)dw & 0x3FFFFFu);
    pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, br_pos, patched);
}

/* ---- Compound Emit Helpers ---- */

static void enc_li32(Sparc32EncCtx *ctx, uint32_t rd, uint32_t val) {
    int32_t sv = (int32_t)val;
    if (sv >= -4096 && sv <= 4095) {
        emit32(ctx, sp_mov_i(sv, rd));
    } else {
        uint32_t hi = val >> 10u;
        uint32_t lo = val & 0x3FFu;
        emit32(ctx, sp_sethi(hi, rd));
        if (lo != 0u) {
            emit32(ctx, sp_f3_i(2u, rd, 0x02u /* or */, rd, (int32_t)lo));
        }
    }
}

static void enc_sym_addr(Sparc32EncCtx *ctx, uint32_t rd, uint32_t sym, int64_t off) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, sp_sethi(0u, rd));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_SPARC_HI22, off);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, sp_f3_i(2u, rd, 0x02u /* or */, rd, 0));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_SPARC_LO10, off);
}

static uint32_t enc_addr_g1(Sparc32EncCtx *ctx, uint32_t base, int64_t disp, int64_t *out_imm) {
    if (fits_simm13(disp)) {
        *out_imm = disp;
        return base;
    }
    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u /* add */, base, SP_G1));
    *out_imm = 0;
    return SP_G1;
}

static void enc_br22_block(Sparc32EncCtx *ctx, uint32_t br_word, uint32_t tgt_blk, bool emit_nop) {
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, br_word);
    add_fixup(ctx, SP32_FIX_BR22, ctx->cur_sec, pos, tgt_blk);
    if (emit_nop) emit32(ctx, SP_NOP);
}

/* ---- Instruction Encoder ---- */

static bool encode_inst(Sparc32EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI:
            enc_li32(ctx, gp_num(ins->ops[0].u.preg), (uint32_t)ins->ops[1].u.imm);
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
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            if (ins->ops[1].u.sym.is_tls && pir_os_is_elf_unix(target->os)) {
                if (!ctx->obj->syms[sym].is_defined) {
                    ctx->obj->syms[sym].type = PIR_SYM_TLS;
                }
                uint64_t p0 = cur_pos(ctx);
                emit32(ctx, sp_sethi(0u, d));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_SPARC_TLS_LE_HIX22, 0);
                uint64_t p1 = cur_pos(ctx);
                emit32(ctx, sp_f3_i(2u, d, 0x03u /* xor */, d, 0));
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_SPARC_TLS_LE_LOX10, 0);
                emit32(ctx, sp_f3_r(2u, d, 0x00u /* add */, SP_G7, d));
                if (off != 0) {
                    if (fits_simm13(off)) {
                        emit32(ctx, sp_f3_i(2u, d, 0x00u, d, (int32_t)off));
                    } else {
                        uint32_t tmp = (d == SP_G1) ? SP_G2 : SP_G1;
                        enc_li32(ctx, tmp, (uint32_t)(int32_t)off);
                        emit32(ctx, sp_f3_r(2u, d, 0x00u, d, tmp));
                    }
                }
            } else {
                enc_sym_addr(ctx, d, sym, off);
            }
            return true;
        }

        case MI_T2_LD: {
            uint32_t d    = gp_num(ins->ops[0].u.preg);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width == 2u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + 1)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                uint32_t hi_op3 = ins->is_signed ? 0x09u /* ldsb */ : 0x01u /* ldub */;
                emit32(ctx, sp_f3_i(3u, SP_G2, hi_op3, br, (int32_t)imm));
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x01u /* ldub */, br, (int32_t)(imm + 1)));
                emit32(ctx, sp_shift_i(SP_G2, 0x25u /* sll */, SP_G2, 8u));
                emit32(ctx, sp_f3_r(2u, d, 0x02u /* or */, SP_G2, SP_G3));
            } else if (unaligned && ins->width == 4u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + 3)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x01u /* ldub */, br, (int32_t)imm));
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x01u /* ldub */, br, (int32_t)(imm + 1)));
                emit32(ctx, sp_shift_i(SP_G2, 0x25u, SP_G2, 8u));
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x02u, SP_G2, SP_G3));
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x01u /* ldub */, br, (int32_t)(imm + 2)));
                emit32(ctx, sp_shift_i(SP_G2, 0x25u, SP_G2, 8u));
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x02u, SP_G2, SP_G3));
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x01u /* ldub */, br, (int32_t)(imm + 3)));
                emit32(ctx, sp_shift_i(SP_G2, 0x25u, SP_G2, 8u));
                emit32(ctx, sp_f3_r(2u, d, 0x02u, SP_G2, SP_G3));
            } else {
                uint32_t op3 = (ins->width == 1u) ? (ins->is_signed ? 0x09u : 0x01u)
                             : (ins->width == 2u) ? (ins->is_signed ? 0x0Au : 0x02u)
                                                  : 0x00u; /* ld */
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, d, op3, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_ST: {
            MPReg    sreg = ins->ops[0].u.preg;
            uint32_t s    = gp_num(sreg);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned && ins->width == 2u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + 1)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                if (sreg == SPARC_G0) {
                    emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u /* stb */, br, (int32_t)imm));
                    emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u /* stb */, br, (int32_t)(imm + 1)));
                } else {
                    emit32(ctx, sp_shift_i(SP_G2, 0x26u /* srl */, s, 8u));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u /* stb */, br, (int32_t)imm));
                    emit32(ctx, sp_f3_i(3u, s, 0x05u /* stb */, br, (int32_t)(imm + 1)));
                }
            } else if (unaligned && ins->width == 4u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + 3)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                if (sreg == SPARC_G0) {
                    for (int64_t k = 0; k < 4; ++k) {
                        emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u /* stb */, br, (int32_t)(imm + k)));
                    }
                } else {
                    emit32(ctx, sp_shift_i(SP_G2, 0x26u, s, 24u));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u, br, (int32_t)imm));
                    emit32(ctx, sp_shift_i(SP_G2, 0x26u, s, 16u));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u, br, (int32_t)(imm + 1)));
                    emit32(ctx, sp_shift_i(SP_G2, 0x26u, s, 8u));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u, br, (int32_t)(imm + 2)));
                    emit32(ctx, sp_f3_i(3u, s, 0x05u, br, (int32_t)(imm + 3)));
                }
            } else {
                uint32_t op3 = (ins->width == 1u) ? 0x05u /* stb */
                             : (ins->width == 2u) ? 0x06u /* sth */
                                                  : 0x04u; /* st */
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, s, op3, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_VLD: {
            MPReg    dr   = ins->ops[0].u.preg;
            uint32_t d    = fp_num(dr);
            uint32_t d_lo = fp_lo_num(dr);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x01u /* ldub */, br, (int32_t)(imm + (int64_t)k)));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u /* stb */, SP_FP, -(int32_t)(8u - k)));
                }
                emit32(ctx, sp_f3_i(3u, d, 0x20u /* ld fp */, SP_FP, -8));
                if (ins->width == 8u) {
                    emit32(ctx, sp_f3_i(3u, d_lo, 0x20u /* ld fp */, SP_FP, -4));
                }
            } else if (ins->width == 8u) {
                /* Always use two 32-bit FP loads so 4-byte-aligned f64 never faults. */
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + 4)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                emit32(ctx, sp_f3_i(3u, d, 0x20u, br, (int32_t)imm));
                emit32(ctx, sp_f3_i(3u, d_lo, 0x20u, br, (int32_t)(imm + 4)));
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, d, 0x20u, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_VST: {
            MPReg    sr   = ins->ops[0].u.preg;
            uint32_t s    = fp_num(sr);
            uint32_t s_lo = fp_lo_num(sr);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < 4u);
            if (unaligned) {
                emit32(ctx, sp_f3_i(3u, s, 0x24u /* st fp */, SP_FP, -8));
                if (ins->width == 8u) {
                    emit32(ctx, sp_f3_i(3u, s_lo, 0x24u /* st fp */, SP_FP, -4));
                }
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x01u /* ldub */, SP_FP, -(int32_t)(8u - k)));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u /* stb */, br, (int32_t)(imm + (int64_t)k)));
                }
            } else if (ins->width == 8u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + 4)) {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                emit32(ctx, sp_f3_i(3u, s, 0x24u, br, (int32_t)imm));
                emit32(ctx, sp_f3_i(3u, s_lo, 0x24u, br, (int32_t)(imm + 4)));
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, s, 0x24u, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_PUSH: {
            int64_t delta = ins->ops[0].u.imm;
            if (fits_simm13(delta)) {
                emit32(ctx, sp_f3_i(2u, SP_SP, 0x3Cu /* save */, SP_SP, (int32_t)delta));
            } else {
                enc_li32(ctx, SP_G1, (uint32_t)(int32_t)delta);
                emit32(ctx, sp_f3_r(2u, SP_SP, 0x3Cu /* save */, SP_SP, SP_G1));
            }
            return true;
        }

        case MI_T2_ADJ_SP: {
            uint32_t d        = gp_num(ins->ops[0].u.preg);
            uint32_t s        = gp_num(ins->ops[1].u.preg);
            uint32_t al       = (uint32_t)ins->ops[2].u.imm;
            uint32_t out_area = ins->aux_id;
            if (al < 8u) al = 8u;
            enc_li32(ctx, SP_G1, al - 1u);
            emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u /* add */, s, SP_G1));
            emit32(ctx, sp_f3_r(2u, SP_G2, 0x05u /* andn */, SP_G2, SP_G1));
            if (al > 16u) {
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u /* add */, SP_G2, SP_G1));
                emit32(ctx, sp_f3_i(2u, SP_G2, 0x05u /* andn */, SP_G2, 7));
            }
            emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u /* sub */, SP_SP, SP_G2));
            emit32(ctx, sp_f3_i(2u, SP_SP, 0x05u /* andn */, SP_G3, 7));
            if (fits_simm13((int64_t)out_area)) {
                emit32(ctx, sp_f3_i(2u, SP_G3, 0x00u /* add */, SP_SP, (int32_t)out_area));
            } else {
                enc_li32(ctx, SP_G3, out_area);
                emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u /* add */, SP_SP, SP_G3));
            }
            if (al > 8u) {
                emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u /* add */, SP_G3, SP_G1));
                emit32(ctx, sp_f3_r(2u, d, 0x05u /* andn */, SP_G3, SP_G1));
            } else {
                emit32(ctx, sp_mov_r(SP_G3, d));
            }
            return true;
        }

        case MI_VA_START: {
            uint32_t ap     = gp_num(ins->ops[0].u.preg);
            int64_t  va_off = ins->ops[1].u.imm;
            if (fits_simm13(va_off)) {
                emit32(ctx, sp_f3_i(2u, SP_G1, 0x00u /* add */, SP_FP, (int32_t)va_off));
            } else {
                enc_li32(ctx, SP_G1, (uint32_t)(int32_t)va_off);
                emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u /* add */, SP_FP, SP_G1));
            }
            emit32(ctx, sp_f3_i(3u, SP_G1, 0x04u /* st */, ap, 0));
            return true;
        }

        case MI_T2_ADD:
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            uint32_t op3 = (ins->op == MI_T2_ADD) ? 0x00u
                         : (ins->op == MI_T2_AND) ? 0x01u
                         : (ins->op == MI_T2_OR)  ? 0x02u : 0x03u;
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[0].u.preg), op3,
                                gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg)));
            return true;
        }

        case MI_T2_ADDI: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t s   = gp_num(ins->ops[1].u.preg);
            int64_t  imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (imm == 0) {
                if (d != s) emit32(ctx, sp_mov_r(s, d));
            } else if (fits_simm13(imm)) {
                emit32(ctx, sp_f3_i(2u, d, 0x00u, s, (int32_t)imm));
            } else {
                enc_li32(ctx, SP_G1, (uint32_t)(int32_t)imm);
                emit32(ctx, sp_f3_r(2u, d, 0x00u, s, SP_G1));
            }
            return true;
        }

        case MI_T2_SUB: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t l = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    emit32(ctx, sp_f3_i(2u, d, 0x04u, l, (int32_t)imm));
                } else {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)imm);
                    emit32(ctx, sp_f3_r(2u, d, 0x04u, l, SP_G1));
                }
            } else {
                emit32(ctx, sp_f3_r(2u, d, 0x04u, l, gp_num(ins->ops[2].u.preg)));
            }
            return true;
        }

        case MI_T2_NEG:
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[0].u.preg), 0x04u,
                                SP_G0, gp_num(ins->ops[1].u.preg)));
            return true;

        case MI_T2_MUL: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t l = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    emit32(ctx, sp_f3_i(2u, d, 0x0Bu /* smul */, l, (int32_t)imm));
                } else {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)imm);
                    emit32(ctx, sp_f3_r(2u, d, 0x0Bu /* smul */, l, SP_G1));
                }
            } else {
                emit32(ctx, sp_f3_r(2u, d, 0x0Bu /* smul */, l, gp_num(ins->ops[2].u.preg)));
            }
            return true;
        }

        case MI_T2_MUL_WIDE: {
            uint32_t dlo = gp_num(ins->ops[0].u.preg);
            uint32_t dhi = gp_num(ins->ops[1].u.preg);
            uint32_t l   = gp_num(ins->ops[2].u.preg);
            uint32_t r   = gp_num(ins->ops[3].u.preg);
            uint32_t op3 = ins->is_signed ? 0x0Bu /* smul */ : 0x0Au /* umul */;
            emit32(ctx, sp_f3_r(2u, dlo, op3, l, r));
            emit32(ctx, sp_f3_r(2u, dhi, 0x28u /* rd %y */, SP_G0, SP_G0));
            return true;
        }

        case MI_T2_DIV: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t l = gp_num(ins->ops[1].u.preg);
            uint32_t r = gp_num(ins->ops[2].u.preg);
            if (ins->is_signed) {
                emit32(ctx, sp_shift_i(SP_G1, 0x27u /* sra */, l, 31u));
                emit32(ctx, sp_f3_r(2u, SP_G0, 0x30u /* wr %y */, SP_G0, SP_G1));
                emit32(ctx, SP_NOP);
                emit32(ctx, SP_NOP);
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_r(2u, d, 0x0Fu /* sdiv */, l, r));
            } else {
                emit32(ctx, sp_f3_r(2u, SP_G0, 0x30u /* wr %y */, SP_G0, SP_G0));
                emit32(ctx, SP_NOP);
                emit32(ctx, SP_NOP);
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_f3_r(2u, d, 0x0Eu /* udiv */, l, r));
            }
            return true;
        }

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            uint32_t op3 = (ins->op == MI_T2_ANDI) ? 0x01u
                         : (ins->op == MI_T2_ORI)  ? 0x02u : 0x03u;
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t s   = gp_num(ins->ops[1].u.preg);
            int64_t  imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (fits_simm13(imm)) {
                emit32(ctx, sp_f3_i(2u, d, op3, s, (int32_t)imm));
            } else {
                enc_li32(ctx, SP_G1, (uint32_t)(int32_t)imm);
                emit32(ctx, sp_f3_r(2u, d, op3, s, SP_G1));
            }
            return true;
        }

        case MI_T2_SHLI:
            emit32(ctx, sp_shift_i(gp_num(ins->ops[0].u.preg), 0x25u,
                                   gp_num(ins->ops[1].u.preg), (uint32_t)ins->ops[2].u.imm & 31u));
            return true;

        case MI_T2_LSRI:
            emit32(ctx, sp_shift_i(gp_num(ins->ops[0].u.preg), 0x26u,
                                   gp_num(ins->ops[1].u.preg), (uint32_t)ins->ops[2].u.imm & 31u));
            return true;

        case MI_T2_ASRI:
            emit32(ctx, sp_shift_i(gp_num(ins->ops[0].u.preg), 0x27u,
                                   gp_num(ins->ops[1].u.preg), (uint32_t)ins->ops[2].u.imm & 31u));
            return true;

        case MI_T2_SHL:
            emit32(ctx, sp_shift_r(gp_num(ins->ops[0].u.preg), 0x25u,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg)));
            return true;

        case MI_T2_LSR:
            emit32(ctx, sp_shift_r(gp_num(ins->ops[0].u.preg), 0x26u,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg)));
            return true;

        case MI_T2_ASR:
            emit32(ctx, sp_shift_r(gp_num(ins->ops[0].u.preg), 0x27u,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg)));
            return true;

        case MI_T2_EXT: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            if (ins->width == 1u) {
                if (ins->is_signed) {
                    emit32(ctx, sp_shift_i(d, 0x25u /* sll */, s, 24u));
                    emit32(ctx, sp_shift_i(d, 0x27u /* sra */, d, 24u));
                } else {
                    emit32(ctx, sp_f3_i(2u, d, 0x01u /* and */, s, 255));
                }
            } else if (ins->width == 2u) {
                if (ins->is_signed) {
                    emit32(ctx, sp_shift_i(d, 0x25u /* sll */, s, 16u));
                    emit32(ctx, sp_shift_i(d, 0x27u /* sra */, d, 16u));
                } else {
                    emit32(ctx, sp_shift_i(d, 0x25u /* sll */, s, 16u));
                    emit32(ctx, sp_shift_i(d, 0x26u /* srl */, d, 16u));
                }
            } else if (d != s) {
                emit32(ctx, sp_mov_r(s, d));
            }
            return true;
        }

        case MI_T2_CMP_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t l = gp_num(ins->ops[1].u.preg);
            uint32_t r = gp_num(ins->ops[2].u.preg);
            uint32_t c = sp_icond(ins->ops[3].u.cond);
            emit32(ctx, sp_cmp_r(l, r));
            uint64_t br_pos = cur_pos(ctx);
            emit32(ctx, sp_bicc(c, 0));
            emit32(ctx, sp_mov_i(1, d)); /* delay slot */
            emit32(ctx, sp_mov_i(0, d)); /* skipped if taken */
            patch_disp22(ctx, br_pos, cur_pos(ctx));
            return true;
        }

        case MI_T2_CMPI_SET: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t l   = gp_num(ins->ops[1].u.preg);
            int64_t  imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            uint32_t c   = sp_icond(ins->ops[3].u.cond);
            if (fits_simm13(imm)) {
                emit32(ctx, sp_cmp_i(l, (int32_t)imm));
            } else {
                enc_li32(ctx, SP_G1, (uint32_t)(int32_t)imm);
                emit32(ctx, sp_cmp_r(l, SP_G1));
            }
            uint64_t br_pos = cur_pos(ctx);
            emit32(ctx, sp_bicc(c, 0));
            emit32(ctx, sp_mov_i(1, d)); /* delay slot */
            emit32(ctx, sp_mov_i(0, d)); /* skipped if taken */
            patch_disp22(ctx, br_pos, cur_pos(ctx));
            return true;
        }

        case MI_T2_SELECT: {
            uint32_t d    = gp_num(ins->ops[0].u.preg);
            uint32_t cond = gp_num(ins->ops[1].u.preg);
            uint32_t tv   = gp_num(ins->ops[2].u.preg);
            uint32_t fv   = gp_num(ins->ops[3].u.preg);
            if (tv == fv) {
                if (d != tv) emit32(ctx, sp_mov_r(tv, d));
                return true;
            }
            emit32(ctx, sp_cmp_i(cond, 0));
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
                emit32(ctx, sp_mov_r(tv, d)); /* delay slot */
                emit32(ctx, sp_mov_r(fv, d));
            }
            patch_disp22(ctx, br_pos, cur_pos(ctx));
            return true;
        }

        case MI_T2_CMP_SELECT: {
            MPReg    dr     = ins->ops[0].u.preg;
            uint32_t d      = gp_num(dr);
            uint32_t l      = gp_num(ins->ops[1].u.preg);
            MCond    cc     = (MCond)ins->aux_id;
            MCond    inv    = pir_asm_invert_cond(cc);
            uint32_t cc_enc = sp_icond(cc);
            uint32_t inv_enc = sp_icond(inv);
            bool     tv_imm = (ins->ops[3].kind == MOP_IMM);
            bool     fv_imm = (ins->ops[4].kind == MOP_IMM);
            int64_t  tv_v   = tv_imm ? (int64_t)(int32_t)(uint32_t)ins->ops[3].u.imm : 0;
            int64_t  fv_v   = fv_imm ? (int64_t)(int32_t)(uint32_t)ins->ops[4].u.imm : 0;
            MPReg    tv_r   = tv_imm ? MREG_NONE : ins->ops[3].u.preg;
            MPReg    fv_r   = fv_imm ? MREG_NONE : ins->ops[4].u.preg;

            if ((!tv_imm && !fv_imm && tv_r == fv_r) || (tv_imm && fv_imm && tv_v == fv_v)) {
                if (tv_imm) enc_li32(ctx, d, (uint32_t)(int32_t)tv_v);
                else if (dr != tv_r) emit32(ctx, sp_mov_r(gp_num(tv_r), d));
                return true;
            }

            if (ins->ops[2].kind == MOP_IMM) {
                int64_t cimm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
                if (fits_simm13(cimm)) {
                    emit32(ctx, sp_cmp_i(l, (int32_t)cimm));
                } else {
                    enc_li32(ctx, SP_G1, (uint32_t)(int32_t)cimm);
                    emit32(ctx, sp_cmp_r(l, SP_G1));
                }
            } else {
                emit32(ctx, sp_cmp_r(l, gp_num(ins->ops[2].u.preg)));
            }

            uint64_t br_pos = 0u;
            if (!tv_imm && dr == tv_r) {
                br_pos = cur_pos(ctx);
                emit32(ctx, sp_bicc(cc_enc, 0));
                emit32(ctx, SP_NOP);
                if (fv_imm) enc_li32(ctx, d, (uint32_t)(int32_t)fv_v);
                else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
            } else if (!fv_imm && dr == fv_r) {
                br_pos = cur_pos(ctx);
                emit32(ctx, sp_bicc(inv_enc, 0));
                emit32(ctx, SP_NOP);
                if (tv_imm) enc_li32(ctx, d, (uint32_t)(int32_t)tv_v);
                else        emit32(ctx, sp_mov_r(gp_num(tv_r), d));
            } else if (!tv_imm || fits_simm13(tv_v)) {
                br_pos = cur_pos(ctx);
                emit32(ctx, sp_bicc(cc_enc, 0));
                if (tv_imm) emit32(ctx, sp_mov_i((int32_t)tv_v, d));
                else        emit32(ctx, sp_mov_r(gp_num(tv_r), d));
                if (fv_imm) enc_li32(ctx, d, (uint32_t)(int32_t)fv_v);
                else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
            } else {
                if (fv_imm) enc_li32(ctx, d, (uint32_t)(int32_t)fv_v);
                else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
                br_pos = cur_pos(ctx);
                emit32(ctx, sp_bicc(inv_enc, 0));
                emit32(ctx, SP_NOP);
                enc_li32(ctx, d, (uint32_t)(int32_t)tv_v);
            }
            patch_disp22(ctx, br_pos, cur_pos(ctx));
            return true;
        }

        case MI_T2_FSELECT: {
            MPReg    dr   = ins->ops[0].u.preg;
            uint32_t cond = gp_num(ins->ops[1].u.preg);
            MPReg    tvr  = ins->ops[2].u.preg;
            MPReg    fvr  = ins->ops[3].u.preg;
            uint32_t d    = fp_num(dr);
            uint32_t d_lo = fp_lo_num(dr);
            uint32_t tv   = fp_num(tvr);
            uint32_t tv_lo = fp_lo_num(tvr);
            uint32_t fv   = fp_num(fvr);
            uint32_t fv_lo = fp_lo_num(fvr);
            if (tvr == fvr) {
                if (dr != tvr) {
                    emit32(ctx, sp_fpop1(d, 0u, 0x001u /* fmovs */, tv));
                    if (ins->width == 8u) {
                        emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, tv_lo));
                    }
                }
                return true;
            }
            emit32(ctx, sp_cmp_i(cond, 0));
            if (dr == tvr) {
                uint64_t br_done = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_fpop1(d, 0u, 0x001u, fv));
                if (ins->width == 8u) emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, fv_lo));
                patch_disp22(ctx, br_done, cur_pos(ctx));
            } else if (dr == fvr) {
                uint64_t br_done = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_E, 0));
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_fpop1(d, 0u, 0x001u, tv));
                if (ins->width == 8u) emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, tv_lo));
                patch_disp22(ctx, br_done, cur_pos(ctx));
            } else if (ins->width != 8u) {
                uint64_t br_done = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                emit32(ctx, sp_fpop1(d, 0u, 0x001u, tv)); /* delay slot */
                emit32(ctx, sp_fpop1(d, 0u, 0x001u, fv));
                patch_disp22(ctx, br_done, cur_pos(ctx));
            } else {
                uint64_t br_true = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
                emit32(ctx, sp_fpop1(d, 0u, 0x001u, tv));       /* delay slot */
                emit32(ctx, sp_fpop1(d, 0u, 0x001u, fv));
                uint64_t br_done = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, fv_lo)); /* delay slot */
                patch_disp22(ctx, br_true, cur_pos(ctx));
                emit32(ctx, sp_fpop1(d_lo, 0u, 0x001u, tv_lo));
                patch_disp22(ctx, br_done, cur_pos(ctx));
            }
            return true;
        }

        case MI_T2_VMOV_F: {
            MPReg dr = ins->ops[0].u.preg;
            MPReg sr = ins->ops[1].u.preg;
            if (dr != sr) {
                emit32(ctx, sp_fpop1(fp_num(dr), 0u, 0x001u /* fmovs */, fp_num(sr)));
                if (ins->width == 8u) {
                    emit32(ctx, sp_fpop1(fp_lo_num(dr), 0u, 0x001u, fp_lo_num(sr)));
                }
            }
            return true;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg    dr   = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint8_t  w    = (ins->width == 8u) ? 8u : 4u;
            uint32_t csym = pool_get_sym(ctx, bits, w);
            enc_sym_addr(ctx, SP_G1, csym, 0);
            emit32(ctx, sp_f3_i(3u, fp_num(dr), 0x20u /* ld fp */, SP_G1, 0));
            if (w == 8u) {
                emit32(ctx, sp_f3_i(3u, fp_lo_num(dr), 0x20u /* ld fp */, SP_G1, 4));
            }
            return true;
        }

        case MI_T2_VMOV_G2S:
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[1].u.preg), 0x04u /* st */, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, fp_num(ins->ops[0].u.preg), 0x20u /* ld fp */, SP_FP, -8));
            return true;

        case MI_T2_VMOV_S2G:
            emit32(ctx, sp_f3_i(3u, fp_num(ins->ops[1].u.preg), 0x24u /* st fp */, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[0].u.preg), 0x00u /* ld */, SP_FP, -8));
            return true;

        case MI_T2_VMOV_G2D: {
            MPReg dr = ins->ops[0].u.preg;
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[1].u.preg), 0x04u /* st */, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[2].u.preg), 0x04u /* st */, SP_FP, -4));
            emit32(ctx, sp_f3_i(3u, fp_num(dr), 0x20u /* ld fp */, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, fp_lo_num(dr), 0x20u /* ld fp */, SP_FP, -4));
            return true;
        }

        case MI_T2_VMOV_D2G: {
            MPReg sr = ins->ops[2].u.preg;
            emit32(ctx, sp_f3_i(3u, fp_num(sr), 0x24u /* st fp */, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, fp_lo_num(sr), 0x24u /* st fp */, SP_FP, -4));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[0].u.preg), 0x00u /* ld */, SP_FP, -8));
            emit32(ctx, sp_f3_i(3u, gp_num(ins->ops[1].u.preg), 0x00u /* ld */, SP_FP, -4));
            return true;
        }

        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV: {
            bool     is_d = (ins->width == 8u);
            uint32_t opf  = (ins->op == MI_T2_FADD) ? (is_d ? 0x042u : 0x041u)
                          : (ins->op == MI_T2_FSUB) ? (is_d ? 0x046u : 0x045u)
                          : (ins->op == MI_T2_FMUL) ? (is_d ? 0x04Au : 0x049u)
                                                    : (is_d ? 0x04Eu : 0x04Du);
            emit32(ctx, sp_fpop1(fp_num(ins->ops[0].u.preg),
                                 fp_num(ins->ops[1].u.preg),
                                 opf,
                                 fp_num(ins->ops[2].u.preg)));
            return true;
        }

        case MI_T2_FNEG: {
            /* SPARCv8 only has fnegs; for f64 negate high word and copy low word. */
            MPReg dr = ins->ops[0].u.preg;
            MPReg sr = ins->ops[1].u.preg;
            emit32(ctx, sp_fpop1(fp_num(dr), 0u, 0x005u /* fnegs */, fp_num(sr)));
            if (ins->width == 8u && dr != sr) {
                emit32(ctx, sp_fpop1(fp_lo_num(dr), 0u, 0x001u /* fmovs */, fp_lo_num(sr)));
            }
            return true;
        }

        case MI_T2_FCVT_F2F: {
            uint32_t opf = (ins->width == 8u) ? 0x0C9u /* fstod */ : 0x0C6u /* fdtos */;
            emit32(ctx, sp_fpop1(fp_num(ins->ops[0].u.preg), 0u, opf, fp_num(ins->ops[1].u.preg)));
            return true;
        }

        case MI_T2_FCVT_I2F: {
            MPReg    dr = ins->ops[0].u.preg;
            uint32_t d  = fp_num(dr);
            uint32_t s  = gp_num(ins->ops[1].u.preg);
            if (ins->is_signed) {
                uint32_t opf = (ins->width == 8u) ? 0x0C8u /* fitod */ : 0x0C4u /* fitos */;
                emit32(ctx, sp_f3_i(3u, s, 0x04u /* st */, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x20u /* ld fp */, SP_FP, -8));
                emit32(ctx, sp_fpop1(d, 0u, opf, d));
            } else {
                /* Unsigned 32-bit -> f64 (signed fitod + 2^32 if sign bit set), then fdtos if f32. */
                uint32_t sym_2p32 = pool_get_sym(ctx, UINT64_C(0x41F0000000000000), 8u);
                MPReg    tmpr     = (dr == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u);
                uint32_t tmp      = fp_num(tmpr);
                uint32_t tmp_lo   = fp_lo_num(tmpr);
                emit32(ctx, sp_f3_i(3u, s, 0x04u /* st */, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x20u /* ld fp */, SP_FP, -8));
                emit32(ctx, sp_fpop1(d, 0u, 0x0C8u /* fitod */, d));
                emit32(ctx, sp_cmp_i(s, 0));
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bicc(SP_ICOND_GE, 0));
                emit32(ctx, SP_NOP);
                enc_sym_addr(ctx, SP_G1, sym_2p32, 0);
                emit32(ctx, sp_f3_i(3u, tmp, 0x20u /* ld fp */, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, tmp_lo, 0x20u /* ld fp */, SP_G1, 4));
                emit32(ctx, sp_fpop1(d, d, 0x042u /* faddd */, tmp));
                patch_disp22(ctx, br_pos, cur_pos(ctx));
                if (ins->width == 4u) {
                    emit32(ctx, sp_fpop1(d, 0u, 0x0C6u /* fdtos */, d));
                }
            }
            return true;
        }

        case MI_T2_FCVT_F2I: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            MPReg    sr  = ins->ops[1].u.preg;
            MPReg    fvr = (sr == SPARC_F(30u)) ? SPARC_F(28u) : SPARC_F(30u);
            MPReg    btr = (fvr == SPARC_F(28u)) ? SPARC_F(26u) : SPARC_F(28u);
            if (btr == sr) btr = SPARC_F(26u);
            uint32_t fv    = fp_num(fvr);
            uint32_t fv_lo = fp_lo_num(fvr);
            uint32_t bt    = fp_num(btr);
            uint32_t bt_lo = fp_lo_num(btr);
            uint8_t  iw    = ins->aux_width ? ins->aux_width : 4u;
            uint32_t mode  = ins->aux_id; /* 0=undef, 1=sat, 2=trap */

            if (ins->width == 4u) {
                emit32(ctx, sp_fpop1(fv, 0u, 0x0C9u /* fstod */, fp_num(sr)));
            } else {
                emit32(ctx, sp_fpop1(fv, 0u, 0x001u /* fmovs */, fp_num(sr)));
                emit32(ctx, sp_fpop1(fv_lo, 0u, 0x001u /* fmovs */, fp_lo_num(sr)));
            }

            PirFptoiBounds bnd = pir_isel_fptoi_bounds(ins->is_signed, iw);
            uint32_t sat_lo    = (uint32_t)bnd.sat_min;
            uint32_t sat_hi    = (uint32_t)bnd.sat_max;

            uint64_t done_ba[4];
            uint32_t n_done = 0u;

            if (mode == 1u || mode == 2u) {
                uint32_t sym_lo = pool_get_sym(ctx, bnd.lo_f64_bits, 8u);
                uint32_t sym_hi = pool_get_sym(ctx, bnd.hi_f64_bits, 8u);

                emit32(ctx, sp_fcmp(true, fv, fv));
                emit32(ctx, SP_NOP);
                uint64_t br_nan = cur_pos(ctx);
                emit32(ctx, sp_fbfcc(SP_FCOND_U, 0));
                emit32(ctx, SP_NOP);

                enc_sym_addr(ctx, SP_G1, sym_lo, 0);
                emit32(ctx, sp_f3_i(3u, bt, 0x20u, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, bt_lo, 0x20u, SP_G1, 4));
                emit32(ctx, sp_fcmp(true, fv, bt));
                emit32(ctx, SP_NOP);
                uint64_t br_lo = cur_pos(ctx);
                emit32(ctx, sp_fbfcc(bnd.lo_use_lt ? SP_FCOND_L : SP_FCOND_LE, 0));
                emit32(ctx, SP_NOP);

                enc_sym_addr(ctx, SP_G1, sym_hi, 0);
                emit32(ctx, sp_f3_i(3u, bt, 0x20u, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, bt_lo, 0x20u, SP_G1, 4));
                emit32(ctx, sp_fcmp(true, fv, bt));
                emit32(ctx, SP_NOP);
                uint64_t br_hi = cur_pos(ctx);
                emit32(ctx, sp_fbfcc(SP_FCOND_GE, 0));
                emit32(ctx, SP_NOP);
                uint64_t ba_ok = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, SP_NOP);

                patch_disp22(ctx, br_nan, cur_pos(ctx));
                if (mode == 2u) {
                    emit32(ctx, SP_UNIMP_0);
                } else {
                    emit32(ctx, sp_mov_i(0, d));
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                patch_disp22(ctx, br_lo, cur_pos(ctx));
                if (mode == 2u) {
                    emit32(ctx, SP_UNIMP_0);
                } else {
                    enc_li32(ctx, d, sat_lo);
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                patch_disp22(ctx, br_hi, cur_pos(ctx));
                if (mode == 2u) {
                    emit32(ctx, SP_UNIMP_0);
                } else {
                    enc_li32(ctx, d, sat_hi);
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                patch_disp22(ctx, ba_ok, cur_pos(ctx));
            }

            if (ins->is_signed || iw < 4u) {
                emit32(ctx, sp_fpop1(fv, 0u, 0x0D2u /* fdtoi */, fv));
                emit32(ctx, sp_f3_i(3u, fv, 0x24u /* st fp */, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x00u /* ld */, SP_FP, -8));
            } else {
                uint32_t sym_2p31 = pool_get_sym(ctx, UINT64_C(0x41E0000000000000), 8u);
                enc_sym_addr(ctx, SP_G1, sym_2p31, 0);
                emit32(ctx, sp_f3_i(3u, bt, 0x20u, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, bt_lo, 0x20u, SP_G1, 4));
                emit32(ctx, sp_fcmp(true, fv, bt));
                emit32(ctx, SP_NOP);
                uint64_t br_big = cur_pos(ctx);
                emit32(ctx, sp_fbfcc(SP_FCOND_GE, 0));
                emit32(ctx, SP_NOP);

                emit32(ctx, sp_fpop1(fv, 0u, 0x0D2u /* fdtoi */, fv));
                emit32(ctx, sp_f3_i(3u, fv, 0x24u /* st fp */, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x00u /* ld */, SP_FP, -8));
                done_ba[n_done++] = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, SP_NOP);

                patch_disp22(ctx, br_big, cur_pos(ctx));
                emit32(ctx, sp_fpop1(fv, fv, 0x046u /* fsubd */, bt));
                emit32(ctx, sp_fpop1(fv, 0u, 0x0D2u /* fdtoi */, fv));
                emit32(ctx, sp_f3_i(3u, fv, 0x24u /* st fp */, SP_FP, -8));
                emit32(ctx, sp_f3_i(3u, d, 0x00u /* ld */, SP_FP, -8));
                emit32(ctx, sp_sethi(0x200000u /* 0x80000000 >> 10 */, SP_G1));
                emit32(ctx, sp_f3_r(2u, d, 0x03u /* xor */, d, SP_G1));
            }

            uint64_t done_pos = cur_pos(ctx);
            for (uint32_t k = 0u; k < n_done; ++k) {
                patch_disp22(ctx, done_ba[k], done_pos);
            }
            return true;
        }

        case MI_T2_FCMP_SET: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t a  = fp_num(ins->ops[1].u.preg);
            uint32_t b  = fp_num(ins->ops[2].u.preg);
            uint32_t fc = sp_fp_pred_cond(ins->aux_id);
            emit32(ctx, sp_fcmp(ins->width == 8u, a, b));
            emit32(ctx, SP_NOP); /* SPARCv8 requires 1 insn between fcmp and fb<cc> */
            uint64_t br_pos = cur_pos(ctx);
            emit32(ctx, sp_fbfcc(fc, 0));
            emit32(ctx, sp_mov_i(1, d)); /* delay slot */
            emit32(ctx, sp_mov_i(0, d)); /* skipped if taken */
            patch_disp22(ctx, br_pos, cur_pos(ctx));
            return true;
        }

        case MI_T2_DMB:
            emit32(ctx, SP_STBAR);
            return true;

        case MI_T2_ATOMIC_LD: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t p   = gp_num(ins->ops[1].u.preg);
            uint32_t op3 = (ins->width == 1u) ? 0x01u : (ins->width == 2u) ? 0x02u : 0x00u;
            emit32(ctx, sp_f3_i(3u, d, op3, p, 0));
            emit32(ctx, SP_STBAR);
            return true;
        }

        case MI_T2_ATOMIC_ST: {
            uint32_t v   = gp_num(ins->ops[0].u.preg);
            uint32_t p   = gp_num(ins->ops[1].u.preg);
            uint32_t op3 = (ins->width == 1u) ? 0x05u : (ins->width == 2u) ? 0x06u : 0x04u;
            emit32(ctx, SP_STBAR);
            emit32(ctx, sp_f3_i(3u, v, op3, p, 0));
            emit32(ctx, SP_STBAR);
            return true;
        }

        case MI_T2_ATOMIC_RMW: {
            uint32_t d    = gp_num(ins->ops[0].u.preg);
            uint32_t p    = gp_num(ins->ops[1].u.preg);
            uint32_t v    = gp_num(ins->ops[2].u.preg);
            uint32_t lop3 = (ins->width == 1u) ? 0x01u : (ins->width == 2u) ? 0x02u : 0x00u;
            uint32_t sop3 = (ins->width == 1u) ? 0x05u : (ins->width == 2u) ? 0x06u : 0x04u;
            PirRmwOp rop  = (PirRmwOp)ins->aux_id;
            uint32_t lock_sym = pir_obj_find_or_add_sym(ctx->obj, "__pir_sparc32_lock", false);
            enc_sym_addr(ctx, SP_G1, lock_sym, 0);
            uint64_t l_spin = cur_pos(ctx);
            emit32(ctx, sp_f3_r(3u, SP_G2, 0x0Du /* ldstub */, SP_G1, SP_G0));
            emit32(ctx, sp_cmp_i(SP_G2, 0));
            uint64_t br_spin = cur_pos(ctx);
            emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
            patch_disp22(ctx, br_spin, l_spin);
            emit32(ctx, SP_NOP);
            emit32(ctx, sp_f3_i(3u, SP_G2, lop3, p, 0));
            switch ((unsigned)rop) {
                case PIR_RMW_XCHG: emit32(ctx, sp_mov_r(v, SP_G3)); break;
                case PIR_RMW_ADD:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G2, v)); break;
                case PIR_RMW_SUB:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_G2, v)); break;
                case PIR_RMW_AND:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x01u, SP_G2, v)); break;
                case PIR_RMW_OR:   emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G2, v)); break;
                case PIR_RMW_XOR:  emit32(ctx, sp_f3_r(2u, SP_G3, 0x03u, SP_G2, v)); break;
                default:           break;
            }
            emit32(ctx, sp_f3_i(3u, SP_G3, sop3, p, 0));
            emit32(ctx, SP_STBAR);
            emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u /* stb */, SP_G1, 0));
            emit32(ctx, sp_mov_r(SP_G2, d));
            return true;
        }

        case MI_T2_ATOMIC_CAS: {
            uint32_t old_r = gp_num(ins->ops[0].u.preg);
            uint32_t ok_r  = gp_num(ins->ops[1].u.preg);
            uint32_t p     = gp_num(ins->ops[2].u.preg);
            uint32_t exp_r = gp_num(ins->ops[3].u.preg);
            uint32_t des_r = gp_num(ins->ops[4].u.preg);
            uint32_t lop3  = (ins->width == 1u) ? 0x01u : (ins->width == 2u) ? 0x02u : 0x00u;
            uint32_t sop3  = (ins->width == 1u) ? 0x05u : (ins->width == 2u) ? 0x06u : 0x04u;
            uint32_t lock_sym = pir_obj_find_or_add_sym(ctx->obj, "__pir_sparc32_lock", false);
            enc_sym_addr(ctx, SP_G1, lock_sym, 0);
            uint64_t l_spin = cur_pos(ctx);
            emit32(ctx, sp_f3_r(3u, SP_G2, 0x0Du /* ldstub */, SP_G1, SP_G0));
            emit32(ctx, sp_cmp_i(SP_G2, 0));
            uint64_t br_spin = cur_pos(ctx);
            emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
            patch_disp22(ctx, br_spin, l_spin);
            emit32(ctx, SP_NOP);
            emit32(ctx, sp_f3_i(3u, SP_G2, lop3, p, 0));
            if (ins->width == 1u) {
                emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u /* and */, exp_r, 255));
            } else if (ins->width == 2u) {
                emit32(ctx, sp_shift_i(SP_G3, 0x25u /* sll */, exp_r, 16u));
                emit32(ctx, sp_shift_i(SP_G3, 0x26u /* srl */, SP_G3, 16u));
            } else {
                emit32(ctx, sp_mov_r(exp_r, SP_G3));
            }
            emit32(ctx, sp_mov_i(0, SP_G4));
            emit32(ctx, sp_cmp_r(SP_G2, SP_G3));
            uint64_t br_miss = cur_pos(ctx);
            emit32(ctx, sp_bicc(SP_ICOND_NE, 0));
            emit32(ctx, SP_NOP);
            emit32(ctx, sp_f3_i(3u, des_r, sop3, p, 0));
            emit32(ctx, sp_mov_i(1, SP_G4));
            patch_disp22(ctx, br_miss, cur_pos(ctx));
            emit32(ctx, SP_STBAR);
            emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u /* stb */, SP_G1, 0));
            emit32(ctx, sp_mov_r(SP_G2, old_r));
            emit32(ctx, sp_mov_r(SP_G4, ok_r));
            return true;
        }

        case MI_T2_B:
            enc_br22_block(ctx, sp_ba(0), redir_blk(ctx, ins->ops[0].u.block_id), true);
            return true;

        case MI_T2_BC:
            emit32(ctx, sp_cmp_r(gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg)));
            enc_br22_block(ctx, sp_bicc(sp_icond(ins->ops[2].u.cond), 0),
                           redir_blk(ctx, ins->ops[3].u.block_id), true);
            return true;

        case MI_T2_BCI: {
            uint32_t l   = gp_num(ins->ops[0].u.preg);
            int64_t  imm = (int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm;
            if (fits_simm13(imm)) {
                emit32(ctx, sp_cmp_i(l, (int32_t)imm));
            } else {
                enc_li32(ctx, SP_G1, (uint32_t)(int32_t)imm);
                emit32(ctx, sp_cmp_r(l, SP_G1));
            }
            enc_br22_block(ctx, sp_bicc(sp_icond(ins->ops[2].u.cond), 0),
                           redir_blk(ctx, ins->ops[3].u.block_id), true);
            return true;
        }

        case MI_T2_FBC:
            /* CRITICAL SPARCv8: 1 nop required after fcmps/fcmpd before fb<cc>. */
            emit32(ctx, sp_fcmp(ins->width == 8u,
                                fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg)));
            emit32(ctx, SP_NOP);
            enc_br22_block(ctx, sp_fbfcc(sp_fp_pred_cond(ins->aux_id), 0),
                           redir_blk(ctx, ins->ops[3].u.block_id), true);
            return true;

        case MI_T2_BR_NZ:
            emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg), 0));
            enc_br22_block(ctx, sp_bicc(SP_ICOND_NE, 0),
                           redir_blk(ctx, ins->ops[1].u.block_id), true);
            return true;

        case MI_T2_BR_Z:
            emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg), 0));
            enc_br22_block(ctx, sp_bicc(SP_ICOND_E, 0),
                           redir_blk(ctx, ins->ops[1].u.block_id), true);
            return true;

        case MI_T2_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t p   = cur_pos(ctx);
            emit32(ctx, 0x40000000u); /* call 0 */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p, sym, R_SPARC_WDISP30, 0);
            emit32(ctx, SP_NOP);
            if (ins->aux_id > 0u) {
                emit32(ctx, sp_unimp(ins->aux_id - 1u));
            }
            return true;
        }

        case MI_T2_CALL_IND:
            emit32(ctx, sp_f3_r(2u, SP_O7, 0x38u /* jmpl */, gp_num(ins->ops[0].u.preg), SP_G0));
            emit32(ctx, SP_NOP);
            if (ins->aux_id > 0u) {
                emit32(ctx, sp_unimp(ins->aux_id - 1u));
            }
            return true;

        case MI_T2_SWITCH_TBL: {
            uint32_t       idx    = gp_num(ins->ops[0].u.preg);
            uint32_t       jtid   = ins->ops[1].u.jtable_id;
            const MJTable *jt     = &mf->jtables.data[jtid];
            uint32_t       ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
            pir_obj_sec_align(ctx->obj, ro_sec, 4u);
            uint64_t jt_off = ctx->obj->secs[ro_sec].len;
            char jt_name[64];
            snprintf(jt_name, sizeof(jt_name), ".Ljt_%u_%u", ctx->cur_fn_idx, jtid);
            uint32_t jt_sym = pir_obj_define_sym(ctx->obj, jt_name, true, ro_sec, jt_off,
                                                 (uint64_t)jt->num_entries * 4u,
                                                 PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                uint64_t ep = ctx->obj->secs[ro_sec].len;
                pir_obj_emit_u32_be(ctx->obj, ro_sec, 0u);
                add_fixup(ctx, SP32_FIX_JT_ABS32, ro_sec, ep, redir_blk(ctx, jt->targets[e]));
            }
            enc_sym_addr(ctx, SP_G1, jt_sym, 0);
            emit32(ctx, sp_shift_i(SP_G2, 0x25u /* sll */, idx, 2u));
            emit32(ctx, sp_f3_r(3u, SP_G1, 0x00u /* ld */, SP_G1, SP_G2));
            emit32(ctx, sp_f3_r(2u, SP_G0, 0x38u /* jmpl */, SP_G1, SP_G0));
            emit32(ctx, SP_NOP);
            return true;
        }

        case MI_T2_RET:
            emit32(ctx, (ins->aux_id == 1u) ? SP_RET_SRET : SP_RET);
            if (ins->op_count == 3u) {
                uint32_t rd  = gp_num(ins->ops[0].u.preg);
                uint32_t rs1 = gp_num(ins->ops[1].u.preg);
                if (ins->ops[2].kind == MOP_IMM) {
                    emit32(ctx, sp_f3_i(2u, rd, 0x3Du /* restore */, rs1, (int32_t)ins->ops[2].u.imm));
                } else {
                    emit32(ctx, sp_f3_r(2u, rd, 0x3Du /* restore */, rs1, gp_num(ins->ops[2].u.preg)));
                }
            } else {
                emit32(ctx, SP_RESTORE_NONE);
            }
            return true;

        case MI_T2_TRAP:
            emit32(ctx, SP_UNIMP_0);
            return true;

        default:
            return false;
    }
}

/* ---- Peephole: Indexed Load Fusion & Delay-Slot Filling (Parity with sparc32_asm.c) ---- */

static uint64_t sparc32_preg_bits(MPReg p, uint8_t width) {
    if (p == SPARC_G0 || p >= 64u) return 0u;
    uint64_t m = UINT64_C(1) << p;
    if (p >= 32u && width == 8u && p + 1u < 64u) {
        m |= UINT64_C(1) << (p + 1u);
    }
    return m;
}

static void sparc32_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (ins->op == MI_T2_FCVT_F2F && k == 1u && ins->width == 4u) w = 8u;
            if ((ins->op == MI_T2_VMOV_G2D || ins->op == MI_T2_VMOV_D2G) && ins->ops[k].u.preg >= 32u) {
                w = 8u;
            }
            uint64_t bits = sparc32_preg_bits(ins->ops[k].u.preg, w);
            if (ins->ops[k].is_use) rd |= bits;
            if (ins->ops[k].is_def) wr |= bits;
        }
    }
    switch ((unsigned)ins->op) {
        case MI_T2_DIV: case MI_T2_MUL_WIDE: case MI_T2_ADJ_SP:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS: case MI_T2_SWITCH_TBL:
        case MI_T2_LOAD_IMM_FP:
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            /* Clobbers %g1..%g4 and regalloc scratch FP pairs %f26..%f31. */
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(0x3F) << 58u);
            break;
        default:
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static bool sparc32_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_LD: case MI_T2_ST: case MI_T2_VLD: case MI_T2_VST:
        case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
        case MI_T2_DMB: case MI_VA_START:
            return true;
        default:
            return false;
    }
}

static bool sparc32_is_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_T2_B: case MI_T2_BC: case MI_T2_BCI:
        case MI_T2_FBC: case MI_T2_BR_Z: case MI_T2_BR_NZ:
        case MI_T2_CALL: case MI_T2_CALL_IND: case MI_T2_RET:
        case MI_T2_TRAP: case MI_T2_PUSH: case MI_T2_ADJ_SP:
        case MI_T2_SWITCH_TBL: case MI_T2_DMB:
        case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: case MI_T2_FCMP_SET:
        case MI_T2_SELECT: case MI_T2_CMP_SELECT: case MI_T2_FSELECT:
        case MI_T2_DIV: case MI_T2_MUL_WIDE:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            return true;
        default:
            return false;
    }
}

/* Returns true iff `ins` emits EXACTLY 1 SPARCv8 instruction and does NOT modify %icc or %g1..%g4. */
static bool sparc32_is_single_ds_insn(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_MOV:
            return ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_LI: {
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) return false;
            uint32_t u = (uint32_t)ins->ops[1].u.imm;
            int32_t sv = (int32_t)u;
            return (sv >= -4096 && sv <= 4095) || ((u & 0x3FFu) == 0u);
        }
        case MI_T2_ADD: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: case MI_T2_NEG:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
            return true;
        case MI_T2_ADDI: {
            int64_t imm = (int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm;
            if (imm == 0) {
                return ins->ops[0].u.preg != ins->ops[1].u.preg;
            }
            return fits_simm13(imm);
        }
        case MI_T2_SUB:
        case MI_T2_MUL:
            if (ins->ops[2].kind == MOP_IMM) {
                return fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm);
            }
            return true;
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI:
            return fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[2].u.imm);
        case MI_T2_EXT:
            return (ins->width == 1u && !ins->is_signed);
        case MI_T2_LD:
        case MI_T2_ST: {
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            return !unaligned && fits_simm13(ins->ops[2].u.imm);
        }
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FCVT_F2F:
            return true;
        default:
            return false;
    }
}

static bool sparc32_is_idx_load_pair(const MInst *a, const MInst *ld) {
    if (a->op != MI_T2_ADD || ld->op != MI_T2_LD) return false;
    if (a->op_count < 3u || ld->op_count < 3u) return false;
    if (a->ops[0].kind != MOP_PREG || a->ops[1].kind != MOP_PREG || a->ops[2].kind != MOP_PREG) return false;
    if (ld->ops[0].kind != MOP_PREG || ld->ops[1].kind != MOP_PREG || ld->ops[2].kind != MOP_IMM) return false;
    bool unaligned = (ld->aux_width > 0u && ld->aux_width < ld->width);
    if (unaligned || ld->ops[2].u.imm != 0) return false;
    MPReg tmp = a->ops[0].u.preg;
    if (tmp == SPARC_G0) return false;
    return ld->ops[0].u.preg == tmp && ld->ops[1].u.preg == tmp;
}

static bool encode_blocks_opt(Sparc32EncCtx *ctx, const MFunc *mf,
                              const uint32_t *blk_redir, const bool *blk_skip,
                              uint64_t *blk_off) {
    uint32_t nb = mf->blocks.len;
    bool ok = true;

    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        blk_off[b] = cur_pos(ctx);

        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        const MBlock *mb = &mf->blocks.data[b];
        uint32_t n = mb->insts.len;
        if (n == 0u) continue;

        int32_t *ds_idx      = (int32_t *)malloc((size_t)n * sizeof(int32_t));
        uint8_t *ds_consumed = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        uint8_t *idx_ld_src  = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        uint8_t *idx_ld_dst  = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
        if (!ds_idx || !ds_consumed || !idx_ld_src || !idx_ld_dst) abort();
        for (uint32_t j = 0u; j < n; ++j) ds_idx[j] = -1;

        for (uint32_t j = 0u; j + 1u < n; ++j) {
            if (sparc32_is_idx_load_pair(&mb->insts.data[j], &mb->insts.data[j + 1u])) {
                idx_ld_src[j]      = 1u;
                idx_ld_dst[j + 1u] = 1u;
                j++;
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                blk_redir[ins->ops[0].u.block_id] == next_live) {
                continue; /* Fallthrough elided */
            }
            bool is_br = (ins->op == MI_T2_B || ins->op == MI_T2_BC ||
                          ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ ||
                          (ins->op == MI_T2_BCI &&
                           fits_simm13((int64_t)(int32_t)(uint32_t)ins->ops[1].u.imm)));
            bool is_cl = ((ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND) && ins->aux_id == 0u);
            if (!is_br && !is_cl) continue;

            uint64_t br_rd = 0u, br_wr = 0u;
            sparc32_rw_masks(ins, &br_rd, &br_wr);
            if (is_cl) {
                br_rd |= (UINT64_C(1) << SPARC_O7);
                br_wr |= (UINT64_C(1) << SPARC_O7);
            }

            for (uint32_t dist = 1u; dist <= 3u && j >= dist; ++dist) {
                uint32_t ci = j - dist;
                if (ds_consumed[ci] || idx_ld_src[ci] || idx_ld_dst[ci]) continue;
                const MInst *cand = &mb->insts.data[ci];
                if (cand->op == MI_NOP) continue;
                if (sparc32_is_barrier(cand)) break;
                if (!sparc32_is_single_ds_insn(cand)) continue;
                uint64_t crd = 0u, cwr = 0u;
                sparc32_rw_masks(cand, &crd, &cwr);
                if ((cwr & (UINT64_C(1) << SPARC_SP)) != 0u) continue;
                if ((cwr & (UINT64_C(1) << SPARC_I(6u))) != 0u) continue;
                if ((cwr & (UINT64_C(0xF) << 1u)) != 0u) continue;
                if ((cwr & br_rd) != 0u) continue;
                if (is_cl && ((crd & (UINT64_C(1) << SPARC_O7)) != 0u ||
                              (cwr & (UINT64_C(1) << SPARC_O7)) != 0u)) continue;

                bool dep_ok = true;
                bool cand_mem = sparc32_is_mem_op(cand);
                for (uint32_t m = ci + 1u; m < j; ++m) {
                    if (ds_consumed[m]) continue;
                    const MInst *mid = &mb->insts.data[m];
                    if (mid->op == MI_NOP) continue;
                    if (sparc32_is_barrier(mid)) { dep_ok = false; break; }
                    if (cand_mem && sparc32_is_mem_op(mid)) { dep_ok = false; break; }
                    uint64_t mrd = 0u, mwr = 0u;
                    sparc32_rw_masks(mid, &mrd, &mwr);
                    if ((cwr & mrd) != 0u || (crd & mwr) != 0u || (cwr & mwr) != 0u) {
                        dep_ok = false;
                        break;
                    }
                }
                if (dep_ok) {
                    ds_idx[j] = (int32_t)ci;
                    ds_consumed[ci] = 1u;
                    break;
                }
            }
        }

        for (uint32_t j = 0u; j < n && ok; ++j) {
            if (ds_consumed[j] || idx_ld_src[j]) continue;
            const MInst *ins = &mb->insts.data[j];
            if (j == n - 1u && ins->op == MI_T2_B &&
                blk_redir[ins->ops[0].u.block_id] == next_live) {
                continue;
            }
            if (idx_ld_dst[j]) {
                const MInst *add = &mb->insts.data[j - 1u];
                uint32_t op3 = (ins->width == 1u) ? (ins->is_signed ? 0x09u : 0x01u)
                             : (ins->width == 2u) ? (ins->is_signed ? 0x0Au : 0x02u)
                                                  : 0x00u; /* ld */
                emit32(ctx, sp_f3_r(3u, gp_num(ins->ops[0].u.preg), op3,
                                    gp_num(add->ops[1].u.preg), gp_num(add->ops[2].u.preg)));
                continue;
            }
            if (ds_idx[j] >= 0) {
                const MInst *ds = &mb->insts.data[(uint32_t)ds_idx[j]];
                switch ((unsigned)ins->op) {
                    case MI_T2_B:
                        enc_br22_block(ctx, sp_ba(0),
                                       redir_blk(ctx, ins->ops[0].u.block_id), false);
                        break;
                    case MI_T2_BC:
                        emit32(ctx, sp_cmp_r(gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg)));
                        enc_br22_block(ctx, sp_bicc(sp_icond(ins->ops[2].u.cond), 0),
                                       redir_blk(ctx, ins->ops[3].u.block_id), false);
                        break;
                    case MI_T2_BCI:
                        emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg),
                                             (int32_t)(uint32_t)ins->ops[1].u.imm));
                        enc_br22_block(ctx, sp_bicc(sp_icond(ins->ops[2].u.cond), 0),
                                       redir_blk(ctx, ins->ops[3].u.block_id), false);
                        break;
                    case MI_T2_BR_Z:
                        emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg), 0));
                        enc_br22_block(ctx, sp_bicc(SP_ICOND_E, 0),
                                       redir_blk(ctx, ins->ops[1].u.block_id), false);
                        break;
                    case MI_T2_BR_NZ:
                        emit32(ctx, sp_cmp_i(gp_num(ins->ops[0].u.preg), 0));
                        enc_br22_block(ctx, sp_bicc(SP_ICOND_NE, 0),
                                       redir_blk(ctx, ins->ops[1].u.block_id), false);
                        break;
                    case MI_T2_CALL: {
                        uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
                        uint64_t p   = cur_pos(ctx);
                        emit32(ctx, 0x40000000u); /* call 0 */
                        pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p, sym, R_SPARC_WDISP30, 0);
                        break;
                    }
                    case MI_T2_CALL_IND:
                        emit32(ctx, sp_f3_r(2u, SP_O7, 0x38u /* jmpl */,
                                            gp_num(ins->ops[0].u.preg), SP_G0));
                        break;
                    default:
                        break;
                }
                ok = encode_inst(ctx, mf, ds);
                continue;
            }
            ok = encode_inst(ctx, mf, ins);
        }

        free(ds_idx);
        free(ds_consumed);
        free(idx_ld_src);
        free(idx_ld_dst);
    }

    return ok;
}

/* ---- Emitter Vtable ---- */

static PirObjSymBind sparc32_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool sparc32_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                    const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Sparc32EncCtx *ctx = (Sparc32EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool sparc32_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Sparc32EncCtx *ctx = (Sparc32EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;
    ctx->pool_len   = 0u;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, sparc32_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t jt_base_sym = fn_sym;
    if (mf->jtables.len > 0u) {
        char base_name[64];
        snprintf(base_name, sizeof(base_name), ".Lfn_jt_%u", mf->fn_index);
        jt_base_sym = pir_obj_define_sym(ctx->obj, base_name, true, ctx->cur_sec,
                                         fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
    }

    uint64_t *blk_off = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = encode_blocks_opt(ctx, mf, blk_redir, blk_skip, blk_off);

    /* Resolve intra-function 22-bit branches and .rodata 32-bit jump-table entries */
    for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
        const Sp32Fixup *fx = &ctx->fixups[fi];
        uint64_t dst = blk_off[fx->target_b];
        if (fx->kind == SP32_FIX_BR22) {
            int64_t dw = ((int64_t)dst - (int64_t)fx->pos) / 4;
            if (dw < -2097152 || dw > 2097151) {
                ok = false;
                break;
            }
            patch_disp22(ctx, fx->pos, dst);
        } else if (fx->kind == SP32_FIX_JT_ABS32) {
            int64_t add = (int64_t)(dst - fn_start);
            pir_obj_add_reloc(ctx->obj, fx->sec_idx, fx->pos, jt_base_sym, PIR_REL_ABS32, add);
        }
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(blk_off);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool sparc32_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                     const PirTargetSpec *target) {
    Sparc32EncCtx *ctx = (Sparc32EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool sparc32_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                    const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Sparc32EncCtx *ctx = (Sparc32EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups   = NULL;
    ctx->fix_len  = 0u;
    ctx->fix_cap  = 0u;
    free(ctx->pool);
    ctx->pool     = NULL;
    ctx->pool_len = 0u;
    ctx->pool_cap = 0u;
    return true;
}

void pir_sparc32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Sparc32EncCtx *ctx = (Sparc32EncCtx *)calloc(1u, sizeof(Sparc32EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = sparc32_obj_emit_header;
    em->emit_function      = sparc32_obj_emit_function;
    em->emit_globals       = sparc32_obj_emit_globals;
    em->emit_module_footer = sparc32_obj_emit_footer;
}
