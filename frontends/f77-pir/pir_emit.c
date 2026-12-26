/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pir_emit.c -- Pass 2 PIR v1.0.0 HIR emitter for f77-pir (adapted from f2c).
 *
 * Reads the f2c Pass 1 intermediate stream (P1_*) and symbol/common/equiv/
 * literal/io tables, and emits portable PIR v1.0.0 HIR with aggressive
 * `noalias` annotations per Fortran 77 (ANSI X3.9-1978 §15.9.3.6).
 */

#include "../common/pir_bridge_common.h"

#include "defs.h"
#include "p1defs.h"
#include "names.h"
#include "iob.h"
#include "pir_emit.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef F77_PIR_REPO_ROOT
#define F77_PIR_REPO_ROOT ""
#endif

extern int uselonglong;
extern int forcedouble;
extern int useauto;
extern int saveall;
extern int tyioint;
extern int wordalign;
extern int hsize;
extern int typeconv[];
extern chainp assigned_fmts;
extern chainp new_vars;
extern chainp used_builtins;
extern char *p1_file;
extern char *p1_bakfile;
extern char *fl_fmt_string;
extern char *db_fmt_string;
extern char *cm_fmt_string;
extern char *dcm_fmt_string;

/* Global PIR config */
char *pir_target_triple = NULL;
char *pir_output_path = NULL;
int pir_use_noalias = 1;
int pir_fast_fp = 1;
const char *pir_argv0 = NULL;

static PirCommonTargetInfo pir_tinfo;
static int pir_tinfo_ready = 0;

FILE *pir_decls_file = NULL;
char *pir_decls_fname = "pir_decls";
int pir_proc_seq = 0;

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (!p) Fatal("pir: out of memory");
    memcpy(p, s, n);
    return p;
}

static long long const_int_val(Constp cp) {
#if defined(TYQUAD) && !defined(NO_LONG_LONG)
    if (cp->vtype == TYQUAD)
        return (long long)cp->Const.cq;
#endif
    return (long long)cp->Const.ci;
}

/* =========================================================================
 * Pass 1 helper predicates & utilities (replacing small bits of output.c)
 * ========================================================================= */

int is_unary_op(unsigned int op) {
    switch (op) {
        case OPNEG:
        case OPNEG1:
        case OPNOT:
        case OPABS:
        case OPDABS:
        case OPADDR:
        case OPBITNOT:
        case OPWHATSIN:
        case OPPREINC:
        case OPPREDEC:
        case OPIDENTITY:
        case OPCHARCAST:
            return 1;
        default:
            return 0;
    }
}

int is_binary_op(unsigned int op) {
    if (op == 0 || is_unary_op(op)) return 0;
    return op <= OPBITSHC;
}

char *dtos(double x) {
    static char buf[64];
    snprintf(buf, sizeof(buf), "%.17g", x);
    return strcpy(mem((int)strlen(buf) + 1, 0), buf);
}

void addrlit(Addrp ap) {
    struct Literal *litp, *lastlit;
    if (!ap || ap->uname_tag != UNAM_CONST || ap->memno == BAD_MEMNO ||
        (ap->vstg != STGMEMNO && ap->vstg != STGCONST))
        return;
    lastlit = litpool + nliterals;
    for (litp = litpool; litp < lastlit; ++litp) {
        if (litp->litnum == ap->memno) {
            litp->lituse++;
            return;
        }
    }
}

void out_init(void) {
    if (fl_fmt_string == NULL || *fl_fmt_string == '\0')
        fl_fmt_string = "%s";
    if (db_fmt_string == NULL || *db_fmt_string == '\0')
        db_fmt_string = "%.17g";
    if (cm_fmt_string == NULL || *cm_fmt_string == '\0')
        cm_fmt_string = "{%s,%s}";
    if (dcm_fmt_string == NULL || *dcm_fmt_string == '\0')
        dcm_fmt_string = "{%s,%s}";
}

/* =========================================================================
 * Type, alignment, and formatting utilities
 * ========================================================================= */

const char *pir_scalar_ty(int ftype) {
    switch (ftype) {
        case TYINT1:
        case TYLOGICAL1:
            return "i8";
        case TYSHORT:
        case TYLOGICAL2:
            return "i16";
        case TYLONG:
            return uselonglong ? "i64" : "i32";
        case TYLOGICAL:
            if (tylog == TYLOGICAL2) return "i16";
            return uselonglong ? "i64" : "i32";
#ifdef TYQUAD
        case TYQUAD:
            return "i64";
#endif
        case TYREAL:
            return "f32";
        case TYDREAL:
            return "f64";
        case TYADDR:
        case TYCHAR:
        case TYCOMPLEX:
        case TYDCOMPLEX:
            return "ptr";
        case TYVOID:
            return "void";
        case TYSUBR:
        case TYUNKNOWN:
        default:
            return "i32";
    }
}

const char *pir_ftnlen_ty(void) {
    if (tyioint == TYSHORT) return "i16";
    return uselonglong ? "i64" : "i32";
}

const char *pir_ret_ty(int ftype, int is_builtin) {
    switch (ftype) {
        case TYVOID:
        case TYCHAR:
        case TYCOMPLEX:
        case TYDCOMPLEX:
            return "void";
        case TYSUBR:
        case TYUNKNOWN:
            return "i32";
        case TYREAL:
            return (is_builtin || forcedouble) ? "f64" : "f32";
        case TYDREAL:
            return "f64";
        default:
            return pir_scalar_ty(ftype);
    }
}

static int pir_is_int_ty(const char *t) {
    return strcmp(t, "i8") == 0 || strcmp(t, "i16") == 0 ||
           strcmp(t, "i32") == 0 || strcmp(t, "i64") == 0 ||
           strcmp(t, "iptr") == 0;
}

static int pir_is_fp_ty(const char *t) {
    return strcmp(t, "f32") == 0 || strcmp(t, "f64") == 0;
}

static int pir_is_signext_ty(const char *t) {
    return strcmp(t, "i8") == 0 || strcmp(t, "i16") == 0 || strcmp(t, "i32") == 0;
}

static int pir_int_bits(const char *t) {
    if (strcmp(t, "i8") == 0) return 8;
    if (strcmp(t, "i16") == 0) return 16;
    if (strcmp(t, "i32") == 0) return 32;
    if (strcmp(t, "i64") == 0) return 64;
    return 0; /* iptr or non-int */
}

static void pir_extract_triple_arch(const char *triple, char *out, size_t cap) {
    size_t i = 0;
    if (!triple) {
        if (cap > 0) out[0] = '\0';
        return;
    }
    while (triple[i] && triple[i] != '-' && i + 1 < cap) {
        out[i] = (char)tolower((unsigned char)triple[i]);
        i++;
    }
    out[i] = '\0';
}

static void pir_fallback_target_info(const char *triple, PirCommonTargetInfo *out) {
    char arch[32];
    memset(out, 0, sizeof(*out));
    out->ptr_bytes = 8;
    out->ptr_align = 8;
    out->c_int_bytes = 4;

    pir_extract_triple_arch(triple, arch, sizeof(arch));
    snprintf(out->arch, sizeof(out->arch), "%s", arch);
    if (!arch[0] || strcmp(arch, "generic") == 0)
        return;

    if (strcmp(arch, "avr") == 0) {
        out->ptr_bytes = 2;
        out->ptr_align = 1;
        out->c_int_bytes = 2;
    } else if (strcmp(arch, "msp430") == 0 ||
               strncmp(arch, "pic16", 5) == 0 || strncmp(arch, "pic18", 5) == 0 ||
               strcmp(arch, "i8051") == 0 || strcmp(arch, "mcs51") == 0 || strcmp(arch, "8051") == 0 ||
               strncmp(arch, "z80", 3) == 0 || strcmp(arch, "zilog80") == 0 ||
               strncmp(arch, "stm8", 4) == 0 || strncmp(arch, "mos", 3) == 0 ||
               strcmp(arch, "6502") == 0 || strncmp(arch, "65c02", 5) == 0 ||
               strcmp(arch, "w65c02") == 0 || strcmp(arch, "65816") == 0 ||
               strcmp(arch, "w65816") == 0 || strcmp(arch, "65c816") == 0 ||
               strcmp(arch, "i8086") == 0 || strcmp(arch, "8086") == 0 ||
               strcmp(arch, "ia16") == 0 || strcmp(arch, "i8088") == 0 ||
               strcmp(arch, "8088") == 0 || strncmp(arch, "pic24", 5) == 0 ||
               strncmp(arch, "dspic", 5) == 0 || strcmp(arch, "pic30") == 0) {
        out->ptr_bytes = 2;
        out->ptr_align = 2;
        out->c_int_bytes = 2;
    } else if (strcmp(arch, "i386") == 0 || strcmp(arch, "i486") == 0 ||
               strcmp(arch, "i586") == 0 || strcmp(arch, "i686") == 0 || strcmp(arch, "x86") == 0 ||
               strncmp(arch, "riscv32", 7) == 0 || strncmp(arch, "rv32", 4) == 0 ||
               strcmp(arch, "powerpc") == 0 || strcmp(arch, "ppc") == 0 || strcmp(arch, "ppc32") == 0 ||
               strcmp(arch, "sparc") == 0 || strcmp(arch, "sparcv8") == 0 || strcmp(arch, "sparc32") == 0 ||
               strcmp(arch, "mips") == 0 || strcmp(arch, "mipsel") == 0 ||
               strcmp(arch, "m68k") == 0 || strcmp(arch, "xtensa") == 0 ||
               strcmp(arch, "arm") == 0 || strncmp(arch, "armv", 4) == 0 ||
               strncmp(arch, "thumb", 5) == 0 || strcmp(arch, "wasm32") == 0) {
        out->ptr_bytes = 4;
        out->ptr_align = 4;
    }
    if (triple) {
        if (strstr(triple, "-elf") != NULL || strstr(triple, "-none-") != NULL) {
            snprintf(out->os, sizeof(out->os), "baremetal");
            snprintf(out->pal, sizeof(out->pal), "baremetal");
        }
        if (strstr(triple, "eabihf") != NULL) {
            snprintf(out->abi, sizeof(out->abi), "eabihf");
        } else if (strstr(triple, "eabi") != NULL) {
            snprintf(out->abi, sizeof(out->abi), "eabi");
        }
    }
}

/* Return 0 (disable K&R C REAL->f64 promotion) on targets without hardware f64:
 * single-precision-only FPUs (e.g., riscv32imafc), Cortex-M/Thumb MCUs,
 * soft-float ABIs, bare-metal embedded targets, and 16-bit targets.
 * On desktop/workstation targets (aarch64, x86_64, etc.), preserve the
 * historical f2c default (1) unless -R is explicitly passed. */
int pir_target_default_forcedouble(void) {
    if (!pir_tinfo_ready) pir_init_target_info();
    if (pir_tinfo.ptr_bytes <= 2) return 0;
    if (strcmp(pir_tinfo.os, "baremetal") == 0 ||
        strcmp(pir_tinfo.pal, "baremetal") == 0)
        return 0;
    if (strncmp(pir_tinfo.arch, "riscv32imafc", 12) == 0 ||
        strncmp(pir_tinfo.arch, "rv32imafc", 9) == 0 ||
        strncmp(pir_tinfo.arch, "riscv32imac", 11) == 0 ||
        strncmp(pir_tinfo.arch, "rv32imac", 8) == 0 ||
        strncmp(pir_tinfo.arch, "riscv32ec", 9) == 0 ||
        strncmp(pir_tinfo.arch, "rv32ec", 6) == 0 ||
        strncmp(pir_tinfo.arch, "thumb", 5) == 0 ||
        strcmp(pir_tinfo.arch, "xtensa") == 0)
        return 0;
    if (strcmp(pir_tinfo.abi, "eabi") == 0 ||
        strcmp(pir_tinfo.abi, "gnueabi") == 0 ||
        strcmp(pir_tinfo.abi, "musleabi") == 0)
        return 0;
    return 1;
}

void pir_init_target_info(void) {
    const char *req = (pir_target_triple && pir_target_triple[0] &&
                       strcmp(pir_target_triple, "generic") != 0)
                    ? pir_target_triple : NULL;
    pir_tinfo_ready = 1;

#if defined(__unix__) || defined(__APPLE__)
    {
        char pirc_path[PATH_MAX];
        int found_pirc = 0;
        const char *env_pirc = getenv("PIRC");

        if (env_pirc && env_pirc[0]) {
            snprintf(pirc_path, sizeof(pirc_path), "%s", env_pirc);
            found_pirc = 1;
        }
        if (!found_pirc && pir_argv0 && pir_argv0[0]) {
            const char *s1 = strrchr(pir_argv0, '/');
            const char *s2 = strrchr(pir_argv0, '\\');
            const char *sep = (s1 && s2) ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
            if (sep) {
                size_t dlen = (size_t)(sep - pir_argv0);
                if (dlen > 0 && dlen + 32 < sizeof(pirc_path)) {
                    snprintf(pirc_path, sizeof(pirc_path), "%.*s/pirc", (int)dlen, pir_argv0);
                    if (pir_common_file_exists(pirc_path)) found_pirc = 1;
                    if (!found_pirc) {
                        snprintf(pirc_path, sizeof(pirc_path), "%.*s/../../build/pirc", (int)dlen, pir_argv0);
                        if (pir_common_file_exists(pirc_path)) found_pirc = 1;
                    }
                    if (!found_pirc) {
                        snprintf(pirc_path, sizeof(pirc_path), "%.*s/../../build/pirc-san", (int)dlen, pir_argv0);
                        if (pir_common_file_exists(pirc_path)) found_pirc = 1;
                    }
                }
            }
        }
        if (!found_pirc) {
            pir_common_resolve_pirc(NULL, F77_PIR_REPO_ROOT, pirc_path, sizeof(pirc_path));
        }
        if (pir_common_query_target_info(pirc_path, req, &pir_tinfo)) {
            if (pir_tinfo.ptr_bytes <= 0) pir_tinfo.ptr_bytes = 8;
            if (pir_tinfo.ptr_align <= 0) pir_tinfo.ptr_align = pir_tinfo.ptr_bytes;
            return;
        }
    }
#endif

    pir_fallback_target_info(req, &pir_tinfo);
}

int pir_ptr_size(void) {
    if (!pir_tinfo_ready) pir_init_target_info();
    return pir_tinfo.ptr_bytes > 0 ? pir_tinfo.ptr_bytes : 8;
}

int pir_ptr_align(void) {
    if (!pir_tinfo_ready) pir_init_target_info();
    return pir_tinfo.ptr_align > 0 ? pir_tinfo.ptr_align : 8;
}

static int pir_target_is_i386(void) {
    if (!pir_tinfo_ready) pir_init_target_info();
    return strcmp(pir_tinfo.arch, "i386") == 0 ||
           strcmp(pir_tinfo.arch, "i486") == 0 ||
           strcmp(pir_tinfo.arch, "i586") == 0 ||
           strcmp(pir_tinfo.arch, "i686") == 0 ||
           strcmp(pir_tinfo.arch, "x86") == 0;
}

static int pir_clamp_align(int al) {
    int pal = pir_ptr_align();
    if (al <= 1) return 1;
    if (pal <= 2 && al > pal)
        al = pal;
    else if (pir_target_is_i386() && al > 4)
        al = 4;
    if (wordalign && al > 4)
        al = 4;
    return al;
}

int pir_block_align(void) {
    return pir_clamp_align(8);
}

int pir_type_align(int ftype) {
    switch (ftype) {
        case TYINT1:
        case TYLOGICAL1:
        case TYCHAR:
            return 1;
        case TYSHORT:
        case TYLOGICAL2:
            return pir_clamp_align(2);
        case TYLONG:
            return pir_clamp_align(uselonglong ? 8 : 4);
        case TYLOGICAL:
            if (tylog == TYLOGICAL2) return pir_clamp_align(2);
            return pir_clamp_align(uselonglong ? 8 : 4);
#ifdef TYQUAD
        case TYQUAD:
            return pir_clamp_align(8);
#endif
        case TYREAL:
        case TYCOMPLEX:
            return pir_clamp_align(4);
        case TYDREAL:
        case TYDCOMPLEX:
            return pir_clamp_align(8);
        case TYADDR:
            return pir_ptr_align();
        default:
            return pir_clamp_align(8);
    }
}

static int pir_scalar_align(const char *t) {
    if (strcmp(t, "i8") == 0) return 1;
    if (strcmp(t, "i16") == 0) return pir_clamp_align(2);
    if (strcmp(t, "i32") == 0 || strcmp(t, "f32") == 0) return pir_clamp_align(4);
    if (strcmp(t, "ptr") == 0 || strcmp(t, "iptr") == 0) return pir_ptr_align();
    return pir_clamp_align(8);
}

static int pir_iostruct_align(void) {
    int pal = pir_ptr_align();
    int ial = pir_scalar_align(pir_ftnlen_ty());
    return pal > ial ? pal : ial;
}

static int pir_vardesc_align(void) {
    int pal = pir_ptr_align();
    int ial = pir_scalar_align("i32");
    return pal > ial ? pal : ial;
}

static int pir_gcd_pow2(int nat, long off) {
    int al = nat;
    unsigned long uoff = (off < 0) ? (unsigned long)(-(off + 1)) + 1UL : (unsigned long)off;
    while (al > 1 && (uoff & (unsigned long)(al - 1)) != 0)
        al >>= 1;
    return al;
}

static int pir_mem_align(expptr e, const char *ty) {
    int al = pir_scalar_align(ty);
    if (wordalign && al > 4)
        al = 4;
    if (!e) return al;

    while (e->tag == TEXPR &&
           (e->exprblock.opcode == OPWHATSIN ||
            e->exprblock.opcode == OPIDENTITY ||
            e->exprblock.opcode == OPADDR)) {
        e = e->exprblock.leftp;
        if (!e) return al;
    }

    if (e->tag == TNAME) {
        Namep np = (Namep)e;
        if (np->vstg == STGCOMMON || np->vstg == STGEQUIV)
            al = pir_gcd_pow2(al, (long)np->voffset);
    } else if (e->tag == TADDR) {
        Addrp ap = &e->addrblock;
        if (ap->vstg == STGCOMMON || ap->vstg == STGEQUIV) {
            long base_off = (ap->uname_tag == UNAM_NAME && ap->user.name)
                          ? (long)ap->user.name->voffset : 0;
            if (ap->memoffset) {
                if (ISICON(ap->memoffset)) {
                    long moff = (long)const_int_val(&ap->memoffset->constblock);
                    long tot = ap->skip_offset ? (base_off + moff) : moff;
                    al = pir_gcd_pow2(al, tot);
                } else if (ap->uname_tag == UNAM_NAME && ap->user.name) {
                    al = pir_gcd_pow2(al, base_off);
                } else {
                    al = 1;
                }
            } else {
                al = pir_gcd_pow2(al, base_off);
            }
        } else if (ap->memoffset && ISICON(ap->memoffset)) {
            long moff = (long)const_int_val(&ap->memoffset->constblock);
            if (moff != 0)
                al = pir_gcd_pow2(al, moff);
        }
        if (ap->Field && ap->Field[0] == 'i')
            al = pir_gcd_pow2(al, typesize[(int)ap->vtype]);
    }
    return al;
}

long pir_var_byte_size(Namep var) {
    int64_t elem;
    int64_t nelt = 1;
    struct Dimblock *dp;
    int i;

    if (var->vtype == TYCHAR) {
        elem = (var->vleng && ISICON(var->vleng))
             ? (int64_t)const_int_val(&var->vleng->constblock) : 1;
    } else {
        elem = typesize[(int)var->vtype];
        if (elem <= 0) elem = 4;
    }
    if (elem < 1) elem = 1;
    if ((dp = var->vdim) != NULL) {
        for (i = 0; i < dp->ndim; i++) {
            expptr ds = dp->dims[i].dimsize;
            if (ds && ISCONST(ds)) {
                int64_t d = 1;
                if (ISINT(ds->constblock.vtype))
                    d = (int64_t)const_int_val(&ds->constblock);
                else if (ISREAL(ds->constblock.vtype))
                    d = (int64_t)ds->constblock.Const.cd[0];
                if (d > 0 && nelt > INT64_MAX / d)
                    Fatal("pir_emit: array byte size overflow");
                if (d >= 0)
                    nelt *= d;
            }
        }
    }
    if (nelt < 1) nelt = 1;
    if (elem > INT64_MAX / nelt || elem * nelt > (int64_t)LONG_MAX)
        Fatal("pir_emit: variable byte size overflow");
    return (long)(elem * nelt);
}

void pir_emit_escaped_bytes(FILE *out, const char *s, long len) {
    long i;
    fputc('"', out);
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            case '\\': fputs("\\\\", out); break;
            case '"':  fputs("\\\"", out); break;
            case '\0': fputs("\\0", out); break;
            default:
                if (c >= 0x20 && c < 0x7f)
                    fputc(c, out);
                else
                    fprintf(out, "\\x%02x", (unsigned)c);
                break;
        }
    }
    fputc('"', out);
}

void pir_emit_int_data_item(FILE *out, int ftype, long long val) {
    switch (ftype) {
        case TYINT1:
        case TYLOGICAL1:
            fprintf(out, "    .i8 %d\n", (int)(int8_t)val);
            break;
        case TYSHORT:
        case TYLOGICAL2:
            fprintf(out, "    .i16 %d\n", (int)(int16_t)val);
            break;
        case TYLONG:
            if (uselonglong)
                fprintf(out, "    .i64 %lld\n", val);
            else
                fprintf(out, "    .i32 %ld\n", (long)(int32_t)val);
            break;
        case TYLOGICAL:
            if (tylog == TYLOGICAL2)
                fprintf(out, "    .i16 %d\n", (int)(int16_t)val);
            else if (uselonglong)
                fprintf(out, "    .i64 %lld\n", val);
            else
                fprintf(out, "    .i32 %ld\n", (long)(int32_t)val);
            break;
#ifdef TYQUAD
        case TYQUAD:
            fprintf(out, "    .i64 %lld\n", val);
            break;
#endif
        default:
            fprintf(out, "    .i32 %ld\n", (long)(int32_t)val);
            break;
    }
}

static char *normalize_fortran_float(const char *s, char *stack_buf, size_t stack_cap) {
    size_t len = strlen(s);
    char *buf = (len + 1 <= stack_cap) ? stack_buf : (char *)malloc(len + 1);
    size_t i;
    if (!buf) Fatal("pir: out of memory");
    for (i = 0; i < len; i++) {
        char c = s[i];
        buf[i] = (c == 'd' || c == 'D') ? 'e' : c;
    }
    buf[len] = '\0';
    return buf;
}

static float parse_fortran_float_f32(const char *s) {
    char stack_buf[160];
    char *buf;
    float fv;
    if (!s) return 0.0f;
    buf = normalize_fortran_float(s, stack_buf, sizeof(stack_buf));
    fv = strtof(buf, NULL);
    if (buf != stack_buf) free(buf);
    return fv;
}

static double parse_fortran_float_f64(const char *s) {
    char stack_buf[160];
    char *buf;
    double dv;
    if (!s) return 0.0;
    buf = normalize_fortran_float(s, stack_buf, sizeof(stack_buf));
    dv = strtod(buf, NULL);
    if (buf != stack_buf) free(buf);
    return dv;
}

static void format_float_lit(char *buf, size_t cap, int ftype, const char *str_val, double dval) {
    if (ftype == TYREAL) {
        float fv = str_val ? parse_fortran_float_f32(str_val) : (float)dval;
        uint32_t bits = 0;
        memcpy(&bits, &fv, sizeof(bits));
        snprintf(buf, cap, "f32:0x%08x", (unsigned)bits);
    } else {
        double dv = str_val ? parse_fortran_float_f64(str_val) : dval;
        uint64_t bits = 0;
        memcpy(&bits, &dv, sizeof(bits));
        snprintf(buf, cap, "f64:0x%016llx", (unsigned long long)bits);
    }
}

void pir_emit_float_lit(FILE *out, int ftype, const char *str_val, double dval) {
    char buf[48];
    format_float_lit(buf, sizeof(buf), ftype, str_val, dval);
    fputs(buf, out);
}

void pir_format_proc_sym(char *buf, size_t cap, const char *name) {
    snprintf(buf, cap, "__f77_p%d_%s", pir_proc_seq, name);
}

/* =========================================================================
 * Module-wide registries (emitted globals, defined procs, externs, sigs, strings)
 * ========================================================================= */

typedef struct StrSet {
    char **items;
    size_t len;
    size_t cap;
} StrSet;

static StrSet g_emitted_globals;

static int strset_has(const StrSet *set, const char *s) {
    size_t i;
    for (i = 0; i < set->len; i++) {
        if (strcmp(set->items[i], s) == 0) return 1;
    }
    return 0;
}

static void strset_add(StrSet *set, const char *s) {
    if (strset_has(set, s)) return;
    if (set->len == set->cap) {
        size_t ncap = set->cap ? set->cap * 2 : 64;
        char **ni = (char **)realloc(set->items, ncap * sizeof(char *));
        if (!ni) Fatal("pir: out of memory");
        set->items = ni;
        set->cap = ncap;
    }
    set->items[set->len++] = xstrdup(s);
}

void pir_mark_global_emitted(const char *name) {
    strset_add(&g_emitted_globals, name);
}

int pir_is_global_emitted(const char *name) {
    return strset_has(&g_emitted_globals, name);
}

/* Dynamic list of parameter type strings */
typedef struct StrList {
    const char **items;
    int len;
    int cap;
} StrList;

static void strlist_push(StrList *list, const char *s) {
    if (list->len == list->cap) {
        int nc = list->cap ? list->cap * 2 : 16;
        const char **ni = (const char **)realloc(list->items, (size_t)nc * sizeof(const char *));
        if (!ni) Fatal("pir: out of memory");
        list->items = ni;
        list->cap = nc;
    }
    list->items[list->len++] = s;
}

/* Function / signature registry */
typedef struct PirFuncSig {
    char *name;
    char ret_ty[16];
    int nparams;
    char **param_tys;
    int is_readonly;
} PirFuncSig;

static PirFuncSig *g_defined_procs = NULL;
static size_t g_defined_len = 0, g_defined_cap = 0;

static PirFuncSig *g_extern_procs = NULL;
static size_t g_extern_len = 0, g_extern_cap = 0;

static PirFuncSig *g_sigs = NULL;
static size_t g_sigs_len = 0, g_sigs_cap = 0;

static char **copy_param_tys(int nparams, const char **ptys) {
    char **arr;
    int i;
    if (nparams <= 0) return NULL;
    arr = (char **)malloc((size_t)nparams * sizeof(char *));
    if (!arr) Fatal("pir: out of memory");
    for (i = 0; i < nparams; i++)
        arr[i] = xstrdup(ptys[i]);
    return arr;
}

static int sig_equals(const PirFuncSig *a, const char *ret_ty, int nparams, const char **ptys) {
    int i;
    if (strcmp(a->ret_ty, ret_ty) != 0 || a->nparams != nparams) return 0;
    for (i = 0; i < nparams; i++) {
        if (strcmp(a->param_tys[i], ptys[i]) != 0) return 0;
    }
    return 1;
}

static PirFuncSig *find_defined_proc(const char *name) {
    size_t i;
    for (i = 0; i < g_defined_len; i++) {
        if (strcmp(g_defined_procs[i].name, name) == 0)
            return &g_defined_procs[i];
    }
    return NULL;
}

static PirFuncSig *find_extern_proc(const char *name) {
    size_t i;
    for (i = 0; i < g_extern_len; i++) {
        if (strcmp(g_extern_procs[i].name, name) == 0)
            return &g_extern_procs[i];
    }
    return NULL;
}

static void record_defined_proc(const char *name, const char *ret_ty, int nparams, const char **ptys) {
    PirFuncSig *slot;
    if (find_defined_proc(name)) return;
    if (g_defined_len == g_defined_cap) {
        size_t nc = g_defined_cap ? g_defined_cap * 2 : 32;
        g_defined_procs = (PirFuncSig *)realloc(g_defined_procs, nc * sizeof(PirFuncSig));
        if (!g_defined_procs) Fatal("pir: out of memory");
        g_defined_cap = nc;
    }
    slot = &g_defined_procs[g_defined_len++];
    memset(slot, 0, sizeof(*slot));
    slot->name = xstrdup(name);
    snprintf(slot->ret_ty, sizeof(slot->ret_ty), "%s", ret_ty);
    slot->nparams = nparams;
    slot->param_tys = copy_param_tys(nparams, ptys);
}

/* C libm by-value functions that accept double (f64) parameters */
static int is_libm_double_arg_fn(const char *name) {
    static const char *const libm_fns[] = {
        "sqrt", "exp", "log", "log10", "sin", "cos", "tan",
        "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh",
        NULL
    };
    int i;
    for (i = 0; libm_fns[i]; i++) {
        if (strcmp(name, libm_fns[i]) == 0) return 1;
    }
    return 0;
}

/* Map C libm double function name to single-precision float (f32) libm name */
static const char *libm_f32_name(const char *name) {
    static const struct { const char *d; const char *f; } tbl[] = {
        { "exp",   "expf"   }, { "log",   "logf"   }, { "log10", "log10f" },
        { "sin",   "sinf"   }, { "cos",   "cosf"   }, { "tan",   "tanf"   },
        { "asin",  "asinf"  }, { "acos",  "acosf"  }, { "atan",  "atanf"  },
        { "atan2", "atan2f" }, { "sinh",  "sinhf"  }, { "cosh",  "coshf"  },
        { "tanh",  "tanhf"  },
        { NULL,    NULL     }
    };
    int i;
    for (i = 0; tbl[i].d; i++) {
        if (strcmp(name, tbl[i].d) == 0) return tbl[i].f;
    }
    return NULL;
}

static int is_libm_float_arg_fn(const char *name) {
    static const char *const libm_fns[] = {
        "sqrtf", "expf", "logf", "log10f", "sinf", "cosf", "tanf",
        "asinf", "acosf", "atanf", "atan2f", "sinhf", "coshf", "tanhf",
        NULL
    };
    int i;
    for (i = 0; libm_fns[i]; i++) {
        if (strcmp(name, libm_fns[i]) == 0) return 1;
    }
    return 0;
}

/* Strictly pure runtime helpers that never touch errno or observable memory */
static int is_strictly_readonly_rt(const char *name) {
    static const char *const pure_fns[] = {
        "pow_ii", "pow_ri", "pow_di",
        "r_int", "d_int", "r_nint", "d_nint", "i_nint", "i_dnnt",
        "h_nint", "h_dnnt", "r_abs",
        "r_sign", "d_sign", "i_sign", "h_sign",
        "r_dim", "d_dim", "i_dim", "h_dim",
        "d_prod", "r_imag", "d_imag",
        "i_len", "h_len", "i_indx", "h_indx", "s_cmp",
        "l_ge", "l_gt", "l_le", "l_lt", "hl_ge", "hl_gt", "hl_le", "hl_lt",
        NULL
    };
    int i;
    for (i = 0; pure_fns[i]; i++) {
        if (strcmp(name, pure_fns[i]) == 0) return 1;
    }
    return 0;
}

static int is_known_runtime_fn(const char *name) {
    static const char *const rt_fns[] = {
        "s_wsfe", "e_wsfe", "s_rsfe", "e_rsfe",
        "s_wsle", "e_wsle", "s_rsle", "e_rsle",
        "s_wsue", "e_wsue", "s_rsue", "e_rsue",
        "s_wsfi", "e_wsfi", "s_rsfi", "e_rsfi",
        "s_wsli", "e_wsli", "s_rsli", "e_rsli",
        "s_wsne", "s_rsne",
        "s_wdue", "e_wdue", "s_rdue", "e_rdue",
        "s_wdfe", "e_wdfe", "s_rdfe", "e_rdfe",
        "do_fio", "do_lio", "do_uio",
        "f_open", "f_clos", "f_rew", "f_back", "f_end", "f_inqu",
        "s_stop", "s_paus", "s_rnge", "s_copy", "s_cat",
        "c_div", "z_div", "c_abs", "z_abs", "c_sqrt", "z_sqrt",
        "c_exp", "z_exp", "c_log", "z_log", "c_sin", "z_sin", "c_cos", "z_cos",
        "r_cnjg", "d_cnjg",
        "pow_dd", "pow_ci", "pow_zi", "pow_zz",
        "r_mod", "d_mod", "r_lg10", "d_lg10",
        "r_sqrt", "d_sqrt", "r_exp", "d_exp", "r_log", "d_log",
        "r_sin", "d_sin", "r_cos", "d_cos", "r_tan", "d_tan",
        "r_asin", "d_asin", "r_acos", "d_acos", "r_atan", "d_atan",
        "r_atn2", "d_atn2", "r_sinh", "d_sinh", "r_cosh", "d_cosh",
        "r_tanh", "d_tanh",
        NULL
    };
    int i;
    if (is_libm_double_arg_fn(name) || is_libm_float_arg_fn(name) || is_strictly_readonly_rt(name))
        return 1;
    for (i = 0; rt_fns[i]; i++) {
        if (strcmp(name, rt_fns[i]) == 0) return 1;
    }
    return 0;
}

/* Returns arity (1 or 2) if `name` is a TYREAL runtime wrapper that returns f64, else 0. */
static int real_builtin_wrapper_arity(const char *name) {
    static const char *const arity1[] = {
        "r_int", "r_nint", "r_abs", "c_abs", "r_imag", "r_lg10",
        "r_sqrt", "r_exp", "r_log", "r_sin", "r_cos", "r_tan",
        "r_asin", "r_acos", "r_atan", "r_sinh", "r_cosh", "r_tanh",
        "r_absp", "r_frac", NULL
    };
    static const char *const arity2[] = {
        "r_mod", "r_sign", "r_dim", "r_atn2", "r_make", "r_scal", NULL
    };
    int i;
    for (i = 0; arity1[i]; i++) {
        if (strcmp(name, arity1[i]) == 0) return 1;
    }
    for (i = 0; arity2[i]; i++) {
        if (strcmp(name, arity2[i]) == 0) return 2;
    }
    return 0;
}

static const char *intern_sig(const char *ret_ty, int nparams, const char **ptys) {
    size_t i;
    PirFuncSig *slot;
    char buf[64];
    for (i = 0; i < g_sigs_len; i++) {
        if (sig_equals(&g_sigs[i], ret_ty, nparams, ptys))
            return g_sigs[i].name;
    }
    if (g_sigs_len == g_sigs_cap) {
        size_t nc = g_sigs_cap ? g_sigs_cap * 2 : 32;
        g_sigs = (PirFuncSig *)realloc(g_sigs, nc * sizeof(PirFuncSig));
        if (!g_sigs) Fatal("pir: out of memory");
        g_sigs_cap = nc;
    }
    slot = &g_sigs[g_sigs_len];
    memset(slot, 0, sizeof(*slot));
    snprintf(buf, sizeof(buf), "__f77_sig_%zu", g_sigs_len);
    g_sigs_len++;
    slot->name = xstrdup(buf);
    snprintf(slot->ret_ty, sizeof(slot->ret_ty), "%s", ret_ty);
    slot->nparams = nparams;
    slot->param_tys = copy_param_tys(nparams, ptys);
    return slot->name;
}

static void add_extern_proc_entry(const char *name, const char *ret_ty, int nparams, const char **ptys) {
    PirFuncSig *ext;
    if (g_extern_len == g_extern_cap) {
        size_t nc = g_extern_cap ? g_extern_cap * 2 : 64;
        g_extern_procs = (PirFuncSig *)realloc(g_extern_procs, nc * sizeof(PirFuncSig));
        if (!g_extern_procs) Fatal("pir: out of memory");
        g_extern_cap = nc;
    }
    ext = &g_extern_procs[g_extern_len++];
    memset(ext, 0, sizeof(*ext));
    ext->name = xstrdup(name);
    snprintf(ext->ret_ty, sizeof(ext->ret_ty), "%s", ret_ty);
    ext->nparams = nparams;
    ext->param_tys = copy_param_tys(nparams, ptys);
    ext->is_readonly = is_strictly_readonly_rt(name);
}

/* Record an extern reference; returns a `: @Sig` override name if needed, else NULL. */
static const char *record_call_target(const char *name, const char *ret_ty, int nparams, const char **ptys) {
    PirFuncSig *def = find_defined_proc(name);
    PirFuncSig *ext;

    if (def) {
        if (sig_equals(def, ret_ty, nparams, ptys))
            return NULL;
        return intern_sig(ret_ty, nparams, ptys);
    }

    ext = find_extern_proc(name);
    if (ext) {
        if (!is_known_runtime_fn(name))
            return intern_sig(ret_ty, nparams, ptys);
        if (sig_equals(ext, ret_ty, nparams, ptys))
            return NULL;
        return intern_sig(ret_ty, nparams, ptys);
    }

    add_extern_proc_entry(name, ret_ty, nparams, ptys);
    if (!is_known_runtime_fn(name))
        return intern_sig(ret_ty, nparams, ptys);
    return NULL;
}

/* Ensure an external procedure symbol (e.g. passed as function pointer) is declared */
static void ensure_extern_proc_sym(const char *name, int ftype) {
    if (find_defined_proc(name) || find_extern_proc(name)) return;
    add_extern_proc_entry(name, pir_ret_ty(ftype, 0), 0, NULL);
}

/* Under -R (!forcedouble), wrap f64-returning runtime builtins (r_*, c_abs, r_imag)
 * in a small internal thunk returning f32 when passed as an actual procedure argument. */
static const char *ensure_real_builtin_thunk(const char *name, int arity) {
    static char tsym[96];
    const char *ptys[2] = {"ptr", "ptr"};
    const char *sig_override;
    snprintf(tsym, sizeof(tsym), "__f77_f32thunk_%s", name);
    if (!pir_is_global_emitted(tsym)) {
        pir_mark_global_emitted(tsym);
        sig_override = record_call_target(name, "f64", arity, ptys);
        if (arity == 2) {
            fprintf(pir_decls_file, ".proc @%s (%%a0: ptr, %%a1: ptr) : f32, cc \"c\", nounwind\n", tsym);
            fprintf(pir_decls_file, "entry:\n");
            if (sig_override)
                fprintf(pir_decls_file, "    %%d = call @%s : @%s (%%a0, %%a1) [nounwind]\n", name, sig_override);
            else
                fprintf(pir_decls_file, "    %%d = call @%s (%%a0, %%a1) [nounwind]\n", name);
        } else {
            fprintf(pir_decls_file, ".proc @%s (%%a0: ptr) : f32, cc \"c\", nounwind\n", tsym);
            fprintf(pir_decls_file, "entry:\n");
            if (sig_override)
                fprintf(pir_decls_file, "    %%d = call @%s : @%s (%%a0) [nounwind]\n", name, sig_override);
            else
                fprintf(pir_decls_file, "    %%d = call @%s (%%a0) [nounwind]\n", name);
        }
        fprintf(pir_decls_file, "    %%f = fptrunc.f32 %%d\n");
        fprintf(pir_decls_file, "    ret %%f\n");
        fprintf(pir_decls_file, ".endproc\n\n");
        record_defined_proc(tsym, "f32", arity, ptys);
    }
    return tsym;
}

/* String literal interning */
static int g_str_id = 0;

static const char *emit_rodata_str(const char *data, long len, long trail_blanks, int add_nul) {
    static char sym[64];
    long i;
    snprintf(sym, sizeof(sym), "__f77_str_%d", g_str_id++);
    fprintf(pir_decls_file, ".rodata @%s, align 1\n", sym);
    fprintf(pir_decls_file, "    .bytes ");
    if (len > 0 || trail_blanks > 0) {
        char *buf = (char *)malloc((size_t)(len + trail_blanks + 1));
        if (!buf) Fatal("pir: out of memory");
        if (len > 0) memcpy(buf, data, (size_t)len);
        for (i = 0; i < trail_blanks; i++) buf[len + i] = ' ';
        pir_emit_escaped_bytes(pir_decls_file, buf, len + trail_blanks);
        free(buf);
        if (add_nul) fprintf(pir_decls_file, ", 0");
    } else {
        fprintf(pir_decls_file, "0");
    }
    fprintf(pir_decls_file, "\n.enddata\n\n");
    return sym;
}

/* Unescape C-escaped string produced by f2c's tostring() / format scanner */
static char *unescape_f2c_str(const char *s, long *out_len) {
    size_t cap = strlen(s) + 1;
    char *out = (char *)malloc(cap);
    size_t n = 0;
    if (!out) Fatal("pir: out of memory");
    while (*s) {
        if (*s == '\\' && s[1]) {
            s++;
            switch (*s) {
                case 'n': out[n++] = '\n'; s++; break;
                case 'r': out[n++] = '\r'; s++; break;
                case 't': out[n++] = '\t'; s++; break;
                case 'b': out[n++] = '\b'; s++; break;
                case 'f': out[n++] = '\f'; s++; break;
                case 'v': out[n++] = '\v'; s++; break;
                case 'a': out[n++] = '\a'; s++; break;
                case '\\': out[n++] = '\\'; s++; break;
                case '"': out[n++] = '"'; s++; break;
                case '\'': out[n++] = '\''; s++; break;
                default:
                    if (*s >= '0' && *s <= '7') {
                        int val = 0, cnt = 0;
                        while (cnt < 3 && *s >= '0' && *s <= '7') {
                            val = val * 8 + (*s++ - '0');
                            cnt++;
                        }
                        out[n++] = (char)(val & 0xff);
                    } else {
                        out[n++] = *s++;
                    }
                    break;
            }
        } else {
            out[n++] = *s++;
        }
    }
    out[n] = '\0';
    *out_len = (long)n;
    return out;
}

/* =========================================================================
 * Builtin PIR structural types for I/O, Complex, Multitype, Namelist
 * ========================================================================= */

typedef struct IoFieldInfo {
    const char *name;
    const char *ty; /* "ftnint", "ftnlen", "flag", or "ptr" */
} IoFieldInfo;

static const IoFieldInfo cilist_fields[] = {
    {"cierr", "flag"}, {"ciunit", "ftnint"}, {"ciend", "flag"},
    {"cifmt", "ptr"}, {"cirec", "ftnint"}, {NULL, NULL}
};
static const IoFieldInfo icilist_fields[] = {
    {"icierr", "flag"}, {"iciunit", "ptr"}, {"iciend", "flag"},
    {"icifmt", "ptr"}, {"icirlen", "ftnint"}, {"icirnum", "ftnint"}, {NULL, NULL}
};
static const IoFieldInfo olist_fields[] = {
    {"oerr", "flag"}, {"ounit", "ftnint"}, {"ofnm", "ptr"},
    {"ofnmlen", "ftnlen"}, {"osta", "ptr"}, {"oacc", "ptr"},
    {"ofm", "ptr"}, {"orl", "ftnint"}, {"oblnk", "ptr"}, {NULL, NULL}
};
static const IoFieldInfo cllist_fields[] = {
    {"cerr", "flag"}, {"cunit", "ftnint"}, {"csta", "ptr"}, {NULL, NULL}
};
static const IoFieldInfo alist_fields[] = {
    {"aerr", "flag"}, {"aunit", "ftnint"}, {NULL, NULL}
};
static const IoFieldInfo inlist_fields[] = {
    {"inerr", "flag"}, {"inunit", "ftnint"}, {"infile", "ptr"}, {"infilen", "ftnlen"},
    {"inex", "ptr"}, {"inopen", "ptr"}, {"innum", "ptr"}, {"innamed", "ptr"},
    {"inname", "ptr"}, {"innamlen", "ftnlen"}, {"inacc", "ptr"}, {"inacclen", "ftnlen"},
    {"inseq", "ptr"}, {"inseqlen", "ftnlen"}, {"indir", "ptr"}, {"indirlen", "ftnlen"},
    {"infmt", "ptr"}, {"infmtlen", "ftnlen"}, {"inform", "ptr"}, {"informlen", "ftnint"},
    {"inunf", "ptr"}, {"inunflen", "ftnlen"}, {"inrecl", "ptr"}, {"innrec", "ptr"},
    {"inblank", "ptr"}, {"inblanklen", "ftnlen"}, {NULL, NULL}
};

static const IoFieldInfo *io_struct_fields_by_name(const char *tname) {
    if (strcmp(tname, "cilist") == 0) return cilist_fields;
    if (strcmp(tname, "icilist") == 0) return icilist_fields;
    if (strcmp(tname, "olist") == 0) return olist_fields;
    if (strcmp(tname, "cllist") == 0) return cllist_fields;
    if (strcmp(tname, "alist") == 0) return alist_fields;
    if (strcmp(tname, "inlist") == 0) return inlist_fields;
    return NULL;
}

static const char *io_struct_name_by_ftype(int ftype) {
    switch (ftype) {
        case TYCILIST: return "cilist";
        case TYICILIST: return "icilist";
        case TYOLIST: return "olist";
        case TYCLLIST: return "cllist";
        case TYALIST: return "alist";
        case TYINLIST: return "inlist";
        default: return NULL;
    }
}

static int find_io_field_idx(const char *struct_name, const char *fld, const char **out_pir_ty) {
    const IoFieldInfo *f = io_struct_fields_by_name(struct_name);
    int i;
    if (!f) return -1;
    for (i = 0; f[i].name; i++) {
        if (strcmp(f[i].name, fld) == 0) {
            if (out_pir_ty)
                *out_pir_ty = (strcmp(f[i].ty, "ptr") == 0) ? "ptr" : pir_ftnlen_ty();
            return i;
        }
    }
    return -1;
}

static void emit_io_struct_type(FILE *out, const char *name, const IoFieldInfo *flds) {
    int i;
    const char *ity = pir_ftnlen_ty();
    fprintf(out, ".type @%s, struct\n", name);
    for (i = 0; flds[i].name; i++) {
        fprintf(out, "    .field %s\n", strcmp(flds[i].ty, "ptr") == 0 ? "ptr" : ity);
    }
    fprintf(out, ".endtype\n");
}

void pir_emit_module_header(FILE *out) {
    if (pir_target_triple && *pir_target_triple) {
        fprintf(out, ".target \"%s\"\n\n", pir_target_triple);
    }
    fprintf(out, "; Generated by f77-pir (Fortran 77 -> PIR v1.0.0)\n\n");

    fprintf(out, ".type @F77Complex, struct\n    .field f32\n    .field f32\n.endtype\n");
    fprintf(out, ".type @F77DComplex, struct\n    .field f64\n    .field f64\n.endtype\n");
    fprintf(out, ".type @F77Multitype, union\n"
                 "    .field i8\n    .field i16\n    .field i32\n    .field i64\n"
                 "    .field f32\n    .field f64\n"
                 "    .field @F77Complex\n    .field @F77DComplex\n"
                 ".endtype\n");

    emit_io_struct_type(out, "cilist", cilist_fields);
    emit_io_struct_type(out, "icilist", icilist_fields);
    emit_io_struct_type(out, "olist", olist_fields);
    emit_io_struct_type(out, "cllist", cllist_fields);
    emit_io_struct_type(out, "alist", alist_fields);
    emit_io_struct_type(out, "inlist", inlist_fields);

    fprintf(out, ".type @F77Vardesc, struct\n"
                 "    .field ptr\n    .field ptr\n    .field ptr\n    .field i32\n"
                 ".endtype\n");
    fprintf(out, ".type @F77Namelist, struct\n"
                 "    .field ptr\n    .field ptr\n    .field i32\n"
                 ".endtype\n\n");
}

void pir_emit_commons(FILE *out) {
    Extsym *ext;
    for (ext = extsymtab; ext < nextext; ++ext) {
        if (ext->extstg != STGCOMMON) continue;
        if (pir_is_global_emitted(ext->cextname)) continue;
        pir_mark_global_emitted(ext->cextname);
        long sz = ext->maxleng > 0 ? ext->maxleng : 4;
        /* Uninitialized COMMON uses weak linkage so multiple TUs merge cleanly */
        fprintf(out, ".data weak @%s, align %d\n", ext->cextname, pir_block_align());
        fprintf(out, "    .zero %ld\n", sz);
        fprintf(out, ".enddata\n\n");
    }
}

void pir_emit_literals(FILE *out) {
    struct Literal *litp, *lastlit = litpool + nliterals;
    for (litp = litpool; litp < lastlit; ++litp) {
        char *lname;
        int t = litp->littype;
        int align;
        if (litp->lituse <= 0) continue;
        lname = lit_name(litp);
        if (pir_is_global_emitted(lname)) continue;
        pir_mark_global_emitted(lname);

        align = pir_type_align(t);
        if (t == TYCHAR && halign && hsize > align && (hsize & (hsize - 1)) == 0)
            align = hsize;

        fprintf(out, ".rodata @%s, align %d\n", lname, align);
        switch (t) {
            case TYINT1:
            case TYLOGICAL1:
            case TYSHORT:
            case TYLOGICAL2:
            case TYLONG:
            case TYLOGICAL:
                pir_emit_int_data_item(out, t, (long long)litp->litval.litival);
                break;
#if defined(TYQUAD) && !defined(NO_LONG_LONG)
            case TYQUAD:
                pir_emit_int_data_item(out, t, (long long)litp->litval.litqval);
                break;
#endif
            case TYREAL:
                fprintf(out, "    .f32 ");
                pir_emit_float_lit(out, TYREAL, litp->cds[0], litp->litval.litdval[0]);
                fprintf(out, "\n");
                break;
            case TYDREAL:
                fprintf(out, "    .f64 ");
                pir_emit_float_lit(out, TYDREAL, litp->cds[0], litp->litval.litdval[0]);
                fprintf(out, "\n");
                break;
            case TYCOMPLEX:
                fprintf(out, "    .f32 ");
                pir_emit_float_lit(out, TYREAL, litp->cds[0], litp->litval.litdval[0]);
                fprintf(out, ", ");
                pir_emit_float_lit(out, TYREAL, litp->cds[1], litp->litval.litdval[1]);
                fprintf(out, "\n");
                break;
            case TYDCOMPLEX:
                fprintf(out, "    .f64 ");
                pir_emit_float_lit(out, TYDREAL, litp->cds[0], litp->litval.litdval[0]);
                fprintf(out, ", ");
                pir_emit_float_lit(out, TYDREAL, litp->cds[1], litp->litval.litdval[1]);
                fprintf(out, "\n");
                break;
            case TYCHAR: {
                long len = (long)litp->litval.litival2[0];
                long blanks = (long)litp->litval.litival2[1];
                if (len < 0) len = 0;
                if (blanks < 0) blanks = 0;
                fprintf(out, "    .bytes ");
                if (len + blanks > 0) {
                    char *buf = (char *)malloc((size_t)(len + blanks));
                    if (!buf) Fatal("pir: out of memory");
                    if (len > 0) {
                        if (litp->cds[0])
                            memcpy(buf, litp->cds[0], (size_t)len);
                        else
                            memset(buf, ' ', (size_t)len);
                    }
                    if (blanks > 0)
                        memset(buf + len, ' ', (size_t)blanks);
                    pir_emit_escaped_bytes(out, buf, len + blanks);
                    free(buf);
                } else {
                    fprintf(out, "0");
                }
                fprintf(out, "\n");
                break;
            }
            default:
                fprintf(out, "    .zero 4\n");
                break;
        }
        fprintf(out, ".enddata\n\n");
    }
}

void pir_emit_externs(FILE *out) {
    size_t i;
    int j;

    for (i = 0; i < g_sigs_len; i++) {
        PirFuncSig *s = &g_sigs[i];
        fprintf(out, ".sig @%s (", s->name);
        for (j = 0; j < s->nparams; j++) {
            if (j) fprintf(out, ", ");
            fprintf(out, "%s%s", s->param_tys[j],
                    pir_is_signext_ty(s->param_tys[j]) ? " signext" : "");
        }
        fprintf(out, ") : %s, cc \"c\"%s, nounwind\n",
                s->ret_ty, pir_is_signext_ty(s->ret_ty) ? ", signext" : "");
    }
    if (g_sigs_len) fprintf(out, "\n");

    for (i = 0; i < g_extern_len; i++) {
        PirFuncSig *e = &g_extern_procs[i];
        if (find_defined_proc(e->name)) continue;
        fprintf(out, ".proc extern @%s (", e->name);
        for (j = 0; j < e->nparams; j++) {
            if (j) fprintf(out, ", ");
            fprintf(out, "%s%s", e->param_tys[j],
                    pir_is_signext_ty(e->param_tys[j]) ? " signext" : "");
        }
        fprintf(out, ") : %s, cc \"c\"%s, nounwind%s\n",
                e->ret_ty,
                pir_is_signext_ty(e->ret_ty) ? ", signext" : "",
                e->is_readonly ? ", readonly" : "");
    }
    if (g_extern_len) fprintf(out, "\n");
}

void pir_emit_main_alias(FILE *out, const char *alias) {
    if (!alias || !*alias) return;
    fprintf(out, ".proc export @%s () : i32, cc \"c\", signext, nounwind\n", alias);
    fprintf(out, "entry:\n");
    fprintf(out, "    %%r = call @MAIN__ () [nounwind]\n");
    fprintf(out, "    ret 0\n");
    fprintf(out, ".endproc\n\n");
}

/* =========================================================================
 * Per-Procedure Context & Local Symbol Table
 * ========================================================================= */

typedef enum PirLocalKind {
    LOC_PARAM_SCALAR,        /* SSA ptr noalias param %a_<name> */
    LOC_PARAM_ARRAY,         /* alloca ptr %pa_<name> initialized from %a_<name> */
    LOC_PARAM_PROC,          /* SSA ptr param %a_<name> */
    LOC_PARAM_VAL,           /* SSA scalar param %l_<name> (ftnlen, n__) */
    LOC_ALLOCA_SCALAR,       /* alloca <T> %v_<name> */
    LOC_ALLOCA_BYTES,        /* alloca.ptr <N>, align <A> %v_<name> */
    LOC_ALLOCA_STRUCT,       /* alloca @<Struct> %v_<name> */
    LOC_STATIC_GLOBAL,       /* module-private .data/@rodata @<gsym> */
    LOC_ASSIGNED_FMT,        /* stack alloca ptr %fmt_<fvarname> */
    LOC_ASSIGNED_FMT_STATIC  /* static .data @__f77_p<seq>_fmtvar_<fvarname> */
} PirLocalKind;

typedef struct PirLocal {
    char name[96];       /* cvarname or ident */
    Namep np;            /* optional Namep */
    PirLocalKind kind;
    int ftype;
    char pir_ref[160];   /* "%a_x", "%pa_x", "%v_x", "%fmt_x", or "@__f77_p1_x" */
    char struct_ty[32];  /* for LOC_ALLOCA_STRUCT / static IO block */
    char pir_ty[16];     /* for LOC_PARAM_VAL / LOC_ALLOCA_SCALAR */
} PirLocal;

typedef enum PirCtrlKind {
    CTRL_IF,
    CTRL_FOR,
    CTRL_WHILE
} PirCtrlKind;

typedef struct PirCtrlFrame {
    PirCtrlKind kind;
    int cond_lbl;
    int next_lbl;
    int end_lbl;
    int has_else;
    expptr inc_expr;
} PirCtrlFrame;

typedef struct PirVal {
    char text[160];  /* SSA reg "%t42" or immediate or "@sym" */
    char ty[16];     /* "i8","i16","i32","i64","f32","f64","ptr","void" */
} PirVal;

static struct {
    FILE *out;
    char proc_name[96];
    int proc_class;
    int is_multi_entry;
    int is_multitype;
    int ret_ftype;
    char ret_pir_ty[16];

    int next_tmp;
    int next_lbl;
    int blk_terminated;

    PirLocal *locals;
    size_t locals_len;
    size_t locals_cap;

    PirCtrlFrame *ctrl;
    int ctrl_top;
    int ctrl_cap;

    /* Prolog conditional block stack (for multi-entry array arg adjustment) */
    int prolog_if_end;
} P;

static void proc_reset(FILE *out) {
    P.out = out;
    P.proc_name[0] = '\0';
    P.proc_class = CLUNKNOWN;
    P.is_multi_entry = 0;
    P.is_multitype = 0;
    P.ret_ftype = TYVOID;
    strcpy(P.ret_pir_ty, "void");
    P.next_tmp = 0;
    P.next_lbl = 0;
    P.blk_terminated = 0;
    P.locals_len = 0;
    P.ctrl_top = 0;
    P.prolog_if_end = -1;
}

static PirCtrlFrame *ctrl_push(void) {
    PirCtrlFrame *f;
    if (P.ctrl_top == P.ctrl_cap) {
        int nc = P.ctrl_cap ? P.ctrl_cap * 2 : 64;
        PirCtrlFrame *nf = (PirCtrlFrame *)realloc(P.ctrl, (size_t)nc * sizeof(PirCtrlFrame));
        if (!nf) Fatal("pir: out of memory");
        P.ctrl = nf;
        P.ctrl_cap = nc;
    }
    f = &P.ctrl[P.ctrl_top++];
    memset(f, 0, sizeof(*f));
    return f;
}

static void add_local(const PirLocal *loc) {
    if (P.locals_len == P.locals_cap) {
        size_t nc = P.locals_cap ? P.locals_cap * 2 : 64;
        P.locals = (PirLocal *)realloc(P.locals, nc * sizeof(PirLocal));
        if (!P.locals) Fatal("pir: out of memory");
        P.locals_cap = nc;
    }
    P.locals[P.locals_len++] = *loc;
}

static int is_assigned_fmt_kind(PirLocalKind k) {
    return k == LOC_ASSIGNED_FMT || k == LOC_ASSIGNED_FMT_STATIC;
}

static PirLocal *find_local_by_np(Namep np) {
    size_t i;
    if (!np) return NULL;
    for (i = 0; i < P.locals_len; i++) {
        if (!is_assigned_fmt_kind(P.locals[i].kind) && P.locals[i].np == np)
            return &P.locals[i];
    }
    if (np->cvarname) {
        for (i = 0; i < P.locals_len; i++) {
            if (!is_assigned_fmt_kind(P.locals[i].kind) &&
                strcmp(P.locals[i].name, np->cvarname) == 0)
                return &P.locals[i];
        }
    }
    return NULL;
}

static PirLocal *find_local_by_name(const char *name) {
    size_t i;
    if (!name) return NULL;
    for (i = 0; i < P.locals_len; i++) {
        if (!is_assigned_fmt_kind(P.locals[i].kind) &&
            strcmp(P.locals[i].name, name) == 0)
            return &P.locals[i];
    }
    return NULL;
}

static PirLocal *find_assigned_fmt_by_name(const char *name) {
    size_t i;
    if (!name) return NULL;
    for (i = 0; i < P.locals_len; i++) {
        if (is_assigned_fmt_kind(P.locals[i].kind) &&
            strcmp(P.locals[i].name, name) == 0)
            return &P.locals[i];
    }
    return NULL;
}

static PirLocal *find_assigned_fmt_addr(Addrp ap) {
    const char *id;
    size_t len;
    if (!ap || ap->vtype != TYCHAR) return NULL;
    if (ap->uname_tag == UNAM_IDENT)
        id = ap->user.ident;
    else if (ap->uname_tag == UNAM_CHARP)
        id = ap->user.Charp;
    else
        return NULL;
    if (!id) return NULL;
    len = strlen(id);
    if (len <= 4 || strcmp(id + len - 4, "_fmt") != 0) return NULL;
    return find_assigned_fmt_by_name(id);
}

static int new_tmp_id(void) { return P.next_tmp++; }
static int new_lbl_id(void) { return P.next_lbl++; }

static PirVal make_val(const char *text, const char *ty) {
    PirVal v;
    snprintf(v.text, sizeof(v.text), "%s", text);
    snprintf(v.ty, sizeof(v.ty), "%s", ty);
    return v;
}

static PirVal new_tmp_val(const char *ty) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%%t%d", new_tmp_id());
    return make_val(buf, ty);
}

static void ensure_block_open(void) {
    if (P.blk_terminated) {
        fprintf(P.out, "dead_%d:\n", new_lbl_id());
        P.blk_terminated = 0;
    }
}

static void format_user_label(char *buf, size_t cap, long stateno) {
    if (stateno < 0)
        snprintf(buf, cap, "LE_%ld", -stateno);
    else
        snprintf(buf, cap, "L_%ld", stateno);
}

static void emit_open_label(const char *lbl) {
    if (!P.blk_terminated) {
        fprintf(P.out, "    jmp %s\n", lbl);
    }
    fprintf(P.out, "%s:\n", lbl);
    P.blk_terminated = 0;
}

static void emit_open_internal_lbl(int id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "bb_%d", id);
    emit_open_label(buf);
}

/* =========================================================================
 * Type Conversions & Boolean Coercion in PIR
 * ========================================================================= */

/* Format a cast instruction operand, appending `: <ty>` only when not already typed. */
static void emit_cast_operand(PirVal v, char *buf, size_t cap) {
    if (v.text[0] == '%' || v.text[0] == '@' ||
        strcmp(v.text, "null") == 0 ||
        strncmp(v.text, "f16:", 4) == 0 ||
        strncmp(v.text, "f32:", 4) == 0 ||
        strncmp(v.text, "f64:", 4) == 0) {
        snprintf(buf, cap, "%s", v.text);
    } else {
        snprintf(buf, cap, "%s: %s", v.text, v.ty);
    }
}

static PirVal emit_cast(PirVal v, const char *dst_ty) {
    PirVal r;
    char op_buf[192];
    if (strcmp(v.ty, dst_ty) == 0) return v;
    if (strcmp(dst_ty, "void") == 0) return make_val("", "void");
    ensure_block_open();
    emit_cast_operand(v, op_buf, sizeof(op_buf));

    /* ptr <-> int */
    if (strcmp(v.ty, "ptr") == 0 && pir_is_int_ty(dst_ty)) {
        r = new_tmp_val(dst_ty);
        if (strcmp(dst_ty, "i8") == 0 || strcmp(dst_ty, "i16") == 0) {
            PirVal ip = new_tmp_val("iptr");
            fprintf(P.out, "    %s = ptrtoint.iptr %s\n", ip.text, op_buf);
            fprintf(P.out, "    %s = icvt_s.%s %s\n", r.text, dst_ty, ip.text);
        } else {
            fprintf(P.out, "    %s = ptrtoint.%s %s\n", r.text, dst_ty, op_buf);
        }
        return r;
    }
    if (pir_is_int_ty(v.ty) && strcmp(dst_ty, "ptr") == 0) {
        if (strcmp(v.text, "0") == 0) return make_val("null", "ptr");
        r = new_tmp_val("ptr");
        if (strcmp(v.ty, "i8") == 0 || strcmp(v.ty, "i16") == 0) {
            PirVal ip = new_tmp_val("iptr");
            fprintf(P.out, "    %s = icvt_s.iptr %s\n", ip.text, op_buf);
            fprintf(P.out, "    %s = inttoptr.ptr %s\n", r.text, ip.text);
        } else {
            fprintf(P.out, "    %s = inttoptr.ptr %s\n", r.text, op_buf);
        }
        return r;
    }

    /* int <-> int */
    if (pir_is_int_ty(v.ty) && pir_is_int_ty(dst_ty)) {
        int sb = pir_int_bits(v.ty);
        int db = pir_int_bits(dst_ty);
        r = new_tmp_val(dst_ty);
        if (sb == 0 || db == 0) {
            /* Involves iptr: use portable icvt_s */
            fprintf(P.out, "    %s = icvt_s.%s %s\n", r.text, dst_ty, op_buf);
        } else if (db > sb) {
            fprintf(P.out, "    %s = sext.%s %s\n", r.text, dst_ty, op_buf);
        } else {
            fprintf(P.out, "    %s = trunc.%s %s\n", r.text, dst_ty, op_buf);
        }
        return r;
    }

    /* int -> fp */
    if (pir_is_int_ty(v.ty) && pir_is_fp_ty(dst_ty)) {
        r = new_tmp_val(dst_ty);
        fprintf(P.out, "    %s = sitofp.%s %s\n", r.text, dst_ty, op_buf);
        return r;
    }

    /* fp -> int */
    if (pir_is_fp_ty(v.ty) && pir_is_int_ty(dst_ty)) {
        r = new_tmp_val(dst_ty);
        fprintf(P.out, "    %s = fptosi.%s %s\n", r.text, dst_ty, op_buf);
        return r;
    }

    /* fp <-> fp */
    if (pir_is_fp_ty(v.ty) && pir_is_fp_ty(dst_ty)) {
        r = new_tmp_val(dst_ty);
        if (strcmp(dst_ty, "f64") == 0)
            fprintf(P.out, "    %s = fpext.f64 %s\n", r.text, op_buf);
        else
            fprintf(P.out, "    %s = fptrunc.f32 %s\n", r.text, op_buf);
        return r;
    }

    return v;
}

static PirVal emit_to_bool_i8(PirVal v) {
    PirVal r;
    ensure_block_open();
    if (strcmp(v.ty, "ptr") == 0) {
        r = new_tmp_val("i8");
        fprintf(P.out, "    %s = cmp_ne.ptr %s, null\n", r.text, v.text);
        return r;
    }
    if (pir_is_fp_ty(v.ty)) {
        r = new_tmp_val("i8");
        fprintf(P.out, "    %s = fcmp_une.%s %s, 0.0\n", r.text, v.ty, v.text);
        return r;
    }
    r = new_tmp_val("i8");
    fprintf(P.out, "    %s = cmp_ne.%s %s, 0\n", r.text, v.ty, v.text);
    return r;
}

static PirVal emit_bool_to_int(PirVal b, const char *dst_ty) {
    char op_buf[192];
    if (strcmp(dst_ty, "i8") == 0) return b;
    PirVal r = new_tmp_val(dst_ty);
    emit_cast_operand(b, op_buf, sizeof(op_buf));
    ensure_block_open();
    if (strcmp(dst_ty, "iptr") == 0)
        fprintf(P.out, "    %s = icvt_u.iptr %s\n", r.text, op_buf);
    else
        fprintf(P.out, "    %s = zext.%s %s\n", r.text, dst_ty, op_buf);
    return r;
}

/* =========================================================================
 * Forward declarations for expression emission
 * ========================================================================= */

static PirVal emit_rvalue(expptr e);
static PirVal emit_lvalue(expptr e, int *out_is_val_param);

/* Helper: load pointer from local descriptor */
static PirVal emit_local_addr(PirLocal *loc, int *out_is_val_param) {
    PirVal r;
    if (out_is_val_param) *out_is_val_param = 0;
    ensure_block_open();
    switch (loc->kind) {
        case LOC_PARAM_SCALAR:
        case LOC_PARAM_PROC:
            return make_val(loc->pir_ref, "ptr");
        case LOC_PARAM_ARRAY:
            r = new_tmp_val("ptr");
            fprintf(P.out, "    %s = load.ptr %s, align %d\n",
                    r.text, loc->pir_ref, pir_ptr_align());
            return r;
        case LOC_PARAM_VAL:
            if (out_is_val_param) *out_is_val_param = 1;
            return make_val(loc->pir_ref, loc->pir_ty);
        case LOC_ALLOCA_SCALAR:
        case LOC_ALLOCA_BYTES:
        case LOC_ALLOCA_STRUCT:
        case LOC_ASSIGNED_FMT:
            return make_val(loc->pir_ref, "ptr");
        case LOC_STATIC_GLOBAL:
        case LOC_ASSIGNED_FMT_STATIC:
            r = new_tmp_val("ptr");
            fprintf(P.out, "    %s = addr %s\n", r.text, loc->pir_ref);
            return r;
    }
    return make_val("null", "ptr");
}

static PirVal emit_ptr_offset_const(PirVal base, long off) {
    PirVal r;
    if (off == 0) return base;
    ensure_block_open();
    r = new_tmp_val("ptr");
    fprintf(P.out, "    %s = ptr_add.iptr %s, %ld\n", r.text, base.text, off);
    return r;
}

static PirVal emit_iptr_expr(expptr e) {
    if (!e) return make_val("0", "iptr");
    if (ISICON(e)) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", const_int_val(&e->constblock));
        return make_val(buf, "iptr");
    }
    if (e->tag == TEXPR) {
        unsigned int op = e->exprblock.opcode;
        if (op == OPPLUS || op == OPMINUS || op == OPSTAR || op == OPLSHIFT) {
            PirVal lv = emit_iptr_expr(e->exprblock.leftp);
            PirVal rv = emit_iptr_expr(e->exprblock.rightp);
            PirVal r = new_tmp_val("iptr");
            const char *mnem = (op == OPPLUS) ? "add"
                             : (op == OPMINUS) ? "sub"
                             : (op == OPSTAR) ? "mul" : "shl";
            const char *ovf_flag = (op == OPLSHIFT) ? "" : " [unsafe_s]";
            ensure_block_open();
            fprintf(P.out, "    %s = %s.iptr %s, %s%s\n", r.text, mnem, lv.text, rv.text, ovf_flag);
            return r;
        }
    }
    return emit_cast(emit_rvalue(e), "iptr");
}

static int ptr_term_rank(expptr e) {
    if (!e) return 2;
    if (ISICON(e)) return 2;
    if (e->tag == TEXPR) {
        unsigned int op = e->exprblock.opcode;
        if (op == OPSTAR || op == OPLSHIFT) return 0;
    }
    return 1;
}

static PirVal emit_ptr_offset_scaled(PirVal base, expptr e, long scale) {
    PirVal offv, r;
    if (!e || scale == 0) return base;
    if (ISICON(e)) {
        long long c = const_int_val(&e->constblock);
        if (c >= -1073741824LL && c <= 1073741824LL) {
            return emit_ptr_offset_const(base, (long)c * scale);
        }
    }
    if (e->tag == TEXPR) {
        unsigned int op = e->exprblock.opcode;
        expptr lp = e->exprblock.leftp;
        expptr rp = e->exprblock.rightp;
        if (op == OPLSHIFT && rp && ISICON(rp)) {
            long long sh = const_int_val(&rp->constblock);
            if (sh >= 0 && sh <= 6 && scale <= 65536L && scale >= -65536L) {
                return emit_ptr_offset_scaled(base, lp, scale << (int)sh);
            }
        }
        if (op == OPSTAR && lp && rp) {
            if (ISICON(rp)) {
                long long k = const_int_val(&rp->constblock);
                if (k >= -4096LL && k <= 4096LL && scale <= 65536L && scale >= -65536L) {
                    return emit_ptr_offset_scaled(base, lp, scale * (long)k);
                }
            } else if (ISICON(lp)) {
                long long k = const_int_val(&lp->constblock);
                if (k >= -4096LL && k <= 4096LL && scale <= 65536L && scale >= -65536L) {
                    return emit_ptr_offset_scaled(base, rp, scale * (long)k);
                }
            }
        }
        if (op == OPPLUS && lp && rp) {
            if (ptr_term_rank(rp) < ptr_term_rank(lp)) {
                base = emit_ptr_offset_scaled(base, rp, scale);
                return emit_ptr_offset_scaled(base, lp, scale);
            } else {
                base = emit_ptr_offset_scaled(base, lp, scale);
                return emit_ptr_offset_scaled(base, rp, scale);
            }
        }
        if (op == OPMINUS && lp && rp && ISICON(rp)) {
            long long k = const_int_val(&rp->constblock);
            if (k >= -1073741824LL && k <= 1073741824LL) {
                base = emit_ptr_offset_scaled(base, lp, scale);
                return emit_ptr_offset_const(base, -(long)k * scale);
            }
        }
    }
    offv = emit_iptr_expr(e);
    if (scale != 1) {
        PirVal scaled = new_tmp_val("iptr");
        ensure_block_open();
        if (scale > 0 && (scale & (scale - 1)) == 0) {
            int sh = 0;
            long tmp = scale;
            while (tmp > 1) { tmp >>= 1; sh++; }
            fprintf(P.out, "    %s = shl.iptr %s, %d\n", scaled.text, offv.text, sh);
        } else {
            fprintf(P.out, "    %s = mul.iptr %s, %ld [unsafe_s]\n", scaled.text, offv.text, scale);
        }
        offv = scaled;
    }
    ensure_block_open();
    r = new_tmp_val("ptr");
    fprintf(P.out, "    %s = ptr_add.iptr %s, %s\n", r.text, base.text, offv.text);
    return r;
}

static PirVal emit_ptr_offset_expr(PirVal base, expptr off_expr) {
    if (!off_expr) return base;
    return emit_ptr_offset_scaled(base, off_expr, 1);
}

static PirVal emit_proc_sym_addr(const char *sym_name, int ftype) {
    PirVal r;
    int arity = !forcedouble ? real_builtin_wrapper_arity(sym_name) : 0;
    const char *target = arity > 0 ? ensure_real_builtin_thunk(sym_name, arity) : sym_name;
    if (arity == 0)
        ensure_extern_proc_sym(sym_name, ftype);
    ensure_block_open();
    r = new_tmp_val("ptr");
    fprintf(P.out, "    %s = addr @%s\n", r.text, target);
    return r;
}

static PirVal emit_name_addr(Namep np, int *out_is_val_param) {
    PirLocal *loc;
    PirVal r;
    if (out_is_val_param) *out_is_val_param = 0;

    if (!np) return make_val("null", "ptr");

    /* Current function's return variable */
    if (np->vprocclass == PTHISPROC && np->vtype != TYSUBR) {
        if (P.is_multitype || ONEOF(P.ret_ftype, MSKCOMPLEX | MSKCHAR)) {
            return make_val("%ret_val", "ptr");
        }
        loc = find_local_by_name("ret_val");
        if (loc) return emit_local_addr(loc, out_is_val_param);
        return make_val("%v_ret_val", "ptr");
    }

    /* External or dummy procedure */
    if (np->vclass == CLPROC) {
        if (np->vstg == STGARG) {
            loc = find_local_by_np(np);
            if (loc) return emit_local_addr(loc, out_is_val_param);
        }
        if (np->vstg == STGEXT) {
            Extsym *es = &extsymtab[np->vardesc.varno];
            return emit_proc_sym_addr(es->cextname, np->vtype);
        }
        if (np->vstg == STGINTR) {
            return emit_proc_sym_addr(np->cvarname, np->vtype);
        }
    }

    if (np->vstg == STGCOMMON) {
        Extsym *comm = &extsymtab[np->vardesc.varno];
        ensure_block_open();
        r = new_tmp_val("ptr");
        fprintf(P.out, "    %s = addr @%s\n", r.text, comm->cextname);
        if (np->voffset != 0)
            r = emit_ptr_offset_const(r, (long)np->voffset);
        return r;
    }

    if (np->vstg == STGEQUIV) {
        char esym[64];
        snprintf(esym, sizeof(esym), "__f77_p%d_eqv_%d", pir_proc_seq, np->vardesc.varno);
        ensure_block_open();
        r = new_tmp_val("ptr");
        fprintf(P.out, "    %s = addr @%s\n", r.text, esym);
        if (np->voffset != 0)
            r = emit_ptr_offset_const(r, (long)np->voffset);
        return r;
    }

    loc = find_local_by_np(np);
    if (loc) return emit_local_addr(loc, out_is_val_param);

    /* Fallback: check if this is an implicit external proc */
    if (np->vstg == STGEXT) {
        Extsym *es = &extsymtab[np->vardesc.varno];
        return emit_proc_sym_addr(es->cextname, np->vtype);
    }

    errstr("pir_emit: unresolved variable '%s'", np->fvarname ? np->fvarname : "?");
    return make_val("null", "ptr");
}

static PirVal emit_ident_addr(const char *raw_id, int vtype, int vstg, int *out_is_val_param) {
    const char *s = raw_id;
    const char *arrow, *dot;
    PirLocal *loc;
    PirVal base, r;

    if (out_is_val_param) *out_is_val_param = 0;
    if (!s) return make_val("null", "ptr");

    /* Leading space marks retslot in f2c */
    if (*s == ' ') {
        if (P.is_multitype) {
            return make_val("%ret_val", "ptr");
        }
        s++;
    }

    /* f2c I/O sizeof expression: "(ftnlen)sizeof(integer)" etc. */
    if (strncmp(s, "(ftnlen)sizeof(", 15) == 0) {
        const char *tn = s + 15;
        long sz = 4;
        char buf[32];
        if (strncmp(tn, "integer1)", 9) == 0 || strncmp(tn, "logical1)", 9) == 0 ||
            strncmp(tn, "char)", 5) == 0)
            sz = 1;
        else if (strncmp(tn, "shortint)", 9) == 0 || strncmp(tn, "shortlogical)", 13) == 0)
            sz = 2;
        else if (strncmp(tn, "integer)", 8) == 0)
            sz = uselonglong ? 8 : 4;
        else if (strncmp(tn, "logical)", 8) == 0)
            sz = (tylog == TYLOGICAL2) ? 2 : (uselonglong ? 8 : 4);
        else if (strncmp(tn, "longint)", 8) == 0 || strncmp(tn, "doublereal)", 11) == 0 ||
                 strncmp(tn, "complex)", 8) == 0)
            sz = 8;
        else if (strncmp(tn, "real)", 5) == 0)
            sz = 4;
        else if (strncmp(tn, "doublecomplex)", 14) == 0)
            sz = 16;
        if (out_is_val_param) *out_is_val_param = 1;
        snprintf(buf, sizeof(buf), "%ld", sz);
        return make_val(buf, pir_ftnlen_ty());
    }

    /* Multitype field access: "(*ret_val).i" or "ret_val->i" etc. */
    if (strncmp(s, "(*ret_val).", 11) == 0 || (arrow = strstr(s, "->")) != NULL) {
        /* All union Multitype fields start at byte offset 0 of %ret_val */
        (void)arrow;
        return make_val("%ret_val", "ptr");
    }

    /* Dynamic I/O struct field access: "io_1.ciunit" etc. */
    if ((dot = strchr(s, '.')) != NULL) {
        char bname[64];
        size_t blen = (size_t)(dot - s);
        const char *fld = dot + 1;
        int fidx;
        if (blen >= sizeof(bname)) blen = sizeof(bname) - 1;
        memcpy(bname, s, blen);
        bname[blen] = '\0';
        loc = find_local_by_name(bname);
        if (loc && loc->struct_ty[0]) {
            base = emit_local_addr(loc, NULL);
            fidx = find_io_field_idx(loc->struct_ty, fld, NULL);
            if (fidx >= 0) {
                ensure_block_open();
                r = new_tmp_val("ptr");
                fprintf(P.out, "    %s = field_ptr @%s, %s, %d\n",
                        r.text, loc->struct_ty, base.text, fidx);
                return r;
            }
        }
    }

    /* Format string label reference: "fmt_<stateno>" */
    if (strncmp(s, "fmt_", 4) == 0) {
        char fsym[80];
        pir_format_proc_sym(fsym, sizeof(fsym), s);
        ensure_block_open();
        r = new_tmp_val("ptr");
        fprintf(P.out, "    %s = addr @%s\n", r.text, fsym);
        return r;
    }

    /* Look up in per-procedure locals (covers new_vars, ret_val, STGLENG, io_N) */
    loc = find_local_by_name(s);
    if (loc) return emit_local_addr(loc, out_is_val_param);

    /* ret_val / r_v / ret_val_len */
    if (strcmp(s, "ret_val") == 0 || strcmp(s, "r_v") == 0) {
        if (P.is_multitype || ONEOF(P.ret_ftype, MSKCOMPLEX | MSKCHAR))
            return make_val("%ret_val", "ptr");
    }
    if (strcmp(s, "ret_val_len") == 0) {
        if (out_is_val_param) *out_is_val_param = 1;
        return make_val("%ret_val_len", pir_ftnlen_ty());
    }

    (void)vtype;
    (void)vstg;
    errstr("pir_emit: unresolved ident '%s'", s);
    return make_val("null", "ptr");
}

static PirVal emit_addrblock_addr(Addrp ap, int *out_is_val_param) {
    PirVal base;
    int is_common_or_equiv = 0;

    if (out_is_val_param) *out_is_val_param = 0;
    if (!ap) return make_val("null", "ptr");

    /* Determine base address */
    switch (ap->uname_tag) {
        case UNAM_NAME: {
            Namep np = ap->user.name;
            if (ONEOF(ap->vstg, M(STGCOMMON) | M(STGEQUIV)) && np) {
                /* Base of COMMON or EQUIV block directly (memoffset includes voffset!) */
                is_common_or_equiv = 1;
                ensure_block_open();
                base = new_tmp_val("ptr");
                if (ap->vstg == STGCOMMON) {
                    Extsym *comm = &extsymtab[np->vardesc.varno];
                    fprintf(P.out, "    %s = addr @%s\n", base.text, comm->cextname);
                } else {
                    char esym[64];
                    snprintf(esym, sizeof(esym), "__f77_p%d_eqv_%d", pir_proc_seq, np->vardesc.varno);
                    fprintf(P.out, "    %s = addr @%s\n", base.text, esym);
                }
                if (ap->memoffset) {
                    if (ap->skip_offset)
                        base = emit_ptr_offset_const(base, (long)np->voffset);
                    base = emit_ptr_offset_expr(base, ap->memoffset);
                } else {
                    base = emit_ptr_offset_const(base, (long)np->voffset);
                }
            } else {
                base = emit_name_addr(np, out_is_val_param);
            }
            break;
        }
        case UNAM_IDENT: {
            PirLocal *floc = find_assigned_fmt_addr(ap);
            if (floc)
                base = emit_local_addr(floc, out_is_val_param);
            else
                base = emit_ident_addr(ap->user.ident, ap->vtype, ap->vstg, out_is_val_param);
            break;
        }
        case UNAM_CHARP: {
            PirLocal *floc = find_assigned_fmt_addr(ap);
            if (floc)
                base = emit_local_addr(floc, out_is_val_param);
            else
                base = emit_ident_addr(ap->user.Charp, ap->vtype, ap->vstg, out_is_val_param);
            break;
        }
        case UNAM_EXTERN: {
            Extsym *es = &extsymtab[ap->memno];
            if (es->extstg != STGCOMMON) {
                base = emit_proc_sym_addr(es->cextname, ap->vtype);
            } else {
                ensure_block_open();
                base = new_tmp_val("ptr");
                fprintf(P.out, "    %s = addr @%s\n", base.text, es->cextname);
            }
            break;
        }
        case UNAM_CONST: {
            if ((ap->vstg == STGMEMNO || ap->vstg == STGCONST) && ap->memno != BAD_MEMNO) {
                struct Literal *litp, *lastlit = litpool + nliterals;
                for (litp = litpool; litp < lastlit; ++litp) {
                    if (litp->litnum == ap->memno) break;
                }
                if (litp < lastlit) {
                    litp->lituse++;
                    ensure_block_open();
                    base = new_tmp_val("ptr");
                    fprintf(P.out, "    %s = addr @%s\n", base.text, lit_name(litp));
                    break;
                }
            }
            if (ap->vtype == TYCHAR) {
                const char *sym = emit_rodata_str(
                    ap->user.Const.ccp,
                    ap->vleng && ISICON(ap->vleng) ? (long)const_int_val(&ap->vleng->constblock) : 0,
                    ap->user.Const.ccp1.blanks, 1);
                ensure_block_open();
                base = new_tmp_val("ptr");
                fprintf(P.out, "    %s = addr @%s\n", base.text, sym);
            } else {
                base = make_val("null", "ptr");
            }
            break;
        }
        default:
            base = make_val("null", "ptr");
            break;
    }

    if (out_is_val_param && *out_is_val_param)
        return base;

    /* Apply memoffset for non-COMMON/non-EQUIV */
    if (!is_common_or_equiv && ap->memoffset) {
        if (!ISICON(ap->memoffset) || const_int_val(&ap->memoffset->constblock) != 0) {
            if (ap->vtype == TYADDR) {
                /* f2c scales TYADDR offsets by SZADDR (4); use portable elem_ptr ptr */
                long elem_idx = 0;
                PirVal r = new_tmp_val("ptr");
                ensure_block_open();
                if (ISICON(ap->memoffset)) {
                    elem_idx = (long)(const_int_val(&ap->memoffset->constblock) / typesize[TYADDR]);
                    fprintf(P.out, "    %s = elem_ptr ptr, %s, %ld\n", r.text, base.text, elem_idx);
                } else {
                    PirVal offv = emit_iptr_expr(ap->memoffset);
                    PirVal idxv = new_tmp_val("iptr");
                    fprintf(P.out, "    %s = div_s.iptr %s, %d\n", idxv.text, offv.text, typesize[TYADDR]);
                    fprintf(P.out, "    %s = elem_ptr ptr, %s, %s\n", r.text, base.text, idxv.text);
                }
                base = r;
            } else {
                base = emit_ptr_offset_expr(base, ap->memoffset);
            }
        }
    }

    /* Complex field offset ("r" = 0, "i" = typesize[vtype]) */
    if (ap->Field && ap->Field[0] == 'i') {
        base = emit_ptr_offset_const(base, typesize[(int)ap->vtype]);
    }

    return base;
}

static PirVal emit_lvalue(expptr e, int *out_is_val_param) {
    if (out_is_val_param) *out_is_val_param = 0;
    if (!e) return make_val("null", "ptr");

    switch (e->tag) {
        case TNAME:
            return emit_name_addr((Namep)e, out_is_val_param);
        case TADDR:
            return emit_addrblock_addr(&e->addrblock, out_is_val_param);
        case TEXPR:
            if (e->exprblock.opcode == OPWHATSIN || e->exprblock.opcode == OPIDENTITY ||
                (e->exprblock.opcode == OPCONV && e->exprblock.vtype == TYCHAR &&
                 e->exprblock.leftp && e->exprblock.leftp->headblock.vtype == TYCHAR))
                return emit_lvalue(e->exprblock.leftp, out_is_val_param);
            if (e->exprblock.opcode == OPCOMMA) {
                (void)emit_rvalue(e->exprblock.leftp);
                return emit_lvalue(e->exprblock.rightp, out_is_val_param);
            }
            if (e->exprblock.opcode == OPADDR || e->exprblock.opcode == OPCHARCAST)
                return emit_lvalue(e->exprblock.leftp, out_is_val_param);
            return emit_rvalue(e);
        case TCONST:
            if (e->constblock.vtype == TYCHAR) {
                const char *sym = emit_rodata_str(
                    e->constblock.Const.ccp,
                    e->constblock.vleng && ISICON(e->constblock.vleng)
                        ? (long)const_int_val(&e->constblock.vleng->constblock) : 0,
                    e->constblock.Const.ccp1.blanks, 1);
                PirVal r = new_tmp_val("ptr");
                ensure_block_open();
                fprintf(P.out, "    %s = addr @%s\n", r.text, sym);
                return r;
            }
            return make_val("null", "ptr");
        default:
            return make_val("null", "ptr");
    }
}

/* =========================================================================
 * Constant Expression Emission
 * ========================================================================= */

static PirVal emit_const(Constp cp) {
    char buf[64];
    int t = cp->vtype;
    switch (t) {
        case TYINT1:
        case TYLOGICAL1:
            snprintf(buf, sizeof(buf), "%ld", (long)(int8_t)cp->Const.ci);
            return make_val(buf, "i8");
        case TYSHORT:
        case TYLOGICAL2:
            snprintf(buf, sizeof(buf), "%ld", (long)(int16_t)cp->Const.ci);
            return make_val(buf, "i16");
        case TYLONG:
            if (uselonglong) {
                snprintf(buf, sizeof(buf), "%lld", (long long)cp->Const.ci);
                return make_val(buf, "i64");
            }
            snprintf(buf, sizeof(buf), "%ld", (long)(int32_t)cp->Const.ci);
            return make_val(buf, "i32");
        case TYLOGICAL:
            if (tylog == TYLOGICAL2) {
                snprintf(buf, sizeof(buf), "%ld", (long)(int16_t)cp->Const.ci);
                return make_val(buf, "i16");
            }
            if (uselonglong) {
                snprintf(buf, sizeof(buf), "%lld", (long long)cp->Const.ci);
                return make_val(buf, "i64");
            }
            snprintf(buf, sizeof(buf), "%ld", (long)(int32_t)cp->Const.ci);
            return make_val(buf, "i32");
#ifdef TYQUAD
        case TYQUAD:
            snprintf(buf, sizeof(buf), "%lld", (long long)cp->Const.cq);
            return make_val(buf, "i64");
#endif
        case TYREAL:
            format_float_lit(buf, sizeof(buf), TYREAL, cp->vstg ? cp->Const.cds[0] : NULL, cp->Const.cd[0]);
            return make_val(buf, "f32");
        case TYDREAL:
            format_float_lit(buf, sizeof(buf), TYDREAL, cp->vstg ? cp->Const.cds[0] : NULL, cp->Const.cd[0]);
            return make_val(buf, "f64");
        case TYCHAR: {
            const char *sym = emit_rodata_str(
                cp->Const.ccp,
                cp->vleng && ISICON(cp->vleng) ? (long)const_int_val(&cp->vleng->constblock) : 0,
                cp->Const.ccp1.blanks, 1);
            PirVal r = new_tmp_val("ptr");
            ensure_block_open();
            fprintf(P.out, "    %s = addr @%s\n", r.text, sym);
            return r;
        }
        case TYADDR:
            if (cp->Const.ci == 0) return make_val("null", "ptr");
            snprintf(buf, sizeof(buf), "%ld", (long)cp->Const.ci);
            return emit_cast(make_val(buf, "iptr"), "ptr");
        default:
            return make_val("0", "i32");
    }
}

/* =========================================================================
 * Call Emission (Direct, Indirect, Intrinsics, Fortran By-Ref & C By-Val)
 * ========================================================================= */

typedef struct CallArgBuf {
    PirVal *vals;
    expptr *exprs;
    int len;
    int cap;
} CallArgBuf;

static void callarg_push(CallArgBuf *buf, PirVal val, const char *ty_override, expptr expr) {
    if (buf->len == buf->cap) {
        int nc = buf->cap ? buf->cap * 2 : 16;
        PirVal *nv = (PirVal *)realloc(buf->vals, (size_t)nc * sizeof(PirVal));
        expptr *ne = (expptr *)realloc(buf->exprs, (size_t)nc * sizeof(expptr));
        if (!nv || !ne) Fatal("pir: out of memory");
        buf->vals = nv;
        buf->exprs = ne;
        buf->cap = nc;
    }
    if (ty_override)
        snprintf(val.ty, sizeof(val.ty), "%s", ty_override);
    buf->vals[buf->len] = val;
    buf->exprs[buf->len] = expr;
    buf->len++;
}

static void callarg_free(CallArgBuf *buf) {
    free(buf->vals);
    free(buf->exprs);
    buf->vals = NULL;
    buf->exprs = NULL;
    buf->len = buf->cap = 0;
}

static int is_callee_builtin(expptr name) {
    chainp cp;
    if (name->tag == TADDR && name->addrblock.uname_tag == UNAM_EXTERN) {
        long mno = name->addrblock.memno;
        for (cp = used_builtins; cp; cp = cp->nextp) {
            Addrp b = (Addrp)cp->datap;
            if (b && b->memno == mno) return 1;
        }
    }
    return 0;
}

static PirVal emit_call_expr(Exprp e) {
    int byvalue = (e->opcode == OPCCALL);
    int ftype = e->vtype;
    expptr name = e->leftp;
    expptr args_node = e->rightp;
    chainp arglist = args_node ? args_node->listblock.listp : NULL;
    chainp cp;

    CallArgBuf args = {NULL, NULL, 0, 0};

    int is_direct = 0;
    const char *direct_name = NULL;
    PirVal fn_ptr = make_val("null", "ptr");
    int builtin = byvalue || is_callee_builtin(name);
    int use_f32_sqrt = 0;
    const char *f32_libm_name = NULL;
    int promote_libm_f64 = 0;

    /* Unwrap OPWHATSIN on callee */
    expptr callee = name;
    if (callee->tag == TEXPR && callee->exprblock.opcode == OPWHATSIN)
        callee = callee->exprblock.leftp;

    if (callee->tag == TADDR && callee->addrblock.uname_tag == UNAM_EXTERN) {
        is_direct = 1;
        direct_name = extsymtab[callee->addrblock.memno].cextname;
    } else if (callee->tag == TNAME && callee->nameblock.vclass == CLPROC &&
               callee->nameblock.vstg == STGEXT) {
        is_direct = 1;
        direct_name = extsymtab[callee->nameblock.vardesc.varno].cextname;
    } else if (callee->tag == TNAME && callee->nameblock.vclass == CLPROC &&
               callee->nameblock.vstg == STGINTR) {
        is_direct = 1;
        direct_name = callee->nameblock.cvarname;
    } else {
        /* Indirect call via dummy procedure parameter */
        is_direct = 0;
        fn_ptr = emit_lvalue(callee, NULL);
    }

    if (is_direct && byvalue) {
        if (ftype == TYREAL && strcmp(direct_name, "sqrt") == 0)
            use_f32_sqrt = 1;
        else if (ftype == TYREAL)
            f32_libm_name = libm_f32_name(direct_name);
        promote_libm_f64 = (!use_f32_sqrt && !f32_libm_name &&
                            is_libm_double_arg_fn(direct_name));
    }

    /* Hidden return-value buffer for CHARACTER and COMPLEX functions */
    if (ftype == TYCHAR || ISCOMPLEX(ftype)) {
        if (arglist) {
            expptr rv = (expptr)arglist->datap;
            arglist = arglist->nextp;
            callarg_push(&args, emit_lvalue(rv, NULL), "ptr", rv);
        }
    }

    /* Evaluate call arguments */
    for (cp = arglist; cp; cp = cp->nextp) {
        expptr q = (expptr)cp->datap;
        if (!q) continue;

        /* I/O block */
        if (q->tag == TADDR && q->addrblock.vtype > TYERROR) {
            callarg_push(&args, emit_lvalue(q, NULL), "ptr", q);
            continue;
        }

        /* Skip intermediate OPWHATSIN */
        if (q->tag == TEXPR && q->exprblock.opcode == OPWHATSIN)
            q = q->exprblock.leftp;

        /* Procedure passed as argument */
        if (q->headblock.vclass == CLPROC &&
            !(q->tag == TNAME && q->nameblock.vprocclass == PTHISPROC)) {
            callarg_push(&args, emit_lvalue(q, NULL), "ptr", q);
            continue;
        }

        if ((q->tag == TADDR || q->tag == TNAME) &&
            (byvalue || q->headblock.vstg != STGREG)) {
            if (q->headblock.vtype == TYCHAR) {
                callarg_push(&args, emit_lvalue(q, NULL), "ptr", q);
            } else if (byvalue) {
                if (ISCOMPLEX(q->headblock.vtype)) {
                    callarg_push(&args, emit_lvalue(q, NULL), "ptr", q);
                } else {
                    PirVal av = emit_rvalue(q);
                    if (q->headblock.vtype == TYREAL && promote_libm_f64)
                        av = emit_cast(av, "f64");
                    callarg_push(&args, av, NULL, q);
                }
            } else {
                /* Fortran pass-by-reference, except STGLENG (character length) */
                int is_val_p = 0;
                PirVal lv = emit_lvalue(q, &is_val_p);
                if (is_val_p || q->headblock.vstg == STGLENG) {
                    lv = emit_cast(lv, pir_ftnlen_ty());
                    callarg_push(&args, lv, NULL, q);
                } else {
                    callarg_push(&args, lv, "ptr", q);
                }
            }
        } else if (q->tag == TCONST) {
            if (q->constblock.vtype == TYCHAR) {
                callarg_push(&args, emit_const(&q->constblock), "ptr", q);
            } else if (!byvalue && q->constblock.vtype == TYLONG) {
                /* String length constant (ftnlen) */
                PirVal cv = emit_cast(emit_const(&q->constblock), pir_ftnlen_ty());
                callarg_push(&args, cv, NULL, q);
            } else {
                PirVal cv = emit_const(&q->constblock);
                if (byvalue && q->constblock.vtype == TYREAL && promote_libm_f64)
                    cv = emit_cast(cv, "f64");
                callarg_push(&args, cv, NULL, q);
            }
        } else {
            /* Computed expression (OPCOMMA_ARG -> ptr, OPADDR -> ptr, OPCHARCAST -> ptr,
               ftnlen arithmetic -> i32, byvalue math arg -> f64/i32, etc.) */
            PirVal ev = emit_rvalue(q);
            if (!byvalue && pir_is_int_ty(ev.ty) && strcmp(ev.ty, pir_ftnlen_ty()) != 0)
                ev = emit_cast(ev, pir_ftnlen_ty());
            else if (byvalue && q->headblock.vtype == TYREAL && promote_libm_f64)
                ev = emit_cast(ev, "f64");
            callarg_push(&args, ev, NULL, q);
        }
    }

    /* Fast path: emit PIR native fsqrt.f32 / fsqrt.f64 directly for sqrt(x)! */
    if (is_direct && byvalue && args.len == 1 && strcmp(direct_name, "sqrt") == 0) {
        if (use_f32_sqrt) {
            PirVal x = emit_cast(args.vals[0], "f32");
            PirVal r = new_tmp_val("f32");
            callarg_free(&args);
            ensure_block_open();
            fprintf(P.out, "    %s = fsqrt.f32 %s\n", r.text, x.text);
            return r;
        }
        PirVal x = emit_cast(args.vals[0], "f64");
        PirVal r = new_tmp_val("f64");
        callarg_free(&args);
        ensure_block_open();
        fprintf(P.out, "    %s = fsqrt.f64 %s\n", r.text, x.text);
        if (ftype == TYREAL && !forcedouble) return emit_cast(r, "f32");
        return r;
    }

    /* Fast path: inline d_imag / r_imag directly (strictly IEEE-754 exact load of .i field) */
    if (is_direct && args.len == 1 && strcmp(args.vals[0].ty, "ptr") == 0 &&
        (strcmp(direct_name, "d_imag") == 0 || strcmp(direct_name, "r_imag") == 0)) {
        int is_d = (direct_name[0] == 'd');
        const char *fty = is_d ? "f64" : "f32";
        int off = is_d ? 8 : 4;
        int al = pir_mem_align(args.exprs[0], fty);
        PirVal ip = emit_ptr_offset_const(args.vals[0], off);
        PirVal r = new_tmp_val(fty);
        callarg_free(&args);
        ensure_block_open();
        fprintf(P.out, "    %s = load.%s %s, align %d\n", r.text, fty, ip.text, al);
        if (!is_d && forcedouble) return emit_cast(r, "f64");
        return r;
    }

    /* Fast path: inline d_cnjg / r_cnjg directly (strictly IEEE-754 exact: load both, negate .i, store) */
    if (is_direct && args.len == 2 &&
        strcmp(args.vals[0].ty, "ptr") == 0 && strcmp(args.vals[1].ty, "ptr") == 0 &&
        (strcmp(direct_name, "d_cnjg") == 0 || strcmp(direct_name, "r_cnjg") == 0)) {
        int is_d = (direct_name[0] == 'd');
        const char *fty = is_d ? "f64" : "f32";
        int off = is_d ? 8 : 4;
        int al_dst = pir_mem_align(args.exprs[0], fty);
        int al_src = pir_mem_align(args.exprs[1], fty);
        PirVal dst_p = args.vals[0];
        PirVal src_p = args.vals[1];
        PirVal src_im_p = emit_ptr_offset_const(src_p, off);
        PirVal dst_im_p = emit_ptr_offset_const(dst_p, off);
        PirVal re = new_tmp_val(fty);
        PirVal im = new_tmp_val(fty);
        PirVal nim = new_tmp_val(fty);
        callarg_free(&args);
        ensure_block_open();
        fprintf(P.out, "    %s = load.%s %s, align %d\n", re.text, fty, src_p.text, al_src);
        fprintf(P.out, "    %s = load.%s %s, align %d\n", im.text, fty, src_im_p.text, al_src);
        fprintf(P.out, "    %s = fneg.%s %s\n", nim.text, fty, im.text);
        fprintf(P.out, "    store.%s %s, %s, align %d\n", fty, re.text, dst_p.text, al_dst);
        fprintf(P.out, "    store.%s %s, %s, align %d\n", fty, nim.text, dst_im_p.text, al_dst);
        return make_val("", "void");
    }

    /* Emit direct or indirect call */
    {
        const char *ret_ty = pir_ret_ty(ftype, builtin);
        int is_s_rnge = (is_direct && strcmp(direct_name, "s_rnge") == 0);
        const char **arg_tys = NULL;
        int i;
        PirVal res = make_val("", ret_ty);

        if (f32_libm_name) {
            direct_name = f32_libm_name;
            ret_ty = "f32";
            for (i = 0; i < args.len; i++)
                args.vals[i] = emit_cast(args.vals[i], "f32");
        }

        if (args.len > 0) {
            arg_tys = (const char **)malloc((size_t)args.len * sizeof(const char *));
            if (!arg_tys) Fatal("pir: out of memory");
            for (i = 0; i < args.len; i++)
                arg_tys[i] = args.vals[i].ty;
        }

        /* Special cases: standard libf2c I/O & string & complex helpers */
        if (is_s_rnge)
            ret_ty = "i32";
        if (is_direct && strcmp(direct_name, "s_stop") == 0)
            ret_ty = "void";
        if (is_direct && (strcmp(direct_name, "s_copy") == 0 ||
                          strcmp(direct_name, "s_cat") == 0 ||
                          strcmp(direct_name, "c_div") == 0 ||
                          strcmp(direct_name, "z_div") == 0 ||
                          strcmp(direct_name, "pow_ci") == 0 ||
                          strcmp(direct_name, "pow_zi") == 0 ||
                          strcmp(direct_name, "pow_zz") == 0 ||
                          strcmp(direct_name, "c_sqrt") == 0 ||
                          strcmp(direct_name, "z_sqrt") == 0 ||
                          strcmp(direct_name, "c_exp") == 0 ||
                          strcmp(direct_name, "z_exp") == 0 ||
                          strcmp(direct_name, "c_log") == 0 ||
                          strcmp(direct_name, "z_log") == 0 ||
                          strcmp(direct_name, "c_sin") == 0 ||
                          strcmp(direct_name, "z_sin") == 0 ||
                          strcmp(direct_name, "c_cos") == 0 ||
                          strcmp(direct_name, "z_cos") == 0 ||
                          strcmp(direct_name, "r_cnjg") == 0 ||
                          strcmp(direct_name, "d_cnjg") == 0))
            ret_ty = "void";

        ensure_block_open();
        if (strcmp(ret_ty, "void") != 0) {
            res = new_tmp_val(ret_ty);
            fprintf(P.out, "    %s = ", res.text);
        } else {
            fprintf(P.out, "    ");
        }

        if (is_direct) {
            const char *sig_override = record_call_target(direct_name, ret_ty, args.len, arg_tys);
            if (sig_override)
                fprintf(P.out, "call @%s : @%s (", direct_name, sig_override);
            else
                fprintf(P.out, "call @%s (", direct_name);
        } else {
            const char *sig_name = intern_sig(ret_ty, args.len, arg_tys);
            fprintf(P.out, "call_indirect @%s, %s(", sig_name, fn_ptr.text);
        }

        for (i = 0; i < args.len; i++) {
            if (i) fprintf(P.out, ", ");
            fprintf(P.out, "%s", args.vals[i].text);
        }
        fprintf(P.out, ") [nounwind]\n");

        free(arg_tys);
        callarg_free(&args);

        if (is_s_rnge) {
            const char *want_ty = pir_ret_ty(ftype, builtin);
            if (strcmp(want_ty, "void") != 0 && strcmp(want_ty, res.ty) != 0)
                res = emit_cast(res, want_ty);
        }

        /* If expression result is TYREAL and callee returned f64, keep f64 if forcedouble,
           otherwise truncate to f32 so single-precision expressions do not promote to f64. */
        if (ftype == TYREAL && !forcedouble && strcmp(res.ty, "f64") == 0)
            res = emit_cast(res, "f32");
        return res;
    }
}

/* =========================================================================
 * General Expression Emission (Rvalue)
 * ========================================================================= */

static const char *common_arith_ty(const char *a, const char *b, int expr_ftype) {
    const char *et = pir_scalar_ty(expr_ftype);
    if (pir_is_fp_ty(a) || pir_is_fp_ty(b) || pir_is_fp_ty(et)) {
        if (strcmp(a, "f64") == 0 || strcmp(b, "f64") == 0 || strcmp(et, "f64") == 0)
            return "f64";
        return "f32";
    }
    if (strcmp(a, "iptr") == 0 || strcmp(b, "iptr") == 0) return "iptr";
    if (strcmp(a, "i64") == 0 || strcmp(b, "i64") == 0 || strcmp(et, "i64") == 0) return "i64";
    if (strcmp(a, "i32") == 0 || strcmp(b, "i32") == 0 || strcmp(et, "i32") == 0) return "i32";
    if (strcmp(a, "i16") == 0 || strcmp(b, "i16") == 0 || strcmp(et, "i16") == 0) return "i16";
    return "i8";
}

/* Guard shift against PIR's modulo-bit-width shift semantics when count >= bits. */
static PirVal emit_guarded_shift(PirVal lv, PirVal raw_rv, const char *ty, int is_right) {
    int bits = pir_int_bits(ty);
    PirVal sh_rv = emit_cast(raw_rv, ty);
    if (bits <= 0) {
        PirVal r = new_tmp_val(ty);
        ensure_block_open();
        fprintf(P.out, "    %s = %s.%s %s, %s\n", r.text, is_right ? "sar" : "shl", ty, lv.text, sh_rv.text);
        return r;
    }
    {
        int rbits = pir_int_bits(raw_rv.ty);
        const char *cmp_ty = (rbits > bits) ? raw_rv.ty : ty;
        PirVal cmp_rv = (rbits > bits) ? raw_rv : sh_rv;
        PirVal ok = new_tmp_val("i8");
        PirVal sh = new_tmp_val(ty);
        PirVal res = new_tmp_val(ty);
        ensure_block_open();
        fprintf(P.out, "    %s = cmp_lt_u.%s %s, %d\n", ok.text, cmp_ty, cmp_rv.text, bits);
        if (!is_right) {
            fprintf(P.out, "    %s = shl.%s %s, %s\n", sh.text, ty, lv.text, sh_rv.text);
            fprintf(P.out, "    %s = select.%s %s, %s, 0\n", res.text, ty, ok.text, sh.text);
        } else {
            PirVal sgn = new_tmp_val(ty);
            fprintf(P.out, "    %s = sar.%s %s, %s\n", sh.text, ty, lv.text, sh_rv.text);
            fprintf(P.out, "    %s = sar.%s %s, %d\n", sgn.text, ty, lv.text, bits - 1);
            fprintf(P.out, "    %s = select.%s %s, %s, %s\n", res.text, ty, ok.text, sh.text, sgn.text);
        }
        return res;
    }
}

/* Emit compound assignment or pre-inc/dec (including prolog pointer adjustments!) */
static PirVal emit_compound_assign(Exprp e) {
    unsigned int op = e->opcode;
    expptr lp = e->leftp;
    expptr rp = e->rightp;

    /* Special case: vax.c prolog array pointer adjustment: `a -= baseoffset` */
    if (op == OPMINUSEQ && lp->tag == TNAME) {
        Namep np = (Namep)lp;
        PirLocal *loc = find_local_by_np(np);
        if (loc && loc->kind == LOC_PARAM_ARRAY) {
            PirVal cur, off, bytes, negb, adj;
            long elem_sz = (np->vtype == TYCHAR) ? 1 : typesize[(int)np->vtype];
            int pal = pir_ptr_align();
            off = emit_cast(emit_rvalue(rp), "iptr");
            ensure_block_open();
            if (elem_sz != 1) {
                bytes = new_tmp_val("iptr");
                fprintf(P.out, "    %s = mul.iptr %s, %ld [unsafe_s]\n", bytes.text, off.text, elem_sz);
            } else {
                bytes = off;
            }
            negb = new_tmp_val("iptr");
            fprintf(P.out, "    %s = neg.iptr %s\n", negb.text, bytes.text);
            cur = new_tmp_val("ptr");
            fprintf(P.out, "    %s = load.ptr %s, align %d\n", cur.text, loc->pir_ref, pal);
            adj = new_tmp_val("ptr");
            /* No [inbounds] because Fortran 1-based adjusted pointer points before element 0 */
            fprintf(P.out, "    %s = ptr_add.iptr %s, %s\n", adj.text, cur.text, negb.text);
            fprintf(P.out, "    store.ptr %s, %s, align %d\n", adj.text, loc->pir_ref, pal);
            return adj;
        }
    }

    {
        PirVal lptr = emit_lvalue(lp, NULL);
        const char *lty = pir_scalar_ty(lp->headblock.vtype);
        int al = pir_mem_align(lp, lty);
        PirVal oldv = new_tmp_val(lty);
        PirVal raw_rv, rv, res;
        int is_fp = pir_is_fp_ty(lty);

        ensure_block_open();
        fprintf(P.out, "    %s = load.%s %s, align %d\n", oldv.text, lty, lptr.text, al);

        if (op == OPLSHIFTEQ || op == OPRSHIFTEQ) {
            raw_rv = emit_rvalue(rp);
            res = emit_guarded_shift(oldv, raw_rv, lty, op == OPRSHIFTEQ);
            ensure_block_open();
            fprintf(P.out, "    store.%s %s, %s, align %d\n", lty, res.text, lptr.text, al);
            return res;
        }

        if (op == OPPREINC || op == OPPREDEC) {
            rv = make_val(is_fp ? "1.0" : "1", lty);
        } else {
            rv = emit_cast(emit_rvalue(rp), lty);
        }

        res = new_tmp_val(lty);
        ensure_block_open();
        {
            const char *fp_flags = (is_fp && pir_fast_fp) ? " [fast]" : "";
            const char *do_int_flags = (!is_fp && (strcmp(lty, "i32") == 0 || strcmp(lty, "i64") == 0))
                                       ? " [unsafe_s]" : "";
            switch (op) {
                case OPPLUSEQ:
                case OPPREINC:
                    fprintf(P.out, "    %s = %s.%s %s, %s%s\n", res.text, is_fp ? "fadd" : "add", lty, oldv.text, rv.text,
                            is_fp ? fp_flags : do_int_flags);
                    break;
                case OPMINUSEQ:
                case OPPREDEC:
                    fprintf(P.out, "    %s = %s.%s %s, %s%s\n", res.text, is_fp ? "fsub" : "sub", lty, oldv.text, rv.text,
                            is_fp ? fp_flags : do_int_flags);
                    break;
                case OPSTAREQ:
                    fprintf(P.out, "    %s = %s.%s %s, %s%s\n", res.text, is_fp ? "fmul" : "mul", lty, oldv.text, rv.text,
                            is_fp ? fp_flags : do_int_flags);
                    break;
                case OPSLASHEQ:
                    fprintf(P.out, "    %s = %s.%s %s, %s%s\n", res.text, is_fp ? "fdiv" : "div_s", lty, oldv.text, rv.text, fp_flags);
                    break;
                case OPMODEQ:
                    fprintf(P.out, "    %s = rem_s.%s %s, %s\n", res.text, lty, oldv.text, rv.text);
                    break;
                case OPBITANDEQ:
                    fprintf(P.out, "    %s = and.%s %s, %s\n", res.text, lty, oldv.text, rv.text);
                    break;
                case OPBITXOREQ:
                    fprintf(P.out, "    %s = xor.%s %s, %s\n", res.text, lty, oldv.text, rv.text);
                    break;
                case OPBITOREQ:
                    fprintf(P.out, "    %s = or.%s %s, %s\n", res.text, lty, oldv.text, rv.text);
                    break;
                default:
                    return oldv;
            }
        }
        fprintf(P.out, "    store.%s %s, %s, align %d\n", lty, res.text, lptr.text, al);
        return res;
    }
}

static PirVal emit_rvalue(expptr e) {
    if (!e) return make_val("0", "i32");

    switch (e->tag) {
        case TCONST:
            return emit_const(&e->constblock);

        case TNAME: {
            Namep np = (Namep)e;
            int is_val_p = 0;
            PirVal addr = emit_name_addr(np, &is_val_p);
            if (is_val_p) return addr;
            if (np->vclass == CLPROC && np->vprocclass != PTHISPROC)
                return addr;
            if (np->vtype == TYCHAR || ISCOMPLEX(np->vtype))
                return addr;
            {
                const char *ty = pir_scalar_ty(np->vtype);
                PirVal r = new_tmp_val(ty);
                ensure_block_open();
                fprintf(P.out, "    %s = load.%s %s, align %d\n",
                        r.text, ty, addr.text, pir_mem_align(e, ty));
                return r;
            }
        }

        case TADDR: {
            Addrp ap = &e->addrblock;
            int is_val_p = 0;
            PirVal addr;
            if (ap->uname_tag == UNAM_CONST && ap->vstg == STGCONST &&
                !ISCOMPLEX(ap->vtype) && ap->vtype != TYCHAR) {
                struct Constblock tmp;
                memset(&tmp, 0, sizeof(tmp));
                tmp.tag = TCONST;
                tmp.vtype = ap->vtype;
                tmp.vclass = ap->vclass;
                tmp.vstg = ap->user.kludge.vstg1;
                tmp.vleng = ap->vleng;
                tmp.Const = ap->user.Const;
                return emit_const(&tmp);
            }
            addr = emit_addrblock_addr(ap, &is_val_p);
            if (is_val_p) return addr;
            if (ap->vclass == CLPROC &&
                !(ap->uname_tag == UNAM_NAME && ap->user.name->vprocclass == PTHISPROC))
                return addr;
            /* Format string literal symbol ("fmt_100") is an address constant, not a ptr slot */
            if (ap->uname_tag == UNAM_IDENT && strncmp(ap->user.ident, "fmt_", 4) == 0)
                return addr;
            /* Assigned format variable (<v>_fmt) holds a `ptr` inside its slot! */
            if (find_assigned_fmt_addr(ap) != NULL) {
                PirVal r = new_tmp_val("ptr");
                ensure_block_open();
                fprintf(P.out, "    %s = load.ptr %s, align %d\n",
                        r.text, addr.text, pir_ptr_align());
                return r;
            }
            if (ap->vtype == TYCHAR || ISCOMPLEX(ap->vtype) || ap->vtype > TYERROR)
                return addr;
            {
                const char *ty = pir_scalar_ty(ap->vtype);
                PirVal r = new_tmp_val(ty);
                ensure_block_open();
                fprintf(P.out, "    %s = load.%s %s, align %d\n",
                        r.text, ty, addr.text, pir_mem_align(e, ty));
                return r;
            }
        }

        case TEXPR: {
            Exprp ex = &e->exprblock;
            unsigned int op = ex->opcode;
            expptr lp = ex->leftp;
            expptr rp = ex->rightp;

            switch (op) {
                case 0:
                    return make_val("0", "i32");

                case OPIDENTITY:
                    return emit_rvalue(lp);

                case OPWHATSIN: {
                    int is_val_p = 0;
                    PirVal addr = emit_lvalue(lp, &is_val_p);
                    if (is_val_p) return addr;
                    if (ex->vtype == TYCHAR || ISCOMPLEX(ex->vtype))
                        return addr;
                    {
                        const char *ty = pir_scalar_ty(ex->vtype);
                        PirVal r = new_tmp_val(ty);
                        ensure_block_open();
                        fprintf(P.out, "    %s = load.%s %s, align %d\n",
                                r.text, ty, addr.text, pir_mem_align(lp, ty));
                        return r;
                    }
                }

                case OPADDR:
                case OPCHARCAST:
                    return emit_lvalue(lp, NULL);

                case OPCOMMA:
                    (void)emit_rvalue(lp);
                    return emit_rvalue(rp);

                case OPCOMMA_ARG:
                    (void)emit_rvalue(lp);
                    return emit_lvalue(rp, NULL);

                case OPCALL:
                case OPCCALL:
                    return emit_call_expr(ex);

                case OPASSIGN: {
                    /* Special case: assigned format variable `i_fmt = fmt_10` */
                    if (lp->tag == TADDR && find_assigned_fmt_addr(&lp->addrblock) != NULL) {
                        PirVal lptr = emit_lvalue(lp, NULL);
                        PirVal rptr = emit_lvalue(rp, NULL);
                        ensure_block_open();
                        fprintf(P.out, "    store.ptr %s, %s, align %d\n",
                                rptr.text, lptr.text, pir_ptr_align());
                        return rptr;
                    }
                    /* 1-byte CHARACTER*1 assignment (from putcheq) */
                    if (lp->headblock.vtype == TYCHAR) {
                        PirVal lptr = emit_lvalue(lp, NULL);
                        PirVal rv = emit_cast(emit_rvalue(rp), "i8");
                        ensure_block_open();
                        fprintf(P.out, "    store.i8 %s, %s, align 1\n", rv.text, lptr.text);
                        return rv;
                    }
                    /* Complex / Double Complex copy assignment (memmove handles EQUIVALENCE overlap) */
                    if (ISCOMPLEX(lp->headblock.vtype)) {
                        PirVal lptr = emit_lvalue(lp, NULL);
                        PirVal rptr = emit_lvalue(rp, NULL);
                        int sz = (lp->headblock.vtype == TYDCOMPLEX) ? 16 : 8;
                        const char *fty = (lp->headblock.vtype == TYDCOMPLEX) ? "f64" : "f32";
                        int al_l = pir_mem_align(lp, fty);
                        int al_r = pir_mem_align(rp, fty);
                        int al = al_l < al_r ? al_l : al_r;
                        ensure_block_open();
                        fprintf(P.out, "    memmove %s, %s, %d, align %d\n",
                                lptr.text, rptr.text, sz, al);
                        return lptr;
                    }
                    /* Scalar / pointer assignment */
                    {
                        PirVal lptr = emit_lvalue(lp, NULL);
                        const char *lty = pir_scalar_ty(lp->headblock.vtype);
                        PirVal rv = emit_rvalue(rp);
                        rv = emit_cast(rv, lty);
                        ensure_block_open();
                        fprintf(P.out, "    store.%s %s, %s, align %d\n",
                                lty, rv.text, lptr.text, pir_mem_align(lp, lty));
                        return rv;
                    }
                }

                case OPASSIGNI: {
                    /* Inquire statement: `io_1.inex = &ex` */
                    PirVal lptr = emit_lvalue(lp, NULL);
                    PirVal rptr = emit_lvalue(rp, NULL);
                    ensure_block_open();
                    fprintf(P.out, "    store.ptr %s, %s, align %d\n",
                            rptr.text, lptr.text, pir_ptr_align());
                    return rptr;
                }

                case OPPLUSEQ:
                case OPMINUSEQ:
                case OPSTAREQ:
                case OPSLASHEQ:
                case OPMODEQ:
                case OPLSHIFTEQ:
                case OPRSHIFTEQ:
                case OPBITANDEQ:
                case OPBITXOREQ:
                case OPBITOREQ:
                case OPPREINC:
                case OPPREDEC:
                    return emit_compound_assign(ex);

                case OPCONV: {
                    int lt = lp ? lp->headblock.vtype : TYUNKNOWN;
                    const char *dst_ty = pir_scalar_ty(ex->vtype);
                    if (!lp) return make_val("0", dst_ty);

                    /* CHAR(int_expr): convert integer to unsigned byte, zero-extended to i32 */
                    if (ex->vtype == TYCHAR && lt != TYCHAR) {
                        PirVal b = emit_cast(emit_rvalue(lp), "i8");
                        char op_buf[192];
                        PirVal z = new_tmp_val("i32");
                        emit_cast_operand(b, op_buf, sizeof(op_buf));
                        ensure_block_open();
                        fprintf(P.out, "    %s = zext.i32 %s\n", z.text, op_buf);
                        return z;
                    }
                    /* ICHAR / character*1 -> integer (unsigned byte load or unwrapped CHAR(expr)) */
                    if (lt == TYCHAR) {
                        const char *char_dst = (ex->vtype == TYCHAR) ? "i32" : dst_ty;
                        PirVal b;
                        if (lp->tag == TEXPR && lp->exprblock.opcode == OPCONV &&
                            lp->exprblock.vtype == TYCHAR && lp->exprblock.leftp &&
                            lp->exprblock.leftp->headblock.vtype != TYCHAR) {
                            b = emit_cast(emit_rvalue(lp->exprblock.leftp), "i8");
                        } else {
                            PirVal cptr = emit_lvalue(lp, NULL);
                            b = new_tmp_val("i8");
                            ensure_block_open();
                            fprintf(P.out, "    %s = load.i8 %s, align 1\n", b.text, cptr.text);
                        }
                        if (strcmp(char_dst, "i8") == 0) return b;
                        {
                            char op_buf[192];
                            PirVal z = new_tmp_val(char_dst);
                            emit_cast_operand(b, op_buf, sizeof(op_buf));
                            ensure_block_open();
                            if (strcmp(char_dst, "iptr") == 0)
                                fprintf(P.out, "    %s = icvt_u.iptr %s\n", z.text, op_buf);
                            else
                                fprintf(P.out, "    %s = zext.%s %s\n", z.text, char_dst, op_buf);
                            return z;
                        }
                    }
                    /* Complex -> Real/Double/Int: extract .r (offset 0) */
                    if (ISCOMPLEX(lt)) {
                        PirVal cptr = emit_lvalue(lp, NULL);
                        const char *rty = (lt == TYDCOMPLEX) ? "f64" : "f32";
                        PirVal rv = new_tmp_val(rty);
                        ensure_block_open();
                        fprintf(P.out, "    %s = load.%s %s, align %d\n",
                                rv.text, rty, cptr.text, pir_mem_align(lp, rty));
                        return emit_cast(rv, dst_ty);
                    }
                    return emit_cast(emit_rvalue(lp), dst_ty);
                }

                case OPNEG:
                case OPNEG1: {
                    PirVal lv = emit_rvalue(lp);
                    const char *ty = pir_scalar_ty(ex->vtype);
                    if (pir_is_fp_ty(lv.ty) && strcmp(ty, "f32") == 0 && strcmp(lv.ty, "f64") == 0)
                        ty = "f64";
                    lv = emit_cast(lv, ty);
                    PirVal r = new_tmp_val(ty);
                    ensure_block_open();
                    fprintf(P.out, "    %s = %s.%s %s\n",
                            r.text, pir_is_fp_ty(ty) ? "fneg" : "neg", ty, lv.text);
                    return r;
                }

                case OPABS:
                case OPDABS: {
                    PirVal lv = emit_rvalue(lp);
                    const char *ty = (op == OPDABS) ? "f64" : pir_scalar_ty(ex->vtype);
                    if (op == OPABS && pir_is_fp_ty(lv.ty) && strcmp(lv.ty, "f64") == 0)
                        ty = "f64";
                    lv = emit_cast(lv, ty);
                    PirVal r = new_tmp_val(ty);
                    ensure_block_open();
                    fprintf(P.out, "    %s = %s.%s %s\n",
                            r.text, pir_is_fp_ty(ty) ? "fabs" : "abs", ty, lv.text);
                    return r;
                }

                case OPNOT: {
                    PirVal b = emit_to_bool_i8(emit_rvalue(lp));
                    PirVal nb = new_tmp_val("i8");
                    ensure_block_open();
                    fprintf(P.out, "    %s = xor.i8 %s, 1\n", nb.text, b.text);
                    return emit_bool_to_int(nb, pir_scalar_ty(ex->vtype));
                }

                case OPBITNOT: {
                    PirVal lv = emit_cast(emit_rvalue(lp), pir_scalar_ty(ex->vtype));
                    PirVal r = new_tmp_val(lv.ty);
                    ensure_block_open();
                    fprintf(P.out, "    %s = not.%s %s\n", r.text, lv.ty, lv.text);
                    return r;
                }

                case OPPLUS:
                case OPMINUS:
                case OPSTAR:
                case OPSLASH:
                case OPMOD: {
                    PirVal lv = emit_rvalue(lp);
                    PirVal rv = emit_rvalue(rp);
                    const char *ty = common_arith_ty(lv.ty, rv.ty, ex->vtype);
                    int is_fp = pir_is_fp_ty(ty);
                    const char *mnem = NULL;
                    const char *flags = "";
                    PirVal r;

                    lv = emit_cast(lv, ty);
                    rv = emit_cast(rv, ty);
                    switch (op) {
                        case OPPLUS:  mnem = is_fp ? "fadd" : "add"; break;
                        case OPMINUS: mnem = is_fp ? "fsub" : "sub"; break;
                        case OPSTAR:  mnem = is_fp ? "fmul" : "mul"; break;
                        case OPSLASH: mnem = is_fp ? "fdiv" : "div_s"; break;
                        case OPMOD:   mnem = "rem_s"; break;
                    }
                    if (is_fp) {
                        if (pir_fast_fp) flags = " [fast]";
                    } else if ((op == OPPLUS || op == OPMINUS || op == OPSTAR) &&
                               (strcmp(ty, "i32") == 0 || strcmp(ty, "i64") == 0 ||
                                strcmp(ty, "iptr") == 0)) {
                        flags = " [unsafe_s]";
                    }
                    r = new_tmp_val(ty);
                    ensure_block_open();
                    fprintf(P.out, "    %s = %s.%s %s, %s%s\n", r.text, mnem, ty, lv.text, rv.text, flags);
                    return r;
                }

                case OPMIN2:
                case OPMAX2:
                case OPDMIN:
                case OPDMAX: {
                    PirVal lv = emit_rvalue(lp);
                    PirVal rv = emit_rvalue(rp);
                    const char *ty = (op == OPDMIN || op == OPDMAX)
                        ? "f64" : common_arith_ty(lv.ty, rv.ty, ex->vtype);
                    int is_fp = pir_is_fp_ty(ty);
                    int is_min = (op == OPMIN2 || op == OPDMIN);
                    PirVal r;
                    lv = emit_cast(lv, ty);
                    rv = emit_cast(rv, ty);
                    r = new_tmp_val(ty);
                    ensure_block_open();
                    fprintf(P.out, "    %s = %s.%s %s, %s\n",
                            r.text,
                            is_fp ? (is_min ? "fmin" : "fmax") : (is_min ? "min_s" : "max_s"),
                            ty, lv.text, rv.text);
                    return r;
                }

                case OPBITOR:
                case OPBITAND:
                case OPBITXOR: {
                    PirVal lv = emit_rvalue(lp);
                    PirVal rv = emit_rvalue(rp);
                    const char *ty = common_arith_ty(lv.ty, rv.ty, ex->vtype);
                    const char *mnem = (op == OPBITOR) ? "or"
                                     : (op == OPBITAND) ? "and" : "xor";
                    PirVal r;
                    lv = emit_cast(lv, ty);
                    rv = emit_cast(rv, ty);
                    r = new_tmp_val(ty);
                    ensure_block_open();
                    fprintf(P.out, "    %s = %s.%s %s, %s\n", r.text, mnem, ty, lv.text, rv.text);
                    return r;
                }

                case OPLSHIFT:
                case OPRSHIFT: {
                    PirVal lv = emit_rvalue(lp);
                    PirVal raw_rv = emit_rvalue(rp);
                    const char *ty = common_arith_ty(lv.ty, raw_rv.ty, ex->vtype);
                    lv = emit_cast(lv, ty);
                    return emit_guarded_shift(lv, raw_rv, ty, op == OPRSHIFT);
                }

                case OPBITTEST: {
                    PirVal lv = emit_rvalue(lp);
                    PirVal raw_rv = emit_rvalue(rp);
                    int bits = pir_int_bits(lv.ty);
                    PirVal rv = emit_cast(raw_rv, lv.ty);
                    PirVal sh = new_tmp_val(lv.ty);
                    PirVal m = new_tmp_val(lv.ty);
                    PirVal b;
                    ensure_block_open();
                    fprintf(P.out, "    %s = shr.%s %s, %s\n", sh.text, lv.ty, lv.text, rv.text);
                    fprintf(P.out, "    %s = and.%s %s, 1\n", m.text, lv.ty, sh.text);
                    b = emit_to_bool_i8(m);
                    if (bits > 0) {
                        int rbits = pir_int_bits(raw_rv.ty);
                        const char *cmp_ty = (rbits > bits) ? raw_rv.ty : lv.ty;
                        PirVal cmp_rv = (rbits > bits) ? raw_rv : rv;
                        PirVal ok = new_tmp_val("i8");
                        PirVal gb = new_tmp_val("i8");
                        ensure_block_open();
                        fprintf(P.out, "    %s = cmp_lt_u.%s %s, %d\n", ok.text, cmp_ty, cmp_rv.text, bits);
                        fprintf(P.out, "    %s = and.i8 %s, %s\n", gb.text, b.text, ok.text);
                        b = gb;
                    }
                    return emit_bool_to_int(b, pir_scalar_ty(ex->vtype));
                }

                case OPBITCLR:
                case OPQBITCLR:
                case OPBITSET:
                case OPQBITSET: {
                    const char *ty = (op == OPQBITCLR || op == OPQBITSET) ? "i64" : pir_scalar_ty(ex->vtype);
                    PirVal lv = emit_cast(emit_rvalue(lp), ty);
                    PirVal rv = emit_cast(emit_rvalue(rp), ty);
                    PirVal bit = new_tmp_val(ty);
                    PirVal r = new_tmp_val(ty);
                    ensure_block_open();
                    fprintf(P.out, "    %s = shl.%s 1, %s\n", bit.text, ty, rv.text);
                    if (op == OPBITCLR || op == OPQBITCLR) {
                        PirVal mask = new_tmp_val(ty);
                        fprintf(P.out, "    %s = not.%s %s\n", mask.text, ty, bit.text);
                        fprintf(P.out, "    %s = and.%s %s, %s\n", r.text, ty, lv.text, mask.text);
                    } else {
                        fprintf(P.out, "    %s = or.%s %s, %s\n", r.text, ty, lv.text, bit.text);
                    }
                    return r;
                }

                case OPEQ:
                case OPNE:
                case OPLT:
                case OPLE:
                case OPGT:
                case OPGE:
                case OPEQV:
                case OPNEQV: {
                    PirVal lv = emit_rvalue(lp);
                    PirVal rv = emit_rvalue(rp);
                    PirVal b = new_tmp_val("i8");
                    const char *cmp = NULL;

                    if (op == OPEQV || op == OPNEQV) {
                        PirVal lb = emit_to_bool_i8(lv);
                        PirVal rb = emit_to_bool_i8(rv);
                        ensure_block_open();
                        fprintf(P.out, "    %s = %s.i8 %s, %s\n",
                                b.text, op == OPEQV ? "cmp_eq" : "cmp_ne", lb.text, rb.text);
                        return emit_bool_to_int(b, pir_scalar_ty(ex->vtype));
                    }

                    if (strcmp(lv.ty, "ptr") == 0 || strcmp(rv.ty, "ptr") == 0) {
                        lv = emit_cast(lv, "ptr");
                        rv = emit_cast(rv, "ptr");
                        cmp = (op == OPEQ) ? "cmp_eq" : (op == OPNE) ? "cmp_ne"
                            : (op == OPLT) ? "cmp_lt_u" : (op == OPLE) ? "cmp_le_u"
                            : (op == OPGT) ? "cmp_gt_u" : "cmp_ge_u";
                        ensure_block_open();
                        fprintf(P.out, "    %s = %s.ptr %s, %s\n", b.text, cmp, lv.text, rv.text);
                    } else {
                        const char *ty = common_arith_ty(lv.ty, rv.ty, TYUNKNOWN);
                        int is_fp = pir_is_fp_ty(ty);
                        lv = emit_cast(lv, ty);
                        rv = emit_cast(rv, ty);
                        if (is_fp) {
                            cmp = (op == OPEQ) ? "fcmp_oeq" : (op == OPNE) ? "fcmp_une"
                                : (op == OPLT) ? "fcmp_olt" : (op == OPLE) ? "fcmp_ole"
                                : (op == OPGT) ? "fcmp_ogt" : "fcmp_oge";
                        } else {
                            cmp = (op == OPEQ) ? "cmp_eq" : (op == OPNE) ? "cmp_ne"
                                : (op == OPLT) ? "cmp_lt_s" : (op == OPLE) ? "cmp_le_s"
                                : (op == OPGT) ? "cmp_gt_s" : "cmp_ge_s";
                        }
                        ensure_block_open();
                        fprintf(P.out, "    %s = %s.%s %s, %s\n", b.text, cmp, ty, lv.text, rv.text);
                    }
                    return emit_bool_to_int(b, pir_scalar_ty(ex->vtype));
                }

                case OPAND:
                case OPOR: {
                    /* Short-circuiting && and || using PIR block parameters */
                    int rhs_lbl = new_lbl_id();
                    int join_lbl = new_lbl_id();
                    const char *rty = pir_scalar_ty(ex->vtype);
                    PirVal lb = emit_to_bool_i8(emit_rvalue(lp));
                    PirVal res = new_tmp_val(rty);

                    ensure_block_open();
                    if (op == OPAND)
                        fprintf(P.out, "    br %s, bb_%d, bb_%d(0)\n", lb.text, rhs_lbl, join_lbl);
                    else
                        fprintf(P.out, "    br %s, bb_%d(1), bb_%d\n", lb.text, join_lbl, rhs_lbl);
                    P.blk_terminated = 1;

                    emit_open_internal_lbl(rhs_lbl);
                    {
                        PirVal rb = emit_to_bool_i8(emit_rvalue(rp));
                        PirVal ri = emit_bool_to_int(rb, rty);
                        ensure_block_open();
                        fprintf(P.out, "    jmp bb_%d(%s)\n", join_lbl, ri.text);
                        P.blk_terminated = 1;
                    }

                    fprintf(P.out, "bb_%d (%s: %s):\n", join_lbl, res.text, rty);
                    P.blk_terminated = 0;
                    return res;
                }

                case OPQUEST: {
                    /* Ternary: cond ? then_e : else_e (rp is OPCOLON(then_e, else_e)) */
                    expptr then_e = (rp && rp->tag == TEXPR) ? rp->exprblock.leftp : NULL;
                    expptr else_e = (rp && rp->tag == TEXPR) ? rp->exprblock.rightp : NULL;
                    int t_lbl = new_lbl_id();
                    int f_lbl = new_lbl_id();
                    int j_lbl = new_lbl_id();
                    const char *rty = pir_scalar_ty(ex->vtype);
                    PirVal cb = emit_to_bool_i8(emit_rvalue(lp));
                    PirVal res = new_tmp_val(rty);

                    ensure_block_open();
                    fprintf(P.out, "    br %s, bb_%d, bb_%d\n", cb.text, t_lbl, f_lbl);
                    P.blk_terminated = 1;

                    emit_open_internal_lbl(t_lbl);
                    {
                        PirVal tv = emit_cast(emit_rvalue(then_e), rty);
                        ensure_block_open();
                        fprintf(P.out, "    jmp bb_%d(%s)\n", j_lbl, tv.text);
                        P.blk_terminated = 1;
                    }

                    emit_open_internal_lbl(f_lbl);
                    {
                        PirVal fv = emit_cast(emit_rvalue(else_e), rty);
                        ensure_block_open();
                        fprintf(P.out, "    jmp bb_%d(%s)\n", j_lbl, fv.text);
                        P.blk_terminated = 1;
                    }

                    fprintf(P.out, "bb_%d (%s: %s):\n", j_lbl, res.text, rty);
                    P.blk_terminated = 0;
                    return res;
                }

                default:
                    erri("pir_emit: unhandled opcode %d", (int)op);
                    return make_val("0", "i32");
            }
        }

        default:
            return make_val("0", "i32");
    }
}

static void emit_stmt_and_free(expptr e) {
    if (!e) return;
    (void)emit_rvalue(e);
    frexpr(e);
}

/* =========================================================================
 * Prolog & Multi-Entry Hooks (called from vax.c and proc.c)
 * ========================================================================= */

void pir_prolog_stmt(expptr e) {
    emit_stmt_and_free(e);
}

void pir_prolog_if_begin(Namep q) {
    PirLocal *loc = find_local_by_np(q);
    int body_lbl = new_lbl_id();
    int end_lbl = new_lbl_id();
    PirVal ptrv;

    P.prolog_if_end = end_lbl;
    if (loc && loc->kind == LOC_PARAM_ARRAY) {
        ptrv = new_tmp_val("ptr");
        ensure_block_open();
        fprintf(P.out, "    %s = load.ptr %s, align %d\n",
                ptrv.text, loc->pir_ref, pir_ptr_align());
    } else if (loc) {
        ptrv = emit_local_addr(loc, NULL);
    } else {
        ptrv = make_val("null", "ptr");
    }
    {
        PirVal b = emit_to_bool_i8(ptrv);
        ensure_block_open();
        fprintf(P.out, "    br %s, bb_%d, bb_%d\n", b.text, body_lbl, end_lbl);
        P.blk_terminated = 1;
        emit_open_internal_lbl(body_lbl);
    }
}

void pir_prolog_if_end(void) {
    if (P.prolog_if_end >= 0) {
        emit_open_internal_lbl(P.prolog_if_end);
        P.prolog_if_end = -1;
    }
}

void pir_emit_entry_switch(void) {
    struct Entrypoint *e = entries;
    int k = 0;
    int def_lbl = new_lbl_id();

    ensure_block_open();
    fprintf(P.out, "    switch.i32 %%n__, bb_%d\n", def_lbl);
    while ((e = e->entnextp) != NULL) {
        char lbl[32];
        format_user_label(lbl, sizeof(lbl), (long)(extsymtab - e->entryname - 1));
        fprintf(P.out, "        .case %d, %s\n", ++k, lbl);
    }
    fprintf(P.out, "    .endswitch\n");
    P.blk_terminated = 1;
    emit_open_internal_lbl(def_lbl);
}

/* =========================================================================
 * Declarations: Formats, I/O Blocks, Namelists, Equivs, Locals, Procedure Header
 * ========================================================================= */

static chainp compute_char_lengths(struct Entrypoint *e, int add_n) {
    chainp lengths = NULL;
    chainp args;
    Namep arg;
    if (!e) return NULL;
    args = add_n ? allargs : e->arglist;
    for (; args; args = args->nextp) {
        if ((arg = (Namep)args->datap) != NULL) {
            if (arg->vclass == CLUNKNOWN) arg->vclass = CLVAR;
            if (arg->vtype == TYCHAR && arg->vclass != CLPROC)
                lengths = mkchain((char *)arg, lengths);
        }
    }
    return revchain(lengths);
}

static void emit_proc_formats(void) {
    struct Labelblock *lp;
    for (lp = labeltab; lp < highlabtab; ++lp) {
        if (lp->fmtlabused) {
            char fsym[80];
            char fname[48];
            long ulen = 0;
            char *unesc;
            snprintf(fname, sizeof(fname), "fmt_%ld", (long)lp->stateno);
            pir_format_proc_sym(fsym, sizeof(fsym), fname);
            if (!pir_is_global_emitted(fsym)) {
                pir_mark_global_emitted(fsym);
                unesc = unescape_f2c_str(lp->fmtstring ? lp->fmtstring : "", &ulen);
                fprintf(pir_decls_file, ".rodata @%s, align 1\n", fsym);
                fprintf(pir_decls_file, "    .bytes ");
                if (ulen > 0) {
                    pir_emit_escaped_bytes(pir_decls_file, unesc, ulen);
                    fprintf(pir_decls_file, ", 0\n");
                } else {
                    fprintf(pir_decls_file, "0\n");
                }
                fprintf(pir_decls_file, ".enddata\n\n");
                free(unesc);
            }
        }
    }
}

static void emit_ptr_sym_offset(FILE *out, const char *sym_ref, long tot) {
    if (tot > 0)
        fprintf(out, "    .ptr %s + %ld\n", sym_ref, tot);
    else if (tot < 0)
        fprintf(out, "    .ptr %s - %ld\n", sym_ref, labs(tot));
    else
        fprintf(out, "    .ptr %s\n", sym_ref);
}

/* Resolve a static pointer expression inside an iob_list field initializer */
static void emit_iob_ptr_field(FILE *out, const char *f) {
    const char *p = f;
    char gsym[128];

    if (!p || strcmp(p, "0") == 0 || strcmp(p, "(char *)0") == 0 ||
        strcmp(p, "(ftnint *)0") == 0 || strcmp(p, "(ftnlen *)0") == 0) {
        fprintf(out, "    .ptr null\n");
        return;
    }

    /* Leading '"' indicates an f2c tostring() literal (without closing quote) */
    if (*p == '"') {
        long ulen = 0;
        char *unesc = unescape_f2c_str(p + 1, &ulen);
        const char *ssym = emit_rodata_str(unesc, ulen, 0, 1);
        free(unesc);
        fprintf(out, "    .ptr @%s\n", ssym);
        return;
    }

    /* Strip optional C cast prefix like "(char *)" and "&" */
    if (*p == '(') {
        const char *rp = strchr(p, ')');
        if (rp) p = rp + 1;
    }
    while (*p == ' ') p++;
    if (strcmp(p, "0") == 0) {
        fprintf(out, "    .ptr null\n");
        return;
    }
    if (*p == '&') p++;

    /* Format string label */
    if (strncmp(p, "fmt_", 4) == 0) {
        pir_format_proc_sym(gsym, sizeof(gsym), p);
        fprintf(out, "    .ptr @%s\n", gsym);
        return;
    }

    /* Optional "+offset" or "-offset" suffix */
    {
        char bname[96];
        long off = 0;
        const char *sign = strchr(p, '+');
        PirLocal *loc;
        if (!sign) sign = strchr(p, '-');
        if (sign) {
            size_t bl = (size_t)(sign - p);
            while (bl > 0 && p[bl - 1] == ' ') bl--;
            if (bl >= sizeof(bname)) bl = sizeof(bname) - 1;
            memcpy(bname, p, bl);
            bname[bl] = '\0';
            off = (*sign == '+') ? atol(sign + 1) : atol(sign);
        } else {
            snprintf(bname, sizeof(bname), "%s", p);
        }

        loc = find_local_by_name(bname);
        if (loc) {
            if (loc->kind == LOC_STATIC_GLOBAL) {
                emit_ptr_sym_offset(out, loc->pir_ref, off);
                return;
            }
            fatalstr("pir_emit: static I/O block references non-static local '%s'", bname);
        }

        /* Check COMMON block reference "<comm><curno>.<var>" */
        {
            const char *dot = strchr(bname, '.');
            if (dot) {
                const char *vname = dot + 1;
                struct Hashentry *entry;
                for (entry = hashtab; entry < lasthash; ++entry) {
                    Namep np = entry->varp;
                    if (np && np->vstg == STGCOMMON && strcmp(np->cvarname, vname) == 0) {
                        Extsym *comm = &extsymtab[np->vardesc.varno];
                        long tot = (long)np->voffset + off;
                        snprintf(gsym, sizeof(gsym), "@%s", comm->cextname);
                        emit_ptr_sym_offset(out, gsym, tot);
                        return;
                    }
                }
            }
        }

        /* Check EQUIV / COMMON variable directly in hashtab */
        {
            struct Hashentry *entry;
            for (entry = hashtab; entry < lasthash; ++entry) {
                Namep np = entry->varp;
                if (np && np->cvarname && strcmp(np->cvarname, bname) == 0) {
                    if (np->vstg == STGCOMMON) {
                        Extsym *comm = &extsymtab[np->vardesc.varno];
                        long tot = (long)np->voffset + off;
                        snprintf(gsym, sizeof(gsym), "@%s", comm->cextname);
                        emit_ptr_sym_offset(out, gsym, tot);
                        return;
                    }
                    if (np->vstg == STGEQUIV) {
                        long tot = (long)np->voffset + off;
                        snprintf(gsym, sizeof(gsym), "@__f77_p%d_eqv_%d",
                                 pir_proc_seq, np->vardesc.varno);
                        emit_ptr_sym_offset(out, gsym, tot);
                        return;
                    }
                }
            }
        }
    }

    fatalstr("pir_emit: unresolved static I/O block pointer '%s'", (char *)f);
}

static void emit_proc_ioblocks(void) {
    iob_data *L;
    if (!iob_list) return;
    L = iob_list = (iob_data *)revchain((chainp)iob_list);
    do {
        const IoFieldInfo *flds = io_struct_fields_by_name(L->type);
        char gsym[128];
        PirLocal loc;
        int i;

        pir_format_proc_sym(gsym, sizeof(gsym), L->name);

        memset(&loc, 0, sizeof(loc));
        snprintf(loc.name, sizeof(loc.name), "%s", L->name);
        loc.kind = LOC_STATIC_GLOBAL;
        snprintf(loc.pir_ref, sizeof(loc.pir_ref), "@%s", gsym);
        snprintf(loc.struct_ty, sizeof(loc.struct_ty), "%s", L->type);
        add_local(&loc);

        if (!flds || pir_is_global_emitted(gsym)) continue;
        pir_mark_global_emitted(gsym);

        /* Pre-emit any rodata strings referenced by fields before opening .data block! */
        {
            char *str_syms[32];
            memset(str_syms, 0, sizeof(str_syms));
            for (i = 0; flds[i].name && i < 32; i++) {
                if (L->fields[i] && strcmp(flds[i].ty, "ptr") == 0 && L->fields[i][0] == '"') {
                    long ulen = 0;
                    char *unesc = unescape_f2c_str(L->fields[i] + 1, &ulen);
                    str_syms[i] = xstrdup(emit_rodata_str(unesc, ulen, 0, 1));
                    free(unesc);
                }
            }

            fprintf(pir_decls_file, ".data @%s, @%s, align %d\n", gsym, L->type, pir_iostruct_align());
            for (i = 0; flds[i].name; i++) {
                const char *fv = L->fields[i] ? L->fields[i] : "0";
                if (strcmp(flds[i].ty, "ptr") == 0) {
                    if (i < 32 && str_syms[i]) {
                        fprintf(pir_decls_file, "    .ptr @%s\n", str_syms[i]);
                        free(str_syms[i]);
                    } else {
                        emit_iob_ptr_field(pir_decls_file, fv);
                    }
                } else {
                    /* Integer field (flag / ftnint / ftnlen) */
                    long iv = 0;
                    const char *p = fv;
                    if (strncmp(p, "(ftnlen)", 8) == 0) p += 8;
                    if (strncmp(p, "(ftnint)", 8) == 0) p += 8;
                    iv = atol(p);
                    fprintf(pir_decls_file, "    .%s %ld\n", pir_ftnlen_ty(), iv);
                }
            }
            fprintf(pir_decls_file, ".enddata\n\n");
        }
    } while ((L = L->next) != NULL);
}

static void emit_proc_namelists(chainp nmch) {
    struct Hashentry *entry;
    Namep v, var;
    chainp q;

    if (!nmch) return;

    /* Emit Vardesc and dims for every variable appearing in any namelist */
    for (entry = hashtab; entry < lasthash; ++entry) {
        char upname[64];
        const char *nsym;
        char dsym[96], dvsym[96], gsym[128];
        int i;

        if (!(v = entry->varp) || !v->vnamelist) continue;

        for (i = 0; v->fvarname[i] && i < 63; i++)
            upname[i] = (char)toupper((unsigned char)v->fvarname[i]);
        upname[i] = '\0';
        nsym = emit_rodata_str(upname, (long)strlen(upname), 0, 1);

        dsym[0] = '\0';
        if (v->vdim) {
            struct Dimblock *dp = v->vdim;
            int nd = dp->ndim;
            const char *fty = pir_ftnlen_ty();
            snprintf(dsym, sizeof(dsym), "__f77_p%d_%s_dims", pir_proc_seq, v->cvarname);
            fprintf(pir_decls_file, ".rodata @%s, align %d\n", dsym, pir_scalar_align(fty));
            fprintf(pir_decls_file, "    .%s %d, %lld, %lld",
                    fty, nd,
                    const_int_val(&dp->nelt->constblock),
                    const_int_val(&dp->baseoffset->constblock));
            for (i = 0; i < nd - 1; i++)
                fprintf(pir_decls_file, ", %lld", const_int_val(&dp->dims[i].dimsize->constblock));
            fprintf(pir_decls_file, "\n.enddata\n\n");
        }

        snprintf(dvsym, sizeof(dvsym), "__f77_p%d_%s_dv", pir_proc_seq, v->cvarname);
        fprintf(pir_decls_file, ".data @%s, @F77Vardesc, align %d\n", dvsym, pir_vardesc_align());
        fprintf(pir_decls_file, "    .ptr @%s\n", nsym);
        if (v->vstg == STGCOMMON) {
            Extsym *comm = &extsymtab[v->vardesc.varno];
            snprintf(gsym, sizeof(gsym), "@%s", comm->cextname);
            emit_ptr_sym_offset(pir_decls_file, gsym, (long)v->voffset);
        } else if (v->vstg == STGEQUIV) {
            snprintf(gsym, sizeof(gsym), "@__f77_p%d_eqv_%d", pir_proc_seq, v->vardesc.varno);
            emit_ptr_sym_offset(pir_decls_file, gsym, (long)v->voffset);
        } else {
            PirLocal *loc = find_local_by_np(v);
            fprintf(pir_decls_file, "    .ptr %s\n",
                    (loc && loc->kind == LOC_STATIC_GLOBAL) ? loc->pir_ref : "null");
        }
        if (dsym[0])
            fprintf(pir_decls_file, "    .ptr @%s\n", dsym);
        else
            fprintf(pir_decls_file, "    .ptr null\n");
        fprintf(pir_decls_file, "    .i32 %lld\n",
                v->vtype != TYCHAR ? (long long)typeconv[(int)v->vtype]
                                   : (v->vleng && ISICON(v->vleng) ? -const_int_val(&v->vleng->constblock) : -1LL));
        fprintf(pir_decls_file, ".enddata\n\n");
    }

    /* Emit Namelist structs */
    for (; nmch; nmch = nmch->nextp) {
        char upname[64], vlsym[96], nlsym[96];
        const char *nsym;
        int i, cnt = 0;
        PirLocal loc;

        var = (Namep)nmch->datap;
        for (i = 0; var->fvarname[i] && i < 63; i++)
            upname[i] = (char)toupper((unsigned char)var->fvarname[i]);
        upname[i] = '\0';
        nsym = emit_rodata_str(upname, (long)strlen(upname), 0, 1);

        snprintf(vlsym, sizeof(vlsym), "__f77_p%d_%s_vl", pir_proc_seq, var->cvarname);
        fprintf(pir_decls_file, ".data @%s, align %d\n", vlsym, pir_ptr_align());
        for (q = var->varxptr.namelist; q; q = q->nextp) {
            v = (Namep)q->datap;
            if (!v->vnamelist) continue;
            fprintf(pir_decls_file, "    .ptr @__f77_p%d_%s_dv\n", pir_proc_seq, v->cvarname);
            cnt++;
        }
        if (cnt == 0) fprintf(pir_decls_file, "    .ptr null\n");
        fprintf(pir_decls_file, ".enddata\n\n");

        pir_format_proc_sym(nlsym, sizeof(nlsym), var->cvarname);
        fprintf(pir_decls_file, ".data @%s, @F77Namelist, align %d\n", nlsym, pir_vardesc_align());
        fprintf(pir_decls_file, "    .ptr @%s\n", nsym);
        fprintf(pir_decls_file, "    .ptr @%s\n", vlsym);
        fprintf(pir_decls_file, "    .i32 %d\n", cnt);
        fprintf(pir_decls_file, ".enddata\n\n");

        memset(&loc, 0, sizeof(loc));
        snprintf(loc.name, sizeof(loc.name), "%s", var->cvarname);
        loc.np = var;
        loc.kind = LOC_STATIC_GLOBAL;
        snprintf(loc.pir_ref, sizeof(loc.pir_ref), "@%s", nlsym);
        add_local(&loc);
    }
}

static void emit_proc_decls_and_allocas(void) {
    struct Hashentry *entry;
    struct Equivblock *eqv, *lasteqv = eqvclass + nequiv;
    chainp this_var, args, namelists = NULL;
    int useauto1 = useauto && !saveall;

    /* 1. Statically initialized DATA objects -> pir_decls_file */
    if (initfile)
        pir_emit_init_data(&initfile, initfname, pir_decls_file, 0);

    /* 2. Format strings -> pir_decls_file */
    emit_proc_formats();

    /* 3. Uninitialized EQUIVALENCE blocks -> pir_decls_file */
    for (eqv = eqvclass; eqv < lasteqv; eqv++) {
        if (eqv->eqvtop != eqv->eqvbottom) {
            char esym[64];
            long sz = eqv->eqvtop - eqv->eqvbottom;
            if (sz <= 0) sz = 1;
            snprintf(esym, sizeof(esym), "__f77_p%d_eqv_%d", pir_proc_seq, (int)(eqv - eqvclass));
            if (!pir_is_global_emitted(esym)) {
                pir_mark_global_emitted(esym);
                fprintf(pir_decls_file, ".data @%s, align %d\n    .zero %ld\n.enddata\n\n",
                        esym, pir_block_align(), sz);
            }
        }
    }

    /* 4. Zap unused dimension variables in new_vars (same as format.c:1676) */
    for (args = allargs; args; args = args->nextp) {
        Namep arg = (Namep)args->datap;
        if (arg && arg->vlastdim) {
            frexpr((tagptr)arg->vlastdim->datap);
            arg->vlastdim->datap = 0;
        }
    }

    /* 5. Allocate array parameter pointer slots in entry block (for prolog base adjustment) */
    {
        size_t i;
        int pal = pir_ptr_align();
        for (i = 0; i < P.locals_len; i++) {
            if (P.locals[i].kind == LOC_PARAM_ARRAY) {
                fprintf(P.out, "    %s = alloca ptr\n", P.locals[i].pir_ref);
                fprintf(P.out, "    store.ptr %%a_%s, %s, align %d\n",
                        P.locals[i].name, P.locals[i].pir_ref, pal);
            }
        }
    }

    /* 6. Compiler-generated locals (new_vars) */
    for (this_var = new_vars; this_var; this_var = this_var->nextp) {
        Addrp Var = (Addrp)this_var->datap;
        const char *nm;
        PirLocal loc;
        const char *io_sty;

        if (!Var || Var->tag != TADDR) continue;
        if (Var->uname_tag == UNAM_IDENT && *Var->user.ident == ' ' && P.is_multitype)
            continue;

        nm = (Var->uname_tag == UNAM_IDENT) ? Var->user.ident
           : (Var->uname_tag == UNAM_CHARP) ? Var->user.Charp
           : NULL;
        if (!nm) continue;
        if (*nm == ' ') nm++;

        /* Skip if already registered (e.g. ret_val parameter for complex/char) */
        if (find_local_by_name(nm)) continue;

        memset(&loc, 0, sizeof(loc));
        snprintf(loc.name, sizeof(loc.name), "%s", nm);
        loc.ftype = Var->vtype;

        if (Var->vstg == STGINIT) {
            char gsym[128];
            pir_format_proc_sym(gsym, sizeof(gsym), nm);
            loc.kind = LOC_STATIC_GLOBAL;
            snprintf(loc.pir_ref, sizeof(loc.pir_ref), "@%s", gsym);
            add_local(&loc);
            continue;
        }

        if ((io_sty = io_struct_name_by_ftype(Var->vtype)) != NULL) {
            const IoFieldInfo *flds = io_struct_fields_by_name(io_sty);
            int fi;
            loc.kind = LOC_ALLOCA_STRUCT;
            snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", nm);
            snprintf(loc.struct_ty, sizeof(loc.struct_ty), "%s", io_sty);
            fprintf(P.out, "    %s = alloca @%s\n", loc.pir_ref, io_sty);
            if (flds) {
                const char *ity = pir_ftnlen_ty();
                int ial = pir_scalar_align(ity);
                int pal = pir_ptr_align();
                for (fi = 0; flds[fi].name; fi++) {
                    PirVal fp = new_tmp_val("ptr");
                    fprintf(P.out, "    %s = field_ptr @%s, %s, %d\n",
                            fp.text, io_sty, loc.pir_ref, fi);
                    if (strcmp(flds[fi].ty, "ptr") == 0)
                        fprintf(P.out, "    store.ptr null, %s, align %d\n", fp.text, pal);
                    else
                        fprintf(P.out, "    store.%s 0, %s, align %d\n", ity, fp.text, ial);
                }
            }
            add_local(&loc);
            continue;
        }

        if (Var->vtype == TYCHAR) {
            if (Var->vleng && ISICON(Var->vleng) && const_int_val(&Var->vleng->constblock) > 0) {
                long k = (long)const_int_val(&Var->vleng->constblock);
                if (Var->ntempelt > 1) k *= Var->ntempelt;
                loc.kind = LOC_ALLOCA_BYTES;
                snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", nm);
                fprintf(P.out, "    %s = alloca.ptr %ld, align 1\n", loc.pir_ref, k);
            } else {
                loc.kind = LOC_ALLOCA_SCALAR;
                snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", nm);
                strcpy(loc.pir_ty, "ptr");
                fprintf(P.out, "    %s = alloca ptr\n", loc.pir_ref);
            }
            add_local(&loc);
            continue;
        }

        if (ISCOMPLEX(Var->vtype)) {
            long sz = typesize[(int)Var->vtype] * (Var->ntempelt > 1 ? Var->ntempelt : 1);
            loc.kind = LOC_ALLOCA_BYTES;
            snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", nm);
            fprintf(P.out, "    %s = alloca.ptr %ld, align %d\n",
                    loc.pir_ref, sz, pir_type_align(Var->vtype));
            add_local(&loc);
            continue;
        }

        if (Var->ntempelt > 1) {
            if (Var->vtype == TYADDR) {
                loc.kind = LOC_ALLOCA_BYTES;
                snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", nm);
                fprintf(P.out, "    %s = alloca array(%d, ptr)\n",
                        loc.pir_ref, (int)Var->ntempelt);
            } else {
                long sz = typesize[(int)Var->vtype] * Var->ntempelt;
                loc.kind = LOC_ALLOCA_BYTES;
                snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", nm);
                fprintf(P.out, "    %s = alloca.ptr %ld, align %d\n",
                        loc.pir_ref, sz, pir_type_align(Var->vtype));
            }
            add_local(&loc);
            continue;
        }

        /* Normal scalar temporary */
        {
            const char *pty = pir_scalar_ty(Var->vtype);
            loc.kind = LOC_ALLOCA_SCALAR;
            snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", nm);
            snprintf(loc.pir_ty, sizeof(loc.pir_ty), "%s", pty);
            fprintf(P.out, "    %s = alloca %s\n", loc.pir_ref, pty);
            add_local(&loc);
        }
    }

    /* 7. User variables in hashtab */
    for (entry = hashtab; entry < lasthash; ++entry) {
        Namep var = entry->varp;
        int stg;
        long bytes;
        int align;
        PirLocal loc;

        if (!var) continue;
        if (var->vclass == CLNAMELIST) {
            if (var->visused) namelists = mkchain((char *)var, namelists);
            continue;
        }
        if (var->vclass != CLVAR) continue;
        stg = var->vstg;
        if (ONEOF(stg, M(STGARG) | M(STGLENG) | M(STGCOMMON) | M(STGEQUIV) | M(STGUNKNOWN)))
            continue;
        if (find_local_by_np(var)) continue;

        bytes = pir_var_byte_size(var);
        align = pir_type_align(var->vtype);

        memset(&loc, 0, sizeof(loc));
        snprintf(loc.name, sizeof(loc.name), "%s", var->cvarname);
        loc.np = var;
        loc.ftype = var->vtype;

        /* Decide stack alloca vs module-private static .data:
         * - STGINIT (DATA initialized): always static global (already emitted by pir_emit_init_data)
         * - SAVE / saveall / namelist / large arrays (> 32KB): static .data
         * - Otherwise (ANSI F77 automatic local): stack alloca (enables mem2reg & disjoint alias!) */
        if (stg == STGINIT || !useauto1 || var->vsave || var->vnamelist || bytes > 32768) {
            char gsym[128];
            pir_format_proc_sym(gsym, sizeof(gsym), var->cvarname);
            loc.kind = LOC_STATIC_GLOBAL;
            snprintf(loc.pir_ref, sizeof(loc.pir_ref), "@%s", gsym);
            add_local(&loc);

            if (!pir_is_global_emitted(gsym)) {
                pir_mark_global_emitted(gsym);
                fprintf(pir_decls_file, ".data @%s, align %d\n    .zero %ld\n.enddata\n\n",
                        gsym, align, bytes > 0 ? bytes : 1);
            }
        } else {
            snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%v_%s", var->cvarname);
            if (var->vdim || var->vtype == TYCHAR || ISCOMPLEX(var->vtype)) {
                loc.kind = LOC_ALLOCA_BYTES;
                fprintf(P.out, "    %s = alloca.ptr %ld, align %d\n",
                        loc.pir_ref, bytes > 0 ? bytes : 1, align);
            } else {
                const char *pty = pir_scalar_ty(var->vtype);
                loc.kind = LOC_ALLOCA_SCALAR;
                snprintf(loc.pir_ty, sizeof(loc.pir_ty), "%s", pty);
                fprintf(P.out, "    %s = alloca %s\n", loc.pir_ref, pty);
            }
            add_local(&loc);
        }
    }

    /* 8. Assigned format variables (<name>_fmt), namespaced distinctly from user variables */
    if (assigned_fmts) {
        chainp cp = assigned_fmts = revchain(assigned_fmts);
        int pal = pir_ptr_align();
        do {
            Namep np = (Namep)cp->datap;
            char fname[96];
            PirLocal loc;
            snprintf(fname, sizeof(fname), "%s_fmt", np->fvarname);
            if (!find_assigned_fmt_by_name(fname)) {
                memset(&loc, 0, sizeof(loc));
                snprintf(loc.name, sizeof(loc.name), "%s", fname);
                loc.ftype = TYADDR;
                strcpy(loc.pir_ty, "ptr");
                if (np->vsave || saveall || !useauto1) {
                    char gsym[128];
                    snprintf(gsym, sizeof(gsym), "__f77_p%d_fmtvar_%s",
                             pir_proc_seq, np->fvarname);
                    loc.kind = LOC_ASSIGNED_FMT_STATIC;
                    snprintf(loc.pir_ref, sizeof(loc.pir_ref), "@%s", gsym);
                    if (!pir_is_global_emitted(gsym)) {
                        pir_mark_global_emitted(gsym);
                        fprintf(pir_decls_file, ".data @%s, align %d\n    .ptr null\n.enddata\n\n",
                                gsym, pal);
                    }
                } else {
                    loc.kind = LOC_ASSIGNED_FMT;
                    snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%fmt_%s", np->fvarname);
                    fprintf(P.out, "    %s = alloca ptr\n", loc.pir_ref);
                    fprintf(P.out, "    store.ptr null, %s, align %d\n", loc.pir_ref, pal);
                }
                add_local(&loc);
            }
        } while ((cp = cp->nextp) != NULL);
    }

    /* 9. Namelists -> pir_decls_file */
    if (namelists) {
        emit_proc_namelists(namelists = revchain(namelists));
        frchain(&namelists);
    }

    /* 10. Static I/O blocks -> pir_decls_file */
    emit_proc_ioblocks();
}

/* Emit procedure signature & register parameter locals with aggressive `noalias` */
static void emit_proc_header(int pclass, const char *storage) {
    chainp lengths, args;
    int add_n = (nentry > 1);
    const char *noalias_str = pir_use_noalias ? " noalias" : "";
    StrList ptys = {NULL, 0, 0};
    char full_name[96];
    const char *ret_ty;
    const char *ftn_ty = pir_ftnlen_ty();
    const char *ftn_sext = pir_is_signext_ty(ftn_ty) ? " signext" : "";

    P.proc_class = pclass;
    P.is_multi_entry = add_n;
    P.is_multitype = multitype;
    P.ret_ftype = proctype;

    if (pclass == CLMAIN) {
        snprintf(full_name, sizeof(full_name), "%s", storage);
        ret_ty = "i32";
    } else {
        if (add_n)
            snprintf(full_name, sizeof(full_name), "%s0_", storage);
        else
            snprintf(full_name, sizeof(full_name), "%s", storage);
        ret_ty = multitype ? "void" : pir_ret_ty(proctype, 0);
    }
    snprintf(P.proc_name, sizeof(P.proc_name), "%s", full_name);
    snprintf(P.ret_pir_ty, sizeof(P.ret_pir_ty), "%s", ret_ty);

    lengths = compute_char_lengths(entries, add_n);

    fprintf(P.out, ".proc %s@%s (", add_n ? "" : "export ", full_name);

    if (add_n) {
        PirLocal loc;
        fprintf(P.out, "%%n__: i32 signext");
        strlist_push(&ptys, "i32");
        memset(&loc, 0, sizeof(loc));
        strcpy(loc.name, "n__");
        loc.kind = LOC_PARAM_VAL;
        strcpy(loc.pir_ref, "%n__");
        strcpy(loc.pir_ty, "i32");
        add_local(&loc);
    }

    if (multitype) {
        fprintf(P.out, "%s%%ret_val: ptr%s", ptys.len ? ", " : "", noalias_str);
        strlist_push(&ptys, "ptr");
    } else if (ONEOF(proctype, MSKCOMPLEX | MSKCHAR)) {
        PirLocal loc;
        fprintf(P.out, "%s%%ret_val: ptr%s", ptys.len ? ", " : "", noalias_str);
        strlist_push(&ptys, "ptr");
        memset(&loc, 0, sizeof(loc));
        strcpy(loc.name, "ret_val");
        loc.kind = LOC_PARAM_SCALAR;
        loc.ftype = proctype;
        strcpy(loc.pir_ref, "%ret_val");
        add_local(&loc);

        if (proctype == TYCHAR) {
            PirLocal lloc;
            fprintf(P.out, ", %%ret_val_len: %s%s", ftn_ty, ftn_sext);
            strlist_push(&ptys, ftn_ty);
            memset(&lloc, 0, sizeof(lloc));
            strcpy(lloc.name, "ret_val_len");
            lloc.kind = LOC_PARAM_VAL;
            lloc.ftype = TYLONG;
            strcpy(lloc.pir_ref, "%ret_val_len");
            strcpy(lloc.pir_ty, ftn_ty);
            add_local(&lloc);
        }
    }

    args = add_n ? allargs : (entries ? entries->arglist : NULL);
    for (; args; args = args->nextp) {
        Namep arg = (Namep)args->datap;
        PirLocal loc;
        if (!arg) continue;

        memset(&loc, 0, sizeof(loc));
        snprintf(loc.name, sizeof(loc.name), "%s", arg->cvarname);
        loc.np = arg;
        loc.ftype = arg->vtype;

        if (arg->vclass == CLPROC) {
            /* Dummy procedure pointer (not data -> no noalias) */
            fprintf(P.out, "%s%%a_%s: ptr", ptys.len ? ", " : "", arg->cvarname);
            strlist_push(&ptys, "ptr");
            loc.kind = LOC_PARAM_PROC;
            snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%a_%s", arg->cvarname);
        } else {
            /* Fortran data dummy argument -> aggressive ptr noalias per F77 §15.9.3.6! */
            fprintf(P.out, "%s%%a_%s: ptr%s", ptys.len ? ", " : "", arg->cvarname, noalias_str);
            strlist_push(&ptys, "ptr");
            if (arg->vdim) {
                loc.kind = LOC_PARAM_ARRAY;
                snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%pa_%s", arg->cvarname);
            } else {
                loc.kind = LOC_PARAM_SCALAR;
                snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%a_%s", arg->cvarname);
            }
        }
        add_local(&loc);
    }

    for (args = lengths; args; args = args->nextp) {
        Namep carg = (Namep)args->datap;
        char *lname = new_arg_length(carg);
        PirLocal loc;
        fprintf(P.out, "%s%%l_%s: %s%s", ptys.len ? ", " : "", lname, ftn_ty, ftn_sext);
        strlist_push(&ptys, ftn_ty);

        memset(&loc, 0, sizeof(loc));
        snprintf(loc.name, sizeof(loc.name), "%s", lname);
        loc.kind = LOC_PARAM_VAL;
        loc.ftype = TYLONG;
        snprintf(loc.pir_ref, sizeof(loc.pir_ref), "%%l_%s", lname);
        snprintf(loc.pir_ty, sizeof(loc.pir_ty), "%s", ftn_ty);
        add_local(&loc);
    }

    fprintf(P.out, ") : %s, cc \"c\"%s, nounwind\n",
            ret_ty, pir_is_signext_ty(ret_ty) ? ", signext" : "");
    fprintf(P.out, "entry:\n");

    record_defined_proc(full_name, ret_ty, ptys.len, ptys.items);
    free(ptys.items);
    frchain(&lengths);

    emit_proc_decls_and_allocas();
}

/* Emit exported entry-point wrappers when a subprogram has ENTRY statements */
void pir_emit_entry_wrappers(FILE *out) {
    char base[112];
    struct Entrypoint *e = entries;
    Namep *A, *Ae, *Ae1, **Alp, *a, **a1, np;
    chainp args, lengths;
    int i, k, mt, nL, type;
    const char *noalias_str = pir_use_noalias ? " noalias" : "";
    const char *ftn_ty = pir_ftnlen_ty();
    const char *ftn_sext = pir_is_signext_ty(ftn_ty) ? " signext" : "";

    if (!e || !e->enamep) return;

    nL = (nallargs + nallchargs) * (int)sizeof(Namep *);
    if (!nL) nL = 8;
    A = (Namep *)ckalloc(nL + nallargs * (int)sizeof(Namep **));
    Ae = A + nallargs;
    Alp = (Namep **)(Ae1 = Ae + nallchargs);
    i = k = 0;
    for (a1 = Alp, args = allargs; args; a1++, args = args->nextp) {
        np = (Namep)args->datap;
        if (np->vtype == TYCHAR && np->vclass != CLPROC)
            *a1 = &Ae[i++];
    }

    mt = multitype;
    snprintf(base, sizeof(base), "%s0_", e->enamep->cvarname);

    do {
        StrList ptys = {NULL, 0, 0};
        const char *wret;
        const char *bret;

        np = e->enamep;
        type = np->vtype;
        lengths = compute_char_lengths(e, 0);
        wret = pir_ret_ty(type, 0);
        bret = mt ? "void" : pir_ret_ty(proctype, 0);

        fprintf(out, "\n.proc export @%s (", np->cvarname);
        if (ONEOF(type, MSKCOMPLEX | MSKCHAR)) {
            fprintf(out, "%%ret_val: ptr%s", noalias_str);
            strlist_push(&ptys, "ptr");
            if (type == TYCHAR) {
                fprintf(out, ", %%ret_val_len: %s%s", ftn_ty, ftn_sext);
                strlist_push(&ptys, ftn_ty);
            }
        }
        for (args = e->arglist; args; args = args->nextp) {
            Namep ap = (Namep)args->datap;
            if (!ap) continue;
            fprintf(out, "%s%%a_%s: ptr%s", ptys.len ? ", " : "", ap->cvarname,
                    ap->vclass == CLPROC ? "" : noalias_str);
            strlist_push(&ptys, "ptr");
        }
        for (args = lengths; args; args = args->nextp) {
            Namep carg = (Namep)args->datap;
            char *lname = new_arg_length(carg);
            fprintf(out, "%s%%l_%s: %s%s", ptys.len ? ", " : "", lname, ftn_ty, ftn_sext);
            strlist_push(&ptys, ftn_ty);
        }
        fprintf(out, ") : %s, cc \"c\"%s, nounwind\nentry:\n",
                wret, pir_is_signext_ty(wret) ? ", signext" : "");
        record_defined_proc(np->cvarname, wret, ptys.len, ptys.items);
        free(ptys.items);
        frchain(&lengths);

        if (mt) {
            fprintf(out, "    %%rv_u = alloca @F77Multitype\n");
        }

        if (!mt && strcmp(bret, "void") != 0)
            fprintf(out, "    %%res = call @%s (%d", base, k);
        else if (mt)
            fprintf(out, "    call @%s (%d, %%rv_u", base, k);
        else if (ISCOMPLEX(type))
            fprintf(out, "    call @%s (%d, %%ret_val", base, k);
        else if (type == TYCHAR)
            fprintf(out, "    call @%s (%d, %%ret_val, %%ret_val_len", base, k);
        else
            fprintf(out, "    call @%s (%d", base, k);
        k++;

        memset((char *)A, 0, (size_t)nL);
        for (args = e->arglist; args; args = args->nextp) {
            np = (Namep)args->datap;
            A[np->argno] = np;
            if (np->vtype == TYCHAR && np->vclass != CLPROC)
                *Alp[np->argno] = np;
        }
        for (a = A; a < Ae; a++) {
            if ((np = *a) != NULL)
                fprintf(out, ", %%a_%s", np->cvarname);
            else
                fprintf(out, ", null");
        }
        for (; a < Ae1; a++) {
            if ((np = *a) != NULL)
                fprintf(out, ", %%l_%s", new_arg_length(np));
            else
                fprintf(out, ", 0");
        }
        fprintf(out, ") [nounwind]\n");

        if (mt) {
            if (type == TYCOMPLEX) {
                fprintf(out, "    memcpy %%ret_val, %%rv_u, 8, align %d\n    ret\n",
                        pir_type_align(TYCOMPLEX));
            } else if (type == TYDCOMPLEX) {
                fprintf(out, "    memcpy %%ret_val, %%rv_u, 16, align %d\n    ret\n",
                        pir_type_align(TYDCOMPLEX));
            } else if (strcmp(wret, "void") != 0) {
                const char *sty = pir_scalar_ty(type);
                if (strcmp(sty, wret) != 0) {
                    fprintf(out, "    %%rv0 = load.%s %%rv_u, align %d\n",
                            sty, pir_scalar_align(sty));
                    fprintf(out, "    %%rv = fpext.%s %%rv0\n    ret %%rv\n", wret);
                } else {
                    fprintf(out, "    %%rv = load.%s %%rv_u, align %d\n    ret %%rv\n",
                            sty, pir_scalar_align(sty));
                }
            } else {
                fprintf(out, "    ret\n");
            }
        } else if (strcmp(wret, "void") != 0) {
            fprintf(out, "    ret %%res\n");
        } else {
            fprintf(out, "    ret\n");
        }
        fprintf(out, ".endproc\n");
    } while ((e = e->entnextp) != NULL);

    free((char *)A);
}

/* =========================================================================
 * Pass 1 Intermediate File Reader (reads P1_* tokens and emits PIR)
 * ========================================================================= */

static int get_p1_token(FILE *infile) {
    int tok = P1_UNKNOWN;
    int rc = fscanf(infile, "%d", &tok);
    if (rc == EOF)
        return P1_EOF;
    if (rc != 1)
        Fatal("pir_emit: corrupt P1 stream");
    if (getc(infile) != '\n')
        getc(infile);
    return tok;
}

static int p1gets(FILE *fp, char *str, int size) {
    int c;
    if (!str || size <= 0) return 0;
    if ((c = getc(fp)) != ' ')
        ungetc(c, fp);
    if (fgets(str, size, fp)) {
        size_t len;
        str[size - 1] = '\0';
        len = strlen(str);
        if (len > 0 && str[len - 1] == '\n') {
            str[len - 1] = '\0';
        } else {
            int ch;
            while ((ch = getc(fp)) != '\n' && ch != EOF)
                ;
        }
        return 1;
    }
    return feof(fp) ? EOF : 0;
}

static int p1getd(FILE *fp, long *res) { return fscanf(fp, "%ld", res); }
static int p1geta(FILE *fp, Addr *res) { return fscanf(fp, Addrfmt, res); }

static int p1getf(FILE *fp, char **res) {
    char buf[1324];
    int k = fscanf(fp, "%1323s", buf);
    if (k < 1) return EOF;
    *res = strcpy(mem((int)strlen(buf) + 1, 0), buf);
    return k;
}

static int p1getn(FILE *fp, int count, char **res) {
    char *bufptr = (char *)ckalloc(count);
    if (res) *res = bufptr;
    for (; !feof(fp) && count > 0; count--)
        *bufptr++ = (char)getc(fp);
    return feof(fp) ? EOF : 1;
}

static int p1get_const(FILE *infile, int type, Constp *resultp) {
    int status;
    Addr a;
    Constp result = NULL;

    if (type != TYCHAR) {
        *resultp = result = ALLOC(Constblock);
        result->tag = TCONST;
        result->vtype = (field)type;
    }

    switch (type) {
        case TYINT1:
        case TYSHORT:
        case TYLONG:
        case TYLOGICAL:
        case TYLOGICAL1:
        case TYLOGICAL2:
            status = p1getd(infile, &result->Const.ci);
            break;
#if defined(TYQUAD) && !defined(NO_LONG_LONG)
        case TYQUAD:
            status = fscanf(infile, "%llx", (unsigned long long *)&result->Const.cq);
            break;
#endif
        case TYREAL:
        case TYDREAL:
            status = p1getf(infile, &result->Const.cds[0]);
            result->vstg = 1;
            break;
        case TYCOMPLEX:
        case TYDCOMPLEX:
            status = p1getf(infile, &result->Const.cds[0]);
            if (status && status != EOF)
                status = p1getf(infile, &result->Const.cds[1]);
            result->vstg = 1;
            break;
        case TYCHAR:
            status = fscanf(infile, Addrfmt, &a);
            *resultp = (Constp)a;
            break;
        default:
            erri("p1get_const: bad constant type '%d'", type);
            status = 0;
            break;
    }
    return status;
}

static expptr read_p1_item(FILE *infile);

static expptr read_p1_expr(FILE *infile) {
    long opcode = 0, type = 0;
    expptr result;
    if (p1getd(infile, &opcode) <= 0) return ENULL;
    if (p1getd(infile, &type) <= 0) return ENULL;
    if (opcode == 0) return ENULL;

    result = (expptr)ALLOC(Exprblock);
    result->tag = TEXPR;
    result->exprblock.opcode = (unsigned int)opcode;
    result->exprblock.vtype = (field)type;
    result->exprblock.vleng = read_p1_item(infile);
    result->exprblock.leftp = read_p1_item(infile);
    if (!is_unary_op((unsigned int)opcode))
        result->exprblock.rightp = read_p1_item(infile);
    return result;
}

static expptr read_p1_addr(FILE *infile) {
    Addrp addrp = NULL;
    int status;
    status = p1getn(infile, (int)sizeof(struct Addrblock), (char **)&addrp);
    if (status == EOF || !addrp) return ENULL;
    addrp->vleng = read_p1_item(infile);
    addrp->memoffset = read_p1_item(infile);
    if (addrp->uname_tag == UNAM_NAME)
        addrp->user.name->visused = 1;
    if (addrp->Field) {
        /* Field string pointer was serialized in Addrblock ("r" or "i") */
    }
    return (expptr)addrp;
}

static expptr read_p1_list(FILE *infile) {
    long tag = 0, type = 0, count = 0;
    expptr result;
    chainp ptr;

    if (p1getd(infile, &tag) <= 0) return ENULL;
    if (p1getd(infile, &type) <= 0) return ENULL;
    if (p1getd(infile, &count) <= 0) return ENULL;

    result = (expptr)ALLOC(Listblock);
    result->tag = (field)tag;
    result->listblock.vtype = (field)type;
    if (count > 0) {
        count--;
        ptr = result->listblock.listp = mkchain((char *)read_p1_item(infile), CHNULL);
        while (count-- > 0) {
            ptr->nextp = mkchain((char *)read_p1_item(infile), CHNULL);
            ptr = ptr->nextp;
        }
    }
    return result;
}

/* Read one P1 token: either executes a statement/control-flow directive and
 * returns NULL, or returns an expression tree (expptr). */
static expptr read_p1_item(FILE *infile) {
    int tok = get_p1_token(infile);
    switch (tok) {
        case P1_EOF:
            return ENULL;

        case P1_COMMENT:
        case P1_FORTRAN: {
            char buf[P1_STMTBUFSIZE];
            p1gets(infile, buf, (int)sizeof(buf));
            return ENULL;
        }
        case P1_SET_LINE: {
            long ln = 0;
            p1getd(infile, &ln);
            return ENULL;
        }
        case P1_FILENAME: {
            char fn[P1_FILENAME_MAX];
            p1gets(infile, fn, (int)sizeof(fn));
            return ENULL;
        }

        case P1_NAME_POINTER: {
            Addr a = 0;
            p1geta(infile, &a);
            return (expptr)a;
        }
        case P1_CONST: {
            long type = 0;
            Constp cp = NULL;
            if (p1getd(infile, &type) > 0)
                p1get_const(infile, (int)type, &cp);
            return (expptr)cp;
        }
        case P1_EXPR:
            return read_p1_expr(infile);

        case P1_IDENT: {
            Addrp ap = ALLOC(Addrblock);
            long vtype = 0, vstg = 0;
            ap->tag = TADDR;
            ap->uname_tag = UNAM_IDENT;
            p1getd(infile, &vtype);
            p1getd(infile, &vstg);
            p1gets(infile, ap->user.ident, IDENT_LEN + 1);
            ap->vtype = (field)vtype;
            ap->vstg = (field)vstg;
            return (expptr)ap;
        }
        case P1_CHARP: {
            Addrp ap = ALLOC(Addrblock);
            long vtype = 0, vstg = 0;
            char buf[256];
            ap->tag = TADDR;
            ap->uname_tag = UNAM_CHARP;
            p1getd(infile, &vtype);
            p1getd(infile, &vstg);
            p1gets(infile, buf, (int)sizeof(buf));
            ap->user.Charp = copys(buf);
            ap->vtype = (field)vtype;
            ap->vstg = (field)vstg;
            return (expptr)ap;
        }
        case P1_EXTERN: {
            Addrp ap = ALLOC(Addrblock);
            long memno = 0;
            ap->tag = TADDR;
            ap->uname_tag = UNAM_EXTERN;
            ap->vstg = STGEXT;
            p1getd(infile, &memno);
            ap->memno = memno;
            ap->vtype = extsymtab[memno].extype;
            return (expptr)ap;
        }
        case P1_LITERAL: {
            long memno = 0;
            struct Literal *litp, *lastlit = litpool + nliterals;
            Addrp ap = ALLOC(Addrblock);
            p1getd(infile, &memno);
            ap->tag = TADDR;
            ap->uname_tag = UNAM_CONST;
            ap->vstg = STGMEMNO;
            ap->memno = memno;
            for (litp = litpool; litp < lastlit; ++litp) {
                if (litp->litnum == memno) {
                    ap->vtype = litp->littype;
                    break;
                }
            }
            return (expptr)ap;
        }
        case P1_ADDR:
            return read_p1_addr(infile);

        case P1_LIST:
            return read_p1_list(infile);

        case P1_HEAD: {
            long pclass = 0;
            char storage[256];
            storage[0] = '\0';
            p1getd(infile, &pclass);
            p1gets(infile, storage, (int)sizeof(storage));
            if (pclass == CLPROC || pclass == CLMAIN) {
                emit_proc_header((int)pclass, storage);
            } else if (pclass == CLBLOCK) {
                P.proc_class = CLBLOCK;
            }
            return ENULL;
        }

        case P1_PROCODE:
            procode(P.out);
            return ENULL;

        case P1_LABEL: {
            long lab = 0;
            char lbl[32];
            p1getd(infile, &lab);
            if (lab >= 0) {
                struct Labelblock *lp = &labeltab[lab];
                if (!lp->labused || lp->labtype == LABFORMAT) return ENULL;
                format_user_label(lbl, sizeof(lbl), (long)lp->stateno);
            } else {
                format_user_label(lbl, sizeof(lbl), lab);
            }
            emit_open_label(lbl);
            return ENULL;
        }

        case P1_GOTO: {
            long stateno = 0;
            char lbl[32];
            p1getd(infile, &stateno);
            format_user_label(lbl, sizeof(lbl), stateno);
            ensure_block_open();
            fprintf(P.out, "    jmp %s\n", lbl);
            P.blk_terminated = 1;
            return ENULL;
        }

        case P1_IF: {
            expptr cond = read_p1_item(infile);
            PirVal b = emit_to_bool_i8(emit_rvalue(cond));
            int then_lbl = new_lbl_id();
            int next_lbl = new_lbl_id();
            int end_lbl = new_lbl_id();
            PirCtrlFrame *f = ctrl_push();
            f->kind = CTRL_IF;
            f->next_lbl = next_lbl;
            f->end_lbl = end_lbl;
            f->has_else = 0;
            f->inc_expr = NULL;
            ensure_block_open();
            fprintf(P.out, "    br %s, bb_%d, bb_%d\n", b.text, then_lbl, next_lbl);
            P.blk_terminated = 1;
            emit_open_internal_lbl(then_lbl);
            frexpr(cond);
            return ENULL;
        }

        case P1_ELSEIFSTART: {
            if (ei_next < ei_last && *ei_next++) {
                /* Complicated ELSE IF condition: acts like P1_ELSE followed by nested P1_IF */
                if (P.ctrl_top <= 0) return ENULL;
                {
                    PirCtrlFrame *f = &P.ctrl[P.ctrl_top - 1];
                    if (!P.blk_terminated) {
                        fprintf(P.out, "    jmp bb_%d\n", f->end_lbl);
                        P.blk_terminated = 1;
                    }
                    emit_open_internal_lbl(f->next_lbl);
                    f->has_else = 1;
                }
            }
            return ENULL;
        }

        case P1_ELIF: {
            expptr cond = read_p1_item(infile);
            if (P.ctrl_top <= 0) {
                frexpr(cond);
                return ENULL;
            }
            {
                PirCtrlFrame *f = &P.ctrl[P.ctrl_top - 1];
                int then_lbl = new_lbl_id();
                int new_next = new_lbl_id();
                PirVal b;

                if (!P.blk_terminated) {
                    fprintf(P.out, "    jmp bb_%d\n", f->end_lbl);
                    P.blk_terminated = 1;
                }
                emit_open_internal_lbl(f->next_lbl);
                b = emit_to_bool_i8(emit_rvalue(cond));
                ensure_block_open();
                fprintf(P.out, "    br %s, bb_%d, bb_%d\n", b.text, then_lbl, new_next);
                P.blk_terminated = 1;
                f->next_lbl = new_next;
                emit_open_internal_lbl(then_lbl);
                frexpr(cond);
            }
            return ENULL;
        }

        case P1_ELSE: {
            if (P.ctrl_top <= 0) return ENULL;
            {
                PirCtrlFrame *f = &P.ctrl[P.ctrl_top - 1];
                if (!P.blk_terminated) {
                    fprintf(P.out, "    jmp bb_%d\n", f->end_lbl);
                    P.blk_terminated = 1;
                }
                emit_open_internal_lbl(f->next_lbl);
                f->has_else = 1;
            }
            return ENULL;
        }

        case P1_ENDIF:
        case P1_ENDELSE: {
            if (P.ctrl_top <= 0) return ENULL;
            {
                PirCtrlFrame *f = &P.ctrl[--P.ctrl_top];
                if (!P.blk_terminated) {
                    fprintf(P.out, "    jmp bb_%d\n", f->end_lbl);
                    P.blk_terminated = 1;
                }
                if (!f->has_else) {
                    emit_open_internal_lbl(f->next_lbl);
                    fprintf(P.out, "    jmp bb_%d\n", f->end_lbl);
                    P.blk_terminated = 1;
                }
                emit_open_internal_lbl(f->end_lbl);
            }
            return ENULL;
        }

        case P1_FOR: {
            expptr init = read_p1_item(infile);
            expptr test = read_p1_item(infile);
            expptr inc = read_p1_item(infile);
            int cond_lbl = new_lbl_id();
            int body_lbl = new_lbl_id();
            int end_lbl = new_lbl_id();
            PirCtrlFrame *f;

            if (init) emit_stmt_and_free(init);

            emit_open_internal_lbl(cond_lbl);
            if (test) {
                PirVal b = emit_to_bool_i8(emit_rvalue(test));
                ensure_block_open();
                fprintf(P.out, "    br %s, bb_%d, bb_%d\n", b.text, body_lbl, end_lbl);
                P.blk_terminated = 1;
                frexpr(test);
            } else {
                fprintf(P.out, "    jmp bb_%d\n", body_lbl);
                P.blk_terminated = 1;
            }

            emit_open_internal_lbl(body_lbl);
            f = ctrl_push();
            f->kind = CTRL_FOR;
            f->cond_lbl = cond_lbl;
            f->end_lbl = end_lbl;
            f->inc_expr = inc;
            return ENULL;
        }

        case P1_WHILE1START: {
            int cond_lbl = new_lbl_id();
            int end_lbl = new_lbl_id();
            PirCtrlFrame *f = ctrl_push();
            emit_open_internal_lbl(cond_lbl);
            f->kind = CTRL_WHILE;
            f->cond_lbl = cond_lbl;
            f->end_lbl = end_lbl;
            f->inc_expr = NULL;
            return ENULL;
        }

        case P1_WHILE2START: {
            expptr test = read_p1_item(infile);
            if (P.ctrl_top <= 0) {
                frexpr(test);
                return ENULL;
            }
            {
                PirCtrlFrame *f = &P.ctrl[P.ctrl_top - 1];
                int body_lbl = new_lbl_id();
                PirVal b = emit_to_bool_i8(emit_rvalue(test));
                if (wh_next) wh_next++;
                ensure_block_open();
                fprintf(P.out, "    br %s, bb_%d, bb_%d\n", b.text, body_lbl, f->end_lbl);
                P.blk_terminated = 1;
                emit_open_internal_lbl(body_lbl);
                frexpr(test);
            }
            return ENULL;
        }

        case P1_ENDFOR: {
            if (P.ctrl_top <= 0) return ENULL;
            {
                PirCtrlFrame *f = &P.ctrl[--P.ctrl_top];
                if (f->kind == CTRL_FOR && f->inc_expr) {
                    if (!P.blk_terminated)
                        emit_stmt_and_free(f->inc_expr);
                    else
                        frexpr(f->inc_expr);
                    f->inc_expr = NULL;
                }
                if (!P.blk_terminated) {
                    fprintf(P.out, "    jmp bb_%d\n", f->cond_lbl);
                    P.blk_terminated = 1;
                }
                emit_open_internal_lbl(f->end_lbl);
            }
            return ENULL;
        }

        case P1_COMP_GOTO: {
            expptr idx_e = read_p1_item(infile);
            expptr lab_list = read_p1_item(infile);
            PirVal raw_iv = emit_rvalue(idx_e);
            const char *sw_ty = (strcmp(raw_iv.ty, "i64") == 0) ? "i64" : "i32";
            PirVal iv = emit_cast(raw_iv, sw_ty);
            int def_lbl = new_lbl_id();
            int i = 1;
            chainp elts;

            ensure_block_open();
            fprintf(P.out, "    switch.%s %s, bb_%d\n", sw_ty, iv.text, def_lbl);
            if (lab_list && lab_list->tag == TLIST) {
                for (elts = lab_list->listblock.listp; elts; elts = elts->nextp, i++) {
                    expptr le = (expptr)elts->datap;
                    if (le && ISICON(le)) {
                        char lbl[32];
                        format_user_label(lbl, sizeof(lbl), (long)const_int_val(&le->constblock));
                        fprintf(P.out, "        .case %d, %s\n", i, lbl);
                    }
                }
            }
            fprintf(P.out, "    .endswitch\n");
            P.blk_terminated = 1;
            emit_open_internal_lbl(def_lbl);
            frexpr(idx_e);
            frexpr(lab_list);
            return ENULL;
        }

        case P1_ASGOTO: {
            expptr expr = read_p1_item(infile);
            PirVal iv = emit_cast(emit_rvalue(expr), "i32");
            Namep namep = NULL;
            int def_lbl = new_lbl_id();
            int k = 0;
            chainp val;

            if (expr && expr->tag == TNAME)
                namep = &expr->nameblock;
            else if (expr && expr->tag == TEXPR && expr->exprblock.opcode == OPWHATSIN &&
                     expr->exprblock.leftp && expr->exprblock.leftp->tag == TNAME)
                namep = &expr->exprblock.leftp->nameblock;
            else if (expr && expr->tag == TADDR && expr->addrblock.uname_tag == UNAM_NAME)
                namep = expr->addrblock.user.name;

            ensure_block_open();
            fprintf(P.out, "    switch.i32 %s, bb_%d\n", iv.text, def_lbl);
            if (namep) {
                for (val = namep->varxptr.assigned_values; val; val = val->nextp, k++) {
                    long stno = (long)(Addr)val->datap;
                    struct Labelblock *lp;
                    for (lp = labeltab; lp < highlabtab; ++lp) {
                        if ((long)lp->stateno == stno) break;
                    }
                    if (lp < highlabtab && lp->labtype != LABFORMAT && lp->labdefined) {
                        char lbl[32];
                        format_user_label(lbl, sizeof(lbl), stno);
                        fprintf(P.out, "        .case %d, %s\n", k, lbl);
                    }
                }
            }
            fprintf(P.out, "    .endswitch\n");
            P.blk_terminated = 1;
            emit_open_internal_lbl(def_lbl);
            frexpr(expr);
            return ENULL;
        }

        case P1_SUBR_RET: {
            expptr retval = read_p1_item(infile);
            if (strcmp(P.ret_pir_ty, "void") == 0) {
                if (retval) frexpr(retval);
                ensure_block_open();
                fprintf(P.out, "    ret\n");
            } else if (retval) {
                PirVal rv = emit_cast(emit_rvalue(retval), P.ret_pir_ty);
                ensure_block_open();
                fprintf(P.out, "    ret %s\n", rv.text);
                frexpr(retval);
            } else {
                ensure_block_open();
                if (pir_is_fp_ty(P.ret_pir_ty))
                    fprintf(P.out, "    ret 0.0\n");
                else if (strcmp(P.ret_pir_ty, "ptr") == 0)
                    fprintf(P.out, "    ret null\n");
                else
                    fprintf(P.out, "    ret 0\n");
            }
            P.blk_terminated = 1;
            return ENULL;
        }

        default:
            erri("pir_emit: unknown P1 token %d", tok);
            return ENULL;
    }
}

void start_formatting(void) {
    FILE *infile;
    Extsym *ext;

    pir_proc_seq++;
    proc_reset(c_file);
    ei_next = ei_first;
    wh_next = wh_first;

    fclose(pass1_file);
    if ((infile = fopen(p1_file, binread)) == NULL)
        Fatal("start_formatting: couldn't open intermediate file");

    while (!feof(infile)) {
        expptr e = read_p1_item(infile);
        if (e) emit_stmt_and_free(e);
    }
    fclose(infile);

    /* Close procedure */
    if (P.proc_name[0]) {
        if (!P.blk_terminated) {
            if (strcmp(P.ret_pir_ty, "void") == 0) {
                fprintf(P.out, "    ret\n");
            } else if (P.proc_class == CLMAIN || P.ret_ftype == TYSUBR) {
                fprintf(P.out, "    ret 0\n");
            } else {
                PirLocal *rvl = find_local_by_name("ret_val");
                if (rvl && rvl->kind == LOC_ALLOCA_SCALAR) {
                    PirVal rv = new_tmp_val(rvl->pir_ty);
                    fprintf(P.out, "    %s = load.%s %s, align %d\n",
                            rv.text, rvl->pir_ty, rvl->pir_ref, pir_scalar_align(rvl->pir_ty));
                    rv = emit_cast(rv, P.ret_pir_ty);
                    fprintf(P.out, "    ret %s\n", rv.text);
                } else if (pir_is_fp_ty(P.ret_pir_ty)) {
                    fprintf(P.out, "    ret 0.0\n");
                } else {
                    fprintf(P.out, "    ret 0\n");
                }
            }
        }
        fprintf(P.out, ".endproc\n\n");
    }

    /* Reset COMMON per-proc tracking */
    for (ext = extsymtab; ext < nextext; ext++) {
        if (ext->extstg == STGCOMMON && ext->used_here) {
            ext->used_here = 0;
            ext->extp = CHNULL;
        }
    }

    scrub(p1_file);
    if ((pass1_file = fopen(p1_file, binwrite)) == NULL)
        err("start_formatting: couldn't reopen pass1 file");
}
