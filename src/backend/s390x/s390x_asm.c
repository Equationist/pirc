/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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
#include "backend/s390x/s390x_common.h"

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

static void emit_li64_reg(FILE *out, const char *reg, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (s390_fits_s16(sv)) {
        fprintf(out, "\tlghi %s, %" PRId64 "\n", reg, sv);
    } else if (s390_fits_s32(sv)) {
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
    if (s390_fits_s20(disp)) {
        *out_disp = disp;
        return bn;
    }
    emit_li64_reg(out, "%r1", (uint64_t)disp);
    fprintf(out, "\tagr %%r1, %s\n", bn);
    *out_disp = 0;
    return "%r1";
}

static const char *emit_addr_r1_u12(FILE *out, MPReg base, int64_t disp, int64_t *out_disp) {
    const char *bn = s390_reg_name(base);
    if (disp >= 0 && disp <= 4095) {
        *out_disp = disp;
        return bn;
    }
    if (s390_fits_s20(disp)) {
        fprintf(out, "\tlay %%r1, %" PRId64 "(%s)\n", disp, bn);
    } else {
        emit_li64_reg(out, "%r1", (uint64_t)disp);
        fprintf(out, "\tagr %%r1, %s\n", bn);
    }
    *out_disp = 0;
    return "%r1";
}

static char s390_es_ch(uint32_t es) {
    static const char CH[4] = { 'b', 'h', 'f', 'g' };
    return CH[es & 3u];
}

static void emit_s390_cmpi(FILE *out, const char *an, int64_t imm, bool is_u, uint8_t width) {
    bool is_32 = (width == 4u);
    if (!is_u) {
        if (imm == 0) {
            fprintf(out, "\t%s %s, %s\n", is_32 ? "ltr" : "ltgr", an, an);
        } else if (s390_fits_s16(imm)) {
            fprintf(out, "\t%s %s, %" PRId64 "\n", is_32 ? "chi" : "cghi", an, imm);
        } else if (s390_fits_s32(imm)) {
            fprintf(out, "\t%s %s, %" PRId64 "\n", is_32 ? "cfi" : "cgfi", an, imm);
        } else {
            emit_li64_reg(out, "%r0", (uint64_t)imm);
            fprintf(out, "\t%s %s, %%r0\n", is_32 ? "cr" : "cgr", an);
        }
    } else {
        uint64_t u = (uint64_t)imm;
        if (u <= 0xFFFFFFFFULL) {
            fprintf(out, "\t%s %s, %" PRIu64 "\n", is_32 ? "clfi" : "clgfi", an, u);
        } else {
            emit_li64_reg(out, "%r0", u);
            fprintf(out, "\t%s %s, %%r0\n", is_32 ? "clr" : "clgr", an);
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
                    if (s390_fits_s16(off))      fprintf(out, "\taghi %s, %" PRId64 "\n", dn, off);
                    else if (s390_fits_s32(off)) fprintf(out, "\tagfi %s, %" PRId64 "\n", dn, off);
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
                if (s390_fits_s16(-fsz))      fprintf(out, "\taghi %%r15, %" PRId64 "\n", -fsz);
                else if (s390_fits_s32(-fsz)) fprintf(out, "\tagfi %%r15, %" PRId64 "\n", -fsz);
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
                       s390_fits_s20(fsz + 48 + (int64_t)(rf - 6u) * 8)) {
                int64_t disp = fsz + 48 + (int64_t)(rf - 6u) * 8;
                fprintf(out, "\tlmg %%r%u, %%r15, %" PRId64 "(%%r15)\n", rf, disp);
            } else {
                if (fsz > 0) {
                    if (s390_fits_s16(fsz))      fprintf(out, "\taghi %%r15, %" PRId64 "\n", fsz);
                    else if (s390_fits_s32(fsz)) fprintf(out, "\tagfi %%r15, %" PRId64 "\n", fsz);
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
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "lgb"  : "llgc")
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
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "lgb"  : "llgc")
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

        case MI_T2_ST_IDX: {
            const char *sn = s390_reg_name(ins->ops[0].u.preg);
            const char *bn = s390_reg_name(ins->ops[1].u.preg);
            const char *xn = s390_reg_name(ins->ops[2].u.preg);
            int64_t disp   = ins->ops[3].u.imm;
            bool rx = (disp >= 0 && disp <= 4095);
            const char *mn = (ins->width == 1u) ? (rx ? "stc" : "stcy")
                           : (ins->width == 2u) ? (rx ? "sth" : "sthy")
                           : (ins->width == 4u) ? (rx ? "st"  : "sty") : "stg";
            fprintf(out, "\t%s %s, %" PRId64 "(%s, %s)\n", mn, sn, disp, xn, bn);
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
            uint32_t ri3 = 0u, ri4 = 0u;
            if (u == 0xFFu) {
                fprintf(out, "\tllgcr %s, %s\n", dn, an);
            } else if (u == 0xFFFFu) {
                fprintf(out, "\tllghr %s, %s\n", dn, an);
            } else if (u == 0xFFFFFFFFULL) {
                fprintf(out, "\tllgfr %s, %s\n", dn, an);
            } else if (s390_risbgn_and_mask(u, &ri3, &ri4)) {
                fprintf(out, "\trisbgn %s, %s, %u, %u, 0\n", dn, an, ri3, ri4);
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
                if (s390_fits_s16(imm))      fprintf(out, "\tmghi %s, %" PRId64 "\n", s390_reg_name(d), imm);
                else if (s390_fits_s32(imm)) fprintf(out, "\tmsgfi %s, %" PRId64 "\n", s390_reg_name(d), imm);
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
            const char *mn;
            if (ins->op == MI_T2_LSR && ins->aux_id == 1u) {
                mn = (ins->width == 4u) ? "rll" : "rllg";
            } else {
                mn = (ins->op == MI_T2_SHL) ? "sllg"
                   : (ins->op == MI_T2_LSR) ? "srlg" : "srag";
            }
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
            if (ins->op == MI_T2_LSRI && ins->aux_id == 0u && ins->width < 8u) {
                uint32_t bits = (uint32_t)ins->width * 8u;
                uint32_t sh   = (uint32_t)(ins->ops[2].u.imm & (int64_t)(bits - 1u));
                uint32_t i3   = (64u - bits) + sh;
                uint32_t i4   = 63u | 128u;
                uint32_t i5   = (64u - sh) & 63u;
                fprintf(out, "\trisbgn %s, %s, %u, %u, %u\n",
                        s390_reg_name(ins->ops[0].u.preg),
                        s390_reg_name(ins->ops[1].u.preg), i3, i4, i5);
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
            } else if (d == s && s390_fits_s16(imm)) {
                fprintf(out, "\taghi %s, %" PRId64 "\n", dn, imm);
            } else if (s != S390_R0 && imm >= 0 && imm <= 4095) {
                fprintf(out, "\tla %s, %" PRId64 "(%s)\n", dn, imm, sn);
            } else if (s390_fits_s16(imm)) {
                fprintf(out, "\taghik %s, %s, %" PRId64 "\n", dn, sn, imm);
            } else if (s != S390_R0 && s390_fits_s20(imm)) {
                fprintf(out, "\tlay %s, %" PRId64 "(%s)\n", dn, imm, sn);
            } else if (d == s && s390_fits_s32(imm)) {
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
            bool is_32     = (ins->width == 4u);
            const char *cm = is_32 ? (s390_cond_is_unsigned(mc) ? "clr" : "cr")
                                   : (s390_cond_is_unsigned(mc) ? "clgr" : "cgr");
            fprintf(out, "\t%s %s, %s\n", cm, an, bn);
            fprintf(out, "\tlghi %s, 0\n", dn);
            fprintf(out, "\tlocghi %s, 1, %u\n", dn, s390_int_mask(mc));
            break;
        }

        case MI_T2_CMPI_SET: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *an = s390_reg_name(ins->ops[1].u.preg);
            int64_t imm    = ins->ops[2].u.imm;
            MCond mc       = ins->ops[3].u.cond;
            emit_s390_cmpi(out, an, imm, s390_cond_is_unsigned(mc), ins->width);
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
                bool is_32     = (ins->width == 4u);
                if (ins->ops[2].kind == MOP_IMM) {
                    emit_s390_cmpi(out, an, ins->ops[2].u.imm, s390_cond_is_unsigned(mc), ins->width);
                } else {
                    const char *cm = is_32 ? (s390_cond_is_unsigned(mc) ? "clr" : "cr")
                                           : (s390_cond_is_unsigned(mc) ? "clgr" : "cgr");
                    fprintf(out, "\t%s %s, %s\n", cm, an, s390_reg_name(ins->ops[2].u.preg));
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
            if (d != s) {
                if (ins->width == 16u) {
                    fprintf(out, "\tvlr %%v%u, %%v%u\n", s390_reg_num(d), s390_reg_num(s));
                } else {
                    fprintf(out, "\tldr %s, %s\n", s390_reg_name(d), s390_reg_name(s));
                }
            }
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

        case MI_T2_FMADD: {
            /* SystemZ RRF: madbr/maebr/msdbr/msebr acc_r1, a_r3, b_r2 -> acc = a * b (+|-) acc */
            bool is_d = (ins->width == 8u);
            const char *mn = (ins->aux_id == 1u) ? (is_d ? "msdbr" : "msebr")
                                                 : (is_d ? "madbr" : "maebr");
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    s390_reg_name(ins->ops[0].u.preg),
                    s390_reg_name(ins->ops[1].u.preg),
                    s390_reg_name(ins->ops[2].u.preg));
            break;
        }

        case MI_T2_BITOP: {
            const char *dn = s390_reg_name(ins->ops[0].u.preg);
            const char *sn = s390_reg_name(ins->ops[1].u.preg);
            if (ins->aux_id == 0u) {
                /* CLZ via flogr %r0, rs (clobbers %r0:%r1 pair). */
                if (ins->width == 8u) {
                    fprintf(out, "\tflogr %%r0, %s\n", sn);
                } else {
                    const char *zop = (ins->width == 1u) ? "llgcr"
                                    : (ins->width == 2u) ? "llghr" : "llgfr";
                    int adj = (ins->width == 1u) ? -56 : (ins->width == 2u) ? -48 : -32;
                    fprintf(out, "\t%s %%r0, %s\n", zop, sn);
                    fprintf(out, "\tflogr %%r0, %%r0\n");
                    fprintf(out, "\taghi %%r0, %d\n", adj);
                }
                fprintf(out, "\tlgr %s, %%r0\n", dn);
            } else if (ins->aux_id == 4u) {
                /* POPCNT via z13 per-byte popcnt + horizontal byte sum (no z15 M3=8). */
                if (ins->width == 1u) {
                    fprintf(out, "\tllgcr %%r0, %s\n", sn);
                    fprintf(out, "\tpopcnt %%r0, %%r0\n");
                    fprintf(out, "\tlgr %s, %%r0\n", dn);
                } else if (ins->width == 2u) {
                    fprintf(out, "\tllghr %%r0, %s\n", sn);
                    fprintf(out, "\tpopcnt %%r0, %%r0\n");
                    fprintf(out, "\tsrlg %%r1, %%r0, 8\n");
                    fprintf(out, "\talgr %%r0, %%r1\n");
                    fprintf(out, "\tllgcr %%r0, %%r0\n");
                    fprintf(out, "\tlgr %s, %%r0\n", dn);
                } else if (ins->width == 4u) {
                    fprintf(out, "\tllgfr %%r0, %s\n", sn);
                    fprintf(out, "\tpopcnt %%r0, %%r0\n");
                    fprintf(out, "\tsrlg %%r1, %%r0, 16\n");
                    fprintf(out, "\talgr %%r0, %%r1\n");
                    fprintf(out, "\tsrlg %%r1, %%r0, 8\n");
                    fprintf(out, "\talgr %%r0, %%r1\n");
                    fprintf(out, "\tllgcr %%r0, %%r0\n");
                    fprintf(out, "\tlgr %s, %%r0\n", dn);
                } else {
                    fprintf(out, "\tpopcnt %%r0, %s\n", sn);
                    fprintf(out, "\tsrlg %%r1, %%r0, 32\n");
                    fprintf(out, "\talgr %%r0, %%r1\n");
                    fprintf(out, "\tsrlg %%r1, %%r0, 16\n");
                    fprintf(out, "\talgr %%r0, %%r1\n");
                    fprintf(out, "\tsrlg %%r1, %%r0, 8\n");
                    fprintf(out, "\talgr %%r0, %%r1\n");
                    fprintf(out, "\tllgcr %%r0, %%r0\n");
                    fprintf(out, "\tlgr %s, %%r0\n", dn);
                }
            } else {
                /* BSWAP via lrvgr / lrvr (+ srl 16 for i16). */
                if (ins->width == 8u) {
                    fprintf(out, "\tlrvgr %s, %s\n", dn, sn);
                } else if (ins->width == 4u) {
                    fprintf(out, "\tlrvr %s, %s\n", dn, sn);
                } else {
                    fprintf(out, "\tlrvr %s, %s\n", dn, sn);
                    fprintf(out, "\tsrl %s, 16\n", dn);
                }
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
            S390FptoiBounds b = s390_fptoi_bounds(ins->is_signed, dw, src_d);

            uint32_t l_nan = (*lbl_seq)++, l_min = (*lbl_seq)++,
                     l_max = (*lbl_seq)++, l_done = (*lbl_seq)++;
            uint32_t cmin = s390_const_add(cpool, b.lo_bits, src_d ? 8u : 4u);
            uint32_t cmax = s390_const_add(cpool, b.hi_bits, src_d ? 8u : 4u);

            fprintf(out, "\t%s %s, %s\n", cmpr, sn, sn);
            fprintf(out, "\tjgo .L%u_s%u\n", func_id, l_nan);
            fprintf(out, "\tlarl %%r1, .Lfc_%u_%u\n", func_id, cmin);
            fprintf(out, "\t%s %s, 0(%%r1)\n", cmpm, sn);
            fprintf(out, "\t%s .L%u_s%u\n", b.lo_use_lt ? "jgl" : "jgle", func_id, l_min);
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
            bool is_32     = (ins->width == 4u);
            bool is_u      = s390_cond_is_unsigned(mc);
            if (ec->use_short_cb) {
                const char *cb = is_32 ? (is_u ? "clrj" : "crj") : (is_u ? "clgrj" : "cgrj");
                fprintf(out, "\t%s %s, %s, %u, %sBB%u_%u\n",
                        cb, an, bn, s390_int_mask(mc), lp, func_id, tb);
            } else {
                const char *cm = is_32 ? (is_u ? "clr" : "cr") : (is_u ? "clgr" : "cgr");
                fprintf(out, "\t%s %s, %s\n", cm, an, bn);
                fprintf(out, "\tbrcl %u, %sBB%u_%u\n", s390_int_mask(mc), lp, func_id, tb);
            }
            break;
        }

        case MI_T2_BCI: {
            const char *an = s390_reg_name(ins->ops[0].u.preg);
            int64_t imm    = ins->ops[1].u.imm;
            MCond mc       = ins->ops[2].u.cond;
            uint32_t tb    = s390_redir(ec, ins->ops[3].u.block_id);
            bool is_32     = (ins->width == 4u);
            bool is_u      = s390_cond_is_unsigned(mc);
            if (ec->use_short_cb && !is_u && imm >= -128 && imm <= 127) {
                fprintf(out, "\t%s %s, %" PRId64 ", %u, %sBB%u_%u\n",
                        is_32 ? "cij" : "cgij", an, imm, s390_int_mask(mc), lp, func_id, tb);
            } else if (ec->use_short_cb && is_u && (uint64_t)imm <= 255u) {
                fprintf(out, "\t%s %s, %" PRIu64 ", %u, %sBB%u_%u\n",
                        is_32 ? "clij" : "clgij", an, (uint64_t)imm, s390_int_mask(mc), lp, func_id, tb);
            } else {
                emit_s390_cmpi(out, an, imm, is_u, ins->width);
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
            if (s390_fits_s16((int64_t)out_area)) {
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
            if (s390_fits_s20(oaa)) {
                fprintf(out, "\tlay %%r0, %" PRId64 "(%%r11)\n", oaa);
            } else {
                emit_li64_reg(out, "%r0", (uint64_t)oaa);
                fprintf(out, "\tagr %%r0, %%r11\n");
            }
            fprintf(out, "\tstg %%r0, 16(%s)\n", ap);
            fprintf(out, "\tstg %%r11, 24(%s)\n", ap);
            break;
        }

        case MI_VEC_LD: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            int64_t imm = 0;
            const char *br = emit_addr_r1_u12(out, ins->ops[1].u.preg, ins->ops[2].u.imm, &imm);
            if (ins->width == 8u) {
                fprintf(out, "\tvleg %%v%u, %" PRId64 "(%s), 0\n", vd, imm, br);
            } else {
                fprintf(out, "\tvl %%v%u, %" PRId64 "(%s)\n", vd, imm, br);
            }
            break;
        }

        case MI_VEC_ST: {
            uint32_t vs = s390_reg_num(ins->ops[0].u.preg);
            int64_t imm = 0;
            const char *br = emit_addr_r1_u12(out, ins->ops[1].u.preg, ins->ops[2].u.imm, &imm);
            if (ins->width == 8u) {
                fprintf(out, "\tvsteg %%v%u, %" PRId64 "(%s), 0\n", vs, imm, br);
            } else {
                fprintf(out, "\tvst %%v%u, %" PRId64 "(%s)\n", vs, imm, br);
            }
            break;
        }

        case MI_VEC_ZERO:
            fprintf(out, "\tvzero %%v%u\n", s390_reg_num(ins->ops[0].u.preg));
            break;

        case MI_VEC_SPLAT: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t es = s390_arr_es(ins->arr);
            if (ins->aux_id != 0u) {
                uint32_t vs = s390_reg_num(ins->ops[1].u.preg);
                fprintf(out, "\tvrep%c %%v%u, %%v%u, 0\n", (ins->arr == MARR_2D) ? 'g' : 'f', vd, vs);
            } else {
                const char *sn = s390_reg_name(ins->ops[1].u.preg);
                char ch = s390_es_ch(es);
                fprintf(out, "\tvlvg%c %%v%u, %s, 0\n", ch, vd, sn);
                fprintf(out, "\tvrep%c %%v%u, %%v%u, 0\n", ch, vd, vd);
            }
            break;
        }

        case MI_VEC_EXTRACT: {
            uint32_t vs   = s390_reg_num(ins->ops[1].u.preg);
            uint32_t lane = (uint32_t)ins->ops[2].u.imm;
            if (ins->aux_id != 0u) {
                uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
                if (lane == 0u) {
                    if (vd != vs) fprintf(out, "\tvlr %%v%u, %%v%u\n", vd, vs);
                } else {
                    fprintf(out, "\tvrep%c %%v%u, %%v%u, %u\n",
                            (ins->arr == MARR_2D) ? 'g' : 'f', vd, vs, lane);
                }
            } else {
                const char *dn = s390_reg_name(ins->ops[0].u.preg);
                uint32_t es = s390_arr_es(ins->arr);
                fprintf(out, "\tvlgv%c %s, %%v%u, %u\n", s390_es_ch(es), dn, vs, lane);
                if (ins->is_signed) {
                    if (es == 0u)      fprintf(out, "\tlgbr %s, %s\n", dn, dn);
                    else if (es == 1u) fprintf(out, "\tlghr %s, %s\n", dn, dn);
                    else if (es == 2u) fprintf(out, "\tlgfr %s, %s\n", dn, dn);
                }
            }
            break;
        }

        case MI_VEC_INSERT: {
            uint32_t vd   = s390_reg_num(ins->ops[0].u.preg);
            uint32_t vs   = s390_reg_num(ins->ops[1].u.preg);
            uint32_t lane = (uint32_t)ins->ops[3].u.imm;
            if (ins->aux_id != 0u) {
                const char *en = s390_reg_name(ins->ops[2].u.preg);
                fprintf(out, "\tlgdr %%r0, %s\n", en);
                if (ins->arr != MARR_2D) fprintf(out, "\tsrlg %%r0, %%r0, 32\n");
                if (vd != vs) fprintf(out, "\tvlr %%v%u, %%v%u\n", vd, vs);
                fprintf(out, "\tvlvg%c %%v%u, %%r0, %u\n",
                        (ins->arr == MARR_2D) ? 'g' : 'f', vd, lane);
            } else {
                const char *en = s390_reg_name(ins->ops[2].u.preg);
                uint32_t es = s390_arr_es(ins->arr);
                if (vd != vs) fprintf(out, "\tvlr %%v%u, %%v%u\n", vd, vs);
                fprintf(out, "\tvlvg%c %%v%u, %s, %u\n", s390_es_ch(es), vd, en, lane);
            }
            break;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            uint64_t be_lo = s390_bswap64((uint64_t)ins->ops[3].u.imm);
            uint64_t be_hi = s390_bswap64((uint64_t)ins->ops[4].u.imm);
            emit_li64_reg(out, "%r0", be_lo);
            emit_li64_reg(out, "%r1", be_hi);
            fprintf(out, "\tvlvgp %%v16, %%r0, %%r1\n");
            fprintf(out, "\tvperm %%v%u, %%v%u, %%v%u, %%v16\n", vd, va, vb);
            break;
        }

        case MI_VEC_ADD:
        case MI_VEC_SUB: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            char ch = s390_es_ch(s390_arr_es(ins->arr));
            fprintf(out, "\tv%c%c %%v%u, %%v%u, %%v%u\n",
                    (ins->op == MI_VEC_ADD) ? 'a' : 's', ch, vd, va, vb);
            break;
        }

        case MI_VEC_MUL: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            uint32_t es = s390_arr_es(ins->arr);
            if (es == 0u)      fprintf(out, "\tvmlb %%v%u, %%v%u, %%v%u\n", vd, va, vb);
            else if (es == 1u) fprintf(out, "\tvmlhw %%v%u, %%v%u, %%v%u\n", vd, va, vb);
            else if (es == 2u) fprintf(out, "\tvmlf %%v%u, %%v%u, %%v%u\n", vd, va, vb);
            else {
                /* z13 has no vmlg: multiply 2 x 64-bit lanes via GP msgr. */
                fprintf(out, "\tvlgvg %%r0, %%v%u, 0\n", va);
                fprintf(out, "\tvlgvg %%r1, %%v%u, 0\n", vb);
                fprintf(out, "\tmsgr %%r0, %%r1\n");
                fprintf(out, "\tvlvgg %%v16, %%r0, 0\n");
                fprintf(out, "\tvlgvg %%r0, %%v%u, 1\n", va);
                fprintf(out, "\tvlgvg %%r1, %%v%u, 1\n", vb);
                fprintf(out, "\tmsgr %%r0, %%r1\n");
                fprintf(out, "\tvlvgg %%v16, %%r0, 1\n");
                fprintf(out, "\tvlr %%v%u, %%v16\n", vd);
            }
            break;
        }

        case MI_VEC_NEG: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t vs = s390_reg_num(ins->ops[1].u.preg);
            fprintf(out, "\tvlc%c %%v%u, %%v%u\n", s390_es_ch(s390_arr_es(ins->arr)), vd, vs);
            break;
        }

        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            const char *mn = (ins->op == MI_VEC_AND) ? "vn"
                           : (ins->op == MI_VEC_OR)  ? "vo" : "vx";
            fprintf(out, "\t%s %%v%u, %%v%u, %%v%u\n", mn, vd, va, vb);
            break;
        }

        case MI_VEC_SHL:
        case MI_VEC_SHR:
        case MI_VEC_SAR: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            const char *mn = (ins->op == MI_VEC_SHL) ? "veslv"
                           : (ins->op == MI_VEC_SHR) ? "vesrlv" : "vesrav";
            fprintf(out, "\t%s%c %%v%u, %%v%u, %%v%u\n",
                    mn, s390_es_ch(s390_arr_es(ins->arr)), vd, va, vb);
            break;
        }

        case MI_VEC_CMP: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            MCond mc    = ins->ops[3].u.cond;
            char ch     = s390_es_ch(s390_arr_es(ins->arr));
            switch ((unsigned)mc) {
                case MCOND_EQ: fprintf(out, "\tvceq%c %%v%u, %%v%u, %%v%u\n", ch, vd, va, vb); break;
                case MCOND_NE:
                    fprintf(out, "\tvceq%c %%v16, %%v%u, %%v%u\n", ch, va, vb);
                    fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                    break;
                case MCOND_GT: fprintf(out, "\tvch%c %%v%u, %%v%u, %%v%u\n", ch, vd, va, vb); break;
                case MCOND_LT: fprintf(out, "\tvch%c %%v%u, %%v%u, %%v%u\n", ch, vd, vb, va); break;
                case MCOND_LE:
                    fprintf(out, "\tvch%c %%v16, %%v%u, %%v%u\n", ch, va, vb);
                    fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                    break;
                case MCOND_GE:
                    fprintf(out, "\tvch%c %%v16, %%v%u, %%v%u\n", ch, vb, va);
                    fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                    break;
                case MCOND_HI: fprintf(out, "\tvchl%c %%v%u, %%v%u, %%v%u\n", ch, vd, va, vb); break;
                case MCOND_CC: fprintf(out, "\tvchl%c %%v%u, %%v%u, %%v%u\n", ch, vd, vb, va); break;
                case MCOND_LS:
                    fprintf(out, "\tvchl%c %%v16, %%v%u, %%v%u\n", ch, va, vb);
                    fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                    break;
                case MCOND_CS:
                    fprintf(out, "\tvchl%c %%v16, %%v%u, %%v%u\n", ch, vb, va);
                    fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                    break;
                default:
                    fprintf(out, "\tvceq%c %%v%u, %%v%u, %%v%u\n", ch, vd, va, vb);
                    break;
            }
            break;
        }

        case MI_VEC_SELECT: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t vm = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vt = s390_reg_num(ins->ops[2].u.preg);
            uint32_t vf = s390_reg_num(ins->ops[3].u.preg);
            fprintf(out, "\tvsel %%v%u, %%v%u, %%v%u, %%v%u\n", vd, vt, vf, vm);
            break;
        }

        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            if (ins->arr == MARR_2D) {
                const char *mn = (ins->op == MI_VEC_FADD) ? "vfadb"
                               : (ins->op == MI_VEC_FSUB) ? "vfsdb"
                               : (ins->op == MI_VEC_FMUL) ? "vfmdb" : "vfddb";
                fprintf(out, "\t%s %%v%u, %%v%u, %%v%u\n", mn, vd, va, vb);
            } else {
                /* Strict z13: lower v2f32/v4f32 via vrepf + scalar BFP + vmrhf/vmrhg. */
                const char *smn = (ins->op == MI_VEC_FADD) ? "aebr"
                                : (ins->op == MI_VEC_FSUB) ? "sebr"
                                : (ins->op == MI_VEC_FMUL) ? "meebr" : "debr";
                fprintf(out, "\tvlr %%v16, %%v%u\n", va);
                fprintf(out, "\tvlr %%v17, %%v%u\n", vb);
                if (vd != 0u) fprintf(out, "\tvlr %%v18, %%v0\n");
                if (vd != 1u) fprintf(out, "\tvlr %%v19, %%v1\n");
                fprintf(out, "\tvrepf %%v0, %%v16, 0\n\tvrepf %%v1, %%v17, 0\n\t%s %%f0, %%f1\n\tvlr %%v20, %%v0\n", smn);
                fprintf(out, "\tvrepf %%v0, %%v16, 1\n\tvrepf %%v1, %%v17, 1\n\t%s %%f0, %%f1\n\tvmrhf %%v20, %%v20, %%v0\n", smn);
                if (ins->arr == MARR_4S) {
                    fprintf(out, "\tvrepf %%v0, %%v16, 2\n\tvrepf %%v1, %%v17, 2\n\t%s %%f0, %%f1\n\tvlr %%v21, %%v0\n", smn);
                    fprintf(out, "\tvrepf %%v0, %%v16, 3\n\tvrepf %%v1, %%v17, 3\n\t%s %%f0, %%f1\n\tvmrhf %%v21, %%v21, %%v0\n", smn);
                    fprintf(out, "\tvmrhg %%v20, %%v20, %%v21\n");
                }
                if (vd != 0u) fprintf(out, "\tvlr %%v0, %%v18\n");
                if (vd != 1u) fprintf(out, "\tvlr %%v1, %%v19\n");
                fprintf(out, "\tvlr %%v%u, %%v20\n", vd);
            }
            break;
        }

        case MI_VEC_FMA: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            if (ins->arr == MARR_2D) {
                fprintf(out, "\tvfmadb %%v%u, %%v%u, %%v%u, %%v%u\n", vd, va, vb, vd);
            } else {
                /* Strict z13 (no z14 vfmasb): lane-wise scalar maebr via vrepf + vmrhf/vmrhg. */
                fprintf(out, "\tvlr %%v16, %%v%u\n", va);
                fprintf(out, "\tvlr %%v17, %%v%u\n", vb);
                fprintf(out, "\tvlr %%v23, %%v%u\n", vd);
                if (vd != 0u) fprintf(out, "\tvlr %%v18, %%v0\n");
                if (vd != 1u) fprintf(out, "\tvlr %%v19, %%v1\n");
                if (vd != 2u) fprintf(out, "\tvlr %%v22, %%v2\n");
                fprintf(out, "\tvrepf %%v0, %%v23, 0\n\tvrepf %%v1, %%v16, 0\n\tvrepf %%v2, %%v17, 0\n\tmaebr %%f0, %%f1, %%f2\n\tvlr %%v20, %%v0\n");
                fprintf(out, "\tvrepf %%v0, %%v23, 1\n\tvrepf %%v1, %%v16, 1\n\tvrepf %%v2, %%v17, 1\n\tmaebr %%f0, %%f1, %%f2\n\tvmrhf %%v20, %%v20, %%v0\n");
                if (ins->arr == MARR_4S) {
                    fprintf(out, "\tvrepf %%v0, %%v23, 2\n\tvrepf %%v1, %%v16, 2\n\tvrepf %%v2, %%v17, 2\n\tmaebr %%f0, %%f1, %%f2\n\tvlr %%v21, %%v0\n");
                    fprintf(out, "\tvrepf %%v0, %%v23, 3\n\tvrepf %%v1, %%v16, 3\n\tvrepf %%v2, %%v17, 3\n\tmaebr %%f0, %%f1, %%f2\n\tvmrhf %%v21, %%v21, %%v0\n");
                    fprintf(out, "\tvmrhg %%v20, %%v20, %%v21\n");
                }
                if (vd != 0u) fprintf(out, "\tvlr %%v0, %%v18\n");
                if (vd != 1u) fprintf(out, "\tvlr %%v1, %%v19\n");
                if (vd != 2u) fprintf(out, "\tvlr %%v2, %%v22\n");
                fprintf(out, "\tvlr %%v%u, %%v20\n", vd);
            }
            break;
        }

        case MI_VEC_FNEG: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t vs = s390_reg_num(ins->ops[1].u.preg);
            if (ins->arr == MARR_2D) {
                fprintf(out, "\tvflcdb %%v%u, %%v%u\n", vd, vs);
            } else {
                fprintf(out, "\tvgmf %%v16, 0, 0\n");
                fprintf(out, "\tvx %%v%u, %%v%u, %%v16\n", vd, vs);
            }
            break;
        }

        case MI_VEC_FABS: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t vs = s390_reg_num(ins->ops[1].u.preg);
            if (ins->arr == MARR_2D) {
                fprintf(out, "\tvflpdb %%v%u, %%v%u\n", vd, vs);
            } else {
                fprintf(out, "\tvgmf %%v16, 1, 31\n");
                fprintf(out, "\tvn %%v%u, %%v%u, %%v16\n", vd, vs);
            }
            break;
        }

        case MI_VEC_FSQRT: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t vs = s390_reg_num(ins->ops[1].u.preg);
            if (ins->arr == MARR_2D) {
                fprintf(out, "\tvfsqdb %%v%u, %%v%u\n", vd, vs);
            } else {
                fprintf(out, "\tvlr %%v16, %%v%u\n", vs);
                if (vd != 0u) fprintf(out, "\tvlr %%v18, %%v0\n");
                fprintf(out, "\tvrepf %%v0, %%v16, 0\n\tsqebr %%f0, %%f0\n\tvlr %%v20, %%v0\n");
                fprintf(out, "\tvrepf %%v0, %%v16, 1\n\tsqebr %%f0, %%f0\n\tvmrhf %%v20, %%v20, %%v0\n");
                if (ins->arr == MARR_4S) {
                    fprintf(out, "\tvrepf %%v0, %%v16, 2\n\tsqebr %%f0, %%f0\n\tvlr %%v21, %%v0\n");
                    fprintf(out, "\tvrepf %%v0, %%v16, 3\n\tsqebr %%f0, %%f0\n\tvmrhf %%v21, %%v21, %%v0\n");
                    fprintf(out, "\tvmrhg %%v20, %%v20, %%v21\n");
                }
                if (vd != 0u) fprintf(out, "\tvlr %%v0, %%v18\n");
                fprintf(out, "\tvlr %%v%u, %%v20\n", vd);
            }
            break;
        }

        case MI_VEC_FCMP: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t va = s390_reg_num(ins->ops[1].u.preg);
            uint32_t vb = s390_reg_num(ins->ops[2].u.preg);
            MCond mc    = ins->ops[3].u.cond;
            bool unord  = (ins->aux_id != 0u);
            if (ins->arr == MARR_2D) {
                if (!unord) {
                    switch ((unsigned)mc) {
                        case MCOND_EQ: fprintf(out, "\tvfcedb %%v%u, %%v%u, %%v%u\n", vd, va, vb); break;
                        case MCOND_GT: fprintf(out, "\tvfchdb %%v%u, %%v%u, %%v%u\n", vd, va, vb); break;
                        case MCOND_GE: fprintf(out, "\tvfchedb %%v%u, %%v%u, %%v%u\n", vd, va, vb); break;
                        case MCOND_LT: fprintf(out, "\tvfchdb %%v%u, %%v%u, %%v%u\n", vd, vb, va); break;
                        case MCOND_LE: fprintf(out, "\tvfchedb %%v%u, %%v%u, %%v%u\n", vd, vb, va); break;
                        case MCOND_NE:
                            fprintf(out, "\tvfchdb %%v16, %%v%u, %%v%u\n", va, vb);
                            fprintf(out, "\tvfchdb %%v17, %%v%u, %%v%u\n", vb, va);
                            fprintf(out, "\tvo %%v%u, %%v16, %%v17\n", vd);
                            break;
                        default:
                            fprintf(out, "\tvfcedb %%v%u, %%v%u, %%v%u\n", vd, va, vb);
                            break;
                    }
                } else {
                    switch ((unsigned)mc) {
                        case MCOND_NE:
                            fprintf(out, "\tvfcedb %%v16, %%v%u, %%v%u\n", va, vb);
                            fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                            break;
                        case MCOND_LT:
                            fprintf(out, "\tvfchedb %%v16, %%v%u, %%v%u\n", va, vb);
                            fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                            break;
                        case MCOND_LE:
                            fprintf(out, "\tvfchdb %%v16, %%v%u, %%v%u\n", va, vb);
                            fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                            break;
                        case MCOND_GT:
                            fprintf(out, "\tvfchedb %%v16, %%v%u, %%v%u\n", vb, va);
                            fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                            break;
                        case MCOND_GE:
                            fprintf(out, "\tvfchdb %%v16, %%v%u, %%v%u\n", vb, va);
                            fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                            break;
                        case MCOND_EQ:
                            fprintf(out, "\tvfchdb %%v16, %%v%u, %%v%u\n", va, vb);
                            fprintf(out, "\tvfchdb %%v17, %%v%u, %%v%u\n", vb, va);
                            fprintf(out, "\tvno %%v%u, %%v16, %%v17\n", vd);
                            break;
                        default:
                            fprintf(out, "\tvfcedb %%v16, %%v%u, %%v%u\n", va, vb);
                            fprintf(out, "\tvno %%v%u, %%v16, %%v16\n", vd);
                            break;
                    }
                }
            } else {
                uint32_t m = s390_fp_mask(mc, ins->aux_id);
                uint32_t nl = (ins->arr == MARR_4S) ? 4u : 2u;
                fprintf(out, "\tvlr %%v16, %%v%u\n", va);
                fprintf(out, "\tvlr %%v17, %%v%u\n", vb);
                if (vd != 0u) fprintf(out, "\tvlr %%v18, %%v0\n");
                if (vd != 1u) fprintf(out, "\tvlr %%v19, %%v1\n");
                for (uint32_t l = 0u; l < nl; ++l) {
                    fprintf(out, "\tvrepf %%v0, %%v16, %u\n", l);
                    fprintf(out, "\tvrepf %%v1, %%v17, %u\n", l);
                    fprintf(out, "\tcebr %%f0, %%f1\n");
                    fprintf(out, "\tlghi %%r0, 0\n");
                    fprintf(out, "\tlocghi %%r0, -1, %u\n", m);
                    fprintf(out, "\tvlvgf %%v20, %%r0, %u\n", l);
                }
                if (vd != 0u) fprintf(out, "\tvlr %%v0, %%v18\n");
                if (vd != 1u) fprintf(out, "\tvlr %%v1, %%v19\n");
                fprintf(out, "\tvlr %%v%u, %%v20\n", vd);
            }
            break;
        }

        case MI_VEC_CVT: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            uint32_t vs = s390_reg_num(ins->ops[1].u.preg);
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            switch (ck) {
                case PIR_VCVT_SEXT_B2H: fprintf(out, "\tvuphb %%v%u, %%v%u\n", vd, vs); break;
                case PIR_VCVT_SEXT_H2W: fprintf(out, "\tvuphh %%v%u, %%v%u\n", vd, vs); break;
                case PIR_VCVT_SEXT_W2D: fprintf(out, "\tvuphf %%v%u, %%v%u\n", vd, vs); break;
                case PIR_VCVT_ZEXT_B2H: fprintf(out, "\tvuplhb %%v%u, %%v%u\n", vd, vs); break;
                case PIR_VCVT_ZEXT_H2W: fprintf(out, "\tvuplhh %%v%u, %%v%u\n", vd, vs); break;
                case PIR_VCVT_ZEXT_W2D: fprintf(out, "\tvuplhf %%v%u, %%v%u\n", vd, vs); break;
                case PIR_VCVT_TRUNC_H2B: fprintf(out, "\tvpkh %%v%u, %%v%u, %%v%u\n", vd, vs, vs); break;
                case PIR_VCVT_TRUNC_W2H: fprintf(out, "\tvpkf %%v%u, %%v%u, %%v%u\n", vd, vs, vs); break;
                case PIR_VCVT_TRUNC_D2W: fprintf(out, "\tvpkg %%v%u, %%v%u, %%v%u\n", vd, vs, vs); break;
                case PIR_VCVT_SITOFP_D2D: fprintf(out, "\tvcdgb %%v%u, %%v%u, 0, 0\n", vd, vs); break;
                case PIR_VCVT_UITOFP_D2D: fprintf(out, "\tvcdlgb %%v%u, %%v%u, 0, 0\n", vd, vs); break;
                case PIR_VCVT_FPTOSI_D2D: fprintf(out, "\tvcgdb %%v%u, %%v%u, 0, 5\n", vd, vs); break;
                case PIR_VCVT_FPTOUI_D2D: fprintf(out, "\tvclgdb %%v%u, %%v%u, 0, 5\n", vd, vs); break;
                case PIR_VCVT_FPEXT_S2D:
                    fprintf(out, "\tvmrhf %%v16, %%v%u, %%v%u\n", vs, vs);
                    fprintf(out, "\tvldeb %%v%u, %%v16\n", vd);
                    break;
                case PIR_VCVT_FPTRUNC_D2S:
                    fprintf(out, "\tvledb %%v16, %%v%u, 0, 0\n", vs);
                    fprintf(out, "\tvrepf %%v17, %%v16, 2\n");
                    fprintf(out, "\tvmrhf %%v%u, %%v16, %%v17\n", vd);
                    break;
                case PIR_VCVT_SITOFP_W2S:
                case PIR_VCVT_UITOFP_W2S: {
                    bool is_s = (ck == PIR_VCVT_SITOFP_W2S);
                    fprintf(out, "\t%s %%v16, %%v%u\n", is_s ? "vuphf" : "vuplhf", vs);
                    fprintf(out, "\t%s %%v16, %%v16, 0, 0\n", is_s ? "vcdgb" : "vcdlgb");
                    fprintf(out, "\tvledb %%v16, %%v16, 0, 0\n");
                    fprintf(out, "\tvrepf %%v17, %%v16, 2\n");
                    fprintf(out, "\tvmrhf %%v16, %%v16, %%v17\n");
                    if (ins->arr == MARR_4S) {
                        fprintf(out, "\t%s %%v17, %%v%u\n", is_s ? "vuplf" : "vupllf", vs);
                        fprintf(out, "\t%s %%v17, %%v17, 0, 0\n", is_s ? "vcdgb" : "vcdlgb");
                        fprintf(out, "\tvledb %%v17, %%v17, 0, 0\n");
                        fprintf(out, "\tvrepf %%v18, %%v17, 2\n");
                        fprintf(out, "\tvmrhf %%v17, %%v17, %%v18\n");
                        fprintf(out, "\tvmrhg %%v%u, %%v16, %%v17\n", vd);
                    } else {
                        fprintf(out, "\tvlr %%v%u, %%v16\n", vd);
                    }
                    break;
                }
                case PIR_VCVT_FPTOSI_S2W:
                case PIR_VCVT_FPTOUI_S2W: {
                    bool is_s = (ck == PIR_VCVT_FPTOSI_S2W);
                    fprintf(out, "\tvmrhf %%v16, %%v%u, %%v%u\n", vs, vs);
                    fprintf(out, "\tvldeb %%v16, %%v16\n");
                    fprintf(out, "\t%s %%v16, %%v16, 0, 5\n", is_s ? "vcgdb" : "vclgdb");
                    if (ins->arr == MARR_4S) {
                        fprintf(out, "\tvmrlf %%v17, %%v%u, %%v%u\n", vs, vs);
                        fprintf(out, "\tvldeb %%v17, %%v17\n");
                        fprintf(out, "\t%s %%v17, %%v17, 0, 5\n", is_s ? "vcgdb" : "vclgdb");
                        fprintf(out, "\tvpkg %%v%u, %%v16, %%v17\n", vd);
                    } else {
                        fprintf(out, "\tvpkg %%v%u, %%v16, %%v16\n", vd);
                    }
                    break;
                }
                case PIR_VCVT_NONE:
                    if (vd != vs) fprintf(out, "\tvlr %%v%u, %%v%u\n", vd, vs);
                    break;
            }
            break;
        }

        case MI_VEC_FROM_GP: {
            uint32_t vd = s390_reg_num(ins->ops[0].u.preg);
            if (ins->op_count >= 3u) {
                fprintf(out, "\tvlvgp %%v%u, %s, %s\n", vd,
                        s390_reg_name(ins->ops[1].u.preg), s390_reg_name(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\tvlvgg %%v%u, %s, 0\n", vd, s390_reg_name(ins->ops[1].u.preg));
            }
            break;
        }

        case MI_VEC_TO_GP:
            fprintf(out, "\tvlgvg %s, %%v%u, %u\n",
                    s390_reg_name(ins->ops[0].u.preg),
                    s390_reg_num(ins->ops[1].u.preg),
                    (uint32_t)ins->ops[2].u.imm);
            break;

        case MI_VEC_ABI_COPY: {
            uint32_t vr  = s390_reg_num(ins->ops[0].u.preg);
            uint32_t abi = ins->aux_id;
            if (ins->aux_width == 0u) {
                fprintf(out, "\tvlr %%v%u, %%v%u\n", vr, abi);
            } else {
                fprintf(out, "\tvlr %%v%u, %%v%u\n", abi, vr);
            }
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

    uint64_t est_bytes = s390_est_func_bytes(mf, blk_skip);

    S390EmitCtx ec;
    ec.out          = out;
    ec.target       = target;
    ec.func_id      = func_id;
    ec.cpool        = &cpool;
    ec.spool        = &spool;
    ec.lbl_seq      = &lbl_seq;
    ec.blk_redir    = blk_redir;
    ec.use_short_cb = (est_bytes < 60000u);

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
