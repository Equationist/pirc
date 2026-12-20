/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Strict C99 OS-agnostic runtime library for basic-pir (Multics BASIC -> PIR v1.0.0).
 * Zero POSIX or OS-specific headers: all memory, time, process, and I/O
 * operations route strictly through the PIR Platform Abstraction Layer
 * (runtime/pir_os.h) and PAL-backed buffered I/O (runtime/pir_rt_bufio.h).
 */

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>   /* snprintf only (zero FILE* I/O) */
#include <stdlib.h>  /* strtod only */
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

/* ========================================================================= */
/* Runtime Data Structures (matching basic_pir_emit.pl1 layouts exactly)     */
/* ========================================================================= */

typedef struct {
    int32_t len;
    int32_t cap;     /* 0 = immortal .rodata constant; >0 = heap-allocated */
    char    data[1]; /* flexible NUL-terminated buffer */
} basic_str_t;

typedef struct {
    void   *data;    /* offset 0 */
    int32_t d1;      /* offset sizeof(void*) + 0 */
    int32_t d2;      /* offset sizeof(void*) + 4 */
    int32_t ndims;   /* offset sizeof(void*) + 8 */
    int32_t flags;   /* offset sizeof(void*) + 12: bit0=is_str, bit1=is_heap */
} basic_arr_t;

#define BARR_FLAG_STR  1
#define BARR_FLAG_HEAP 2

typedef struct {
    int        open;
    PirBufFile bf;
    int32_t    col;
    int32_t    margin;
    int32_t    line_no;
} basic_file_t;

#define MAX_BASIC_FILES 16

/* ========================================================================= */
/* Forward Prototypes (-Wmissing-prototypes)                                 */
/* ========================================================================= */

void         __basic_rt_init(int32_t argc, char **argv);
void         __basic_rt_fini(void);
void         __basic_trap(int32_t code);

double       __basic_pow(double a, double b);
double       __basic_mod(double a, double b);
double       __basic_sin(double a);
double       __basic_cos(double a);
double       __basic_tan(double a);
double       __basic_cot(double a);
double       __basic_atn(double a);
double       __basic_exp(double a);
double       __basic_log(double a);
double       __basic_rnd(void);
void         __basic_randomize(void);
double       __basic_tim(void);
double       __basic_cnt(void);
double       __basic_num(void);
double       __basic_det(void);

void         __basic_str_assign(basic_str_t **dst, basic_str_t *src);
basic_str_t *__basic_str_concat(basic_str_t *a, basic_str_t *b);
int32_t      __basic_str_cmp(basic_str_t *a, basic_str_t *b);
double       __basic_str_len(basic_str_t *a);
basic_str_t *__basic_str_chr(double x);
basic_str_t *__basic_str_str(double x);
double       __basic_str_val(basic_str_t *s);
double       __basic_str_tst(basic_str_t *s);
basic_str_t *__basic_str_seg(basic_str_t *s, double i_d, double j_d);
basic_str_t *__basic_str_sst(basic_str_t *s, double i_d, double n_d);
basic_str_t *__basic_str_left(basic_str_t *s, double n_d);
basic_str_t *__basic_str_right(basic_str_t *s, double n_d);
double       __basic_str_pos(basic_str_t *a, basic_str_t *b, double start_d);
basic_str_t *__basic_str_clk(void);
basic_str_t *__basic_str_dat(void);
basic_str_t *__basic_str_usr(void);
basic_str_t *__basic_str_arg(double idx_d);

void         __basic_use_tty(void);
void         __basic_use_file(double f_d);
void         __basic_file_open(double f_d, basic_str_t *name);
void         __basic_print_num(double x);
void         __basic_print_str(basic_str_t *s);
void         __basic_print_nl(void);
void         __basic_print_comma(void);
void         __basic_print_end(void);
void         __basic_print_tab(double x);
void         __basic_print_spc(double x);
void         __basic_print_using_start(basic_str_t *fmt);
void         __basic_print_using_num(double x);
void         __basic_print_using_str(basic_str_t *s);
void         __basic_print_using_end(void);
void         __basic_setdigits(double x);
void         __basic_margin(double x);

double       __basic_input_num(void);
basic_str_t *__basic_input_str(void);
basic_str_t *__basic_linput_str(void);
void         __basic_end_input(void);
double       __basic_read_num(void);
basic_str_t *__basic_read_str(void);
void         __basic_write_num(double x);
void         __basic_write_str(basic_str_t *s);

void         __basic_data_set(const double *nums, int32_t ncnt,
                              basic_str_t *const *strs, int32_t scnt);
double       __basic_data_read_num(void);
basic_str_t *__basic_data_read_str(void);
void         __basic_data_reset(void);

void         __basic_file_reset(void);
void         __basic_file_reset_rand(double pos_d);
void         __basic_file_scratch(void);
int32_t      __basic_check_eof(double f_d);
double       __basic_file_fn(int32_t op, double f_d);
double       __basic_file_str_fn(int32_t op, double f_d, basic_str_t *s);

void         __basic_arr_alloc(basic_arr_t *desc, int32_t ndims,
                               int32_t d1, int32_t d2, int32_t is_str);
void         __basic_arr_redim(basic_arr_t *desc, int32_t ndims,
                               double d1_d, double d2_d);
void         __basic_arr_free(basic_arr_t *desc);

void         __basic_mat_const(basic_arr_t *desc, int32_t kind);
void         __basic_mat_unary(basic_arr_t *dst, basic_arr_t *src, int32_t kind);
void         __basic_mat_binary(basic_arr_t *dst, basic_arr_t *a,
                                basic_arr_t *b, int32_t kind);
void         __basic_mat_scalar_mul(basic_arr_t *dst, basic_arr_t *src, double k);
double       __basic_mat_dot(basic_arr_t *a, basic_arr_t *b);
void         __basic_mat_print(basic_arr_t *desc, int32_t sep);
void         __basic_mat_print_using(basic_arr_t *desc);
void         __basic_mat_io(basic_arr_t *desc, int32_t op);

void         __basic_change_to_arr(basic_str_t *s, basic_arr_t *desc, double bits_d);
void         __basic_change_to_str(basic_arr_t *desc, basic_str_t **dst, double bits_d);

/* ========================================================================= */
/* Global Runtime State                                                      */
/* ========================================================================= */

static int32_t       g_argc = 0;
static char        **g_argv = NULL;
static int64_t       g_start_mono_ns = 0;
static uint64_t      g_rng_state = 0x5deece66dULL;
static int32_t       g_digits = 6;
static double        g_last_det = 0.0;
static int32_t       g_last_num = 0;

static basic_file_t  g_tty_out;
static basic_file_t  g_tty_in;
static basic_file_t  g_files[MAX_BASIC_FILES];
static int32_t       g_cur_file = 0; /* 0 = tty, 1..15 = file #n */

/* DATA pool state */
static const double *g_data_nums = NULL;
static int32_t       g_data_num_cnt = 0;
static int32_t       g_data_num_pos = 0;
static basic_str_t *const *g_data_strs = NULL;
static int32_t       g_data_str_cnt = 0;
static int32_t       g_data_str_pos = 0;

/* PRINT USING state */
static char          g_pu_fmt[512];
static int32_t       g_pu_len = 0;
static int32_t       g_pu_pos = 0;

/* Input line buffer state */
static char          g_in_line[1024];
static int32_t       g_in_len = 0;
static int32_t       g_in_pos = 0;
static int           g_in_loaded = 0;

static basic_str_t   g_empty_str = { 0, 0, { '\0' } };

/* ========================================================================= */
/* Internal Helpers                                                          */
/* ========================================================================= */

static basic_str_t *str_new(const char *src, int32_t len) {
    if (len <= 0) return &g_empty_str;
    int64_t sz = (int64_t)sizeof(basic_str_t) + (int64_t)len;
    basic_str_t *s = (basic_str_t *)__pir_os_alloc(sz);
    if (!s) __basic_trap(1);
    s->len = len;
    s->cap = len + 1;
    if (src) memcpy(s->data, src, (size_t)len);
    s->data[len] = '\0';
    return s;
}

static const char *str_cstr(basic_str_t *s, int32_t *out_len) {
    if (!s) {
        if (out_len) *out_len = 0;
        return "";
    }
    if (out_len) *out_len = s->len;
    return s->data;
}

static void ensure_tty_init(void) {
    if (!g_tty_out.open) {
        pir_bf_init_fd(&g_tty_out.bf, PIR_FD_STDOUT, 0);
        g_tty_out.open = 1;
        g_tty_out.col = 0;
        g_tty_out.margin = 75;
        g_tty_out.line_no = 1;
    }
    if (!g_tty_in.open) {
        pir_bf_init_fd(&g_tty_in.bf, PIR_FD_STDIN, 0);
        g_tty_in.open = 1;
        g_tty_in.col = 0;
        g_tty_in.margin = 75;
        g_tty_in.line_no = 1;
    }
}

static basic_file_t *cur_out_file(void) {
    ensure_tty_init();
    if (g_cur_file >= 1 && g_cur_file < MAX_BASIC_FILES && g_files[g_cur_file].open)
        return &g_files[g_cur_file];
    return &g_tty_out;
}

static basic_file_t *cur_in_file(void) {
    ensure_tty_init();
    if (g_cur_file >= 1 && g_cur_file < MAX_BASIC_FILES && g_files[g_cur_file].open)
        return &g_files[g_cur_file];
    return &g_tty_in;
}

static void out_bytes(basic_file_t *f, const char *p, int32_t n) {
    if (n <= 0) return;
    (void)pir_bf_write(&f->bf, p, (int64_t)n);
    for (int32_t i = 0; i < n; i++) {
        if (p[i] == '\n') {
            f->col = 0;
            f->line_no++;
        } else {
            f->col++;
        }
    }
}

static void format_basic_num(double x, char *buf, size_t cap, int leading_space) {
    if (x == 0.0) x = 0.0; /* eliminate -0.0 */
    int prec = g_digits;
    if (prec < 1) prec = 1;
    if (prec > 15) prec = 15;
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.*g", prec, x);
    if (n < 0) {
        buf[0] = '\0';
        return;
    }
    if (leading_space && tmp[0] != '-') {
        (void)snprintf(buf, cap, " %s", tmp);
    } else {
        (void)snprintf(buf, cap, "%s", tmp);
    }
}

/* ========================================================================= */
/* Lifecycle & Traps                                                         */
/* ========================================================================= */

void __basic_rt_init(int32_t argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
    g_start_mono_ns = __pir_os_clock_mono_ns();
    ensure_tty_init();
}

void __basic_rt_fini(void) {
    if (g_tty_out.open) pir_bf_flush(&g_tty_out.bf);
    for (int i = 1; i < MAX_BASIC_FILES; i++) {
        if (g_files[i].open) {
            pir_bf_close(&g_files[i].bf);
            g_files[i].open = 0;
        }
    }
}

void __basic_trap(int32_t code) {
    __basic_rt_fini();
    __pir_os_exit(code != 0 ? code : 1);
}

/* ========================================================================= */
/* Math & System Numeric Functions                                           */
/* ========================================================================= */

double __basic_pow(double a, double b) { return pow(a, b); }

double __basic_mod(double a, double b) {
    if (b == 0.0) return 0.0;
    double r = a - floor(a / b) * b;
    return r;
}

double __basic_sin(double a) { return sin(a); }
double __basic_cos(double a) { return cos(a); }
double __basic_tan(double a) { return tan(a); }
double __basic_cot(double a) { double t = tan(a); return (t != 0.0) ? (1.0 / t) : 0.0; }
double __basic_atn(double a) { return atan(a); }
double __basic_exp(double a) { return exp(a); }
double __basic_log(double a) { return log(a); }

double __basic_rnd(void) {
    g_rng_state = g_rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    uint32_t hi = (uint32_t)(g_rng_state >> 32);
    return (double)hi / 4294967296.0;
}

void __basic_randomize(void) {
    uint64_t t = (uint64_t)__pir_os_clock_wall_ns();
    g_rng_state = t ^ 0x9e3779b97f4a7c15ULL;
    if (g_rng_state == 0) g_rng_state = 1;
}

double __basic_tim(void) {
    int64_t now = __pir_os_clock_mono_ns();
    return (double)(now - g_start_mono_ns) / 1e9;
}

double __basic_cnt(void) {
    return (double)(g_argc > 0 ? g_argc - 1 : 0);
}

double __basic_num(void) { return (double)g_last_num; }
double __basic_det(void) { return g_last_det; }

/* ========================================================================= */
/* String Operations                                                         */
/* ========================================================================= */

void __basic_str_assign(basic_str_t **dst, basic_str_t *src) {
    if (!dst) return;
    if (!src) src = &g_empty_str;
    if (*dst == src) return;
    if (src->cap == 0) {
        *dst = src; /* Immortal .rodata constant */
    } else {
        *dst = str_new(src->data, src->len);
    }
}

basic_str_t *__basic_str_concat(basic_str_t *a, basic_str_t *b) {
    int32_t la = 0, lb = 0;
    const char *sa = str_cstr(a, &la);
    const char *sb = str_cstr(b, &lb);
    int32_t tot = la + lb;
    if (tot <= 0) return &g_empty_str;
    basic_str_t *r = str_new(NULL, tot);
    if (la > 0) memcpy(r->data, sa, (size_t)la);
    if (lb > 0) memcpy(r->data + la, sb, (size_t)lb);
    r->data[tot] = '\0';
    return r;
}

int32_t __basic_str_cmp(basic_str_t *a, basic_str_t *b) {
    int32_t la = 0, lb = 0;
    const char *sa = str_cstr(a, &la);
    const char *sb = str_cstr(b, &lb);
    int32_t m = la < lb ? la : lb;
    if (m > 0) {
        int c = memcmp(sa, sb, (size_t)m);
        if (c < 0) return -1;
        if (c > 0) return 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

double __basic_str_len(basic_str_t *a) {
    int32_t la = 0;
    (void)str_cstr(a, &la);
    return (double)la;
}

basic_str_t *__basic_str_chr(double x) {
    int32_t c = (int32_t)x & 0x7f;
    char ch = (char)c;
    return str_new(&ch, 1);
}

basic_str_t *__basic_str_str(double x) {
    char buf[64];
    format_basic_num(x, buf, sizeof(buf), 0);
    return str_new(buf, (int32_t)strlen(buf));
}

double __basic_str_val(basic_str_t *s) {
    int32_t len = 0;
    const char *p = str_cstr(s, &len);
    if (len <= 0) return 0.0;
    char *endp = NULL;
    return strtod(p, &endp);
}

double __basic_str_tst(basic_str_t *s) {
    int32_t len = 0;
    const char *p = str_cstr(s, &len);
    if (len <= 0) return 0.0;
    while (len > 0 && isspace((unsigned char)*p)) { p++; len--; }
    if (len <= 0) return 0.0;
    char *endp = NULL;
    (void)strtod(p, &endp);
    if (endp == p) return 0.0;
    while (*endp && isspace((unsigned char)*endp)) endp++;
    return (*endp == '\0') ? 1.0 : 0.0;
}

basic_str_t *__basic_str_sst(basic_str_t *s, double i_d, double n_d) {
    int32_t slen = 0;
    const char *p = str_cstr(s, &slen);
    int32_t i = (int32_t)i_d;
    int32_t n = (int32_t)n_d;
    if (i < 1 || n <= 0 || i > slen) return &g_empty_str;
    int32_t avail = slen - i + 1;
    if (n > avail) n = avail;
    return str_new(p + (i - 1), n);
}

basic_str_t *__basic_str_seg(basic_str_t *s, double i_d, double j_d) {
    int32_t i = (int32_t)i_d;
    int32_t j = (int32_t)j_d;
    return __basic_str_sst(s, (double)i, (double)(j - i + 1));
}

basic_str_t *__basic_str_left(basic_str_t *s, double n_d) {
    return __basic_str_sst(s, 1.0, n_d);
}

basic_str_t *__basic_str_right(basic_str_t *s, double n_d) {
    int32_t slen = 0;
    (void)str_cstr(s, &slen);
    int32_t n = (int32_t)n_d;
    if (n <= 0) return &g_empty_str;
    int32_t i = slen - n + 1;
    if (i < 1) i = 1;
    return __basic_str_sst(s, (double)i, (double)n);
}

double __basic_str_pos(basic_str_t *a, basic_str_t *b, double start_d) {
    int32_t la = 0, lb = 0;
    const char *sa = str_cstr(a, &la);
    const char *sb = str_cstr(b, &lb);
    int32_t st = (int32_t)start_d;
    if (st <= 0 || st > la) return 0.0;
    if (lb <= 0) return (double)st;
    for (int32_t i = st - 1; i + lb <= la; i++) {
        if (memcmp(sa + i, sb, (size_t)lb) == 0)
            return (double)(i + 1);
    }
    return 0.0;
}

basic_str_t *__basic_str_clk(void) {
    int32_t f[8];
    int64_t ns = __pir_os_clock_wall_ns();
    char buf[16];
    if (__pir_os_local_time_fields(ns, f) == PIR_OK) {
        (void)snprintf(buf, sizeof(buf), "%02d:%02d:%02d", f[3], f[4], f[5]);
    } else {
        (void)snprintf(buf, sizeof(buf), "00:00:00");
    }
    return str_new(buf, (int32_t)strlen(buf));
}

basic_str_t *__basic_str_dat(void) {
    int32_t f[8];
    int64_t ns = __pir_os_clock_wall_ns();
    char buf[16];
    if (__pir_os_local_time_fields(ns, f) == PIR_OK) {
        (void)snprintf(buf, sizeof(buf), "%02d/%02d/%02d", f[1], f[2], f[0] % 100);
    } else {
        (void)snprintf(buf, sizeof(buf), "01/01/70");
    }
    return str_new(buf, (int32_t)strlen(buf));
}

basic_str_t *__basic_str_usr(void) {
    char buf[64];
    int64_t n = __pir_os_getenv("USER", buf, (int64_t)sizeof(buf));
    if (n <= 0) return str_new("user", 4);
    return str_new(buf, (int32_t)n);
}

basic_str_t *__basic_str_arg(double idx_d) {
    int32_t idx = (int32_t)idx_d;
    if (idx < 1 || idx >= g_argc || !g_argv || !g_argv[idx])
        return &g_empty_str;
    return str_new(g_argv[idx], (int32_t)strlen(g_argv[idx]));
}

/* ========================================================================= */
/* PRINT, PRINT USING, TAB, SPC, MARGIN, SETDIGITS, FILE                     */
/* ========================================================================= */

void __basic_use_tty(void) { g_cur_file = 0; }

void __basic_use_file(double f_d) {
    int32_t fn = (int32_t)f_d;
    if (fn >= 1 && fn < MAX_BASIC_FILES) g_cur_file = fn;
    else g_cur_file = 0;
}

void __basic_file_open(double f_d, basic_str_t *name) {
    int32_t fn = (int32_t)f_d;
    if (fn < 1 || fn >= MAX_BASIC_FILES) return;
    if (g_files[fn].open) {
        pir_bf_close(&g_files[fn].bf);
        g_files[fn].open = 0;
    }
    int32_t nlen = 0;
    const char *path = str_cstr(name, &nlen);
    if (nlen <= 0) return;
    int32_t rc = pir_bf_open(&g_files[fn].bf, path, PIR_O_RDWR | PIR_O_CREAT, 0644);
    if (rc == PIR_OK) {
        g_files[fn].open = 1;
        g_files[fn].col = 0;
        g_files[fn].margin = 75;
        g_files[fn].line_no = 1;
    }
}

void __basic_print_num(double x) {
    basic_file_t *f = cur_out_file();
    char buf[64];
    format_basic_num(x, buf, sizeof(buf), 1);
    int32_t len = (int32_t)strlen(buf);
    if (f->col > 0 && f->col + len + 1 > f->margin)
        out_bytes(f, "\n", 1);
    out_bytes(f, buf, len);
    out_bytes(f, " ", 1);
}

void __basic_print_str(basic_str_t *s) {
    basic_file_t *f = cur_out_file();
    int32_t len = 0;
    const char *p = str_cstr(s, &len);
    out_bytes(f, p, len);
}

void __basic_print_nl(void) {
    basic_file_t *f = cur_out_file();
    out_bytes(f, "\n", 1);
    pir_bf_flush(&f->bf);
}

void __basic_print_comma(void) {
    basic_file_t *f = cur_out_file();
    int32_t next_zone = ((f->col / 15) + 1) * 15;
    if (next_zone >= f->margin) {
        out_bytes(f, "\n", 1);
        return;
    }
    int32_t sp = next_zone - f->col;
    for (int32_t i = 0; i < sp; i++) out_bytes(f, " ", 1);
}

void __basic_print_end(void) {
    basic_file_t *f = cur_out_file();
    pir_bf_flush(&f->bf);
}

void __basic_print_tab(double x) {
    basic_file_t *f = cur_out_file();
    int32_t tgt = (int32_t)x;
    if (tgt < 0) tgt = 0;
    if (tgt >= f->margin) tgt = tgt % f->margin;
    if (f->col > tgt) out_bytes(f, "\n", 1);
    while (f->col < tgt) out_bytes(f, " ", 1);
}

void __basic_print_spc(double x) {
    basic_file_t *f = cur_out_file();
    int32_t n = (int32_t)x;
    for (int32_t i = 0; i < n; i++) out_bytes(f, " ", 1);
}

void __basic_print_using_start(basic_str_t *fmt) {
    int32_t len = 0;
    const char *p = str_cstr(fmt, &len);
    if (len >= (int32_t)sizeof(g_pu_fmt)) len = (int32_t)sizeof(g_pu_fmt) - 1;
    if (len > 0) memcpy(g_pu_fmt, p, (size_t)len);
    g_pu_fmt[len] = '\0';
    g_pu_len = len;
    g_pu_pos = 0;
}

static void pu_emit_literals(basic_file_t *f) {
    while (g_pu_pos < g_pu_len) {
        char c = g_pu_fmt[g_pu_pos];
        if (c == '#' || c == '\'' || c == '+' || c == '-' || c == '%') break;
        out_bytes(f, &c, 1);
        g_pu_pos++;
    }
}

void __basic_print_using_num(double x) {
    basic_file_t *f = cur_out_file();
    pu_emit_literals(f);
    int32_t width = 0, decs = 0;
    int seen_dot = 0;
    while (g_pu_pos < g_pu_len) {
        char c = g_pu_fmt[g_pu_pos];
        if (c == '#' || c == '+' || c == '-' || c == '%') {
            width++;
            if (seen_dot) decs++;
            g_pu_pos++;
        } else if (c == '.' && !seen_dot) {
            seen_dot = 1;
            width++;
            g_pu_pos++;
        } else {
            break;
        }
    }
    char buf[128];
    if (width > 0) {
        if (seen_dot) (void)snprintf(buf, sizeof(buf), "%*.*f", width, decs, x);
        else (void)snprintf(buf, sizeof(buf), "%*.0f", width, x);
    } else {
        format_basic_num(x, buf, sizeof(buf), 0);
    }
    out_bytes(f, buf, (int32_t)strlen(buf));
}

void __basic_print_using_str(basic_str_t *s) {
    basic_file_t *f = cur_out_file();
    pu_emit_literals(f);
    int32_t width = 0;
    if (g_pu_pos < g_pu_len && g_pu_fmt[g_pu_pos] == '\'') {
        width = 1;
        g_pu_pos++;
        while (g_pu_pos < g_pu_len &&
               (g_pu_fmt[g_pu_pos] == 'L' || g_pu_fmt[g_pu_pos] == 'R' ||
                g_pu_fmt[g_pu_pos] == 'C' || g_pu_fmt[g_pu_pos] == 'E')) {
            width++;
            g_pu_pos++;
        }
    }
    int32_t slen = 0;
    const char *p = str_cstr(s, &slen);
    if (width > 0) {
        int32_t emit = slen < width ? slen : width;
        out_bytes(f, p, emit);
        for (int32_t i = emit; i < width; i++) out_bytes(f, " ", 1);
    } else {
        out_bytes(f, p, slen);
    }
}

void __basic_print_using_end(void) {
    basic_file_t *f = cur_out_file();
    while (g_pu_pos < g_pu_len) {
        out_bytes(f, &g_pu_fmt[g_pu_pos], 1);
        g_pu_pos++;
    }
    pir_bf_flush(&f->bf);
}

void __basic_setdigits(double x) {
    int32_t d = (int32_t)x;
    if (d >= 1 && d <= 15) g_digits = d;
}

void __basic_margin(double x) {
    basic_file_t *f = cur_out_file();
    int32_t m = (int32_t)x;
    if (m >= 10) f->margin = m;
}

/* ========================================================================= */
/* INPUT, LINPUT, READ, WRITE, DATA                                          */
/* ========================================================================= */

static void read_one_line(basic_file_t *f) {
    g_in_len = 0;
    g_in_pos = 0;
    while (g_in_len < (int32_t)sizeof(g_in_line) - 1) {
        int32_t c = pir_bf_getc(&f->bf);
        if (c < 0 || c == '\n') break;
        if (c != '\r') g_in_line[g_in_len++] = (char)c;
    }
    g_in_line[g_in_len] = '\0';
    g_in_loaded = 1;
}

double __basic_input_num(void) {
    basic_file_t *f = cur_in_file();
    if (!g_in_loaded) read_one_line(f);
    while (g_in_pos < g_in_len &&
           (g_in_line[g_in_pos] == ' ' || g_in_line[g_in_pos] == '\t' || g_in_line[g_in_pos] == ','))
        g_in_pos++;
    char *endp = NULL;
    double v = strtod(g_in_line + g_in_pos, &endp);
    g_in_pos = (int32_t)(endp - g_in_line);
    g_last_num++;
    return v;
}

basic_str_t *__basic_input_str(void) {
    basic_file_t *f = cur_in_file();
    if (!g_in_loaded) read_one_line(f);
    while (g_in_pos < g_in_len && (g_in_line[g_in_pos] == ' ' || g_in_line[g_in_pos] == '\t'))
        g_in_pos++;
    if (g_in_pos < g_in_len && g_in_line[g_in_pos] == ',') g_in_pos++;
    int32_t st = g_in_pos;
    while (g_in_pos < g_in_len && g_in_line[g_in_pos] != ',') g_in_pos++;
    g_last_num++;
    return str_new(g_in_line + st, g_in_pos - st);
}

basic_str_t *__basic_linput_str(void) {
    basic_file_t *f = cur_in_file();
    read_one_line(f);
    g_in_loaded = 0;
    g_last_num++;
    return str_new(g_in_line, g_in_len);
}

void __basic_end_input(void) {
    g_in_loaded = 0;
    g_in_pos = 0;
    g_in_len = 0;
}

double __basic_read_num(void) { return __basic_input_num(); }
basic_str_t *__basic_read_str(void) { return __basic_input_str(); }
void __basic_write_num(double x) { __basic_print_num(x); __basic_print_nl(); }
void __basic_write_str(basic_str_t *s) { __basic_print_str(s); __basic_print_nl(); }

void __basic_data_set(const double *nums, int32_t ncnt,
                      basic_str_t *const *strs, int32_t scnt) {
    g_data_nums = nums;
    g_data_num_cnt = ncnt;
    g_data_num_pos = 0;
    g_data_strs = strs;
    g_data_str_cnt = scnt;
    g_data_str_pos = 0;
}

double __basic_data_read_num(void) {
    if (!g_data_nums || g_data_num_pos >= g_data_num_cnt) return 0.0;
    return g_data_nums[g_data_num_pos++];
}

basic_str_t *__basic_data_read_str(void) {
    if (!g_data_strs || g_data_str_pos >= g_data_str_cnt) return &g_empty_str;
    return g_data_strs[g_data_str_pos++];
}

void __basic_data_reset(void) {
    g_data_num_pos = 0;
    g_data_str_pos = 0;
}

/* ========================================================================= */
/* File Control Functions                                                    */
/* ========================================================================= */

void __basic_file_reset(void) {
    basic_file_t *f = cur_in_file();
    if (f->bf.fd >= 0) {
        pir_bf_flush(&f->bf);
        (void)__pir_os_fd_seek(f->bf.fd, 0, PIR_SEEK_SET);
        f->bf.rpos = 0;
        f->bf.rlen = 0;
        f->bf.eof = 0;
        f->bf.unget_char = -1;
    }
}

void __basic_file_reset_rand(double pos_d) {
    basic_file_t *f = cur_in_file();
    if (f->bf.fd >= 0) {
        pir_bf_flush(&f->bf);
        int64_t off = (int64_t)pos_d;
        if (off < 0) off = 0;
        (void)__pir_os_fd_seek(f->bf.fd, off, PIR_SEEK_SET);
        f->bf.rpos = 0;
        f->bf.rlen = 0;
        f->bf.eof = 0;
    }
}

void __basic_file_scratch(void) {
    basic_file_t *f = cur_out_file();
    if (f->bf.fd >= 0) {
        pir_bf_flush(&f->bf);
        (void)__pir_os_fd_truncate(f->bf.fd, 0);
        (void)__pir_os_fd_seek(f->bf.fd, 0, PIR_SEEK_SET);
        f->bf.rpos = 0;
        f->bf.rlen = 0;
        f->bf.eof = 0;
    }
}

int32_t __basic_check_eof(double f_d) {
    int32_t fn = (int32_t)f_d;
    if (fn < 1 || fn >= MAX_BASIC_FILES || !g_files[fn].open) return 1;
    int32_t c = pir_bf_getc(&g_files[fn].bf);
    if (c < 0) return 1;
    pir_bf_ungetc(&g_files[fn].bf, c);
    return 0;
}

double __basic_file_fn(int32_t op, double f_d) {
    int32_t fn = (int32_t)f_d;
    basic_file_t *f = (fn >= 1 && fn < MAX_BASIC_FILES && g_files[fn].open)
                          ? &g_files[fn]
                          : &g_tty_out;
    if (op == 10) return (double)f->col;                                       /* HPS */
    if (op == 15) return (double)f->line_no;                                   /* LIN */
    if (op == 16) return (double)__pir_os_fd_seek(f->bf.fd, 0, PIR_SEEK_CUR); /* LOC */
    if (op == 17) return (double)__pir_os_fd_size(f->bf.fd);                  /* LOF */
    if (op == 19) return (double)f->margin;                                    /* MAR */
    return 0.0;
}

double __basic_file_str_fn(int32_t op, double f_d, basic_str_t *s) {
    (void)op;
    (void)f_d;
    (void)s;
    return 1.0;
}

/* ========================================================================= */
/* Dynamic Arrays & Matrix Operations                                        */
/* ========================================================================= */

void __basic_arr_alloc(basic_arr_t *desc, int32_t ndims,
                       int32_t d1, int32_t d2, int32_t is_str) {
    if (!desc) return;
    if (d1 < 1) d1 = 1;
    if (ndims == 1) d2 = 1;
    else if (d2 < 1) d2 = 1;
    int64_t total = (int64_t)d1 * (int64_t)d2;
    int64_t esz = is_str ? (int64_t)sizeof(basic_str_t *) : (int64_t)sizeof(double);
    void *mem = __pir_os_calloc(total, esz);
    if (!mem) __basic_trap(1);
    desc->data = mem;
    desc->d1 = d1;
    desc->d2 = d2;
    desc->ndims = ndims;
    desc->flags = BARR_FLAG_HEAP | (is_str ? BARR_FLAG_STR : 0);
}

void __basic_arr_redim(basic_arr_t *desc, int32_t ndims,
                       double d1_d, double d2_d) {
    if (!desc) return;
    int32_t b1 = (int32_t)d1_d + 1;
    int32_t b2 = (ndims == 2) ? ((int32_t)d2_d + 1) : 1;
    if (b1 < 1) b1 = 1;
    if (b2 < 1) b2 = 1;
    int32_t is_str = (desc->flags & BARR_FLAG_STR) ? 1 : 0;
    int64_t old_n = (int64_t)desc->d1 * (int64_t)desc->d2;
    int64_t new_n = (int64_t)b1 * (int64_t)b2;
    if (new_n > old_n || !desc->data) {
        if ((desc->flags & BARR_FLAG_HEAP) && desc->data) {
            __pir_os_free(desc->data);
        }
        int64_t esz = is_str ? (int64_t)sizeof(basic_str_t *) : (int64_t)sizeof(double);
        desc->data = __pir_os_calloc(new_n, esz);
        if (!desc->data) __basic_trap(1);
        desc->flags = BARR_FLAG_HEAP | (is_str ? BARR_FLAG_STR : 0);
    }
    desc->d1 = b1;
    desc->d2 = b2;
    desc->ndims = ndims;
}

void __basic_arr_free(basic_arr_t *desc) {
    if (!desc) return;
    if ((desc->flags & BARR_FLAG_HEAP) && desc->data) {
        __pir_os_free(desc->data);
        desc->data = NULL;
    }
}

/* Note: Multics BASIC MAT ops operate on indices 1..d1-1 (and 1..d2-1 for 2D) */

void __basic_mat_const(basic_arr_t *desc, int32_t kind) {
    if (!desc || !desc->data) return;
    int32_t d1 = desc->d1, d2 = desc->d2;
    if (kind == 4) { /* NUL$ */
        basic_str_t **p = (basic_str_t **)desc->data;
        for (int32_t i = 0; i < d1 * d2; i++) p[i] = &g_empty_str;
        return;
    }
    double *a = (double *)desc->data;
    if (desc->ndims == 1) {
        for (int32_t i = 1; i < d1; i++)
            a[i] = (kind == 1) ? 1.0 : 0.0;
    } else {
        for (int32_t i = 1; i < d1; i++) {
            for (int32_t j = 1; j < d2; j++) {
                if (kind == 1) a[i * d2 + j] = 1.0;        /* CON */
                else if (kind == 2) a[i * d2 + j] = 0.0;   /* ZER */
                else a[i * d2 + j] = (i == j) ? 1.0 : 0.0; /* IDN */
            }
        }
    }
}

static void mat_invert(basic_arr_t *dst, basic_arr_t *src) {
    int32_t n = src->d1 - 1;
    if (n <= 0 || src->d2 - 1 != n) { g_last_det = 0.0; return; }
    __basic_arr_redim(dst, 2, (double)n, (double)n);
    double *aug = (double *)__pir_os_calloc((int64_t)n * (int64_t)(2 * n), (int64_t)sizeof(double));
    if (!aug) __basic_trap(1);
    const double *s = (const double *)src->data;
    int32_t sd2 = src->d2;
    for (int32_t i = 0; i < n; i++) {
        for (int32_t j = 0; j < n; j++) {
            aug[i * 2 * n + j] = s[(i + 1) * sd2 + (j + 1)];
            aug[i * 2 * n + n + j] = (i == j) ? 1.0 : 0.0;
        }
    }
    double det = 1.0;
    for (int32_t col = 0; col < n; col++) {
        int32_t piv = col;
        double maxv = fabs(aug[col * 2 * n + col]);
        for (int32_t r = col + 1; r < n; r++) {
            double v = fabs(aug[r * 2 * n + col]);
            if (v > maxv) { maxv = v; piv = r; }
        }
        if (maxv == 0.0) {
            g_last_det = 0.0;
            __pir_os_free(aug);
            return;
        }
        if (piv != col) {
            det = -det;
            for (int32_t k = 0; k < 2 * n; k++) {
                double t = aug[col * 2 * n + k];
                aug[col * 2 * n + k] = aug[piv * 2 * n + k];
                aug[piv * 2 * n + k] = t;
            }
        }
        double pv = aug[col * 2 * n + col];
        det *= pv;
        for (int32_t k = 0; k < 2 * n; k++) aug[col * 2 * n + k] /= pv;
        for (int32_t r = 0; r < n; r++) {
            if (r == col) continue;
            double f = aug[r * 2 * n + col];
            for (int32_t k = 0; k < 2 * n; k++)
                aug[r * 2 * n + k] -= f * aug[col * 2 * n + k];
        }
    }
    g_last_det = det;
    double *d = (double *)dst->data;
    int32_t dd2 = dst->d2;
    for (int32_t i = 0; i < n; i++)
        for (int32_t j = 0; j < n; j++)
            d[(i + 1) * dd2 + (j + 1)] = aug[i * 2 * n + n + j];
    __pir_os_free(aug);
}

void __basic_mat_unary(basic_arr_t *dst, basic_arr_t *src, int32_t kind) {
    if (!dst || !src || !src->data) return;
    if (kind == 1) { /* assign numeric */
        __basic_arr_redim(dst, src->ndims, (double)(src->d1 - 1), (double)(src->d2 - 1));
        memcpy(dst->data, src->data, (size_t)((int64_t)src->d1 * src->d2) * sizeof(double));
    } else if (kind == 2) { /* assign string */
        __basic_arr_redim(dst, src->ndims, (double)(src->d1 - 1), (double)(src->d2 - 1));
        basic_str_t **sp = (basic_str_t **)src->data;
        basic_str_t **dp = (basic_str_t **)dst->data;
        int32_t n = src->d1 * src->d2;
        for (int32_t i = 0; i < n; i++) __basic_str_assign(&dp[i], sp[i]);
    } else if (kind == 3) { /* TRN */
        int32_t r = src->d1 - 1;
        int32_t c = src->d2 - 1;
        __basic_arr_redim(dst, 2, (double)c, (double)r);
        const double *s = (const double *)src->data;
        double *d = (double *)dst->data;
        for (int32_t i = 1; i <= r; i++)
            for (int32_t j = 1; j <= c; j++)
                d[j * dst->d2 + i] = s[i * src->d2 + j];
    } else if (kind == 4) { /* INV */
        mat_invert(dst, src);
    }
}

void __basic_mat_binary(basic_arr_t *dst, basic_arr_t *a,
                        basic_arr_t *b, int32_t kind) {
    if (!dst || !a || !b || !a->data || !b->data) return;
    const double *pa = (const double *)a->data;
    const double *pb = (const double *)b->data;
    if (kind == 1 || kind == 2) { /* add / sub */
        __basic_arr_redim(dst, a->ndims, (double)(a->d1 - 1), (double)(a->d2 - 1));
        double *pd = (double *)dst->data;
        int32_t n = a->d1 * a->d2;
        for (int32_t i = 0; i < n; i++)
            pd[i] = (kind == 1) ? (pa[i] + pb[i]) : (pa[i] - pb[i]);
        return;
    }
    /* Matrix multiplication */
    if (a->ndims == 2 && b->ndims == 2) {
        int32_t m = a->d1 - 1, k = a->d2 - 1, n = b->d2 - 1;
        __basic_arr_redim(dst, 2, (double)m, (double)n);
        double *pd = (double *)dst->data;
        for (int32_t i = 1; i <= m; i++) {
            for (int32_t j = 1; j <= n; j++) {
                double sum = 0.0;
                for (int32_t t = 1; t <= k; t++)
                    sum += pa[i * a->d2 + t] * pb[t * b->d2 + j];
                pd[i * dst->d2 + j] = sum;
            }
        }
    } else if (a->ndims == 2 && b->ndims == 1) {
        int32_t m = a->d1 - 1, k = a->d2 - 1;
        __basic_arr_redim(dst, 1, (double)m, 0.0);
        double *pd = (double *)dst->data;
        for (int32_t i = 1; i <= m; i++) {
            double sum = 0.0;
            for (int32_t t = 1; t <= k; t++)
                sum += pa[i * a->d2 + t] * pb[t];
            pd[i] = sum;
        }
    } else if (a->ndims == 1 && b->ndims == 2) {
        int32_t k = a->d1 - 1, n = b->d2 - 1;
        __basic_arr_redim(dst, 1, (double)n, 0.0);
        double *pd = (double *)dst->data;
        for (int32_t j = 1; j <= n; j++) {
            double sum = 0.0;
            for (int32_t t = 1; t <= k; t++)
                sum += pa[t] * pb[t * b->d2 + j];
            pd[j] = sum;
        }
    }
}

void __basic_mat_scalar_mul(basic_arr_t *dst, basic_arr_t *src, double k) {
    if (!dst || !src || !src->data) return;
    __basic_arr_redim(dst, src->ndims, (double)(src->d1 - 1), (double)(src->d2 - 1));
    const double *ps = (const double *)src->data;
    double *pd = (double *)dst->data;
    int32_t n = src->d1 * src->d2;
    for (int32_t i = 0; i < n; i++) pd[i] = k * ps[i];
}

double __basic_mat_dot(basic_arr_t *a, basic_arr_t *b) {
    if (!a || !b || !a->data || !b->data) return 0.0;
    const double *pa = (const double *)a->data;
    const double *pb = (const double *)b->data;
    int32_t n = (a->d1 < b->d1 ? a->d1 : b->d1) - 1;
    double sum = 0.0;
    for (int32_t i = 1; i <= n; i++) sum += pa[i] * pb[i];
    return sum;
}

void __basic_mat_print(basic_arr_t *desc, int32_t sep) {
    if (!desc || !desc->data) return;
    int32_t is_str = (desc->flags & BARR_FLAG_STR) ? 1 : 0;
    if (desc->ndims == 1) {
        for (int32_t i = 1; i < desc->d1; i++) {
            if (is_str) __basic_print_str(((basic_str_t **)desc->data)[i]);
            else __basic_print_num(((double *)desc->data)[i]);
            if (sep == 1) __basic_print_comma();
            else if (sep == 0) __basic_print_nl();
        }
        if (sep != 0) __basic_print_nl();
    } else {
        for (int32_t i = 1; i < desc->d1; i++) {
            for (int32_t j = 1; j < desc->d2; j++) {
                int32_t idx = i * desc->d2 + j;
                if (is_str) __basic_print_str(((basic_str_t **)desc->data)[idx]);
                else __basic_print_num(((double *)desc->data)[idx]);
                if (j + 1 < desc->d2 && sep != 2) __basic_print_comma();
            }
            __basic_print_nl();
        }
    }
}

void __basic_mat_print_using(basic_arr_t *desc) {
    if (!desc || !desc->data) return;
    int32_t is_str = (desc->flags & BARR_FLAG_STR) ? 1 : 0;
    int32_t rmax = desc->d1 - 1;
    int32_t cmax = (desc->ndims == 2) ? (desc->d2 - 1) : 1;
    for (int32_t i = 1; i <= rmax; i++) {
        for (int32_t j = 1; j <= cmax; j++) {
            int32_t idx = (desc->ndims == 2) ? (i * desc->d2 + j) : i;
            if (is_str) __basic_print_using_str(((basic_str_t **)desc->data)[idx]);
            else __basic_print_using_num(((double *)desc->data)[idx]);
        }
    }
}

void __basic_mat_io(basic_arr_t *desc, int32_t op) {
    if (!desc || !desc->data) return;
    int32_t is_str = (desc->flags & BARR_FLAG_STR) ? 1 : 0;
    int32_t rmax = desc->d1 - 1;
    int32_t cmax = (desc->ndims == 2) ? (desc->d2 - 1) : 1;
    for (int32_t i = 1; i <= rmax; i++) {
        for (int32_t j = 1; j <= cmax; j++) {
            int32_t idx = (desc->ndims == 2) ? (i * desc->d2 + j) : i;
            if (op == 1) { /* DATA READ */
                if (is_str) __basic_str_assign(&((basic_str_t **)desc->data)[idx], __basic_data_read_str());
                else ((double *)desc->data)[idx] = __basic_data_read_num();
            } else if (op == 2) { /* FILE READ */
                if (is_str) __basic_str_assign(&((basic_str_t **)desc->data)[idx], __basic_read_str());
                else ((double *)desc->data)[idx] = __basic_read_num();
            } else if (op == 3) { /* FILE WRITE */
                if (is_str) __basic_write_str(((basic_str_t **)desc->data)[idx]);
                else __basic_write_num(((double *)desc->data)[idx]);
            } else if (op == 4) { /* INPUT */
                if (is_str) __basic_str_assign(&((basic_str_t **)desc->data)[idx], __basic_input_str());
                else ((double *)desc->data)[idx] = __basic_input_num();
            } else if (op == 5) { /* LINPUT */
                if (is_str) __basic_str_assign(&((basic_str_t **)desc->data)[idx], __basic_linput_str());
            }
        }
    }
}

void __basic_change_to_arr(basic_str_t *s, basic_arr_t *desc, double bits_d) {
    (void)bits_d;
    if (!desc) return;
    int32_t len = 0;
    const char *p = str_cstr(s, &len);
    __basic_arr_redim(desc, 1, (double)len, 0.0);
    double *a = (double *)desc->data;
    a[0] = (double)len;
    for (int32_t i = 0; i < len; i++)
        a[i + 1] = (double)(unsigned char)p[i];
}

void __basic_change_to_str(basic_arr_t *desc, basic_str_t **dst, double bits_d) {
    (void)bits_d;
    if (!desc || !desc->data || !dst) return;
    const double *a = (const double *)desc->data;
    int32_t len = (int32_t)a[0];
    if (len < 0) len = 0;
    if (len >= desc->d1) len = desc->d1 - 1;
    basic_str_t *r = str_new(NULL, len);
    for (int32_t i = 0; i < len; i++)
        r->data[i] = (char)((int32_t)a[i + 1] & 0xff);
    r->data[len] = '\0';
    *dst = r;
}
