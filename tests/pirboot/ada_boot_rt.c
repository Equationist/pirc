/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal strict-C99 bootstrap runtime for boot/ada.pbl.
 * Provides exception frames (backed by __pir_setjmp in runtime/pir_rt.c),
 * Ada string/fat-pointer ops, checked arithmetic, Text_IO / Direct_IO /
 * Sequential_IO, Ada.Command_Line (+ __ada_cmd_* for A83_OS), Unbounded_String,
 * Ada.Directories, and GNAT.OS_Lib helpers.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* =========================================================================
 * Canonical Fat-Pointer String / Unconstrained Array Representation
 * ========================================================================= */

typedef struct {
    char   *ptr;
    int64_t first;
    int64_t last;
} AdaStr;

static int64_t ada_str_len(const AdaStr *s) {
    if (!s || !s->ptr || s->last < s->first) return 0;
    return s->last - s->first + 1;
}

static char *ada_str_to_cstr(const AdaStr *s) {
    int64_t n = ada_str_len(s);
    char *buf = (char *)malloc((size_t)n + 1u);
    if (!buf) abort();
    if (n > 0) memcpy(buf, s->ptr, (size_t)n);
    buf[n] = '\0';
    return buf;
}

static void ada_str_set_copy(AdaStr *out, const char *data, int64_t len) {
    if (len <= 0) {
        out->ptr   = (char *)malloc(1u);
        if (out->ptr) out->ptr[0] = '\0';
        out->first = 1;
        out->last  = 0;
        return;
    }
    char *buf = (char *)malloc((size_t)len + 1u);
    if (!buf) abort();
    memcpy(buf, data, (size_t)len);
    buf[len]   = '\0';
    out->ptr   = buf;
    out->first = 1;
    out->last  = len;
}

/* =========================================================================
 * Command-Line Arguments (Ada.Command_Line & A83_OS __ada_cmd_*)
 * ========================================================================= */

static int    g_argc        = 0;
static char **g_argv        = NULL;
static int32_t g_exit_code  = 0;

void __ada_boot_init(int32_t argc, char **argv);
int32_t __ada_cmd_arg_count(void);
int32_t __ada_cmd_arg_len(int32_t idx);
int32_t __ada_cmd_arg_copy(int32_t idx, char *buf, int32_t max_len);
void __ada_cmd_set_exit_status(int32_t code);
int32_t __ada_cmd_get_exit_status(void);
void __ada_cmd_argument(AdaStr *out, int32_t idx);
void __ada_cmd_command_name(AdaStr *out);

void __ada_boot_init(int32_t argc, char **argv) {
    g_argc = (int)argc;
    g_argv = argv;
    g_exit_code = 0;
}

int32_t __ada_cmd_arg_count(void) {
    return (g_argc > 1) ? (int32_t)(g_argc - 1) : 0;
}

int32_t __ada_cmd_arg_len(int32_t idx) {
    if (idx < 0 || idx >= g_argc || !g_argv || !g_argv[idx]) return 0;
    return (int32_t)strlen(g_argv[idx]);
}

int32_t __ada_cmd_arg_copy(int32_t idx, char *buf, int32_t max_len) {
    if (idx < 0 || idx >= g_argc || !g_argv || !g_argv[idx] || !buf || max_len <= 0) return 0;
    size_t len = strlen(g_argv[idx]);
    if (len > (size_t)max_len) len = (size_t)max_len;
    if (len > 0u) memcpy(buf, g_argv[idx], len);
    return (int32_t)len;
}

void __ada_cmd_set_exit_status(int32_t code) {
    g_exit_code = code;
}

int32_t __ada_cmd_get_exit_status(void) {
    return g_exit_code;
}

void __ada_cmd_argument(AdaStr *out, int32_t idx) {
    if (idx < 1 || idx >= g_argc || !g_argv || !g_argv[idx]) {
        ada_str_set_copy(out, "", 0);
        return;
    }
    ada_str_set_copy(out, g_argv[idx], (int64_t)strlen(g_argv[idx]));
}

void __ada_cmd_command_name(AdaStr *out) {
    if (g_argc < 1 || !g_argv || !g_argv[0]) {
        ada_str_set_copy(out, "", 0);
        return;
    }
    ada_str_set_copy(out, g_argv[0], (int64_t)strlen(g_argv[0]));
}

/* =========================================================================
 * Exceptions (backed by @__pir_setjmp on caller stack frame)
 * Frame layout on stack (416 bytes, align 16):
 *   offset 0..383:   jmp_buf jb (passed directly to @__pir_setjmp)
 *   offset 384..391: AdaExcFrame *prev
 * ========================================================================= */

typedef struct AdaExcFrame {
    jmp_buf             jb;
    char                pad[384 - sizeof(jmp_buf)];
    struct AdaExcFrame *prev;
} AdaExcFrame;

static AdaExcFrame *g_exc_top     = NULL;
static int64_t      g_exc_id      = 0;
static char         g_exc_name[128];
static char         g_exc_msg[512];

/* Standard predefined exception IDs */
#define ADA_EXC_CONSTRAINT_ERROR  1
#define ADA_EXC_PROGRAM_ERROR     2
#define ADA_EXC_STORAGE_ERROR     3
#define ADA_EXC_TASKING_ERROR     4
#define ADA_EXC_STATUS_ERROR     10
#define ADA_EXC_MODE_ERROR       11
#define ADA_EXC_NAME_ERROR       12
#define ADA_EXC_USE_ERROR        13
#define ADA_EXC_DEVICE_ERROR     14
#define ADA_EXC_END_ERROR        15
#define ADA_EXC_DATA_ERROR       16
#define ADA_EXC_LAYOUT_ERROR     17

void __ada_exc_push(void *frame);
void __ada_exc_pop(void);
void __ada_exc_raise(int64_t id, const char *name, const char *msg);
void __ada_exc_raise_s(int64_t id, const char *name, const AdaStr *msg);
void __ada_exc_reraise(void);
int64_t __ada_exc_current_id(void);
void __ada_exc_current_name(AdaStr *out);
void __ada_exc_current_msg(AdaStr *out);

void __ada_exc_push(void *frame) {
    AdaExcFrame *f = (AdaExcFrame *)frame;
    f->prev = g_exc_top;
    g_exc_top = f;
}

void __ada_exc_pop(void) {
    if (g_exc_top) {
        g_exc_top = g_exc_top->prev;
    }
}

void __ada_exc_raise(int64_t id, const char *name, const char *msg) {
    g_exc_id = id;
    snprintf(g_exc_name, sizeof(g_exc_name), "%s", name ? name : "EXCEPTION");
    snprintf(g_exc_msg, sizeof(g_exc_msg), "%s", msg ? msg : "");
    if (g_exc_top) {
        AdaExcFrame *f = g_exc_top;
        g_exc_top = f->prev;
        longjmp(f->jb, 1);
    }
    fprintf(stderr, "raised %s : %s\n", g_exc_name, g_exc_msg);
    exit(1);
}

void __ada_exc_raise_s(int64_t id, const char *name, const AdaStr *msg) {
    char *cm = ada_str_to_cstr(msg);
    g_exc_id = id;
    snprintf(g_exc_name, sizeof(g_exc_name), "%s", name ? name : "EXCEPTION");
    snprintf(g_exc_msg, sizeof(g_exc_msg), "%s", cm);
    free(cm);
    if (g_exc_top) {
        AdaExcFrame *f = g_exc_top;
        g_exc_top = f->prev;
        longjmp(f->jb, 1);
    }
    fprintf(stderr, "raised %s : %s\n", g_exc_name, g_exc_msg);
    exit(1);
}

void __ada_exc_reraise(void) {
    if (g_exc_id == 0) g_exc_id = ADA_EXC_PROGRAM_ERROR;
    if (g_exc_top) {
        AdaExcFrame *f = g_exc_top;
        g_exc_top = f->prev;
        longjmp(f->jb, 1);
    }
    fprintf(stderr, "raised %s : %s\n", g_exc_name[0] ? g_exc_name : "EXCEPTION", g_exc_msg);
    exit(1);
}

int64_t __ada_exc_current_id(void) {
    return g_exc_id;
}

void __ada_exc_current_name(AdaStr *out) {
    ada_str_set_copy(out, g_exc_name, (int64_t)strlen(g_exc_name));
}

void __ada_exc_current_msg(AdaStr *out) {
    ada_str_set_copy(out, g_exc_msg, (int64_t)strlen(g_exc_msg));
}

/* =========================================================================
 * Checked Arithmetic & Ada mod / rem / **
 * ========================================================================= */

int32_t __ada_add_i32(int32_t a, int32_t b);
int32_t __ada_sub_i32(int32_t a, int32_t b);
int32_t __ada_mul_i32(int32_t a, int32_t b);
int32_t __ada_div_i32(int32_t a, int32_t b);
int64_t __ada_add_i64(int64_t a, int64_t b);
int64_t __ada_sub_i64(int64_t a, int64_t b);
int64_t __ada_mul_i64(int64_t a, int64_t b);
int64_t __ada_div_i64(int64_t a, int64_t b);
int64_t __ada_mod_i64(int64_t a, int64_t b);
int64_t __ada_rem_i64(int64_t a, int64_t b);
int64_t __ada_udiv_i64(int64_t a, int64_t b);
int64_t __ada_urem_i64(int64_t a, int64_t b);
int64_t __ada_pow_i64(int64_t base, int64_t exp);
double  __ada_pow_f64(double base, int64_t exp);
void    __ada_bounds_check(int64_t idx, int64_t lo, int64_t hi);
void    __ada_null_check(void *p);

int32_t __ada_add_i32(int32_t a, int32_t b) {
    int64_t r = (int64_t)a + (int64_t)b;
    if (r < (int64_t)INT32_MIN || r > (int64_t)INT32_MAX) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i32 add overflow");
    }
    return (int32_t)r;
}

int32_t __ada_sub_i32(int32_t a, int32_t b) {
    int64_t r = (int64_t)a - (int64_t)b;
    if (r < (int64_t)INT32_MIN || r > (int64_t)INT32_MAX) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i32 sub overflow");
    }
    return (int32_t)r;
}

int32_t __ada_mul_i32(int32_t a, int32_t b) {
    int64_t r = (int64_t)a * (int64_t)b;
    if (r < (int64_t)INT32_MIN || r > (int64_t)INT32_MAX) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i32 mul overflow");
    }
    return (int32_t)r;
}

int32_t __ada_div_i32(int32_t a, int32_t b) {
    if (b == 0 || (a == INT32_MIN && b == -1)) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i32 divide error");
    }
    return a / b;
}

int64_t __ada_add_i64(int64_t a, int64_t b) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i64 add overflow");
    }
    return a + b;
}

int64_t __ada_sub_i64(int64_t a, int64_t b) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i64 sub overflow");
    }
    return a - b;
}

int64_t __ada_mul_i64(int64_t a, int64_t b) {
    if (a != 0 && b != 0) {
        if ((a == INT64_MIN && b == -1) || (b == INT64_MIN && a == -1)) {
            __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i64 mul overflow");
        }
        int64_t r = a * b;
        if (r / a != b) {
            __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i64 mul overflow");
        }
        return r;
    }
    return 0;
}

int64_t __ada_div_i64(int64_t a, int64_t b) {
    if (b == 0 || (a == INT64_MIN && b == -1)) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "i64 divide error");
    }
    return a / b;
}

int64_t __ada_mod_i64(int64_t a, int64_t b) {
    if (b == 0) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "mod by zero");
    }
    if (a == INT64_MIN && b == -1) return 0;
    int64_t r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) {
        r += b;
    }
    return r;
}

int64_t __ada_rem_i64(int64_t a, int64_t b) {
    if (b == 0) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "rem by zero");
    }
    if (a == INT64_MIN && b == -1) return 0;
    return a % b;
}

int64_t __ada_udiv_i64(int64_t a, int64_t b) {
    if (b == 0) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "u64 divide by zero");
    }
    return (int64_t)((uint64_t)a / (uint64_t)b);
}

int64_t __ada_urem_i64(int64_t a, int64_t b) {
    if (b == 0) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "u64 rem by zero");
    }
    return (int64_t)((uint64_t)a % (uint64_t)b);
}

int64_t __ada_pow_i64(int64_t base, int64_t exp) {
    if (exp < 0) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "negative integer exponent");
    }
    int64_t res = 1;
    int64_t b = base;
    int64_t e = exp;
    while (e > 0) {
        if (e & 1) res = __ada_mul_i64(res, b);
        e >>= 1;
        if (e > 0) b = __ada_mul_i64(b, b);
    }
    return res;
}

double __ada_pow_f64(double base, int64_t exp) {
    return pow(base, (double)exp);
}

void __ada_bounds_check(int64_t idx, int64_t lo, int64_t hi) {
    if (idx < lo || idx > hi) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "index out of bounds");
    }
}

void __ada_null_check(void *p) {
    if (!p) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "null access dereference");
    }
}

/* =========================================================================
 * Fat-Pointer String Operations & Attributes ('Image, 'Value)
 * ========================================================================= */

int32_t __ada_str_eq(const AdaStr *a, const AdaStr *b);
int32_t __ada_str_cmp(const AdaStr *a, const AdaStr *b);
void    __ada_str_concat(AdaStr *out, const AdaStr *a, const AdaStr *b);
void    __ada_str_concat_sc(AdaStr *out, const AdaStr *a, int32_t ch);
void    __ada_str_concat_cs(AdaStr *out, int32_t ch, const AdaStr *b);
void    __ada_str_concat_cc(AdaStr *out, int32_t c1, int32_t c2);
void    __ada_int_image(AdaStr *out, int64_t val);
void    __ada_uint_image(AdaStr *out, uint64_t val);
void    __ada_flt_image(AdaStr *out, double val);
int64_t __ada_int_value(const AdaStr *s);
double  __ada_flt_value(const AdaStr *s);

int32_t __ada_str_eq(const AdaStr *a, const AdaStr *b) {
    int64_t la = ada_str_len(a);
    int64_t lb = ada_str_len(b);
    if (la != lb) return 0;
    if (la == 0) return 1;
    return memcmp(a->ptr, b->ptr, (size_t)la) == 0 ? 1 : 0;
}

int32_t __ada_str_cmp(const AdaStr *a, const AdaStr *b) {
    int64_t la = ada_str_len(a);
    int64_t lb = ada_str_len(b);
    int64_t mn = (la < lb) ? la : lb;
    if (mn > 0) {
        int c = memcmp(a->ptr, b->ptr, (size_t)mn);
        if (c != 0) return (c < 0) ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

void __ada_str_concat(AdaStr *out, const AdaStr *a, const AdaStr *b) {
    int64_t la = ada_str_len(a);
    int64_t lb = ada_str_len(b);
    int64_t tot = la + lb;
    char *buf = (char *)malloc((size_t)tot + 1u);
    if (!buf) abort();
    if (la > 0) memcpy(buf, a->ptr, (size_t)la);
    if (lb > 0) memcpy(buf + la, b->ptr, (size_t)lb);
    buf[tot] = '\0';
    out->ptr = buf;
    out->first = 1;
    out->last = tot;
}

void __ada_str_concat_sc(AdaStr *out, const AdaStr *a, int32_t ch) {
    int64_t la = ada_str_len(a);
    int64_t tot = la + 1;
    char *buf = (char *)malloc((size_t)tot + 1u);
    if (!buf) abort();
    if (la > 0) memcpy(buf, a->ptr, (size_t)la);
    buf[la] = (char)(ch & 0xff);
    buf[tot] = '\0';
    out->ptr = buf;
    out->first = 1;
    out->last = tot;
}

void __ada_str_concat_cs(AdaStr *out, int32_t ch, const AdaStr *b) {
    int64_t lb = ada_str_len(b);
    int64_t tot = lb + 1;
    char *buf = (char *)malloc((size_t)tot + 1u);
    if (!buf) abort();
    buf[0] = (char)(ch & 0xff);
    if (lb > 0) memcpy(buf + 1, b->ptr, (size_t)lb);
    buf[tot] = '\0';
    out->ptr = buf;
    out->first = 1;
    out->last = tot;
}

void __ada_str_concat_cc(AdaStr *out, int32_t c1, int32_t c2) {
    char buf[2];
    buf[0] = (char)(c1 & 0xff);
    buf[1] = (char)(c2 & 0xff);
    ada_str_set_copy(out, buf, 2);
}

void __ada_int_image(AdaStr *out, int64_t val) {
    char tmp[64];
    if (val >= 0) {
        snprintf(tmp, sizeof(tmp), " %lld", (long long)val);
    } else {
        snprintf(tmp, sizeof(tmp), "%lld", (long long)val);
    }
    ada_str_set_copy(out, tmp, (int64_t)strlen(tmp));
}

void __ada_uint_image(AdaStr *out, uint64_t val) {
    char tmp[64];
    snprintf(tmp, sizeof(tmp), " %llu", (unsigned long long)val);
    ada_str_set_copy(out, tmp, (int64_t)strlen(tmp));
}

void __ada_flt_image(AdaStr *out, double val) {
    char tmp[64];
    if (val >= 0.0) {
        snprintf(tmp, sizeof(tmp), " %.15E", val);
    } else {
        snprintf(tmp, sizeof(tmp), "%.15E", val);
    }
    ada_str_set_copy(out, tmp, (int64_t)strlen(tmp));
}

int64_t __ada_int_value(const AdaStr *s) {
    char *cs = ada_str_to_cstr(s);
    char *end = NULL;
    long long v = strtoll(cs, &end, 10);
    if (end == cs) {
        free(cs);
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "invalid Integer'Value");
    }
    free(cs);
    return (int64_t)v;
}

double __ada_flt_value(const AdaStr *s) {
    char *cs = ada_str_to_cstr(s);
    char *end = NULL;
    double v = strtod(cs, &end);
    if (end == cs) {
        free(cs);
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "invalid Float'Value");
    }
    free(cs);
    return v;
}

/* =========================================================================
 * Text_IO / Ada.Text_IO
 * ========================================================================= */

typedef struct {
    FILE   *fp;
    int32_t mode;   /* 0 = In_File, 1 = Out_File, 2 = Append_File */
    int32_t owned;
    int64_t col;
    int64_t line;
    char   *name;
} AdaTextFile;

static AdaTextFile g_std_in  = { NULL, 0, 0, 1, 1, NULL };
static AdaTextFile g_std_out = { NULL, 1, 0, 1, 1, NULL };
static AdaTextFile g_std_err = { NULL, 1, 0, 1, 1, NULL };
static AdaTextFile *g_cur_in  = NULL;
static AdaTextFile *g_cur_out = NULL;
static AdaTextFile *g_cur_err = NULL;

static void tio_init_std(void) {
    if (!g_std_in.fp)  g_std_in.fp  = stdin;
    if (!g_std_out.fp) g_std_out.fp = stdout;
    if (!g_std_err.fp) g_std_err.fp = stderr;
    if (!g_cur_in)  g_cur_in  = &g_std_in;
    if (!g_cur_out) g_cur_out = &g_std_out;
    if (!g_cur_err) g_cur_err = &g_std_err;
}

static AdaTextFile *tio_resolve_out(void *f) {
    tio_init_std();
    return f ? (AdaTextFile *)f : g_cur_out;
}

static AdaTextFile *tio_resolve_in(void *f) {
    tio_init_std();
    return f ? (AdaTextFile *)f : g_cur_in;
}

void *__ada_tio_stdin(void);
void *__ada_tio_stdout(void);
void *__ada_tio_stderr(void);
void *__ada_tio_cur_in(void);
void *__ada_tio_cur_out(void);
void *__ada_tio_cur_err(void);
void  __ada_tio_set_input(void *f);
void  __ada_tio_set_output(void *f);
void  __ada_tio_set_error(void *f);
void  __ada_tio_open(void **f, int32_t mode, const AdaStr *name);
void  __ada_tio_create(void **f, int32_t mode, const AdaStr *name);
void  __ada_tio_close(void **f);
void  __ada_tio_delete(void **f);
void  __ada_tio_reset(void **f, int32_t mode);
int32_t __ada_tio_is_open(void *f);
int32_t __ada_tio_eof(void *f);
int32_t __ada_tio_eol(void *f);
void  __ada_tio_put_str(void *f, const AdaStr *s);
void  __ada_tio_put_line(void *f, const AdaStr *s);
void  __ada_tio_put_char(void *f, int32_t ch);
void  __ada_tio_new_line(void *f, int32_t spacing);
void  __ada_tio_flush(void *f);
void  __ada_tio_put_int(void *f, int64_t val, int32_t width, int32_t base);
void  __ada_tio_put_int_str(AdaStr *to, int64_t val, int32_t base);
void  __ada_tio_put_flt(void *f, double val, int32_t fore, int32_t aft, int32_t exp);
void  __ada_tio_put_flt_str(AdaStr *to, double val, int32_t aft, int32_t exp);
int32_t __ada_tio_get_char(void *f);
void  __ada_tio_get_line(void *f, AdaStr *buf, int32_t *last);
void  __ada_tio_get_line_ret(void *f, AdaStr *out);
void  __ada_tio_skip_line(void *f, int32_t spacing);
int64_t __ada_tio_get_int(void *f);
int64_t __ada_tio_col(void *f);
int64_t __ada_tio_line(void *f);

void *__ada_tio_stdin(void)   { tio_init_std(); return &g_std_in; }
void *__ada_tio_stdout(void)  { tio_init_std(); return &g_std_out; }
void *__ada_tio_stderr(void)  { tio_init_std(); return &g_std_err; }
void *__ada_tio_cur_in(void)  { tio_init_std(); return g_cur_in; }
void *__ada_tio_cur_out(void) { tio_init_std(); return g_cur_out; }
void *__ada_tio_cur_err(void) { tio_init_std(); return g_cur_err; }

void __ada_tio_set_input(void *f)  { tio_init_std(); g_cur_in  = f ? (AdaTextFile *)f : &g_std_in; }
void __ada_tio_set_output(void *f) { tio_init_std(); g_cur_out = f ? (AdaTextFile *)f : &g_std_out; }
void __ada_tio_set_error(void *f)  { tio_init_std(); g_cur_err = f ? (AdaTextFile *)f : &g_std_err; }

void __ada_tio_open(void **f, int32_t mode, const AdaStr *name) {
    char *path = ada_str_to_cstr(name);
    const char *m = (mode == 0) ? "r" : (mode == 2 ? "a" : "w");
    FILE *fp = fopen(path, m);
    if (!fp) {
        free(path);
        __ada_exc_raise(ADA_EXC_NAME_ERROR, "NAME_ERROR", "cannot open file");
    }
    AdaTextFile *tf = (AdaTextFile *)calloc(1u, sizeof(AdaTextFile));
    if (!tf) abort();
    tf->fp = fp;
    tf->mode = mode;
    tf->owned = 1;
    tf->col = 1;
    tf->line = 1;
    tf->name = path;
    *f = tf;
}

void __ada_tio_create(void **f, int32_t mode, const AdaStr *name) {
    char *path = ada_str_to_cstr(name);
    const char *m = (mode == 2) ? "a+" : "w+";
    FILE *fp = (path[0] != '\0') ? fopen(path, m) : tmpfile();
    if (!fp) {
        free(path);
        __ada_exc_raise(ADA_EXC_NAME_ERROR, "NAME_ERROR", "cannot create file");
    }
    AdaTextFile *tf = (AdaTextFile *)calloc(1u, sizeof(AdaTextFile));
    if (!tf) abort();
    tf->fp = fp;
    tf->mode = mode;
    tf->owned = 1;
    tf->col = 1;
    tf->line = 1;
    tf->name = path;
    *f = tf;
}

void __ada_tio_close(void **f) {
    if (!f || !*f) return;
    AdaTextFile *tf = (AdaTextFile *)(*f);
    if (tf->owned) {
        if (tf->fp) fclose(tf->fp);
        free(tf->name);
        free(tf);
    }
    *f = NULL;
}

void __ada_tio_delete(void **f) {
    if (!f || !*f) return;
    AdaTextFile *tf = (AdaTextFile *)(*f);
    if (tf->owned) {
        if (tf->fp) fclose(tf->fp);
        if (tf->name && tf->name[0]) remove(tf->name);
        free(tf->name);
        free(tf);
    }
    *f = NULL;
}

void __ada_tio_reset(void **f, int32_t mode) {
    if (!f || !*f) return;
    AdaTextFile *tf = (AdaTextFile *)(*f);
    if (tf->fp) {
        if (mode >= 0 && mode != tf->mode && tf->name && tf->name[0]) {
            const char *m = (mode == 0) ? "r" : (mode == 2 ? "a" : "w");
            fclose(tf->fp);
            tf->fp = fopen(tf->name, m);
            tf->mode = mode;
        } else {
            rewind(tf->fp);
        }
    }
    tf->col = 1;
    tf->line = 1;
}

int32_t __ada_tio_is_open(void *f) {
    if (!f) return 0;
    AdaTextFile *tf = (AdaTextFile *)f;
    return tf->fp ? 1 : 0;
}

int32_t __ada_tio_eof(void *f) {
    AdaTextFile *tf = tio_resolve_in(f);
    if (!tf || !tf->fp) return 1;
    int c = fgetc(tf->fp);
    if (c == EOF) return 1;
    ungetc(c, tf->fp);
    return 0;
}

int32_t __ada_tio_eol(void *f) {
    AdaTextFile *tf = tio_resolve_in(f);
    if (!tf || !tf->fp) return 1;
    int c = fgetc(tf->fp);
    if (c == EOF) return 1;
    ungetc(c, tf->fp);
    return (c == '\n' || c == '\r') ? 1 : 0;
}

void __ada_tio_put_str(void *f, const AdaStr *s) {
    AdaTextFile *tf = tio_resolve_out(f);
    int64_t n = ada_str_len(s);
    if (n > 0 && tf && tf->fp) {
        fwrite(s->ptr, 1u, (size_t)n, tf->fp);
        for (int64_t i = 0; i < n; ++i) {
            if (s->ptr[i] == '\n') { tf->line++; tf->col = 1; }
            else { tf->col++; }
        }
    }
}

void __ada_tio_put_line(void *f, const AdaStr *s) {
    AdaTextFile *tf = tio_resolve_out(f);
    __ada_tio_put_str(tf, s);
    if (tf && tf->fp) {
        fputc('\n', tf->fp);
        tf->line++;
        tf->col = 1;
    }
}

void __ada_tio_put_char(void *f, int32_t ch) {
    AdaTextFile *tf = tio_resolve_out(f);
    if (tf && tf->fp) {
        fputc(ch & 0xff, tf->fp);
        if (ch == '\n') { tf->line++; tf->col = 1; }
        else { tf->col++; }
    }
}

void __ada_tio_new_line(void *f, int32_t spacing) {
    AdaTextFile *tf = tio_resolve_out(f);
    if (spacing < 1) spacing = 1;
    if (tf && tf->fp) {
        for (int32_t i = 0; i < spacing; ++i) {
            fputc('\n', tf->fp);
            tf->line++;
            tf->col = 1;
        }
    }
}

void __ada_tio_flush(void *f) {
    AdaTextFile *tf = tio_resolve_out(f);
    if (tf && tf->fp) fflush(tf->fp);
}

void __ada_tio_put_int(void *f, int64_t val, int32_t width, int32_t base) {
    AdaTextFile *tf = tio_resolve_out(f);
    if (!tf || !tf->fp) return;
    char buf[96];
    if (base <= 0 || base == 10) {
        snprintf(buf, sizeof(buf), "%lld", (long long)val);
    } else if (base == 16) {
        if (val < 0) snprintf(buf, sizeof(buf), "-16#%llX#", (unsigned long long)(-(val + 1) + 1));
        else snprintf(buf, sizeof(buf), "16#%llX#", (unsigned long long)val);
    } else {
        snprintf(buf, sizeof(buf), "%lld", (long long)val);
    }
    int32_t len = (int32_t)strlen(buf);
    for (int32_t i = len; i < width; ++i) {
        fputc(' ', tf->fp);
        tf->col++;
    }
    fwrite(buf, 1u, (size_t)len, tf->fp);
    tf->col += len;
}

void __ada_tio_put_int_str(AdaStr *to, int64_t val, int32_t base) {
    char buf[96];
    if (base <= 0 || base == 10) snprintf(buf, sizeof(buf), "%lld", (long long)val);
    else if (base == 16) snprintf(buf, sizeof(buf), "16#%llX#", (unsigned long long)val);
    else snprintf(buf, sizeof(buf), "%lld", (long long)val);
    int64_t cap = ada_str_len(to);
    int64_t n = (int64_t)strlen(buf);
    if (cap <= 0) return;
    memset(to->ptr, ' ', (size_t)cap);
    if (n > cap) n = cap;
    memcpy(to->ptr + (cap - n), buf, (size_t)n);
}

void __ada_tio_put_flt(void *f, double val, int32_t fore, int32_t aft, int32_t exp) {
    AdaTextFile *tf = tio_resolve_out(f);
    if (!tf || !tf->fp) return;
    if (aft < 0) aft = 6;
    char buf[128];
    if (exp == 0) {
        snprintf(buf, sizeof(buf), "%.*f", (int)aft, val);
    } else {
        snprintf(buf, sizeof(buf), "%.*E", (int)aft, val);
    }
    int32_t len = (int32_t)strlen(buf);
    (void)fore;
    fwrite(buf, 1u, (size_t)len, tf->fp);
    tf->col += len;
}

void __ada_tio_put_flt_str(AdaStr *to, double val, int32_t aft, int32_t exp) {
    if (aft < 0) aft = 6;
    char buf[128];
    if (exp == 0) {
        snprintf(buf, sizeof(buf), "%.*f", (int)aft, val);
    } else {
        snprintf(buf, sizeof(buf), "%.*E", (int)aft, val);
    }
    int64_t cap = ada_str_len(to);
    int64_t n = (int64_t)strlen(buf);
    if (cap <= 0) return;
    memset(to->ptr, ' ', (size_t)cap);
    if (n > cap) n = cap;
    memcpy(to->ptr + (cap - n), buf, (size_t)n);
}

int32_t __ada_tio_get_char(void *f) {
    AdaTextFile *tf = tio_resolve_in(f);
    if (!tf || !tf->fp) __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "file not open");
    int c;
    do {
        c = fgetc(tf->fp);
        if (c == EOF) __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "end of file");
    } while (c == '\r' || c == '\n');
    tf->col++;
    return (int32_t)(c & 0xff);
}

void __ada_tio_get_line(void *f, AdaStr *buf, int32_t *last) {
    AdaTextFile *tf = tio_resolve_in(f);
    if (!tf || !tf->fp) __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "file not open");
    int64_t cap = ada_str_len(buf);
    int64_t count = 0;
    int saw_any = 0;
    while (count < cap) {
        int c = fgetc(tf->fp);
        if (c == EOF) {
            if (!saw_any) {
                __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "end of file");
            }
            break;
        }
        saw_any = 1;
        if (c == '\n') {
            tf->line++;
            tf->col = 1;
            break;
        }
        if (c == '\r') {
            int next = fgetc(tf->fp);
            if (next != '\n' && next != EOF) ungetc(next, tf->fp);
            tf->line++;
            tf->col = 1;
            break;
        }
        buf->ptr[count++] = (char)c;
        tf->col++;
    }
    *last = (int32_t)(buf->first + count - 1);
}

void __ada_tio_get_line_ret(void *f, AdaStr *out) {
    AdaTextFile *tf = tio_resolve_in(f);
    if (!tf || !tf->fp) __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "file not open");
    size_t cap = 256u;
    size_t len = 0u;
    char *buf = (char *)malloc(cap);
    if (!buf) abort();
    int saw_any = 0;
    for (;;) {
        int c = fgetc(tf->fp);
        if (c == EOF) {
            if (!saw_any) {
                free(buf);
                __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "end of file");
            }
            break;
        }
        saw_any = 1;
        if (c == '\n') { tf->line++; tf->col = 1; break; }
        if (c == '\r') {
            int next = fgetc(tf->fp);
            if (next != '\n' && next != EOF) ungetc(next, tf->fp);
            tf->line++; tf->col = 1; break;
        }
        if (len + 2u >= cap) {
            cap *= 2u;
            buf = (char *)realloc(buf, cap);
            if (!buf) abort();
        }
        buf[len++] = (char)c;
        tf->col++;
    }
    buf[len] = '\0';
    out->ptr = buf;
    out->first = 1;
    out->last = (int64_t)len;
}

void __ada_tio_skip_line(void *f, int32_t spacing) {
    AdaTextFile *tf = tio_resolve_in(f);
    if (!tf || !tf->fp) return;
    if (spacing < 1) spacing = 1;
    for (int32_t s = 0; s < spacing; ++s) {
        int c;
        while ((c = fgetc(tf->fp)) != EOF && c != '\n') {}
        tf->line++;
        tf->col = 1;
    }
}

int64_t __ada_tio_get_int(void *f) {
    AdaTextFile *tf = tio_resolve_in(f);
    if (!tf || !tf->fp) __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "file not open");
    long long v = 0;
    if (fscanf(tf->fp, "%lld", &v) != 1) {
        __ada_exc_raise(ADA_EXC_DATA_ERROR, "DATA_ERROR", "invalid integer");
    }
    return (int64_t)v;
}

int64_t __ada_tio_col(void *f) {
    AdaTextFile *tf = tio_resolve_out(f);
    return tf ? tf->col : 1;
}

int64_t __ada_tio_line(void *f) {
    AdaTextFile *tf = tio_resolve_out(f);
    return tf ? tf->line : 1;
}

/* =========================================================================
 * Direct_IO / Sequential_IO (used by DIANA PAGEIO/PAGEMAN and Ada tests)
 * ========================================================================= */

typedef struct {
    FILE   *fp;
    int32_t mode;   /* 0=In, 1=Inout, 2=Out */
    char   *name;
} AdaBinFile;

void    __ada_dio_open(void **f, int32_t mode, const AdaStr *name);
void    __ada_dio_create(void **f, int32_t mode, const AdaStr *name);
void    __ada_dio_close(void **f);
void    __ada_dio_delete(void **f);
int32_t __ada_dio_is_open(void *f);
void    __ada_dio_read(void *f, void *buf, int64_t elem_size, int64_t idx1);
void    __ada_dio_write(void *f, const void *buf, int64_t elem_size, int64_t idx1);
int64_t __ada_dio_size(void *f, int64_t elem_size);
int32_t __ada_dio_eof(void *f);
void    __ada_dio_set_index(void *f, int64_t elem_size, int64_t idx1);
void    __ada_dio_reset(void **f, int32_t mode);
void    __ada_sio_read(void *f, AdaStr *buf, int64_t *last);
void    __ada_sio_write(void *f, const AdaStr *buf);

void __ada_dio_open(void **f, int32_t mode, const AdaStr *name) {
    char *path = ada_str_to_cstr(name);
    const char *m = (mode == 0) ? "rb" : (mode == 1 ? "r+b" : "wb");
    FILE *fp = fopen(path, m);
    if (!fp) {
        free(path);
        __ada_exc_raise(ADA_EXC_NAME_ERROR, "NAME_ERROR", "cannot open binary file");
    }
    AdaBinFile *bf = (AdaBinFile *)calloc(1u, sizeof(AdaBinFile));
    if (!bf) abort();
    bf->fp = fp;
    bf->mode = mode;
    bf->name = path;
    *f = bf;
}

void __ada_dio_create(void **f, int32_t mode, const AdaStr *name) {
    char *path = ada_str_to_cstr(name);
    FILE *fp = (path[0] != '\0') ? fopen(path, "w+b") : tmpfile();
    if (!fp) {
        free(path);
        __ada_exc_raise(ADA_EXC_NAME_ERROR, "NAME_ERROR", "cannot create binary file");
    }
    AdaBinFile *bf = (AdaBinFile *)calloc(1u, sizeof(AdaBinFile));
    if (!bf) abort();
    bf->fp = fp;
    bf->mode = mode;
    bf->name = path;
    *f = bf;
}

void __ada_dio_close(void **f) {
    if (!f || !*f) return;
    AdaBinFile *bf = (AdaBinFile *)(*f);
    if (bf->fp) fclose(bf->fp);
    free(bf->name);
    free(bf);
    *f = NULL;
}

void __ada_dio_delete(void **f) {
    if (!f || !*f) return;
    AdaBinFile *bf = (AdaBinFile *)(*f);
    if (bf->fp) fclose(bf->fp);
    if (bf->name && bf->name[0]) remove(bf->name);
    free(bf->name);
    free(bf);
    *f = NULL;
}

int32_t __ada_dio_is_open(void *f) {
    if (!f) return 0;
    return ((AdaBinFile *)f)->fp ? 1 : 0;
}

void __ada_dio_read(void *f, void *buf, int64_t elem_size, int64_t idx1) {
    if (!f || !((AdaBinFile *)f)->fp) {
        __ada_exc_raise(ADA_EXC_STATUS_ERROR, "STATUS_ERROR", "binary file not open");
    }
    FILE *fp = ((AdaBinFile *)f)->fp;
    if (idx1 > 0) {
        if (fseek(fp, (long)((idx1 - 1) * elem_size), SEEK_SET) != 0) {
            __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "seek failed");
        }
    }
    size_t got = fread(buf, 1u, (size_t)elem_size, fp);
    if (got < (size_t)elem_size) {
        __ada_exc_raise(ADA_EXC_END_ERROR, "END_ERROR", "short read");
    }
}

void __ada_dio_write(void *f, const void *buf, int64_t elem_size, int64_t idx1) {
    if (!f || !((AdaBinFile *)f)->fp) {
        __ada_exc_raise(ADA_EXC_STATUS_ERROR, "STATUS_ERROR", "binary file not open");
    }
    FILE *fp = ((AdaBinFile *)f)->fp;
    if (idx1 > 0) {
        fseek(fp, (long)((idx1 - 1) * elem_size), SEEK_SET);
    }
    if (fwrite(buf, 1u, (size_t)elem_size, fp) != (size_t)elem_size) {
        __ada_exc_raise(ADA_EXC_DEVICE_ERROR, "DEVICE_ERROR", "write failed");
    }
}

int64_t __ada_dio_size(void *f, int64_t elem_size) {
    if (!f || !((AdaBinFile *)f)->fp || elem_size <= 0) return 0;
    FILE *fp = ((AdaBinFile *)f)->fp;
    long cur = ftell(fp);
    fseek(fp, 0L, SEEK_END);
    long end = ftell(fp);
    fseek(fp, cur, SEEK_SET);
    return (int64_t)end / elem_size;
}

int32_t __ada_dio_eof(void *f) {
    if (!f || !((AdaBinFile *)f)->fp) return 1;
    FILE *fp = ((AdaBinFile *)f)->fp;
    int c = fgetc(fp);
    if (c == EOF) return 1;
    ungetc(c, fp);
    return 0;
}

void __ada_dio_set_index(void *f, int64_t elem_size, int64_t idx1) {
    if (!f || !((AdaBinFile *)f)->fp || idx1 < 1) return;
    fseek(((AdaBinFile *)f)->fp, (long)((idx1 - 1) * elem_size), SEEK_SET);
}

void __ada_dio_reset(void **f, int32_t mode) {
    if (!f || !*f) return;
    AdaBinFile *bf = (AdaBinFile *)(*f);
    if (bf->fp) rewind(bf->fp);
    if (mode >= 0) bf->mode = mode;
}

void __ada_sio_read(void *f, AdaStr *buf, int64_t *last) {
    if (!f || !((AdaBinFile *)f)->fp) {
        __ada_exc_raise(ADA_EXC_STATUS_ERROR, "STATUS_ERROR", "stream file not open");
    }
    int64_t cap = ada_str_len(buf);
    if (cap <= 0) { *last = buf->first - 1; return; }
    size_t got = fread(buf->ptr, 1u, (size_t)cap, ((AdaBinFile *)f)->fp);
    *last = buf->first + (int64_t)got - 1;
}

void __ada_sio_write(void *f, const AdaStr *buf) {
    if (!f || !((AdaBinFile *)f)->fp) {
        __ada_exc_raise(ADA_EXC_STATUS_ERROR, "STATUS_ERROR", "stream file not open");
    }
    int64_t n = ada_str_len(buf);
    if (n > 0) (void)fwrite(buf->ptr, 1u, (size_t)n, ((AdaBinFile *)f)->fp);
}

/* =========================================================================
 * Ada.Strings.Unbounded, Fixed, Characters.Handling, Directories, Calendar
 * ========================================================================= */

typedef struct {
    char   *data;
    int64_t len;
    int64_t cap;
} AdaUStr;

static AdaUStr *ustr_alloc(int64_t cap) {
    AdaUStr *u = (AdaUStr *)malloc(sizeof(AdaUStr));
    if (!u) abort();
    if (cap < 16) cap = 16;
    u->data = (char *)malloc((size_t)cap + 1u);
    if (!u->data) abort();
    u->data[0] = '\0';
    u->len = 0;
    u->cap = cap;
    return u;
}

void   *__ada_ustr_from_str(const AdaStr *s);
void    __ada_ustr_to_str(AdaStr *out, void *up);
int32_t __ada_ustr_len(void *up);
void    __ada_ustr_append_str(void **up, const AdaStr *s);
void    __ada_ustr_append_ch(void **up, int32_t ch);
void    __ada_ustr_append_u(void **up, void *other);
void   *__ada_ustr_concat_uu(void *a, void *b);
void   *__ada_ustr_concat_us(void *a, const AdaStr *b);
void   *__ada_ustr_concat_su(const AdaStr *a, void *b);
void   *__ada_ustr_concat_uc(void *a, int32_t ch);
void   *__ada_ustr_concat_cu(int32_t ch, void *b);
int32_t __ada_ustr_eq_uu(void *a, void *b);
int32_t __ada_ustr_eq_us(void *a, const AdaStr *b);
int32_t __ada_ustr_cmp_uu(void *a, void *b);
int32_t __ada_ustr_elem(void *up, int32_t idx);
void    __ada_ustr_slice(AdaStr *out, void *up, int32_t lo, int32_t hi);
uint32_t __ada_str_hash(const AdaStr *s);
uint32_t __ada_ustr_hash(void *up);
void    __ada_str_to_lower(AdaStr *out, const AdaStr *s);
void    __ada_str_to_upper(AdaStr *out, const AdaStr *s);
int32_t __ada_str_index(const AdaStr *src, const AdaStr *pat, int32_t from, int32_t backward);
void    __ada_str_trim(AdaStr *out, const AdaStr *s, int32_t side);
int32_t __ada_dir_exists(const AdaStr *path);
void    __ada_dir_create_path(const AdaStr *path);
double  __ada_clock_sec(void);

void *__ada_ustr_from_str(const AdaStr *s) {
    int64_t n = ada_str_len(s);
    if (n == 0) return NULL;
    AdaUStr *u = ustr_alloc(n);
    memcpy(u->data, s->ptr, (size_t)n);
    u->data[n] = '\0';
    u->len = n;
    return u;
}

void __ada_ustr_to_str(AdaStr *out, void *up) {
    AdaUStr *u = (AdaUStr *)up;
    if (!u || u->len <= 0) {
        ada_str_set_copy(out, "", 0);
        return;
    }
    ada_str_set_copy(out, u->data, u->len);
}

int32_t __ada_ustr_len(void *up) {
    AdaUStr *u = (AdaUStr *)up;
    return u ? (int32_t)u->len : 0;
}

static void ustr_append_bytes(void **up, const char *p, int64_t n) {
    if (n <= 0) return;
    AdaUStr *u = (AdaUStr *)(*up);
    if (!u) {
        u = ustr_alloc(n);
        *up = u;
    } else if (u->len + n > u->cap) {
        int64_t ncap = u->cap * 2;
        if (ncap < u->len + n) ncap = u->len + n;
        char *nd = (char *)malloc((size_t)ncap + 1u);
        if (!nd) abort();
        if (u->len > 0) memcpy(nd, u->data, (size_t)u->len);
        /* Copy-on-grow so value-copied Ada Unbounded_Strings don't alias */
        AdaUStr *nu = (AdaUStr *)malloc(sizeof(AdaUStr));
        if (!nu) abort();
        nu->data = nd;
        nu->len = u->len;
        nu->cap = ncap;
        u = nu;
        *up = u;
    } else {
        /* Copy-on-write to guarantee Ada value semantics for Unbounded_String! */
        AdaUStr *nu = ustr_alloc(u->len + n);
        if (u->len > 0) memcpy(nu->data, u->data, (size_t)u->len);
        nu->len = u->len;
        u = nu;
        *up = u;
    }
    memcpy(u->data + u->len, p, (size_t)n);
    u->len += n;
    u->data[u->len] = '\0';
}

void __ada_ustr_append_str(void **up, const AdaStr *s) {
    ustr_append_bytes(up, s->ptr, ada_str_len(s));
}

void __ada_ustr_append_ch(void **up, int32_t ch) {
    char c = (char)(ch & 0xff);
    ustr_append_bytes(up, &c, 1);
}

void __ada_ustr_append_u(void **up, void *other) {
    AdaUStr *o = (AdaUStr *)other;
    if (o && o->len > 0) ustr_append_bytes(up, o->data, o->len);
}

void *__ada_ustr_concat_uu(void *a, void *b) {
    AdaUStr *ua = (AdaUStr *)a;
    AdaUStr *ub = (AdaUStr *)b;
    int64_t la = ua ? ua->len : 0;
    int64_t lb = ub ? ub->len : 0;
    if (la + lb == 0) return NULL;
    AdaUStr *r = ustr_alloc(la + lb);
    if (la > 0) memcpy(r->data, ua->data, (size_t)la);
    if (lb > 0) memcpy(r->data + la, ub->data, (size_t)lb);
    r->len = la + lb;
    r->data[r->len] = '\0';
    return r;
}

void *__ada_ustr_concat_us(void *a, const AdaStr *b) {
    AdaUStr *ua = (AdaUStr *)a;
    int64_t la = ua ? ua->len : 0;
    int64_t lb = ada_str_len(b);
    if (la + lb == 0) return NULL;
    AdaUStr *r = ustr_alloc(la + lb);
    if (la > 0) memcpy(r->data, ua->data, (size_t)la);
    if (lb > 0) memcpy(r->data + la, b->ptr, (size_t)lb);
    r->len = la + lb;
    r->data[r->len] = '\0';
    return r;
}

void *__ada_ustr_concat_su(const AdaStr *a, void *b) {
    int64_t la = ada_str_len(a);
    AdaUStr *ub = (AdaUStr *)b;
    int64_t lb = ub ? ub->len : 0;
    if (la + lb == 0) return NULL;
    AdaUStr *r = ustr_alloc(la + lb);
    if (la > 0) memcpy(r->data, a->ptr, (size_t)la);
    if (lb > 0) memcpy(r->data + la, ub->data, (size_t)lb);
    r->len = la + lb;
    r->data[r->len] = '\0';
    return r;
}

void *__ada_ustr_concat_uc(void *a, int32_t ch) {
    char c = (char)(ch & 0xff);
    AdaStr s = { &c, 1, 1 };
    return __ada_ustr_concat_us(a, &s);
}

void *__ada_ustr_concat_cu(int32_t ch, void *b) {
    char c = (char)(ch & 0xff);
    AdaStr s = { &c, 1, 1 };
    return __ada_ustr_concat_su(&s, b);
}

int32_t __ada_ustr_eq_uu(void *a, void *b) {
    AdaUStr *ua = (AdaUStr *)a;
    AdaUStr *ub = (AdaUStr *)b;
    int64_t la = ua ? ua->len : 0;
    int64_t lb = ub ? ub->len : 0;
    if (la != lb) return 0;
    if (la == 0) return 1;
    return memcmp(ua->data, ub->data, (size_t)la) == 0 ? 1 : 0;
}

int32_t __ada_ustr_eq_us(void *a, const AdaStr *b) {
    AdaUStr *ua = (AdaUStr *)a;
    int64_t la = ua ? ua->len : 0;
    int64_t lb = ada_str_len(b);
    if (la != lb) return 0;
    if (la == 0) return 1;
    return memcmp(ua->data, b->ptr, (size_t)la) == 0 ? 1 : 0;
}

int32_t __ada_ustr_cmp_uu(void *a, void *b) {
    AdaUStr *ua = (AdaUStr *)a;
    AdaUStr *ub = (AdaUStr *)b;
    int64_t la = ua ? ua->len : 0;
    int64_t lb = ub ? ub->len : 0;
    int64_t mn = (la < lb) ? la : lb;
    if (mn > 0) {
        int c = memcmp(ua->data, ub->data, (size_t)mn);
        if (c != 0) return (c < 0) ? -1 : 1;
    }
    return (la < lb) ? -1 : ((la > lb) ? 1 : 0);
}

int32_t __ada_ustr_elem(void *up, int32_t idx) {
    AdaUStr *u = (AdaUStr *)up;
    if (!u || idx < 1 || idx > u->len) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "unbounded_string index");
    }
    return (int32_t)(unsigned char)u->data[idx - 1];
}

void __ada_ustr_slice(AdaStr *out, void *up, int32_t lo, int32_t hi) {
    AdaUStr *u = (AdaUStr *)up;
    if (hi < lo) { ada_str_set_copy(out, "", 0); return; }
    if (!u || lo < 1 || hi > u->len) {
        __ada_exc_raise(ADA_EXC_CONSTRAINT_ERROR, "CONSTRAINT_ERROR", "unbounded_string slice");
    }
    ada_str_set_copy(out, u->data + (lo - 1), (int64_t)(hi - lo + 1));
}

uint32_t __ada_str_hash(const AdaStr *s) {
    int64_t n = ada_str_len(s);
    uint32_t h = 2166136261u;
    for (int64_t i = 0; i < n; ++i) {
        h ^= (uint32_t)(unsigned char)s->ptr[i];
        h *= 16777619u;
    }
    return h;
}

uint32_t __ada_ustr_hash(void *up) {
    AdaUStr *u = (AdaUStr *)up;
    AdaStr s = { u ? u->data : NULL, 1, u ? u->len : 0 };
    return __ada_str_hash(&s);
}

void __ada_str_to_lower(AdaStr *out, const AdaStr *s) {
    int64_t n = ada_str_len(s);
    ada_str_set_copy(out, s->ptr, n);
    for (int64_t i = 0; i < n; ++i) {
        out->ptr[i] = (char)tolower((unsigned char)out->ptr[i]);
    }
}

void __ada_str_to_upper(AdaStr *out, const AdaStr *s) {
    int64_t n = ada_str_len(s);
    ada_str_set_copy(out, s->ptr, n);
    for (int64_t i = 0; i < n; ++i) {
        out->ptr[i] = (char)toupper((unsigned char)out->ptr[i]);
    }
}

int32_t __ada_str_index(const AdaStr *src, const AdaStr *pat, int32_t from, int32_t backward) {
    int64_t sl = ada_str_len(src);
    int64_t pl = ada_str_len(pat);
    if (pl == 0 || pl > sl) return 0;
    if (backward) {
        int64_t start = (from <= 0) ? (sl - pl) : ((int64_t)from - src->first);
        if (start > sl - pl) start = sl - pl;
        for (int64_t i = start; i >= 0; --i) {
            if (memcmp(src->ptr + i, pat->ptr, (size_t)pl) == 0) {
                return (int32_t)(src->first + i);
            }
        }
    } else {
        int64_t start = (from <= 0) ? 0 : ((int64_t)from - src->first);
        if (start < 0) start = 0;
        for (int64_t i = start; i <= sl - pl; ++i) {
            if (memcmp(src->ptr + i, pat->ptr, (size_t)pl) == 0) {
                return (int32_t)(src->first + i);
            }
        }
    }
    return 0;
}

void __ada_str_trim(AdaStr *out, const AdaStr *s, int32_t side) {
    int64_t n = ada_str_len(s);
    int64_t lo = 0;
    int64_t hi = n;
    if (side == 0 || side == 2) {
        while (lo < hi && s->ptr[lo] == ' ') lo++;
    }
    if (side == 1 || side == 2) {
        while (hi > lo && s->ptr[hi - 1] == ' ') hi--;
    }
    ada_str_set_copy(out, s->ptr + lo, hi - lo);
}

int32_t __ada_dir_exists(const AdaStr *path) {
    char *p = ada_str_to_cstr(path);
    struct stat st;
    int ok = (stat(p, &st) == 0) ? 1 : 0;
    free(p);
    return ok;
}

void __ada_dir_create_path(const AdaStr *path) {
    char *p = ada_str_to_cstr(path);
    for (char *q = p + 1; *q; ++q) {
        if (*q == '/') {
            *q = '\0';
            (void)mkdir(p, 0755);
            *q = '/';
        }
    }
    if (p[0]) (void)mkdir(p, 0755);
    free(p);
}

double __ada_clock_sec(void) {
    return (double)time(NULL);
}
