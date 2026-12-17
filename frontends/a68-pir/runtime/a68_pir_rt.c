/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Strict C99 runtime library for a68-pir (Algol 68RS -> PIR v1.0.0).
 * Provides:
 *   1. General Algol 68 runtime (allocation, strings, vectors, rows, transput,
 *      whole/fixed/float, math, complex ops, runtime checks).
 *   2. Frontend host runtime (__a68f_*) for self-hosted a68_front + rscompiler.a68
 *      (CLI, staredit line reader, DRA message & lookup tables, .a68ir writer,
 *      .a68m DECS module spec reader/writer).
 *   3. Pure-PML Stage-1 bootstrap helpers (__a68_boot_*).
 */

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Common Algol 68 Descriptor Types                                          */
/* ========================================================================= */

typedef struct A68Vec {
    uint8_t *ptr;
    intptr_t len;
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
void *__a68_alloc(int64_t size);
void *__a68_alloc_zero(int64_t size);
void __a68_trap_bounds(int64_t idx, int64_t lo, int64_t hi);
void __a68_trap_nil(void);
void __a68_trap_div0(void);
void __a68_trap_divzero(void);
void __a68_trap_union(void);
void __a68_trap_case(int64_t val);
void *__a68_memmove(void *dst, const void *src, int64_t n);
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

A68Vec __a68_str_pack(const uint8_t *data, int64_t len, int64_t byte_stride);
A68Vec __a68_str_concat(A68Vec a, A68Vec b);
A68Vec __a68_str_concat_cc(uint8_t a, uint8_t b);
A68Vec __a68_str_concat_cs(uint8_t a, A68Vec b);
A68Vec __a68_str_concat_sc(A68Vec a, uint8_t b);
int64_t __a68_str_cmp(A68Vec a, A68Vec b);
A68Vec __a68_str_mult(int64_t n, A68Vec s);
A68Vec __a68_char_mult(int64_t n, uint8_t c);
A68Vec __a68_whole(int64_t v, int64_t width);
A68Vec __a68_fixed(double v, int64_t width, int64_t after);
A68Vec __a68_float(double v, int64_t width, int64_t after, int64_t expw);

void __a68_print_int(int64_t v);
void __a68_print_real(double v);
void __a68_print_bool(int8_t v);
void __a68_print_char(uint8_t c);
void __a68_print_str(A68Vec s);
void __a68_print_bits(uint64_t b);
void __a68_print_compl(double re, double im);
void __a68_print_newline(void);
void __a68_print_space(void);

int64_t __a68_read_int(void);
double __a68_read_real(void);
uint8_t __a68_read_char(void);
int8_t __a68_read_bool(void);
A68Vec __a68_read_line(void);

int64_t __a68_ipow(int64_t base, int64_t exp);
double __a68_rpow(double base, double exp);
double __a68_ripow(double base, int64_t exp);
int64_t __a68_entier(double x);
int64_t __a68_round(double x);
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
/* Global CLI Args & Memory Allocation                                       */
/* ========================================================================= */

static int32_t g_argc = 0;
static char **g_argv = NULL;

void __a68_rt_init_args(int32_t argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
}

void __a68_init(int32_t argc, char **argv) {
    __a68_rt_init_args(argc, argv);
}

void __a68_fini(void) {
    fflush(stdout);
}

void __a68_newline(void) {
    __a68_print_newline();
}

void *__a68_alloc(int64_t size) {
    size_t n = (size > 0) ? (size_t)size : 1u;
    void *p = malloc(n);
    if (!p) {
        fprintf(stderr, "a68-rt: out of memory allocating %" PRId64 " bytes\n", size);
        exit(1);
    }
    return p;
}

void *__a68_alloc_zero(int64_t size) {
    size_t n = (size > 0) ? (size_t)size : 1u;
    void *p = calloc(1u, n);
    if (!p) {
        fprintf(stderr, "a68-rt: out of memory allocating %" PRId64 " bytes\n", size);
        exit(1);
    }
    return p;
}

void __a68_trap_bounds(int64_t idx, int64_t lo, int64_t hi) {
    fprintf(stderr, "a68-rt: index %" PRId64 " out of bounds [%" PRId64 ":%" PRId64 "]\n",
            idx, lo, hi);
    exit(1);
}

void __a68_trap_nil(void) {
    fprintf(stderr, "a68-rt: nil reference dereference\n");
    exit(1);
}

void __a68_trap_div0(void) {
    fprintf(stderr, "a68-rt: integer division by zero\n");
    exit(1);
}

void __a68_trap_union(void) {
    fprintf(stderr, "a68-rt: union mode mismatch\n");
    exit(1);
}

void __a68_trap_case(int64_t val) {
    fprintf(stderr, "a68-rt: case index %" PRId64 " out of range\n", val);
    exit(1);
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
                uint8_t *nb = (uint8_t *)realloc(buf, cap);
                if (!nb) {
                    fprintf(stderr, "a68-rt: OOM in boot_hex\n");
                    exit(1);
                }
                buf = nb;
            }
            buf[len++] = (uint8_t)(val & 0xFFu);
        }
    }
    A68Vec v;
    v.ptr = buf;
    v.len = (intptr_t)len;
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
    v.len = (intptr_t)n;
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

static FILE *g_in_fp = NULL;
static FILE *g_out_fp = NULL;
static const char *g_in_path = NULL;
static const char *g_out_path = NULL;
static const char *g_out_dir = ".";
static const char *g_target_triple = NULL;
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

static void write_hex_bytes(FILE *fp, const uint8_t *data, size_t len) {
    static const char hex[] = "0123456789abcdef";
    fputc(' ', fp);
    fprintf(fp, "%zu ", len);
    if (len == 0) {
        fputc('-', fp);
        return;
    }
    for (size_t i = 0; i < len; i++) {
        fputc(hex[(data[i] >> 4) & 0xFu], fp);
        fputc(hex[data[i] & 0xFu], fp);
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int64_t __a68f_init(void) {
    memset(g_stars, 0, sizeof(g_stars));
    g_n_incdirs = 0;
    g_n_mods = 0;
    g_line_no = 0;
    g_error_count = 0;
    g_in_path = NULL;
    g_out_path = NULL;
    g_out_dir = ".";
    g_target_triple = NULL;
    g_check_bounds = true;
    g_long_long = true;
    g_optbool = false;

    for (int32_t i = 1; i < g_argc; i++) {
        const char *arg = g_argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            fprintf(stdout,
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
            exit(0);
        } else if (strcmp(arg, "-o") == 0) {
            if (i + 1 >= g_argc) {
                fprintf(stderr, "a68-pir: -o requires an argument\n");
                return 1;
            }
            g_out_path = g_argv[++i];
        } else if (strncmp(arg, "--target=", 9) == 0) {
            g_target_triple = arg + 9;
            if (!g_target_triple[0]) {
                fprintf(stderr, "a68-pir: --target requires a non-empty triple\n");
                return 1;
            }
        } else if (strcmp(arg, "--target") == 0) {
            if (i + 1 >= g_argc) {
                fprintf(stderr, "a68-pir: --target requires an argument\n");
                return 1;
            }
            g_target_triple = g_argv[++i];
        } else if (strcmp(arg, "-I") == 0) {
            if (i + 1 >= g_argc) {
                fprintf(stderr, "a68-pir: -I requires an argument\n");
                return 1;
            }
            if (g_n_incdirs < A68F_MAX_INCDIRS) g_incdirs[g_n_incdirs++] = g_argv[++i];
        } else if (strncmp(arg, "-I", 2) == 0 && arg[2] != '\0') {
            if (g_n_incdirs < A68F_MAX_INCDIRS) g_incdirs[g_n_incdirs++] = arg + 2;
        } else if (strcmp(arg, "--out-dir") == 0) {
            if (i + 1 >= g_argc) {
                fprintf(stderr, "a68-pir: --out-dir requires an argument\n");
                return 1;
            }
            g_out_dir = g_argv[++i];
        } else if (strncmp(arg, "--out-dir=", 10) == 0) {
            g_out_dir = arg + 10;
        } else if (strcmp(arg, "--staredit") == 0) {
            if (i + 1 >= g_argc) {
                fprintf(stderr, "a68-pir: --staredit requires an argument\n");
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
            fprintf(stderr, "a68-pir: unknown option '%s'\n", arg);
            return 1;
        } else {
            if (g_in_path) {
                fprintf(stderr, "a68-pir: multiple input files are not supported\n");
                return 1;
            }
            g_in_path = arg;
        }
    }

    if (!g_in_path) {
        fprintf(stderr, "a68-pir: missing input .a68 file\n");
        return 1;
    }

    g_in_fp = fopen(g_in_path, "rb");
    if (!g_in_fp) {
        fprintf(stderr, "a68-pir: cannot open '%s': %s\n", g_in_path, strerror(errno));
        return 1;
    }

    if (g_out_path && strcmp(g_out_path, "-") != 0) {
        g_out_fp = fopen(g_out_path, "wb");
        if (!g_out_fp) {
            fprintf(stderr, "a68-pir: cannot create '%s': %s\n", g_out_path, strerror(errno));
            fclose(g_in_fp);
            g_in_fp = NULL;
            return 1;
        }
    } else {
        g_out_fp = stdout;
    }

    return 0;
}

int8_t __a68f_readline(A68Vec line, int64_t *size) {
    if (!g_in_fp) {
        if (size) *size = 0;
        return 0;
    }
    intptr_t max_len = line.len;
    if (max_len <= 0) {
        if (size) *size = 0;
        return 0;
    }
    int c = fgetc(g_in_fp);
    if (c == EOF) {
        if (size) *size = 0;
        return 0;
    }
    intptr_t n = 0;
    while (c != EOF && c != '\n') {
        if (c != '\r') {
            if (n < max_len) {
                line.ptr[n++] = (uint8_t)c;
            }
        }
        c = fgetc(g_in_fp);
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
    if (size) *size = (int64_t)n;
    return 1;
}

void __a68f_fault(A68Vec msg, int64_t severity) {
    fprintf(stderr, "%s:%" PRId64 ": ", g_in_path ? g_in_path : "<input>", g_line_no);
    if (msg.ptr && msg.len > 0) {
        fwrite(msg.ptr, 1u, (size_t)msg.len, stderr);
    }
    fputc('\n', stderr);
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
    intptr_t n = word.len;
    if (n <= 0 || n >= (intptr_t)sizeof(tmp)) return bold ? 156 : 176;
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
    fprintf(g_out_fp, "R %" PRId64 " %" PRId64, tag, ll);
}

void __a68f_i(int64_t v) {
    if (!g_out_fp) return;
    fprintf(g_out_fp, " %" PRId64, v);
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
    fputc('\n', g_out_fp);
}

static FILE *open_mod_spec(const char *modname) {
    char path[1024];
    for (int i = 0; i < g_n_incdirs; i++) {
        snprintf(path, sizeof(path), "%s/%s.a68m", g_incdirs[i], modname);
        FILE *fp = fopen(path, "rb");
        if (fp) return fp;
    }
    snprintf(path, sizeof(path), "%s/%s.a68m", g_out_dir, modname);
    FILE *fp = fopen(path, "rb");
    if (fp) return fp;
    snprintf(path, sizeof(path), "%s.a68m", modname);
    return fopen(path, "rb");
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

    FILE *fp = open_mod_spec(mname);
    if (!fp) return -1;
    if (g_n_mods >= A68F_MAX_MODS) {
        fclose(fp);
        return -1;
    }

    A68LoadedMod *m = &g_mods[g_n_mods];
    memset(m, 0, sizeof(*m));
    strncpy(m->name, mname, 32);
    m->name[32] = '\0';

    char hdr[32];
    long long m_type = -1, s_no = 0, s_nl = 0, s_ng = 0;
    size_t ka_len = 0;
    if (fscanf(fp, "%31s %lld %lld %lld %lld %zu ", hdr, &m_type, &s_no, &s_nl, &s_ng, &ka_len) != 6 ||
        strcmp(hdr, "A68M1") != 0) {
        fclose(fp);
        return -1;
    }
    m->type = (int64_t)m_type;
    m->spec_no = (int64_t)s_no;
    m->spec_nl = (int64_t)s_nl;
    m->spec_ng = (int64_t)s_ng;
    m->ka_len = ka_len;
    m->ka = (uint8_t *)__a68_alloc((int64_t)(ka_len > 0 ? ka_len : 1));
    for (size_t i = 0; i < ka_len; i++) {
        int hi = hex_val((char)fgetc(fp));
        int lo = hex_val((char)fgetc(fp));
        if (hi < 0 || lo < 0) {
            fclose(fp);
            return -1;
        }
        m->ka[i] = (uint8_t)((hi << 4) | lo);
    }
    fclose(fp);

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
        v.len = (intptr_t)m->ka_len;
    }
    return v;
}

void __a68f_save_spec(const uint8_t *modname, int64_t no, int64_t nl, int64_t ng, A68Vec ka) {
    char mname[33];
    id_to_cstr(modname, mname);
    if (!mname[0]) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.a68m", g_out_dir, mname);
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "a68_front: cannot write module spec '%s': %s\n", path, strerror(errno));
        g_error_count++;
        return;
    }
    size_t len = (ka.ptr && ka.len > 0) ? (size_t)ka.len : 0u;
    fprintf(fp, "A68M1 -1 %" PRId64 " %" PRId64 " %" PRId64 " %zu ", no, nl, ng, len);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        fputc(hex[(ka.ptr[i] >> 4) & 0xFu], fp);
        fputc(hex[ka.ptr[i] & 0xFu], fp);
    }
    fputc('\n', fp);
    fclose(fp);
}

void __a68f_finish(int64_t rc) {
    if (g_in_fp) {
        fclose(g_in_fp);
        g_in_fp = NULL;
    }
    if (g_out_fp && g_out_fp != stdout) {
        fclose(g_out_fp);
        g_out_fp = NULL;
    }
    if (rc != 0 || g_error_count > 0) {
        if (g_out_path) remove(g_out_path);
        exit(1);
    }
}

/* ========================================================================= */
/* Algol 68 String / Vector / Formatting Runtime                             */
/* ========================================================================= */

A68Vec __a68_str_pack(const uint8_t *data, int64_t len, int64_t byte_stride) {
    A68Vec r;
    if (!data || len <= 0) {
        r.ptr = NULL;
        r.len = 0;
        return r;
    }
    if (byte_stride == 1) {
        r.ptr = (uint8_t *)(uintptr_t)data;
        r.len = (intptr_t)len;
        return r;
    }
    uint8_t *p = (uint8_t *)__a68_alloc(len + 1);
    for (int64_t i = 0; i < len; i++) {
        p[i] = data[i * byte_stride];
    }
    p[len] = 0;
    r.ptr = p;
    r.len = (intptr_t)len;
    return r;
}

A68Vec __a68_str_concat(A68Vec a, A68Vec b) {
    intptr_t la = (a.ptr && a.len > 0) ? a.len : 0;
    intptr_t lb = (b.ptr && b.len > 0) ? b.len : 0;
    intptr_t tot = la + lb;
    uint8_t *p = (uint8_t *)__a68_alloc((int64_t)(tot + 1));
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
    intptr_t lb = (b.ptr && b.len > 0) ? b.len : 0;
    uint8_t *p = (uint8_t *)__a68_alloc((int64_t)(lb + 2));
    p[0] = a;
    if (lb > 0) memcpy(p + 1, b.ptr, (size_t)lb);
    p[lb + 1] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = lb + 1;
    return r;
}

A68Vec __a68_str_concat_sc(A68Vec a, uint8_t b) {
    intptr_t la = (a.ptr && a.len > 0) ? a.len : 0;
    uint8_t *p = (uint8_t *)__a68_alloc((int64_t)(la + 2));
    if (la > 0) memcpy(p, a.ptr, (size_t)la);
    p[la] = b;
    p[la + 1] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = la + 1;
    return r;
}

int64_t __a68_str_cmp(A68Vec a, A68Vec b) {
    intptr_t la = (a.ptr && a.len > 0) ? a.len : 0;
    intptr_t lb = (b.ptr && b.len > 0) ? b.len : 0;
    intptr_t ml = (la < lb) ? la : lb;
    if (ml > 0) {
        int c = memcmp(a.ptr, b.ptr, (size_t)ml);
        if (c != 0) return (c < 0) ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

A68Vec __a68_str_mult(int64_t n, A68Vec s) {
    if (n <= 0 || !s.ptr || s.len <= 0) {
        A68Vec r;
        r.ptr = (uint8_t *)__a68_alloc_zero(1);
        r.len = 0;
        return r;
    }
    intptr_t tot = (intptr_t)n * s.len;
    uint8_t *p = (uint8_t *)__a68_alloc((int64_t)(tot + 1));
    for (int64_t i = 0; i < n; i++) {
        memcpy(p + i * s.len, s.ptr, (size_t)s.len);
    }
    p[tot] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = tot;
    return r;
}

A68Vec __a68_char_mult(int64_t n, uint8_t c) {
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
    r.len = (intptr_t)n;
    return r;
}

A68Vec __a68_whole(int64_t v, int64_t width) {
    char num[64];
    int len = 0;
    if (width > 0) {
        len = snprintf(num, sizeof(num), "%+" PRId64, v);
    } else {
        len = snprintf(num, sizeof(num), "%" PRId64, v);
    }
    int64_t aw = (width < 0) ? -width : width;
    if (aw == 0) {
        return __a68_boot_cstr_to_vec(num);
    }
    uint8_t *p = (uint8_t *)__a68_alloc(aw + 1);
    if (len > aw) {
        memset(p, '*', (size_t)aw);
    } else {
        int64_t pad = aw - len;
        if (pad > 0) memset(p, ' ', (size_t)pad);
        memcpy(p + pad, num, (size_t)len);
    }
    p[aw] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = (intptr_t)aw;
    return r;
}

A68Vec __a68_fixed(double v, int64_t width, int64_t after) {
    char num[128];
    int af = (after > 0) ? (int)after : 0;
    int len = (width > 0)
                  ? snprintf(num, sizeof(num), "%+.*f", af, v)
                  : snprintf(num, sizeof(num), "%.*f", af, v);
    int64_t aw = (width < 0) ? -width : width;
    if (aw == 0) return __a68_boot_cstr_to_vec(num);
    uint8_t *p = (uint8_t *)__a68_alloc(aw + 1);
    if (len > aw) {
        memset(p, '*', (size_t)aw);
    } else {
        int64_t pad = aw - len;
        if (pad > 0) memset(p, ' ', (size_t)pad);
        memcpy(p + pad, num, (size_t)len);
    }
    p[aw] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = (intptr_t)aw;
    return r;
}

A68Vec __a68_float(double v, int64_t width, int64_t after, int64_t expw) {
    (void)expw;
    char num[128];
    int af = (after > 0) ? (int)after : 0;
    int len = (width > 0)
                  ? snprintf(num, sizeof(num), "%+.*e", af, v)
                  : snprintf(num, sizeof(num), "%.*e", af, v);
    int64_t aw = (width < 0) ? -width : width;
    if (aw == 0) return __a68_boot_cstr_to_vec(num);
    uint8_t *p = (uint8_t *)__a68_alloc(aw + 1);
    if (len > aw) {
        memset(p, '*', (size_t)aw);
    } else {
        int64_t pad = aw - len;
        if (pad > 0) memset(p, ' ', (size_t)pad);
        memcpy(p + pad, num, (size_t)len);
    }
    p[aw] = 0;
    A68Vec r;
    r.ptr = p;
    r.len = (intptr_t)aw;
    return r;
}

/* ========================================================================= */
/* Algol 68 Standard Transput (print / read)                                 */
/* ========================================================================= */

void __a68_print_int(int64_t v) {
    printf("%" PRId64, v);
}

void __a68_print_real(double v) {
    printf("%.10g", v);
}

void __a68_print_bool(int8_t v) {
    fputc(v ? 'T' : 'F', stdout);
}

void __a68_print_char(uint8_t c) {
    fputc((int)c, stdout);
}

void __a68_print_str(A68Vec s) {
    if (s.ptr && s.len > 0) {
        fwrite(s.ptr, 1u, (size_t)s.len, stdout);
    }
}

void __a68_print_bits(uint64_t b) {
    printf("16r%" PRIx64, b);
}

void __a68_print_compl(double re, double im) {
    printf("%.10g%+.10gi", re, im);
}

void __a68_print_newline(void) {
    fputc('\n', stdout);
}

void __a68_print_space(void) {
    fputc(' ', stdout);
}

int64_t __a68_read_int(void) {
    long long v = 0;
    if (scanf("%lld", &v) != 1) return 0;
    return (int64_t)v;
}

double __a68_read_real(void) {
    double v = 0.0;
    if (scanf("%lf", &v) != 1) return 0.0;
    return v;
}

uint8_t __a68_read_char(void) {
    int c = fgetc(stdin);
    return (c == EOF) ? 0u : (uint8_t)c;
}

int8_t __a68_read_bool(void) {
    int c;
    do {
        c = fgetc(stdin);
    } while (c != EOF && isspace(c));
    return (c == 'T' || c == 't' || c == '1') ? 1 : 0;
}

A68Vec __a68_read_line(void) {
    size_t cap = 128;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)__a68_alloc((int64_t)cap);
    int c;
    while ((c = fgetc(stdin)) != EOF && c != '\n') {
        if (c == '\r') continue;
        if (len + 1 >= cap) {
            cap *= 2;
            uint8_t *nb = (uint8_t *)realloc(buf, cap);
            if (!nb) exit(1);
            buf = nb;
        }
        buf[len++] = (uint8_t)c;
    }
    buf[len] = 0;
    A68Vec v;
    v.ptr = buf;
    v.len = (intptr_t)len;
    return v;
}

/* ========================================================================= */
/* Algol 68 Math & Numeric Operators                                         */
/* ========================================================================= */

int64_t __a68_ipow(int64_t base, int64_t exp) {
    if (exp < 0) return 0;
    int64_t res = 1;
    int64_t b = base;
    uint64_t e = (uint64_t)exp;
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

double __a68_ripow(double base, int64_t exp) {
    return pow(base, (double)exp);
}

int64_t __a68_entier(double x) {
    return (int64_t)floor(x);
}

int64_t __a68_round(double x) {
    return (int64_t)llround(x);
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

void *__a68_memmove(void *dst, const void *src, int64_t n) {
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

int64_t __a68f_ptr_size(void) {
    if (g_target_triple && g_target_triple[0]) {
        if (strstr(g_target_triple, "i386") || strstr(g_target_triple, "arm-") ||
            strstr(g_target_triple, "riscv32") || strstr(g_target_triple, "wasm32") ||
            strstr(g_target_triple, "mips-") || strstr(g_target_triple, "ppc-") ||
            strstr(g_target_triple, "powerpc-") || strstr(g_target_triple, "sparc-")) {
            return 4;
        }
    }
    return 8;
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
    fprintf(stderr, "a68-pir: error: ");
    if (msg.ptr && msg.len > 0) fwrite(msg.ptr, 1u, (size_t)msg.len, stderr);
    fputc('\n', stderr);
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
    b->data = (char *)realloc(b->data, ncap);
    if (!b->data) {
        fprintf(stderr, "a68-pir: out of memory in output buffer\n");
        exit(1);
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
    g_tbufs = (A68TextBuf *)realloc(g_tbufs, ncap * sizeof(A68TextBuf));
    if (!g_tbufs) {
        fprintf(stderr, "a68-pir: out of memory in buffer table\n");
        exit(1);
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
    for (intptr_t i = 0; i < s.len; i++) {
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
        fwrite(g_tbufs[bid].data, 1u, g_tbufs[bid].len, g_out_fp);
    }
}
