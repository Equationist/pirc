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

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE                *out;
    const PirTargetSpec *target;
} S390xAsmCtx;

static bool s390x_needs_sym_quote(const char *name) {
    return name && name[0] == '.';
}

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
    uint64_t *vals;
    uint8_t  *widths;
    uint32_t  len;
    uint32_t  cap;
} S390ConstPool;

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

static uint32_t s390_const_add(S390ConstPool *cp, uint64_t val, uint8_t w) {
    for (uint32_t i = 0u; i < cp->len; ++i) {
        if (cp->widths[i] == w && cp->vals[i] == val) return i;
    }
    if (cp->len == cp->cap) {
        uint32_t ncap = cp->cap ? cp->cap * 2u : 16u;
        cp->vals   = (uint64_t *)realloc(cp->vals, (size_t)ncap * sizeof(uint64_t));
        cp->widths = (uint8_t  *)realloc(cp->widths, (size_t)ncap * sizeof(uint8_t));
        if (!cp->vals || !cp->widths) abort();
        cp->cap = ncap;
    }
    uint32_t id = cp->len++;
    cp->vals[id]   = val;
    cp->widths[id] = w;
    return id;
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
    switch (c) {
        case MCOND_EQ: return 8u;
        case MCOND_NE: return 7u;
        case MCOND_LT: case MCOND_CC: return 4u;
        case MCOND_LE: case MCOND_LS: return 12u;
        case MCOND_GT: case MCOND_HI: return 2u;
        case MCOND_GE: case MCOND_CS: return 10u;
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP: return 8u;
    }
    return 8u;
}

static uint32_t s390_fp_mask(MCond c, uint32_t unord) {
    /* SystemZ BFP compare CC masks: EQ=8, LT=4, GT=2, UN=1 */
    uint32_t m = 0u;
    switch (c) {
        case MCOND_EQ: m = 8u; break;
        case MCOND_NE: m = 6u; break; /* LT | GT */
        case MCOND_LT: m = 4u; break;
        case MCOND_LE: m = 12u; break;
        case MCOND_GT: m = 2u; break;
        case MCOND_GE: m = 10u; break;
        case MCOND_CS: case MCOND_CC: case MCOND_MI: case MCOND_PL:
        case MCOND_VS: case MCOND_VC: case MCOND_HI: case MCOND_LS:
        case MCOND_P:  case MCOND_NP: m = 8u; break;
    }
    if (unord != 0u) m |= 1u;
    return m;
}

static void emit_inst_s390x(FILE *out, const PirTargetSpec *target, uint32_t func_id,
                            const MInst *ins, S390ConstPool *cpool, S390SymPool *spool,
                            uint32_t *lbl_seq) {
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
            int64_t fsz = ins->ops[0].u.imm;
            if (ins->aux_id != 0u) {
                /* Variadic prologue: save %r2..%r15 and %f0/%f2/%f4/%f6 into caller's 160B save area. */
                fprintf(out, "\tstmg %%r2, %%r15, 16(%%r15)\n");
                fprintf(out, "\tstd %%f0, 128(%%r15)\n");
                fprintf(out, "\tstd %%f2, 136(%%r15)\n");
                fprintf(out, "\tstd %%f4, 144(%%r15)\n");
                fprintf(out, "\tstd %%f6, 152(%%r15)\n");
            } else {
                fprintf(out, "\tstmg %%r6, %%r15, 48(%%r15)\n");
            }
            fprintf(out, "\tlgr %%r11, %%r15\n");
            if (fits_s16(-fsz))      fprintf(out, "\taghi %%r15, %" PRId64 "\n", -fsz);
            else if (fits_s32(-fsz)) fprintf(out, "\tagfi %%r15, %" PRId64 "\n", -fsz);
            else { emit_li64_reg(out, "%r0", (uint64_t)(-fsz)); fprintf(out, "\tagr %%r15, %%r0\n"); }
            fprintf(out, "\tstg %%r11, 0(%%r15)\n");
            break;
        }

        case MI_T2_POP:
            fprintf(out, "\tlmg %%r6, %%r15, 48(%%r11)\n");
            break;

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

        case MI_T2_ST: {
            const char *sn = s390_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t imm = 0;
            const char *br = emit_addr_r1(out, base, disp, &imm);
            const char *mn = (ins->width == 1u) ? "stcy"
                           : (ins->width == 2u) ? "sthy"
                           : (ins->width == 4u) ? "sty" : "stg";
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", mn, sn, imm, br);
            break;
        }

        case MI_T2_VLD: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t imm = 0;
            const char *br = emit_addr_r1(out, base, disp, &imm);
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n",
                    ins->width == 8u ? "ldy" : "ley", dn, imm, br);
            break;
        }

        case MI_T2_VST: {
            const char *sn = s390_reg_name(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t imm = 0;
            const char *br = emit_addr_r1(out, base, disp, &imm);
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n",
                    ins->width == 8u ? "stdy" : "stey", sn, imm, br);
            break;
        }

        case MI_T2_ADD: case MI_T2_SUB:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            const char *mn = (ins->op == MI_T2_ADD) ? "agrk"
                           : (ins->op == MI_T2_SUB) ? "sgrk"
                           : (ins->op == MI_T2_AND) ? "ngrk"
                           : (ins->op == MI_T2_OR)  ? "ogrk" : "xgrk";
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    s390_reg_name(ins->ops[0].u.preg),
                    s390_reg_name(ins->ops[1].u.preg),
                    s390_reg_name(ins->ops[2].u.preg));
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
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            int64_t imm = ins->ops[2].u.imm;
            if (imm == 0) {
                if (strcmp(dn, sn) != 0) fprintf(out, "\tlgr %s, %s\n", dn, sn);
            } else if (fits_s16(imm)) {
                fprintf(out, "\taghik %s, %s, %" PRId64 "\n", dn, sn, imm);
            } else if (fits_s20(imm)) {
                fprintf(out, "\tlay %s, %" PRId64 "(%s)\n", dn, imm, sn);
            } else {
                emit_li64_reg(out, "%r0", (uint64_t)imm);
                fprintf(out, "\tagrk %s, %s, %%r0\n", dn, sn);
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
            fprintf(out, "\tlghi %%r0, 1\n");
            fprintf(out, "\tlocgr %s, %%r0, %u\n", dn, s390_int_mask(mc));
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
            const char *cmpr = src_d ? "cdbr" : "cebr";
            const char *cmpm = src_d ? "cdb"  : "ceb";

            uint32_t l_nan = (*lbl_seq)++, l_min = (*lbl_seq)++,
                     l_max = (*lbl_seq)++, l_done = (*lbl_seq)++;

            /* NaN -> 0 */
            fprintf(out, "\t%s %s, %s\n", cmpr, sn, sn);
            fprintf(out, "\tjgo .L%u_s%u\n", func_id, l_nan);

            if (ins->is_signed) {
                uint64_t min_f = 0u, max_f = 0u;
                uint64_t min_i = 0u, max_i = 0u;
                if (dw == 1u) {
                    min_f = src_d ? UINT64_C(0xC060000000000000) : UINT64_C(0xC3000000);
                    max_f = src_d ? UINT64_C(0x405FC00000000000) : UINT64_C(0x42FE0000);
                    min_i = UINT64_C(0xFFFFFFFFFFFFFF80); max_i = 127u;
                } else if (dw == 2u) {
                    min_f = src_d ? UINT64_C(0xC0E0000000000000) : UINT64_C(0xC7000000);
                    max_f = src_d ? UINT64_C(0x40DFFFC000000000) : UINT64_C(0x46FFFE00);
                    min_i = UINT64_C(0xFFFFFFFFFFFF8000); max_i = 32767u;
                } else if (dw == 4u) {
                    min_f = src_d ? UINT64_C(0xC1E0000000000000) : UINT64_C(0xCF000000);
                    max_f = src_d ? UINT64_C(0x41DFFFFFFFC00000) : UINT64_C(0x4F000000);
                    min_i = UINT64_C(0xFFFFFFFF80000000); max_i = UINT64_C(0x7FFFFFFF);
                } else {
                    min_f = src_d ? UINT64_C(0xC3E0000000000000) : UINT64_C(0xDF000000);
                    max_f = src_d ? UINT64_C(0x43E0000000000000) : UINT64_C(0x5F000000);
                    min_i = UINT64_C(0x8000000000000000); max_i = UINT64_C(0x7FFFFFFFFFFFFFFF);
                }
                uint32_t cmin = s390_const_add(cpool, min_f, src_d ? 8u : 4u);
                uint32_t cmax = s390_const_add(cpool, max_f, src_d ? 8u : 4u);
                fprintf(out, "\tlarl %%r1, .Lfc_%u_%u\n", func_id, cmin);
                fprintf(out, "\t%s %s, 0(%%r1)\n", cmpm, sn);
                fprintf(out, "\tjgle .L%u_s%u\n", func_id, l_min);
                fprintf(out, "\tlarl %%r1, .Lfc_%u_%u\n", func_id, cmax);
                fprintf(out, "\t%s %s, 0(%%r1)\n", cmpm, sn);
                fprintf(out, "\tjghe .L%u_s%u\n", func_id, l_max);
                fprintf(out, "\t%s %s, 5, %s\n", src_d ? "cgdbr" : "cgebr", dn, sn);
                fprintf(out, "\tjg .L%u_s%u\n", func_id, l_done);

                fprintf(out, ".L%u_s%u:\n\tlghi %s, 0\n\tjg .L%u_s%u\n", func_id, l_nan, dn, func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_min);
                emit_li64_reg(out, dn, min_i);
                fprintf(out, "\tjg .L%u_s%u\n", func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_max);
                emit_li64_reg(out, dn, max_i);
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            } else {
                uint64_t max_f = 0u, max_u = 0u;
                if (dw == 1u) {
                    max_f = src_d ? UINT64_C(0x406FE00000000000) : UINT64_C(0x437F0000);
                    max_u = 255u;
                } else if (dw == 2u) {
                    max_f = src_d ? UINT64_C(0x40EFFFE000000000) : UINT64_C(0x477FFF00);
                    max_u = 65535u;
                } else if (dw == 4u) {
                    max_f = src_d ? UINT64_C(0x41EFFFFFFFE00000) : UINT64_C(0x4F800000);
                    max_u = UINT64_C(0xFFFFFFFF);
                } else {
                    max_f = src_d ? UINT64_C(0x43F0000000000000) : UINT64_C(0x5F800000);
                    max_u = UINT64_MAX;
                }
                uint32_t czero = s390_const_add(cpool, 0u, src_d ? 8u : 4u);
                uint32_t cmax  = s390_const_add(cpool, max_f, src_d ? 8u : 4u);
                fprintf(out, "\tlarl %%r1, .Lfc_%u_%u\n", func_id, czero);
                fprintf(out, "\t%s %s, 0(%%r1)\n", cmpm, sn);
                fprintf(out, "\tjgle .L%u_s%u\n", func_id, l_nan);
                fprintf(out, "\tlarl %%r1, .Lfc_%u_%u\n", func_id, cmax);
                fprintf(out, "\t%s %s, 0(%%r1)\n", cmpm, sn);
                fprintf(out, "\tjghe .L%u_s%u\n", func_id, l_max);
                fprintf(out, "\t%s %s, 5, %s, 0\n", src_d ? "clgdbr" : "clgebr", dn, sn);
                fprintf(out, "\tjg .L%u_s%u\n", func_id, l_done);

                fprintf(out, ".L%u_s%u:\n\tlghi %s, 0\n\tjg .L%u_s%u\n", func_id, l_nan, dn, func_id, l_done);
                fprintf(out, ".L%u_s%u:\n", func_id, l_max);
                emit_li64_reg(out, dn, max_u);
                fprintf(out, ".L%u_s%u:\n", func_id, l_done);
            }
            break;
        }

        case MI_T2_FCMP_SET: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *an = s390_reg_name(ins->ops[1].u.preg);
            const char *bn = s390_reg_name(ins->ops[2].u.preg);
            MCond mc       = ins->ops[3].u.cond;
            fprintf(out, "\t%s %s, %s\n", ins->width == 8u ? "cdbr" : "cebr", an, bn);
            fprintf(out, "\tlghi %s, 0\n", dn);
            fprintf(out, "\tlghi %%r0, 1\n");
            fprintf(out, "\tlocgr %s, %%r0, %u\n", dn, s390_fp_mask(mc, ins->aux_id));
            break;
        }

        case MI_T2_B:
            fprintf(out, "\tjg .L%u_b%u\n", func_id, ins->ops[0].u.block_id);
            break;

        case MI_T2_BC: {
            const char *an = s390_reg_name(ins->ops[0].u.preg);
            const char *bn = s390_reg_name(ins->ops[1].u.preg);
            MCond mc       = ins->ops[2].u.cond;
            fprintf(out, "\t%s %s, %s\n", s390_cond_is_unsigned(mc) ? "clgr" : "cgr", an, bn);
            fprintf(out, "\tbrcl %u, .L%u_b%u\n", s390_int_mask(mc), func_id, ins->ops[3].u.block_id);
            break;
        }

        case MI_T2_BR_NZ:
            fprintf(out, "\ttmll %s, 255\n", s390_reg_name(ins->ops[0].u.preg));
            fprintf(out, "\tjgne .L%u_b%u\n", func_id, ins->ops[1].u.block_id);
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
            fprintf(out, "\tbrasl %%r14, %s\n", ins->ops[0].u.sym.name);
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
            fprintf(out, "\tlghi %%r0, 1\n");
            fprintf(out, "\tlocgr %s, %%r0, 8\n", ok_n);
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

        default:
            break;
    }
}

static bool s390x_emit_header(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    S390xAsmCtx *ctx = (S390xAsmCtx *)em->ctx;
    (void)target;
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static bool s390x_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    S390xAsmCtx *ctx = (S390xAsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const PirFunction *fn = mf->pir_fn;
    uint32_t func_id = mf->fn_index;

    pir_asm_emit_section_directive(out, mod, target, fn->section,
                                   PIR_GSEG_DATA, false, false, true);
    fprintf(out, "\t.p2align 3\n");
    pir_asm_emit_linkage(out, target, fn->linkage, fn->name, s390x_needs_sym_quote);
    fprintf(out, "\t.type %s, @function\n", fn->name);
    fprintf(out, "%s:\n", fn->name);

    S390ConstPool cpool;
    S390SymPool   spool;
    memset(&cpool, 0, sizeof(cpool));
    memset(&spool, 0, sizeof(spool));
    uint32_t lbl_seq = 0u;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        fprintf(out, ".L%u_b%u:\n", func_id, b);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            emit_inst_s390x(out, target, func_id, &blk->insts.data[j], &cpool, &spool, &lbl_seq);
        }
    }

    fprintf(out, "\t.size %s, .-%s\n\n", fn->name, fn->name);

    if (cpool.len > 0u || spool.len > 0u || mf->jtables.len > 0u) {
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t i = 0u; i < cpool.len; ++i) {
            fprintf(out, "\t.p2align 3\n.Lfc_%u_%u:\n", func_id, i);
            if (cpool.widths[i] == 8u) {
                fprintf(out, "\t.quad 0x%016" PRIx64 "\n", cpool.vals[i]);
            } else {
                fprintf(out, "\t.long 0x%08" PRIx32 "\n", (uint32_t)(cpool.vals[i] & 0xFFFFFFFFu));
            }
        }
        for (uint32_t i = 0u; i < spool.len; ++i) {
            fprintf(out, "\t.p2align 3\n.Lsy_%u_%u:\n", func_id, i);
            if (spool.data[i].is_tls) {
                fprintf(out, "\t.quad %s@NTPOFF\n", spool.data[i].name);
            } else if (spool.data[i].offset != 0) {
                fprintf(out, "\t.quad %s%+" PRId64 "\n", spool.data[i].name, spool.data[i].offset);
            } else {
                fprintf(out, "\t.quad %s\n", spool.data[i].name);
            }
        }
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align 3\n.Ljt_%u_%u:\n", func_id, j);
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                fprintf(out, "\t.quad .L%u_b%u\n", func_id, jt->targets[e]);
            }
        }
        fprintf(out, "\n");
    }

    free(cpool.vals);
    free(cpool.widths);
    free(spool.data);
    return true;
}

static bool s390x_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                               const PirTargetSpec *target) {
    S390xAsmCtx *ctx = (S390xAsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, s390x_needs_sym_quote);
}

static bool s390x_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    S390xAsmCtx *ctx = (S390xAsmCtx *)em->ctx;
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_s390x_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    S390xAsmCtx *ctx = (S390xAsmCtx *)calloc(1u, sizeof(S390xAsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;

    em->ctx                = ctx;
    em->emit_module_header = s390x_emit_header;
    em->emit_function      = s390x_emit_function;
    em->emit_globals       = s390x_emit_globals;
    em->emit_module_footer = s390x_emit_footer;
}
