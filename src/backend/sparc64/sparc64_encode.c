/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) Direct ELF64 Machine-Code Encoder.
 *
 * Targets: sparc64-unknown-elf, sparcv9-unknown-elf, sparc64-unknown-linux-gnu,
 *          sparc64-unknown-openbsd, sparc64-unknown-freebsd, sparc64-unknown-netbsd.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPARC64_CONV_OFF 2039 /* %fp + 2047 - 8 */

/* Standard SPARCv9 ELF64 relocation types */
#define R_SPARC_WDISP30      7u
#define R_SPARC_HI22         9u
#define R_SPARC_LO10         12u
#define R_SPARC_TLS_LE_HIX22 72u
#define R_SPARC_TLS_LE_LOX10 73u

/* SPARCv9 GP register indices */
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

/* SPARCv9 condition code selector fields for BPcc */
#define SP_CC_ICC 0u
#define SP_CC_XCC 2u

/* SPARCv9 integer condition codes (cond field in BPcc / MOVcc / FMOVcc) */
#define SP_ICOND_E   1u
#define SP_ICOND_LE  2u
#define SP_ICOND_L   3u
#define SP_ICOND_LEU 4u
#define SP_ICOND_CS  5u
#define SP_ICOND_NE  9u
#define SP_ICOND_G   10u
#define SP_ICOND_GE  11u
#define SP_ICOND_GU  12u
#define SP_ICOND_CC  13u

/* SPARCv9 FP condition codes (cond field in FBPfcc) */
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

#define SP_NOP    0x01000000u /* sethi 0, %g0 */
#define SP_MEMBAR 0x8143E00Fu /* membar #LoadLoad|#LoadStore|#StoreLoad|#StoreStore */
#define SP_RET    0x81C7E008u /* jmpl %i7 + 8, %g0 */
#define SP_RESTORE_NONE 0x81E80000u /* restore %g0, %g0, %g0 */
#define SP_TA5    0x91D02005u /* ta %icc, 5 */

typedef enum {
    SP64_FIX_BA22 = 0,
    SP64_FIX_BP19,
    SP64_FIX_JT_ABS64,
} Sp64FixKind;

typedef struct {
    Sp64FixKind kind;
    uint32_t    sec_idx;
    uint64_t    pos;
    uint32_t    target_b;
} Sp64Fixup;

typedef struct {
    uint64_t bits;
    uint8_t  width;
    uint32_t sym_idx;
} Sp64PoolEntry;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    Sp64Fixup           *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    Sp64PoolEntry       *pool;
    uint32_t             pool_len;
    uint32_t             pool_cap;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
} Sparc64EncCtx;

void pir_sparc64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

static uint32_t gp_num(MPReg r) { return (uint32_t)r & 31u; }

static uint32_t fp_enc(MPReg r, bool is_double) {
    uint32_t n = (r >= 32u) ? (uint32_t)(r - 32u) : (uint32_t)r;
    if (is_double) {
        return (n & 30u) | ((n >> 5u) & 1u);
    }
    return n & 31u;
}

static uint32_t redir_blk(const Sparc64EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const Sparc64EncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit32(Sparc64EncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32_be(ctx->obj, ctx->cur_sec, w);
}

static bool fits_simm11(int64_t v) { return v >= -1024 && v <= 1023; }
static bool fits_simm13(int64_t v) { return v >= -4096 && v <= 4095; }

static void add_fixup(Sparc64EncCtx *ctx, Sp64FixKind k, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Sp64Fixup *nf = (Sp64Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Sp64Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Sp64Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->target_b = target_b;
}

static uint32_t pool_get_sym(Sparc64EncCtx *ctx, uint64_t bits, uint8_t width) {
    for (uint32_t i = 0u; i < ctx->pool_len; ++i) {
        if (ctx->pool[i].bits == bits && ctx->pool[i].width == width) {
            return ctx->pool[i].sym_idx;
        }
    }
    if (ctx->pool_len == ctx->pool_cap) {
        uint32_t nc = ctx->pool_cap ? ctx->pool_cap * 2u : 16u;
        Sp64PoolEntry *np = (Sp64PoolEntry *)realloc(ctx->pool, (size_t)nc * sizeof(Sp64PoolEntry));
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
    Sp64PoolEntry *e = &ctx->pool[ctx->pool_len++];
    e->bits    = bits;
    e->width   = width;
    e->sym_idx = sym;
    return sym;
}

/* ---- Core SPARCv9 32-bit Big-Endian Instruction Encoders ---- */

static uint32_t sp_sethi(uint32_t imm22, uint32_t rd) {
    return ((rd & 31u) << 25u) | (4u << 22u) | (imm22 & 0x3FFFFFu);
}

static uint32_t sp_ba(int32_t disp22_words) {
    return 0x10800000u | ((uint32_t)disp22_words & 0x3FFFFFu);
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
    /* mov<cc> %icc/%xcc, simm11, rd: op=2, op3=0x2C, cc2=1, i=1, cc1:cc0=0(%icc)/2(%xcc) */
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x2Cu << 19u)
         | (1u << 18u) | ((cond & 15u) << 14u) | (1u << 13u)
         | ((cc & 3u) << 11u) | ((uint32_t)simm11 & 0x7FFu);
}

static uint32_t sp_movcc_r(uint32_t cond, uint32_t cc, uint32_t rs2, uint32_t rd) {
    /* mov<cc> %icc/%xcc, rs2, rd: op=2, op3=0x2C, cc2=1, i=0, cc1:cc0=0(%icc)/2(%xcc) */
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x2Cu << 19u)
         | (1u << 18u) | ((cond & 15u) << 14u)
         | ((cc & 3u) << 11u) | (rs2 & 31u);
}

static uint32_t sp_fmovcc(uint32_t cond, bool is_double, uint32_t rs2, uint32_t rd) {
    /* fmov{s,d}<cc> %xcc, rs2, rd: op=2, op3=0x35, opf_cc=6 (%xcc), opf_low=1(s)/2(d) */
    uint32_t opf_low = is_double ? 2u : 1u;
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x35u << 19u)
         | ((cond & 15u) << 14u) | (6u << 11u) | (opf_low << 5u) | (rs2 & 31u);
}

static uint32_t sp_fpop1(uint32_t rd, uint32_t rs1, uint32_t opf, uint32_t rs2) {
    return (2u << 30u) | ((rd & 31u) << 25u) | (0x34u << 19u)
         | ((rs1 & 31u) << 14u) | ((opf & 0x1FFu) << 5u) | (rs2 & 31u);
}

static uint32_t sp_fcmp(bool is_double, uint32_t rs1, uint32_t rs2) {
    /* fcmp{s,d} %fcc0, rs1, rs2: op=2, rd=0 (%fcc0), op3=0x35, opf=0x51(s)/0x52(d) */
    uint32_t opf = is_double ? 0x52u : 0x51u;
    return (2u << 30u) | (0x35u << 19u)
         | ((rs1 & 31u) << 14u) | (opf << 5u) | (rs2 & 31u);
}

static uint32_t sp_cas(bool is64, uint32_t rs1, uint32_t rs2, uint32_t rd) {
    /* cas/casx [rs1], rs2, rd (ASI_PRIMARY = 0x80) */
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
    switch ((unsigned)c) {
        case MCOND_EQ: return SP_ICOND_E;
        case MCOND_NE: return SP_ICOND_NE;
        case MCOND_LT: return SP_ICOND_L;
        case MCOND_LE: return SP_ICOND_LE;
        case MCOND_GT: return SP_ICOND_G;
        case MCOND_GE: return SP_ICOND_GE;
        case MCOND_CC: return SP_ICOND_CS; /* unsigned <  (carry set / blu) */
        case MCOND_LS: return SP_ICOND_LEU;
        case MCOND_HI: return SP_ICOND_GU;
        case MCOND_CS: return SP_ICOND_CC; /* unsigned >= (carry clear / bgeu) */
        default:       return SP_ICOND_E;
    }
}

static uint32_t sp_fcond(MCond c, uint32_t unord) {
    if (c == MCOND_VC) return SP_FCOND_O;
    if (c == MCOND_VS) return SP_FCOND_U;
    if (unord != 0u) {
        switch ((unsigned)c) {
            case MCOND_EQ: return SP_FCOND_UE;
            case MCOND_NE: return SP_FCOND_NE;
            case MCOND_LT: return SP_FCOND_UL;
            case MCOND_LE: return SP_FCOND_ULE;
            case MCOND_GT: return SP_FCOND_UG;
            case MCOND_GE: return SP_FCOND_UGE;
            default:       return SP_FCOND_UE;
        }
    }
    switch ((unsigned)c) {
        case MCOND_EQ: return SP_FCOND_E;
        case MCOND_NE: return SP_FCOND_LG;
        case MCOND_LT: return SP_FCOND_L;
        case MCOND_LE: return SP_FCOND_LE;
        case MCOND_GT: return SP_FCOND_G;
        case MCOND_GE: return SP_FCOND_GE;
        default:       return SP_FCOND_E;
    }
}

/* ---- Local Branch Patching Helpers (Big-Endian) ---- */

static uint32_t read_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u)
         | ((uint32_t)p[2] << 8u)  | (uint32_t)p[3];
}

static void patch_disp19(Sparc64EncCtx *ctx, uint64_t br_pos, uint64_t target_pos) {
    int64_t dw = ((int64_t)target_pos - (int64_t)br_pos) / 4;
    uint32_t orig = read_u32_be(ctx->obj->secs[ctx->cur_sec].data + br_pos);
    uint32_t patched = (orig & ~0x7FFFFu) | ((uint32_t)(int32_t)dw & 0x7FFFFu);
    pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, br_pos, patched);
}

static void patch_disp22(Sparc64EncCtx *ctx, uint64_t br_pos, uint64_t target_pos) {
    int64_t dw = ((int64_t)target_pos - (int64_t)br_pos) / 4;
    uint32_t orig = read_u32_be(ctx->obj->secs[ctx->cur_sec].data + br_pos);
    uint32_t patched = (orig & ~0x3FFFFFu) | ((uint32_t)(int32_t)dw & 0x3FFFFFu);
    pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, br_pos, patched);
}

/* ---- Compound Emit Helpers ---- */

static void enc_li64(Sparc64EncCtx *ctx, uint32_t rd, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (fits_simm13(sv)) {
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
    emit32(ctx, sp_shift_i(tmp, 0x25u, tmp, 32u, true)); /* sllx tmp, 32, tmp */
    emit32(ctx, sp_sethi(lo32 >> 10u, rd));
    if ((lo32 & 0x3FFu) != 0u) emit32(ctx, sp_f3_i(2u, rd, 0x02u, rd, (int32_t)(lo32 & 0x3FFu)));
    emit32(ctx, sp_f3_r(2u, rd, 0x02u, rd, tmp));        /* or rd, tmp, rd */
}

static void enc_sym_addr(Sparc64EncCtx *ctx, uint32_t rd, uint32_t sym, int64_t off) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, sp_sethi(0u, rd));
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_SPARC_HI22, off);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, sp_f3_i(2u, rd, 0x02u, rd, 0)); /* or rd, %lo(sym+off), rd */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_SPARC_LO10, off);
}

static uint32_t enc_addr_g1(Sparc64EncCtx *ctx, uint32_t base, int64_t disp, int64_t *out_imm) {
    if (fits_simm13(disp)) {
        *out_imm = disp;
        return base;
    }
    enc_li64(ctx, SP_G1, (uint64_t)disp);
    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1)); /* add base, %g1, %g1 */
    *out_imm = 0;
    return SP_G1;
}

static void enc_ba_block(Sparc64EncCtx *ctx, uint32_t tgt_blk) {
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, sp_ba(0));
    add_fixup(ctx, SP64_FIX_BA22, ctx->cur_sec, pos, tgt_blk);
    emit32(ctx, SP_NOP);
}

static void enc_bpcc_block(Sparc64EncCtx *ctx, uint32_t cond, uint32_t cc, uint32_t tgt_blk) {
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, sp_bpcc(cond, cc, 0));
        add_fixup(ctx, SP64_FIX_BP19, ctx->cur_sec, pos, tgt_blk);
        emit32(ctx, SP_NOP);
    } else {
        /* b<!cc> +4; nop; ba tgt_blk; nop */
        emit32(ctx, sp_bpcc(cond ^ 8u, cc, 4));
        emit32(ctx, SP_NOP);
        enc_ba_block(ctx, tgt_blk);
    }
}

static void enc_fbpfcc_block(Sparc64EncCtx *ctx, uint32_t fcond, uint32_t tgt_blk) {
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, sp_fbpfcc(fcond, 0));
        add_fixup(ctx, SP64_FIX_BP19, ctx->cur_sec, pos, tgt_blk);
        emit32(ctx, SP_NOP);
    } else {
        /* fb<!cc> %fcc0, +4; nop; ba tgt_blk; nop */
        emit32(ctx, sp_fbpfcc(fcond ^ 8u, 4));
        emit32(ctx, SP_NOP);
        enc_ba_block(ctx, tgt_blk);
    }
}

/* ---- Instruction Encoder ---- */

static bool encode_inst(Sparc64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI:
            enc_li64(ctx, gp_num(ins->ops[0].u.preg), (uint64_t)ins->ops[1].u.imm);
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
                emit32(ctx, sp_f3_i(2u, d, 0x03u, d, 0)); /* xor d, %tle_lox10(sym), d */
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_SPARC_TLS_LE_LOX10, 0);
                emit32(ctx, sp_f3_r(2u, d, 0x00u, SP_G7, d)); /* add %g7, d, d */
                if (off != 0) {
                    if (fits_simm13(off)) {
                        emit32(ctx, sp_f3_i(2u, d, 0x00u, d, (int32_t)off));
                    } else {
                        uint32_t tmp = (d == SP_G1) ? SP_G2 : SP_G1;
                        enc_li64(ctx, tmp, (uint64_t)off);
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
            if (fits_simm13(neg_fsz)) {
                emit32(ctx, sp_f3_i(2u, SP_SP, 0x3Cu, SP_SP, (int32_t)neg_fsz)); /* save %sp, neg_fsz, %sp */
            } else {
                enc_li64(ctx, SP_G1, (uint64_t)neg_fsz);
                emit32(ctx, sp_f3_r(2u, SP_SP, 0x3Cu, SP_SP, SP_G1)); /* save %sp, %g1, %sp */
            }
            return true;
        }

        case MI_T2_RET:
            emit32(ctx, SP_RET);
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
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li64(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                uint32_t msb_op3 = (ins->is_signed && ins->width < 8u) ? 0x09u /* ldsb */ : 0x01u /* ldub */;
                emit32(ctx, sp_f3_i(3u, SP_G2, msb_op3, br, (int32_t)imm));
                for (uint8_t k = 1u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G3, 0x01u /* ldub */, br, (int32_t)(imm + (int64_t)k)));
                    emit32(ctx, sp_shift_i(SP_G2, 0x25u, SP_G2, 8u, true)); /* sllx %g2, 8, %g2 */
                    emit32(ctx, sp_f3_r(2u, (k + 1u == ins->width) ? d : SP_G2, 0x02u, SP_G2, SP_G3));
                }
            } else {
                uint32_t op3 = (ins->width == 1u) ? (ins->is_signed ? 0x09u : 0x01u)
                             : (ins->width == 2u) ? (ins->is_signed ? 0x0Au : 0x02u)
                             : (ins->width == 4u) ? (ins->is_signed ? 0x08u : 0x00u)
                                                  : 0x0Bu; /* ldx */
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
            if (unaligned && ins->width > 1u) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li64(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                if (sreg == SPARC_G0) {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        emit32(ctx, sp_f3_i(3u, SP_G0, 0x05u /* stb */, br, (int32_t)(imm + (int64_t)k)));
                    }
                } else {
                    for (uint8_t k = 0u; k < ins->width; ++k) {
                        uint32_t sh = (uint32_t)(ins->width - 1u - k) * 8u;
                        if (sh > 0u) {
                            emit32(ctx, sp_shift_i(SP_G2, 0x26u, s, sh, true)); /* srlx s, sh, %g2 */
                            emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u /* stb */, br, (int32_t)(imm + (int64_t)k)));
                        } else {
                            emit32(ctx, sp_f3_i(3u, s, 0x05u /* stb */, br, (int32_t)(imm + (int64_t)k)));
                        }
                    }
                }
            } else {
                uint32_t op3 = (ins->width == 1u) ? 0x05u /* stb */
                             : (ins->width == 2u) ? 0x06u /* sth */
                             : (ins->width == 4u) ? 0x04u /* stw */
                                                  : 0x0Eu; /* stx */
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, s, op3, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_LD_IDX: {
            MPReg    dr    = ins->ops[0].u.preg;
            uint32_t base  = gp_num(ins->ops[1].u.preg);
            uint32_t idx   = gp_num(ins->ops[2].u.preg);
            bool     is_fp = (ins->aux_id == 1u || dr >= 32u);
            if (is_fp) {
                bool     is_d = (ins->width == 8u);
                uint32_t fop3 = is_d ? 0x23u /* ldd */ : 0x20u /* ld */;
                emit32(ctx, sp_f3_r(3u, fp_enc(dr, is_d), fop3, base, idx));
            } else {
                uint32_t op3 = (ins->width == 1u) ? (ins->is_signed ? 0x09u : 0x01u)
                             : (ins->width == 2u) ? (ins->is_signed ? 0x0Au : 0x02u)
                             : (ins->width == 4u) ? (ins->is_signed ? 0x08u : 0x00u)
                                                  : 0x0Bu; /* ldx */
                emit32(ctx, sp_f3_r(3u, gp_num(dr), op3, base, idx));
            }
            return true;
        }

        case MI_T2_ST_IDX: {
            MPReg    sr    = ins->ops[0].u.preg;
            uint32_t base  = gp_num(ins->ops[1].u.preg);
            uint32_t idx   = gp_num(ins->ops[2].u.preg);
            bool     is_fp = (ins->aux_id == 1u || sr >= 32u);
            if (is_fp) {
                bool     is_d = (ins->width == 8u);
                uint32_t fop3 = is_d ? 0x27u /* std */ : 0x24u /* st */;
                emit32(ctx, sp_f3_r(3u, fp_enc(sr, is_d), fop3, base, idx));
            } else {
                uint32_t op3 = (ins->width == 1u) ? 0x05u /* stb */
                             : (ins->width == 2u) ? 0x06u /* sth */
                             : (ins->width == 4u) ? 0x04u /* stw */
                                                  : 0x0Eu; /* stx */
                emit32(ctx, sp_f3_r(3u, gp_num(sr), op3, base, idx));
            }
            return true;
        }

        case MI_T2_VLD: {
            bool     is_d = (ins->width == 8u);
            uint32_t d    = fp_enc(ins->ops[0].u.preg, is_d);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            uint32_t fop3 = is_d ? 0x23u /* ldd */ : 0x20u /* ld */;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned) {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li64(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x01u /* ldub */, br, (int32_t)(imm + (int64_t)k)));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u /* stb */, SP_FP, SPARC64_CONV_OFF + (int32_t)k));
                }
                emit32(ctx, sp_f3_i(3u, d, fop3, SP_FP, SPARC64_CONV_OFF));
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, d, fop3, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_VST: {
            bool     is_d = (ins->width == 8u);
            uint32_t s    = fp_enc(ins->ops[0].u.preg, is_d);
            uint32_t base = gp_num(ins->ops[1].u.preg);
            int64_t  disp = ins->ops[2].u.imm;
            uint32_t fop3 = is_d ? 0x27u /* std */ : 0x24u /* st */;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            if (unaligned) {
                emit32(ctx, sp_f3_i(3u, s, fop3, SP_FP, SPARC64_CONV_OFF));
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                if (!fits_simm13(imm + (int64_t)ins->width - 1)) {
                    enc_li64(ctx, SP_G1, (uint64_t)disp);
                    emit32(ctx, sp_f3_r(2u, SP_G1, 0x00u, base, SP_G1));
                    br  = SP_G1;
                    imm = 0;
                }
                for (uint8_t k = 0u; k < ins->width; ++k) {
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x01u /* ldub */, SP_FP, SPARC64_CONV_OFF + (int32_t)k));
                    emit32(ctx, sp_f3_i(3u, SP_G2, 0x05u /* stb */, br, (int32_t)(imm + (int64_t)k)));
                }
            } else {
                int64_t  imm = 0;
                uint32_t br  = enc_addr_g1(ctx, base, disp, &imm);
                emit32(ctx, sp_f3_i(3u, s, fop3, br, (int32_t)imm));
            }
            return true;
        }

        case MI_T2_ADD:
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR:
        case MI_T2_DIV: {
            uint32_t op3 = (ins->op == MI_T2_ADD) ? 0x00u
                         : (ins->op == MI_T2_AND) ? 0x01u
                         : (ins->op == MI_T2_OR)  ? 0x02u
                         : (ins->op == MI_T2_XOR) ? 0x03u
                         : (ins->is_signed ? 0x2Du /* sdivx */ : 0x0Du /* udivx */);
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[0].u.preg), op3,
                                gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg)));
            return true;
        }

        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR: {
            uint32_t op3 = (ins->op == MI_T2_SHL) ? 0x25u
                         : (ins->op == MI_T2_LSR) ? 0x26u : 0x27u;
            emit32(ctx, sp_shift_r(gp_num(ins->ops[0].u.preg), op3,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg),
                                   ins->width != 4u));
            return true;
        }

        case MI_T2_SUB: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t l = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    emit32(ctx, sp_f3_i(2u, d, 0x04u, l, (int32_t)imm));
                } else {
                    enc_li64(ctx, SP_G1, (uint64_t)imm);
                    emit32(ctx, sp_f3_r(2u, d, 0x04u, l, SP_G1));
                }
            } else {
                emit32(ctx, sp_f3_r(2u, d, 0x04u, l, gp_num(ins->ops[2].u.preg)));
            }
            return true;
        }

        case MI_T2_NEG:
            emit32(ctx, sp_f3_r(2u, gp_num(ins->ops[0].u.preg), 0x04u, SP_G0, gp_num(ins->ops[1].u.preg)));
            return true;

        case MI_T2_MUL: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t l = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t imm = ins->ops[2].u.imm;
                if (fits_simm13(imm)) {
                    emit32(ctx, sp_f3_i(2u, d, 0x09u, l, (int32_t)imm)); /* mulx */
                } else {
                    enc_li64(ctx, SP_G1, (uint64_t)imm);
                    emit32(ctx, sp_f3_r(2u, d, 0x09u, l, SP_G1));
                }
            } else {
                emit32(ctx, sp_f3_r(2u, d, 0x09u, l, gp_num(ins->ops[2].u.preg)));
            }
            return true;
        }

        case MI_T2_ADDI: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t s   = gp_num(ins->ops[1].u.preg);
            int64_t  imm = ins->ops[2].u.imm;
            if (imm == 0) {
                if (d != s) emit32(ctx, sp_mov_r(s, d));
            } else if (fits_simm13(imm)) {
                emit32(ctx, sp_f3_i(2u, d, 0x00u, s, (int32_t)imm));
            } else {
                enc_li64(ctx, SP_G1, (uint64_t)imm);
                emit32(ctx, sp_f3_r(2u, d, 0x00u, s, SP_G1));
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
            int64_t  imm = ins->ops[2].u.imm;
            if (fits_simm13(imm)) {
                emit32(ctx, sp_f3_i(2u, d, op3, s, (int32_t)imm));
            } else {
                enc_li64(ctx, SP_G1, (uint64_t)imm);
                emit32(ctx, sp_f3_r(2u, d, op3, s, SP_G1));
            }
            return true;
        }

        case MI_T2_SHLI: {
            bool is64 = (ins->width != 4u);
            emit32(ctx, sp_shift_i(gp_num(ins->ops[0].u.preg), 0x25u,
                                   gp_num(ins->ops[1].u.preg),
                                   (uint32_t)ins->ops[2].u.imm & (is64 ? 63u : 31u), is64));
            return true;
        }

        case MI_T2_LSRI: {
            bool is64 = (ins->width != 4u);
            emit32(ctx, sp_shift_i(gp_num(ins->ops[0].u.preg), 0x26u,
                                   gp_num(ins->ops[1].u.preg),
                                   (uint32_t)ins->ops[2].u.imm & (is64 ? 63u : 31u), is64));
            return true;
        }

        case MI_T2_ASRI: {
            bool is64 = (ins->width != 4u);
            emit32(ctx, sp_shift_i(gp_num(ins->ops[0].u.preg), 0x27u,
                                   gp_num(ins->ops[1].u.preg),
                                   (uint32_t)ins->ops[2].u.imm & (is64 ? 63u : 31u), is64));
            return true;
        }

        case MI_T2_EXT: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t s = gp_num(ins->ops[1].u.preg);
            if (ins->is_signed) {
                if (ins->width == 1u) {
                    emit32(ctx, sp_shift_i(d, 0x25u, s, 56u, true)); /* sllx s, 56, d */
                    emit32(ctx, sp_shift_i(d, 0x27u, d, 56u, true)); /* srax d, 56, d */
                } else if (ins->width == 2u) {
                    emit32(ctx, sp_shift_i(d, 0x25u, s, 48u, true)); /* sllx s, 48, d */
                    emit32(ctx, sp_shift_i(d, 0x27u, d, 48u, true)); /* srax d, 48, d */
                } else if (ins->width == 4u) {
                    emit32(ctx, sp_shift_i(d, 0x27u, s, 0u, false)); /* sra s, 0, d */
                } else if (d != s) {
                    emit32(ctx, sp_mov_r(s, d));
                }
            } else {
                if (ins->width == 1u) {
                    emit32(ctx, sp_f3_i(2u, d, 0x01u, s, 255));      /* and s, 255, d */
                } else if (ins->width == 2u) {
                    emit32(ctx, sp_shift_i(d, 0x25u, s, 48u, true)); /* sllx s, 48, d */
                    emit32(ctx, sp_shift_i(d, 0x26u, d, 48u, true)); /* srlx d, 48, d */
                } else if (ins->width == 4u) {
                    emit32(ctx, sp_shift_i(d, 0x26u, s, 0u, false)); /* srl s, 0, d */
                } else if (d != s) {
                    emit32(ctx, sp_mov_r(s, d));
                }
            }
            return true;
        }

        case MI_T2_CMP_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t a = gp_num(ins->ops[1].u.preg);
            uint32_t b = gp_num(ins->ops[2].u.preg);
            uint32_t c = sp_icond(ins->ops[3].u.cond);
            uint32_t cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            emit32(ctx, sp_cmp_r(a, b));
            emit32(ctx, sp_mov_i(0, d));
            emit32(ctx, sp_movcc_i(c, cc, 1, d));
            return true;
        }

        case MI_T2_CMPI_SET: {
            uint32_t d   = gp_num(ins->ops[0].u.preg);
            uint32_t a   = gp_num(ins->ops[1].u.preg);
            int64_t  imm = ins->ops[2].u.imm;
            uint32_t c   = sp_icond(ins->ops[3].u.cond);
            uint32_t cc  = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            if (fits_simm13(imm)) {
                emit32(ctx, sp_cmp_i(a, (int32_t)imm));
            } else {
                enc_li64(ctx, SP_G1, (uint64_t)imm);
                emit32(ctx, sp_cmp_r(a, SP_G1));
            }
            emit32(ctx, sp_mov_i(0, d));
            emit32(ctx, sp_movcc_i(c, cc, 1, d));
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
            emit32(ctx, sp_f3_i(2u, SP_G0, 0x11u, c, 255)); /* andcc c, 255, %g0 */
            if (d == tv) {
                emit32(ctx, sp_movcc_r(SP_ICOND_E, SP_CC_XCC, fv, d));
            } else if (d == fv) {
                emit32(ctx, sp_movcc_r(SP_ICOND_NE, SP_CC_XCC, tv, d));
            } else {
                emit32(ctx, sp_mov_r(fv, d));
                emit32(ctx, sp_movcc_r(SP_ICOND_NE, SP_CC_XCC, tv, d));
            }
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
            uint32_t sp_cc  = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            bool     tv_imm = (ins->ops[3].kind == MOP_IMM);
            bool     fv_imm = (ins->ops[4].kind == MOP_IMM);
            int64_t  tv_v   = tv_imm ? ins->ops[3].u.imm : 0;
            int64_t  fv_v   = fv_imm ? ins->ops[4].u.imm : 0;
            MPReg    tv_r   = tv_imm ? MREG_NONE : ins->ops[3].u.preg;
            MPReg    fv_r   = fv_imm ? MREG_NONE : ins->ops[4].u.preg;

            if ((!tv_imm && !fv_imm && tv_r == fv_r) || (tv_imm && fv_imm && tv_v == fv_v)) {
                if (tv_imm) enc_li64(ctx, d, (uint64_t)tv_v);
                else if (dr != tv_r) emit32(ctx, sp_mov_r(gp_num(tv_r), d));
                return true;
            }

            if (ins->ops[2].kind == MOP_IMM) {
                int64_t cimm = ins->ops[2].u.imm;
                if (fits_simm13(cimm)) {
                    emit32(ctx, sp_cmp_i(l, (int32_t)cimm));
                } else {
                    enc_li64(ctx, SP_G1, (uint64_t)cimm);
                    emit32(ctx, sp_cmp_r(l, SP_G1));
                }
            } else {
                emit32(ctx, sp_cmp_r(l, gp_num(ins->ops[2].u.preg)));
            }

            if (!tv_imm && dr == tv_r) {
                if (fv_imm) {
                    if (fits_simm11(fv_v)) {
                        emit32(ctx, sp_movcc_i(inv_enc, sp_cc, (int32_t)fv_v, d));
                    } else {
                        enc_li64(ctx, SP_G1, (uint64_t)fv_v);
                        emit32(ctx, sp_movcc_r(inv_enc, sp_cc, SP_G1, d));
                    }
                } else {
                    emit32(ctx, sp_movcc_r(inv_enc, sp_cc, gp_num(fv_r), d));
                }
            } else if (!fv_imm && dr == fv_r) {
                if (tv_imm) {
                    if (fits_simm11(tv_v)) {
                        emit32(ctx, sp_movcc_i(cc_enc, sp_cc, (int32_t)tv_v, d));
                    } else {
                        enc_li64(ctx, SP_G1, (uint64_t)tv_v);
                        emit32(ctx, sp_movcc_r(cc_enc, sp_cc, SP_G1, d));
                    }
                } else {
                    emit32(ctx, sp_movcc_r(cc_enc, sp_cc, gp_num(tv_r), d));
                }
            } else {
                if (fv_imm) enc_li64(ctx, d, (uint64_t)fv_v);
                else        emit32(ctx, sp_mov_r(gp_num(fv_r), d));
                if (tv_imm) {
                    if (fits_simm11(tv_v)) {
                        emit32(ctx, sp_movcc_i(cc_enc, sp_cc, (int32_t)tv_v, d));
                    } else {
                        enc_li64(ctx, SP_G1, (uint64_t)tv_v);
                        emit32(ctx, sp_movcc_r(cc_enc, sp_cc, SP_G1, d));
                    }
                } else {
                    emit32(ctx, sp_movcc_r(cc_enc, sp_cc, gp_num(tv_r), d));
                }
            }
            return true;
        }

        case MI_T2_FSELECT: {
            bool     is_d = (ins->width == 8u);
            MPReg    dr   = ins->ops[0].u.preg;
            MPReg    tvr  = ins->ops[2].u.preg;
            MPReg    fvr  = ins->ops[3].u.preg;
            uint32_t d    = fp_enc(dr, is_d);
            uint32_t c    = gp_num(ins->ops[1].u.preg);
            uint32_t tv   = fp_enc(tvr, is_d);
            uint32_t fv   = fp_enc(fvr, is_d);
            uint32_t fmov_opf = is_d ? 0x002u : 0x001u;
            if (tvr == fvr) {
                if (dr != tvr) emit32(ctx, sp_fpop1(d, 0u, fmov_opf, tv));
                return true;
            }
            emit32(ctx, sp_f3_i(2u, SP_G0, 0x11u, c, 255)); /* andcc c, 255, %g0 */
            if (dr == tvr) {
                emit32(ctx, sp_fmovcc(SP_ICOND_E, is_d, fv, d));
            } else if (dr == fvr) {
                emit32(ctx, sp_fmovcc(SP_ICOND_NE, is_d, tv, d));
            } else {
                emit32(ctx, sp_fpop1(d, 0u, fmov_opf, fv));
                emit32(ctx, sp_fmovcc(SP_ICOND_NE, is_d, tv, d));
            }
            return true;
        }

        case MI_T2_LOAD_IMM_FP: {
            bool     is_d = (ins->width == 8u);
            uint32_t csym = pool_get_sym(ctx, (uint64_t)ins->ops[1].u.imm, ins->width);
            enc_sym_addr(ctx, SP_G1, csym, 0);
            emit32(ctx, sp_f3_i(3u, fp_enc(ins->ops[0].u.preg, is_d),
                                is_d ? 0x23u : 0x20u, SP_G1, 0));
            return true;
        }

        case MI_T2_VMOV_F: {
            bool     is_d = (ins->width == 8u);
            MPReg    dr   = ins->ops[0].u.preg;
            MPReg    sr   = ins->ops[1].u.preg;
            if (dr != sr) {
                emit32(ctx, sp_fpop1(fp_enc(dr, is_d), 0u, is_d ? 0x002u : 0x001u, fp_enc(sr, is_d)));
            }
            return true;
        }

        case MI_T2_VMOV_S2G: {
            bool     is_d = (ins->width == 8u);
            uint32_t d    = gp_num(ins->ops[0].u.preg);
            uint32_t s    = fp_enc(ins->ops[1].u.preg, is_d);
            emit32(ctx, sp_f3_i(3u, s, is_d ? 0x27u : 0x24u, SP_FP, SPARC64_CONV_OFF));
            emit32(ctx, sp_f3_i(3u, d, is_d ? 0x0Bu : 0x00u, SP_FP, SPARC64_CONV_OFF));
            return true;
        }

        case MI_T2_VMOV_G2S: {
            bool     is_d = (ins->width == 8u);
            uint32_t d    = fp_enc(ins->ops[0].u.preg, is_d);
            uint32_t s    = gp_num(ins->ops[1].u.preg);
            emit32(ctx, sp_f3_i(3u, s, is_d ? 0x0Eu : 0x04u, SP_FP, SPARC64_CONV_OFF));
            emit32(ctx, sp_f3_i(3u, d, is_d ? 0x23u : 0x20u, SP_FP, SPARC64_CONV_OFF));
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
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, is_d),
                                 fp_enc(ins->ops[1].u.preg, is_d),
                                 opf,
                                 fp_enc(ins->ops[2].u.preg, is_d)));
            return true;
        }

        case MI_T2_FNEG: {
            bool is_d = (ins->width == 8u);
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, is_d), 0u,
                                 is_d ? 0x006u : 0x005u, fp_enc(ins->ops[1].u.preg, is_d)));
            return true;
        }

        case MI_T2_FABS: {
            bool is_d = (ins->width == 8u);
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, is_d), 0u,
                                 is_d ? 0x00Au : 0x009u, fp_enc(ins->ops[1].u.preg, is_d)));
            return true;
        }

        case MI_T2_FSQRT: {
            bool is_d = (ins->width == 8u);
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, is_d), 0u,
                                 is_d ? 0x02Au : 0x029u, fp_enc(ins->ops[1].u.preg, is_d)));
            return true;
        }

        case MI_T2_FCVT_F2F: {
            bool to_d = (ins->width == 8u);
            emit32(ctx, sp_fpop1(fp_enc(ins->ops[0].u.preg, to_d), 0u,
                                 to_d ? 0x0C9u /* fstod */ : 0x0C6u /* fdtos */,
                                 fp_enc(ins->ops[1].u.preg, !to_d)));
            return true;
        }

        case MI_T2_FCVT_I2F: {
            bool     is_d = (ins->width == 8u);
            uint32_t d    = fp_enc(ins->ops[0].u.preg, is_d);
            uint32_t s    = gp_num(ins->ops[1].u.preg);
            uint32_t fxt  = is_d ? 0x088u /* fxtod */ : 0x084u /* fxtos */;
            if (ins->is_signed) {
                emit32(ctx, sp_f3_i(3u, s, 0x0Eu /* stx */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_f3_i(3u, 30u /* %f30 */, 0x23u /* ldd */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_fpop1(d, 0u, fxt, 30u));
            } else {
                emit32(ctx, sp_cmp_i(s, 0));
                uint64_t br_hi = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_L, SP_CC_XCC, 0));
                emit32(ctx, SP_NOP);

                emit32(ctx, sp_f3_i(3u, s, 0x0Eu /* stx */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_f3_i(3u, 30u, 0x23u /* ldd */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_fpop1(d, 0u, fxt, 30u));
                uint64_t ba_done = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, SP_NOP);

                patch_disp19(ctx, br_hi, cur_pos(ctx));
                emit32(ctx, sp_shift_i(SP_G1, 0x26u, s, 1u, true));  /* srlx s, 1, %g1 */
                emit32(ctx, sp_f3_i(2u, SP_G2, 0x01u, s, 1));        /* and s, 1, %g2 */
                emit32(ctx, sp_f3_r(2u, SP_G1, 0x02u, SP_G1, SP_G2)); /* or %g1, %g2, %g1 */
                emit32(ctx, sp_f3_i(3u, SP_G1, 0x0Eu /* stx */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_f3_i(3u, 30u, 0x23u /* ldd */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_fpop1(d, 0u, fxt, 30u));
                emit32(ctx, sp_fpop1(d, d, is_d ? 0x042u : 0x041u, d)); /* fadd{d,s} d, d, d */

                patch_disp22(ctx, ba_done, cur_pos(ctx));
            }
            return true;
        }

        case MI_T2_FCVT_F2I: {
            uint32_t     d     = gp_num(ins->ops[0].u.preg);
            bool         src_d = (ins->aux_width == 8u);
            uint32_t     s     = fp_enc(ins->ops[1].u.preg, src_d);
            uint8_t      dw    = ins->width;
            PirFptoiMode mode  = (PirFptoiMode)ins->aux_id;

            if (src_d) emit32(ctx, sp_fpop1(30u, 0u, 0x002u /* fmovd */, s));
            else       emit32(ctx, sp_fpop1(30u, 0u, 0x0C9u /* fstod */, s));

            uint64_t done_ba[4];
            uint32_t n_done = 0u;

            if (mode != PIR_FPTOI_UNSAFE) {
                PirFptoiBounds b = pir_isel_fptoi_bounds(ins->is_signed, dw);
                uint32_t sym_min = pool_get_sym(ctx, b.lo_f64_bits, 8u);
                uint32_t sym_max = pool_get_sym(ctx, b.hi_f64_bits, 8u);

                emit32(ctx, sp_fcmp(true, 30u, 30u));
                uint64_t br_nan = cur_pos(ctx);
                emit32(ctx, sp_fbpfcc(SP_FCOND_U, 0));
                emit32(ctx, SP_NOP);

                enc_sym_addr(ctx, SP_G1, sym_min, 0);
                emit32(ctx, sp_f3_i(3u, 28u /* %f28 */, 0x23u /* ldd */, SP_G1, 0));
                emit32(ctx, sp_fcmp(true, 30u, 28u));
                uint64_t br_min = cur_pos(ctx);
                emit32(ctx, sp_fbpfcc(b.lo_use_lt ? SP_FCOND_L : SP_FCOND_LE, 0));
                emit32(ctx, SP_NOP);

                enc_sym_addr(ctx, SP_G1, sym_max, 0);
                emit32(ctx, sp_f3_i(3u, 28u, 0x23u /* ldd */, SP_G1, 0));
                emit32(ctx, sp_fcmp(true, 30u, 28u));
                uint64_t br_max = cur_pos(ctx);
                emit32(ctx, sp_fbpfcc(SP_FCOND_GE, 0));
                emit32(ctx, SP_NOP);

                uint64_t ba_ok = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, SP_NOP);

                patch_disp19(ctx, br_nan, cur_pos(ctx));
                if (mode == PIR_FPTOI_TRAP) {
                    emit32(ctx, SP_TA5);
                } else {
                    emit32(ctx, sp_mov_i(0, d));
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                patch_disp19(ctx, br_min, cur_pos(ctx));
                if (mode == PIR_FPTOI_TRAP) {
                    emit32(ctx, SP_TA5);
                } else {
                    enc_li64(ctx, d, b.sat_min);
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                patch_disp19(ctx, br_max, cur_pos(ctx));
                if (mode == PIR_FPTOI_TRAP) {
                    emit32(ctx, SP_TA5);
                } else {
                    enc_li64(ctx, d, b.sat_max);
                    done_ba[n_done++] = cur_pos(ctx);
                    emit32(ctx, sp_ba(0));
                    emit32(ctx, SP_NOP);
                }

                patch_disp22(ctx, ba_ok, cur_pos(ctx));
            }

            if (!ins->is_signed && dw == 8u) {
                uint32_t sym_63 = pool_get_sym(ctx, UINT64_C(0x43E0000000000000), 8u);
                enc_sym_addr(ctx, SP_G1, sym_63, 0);
                emit32(ctx, sp_f3_i(3u, 28u, 0x23u /* ldd */, SP_G1, 0));
                emit32(ctx, sp_fcmp(true, 30u, 28u));
                uint64_t br_big = cur_pos(ctx);
                emit32(ctx, sp_fbpfcc(SP_FCOND_GE, 0));
                emit32(ctx, SP_NOP);

                emit32(ctx, sp_fpop1(30u, 0u, 0x082u /* fdtox */, 30u));
                emit32(ctx, sp_f3_i(3u, 30u, 0x27u /* std */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_f3_i(3u, d, 0x0Bu /* ldx */, SP_FP, SPARC64_CONV_OFF));
                done_ba[n_done++] = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, SP_NOP);

                patch_disp19(ctx, br_big, cur_pos(ctx));
                emit32(ctx, sp_fpop1(30u, 30u, 0x046u /* fsubd */, 28u));
                emit32(ctx, sp_fpop1(30u, 0u, 0x082u /* fdtox */, 30u));
                emit32(ctx, sp_f3_i(3u, 30u, 0x27u /* std */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_f3_i(3u, d, 0x0Bu /* ldx */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_mov_i(1, SP_G1));
                emit32(ctx, sp_shift_i(SP_G1, 0x25u, SP_G1, 63u, true)); /* sllx %g1, 63, %g1 */
                emit32(ctx, sp_f3_r(2u, d, 0x03u, d, SP_G1));            /* xor d, %g1, d */
            } else {
                emit32(ctx, sp_fpop1(30u, 0u, 0x082u /* fdtox */, 30u));
                emit32(ctx, sp_f3_i(3u, 30u, 0x27u /* std */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_f3_i(3u, d, 0x0Bu /* ldx */, SP_FP, SPARC64_CONV_OFF));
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
            uint32_t a    = fp_enc(ins->ops[1].u.preg, is_d);
            uint32_t b    = fp_enc(ins->ops[2].u.preg, is_d);
            uint32_t fc   = sp_fcond(ins->ops[3].u.cond, ins->aux_id);
            emit32(ctx, sp_fcmp(is_d, a, b));
            uint64_t br_pos = cur_pos(ctx);
            emit32(ctx, sp_fbpfcc(fc, 0));
            emit32(ctx, sp_mov_i(1, d)); /* delay slot: executed before branch */
            emit32(ctx, sp_mov_i(0, d)); /* skipped if taken */
            patch_disp19(ctx, br_pos, cur_pos(ctx));
            return true;
        }

        case MI_T2_B:
            enc_ba_block(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_T2_BC: {
            uint32_t a = gp_num(ins->ops[0].u.preg);
            uint32_t b = gp_num(ins->ops[1].u.preg);
            uint32_t c = sp_icond(ins->ops[2].u.cond);
            uint32_t cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            emit32(ctx, sp_cmp_r(a, b));
            enc_bpcc_block(ctx, c, cc, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_BCI: {
            uint32_t a   = gp_num(ins->ops[0].u.preg);
            int64_t  imm = ins->ops[1].u.imm;
            uint32_t c   = sp_icond(ins->ops[2].u.cond);
            uint32_t cc  = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            if (fits_simm13(imm)) {
                emit32(ctx, sp_cmp_i(a, (int32_t)imm));
            } else {
                enc_li64(ctx, SP_G1, (uint64_t)imm);
                emit32(ctx, sp_cmp_r(a, SP_G1));
            }
            enc_bpcc_block(ctx, c, cc, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_FBC: {
            bool     is_d = (ins->width == 8u);
            uint32_t a    = fp_enc(ins->ops[0].u.preg, is_d);
            uint32_t b    = fp_enc(ins->ops[1].u.preg, is_d);
            uint32_t fc   = sp_fcond(ins->ops[2].u.cond, ins->aux_id);
            emit32(ctx, sp_fcmp(is_d, a, b));
            enc_fbpfcc_block(ctx, fc, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            uint32_t r = gp_num(ins->ops[0].u.preg);
            uint32_t c = (ins->op == MI_T2_BR_NZ) ? SP_ICOND_NE : SP_ICOND_E;
            uint32_t cc = (ins->width == 4u) ? SP_CC_ICC : SP_CC_XCC;
            emit32(ctx, sp_cmp_i(r, 0));
            enc_bpcc_block(ctx, c, cc, redir_blk(ctx, ins->ops[1].u.block_id));
            return true;
        }

        case MI_T2_SWITCH_TBL: {
            uint32_t       idx    = gp_num(ins->ops[0].u.preg);
            uint32_t       jtid   = ins->ops[1].u.jtable_id;
            const MJTable *jt     = &mf->jtables.data[jtid];
            uint32_t jt_sym = (jtid < ctx->jt_count) ? ctx->jt_syms[jtid] : UINT32_MAX;
            if (jt_sym == UINT32_MAX) {
                uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
                pir_obj_sec_align(ctx->obj, ro_sec, 8u);
                uint64_t jt_off = ctx->obj->secs[ro_sec].len;
                char jt_name[64];
                snprintf(jt_name, sizeof(jt_name), ".Ljt_%u_%u", ctx->cur_fn_idx, jtid);
                jt_sym = pir_obj_define_sym(ctx->obj, jt_name, true, ro_sec, jt_off,
                                            (uint64_t)jt->num_entries * 8u,
                                            PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    uint64_t ep = ctx->obj->secs[ro_sec].len;
                    pir_obj_emit_u64_be(ctx->obj, ro_sec, 0u);
                    add_fixup(ctx, SP64_FIX_JT_ABS64, ro_sec, ep, redir_blk(ctx, jt->targets[e]));
                }
                if (jtid < ctx->jt_count) ctx->jt_syms[jtid] = jt_sym;
            }
            enc_sym_addr(ctx, SP_G1, jt_sym, 0);
            emit32(ctx, sp_shift_i(SP_G2, 0x25u, idx, 3u, true));      /* sllx idx, 3, %g2 */
            emit32(ctx, sp_f3_r(3u, SP_G1, 0x0Bu, SP_G1, SP_G2));      /* ldx [%g1+%g2], %g1 */
            emit32(ctx, sp_f3_r(2u, SP_G0, 0x38u, SP_G1, SP_G0));      /* jmp %g1 */
            emit32(ctx, SP_NOP);
            return true;
        }

        case MI_T2_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t p   = cur_pos(ctx);
            emit32(ctx, 0x40000000u); /* call 0 */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p, sym, R_SPARC_WDISP30, 0);
            emit32(ctx, SP_NOP);
            return true;
        }

        case MI_T2_CALL_IND:
            emit32(ctx, sp_f3_r(2u, SP_O7, 0x38u, gp_num(ins->ops[0].u.preg), SP_G0)); /* jmpl rs, %o7 */
            emit32(ctx, SP_NOP);
            return true;

        case MI_T2_DMB:
            emit32(ctx, SP_MEMBAR);
            return true;

        case MI_T2_ATOMIC_RMW: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t p  = gp_num(ins->ops[1].u.preg);
            uint32_t v  = gp_num(ins->ops[2].u.preg);
            uint32_t op = ins->aux_id;
            emit32(ctx, SP_MEMBAR);
            if (ins->width == 8u) {
                uint64_t l_retry = cur_pos(ctx);
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x0Bu /* ldx */, p, 0));
                if (op == 0u)      emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G2, v));
                else if (op == 1u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_G2, v));
                else if (op == 2u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x01u, SP_G2, v));
                else if (op == 3u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G2, v));
                else if (op == 4u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x03u, SP_G2, v));
                else               emit32(ctx, sp_mov_r(v, SP_G3));
                emit32(ctx, sp_cas(true, p, SP_G2, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_NE, SP_CC_XCC, 0));
                patch_disp19(ctx, br_pos, l_retry);
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_mov_r(SP_G2, d));
            } else if (ins->width == 4u) {
                uint64_t l_retry = cur_pos(ctx);
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x00u /* lduw */, p, 0));
                if (op == 0u)      emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G2, v));
                else if (op == 1u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_G2, v));
                else if (op == 2u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x01u, SP_G2, v));
                else if (op == 3u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G2, v));
                else if (op == 4u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x03u, SP_G2, v));
                else               emit32(ctx, sp_mov_r(v, SP_G3));
                emit32(ctx, sp_cas(false, p, SP_G2, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_NE, SP_CC_ICC, 0));
                patch_disp19(ctx, br_pos, l_retry);
                emit32(ctx, SP_NOP);
                emit32(ctx, sp_shift_i(d, 0x26u, SP_G2, 0u, false)); /* srl %g2, 0, d */
            } else {
                bool is_byte = (ins->width == 1u);
                emit32(ctx, sp_f3_i(2u, SP_G1, 0x05u /* andn */, p, 3));
                emit32(ctx, sp_f3_i(2u, SP_G4, 0x01u /* and */, p, 3));
                emit32(ctx, sp_mov_i((int32_t)(4u - ins->width), SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G4, 0x04u /* sub */, SP_G2, SP_G4));
                emit32(ctx, sp_shift_i(SP_G4, 0x25u, SP_G4, 3u, true)); /* sllx %g4, 3, %g4 */

                uint64_t l_retry = cur_pos(ctx);
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x00u /* lduw */, SP_G1, 0));
                emit32(ctx, sp_shift_r(SP_G3, 0x26u, SP_G2, SP_G4, false)); /* srl %g2, %g4, %g3 */
                if (is_byte) {
                    emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, SP_G3, 255));
                } else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 48u, true));
                }
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x04u /* stw */, SP_FP, SPARC64_CONV_OFF));
                if (op == 0u)      emit32(ctx, sp_f3_r(2u, SP_G3, 0x00u, SP_G3, v));
                else if (op == 1u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x04u, SP_G3, v));
                else if (op == 2u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x01u, SP_G3, v));
                else if (op == 3u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u, SP_G3, v));
                else if (op == 4u) emit32(ctx, sp_f3_r(2u, SP_G3, 0x03u, SP_G3, v));
                else               emit32(ctx, sp_mov_r(v, SP_G3));
                if (is_byte) {
                    emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, SP_G3, 255));
                } else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 48u, true));
                }
                emit32(ctx, sp_shift_r(SP_G3, 0x25u, SP_G3, SP_G4, false)); /* sll %g3, %g4, %g3 */
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x04u /* stw */, SP_FP, SPARC64_CONV_OFF + 4));
                if (is_byte) {
                    emit32(ctx, sp_mov_i(255, SP_G2));
                } else {
                    emit32(ctx, sp_sethi(64u, SP_G2));
                    emit32(ctx, sp_f3_i(2u, SP_G2, 0x04u, SP_G2, 1));
                }
                emit32(ctx, sp_shift_r(SP_G2, 0x25u, SP_G2, SP_G4, false)); /* sll %g2, %g4, %g2 */
                emit32(ctx, sp_f3_i(3u, SP_G4, 0x00u /* lduw */, SP_FP, SPARC64_CONV_OFF + 4));
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x05u /* andn */, SP_G4, SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u /* or */, SP_G2, SP_G3));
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
                emit32(ctx, sp_shift_i(SP_G4, 0x25u, SP_G4, 3u, true)); /* delay slot: sllx %g4, 3, %g4 */

                patch_disp19(ctx, br_ok, cur_pos(ctx));
                emit32(ctx, sp_f3_i(3u, d, 0x00u /* lduw */, SP_FP, SPARC64_CONV_OFF));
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
            emit32(ctx, SP_MEMBAR);
            if (ins->width == 8u) {
                emit32(ctx, sp_mov_r(des_r, SP_G3));
                emit32(ctx, sp_mov_r(exp_r, SP_G2));
                emit32(ctx, sp_cas(true, p, SP_G2, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                emit32(ctx, sp_mov_r(SP_G3, old_r));
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_E, SP_CC_XCC, 0));
                emit32(ctx, sp_mov_i(1, ok_r)); /* delay slot */
                emit32(ctx, sp_mov_i(0, ok_r));
                patch_disp19(ctx, br_pos, cur_pos(ctx));
            } else if (ins->width == 4u) {
                emit32(ctx, sp_shift_i(SP_G3, 0x26u, des_r, 0u, false)); /* srl des, 0, %g3 */
                emit32(ctx, sp_shift_i(SP_G2, 0x26u, exp_r, 0u, false)); /* srl exp, 0, %g2 */
                emit32(ctx, sp_cas(false, p, SP_G2, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G2));
                emit32(ctx, sp_shift_i(old_r, 0x26u, SP_G3, 0u, false)); /* srl %g3, 0, old */
                uint64_t br_pos = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_E, SP_CC_ICC, 0));
                emit32(ctx, sp_mov_i(1, ok_r)); /* delay slot */
                emit32(ctx, sp_mov_i(0, ok_r));
                patch_disp19(ctx, br_pos, cur_pos(ctx));
            } else {
                bool is_byte = (ins->width == 1u);
                emit32(ctx, sp_f3_i(2u, SP_G1, 0x05u /* andn */, p, 3));
                uint64_t l_retry = cur_pos(ctx);
                emit32(ctx, sp_f3_i(2u, SP_G4, 0x01u /* and */, p, 3));
                emit32(ctx, sp_mov_i((int32_t)(4u - ins->width), SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G4, 0x04u /* sub */, SP_G2, SP_G4));
                emit32(ctx, sp_shift_i(SP_G4, 0x25u, SP_G4, 3u, true));
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x00u /* lduw */, SP_G1, 0));
                emit32(ctx, sp_f3_i(3u, SP_G2, 0x04u /* stw */, SP_FP, SPARC64_CONV_OFF + 4));
                emit32(ctx, sp_shift_r(SP_G3, 0x26u, SP_G2, SP_G4, false)); /* srl %g2, %g4, %g3 */
                if (is_byte) {
                    emit32(ctx, sp_f3_i(2u, SP_G3, 0x01u, SP_G3, 255));
                    emit32(ctx, sp_f3_i(2u, SP_G2, 0x01u, exp_r, 255));
                } else {
                    emit32(ctx, sp_shift_i(SP_G3, 0x25u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G3, 0x26u, SP_G3, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G2, 0x25u, exp_r, 48u, true));
                    emit32(ctx, sp_shift_i(SP_G2, 0x26u, SP_G2, 48u, true));
                }
                emit32(ctx, sp_f3_i(3u, SP_G3, 0x04u /* stw */, SP_FP, SPARC64_CONV_OFF));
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
                emit32(ctx, sp_shift_r(SP_G3, 0x25u, SP_G3, SP_G4, false)); /* sll %g3, %g4, %g3 */
                emit32(ctx, sp_shift_r(SP_G2, 0x25u, SP_G2, SP_G4, false)); /* sll %g2, %g4, %g2 */
                emit32(ctx, sp_f3_i(3u, SP_G4, 0x00u /* lduw */, SP_FP, SPARC64_CONV_OFF + 4));
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x05u /* andn */, SP_G4, SP_G2));
                emit32(ctx, sp_f3_r(2u, SP_G3, 0x02u /* or */, SP_G2, SP_G3));
                emit32(ctx, sp_cas(false, SP_G1, SP_G4, SP_G3));
                emit32(ctx, sp_cmp_r(SP_G3, SP_G4));
                uint64_t br_retry = cur_pos(ctx);
                emit32(ctx, sp_bpcc(SP_ICOND_NE, SP_CC_ICC, 0));
                patch_disp19(ctx, br_retry, l_retry);
                emit32(ctx, SP_NOP);

                emit32(ctx, sp_f3_i(3u, old_r, 0x00u /* lduw */, SP_FP, SPARC64_CONV_OFF));
                uint64_t ba_done = cur_pos(ctx);
                emit32(ctx, sp_ba(0));
                emit32(ctx, sp_mov_i(1, ok_r)); /* delay slot */

                patch_disp19(ctx, br_fail, cur_pos(ctx));
                emit32(ctx, sp_f3_i(3u, old_r, 0x00u /* lduw */, SP_FP, SPARC64_CONV_OFF));
                emit32(ctx, sp_mov_i(0, ok_r));

                patch_disp22(ctx, ba_done, cur_pos(ctx));
            }
            emit32(ctx, SP_MEMBAR);
            return true;
        }

        case MI_T2_ADJ_SP: {
            uint32_t d  = gp_num(ins->ops[0].u.preg);
            uint32_t s  = gp_num(ins->ops[1].u.preg);
            uint64_t al = (uint64_t)ins->ops[2].u.imm;
            if (al < 16u) al = 16u;
            uint64_t biased_out = (uint64_t)ins->aux_id;
            enc_li64(ctx, SP_G1, al - 1u);
            emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u /* add */, s, SP_G1));
            emit32(ctx, sp_f3_r(2u, SP_G2, 0x05u /* andn */, SP_G2, SP_G1));
            if (al > 16u) {
                enc_li64(ctx, SP_G1, al);
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u /* add */, SP_G2, SP_G1));
            }
            emit32(ctx, sp_f3_r(2u, SP_SP, 0x04u /* sub */, SP_SP, SP_G2));
            if (fits_simm13((int64_t)biased_out)) {
                emit32(ctx, sp_f3_i(2u, d, 0x00u /* add */, SP_SP, (int32_t)biased_out));
            } else {
                enc_li64(ctx, SP_G1, biased_out);
                emit32(ctx, sp_f3_r(2u, d, 0x00u /* add */, SP_SP, SP_G1));
            }
            if (al > 16u) {
                enc_li64(ctx, SP_G1, al - 1u);
                emit32(ctx, sp_f3_r(2u, d, 0x00u /* add */, d, SP_G1));
                emit32(ctx, sp_f3_r(2u, d, 0x05u /* andn */, d, SP_G1));
            }
            return true;
        }

        case MI_VA_START: {
            uint32_t ap     = gp_num(ins->ops[0].u.preg);
            int64_t  va_off = ins->ops[1].u.imm;
            if (fits_simm13(va_off)) {
                emit32(ctx, sp_f3_i(2u, SP_G2, 0x00u /* add */, SP_FP, (int32_t)va_off));
            } else {
                enc_li64(ctx, SP_G1, (uint64_t)va_off);
                emit32(ctx, sp_f3_r(2u, SP_G2, 0x00u /* add */, SP_FP, SP_G1));
            }
            emit32(ctx, sp_f3_i(3u, SP_G2, 0x0Eu /* stx */, ap, 0));
            return true;
        }

        case MI_T2_TRAP:
            emit32(ctx, SP_TA5);
            return true;

        default:
            return false;
    }
}

/* ---- Emitter Vtable ---- */

static PirObjSymBind sparc64_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool sparc64_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                    const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Sparc64EncCtx *ctx = (Sparc64EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool sparc64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Sparc64EncCtx *ctx = (Sparc64EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;
    ctx->pool_len   = 0u;

    /* Conservative word count estimate to decide whether BPcc/FBPfcc (±1 MiB) need relaxation */
    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            switch ((unsigned)blk->insts.data[j].op) {
                case MI_T2_ATOMIC_RMW: total_words += 44u; break;
                case MI_T2_ATOMIC_CAS: total_words += 48u; break;
                case MI_T2_FCVT_F2I:   total_words += 64u; break;
                case MI_T2_FCVT_I2F:   total_words += 20u; break;
                case MI_T2_LD:
                case MI_T2_ST:
                case MI_T2_VLD:
                case MI_T2_VST:        total_words += 32u; break;
                case MI_T2_ADJ_SP:     total_words += 24u; break;
                case MI_T2_LI:
                case MI_T2_CMP_SELECT: total_words += 16u; break;
                default:               total_words += 8u;  break;
            }
        }
    }
    ctx->need_branch_relax = (total_words > 200000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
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

    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, sparc64_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t jt_base_sym = fn_sym;
    if (mf->jtables.len > 0u) {
        char base_name[64];
        snprintf(base_name, sizeof(base_name), ".Lfn_jt_%u", mf->fn_index);
        jt_base_sym = pir_obj_define_sym(ctx->obj, base_name, true, ctx->cur_sec,
                                         fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
    }

    uint64_t *blk_off = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();
    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)malloc((size_t)ctx->jt_count * sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();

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
            ctx->pool_len          = 0u;
            ctx->need_branch_relax = true;
        }
        for (uint32_t j = 0u; j < ctx->jt_count; ++j) ctx->jt_syms[j] = UINT32_MAX;
        ctx->fix_len = 0u;
        ok = true;

        for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
            if (b > 0u && blk_skip && blk_skip[b]) continue;
            blk_off[b] = cur_pos(ctx);
            uint32_t next_live = UINT32_MAX;
            for (uint32_t nb = b + 1u; nb < mf->blocks.len; ++nb) {
                if (!blk_skip || !blk_skip[nb]) {
                    next_live = nb;
                    break;
                }
            }
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (j + 1u == blk->insts.len && ins->op == MI_T2_B
                    && redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                    continue;
                }
                ok = encode_inst(ctx, mf, ins);
            }
        }

        /* Resolve intra-function branches and .rodata jump-table entries */
        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
            const Sp64Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = blk_off[fx->target_b];
            if (fx->kind == SP64_FIX_BA22) {
                int64_t dw = ((int64_t)dst - (int64_t)fx->pos) / 4;
                if (dw < -2097152 || dw > 2097151) {
                    ok = false;
                    break;
                }
                patch_disp22(ctx, fx->pos, dst);
            } else if (fx->kind == SP64_FIX_BP19) {
                int64_t dw = ((int64_t)dst - (int64_t)fx->pos) / 4;
                if (dw < -262144 || dw > 262143) {
                    if (!ctx->need_branch_relax && attempt == 0) {
                        need_retry = true;
                        break;
                    }
                    ok = false;
                    break;
                }
                patch_disp19(ctx, fx->pos, dst);
            } else if (fx->kind == SP64_FIX_JT_ABS64) {
                int64_t add = (int64_t)(dst - fn_start);
                pir_obj_add_reloc(ctx->obj, fx->sec_idx, fx->pos, jt_base_sym, PIR_REL_ABS64, add);
            }
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(ctx->jt_syms);
    ctx->jt_syms  = NULL;
    ctx->jt_count = 0u;
    free(blk_off);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool sparc64_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                     const PirTargetSpec *target) {
    Sparc64EncCtx *ctx = (Sparc64EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool sparc64_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                    const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    Sparc64EncCtx *ctx = (Sparc64EncCtx *)em->ctx;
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

void pir_sparc64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Sparc64EncCtx *ctx = (Sparc64EncCtx *)calloc(1u, sizeof(Sparc64EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = sparc64_obj_emit_header;
    em->emit_function      = sparc64_obj_emit_function;
    em->emit_globals       = sparc64_obj_emit_globals;
    em->emit_module_footer = sparc64_obj_emit_footer;
}
