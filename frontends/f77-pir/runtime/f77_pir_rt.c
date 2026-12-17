/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * f77_pir_rt.c -- Clean, self-contained C99 runtime library for f77-pir.
 *
 * Implements the f2c/Fortran 77 runtime ABI:
 *   - Program entry (main -> MAIN__), STOP, PAUSE, bounds check (s_rnge)
 *   - Character ops (s_copy, s_cat, s_cmp, i_len, h_len, i_indx, h_indx, l_*)
 *   - Exponentiation (pow_ii, pow_hh, pow_qq, pow_ri, pow_di, pow_dd, pow_ci, pow_zi, pow_zz)
 *   - Complex & math intrinsics (c_div, z_div, c_abs, z_abs, c_*, z_*, r_*, d_*, i_*, h_*)
 *   - Bit intrinsics (lbit_bits, lbit_shift, lbit_cshift, qbit_*)
 *   - Fortran 77 I/O: list-directed, formatted (FORMAT engine), internal files,
 *     sequential unformatted, OPEN/CLOSE/REWIND/BACKSPACE/ENDFILE/INQUIRE.
 */

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t ftnint;
typedef int32_t ftnlen;
typedef int32_t ftnflag;
typedef int16_t shortint;
typedef int8_t  integer1;
typedef int64_t longint;

typedef struct { float r, i; } F77Complex;
typedef struct { double r, i; } F77DComplex;

typedef struct {
    ftnflag cierr;
    ftnint  ciunit;
    ftnflag ciend;
    char   *cifmt;
    ftnint  cirec;
} cilist;

typedef struct {
    ftnflag icierr;
    char   *iciunit;
    ftnflag iciend;
    char   *icifmt;
    ftnint  icirlen;
    ftnint  icirnum;
} icilist;

typedef struct {
    ftnflag oerr;
    ftnint  ounit;
    char   *ofnm;
    ftnlen  ofnmlen;
    char   *osta;
    char   *oacc;
    char   *ofm;
    ftnint  orl;
    char   *oblnk;
} olist;

typedef struct {
    ftnflag cerr;
    ftnint  cunit;
    char   *csta;
} cllist;

typedef struct {
    ftnflag aerr;
    ftnint  aunit;
} alist;

typedef struct {
    ftnflag inerr;
    ftnint  inunit;
    char   *infile;
    ftnlen  infilen;
    ftnint *inex;
    ftnint *inopen;
    ftnint *innum;
    ftnint *innamed;
    char   *inname;
    ftnlen  innamlen;
    char   *inacc;
    ftnlen  inacclen;
    char   *inseq;
    ftnlen  inseqlen;
    char   *indir;
    ftnlen  indirlen;
    char   *infmt;
    ftnlen  infmtlen;
    char   *inform;
    ftnint  informlen;
    char   *inunf;
    ftnlen  inunflen;
    ftnint *inrecl;
    ftnint *innrec;
    char   *inblank;
    ftnlen  inblanklen;
} inlist;

/* =========================================================================
 * Program Entry & Control
 * ========================================================================= */

extern int MAIN__(void);

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    MAIN__();
    fflush(stdout);
    fflush(stderr);
    return 0;
}

void s_stop(const char *s, ftnlen n) {
    fflush(stdout);
    if (s && n > 0) {
        ftnlen k = n;
        while (k > 0 && s[k - 1] == ' ') k--;
        if (k > 0) {
            fprintf(stderr, "STOP ");
            fwrite(s, 1, (size_t)k, stderr);
            fputc('\n', stderr);
        }
    }
    fflush(stderr);
    exit(0);
}

int s_paus(const char *s, ftnlen n) {
    fflush(stdout);
    if (s && n > 0) {
        fprintf(stderr, "PAUSE ");
        fwrite(s, 1, (size_t)n, stderr);
        fputc('\n', stderr);
    }
    return 0;
}

ftnint s_rnge(const char *varn, ftnint offset, const char *procn, ftnint line) {
    fprintf(stderr, "Subscript out of range on file line %d, procedure %s.\n"
                    "Attempt to access element %d of variable %s.\n",
            (int)line, procn ? procn : "?", (int)offset + 1, varn ? varn : "?");
    fflush(stderr);
    exit(1);
}

/* =========================================================================
 * Character Operations
 * ========================================================================= */

void s_copy(char *a, const char *b, ftnlen la, ftnlen lb) {
    if (la <= 0) return;
    ftnlen copy_len = (la < lb) ? la : lb;
    if (copy_len > 0 && b) {
        memmove(a, b, (size_t)copy_len);
    } else {
        copy_len = 0;
    }
    if (la > copy_len) {
        memset(a + copy_len, ' ', (size_t)(la - copy_len));
    }
}

void s_cat(char *lp, char *rpp[], const ftnint rnp[], const ftnint *np, ftnlen ll) {
    ftnint n = np ? *np : 0;
    char *tmp = NULL;
    char *dst = lp;
    ftnlen rem = ll;
    ftnint i;

    if (ll <= 0) return;

    /* Check for potential overlap between lp and any source */
    for (i = 0; i < n; i++) {
        const char *sp = rpp[i];
        ftnlen sl = rnp[i];
        if (sp && sl > 0 && !(sp + sl <= lp || lp + ll <= sp)) {
            tmp = (char *)malloc((size_t)ll);
            if (!tmp) {
                fprintf(stderr, "f77rt: out of memory in s_cat\n");
                exit(1);
            }
            dst = tmp;
            break;
        }
    }

    for (i = 0; i < n && rem > 0; i++) {
        ftnlen sl = rnp[i];
        if (sl <= 0) continue;
        if (sl > rem) sl = rem;
        memcpy(dst, rpp[i], (size_t)sl);
        dst += sl;
        rem -= sl;
    }
    if (rem > 0) {
        memset(dst, ' ', (size_t)rem);
    }

    if (tmp) {
        memcpy(lp, tmp, (size_t)ll);
        free(tmp);
    }
}

ftnint s_cmp(const char *a, const char *b, ftnlen la, ftnlen lb) {
    ftnlen n = (la < lb) ? la : lb;
    ftnlen i;
    for (i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) return (ca < cb) ? -1 : 1;
    }
    for (; i < la; i++) {
        unsigned char ca = (unsigned char)a[i];
        if (ca != (unsigned char)' ') return (ca < (unsigned char)' ') ? -1 : 1;
    }
    for (; i < lb; i++) {
        unsigned char cb = (unsigned char)b[i];
        if ((unsigned char)' ' != cb) return ((unsigned char)' ' < cb) ? -1 : 1;
    }
    return 0;
}

ftnint i_len(const char *s, ftnlen n) { (void)s; return n; }
shortint h_len(const char *s, ftnlen n) { (void)s; return (shortint)n; }

ftnint i_indx(const char *a, const char *b, ftnlen la, ftnlen lb) {
    ftnlen i;
    if (lb <= 0) return 1;
    if (la < lb) return 0;
    for (i = 0; i <= la - lb; i++) {
        if (memcmp(a + i, b, (size_t)lb) == 0)
            return i + 1;
    }
    return 0;
}

shortint h_indx(const char *a, const char *b, ftnlen la, ftnlen lb) {
    return (shortint)i_indx(a, b, la, lb);
}

ftnint l_ge(const char *a, const char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) >= 0; }
ftnint l_gt(const char *a, const char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) >  0; }
ftnint l_le(const char *a, const char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) <= 0; }
ftnint l_lt(const char *a, const char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) <  0; }
shortint hl_ge(const char *a, const char *b, ftnlen la, ftnlen lb) { return (shortint)(s_cmp(a, b, la, lb) >= 0); }
shortint hl_gt(const char *a, const char *b, ftnlen la, ftnlen lb) { return (shortint)(s_cmp(a, b, la, lb) >  0); }
shortint hl_le(const char *a, const char *b, ftnlen la, ftnlen lb) { return (shortint)(s_cmp(a, b, la, lb) <= 0); }
shortint hl_lt(const char *a, const char *b, ftnlen la, ftnlen lb) { return (shortint)(s_cmp(a, b, la, lb) <  0); }

/* =========================================================================
 * Power (**) Intrinsics
 * ========================================================================= */

ftnint pow_ii(const ftnint *ap, const ftnint *bp) {
    ftnint x = *ap;
    ftnint n = *bp;
    ftnint pow = 1;
    uint32_t u;
    if (n <= 0) {
        if (n == 0 || x == 1) return 1;
        if (x != -1) return 0;
        return (n & 1) ? -1 : 1;
    }
    u = (uint32_t)n;
    for (;;) {
        if (u & 1u) pow *= x;
        u >>= 1u;
        if (!u) break;
        x *= x;
    }
    return pow;
}

shortint pow_hh(const shortint *ap, const shortint *bp) {
    ftnint a = *ap, b = *bp;
    return (shortint)pow_ii(&a, &b);
}

longint pow_qq(const longint *ap, const longint *bp) {
    longint x = *ap;
    longint n = *bp;
    longint pow = 1;
    uint64_t u;
    if (n <= 0) {
        if (n == 0 || x == 1) return 1;
        if (x != -1) return 0;
        return (n & 1) ? -1 : 1;
    }
    u = (uint64_t)n;
    for (;;) {
        if (u & 1u) pow *= x;
        u >>= 1u;
        if (!u) break;
        x *= x;
    }
    return pow;
}

double pow_di(const double *ap, const ftnint *bp) {
    double x = *ap;
    ftnint n = *bp;
    double pow = 1.0;
    uint32_t u;
    if (n == 0) return 1.0;
    if (n < 0) {
        x = 1.0 / x;
        u = (uint32_t)(-(int64_t)n);
    } else {
        u = (uint32_t)n;
    }
    for (;;) {
        if (u & 1u) pow *= x;
        u >>= 1u;
        if (!u) break;
        x *= x;
    }
    return pow;
}

double pow_ri(const float *ap, const ftnint *bp) {
    double x = (double)(*ap);
    return pow_di(&x, bp);
}

double pow_dd(const double *ap, const double *bp) {
    return pow(*ap, *bp);
}

/* =========================================================================
 * Complex & Double Complex Arithmetic & Math
 * ========================================================================= */

void z_div(F77DComplex *c, const F77DComplex *a, const F77DComplex *b) {
    double ratio, den;
    double abr = fabs(b->r), abi = fabs(b->i);
    double ar = a->r, ai = a->i, br = b->r, bi = b->i;
    if (abr <= abi) {
        ratio = br / bi;
        den = bi * (1.0 + ratio * ratio);
        c->r = (ar * ratio + ai) / den;
        c->i = (ai * ratio - ar) / den;
    } else {
        ratio = bi / br;
        den = br * (1.0 + ratio * ratio);
        c->r = (ar + ai * ratio) / den;
        c->i = (ai - ar * ratio) / den;
    }
}

void c_div(F77Complex *c, const F77Complex *a, const F77Complex *b) {
    F77DComplex da = { (double)a->r, (double)a->i };
    F77DComplex db = { (double)b->r, (double)b->i };
    F77DComplex dc;
    z_div(&dc, &da, &db);
    c->r = (float)dc.r;
    c->i = (float)dc.i;
}

void pow_zi(F77DComplex *p, const F77DComplex *a, const ftnint *bp) {
    ftnint n = *bp;
    F77DComplex x = *a;
    F77DComplex q = { 1.0, 0.0 };
    uint32_t u;
    if (n == 0) { *p = q; return; }
    if (n < 0) {
        F77DComplex one = { 1.0, 0.0 };
        z_div(&x, &one, &x);
        u = (uint32_t)(-(int64_t)n);
    } else {
        u = (uint32_t)n;
    }
    for (;;) {
        if (u & 1u) {
            double qr = q.r * x.r - q.i * x.i;
            double qi = q.r * x.i + q.i * x.r;
            q.r = qr; q.i = qi;
        }
        u >>= 1u;
        if (!u) break;
        {
            double xr = x.r * x.r - x.i * x.i;
            double xi = 2.0 * x.r * x.i;
            x.r = xr; x.i = xi;
        }
    }
    *p = q;
}

void pow_ci(F77Complex *p, const F77Complex *a, const ftnint *bp) {
    F77DComplex da = { (double)a->r, (double)a->i };
    F77DComplex dp;
    pow_zi(&dp, &da, bp);
    p->r = (float)dp.r;
    p->i = (float)dp.i;
}

void pow_zz(F77DComplex *r, const F77DComplex *a, const F77DComplex *b) {
    double logr = log(hypot(a->r, a->i));
    double logi = atan2(a->i, a->r);
    double x = exp(logr * b->r - logi * b->i);
    double y = logr * b->i + logi * b->r;
    r->r = x * cos(y);
    r->i = x * sin(y);
}

double z_abs(const F77DComplex *z) { return hypot(z->r, z->i); }
double c_abs(const F77Complex *z)  { return hypot((double)z->r, (double)z->i); }

void r_cnjg(F77Complex *r, const F77Complex *z)   { r->r = z->r; r->i = -z->i; }
void d_cnjg(F77DComplex *r, const F77DComplex *z) { r->r = z->r; r->i = -z->i; }
double r_imag(const F77Complex *z)  { return (double)z->i; }
double d_imag(const F77DComplex *z) { return z->i; }

void z_sqrt(F77DComplex *r, const F77DComplex *z) {
    double mag = hypot(z->r, z->i);
    double zr = z->r, zi = z->i;
    if (mag == 0.0) {
        r->r = r->i = 0.0;
    } else if (zr > 0.0) {
        r->r = sqrt(0.5 * (mag + zr));
        r->i = zi / (2.0 * r->r);
    } else {
        r->i = sqrt(0.5 * (mag - zr));
        if (zi < 0.0) r->i = -r->i;
        r->r = zi / (2.0 * r->i);
    }
}

void c_sqrt(F77Complex *r, const F77Complex *z) {
    F77DComplex dz = { (double)z->r, (double)z->i }, dr;
    z_sqrt(&dr, &dz);
    r->r = (float)dr.r; r->i = (float)dr.i;
}

void z_exp(F77DComplex *r, const F77DComplex *z) {
    double expx = exp(z->r);
    double zi = z->i;
    r->r = expx * cos(zi);
    r->i = expx * sin(zi);
}

void c_exp(F77Complex *r, const F77Complex *z) {
    F77DComplex dz = { (double)z->r, (double)z->i }, dr;
    z_exp(&dr, &dz);
    r->r = (float)dr.r; r->i = (float)dr.i;
}

void z_log(F77DComplex *r, const F77DComplex *z) {
    double zr = z->r, zi = z->i;
    r->r = log(hypot(zr, zi));
    r->i = atan2(zi, zr);
}

void c_log(F77Complex *r, const F77Complex *z) {
    F77DComplex dz = { (double)z->r, (double)z->i }, dr;
    z_log(&dr, &dz);
    r->r = (float)dr.r; r->i = (float)dr.i;
}

void z_sin(F77DComplex *r, const F77DComplex *z) {
    double zr = z->r, zi = z->i;
    r->r = sin(zr) * cosh(zi);
    r->i = cos(zr) * sinh(zi);
}

void c_sin(F77Complex *r, const F77Complex *z) {
    F77DComplex dz = { (double)z->r, (double)z->i }, dr;
    z_sin(&dr, &dz);
    r->r = (float)dr.r; r->i = (float)dr.i;
}

void z_cos(F77DComplex *r, const F77DComplex *z) {
    double zr = z->r, zi = z->i;
    r->r = cos(zr) * cosh(zi);
    r->i = -sin(zr) * sinh(zi);
}

void c_cos(F77Complex *r, const F77Complex *z) {
    F77DComplex dz = { (double)z->r, (double)z->i }, dr;
    z_cos(&dr, &dz);
    r->r = (float)dr.r; r->i = (float)dr.i;
}

/* =========================================================================
 * Scalar Numeric Intrinsics
 * ========================================================================= */

double r_int(const float *x)  { return trunc((double)(*x)); }
double d_int(const double *x) { return trunc(*x); }
double r_nint(const float *x)  { return round((double)(*x)); }
double d_nint(const double *x) { return round(*x); }
ftnint i_nint(const float *x)  { return (ftnint)round((double)(*x)); }
ftnint i_dnnt(const double *x) { return (ftnint)round(*x); }
shortint h_nint(const float *x)  { return (shortint)round((double)(*x)); }
shortint h_dnnt(const double *x) { return (shortint)round(*x); }

double r_abs(const float *x)   { return fabs((double)(*x)); }
double d_abs(const double *x)  { return fabs(*x); }
ftnint i_abs(const ftnint *x)  { return (*x >= 0) ? *x : -(*x); }
shortint h_abs(const shortint *x) { return (shortint)((*x >= 0) ? *x : -(*x)); }

double r_mod(const float *x, const float *y)   { return fmod((double)(*x), (double)(*y)); }
double d_mod(const double *x, const double *y) { return fmod(*x, *y); }
ftnint i_mod(const ftnint *x, const ftnint *y) { return (*x) % (*y); }
shortint h_mod(const shortint *x, const shortint *y) { return (shortint)((*x) % (*y)); }

double r_sign(const float *a, const float *b) {
    double x = fabs((double)(*a));
    return (*b >= 0.0f) ? x : -x;
}
double d_sign(const double *a, const double *b) {
    double x = fabs(*a);
    return (*b >= 0.0) ? x : -x;
}
ftnint i_sign(const ftnint *a, const ftnint *b) {
    ftnint x = (*a >= 0) ? *a : -(*a);
    return (*b >= 0) ? x : -x;
}
shortint h_sign(const shortint *a, const shortint *b) {
    shortint x = (shortint)((*a >= 0) ? *a : -(*a));
    return (shortint)((*b >= 0) ? x : -x);
}

double r_dim(const float *a, const float *b)   { return (*a > *b) ? (double)(*a - *b) : 0.0; }
double d_dim(const double *a, const double *b) { return (*a > *b) ? (*a - *b) : 0.0; }
ftnint i_dim(const ftnint *a, const ftnint *b) { return (*a > *b) ? (*a - *b) : 0; }
shortint h_dim(const shortint *a, const shortint *b) { return (shortint)((*a > *b) ? (*a - *b) : 0); }

double d_prod(const float *x, const float *y) { return (double)(*x) * (double)(*y); }
double r_lg10(const float *x)  { return log10((double)(*x)); }
double d_lg10(const double *x) { return log10(*x); }

/* By-reference math wrappers (for passing intrinsics as procedure arguments) */
double r_sqrt(const float *x)  { return sqrt((double)(*x)); }
double d_sqrt(const double *x) { return sqrt(*x); }
double r_exp(const float *x)   { return exp((double)(*x)); }
double d_exp(const double *x)  { return exp(*x); }
double r_log(const float *x)   { return log((double)(*x)); }
double d_log(const double *x)  { return log(*x); }
double r_sin(const float *x)   { return sin((double)(*x)); }
double d_sin(const double *x)  { return sin(*x); }
double r_cos(const float *x)   { return cos((double)(*x)); }
double d_cos(const double *x)  { return cos(*x); }
double r_tan(const float *x)   { return tan((double)(*x)); }
double d_tan(const double *x)  { return tan(*x); }
double r_asin(const float *x)  { return asin((double)(*x)); }
double d_asin(const double *x) { return asin(*x); }
double r_acos(const float *x)  { return acos((double)(*x)); }
double d_acos(const double *x) { return acos(*x); }
double r_atan(const float *x)  { return atan((double)(*x)); }
double d_atan(const double *x) { return atan(*x); }
double r_atn2(const float *y, const float *x)   { return atan2((double)(*y), (double)(*x)); }
double d_atn2(const double *y, const double *x) { return atan2(*y, *x); }
double r_sinh(const float *x)  { return sinh((double)(*x)); }
double d_sinh(const double *x) { return sinh(*x); }
double r_cosh(const float *x)  { return cosh((double)(*x)); }
double d_cosh(const double *x) { return cosh(*x); }
double r_tanh(const float *x)  { return tanh((double)(*x)); }
double d_tanh(const double *x) { return tanh(*x); }

/* Bit manipulation intrinsics (MIL-STD 1753 / F90 extensions supported by f2c) */
ftnint lbit_bits(ftnint a, ftnint b, ftnint len) {
    if (len <= 0 || b < 0 || b >= 32) return 0;
    uint32_t ua = (uint32_t)a >> (uint32_t)b;
    if (len >= 32) return (ftnint)ua;
    return (ftnint)(ua & ((1u << (uint32_t)len) - 1u));
}

ftnint lbit_shift(ftnint a, ftnint b) {
    uint32_t ua = (uint32_t)a;
    if (b >= 32 || b <= -32) return 0;
    return (b >= 0) ? (ftnint)(ua << (uint32_t)b) : (ftnint)(ua >> (uint32_t)(-b));
}

ftnint lbit_cshift(ftnint a, ftnint b, ftnint len) {
    if (len <= 0 || len > 32) return a;
    uint32_t mask = (len == 32) ? 0xffffffffu : ((1u << (uint32_t)len) - 1u);
    uint32_t ua = (uint32_t)a;
    uint32_t part = ua & mask;
    int32_t sh = b % len;
    if (sh < 0) sh += len;
    if (sh > 0) {
        part = ((part << (uint32_t)sh) | (part >> (uint32_t)(len - sh))) & mask;
    }
    return (ftnint)((ua & ~mask) | part);
}

longint qbit_bits(longint a, ftnint b, ftnint len) {
    if (len <= 0 || b < 0 || b >= 64) return 0;
    uint64_t ua = (uint64_t)a >> (uint32_t)b;
    if (len >= 64) return (longint)ua;
    return (longint)(ua & ((UINT64_C(1) << (uint32_t)len) - 1u));
}

longint qbit_shift(longint a, ftnint b) {
    uint64_t ua = (uint64_t)a;
    if (b >= 64 || b <= -64) return 0;
    return (b >= 0) ? (longint)(ua << (uint32_t)b) : (longint)(ua >> (uint32_t)(-b));
}

longint qbit_cshift(longint a, ftnint b, ftnint len) {
    if (len <= 0 || len > 64) return a;
    uint64_t mask = (len == 64) ? ~UINT64_C(0) : ((UINT64_C(1) << (uint32_t)len) - 1u);
    uint64_t ua = (uint64_t)a;
    uint64_t part = ua & mask;
    int32_t sh = b % len;
    if (sh < 0) sh += len;
    if (sh > 0) {
        part = ((part << (uint32_t)sh) | (part >> (uint32_t)(len - sh))) & mask;
    }
    return (longint)((ua & ~mask) | part);
}

/* =========================================================================
 * Fortran 77 I/O Subsystem
 * ========================================================================= */

#define MAX_UNITS 100

typedef struct {
    FILE *fp;
    int is_open;
    int is_scratch;
    int is_unformatted;
    int is_direct;
    ftnint recl;
    char fname[512];
} F77Unit;

static F77Unit g_units[MAX_UNITS];
static int g_units_inited = 0;

static void init_units(void) {
    if (g_units_inited) return;
    g_units_inited = 1;
    g_units[0].fp = stderr; g_units[0].is_open = 1;
    g_units[5].fp = stdin;  g_units[5].is_open = 1;
    g_units[6].fp = stdout; g_units[6].is_open = 1;
}

static F77Unit *get_unit(ftnint u) {
    init_units();
    if (u < 0 || u >= MAX_UNITS) return NULL;
    if (!g_units[u].is_open) {
        char buf[64];
        snprintf(buf, sizeof(buf), "fort.%d", (int)u);
        g_units[u].fp = fopen(buf, "w+");
        if (g_units[u].fp) {
            g_units[u].is_open = 1;
            snprintf(g_units[u].fname, sizeof(g_units[u].fname), "%s", buf);
        }
    }
    return &g_units[u];
}

/* Current I/O session state */
typedef enum {
    IO_NONE = 0,
    IO_WSLE, IO_RSLE,
    IO_WSFE, IO_RSFE,
    IO_WSFI, IO_RSFI,
    IO_WSLI, IO_RSLI,
    IO_WSUE, IO_RSUE
} IoMode;

typedef struct {
    const char *start;
    int repeat;
    int remaining;
} FmtGroup;

static struct {
    IoMode mode;
    FILE *fp;
    ftnflag cierr;
    ftnflag ciend;
    int err_code;
    int first_item;

    /* Internal file buffer */
    char *int_buf;
    ftnint int_rlen;
    ftnint int_rnum;
    ftnint int_cur_rec;
    ftnint int_pos;

    /* Current formatted input line */
    char line_buf[4096];
    size_t line_len;
    size_t line_pos;
    int line_loaded;

    /* Unformatted write staging buffer */
    unsigned char *uf_buf;
    size_t uf_len;
    size_t uf_cap;
    uint32_t uf_rec_rem;

    /* FORMAT parser state */
    const char *fmt_str;
    const char *fmt_ptr;
    FmtGroup groups[16];
    int grp_depth;
    int item_rep_rem;
    char cur_desc;
    int cur_w;
    int cur_d;
    int cur_m;
} g_io;

static void trim_fstr(char *dst, size_t dcap, const char *src, ftnlen len) {
    ftnlen k = len;
    if (!src || len <= 0) { dst[0] = '\0'; return; }
    while (k > 0 && src[k - 1] == ' ') k--;
    if ((size_t)k >= dcap) k = (ftnlen)(dcap - 1);
    memcpy(dst, src, (size_t)k);
    dst[k] = '\0';
}

/* Output helpers for both external FILE* and internal char* buffer */
static void io_putc(char c) {
    if (g_io.mode == IO_WSFI || g_io.mode == IO_WSLI) {
        if (c == '\n') {
            while (g_io.int_pos < g_io.int_rlen && g_io.int_cur_rec < g_io.int_rnum) {
                g_io.int_buf[g_io.int_cur_rec * g_io.int_rlen + g_io.int_pos] = ' ';
                g_io.int_pos++;
            }
            g_io.int_cur_rec++;
            g_io.int_pos = 0;
        } else if (g_io.int_cur_rec < g_io.int_rnum && g_io.int_pos < g_io.int_rlen) {
            g_io.int_buf[g_io.int_cur_rec * g_io.int_rlen + g_io.int_pos] = c;
            g_io.int_pos++;
        }
    } else if (g_io.fp) {
        fputc((unsigned char)c, g_io.fp);
    }
}

static void io_puts_n(const char *s, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) io_putc(s[i]);
}

static void io_puts(const char *s) {
    io_puts_n(s, strlen(s));
}

static int io_load_line(void) {
    if (g_io.mode == IO_RSFI || g_io.mode == IO_RSLI) {
        if (g_io.int_cur_rec >= g_io.int_rnum) return 0;
        size_t n = (size_t)g_io.int_rlen;
        if (n >= sizeof(g_io.line_buf)) n = sizeof(g_io.line_buf) - 1;
        memcpy(g_io.line_buf, g_io.int_buf + g_io.int_cur_rec * g_io.int_rlen, n);
        g_io.line_buf[n] = '\0';
        g_io.line_len = n;
        g_io.line_pos = 0;
        g_io.int_cur_rec++;
        g_io.line_loaded = 1;
        return 1;
    }
    if (!g_io.fp) return 0;
    if (!fgets(g_io.line_buf, (int)sizeof(g_io.line_buf), g_io.fp))
        return 0;
    g_io.line_len = strlen(g_io.line_buf);
    while (g_io.line_len > 0 &&
           (g_io.line_buf[g_io.line_len - 1] == '\n' || g_io.line_buf[g_io.line_len - 1] == '\r')) {
        g_io.line_buf[--g_io.line_len] = '\0';
    }
    g_io.line_pos = 0;
    g_io.line_loaded = 1;
    return 1;
}

static int io_read_token(char *tok, size_t cap) {
    size_t k = 0;
    for (;;) {
        if (!g_io.line_loaded || g_io.line_pos >= g_io.line_len) {
            if (!io_load_line()) return 0;
        }
        while (g_io.line_pos < g_io.line_len &&
               (isspace((unsigned char)g_io.line_buf[g_io.line_pos]) ||
                g_io.line_buf[g_io.line_pos] == ',')) {
            g_io.line_pos++;
        }
        if (g_io.line_pos < g_io.line_len) break;
    }
    /* Quoted string token */
    if (g_io.line_buf[g_io.line_pos] == '\'' || g_io.line_buf[g_io.line_pos] == '"') {
        char q = g_io.line_buf[g_io.line_pos++];
        while (g_io.line_pos < g_io.line_len) {
            char c = g_io.line_buf[g_io.line_pos++];
            if (c == q) {
                if (g_io.line_pos < g_io.line_len && g_io.line_buf[g_io.line_pos] == q) {
                    g_io.line_pos++;
                } else {
                    break;
                }
            }
            if (k + 1 < cap) tok[k++] = c;
        }
        tok[k] = '\0';
        return 1;
    }
    while (g_io.line_pos < g_io.line_len &&
           !isspace((unsigned char)g_io.line_buf[g_io.line_pos]) &&
           g_io.line_buf[g_io.line_pos] != ',') {
        char c = g_io.line_buf[g_io.line_pos++];
        if (k + 1 < cap) tok[k++] = c;
    }
    tok[k] = '\0';
    return 1;
}

static double parse_f_double(const char *s) {
    char buf[128];
    size_t i = 0;
    while (*s && i + 1 < sizeof(buf)) {
        char c = *s++;
        if (c == 'd' || c == 'D') c = 'e';
        buf[i++] = c;
    }
    buf[i] = '\0';
    return strtod(buf, NULL);
}

/* =========================================================================
 * List-Directed I/O (s_wsle / s_rsle / s_wsli / s_rsli / do_lio / e_*)
 * ========================================================================= */

ftnint s_wsle(cilist *a) {
    F77Unit *u = get_unit(a->ciunit);
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_WSLE;
    g_io.fp = u ? u->fp : stdout;
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    g_io.first_item = 1;
    return 0;
}

ftnint e_wsle(void) {
    io_putc('\n');
    if (g_io.fp) fflush(g_io.fp);
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint s_rsle(cilist *a) {
    F77Unit *u = get_unit(a->ciunit);
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_RSLE;
    g_io.fp = u ? u->fp : stdin;
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    return 0;
}

ftnint e_rsle(void) {
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint s_wsli(icilist *a) {
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_WSLI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    g_io.first_item = 1;
    return 0;
}

ftnint e_wsli(void) {
    while (g_io.int_pos < g_io.int_rlen && g_io.int_cur_rec < g_io.int_rnum) {
        g_io.int_buf[g_io.int_cur_rec * g_io.int_rlen + g_io.int_pos++] = ' ';
    }
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint s_rsli(icilist *a) {
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_RSLI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    return 0;
}

ftnint e_rsli(void) {
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint do_lio(const ftnint *typep, const ftnint *nump, char *ptr, ftnlen len) {
    ftnint type = *typep;
    ftnint num = *nump;
    ftnint i;
    char buf[128];

    if (g_io.mode == IO_WSLE || g_io.mode == IO_WSLI) {
        for (i = 0; i < num; i++) {
            char *p = ptr + (size_t)i * (size_t)len;
            if (!g_io.first_item && type != 9) io_putc(' ');
            if (g_io.first_item && type != 9) io_putc(' ');
            g_io.first_item = 0;
            switch (type) {
                case 2: {
                    shortint v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "%d", (int)v);
                    io_puts(buf);
                    break;
                }
                case 3: {
                    ftnint v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "%d", (int)v);
                    io_puts(buf);
                    break;
                }
                case 11: {
                    integer1 v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "%d", (int)v);
                    io_puts(buf);
                    break;
                }
                case 14: {
                    longint v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "%lld", (long long)v);
                    io_puts(buf);
                    break;
                }
                case 4: {
                    float v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "%.7g", (double)v);
                    io_puts(buf);
                    break;
                }
                case 5: {
                    double v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "%.15g", v);
                    io_puts(buf);
                    break;
                }
                case 6: {
                    F77Complex v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "(%.7g,%.7g)", (double)v.r, (double)v.i);
                    io_puts(buf);
                    break;
                }
                case 7: {
                    F77DComplex v; memcpy(&v, p, sizeof(v));
                    snprintf(buf, sizeof(buf), "(%.15g,%.15g)", v.r, v.i);
                    io_puts(buf);
                    break;
                }
                case 8: {
                    ftnint v; memcpy(&v, p, sizeof(v));
                    io_putc(v ? 'T' : 'F');
                    break;
                }
                case 12: {
                    integer1 v; memcpy(&v, p, sizeof(v));
                    io_putc(v ? 'T' : 'F');
                    break;
                }
                case 13: {
                    shortint v; memcpy(&v, p, sizeof(v));
                    io_putc(v ? 'T' : 'F');
                    break;
                }
                case 9:
                    io_puts_n(p, (size_t)len);
                    break;
                default:
                    break;
            }
        }
        return 0;
    }

    /* List-directed READ */
    for (i = 0; i < num; i++) {
        char *p = ptr + (size_t)i * (size_t)len;
        if (!io_read_token(buf, sizeof(buf))) {
            g_io.err_code = -1;
            return g_io.ciend ? -1 : 0;
        }
        switch (type) {
            case 2:  { shortint v = (shortint)strtol(buf, NULL, 10); memcpy(p, &v, sizeof(v)); break; }
            case 3:  { ftnint v = (ftnint)strtol(buf, NULL, 10); memcpy(p, &v, sizeof(v)); break; }
            case 11: { integer1 v = (integer1)strtol(buf, NULL, 10); memcpy(p, &v, sizeof(v)); break; }
            case 14: { longint v = (longint)strtoll(buf, NULL, 10); memcpy(p, &v, sizeof(v)); break; }
            case 4:  { float v = (float)parse_f_double(buf); memcpy(p, &v, sizeof(v)); break; }
            case 5:  { double v = parse_f_double(buf); memcpy(p, &v, sizeof(v)); break; }
            case 6:  {
                float r = 0.0f, im = 0.0f;
                sscanf(buf, "(%f,%f)", &r, &im);
                F77Complex v = { r, im }; memcpy(p, &v, sizeof(v));
                break;
            }
            case 7:  {
                double r = 0.0, im = 0.0;
                sscanf(buf, "(%lf,%lf)", &r, &im);
                F77DComplex v = { r, im }; memcpy(p, &v, sizeof(v));
                break;
            }
            case 8:  { ftnint v = (buf[0] == 'T' || buf[0] == 't' || (buf[0] == '.' && (buf[1] == 'T' || buf[1] == 't'))) ? 1 : 0; memcpy(p, &v, sizeof(v)); break; }
            case 12: { integer1 v = (buf[0] == 'T' || buf[0] == 't') ? 1 : 0; memcpy(p, &v, sizeof(v)); break; }
            case 13: { shortint v = (buf[0] == 'T' || buf[0] == 't') ? 1 : 0; memcpy(p, &v, sizeof(v)); break; }
            case 9:  s_copy(p, buf, len, (ftnlen)strlen(buf)); break;
            default: break;
        }
    }
    return 0;
}

/* =========================================================================
 * Formatted I/O Engine (FORMAT strings: I, F, E, D, G, A, L, X, T, /, '...', nH)
 * ========================================================================= */

static void fmt_init_str(const char *fmt) {
    g_io.fmt_str = fmt ? fmt : "()";
    g_io.fmt_ptr = g_io.fmt_str;
    g_io.grp_depth = 0;
    g_io.item_rep_rem = 0;
    g_io.cur_desc = 0;
    g_io.cur_w = 0;
    g_io.cur_d = 0;
    g_io.cur_m = -1;
    while (*g_io.fmt_ptr && *g_io.fmt_ptr != '(') g_io.fmt_ptr++;
    if (*g_io.fmt_ptr == '(') g_io.fmt_ptr++;
}

static int fmt_parse_int(const char **pp) {
    int v = 0, any = 0;
    while (isspace((unsigned char)**pp)) (*pp)++;
    while (isdigit((unsigned char)**pp)) {
        v = v * 10 + (**pp - '0');
        (*pp)++;
        any = 1;
    }
    return any ? v : -1;
}

/* Advance FORMAT string, emitting non-data edit descriptors ('...', X, /, H).
 * Returns 1 if a data edit descriptor (I/F/E/D/G/A/L) is ready, 0 if end of format. */
static int fmt_next_data_desc(int is_write) {
    if (g_io.item_rep_rem > 0) {
        g_io.item_rep_rem--;
        return 1;
    }

    for (;;) {
        const char *p = g_io.fmt_ptr;
        int rep;
        char c;

        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) {
            g_io.fmt_ptr = p;
            return 0;
        }

        if (*p == ')') {
            p++;
            if (g_io.grp_depth > 0) {
                FmtGroup *g = &g_io.groups[g_io.grp_depth - 1];
                if (g->remaining > 1) {
                    g->remaining--;
                    g_io.fmt_ptr = g->start;
                    continue;
                }
                g_io.grp_depth--;
                g_io.fmt_ptr = p;
                continue;
            }
            /* End of outer FORMAT */
            g_io.fmt_ptr = p;
            return 0;
        }

        if (*p == '\002' || *p == '\'' || *p == '"') {
            char q = *p++;
            while (*p) {
                if (*p == q) {
                    if (q != '\002' && p[1] == q) {
                        if (is_write) io_putc(q);
                        p += 2;
                    } else {
                        p++;
                        break;
                    }
                } else {
                    if (is_write) io_putc(*p);
                    p++;
                }
            }
            g_io.fmt_ptr = p;
            continue;
        }

        if (*p == '/') {
            if (is_write) io_putc('\n');
            else io_load_line();
            g_io.fmt_ptr = p + 1;
            continue;
        }

        if (*p == ':') {
            g_io.fmt_ptr = p + 1;
            continue;
        }

        rep = fmt_parse_int(&p);
        while (isspace((unsigned char)*p)) p++;
        if (!*p) { g_io.fmt_ptr = p; return 0; }

        if (*p == '(') {
            p++;
            if (g_io.grp_depth < 16) {
                g_io.groups[g_io.grp_depth].start = p;
                g_io.groups[g_io.grp_depth].repeat = (rep > 0) ? rep : 1;
                g_io.groups[g_io.grp_depth].remaining = (rep > 0) ? rep : 1;
                g_io.grp_depth++;
            }
            g_io.fmt_ptr = p;
            continue;
        }

        c = (char)toupper((unsigned char)*p++);
        if (c == 'H') {
            int n = (rep > 0) ? rep : 0;
            while (n-- > 0 && *p) {
                if (is_write) io_putc(*p);
                p++;
            }
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'X') {
            int n = (rep > 0) ? rep : 1;
            if (is_write) {
                while (n-- > 0) io_putc(' ');
            } else {
                g_io.line_pos += (size_t)n;
            }
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'P') {
            /* Scale factor nP: accept and ignore for basic formatting */
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'T') {
            int col = fmt_parse_int(&p);
            if (!is_write && col > 0) g_io.line_pos = (size_t)(col - 1);
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'S' || c == 'B') {
            if (*p && isalpha((unsigned char)*p)) p++;
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == '/') {
            int n = (rep > 0) ? rep : 1;
            while (n-- > 0) {
                if (is_write) io_putc('\n');
                else io_load_line();
            }
            g_io.fmt_ptr = p;
            continue;
        }

        /* Data edit descriptor: I, F, E, D, G, A, L */
        if (c == 'I' || c == 'F' || c == 'E' || c == 'D' || c == 'G' || c == 'A' || c == 'L') {
            int w = fmt_parse_int(&p);
            int d = 0, m = -1;
            if (*p == '.') {
                p++;
                d = fmt_parse_int(&p);
                if (d < 0) d = 0;
                if (c == 'I') m = d;
            }
            if ((c == 'E' || c == 'D' || c == 'G') && (*p == 'E' || *p == 'e')) {
                p++;
                (void)fmt_parse_int(&p);
            }
            g_io.cur_desc = c;
            g_io.cur_w = (w > 0) ? w : 0;
            g_io.cur_d = d;
            g_io.cur_m = m;
            g_io.item_rep_rem = (rep > 1) ? (rep - 1) : 0;
            g_io.fmt_ptr = p;
            return 1;
        }

        g_io.fmt_ptr = p;
    }
}

static void fmt_flush_trailing_literals(void) {
    /* Emit any trailing string literals/slashes before closing ')' */
    for (;;) {
        const char *p = g_io.fmt_ptr;
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p || *p == ')') break;
        if (*p == ':') break;
        if (*p == '\002' || *p == '\'' || *p == '"') {
            char q = *p++;
            while (*p) {
                if (*p == q) {
                    if (q != '\002' && p[1] == q) { io_putc(q); p += 2; }
                    else { p++; break; }
                } else {
                    io_putc(*p++);
                }
            }
            g_io.fmt_ptr = p;
            continue;
        }
        if (*p == '/') {
            io_putc('\n');
            g_io.fmt_ptr = p + 1;
            continue;
        }
        {
            const char *p0 = p;
            int rep = fmt_parse_int(&p);
            if (*p == 'H' || *p == 'h') {
                p++;
                while (rep-- > 0 && *p) io_putc(*p++);
                g_io.fmt_ptr = p;
                continue;
            }
            if (*p == 'X' || *p == 'x') {
                int n = rep > 0 ? rep : 1;
                p++;
                while (n-- > 0) io_putc(' ');
                g_io.fmt_ptr = p;
                continue;
            }
            g_io.fmt_ptr = p0;
            break;
        }
    }
}

ftnint s_wsfe(cilist *a) {
    F77Unit *u = get_unit(a->ciunit);
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_WSFE;
    g_io.fp = u ? u->fp : stdout;
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    fmt_init_str(a->cifmt);
    return 0;
}

ftnint e_wsfe(void) {
    fmt_flush_trailing_literals();
    io_putc('\n');
    if (g_io.fp) fflush(g_io.fp);
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint s_rsfe(cilist *a) {
    F77Unit *u = get_unit(a->ciunit);
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_RSFE;
    g_io.fp = u ? u->fp : stdin;
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    fmt_init_str(a->cifmt);
    if (!io_load_line()) {
        g_io.err_code = -1;
        return a->ciend ? -1 : 0;
    }
    return 0;
}

ftnint e_rsfe(void) {
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint s_wsfi(icilist *a) {
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_WSFI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    fmt_init_str(a->icifmt);
    return 0;
}

ftnint e_wsfi(void) {
    fmt_flush_trailing_literals();
    while (g_io.int_pos < g_io.int_rlen && g_io.int_cur_rec < g_io.int_rnum) {
        g_io.int_buf[g_io.int_cur_rec * g_io.int_rlen + g_io.int_pos++] = ' ';
    }
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint s_rsfi(icilist *a) {
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_RSFI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    fmt_init_str(a->icifmt);
    if (!io_load_line()) {
        g_io.err_code = -1;
        return a->iciend ? -1 : 0;
    }
    return 0;
}

ftnint e_rsfi(void) {
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

static long long load_int_bytes(const char *p, ftnlen len) {
    if (len == 1) { int8_t v; memcpy(&v, p, 1); return v; }
    if (len == 2) { int16_t v; memcpy(&v, p, 2); return v; }
    if (len == 8) { int64_t v; memcpy(&v, p, 8); return v; }
    { int32_t v; memcpy(&v, p, 4); return v; }
}

static void store_int_bytes(char *p, ftnlen len, long long val) {
    if (len == 1) { int8_t v = (int8_t)val; memcpy(p, &v, 1); }
    else if (len == 2) { int16_t v = (int16_t)val; memcpy(p, &v, 2); }
    else if (len == 8) { int64_t v = (int64_t)val; memcpy(p, &v, 8); }
    else { int32_t v = (int32_t)val; memcpy(p, &v, 4); }
}

static double load_fp_bytes(const char *p, ftnlen len) {
    if (len == 4) { float v; memcpy(&v, p, 4); return (double)v; }
    { double v; memcpy(&v, p, 8); return v; }
}

static void store_fp_bytes(char *p, ftnlen len, double val) {
    if (len == 4) { float v = (float)val; memcpy(p, &v, 4); }
    else { memcpy(p, &val, 8); }
}

ftnint do_fio(const ftnint *nump, char *ptr, ftnlen len) {
    ftnint num = *nump;
    ftnint i;
    int is_write = (g_io.mode == IO_WSFE || g_io.mode == IO_WSFI);
    char buf[256];

    for (i = 0; i < num; i++) {
        char *p = ptr + (size_t)i * (size_t)len;
        if (!fmt_next_data_desc(is_write)) {
            /* Format reversion: start new record and restart format */
            if (is_write) io_putc('\n');
            else if (!io_load_line()) { g_io.err_code = -1; return g_io.ciend ? -1 : 0; }
            fmt_init_str(g_io.fmt_str);
            if (!fmt_next_data_desc(is_write)) break;
        }

        if (is_write) {
            int w = g_io.cur_w;
            int d = g_io.cur_d;
            switch (g_io.cur_desc) {
                case 'I': {
                    long long v = load_int_bytes(p, len);
                    if (g_io.cur_m >= 0) {
                        if (w > 0) snprintf(buf, sizeof(buf), "%*.*lld", w, g_io.cur_m, v);
                        else       snprintf(buf, sizeof(buf), "%.*lld", g_io.cur_m, v);
                    } else if (w > 0) {
                        snprintf(buf, sizeof(buf), "%*lld", w, v);
                    } else {
                        snprintf(buf, sizeof(buf), "%lld", v);
                    }
                    io_puts(buf);
                    break;
                }
                case 'F': {
                    double v = load_fp_bytes(p, len);
                    if (w > 0) snprintf(buf, sizeof(buf), "%*.*f", w, d, v);
                    else       snprintf(buf, sizeof(buf), "%.*f", d, v);
                    io_puts(buf);
                    break;
                }
                case 'E':
                case 'D': {
                    double v = load_fp_bytes(p, len);
                    if (w > 0) snprintf(buf, sizeof(buf), "%*.*E", w, d, v);
                    else       snprintf(buf, sizeof(buf), "%.*E", d, v);
                    if (g_io.cur_desc == 'D') {
                        char *ep = strchr(buf, 'E');
                        if (ep) *ep = 'D';
                    }
                    io_puts(buf);
                    break;
                }
                case 'G': {
                    double v = load_fp_bytes(p, len);
                    if (w > 0) snprintf(buf, sizeof(buf), "%*.*G", w, d > 0 ? d : 6, v);
                    else       snprintf(buf, sizeof(buf), "%.*G", d > 0 ? d : 6, v);
                    io_puts(buf);
                    break;
                }
                case 'A': {
                    if (w <= 0) {
                        io_puts_n(p, (size_t)len);
                    } else if (w <= len) {
                        io_puts_n(p, (size_t)w);
                    } else {
                        int pad = w - (int)len;
                        while (pad-- > 0) io_putc(' ');
                        io_puts_n(p, (size_t)len);
                    }
                    break;
                }
                case 'L': {
                    long long v = load_int_bytes(p, len);
                    int pad = (w > 1) ? (w - 1) : 0;
                    while (pad-- > 0) io_putc(' ');
                    io_putc(v ? 'T' : 'F');
                    break;
                }
                default:
                    break;
            }
        } else {
            /* Formatted READ */
            int w = g_io.cur_w;
            char field[256];
            size_t flen = 0;

            if (w <= 0) w = (g_io.cur_desc == 'A') ? (int)len : 16;
            if (w >= (int)sizeof(field)) w = (int)sizeof(field) - 1;
            while ((int)flen < w && g_io.line_pos < g_io.line_len) {
                field[flen++] = g_io.line_buf[g_io.line_pos++];
            }
            field[flen] = '\0';

            switch (g_io.cur_desc) {
                case 'I':
                    store_int_bytes(p, len, strtoll(field, NULL, 10));
                    break;
                case 'F':
                case 'E':
                case 'D':
                case 'G':
                    store_fp_bytes(p, len, parse_f_double(field));
                    break;
                case 'A':
                    s_copy(p, field, len, (ftnlen)flen);
                    break;
                case 'L': {
                    const char *q = field;
                    while (*q && isspace((unsigned char)*q)) q++;
                    if (*q == '.') q++;
                    store_int_bytes(p, len, (*q == 'T' || *q == 't') ? 1 : 0);
                    break;
                }
                default:
                    break;
            }
        }
    }
    return 0;
}

/* =========================================================================
 * Unformatted Sequential I/O (s_wsue / s_rsue / do_uio / e_wsue / e_rsue)
 * ========================================================================= */

ftnint s_wsue(cilist *a) {
    F77Unit *u = get_unit(a->ciunit);
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_WSUE;
    g_io.fp = u ? u->fp : NULL;
    g_io.cierr = a->cierr;
    return 0;
}

ftnint e_wsue(void) {
    if (g_io.fp) {
        uint32_t rlen = (uint32_t)g_io.uf_len;
        fwrite(&rlen, sizeof(rlen), 1, g_io.fp);
        if (g_io.uf_len > 0) fwrite(g_io.uf_buf, 1, g_io.uf_len, g_io.fp);
        fwrite(&rlen, sizeof(rlen), 1, g_io.fp);
        fflush(g_io.fp);
    }
    free(g_io.uf_buf);
    g_io.uf_buf = NULL;
    g_io.uf_len = g_io.uf_cap = 0;
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint s_rsue(cilist *a) {
    F77Unit *u = get_unit(a->ciunit);
    uint32_t rlen = 0;
    memset(&g_io, 0, sizeof(g_io));
    g_io.mode = IO_RSUE;
    g_io.fp = u ? u->fp : NULL;
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    if (!g_io.fp || fread(&rlen, sizeof(rlen), 1, g_io.fp) != 1) {
        g_io.err_code = -1;
        return a->ciend ? -1 : 0;
    }
    g_io.uf_rec_rem = rlen;
    return 0;
}

ftnint e_rsue(void) {
    if (g_io.fp) {
        uint32_t trail = 0;
        if (g_io.uf_rec_rem > 0) fseek(g_io.fp, (long)g_io.uf_rec_rem, SEEK_CUR);
        (void)fread(&trail, sizeof(trail), 1, g_io.fp);
    }
    g_io.mode = IO_NONE;
    return g_io.err_code;
}

ftnint do_uio(const ftnint *nump, char *ptr, ftnlen len) {
    size_t nbytes = (size_t)(*nump) * (size_t)len;
    if (g_io.mode == IO_WSUE) {
        if (g_io.uf_len + nbytes > g_io.uf_cap) {
            size_t ncap = g_io.uf_cap ? g_io.uf_cap * 2 : 256;
            while (ncap < g_io.uf_len + nbytes) ncap *= 2;
            g_io.uf_buf = (unsigned char *)realloc(g_io.uf_buf, ncap);
            g_io.uf_cap = ncap;
        }
        memcpy(g_io.uf_buf + g_io.uf_len, ptr, nbytes);
        g_io.uf_len += nbytes;
        return 0;
    }
    if (g_io.mode == IO_RSUE && g_io.fp) {
        size_t rd = (nbytes <= g_io.uf_rec_rem) ? nbytes : g_io.uf_rec_rem;
        if (rd > 0) {
            if (fread(ptr, 1, rd, g_io.fp) != rd) {
                g_io.err_code = -1;
                return g_io.ciend ? -1 : 0;
            }
            g_io.uf_rec_rem -= (uint32_t)rd;
        }
    }
    return 0;
}

/* =========================================================================
 * File Control (OPEN, CLOSE, REWIND, BACKSPACE, ENDFILE, INQUIRE)
 * ========================================================================= */

ftnint f_open(olist *a) {
    char fname[512];
    char status[32];
    char form[32];
    const char *mode = "w+";
    F77Unit *u;

    init_units();
    if (a->ounit < 0 || a->ounit >= MAX_UNITS) return a->oerr ? 1 : 0;
    u = &g_units[a->ounit];
    if (u->is_open && u->fp && u->fp != stdin && u->fp != stdout && u->fp != stderr) {
        fclose(u->fp);
    }
    memset(u, 0, sizeof(*u));

    trim_fstr(status, sizeof(status), a->osta, a->osta ? (ftnlen)strlen(a->osta) : 0);
    trim_fstr(form, sizeof(form), a->ofm, a->ofm ? (ftnlen)strlen(a->ofm) : 0);
    if (form[0] && (form[0] == 'u' || form[0] == 'U')) u->is_unformatted = 1;

    if (status[0] && (status[0] == 's' || status[0] == 'S')) {
        u->fp = tmpfile();
        u->is_scratch = 1;
        u->is_open = (u->fp != NULL);
        return u->is_open ? 0 : (a->oerr ? 1 : 0);
    }

    if (a->ofnm && a->ofnmlen > 0) {
        trim_fstr(fname, sizeof(fname), a->ofnm, a->ofnmlen);
    } else {
        snprintf(fname, sizeof(fname), "fort.%d", (int)a->ounit);
    }

    if (status[0] == 'o' || status[0] == 'O') {
        mode = u->is_unformatted ? "r+b" : "r+";
        u->fp = fopen(fname, mode);
        if (!u->fp) u->fp = fopen(fname, u->is_unformatted ? "rb" : "r");
    } else {
        mode = u->is_unformatted ? "w+b" : "w+";
        u->fp = fopen(fname, mode);
    }
    if (!u->fp) return a->oerr ? 1 : 0;
    u->is_open = 1;
    snprintf(u->fname, sizeof(u->fname), "%s", fname);
    return 0;
}

ftnint f_clos(cllist *a) {
    init_units();
    if (a->cunit < 0 || a->cunit >= MAX_UNITS) return 0;
    F77Unit *u = &g_units[a->cunit];
    if (u->is_open && u->fp && u->fp != stdin && u->fp != stdout && u->fp != stderr) {
        fclose(u->fp);
        if (a->csta && (a->csta[0] == 'd' || a->csta[0] == 'D') && u->fname[0]) {
            remove(u->fname);
        }
        u->fp = NULL;
        u->is_open = 0;
    }
    return 0;
}

ftnint f_rew(alist *a) {
    init_units();
    if (a->aunit >= 0 && a->aunit < MAX_UNITS && g_units[a->aunit].is_open && g_units[a->aunit].fp) {
        rewind(g_units[a->aunit].fp);
    }
    return 0;
}

ftnint f_back(alist *a) {
    (void)a;
    return 0;
}

ftnint f_end(alist *a) {
    init_units();
    if (a->aunit >= 0 && a->aunit < MAX_UNITS && g_units[a->aunit].is_open && g_units[a->aunit].fp) {
        fflush(g_units[a->aunit].fp);
    }
    return 0;
}

ftnint f_inqu(inlist *a) {
    init_units();
    if (a->infile && a->infilen > 0) {
        char fname[512];
        FILE *f;
        trim_fstr(fname, sizeof(fname), a->infile, a->infilen);
        f = fopen(fname, "r");
        if (a->inex) *a->inex = (f != NULL) ? 1 : 0;
        if (f) fclose(f);
        if (a->inopen) *a->inopen = 0;
    } else if (a->inunit >= 0 && a->inunit < MAX_UNITS) {
        F77Unit *u = &g_units[a->inunit];
        if (a->inex) *a->inex = 1;
        if (a->inopen) *a->inopen = u->is_open ? 1 : 0;
        if (a->innamed) *a->innamed = u->fname[0] ? 1 : 0;
        if (a->inname && a->innamlen > 0)
            s_copy(a->inname, u->fname, a->innamlen, (ftnlen)strlen(u->fname));
    }
    return 0;
}
