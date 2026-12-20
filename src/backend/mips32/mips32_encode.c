/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * MIPS 32-bit (MIPS32r2 BE & LE, O32 ABI, CP1 FPU) Direct ELF32 Machine-Code Encoder.
 *
 * Targets ELF32 SHT_REL (implicit addends encoded in the instruction words) for both
 * Big-Endian (`mips-*`) and Little-Endian (`mipsel-*`), matching `mips32_asm.c`
 * semantics with explicit branch/jump delay-slot `nop`s, branch relaxation,
 * CP1 IEEE-754 FPU (`$f0..$f30` even pairs), `.rodata` f64 literal pool,
 * PC/table-relative switch jump tables, `ll`/`sc`+`sync` atomics, and Linux LE TLS.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/mips32/mips32_common.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard MIPS32 ELF32 SHT_REL relocation types */
#define R_MIPS_32             2u
#define R_MIPS_26             4u
#define R_MIPS_HI16           5u
#define R_MIPS_LO16           6u
#define R_MIPS_TLS_TPREL_HI16 49u
#define R_MIPS_TLS_TPREL_LO16 50u

typedef enum {
    M32_FIX_BR16 = 0,
    M32_FIX_J26,
    M32_FIX_JT_ENTRY,
} M32FixKind;

typedef struct {
    M32FixKind kind;
    uint64_t   pos;
    uint32_t   target_b;
    uint64_t   jt_base;
} M32Fixup;

typedef struct {
    uint64_t bits;
    uint32_t sym_idx;
} M32F64Const;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                 need_branch_relax;
    M32Fixup            *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
    M32F64Const         *f64_pool;
    uint32_t             f64_len;
    uint32_t             f64_cap;
} Mips32EncCtx;

static uint32_t rnum(MPReg p) { return mips_reg_num(p) & 31u; }
static uint32_t redir_blk(const Mips32EncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const Mips32EncCtx *ctx) { return ctx->obj->secs[ctx->cur_sec].len; }
static void emit32(Mips32EncCtx *ctx, uint32_t w) { pir_obj_emit_u32(ctx->obj, ctx->cur_sec, w); }

static void patch32(Mips32EncCtx *ctx, uint64_t pos, uint32_t w) {
    if (ctx->target->is_big_endian) pir_obj_patch_u32_be(ctx->obj, ctx->cur_sec, pos, w);
    else                            pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, pos, w);
}

static uint32_t read32(const Mips32EncCtx *ctx, uint64_t pos) {
    const uint8_t *p = ctx->obj->secs[ctx->cur_sec].data + pos;
    if (ctx->target->is_big_endian) {
        return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) | ((uint32_t)p[2] << 8u) | (uint32_t)p[3];
    }
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static void add_fixup(Mips32EncCtx *ctx, M32FixKind k, uint64_t pos, uint32_t target_b, uint64_t jt_base) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        M32Fixup *nf = (M32Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(M32Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    M32Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->jt_base  = jt_base;
}

static uint32_t get_or_add_f64_const(Mips32EncCtx *ctx, uint64_t bits) {
    for (uint32_t i = 0u; i < ctx->f64_len; ++i) {
        if (ctx->f64_pool[i].bits == bits) return ctx->f64_pool[i].sym_idx;
    }
    if (ctx->f64_len == ctx->f64_cap) {
        uint32_t nc = ctx->f64_cap ? ctx->f64_cap * 2u : 16u;
        M32F64Const *np = (M32F64Const *)realloc(ctx->f64_pool, (size_t)nc * sizeof(M32F64Const));
        if (!np) abort();
        ctx->f64_pool = np;
        ctx->f64_cap  = nc;
    }
    uint32_t ro_sec = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
    pir_obj_sec_align(ctx->obj, ro_sec, 8u);
    uint64_t off = ctx->obj->secs[ro_sec].len;
    pir_obj_emit_u64(ctx->obj, ro_sec, bits);
    uint32_t cid = ctx->f64_len++;
    char name[48];
    snprintf(name, sizeof(name), ".LFC_%u", cid);
    uint32_t sym = pir_obj_define_sym(ctx->obj, name, true, ro_sec, off, 8u,
                                      PIR_SYM_LOCAL, PIR_SYM_OBJECT);
    ctx->f64_pool[cid].bits    = bits;
    ctx->f64_pool[cid].sym_idx = sym;
    return sym;
}

/* ---- Core MIPS32 instruction encoders ---- */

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

/* Split a signed 32-bit offset into paired MIPS SHT_REL HI16/LO16 implicit addends:
 * (hi16 << 16) + sign_ext16(lo16) == off. */
static void split_rel_hi_lo(int64_t off, int32_t *out_hi, int32_t *out_lo) {
    uint32_t u = (uint32_t)(int32_t)off;
    *out_lo = (int32_t)(int16_t)(u & 0xFFFFu);
    *out_hi = (int32_t)(int16_t)(((u + 0x8000u) >> 16u) & 0xFFFFu);
}

static void enc_sym_hi_lo(Mips32EncCtx *ctx, uint32_t rd, uint32_t sym, int64_t off,
                          uint32_t hi_rtype, uint32_t lo_rtype) {
    int32_t hi16 = 0, lo16 = 0;
    split_rel_hi_lo(off, &hi16, &lo16);
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, m_i(0x0Fu, 0u, rd, hi16));   /* lui rd, %hi(sym+off) */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, hi_rtype, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, m_i(0x09u, rd, rd, lo16));   /* addiu rd, rd, %lo(sym+off) */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, lo_rtype, 0);
}

static void enc_ldc1_sym(Mips32EncCtx *ctx, uint32_t fd, uint32_t sym) {
    uint64_t p0 = cur_pos(ctx);
    emit32(ctx, m_i(0x0Fu, 0u, 1u, 0));      /* lui $1, %hi(sym) */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_MIPS_HI16, 0);
    uint64_t p1 = cur_pos(ctx);
    emit32(ctx, m_i(0x35u, 1u, fd, 0));      /* ldc1 fd, %lo(sym)($1) */
    pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_MIPS_LO16, 0);
}

static void enc_li32(Mips32EncCtx *ctx, uint32_t rd, int64_t val) {
    uint32_t u = (uint32_t)val;
    int32_t  s = (int32_t)u;
    if (u == 0u) {
        emit32(ctx, m_r(0u, 0u, 0u, rd, 0u, 0x21u));           /* addu rd, $0, $0 */
    } else if (s >= -32768 && s <= 32767) {
        emit32(ctx, m_i(0x09u, 0u, rd, s));                     /* addiu rd, $0, s */
    } else if (u <= 0xFFFFu) {
        emit32(ctx, m_i(0x0Du, 0u, rd, (int32_t)u));            /* ori rd, $0, u */
    } else if ((u & 0xFFFFu) == 0u) {
        emit32(ctx, m_i(0x0Fu, 0u, rd, (int32_t)(u >> 16u)));   /* lui rd, hi */
    } else {
        emit32(ctx, m_i(0x0Fu, 0u, rd, (int32_t)(u >> 16u)));   /* lui rd, hi */
        emit32(ctx, m_i(0x0Du, rd, rd, (int32_t)(u & 0xFFFFu))); /* ori rd, rd, lo */
    }
}

static void enc_br16_block(Mips32EncCtx *ctx, uint32_t br_word, uint32_t inv_word, uint32_t dst_blk) {
    if (!ctx->need_branch_relax) {
        uint64_t pos = cur_pos(ctx);
        emit32(ctx, br_word);
        emit32(ctx, 0u); /* delay slot nop */
        add_fixup(ctx, M32_FIX_BR16, pos, dst_blk, 0u);
    } else {
        /* inv_br +12 (skip delay-slot nop + j + delay-slot nop = 3 words) */
        emit32(ctx, (inv_word & 0xFFFF0000u) | 3u);
        emit32(ctx, 0u);
        uint64_t jpos = cur_pos(ctx);
        emit32(ctx, 0x08000000u); /* j target */
        emit32(ctx, 0u);
        add_fixup(ctx, M32_FIX_J26, jpos, dst_blk, 0u);
    }
}

static void enc_bcc(Mips32EncCtx *ctx, MCond c, uint32_t rs1, uint32_t rs2, uint32_t dst_blk) {
    if (rs2 == 0u && (c == MCOND_LT || c == MCOND_GE || c == MCOND_GT || c == MCOND_LE)) {
        uint32_t br  = (c == MCOND_LT) ? m_i(1u, rs1, 0u, 0) /* bltz */
                     : (c == MCOND_GE) ? m_i(1u, rs1, 1u, 0) /* bgez */
                     : (c == MCOND_GT) ? m_i(7u, rs1, 0u, 0) /* bgtz */
                                       : m_i(6u, rs1, 0u, 0);/* blez */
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
    emit32(ctx, m_r(0u, a, b, 1u, 0u, is_u ? 0x2Bu : 0x2Au)); /* slt/sltu $1, a, b */
    uint32_t br  = m_i(br_nz ? 5u : 4u, 1u, 0u, 0);
    uint32_t inv = m_i(br_nz ? 4u : 5u, 1u, 0u, 0);
    enc_br16_block(ctx, br, inv, dst_blk);
}

static bool encode_inst(Mips32EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_RV32_LI:
            enc_li32(ctx, rnum(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return true;

        case MI_RV32_MV: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, m_r(0u, s, 0u, d, 0u, 0x21u)); /* addu d, s, $0 */
            return true;
        }

        case MI_RV32_MOV_SP: {
            uint32_t r = rnum(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) emit32(ctx, m_r(0u, 29u, 0u, r, 0u, 0x21u));
            else                   emit32(ctx, m_r(0u, r, 0u, 29u, 0u, 0x21u));
            return true;
        }

        case MI_RV32_SYM_ADDR: {
            uint32_t rd  = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            enc_sym_hi_lo(ctx, rd, sym, ins->ops[1].u.sym.offset, R_MIPS_HI16, R_MIPS_LO16);
            return true;
        }

        case MI_RV32_TLS_ADDR: {
            uint32_t rd  = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            if (target->os == PIR_OS_BAREMETAL) {
                enc_sym_hi_lo(ctx, rd, sym, ins->ops[1].u.sym.offset, R_MIPS_HI16, R_MIPS_LO16);
            } else {
                /* Linux MIPS32 Local-Exec TLS: rdhwr $1, $29 + %tprel_hi/%tprel_lo + addu */
                emit32(ctx, 0x7C01E83Bu); /* rdhwr $1, $29 */
                enc_sym_hi_lo(ctx, rd, sym, ins->ops[1].u.sym.offset,
                              R_MIPS_TLS_TPREL_HI16, R_MIPS_TLS_TPREL_LO16);
                emit32(ctx, m_r(0u, rd, 1u, rd, 0u, 0x21u)); /* addu rd, rd, $1 */
            }
            return true;
        }

        case MI_RV32_LD: {
            uint32_t op = (ins->width == 1u) ? (ins->is_signed ? 0x20u : 0x24u)
                        : (ins->width == 2u) ? (ins->is_signed ? 0x21u : 0x25u) : 0x23u;
            emit32(ctx, m_i(op, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_RV32_ST: {
            uint32_t op = (ins->width == 1u) ? 0x28u
                        : (ins->width == 2u) ? 0x29u : 0x2Bu;
            emit32(ctx, m_i(op, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        }

        case MI_RV32_FLD:
            emit32(ctx, m_i(ins->width == 4u ? 0x31u : 0x35u, rnum(ins->ops[1].u.preg),
                            rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_RV32_FST:
            emit32(ctx, m_i(ins->width == 4u ? 0x39u : 0x3Du, rnum(ins->ops[1].u.preg),
                            rnum(ins->ops[0].u.preg), (int32_t)ins->ops[2].u.imm));
            return true;

        case MI_RV32_ADD:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x21u));
            return true;
        case MI_RV32_SUB:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x23u));
            return true;
        case MI_RV32_MUL:
            emit32(ctx, m_r(0x1Cu, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x02u));
            return true;
        case MI_RV32_MULH:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, 0x18u)); /* mult */
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u));                       /* mfhi */
            return true;
        case MI_RV32_MULHU:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, 0x19u)); /* multu */
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u));                       /* mfhi */
            return true;
        case MI_RV32_DIV:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, 0x1Au));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x12u)); /* mflo */
            return true;
        case MI_RV32_DIVU:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, 0x1Bu));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x12u)); /* mflo */
            return true;
        case MI_RV32_REM:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, 0x1Au));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u)); /* mfhi */
            return true;
        case MI_RV32_REMU:
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg), 0u, 0u, 0x1Bu));
            }
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x10u)); /* mfhi */
            return true;

        case MI_RV32_AND:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x24u));
            return true;
        case MI_RV32_OR:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x25u));
            return true;
        case MI_RV32_XOR:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x26u));
            return true;
        case MI_RV32_SLT:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x2Au));
            return true;
        case MI_RV32_SLTU:
            emit32(ctx, m_r(0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x2Bu));
            return true;

        /* MIPS variable shifts: rs = shift amount (ops[2]), rt = value (ops[1]), rd = dst (ops[0]) */
        case MI_RV32_SLL:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x04u));
            return true;
        case MI_RV32_SRL:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                            rnum(ins->ops[0].u.preg), ins->aux_id == 1u ? 1u : 0u, 0x06u));
            return true;
        case MI_RV32_SRA:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[1].u.preg),
                            rnum(ins->ops[0].u.preg), 0u, 0x07u));
            return true;

        case MI_RV32_ADDI:
            emit32(ctx, m_i(0x09u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        case MI_RV32_ANDI:
            emit32(ctx, m_i(0x0Cu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        case MI_RV32_ORI:
            emit32(ctx, m_i(0x0Du, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        case MI_RV32_XORI:
            emit32(ctx, m_i(0x0Eu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        case MI_RV32_SLTI:
            emit32(ctx, m_i(0x0Au, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        case MI_RV32_SLTIU:
            emit32(ctx, m_i(0x0Bu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (int32_t)ins->ops[2].u.imm));
            return true;
        case MI_RV32_SLLI:
            emit32(ctx, m_r(0u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (uint32_t)ins->ops[2].u.imm & 31u, 0x00u));
            return true;
        case MI_RV32_SRLI:
            emit32(ctx, m_r(0u, ins->aux_id == 1u ? 1u : 0u, rnum(ins->ops[1].u.preg),
                            rnum(ins->ops[0].u.preg), (uint32_t)ins->ops[2].u.imm & 31u, 0x02u));
            return true;
        case MI_RV32_SRAI:
            emit32(ctx, m_r(0u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg),
                            (uint32_t)ins->ops[2].u.imm & 31u, 0x03u));
            return true;

        case MI_T2_BITOP: {
            uint32_t rd = rnum(ins->ops[0].u.preg);
            uint32_t rs = rnum(ins->ops[1].u.preg);
            if (ins->aux_id == 0u) {
                emit32(ctx, m_r(0x1Cu, rs, rd, rd, 0u, 0x20u)); /* clz rd, rs */
            } else if (ins->aux_id == 2u) {
                emit32(ctx, m_r(0x1Fu, 0u, rs, rd, 0x02u, 0x20u)); /* wsbh rd, rs */
                if (ins->width == 4u) {
                    emit32(ctx, m_r(0u, 1u, rd, rd, 16u, 0x02u)); /* rotr rd, rd, 16 */
                }
            }
            return true;
        }

        case MI_RV32_SEQZ:
            emit32(ctx, m_i(0x0Bu, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 1));
            return true;
        case MI_RV32_SNEZ:
            emit32(ctx, m_r(0u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0u, 0x2Bu));
            return true;

        case MI_RV32_FENCE:
            if ((PirMemOrder)ins->aux_id != PIR_ORDER_NONE &&
                (PirMemOrder)ins->aux_id != PIR_ORDER_RELAXED) {
                emit32(ctx, 0x0000000Fu); /* sync */
            }
            return true;

        case MI_RV32_ATOMIC_RMW: {
            uint32_t rd  = rnum(ins->ops[0].u.preg);
            uint32_t ptr = rnum(ins->ops[1].u.preg);
            uint32_t val = rnum(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            emit32(ctx, 0x0000000Fu); /* sync */
            if (ins->width == 4u) {
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, m_i(0x30u, ptr, rd, 0)); /* ll rd, 0(ptr) */
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x21u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x23u)); break;
                    case PIR_RMW_AND:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x24u)); break;
                    case PIR_RMW_OR:   emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x25u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, m_r(0u, rd, val, 24u, 0u, 0x26u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, m_r(0u, val, 0u, 24u, 0u, 0x21u)); break;
                    default: break;
                }
                emit32(ctx, m_i(0x38u, ptr, 24u, 0)); /* sc $24, 0(ptr) */
                int32_t offs = (int32_t)(((int64_t)lp - (int64_t)(cur_pos(ctx) + 4u)) >> 2);
                emit32(ctx, m_i(4u, 24u, 0u, offs)); /* beq $24, $0, lp */
                emit32(ctx, 0u);
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, m_i(0x09u, 0u, 1u, -4));                   /* addiu $1, $0, -4 */
                emit32(ctx, m_r(0u, ptr, 1u, 14u, 0u, 0x24u));         /* and $14, ptr, $1 */
                emit32(ctx, m_i(0x0Cu, ptr, 15u, 3));                  /* andi $15, ptr, 3 */
                if (target->is_big_endian) {
                    emit32(ctx, m_i(0x0Eu, 15u, 15u, (int32_t)(4u - ins->width)));
                }
                emit32(ctx, m_r(0u, 0u, 15u, 15u, 3u, 0x00u));         /* sll $15, $15, 3 */
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, m_i(0x30u, 14u, rd, 0));                   /* ll rd, 0($14) */
                emit32(ctx, m_r(0u, 15u, rd, 24u, 0u, 0x06u));         /* srlv $24, rd, $15 */
                switch ((unsigned)rop) {
                    case PIR_RMW_ADD:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x21u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x23u)); break;
                    case PIR_RMW_AND:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x24u)); break;
                    case PIR_RMW_OR:   emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x25u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, m_r(0u, 24u, val, 24u, 0u, 0x26u)); break;
                    case PIR_RMW_XCHG: emit32(ctx, m_r(0u, val, 0u, 24u, 0u, 0x21u)); break;
                    default: break;
                }
                emit32(ctx, m_i(0x0Cu, 24u, 24u, (int32_t)wmask));     /* andi $24, $24, wmask */
                emit32(ctx, m_r(0u, 15u, 24u, 24u, 0u, 0x04u));        /* sllv $24, $24, $15 */
                emit32(ctx, m_r(0u, 24u, rd, 24u, 0u, 0x26u));         /* xor $24, $24, rd */
                emit32(ctx, m_r(0u, 15u, 24u, 24u, 0u, 0x06u));        /* srlv $24, $24, $15 */
                emit32(ctx, m_i(0x0Cu, 24u, 24u, (int32_t)wmask));     /* andi $24, $24, wmask */
                emit32(ctx, m_r(0u, 15u, 24u, 24u, 0u, 0x04u));        /* sllv $24, $24, $15 */
                emit32(ctx, m_r(0u, 24u, rd, 24u, 0u, 0x26u));         /* xor $24, $24, rd */
                emit32(ctx, m_i(0x38u, 14u, 24u, 0));                  /* sc $24, 0($14) */
                int32_t offs = (int32_t)(((int64_t)lp - (int64_t)(cur_pos(ctx) + 4u)) >> 2);
                emit32(ctx, m_i(4u, 24u, 0u, offs));                   /* beq $24, $0, lp */
                emit32(ctx, 0u);
                emit32(ctx, m_r(0u, 15u, rd, rd, 0u, 0x06u));          /* srlv rd, rd, $15 */
                emit32(ctx, m_i(0x0Cu, rd, rd, (int32_t)wmask));       /* andi rd, rd, wmask */
            }
            emit32(ctx, 0x0000000Fu); /* sync */
            return true;
        }

        case MI_RV32_ATOMIC_CAS: {
            uint32_t r_old = rnum(ins->ops[0].u.preg);
            uint32_t r_ok  = rnum(ins->ops[1].u.preg);
            uint32_t ptr   = rnum(ins->ops[2].u.preg);
            uint32_t exp   = rnum(ins->ops[3].u.preg);
            uint32_t des   = rnum(ins->ops[4].u.preg);
            emit32(ctx, 0x0000000Fu); /* sync */
            if (ins->width == 4u) {
                uint64_t lp = cur_pos(ctx);
                emit32(ctx, m_i(0x30u, ptr, r_old, 0));               /* ll r_old, 0(ptr) */
                uint64_t bne_p = cur_pos(ctx);
                emit32(ctx, m_i(5u, r_old, exp, 0));                  /* bne r_old, exp, fail */
                emit32(ctx, 0u);
                emit32(ctx, m_r(0u, des, 0u, 24u, 0u, 0x21u));        /* addu $24, des, $0 */
                emit32(ctx, m_i(0x38u, ptr, 24u, 0));                 /* sc $24, 0(ptr) */
                emit32(ctx, m_i(4u, 24u, 0u, (int32_t)(((int64_t)lp - (int64_t)(cur_pos(ctx) + 4u)) >> 2)));
                emit32(ctx, 0u);
                emit32(ctx, m_i(0x09u, 0u, r_ok, 1));                 /* addiu r_ok, $0, 1 */
                uint64_t done_b = cur_pos(ctx);
                emit32(ctx, m_i(4u, 0u, 0u, 0));                      /* b done */
                emit32(ctx, 0u);
                uint64_t fail_p = cur_pos(ctx);
                patch32(ctx, bne_p, m_i(5u, r_old, exp, (int32_t)(((int64_t)fail_p - (int64_t)(bne_p + 4u)) >> 2)));
                emit32(ctx, m_r(0u, 0u, 0u, r_ok, 0u, 0x21u));        /* addu r_ok, $0, $0 */
                uint64_t done_p = cur_pos(ctx);
                patch32(ctx, done_b, m_i(4u, 0u, 0u, (int32_t)(((int64_t)done_p - (int64_t)(done_b + 4u)) >> 2)));
            } else {
                uint32_t wmask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                emit32(ctx, m_i(0x09u, 0u, 1u, -4));
                emit32(ctx, m_r(0u, ptr, 1u, 14u, 0u, 0x24u));
                emit32(ctx, m_i(0x0Cu, ptr, 15u, 3));
                if (target->is_big_endian) {
                    emit32(ctx, m_i(0x0Eu, 15u, 15u, (int32_t)(4u - ins->width)));
                }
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
                emit32(ctx, m_i(0x09u, 0u, r_ok, 1));
                uint64_t done_b = cur_pos(ctx);
                emit32(ctx, m_i(4u, 0u, 0u, 0));
                emit32(ctx, 0u);
                uint64_t fail_p = cur_pos(ctx);
                patch32(ctx, bne_p, m_i(5u, 24u, r_ok, (int32_t)(((int64_t)fail_p - (int64_t)(bne_p + 4u)) >> 2)));
                emit32(ctx, m_r(0u, 24u, 0u, r_old, 0u, 0x21u));
                emit32(ctx, m_r(0u, 0u, 0u, r_ok, 0u, 0x21u));
                uint64_t done_p = cur_pos(ctx);
                patch32(ctx, done_b, m_i(4u, 0u, 0u, (int32_t)(((int64_t)done_p - (int64_t)(done_b + 4u)) >> 2)));
            }
            emit32(ctx, 0x0000000Fu); /* sync */
            return true;
        }

        case MI_RV32_FMV_RR: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, s, d, 0x06u));
            return true;
        }

        case MI_RV32_FMV_W_X:
            emit32(ctx, m_fp(4u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0u, 0u)); /* mtc1 */
            return true;

        case MI_RV32_FMV_X_W:
            emit32(ctx, m_fp(0u, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg), 0u, 0u)); /* mfc1 */
            return true;

        case MI_RV32_LOAD_IMM_F64: {
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint32_t fd   = rnum(ins->ops[0].u.preg);
            if (bits == 0u) {
                emit32(ctx, m_fp(4u, 0u, fd, 0u, 0u)); /* mtc1 $0, fd */
                emit32(ctx, m_fp(7u, 0u, fd, 0u, 0u)); /* mthc1 $0, fd */
            } else {
                uint32_t csym = get_or_add_f64_const(ctx, bits);
                enc_ldc1_sym(ctx, fd, csym);
            }
            return true;
        }

        case MI_RV32_FADD:
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg),
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x00u));
            return true;
        case MI_RV32_FSUB:
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg),
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x01u));
            return true;
        case MI_RV32_FMUL:
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg),
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x02u));
            return true;
        case MI_RV32_FDIV:
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg),
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x03u));
            return true;
        case MI_RV32_FSQRT:
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u,
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x04u));
            return true;
        case MI_RV32_FABS:
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u,
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x05u));
            return true;
        case MI_RV32_FNEG:
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u,
                             rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x07u));
            return true;

        case MI_T2_MUL_WIDE:
            emit32(ctx, m_r(0u, rnum(ins->ops[2].u.preg), rnum(ins->ops[3].u.preg),
                            0u, 0u, ins->is_signed ? 0x18u : 0x19u)); /* mult / multu */
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[0].u.preg), 0u, 0x12u)); /* mflo */
            emit32(ctx, m_r(0u, 0u, 0u, rnum(ins->ops[1].u.preg), 0u, 0x10u)); /* mfhi */
            return true;

        case MI_T2_EXT: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (ins->is_signed && ins->width == 1u) {
                emit32(ctx, m_r(0x1Fu, 0u, s, d, 0x10u, 0x20u)); /* seb */
            } else if (ins->is_signed && ins->width == 2u) {
                emit32(ctx, m_r(0x1Fu, 0u, s, d, 0x18u, 0x20u)); /* seh */
            } else {
                emit32(ctx, m_i(0x0Cu, s, d, (int32_t)(ins->width == 1u ? 0xFFu : 0xFFFFu)));
            }
            return true;
        }

        case MI_T2_SELECT: {
            uint32_t d  = rnum(ins->ops[0].u.preg), c  = rnum(ins->ops[1].u.preg);
            uint32_t tv = rnum(ins->ops[2].u.preg), fv = rnum(ins->ops[3].u.preg);
            if (d == tv) {
                if (d != fv) emit32(ctx, m_r(0u, fv, c, d, 0u, 0x0Au)); /* movz */
            } else if (d == fv) {
                emit32(ctx, m_r(0u, tv, c, d, 0u, 0x0Bu)); /* movn */
            } else if (d == c) {
                emit32(ctx, m_r(0u, c, 0u, 1u, 0u, 0x21u));
                emit32(ctx, m_r(0u, fv, 0u, d, 0u, 0x21u));
                emit32(ctx, m_r(0u, tv, 1u, d, 0u, 0x0Bu));
            } else {
                emit32(ctx, m_r(0u, fv, 0u, d, 0u, 0x21u));
                emit32(ctx, m_r(0u, tv, c, d, 0u, 0x0Bu));
            }
            return true;
        }

        case MI_T2_FSELECT: {
            uint32_t d   = rnum(ins->ops[0].u.preg), c  = rnum(ins->ops[1].u.preg);
            uint32_t tv  = rnum(ins->ops[2].u.preg), fv = rnum(ins->ops[3].u.preg);
            uint32_t fmt = (ins->width == 4u) ? 16u : 17u;
            if (d == tv) {
                if (d != fv) emit32(ctx, m_fp(fmt, c, fv, d, 0x12u)); /* movz.s/d */
            } else if (d == fv) {
                emit32(ctx, m_fp(fmt, c, tv, d, 0x13u)); /* movn.s/d */
            } else {
                emit32(ctx, m_fp(fmt, 0u, fv, d, 0x06u));
                emit32(ctx, m_fp(fmt, c, tv, d, 0x13u));
            }
            return true;
        }

        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE: {
            uint32_t fn = ((ins->aux_id & 2u) != 0u) ? 0x33u
                        : (ins->op == MI_RV32_FEQ)   ? 0x32u
                        : (ins->op == MI_RV32_FLT)   ? 0x34u : 0x36u;
            uint32_t rd = rnum(ins->ops[0].u.preg);
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, rnum(ins->ops[2].u.preg),
                             rnum(ins->ops[1].u.preg), 0u, fn));
            emit32(ctx, m_r(0u, 0u, 0u, rd, 0u, 0x21u));                          /* addu rd, $0, $0 */
            emit32(ctx, m_i(0x09u, 0u, 1u, 1));                                   /* addiu $1, $0, 1 */
            emit32(ctx, m_r(0u, 1u, ((ins->aux_id & 1u) != 0u) ? 0u : 1u, rd, 0u, 0x01u)); /* movf/movt */
            return true;
        }

        case MI_T2_BCI: {
            uint32_t rs1   = rnum(ins->ops[0].u.preg);
            int32_t  imm   = (int32_t)ins->ops[1].u.imm;
            MCond    mc    = ins->ops[2].u.cond;
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            bool     is_u    = (mc == MCOND_CC || mc == MCOND_CS);
            bool     want_ne = (mc == MCOND_LT || mc == MCOND_CC);
            emit32(ctx, m_i(is_u ? 0x0Bu : 0x0Au, rs1, 1u, imm)); /* sltiu/slti $1, rs1, imm */
            enc_bcc(ctx, want_ne ? MCOND_NE : MCOND_EQ, 1u, 0u, dst_b);
            return true;
        }

        case MI_T2_FBC: {
            uint32_t fa    = rnum(ins->ops[0].u.preg), fb = rnum(ins->ops[1].u.preg);
            MCond    mc    = ins->ops[2].u.cond;
            uint32_t dst_b = redir_blk(ctx, ins->ops[3].u.block_id);
            bool     unord = (ins->aux_id != 0u);
            uint32_t fmt   = (ins->width == 4u) ? 16u : 17u;
            uint32_t fn    = 0x32u;
            bool     on_true = true;
            uint32_t lhs = fa, rhs = fb;
            if (mc == MCOND_EQ) {
                fn = unord ? 0x33u : 0x32u; on_true = true;
            } else if (mc == MCOND_NE) {
                fn = unord ? 0x32u : 0x33u; on_true = false;
            } else if (mc == MCOND_LT) {
                if (unord) { fn = 0x36u; lhs = fb; rhs = fa; on_true = false; }
                else       { fn = 0x34u; on_true = true; }
            } else if (mc == MCOND_LE) {
                if (unord) { fn = 0x34u; lhs = fb; rhs = fa; on_true = false; }
                else       { fn = 0x36u; on_true = true; }
            } else if (mc == MCOND_GT) {
                if (unord) { fn = 0x36u; on_true = false; }
                else       { fn = 0x34u; lhs = fb; rhs = fa; on_true = true; }
            } else { /* MCOND_GE */
                if (unord) { fn = 0x34u; on_true = false; }
                else       { fn = 0x36u; lhs = fb; rhs = fa; on_true = true; }
            }
            emit32(ctx, m_fp(fmt, rhs, lhs, 0u, fn));
            uint32_t br  = on_true ? 0x45010000u : 0x45000000u; /* bc1t / bc1f */
            uint32_t inv = on_true ? 0x45000000u : 0x45010000u;
            enc_br16_block(ctx, br, inv, dst_b);
            return true;
        }

        case MI_RV32_FCVT_S_D:
            emit32(ctx, m_fp(17u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x20u));
            return true;

        case MI_RV32_FCVT_D_S:
            emit32(ctx, m_fp(16u, 0u, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg), 0x21u));
            return true;

        case MI_RV32_FCVT_F_W: {
            uint32_t fd = rnum(ins->ops[0].u.preg), rs = rnum(ins->ops[1].u.preg);
            emit32(ctx, m_fp(4u, rs, 18u, 0u, 0u));                                       /* mtc1 rs, $f18 */
            emit32(ctx, m_fp(20u, 0u, 18u, fd, ins->width == 4u ? 0x20u : 0x21u));        /* cvt.s/d.w fd, $f18 */
            return true;
        }

        case MI_RV32_FCVT_F_WU: {
            /* Unsigned u32 -> f64 (or f32 via exact f64): cvt.d.w + (if rs<0: add 2^32). */
            uint32_t fd   = rnum(ins->ops[0].u.preg), rs = rnum(ins->ops[1].u.preg);
            uint32_t csym = get_or_add_f64_const(ctx, UINT64_C(0x41F0000000000000)); /* 4294967296.0 */
            emit32(ctx, m_fp(4u, rs, 18u, 0u, 0u));   /* mtc1 rs, $f18 */
            emit32(ctx, m_fp(20u, 0u, 18u, fd, 0x21u)); /* cvt.d.w fd, $f18 */
            uint64_t bgez_p = cur_pos(ctx);
            emit32(ctx, m_i(1u, rs, 1u, 0));          /* bgez rs, skip */
            emit32(ctx, 0u);
            enc_ldc1_sym(ctx, 18u, csym);             /* lui $1 + ldc1 $f18 */
            emit32(ctx, m_fp(17u, 18u, fd, fd, 0x00u)); /* add.d fd, fd, $f18 */
            uint64_t skip_p = cur_pos(ctx);
            patch32(ctx, bgez_p, m_i(1u, rs, 1u, (int32_t)(((int64_t)skip_p - (int64_t)(bgez_p + 4u)) >> 2)));
            if (ins->width == 4u) {
                emit32(ctx, m_fp(17u, 0u, fd, fd, 0x20u)); /* cvt.s.d fd, fd */
            }
            return true;
        }

        case MI_RV32_FCVT_W_F: {
            uint32_t rd = rnum(ins->ops[0].u.preg), fs = rnum(ins->ops[1].u.preg);
            emit32(ctx, m_fp(ins->width == 4u ? 16u : 17u, 0u, fs, 18u, 0x0Du)); /* trunc.w.s/d $f18, fs */
            emit32(ctx, m_fp(0u, rd, 18u, 0u, 0u));                              /* mfc1 rd, $f18 */
            return true;
        }

        case MI_RV32_FCVT_WU_F: {
            /* Raw f32/f64 -> u32 in [0, 2^32): if x >= 2^31, (trunc(x - 2^31) ^ 0x80000000). */
            uint32_t rd   = rnum(ins->ops[0].u.preg), fs = rnum(ins->ops[1].u.preg);
            uint32_t csym = get_or_add_f64_const(ctx, UINT64_C(0x41E0000000000000)); /* 2147483648.0 */
            if (ins->width == 4u) emit32(ctx, m_fp(16u, 0u, fs, 18u, 0x21u)); /* cvt.d.s $f18, fs */
            else                  emit32(ctx, m_fp(17u, 0u, fs, 18u, 0x06u)); /* mov.d   $f18, fs */
            enc_ldc1_sym(ctx, 16u, csym);                                      /* lui $1 + ldc1 $f16 */
            emit32(ctx, m_fp(17u, 16u, 18u, 0u, 0x34u));                       /* c.olt.d $f18, $f16 */
            uint64_t bc_p = cur_pos(ctx);
            emit32(ctx, 0x45010000u);                                          /* bc1t lo_p */
            emit32(ctx, 0u);
            emit32(ctx, m_fp(17u, 16u, 18u, 18u, 0x01u));                      /* sub.d $f18, $f18, $f16 */
            emit32(ctx, m_fp(17u, 0u, 18u, 18u, 0x0Du));                       /* trunc.w.d $f18, $f18 */
            emit32(ctx, m_fp(0u, rd, 18u, 0u, 0u));                            /* mfc1 rd, $f18 */
            emit32(ctx, m_i(0x0Fu, 0u, 1u, (int32_t)0x8000u));                 /* lui $1, 32768 */
            emit32(ctx, m_r(0u, rd, 1u, rd, 0u, 0x26u));                       /* xor rd, rd, $1 */
            uint64_t done_b = cur_pos(ctx);
            emit32(ctx, m_i(4u, 0u, 0u, 0));                                   /* b done */
            emit32(ctx, 0u);
            uint64_t lo_p = cur_pos(ctx);
            patch32(ctx, bc_p, 0x45010000u | ((uint32_t)(((int64_t)lo_p - (int64_t)(bc_p + 4u)) >> 2) & 0xFFFFu));
            emit32(ctx, m_fp(17u, 0u, 18u, 18u, 0x0Du));                       /* trunc.w.d $f18, $f18 */
            emit32(ctx, m_fp(0u, rd, 18u, 0u, 0u));                            /* mfc1 rd, $f18 */
            uint64_t done_p = cur_pos(ctx);
            patch32(ctx, done_b, m_i(4u, 0u, 0u, (int32_t)(((int64_t)done_p - (int64_t)(done_b + 4u)) >> 2)));
            return true;
        }

        case MI_RV32_J: {
            uint32_t tgt = redir_blk(ctx, ins->ops[0].u.block_id);
            if (!ctx->need_branch_relax) {
                uint64_t pos = cur_pos(ctx);
                emit32(ctx, m_i(4u, 0u, 0u, 0)); /* b tgt (beq $0, $0, disp16) */
                emit32(ctx, 0u);
                add_fixup(ctx, M32_FIX_BR16, pos, tgt, 0u);
            } else {
                uint64_t pos = cur_pos(ctx);
                emit32(ctx, 0x08000000u); /* j tgt */
                emit32(ctx, 0u);
                add_fixup(ctx, M32_FIX_J26, pos, tgt, 0u);
            }
            return true;
        }

        case MI_RV32_BCC:
            enc_bcc(ctx, ins->ops[0].u.cond, rnum(ins->ops[1].u.preg),
                    rnum(ins->ops[2].u.preg), redir_blk(ctx, ins->ops[3].u.block_id));
            return true;

        case MI_RV32_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t pos = cur_pos(ctx);
            emit32(ctx, 0x0C000000u); /* jal sym (implicit addend 0) */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_MIPS_26, 0);
            emit32(ctx, 0u);
            return true;
        }

        case MI_RV32_CALL_IND:
            emit32(ctx, m_r(0u, rnum(ins->ops[0].u.preg), 0u, 31u, 0u, 0x09u)); /* jalr $ra, rs */
            emit32(ctx, 0u);
            return true;

        case MI_RV32_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            uint32_t rv    = rnum(ins->ops[0].u.preg);
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            uint32_t idx_r = 24u;
            if (jt->min_val == 0) {
                idx_r = rv;
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                emit32(ctx, m_i(0x09u, rv, 24u, (int32_t)(-jt->min_val))); /* addiu $24, rv, -min */
            } else {
                enc_li32(ctx, 25u, jt->min_val);
                emit32(ctx, m_r(0u, rv, 25u, 24u, 0u, 0x23u)); /* subu $24, rv, $25 */
            }
            if (!ctx->need_branch_relax && jt->num_entries <= 32767u) {
                emit32(ctx, m_i(0x0Bu, idx_r, 1u, (int32_t)jt->num_entries)); /* sltiu $1, idx_r, N */
                uint64_t beq_p = cur_pos(ctx);
                emit32(ctx, m_i(4u, 1u, 0u, 0));                              /* beq $1, $0, def_b */
                emit32(ctx, m_r(0u, 0u, idx_r, 24u, 2u, 0x00u));              /* delay: sll $24, idx_r, 2 */
                add_fixup(ctx, M32_FIX_BR16, beq_p, def_b, 0u);
            } else {
                if (jt->min_val == 0) emit32(ctx, m_r(0u, rv, 0u, 24u, 0u, 0x21u));
                enc_li32(ctx, 25u, (int64_t)jt->num_entries);
                enc_bcc(ctx, MCOND_CS, 24u, 25u, def_b);
                emit32(ctx, m_r(0u, 0u, 24u, 24u, 2u, 0x00u)); /* sll $24, $24, 2 */
            }
            enc_sym_hi_lo(ctx, 25u, ctx->jt_syms[jt_id], 0, R_MIPS_HI16, R_MIPS_LO16);
            emit32(ctx, m_r(0u, 25u, 24u, 24u, 0u, 0x21u)); /* addu $24, $25, $24 */
            emit32(ctx, m_i(0x23u, 24u, 1u, 0));            /* lw $1, 0($24) */
            emit32(ctx, m_r(0u, 25u, 1u, 1u, 0u, 0x21u));   /* addu $1, $25, $1 */
            emit32(ctx, m_r(0u, 1u, 0u, 0u, 0u, 0x08u));    /* jr $1 */
            emit32(ctx, 0u);
            return true;
        }

        case MI_RV32_RET:
            emit32(ctx, 0x03E00008u); /* jr $ra */
            emit32(ctx, 0u);
            return true;

        case MI_RV32_UNIMP:
            emit32(ctx, 0x0000000Du); /* break */
            return true;

        default:
            return false;
    }
}

static PirObjSymBind mips32_bind(PirLinkage l) {
    switch ((unsigned)l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
        default:                return PIR_SYM_LOCAL;
    }
}

static bool mips32_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Mips32EncCtx *ctx = (Mips32EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool mips32_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Mips32EncCtx *ctx = (Mips32EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += mips32_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 24000u);

    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)calloc(ctx->jt_count, sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();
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
    uint64_t fn_start           = cur_pos(ctx);
    uint32_t cur_sec_reloc_snap = ctx->obj->secs[ctx->cur_sec].reloc_len;
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, mips32_bind(fn->linkage), PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    uint32_t *blk_sym = (uint32_t *)malloc((mf->blocks.len + 1u) * sizeof(uint32_t));
    if (!blk_off || !blk_sym) abort();

    bool ok = true;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            ctx->obj->secs[ctx->cur_sec].len       = fn_start;
            ctx->obj->secs[ctx->cur_sec].reloc_len = cur_sec_reloc_snap;
            ctx->need_branch_relax                 = true;
        }
        for (uint32_t b = 0u; b <= mf->blocks.len; ++b) blk_sym[b] = UINT32_MAX;
        ctx->fix_len = 0u;
        ok = true;

        for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
            if (b > 0u && blk_skip && blk_skip[b]) continue;
            blk_off[b] = cur_pos(ctx);
            uint32_t next_live = UINT32_MAX;
            for (uint32_t nb = b + 1u; nb < mf->blocks.len; ++nb) {
                if (!blk_skip || !blk_skip[nb]) { next_live = nb; break; }
            }
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_RV32_J && j + 1u == blk->insts.len &&
                    redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                    continue;
                }
                ok = encode_inst(ctx, mf, ins);
            }
        }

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
                add_fixup(ctx, M32_FIX_JT_ENTRY, ep, redir_blk(ctx, jt->targets[k]), jt_base);
            }
        }

        bool need_retry = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
            const M32Fixup *fx = &ctx->fixups[fi];
            uint64_t dst = blk_off[fx->target_b];
            if (fx->kind == M32_FIX_BR16) {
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
            } else if (fx->kind == M32_FIX_J26) {
                /* ELF32 SHT_REL R_MIPS_26: target a local block symbol at dst with implicit addend 0. */
                if (blk_sym[fx->target_b] == UINT32_MAX) {
                    char bn[64];
                    snprintf(bn, sizeof(bn), ".LBB_%u_%u", mf->fn_index, fx->target_b);
                    blk_sym[fx->target_b] = pir_obj_define_sym(ctx->obj, bn, true, ctx->cur_sec,
                                                               dst, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
                }
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, fx->pos, blk_sym[fx->target_b], R_MIPS_26, 0);
            } else if (fx->kind == M32_FIX_JT_ENTRY) {
                int32_t delta = (int32_t)((int64_t)dst - (int64_t)fx->jt_base);
                patch32(ctx, fx->pos, (uint32_t)delta);
            }
        }
        if (!need_retry) break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(blk_off);
    free(blk_sym);
    free(ctx->jt_syms);
    ctx->jt_syms   = NULL;
    ctx->jt_count  = 0u;
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool mips32_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    Mips32EncCtx *ctx = (Mips32EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool mips32_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    Mips32EncCtx *ctx = (Mips32EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups   = NULL;
    ctx->fix_len  = 0u;
    ctx->fix_cap  = 0u;
    free(ctx->f64_pool);
    ctx->f64_pool = NULL;
    ctx->f64_len  = 0u;
    ctx->f64_cap  = 0u;
    return true;
}

void pir_mips32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Mips32EncCtx *ctx = (Mips32EncCtx *)calloc(1u, sizeof(Mips32EncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = mips32_obj_emit_header;
    em->emit_function      = mips32_obj_emit_function;
    em->emit_globals       = mips32_obj_emit_globals;
    em->emit_module_footer = mips32_obj_emit_footer;
}
