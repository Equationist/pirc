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
 *     sequential & direct-access I/O, OPEN/CLOSE/REWIND/BACKSPACE/ENDFILE/INQUIRE.
 */

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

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
 * PAL Standard Stream Buffers & Diagnostics
 * ========================================================================= */

static PirBufFile g_bf_stdin;
static PirBufFile g_bf_stdout;
static PirBufFile g_bf_stderr;
static int        g_std_bf_inited = 0;

static void init_std_bfs(void) {
    if (g_std_bf_inited) return;
    g_std_bf_inited = 1;
    pir_bf_init_fd(&g_bf_stdin,  PIR_FD_STDIN,  0);
    pir_bf_init_fd(&g_bf_stdout, PIR_FD_STDOUT, 0);
    pir_bf_init_fd(&g_bf_stderr, PIR_FD_STDERR, 0);
}

static void rt_err_write(const char *s, size_t n) {
    init_std_bfs();
    if (s && n > 0) (void)pir_bf_write(&g_bf_stderr, s, (int64_t)n);
}

static void rt_err_puts(const char *s) {
    if (s) rt_err_write(s, strlen(s));
}

static void rt_err_putc(char c) {
    init_std_bfs();
    (void)pir_bf_putc(&g_bf_stderr, (unsigned char)c);
}

static void rt_err_printf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    int n;
    init_std_bfs();
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1);
    (void)pir_bf_write(&g_bf_stderr, buf, (int64_t)n);
}

static void f77_flush_all_units(void);

/* =========================================================================
 * Program Entry & Control
 * ========================================================================= */

extern int MAIN__(void);

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    init_std_bfs();
    MAIN__();
    f77_flush_all_units();
    return 0;
}

void s_stop(const char *s, ftnlen n) {
    init_std_bfs();
    (void)pir_bf_flush(&g_bf_stdout);
    if (s && n > 0) {
        ftnlen k = n;
        while (k > 0 && s[k - 1] == ' ') k--;
        if (k > 0) {
            rt_err_puts("STOP ");
            rt_err_write(s, (size_t)k);
            rt_err_putc('\n');
        }
    }
    (void)pir_bf_flush(&g_bf_stderr);
    f77_flush_all_units();
    __pir_os_exit(0);
}

int s_paus(const char *s, ftnlen n) {
    init_std_bfs();
    (void)pir_bf_flush(&g_bf_stdout);
    if (s && n > 0) {
        rt_err_puts("PAUSE ");
        rt_err_write(s, (size_t)n);
        rt_err_putc('\n');
        (void)pir_bf_flush(&g_bf_stderr);
    }
    return 0;
}

ftnint s_rnge(const char *varn, ftnint offset, const char *procn, ftnint line) {
    rt_err_printf("Subscript out of range on file line %d, procedure %s.\n"
                  "Attempt to access element %lld of variable %s.\n",
                  (int)line, procn ? procn : "?", (long long)offset + 1LL, varn ? varn : "?");
    (void)pir_bf_flush(&g_bf_stderr);
    f77_flush_all_units();
    __pir_os_exit(1);
    return 0;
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
    uintptr_t lp_lo, lp_hi;

    if (ll <= 0) return;

    lp_lo = (uintptr_t)lp;
    lp_hi = lp_lo + (uintptr_t)(size_t)ll;

    /* Check for potential overlap between lp and any source using uintptr_t */
    for (i = 0; i < n; i++) {
        const char *sp = rpp[i];
        ftnlen sl = rnp[i];
        if (sp && sl > 0) {
            uintptr_t sp_lo = (uintptr_t)sp;
            uintptr_t sp_hi = sp_lo + (uintptr_t)(size_t)sl;
            if (!(sp_hi <= lp_lo || lp_hi <= sp_lo)) {
                tmp = (char *)__pir_os_alloc((int64_t)ll);
                if (!tmp) {
                    rt_err_puts("f77rt: out of memory in s_cat\n");
                    (void)pir_bf_flush(&g_bf_stderr);
                    __pir_os_exit(1);
                    return;
                }
                dst = tmp;
                break;
            }
        }
    }

    for (i = 0; i < n && rem > 0; i++) {
        ftnlen sl = rnp[i];
        if (sl <= 0 || !rpp[i]) continue;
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
        __pir_os_free(tmp);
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
    ftnint a = *ap;
    ftnint n = *bp;
    uint32_t x, p = 1u, u;
    if (n <= 0) {
        if (n == 0 || a == 1) return 1;
        if (a != -1) return 0;
        return (n & 1) ? -1 : 1;
    }
    x = (uint32_t)a;
    u = (uint32_t)n;
    for (;;) {
        if (u & 1u) p *= x;
        u >>= 1u;
        if (!u) break;
        x *= x;
    }
    return (ftnint)p;
}

shortint pow_hh(const shortint *ap, const shortint *bp) {
    ftnint a = *ap, b = *bp;
    return (shortint)pow_ii(&a, &b);
}

longint pow_qq(const longint *ap, const longint *bp) {
    longint a = *ap;
    longint n = *bp;
    uint64_t x, p = 1u, u;
    if (n <= 0) {
        if (n == 0 || a == 1) return 1;
        if (a != -1) return 0;
        return (n & 1) ? -1 : 1;
    }
    x = (uint64_t)a;
    u = (uint64_t)n;
    for (;;) {
        if (u & 1u) p *= x;
        u >>= 1u;
        if (!u) break;
        x *= x;
    }
    return (longint)p;
}

double pow_di(const double *ap, const ftnint *bp) {
    double x = *ap;
    ftnint n = *bp;
    double p = 1.0;
    uint32_t u;
    if (n == 0) return 1.0;
    if (n < 0) {
        x = 1.0 / x;
        u = (uint32_t)(-(int64_t)n);
    } else {
        u = (uint32_t)n;
    }
    for (;;) {
        if (u & 1u) p *= x;
        u >>= 1u;
        if (!u) break;
        x *= x;
    }
    return p;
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

static double log_hypot(double x, double y) {
    double ax = fabs(x), ay = fabs(y);
    double hi, lo, r;
    if (isnan(ax) || isnan(ay)) {
        if (isinf(ax) || isinf(ay)) return INFINITY;
        return NAN;
    }
    if (isinf(ax) || isinf(ay)) return INFINITY;
    if (ax < ay) { hi = ay; lo = ax; }
    else         { hi = ax; lo = ay; }
    if (hi == 0.0) return -INFINITY;
    if (hi >= 0.5 && hi <= 1.5) {
        double d = (hi - 1.0) * (hi + 1.0) + lo * lo;
        return 0.5 * log1p(d);
    }
    r = lo / hi;
    return log(hi) + 0.5 * log1p(r * r);
}

void z_div(F77DComplex *c, const F77DComplex *a, const F77DComplex *b) {
    double ar = a->r, ai = a->i, br = b->r, bi = b->i;
    double abr = fabs(br), abi = fabs(bi);
    double amax = fmax(fabs(ar), fabs(ai));
    double bmax = fmax(abr, abi);
    int ea = 0, eb = 0;
    double ratio, den, cr, ci;

    if (bmax == 0.0) {
        c->r = ar / 0.0;
        c->i = ai / 0.0;
        return;
    }

    if (isfinite(ar) && isfinite(ai) && amax > 0.0) {
        (void)frexp(amax, &ea);
        ar = ldexp(ar, -ea);
        ai = ldexp(ai, -ea);
    }
    if (isfinite(br) && isfinite(bi)) {
        (void)frexp(bmax, &eb);
        br = ldexp(br, -eb);
        bi = ldexp(bi, -eb);
        abr = fabs(br);
        abi = fabs(bi);
    }

    if (abr <= abi) {
        ratio = br / bi;
        den = bi * (1.0 + ratio * ratio);
        cr = (ar * ratio + ai) / den;
        ci = (ai * ratio - ar) / den;
    } else {
        ratio = bi / br;
        den = br * (1.0 + ratio * ratio);
        cr = (ar + ai * ratio) / den;
        ci = (ai - ar * ratio) / den;
    }

    if (ea != eb) {
        int shift = ea - eb;
        cr = ldexp(cr, shift);
        ci = ldexp(ci, shift);
    }
    c->r = cr;
    c->i = ci;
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
    double ar = a->r, ai = a->i, br = b->r, bi = b->i;
    double logr, logi, x, y;
    if (br == 0.0 && bi == 0.0) {
        r->r = 1.0;
        r->i = 0.0;
        return;
    }
    if (ar == 0.0 && ai == 0.0) {
        if (br > 0.0) {
            r->r = 0.0;
            r->i = 0.0;
        } else {
            r->r = NAN;
            r->i = NAN;
        }
        return;
    }
    logr = log_hypot(ar, ai);
    logi = atan2(ai, ar);
    x = exp(logr * br - logi * bi);
    y = logr * bi + logi * br;
    if (x == 0.0) {
        r->r = 0.0;
        r->i = 0.0;
        return;
    }
    if (y == 0.0) {
        r->r = x;
        r->i = 0.0;
        return;
    }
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
    double zr = z->r, zi = z->i;
    double scale = 1.0;
    double mag, t;

    if (isinf(zi)) {
        r->r = INFINITY;
        r->i = zi;
        return;
    }
    if (zr == 0.0 && zi == 0.0) {
        r->r = 0.0;
        r->i = copysign(0.0, zi);
        return;
    }
    if (zr <= 0.0 && zi == 0.0) {
        r->r = 0.0;
        r->i = copysign(sqrt(-zr), zi);
        return;
    }
    if (fmax(fabs(zr), fabs(zi)) > 1e300) {
        zr *= 0.25;
        zi *= 0.25;
        scale = 2.0;
    }
    mag = hypot(zr, zi);
    t = sqrt(0.5 * mag + 0.5 * fabs(zr));
    if (zr >= 0.0) {
        r->r = scale * t;
        r->i = scale * (zi / (2.0 * t));
    } else {
        double im = copysign(t, zi);
        r->r = scale * (fabs(zi) / (2.0 * t));
        r->i = scale * im;
    }
}

void c_sqrt(F77Complex *r, const F77Complex *z) {
    F77DComplex dz = { (double)z->r, (double)z->i }, dr;
    z_sqrt(&dr, &dz);
    r->r = (float)dr.r; r->i = (float)dr.i;
}

void z_exp(F77DComplex *r, const F77DComplex *z) {
    double zr = z->r, zi = z->i;
    double expx = exp(zr);
    if (zi == 0.0) {
        r->r = expx;
        r->i = 0.0;
        return;
    }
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
    r->r = log_hypot(zr, zi);
    r->i = atan2(zi, zr);
}

void c_log(F77Complex *r, const F77Complex *z) {
    F77DComplex dz = { (double)z->r, (double)z->i }, dr;
    z_log(&dr, &dz);
    r->r = (float)dr.r; r->i = (float)dr.i;
}

void z_sin(F77DComplex *r, const F77DComplex *z) {
    double zr = z->r, zi = z->i;
    if (zr == 0.0) {
        r->r = 0.0;
        r->i = sinh(zi);
        return;
    }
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
    if (zr == 0.0) {
        r->r = cosh(zi);
        r->i = 0.0;
        return;
    }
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

static ftnint clamp_nint32(double v) {
    double r = round(v);
    if (isnan(r)) return 0;
    if (r >= (double)INT32_MAX) return INT32_MAX;
    if (r <= (double)INT32_MIN) return INT32_MIN;
    return (ftnint)r;
}

static shortint clamp_nint16(double v) {
    double r = round(v);
    if (isnan(r)) return 0;
    if (r >= (double)INT16_MAX) return INT16_MAX;
    if (r <= (double)INT16_MIN) return INT16_MIN;
    return (shortint)r;
}

double r_int(const float *x)   { return trunc((double)(*x)); }
double d_int(const double *x)  { return trunc(*x); }
double r_nint(const float *x)  { return round((double)(*x)); }
double d_nint(const double *x) { return round(*x); }
ftnint i_nint(const float *x)    { return clamp_nint32((double)(*x)); }
ftnint i_dnnt(const double *x)   { return clamp_nint32(*x); }
shortint h_nint(const float *x)  { return clamp_nint16((double)(*x)); }
shortint h_dnnt(const double *x) { return clamp_nint16(*x); }

double r_abs(const float *x)  { return fabs((double)(*x)); }
double d_abs(const double *x) { return fabs(*x); }
ftnint i_abs(const ftnint *x) {
    uint32_t u = (uint32_t)(*x);
    return (*x >= 0) ? *x : (ftnint)(0u - u);
}
shortint h_abs(const shortint *x) {
    uint16_t u = (uint16_t)(*x);
    return (*x >= 0) ? *x : (shortint)(0u - (unsigned)u);
}

double r_mod(const float *x, const float *y)   { return fmod((double)(*x), (double)(*y)); }
double d_mod(const double *x, const double *y) { return fmod(*x, *y); }
ftnint i_mod(const ftnint *x, const ftnint *y) {
    if (*y == -1) return 0;
    return (*x) % (*y);
}
shortint h_mod(const shortint *x, const shortint *y) {
    if (*y == -1) return 0;
    return (shortint)((int)(*x) % (int)(*y));
}

double r_sign(const float *a, const float *b) {
    double x = fabs((double)(*a));
    return (*b >= 0.0f) ? x : -x;
}
double d_sign(const double *a, const double *b) {
    double x = fabs(*a);
    return (*b >= 0.0) ? x : -x;
}
ftnint i_sign(const ftnint *a, const ftnint *b) {
    uint32_t mag = (*a >= 0) ? (uint32_t)(*a) : (0u - (uint32_t)(*a));
    return (*b >= 0) ? (ftnint)mag : (ftnint)(0u - mag);
}
shortint h_sign(const shortint *a, const shortint *b) {
    uint16_t mag = (*a >= 0) ? (uint16_t)(*a) : (uint16_t)(0u - (unsigned)(uint16_t)(*a));
    return (*b >= 0) ? (shortint)mag : (shortint)(0u - (unsigned)mag);
}

double r_dim(const float *a, const float *b)   { return (*a > *b) ? (double)(*a - *b) : 0.0; }
double d_dim(const double *a, const double *b) { return (*a > *b) ? (*a - *b) : 0.0; }
ftnint i_dim(const ftnint *a, const ftnint *b) {
    return (*a > *b) ? (ftnint)((uint32_t)(*a) - (uint32_t)(*b)) : 0;
}
shortint h_dim(const shortint *a, const shortint *b) {
    return (*a > *b) ? (shortint)((uint16_t)(*a) - (uint16_t)(*b)) : 0;
}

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
    if (len < 0) len = 32;
    if (len == 0 || len > 32) return a;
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
    if (len < 0) len = 64;
    if (len == 0 || len > 64) return a;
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

typedef enum {
    DIR_NONE  = 0,
    DIR_READ  = 1,
    DIR_WRITE = 2
} IoDir;

typedef struct {
    ftnint      unit_num;
    PirBufFile *bf;
    int         is_open;
    int         is_std;
    int         is_scratch;
    int         is_unformatted;
    int         form_known;
    int         is_direct;
    int         blank_zero;
    int         at_endfile;
    int         need_trunc;
    ftnint      recl;
    ftnint      nextrec;
    IoDir       last_op;
    char        fname[512];
} F77Unit;

static F77Unit *g_units = NULL;
static size_t   g_unit_count = 0;
static size_t   g_unit_cap = 0;
static int      g_units_inited = 0;

static char fopt_first_char(const char *p) {
    if (!p) return '\0';
    return (char)toupper((unsigned char)p[0]);
}

static void trim_fstr(char *dst, size_t dcap, const char *src, ftnlen len) {
    ftnlen k = len;
    if (!src || len <= 0) { dst[0] = '\0'; return; }
    while (k > 0 && src[k - 1] == ' ') k--;
    if ((size_t)k >= dcap) k = (ftnlen)(dcap - 1);
    memcpy(dst, src, (size_t)k);
    dst[k] = '\0';
}

static F77Unit *alloc_unit_slot(ftnint unum) {
    size_t i;
    if (unum < 0) return NULL;
    for (i = 0; i < g_unit_count; i++) {
        if (g_units[i].is_open && g_units[i].unit_num == unum) {
            return &g_units[i];
        }
    }
    for (i = 0; i < g_unit_count; i++) {
        if (!g_units[i].is_open) {
            memset(&g_units[i], 0, sizeof(g_units[i]));
            g_units[i].unit_num = unum;
            return &g_units[i];
        }
    }
    if (g_unit_count == g_unit_cap) {
        size_t ncap = g_unit_cap ? g_unit_cap * 2 : 32;
        F77Unit *nu = (F77Unit *)__pir_os_realloc(g_units, (int64_t)(ncap * sizeof(F77Unit)));
        if (!nu) return NULL;
        g_units = nu;
        g_unit_cap = ncap;
    }
    memset(&g_units[g_unit_count], 0, sizeof(F77Unit));
    g_units[g_unit_count].unit_num = unum;
    return &g_units[g_unit_count++];
}

static int unit_flush_trunc(F77Unit *u) {
    if (!u || !u->bf) return 0;
    if (u->last_op == DIR_WRITE) (void)pir_bf_flush(u->bf);
    if (u->need_trunc && !u->is_std && !u->is_direct) {
        int64_t pos = pir_bf_tell(u->bf);
        if (pos >= 0) {
            if (pir_bf_truncate(u->bf, pos) < 0) return -1;
            (void)pir_bf_seek(u->bf, pos, PIR_SEEK_SET);
        }
        u->need_trunc = 0;
    }
    return 0;
}

static void f77_flush_all_units(void) {
    size_t i;
    for (i = 0; i < g_unit_count; i++) {
        if (g_units[i].is_open && g_units[i].bf && !g_units[i].is_std) {
            (void)unit_flush_trunc(&g_units[i]);
            (void)pir_bf_close(g_units[i].bf);
            __pir_os_free(g_units[i].bf);
            g_units[i].bf = NULL;
            g_units[i].is_open = 0;
        }
    }
    if (g_std_bf_inited) {
        (void)pir_bf_flush(&g_bf_stdout);
        (void)pir_bf_flush(&g_bf_stderr);
    }
}

static void init_units(void) {
    F77Unit *u;
    if (g_units_inited) return;
    g_units_inited = 1;
    init_std_bfs();
    (void)__pir_os_atexit(f77_flush_all_units);
    u = alloc_unit_slot(0);
    if (u) { u->bf = &g_bf_stderr; u->is_open = 1; u->is_std = 1; u->form_known = 1; }
    u = alloc_unit_slot(5);
    if (u) { u->bf = &g_bf_stdin;  u->is_open = 1; u->is_std = 1; u->form_known = 1; }
    u = alloc_unit_slot(6);
    if (u) { u->bf = &g_bf_stdout; u->is_open = 1; u->is_std = 1; u->form_known = 1; }
}

static F77Unit *find_unit(ftnint unum) {
    size_t i;
    init_units();
    if (unum < 0) return NULL;
    for (i = 0; i < g_unit_count; i++) {
        if (g_units[i].is_open && g_units[i].unit_num == unum) {
            return &g_units[i];
        }
    }
    return NULL;
}

static PirBufFile *open_file_with_status(const char *fname, char status_ch, int unformatted, int *out_scratch) {
    PirBufFile *bf = (PirBufFile *)__pir_os_alloc((int64_t)sizeof(PirBufFile));
    int32_t rc = PIR_ERR_GENERIC;
    (void)unformatted;
    *out_scratch = 0;
    if (!bf) return NULL;

    switch (status_ch) {
        case 'S':
            *out_scratch = 1;
            rc = pir_bf_open_temp(bf);
            break;
        case 'O':
            rc = pir_bf_open(bf, fname, PIR_O_RDWR, 0666);
            if (rc < 0) rc = pir_bf_open(bf, fname, PIR_O_RDONLY, 0666);
            break;
        case 'N':
            rc = pir_bf_open(bf, fname, PIR_O_RDWR | PIR_O_CREAT | PIR_O_EXCL, 0666);
            break;
        case 'R':
            rc = pir_bf_open(bf, fname, PIR_O_RDWR | PIR_O_CREAT | PIR_O_TRUNC, 0666);
            break;
        case 'U':
        case '\0':
        default:
            rc = pir_bf_open(bf, fname, PIR_O_RDWR, 0666);
            if (rc == PIR_ERR_NOENT) {
                rc = pir_bf_open(bf, fname, PIR_O_RDWR | PIR_O_CREAT | PIR_O_TRUNC, 0666);
            } else if (rc < 0) {
                rc = pir_bf_open(bf, fname, PIR_O_RDONLY, 0666);
            }
            break;
    }
    if (rc < 0) {
        __pir_os_free(bf);
        return NULL;
    }
    return bf;
}

/* form_mode: 0 = formatted, 1 = unformatted, -1 = form not yet known (e.g. ENDFILE) */
static F77Unit *get_unit(ftnint unum, int form_mode) {
    F77Unit *u;
    char buf[64];
    int scratch = 0;
    PirBufFile *bf;

    init_units();
    if (unum < 0) return NULL;
    u = find_unit(unum);
    if (u) return u;

    snprintf(buf, sizeof(buf), "fort.%d", (int)unum);
    bf = open_file_with_status(buf, 'U', form_mode != 0, &scratch);
    if (!bf) return NULL;

    u = alloc_unit_slot(unum);
    if (!u) {
        (void)pir_bf_close(bf);
        __pir_os_free(bf);
        return NULL;
    }
    u->unit_num = unum;
    u->bf = bf;
    u->is_open = 1;
    u->is_std = 0;
    u->is_scratch = scratch;
    u->is_unformatted = (form_mode == 1) ? 1 : 0;
    u->form_known = (form_mode >= 0) ? 1 : 0;
    u->is_direct = 0;
    u->blank_zero = 0;
    u->at_endfile = 0;
    u->need_trunc = 0;
    u->recl = 0;
    u->nextrec = 1;
    u->last_op = DIR_NONE;
    snprintf(u->fname, sizeof(u->fname), "%s", buf);
    return u;
}

static int unit_bind_form(F77Unit *u, int want_unformatted) {
    if (!u) return 0;
    if (!u->form_known) {
        u->is_unformatted = want_unformatted ? 1 : 0;
        u->form_known = 1;
        return 1;
    }
    return (u->is_unformatted == (want_unformatted ? 1 : 0));
}

static void unit_sync_dir(F77Unit *u, IoDir next_dir) {
    if (!u || !u->bf) return;
    if (u->last_op != DIR_NONE && u->last_op != next_dir) {
        if (u->last_op == DIR_WRITE) {
            (void)unit_flush_trunc(u);
        }
        (void)pir_bf_seek(u->bf, 0, PIR_SEEK_CUR);
    }
    u->last_op = next_dir;
}

static ftnint ctrl_fail(ftnflag errflag, int code, const char *msg) {
    if (errflag) return code;
    rt_err_printf("f77rt: I/O error %d: %s\n", code, msg ? msg : "I/O failure");
    (void)pir_bf_flush(&g_bf_stderr);
    f77_flush_all_units();
    __pir_os_exit(1);
    return code;
}

/* Current I/O session state */
typedef enum {
    IO_NONE = 0,
    IO_WSLE, IO_RSLE,
    IO_WSFE, IO_RSFE,
    IO_WDFE, IO_RDFE,
    IO_WSFI, IO_RSFI,
    IO_WSLI, IO_RSLI,
    IO_WSUE, IO_RSUE,
    IO_WDUE, IO_RDUE
} IoMode;

#define MAX_FMT_GROUPS 64

typedef struct {
    const char *start;
    int repeat;
    int remaining;
} FmtGroup;

static struct {
    IoMode      mode;
    F77Unit    *unit;
    PirBufFile *bf;
    ftnflag     cierr;
    ftnflag  ciend;
    ftnint   err_code;
    int      first_item;

    /* Direct-access tracking */
    size_t   direct_recl;
    ftnint   direct_rec;

    /* Internal file buffer */
    char    *int_buf;
    ftnint   int_rlen;
    ftnint   int_rnum;
    ftnint   int_cur_rec;
    ftnint   int_pos;

    /* Dynamically grown input line buffer */
    char    *line_buf;
    size_t   line_cap;
    size_t   line_len;
    size_t   line_pos;
    int      line_loaded;

    /* Dynamically grown formatted output line buffer (supports T/TL/TR) */
    char    *out_buf;
    size_t   out_cap;
    size_t   out_len;
    size_t   out_pos;
    int      suppress_nl;

    /* Unformatted staging / record tracking */
    unsigned char *uf_buf;
    size_t   uf_len;
    size_t   uf_cap;
    size_t   uf_rec_len;
    size_t   uf_rec_rem;

    /* List-directed I/O state */
    int      ld_last_was_char;
    int      ld_after_val_no_comma;
    int      ld_slash;
    int      ld_rep_rem;
    int      ld_rep_is_null;
    int      ld_rep_is_complex;
    double   ld_rep_re;
    double   ld_rep_im;
    char    *ld_str;
    size_t   ld_str_len;
    size_t   ld_str_cap;

    /* FORMAT parser state */
    const char *fmt_str;
    const char *fmt_ptr;
    const char *fmt_revert_ptr;
    FmtGroup groups[MAX_FMT_GROUPS];
    int      grp_depth;
    int      item_rep_rem;
    char     cur_desc;
    int      cur_w;
    int      cur_d;
    int      cur_m;
    int      cur_e;
    int      scale_k;
    int      blank_zero;
    int      sign_plus;
} g_io;

static void io_reset_session(void) {
    __pir_os_free(g_io.uf_buf);
    __pir_os_free(g_io.line_buf);
    __pir_os_free(g_io.out_buf);
    __pir_os_free(g_io.ld_str);
    memset(&g_io, 0, sizeof(g_io));
}

static ftnint io_fail(int code, int is_eof, const char *msg) {
    if (is_eof) {
        if (g_io.unit && !g_io.unit->is_direct) {
            g_io.unit->at_endfile = 1;
        }
        g_io.err_code = -1;
        if (g_io.ciend) return -1;
        rt_err_printf("f77rt: end of file (%s)\n", msg ? msg : "EOF");
        (void)pir_bf_flush(&g_bf_stderr);
        f77_flush_all_units();
        __pir_os_exit(1);
        return -1;
    }
    if (code <= 0) code = 1;
    g_io.err_code = code;
    if (g_io.cierr) return code;
    rt_err_printf("f77rt: I/O error %d: %s\n", code, msg ? msg : "I/O failure");
    (void)pir_bf_flush(&g_bf_stderr);
    f77_flush_all_units();
    __pir_os_exit(1);
    return code;
}

static int ensure_char_buf(char **bufp, size_t *capp, size_t need) {
    if (need <= *capp) return 1;
    size_t ncap = *capp ? *capp * 2 : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) return 0;
        ncap *= 2;
    }
    char *nb = (char *)__pir_os_realloc(*bufp, (int64_t)ncap);
    if (!nb) return 0;
    *bufp = nb;
    *capp = ncap;
    return 1;
}

/* Buffered output helpers for formatted WRITE (supports T/TL/TR) */
static void fmt_out_putc(char c) {
    if (g_io.err_code != 0) return;
    if (!ensure_char_buf(&g_io.out_buf, &g_io.out_cap, g_io.out_pos + 1)) {
        (void)io_fail(121, 0, "out of memory in formatted write");
        return;
    }
    if (g_io.out_pos > g_io.out_len) {
        memset(g_io.out_buf + g_io.out_len, ' ', g_io.out_pos - g_io.out_len);
    }
    g_io.out_buf[g_io.out_pos++] = c;
    if (g_io.out_pos > g_io.out_len) g_io.out_len = g_io.out_pos;
}

static void fmt_out_puts_n(const char *s, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) fmt_out_putc(s[i]);
}

/* Direct output helpers for list-directed WRITE (external & internal) */
static void ld_putc(char c) {
    if (g_io.err_code != 0) return;
    if (g_io.mode == IO_WSLI) {
        if (c == '\n') {
            if (g_io.int_cur_rec < g_io.int_rnum) {
                size_t off = (size_t)g_io.int_cur_rec * (size_t)g_io.int_rlen;
                while (g_io.int_pos < g_io.int_rlen) {
                    g_io.int_buf[off + (size_t)g_io.int_pos++] = ' ';
                }
            }
            g_io.int_cur_rec++;
            g_io.int_pos = 0;
            return;
        }
        if (g_io.int_pos >= g_io.int_rlen) {
            g_io.int_cur_rec++;
            g_io.int_pos = 0;
        }
        if (g_io.int_cur_rec >= g_io.int_rnum) {
            (void)io_fail(144, 0, "internal list-directed write overflow");
            return;
        }
        g_io.int_buf[(size_t)g_io.int_cur_rec * (size_t)g_io.int_rlen + (size_t)g_io.int_pos] = c;
        g_io.int_pos++;
    } else if (g_io.bf) {
        if (pir_bf_putc(g_io.bf, (unsigned char)c) < 0) {
            (void)io_fail(145, 0, "list-directed write failed");
        }
    }
}

static void ld_puts_n(const char *s, size_t n) {
    size_t i;
    for (i = 0; i < n && g_io.err_code == 0; i++) ld_putc(s[i]);
}

static int io_load_line(void) {
    if (g_io.mode == IO_RSFI || g_io.mode == IO_RSLI) {
        if (g_io.int_cur_rec >= g_io.int_rnum) return 0;
        size_t n = (size_t)g_io.int_rlen;
        if (!ensure_char_buf(&g_io.line_buf, &g_io.line_cap, n + 1)) {
            (void)io_fail(121, 0, "out of memory reading internal line");
            return 0;
        }
        if (n > 0) {
            size_t off = (size_t)g_io.int_cur_rec * (size_t)g_io.int_rlen;
            memcpy(g_io.line_buf, g_io.int_buf + off, n);
        }
        g_io.line_buf[n] = '\0';
        g_io.line_len = n;
        g_io.line_pos = 0;
        g_io.int_cur_rec++;
        g_io.line_loaded = 1;
        return 1;
    }
    if (g_io.mode == IO_RDFE) {
        size_t n = g_io.direct_recl;
        if (!g_io.bf) return 0;
        if (!ensure_char_buf(&g_io.line_buf, &g_io.line_cap, n + 1)) {
            (void)io_fail(121, 0, "out of memory reading direct record");
            return 0;
        }
        int64_t got = pir_bf_read(g_io.bf, g_io.line_buf, (int64_t)n);
        if (got != (int64_t)n) return 0;
        g_io.line_buf[n] = '\0';
        g_io.line_len = n;
        g_io.line_pos = 0;
        g_io.line_loaded = 1;
        g_io.direct_rec++;
        if (g_io.unit) g_io.unit->nextrec = g_io.direct_rec;
        return 1;
    }
    if (!g_io.bf) return 0;
    if (!ensure_char_buf(&g_io.line_buf, &g_io.line_cap, 256)) {
        (void)io_fail(121, 0, "out of memory reading line");
        return 0;
    }
    g_io.line_len = 0;
    for (;;) {
        int32_t ch = pir_bf_getc(g_io.bf);
        if (ch < 0) {
            if (g_io.line_len == 0) return 0;
            break;
        }
        if (ch == '\n') break;
        if (!ensure_char_buf(&g_io.line_buf, &g_io.line_cap, g_io.line_len + 2)) {
            (void)io_fail(121, 0, "out of memory reading line");
            return 0;
        }
        g_io.line_buf[g_io.line_len++] = (char)ch;
    }
    while (g_io.line_len > 0 && g_io.line_buf[g_io.line_len - 1] == '\r') {
        g_io.line_len--;
    }
    g_io.line_buf[g_io.line_len] = '\0';
    g_io.line_pos = 0;
    g_io.line_loaded = 1;
    return 1;
}

/* Shared Fortran LOGICAL parser for LOGICAL*1 / *2 / *4 (list-directed & formatted) */
static int parse_f_logical(const char *s, int *out_val) {
    while (*s && (*s == ' ' || *s == '\t')) s++;
    if (*s == '.') s++;
    if (*s == 'T' || *s == 't') { *out_val = 1; return 1; }
    if (*s == 'F' || *s == 'f') { *out_val = 0; return 1; }
    return 0;
}

/* Shared strict Fortran real parser supporting D/d/E/e, sign-only exponents,
 * BN/BZ blank handling, implied decimal d, and scale factor kP. */
static int parse_f_real_field(const char *raw, size_t raw_len, int blank_zero,
                              int implied_d, int scale_k, int allow_blank_zero,
                              double *out_val) {
    char sbuf[128];
    char *clean = sbuf;
    size_t ccap = sizeof(sbuf);
    size_t clen = 0;
    size_t i = 0;
    int seen_nonblank = 0;

    if (raw_len + 32 > ccap) {
        ccap = raw_len + 32;
        clean = (char *)__pir_os_alloc((int64_t)ccap);
        if (!clean) return 0;
    }

    for (i = 0; i < raw_len; i++) {
        char c = raw[i];
        if (c == ' ' || c == '\t') {
            if (blank_zero && seen_nonblank) {
                clean[clen++] = '0';
            }
        } else {
            seen_nonblank = 1;
            clean[clen++] = c;
        }
    }
    clean[clen] = '\0';

    if (clen == 0) {
        if (clean != sbuf) __pir_os_free(clean);
        if (allow_blank_zero) {
            *out_val = 0.0;
            return 1;
        }
        return 0;
    }

    /* Parse mantissa and exponent into normalized C double string */
    char nbuf[160];
    char *norm = nbuf;
    size_t ncap = sizeof(nbuf);
    size_t nlen = 0;
    if (clen + 48 > ncap) {
        ncap = clen + 48;
        norm = (char *)__pir_os_alloc((int64_t)ncap);
        if (!norm) {
            if (clean != sbuf) __pir_os_free(clean);
            return 0;
        }
    }

    const char *p = clean;
    int has_dot = 0;
    int has_digit = 0;
    int has_exp = 0;
    long exp_val = 0;

    if (*p == '+' || *p == '-') norm[nlen++] = *p++;
    while (isdigit((unsigned char)*p)) {
        norm[nlen++] = *p++;
        has_digit = 1;
    }
    if (*p == '.') {
        has_dot = 1;
        norm[nlen++] = *p++;
        while (isdigit((unsigned char)*p)) {
            norm[nlen++] = *p++;
            has_digit = 1;
        }
    }
    if (!has_digit) {
        if (!allow_blank_zero) {
            if (norm != nbuf) __pir_os_free(norm);
            if (clean != sbuf) __pir_os_free(clean);
            return 0;
        }
        /* In formatted real input (ANSI X3.9-1978 §13.5.9), a mantissa with no
         * digits (only blanks, optional sign, and/or decimal point, optionally
         * followed by a valid exponent like '.', '+', '+.E00', '.D+00', 'E+00')
         * evaluates to 0.0. Validate any trailing exponent syntax strictly. */
        if (*p == 'E' || *p == 'e' || *p == 'D' || *p == 'd' ||
            (has_dot && (*p == '+' || *p == '-'))) {
            int exp_digits = 0;
            if (*p == 'E' || *p == 'e' || *p == 'D' || *p == 'd') p++;
            if (*p == '+' || *p == '-') p++;
            while (isdigit((unsigned char)*p)) {
                p++;
                exp_digits = 1;
            }
            if (!exp_digits) {
                if (norm != nbuf) __pir_os_free(norm);
                if (clean != sbuf) __pir_os_free(clean);
                return 0;
            }
        }
        if (*p != '\0') {
            if (norm != nbuf) __pir_os_free(norm);
            if (clean != sbuf) __pir_os_free(clean);
            return 0;
        }
        if (norm != nbuf) __pir_os_free(norm);
        if (clean != sbuf) __pir_os_free(clean);
        *out_val = 0.0;
        return 1;
    }

    if (*p == 'E' || *p == 'e' || *p == 'D' || *p == 'd' || *p == '+' || *p == '-') {
        int exp_sign = 1;
        int exp_digits = 0;
        has_exp = 1;
        if (*p == 'E' || *p == 'e' || *p == 'D' || *p == 'd') p++;
        if (*p == '+') p++;
        else if (*p == '-') { exp_sign = -1; p++; }
        while (isdigit((unsigned char)*p)) {
            if (exp_val < 100000L) exp_val = exp_val * 10L + (*p - '0');
            p++;
            exp_digits = 1;
        }
        if (!exp_digits) {
            if (norm != nbuf) __pir_os_free(norm);
            if (clean != sbuf) __pir_os_free(clean);
            return 0;
        }
        exp_val *= exp_sign;
    }

    if (*p != '\0') {
        if (norm != nbuf) __pir_os_free(norm);
        if (clean != sbuf) __pir_os_free(clean);
        return 0;
    }

    if (!has_dot && implied_d != 0) exp_val -= (long)implied_d;
    if (!has_exp && scale_k != 0)   exp_val -= (long)scale_k;

    if (exp_val != 0) {
        int w = snprintf(norm + nlen, ncap - nlen, "e%ld", exp_val);
        if (w > 0) nlen += (size_t)w;
    } else {
        norm[nlen] = '\0';
    }

    char *endp = NULL;
    double val = strtod(norm, &endp);
    int ok = (endp != norm && *endp == '\0');
    if (norm != nbuf) __pir_os_free(norm);
    if (clean != sbuf) __pir_os_free(clean);
    if (!ok) return 0;
    *out_val = val;
    return 1;
}

static int parse_f_int_field(const char *raw, size_t raw_len, int blank_zero,
                             int allow_blank_zero, long long *out_val) {
    char sbuf[128];
    char *clean = sbuf;
    size_t ccap = sizeof(sbuf);
    size_t clen = 0;
    size_t i;
    int seen_nonblank = 0;

    if (raw_len + 2 > ccap) {
        ccap = raw_len + 2;
        clean = (char *)__pir_os_alloc((int64_t)ccap);
        if (!clean) return 0;
    }
    for (i = 0; i < raw_len; i++) {
        char c = raw[i];
        if (c == ' ' || c == '\t') {
            if (blank_zero && seen_nonblank) clean[clen++] = '0';
        } else {
            seen_nonblank = 1;
            clean[clen++] = c;
        }
    }
    clean[clen] = '\0';

    if (clen == 0) {
        if (clean != sbuf) __pir_os_free(clean);
        if (allow_blank_zero) { *out_val = 0; return 1; }
        return 0;
    }

    const char *p = clean;
    int neg = 0;
    if (*p == '+') p++;
    else if (*p == '-') { neg = 1; p++; }
    if (!isdigit((unsigned char)*p)) {
        if (clean != sbuf) __pir_os_free(clean);
        return 0;
    }
    uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1ULL) : (uint64_t)INT64_MAX;
    uint64_t acc = 0;
    int overflow = 0;
    while (isdigit((unsigned char)*p)) {
        uint64_t d = (uint64_t)(*p - '0');
        if (acc > (limit - d) / 10ULL) {
            overflow = 1;
        } else {
            acc = acc * 10ULL + d;
        }
        p++;
    }
    if (*p != '\0' || overflow) {
        if (clean != sbuf) __pir_os_free(clean);
        return 0;
    }
    if (clean != sbuf) __pir_os_free(clean);
    if (neg) {
        *out_val = (acc == (uint64_t)INT64_MAX + 1ULL)
                   ? (long long)INT64_MIN
                   : -(long long)acc;
    } else {
        *out_val = (long long)acc;
    }
    return 1;
}

/* =========================================================================
 * List-Directed I/O (s_wsle / s_rsle / s_wsli / s_rsli / do_lio / e_*)
 * ========================================================================= */

typedef enum {
    LD_EOF   = 0,
    LD_VALUE = 1,
    LD_NULL  = 2,
    LD_SLASH = 3,
    LD_ERR   = -1
} LdStatus;

static int ld_str_reset(void) {
    if (!ensure_char_buf(&g_io.ld_str, &g_io.ld_str_cap, 64)) return 0;
    g_io.ld_str_len = 0;
    g_io.ld_str[0] = '\0';
    return 1;
}

static int ld_str_push(char c) {
    if (!ensure_char_buf(&g_io.ld_str, &g_io.ld_str_cap, g_io.ld_str_len + 2)) return 0;
    g_io.ld_str[g_io.ld_str_len++] = c;
    g_io.ld_str[g_io.ld_str_len] = '\0';
    return 1;
}

static int ld_skip_ws_multiline(void) {
    for (;;) {
        if (!g_io.line_loaded || g_io.line_pos >= g_io.line_len) {
            if (!io_load_line()) return 0;
        }
        while (g_io.line_pos < g_io.line_len &&
               (g_io.line_buf[g_io.line_pos] == ' ' || g_io.line_buf[g_io.line_pos] == '\t')) {
            g_io.line_pos++;
        }
        if (g_io.line_pos < g_io.line_len) return 1;
    }
}

static void ld_consume_post_sep(void) {
    while (g_io.line_pos < g_io.line_len &&
           (g_io.line_buf[g_io.line_pos] == ' ' || g_io.line_buf[g_io.line_pos] == '\t')) {
        g_io.line_pos++;
    }
    if (g_io.line_pos < g_io.line_len && g_io.line_buf[g_io.line_pos] == ',') {
        g_io.line_pos++;
        g_io.ld_after_val_no_comma = 0;
    } else if (g_io.line_pos >= g_io.line_len) {
        g_io.ld_after_val_no_comma = 1;
    } else {
        g_io.ld_after_val_no_comma = 0;
    }
}

static int ld_parse_quoted_str(void) {
    char q = g_io.line_buf[g_io.line_pos++];
    if (!ld_str_reset()) return 0;
    for (;;) {
        if (g_io.line_pos >= g_io.line_len) {
            if (!io_load_line()) return 0;
            continue;
        }
        char c = g_io.line_buf[g_io.line_pos++];
        if (c == q) {
            if (g_io.line_pos < g_io.line_len && g_io.line_buf[g_io.line_pos] == q) {
                g_io.line_pos++;
                if (!ld_str_push(q)) return 0;
            } else {
                break;
            }
        } else {
            if (!ld_str_push(c)) return 0;
        }
    }
    return 1;
}

static int ld_parse_complex(double *out_re, double *out_im) {
    char num[128];
    size_t k;

    /* Consume '(' */
    g_io.line_pos++;
    if (!ld_skip_ws_multiline()) return 0;

    k = 0;
    while (g_io.line_pos < g_io.line_len) {
        char c = g_io.line_buf[g_io.line_pos];
        if (c == ',' || c == ')' || c == ' ' || c == '\t') break;
        if (k + 1 >= sizeof(num)) return 0;
        num[k++] = c;
        g_io.line_pos++;
    }
    num[k] = '\0';
    if (!parse_f_real_field(num, k, 0, 0, 0, 0, out_re)) return 0;

    if (!ld_skip_ws_multiline()) return 0;
    if (g_io.line_buf[g_io.line_pos] != ',') return 0;
    g_io.line_pos++;

    if (!ld_skip_ws_multiline()) return 0;
    k = 0;
    while (g_io.line_pos < g_io.line_len) {
        char c = g_io.line_buf[g_io.line_pos];
        if (c == ')' || c == ' ' || c == '\t' || c == ',') break;
        if (k + 1 >= sizeof(num)) return 0;
        num[k++] = c;
        g_io.line_pos++;
    }
    num[k] = '\0';
    if (!parse_f_real_field(num, k, 0, 0, 0, 0, out_im)) return 0;

    if (!ld_skip_ws_multiline()) return 0;
    if (g_io.line_buf[g_io.line_pos] != ')') return 0;
    g_io.line_pos++;
    return 1;
}

static LdStatus ld_next_item(ftnint target_type) {
    if (g_io.ld_slash) return LD_SLASH;

    if (g_io.ld_rep_rem > 0) {
        g_io.ld_rep_rem--;
        return g_io.ld_rep_is_null ? LD_NULL : LD_VALUE;
    }

    if (!ld_skip_ws_multiline()) return LD_EOF;

    /* Per ANSI X3.9-1978 §13.6, end-of-record is equivalent to a blank, so a
     * comma at the start of the next line after a blank/EOL-terminated value
     * completes that single value separator rather than introducing a null. */
    if (g_io.ld_after_val_no_comma) {
        g_io.ld_after_val_no_comma = 0;
        if (g_io.line_buf[g_io.line_pos] == ',') {
            g_io.line_pos++;
            if (!ld_skip_ws_multiline()) return LD_EOF;
        }
    }

    char c = g_io.line_buf[g_io.line_pos];
    if (c == '/') {
        g_io.ld_slash = 1;
        g_io.line_pos++;
        return LD_SLASH;
    }
    if (c == ',') {
        g_io.line_pos++;
        return LD_NULL;
    }

    /* Check for repeat count: <positive digits>* */
    int rep = 1;
    if (isdigit((unsigned char)c)) {
        size_t p = g_io.line_pos;
        long rv = 0;
        while (p < g_io.line_len && isdigit((unsigned char)g_io.line_buf[p])) {
            if (rv < 100000000L) rv = rv * 10L + (g_io.line_buf[p] - '0');
            p++;
        }
        if (p < g_io.line_len && g_io.line_buf[p] == '*') {
            if (rv <= 0) return LD_ERR;
            rep = (int)rv;
            g_io.line_pos = p + 1;
            /* Check for null repeat: r* followed by separator or end-of-line */
            if (g_io.line_pos >= g_io.line_len ||
                g_io.line_buf[g_io.line_pos] == ' ' ||
                g_io.line_buf[g_io.line_pos] == '\t' ||
                g_io.line_buf[g_io.line_pos] == ',' ||
                g_io.line_buf[g_io.line_pos] == '/') {
                ld_consume_post_sep();
                g_io.ld_rep_is_null = 1;
                g_io.ld_rep_is_complex = 0;
                g_io.ld_rep_rem = rep - 1;
                return LD_NULL;
            }
            c = g_io.line_buf[g_io.line_pos];
        }
    }

    g_io.ld_rep_is_null = 0;
    g_io.ld_rep_is_complex = 0;

    if ((target_type == 6 || target_type == 7) && c == '(') {
        if (!ld_parse_complex(&g_io.ld_rep_re, &g_io.ld_rep_im)) return LD_ERR;
        ld_consume_post_sep();
        g_io.ld_rep_is_complex = 1;
        g_io.ld_rep_rem = rep - 1;
        return LD_VALUE;
    }

    if (c == '\'' || c == '"') {
        if (!ld_parse_quoted_str()) return LD_ERR;
        ld_consume_post_sep();
        g_io.ld_rep_rem = rep - 1;
        return LD_VALUE;
    }

    if (!ld_str_reset()) return LD_ERR;
    while (g_io.line_pos < g_io.line_len) {
        char ch = g_io.line_buf[g_io.line_pos];
        if (ch == ' ' || ch == '\t' || ch == ',' || ch == '/') break;
        if (!ld_str_push(ch)) return LD_ERR;
        g_io.line_pos++;
    }
    ld_consume_post_sep();
    g_io.ld_rep_rem = rep - 1;
    return LD_VALUE;
}

ftnint s_wsle(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = get_unit(a->ciunit, 0);
    if (!u || !u->bf) return io_fail(100, 0, "invalid unit in list-directed write");
    if (u->is_direct) return io_fail(105, 0, "list-directed write on direct-access unit");
    if (!unit_bind_form(u, 0)) return io_fail(106, 0, "list-directed write on unformatted unit");
    unit_sync_dir(u, DIR_WRITE);
    u->at_endfile = 0;
    if (!u->is_std) u->need_trunc = 1;
    g_io.mode = IO_WSLE;
    g_io.unit = u;
    g_io.bf = u->bf;
    g_io.first_item = 1;
    return 0;
}

ftnint e_wsle(void) {
    if (g_io.err_code == 0) {
        ld_putc('\n');
        if (g_io.bf && g_io.unit && g_io.unit->last_op == DIR_WRITE) (void)pir_bf_flush(g_io.bf);
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_rsle(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = get_unit(a->ciunit, 0);
    if (!u || !u->bf) return io_fail(100, 0, "invalid unit in list-directed read");
    if (u->is_direct) return io_fail(105, 0, "list-directed read on direct-access unit");
    if (!unit_bind_form(u, 0)) return io_fail(106, 0, "list-directed read on unformatted unit");
    unit_sync_dir(u, DIR_READ);
    g_io.mode = IO_RSLE;
    g_io.unit = u;
    g_io.bf = u->bf;
    return 0;
}

ftnint e_rsle(void) {
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_wsli(icilist *a) {
    io_reset_session();
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    if (!a->iciunit || a->icirlen < 0 || a->icirnum < 0) {
        return io_fail(153, 0, "invalid internal file in list-directed write");
    }
    g_io.mode = IO_WSLI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    g_io.first_item = 1;
    return 0;
}

ftnint e_wsli(void) {
    if (g_io.err_code == 0 && g_io.int_cur_rec < g_io.int_rnum) {
        size_t off = (size_t)g_io.int_cur_rec * (size_t)g_io.int_rlen;
        while (g_io.int_pos < g_io.int_rlen) {
            g_io.int_buf[off + (size_t)g_io.int_pos++] = ' ';
        }
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_rsli(icilist *a) {
    io_reset_session();
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    if (!a->iciunit || a->icirlen < 0 || a->icirnum < 0) {
        return io_fail(153, 0, "invalid internal file in list-directed read");
    }
    g_io.mode = IO_RSLI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    return 0;
}

ftnint e_rsli(void) {
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

static void ld_write_item(const char *s, size_t slen, int need_space) {
    if (g_io.mode == IO_WSLI && g_io.int_rlen > 0) {
        size_t total = slen + (need_space ? 1u : 0u);
        if (g_io.int_pos > 0 && (size_t)g_io.int_pos + total > (size_t)g_io.int_rlen) {
            ld_putc('\n');
            if (g_io.err_code != 0) return;
            need_space = 1;
        }
    }
    if (need_space) ld_putc(' ');
    ld_puts_n(s, slen);
}

ftnint do_lio(const ftnint *typep, const ftnint *nump, char *ptr, ftnlen len) {
    ftnint type = *typep;
    ftnint num = *nump;
    ftnint i;
    char buf[128];

    if (g_io.err_code != 0) return g_io.err_code;
    if (num <= 0) return 0;

    if (g_io.mode == IO_WSLE || g_io.mode == IO_WSLI) {
        for (i = 0; i < num && g_io.err_code == 0; i++) {
            char *p = ptr + (size_t)i * (size_t)len;
            int is_char = (type == 9);
            /* ANSI X3.9-1978 §13.6: each output record begins with a blank;
             * items are separated by a blank except consecutive character values. */
            int need_sp = g_io.first_item ? 1 : !(is_char && g_io.ld_last_was_char);
            g_io.first_item = 0;
            g_io.ld_last_was_char = is_char;
            switch (type) {
                case 2: {
                    shortint v; memcpy(&v, p, sizeof(v));
                    int n = snprintf(buf, sizeof(buf), "%d", (int)v);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 3: {
                    ftnint v; memcpy(&v, p, sizeof(v));
                    int n = snprintf(buf, sizeof(buf), "%d", (int)v);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 11: {
                    integer1 v; memcpy(&v, p, sizeof(v));
                    int n = snprintf(buf, sizeof(buf), "%d", (int)v);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 14: {
                    longint v; memcpy(&v, p, sizeof(v));
                    int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 4: {
                    float v; memcpy(&v, p, sizeof(v));
                    double dv = (v == 0.0f) ? 0.0 : (double)v;
                    int n = snprintf(buf, sizeof(buf), "%.7G", dv);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 5: {
                    double v; memcpy(&v, p, sizeof(v));
                    if (v == 0.0) v = 0.0;
                    int n = snprintf(buf, sizeof(buf), "%.15G", v);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 6: {
                    F77Complex v; memcpy(&v, p, sizeof(v));
                    double vr = (v.r == 0.0f) ? 0.0 : (double)v.r;
                    double vi = (v.i == 0.0f) ? 0.0 : (double)v.i;
                    int n = snprintf(buf, sizeof(buf), "(%.7G,%.7G)", vr, vi);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 7: {
                    F77DComplex v; memcpy(&v, p, sizeof(v));
                    double vr = (v.r == 0.0) ? 0.0 : v.r;
                    double vi = (v.i == 0.0) ? 0.0 : v.i;
                    int n = snprintf(buf, sizeof(buf), "(%.15G,%.15G)", vr, vi);
                    ld_write_item(buf, (size_t)n, need_sp);
                    break;
                }
                case 8: {
                    ftnint v; memcpy(&v, p, sizeof(v));
                    char ch = v ? 'T' : 'F';
                    ld_write_item(&ch, 1, need_sp);
                    break;
                }
                case 12: {
                    integer1 v; memcpy(&v, p, sizeof(v));
                    char ch = v ? 'T' : 'F';
                    ld_write_item(&ch, 1, need_sp);
                    break;
                }
                case 13: {
                    shortint v; memcpy(&v, p, sizeof(v));
                    char ch = v ? 'T' : 'F';
                    ld_write_item(&ch, 1, need_sp);
                    break;
                }
                case 9:
                    if (len > 0) ld_write_item(p, (size_t)len, need_sp);
                    break;
                default:
                    break;
            }
        }
        return g_io.err_code;
    }

    /* List-directed READ */
    for (i = 0; i < num; i++) {
        char *p = ptr + (size_t)i * (size_t)len;
        LdStatus st = ld_next_item(type);
        if (st == LD_SLASH) return 0;
        if (st == LD_NULL) continue; /* leave target unchanged */
        if (st == LD_EOF) return io_fail(0, 1, "EOF in list-directed read");
        if (st == LD_ERR) return io_fail(140, 0, "syntax error in list-directed read");

        switch (type) {
            case 2:
            case 3:
            case 11:
            case 14: {
                long long iv = 0;
                if (g_io.ld_rep_is_complex ||
                    !parse_f_int_field(g_io.ld_str, g_io.ld_str_len, 0, 0, &iv)) {
                    return io_fail(140, 0, "invalid integer in list-directed read");
                }
                if (type == 2)       { shortint v = (shortint)iv; memcpy(p, &v, sizeof(v)); }
                else if (type == 3)  { ftnint v = (ftnint)iv;     memcpy(p, &v, sizeof(v)); }
                else if (type == 11) { integer1 v = (integer1)iv; memcpy(p, &v, sizeof(v)); }
                else                 { longint v = (longint)iv;   memcpy(p, &v, sizeof(v)); }
                break;
            }
            case 4:
            case 5: {
                double dv = 0.0;
                if (g_io.ld_rep_is_complex ||
                    !parse_f_real_field(g_io.ld_str, g_io.ld_str_len, 0, 0, 0, 0, &dv)) {
                    return io_fail(141, 0, "invalid real in list-directed read");
                }
                if (type == 4) { float v = (float)dv; memcpy(p, &v, sizeof(v)); }
                else           { memcpy(p, &dv, sizeof(dv)); }
                break;
            }
            case 6: {
                if (!g_io.ld_rep_is_complex) {
                    return io_fail(142, 0, "invalid complex in list-directed read");
                }
                F77Complex v = { (float)g_io.ld_rep_re, (float)g_io.ld_rep_im };
                memcpy(p, &v, sizeof(v));
                break;
            }
            case 7: {
                if (!g_io.ld_rep_is_complex) {
                    return io_fail(142, 0, "invalid double complex in list-directed read");
                }
                F77DComplex v = { g_io.ld_rep_re, g_io.ld_rep_im };
                memcpy(p, &v, sizeof(v));
                break;
            }
            case 8:
            case 12:
            case 13: {
                int lv = 0;
                if (g_io.ld_rep_is_complex || !parse_f_logical(g_io.ld_str, &lv)) {
                    return io_fail(143, 0, "invalid logical in list-directed read");
                }
                if (type == 8)       { ftnint v = (ftnint)lv;     memcpy(p, &v, sizeof(v)); }
                else if (type == 12) { integer1 v = (integer1)lv; memcpy(p, &v, sizeof(v)); }
                else                 { shortint v = (shortint)lv; memcpy(p, &v, sizeof(v)); }
                break;
            }
            case 9:
                s_copy(p, g_io.ld_str ? g_io.ld_str : "", len, (ftnlen)g_io.ld_str_len);
                break;
            default:
                break;
        }
    }
    return 0;
}

/* =========================================================================
 * Formatted I/O Engine (ANSI F77 FORMAT: I, F, E, D, G, A, L, X, T/TL/TR,
 *                       kP, BN/BZ, S/SP/SS, /, :, $, '...', nH, reversion)
 * ========================================================================= */

static ftnint fmt_end_record(int is_write, int suppress_nl) {
    if (g_io.err_code != 0) return g_io.err_code;
    if (is_write) {
        if (g_io.mode == IO_WSFI) {
            if (g_io.int_cur_rec >= g_io.int_rnum) {
                return io_fail(150, 0, "internal formatted write past end of array");
            }
            if (g_io.out_len > (size_t)g_io.int_rlen) {
                return io_fail(151, 0, "internal formatted write exceeds record length");
            }
            size_t off = (size_t)g_io.int_cur_rec * (size_t)g_io.int_rlen;
            if (g_io.out_len > 0) {
                memcpy(g_io.int_buf + off, g_io.out_buf, g_io.out_len);
            }
            if (g_io.out_len < (size_t)g_io.int_rlen) {
                memset(g_io.int_buf + off + g_io.out_len, ' ',
                       (size_t)g_io.int_rlen - g_io.out_len);
            }
            g_io.int_cur_rec++;
        } else if (g_io.mode == IO_WDFE) {
            if (g_io.out_len > g_io.direct_recl) {
                return io_fail(116, 0, "formatted direct write exceeds RECL");
            }
            if (g_io.out_len > 0 &&
                pir_bf_write(g_io.bf, g_io.out_buf, (int64_t)g_io.out_len) != (int64_t)g_io.out_len) {
                return io_fail(116, 0, "formatted direct write failed");
            }
            size_t pad = g_io.direct_recl - g_io.out_len;
            while (pad-- > 0) {
                if (pir_bf_putc(g_io.bf, ' ') < 0) {
                    return io_fail(116, 0, "formatted direct write pad failed");
                }
            }
            g_io.direct_rec++;
            if (g_io.unit) g_io.unit->nextrec = g_io.direct_rec;
        } else if (g_io.bf) {
            if (g_io.out_len > 0 &&
                pir_bf_write(g_io.bf, g_io.out_buf, (int64_t)g_io.out_len) != (int64_t)g_io.out_len) {
                return io_fail(154, 0, "formatted write failed");
            }
            if (!suppress_nl && pir_bf_putc(g_io.bf, '\n') < 0) {
                return io_fail(154, 0, "formatted write newline failed");
            }
        }
        g_io.out_pos = 0;
        g_io.out_len = 0;
        return 0;
    }

    /* Formatted READ: load next record */
    if (!io_load_line()) {
        if (g_io.mode == IO_RDFE) {
            return io_fail(117, 0, "formatted direct read failed");
        }
        return io_fail(0, 1, "EOF during formatted read");
    }
    return 0;
}

static void fmt_prescan_revert(const char *start_after_outer) {
    const char *p = start_after_outer;
    const char *last_l1 = NULL;
    int depth = 0;

    while (*p) {
        if (*p == '\002' || *p == '\'' || *p == '"') {
            char q = *p++;
            while (*p) {
                if (*p == q) {
                    if (q != '\002' && p[1] == q) p += 2;
                    else { p++; break; }
                } else {
                    p++;
                }
            }
            continue;
        }
        if (*p == ')') {
            if (depth == 0) break;
            depth--;
            p++;
            continue;
        }
        if (isdigit((unsigned char)*p)) {
            const char *num_start = p;
            int n = 0;
            while (isdigit((unsigned char)*p)) {
                if (n < 100000000) n = n * 10 + (*p - '0');
                p++;
            }
            while (*p == ' ' || *p == '\t') p++;
            if (*p == 'H' || *p == 'h') {
                p++;
                while (n-- > 0 && *p) p++;
                continue;
            }
            if (*p == '(') {
                if (depth == 0) last_l1 = num_start;
                depth++;
                p++;
                continue;
            }
            continue;
        }
        if (*p == '(') {
            if (depth == 0) last_l1 = p;
            depth++;
            p++;
            continue;
        }
        p++;
    }
    g_io.fmt_revert_ptr = last_l1 ? last_l1 : start_after_outer;
}

static void fmt_init_str(const char *fmt) {
    g_io.fmt_str = fmt ? fmt : "()";
    g_io.fmt_ptr = g_io.fmt_str;
    g_io.grp_depth = 0;
    g_io.item_rep_rem = 0;
    g_io.cur_desc = 0;
    g_io.cur_w = 0;
    g_io.cur_d = 0;
    g_io.cur_m = -1;
    g_io.cur_e = -1;
    g_io.scale_k = 0;
    g_io.sign_plus = 0;
    g_io.suppress_nl = 0;
    while (*g_io.fmt_ptr && *g_io.fmt_ptr != '(') g_io.fmt_ptr++;
    if (*g_io.fmt_ptr == '(') g_io.fmt_ptr++;
    fmt_prescan_revert(g_io.fmt_ptr);
}

static int fmt_parse_int(const char **pp) {
    int v = 0, any = 0;
    while (**pp == ' ' || **pp == '\t') (*pp)++;
    while (isdigit((unsigned char)**pp)) {
        if (v < 100000000) v = v * 10 + (**pp - '0');
        (*pp)++;
        any = 1;
    }
    return any ? v : -1;
}

/* Unified FORMAT scanner.
 * trailing_only == 0: advance to next data edit descriptor (returns 1=ready, 0=end, -1=err/eof).
 * trailing_only == 1: process trailing non-data descriptors until ':', data descriptor, or end. */
static int fmt_advance(int is_write, int trailing_only) {
    if (g_io.err_code != 0) return -1;

    if (trailing_only) {
        if (g_io.item_rep_rem > 0) return 0;
    } else if (g_io.item_rep_rem > 0) {
        g_io.item_rep_rem--;
        return 1;
    }

    for (;;) {
        const char *p = g_io.fmt_ptr;
        const char *p_tok;
        int sign = 0;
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
            g_io.fmt_ptr = p;
            return 0;
        }

        if (*p == ':') {
            g_io.fmt_ptr = p + 1;
            if (trailing_only) return 0;
            continue;
        }

        if (*p == '$') {
            g_io.suppress_nl = 1;
            g_io.fmt_ptr = p + 1;
            continue;
        }

        if (*p == '\002' || *p == '\'' || *p == '"') {
            char q = *p++;
            while (*p) {
                if (*p == q) {
                    if (q != '\002' && p[1] == q) {
                        if (is_write) fmt_out_putc(q);
                        p += 2;
                    } else {
                        p++;
                        break;
                    }
                } else {
                    if (is_write) fmt_out_putc(*p);
                    p++;
                }
            }
            g_io.fmt_ptr = p;
            continue;
        }

        if (*p == '/') {
            if (fmt_end_record(is_write, 0) != 0) return -1;
            g_io.fmt_ptr = p + 1;
            continue;
        }

        p_tok = p;
        if (*p == '+') { sign = 1; p++; }
        else if (*p == '-') { sign = -1; p++; }

        rep = fmt_parse_int(&p);
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) { g_io.fmt_ptr = p; return 0; }

        if (*p == '(' && sign == 0) {
            p++;
            if (g_io.grp_depth >= MAX_FMT_GROUPS) {
                (void)io_fail(152, 0, "FORMAT parenthesis nesting too deep");
                return -1;
            }
            g_io.groups[g_io.grp_depth].start = p;
            g_io.groups[g_io.grp_depth].repeat = (rep > 0) ? rep : 1;
            g_io.groups[g_io.grp_depth].remaining = (rep > 0) ? rep : 1;
            g_io.grp_depth++;
            g_io.fmt_ptr = p;
            continue;
        }

        c = (char)toupper((unsigned char)*p++);
        if (c == 'P') {
            int k = (rep >= 0) ? rep : 0;
            if (sign < 0) k = -k;
            g_io.scale_k = k;
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'H' && sign == 0) {
            int n = (rep > 0) ? rep : 0;
            while (n-- > 0 && *p) {
                if (is_write) fmt_out_putc(*p);
                p++;
            }
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'X' && sign == 0) {
            int n = (rep > 0) ? rep : 1;
            if (is_write) g_io.out_pos += (size_t)n;
            else          g_io.line_pos += (size_t)n;
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'T' && sign == 0) {
            while (*p == ' ' || *p == '\t') p++;
            char c2 = (char)toupper((unsigned char)*p);
            if (c2 == 'L') {
                p++;
                int n = fmt_parse_int(&p);
                if (n < 0) n = 0;
                if (is_write) g_io.out_pos  = (g_io.out_pos  > (size_t)n) ? (g_io.out_pos  - (size_t)n) : 0;
                else          g_io.line_pos = (g_io.line_pos > (size_t)n) ? (g_io.line_pos - (size_t)n) : 0;
            } else if (c2 == 'R') {
                p++;
                int n = fmt_parse_int(&p);
                if (n < 0) n = 0;
                if (is_write) g_io.out_pos  += (size_t)n;
                else          g_io.line_pos += (size_t)n;
            } else {
                int col = fmt_parse_int(&p);
                size_t pos = (col > 0) ? (size_t)(col - 1) : 0;
                if (is_write) g_io.out_pos  = pos;
                else          g_io.line_pos = pos;
            }
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'S' && sign == 0) {
            while (*p == ' ' || *p == '\t') p++;
            char c2 = (char)toupper((unsigned char)*p);
            if (c2 == 'P')      { g_io.sign_plus = 1; p++; }
            else if (c2 == 'S') { g_io.sign_plus = 0; p++; }
            else                { g_io.sign_plus = 0; }
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == 'B' && sign == 0) {
            while (*p == ' ' || *p == '\t') p++;
            char c2 = (char)toupper((unsigned char)*p);
            if (c2 == 'N')      { g_io.blank_zero = 0; p++; }
            else if (c2 == 'Z') { g_io.blank_zero = 1; p++; }
            g_io.fmt_ptr = p;
            continue;
        }
        if (c == '/' && sign == 0) {
            int n = (rep > 0) ? rep : 1;
            while (n-- > 0) {
                if (fmt_end_record(is_write, 0) != 0) return -1;
            }
            g_io.fmt_ptr = p;
            continue;
        }

        /* Data edit descriptor: I, F, E, D, G, A, L */
        if (c == 'I' || c == 'F' || c == 'E' || c == 'D' || c == 'G' || c == 'A' || c == 'L') {
            if (trailing_only) {
                g_io.fmt_ptr = p_tok;
                return 0;
            }
            int w = fmt_parse_int(&p);
            int d = 0, m = -1, e = -1;
            if (*p == '.') {
                p++;
                d = fmt_parse_int(&p);
                if (d < 0) d = 0;
                if (c == 'I') m = d;
            }
            if ((c == 'E' || c == 'D' || c == 'G') && (*p == 'E' || *p == 'e')) {
                p++;
                e = fmt_parse_int(&p);
            }
            g_io.cur_desc = c;
            g_io.cur_w = (w > 0) ? w : 0;
            g_io.cur_d = d;
            g_io.cur_m = m;
            g_io.cur_e = e;
            g_io.item_rep_rem = (rep > 1) ? (rep - 1) : 0;
            g_io.fmt_ptr = p;
            return 1;
        }

        g_io.fmt_ptr = p;
    }
}

/* Numeric formatting helpers for formatted WRITE */
static void emit_numeric_field(const char *s, int w) {
    size_t slen = strlen(s);
    if (w > 0) {
        if (slen > (size_t)w) {
            int k;
            for (k = 0; k < w; k++) fmt_out_putc('*');
            return;
        }
        int pad = w - (int)slen;
        while (pad-- > 0) fmt_out_putc(' ');
    }
    fmt_out_puts_n(s, slen);
}

static void emit_stars(int w) {
    int k;
    if (w <= 0) w = 1;
    for (k = 0; k < w; k++) fmt_out_putc('*');
}

static void fmt_write_int(long long v, int w, int m, int sign_plus) {
    char dbuf[32];
    char sbuf[128];
    char *out = sbuf;
    size_t ocap = sizeof(sbuf);
    int neg = (v < 0);
    unsigned long long mag = neg ? (0ULL - (unsigned long long)v) : (unsigned long long)v;
    int dlen;

    if (m == 0 && mag == 0) {
        emit_numeric_field("", w);
        return;
    }
    dlen = snprintf(dbuf, sizeof(dbuf), "%llu", mag);
    int zpad = (m > dlen) ? (m - dlen) : 0;
    int has_sign = (neg || sign_plus) ? 1 : 0;
    size_t total = (size_t)(has_sign + zpad + dlen);
    if (total + 1 > ocap) {
        ocap = total + 1;
        out = (char *)__pir_os_alloc((int64_t)ocap);
        if (!out) { emit_stars(w); return; }
    }
    size_t pos = 0;
    if (neg) out[pos++] = '-';
    else if (sign_plus) out[pos++] = '+';
    while (zpad-- > 0) out[pos++] = '0';
    memcpy(out + pos, dbuf, (size_t)dlen);
    pos += (size_t)dlen;
    out[pos] = '\0';

    emit_numeric_field(out, w);
    if (out != sbuf) __pir_os_free(out);
}

static void fmt_write_nonfinite(double v, int w, int sign_plus) {
    if (isnan(v)) emit_numeric_field("NaN", w);
    else if (v < 0.0) emit_numeric_field("-Inf", w);
    else emit_numeric_field(sign_plus ? "+Inf" : "Inf", w);
}

static void fmt_write_F(double v, int w, int d, int scale_k, int sign_plus) {
    char sbuf[512];
    char *out = sbuf;
    size_t ocap = sizeof(sbuf);
    int needed;

    if (!isfinite(v)) { fmt_write_nonfinite(v, w, sign_plus); return; }
    if (scale_k != 0) v *= pow(10.0, (double)scale_k);
    if (!isfinite(v)) { fmt_write_nonfinite(v, w, sign_plus); return; }
    if (v == 0.0) v = 0.0; /* normalize -0.0 */
    if (d < 0) d = 0;

    const char *spec = sign_plus ? "%+.*f" : "%.*f";
    needed = snprintf(out, ocap, spec, d, v);
    if (needed < 0) { emit_stars(w); return; }
    if ((size_t)needed + 2 > ocap) {
        ocap = (size_t)needed + 4;
        out = (char *)__pir_os_alloc((int64_t)ocap);
        if (!out) { emit_stars(w); return; }
        needed = snprintf(out, ocap, spec, d, v);
    }
    if (d == 0) {
        out[needed++] = '.';
        out[needed] = '\0';
    }

    /* ANSI X3.9-1978 §13.5.9: never emit a minus sign when the rounded
     * external representation is zero (e.g. -0.0001 under F4.1 -> " 0.0"). */
    if (out[0] == '-') {
        int nonzero = 0;
        int i;
        for (i = 1; i < needed; i++) {
            if (out[i] >= '1' && out[i] <= '9') { nonzero = 1; break; }
        }
        if (!nonzero) {
            if (sign_plus) {
                out[0] = '+';
            } else {
                memmove(out, out + 1, (size_t)needed);
                needed--;
            }
        }
    }

    /* Optional leading-zero omission per ANSI F77 if width is tight by 1 */
    const char *res = out;
    if (w > 0 && needed == w + 1) {
        if (out[0] == '0' && out[1] == '.') {
            res = out + 1;
        } else if ((out[0] == '-' || out[0] == '+') && out[1] == '0' && out[2] == '.') {
            out[1] = out[0];
            res = out + 1;
        }
    }
    emit_numeric_field(res, w);
    if (out != sbuf) __pir_os_free(out);
}

static void fmt_write_ED(double v, int w, int d, int ew, int scale_k,
                         int sign_plus, char exp_ch) {
    char tbuf[256];
    char *tmp = tbuf;
    char obuf[512];
    char *out = obuf;
    size_t ocap = sizeof(obuf);
    int neg, k = scale_k, nsig, exp_val = 0;

    if (!isfinite(v)) { fmt_write_nonfinite(v, w, sign_plus); return; }
    if (d < 0) d = 0;

    neg = (v < 0.0);
    double av = fabs(v);

    if (k == 0)      nsig = d;
    else if (k > 0)  nsig = d + 1;
    else             nsig = d + k;

    if ((k > 0 && k >= d + 2) || (k < 0 && nsig <= 0)) {
        emit_stars(w);
        return;
    }

    /* Build exponent string and mantissa */
    char digs_stack[256];
    char *digs = digs_stack;
    int frac_digits = 0;
    int int_digits = 0;
    int lead_frac_zeros = 0;

    if (av == 0.0) {
        neg = 0;
        exp_val = 0;
        int_digits = 0;
        frac_digits = d;
        nsig = 0;
    } else if (nsig == 0) {
        neg = 0;
        exp_val = 0;
        int_digits = 0;
        frac_digits = 0;
    } else {
        size_t tneed = (size_t)nsig + 32;
        if (tneed > sizeof(tbuf)) {
            tmp = (char *)__pir_os_alloc((int64_t)tneed);
            if (!tmp) { emit_stars(w); return; }
        }
        if ((size_t)nsig + 2 > sizeof(digs_stack)) {
            digs = (char *)__pir_os_alloc((int64_t)((size_t)nsig + 2));
            if (!digs) {
                if (tmp != tbuf) __pir_os_free(tmp);
                emit_stars(w);
                return;
            }
        }
        snprintf(tmp, (tmp == tbuf) ? sizeof(tbuf) : tneed, "%.*e", nsig - 1, av);
        char *ep = strchr(tmp, 'e');
        if (!ep) ep = strchr(tmp, 'E');
        int e0 = ep ? atoi(ep + 1) : 0;
        int di = 0;
        const char *q = tmp;
        while (*q && q != ep && di < nsig) {
            if (isdigit((unsigned char)*q)) digs[di++] = *q;
            q++;
        }
        while (di < nsig) digs[di++] = '0';
        digs[di] = '\0';

        if (k == 0) {
            exp_val = e0 + 1;
            int_digits = 0;
            frac_digits = d;
        } else if (k > 0) {
            exp_val = e0 - (k - 1);
            int_digits = k;
            frac_digits = d - k + 1;
        } else {
            exp_val = e0 + 1 - k;
            int_digits = 0;
            lead_frac_zeros = -k;
            frac_digits = d + k;
        }
    }

    /* Format exponent part */
    char ebuf[32];
    int abs_e = (exp_val < 0) ? -exp_val : exp_val;
    char esgn = (exp_val < 0) ? '-' : '+';
    if (ew > 0) {
        int en = snprintf(ebuf, sizeof(ebuf), "%c%c%0*d", exp_ch, esgn, ew, abs_e);
        if (en < 0 || en > ew + 2) {
            if (digs != digs_stack) __pir_os_free(digs);
            if (tmp != tbuf) __pir_os_free(tmp);
            emit_stars(w);
            return;
        }
    } else if (abs_e < 100) {
        snprintf(ebuf, sizeof(ebuf), "%c%c%02d", exp_ch, esgn, abs_e);
    } else if (abs_e < 1000) {
        snprintf(ebuf, sizeof(ebuf), "%c%03d", esgn, abs_e);
    } else {
        if (digs != digs_stack) __pir_os_free(digs);
        if (tmp != tbuf) __pir_os_free(tmp);
        emit_stars(w);
        return;
    }

    size_t elen = strlen(ebuf);
    size_t oneed = (size_t)(int_digits + lead_frac_zeros + frac_digits) + elen + 8;
    if (oneed > ocap) {
        ocap = oneed;
        out = (char *)__pir_os_alloc((int64_t)ocap);
        if (!out) {
            if (digs != digs_stack) __pir_os_free(digs);
            if (tmp != tbuf) __pir_os_free(tmp);
            emit_stars(w);
            return;
        }
    }

    size_t pos = 0;
    if (neg) out[pos++] = '-';
    else if (sign_plus) out[pos++] = '+';

    if (int_digits == 0) {
        out[pos++] = '0';
        out[pos++] = '.';
        if (av == 0.0) {
            int j;
            for (j = 0; j < frac_digits; j++) out[pos++] = '0';
        } else {
            int j;
            for (j = 0; j < lead_frac_zeros; j++) out[pos++] = '0';
            if (frac_digits > 0) {
                memcpy(out + pos, digs, (size_t)frac_digits);
                pos += (size_t)frac_digits;
            }
        }
    } else {
        memcpy(out + pos, digs, (size_t)int_digits);
        pos += (size_t)int_digits;
        out[pos++] = '.';
        if (frac_digits > 0) {
            memcpy(out + pos, digs + int_digits, (size_t)frac_digits);
            pos += (size_t)frac_digits;
        }
    }
    memcpy(out + pos, ebuf, elen);
    pos += elen;
    out[pos] = '\0';

    /* Optional leading-zero omission when int_digits == 0 and width is tight by 1 */
    const char *res = out;
    if (w > 0 && int_digits == 0 && (int)pos == w + 1) {
        if (out[0] == '0' && out[1] == '.') {
            res = out + 1;
        } else if ((out[0] == '-' || out[0] == '+') && out[1] == '0' && out[2] == '.') {
            out[1] = out[0];
            res = out + 1;
        }
    }
    emit_numeric_field(res, w);

    if (out != obuf) __pir_os_free(out);
    if (digs != digs_stack) __pir_os_free(digs);
    if (tmp != tbuf) __pir_os_free(tmp);
}

static void fmt_write_G(double v, int w, int d, int ew, int scale_k, int sign_plus) {
    if (!isfinite(v)) { fmt_write_nonfinite(v, w, sign_plus); return; }
    if (d <= 0) {
        fmt_write_ED(v, w, d, ew, scale_k, sign_plus, 'E');
        return;
    }
    double av = fabs(v);
    if (av > 0.0) {
        char tbuf[256];
        char *tmp = tbuf;
        size_t tneed = (size_t)d + 32;
        if (tneed > sizeof(tbuf)) {
            tmp = (char *)__pir_os_alloc((int64_t)tneed);
            if (!tmp) { emit_stars(w); return; }
        }
        snprintf(tmp, (tmp == tbuf) ? sizeof(tbuf) : tneed, "%.*e", d - 1, av);
        char *ep = strchr(tmp, 'e');
        if (!ep) ep = strchr(tmp, 'E');
        int e0 = ep ? atoi(ep + 1) : 0;
        if (tmp != tbuf) __pir_os_free(tmp);

        int mag_n = e0 + 1;
        if (mag_n >= 0 && mag_n <= d) {
            int n_trail = (ew > 0) ? (ew + 2) : 4;
            int fw = (w > 0) ? (w - n_trail) : 0;
            int fd = d - mag_n;
            if (w > 0 && fw <= 0) {
                emit_stars(w);
                return;
            }
            fmt_write_F(v, fw, fd, 0, sign_plus);
            while (n_trail-- > 0) fmt_out_putc(' ');
            return;
        }
    }
    fmt_write_ED(v, w, d, ew, scale_k, sign_plus, 'E');
}

ftnint s_wsfe(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = get_unit(a->ciunit, 0);
    if (!u || !u->bf) return io_fail(100, 0, "invalid unit in formatted write");
    if (u->is_direct) return io_fail(105, 0, "sequential formatted write on direct-access unit");
    if (!unit_bind_form(u, 0)) return io_fail(106, 0, "formatted write on unformatted unit");
    unit_sync_dir(u, DIR_WRITE);
    u->at_endfile = 0;
    if (!u->is_std) u->need_trunc = 1;
    g_io.mode = IO_WSFE;
    g_io.unit = u;
    g_io.bf = u->bf;
    g_io.blank_zero = u->blank_zero;
    fmt_init_str(a->cifmt);
    return 0;
}

ftnint e_wsfe(void) {
    if (g_io.err_code == 0) {
        (void)fmt_advance(1, 1);
        if (g_io.err_code == 0) {
            (void)fmt_end_record(1, g_io.suppress_nl);
            if (g_io.bf && g_io.unit && g_io.unit->last_op == DIR_WRITE) (void)pir_bf_flush(g_io.bf);
        }
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_rsfe(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = get_unit(a->ciunit, 0);
    if (!u || !u->bf) return io_fail(100, 0, "invalid unit in formatted read");
    if (u->is_direct) return io_fail(105, 0, "sequential formatted read on direct-access unit");
    if (!unit_bind_form(u, 0)) return io_fail(106, 0, "formatted read on unformatted unit");
    unit_sync_dir(u, DIR_READ);
    g_io.mode = IO_RSFE;
    g_io.unit = u;
    g_io.bf = u->bf;
    g_io.blank_zero = u->blank_zero;
    fmt_init_str(a->cifmt);
    if (!io_load_line()) {
        return io_fail(0, 1, "EOF in formatted read");
    }
    return 0;
}

ftnint e_rsfe(void) {
    if (g_io.err_code == 0) {
        (void)fmt_advance(0, 1);
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_wdfe(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = find_unit(a->ciunit);
    if (!u || !u->bf || !u->is_direct || u->recl <= 0 || u->is_unformatted) {
        return io_fail(110, 0, "formatted direct write requires OPEN(ACCESS='DIRECT', FORM='FORMATTED', RECL=...)");
    }
    if (a->cirec < 1) return io_fail(111, 0, "invalid REC= in formatted direct write");
    unit_sync_dir(u, DIR_WRITE);
    int64_t off = (int64_t)(a->cirec - 1) * (int64_t)u->recl;
    if (pir_bf_seek(u->bf, off, PIR_SEEK_SET) < 0) {
        return io_fail(112, 0, "seek failed in formatted direct write");
    }
    g_io.mode = IO_WDFE;
    g_io.unit = u;
    g_io.bf = u->bf;
    g_io.direct_recl = (size_t)u->recl;
    g_io.direct_rec = a->cirec;
    g_io.blank_zero = u->blank_zero;
    fmt_init_str(a->cifmt);
    return 0;
}

ftnint e_wdfe(void) {
    if (g_io.err_code == 0) {
        (void)fmt_advance(1, 1);
        if (g_io.err_code == 0) {
            (void)fmt_end_record(1, 0);
            if (g_io.bf && g_io.unit && g_io.unit->last_op == DIR_WRITE) (void)pir_bf_flush(g_io.bf);
        }
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_rdfe(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = find_unit(a->ciunit);
    if (!u || !u->bf || !u->is_direct || u->recl <= 0 || u->is_unformatted) {
        return io_fail(110, 0, "formatted direct read requires OPEN(ACCESS='DIRECT', FORM='FORMATTED', RECL=...)");
    }
    if (a->cirec < 1) return io_fail(111, 0, "invalid REC= in formatted direct read");
    unit_sync_dir(u, DIR_READ);
    int64_t off = (int64_t)(a->cirec - 1) * (int64_t)u->recl;
    if (pir_bf_seek(u->bf, off, PIR_SEEK_SET) < 0) {
        return io_fail(112, 0, "seek failed in formatted direct read");
    }
    g_io.mode = IO_RDFE;
    g_io.unit = u;
    g_io.bf = u->bf;
    g_io.direct_recl = (size_t)u->recl;
    g_io.direct_rec = a->cirec;
    g_io.blank_zero = u->blank_zero;
    fmt_init_str(a->cifmt);
    if (!io_load_line()) {
        return io_fail(117, 0, "formatted direct read failed");
    }
    return 0;
}

ftnint e_rdfe(void) {
    if (g_io.err_code == 0) {
        (void)fmt_advance(0, 1);
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_wsfi(icilist *a) {
    io_reset_session();
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    if (!a->iciunit || a->icirlen < 0 || a->icirnum < 0) {
        return io_fail(153, 0, "invalid internal file in formatted write");
    }
    g_io.mode = IO_WSFI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    fmt_init_str(a->icifmt);
    return 0;
}

ftnint e_wsfi(void) {
    if (g_io.err_code == 0) {
        (void)fmt_advance(1, 1);
        if (g_io.err_code == 0) {
            (void)fmt_end_record(1, 0);
        }
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_rsfi(icilist *a) {
    io_reset_session();
    g_io.cierr = a->icierr;
    g_io.ciend = a->iciend;
    if (!a->iciunit || a->icirlen < 0 || a->icirnum < 0) {
        return io_fail(153, 0, "invalid internal file in formatted read");
    }
    g_io.mode = IO_RSFI;
    g_io.int_buf = a->iciunit;
    g_io.int_rlen = a->icirlen;
    g_io.int_rnum = a->icirnum > 0 ? a->icirnum : 1;
    fmt_init_str(a->icifmt);
    if (!io_load_line()) {
        return io_fail(0, 1, "EOF in internal formatted read");
    }
    return 0;
}

ftnint e_rsfi(void) {
    if (g_io.err_code == 0) {
        (void)fmt_advance(0, 1);
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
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
    int is_write = (g_io.mode == IO_WSFE || g_io.mode == IO_WSFI || g_io.mode == IO_WDFE);

    if (g_io.err_code != 0) return g_io.err_code;
    if (num <= 0) return 0;

    for (i = 0; i < num; i++) {
        char *p = ptr + (size_t)i * (size_t)len;
        int adv = fmt_advance(is_write, 0);
        if (adv < 0) return g_io.err_code;
        if (adv == 0) {
            /* Format reversion (ANSI F77 §13.3): preserve scale_k, blank_zero, sign_plus */
            if (fmt_end_record(is_write, 0) != 0) return g_io.err_code;
            g_io.fmt_ptr = g_io.fmt_revert_ptr;
            g_io.grp_depth = 0;
            g_io.item_rep_rem = 0;
            adv = fmt_advance(is_write, 0);
            if (adv < 0) return g_io.err_code;
            if (adv == 0) {
                return io_fail(155, 0, "FORMAT has no repeatable data edit descriptor");
            }
        }

        if (is_write) {
            int w = g_io.cur_w;
            int d = g_io.cur_d;
            switch (g_io.cur_desc) {
                case 'I':
                    fmt_write_int(load_int_bytes(p, len), w, g_io.cur_m, g_io.sign_plus);
                    break;
                case 'F':
                    fmt_write_F(load_fp_bytes(p, len), w, d, g_io.scale_k, g_io.sign_plus);
                    break;
                case 'E':
                case 'D':
                    fmt_write_ED(load_fp_bytes(p, len), w, d, g_io.cur_e,
                                 g_io.scale_k, g_io.sign_plus, g_io.cur_desc);
                    break;
                case 'G':
                    fmt_write_G(load_fp_bytes(p, len), w, d, g_io.cur_e,
                                g_io.scale_k, g_io.sign_plus);
                    break;
                case 'A':
                    if (w <= 0) {
                        if (len > 0) fmt_out_puts_n(p, (size_t)len);
                    } else if (w <= len) {
                        fmt_out_puts_n(p, (size_t)w);
                    } else {
                        int pad = w - (int)len;
                        while (pad-- > 0) fmt_out_putc(' ');
                        if (len > 0) fmt_out_puts_n(p, (size_t)len);
                    }
                    break;
                case 'L': {
                    long long v = load_int_bytes(p, len);
                    int pad = (w > 1) ? (w - 1) : 0;
                    while (pad-- > 0) fmt_out_putc(' ');
                    fmt_out_putc(v ? 'T' : 'F');
                    break;
                }
                default:
                    break;
            }
            if (g_io.err_code != 0) return g_io.err_code;
        } else {
            /* Formatted READ */
            int w = g_io.cur_w;
            if (g_io.cur_desc == 'A') {
                size_t field_w = (w > 0) ? (size_t)w : (len > 0 ? (size_t)len : 0u);
                size_t start_pos = g_io.line_pos;
                size_t dst_len = (len > 0) ? (size_t)len : 0u;
                size_t take_from = (field_w > dst_len) ? (field_w - dst_len) : 0u;
                size_t take_len  = (field_w > dst_len) ? dst_len : field_w;
                size_t k;
                for (k = 0; k < take_len; k++) {
                    size_t idx = start_pos + take_from + k;
                    p[k] = (idx < g_io.line_len) ? g_io.line_buf[idx] : ' ';
                }
                if (take_len < dst_len) {
                    memset(p + take_len, ' ', dst_len - take_len);
                }
                g_io.line_pos = start_pos + field_w;
                continue;
            }

            if (w <= 0) w = 16;
            size_t field_w = (size_t)w;
            char fstack[256];
            char *field = fstack;
            if (field_w + 1 > sizeof(fstack)) {
                field = (char *)__pir_os_alloc((int64_t)(field_w + 1));
                if (!field) return io_fail(121, 0, "out of memory in formatted read");
            }
            size_t k;
            for (k = 0; k < field_w; k++) {
                field[k] = (g_io.line_pos < g_io.line_len) ? g_io.line_buf[g_io.line_pos] : ' ';
                g_io.line_pos++;
            }
            field[field_w] = '\0';

            switch (g_io.cur_desc) {
                case 'I': {
                    long long iv = 0;
                    int ok = parse_f_int_field(field, field_w, g_io.blank_zero, 1, &iv);
                    if (field != fstack) __pir_os_free(field);
                    if (!ok) return io_fail(160, 0, "invalid formatted integer input");
                    store_int_bytes(p, len, iv);
                    break;
                }
                case 'F':
                case 'E':
                case 'D':
                case 'G': {
                    double dv = 0.0;
                    int ok = parse_f_real_field(field, field_w, g_io.blank_zero,
                                                g_io.cur_d, g_io.scale_k, 1, &dv);
                    if (field != fstack) __pir_os_free(field);
                    if (!ok) return io_fail(161, 0, "invalid formatted real input");
                    store_fp_bytes(p, len, dv);
                    break;
                }
                case 'L': {
                    int lv = 0;
                    int ok = parse_f_logical(field, &lv);
                    if (field != fstack) __pir_os_free(field);
                    if (!ok) return io_fail(162, 0, "invalid formatted logical input");
                    store_int_bytes(p, len, lv);
                    break;
                }
                default:
                    if (field != fstack) __pir_os_free(field);
                    break;
            }
        }
    }
    return 0;
}

/* =========================================================================
 * Unformatted I/O (Sequential: s_wsue/s_rsue, Direct: s_wdue/s_rdue, do_uio)
 * ========================================================================= */

ftnint s_wsue(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = get_unit(a->ciunit, 1);
    if (!u || !u->bf) return io_fail(100, 0, "invalid unit in unformatted write");
    if (u->is_direct) return io_fail(105, 0, "sequential unformatted write on direct-access unit");
    if (!unit_bind_form(u, 1)) return io_fail(106, 0, "unformatted write on formatted unit");
    unit_sync_dir(u, DIR_WRITE);
    u->at_endfile = 0;
    if (!u->is_std) u->need_trunc = 1;
    g_io.mode = IO_WSUE;
    g_io.unit = u;
    g_io.bf = u->bf;
    return 0;
}

ftnint e_wsue(void) {
    if (g_io.err_code == 0 && g_io.bf) {
        uint32_t rlen = (uint32_t)g_io.uf_len;
        if (pir_bf_write(g_io.bf, &rlen, (int64_t)sizeof(rlen)) != (int64_t)sizeof(rlen) ||
            (g_io.uf_len > 0 && pir_bf_write(g_io.bf, g_io.uf_buf, (int64_t)g_io.uf_len) != (int64_t)g_io.uf_len) ||
            pir_bf_write(g_io.bf, &rlen, (int64_t)sizeof(rlen)) != (int64_t)sizeof(rlen)) {
            (void)io_fail(124, 0, "unformatted sequential write failed");
        } else if (g_io.unit && g_io.unit->last_op == DIR_WRITE) {
            (void)pir_bf_flush(g_io.bf);
        }
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_rsue(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = get_unit(a->ciunit, 1);
    if (!u || !u->bf) return io_fail(100, 0, "invalid unit in unformatted read");
    if (u->is_direct) return io_fail(105, 0, "sequential unformatted read on direct-access unit");
    if (!unit_bind_form(u, 1)) return io_fail(106, 0, "unformatted read on formatted unit");
    unit_sync_dir(u, DIR_READ);
    g_io.mode = IO_RSUE;
    g_io.unit = u;
    g_io.bf = u->bf;
    uint32_t rlen = 0;
    u->bf->err = 0;
    u->bf->eof = 0;
    int64_t got = pir_bf_read(u->bf, &rlen, (int64_t)sizeof(rlen));
    if (got != (int64_t)sizeof(rlen)) {
        return io_fail(125, (got >= 0 && !u->bf->err), "EOF reading unformatted record");
    }
    g_io.uf_rec_len = (size_t)rlen;
    g_io.uf_rec_rem = (size_t)rlen;
    return 0;
}

ftnint e_rsue(void) {
    if (g_io.err_code == 0 && g_io.bf) {
        uint32_t trail = 0;
        if (g_io.uf_rec_rem > 0) {
            if (pir_bf_seek(g_io.bf, (int64_t)g_io.uf_rec_rem, PIR_SEEK_CUR) < 0) {
                (void)io_fail(126, 0, "seek past unread unformatted bytes failed");
            }
        }
        if (g_io.err_code == 0) {
            if (pir_bf_read(g_io.bf, &trail, (int64_t)sizeof(trail)) != (int64_t)sizeof(trail) ||
                (size_t)trail != g_io.uf_rec_len) {
                (void)io_fail(127, 0, "corrupt unformatted record trailer");
            }
        }
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_wdue(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = find_unit(a->ciunit);
    if (!u || !u->bf || !u->is_direct || u->recl <= 0 || !u->is_unformatted) {
        return io_fail(110, 0, "unformatted direct write requires OPEN(ACCESS='DIRECT', FORM='UNFORMATTED', RECL=...)");
    }
    if (a->cirec < 1) return io_fail(111, 0, "invalid REC= in unformatted direct write");
    unit_sync_dir(u, DIR_WRITE);
    int64_t off = (int64_t)(a->cirec - 1) * (int64_t)u->recl;
    if (pir_bf_seek(u->bf, off, PIR_SEEK_SET) < 0) {
        return io_fail(112, 0, "seek failed in unformatted direct write");
    }
    g_io.mode = IO_WDUE;
    g_io.unit = u;
    g_io.bf = u->bf;
    g_io.direct_recl = (size_t)u->recl;
    g_io.direct_rec = a->cirec;
    return 0;
}

ftnint e_wdue(void) {
    if (g_io.err_code == 0 && g_io.bf) {
        if (g_io.uf_len > 0 &&
            pir_bf_write(g_io.bf, g_io.uf_buf, (int64_t)g_io.uf_len) != (int64_t)g_io.uf_len) {
            (void)io_fail(113, 0, "unformatted direct write failed");
        }
        if (g_io.err_code == 0 && g_io.uf_len < g_io.direct_recl) {
            unsigned char zeros[256];
            size_t rem = g_io.direct_recl - g_io.uf_len;
            memset(zeros, 0, sizeof(zeros));
            while (rem > 0) {
                size_t chunk = (rem < sizeof(zeros)) ? rem : sizeof(zeros);
                if (pir_bf_write(g_io.bf, zeros, (int64_t)chunk) != (int64_t)chunk) {
                    (void)io_fail(113, 0, "unformatted direct write pad failed");
                    break;
                }
                rem -= chunk;
            }
        }
        if (g_io.err_code == 0) {
            if (g_io.unit) g_io.unit->nextrec = g_io.direct_rec + 1;
            if (g_io.unit && g_io.unit->last_op == DIR_WRITE) (void)pir_bf_flush(g_io.bf);
        }
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint s_rdue(cilist *a) {
    io_reset_session();
    g_io.cierr = a->cierr;
    g_io.ciend = a->ciend;
    F77Unit *u = find_unit(a->ciunit);
    if (!u || !u->bf || !u->is_direct || u->recl <= 0 || !u->is_unformatted) {
        return io_fail(110, 0, "unformatted direct read requires OPEN(ACCESS='DIRECT', FORM='UNFORMATTED', RECL=...)");
    }
    if (a->cirec < 1) return io_fail(111, 0, "invalid REC= in unformatted direct read");
    unit_sync_dir(u, DIR_READ);
    int64_t off = (int64_t)(a->cirec - 1) * (int64_t)u->recl;
    if (pir_bf_seek(u->bf, off, PIR_SEEK_SET) < 0) {
        return io_fail(112, 0, "seek failed in unformatted direct read");
    }
    g_io.mode = IO_RDUE;
    g_io.unit = u;
    g_io.bf = u->bf;
    g_io.direct_recl = (size_t)u->recl;
    g_io.direct_rec = a->cirec;
    g_io.uf_rec_len = (size_t)u->recl;
    g_io.uf_rec_rem = (size_t)u->recl;
    return 0;
}

ftnint e_rdue(void) {
    if (g_io.err_code == 0 && g_io.unit) {
        g_io.unit->nextrec = g_io.direct_rec + 1;
    }
    ftnint rc = g_io.err_code;
    io_reset_session();
    return rc;
}

ftnint do_uio(const ftnint *nump, char *ptr, ftnlen len) {
    if (g_io.err_code != 0) return g_io.err_code;
    if (!nump || *nump <= 0 || len <= 0) return 0;

    size_t cnt = (size_t)(*nump);
    size_t sz = (size_t)len;
    if (cnt > SIZE_MAX / sz) {
        return io_fail(120, 0, "unformatted I/O size overflow");
    }
    size_t nbytes = cnt * sz;

    if (g_io.mode == IO_WSUE || g_io.mode == IO_WDUE) {
        if (nbytes > SIZE_MAX - g_io.uf_len) {
            return io_fail(120, 0, "unformatted write buffer overflow");
        }
        size_t need = g_io.uf_len + nbytes;
        if (g_io.mode == IO_WDUE && need > g_io.direct_recl) {
            return io_fail(113, 0, "unformatted direct write exceeds RECL");
        }
        if (g_io.mode == IO_WSUE && need > (size_t)UINT32_MAX) {
            return io_fail(120, 0, "unformatted sequential record exceeds 4GB");
        }
        if (need > g_io.uf_cap) {
            size_t ncap = g_io.uf_cap ? g_io.uf_cap : 256;
            while (ncap < need) {
                if (ncap > SIZE_MAX / 2) { ncap = need; break; }
                ncap *= 2;
            }
            unsigned char *nb = (unsigned char *)__pir_os_realloc(g_io.uf_buf, (int64_t)ncap);
            if (!nb) return io_fail(121, 0, "out of memory in unformatted write");
            g_io.uf_buf = nb;
            g_io.uf_cap = ncap;
        }
        memcpy(g_io.uf_buf + g_io.uf_len, ptr, nbytes);
        g_io.uf_len = need;
        return 0;
    }

    if ((g_io.mode == IO_RSUE || g_io.mode == IO_RDUE) && g_io.bf) {
        if (nbytes > g_io.uf_rec_rem) {
            return io_fail(122, 0, "unformatted read exceeds record length");
        }
        g_io.bf->err = 0;
        g_io.bf->eof = 0;
        int64_t got = pir_bf_read(g_io.bf, ptr, (int64_t)nbytes);
        if (got != (int64_t)nbytes) {
            if (g_io.mode == IO_RDUE) {
                return io_fail(115, 0, "unformatted direct read failed");
            }
            return io_fail(123, (got >= 0 && g_io.bf->eof && !g_io.bf->err),
                           "unformatted sequential read failed");
        }
        g_io.uf_rec_rem -= nbytes;
    }
    return 0;
}

/* =========================================================================
 * File Control (OPEN, CLOSE, REWIND, BACKSPACE, ENDFILE, INQUIRE)
 * ========================================================================= */

ftnint f_open(olist *a) {
    char fname[512];
    char sta_ch, acc_ch, fm_ch, blnk_ch;
    int is_direct, is_unformatted, blank_zero, is_scratch = 0;
    PirBufFile *bf;
    F77Unit *u;

    init_units();
    if (a->ounit < 0) return ctrl_fail(a->oerr, 100, "negative unit in OPEN");

    sta_ch  = fopt_first_char(a->osta);
    acc_ch  = fopt_first_char(a->oacc);
    fm_ch   = fopt_first_char(a->ofm);
    blnk_ch = fopt_first_char(a->oblnk);

    is_direct = (acc_ch == 'D');
    if (is_direct && a->orl <= 0) {
        return ctrl_fail(a->oerr, 102, "OPEN(ACCESS='DIRECT') requires positive RECL=");
    }
    if (fm_ch == 'U')      is_unformatted = 1;
    else if (fm_ch == 'F') is_unformatted = 0;
    else                   is_unformatted = is_direct ? 1 : 0;

    blank_zero = (blnk_ch == 'Z');

    if (sta_ch == 'S') {
        fname[0] = '\0';
    } else if (a->ofnm && a->ofnmlen > 0) {
        trim_fstr(fname, sizeof(fname), a->ofnm, a->ofnmlen);
    } else {
        snprintf(fname, sizeof(fname), "fort.%d", (int)a->ounit);
    }

    /* Close existing connection on this unit if open */
    u = find_unit(a->ounit);
    if (u) {
        if (!u->is_std && u->bf) {
            (void)unit_flush_trunc(u);
            (void)pir_bf_close(u->bf);
            __pir_os_free(u->bf);
        }
        memset(u, 0, sizeof(*u));
    }

    bf = open_file_with_status(fname, sta_ch ? sta_ch : 'U', is_unformatted, &is_scratch);
    if (!bf) {
        return ctrl_fail(a->oerr, 101, "OPEN failed");
    }

    u = alloc_unit_slot(a->ounit);
    if (!u) {
        (void)pir_bf_close(bf);
        __pir_os_free(bf);
        return ctrl_fail(a->oerr, 121, "out of memory allocating unit");
    }
    u->unit_num = a->ounit;
    u->bf = bf;
    u->is_open = 1;
    u->is_std = 0;
    u->is_scratch = is_scratch;
    u->is_unformatted = is_unformatted;
    u->form_known = 1;
    u->is_direct = is_direct;
    u->blank_zero = blank_zero;
    u->at_endfile = 0;
    u->need_trunc = 0;
    u->recl = is_direct ? a->orl : 0;
    u->nextrec = 1;
    u->last_op = DIR_NONE;
    if (!is_scratch) {
        snprintf(u->fname, sizeof(u->fname), "%s", fname);
    }
    return 0;
}

ftnint f_clos(cllist *a) {
    init_units();
    if (a->cunit < 0) return ctrl_fail(a->cerr, 170, "negative unit in CLOSE");
    F77Unit *u = find_unit(a->cunit);
    if (!u) return 0;
    if (!u->is_std && u->bf) {
        int del = (fopt_first_char(a->csta) == 'D');
        char saved_fname[512];
        snprintf(saved_fname, sizeof(saved_fname), "%s", u->fname);
        int was_scratch = u->is_scratch;

        (void)unit_flush_trunc(u);
        int32_t rc = pir_bf_close(u->bf);
        __pir_os_free(u->bf);
        if (del && !was_scratch && saved_fname[0]) {
            (void)__pir_os_path_unlink(saved_fname);
        }
        memset(u, 0, sizeof(*u));
        if (rc < 0) return ctrl_fail(a->cerr, 171, "CLOSE failed");
    }
    return 0;
}

ftnint f_rew(alist *a) {
    init_units();
    if (a->aunit < 0) return ctrl_fail(a->aerr, 130, "negative unit in REWIND");
    F77Unit *u = find_unit(a->aunit);
    if (!u || !u->bf) return 0;
    if (u->is_direct) return ctrl_fail(a->aerr, 131, "REWIND on direct-access unit");
    if (unit_flush_trunc(u) != 0) return ctrl_fail(a->aerr, 139, "REWIND truncate failed");
    (void)pir_bf_seek(u->bf, 0, PIR_SEEK_SET);
    u->bf->err = 0;
    u->bf->eof = 0;
    u->at_endfile = 0;
    u->last_op = DIR_NONE;
    return 0;
}

ftnint f_back(alist *a) {
    init_units();
    if (a->aunit < 0) return ctrl_fail(a->aerr, 132, "negative unit in BACKSPACE");
    F77Unit *u = find_unit(a->aunit);
    if (!u || !u->bf) return 0;
    if (u->is_direct) return ctrl_fail(a->aerr, 133, "BACKSPACE on direct-access unit");

    if (unit_flush_trunc(u) != 0) return ctrl_fail(a->aerr, 139, "BACKSPACE truncate failed");

    /* ANSI X3.9-1978 §12.10.4: if positioned after the endfile record,
     * BACKSPACE positions the file before the endfile record (after the last
     * data record) without skipping over the last data record. */
    if (u->at_endfile) {
        u->at_endfile = 0;
        u->bf->err = 0;
        u->bf->eof = 0;
        u->last_op = DIR_NONE;
        return 0;
    }

    int64_t pos = pir_bf_tell(u->bf);
    if (pos < 0) return ctrl_fail(a->aerr, 134, "BACKSPACE on non-seekable unit");
    if (pos == 0) {
        u->last_op = DIR_NONE;
        return 0;
    }

    if (u->is_unformatted) {
        uint32_t rlen = 0;
        if (pos < 8) return ctrl_fail(a->aerr, 135, "corrupt unformatted file in BACKSPACE");
        if (pir_bf_seek(u->bf, pos - 4, PIR_SEEK_SET) < 0 ||
            pir_bf_read(u->bf, &rlen, (int64_t)sizeof(rlen)) != (int64_t)sizeof(rlen)) {
            return ctrl_fail(a->aerr, 135, "BACKSPACE failed reading unformatted trailer");
        }
        int64_t total = (int64_t)rlen + 8;
        if (total > pos) return ctrl_fail(a->aerr, 135, "corrupt record length in BACKSPACE");
        if (pir_bf_seek(u->bf, pos - total, PIR_SEEK_SET) < 0) {
            return ctrl_fail(a->aerr, 135, "BACKSPACE seek failed");
        }
        u->last_op = DIR_NONE;
        return 0;
    }

    /* Formatted sequential BACKSPACE */
    int64_t cur = pos - 1;
    unsigned char ch = 0;
    if (pir_bf_seek(u->bf, cur, PIR_SEEK_SET) < 0 || pir_bf_read(u->bf, &ch, 1) != 1) {
        return ctrl_fail(a->aerr, 136, "BACKSPACE read failed");
    }
    if (ch == '\n') {
        cur--;
        if (cur >= 0) {
            if (pir_bf_seek(u->bf, cur, PIR_SEEK_SET) < 0 || pir_bf_read(u->bf, &ch, 1) != 1) {
                return ctrl_fail(a->aerr, 136, "BACKSPACE read failed");
            }
            if (ch == '\r') cur--;
        }
    }

    int64_t target = 0;
    while (cur >= 0) {
        unsigned char chunk[256];
        int64_t start = (cur >= (int64_t)sizeof(chunk) - 1) ? (cur - (int64_t)sizeof(chunk) + 1) : 0;
        size_t clen = (size_t)(cur - start + 1);
        if (pir_bf_seek(u->bf, start, PIR_SEEK_SET) < 0 ||
            pir_bf_read(u->bf, chunk, (int64_t)clen) != (int64_t)clen) {
            return ctrl_fail(a->aerr, 136, "BACKSPACE scan failed");
        }
        size_t j = clen;
        int found = 0;
        while (j > 0) {
            j--;
            if (chunk[j] == '\n') {
                target = start + (int64_t)j + 1;
                found = 1;
                break;
            }
        }
        if (found) break;
        cur = start - 1;
    }

    if (pir_bf_seek(u->bf, target, PIR_SEEK_SET) < 0) {
        return ctrl_fail(a->aerr, 136, "BACKSPACE seek failed");
    }
    u->last_op = DIR_NONE;
    return 0;
}

ftnint f_end(alist *a) {
    init_units();
    if (a->aunit < 0) return ctrl_fail(a->aerr, 137, "negative unit in ENDFILE");
    F77Unit *u = get_unit(a->aunit, -1);
    if (!u || !u->bf) return ctrl_fail(a->aerr, 137, "ENDFILE unit open failed");
    if (u->is_direct) return ctrl_fail(a->aerr, 138, "ENDFILE on direct-access unit");

    if (u->last_op == DIR_WRITE) (void)pir_bf_flush(u->bf);
    int64_t pos = pir_bf_tell(u->bf);
    if (pos >= 0) {
        if (pir_bf_truncate(u->bf, pos) < 0) {
            return ctrl_fail(a->aerr, 139, "ENDFILE truncate failed");
        }
        (void)pir_bf_seek(u->bf, pos, PIR_SEEK_SET);
    }
    u->need_trunc = 0;
    u->at_endfile = 1;
    u->last_op = DIR_NONE;
    return 0;
}

static void inq_set_str(char *dst, ftnlen dlen, const char *val) {
    if (dst && dlen > 0 && val) {
        s_copy(dst, val, dlen, (ftnlen)strlen(val));
    }
}

static void inq_fill_unit_props(inlist *a, const F77Unit *u, int file_exists) {
    if (u) {
        if (a->innum)   *a->innum = u->unit_num;
        if (a->innamed) *a->innamed = (!u->is_scratch && u->fname[0] != '\0') ? 1 : 0;
        if (!u->is_scratch && u->fname[0]) inq_set_str(a->inname, a->innamlen, u->fname);
        inq_set_str(a->inacc,   a->inacclen,  u->is_direct ? "DIRECT" : "SEQUENTIAL");
        inq_set_str(a->inseq,   a->inseqlen,  u->is_direct ? "NO" : "YES");
        inq_set_str(a->indir,   a->indirlen,  u->is_direct ? "YES" : "NO");
        inq_set_str(a->infmt,   a->infmtlen,  u->is_unformatted ? "UNFORMATTED" : "FORMATTED");
        inq_set_str(a->inform,  (ftnlen)a->informlen, u->is_unformatted ? "NO" : "YES");
        inq_set_str(a->inunf,   a->inunflen,  u->is_unformatted ? "YES" : "NO");
        if (a->inrecl) *a->inrecl = u->is_direct ? u->recl : 0;
        if (a->innrec) *a->innrec = u->is_direct ? u->nextrec : 0;
        inq_set_str(a->inblank, a->inblanklen,
                    u->is_unformatted ? "UNDEFINED" : (u->blank_zero ? "ZERO" : "NULL"));
    } else {
        const char *unk = file_exists ? "YES" : "UNKNOWN";
        inq_set_str(a->inacc,   a->inacclen,  "UNDEFINED");
        inq_set_str(a->inseq,   a->inseqlen,  unk);
        inq_set_str(a->indir,   a->indirlen,  unk);
        inq_set_str(a->infmt,   a->infmtlen,  "UNDEFINED");
        inq_set_str(a->inform,  (ftnlen)a->informlen, unk);
        inq_set_str(a->inunf,   a->inunflen,  unk);
        inq_set_str(a->inblank, a->inblanklen, "UNDEFINED");
    }
}

ftnint f_inqu(inlist *a) {
    init_units();
    if (a->infile && a->infilen > 0) {
        char fname[512];
        int exists;
        F77Unit *found = NULL;
        size_t i;

        trim_fstr(fname, sizeof(fname), a->infile, a->infilen);
        exists = (__pir_os_path_exists(fname) != 0);
        for (i = 0; i < g_unit_count; i++) {
            if (g_units[i].is_open && !g_units[i].is_scratch &&
                g_units[i].fname[0] && strcmp(g_units[i].fname, fname) == 0) {
                found = &g_units[i];
                break;
            }
        }
        if (a->inex)    *a->inex    = (exists || found != NULL) ? 1 : 0;
        if (a->inopen)  *a->inopen  = (found != NULL) ? 1 : 0;
        if (a->innamed) *a->innamed = 1;
        inq_set_str(a->inname, a->innamlen, fname);
        if (!found && a->innum) *a->innum = -1;
        inq_fill_unit_props(a, found, exists);
    } else if (a->inunit < 0) {
        if (a->inex)    *a->inex    = 0;
        if (a->inopen)  *a->inopen  = 0;
        if (a->innamed) *a->innamed = 0;
        inq_fill_unit_props(a, NULL, 0);
    } else {
        F77Unit *u = find_unit(a->inunit);
        if (a->inex)   *a->inex   = 1;
        if (a->inopen) *a->inopen = (u != NULL) ? 1 : 0;
        if (!u && a->innamed) *a->innamed = 0;
        inq_fill_unit_props(a, u, 0);
    }
    return 0;
}
