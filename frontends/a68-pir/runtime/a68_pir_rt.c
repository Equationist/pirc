/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Strict C99 OS-agnostic runtime library for a68-pir (Algol 68RS -> PIR v1.0.0).
 * Zero POSIX or OS-specific headers: all memory, process, and I/O operations
 * route through the PIR Platform Abstraction Layer (runtime/pir_os.h) and
 * PAL-backed buffered I/O (runtime/pir_rt_bufio.h).
 * Provides:
 *   1. General Algol 68 runtime (allocation, strings, vectors, rows, transput,
 *      whole/fixed/float, math, complex ops, runtime checks).
 *   2. Frontend host runtime (__a68f_*) for self-hosted a68_front + rscompiler.a68
 *      (CLI, staredit line reader, DRA message & lookup tables, .a68ir writer,
 *      .a68m DECS module spec reader/writer).
 *   3. Pure-PML Stage-1 bootstrap helpers (__a68_boot_*).
 */

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>   /* snprintf/vsnprintf formatting only (zero FILE* I/O) */
#include <stdlib.h>  /* strtod/strtof/strtoll/strtoull only */
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

/* ========================================================================= */
/* Common Algol 68 Descriptor Types                                          */
/* ========================================================================= */

#if UINTPTR_MAX <= 0xffffffffu
typedef int32_t  A68Int;
typedef uint32_t A68UInt;
#define PRIdA68  PRId32
#define PRIxA68  PRIx32
#else
typedef int64_t  A68Int;
typedef uint64_t A68UInt;
#define PRIdA68  PRId64
#define PRIxA68  PRIx64
#endif

typedef struct A68Vec {
    uint8_t *ptr;
    A68Int len;
} A68Vec;

typedef struct A68Compl {
    double re;
    double im;
} A68Compl;

/* ========================================================================= */
/* Forward Prototypes (strict -Wmissing-prototypes)                          */
/* ========================================================================= */

void __a68_rt_init_args(int32_t argc, char **argv);
void __a68_init(int32_t argc, char **argv);
void __a68_fini(void);
void __a68_newline(void);
void *__a68_alloc(A68Int size);
void *__a68_alloc_zero(A68Int size);
void __a68_trap_bounds(A68Int idx, A68Int lo, A68Int hi);
void __a68_trap_nil(void);
void __a68_trap_div0(void);
void __a68_trap_divzero(void);
void __a68_trap_union(void);
void __a68_trap_case(A68Int val);
void *__a68_memmove(void *dst, const void *src, A68Int n);
double __a68_hypot(double x, double y);
double __a68_atan2(double y, double x);

A68Vec __a68_boot_hex(const char **parts, int64_t n);
void *__a68_boot_box(const void *src, int64_t sz);
void *__a68_boot_alloc_zero(int64_t sz);
A68Vec __a68_boot_cstr_to_vec(const char *s);
void __a68_boot_cstr_to_id(uint8_t *dst, const char *s);

int64_t __a68f_init(void);
int8_t __a68f_readline(A68Vec line, int64_t *size);
void __a68f_fault(A68Vec msg, int64_t severity);
A68Vec __a68f_message(int64_t n);
int64_t __a68f_lookup(A68Vec word, int8_t bold);
void __a68f_rec(int64_t tag, int64_t ll);
void __a68f_i(int64_t v);
void __a68f_s(A68Vec s);
void __a68f_id(const uint8_t *id);
void __a68f_endrec(void);
int64_t __a68f_mod_details(const uint8_t *name, int64_t mtype, int8_t specs,
                           int64_t *out_type, int64_t *out_ym,
                           uint8_t *ln, uint8_t *lf, int64_t *llvl,
                           uint8_t *gn, uint8_t *gf, int64_t *glvl);
A68Vec __a68f_give_spec(const uint8_t *modname, const uint8_t *fname, int64_t ym,
                        int64_t *out_no, int64_t *out_nl, int64_t *out_ng);
void __a68f_save_spec(const uint8_t *modname, int64_t no, int64_t nl, int64_t ng, A68Vec ka);
void __a68f_finish(int64_t rc);
A68Vec __a68f_target_triple(void);
A68Vec __a68f_source_name(void);
int8_t __a68f_check_bounds(void);
int64_t __a68f_ptr_size(void);
int64_t __a68f_ptr_align(void);
int64_t __a68f_i64_align(void);
int64_t __a68f_parse_f64_bits(A68Vec s);
int64_t __a68f_parse_f32_bits(A68Vec s);
int64_t __a68f_buf_new(void);
void __a68f_buf_free(int64_t bid);
void __a68f_buf_puts(int64_t bid, A68Vec s);
void __a68f_buf_putc(int64_t bid, uint8_t ch);
void __a68f_buf_puti(int64_t bid, int64_t v);
void __a68f_buf_puthex64(int64_t bid, int64_t v);
void __a68f_buf_puthex32(int64_t bid, int64_t v);
void __a68f_buf_put_id(int64_t bid, const uint8_t *id);
void __a68f_buf_put_san(int64_t bid, A68Vec s);
void __a68f_buf_put_esc(int64_t bid, A68Vec s);
void __a68f_buf_append(int64_t dst, int64_t src);
int64_t __a68f_buf_len(int64_t bid);
int8_t __a68f_buf_eq(int64_t a, int64_t b);
void __a68f_buf_flush(int64_t bid);
void __a68f_err(A68Vec msg);

A68Vec __a68_str_pack(const uint8_t *data, A68Int len, A68Int byte_stride);
A68Vec __a68_str_concat(A68Vec a, A68Vec b);
A68Vec __a68_str_concat_cc(uint8_t a, uint8_t b);
A68Vec __a68_str_concat_cs(uint8_t a, A68Vec b);
A68Vec __a68_str_concat_sc(A68Vec a, uint8_t b);
A68Int __a68_str_cmp(A68Vec a, A68Vec b);
A68Vec __a68_str_mult(A68Int n, A68Vec s);
A68Vec __a68_char_mult(A68Int n, uint8_t c);
A68Vec __a68_whole(A68Int v, A68Int width);
A68Vec __a68_fixed(double v, A68Int width, A68Int after);
A68Vec __a68_float(double v, A68Int width, A68Int after, A68Int expw);

void __a68_print_int(A68Int v);
void __a68_print_real(double v);
void __a68_print_bool(int8_t v);
void __a68_print_char(uint8_t c);
void __a68_print_str(A68Vec s);
void __a68_print_bits(A68UInt b);
void __a68_print_compl(double re, double im);
void __a68_print_newline(void);
void __a68_print_space(void);

A68Int __a68_read_int(void);
double __a68_read_real(void);
uint8_t __a68_read_char(void);
int8_t __a68_read_bool(void);
A68Vec __a68_read_line(void);

A68Int __a68_ipow(A68Int base, A68Int exp);
double __a68_rpow(double base, double exp);
double __a68_ripow(double base, A68Int exp);
A68Int __a68_entier(double x);
A68Int __a68_round(double x);
double __a68_sin(double x);
double __a68_cos(double x);
double __a68_tan(double x);
double __a68_arcsin(double x);
double __a68_arccos(double x);
double __a68_arctan(double x);
double __a68_exp(double x);
double __a68_ln(double x);
double __a68_sqrt(double x);
double __a68_random(void);
double __a68_compl_abs(double re, double im);
double __a68_compl_arg(double re, double im);

/* ========================================================================= */
/* PAL Standard Streams, Formatting, Error & Path Helpers                    */
/* ========================================================================= */

static PirBufFile g_bf_stdin;
static PirBufFile g_bf_stdout;
static PirBufFile g_bf_stderr;
static bool g_bf_std_inited = false;

static void a68_atexit_flush(void) {
    if (g_bf_std_inited) {
        (void)pir_bf_flush(&g_bf_stdout);
        (void)pir_bf_flush(&g_bf_stderr);
    }
}

static void a68_std_init(void) {
    if (!g_bf_std_inited) {
        pir_bf_init_fd(&g_bf_stdin, PIR_FD_STDIN, 0);
        pir_bf_init_fd(&g_bf_stdout, PIR_FD_STDOUT, 0);
        pir_bf_init_fd(&g_bf_stderr, PIR_FD_STDERR, 0);
        g_bf_std_inited = true;
        (void)__pir_os_atexit(a68_atexit_flush);
    }
}

static void a68_exit(int32_t code) {
    a68_atexit_flush();
    __pir_os_exit(code);
}

static const char *a68_pal_errstr(int32_t rc) {
    switch (rc) {
        case PIR_OK:           return "ok";
        case PIR_ERR_NOENT:    return "no such file or directory";
        case PIR_ERR_EXIST:    return "file exists";
        case PIR_ERR_ACCES:    return "permission denied";
        case PIR_ERR_ISDIR:    return "is a directory";
        case PIR_ERR_TIMEDOUT: return "timed out";
        case PIR_ERR_NOMEM:    return "out of memory";
        case PIR_ERR_INVAL:    return "invalid argument";
        case PIR_ERR_INTR:     return "interrupted";
        case PIR_ERR_RANGE:    return "result out of range";
        default:               return "I/O error";
    }
}

static void a68_bf_vprintf(PirBufFile *bf, const char *fmt, va_list ap) {
    char stack_buf[512];
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    if (n <= 0) {
        va_end(ap2);
        return;
    }
    if ((size_t)n < sizeof(stack_buf)) {
        va_end(ap2);
        (void)pir_bf_write(bf, stack_buf, (int64_t)n);
        return;
    }
    char *heap_buf = (char *)__pir_os_alloc((int64_t)n + 1);
    if (heap_buf) {
        int n2 = vsnprintf(heap_buf, (size_t)n + 1u, fmt, ap2);
        if (n2 > 0) (void)pir_bf_write(bf, heap_buf, (int64_t)n2);
        __pir_os_free(heap_buf);
    }
    va_end(ap2);
}

static void a68_bf_printf(PirBufFile *bf, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    a68_bf_vprintf(bf, fmt, ap);
    va_end(ap);
}

static void a68_err_printf(const char *fmt, ...) {
    a68_std_init();
    va_list ap;
    va_start(ap, fmt);
    a68_bf_vprintf(&g_bf_stderr, fmt, ap);
    va_end(ap);
    (void)pir_bf_flush(&g_bf_stderr);
}

static void a68_out_printf(const char *fmt, ...) {
    a68_std_init();
    va_list ap;
    va_start(ap, fmt);
    a68_bf_vprintf(&g_bf_stdout, fmt, ap);
    va_end(ap);
}

static bool a68_is_path_sep(char c) {
    return c == '/' || c == '\\';
}

static bool a68_has_path_sep(const char *s) {
    for (; s && *s; s++) {
        if (a68_is_path_sep(*s)) return true;
    }
    return false;
}

static void a68_join_path(char *out, size_t cap, const char *dir, const char *leaf) {
    if (!dir || !dir[0]) {
        (void)snprintf(out, cap, "%s", leaf ? leaf : "");
        return;
    }
    size_t dlen = strlen(dir);
    if (a68_is_path_sep(dir[dlen - 1u])) {
        (void)snprintf(out, cap, "%s%s", dir, leaf ? leaf : "");
    } else {
        char sep = (strchr(dir, '\\') != NULL && strchr(dir, '/') == NULL) ? '\\' : '/';
        (void)snprintf(out, cap, "%s%c%s", dir, sep, leaf ? leaf : "");
    }
}

static void a68_join_mod_path(char *out, size_t cap, const char *dir, const char *modname) {
    char leaf[64];
    (void)snprintf(leaf, sizeof(leaf), "%s.a68m", modname);
    a68_join_path(out, cap, dir, leaf);
}

/* ========================================================================= */
/* Global CLI Args & Memory Allocation                                       */
/* ========================================================================= */

static int32_t g_argc = 0;
static char **g_argv = NULL;

void __a68_rt_init_args(int32_t argc, char **argv) {
    a68_std_init();
    g_argc = argc;
    g_argv = argv;
}

void __a68_init(int32_t argc, char **argv) {
    __a68_rt_init_args(argc, argv);
}

void __a68_fini(void) {
    a68_std_init();
    (void)pir_bf_flush(&g_bf_stdout);
    (void)pir_bf_flush(&g_bf_stderr);
}

void __a68_newline(void) {
    __a68_print_newline();
}

void *__a68_alloc(A68Int size) {
    int64_t n = (size > 0) ? (int64_t)size : 1;
    void *p = __pir_os_alloc(n);
    if (!p) {
        a68_err_printf("a68-rt: out of memory allocating %" PRIdA68 " bytes\n", size);
        a68_exit(1);
    }
    return p;
}

void *__a68_alloc_zero(A68Int size) {
    int64_t n = (size > 0) ? (int64_t)size : 1;
    void *p = __pir_os_calloc(1, n);
    if (!p) {
        a68_err_printf("a68-rt: out of memory allocating %" PRIdA68 " bytes\n", size);
        a68_exit(1);
    }
    return p;
}

void __a68_trap_bounds(A68Int idx, A68Int lo, A68Int hi) {
    a68_err_printf("a68-rt: index %" PRIdA68 " out of bounds [%" PRIdA68 ":%" PRIdA68 "]\n",
                   idx, lo, hi);
    a68_exit(1);
}

void __a68_trap_nil(void) {
    a68_err_printf("a68-rt: nil reference dereference\n");
    a68_exit(1);
}

void __a68_trap_div0(void) {
    a68_err_printf("a68-rt: integer division by zero\n");
    a68_exit(1);
}

void __a68_trap_union(void) {
    a68_err_printf("a68-rt: union mode mismatch\n");
    a68_exit(1);
}

void __a68_trap_case(A68Int val) {
    a68_err_printf("a68-rt: case index %" PRIdA68 " out of range\n", val);
    a68_exit(1);
}

/* ========================================================================= */
/* Pure-PML Stage-1 Bootstrap Helpers                                        */
/* ========================================================================= */

A68Vec __a68_boot_hex(const char **parts, int64_t n) {
    (void)n;
    size_t cap = 4096;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)__a68_alloc((int64_t)cap);
    for (size_t i = 0; parts && parts[i] != NULL; i++) {
        const char *p = parts[i];
        /* Skip optional leading 16r" */
        if (p[0] == '1' && p[1] == '6' && p[2] == 'r' && p[3] == '"') {
            p += 4;
        }
        while (*p && *p != '"') {
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            if (!*p || *p == '"') break;
            unsigned val = 0;
            while (isxdigit((unsigned char)*p)) {
                char c = *p++;
                unsigned d = (unsigned)(isdigit((unsigned char)c)
                                            ? (c - '0')
                                            : (tolower((unsigned char)c) - 'a' + 10));
                val = (val << 4) | d;
            }
            if (len >= cap) {
                cap *= 2;
                uint8_t *nb = (uint8_t *)__pir_os_realloc(buf, (int64_t)cap);
                if (!nb) {
                    a68_err_printf("a68-rt: OOM in boot_hex\n");
                    a68_exit(1);
                }
                buf = nb;
            }
            buf[len++] = (uint8_t)(val & 0xFFu);
        }
    }
    A68Vec v;
    v.ptr = buf;
    v.len = (int64_t)len;
    return v;
}

void *__a68_boot_box(const void *src, int64_t sz) {
    void *p = __a68_alloc(sz);
    if (sz > 0 && src) memcpy(p, src, (size_t)sz);
    return p;
}

void *__a68_boot_alloc_zero(int64_t sz) {
    return __a68_alloc_zero(sz);
}

A68Vec __a68_boot_cstr_to_vec(const char *s) {
    A68Vec v;
    if (!s) {
        v.ptr = NULL;
        v.len = 0;
        return v;
    }
    size_t n = strlen(s);
    uint8_t *p = (uint8_t *)__a68_alloc((int64_t)(n + 1));
    if (n > 0) memcpy(p, s, n);
    p[n] = 0;
    v.ptr = p;
    v.len = (int64_t)n;
    return v;
}

void __a68_boot_cstr_to_id(uint8_t *dst, const char *s) {
    memset(dst, ' ', 32);
    if (!s) return;
    size_t n = strlen(s);
    if (n > 32) n = 32;
    memcpy(dst, s, n);
}

/* ========================================================================= */
/* Frontend Host Runtime (__a68f_*) for a68_front + rscompiler.a68           */
/* ========================================================================= */

#define A68F_MAX_INCDIRS 64
#define A68F_MAX_MODS    128

typedef struct A68LoadedMod {
    char name[33];
    int64_t type;
    char l_n[33], l_f[33];
    int64_t l_lvl;
    char g_n[33], g_f[33];
    int64_t g_lvl;
    int64_t spec_no, spec_nl, spec_ng;
    uint8_t *ka;
    size_t ka_len;
} A68LoadedMod;

static PirBufFile g_in_bf;
static bool g_in_open = false;
static PirBufFile g_out_bf;
static PirBufFile *g_out_fp = NULL;
static const char *g_in_path = NULL;
static const char *g_out_path = NULL;
static const char *g_out_dir = ".";
static const char *g_target_triple = NULL;
static bool g_ptr_size_cached = false;
static int64_t g_ptr_size_val = 8;
static int64_t g_ptr_align_val = 8;
static int64_t g_i64_align_val = 8;
static const char *g_incdirs[A68F_MAX_INCDIRS];
static int g_n_incdirs = 0;
static bool g_stars[256];
static bool g_check_bounds = true;
static bool g_long_long = true;
static bool g_optbool = false;
static int64_t g_line_no = 0;
static int64_t g_error_count = 0;
static A68LoadedMod g_mods[A68F_MAX_MODS];
static int g_n_mods = 0;

static void id_to_cstr(const uint8_t *id, char out[33]) {
    size_t end = 32;
    while (end > 0 && (id[end - 1] == ' ' || id[end - 1] == '\0')) end--;
    memcpy(out, id, end);
    out[end] = '\0';
}

static void cstr_to_id(const char *s, uint8_t out[32]) {
    memset(out, ' ', 32);
    if (!s) return;
    size_t n = strlen(s);
    if (n > 32) n = 32;
    memcpy(out, s, n);
}

static void write_hex_bytes(PirBufFile *bf, const uint8_t *data, size_t len) {
    static const char hex[] = "0123456789abcdef";
    (void)pir_bf_putc(bf, ' ');
    a68_bf_printf(bf, "%zu ", len);
    if (len == 0) {
        (void)pir_bf_putc(bf, '-');
        return;
    }
    for (size_t i = 0; i < len; i++) {
        (void)pir_bf_putc(bf, (int32_t)(uint8_t)hex[(data[i] >> 4) & 0xFu]);
        (void)pir_bf_putc(bf, (int32_t)(uint8_t)hex[data[i] & 0xFu]);
    }
}

static int hex_val(int32_t c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

int64_t __a68f_init(void) {
    a68_std_init();
    memset(g_stars, 0, sizeof(g_stars));
    g_n_incdirs = 0;
    g_n_mods = 0;
    g_line_no = 0;
    g_error_count = 0;
    g_in_open = false;
    g_out_fp = NULL;
    g_in_path = NULL;
    g_out_path = NULL;
    g_out_dir = ".";
    g_target_triple = NULL;
    g_ptr_size_cached = false;
    g_ptr_size_val = (int64_t)sizeof(void *);
    g_ptr_align_val = (int64_t)sizeof(void *);
    g_i64_align_val = 8;
    g_check_bounds = true;
    g_long_long = true;
    g_optbool = false;

    for (int32_t i = 1; i < g_argc; i++) {
        const char *arg = g_argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            a68_out_printf(
                "Usage: a68-pir [options] <input.a68>\n"
                "Options:\n"
                "  -o <file>             Write PIR v1.0.0 HIR to <file> (default: stdout)\n"
                "  --target=<triple>     Target triple (default: host)\n"
                "  -I <dir>              Add search directory for .a68m module specs\n"
                "  --out-dir <dir>       Output directory for emitted .a68m module specs\n"
                "  --staredit <chars>    Enable staredit selector characters\n"
                "  --no-checks           Disable runtime bounds/division checks\n"
                "  --long-long           Enable --long-long mode\n"
                "  --optbool             Enable --optbool mode\n"
                "  -h, --help            Show this help message\n");
            a68_exit(0);
        } else if (strcmp(arg, "-o") == 0) {
            if (i + 1 >= g_argc) {
                a68_err_printf("a68-pir: -o requires an argument\n");
                return 1;
            }
            g_out_path = g_argv[++i];
        } else if (strncmp(arg, "--target=", 9) == 0) {
            g_target_triple = arg + 9;
            if (!g_target_triple[0]) {
                a68_err_printf("a68-pir: --target requires a non-empty triple\n");
                return 1;
            }
        } else if (strcmp(arg, "--target") == 0) {
            if (i + 1 >= g_argc) {
                a68_err_printf("a68-pir: --target requires an argument\n");
                return 1;
            }
            g_target_triple = g_argv[++i];
        } else if (strcmp(arg, "-I") == 0) {
            if (i + 1 >= g_argc) {
                a68_err_printf("a68-pir: -I requires an argument\n");
                return 1;
            }
            if (g_n_incdirs < A68F_MAX_INCDIRS) g_incdirs[g_n_incdirs++] = g_argv[++i];
        } else if (strncmp(arg, "-I", 2) == 0 && arg[2] != '\0') {
            if (g_n_incdirs < A68F_MAX_INCDIRS) g_incdirs[g_n_incdirs++] = arg + 2;
        } else if (strcmp(arg, "--out-dir") == 0) {
            if (i + 1 >= g_argc) {
                a68_err_printf("a68-pir: --out-dir requires an argument\n");
                return 1;
            }
            g_out_dir = g_argv[++i];
        } else if (strncmp(arg, "--out-dir=", 10) == 0) {
            g_out_dir = arg + 10;
        } else if (strcmp(arg, "--staredit") == 0) {
            if (i + 1 >= g_argc) {
                a68_err_printf("a68-pir: --staredit requires an argument\n");
                return 1;
            }
            const char *st = g_argv[++i];
            for (size_t k = 0; st[k]; k++) g_stars[(unsigned char)st[k]] = true;
        } else if (strncmp(arg, "--staredit=", 11) == 0) {
            const char *st = arg + 11;
            for (size_t k = 0; st[k]; k++) g_stars[(unsigned char)st[k]] = true;
        } else if (strcmp(arg, "--no-checks") == 0) {
            g_check_bounds = false;
        } else if (strcmp(arg, "--long-long") == 0) {
            g_long_long = true;
        } else if (strcmp(arg, "--optbool") == 0) {
            g_optbool = true;
        } else if (arg[0] == '-' && arg[1] != '\0') {
            a68_err_printf("a68-pir: unknown option '%s'\n", arg);
            return 1;
        } else {
            if (g_in_path) {
                a68_err_printf("a68-pir: multiple input files are not supported\n");
                return 1;
            }
            g_in_path = arg;
        }
    }

    if (!g_in_path) {
        a68_err_printf("a68-pir: missing input .a68 file\n");
        return 1;
    }

    int32_t irc = pir_bf_open(&g_in_bf, g_in_path, PIR_O_RDONLY, 0);
    if (irc != PIR_OK) {
        a68_err_printf("a68-pir: cannot open '%s': %s\n", g_in_path, a68_pal_errstr(irc));
        return 1;
    }
    g_in_open = true;

    if (g_out_path && strcmp(g_out_path, "-") != 0) {
        int32_t orc = pir_bf_open(&g_out_bf, g_out_path,
                                  PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0644);
        if (orc != PIR_OK) {
            a68_err_printf("a68-pir: cannot create '%s': %s\n", g_out_path, a68_pal_errstr(orc));
            (void)pir_bf_close(&g_in_bf);
            g_in_open = false;
            return 1;
        }
        g_out_fp = &g_out_bf;
    } else {
        g_out_fp = &g_bf_stdout;
    }

    return 0;
}

int8_t __a68f_readline(A68Vec line, int64_t *size) {
    if (!g_in_open) {
        if (size) *size = 0;
        return 0;
    }
    int64_t max_len = line.len;
    if (max_len <= 0) {
        if (size) *size = 0;
        return 0;
    }
    int32_t c = pir_bf_getc(&g_in_bf);
    if (c < 0) {
        if (size) *size = 0;
        return 0;
    }
    int64_t n = 0;
    while (c >= 0 && c != '\n') {
        if (c != '\r') {
            if (n < max_len) {
                line.ptr[n++] = (uint8_t)c;
            }
        }
        c = pir_bf_getc(&g_in_bf);
    }
    g_line_no++;
    /* Staredit filtering (same semantics as ctrans a68toc.a68 lines 174-196) */
    if (n >= 2 && (line.ptr[0] == '*' || line.ptr[0] == '%')) {
        uint8_t second = line.ptr[1];
        if (g_stars[second] == (line.ptr[0] == '*')) {
            line.ptr[0] = ' ';
            line.ptr[1] = ' ';
        } else {
            n = 0;
        }
    }
    if (size) *size = n;
    return 1;
}

void __a68f_fault(A68Vec msg, int64_t severity) {
    a68_std_init();
    a68_bf_printf(&g_bf_stderr, "%s:%" PRId64 ": ",
                  g_in_path ? g_in_path : "<input>", g_line_no);
    if (msg.ptr && msg.len > 0) {
        (void)pir_bf_write(&g_bf_stderr, msg.ptr, msg.len);
    }
    (void)pir_bf_putc(&g_bf_stderr, '\n');
    (void)pir_bf_flush(&g_bf_stderr);
    (void)severity;
    g_error_count++;
}

/* Exact DRA RSRE message table (43..212, from ctrans/a68files/message.a68) */
A68Vec __a68f_message(int64_t n) {
    static const char *const msgs[] = {
        /* 43 */ "[",
        /* 44 */ "] ",
        /* 45 */ "STRUCT (",
        /* 46 */ "PROC ",
        /* 47 */ "",
        /* 48 */ "!",
        /* 49 */ "THEN",
        /* 50 */ "IN",
        /* 51 */ "ELSE",
        /* 52 */ "OUT",
        /* 53 */ ")",
        /* 54 */ "END",
        /* 55 */ "FI",
        /* 56 */ "ESAC",
        /* 57 */ "program",
        /* 58 */ "stdprelude",
        /* 59 */ "!anonymous",
        /* 60 */ "!generator",
        /* 61 */ "!assignment",
        /* 62 */ "!straight",
        /* 63 */ "!format",
        /* 64 */ " ",
        /* 65 */ "re",
        /* 66 */ "im",
        /* 67 */ "collateral",
        /* 68 */ "SKIP",
        /* 69 */ "NIL",
        /* 70 */ "GOTO",
        /* 71 */ "VOID",
        /* 72 */ "FLEX ",
        /* 73 */ "BOOL",
        /* 74 */ "CHAR",
        /* 75 */ "FORMAT",
        /* 76 */ "LONG BITS",
        /* 77 */ "BITS",
        /* 78 */ "SHORT BITS",
        /* 79 */ "SHORT SHORT BITS",
        /* 80 */ "LONG INT",
        /* 81 */ "INT",
        /* 82 */ "SHORT INT",
        /* 83 */ "SHORT SHORT INT",
        /* 84 */ "LONG REAL",
        /* 85 */ "REAL",
        /* 86 */ "SHORT REAL",
        /* 87 */ "SHORT SHORT REAL",
        /* 88 */ "LONG COMPL",
        /* 89 */ "COMPL",
        /* 90 */ "SHORT COMPL",
        /* 91 */ "SHORT SHORT COMPL",
        /* 92 */ "REF ",
        /* 93 */ "UNION (",
        /* 94 */ "PROC (",
        /* 95 */ "XTYPE",
        /* 96 */ "YTYPE",
        /* 97 */ "VECTOR[ ] ",
        /* 98 */ "STRAIGHT ",
        /* 99 */ ", . . ",
        /* 100 */ "",
        /* 101 */ "(101) compilation abandoned - too many errors",
        /* 102 */ "(102) character not recognised",
        /* 103 */ "(103) illegal radix",
        /* 104 */ "(104) string goes over newline",
        /* 105 */ "(105) illegal character in radix string",
        /* 106 */ "(106) illegal symbol after r",
        /* 107 */ "(107) missing strop symbol",
        /* 108 */ "(108) decs module restriction - no procedure calls",
        /* 109 */ "(109) .1 can be united to .2 in more than one way",
        /* 110 */ "(110) .1 cannot be coerced to .2",
        /* 111 */ "(111) collateral cannot be coerced to .1",
        /* 112 */ "(112) end of file inside comment or pragmat",
        /* 113 */ "(113) comment mismatch",
        /* 114 */ "(114) end of file",
        /* 115 */ "(115) .3 not recognised",
        /* 116 */ "(116) brackets mismatch",
        /* 117 */ "(117) FINISH expected here",
        /* 118 */ "(118) .3 expected here",
        /* 119 */ "(119) decs module cannot access kept object whose mode contains REF",
        /* 120 */ "(120) decs module cannot access kept object whose mode contains STRAIGHT",
        /* 121 */ "(121) .1 is not a legal mode",
        /* 122 */ "(122) object of mode STRAIGHT cannot be assigned",
        /* 123 */ "(123) HERE .4 not declared or used twice",
        /* 124 */ "(124) module .4 no longer has the same formals",
        /* 125 */ "(125) module .4 has changed type",
        /* 126 */ "(126) module .4 does not have this number of formals",
        /* 127 */ "(127) module .4 does not fit here",
        /* 128 */ "(128) .4 is not a formal of module",
        /* 129 */ "(129) .4 not accessible here",
        /* 130 */ "(130) decs module .4 in wrong context",
        /* 131 */ "(131) identifier .4 not declared",
        /* 132 */ "(132) FINISH not expected here",
        /* 133 */ "(133) compilation abandoned - too many syntax errors",
        /* 134 */ "(134) unexpected symbol in mode",
        /* 135 */ "(135) cannot have zero elements",
        /* 136 */ "(136) unexpected symbol in format",
        /* 137 */ "(137) replication not allowed here",
        /* 138 */ "(138) unexpected symbol",
        /* 139 */ "(139) bounds not needed in result mode",
        /* 140 */ "(140) BOOL, INT or UNION required here, not .1",
        /* 141 */ "(141) bounds required in generators",
        /* 142 */ "(142) proc with parameters required here, not .1",
        /* 143 */ "(143) too many parameters",
        /* 144 */ "(144) too few parameters",
        /* 145 */ "(145) illegal exponent",
        /* 146 */ "(146) more than one version of .3",
        /* 147 */ "(147) op .3 not declared for .1 and .2",
        /* 148 */ "(148) op .3 not declared for .1",
        /* 149 */ "(149) decs module restriction - library operators only",
        /* 150 */ "(150) bounds not required here",
        /* 151 */ "(151) lhs of assignment must be a reference",
        /* 152 */ "(152) selector .4 not defined for struct",
        /* 153 */ "(153) .1 cannot be selected",
        /* 154 */ "(154) .4 is not a legal modename",
        /* 155 */ "(155) .1 cannot be indexed",
        /* 156 */ "(156) wrong number of indices",
        /* 157 */ "(157) only one index needed",
        /* 158 */ "(158) straight must be indexed by a single subscript",
        /* 159 */ "(159) elements of in-parts must be units",
        /* 160 */ "(160) module .4 not found",
        /* 161 */ "(161) op .3 not declared for these modes",
        /* 162 */ "(162) .3 already used at this level",
        /* 163 */ "(163) bounds required in mode declaration",
        /* 164 */ "(164) mode defined as (ref to) itself",
        /* 165 */ "(165) mode .1 not declared",
        /* 166 */ "(166) semicolon not needed here",
        /* 167 */ "(167) priority must lie between 1 and 9",
        /* 168 */ "(168) operator .3 has more than two operands",
        /* 169 */ "(169) label not allowed after while",
        /* 170 */ "(170) operator .3 must have operands",
        /* 171 */ "(171) .1 not in .2",
        /* 172 */ "(172) identifier .4 already declared",
        /* 173 */ "(173) HEAP not allowed here",
        /* 174 */ "(174) no bounds required in identity declaration",
        /* 175 */ "(175) bounds required in variable declaration",
        /* 176 */ "(176) declaration not allowed after label",
        /* 177 */ "(177) label .4 declared twice",
        /* 178 */ "(178) label not allowed here",
        /* 179 */ "(179) FORALL not defined for .1",
        /* 180 */ "(180) declaration must be followed by semicolon",
        /* 181 */ "(181) bounds not allowed in parameter mode",
        /* 182 */ "(182) equals required here",
        /* 183 */ "(183) .3 already a mode at this level",
        /* 184 */ "(184) label .4 not declared",
        /* 185 */ "(185) needs: HERE .4",
        /* 186 */ "(186) undeclared .4 used .5 times",
        /* 187 */ "(187) selector .4 defined twice",
        /* 188 */ "(188) mixed bounds",
        /* 189 */ "(189) already kept",
        /* 190 */ "(190) objects of mode XTYPE and YTYPE cannot be assigned",
        /* 191 */ "(191) .1 cannot be flexed",
        /* 192 */ "(192) INT or UNION required after CASE",
        /* 193 */ "(193) BOOL required after IF",
        /* 194 */ "(194) decs module restriction - label .4 is in outer level",
        /* 195 */ "(195) istruct too large",
        /* 196 */ "(196) built-in operators may not be kept",
        /* 197 */ "(197) hole .4 already declared",
        /* 198 */ "(198) formal .4 used twice",
        /* 199 */ "(199) .4 is a decs module",
        /* 200 */ "(200) elements of collaterals must be units",
        /* 201 */ "(201) no opening comment symbol",
        /* 202 */ "(202) nested mode declarations not allowed",
        /* 203 */ "(203) .3 not expected here",
        /* 204 */ "(204) priority already defined at this level",
        /* 205 */ "(205) label .4 already used as identifier",
        /* 206 */ "(206) too many modes",
        /* 207 */ "(207) syntax stack overflow",
        /* 208 */ "(208) too many brackets",
        /* 209 */ "(209) mode too complicated",
        /* 210 */ "(210) too many identifiers",
        /* 211 */ "(211) too many routines",
        /* 212 */ "(212) too many library identifiers"
    };
    const char *s = "";
    int64_t idx = n - 43;
    if (idx >= 0 && idx < (int64_t)(sizeof(msgs) / sizeof(msgs[0]))) {
        s = msgs[idx];
    }
    return __a68_boot_cstr_to_vec(s);
}

/* Exact DRA keyword/symbol lookup table (from ctrans/a68files/lookup.a68) */
int64_t __a68f_lookup(A68Vec word, int8_t bold) {
    typedef struct { const char *w; int64_t v; } Pair;
    static const Pair bolds[] = {
        {"i", 217},
        {"of", 116}, {"co", 60}, {"if", 52}, {"fi", 56}, {"do", 147},
        {"in", 47}, {"or", 230}, {"to", 151}, {"od", 145}, {"is", 227},
        {"op", 167}, {"ge", 209}, {"by", 150}, {"at", 154}, {"ne", 211},
        {"up", 233}, {"le", 208}, {"eq", 210}, {"im", 251}, {"re", 250},
        {"go", 115}, {"gt", 207}, {"lt", 206}, {"pr", 65},
        {"int", 138}, {"ref", 141}, {"and", 229}, {"abs", 241}, {"nil", 121},
        {"bin", 242}, {"end", 55}, {"for", 148}, {"not", 240}, {"out", 49},
        {"loc", 157}, {"upb", 202}, {"mod", 215}, {"shr", 219}, {"odd", 246},
        {"shl", 218}, {"lwb", 203}, {"arg", 252}, {"use", 183},
        {"then", 46}, {"else", 48}, {"skip", 122}, {"proc", 144}, {"isnt", 228},
        {"case", 53}, {"true", 119}, {"esac", 57}, {"bool", 134}, {"void", 133},
        {"char", 135}, {"goto", 126}, {"elif", 43}, {"bits", 137}, {"mode", 165},
        {"from", 149}, {"real", 139}, {"repr", 243}, {"leng", 244}, {"long", 155},
        {"elem", 220}, {"exit", 123}, {"sign", 247}, {"flex", 131}, {"heap", 178},
        {"prio", 166}, {"ouse", 44}, {"over", 214}, {"conj", 253}, {"decs", 180},
        {"down", 219}, {"here", 184}, {"keep", 113}, {"biop", 192}, {"orel", 205},
        {"code", 162},
        {"while", 152}, {"false", 120}, {"begin", 51}, {"union", 142},
        {"compl", 140}, {"round", 248}, {"divab", 226}, {"short", 172},
        {"modab", 225}, {"empty", 189}, {"alien", 112}, {"andth", 204},
        {"xtype", 194}, {"ytype", 195},
        {"struct", 143}, {"plusab", 221}, {"entier", 249}, {"finish", 174},
        {"format", 136}, {"overab", 224}, {"vector", 164}, {"forall", 170},
        {"plusto", 231},
        {"minusab", 222}, {"comment", 61}, {"timesab", 223}, {"program", 179},
        {"shorten", 245}, {"compose", 181}, {"context", 182}, {"pragmat", 66},
        {"straight", 169}
    };
    static const Pair syms[] = {
        {":=", 163}, {"/=", 211}, {">=", 209}, {"<=", 208}, {"**", 216},
        {"%*", 215}, {"+*", 217},
        {"+:=", 221}, {"-:=", 222}, {":=:", 227}, {"*:=", 223}, {"/:=", 226},
        {"%:=", 224}, {"+=:", 231},
        {":/=:", 228}, {"%*:=", 225}
    };

    char tmp[64];
    int64_t n = word.len;
    if (n <= 0 || n >= (int64_t)sizeof(tmp)) return bold ? 156 : 176;
    memcpy(tmp, word.ptr, (size_t)n);
    tmp[n] = '\0';

    if (bold) {
        if (g_optbool) {
            if (strcmp(tmp, "and") == 0) return 204;
            if (strcmp(tmp, "or") == 0) return 205;
        }
        if (!g_long_long) {
            if (strcmp(tmp, "long") == 0) return 172;
            if (strcmp(tmp, "short") == 0) return 155;
            if (strcmp(tmp, "leng") == 0) return 245;
            if (strcmp(tmp, "shorten") == 0) return 244;
        }
        for (size_t i = 0; i < sizeof(bolds) / sizeof(bolds[0]); i++) {
            if (strcmp(tmp, bolds[i].w) == 0) return bolds[i].v;
        }
        return 156;
    } else {
        for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
            if (strcmp(tmp, syms[i].w) == 0) return syms[i].v;
        }
        return 176;
    }
}

void __a68f_rec(int64_t tag, int64_t ll) {
    if (!g_out_fp) return;
    a68_bf_printf(g_out_fp, "R %" PRId64 " %" PRId64, tag, ll);
}

void __a68f_i(int64_t v) {
    if (!g_out_fp) return;
    a68_bf_printf(g_out_fp, " %" PRId64, v);
}

void __a68f_s(A68Vec s) {
    if (!g_out_fp) return;
    size_t len = (s.ptr && s.len > 0) ? (size_t)s.len : 0u;
    write_hex_bytes(g_out_fp, s.ptr, len);
}

void __a68f_id(const uint8_t *id) {
    if (!g_out_fp) return;
    char buf[33];
    if (id) {
        id_to_cstr(id, buf);
    } else {
        buf[0] = '\0';
    }
    write_hex_bytes(g_out_fp, (const uint8_t *)buf, strlen(buf));
}

void __a68f_endrec(void) {
    if (!g_out_fp) return;
    (void)pir_bf_putc(g_out_fp, '\n');
}

static bool open_mod_spec(const char *modname, PirBufFile *out_bf) {
    char path[1024];
    for (int i = 0; i < g_n_incdirs; i++) {
        a68_join_mod_path(path, sizeof(path), g_incdirs[i], modname);
        if (pir_bf_open(out_bf, path, PIR_O_RDONLY, 0) == PIR_OK) return true;
    }
    a68_join_mod_path(path, sizeof(path), g_out_dir, modname);
    if (pir_bf_open(out_bf, path, PIR_O_RDONLY, 0) == PIR_OK) return true;
    (void)snprintf(path, sizeof(path), "%s.a68m", modname);
    return pir_bf_open(out_bf, path, PIR_O_RDONLY, 0) == PIR_OK;
}

static bool bf_read_tok(PirBufFile *bf, char *buf, size_t cap) {
    int32_t c;
    do {
        c = pir_bf_getc(bf);
    } while (c >= 0 && isspace((unsigned char)c));
    if (c < 0) return false;
    size_t n = 0;
    while (c >= 0 && !isspace((unsigned char)c)) {
        if (n + 1u < cap) buf[n++] = (char)c;
        c = pir_bf_getc(bf);
    }
    buf[n] = '\0';
    return n > 0;
}

static bool parse_i64_tok(const char *tok, int64_t *out) {
    if (!tok || !tok[0]) return false;
    char *endp = NULL;
    long long v = strtoll(tok, &endp, 10);
    if (endp == tok || *endp != '\0') return false;
    *out = (int64_t)v;
    return true;
}

static bool parse_size_tok(const char *tok, size_t *out) {
    if (!tok || !tok[0] || tok[0] == '-') return false;
    char *endp = NULL;
    unsigned long long v = strtoull(tok, &endp, 10);
    if (endp == tok || *endp != '\0') return false;
    *out = (size_t)v;
    return true;
}

int64_t __a68f_mod_details(const uint8_t *name, int64_t mtype, int8_t specs,
                           int64_t *out_type, int64_t *out_ym,
                           uint8_t *ln, uint8_t *lf, int64_t *llvl,
                           uint8_t *gn, uint8_t *gf, int64_t *glvl) {
    (void)mtype;
    (void)specs;
    char mname[33];
    id_to_cstr(name, mname);
    cstr_to_id("", ln);
    cstr_to_id("", lf);
    cstr_to_id("", gn);
    cstr_to_id("", gf);
    *llvl = 0;
    *glvl = 0;
    *out_type = -2;
    *out_ym = 0;

    /* Check cache */
    for (int i = 0; i < g_n_mods; i++) {
        if (strcmp(g_mods[i].name, mname) == 0) {
            *out_type = g_mods[i].type;
            *out_ym = (int64_t)(i + 1);
            cstr_to_id(g_mods[i].l_n, ln);
            cstr_to_id(g_mods[i].l_f, lf);
            *llvl = g_mods[i].l_lvl;
            cstr_to_id(g_mods[i].g_n, gn);
            cstr_to_id(g_mods[i].g_f, gf);
            *glvl = g_mods[i].g_lvl;
            return 0;
        }
    }

    PirBufFile bf;
    if (!open_mod_spec(mname, &bf)) return -1;
    if (g_n_mods >= A68F_MAX_MODS) {
        (void)pir_bf_close(&bf);
        return -1;
    }

    A68LoadedMod *m = &g_mods[g_n_mods];
    memset(m, 0, sizeof(*m));
    snprintf(m->name, sizeof(m->name), "%s", mname);

    char hdr[32], t_type[32], t_no[32], t_nl[32], t_ng[32], t_len[32];
    int64_t m_type = -1, s_no = 0, s_nl = 0, s_ng = 0;
    size_t ka_len = 0;
    if (!bf_read_tok(&bf, hdr, sizeof(hdr)) || strcmp(hdr, "A68M1") != 0 ||
        !bf_read_tok(&bf, t_type, sizeof(t_type)) || !parse_i64_tok(t_type, &m_type) ||
        !bf_read_tok(&bf, t_no, sizeof(t_no)) || !parse_i64_tok(t_no, &s_no) ||
        !bf_read_tok(&bf, t_nl, sizeof(t_nl)) || !parse_i64_tok(t_nl, &s_nl) ||
        !bf_read_tok(&bf, t_ng, sizeof(t_ng)) || !parse_i64_tok(t_ng, &s_ng) ||
        !bf_read_tok(&bf, t_len, sizeof(t_len)) || !parse_size_tok(t_len, &ka_len)) {
        (void)pir_bf_close(&bf);
        return -1;
    }
    m->type = m_type;
    m->spec_no = s_no;
    m->spec_nl = s_nl;
    m->spec_ng = s_ng;
    m->ka_len = ka_len;
    m->ka = (uint8_t *)__a68_alloc((int64_t)(ka_len > 0 ? ka_len : 1));
    if (ka_len > 0) {
        int32_t c0 = pir_bf_getc(&bf);
        while (c0 >= 0 && (c0 == ' ' || c0 == '\t')) c0 = pir_bf_getc(&bf);
        if (c0 >= 0) (void)pir_bf_ungetc(&bf, c0);
    }
    for (size_t i = 0; i < ka_len; i++) {
        int hi = hex_val(pir_bf_getc(&bf));
        int lo = hex_val(pir_bf_getc(&bf));
        if (hi < 0 || lo < 0) {
            (void)pir_bf_close(&bf);
            return -1;
        }
        m->ka[i] = (uint8_t)((hi << 4) | lo);
    }
    (void)pir_bf_close(&bf);

    int idx = g_n_mods++;
    *out_type = m->type;
    *out_ym = (int64_t)(idx + 1);
    *llvl = m->l_lvl;
    *glvl = m->g_lvl;
    return 0;
}

A68Vec __a68f_give_spec(const uint8_t *modname, const uint8_t *fname, int64_t ym,
                        int64_t *out_no, int64_t *out_nl, int64_t *out_ng) {
    (void)modname;
    (void)fname;
    A68Vec v;
    v.ptr = NULL;
    v.len = 0;
    *out_no = 0;
    *out_nl = 0;
    *out_ng = 0;
    if (ym >= 1 && ym <= g_n_mods) {
        A68LoadedMod *m = &g_mods[ym - 1];
        *out_no = m->spec_no;
        *out_nl = m->spec_nl;
        *out_ng = m->spec_ng;
        v.ptr = m->ka;
        v.len = (int64_t)m->ka_len;
    }
    return v;
}

void __a68f_save_spec(const uint8_t *modname, int64_t no, int64_t nl, int64_t ng, A68Vec ka) {
    char mname[33];
    id_to_cstr(modname, mname);
    if (!mname[0]) return;
    char path[1024];
    a68_join_mod_path(path, sizeof(path), g_out_dir, mname);
    PirBufFile bf;
    int32_t rc = pir_bf_open(&bf, path, PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0644);
    if (rc != PIR_OK) {
        a68_err_printf("a68_front: cannot write module spec '%s': %s\n",
                       path, a68_pal_errstr(rc));
        g_error_count++;
        return;
    }
    size_t len = (ka.ptr && ka.len > 0) ? (size_t)ka.len : 0u;
    a68_bf_printf(&bf, "A68M1 -1 %" PRId64 " %" PRId64 " %" PRId64 " %zu ", no, nl, ng, len);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        (void)pir_bf_putc(&bf, (int32_t)(uint8_t)hex[(ka.ptr[i] >> 4) & 0xFu]);
        (void)pir_bf_putc(&bf, (int32_t)(uint8_t)hex[ka.ptr[i] & 0xFu]);
    }
    (void)pir_bf_putc(&bf, '\n');
    (void)pir_bf_close(&bf);
}

void __a68f_finish(int64_t rc) {
    if (g_in_open) {
        (void)pir_bf_close(&g_in_bf);
        g_in_open = false;
    }
    if (g_out_fp) {
        if (g_out_fp == &g_out_bf) {
            (void)pir_bf_close(&g_out_bf);
        } else {
            (void)pir_bf_flush(g_out_fp);
        }
        g_out_fp = NULL;
    }
    if (rc != 0 || g_error_count > 0) {
        if (g_out_path && strcmp(g_out_path, "-") != 0) {
            (void)__pir_os_path_unlink(g_out_path);
        }
        a68_exit(1);
    }
}

/* ========================================================================= */
/* Algol 68 String / Vector / Formatting Runtime                             */
/* ========================================================================= */

A68Vec __a68_str_pack(const uint8_t *data, A68Int len, A68Int byte_stride) {
    A68Vec r;
    if (!data || len <= 0) {
        r.ptr = NULL;
        r.len = 0;
        return r;
    }
    if (byte_stride == 1) {
        r.ptr = (uint8_t *)(uintptr_t)data;
        r.len = len;
        return r;
    }
    uint8_t *p = (uint8_t *)__a68_alloc(len + 1);
    for (A68Int i = 0; i < len; i++) {
        p[i] = data[i * byte_stride];
    }
    p[len] = 0;
    r.ptr = p;
    r.len = len;
    return r;
}

A68Vec __a68_str_concat(A68Vec a, A68Vec b) {
    A68Int la = (a.ptr && a.len > 0) ? a.len : 0;
    A68Int lb = (b.ptr && b.len > 0) ? b.len : 0;
    A68Int tot = la + lb;
    uint8_t *p = (uint8_t *)__a68_alloc(tot + 1);
    if (la > 0) memcpy(p, a.ptr, (size_t)la);
    if (lb > 0) memcpy(p + la, b.ptr, (size_t)lb);
    p[tot] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = tot;
    return r;
}

A68Vec __a68_str_concat_cc(uint8_t a, uint8_t b) {
    uint8_t *p = (uint8_t *)__a68_alloc(3);
    p[0] = a;
    p[1] = b;
    p[2] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = 2;
    return r;
}

A68Vec __a68_str_concat_cs(uint8_t a, A68Vec b) {
    A68Int lb = (b.ptr && b.len > 0) ? b.len : 0;
    uint8_t *p = (uint8_t *)__a68_alloc(lb + 2);
    p[0] = a;
    if (lb > 0) memcpy(p + 1, b.ptr, (size_t)lb);
    p[lb + 1] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = lb + 1;
    return r;
}

A68Vec __a68_str_concat_sc(A68Vec a, uint8_t b) {
    A68Int la = (a.ptr && a.len > 0) ? a.len : 0;
    uint8_t *p = (uint8_t *)__a68_alloc(la + 2);
    if (la > 0) memcpy(p, a.ptr, (size_t)la);
    p[la] = b;
    p[la + 1] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = la + 1;
    return r;
}

A68Int __a68_str_cmp(A68Vec a, A68Vec b) {
    A68Int la = (a.ptr && a.len > 0) ? a.len : 0;
    A68Int lb = (b.ptr && b.len > 0) ? b.len : 0;
    A68Int ml = (la < lb) ? la : lb;
    if (ml > 0) {
        int c = memcmp(a.ptr, b.ptr, (size_t)ml);
        if (c != 0) return (c < 0) ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

A68Vec __a68_str_mult(A68Int n, A68Vec s) {
    if (n <= 0 || !s.ptr || s.len <= 0) {
        A68Vec r;
        r.ptr = (uint8_t *)__a68_alloc_zero(1);
        r.len = 0;
        return r;
    }
    A68Int tot = n * s.len;
    uint8_t *p = (uint8_t *)__a68_alloc(tot + 1);
    for (A68Int i = 0; i < n; i++) {
        memcpy(p + (size_t)(i * s.len), s.ptr, (size_t)s.len);
    }
    p[tot] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = tot;
    return r;
}

A68Vec __a68_char_mult(A68Int n, uint8_t c) {
    if (n <= 0) {
        A68Vec r;
        r.ptr = (uint8_t *)__a68_alloc_zero(1);
        r.len = 0;
        return r;
    }
    uint8_t *p = (uint8_t *)__a68_alloc(n + 1);
    memset(p, c, (size_t)n);
    p[n] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = n;
    return r;
}

A68Vec __a68_whole(A68Int v, A68Int width) {
    char num[64];
    int len = 0;
    if (width > 0) {
        len = snprintf(num, sizeof(num), "%+" PRIdA68, v);
    } else {
        len = snprintf(num, sizeof(num), "%" PRIdA68, v);
    }
    A68Int aw = (width < 0) ? -width : width;
    if (aw == 0) {
        return __a68_boot_cstr_to_vec(num);
    }
    uint8_t *p = (uint8_t *)__a68_alloc(aw + 1);
    if (len > aw) {
        memset(p, '*', (size_t)aw);
    } else {
        A68Int pad = aw - (A68Int)len;
        if (pad > 0) memset(p, ' ', (size_t)pad);
        memcpy(p + pad, num, (size_t)len);
    }
    p[aw] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = aw;
    return r;
}

A68Vec __a68_fixed(double v, A68Int width, A68Int after) {
    char num[128];
    int af = (after > 0) ? (int)after : 0;
    int len = (width > 0)
                  ? snprintf(num, sizeof(num), "%+.*f", af, v)
                  : snprintf(num, sizeof(num), "%.*f", af, v);
    A68Int aw = (width < 0) ? -width : width;
    if (aw == 0) return __a68_boot_cstr_to_vec(num);
    uint8_t *p = (uint8_t *)__a68_alloc(aw + 1);
    if (len > aw) {
        memset(p, '*', (size_t)aw);
    } else {
        A68Int pad = aw - (A68Int)len;
        if (pad > 0) memset(p, ' ', (size_t)pad);
        memcpy(p + pad, num, (size_t)len);
    }
    p[aw] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = aw;
    return r;
}

A68Vec __a68_float(double v, A68Int width, A68Int after, A68Int expw) {
    (void)expw;
    char num[128];
    int af = (after > 0) ? (int)after : 0;
    int len = (width > 0)
                  ? snprintf(num, sizeof(num), "%+.*e", af, v)
                  : snprintf(num, sizeof(num), "%.*e", af, v);
    A68Int aw = (width < 0) ? -width : width;
    if (aw == 0) return __a68_boot_cstr_to_vec(num);
    uint8_t *p = (uint8_t *)__a68_alloc(aw + 1);
    if (len > aw) {
        memset(p, '*', (size_t)aw);
    } else {
        A68Int pad = aw - (A68Int)len;
        if (pad > 0) memset(p, ' ', (size_t)pad);
        memcpy(p + pad, num, (size_t)len);
    }
    p[aw] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = aw;
    return r;
}

/* ========================================================================= */
/* Algol 68 Standard Transput (print / read)                                 */
/* ========================================================================= */

void __a68_print_int(A68Int v) {
    a68_out_printf("%" PRIdA68, v);
}

void __a68_print_real(double v) {
    a68_out_printf("%.10g", v);
}

void __a68_print_bool(int8_t v) {
    a68_std_init();
    (void)pir_bf_putc(&g_bf_stdout, v ? 'T' : 'F');
}

void __a68_print_char(uint8_t c) {
    a68_std_init();
    (void)pir_bf_putc(&g_bf_stdout, (int32_t)c);
}

void __a68_print_str(A68Vec s) {
    a68_std_init();
    if (s.ptr && s.len > 0) {
        (void)pir_bf_write(&g_bf_stdout, s.ptr, (int64_t)s.len);
    }
}

void __a68_print_bits(A68UInt b) {
    a68_out_printf("16r%" PRIxA68, b);
}

void __a68_print_compl(double re, double im) {
    a68_out_printf("%.10g%+.10gi", re, im);
}

void __a68_print_newline(void) {
    a68_std_init();
    (void)pir_bf_putc(&g_bf_stdout, '\n');
}

void __a68_print_space(void) {
    a68_std_init();
    (void)pir_bf_putc(&g_bf_stdout, ' ');
}

A68Int __a68_read_int(void) {
    a68_std_init();
    int32_t c;
    do {
        c = pir_bf_getc(&g_bf_stdin);
    } while (c >= 0 && isspace((unsigned char)c));
    if (c < 0) return 0;
    char buf[64];
    size_t n = 0;
    if (c == '+' || c == '-') {
        buf[n++] = (char)c;
        c = pir_bf_getc(&g_bf_stdin);
    }
    while (c >= 0 && isdigit((unsigned char)c)) {
        if (n + 1u < sizeof(buf)) buf[n++] = (char)c;
        c = pir_bf_getc(&g_bf_stdin);
    }
    if (c >= 0) (void)pir_bf_ungetc(&g_bf_stdin, c);
    buf[n] = '\0';
    char *endp = NULL;
    long long v = strtoll(buf, &endp, 10);
    if (endp == buf) return 0;
    return (A68Int)v;
}

double __a68_read_real(void) {
    a68_std_init();
    int32_t c;
    do {
        c = pir_bf_getc(&g_bf_stdin);
    } while (c >= 0 && isspace((unsigned char)c));
    if (c < 0) return 0.0;
    char buf[128];
    size_t n = 0;
    if (c == '+' || c == '-') {
        buf[n++] = (char)c;
        c = pir_bf_getc(&g_bf_stdin);
    }
    while (c >= 0 && isdigit((unsigned char)c)) {
        if (n + 1u < sizeof(buf)) buf[n++] = (char)c;
        c = pir_bf_getc(&g_bf_stdin);
    }
    if (c == '.') {
        if (n + 1u < sizeof(buf)) buf[n++] = (char)c;
        c = pir_bf_getc(&g_bf_stdin);
        while (c >= 0 && isdigit((unsigned char)c)) {
            if (n + 1u < sizeof(buf)) buf[n++] = (char)c;
            c = pir_bf_getc(&g_bf_stdin);
        }
    }
    if (c == 'e' || c == 'E') {
        if (n + 1u < sizeof(buf)) buf[n++] = (char)c;
        c = pir_bf_getc(&g_bf_stdin);
        if (c == '+' || c == '-') {
            if (n + 1u < sizeof(buf)) buf[n++] = (char)c;
            c = pir_bf_getc(&g_bf_stdin);
        }
        while (c >= 0 && isdigit((unsigned char)c)) {
            if (n + 1u < sizeof(buf)) buf[n++] = (char)c;
            c = pir_bf_getc(&g_bf_stdin);
        }
    }
    if (c >= 0) (void)pir_bf_ungetc(&g_bf_stdin, c);
    buf[n] = '\0';
    char *endp = NULL;
    double v = strtod(buf, &endp);
    if (endp == buf) return 0.0;
    return v;
}

uint8_t __a68_read_char(void) {
    a68_std_init();
    int32_t c = pir_bf_getc(&g_bf_stdin);
    return (c < 0) ? 0u : (uint8_t)c;
}

int8_t __a68_read_bool(void) {
    a68_std_init();
    int32_t c;
    do {
        c = pir_bf_getc(&g_bf_stdin);
    } while (c >= 0 && isspace((unsigned char)c));
    return (c == 'T' || c == 't' || c == '1') ? 1 : 0;
}

A68Vec __a68_read_line(void) {
    a68_std_init();
    size_t cap = 128;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)__a68_alloc((A68Int)cap);
    int32_t c;
    while ((c = pir_bf_getc(&g_bf_stdin)) >= 0 && c != '\n') {
        if (c == '\r') continue;
        if (len + 1 >= cap) {
            cap *= 2;
            uint8_t *nb = (uint8_t *)__pir_os_realloc(buf, (int64_t)cap);
            if (!nb) a68_exit(1);
            buf = nb;
        }
        buf[len++] = (uint8_t)c;
    }
    buf[len] = 0;
    A68Vec v;
    v.ptr = buf;
    v.len = (A68Int)len;
    return v;
}

/* ========================================================================= */
/* Algol 68 Math & Numeric Operators                                         */
/* ========================================================================= */

A68Int __a68_ipow(A68Int base, A68Int exp) {
    if (exp < 0) return 0;
    A68Int res = 1;
    A68Int b = base;
    A68UInt e = (A68UInt)exp;
    while (e > 0) {
        if (e & 1u) res *= b;
        b *= b;
        e >>= 1;
    }
    return res;
}

double __a68_rpow(double base, double exp) {
    return pow(base, exp);
}

double __a68_ripow(double base, A68Int exp) {
    return pow(base, (double)exp);
}

A68Int __a68_entier(double x) {
    return (A68Int)floor(x);
}

A68Int __a68_round(double x) {
    return (A68Int)llround(x);
}

double __a68_sin(double x)    { return sin(x); }
double __a68_cos(double x)    { return cos(x); }
double __a68_tan(double x)    { return tan(x); }
double __a68_arcsin(double x) { return asin(x); }
double __a68_arccos(double x) { return acos(x); }
double __a68_arctan(double x) { return atan(x); }
double __a68_exp(double x)    { return exp(x); }
double __a68_ln(double x)     { return log(x); }
double __a68_sqrt(double x)   { return sqrt(x); }

static uint64_t g_rng_state = 0x9e3779b97f4a7c15ULL;

double __a68_random(void) {
    uint64_t x = g_rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_rng_state = x;
    return (double)(x >> 11) * (1.0 / 9007199254740992.0);
}

double __a68_compl_abs(double re, double im) {
    return hypot(re, im);
}

double __a68_compl_arg(double re, double im) {
    return atan2(im, re);
}

/* ========================================================================= */
/* Additional Runtime Math/Memory/Trap Helpers + Compiler Host Buffers       */
/* ========================================================================= */

void __a68_trap_divzero(void) {
    __a68_trap_div0();
}

void *__a68_memmove(void *dst, const void *src, A68Int n) {
    if (n <= 0 || !dst || !src) return dst;
    return memmove(dst, src, (size_t)n);
}

double __a68_hypot(double x, double y) {
    return hypot(x, y);
}

double __a68_atan2(double y, double x) {
    return atan2(y, x);
}

A68Vec __a68f_target_triple(void) {
    return __a68_boot_cstr_to_vec(g_target_triple ? g_target_triple : "");
}

A68Vec __a68f_source_name(void) {
    return __a68_boot_cstr_to_vec(g_in_path ? g_in_path : "<input>");
}

int8_t __a68f_check_bounds(void) {
    return g_check_bounds ? 1 : 0;
}

static bool a68_query_pirc_target_info(const char *pirc_prog, int32_t extra_flags,
                                       int64_t *out_ptr_bytes,
                                       int64_t *out_ptr_align,
                                       int64_t *out_i64_align) {
    if (!pirc_prog || !pirc_prog[0]) return false;
    char tgt_arg[256];
    const char *argv[4];
    int ac = 0;
    argv[ac++] = pirc_prog;
    if (g_target_triple && g_target_triple[0]) {
        int n = snprintf(tgt_arg, sizeof(tgt_arg), "--target=%s", g_target_triple);
        if (n <= 0 || (size_t)n >= sizeof(tgt_arg)) return false;
        argv[ac++] = tgt_arg;
    }
    argv[ac++] = "--print-target-info";
    argv[ac] = NULL;

    void *proc = __pir_os_proc_spawn(pirc_prog, argv,
                                     PIR_PROC_CAPTURE_OUT | extra_flags);
    if (!proc) return false;

    char buf[4096];
    size_t total = 0;
    while (total + 1u < sizeof(buf)) {
        int64_t nr = __pir_os_proc_read(proc, buf + total,
                                        (int64_t)(sizeof(buf) - 1u - total));
        if (nr <= 0) break;
        total += (size_t)nr;
    }
    buf[total] = '\0';

    int32_t rc = __pir_os_proc_wait(proc);
    __pir_os_proc_free(proc);
    if (rc != 0) return false;

    int64_t pb = 0;
    int64_t pa = 0;
    bool got_pb = false;
    bool got_pa = false;
    char arch[32];
    arch[0] = '\0';

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        size_t line_len = strlen(p);
        if (line_len > 0u && p[line_len - 1u] == '\r') p[line_len - 1u] = '\0';
        if (strncmp(p, "ptr_bytes=", 10u) == 0) {
            char *endp = NULL;
            long long v = strtoll(p + 10, &endp, 10);
            if (endp != p + 10 && *endp == '\0' && (v == 2 || v == 4 || v == 8)) {
                pb = (int64_t)v;
                got_pb = true;
            }
        } else if (strncmp(p, "ptr_align=", 10u) == 0) {
            char *endp = NULL;
            long long v = strtoll(p + 10, &endp, 10);
            if (endp != p + 10 && *endp == '\0' && (v == 1 || v == 2 || v == 4 || v == 8)) {
                pa = (int64_t)v;
                got_pa = true;
            }
        } else if (strncmp(p, "arch=", 5u) == 0) {
            size_t j = 0;
            const char *ap = p + 5;
            while (ap[j] && j + 1u < sizeof(arch)) {
                arch[j] = (char)tolower((unsigned char)ap[j]);
                j++;
            }
            arch[j] = '\0';
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (!got_pb) return false;
    if (!got_pa) pa = (strcmp(arch, "avr") == 0) ? 1 : pb;
    int64_t i64a = 8;
    if (pa == 1 || strcmp(arch, "avr") == 0) {
        i64a = 1;
    } else if (pb == 2) {
        i64a = 2;
    } else if (strcmp(arch, "i386") == 0) {
        i64a = 4;
    }
    *out_ptr_bytes = pb;
    *out_ptr_align = pa;
    *out_i64_align = i64a;
    return true;
}

static bool a68_try_pirc_candidate(const char *path,
                                   int64_t *out_ptr_bytes,
                                   int64_t *out_ptr_align,
                                   int64_t *out_i64_align) {
    if (!path || !path[0]) return false;
    if (__pir_os_path_exists(path) != 1) return false;
    return a68_query_pirc_target_info(path, 0, out_ptr_bytes, out_ptr_align, out_i64_align);
}

static void a68_fallback_target_info(const char *triple,
                                     int64_t *out_ptr_bytes,
                                     int64_t *out_ptr_align,
                                     int64_t *out_i64_align) {
    if (!triple || !triple[0]) {
        int64_t pb = (int64_t)sizeof(void *);
        *out_ptr_bytes = pb;
        *out_ptr_align = pb;
        *out_i64_align = 8;
        return;
    }
    char arch[32];
    size_t i = 0;
    while (triple[i] && triple[i] != '-' && i + 1u < sizeof(arch)) {
        arch[i] = (char)tolower((unsigned char)triple[i]);
        i++;
    }
    arch[i] = '\0';
    if (strcmp(arch, "avr") == 0) {
        *out_ptr_bytes = 2;
        *out_ptr_align = 1;
        *out_i64_align = 1;
        return;
    }
    if (strcmp(arch, "msp430") == 0 ||
        strcmp(arch, "z80") == 0 || strcmp(arch, "i8051") == 0 ||
        strcmp(arch, "mos6502") == 0 || strcmp(arch, "mos65c02") == 0 ||
        strcmp(arch, "mos65816") == 0 ||
        strcmp(arch, "stm8") == 0 || strcmp(arch, "pic16") == 0 ||
        strcmp(arch, "pic18") == 0 || strcmp(arch, "i8086") == 0 ||
        strcmp(arch, "pic24") == 0) {
        *out_ptr_bytes = 2;
        *out_ptr_align = 2;
        *out_i64_align = 2;
        return;
    }
    if (strcmp(arch, "i386") == 0 || strcmp(arch, "i486") == 0 ||
        strcmp(arch, "i586") == 0 || strcmp(arch, "i686") == 0 ||
        strcmp(arch, "x86") == 0) {
        *out_ptr_bytes = 4;
        *out_ptr_align = 4;
        *out_i64_align = 4;
        return;
    }
    if (strcmp(arch, "arm") == 0 ||
        strncmp(arch, "armv", 4u) == 0 || strncmp(arch, "thumb", 5u) == 0 ||
        strcmp(arch, "riscv32") == 0 || strcmp(arch, "wasm32") == 0 ||
        strcmp(arch, "mips") == 0 || strcmp(arch, "mipsel") == 0 ||
        strcmp(arch, "ppc") == 0 || strcmp(arch, "powerpc") == 0 ||
        strcmp(arch, "sparc") == 0 || strcmp(arch, "m68k") == 0 ||
        strcmp(arch, "xtensa") == 0) {
        *out_ptr_bytes = 4;
        *out_ptr_align = 4;
        *out_i64_align = 8;
        return;
    }
    *out_ptr_bytes = 8;
    *out_ptr_align = 8;
    *out_i64_align = 8;
}

static void a68_ensure_target_info(void) {
    if (g_ptr_size_cached) return;

    int64_t ptr_bytes = 8;
    int64_t ptr_align = 8;
    int64_t i64_align = 8;
    bool found = false;

    /* 1. Try PIRC environment variable if set */
    char env_pirc[1024];
    int64_t env_len = __pir_os_getenv("PIRC", env_pirc, (int64_t)sizeof(env_pirc));
    if (env_len > 0 && env_len < (int64_t)sizeof(env_pirc)) {
        if (a68_has_path_sep(env_pirc)) {
            found = a68_try_pirc_candidate(env_pirc, &ptr_bytes, &ptr_align, &i64_align);
        } else {
            found = a68_query_pirc_target_info(env_pirc, PIR_PROC_SEARCH_PATH,
                                               &ptr_bytes, &ptr_align, &i64_align);
        }
    }

    /* 2. Walk ancestor directories of our own executable for build/pirc or sibling pirc */
    if (!found) {
        char exe_path[1024];
        int64_t exelen = __pir_os_exe_path(exe_path, (int64_t)sizeof(exe_path));
        if (exelen > 0 && exelen < (int64_t)sizeof(exe_path)) {
            char dir[1024];
            memcpy(dir, exe_path, (size_t)exelen + 1u);
            for (int depth = 0; depth < 6 && !found; depth++) {
                size_t len = strlen(dir);
                while (len > 0u && a68_is_path_sep(dir[len - 1u])) len--;
                while (len > 0u && !a68_is_path_sep(dir[len - 1u])) len--;
                if (len == 0u) break;
                if (len > 1u && a68_is_path_sep(dir[len - 1u])) len--;
                dir[len] = '\0';

                char bdir[1024];
                char cand[1024];
                a68_join_path(bdir, sizeof(bdir), dir, "build");
                a68_join_path(cand, sizeof(cand), bdir, "pirc");
                if (a68_try_pirc_candidate(cand, &ptr_bytes, &ptr_align, &i64_align)) { found = true; break; }
                a68_join_path(cand, sizeof(cand), bdir, "pirc.exe");
                if (a68_try_pirc_candidate(cand, &ptr_bytes, &ptr_align, &i64_align)) { found = true; break; }
                a68_join_path(cand, sizeof(cand), dir, "pirc");
                if (a68_try_pirc_candidate(cand, &ptr_bytes, &ptr_align, &i64_align)) { found = true; break; }
                a68_join_path(cand, sizeof(cand), dir, "pirc.exe");
                if (a68_try_pirc_candidate(cand, &ptr_bytes, &ptr_align, &i64_align)) { found = true; break; }
            }
        }
    }

    /* 3. Try 'pirc' on PATH */
    if (!found) {
        found = a68_query_pirc_target_info("pirc", PIR_PROC_SEARCH_PATH,
                                           &ptr_bytes, &ptr_align, &i64_align);
    }

    /* 4. Clean fallback only if pirc is unavailable */
    if (!found) {
        a68_fallback_target_info(g_target_triple, &ptr_bytes, &ptr_align, &i64_align);
    }

    g_ptr_size_val = ptr_bytes;
    g_ptr_align_val = ptr_align;
    g_i64_align_val = i64_align;
    g_ptr_size_cached = true;
}

int64_t __a68f_ptr_size(void) {
    a68_ensure_target_info();
    return g_ptr_size_val;
}

int64_t __a68f_ptr_align(void) {
    a68_ensure_target_info();
    return g_ptr_align_val;
}

int64_t __a68f_i64_align(void) {
    a68_ensure_target_info();
    return g_i64_align_val;
}

static void rs_num_to_cfloat(A68Vec s, char out[256]) {
    size_t n = (s.len > 0) ? (size_t)s.len : 0u;
    if (n > 250u) n = 250u;
    size_t start = (n > 0 && s.ptr[0] == 'r') ? 1u : 0u;
    size_t j = 0;
    bool saw_e = false;
    for (size_t i = start; i < n && j + 2u < 256u; i++) {
        char c = (char)s.ptr[i];
        if ((c == '+' || c == '-') && i > start && !saw_e &&
            j > 0 && out[j - 1] != 'e' && out[j - 1] != 'E') {
            out[j++] = 'e';
            saw_e = true;
        }
        if (c == 'e' || c == 'E') saw_e = true;
        out[j++] = c;
    }
    out[j] = '\0';
}

int64_t __a68f_parse_f64_bits(A68Vec s) {
    char buf[256];
    rs_num_to_cfloat(s, buf);
    double v = strtod(buf, NULL);
    int64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

int64_t __a68f_parse_f32_bits(A68Vec s) {
    char buf[256];
    rs_num_to_cfloat(s, buf);
    float v = strtof(buf, NULL);
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return (int64_t)bits;
}

void __a68f_err(A68Vec msg) {
    a68_std_init();
    (void)pir_bf_puts(&g_bf_stderr, "a68-pir: error: ");
    if (msg.ptr && msg.len > 0) {
        (void)pir_bf_write(&g_bf_stderr, msg.ptr, msg.len);
    }
    (void)pir_bf_putc(&g_bf_stderr, '\n');
    (void)pir_bf_flush(&g_bf_stderr);
    g_error_count++;
}

typedef struct A68TextBuf {
    char *data;
    size_t len;
    size_t cap;
    bool in_use;
} A68TextBuf;

static A68TextBuf *g_tbufs = NULL;
static size_t g_n_tbufs = 0;

static void tbuf_reserve(A68TextBuf *b, size_t extra) {
    if (b->len + extra + 1u <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2u : 1024u;
    while (ncap < b->len + extra + 1u) ncap *= 2u;
    b->data = (char *)__pir_os_realloc(b->data, (int64_t)ncap);
    if (!b->data) {
        a68_err_printf("a68-pir: out of memory in output buffer\n");
        a68_exit(1);
    }
    b->cap = ncap;
}

int64_t __a68f_buf_new(void) {
    for (size_t i = 0; i < g_n_tbufs; i++) {
        if (!g_tbufs[i].in_use) {
            g_tbufs[i].in_use = true;
            g_tbufs[i].len = 0;
            return (int64_t)i;
        }
    }
    size_t ncap = g_n_tbufs ? g_n_tbufs * 2u : 64u;
    g_tbufs = (A68TextBuf *)__pir_os_realloc(g_tbufs, (int64_t)(ncap * sizeof(A68TextBuf)));
    if (!g_tbufs) {
        a68_err_printf("a68-pir: out of memory in buffer table\n");
        a68_exit(1);
    }
    memset(g_tbufs + g_n_tbufs, 0, (ncap - g_n_tbufs) * sizeof(A68TextBuf));
    size_t id = g_n_tbufs;
    g_n_tbufs = ncap;
    g_tbufs[id].in_use = true;
    g_tbufs[id].len = 0;
    return (int64_t)id;
}

void __a68f_buf_free(int64_t bid) {
    if (bid < 0 || (size_t)bid >= g_n_tbufs) return;
    g_tbufs[bid].len = 0;
    g_tbufs[bid].in_use = false;
}

static void tbuf_write_raw(int64_t bid, const char *s, size_t n) {
    if (bid < 0 || (size_t)bid >= g_n_tbufs || n == 0) return;
    A68TextBuf *b = &g_tbufs[bid];
    tbuf_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void __a68f_buf_puts(int64_t bid, A68Vec s) {
    if (!s.ptr || s.len <= 0) return;
    tbuf_write_raw(bid, (const char *)s.ptr, (size_t)s.len);
}

void __a68f_buf_putc(int64_t bid, uint8_t ch) {
    char c = (char)ch;
    tbuf_write_raw(bid, &c, 1u);
}

void __a68f_buf_puti(int64_t bid, int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%" PRId64, v);
    if (n > 0) tbuf_write_raw(bid, tmp, (size_t)n);
}

void __a68f_buf_puthex64(int64_t bid, int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "0x%016" PRIx64, (uint64_t)v);
    if (n > 0) tbuf_write_raw(bid, tmp, (size_t)n);
}

void __a68f_buf_puthex32(int64_t bid, int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "0x%08" PRIx32, (uint32_t)v);
    if (n > 0) tbuf_write_raw(bid, tmp, (size_t)n);
}

void __a68f_buf_put_id(int64_t bid, const uint8_t *id) {
    char raw[33];
    id_to_cstr(id, raw);
    char san[36];
    size_t j = 0;
    for (size_t i = 0; raw[i] && j + 1u < sizeof(san); i++) {
        unsigned char c = (unsigned char)raw[i];
        san[j++] = (isalnum(c) || c == '_') ? (char)c : '_';
    }
    if (j == 0) san[j++] = 'm';
    tbuf_write_raw(bid, san, j);
}

void __a68f_buf_put_san(int64_t bid, A68Vec s) {
    if (!s.ptr || s.len <= 0) {
        tbuf_write_raw(bid, "m", 1u);
        return;
    }
    size_t n = (size_t)s.len;
    while (n > 0 && (s.ptr[n - 1] == ' ' || s.ptr[n - 1] == '\0')) n--;
    if (n == 0) {
        tbuf_write_raw(bid, "m", 1u);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = s.ptr[i];
        char out = (isalnum(c) || c == '_') ? (char)c : '_';
        tbuf_write_raw(bid, &out, 1u);
    }
}

void __a68f_buf_put_esc(int64_t bid, A68Vec s) {
    if (!s.ptr || s.len <= 0) return;
    for (int64_t i = 0; i < s.len; i++) {
        uint8_t ch = s.ptr[i];
        if (ch == '\\') {
            tbuf_write_raw(bid, "\\\\", 2u);
        } else if (ch == '"') {
            tbuf_write_raw(bid, "\\\"", 2u);
        } else if (ch >= 32u && ch < 127u) {
            char c = (char)ch;
            tbuf_write_raw(bid, &c, 1u);
        } else {
            char esc[8];
            int n = snprintf(esc, sizeof(esc), "\\x%02x", (unsigned)ch);
            if (n > 0) tbuf_write_raw(bid, esc, (size_t)n);
        }
    }
}

void __a68f_buf_append(int64_t dst, int64_t src) {
    if (dst < 0 || (size_t)dst >= g_n_tbufs) return;
    if (src < 0 || (size_t)src >= g_n_tbufs) return;
    if (dst == src || g_tbufs[src].len == 0) return;
    tbuf_write_raw(dst, g_tbufs[src].data, g_tbufs[src].len);
}

int64_t __a68f_buf_len(int64_t bid) {
    if (bid < 0 || (size_t)bid >= g_n_tbufs) return 0;
    return (int64_t)g_tbufs[bid].len;
}

int8_t __a68f_buf_eq(int64_t a, int64_t b) {
    if (a < 0 || (size_t)a >= g_n_tbufs) return 0;
    if (b < 0 || (size_t)b >= g_n_tbufs) return 0;
    if (g_tbufs[a].len != g_tbufs[b].len) return 0;
    if (g_tbufs[a].len == 0) return 1;
    return memcmp(g_tbufs[a].data, g_tbufs[b].data, g_tbufs[a].len) == 0 ? 1 : 0;
}

void __a68f_buf_flush(int64_t bid) {
    if (!g_out_fp || bid < 0 || (size_t)bid >= g_n_tbufs) return;
    if (g_tbufs[bid].len > 0) {
        (void)pir_bf_write(g_out_fp, g_tbufs[bid].data, (int64_t)g_tbufs[bid].len);
    }
}
