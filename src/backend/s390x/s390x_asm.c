/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * IBM s390x (SystemZ z13, 64-bit Big-Endian) GAS Assembly Emitter.
 *
 * Targets: s390x-unknown-linux-gnu, s390x-unknown-elf.
 * Note: %r0 is NEVER used as a base or index register (z/Architecture treats B=0/X=0 as literal 0).
 */

#include "backend/backend.h"
#include "backend/asm_common.h"
#include "backend/isel_common.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static const char *s390_reg_name(MPReg p) {
    static const char *const GP_NAMES[16] = {
        "%r0", "%r1", "%r2",  "%r3",  "%r4",  "%r5",  "%r6",  "%r7",
        "%r8", "%r9", "%r10", "%r11", "%r12", "%r13", "%r14", "%r15"
    };
    static const char *const FP_NAMES[16] = {
        "%f0", "%f1", "%f2",  "%f3",  "%f4",  "%f5",  "%f6",  "%f7",
        "%f8", "%f9", "%f10", "%f11", "%f12", "%f13", "%f14", "%f15"
    };
    if (p < 16u) return GP_NAMES[p];
    if (p >= 32u && p < 48u) return FP_NAMES[p - 32u];
    return "%r0";
}

typedef struct {
    const char *name;
    int64_t     offset;
    bool        is_tls;
} S390SymLit;

typedef struct {
    S390SymLit *data;
    uint32_t    len;
    uint32_t    cap;
} S390SymPool;

static inline uint32_t s390_const_add(PirConstPool *cp, uint64_t val, uint8_t w) {
    return pir_const_pool_add(cp, val, w);
}

static uint32_t s390_sym_add(S390SymPool *sp, const char *name, int64_t offset, bool is_tls) {
    for (uint32_t i = 0u; i < sp->len; ++i) {
        if (sp->data[i].is_tls == is_tls && sp->data[i].offset == offset &&
            strcmp(sp->data[i].name, name) == 0) {
            return i;
        }
    }
    if (sp->len == sp->cap) {
        uint32_t ncap = sp->cap ? sp->cap * 2u : 16u;
        sp->data = (S390SymLit *)realloc(sp->data, (size_t)ncap * sizeof(S390SymLit));
        if (!sp->data) abort();
        sp->cap = ncap;
    }
    uint32_t id = sp->len++;
    sp->data[id].name   = name;
    sp->data[id].offset = offset;
    sp->data[id].is_tls = is_tls;
    return id;
}

static bool fits_s16(int64_t v) { return v >= -32768 && v <= 32767; }
static bool fits_s20(int64_t v) { return v >= -524288 && v <= 524287; }
static bool fits_s32(int64_t v) { return v >= -2147483648LL && v <= 2147483647LL; }

static void emit_li64_reg(FILE *out, const char *reg, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (fits_s16(sv)) {
        fprintf(out, "\tlghi %s, %" PRId64 "\n", reg, sv);
    } else if (fits_s32(sv)) {
        fprintf(out, "\tlgfi %s, %" PRId64 "\n", reg, sv);
    } else if (val <= 0xFFFFFFFFu) {
        fprintf(out, "\tllilf %s, %" PRIu64 "\n", reg, val);
    } else {
        fprintf(out, "\tiihf %s, %" PRIu32 "\n", reg, (uint32_t)(val >> 32u));
        fprintf(out, "\tiilf %s, %" PRIu32 "\n", reg, (uint32_t)(val & 0xFFFFFFFFu));
    }
}

static const char *emit_addr_r1(FILE *out, MPReg base, int64_t disp, int64_t *out_disp) {
    const char *bn = s390_reg_name(base);
    if (fits_s20(disp)) {
        *out_disp = disp;
        return bn;
    }
    emit_li64_reg(out, "%r1", (uint64_t)disp);
    fprintf(out, "\tagr %%r1, %s\n", bn);
    *out_disp = 0;
    return "%r1";
}

static bool s390_cond_is_unsigned(MCond c) {
    return c == MCOND_CC || c == MCOND_LS || c == MCOND_HI || c == MCOND_CS;
}

static uint32_t s390_int_mask(MCond c) {
    /* SystemZ CC masks: EQ=8, LT=4, GT=2, UN/OVF=1 */
    static const uint8_t M[16] = {
        [MCOND_EQ] = 8u,  [MCOND_NE] = 7u,  [MCOND_LT] = 4u,  [MCOND_CC] = 4u,
        [MCOND_LE] = 12u, [MCOND_LS] = 12u, [MCOND_GT] = 2u,  [MCOND_HI] = 2u,
        [MCOND_GE] = 10u, [MCOND_CS] = 10u
    };
    return ((unsigned)c < 16u && M[(unsigned)c]) ? (uint32_t)M[(unsigned)c] : 8u;
}

static uint32_t s390_fp_mask(MCond c, uint32_t unord) {
    /* SystemZ BFP compare CC masks: EQ=8, LT=4, GT=2, UN=1 */
    static const uint8_t M[16] = {
        [MCOND_EQ] = 8u, [MCOND_NE] = 6u, [MCOND_LT] = 4u,
        [MCOND_LE] = 12u, [MCOND_GT] = 2u, [MCOND_GE] = 10u
    };
    uint32_t m = ((unsigned)c < 16u && M[(unsigned)c]) ? (uint32_t)M[(unsigned)c] : 8u;
    if (unord != 0u) m |= 1u;
    return m;
}

static void emit_s390_cmpi(FILE *out, const char *an, int64_t imm, bool is_u) {
    if (!is_u) {
        if (imm == 0) {
            fprintf(out, "\tltgr %s, %s\n", an, an);
        } else if (fits_s16(imm)) {
            fprintf(out, "\tcghi %s, %" PRId64 "\n", an, imm);
        } else if (fits_s32(imm)) {
            fprintf(out, "\tcgfi %s, %" PRId64 "\n", an, imm);
        } else {
            emit_li64_reg(out, "%r0", (uint64_t)imm);
            fprintf(out, "\tcgr %s, %%r0\n", an);
        }
    } else {
        uint64_t u = (uint64_t)imm;
        if (u <= 0xFFFFFFFFULL) {
            fprintf(out, "\tclgfi %s, %" PRIu64 "\n", an, u);
        } else {
            emit_li64_reg(out, "%r0", u);
            fprintf(out, "\tclgr %s, %%r0\n", an);
        }
    }
}

typedef struct {
    FILE                *out;
    const PirTargetSpec *target;
    uint32_t             func_id;
    PirConstPool        *cpool;
    S390SymPool         *spool;
    uint32_t            *lbl_seq;
    const uint32_t      *blk_redir;
    bool                 use_short_cb;
} S390EmitCtx;

static uint32_t s390_redir(const S390EmitCtx *ec, uint32_t bid) {
    return ec->blk_redir ? ec->blk_redir[bid] : bid;
}

static void emit_inst_s390x(void *vctx, const MFunc *mf, const MInst *ins) {
    (void)mf;
    S390EmitCtx *ec = (S390EmitCtx *)vctx;
    FILE *out = ec->out;
    const PirTargetSpec *target = ec->target;
    uint32_t func_id = ec->func_id;
    PirConstPool *cpool = ec->cpool;
    S390SymPool *spool = ec->spool;
    uint32_t *lbl_seq = ec->lbl_seq;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((int)ins->op) {
        case MI_T2_LI:
            emit_li64_reg(out, s390_reg_name(ins->ops[0].u.preg), (uint64_t)ins->ops[1].u.imm);
            break;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tlgr %s, %s\n", s390_reg_name(d), s390_reg_name(s));
            break;
        }

        case MI_T2_SYM_ADDR: {
            const char *dn  = s390_reg_name(ins->ops[0].u.preg);
            const char *sym = ins->ops[1].u.sym.name;
            int64_t off     = ins->ops[1].u.sym.offset;
            bool is_tls     = ins->ops[1].u.sym.is_tls && pir_os_is_elf_unix(target->os);
            if (is_tls) {
                uint32_t sid = s390_sym_add(spool, sym, 0, true);
                fprintf(out, "\tear %%r0, %%a0\n");
                fprintf(out, "\tsllg %%r0, %%r0, 32\n");
                fprintf(out, "\tear %%r0, %%a1\n");
                fprintf(out, "\tlgrl %s, .Lsy_%u_%u\n", dn, func_id, sid);
                fprintf(out, "\tagr %s, %%r0\n", dn);
                if (off != 0) {
                    if (fits_s16(off))      fprintf(out, "\taghi %s, %" PRId64 "\n", dn, off);
                    else if (fits_s32(off)) fprintf(out, "\tagfi %s, %" PRId64 "\n", dn, off);
                    else { emit_li64_reg(out, "%r0", (uint64_t)off); fprintf(out, "\tagr %s, %%r0\n", dn); }
                }
            } else {
                uint32_t sid = s390_sym_add(spool, sym, off, false);
                fprintf(out, "\tlgrl %s, .Lsy_%u_%u\n", dn, func_id, sid);
            }
            break;
        }

        case MI_T2_PUSH: {
            int64_t fsz       = ins->ops[0].u.imm;
            uint32_t first_gp = (ins->op_count >= 3u) ? (uint32_t)ins->ops[1].u.imm : 6u;
            uint32_t last_gp  = (ins->op_count >= 3u) ? (uint32_t)ins->ops[2].u.imm : 15u;
            bool is_var       = (ins->aux_id & 1u) != 0u;
            bool use_fp       = (ins->aux_id & 2u) != 0u;
            bool has_calls    = (ins->aux_id & 4u) != 0u;
            if (is_var) {
                fprintf(out, "\tstmg %%r2, %%r15, 16(%%r15)\n");
                fprintf(out, "\tstd %%f0, 128(%%r15)\n");
                fprintf(out, "\tstd %%f2, 136(%%r15)\n");
                fprintf(out, "\tstd %%f4, 144(%%r15)\n");
                fprintf(out, "\tstd %%f6, 152(%%r15)\n");
            } else if (first_gp <= last_gp) {
                int64_t disp = 48 + (int64_t)(first_gp - 6u) * 8;
                if (first_gp == last_gp) {
                    fprintf(out, "\tstg %%r%u, %" PRId64 "(%%r15)\n", first_gp, disp);
                } else {
                    fprintf(out, "\tstmg %%r%u, %%r%u, %" PRId64 "(%%r15)\n", first_gp, last_gp, disp);
                }
            }
            if (use_fp) {
                fprintf(out, "\tlgr %%r11, %%r15\n");
            } else if (has_calls && fsz > 0) {
                fprintf(out, "\tlgr %%r0, %%r15\n");
            }
            if (fsz > 0) {
                if (fits_s16(-fsz))      fprintf(out, "\taghi %%r15, %" PRId64 "\n", -fsz);
                else if (fits_s32(-fsz)) fprintf(out, "\tagfi %%r15, %" PRId64 "\n", -fsz);
                else { emit_li64_reg(out, "%r1", (uint64_t)(-fsz)); fprintf(out, "\tagr %%r15, %%r1\n"); }
            }
            if (use_fp) {
                fprintf(out, "\tstg %%r11, 0(%%r15)\n");
            } else if (has_calls && fsz > 0) {
                fprintf(out, "\tstg %%r0, 0(%%r15)\n");
            }
            break;
        }

        case MI_T2_POP: {
            int64_t fsz       = (ins->op_count >= 1u) ? ins->ops[0].u.imm : 0;
            uint32_t first_gp = (ins->op_count >= 3u) ? (uint32_t)ins->ops[1].u.imm : 6u;
            uint32_t last_gp  = (ins->op_count >= 3u) ? (uint32_t)ins->ops[2].u.imm : 15u;
            bool use_fp       = (ins->op_count >= 3u) ? ((ins->aux_id & 2u) != 0u) : true;
            uint32_t rf = (first_gp < 6u) ? 6u : first_gp;
            if (use_fp) {
                int64_t disp = 48 + (int64_t)(rf - 6u) * 8;
                fprintf(out, "\tlmg %%r%u, %%r15, %" PRId64 "(%%r11)\n", rf, disp);
            } else if (rf <= last_gp && last_gp == 15u && fsz > 0 &&
                       fits_s20(fsz + 48 + (int64_t)(rf - 6u) * 8)) {
                int64_t disp = fsz + 48 + (int64_t)(rf - 6u) * 8;
                fprintf(out, "\tlmg %%r%u, %%r15, %" PRId64 "(%%r15)\n", rf, disp);
            } else {
                if (fsz > 0) {
                    if (fits_s16(fsz))      fprintf(out, "\taghi %%r15, %" PRId64 "\n", fsz);
                    else if (fits_s32(fsz)) fprintf(out, "\tagfi %%r15, %" PRId64 "\n", fsz);
                    else { emit_li64_reg(out, "%r1", (uint64_t)fsz); fprintf(out, "\tagr %%r15, %%r1\n"); }
                }
                if (rf <= last_gp) {
                    uint32_t re = (last_gp == 15u) ? 14u : last_gp;
                    int64_t disp = 48 + (int64_t)(rf - 6u) * 8;
                    if (rf == re) {
                        fprintf(out, "\tlg %%r%u, %" PRId64 "(%%r15)\n", rf, disp);
                    } else if (rf < re) {
                        fprintf(out, "\tlmg %%r%u, %%r%u, %" PRId64 "(%%r15)\n", rf, re, disp);
                    }
                }
            }
            break;
        }

        case MI_T2_RET:
            fprintf(out, "\tbr %%r14\n");
            break;

        case MI_T2_LD: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t imm = 0;
            const char *br = emit_addr_r1(out, base, disp, &imm);
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "lgb"  : "llc")
                           : (ins->width == 2u) ? (ins->is_signed ? "lgh"  : "llgh")
                           : (ins->width == 4u) ? (ins->is_signed ? "lgf"  : "llgf")
                                                : "lg";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn, dn, imm, br);
            break;
        }

        case MI_T2_LD_IDX: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *bn = s390_reg_name(ins->ops[1].u.preg);
            const char *xn = s390_reg_name(ins->ops[2].u.preg);
            int64_t disp   = ins->ops[3].u.imm;
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "lgb"  : "llc")
                           : (ins->width == 2u) ? (ins->is_signed ? "lgh"  : "llgh")
                           : (ins->width == 4u) ? (ins->is_signed ? "lgf"  : "llgf")
                                                : "lg";
            fprintf(out, "\t%s %s, %" PRId64 "(%s, %s)\n", mn, dn, disp, xn, bn);
            break;
        }

        case MI_T2_ST: {
            const char *sn = s390_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t imm = 0;
            const char *br = emit_addr_r1(out, base, disp, &imm);
            bool rx = (imm >= 0 && imm <= 4095);
            const char *mn = (ins->width == 1u) ? (rx ? "stc" : "stcy")
                           : (ins->width == 2u) ? (rx ? "sth" : "sthy")
                           : (ins->width == 4u) ? (rx ? "st"  : "sty") : "stg";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn, sn, imm, br);
            break;
        }

        case MI_T2_VLD: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t imm = 0;
            const char *br = emit_addr_r1(out, base, disp, &imm);
            bool rx = (imm >= 0 && imm <= 4095);
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n",
                    ins->width == 8u ? (rx ? "ld" : "ldy") : (rx ? "le" : "ley"), dn, imm, br);
            break;
        }

        case MI_T2_VST: {
            const char *sn = s390_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t imm = 0;
            const char *br = emit_addr_r1(out, base, disp, &imm);
            bool rx = (imm >= 0 && imm <= 4095);
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n",
                    ins->width == 8u ? (rx ? "std" : "stdy") : (rx ? "ste" : "stey"), sn, imm, br);
            break;
        }

        case MI_T2_ADD: case MI_T2_SUB:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            if (d == a) {
                const char *mn2 = (ins->op == MI_T2_ADD) ? "agr"
                                : (ins->op == MI_T2_SUB) ? "sgr"
                                : (ins->op == MI_T2_AND) ? "ngr"
                                : (ins->op == MI_T2_OR)  ? "ogr" : "xgr";
                fprintf(out, "\t%s %s, %s\n", mn2, s390_reg_name(d), s390_reg_name(b));
            } else if (d == b && ins->op != MI_T2_SUB) {
                const char *mn2 = (ins->op == MI_T2_ADD) ? "agr"
                                : (ins->op == MI_T2_AND) ? "ngr"
                                : (ins->op == MI_T2_OR)  ? "ogr" : "xgr";
                fprintf(out, "\t%s %s, %s\n", mn2, s390_reg_name(d), s390_reg_name(a));
            } else {
                const char *mn = (ins->op == MI_T2_ADD) ? "agrk"
                               : (ins->op == MI_T2_SUB) ? "sgrk"
                               : (ins->op == MI_T2_AND) ? "ngrk"
                               : (ins->op == MI_T2_OR)  ? "ogrk" : "xgrk";
                fprintf(out, "\t%s %s, %s, %s\n", mn,
                        s390_reg_name(d), s390_reg_name(a), s390_reg_name(b));
            }
            break;
        }

        case MI_T2_NEG:
            fprintf(out, "\tlcgr %s, %s\n",
                    s390_reg_name(ins->ops[0].u.preg), s390_reg_name(ins->ops[1].u.preg));
            break;

        case MI_T2_ANDI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint64_t u = (uint64_t)ins->ops[2].u.imm;
            const char *dn = s390_reg_name(d);
            const char *an = s390_reg_name(a);
            if (u == 0xFFu) {
                fprintf(out, "\tllgcr %s, %s\n", dn, an);
            } else if (u == 0xFFFFu) {
                fprintf(out, "\tllghr %s, %s\n", dn, an);
            } else if (u == 0xFFFFFFFFULL) {
                fprintf(out, "\tllgfr %s, %s\n", dn, an);
            } else if ((u & ~UINT64_C(0xFFFF)) == ~UINT64_C(0xFFFF)) {
                if (d != a) fprintf(out, "\tlgr %s, %s\n", dn, an);
                fprintf(out, "\tnill %s, %u\n", dn, (unsigned)(u & 0xFFFFu));
            } else if ((u & ~UINT64_C(0xFFFFFFFF)) == ~UINT64_C(0xFFFFFFFF)) {
                if (d != a) fprintf(out, "\tlgr %s, %s\n", dn, an);
                fprintf(out, "\tnilf %s, %" PRIu32 "\n", dn, (uint32_t)(u & 0xFFFFFFFFu));
            } else if (u <= 0xFFFFu) {
                fprintf(out, "\tllghr %s, %s\n", dn, an);
                fprintf(out, "\tnill %s, %u\n", dn, (unsigned)u);
            } else if (u <= 0xFFFFFFFFULL) {
                fprintf(out, "\tllgfr %s, %s\n", dn, an);
                fprintf(out, "\tnilf %s, %" PRIu32 "\n", dn, (uint32_t)u);
            } else {
                emit_li64_reg(out, "%r0", u);
                if (d == a) fprintf(out, "\tngr %s, %%r0\n", dn);
                else        fprintf(out, "\tngrk %s, %s, %%r0\n", dn, an);
            }
            break;
        }

        case MI_T2_ORI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint64_t u = (uint64_t)ins->ops[2].u.imm;
            const char *dn = s390_reg_name(d);
            const char *an = s390_reg_name(a);
            if (d != a) fprintf(out, "\tlgr %s, %s\n", dn, an);
            if (u <= 0xFFFFu) {
                fprintf(out, "\toill %s, %u\n", dn, (unsigned)u);
            } else if (u <= 0xFFFFFFFFULL) {
                fprintf(out, "\toilf %s, %" PRIu32 "\n", dn, (uint32_t)u);
            } else {
                emit_li64_reg(out, "%r0", u);
                fprintf(out, "\togr %s, %%r0\n", dn);
            }
            break;
        }

        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            uint64_t u = (uint64_t)ins->ops[2].u.imm;
            const char *dn = s390_reg_name(d);
            const char *an = s390_reg_name(a);
            if (d != a) fprintf(out, "\tlgr %s, %s\n", dn, an);
            if (u <= 0xFFFFFFFFULL) {
                fprintf(out, "\txilf %s, %" PRIu32 "\n", dn, (uint32_t)u);
            } else {
                emit_li64_reg(out, "%r0", u);
                fprintf(out, "\txgr %s, %%r0\n", dn);
            }
            break;
        }

        case MI_T2_MUL: {
            if (ins->aux_id == 1u || ins->aux_id == 2u) {
                /* 64x64 -> 128-bit wide multiply: ops = (lo, hi, a, b). */
                const char *lon = s390_reg_name(ins->ops[0].u.preg);
                const char *hin = s390_reg_name(ins->ops[1].u.preg);
                const char *an  = s390_reg_name(ins->ops[2].u.preg);
                const char *bn  = s390_reg_name(ins->ops[3].u.preg);
                fprintf(out, "\tlgr %%r1, %s\n", an);
                fprintf(out, "\tmlgr %%r0, %s\n", bn);
                if (ins->aux_id == 2u) {
                    /* Signed adjustment: hi -= ((a < 0) ? b : 0) + ((b < 0) ? a : 0). */
                    uint32_t l1 = (*lbl_seq)++, l2 = (*lbl_seq)++;
                    fprintf(out, "\tltgr %s, %s\n", an, an);
                    fprintf(out, "\tjghe .L%u_s%u\n", func_id, l1);
                    fprintf(out, "\tsgr %%r0, %s\n", bn);
                    fprintf(out, ".L%u_s%u:\n", func_id, l1);
                    fprintf(out, "\tltgr %s, %s\n", bn, bn);
                    fprintf(out, "\tjghe .L%u_s%u\n", func_id, l2);
                    fprintf(out, "\tsgr %%r0, %s\n", an);
                    fprintf(out, ".L%u_s%u:\n", func_id, l2);
                }
                fprintf(out, "\tlgr %s, %%r0\n", hin);
                fprintf(out, "\tlgr %s, %%r1\n", lon);
            } else if (ins->ops[2].kind == MOP_IMM) {
                MPReg d = ins->ops[0].u.preg;
                MPReg a = ins->ops[1].u.preg;
                int64_t imm = ins->ops[2].u.imm;
                if (d != a) fprintf(out, "\tlgr %s, %s\n", s390_reg_name(d), s390_reg_name(a));
                if (fits_s16(imm))      fprintf(out, "\tmghi %s, %" PRId64 "\n", s390_reg_name(d), imm);
                else if (fits_s32(imm)) fprintf(out, "\tmsgfi %s, %" PRId64 "\n", s390_reg_name(d), imm);
                else { emit_li64_reg(out, "%r0", (uint64_t)imm); fprintf(out, "\tmsgr %s, %%r0\n", s390_reg_name(d)); }
            } else {
                MPReg d = ins->ops[0].u.preg;
                MPReg a = ins->ops[1].u.preg;
                MPReg b = ins->ops[2].u.preg;
                if (d == a) {
                    fprintf(out, "\tmsgr %s, %s\n", s390_reg_name(d), s390_reg_name(b));
                } else if (d == b) {
                    fprintf(out, "\tmsgr %s, %s\n", s390_reg_name(d), s390_reg_name(a));
                } else {
                    fprintf(out, "\tlgr %s, %s\n", s390_reg_name(d), s390_reg_name(a));
                    fprintf(out, "\tmsgr %s, %s\n", s390_reg_name(d), s390_reg_name(b));
                }
            }
            break;
        }

        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR: {
            const char *mn = (ins->op == MI_T2_SHL) ? "sllg"
                           : (ins->op == MI_T2_LSR) ? "srlg" : "srag";
            fprintf(out, "\t%s %s, %s, 0(%s)\n", mn,
                    s390_reg_name(ins->ops[0].u.preg),
                    s390_reg_name(ins->ops[1].u.preg),
                    s390_reg_name(ins->ops[2].u.preg));
            break;
        }

        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            if (ins->op == MI_T2_LSRI && ins->aux_id == 1u) {
                const char *mn = (ins->width == 4u) ? "rll" : "rllg";
                fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                        s390_reg_name(ins->ops[0].u.preg),
                        s390_reg_name(ins->ops[1].u.preg),
                        ins->ops[2].u.imm & 63);
                break;
            }
            const char *mn = (ins->op == MI_T2_SHLI) ? "sllg"
                           : (ins->op == MI_T2_LSRI) ? "srlg" : "srag";
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                    s390_reg_name(ins->ops[0].u.preg),
                    s390_reg_name(ins->ops[1].u.preg),
                    ins->ops[2].u.imm & 63);
            break;
        }

        case MI_T2_DIV: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *an = s390_reg_name(ins->ops[1].u.preg);
            const char *bn = s390_reg_name(ins->ops[2].u.preg);
            if (ins->is_signed) {
                /* Guard INT64_MIN / -1 (z/Architecture dsgr raises Fixed-Point Divide Exception). */
                uint32_t l_div = (*lbl_seq)++, l_done = (*lbl_seq)++;
                fprintf(out, "\tcghi %s, -1\n", bn);
                fprintf(out, "\tjgne .L%u_s%u\n", func_id, l_div);
                fprintf(out, "\tiihf %%r0, 2147483648\n");
                fprintf(out, "\tiilf %%r0, 0\n");
                fprintf(out, "\tcgr %s, %%r0\n", an);
                fprintf(out, "\tjgne .L%u_s%u\n", func_id, l_div);
                if (ins->aux_id != 0u) fprintf(out, "\tlghi %s, 0\n", dn);
                else if (strcmp(dn, an) != 0) fprintf(out, "\tlgr %s, %s\n", dn, an);
                fprintf(out, "\tjg .L%u_s%u\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_div);
                fprintf(out, "\tlgr %%r1, %s\n", an);
                fprintf(out, "\tdsgr %%r0, %s\n", bn);
                fprintf(out, "\tlgr %s, %s\n", dn, (ins->aux_id != 0u) ? "%r0" : "%r1");
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            } else {
                fprintf(out, "\tlghi %%r0, 0\n");
                fprintf(out, "\tlgr %%r1, %s\n", an);
                fprintf(out, "\tdlgr %%r0, %s\n", bn);
                fprintf(out, "\tlgr %s, %s\n", dn, (ins->aux_id != 0u) ? "%r0" : "%r1");
            }
            break;
        }

        case MI_T2_ADDI: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            const char *dn = s390_reg_name(d);
            const char *sn = s390_reg_name(s);
            int64_t imm = ins->ops[2].u.imm;
            if (imm == 0) {
                if (d != s) fprintf(out, "\tlgr %s, %s\n", dn, sn);
            } else if (d == s && fits_s16(imm)) {
                fprintf(out, "\taghi %s, %" PRId64 "\n", dn, imm);
            } else if (imm >= 0 && imm <= 4095) {
                fprintf(out, "\tla %s, %" PRId64 "(%s)\n", dn, imm, sn);
            } else if (fits_s16(imm)) {
                fprintf(out, "\taghik %s, %s, %" PRId64 "\n", dn, sn, imm);
            } else if (fits_s20(imm)) {
                fprintf(out, "\tlay %s, %" PRId64 "(%s)\n", dn, imm, sn);
            } else if (d == s && fits_s32(imm)) {
                fprintf(out, "\tagfi %s, %" PRId64 "\n", dn, imm);
            } else {
                emit_li64_reg(out, "%r0", (uint64_t)imm);
                if (d == s) fprintf(out, "\tagr %s, %%r0\n", dn);
                else        fprintf(out, "\tagrk %s, %s, %%r0\n", dn, sn);
            }
            break;
        }

        case MI_T2_EXT: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            if (ins->is_signed) {
                if (ins->width == 1u)      fprintf(out, "\tlgbr %s, %s\n", dn, sn);
                else if (ins->width == 2u) fprintf(out, "\tlghr %s, %s\n", dn, sn);
                else if (ins->width == 4u) fprintf(out, "\tlgfr %s, %s\n", dn, sn);
                else if (strcmp(dn, sn) != 0) fprintf(out, "\tlgr %s, %s\n", dn, sn);
            } else {
                if (ins->width == 1u)      fprintf(out, "\tllgcr %s, %s\n", dn, sn);
                else if (ins->width == 2u) fprintf(out, "\tllghr %s, %s\n", dn, sn);
                else if (ins->width == 4u) fprintf(out, "\tllgfr %s, %s\n", dn, sn);
                else if (strcmp(dn, sn) != 0) fprintf(out, "\tlgr %s, %s\n", dn, sn);
            }
            break;
        }

        case MI_T2_CMP_SET: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *an = s390_reg_name(ins->ops[1].u.preg);
            const char *bn = s390_reg_name(ins->ops[2].u.preg);
            MCond mc       = ins->ops[3].u.cond;
            fprintf(out, "\t%s %s, %s\n", s390_cond_is_unsigned(mc) ? "clgr" : "cgr", an, bn);
            fprintf(out, "\tlghi %s, 0\n", dn);
            fprintf(out, "\tlocghi %s, 1, %u\n", dn, s390_int_mask(mc));
            break;
        }

        case MI_T2_CMPI_SET: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *an = s390_reg_name(ins->ops[1].u.preg);
            int64_t imm    = ins->ops[2].u.imm;
            MCond mc       = ins->ops[3].u.cond;
            emit_s390_cmpi(out, an, imm, s390_cond_is_unsigned(mc));
            fprintf(out, "\tlghi %s, 0\n", dn);
            fprintf(out, "\tlocghi %s, 1, %u\n", dn, s390_int_mask(mc));
            break;
        }

        case MI_T2_CMP_SELECT: {
            /* ops: (dst, a, b_or_imm, tv_or_imm, fv_or_imm); aux_id = MCond;
             * aux_id2 = 1 for FP compare (aux_width=4/8, is_signed=unord). */
            MPReg d  = ins->ops[0].u.preg;
            const char *dn = s390_reg_name(d);
            MCond mc = (MCond)ins->aux_id;
            uint32_t m;
            if (ins->aux_id2 != 0u) {
                fprintf(out, "\t%s %s, %s\n", ins->aux_width == 8u ? "cdbr" : "cebr",
                        s390_reg_name(ins->ops[1].u.preg), s390_reg_name(ins->ops[2].u.preg));
                m = s390_fp_mask(mc, ins->is_signed ? 1u : 0u);
            } else {
                const char *an = s390_reg_name(ins->ops[1].u.preg);
                if (ins->ops[2].kind == MOP_IMM) {
                    emit_s390_cmpi(out, an, ins->ops[2].u.imm, s390_cond_is_unsigned(mc));
                } else {
                    fprintf(out, "\t%s %s, %s\n", s390_cond_is_unsigned(mc) ? "clgr" : "cgr",
                            an, s390_reg_name(ins->ops[2].u.preg));
                }
                m = s390_int_mask(mc);
            }
            uint32_t inv_m = 15u ^ m;
            bool tv_imm = (ins->ops[3].kind == MOP_IMM);
            bool fv_imm = (ins->ops[4].kind == MOP_IMM);
            if (!tv_imm && d == ins->ops[3].u.preg) {
                if (fv_imm) {
                    fprintf(out, "\tlocghi %s, %" PRId64 ", %u\n", dn, ins->ops[4].u.imm, inv_m);
                } else if (d != ins->ops[4].u.preg) {
                    fprintf(out, "\tlocgr %s, %s, %u\n", dn, s390_reg_name(ins->ops[4].u.preg), inv_m);
                }
            } else if (!fv_imm && d == ins->ops[4].u.preg) {
                if (tv_imm) {
                    fprintf(out, "\tlocghi %s, %" PRId64 ", %u\n", dn, ins->ops[3].u.imm, m);
                } else {
                    fprintf(out, "\tlocgr %s, %s, %u\n", dn, s390_reg_name(ins->ops[3].u.preg), m);
                }
            } else {
                if (fv_imm) {
                    fprintf(out, "\tlghi %s, %" PRId64 "\n", dn, ins->ops[4].u.imm);
                } else {
                    fprintf(out, "\tlgr %s, %s\n", dn, s390_reg_name(ins->ops[4].u.preg));
                }
                if (tv_imm) {
                    fprintf(out, "\tlocghi %s, %" PRId64 ", %u\n", dn, ins->ops[3].u.imm, m);
                } else {
                    fprintf(out, "\tlocgr %s, %s, %u\n", dn, s390_reg_name(ins->ops[3].u.preg), m);
                }
            }
            break;
        }

        case MI_T2_SELECT: {
            MPReg d  = ins->ops[0].u.preg;
            MPReg cn = ins->ops[1].u.preg;
            MPReg t  = ins->ops[2].u.preg;
            MPReg f  = ins->ops[3].u.preg;
            fprintf(out, "\ttmll %s, 255\n", s390_reg_name(cn));
            if (d == t) {
                if (d != f) fprintf(out, "\tlocgr %s, %s, 8\n", s390_reg_name(d), s390_reg_name(f));
            } else if (d == f) {
                fprintf(out, "\tlocgr %s, %s, 7\n", s390_reg_name(d), s390_reg_name(t));
            } else {
                fprintf(out, "\tlgr %s, %s\n", s390_reg_name(d), s390_reg_name(f));
                fprintf(out, "\tlocgr %s, %s, 7\n", s390_reg_name(d), s390_reg_name(t));
            }
            break;
        }

        case MI_T2_FSELECT: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *cn = s390_reg_name(ins->ops[1].u.preg);
            const char *tn = s390_reg_name(ins->ops[2].u.preg);
            const char *fn = s390_reg_name(ins->ops[3].u.preg);
            uint32_t l_f = (*lbl_seq)++, l_e = (*lbl_seq)++;
            fprintf(out, "\ttmll %s, 255\n", cn);
            fprintf(out, "\tjge .L%u_s%u\n", func_id, l_f);
            if (strcmp(dn, tn) != 0) fprintf(out, "\tldr %s, %s\n", dn, tn);
            fprintf(out, "\tjg .L%u_s%u\n", func_id, l_e);
            fprintf(out, ".L%u_s%u:\n", func_id, l_f);
            if (strcmp(dn, fn) != 0) fprintf(out, "\tldr %s, %s\n", dn, fn);
            fprintf(out, ".L%u_s%u:\n", func_id, l_e);
            break;
        }

        case MI_T2_LOAD_IMM_FP: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            uint64_t bits  = (uint64_t)ins->ops[1].u.imm;
            if (ins->width == 4u) {
                uint64_t hi_bits = (bits & 0xFFFFFFFFu) << 32u;
                if (hi_bits == 0u) {
                    fprintf(out, "\tlzdr %s\n", dn);
                } else {
                    uint32_t cid = s390_const_add(cpool, hi_bits, 8u);
                    fprintf(out, "\tlgrl %%r0, .Lfc_%u_%u\n", func_id, cid);
                    fprintf(out, "\tldgr %s, %%r0\n", dn);
                }
            } else {
                if (bits == 0u) {
                    fprintf(out, "\tlzdr %s\n", dn);
                } else {
                    uint32_t cid = s390_const_add(cpool, bits, 8u);
                    fprintf(out, "\tlgrl %%r0, .Lfc_%u_%u\n", func_id, cid);
                    fprintf(out, "\tldgr %s, %%r0\n", dn);
                }
            }
            break;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tldr %s, %s\n", s390_reg_name(d), s390_reg_name(s));
            break;
        }

        case MI_T2_VMOV_S2G: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            fprintf(out, "\tlgdr %s, %s\n", dn, sn);
            if (ins->width == 4u) fprintf(out, "\tsrlg %s, %s, 32\n", dn, dn);
            break;
        }

        case MI_T2_VMOV_G2S: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            if (ins->width == 4u) {
                fprintf(out, "\tsllg %%r0, %s, 32\n", sn);
                fprintf(out, "\tldgr %s, %%r0\n", dn);
            } else {
                fprintf(out, "\tldgr %s, %s\n", dn, sn);
            }
            break;
        }

        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV: {
            bool is_d = (ins->width == 8u);
            const char *mn = (ins->op == MI_T2_FADD) ? (is_d ? "adbr" : "aebr")
                           : (ins->op == MI_T2_FSUB) ? (is_d ? "sdbr" : "sebr")
                           : (ins->op == MI_T2_FMUL) ? (is_d ? "mdbr" : "meebr")
                                                     : (is_d ? "ddbr" : "debr");
            MPReg d = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg b = ins->ops[2].u.preg;
            if (d == a) {
                fprintf(out, "\t%s %s, %s\n", mn, s390_reg_name(d), s390_reg_name(b));
            } else if (d == b && (ins->op == MI_T2_FADD || ins->op == MI_T2_FMUL)) {
                fprintf(out, "\t%s %s, %s\n", mn, s390_reg_name(d), s390_reg_name(a));
            } else {
                fprintf(out, "\tldr %s, %s\n", s390_reg_name(d), s390_reg_name(a));
                fprintf(out, "\t%s %s, %s\n", mn, s390_reg_name(d), s390_reg_name(b));
            }
            break;
        }

        case MI_T2_FNEG:
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "lcdbr" : "lcebr",
                    s390_reg_name(ins->ops[0].u.preg), s390_reg_name(ins->ops[1].u.preg));
            break;

        case MI_T2_FABS:
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "lpdbr" : "lpebr",
                    s390_reg_name(ins->ops[0].u.preg), s390_reg_name(ins->ops[1].u.preg));
            break;

        case MI_T2_FSQRT:
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "sqdbr" : "sqebr",
                    s390_reg_name(ins->ops[0].u.preg), s390_reg_name(ins->ops[1].u.preg));
            break;

        case MI_T2_FCVT_F2F:
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "ldebr" : "ledbr",
                    s390_reg_name(ins->ops[0].u.preg), s390_reg_name(ins->ops[1].u.preg));
            break;

        case MI_T2_FCVT_I2F: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            bool is_d = (ins->width == 8u);
            if (ins->is_signed) {
                fprintf(out, "\t%s %s, %s\n", is_d ? "cdgbr" : "cegbr", dn, sn);
            } else {
                fprintf(out, "\t%s %s, 0, %s, 0\n", is_d ? "cdlgbr" : "celgbr", dn, sn);
            }
            break;
        }

        case MI_T2_FCVT_F2I: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            bool src_d = (ins->aux_width == 8u);
            uint8_t dw = ins->width;
            PirFptoiMode mode = (PirFptoiMode)ins->aux_id;

            if (mode == PIR_FPTOI_UNSAFE) {
                if (ins->is_signed) {
                    fprintf(out, "\t%s %s, 5, %s\n", src_d ? "cgdbr" : "cgebr", dn, sn);
                } else {
                    fprintf(out, "\t%s %s, 5, %s, 0\n", src_d ? "clgdbr" : "clgebr", dn, sn);
                }
                break;
            }

            const char *cmpr = src_d ? "cdbr" : "cebr";
            const char *cmpm = src_d ? "cdb"  : "ceb";
            PirFptoiBounds b = pir_isel_fptoi_bounds(ins->is_signed, dw);
            uint64_t lo_c = b.lo_f64_bits;
            uint64_t hi_c = b.hi_f64_bits;
            bool lo_lt = b.lo_use_lt;
            if (!src_d) {
                double dlo = 0.0, dhi = 0.0;
                memcpy(&dlo, &b.lo_f64_bits, 8u);
                memcpy(&dhi, &b.hi_f64_bits, 8u);
                float flo = (float)dlo, fhi = (float)dhi;
                uint32_t u32_lo = 0u, u32_hi = 0u;
                memcpy(&u32_lo, &flo, 4u);
                memcpy(&u32_hi, &fhi, 4u);
                lo_c = u32_lo;
                hi_c = u32_hi;
                if (ins->is_signed && dw == 4u) lo_lt = true;
            }

            uint32_t l_nan = (*lbl_seq)++, l_min = (*lbl_seq)++,
                     l_max = (*lbl_seq)++, l_done = (*lbl_seq)++;
            uint32_t cmin = s390_const_add(cpool, lo_c, src_d ? 8u : 4u);
            uint32_t cmax = s390_const_add(cpool, hi_c, src_d ? 8u : 4u);

            fprintf(out, "\t%s %s, %s\n", cmpr, sn, sn);
            fprintf(out, "\tjgo .L%u_s%u\n", func_id, l_nan);
            fprintf(out, "\tlarl %%r1, .Lfc_%u_%u\n", func_id, cmin);
            fprintf(out, "\t%s %s, 0(%%r1)\n", cmpm, sn);
            fprintf(out, "\t%s .L%u_s%u\n", lo_lt ? "jgl" : "jgle", func_id, l_min);
            fprintf(out, "\tlarl %%r1, .Lfc_%u_%u\n", func_id, cmax);
            fprintf(out, "\t%s %s, 0(%%r1)\n", cmpm, sn);
            fprintf(out, "\tjghe .L%u_s%u\n", func_id, l_max);
            if (ins->is_signed) {
                fprintf(out, "\t%s %s, 5, %s\n", src_d ? "cgdbr" : "cgebr", dn, sn);
            } else {
                fprintf(out, "\t%s %s, 5, %s, 0\n", src_d ? "clgdbr" : "clgebr", dn, sn);
            }
            fprintf(out, "\tjg .L%u_s%u\n", func_id, l_done);

            fprintf(out, ".L%u_s%u:\n", func_id, l_nan);
            if (mode == PIR_FPTOI_TRAP) {
                fprintf(out, "\t.short 0x0000\n");
            } else {
                fprintf(out, "\tlghi %s, 0\n\tjg .L%u_s%u\n", dn, func_id, l_done);
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_min);
            if (mode == PIR_FPTOI_TRAP) {
                fprintf(out, "\t.short 0x0000\n");
            } else {
                emit_li64_reg(out, dn, b.sat_min);
                fprintf(out, "\tjg .L%u_s%u\n", func_id, l_done);
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_max);
            if (mode == PIR_FPTOI_TRAP) {
                fprintf(out, "\t.short 0x0000\n");
            } else {
                emit_li64_reg(out, dn, b.sat_max);
            }
            fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            break;
        }

        case MI_T2_FCMP_SET: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *an = s390_reg_name(ins->ops[1].u.preg);
            const char *bn = s390_reg_name(ins->ops[2].u.preg);
            MCond mc       = ins->ops[3].u.cond;
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "cdbr" : "cebr", an, bn);
            fprintf(out, "\tlghi %s, 0\n", dn);
            fprintf(out, "\tlocghi %s, 1, %u\n", dn, s390_fp_mask(mc, ins->aux_id));
            break;
        }

        case MI_T2_B:
            fprintf(out, "\tjg %sBB%u_%u\n", lp, func_id, s390_redir(ec, ins->ops[0].u.block_id));
            break;

        case MI_T2_BC: {
            const char *an = s390_reg_name(ins->ops[0].u.preg);
            const char *bn = s390_reg_name(ins->ops[1].u.preg);
            MCond mc       = ins->ops[2].u.cond;
            uint32_t tb    = s390_redir(ec, ins->ops[3].u.block_id);
            if (ec->use_short_cb) {
                fprintf(out, "\t%s %s, %s, %u, %sBB%u_%u\n",
                        s390_cond_is_unsigned(mc) ? "clgrj" : "cgrj",
                        an, bn, s390_int_mask(mc), lp, func_id, tb);
            } else {
                fprintf(out, "\t%s %s, %s\n", s390_cond_is_unsigned(mc) ? "clgr" : "cgr", an, bn);
                fprintf(out, "\tbrcl %u, %sBB%u_%u\n", s390_int_mask(mc), lp, func_id, tb);
            }
            break;
        }

        case MI_T2_BCI: {
            const char *an = s390_reg_name(ins->ops[0].u.preg);
            int64_t imm    = ins->ops[1].u.imm;
            MCond mc       = ins->ops[2].u.cond;
            uint32_t tb    = s390_redir(ec, ins->ops[3].u.block_id);
            bool is_u      = s390_cond_is_unsigned(mc);
            if (ec->use_short_cb && !is_u && imm >= -128 && imm <= 127) {
                fprintf(out, "\tcgij %s, %" PRId64 ", %u, %sBB%u_%u\n",
                        an, imm, s390_int_mask(mc), lp, func_id, tb);
            } else if (ec->use_short_cb && is_u && (uint64_t)imm <= 255u) {
                fprintf(out, "\tclgij %s, %" PRIu64 ", %u, %sBB%u_%u\n",
                        an, (uint64_t)imm, s390_int_mask(mc), lp, func_id, tb);
            } else {
                emit_s390_cmpi(out, an, imm, is_u);
                fprintf(out, "\tbrcl %u, %sBB%u_%u\n", s390_int_mask(mc), lp, func_id, tb);
            }
            break;
        }

        case MI_T2_FBC: {
            const char *an = s390_reg_name(ins->ops[0].u.preg);
            const char *bn = s390_reg_name(ins->ops[1].u.preg);
            MCond mc       = ins->ops[2].u.cond;
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "cdbr" : "cebr", an, bn);
            fprintf(out, "\tbrcl %u, %sBB%u_%u\n", s390_fp_mask(mc, ins->aux_id), lp, func_id, s390_redir(ec, ins->ops[3].u.block_id));
            break;
        }

        case MI_T2_BR_NZ:
            fprintf(out, "\ttmll %s, 255\n", s390_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tjgne %sBB%u_%u\n", lp, func_id, s390_redir(ec, ins->ops[1].u.block_id));
            break;

        case MI_T2_BR_Z:
            fprintf(out, "\ttmll %s, 255\n", s390_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tjge %sBB%u_%u\n", lp, func_id, s390_redir(ec, ins->ops[1].u.block_id));
            break;

        case MI_T2_SWITCH_TBL: {
            const char *idx = s390_reg_name(ins->ops[0].u.preg);
            uint32_t jtid   = ins->ops[1].u.jtable_id;
            fprintf(out, "\tsllg %%r1, %s, 3\n", idx);
            fprintf(out, "\tlarl %%r0, .Ljt_%u_%u\n", func_id, jtid);
            fprintf(out, "\tagr %%r1, %%r0\n");
            fprintf(out, "\tlg %%r1, 0(%%r1)\n");
            fprintf(out, "\tbr %%r1\n");
            break;
        }

        case MI_T2_CALL:
            fputs("\tbrasl %r14, ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, pir_asm_quote_leading_dot);
            fputc('\n', out);
            break;

        case MI_T2_CALL_IND:
            fprintf(out, "\tbasr %%r14, %s\n", s390_reg_name(ins->ops[0].u.preg));
            break;

        case MI_T2_DMB:
            fprintf(out, "\tbcr 14, 0\n");
            break;

        case MI_T2_ATOMIC_RMW: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *pn = s390_reg_name(ins->ops[1].u.preg);
            const char *vn = s390_reg_name(ins->ops[2].u.preg);
            uint32_t op = ins->aux_id;
            uint32_t l_retry = (*lbl_seq)++;
            fprintf(out, "\tbcr 14, 0\n");
            if (ins->width == 8u) {
                fprintf(out, "\tlg %%r0, 0(%s)\n", pn);
                fprintf(out, ".L%u_s%u:\n", func_id, l_retry);
                if (op == 0u)      fprintf(out, "\tagrk %%r1, %%r0, %s\n", vn);
                else if (op == 1u) fprintf(out, "\tsgrk %%r1, %%r0, %s\n", vn);
                else if (op == 2u) fprintf(out, "\tngrk %%r1, %%r0, %s\n", vn);
                else if (op == 3u) fprintf(out, "\togrk %%r1, %%r0, %s\n", vn);
                else if (op == 4u) fprintf(out, "\txgrk %%r1, %%r0, %s\n", vn);
                else               fprintf(out, "\tlgr %%r1, %s\n", vn);
                fprintf(out, "\tcsg %%r0, %%r1, 0(%s)\n", pn);
                fprintf(out, "\tjgne .L%u_s%u\n", func_id, l_retry);
                fprintf(out, "\tlgr %s, %%r0\n", dn);
            } else {
                fprintf(out, "\tllgf %%r0, 0(%s)\n", pn);
                fprintf(out, ".L%u_s%u:\n", func_id, l_retry);
                if (op == 0u)      fprintf(out, "\tagrk %%r1, %%r0, %s\n", vn);
                else if (op == 1u) fprintf(out, "\tsgrk %%r1, %%r0, %s\n", vn);
                else if (op == 2u) fprintf(out, "\tngrk %%r1, %%r0, %s\n", vn);
                else if (op == 3u) fprintf(out, "\togrk %%r1, %%r0, %s\n", vn);
                else if (op == 4u) fprintf(out, "\txgrk %%r1, %%r0, %s\n", vn);
                else               fprintf(out, "\tlgr %%r1, %s\n", vn);
                fprintf(out, "\tcs %%r0, %%r1, 0(%s)\n", pn);
                fprintf(out, "\tjgne .L%u_s%u\n", func_id, l_retry);
                fprintf(out, "\tllgfr %s, %%r0\n", dn);
            }
            fprintf(out, "\tbcr 14, 0\n");
            break;
        }

        case MI_T2_ATOMIC_CAS: {
            const char *old_n = s390_reg_name(ins->ops[0].u.preg);
            const char *ok_n  = s390_reg_name(ins->ops[1].u.preg);
            const char *pn    = s390_reg_name(ins->ops[2].u.preg);
            const char *en    = s390_reg_name(ins->ops[3].u.preg);
            const char *dn    = s390_reg_name(ins->ops[4].u.preg);
            fprintf(out, "\tbcr 14, 0\n");
            fprintf(out, "\tlgr %%r0, %s\n", en);
            fprintf(out, "\tlgr %%r1, %s\n", dn);
            if (ins->width == 8u) {
                fprintf(out, "\tcsg %%r0, %%r1, 0(%s)\n", pn);
                fprintf(out, "\tlgr %s, %%r0\n", old_n);
            } else {
                fprintf(out, "\tcs %%r0, %%r1, 0(%s)\n", pn);
                fprintf(out, "\tllgfr %s, %%r0\n", old_n);
            }
            fprintf(out, "\tlghi %s, 0\n", ok_n);
            fprintf(out, "\tlocghi %s, 1, 8\n", ok_n);
            fprintf(out, "\tbcr 14, 0\n");
            break;
        }

        case MI_T2_ADJ_SP: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            uint64_t al = (uint64_t)ins->ops[2].u.imm;
            if (al < 16u) al = 16u;
            uint64_t out_area = (uint64_t)ins->aux_id;
            /* Round size up to al (+ al padding if al > 16), subtract from %r15, update backchain. */
            emit_li64_reg(out, "%r0", al - 1u);
            fprintf(out, "\tagrk %%r1, %s, %%r0\n", sn);
            emit_li64_reg(out, "%r0", ~(al - 1u));
            fprintf(out, "\tngr %%r1, %%r0\n");
            if (al > 16u) {
                emit_li64_reg(out, "%r0", al);
                fprintf(out, "\tagr %%r1, %%r0\n");
            }
            fprintf(out, "\tsgr %%r15, %%r1\n");
            fprintf(out, "\tstg %%r11, 0(%%r15)\n");
            if (fits_s16((int64_t)out_area)) {
                fprintf(out, "\taghik %s, %%r15, %" PRIu64 "\n", dn, out_area);
            } else {
                emit_li64_reg(out, "%r0", out_area);
                fprintf(out, "\tagrk %s, %%r15, %%r0\n", dn);
            }
            if (al > 16u) {
                emit_li64_reg(out, "%r0", al - 1u);
                fprintf(out, "\tagr %s, %%r0\n", dn);
                emit_li64_reg(out, "%r0", ~(al - 1u));
                fprintf(out, "\tngr %s, %%r0\n", dn);
            }
            break;
        }

        case MI_VA_START: {
            const char *ap = s390_reg_name(ins->ops[0].u.preg);
            int64_t gpr    = ins->ops[1].u.imm;
            int64_t fpr    = ins->ops[2].u.imm;
            int64_t oaa    = ins->ops[3].u.imm;
            fprintf(out, "\tlghi %%r0, %" PRId64 "\n", gpr);
            fprintf(out, "\tstg %%r0, 0(%s)\n", ap);
            fprintf(out, "\tlghi %%r0, %" PRId64 "\n", fpr);
            fprintf(out, "\tstg %%r0, 8(%s)\n", ap);
            if (fits_s20(oaa)) {
                fprintf(out, "\tlay %%r0, %" PRId64 "(%%r11)\n", oaa);
            } else {
                emit_li64_reg(out, "%r0", (uint64_t)oaa);
                fprintf(out, "\tagr %%r0, %%r11\n");
            }
            fprintf(out, "\tstg %%r0, 16(%s)\n", ap);
            fprintf(out, "\tstg %%r11, 24(%s)\n", ap);
            break;
        }

        case MI_T2_TRAP:
            fprintf(out, "\t.short 0x0000\n");
            break;

        case MI_NOP:
            break;

        default:
            pir_asm_unexpected_op("s390x", ins->op);
    }
}

static bool s390x_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    PirAsmBaseCtx *ctx = (PirAsmBaseCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    uint32_t func_id = mf->fn_index;

    pir_asm_emit_func_prologue(out, mod, target, mf, 3u, "@", pir_asm_quote_leading_dot);

    PirConstPool  cpool = {0};
    S390SymPool   spool = {0};
    uint32_t lbl_seq = 0u;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);

    uint32_t total_insts = 0u;
    for (uint32_t bi = 0u; bi < mf->blocks.len; ++bi) {
        total_insts += mf->blocks.data[bi].insts.len;
    }

    S390EmitCtx ec;
    ec.out          = out;
    ec.target       = target;
    ec.func_id      = func_id;
    ec.cpool        = &cpool;
    ec.spool        = &spool;
    ec.lbl_seq      = &lbl_seq;
    ec.blk_redir    = blk_redir;
    ec.use_short_cb = (total_insts < 400u);

    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_T2_B, true, emit_inst_s390x, &ec);

    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_quote_leading_dot);
    fputc('\n', out);

    const char *lp = pir_asm_lbl_pfx(target);
    if (cpool.len > 0u || spool.len > 0u || mf->jtables.len > 0u) {
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t i = 0u; i < cpool.len; ++i) {
            fprintf(out, "\t.p2align 3\n.Lfc_%u_%u:\n", func_id, i);
            if (cpool.data[i].width == 8u) {
                fprintf(out, "\t.quad 0x%016" PRIx64 "\n", cpool.data[i].bits);
            } else {
                fprintf(out, "\t.long 0x%08" PRIx32 "\n", (uint32_t)(cpool.data[i].bits & 0xFFFFFFFFu));
            }
        }
        for (uint32_t i = 0u; i < spool.len; ++i) {
            fprintf(out, "\t.p2align 3\n.Lsy_%u_%u:\n", func_id, i);
            fputs("\t.quad ", out);
            pir_asm_emit_sym(out, target, spool.data[i].name, NULL, pir_asm_quote_leading_dot);
            if (spool.data[i].is_tls) {
                fputs("@NTPOFF\n", out);
            } else if (spool.data[i].offset != 0) {
                fprintf(out, "%+" PRId64 "\n", spool.data[i].offset);
            } else {
                fputc('\n', out);
            }
        }
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align 3\n.Ljt_%u_%u:\n", func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                uint32_t tgt = blk_redir ? blk_redir[jt->targets[e]] : jt->targets[e];
                fprintf(out, "\t.quad %sBB%u_%u\n", lp, func_id, tgt);
            }
        }
        fprintf(out, "\n");
    }

    free(blk_redir);
    free(blk_skip);
    pir_const_pool_free(&cpool);
    free(spool.data);
    return true;
}

void pir_s390x_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    PirAsmBaseCtx *ctx = (PirAsmBaseCtx *)calloc(1u, sizeof(PirAsmBaseCtx));
    if (!ctx) abort();
    ctx->out         = out;
    ctx->target      = target;
    ctx->needs_quote = pir_asm_quote_leading_dot;

    em->ctx                = ctx;
    em->emit_module_header = pir_asm_std_emit_header;
    em->emit_function      = s390x_emit_function;
    em->emit_globals       = pir_asm_std_emit_globals;
    em->emit_module_footer = pir_asm_std_emit_footer;
}
