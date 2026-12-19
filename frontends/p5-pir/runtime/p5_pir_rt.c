/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * ISO/IEC 7185 Standard Pascal runtime for p5-pir (Pascal-P5 -> PIR v1.0.0).
 * Strict C99 built on the PIR Platform Abstraction Layer (runtime/pir_os.h
 * and runtime/pir_rt_bufio.h), zero direct OS/POSIX or FILE* calls.
 *
 * Serves both:
 *   1. Stage 1 pure-PML bootstrap of pcom.pas (boot/pascal.pml)
 *   2. All user Pascal programs and self-hosted Stage 2/3 pcom compiled by p5-pir
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

/* ========================================================================= */
/* Error / Trap Reporting                                                    */
/* ========================================================================= */

void __p5_trap(const char *msg);
void __p5_trap_code(int64_t code);

static void p5_stderr_write(const char *s, size_t len) {
    if (len > 0) {
        (void)__pir_os_fd_write(PIR_FD_STDERR, s, (int64_t)len);
    }
}

static void p5_stderr_puts(const char *s) {
    if (s) p5_stderr_write(s, strlen(s));
}

void __p5_trap(const char *msg) {
    p5_stderr_puts("*** P5 runtime error: ");
    p5_stderr_puts(msg ? msg : "fault");
    p5_stderr_write("\n", 1);
    __pir_os_exit(1);
}

void __p5_trap_code(int64_t code) {
    static const char *const msgs[] = {
        "runtime fault",                /* 0 */
        "value out of range",           /* 1 */
        "division by zero",             /* 2 */
        "invalid divisor in mod",       /* 3 */
        "arithmetic overflow",          /* 4 */
        "case index out of range",      /* 5 */
        "dereference of nil pointer",   /* 6 */
        "uninitialized pointer",        /* 7 */
        "variant not active",           /* 8 */
        "set element out of range",     /* 9 */
        "pack/unpack out of bounds",    /* 10 */
        "real argument out of range",   /* 11 */
        "change to allocated tagfield", /* 12 */
        "access to tag-allocated rec",  /* 13 */
        "new/dispose tags mismatch",    /* 14 */
        "invalid math argument",        /* 15 */
    };
    const char *m = (code >= 0 && (size_t)code < sizeof(msgs) / sizeof(msgs[0]))
                        ? msgs[code]
                        : "runtime fault";
    __p5_trap(m);
}

/* ========================================================================= */
/* Interprocedural Goto (IPJ) Unwind Payload                                 */
/* ========================================================================= */

typedef struct {
    void *target_frame;
    int64_t label_id;
} P5IpjExn;

static P5IpjExn g_ipj_exn;

void *__p5_ipj_make(void *target_frame, int64_t label_id);
void *__p5_ipj_frame(void *exn);
int64_t __p5_ipj_label(void *exn);

void *__p5_ipj_make(void *target_frame, int64_t label_id) {
    g_ipj_exn.target_frame = target_frame;
    g_ipj_exn.label_id = label_id;
    return (void *)&g_ipj_exn;
}

void *__p5_ipj_frame(void *exn) {
    if (!exn) return NULL;
    return ((const P5IpjExn *)exn)->target_frame;
}

int64_t __p5_ipj_label(void *exn) {
    if (!exn) return -1;
    return ((const P5IpjExn *)exn)->label_id;
}

/* ========================================================================= */
/* ISO 7185 File System (Text + Binary Files)                                */
/* ========================================================================= */

#define P5_MAX_FILES 256

/* Reserved logical file numbers matching Pascal-P5 (pint.pas) */
#define P5_LFN_INPUT  1
#define P5_LFN_OUTPUT 2
#define P5_LFN_PRD    3
#define P5_LFN_PRR    4

typedef enum {
    P5_FCLOSED = 0,
    P5_FREAD   = 1,
    P5_FWRITE  = 2
} P5FileState;

typedef struct {
    PirBufFile bf;
    const uint8_t *owner_var; /* owning Pascal file variable address (for slot reuse) */
    P5FileState state;
    bool is_binary;
    bool has_la;      /* text lookahead valid */
    bool la_eof;      /* text EOF reached */
    bool la_eoln;     /* text current lookahead is end-of-line */
    bool last_was_eoln; /* true at start of file or right after newline */
    bool dirty_line;    /* true if text written since last newline/rewrite/page */
    unsigned char la_ch; /* text lookahead char (' ' if la_eoln) */
    bool bin_buf;     /* binary buffer valid */
    bool bin_eof;     /* binary EOF flag */
} P5FileSlot;

static P5FileSlot g_files[P5_MAX_FILES];
static int g_next_lfn = 5;
static bool g_inited = false;
static uint8_t *g_globals_base = NULL;

void __p5_init(uint8_t *globals_base, int64_t globals_size);
void __p5_fini(void);

static void p5_slot_clear(P5FileSlot *s) {
    memset(s, 0, sizeof(*s));
    pir_bf_init_fd(&s->bf, -1, 0);
}

static void p5_ensure_init(void) {
    if (g_inited) return;
    g_inited = true;
    for (int i = 0; i < P5_MAX_FILES; i++) {
        p5_slot_clear(&g_files[i]);
    }
    /* Standard input (lazy read) */
    pir_bf_init_fd(&g_files[P5_LFN_INPUT].bf, PIR_FD_STDIN, 0);
    g_files[P5_LFN_INPUT].state = P5_FREAD;
    g_files[P5_LFN_INPUT].last_was_eoln = true;
    /* Standard output */
    pir_bf_init_fd(&g_files[P5_LFN_OUTPUT].bf, PIR_FD_STDOUT, 0);
    g_files[P5_LFN_OUTPUT].state = P5_FWRITE;
    /* prd and prr stay closed until reset/rewrite (or lazy open on use) */
    g_files[P5_LFN_PRD].state = P5_FCLOSED;
    g_files[P5_LFN_PRR].state = P5_FCLOSED;
    (void)__pir_os_atexit(__p5_fini);
}

void __p5_init(uint8_t *globals_base, int64_t globals_size) {
    p5_ensure_init();
    g_globals_base = globals_base;
    if (globals_base && globals_size >= 8) {
        globals_base[0] = P5_LFN_INPUT;
        globals_base[2] = P5_LFN_OUTPUT;
        globals_base[4] = P5_LFN_PRD;
        globals_base[6] = P5_LFN_PRR;
    } else if (globals_base) {
        if (globals_size >= 1) globals_base[0] = P5_LFN_INPUT;
        if (globals_size >= 3) globals_base[2] = P5_LFN_OUTPUT;
        if (globals_size >= 5) globals_base[4] = P5_LFN_PRD;
        if (globals_size >= 7) globals_base[6] = P5_LFN_PRR;
    }
}

void __p5_fini(void) {
    if (!g_inited) return;
    for (int i = 1; i < P5_MAX_FILES; i++) {
        if (g_files[i].bf.fd >= 0) {
            if (g_files[i].state == P5_FWRITE) {
                (void)pir_bf_flush(&g_files[i].bf);
            }
            if (g_files[i].bf.owned) {
                (void)pir_bf_close(&g_files[i].bf);
                g_files[i].state = P5_FCLOSED;
            }
        }
    }
}

/* Resolve file pointer `f` to logical file number (assigning or reusing one if 0). */
static int p5_get_lfn(uint8_t *f) {
    p5_ensure_init();
    if (!f) __p5_trap("null file pointer");
    int lfn = (int)f[0];
    if (lfn == 0) {
        for (int i = 5; i < g_next_lfn; i++) {
            if (g_files[i].owner_var == f) {
                if (g_files[i].bf.fd >= 0 && g_files[i].bf.owned) {
                    (void)pir_bf_close(&g_files[i].bf);
                }
                lfn = i;
                break;
            }
        }
        if (lfn == 0) {
            if (g_next_lfn >= P5_MAX_FILES) {
                __p5_trap("too many open files");
            }
            lfn = g_next_lfn++;
        }
        f[0] = (uint8_t)lfn;
        p5_slot_clear(&g_files[lfn]);
        g_files[lfn].owner_var = f;
    }
    if (lfn < 1 || lfn >= P5_MAX_FILES) {
        __p5_trap("invalid file descriptor");
    }
    return lfn;
}

static void p5_text_prime(P5FileSlot *s) {
    if (s->has_la) return;
    if (s->bf.fd < 0) {
        s->has_la = true;
        s->la_eof = true;
        s->la_eoln = false;
        s->la_ch = ' ';
        return;
    }
    int32_t c = pir_bf_getc(&s->bf);
    if (c == '\r') {
        int32_t next = pir_bf_getc(&s->bf);
        if (next != '\n' && next >= 0) {
            (void)pir_bf_ungetc(&s->bf, next);
        }
        c = '\n';
    }
    s->has_la = true;
    if (c < 0) {
        if (!s->last_was_eoln) {
            /* ISO 7185 §6.4.3.5: every non-empty text line ends with eoln before eof */
            s->last_was_eoln = true;
            s->la_eof = false;
            s->la_eoln = true;
            s->la_ch = ' ';
        } else {
            s->la_eof = true;
            s->la_eoln = false;
            s->la_ch = ' ';
        }
    } else if (c == '\n') {
        s->last_was_eoln = true;
        s->la_eof = false;
        s->la_eoln = true;
        s->la_ch = ' ';
    } else {
        s->last_was_eoln = false;
        s->la_eof = false;
        s->la_eoln = false;
        s->la_ch = (unsigned char)c;
    }
}

static void p5_text_reset_la(P5FileSlot *s) {
    s->state = P5_FREAD;
    s->is_binary = false;
    s->has_la = false;
    s->la_eof = false;
    s->la_eoln = false;
    s->last_was_eoln = true;
    s->la_ch = ' ';
}

static char *p5_getenv_dup(const char *name) {
    int64_t n = __pir_os_getenv(name, NULL, 0);
    if (n <= 0) return NULL;
    char *buf = (char *)__pir_os_alloc(n + 1);
    if (!buf) __p5_trap("out of memory");
    int64_t n2 = __pir_os_getenv(name, buf, n + 1);
    if (n2 <= 0) {
        __pir_os_free(buf);
        return NULL;
    }
    return buf;
}

static void p5_open_prd(P5FileSlot *s) {
    if (s->bf.fd >= 0 && s->bf.owned) {
        (void)pir_bf_close(&s->bf);
    }
    char *env_path = p5_getenv_dup("P5_PRD");
    const char *path = env_path ? env_path : "prd";
    int32_t rc = pir_bf_open(&s->bf, path, PIR_O_RDONLY, 0);
    if (rc < 0) {
        char ebuf[128];
        p5_stderr_puts("*** P5 runtime error: cannot open prd '");
        p5_stderr_puts(path);
        int en = snprintf(ebuf, sizeof(ebuf), "' (err=%d)\n", (int)rc);
        if (en > 0) p5_stderr_write(ebuf, (size_t)en);
        __pir_os_free(env_path);
        __pir_os_exit(1);
    }
    __pir_os_free(env_path);
    p5_text_reset_la(s);
}

static void p5_open_prr(P5FileSlot *s) {
    if (s->bf.fd >= 0 && s->bf.owned) {
        (void)pir_bf_close(&s->bf);
    }
    char *env_path = p5_getenv_dup("P5_PRR");
    const char *path = env_path ? env_path : "prr";
    int32_t rc = pir_bf_open(&s->bf, path, PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0666);
    if (rc < 0) {
        char ebuf[128];
        p5_stderr_puts("*** P5 runtime error: cannot open prr '");
        p5_stderr_puts(path);
        int en = snprintf(ebuf, sizeof(ebuf), "' (err=%d)\n", (int)rc);
        if (en > 0) p5_stderr_write(ebuf, (size_t)en);
        __pir_os_free(env_path);
        __pir_os_exit(1);
    }
    __pir_os_free(env_path);
    s->state = P5_FWRITE;
    s->is_binary = false;
    s->has_la = false;
}

static P5FileSlot *p5_require_text_read(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (lfn == P5_LFN_PRD && s->state == P5_FCLOSED) {
        p5_open_prd(s);
    }
    if (s->state != P5_FREAD) {
        __p5_trap("file not open for reading");
    }
    return s;
}

static P5FileSlot *p5_require_text_write(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (lfn == P5_LFN_PRR && s->state == P5_FCLOSED) {
        p5_open_prr(s);
    }
    if (s->state != P5_FWRITE) {
        __p5_trap("file not open for writing");
    }
    return s;
}

/* Text file operations (CSP) */
void __p5_rsf(uint8_t *f);
void __p5_rwf(uint8_t *f);
void __p5_get(uint8_t *f);
void __p5_put(uint8_t *f);
void __p5_fbv(uint8_t *f);
int64_t __p5_eof(uint8_t *f);
int64_t __p5_eln(uint8_t *f);
void __p5_rln(uint8_t *f);
void __p5_wln(uint8_t *f);
void __p5_pag(uint8_t *f);
void __p5_wri(uint8_t *f, int64_t v, int64_t w);
void __p5_wrc(uint8_t *f, int64_t c, int64_t w);
void __p5_wrb(uint8_t *f, int64_t b, int64_t w);
void __p5_wrs(uint8_t *f, const uint8_t *str, int64_t w, int64_t l);
void __p5_wrr(uint8_t *f, double r, int64_t w);
void __p5_wrf(uint8_t *f, double r, int64_t w, int64_t frac);
void __p5_rdi(uint8_t *f, void *dst);
void __p5_rib(uint8_t *f, void *dst, int64_t mn, int64_t mx);
void __p5_rdr(uint8_t *f, void *dst);
void __p5_rdc(uint8_t *f, uint8_t *dst);
void __p5_rcb(uint8_t *f, uint8_t *dst, int64_t mn, int64_t mx);

void __p5_rsf(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (lfn == P5_LFN_PRD) {
        p5_open_prd(s);
        return;
    }
    if (lfn == P5_LFN_INPUT) {
        p5_text_reset_la(s);
        return;
    }
    if (lfn == P5_LFN_OUTPUT || lfn == P5_LFN_PRR) {
        __p5_trap("reset on output file");
    }
    if (s->bf.fd < 0) {
        if (pir_bf_open_temp(&s->bf) != PIR_OK) __p5_trap("temp file open failed");
    } else {
        if (s->state == P5_FWRITE) {
            (void)pir_bf_flush(&s->bf);
        }
        if (pir_bf_seek(&s->bf, 0, PIR_SEEK_SET) < 0) __p5_trap("file rewind failed");
    }
    p5_text_reset_la(s);
}

void __p5_rwf(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (lfn == P5_LFN_PRR) {
        p5_open_prr(s);
        s->dirty_line = false;
        return;
    }
    if (lfn == P5_LFN_OUTPUT) {
        s->state = P5_FWRITE;
        s->dirty_line = false;
        return;
    }
    if (lfn == P5_LFN_INPUT || lfn == P5_LFN_PRD) {
        __p5_trap("rewrite on input file");
    }
    if (s->bf.fd >= 0 && s->bf.owned) {
        (void)pir_bf_close(&s->bf);
    }
    if (pir_bf_open_temp(&s->bf) != PIR_OK) __p5_trap("temp file open failed");
    s->state = P5_FWRITE;
    s->is_binary = false;
    s->has_la = false;
    s->dirty_line = false;
}

void __p5_get(uint8_t *f) {
    P5FileSlot *s = p5_require_text_read(f);
    p5_text_prime(s);
    if (s->la_eof) {
        __p5_trap("end of file on get");
    }
    s->has_la = false;
    /* Keep f[1] synchronized on demand via fbv; update eagerly if needed */
}

void __p5_put(uint8_t *f) {
    P5FileSlot *s = p5_require_text_write(f);
    (void)pir_bf_putc(&s->bf, (int32_t)f[1]);
    s->dirty_line = true;
}

void __p5_fbv(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (lfn == P5_LFN_PRD && s->state == P5_FCLOSED) {
        p5_open_prd(s);
    } else if (lfn == P5_LFN_PRR && s->state == P5_FCLOSED) {
        p5_open_prr(s);
    }
    if (s->state == P5_FCLOSED) {
        __p5_trap("file is not open");
    }
    if (s->state == P5_FREAD) {
        p5_text_prime(s);
        if (s->la_eof) {
            __p5_trap("end of file on buffer access");
        }
        f[1] = s->la_ch;
    }
}

int64_t __p5_eof(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (lfn == P5_LFN_PRD && s->state == P5_FCLOSED) {
        p5_open_prd(s);
    } else if (lfn == P5_LFN_PRR && s->state == P5_FCLOSED) {
        p5_open_prr(s);
    }
    if (s->state == P5_FWRITE) {
        return 1;
    }
    if (s->state != P5_FREAD) {
        __p5_trap("file is not open");
    }
    p5_text_prime(s);
    return s->la_eof ? 1 : 0;
}

int64_t __p5_eln(uint8_t *f) {
    P5FileSlot *s = p5_require_text_read(f);
    p5_text_prime(s);
    if (s->la_eof) {
        /* Note: pint.pas allows eoln(prd) at eof -> false, traps on other files per ISO 7185 */
        if (s == &g_files[P5_LFN_PRD]) return 0;
        __p5_trap("end of file on eoln");
    }
    return s->la_eoln ? 1 : 0;
}

void __p5_rln(uint8_t *f) {
    P5FileSlot *s = p5_require_text_read(f);
    p5_text_prime(s);
    if (s->la_eof) {
        __p5_trap("end of file on readln");
    }
    while (!s->la_eof && !s->la_eoln) {
        s->has_la = false;
        p5_text_prime(s);
    }
    if (s->la_eoln) {
        s->has_la = false;
    }
}

void __p5_wln(uint8_t *f) {
    P5FileSlot *s = p5_require_text_write(f);
    (void)pir_bf_putc(&s->bf, '\n');
    s->dirty_line = false;
}

void __p5_pag(uint8_t *f) {
    P5FileSlot *s = p5_require_text_write(f);
    if (s->dirty_line) {
        (void)pir_bf_putc(&s->bf, '\n');
        s->dirty_line = false;
    }
    (void)pir_bf_putc(&s->bf, '\f');
}

static void p5_write_rep(PirBufFile *bf, int32_t ch, int64_t count) {
    for (int64_t i = 0; i < count; i++) {
        (void)pir_bf_putc(bf, ch);
    }
}

void __p5_wri(uint8_t *f, int64_t v, int64_t w) {
    P5FileSlot *s = p5_require_text_write(f);
    if (w < 1) __p5_trap("write width < 1");
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
    if (n < 0) return;
    int64_t len = (int64_t)n;
    if (w > len) {
        p5_write_rep(&s->bf, ' ', w - len);
    }
    (void)pir_bf_write(&s->bf, buf, len);
    s->dirty_line = true;
}

void __p5_wrc(uint8_t *f, int64_t c, int64_t w) {
    P5FileSlot *s = p5_require_text_write(f);
    if (w < 1) __p5_trap("write width < 1");
    p5_write_rep(&s->bf, ' ', w - 1);
    (void)pir_bf_putc(&s->bf, (int32_t)(c & 0xFF));
    s->dirty_line = true;
}

void __p5_wrb(uint8_t *f, int64_t b, int64_t w) {
    P5FileSlot *s = p5_require_text_write(f);
    if (w < 1) __p5_trap("write width < 1");
    const char *txt = b ? "true" : "false";
    int64_t len = b ? 4 : 5;
    if (w > len) {
        p5_write_rep(&s->bf, ' ', w - len);
        (void)pir_bf_write(&s->bf, txt, len);
    } else {
        (void)pir_bf_write(&s->bf, txt, w);
    }
    s->dirty_line = true;
}

void __p5_wrs(uint8_t *f, const uint8_t *str, int64_t w, int64_t l) {
    P5FileSlot *s = p5_require_text_write(f);
    if (w < 1) __p5_trap("write width < 1");
    if (w > l) {
        p5_write_rep(&s->bf, ' ', w - l);
        if (l > 0) (void)pir_bf_write(&s->bf, str, l);
    } else {
        if (w > 0) (void)pir_bf_write(&s->bf, str, w);
    }
    s->dirty_line = true;
}

void __p5_wrr(uint8_t *f, double r, int64_t w) {
    P5FileSlot *s = p5_require_text_write(f);
    if (w < 1) __p5_trap("write width < 1");
    /* ISO 7185 §6.9.3.4.1: [ '-' | ' ' ] d '.' d..d 'e' [ '+' | '-' ] ddd */
    int64_t prec64 = w - 8;
    int prec = (prec64 < 1) ? 1 : (prec64 > 17 ? 17 : (int)prec64);
    char buf[64];
    int neg = signbit(r) && r != 0.0;
    double ar = fabs(r);
    int n = snprintf(buf, sizeof(buf), "%c%.*e", neg ? '-' : ' ', prec, ar);
    if (n < 0) return;
    char *ep = strchr(buf, 'e');
    if (ep && (ep[1] == '+' || ep[1] == '-')) {
        int64_t mant_len = (int64_t)(ep - buf);
        int exp_val = atoi(ep + 2);
        (void)pir_bf_write(&s->bf, buf, mant_len);
        if (prec64 > 17) {
            p5_write_rep(&s->bf, '0', prec64 - 17);
        }
        char ebuf[32];
        int en = snprintf(ebuf, sizeof(ebuf), "e%c%03d", ep[1], exp_val);
        if (en > 0) (void)pir_bf_write(&s->bf, ebuf, (int64_t)en);
    } else {
        int64_t len = (int64_t)strlen(buf);
        if (w > len) {
            p5_write_rep(&s->bf, ' ', w - len);
        }
        (void)pir_bf_write(&s->bf, buf, len);
    }
    s->dirty_line = true;
}

void __p5_wrf(uint8_t *f, double r, int64_t w, int64_t frac) {
    P5FileSlot *s = p5_require_text_write(f);
    if (w < 1) __p5_trap("write width < 1");
    if (frac < 1) __p5_trap("write fraction < 1");
    if (r == 0.0) r = 0.0;
    const int64_t max_frac = 1074;
    int fprec = (frac > max_frac) ? (int)max_frac : (int)frac;
    int64_t extra_zeros = (isfinite(r) && frac > max_frac) ? (frac - max_frac) : 0;
    char buf[2048];
    int n = snprintf(buf, sizeof(buf), "%.*f", fprec, r);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1);
    int64_t pad = (w > (int64_t)n) ? (w - (int64_t)n) : 0;
    if (pad > extra_zeros) {
        p5_write_rep(&s->bf, ' ', pad - extra_zeros);
    }
    (void)pir_bf_write(&s->bf, buf, (int64_t)n);
    if (extra_zeros > 0) {
        p5_write_rep(&s->bf, '0', extra_zeros);
    }
    s->dirty_line = true;
}

static int64_t p5_read_int_impl(P5FileSlot *s) {
    p5_text_prime(s);
    while (!s->la_eof && s->la_ch == ' ') {
        s->has_la = false;
        p5_text_prime(s);
    }
    if (s->la_eof) __p5_trap("end of file on read integer");
    int64_t sign = 1;
    if (s->la_ch == '+') {
        s->has_la = false;
        p5_text_prime(s);
    } else if (s->la_ch == '-') {
        sign = -1;
        s->has_la = false;
        p5_text_prime(s);
    }
    if (s->la_eof || s->la_ch < '0' || s->la_ch > '9') {
        __p5_trap("invalid integer format");
    }
    uint64_t acc = 0;
    uint64_t limit = (sign < 0) ? ((uint64_t)INT64_MAX + 1ULL) : (uint64_t)INT64_MAX;
    while (!s->la_eof && s->la_ch >= '0' && s->la_ch <= '9') {
        uint64_t d = (uint64_t)(s->la_ch - '0');
        if (acc > (limit - d) / 10ULL) {
            __p5_trap("integer input overflow");
        }
        acc = acc * 10ULL + d;
        s->has_la = false;
        p5_text_prime(s);
    }
    if (sign < 0) {
        if (acc == (uint64_t)INT64_MAX + 1ULL) return INT64_MIN;
        return -(int64_t)acc;
    }
    return (int64_t)acc;
}

void __p5_rdi(uint8_t *f, void *dst) {
    P5FileSlot *s = p5_require_text_read(f);
    int64_t v = p5_read_int_impl(s);
    memcpy(dst, &v, sizeof(v));
}

static void p5_store_subrange_int(void *dst, int64_t v, int64_t mn, int64_t mx) {
    if (mn >= 0 && mx <= 255) {
        uint8_t b = (uint8_t)v;
        memcpy(dst, &b, 1);
    } else {
        memcpy(dst, &v, sizeof(v));
    }
}

void __p5_rib(uint8_t *f, void *dst, int64_t mn, int64_t mx) {
    P5FileSlot *s = p5_require_text_read(f);
    int64_t v = p5_read_int_impl(s);
    if (v < mn || v > mx) __p5_trap("value read out of range");
    p5_store_subrange_int(dst, v, mn, mx);
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    char *heap;
} P5DynBuf;

static void p5_dynbuf_push(P5DynBuf *b, char c) {
    if (b->len + 1 >= b->cap) {
        size_t ncap = b->cap * 2;
        if (ncap <= b->cap || ncap > (size_t)INT64_MAX) {
            __pir_os_free(b->heap);
            __p5_trap("real input too long");
        }
        char *nb;
        if (b->heap) {
            nb = (char *)__pir_os_realloc(b->heap, (int64_t)ncap);
        } else {
            nb = (char *)__pir_os_alloc((int64_t)ncap);
            if (nb) memcpy(nb, b->data, b->len);
        }
        if (!nb) {
            __pir_os_free(b->heap);
            __p5_trap("out of memory");
        }
        b->heap = nb;
        b->data = nb;
        b->cap = ncap;
    }
    b->data[b->len++] = c;
}

void __p5_rdr(uint8_t *f, void *dst) {
    P5FileSlot *s = p5_require_text_read(f);
    p5_text_prime(s);
    while (!s->la_eof && s->la_ch == ' ') {
        s->has_la = false;
        p5_text_prime(s);
    }
    if (s->la_eof) __p5_trap("end of file on read real");
    char stack_buf[256];
    P5DynBuf buf = { stack_buf, 0, sizeof(stack_buf), NULL };
    if (s->la_ch == '+' || s->la_ch == '-') {
        p5_dynbuf_push(&buf, (char)s->la_ch);
        s->has_la = false;
        p5_text_prime(s);
    }
    if (s->la_eof || s->la_ch < '0' || s->la_ch > '9') {
        __pir_os_free(buf.heap);
        __p5_trap("invalid real format");
    }
    while (!s->la_eof && s->la_ch >= '0' && s->la_ch <= '9') {
        p5_dynbuf_push(&buf, (char)s->la_ch);
        s->has_la = false;
        p5_text_prime(s);
    }
    if (!s->la_eof && s->la_ch == '.') {
        p5_dynbuf_push(&buf, '.');
        s->has_la = false;
        p5_text_prime(s);
        if (s->la_eof || s->la_ch < '0' || s->la_ch > '9') {
            __pir_os_free(buf.heap);
            __p5_trap("invalid real format");
        }
        while (!s->la_eof && s->la_ch >= '0' && s->la_ch <= '9') {
            p5_dynbuf_push(&buf, (char)s->la_ch);
            s->has_la = false;
            p5_text_prime(s);
        }
    }
    if (!s->la_eof && (s->la_ch == 'e' || s->la_ch == 'E')) {
        p5_dynbuf_push(&buf, 'e');
        s->has_la = false;
        p5_text_prime(s);
        if (!s->la_eof && (s->la_ch == '+' || s->la_ch == '-')) {
            p5_dynbuf_push(&buf, (char)s->la_ch);
            s->has_la = false;
            p5_text_prime(s);
        }
        if (s->la_eof || s->la_ch < '0' || s->la_ch > '9') {
            __pir_os_free(buf.heap);
            __p5_trap("invalid real format");
        }
        while (!s->la_eof && s->la_ch >= '0' && s->la_ch <= '9') {
            p5_dynbuf_push(&buf, (char)s->la_ch);
            s->has_la = false;
            p5_text_prime(s);
        }
    }
    buf.data[buf.len] = '\0';
    double r = strtod(buf.data, NULL);
    __pir_os_free(buf.heap);
    if (!isfinite(r) || fabs(r) == HUGE_VAL) {
        __p5_trap("real input overflow");
    }
    memcpy(dst, &r, sizeof(r));
}

void __p5_rdc(uint8_t *f, uint8_t *dst) {
    P5FileSlot *s = p5_require_text_read(f);
    p5_text_prime(s);
    if (s->la_eof) __p5_trap("end of file on read char");
    *dst = s->la_ch;
    s->has_la = false;
}

void __p5_rcb(uint8_t *f, uint8_t *dst, int64_t mn, int64_t mx) {
    P5FileSlot *s = p5_require_text_read(f);
    p5_text_prime(s);
    if (s->la_eof) __p5_trap("end of file on read char");
    uint8_t ch = s->la_ch;
    s->has_la = false;
    if ((int64_t)ch < mn || (int64_t)ch > mx) __p5_trap("value read out of range");
    *dst = ch;
}

/* ========================================================================= */
/* Typed Binary File Operations (file of T)                                  */
/* ========================================================================= */

void __p5_rsb(uint8_t *f);
void __p5_rwb(uint8_t *f);
void __p5_gbf(uint8_t *f, int64_t elem_size);
void __p5_pbf(uint8_t *f, int64_t elem_size);
void __p5_fvb(uint8_t *f, int64_t elem_size);
int64_t __p5_efb(uint8_t *f);
void __p5_wbf(uint8_t *f, const uint8_t *src, int64_t len);
void __p5_wbi(uint8_t *f, int64_t v);
void __p5_wbx(uint8_t *f, int64_t v);
void __p5_wbr(uint8_t *f, double r);
void __p5_wbc(uint8_t *f, int64_t c);
void __p5_wbb(uint8_t *f, int64_t b);
void __p5_rbf(uint8_t *f, uint8_t *dst, int64_t len);
void __p5_rbr(uint8_t *f, uint8_t *dst, int64_t len, int64_t mn, int64_t mx);

static P5FileSlot *p5_require_bin_read(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (s->state != P5_FREAD) __p5_trap("binary file not open for reading");
    return s;
}

static P5FileSlot *p5_require_bin_write(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (s->state != P5_FWRITE) __p5_trap("binary file not open for writing");
    return s;
}

void __p5_rsb(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (s->bf.fd < 0) __p5_trap("cannot reset unopened binary file");
    if (s->state == P5_FWRITE) {
        (void)pir_bf_flush(&s->bf);
    }
    if (pir_bf_seek(&s->bf, 0, PIR_SEEK_SET) < 0) __p5_trap("binary file rewind failed");
    s->state = P5_FREAD;
    s->is_binary = true;
    s->bin_buf = false;
    s->bin_eof = false;
}

void __p5_rwb(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (s->bf.fd >= 0 && s->bf.owned) (void)pir_bf_close(&s->bf);
    if (pir_bf_open_temp(&s->bf) != PIR_OK) __p5_trap("temp file open failed");
    s->state = P5_FWRITE;
    s->is_binary = true;
    s->bin_buf = false;
    s->bin_eof = true;
}

void __p5_fvb(uint8_t *f, int64_t elem_size) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (s->state == P5_FCLOSED) {
        __p5_trap("binary file not open");
    }
    if (s->state == P5_FREAD && !s->bin_buf) {
        int64_t n = pir_bf_read(&s->bf, f + 1, elem_size);
        if (n < elem_size) {
            s->bin_eof = true;
            __p5_trap("end of binary file");
        }
        s->bin_buf = true;
    } else if (s->state == P5_FWRITE) {
        s->bin_buf = true;
    }
}

void __p5_gbf(uint8_t *f, int64_t elem_size) {
    P5FileSlot *s = p5_require_bin_read(f);
    if (s->bin_buf) {
        s->bin_buf = false;
    } else {
        int64_t n = pir_bf_read(&s->bf, f + 1, elem_size);
        if (n < elem_size) {
            s->bin_eof = true;
            __p5_trap("end of binary file on get");
        }
    }
}

void __p5_pbf(uint8_t *f, int64_t elem_size) {
    P5FileSlot *s = p5_require_bin_write(f);
    if (!s->bin_buf) __p5_trap("binary file buffer undefined on put");
    if (pir_bf_write(&s->bf, f + 1, elem_size) != elem_size) {
        __p5_trap("binary write failed");
    }
    s->bin_buf = false;
}

int64_t __p5_efb(uint8_t *f) {
    int lfn = p5_get_lfn(f);
    P5FileSlot *s = &g_files[lfn];
    if (s->state == P5_FWRITE) return 1;
    if (s->state != P5_FREAD) __p5_trap("binary file not open");
    if (s->bin_buf) return 0;
    int32_t c = pir_bf_getc(&s->bf);
    if (c < 0) {
        s->bin_eof = true;
        return 1;
    }
    (void)pir_bf_ungetc(&s->bf, c);
    return 0;
}

void __p5_wbf(uint8_t *f, const uint8_t *src, int64_t len) {
    P5FileSlot *s = p5_require_bin_write(f);
    if (len > 0 && pir_bf_write(&s->bf, src, len) != len) {
        __p5_trap("binary write failed");
    }
    s->bin_buf = false;
}

void __p5_wbi(uint8_t *f, int64_t v) {
    __p5_wbf(f, (const uint8_t *)&v, (int64_t)sizeof(v));
}

void __p5_wbx(uint8_t *f, int64_t v) {
    uint8_t b = (uint8_t)(v & 0xFF);
    __p5_wbf(f, &b, 1);
}

void __p5_wbr(uint8_t *f, double r) {
    __p5_wbf(f, (const uint8_t *)&r, (int64_t)sizeof(r));
}

void __p5_wbc(uint8_t *f, int64_t c) {
    uint8_t b = (uint8_t)(c & 0xFF);
    __p5_wbf(f, &b, 1);
}

void __p5_wbb(uint8_t *f, int64_t b) {
    uint8_t byte_v = b ? 1 : 0;
    __p5_wbf(f, &byte_v, 1);
}

static void p5_bin_read_bytes(uint8_t *f, uint8_t *dst, size_t len) {
    P5FileSlot *s = p5_require_bin_read(f);
    if (s->bin_buf) {
        if (len > 0) memcpy(dst, f + 1, len);
        s->bin_buf = false;
    } else {
        if (len > 0 && pir_bf_read(&s->bf, dst, (int64_t)len) != (int64_t)len) {
            s->bin_eof = true;
            __p5_trap("end of binary file on read");
        }
    }
}

void __p5_rbf(uint8_t *f, uint8_t *dst, int64_t len) {
    if (len < 0) __p5_trap("invalid binary read length");
    p5_bin_read_bytes(f, dst, (size_t)len);
}

void __p5_rbr(uint8_t *f, uint8_t *dst, int64_t len, int64_t mn, int64_t mx) {
    if (len != 1 && len != 8) __p5_trap("invalid binary subrange length");
    uint8_t tmp[8];
    p5_bin_read_bytes(f, tmp, (size_t)len);
    int64_t v = 0;
    if (len == 1) {
        v = (int64_t)tmp[0];
    } else {
        memcpy(&v, tmp, sizeof(v));
    }
    if (v < mn || v > mx) __p5_trap_code(1);
    p5_store_subrange_int(dst, v, mn, mx);
}

/* ========================================================================= */
/* Heap Allocation (new / nwl / dispose / dsl / cta / ctp)                   */
/* ========================================================================= */

/*
 * Track active heap allocations in an open-addressed hash table keyed by user
 * pointer so __p5_cta / __p5_ctp never read before stack/global records (100%
 * ASan & UBSan clean, zero unaligned accesses).
 */
typedef struct {
    void *ptr;       /* NULL = empty, (void *)1 = tombstone */
    int64_t ntags;
    int64_t *tags;
} P5HeapEntry;

static P5HeapEntry *g_heap_tab = NULL;
static size_t g_heap_cap = 0;
static size_t g_heap_live = 0;
static size_t g_heap_used = 0;

static size_t p5_ptr_hash(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= (uintptr_t)0xbf58476d1ce4e5b9ULL;
    x ^= x >> 31;
    return (size_t)x;
}

static void p5_heap_rehash(size_t ncap) {
    P5HeapEntry *ntab = (P5HeapEntry *)__pir_os_calloc((int64_t)ncap, (int64_t)sizeof(P5HeapEntry));
    if (!ntab) __p5_trap("out of memory");
    size_t mask = ncap - 1;
    for (size_t i = 0; i < g_heap_cap; i++) {
        void *p = g_heap_tab[i].ptr;
        if (p && p != (void *)1) {
            size_t idx = p5_ptr_hash(p) & mask;
            while (ntab[idx].ptr != NULL) idx = (idx + 1) & mask;
            ntab[idx] = g_heap_tab[i];
        }
    }
    __pir_os_free(g_heap_tab);
    g_heap_tab = ntab;
    g_heap_cap = ncap;
    g_heap_used = g_heap_live;
}

static P5HeapEntry *p5_heap_find(const void *p) {
    if (!g_heap_tab || !p || p == (const void *)1) return NULL;
    size_t mask = g_heap_cap - 1;
    size_t idx = p5_ptr_hash(p) & mask;
    for (;;) {
        void *k = g_heap_tab[idx].ptr;
        if (!k) return NULL;
        if (k == p) return &g_heap_tab[idx];
        idx = (idx + 1) & mask;
    }
}

static void p5_heap_insert(void *p, int64_t ntags, const int64_t *tags) {
    if (g_heap_used * 2 >= g_heap_cap) {
        size_t ncap = (g_heap_cap == 0) ? 256
                    : (g_heap_live * 4 >= g_heap_cap ? g_heap_cap * 2 : g_heap_cap);
        p5_heap_rehash(ncap);
    }
    size_t mask = g_heap_cap - 1;
    size_t idx = p5_ptr_hash(p) & mask;
    size_t first_tomb = (size_t)-1;
    for (;;) {
        void *k = g_heap_tab[idx].ptr;
        if (!k) {
            size_t dst;
            if (first_tomb != (size_t)-1) {
                dst = first_tomb;
            } else {
                dst = idx;
                g_heap_used++;
            }
            g_heap_tab[dst].ptr = p;
            g_heap_tab[dst].ntags = ntags;
            g_heap_tab[dst].tags = NULL;
            if (ntags > 0) {
                g_heap_tab[dst].tags = (int64_t *)__pir_os_alloc(ntags * (int64_t)sizeof(int64_t));
                if (!g_heap_tab[dst].tags) __p5_trap("out of memory");
                memcpy(g_heap_tab[dst].tags, tags, (size_t)ntags * sizeof(int64_t));
            }
            g_heap_live++;
            return;
        }
        if (k == (void *)1 && first_tomb == (size_t)-1) {
            first_tomb = idx;
        }
        idx = (idx + 1) & mask;
    }
}

static void p5_heap_release(void *ptr, P5HeapEntry *e) {
    __pir_os_free(e->tags);
    e->tags = NULL;
    e->ntags = 0;
    e->ptr = (void *)1;
    g_heap_live--;
    __pir_os_free(ptr);
}

void *__p5_new(int64_t size);
void *__p5_nwl(int64_t size, int64_t ntags, const int64_t *tags);
void __p5_dsp(void *ptr, int64_t size);
void __p5_dsl(void *ptr, int64_t size, int64_t ntags, const int64_t *tags);
void __p5_cta(void *ptr, int64_t off, int64_t tag_idx, int64_t val, const int64_t *vtab);
void __p5_ctp(void *ptr);

void *__p5_new(int64_t size) {
    if (size < 0) __p5_trap("negative allocation size");
    void *p = __pir_os_calloc(1, size > 0 ? size : 8);
    if (!p) __p5_trap("out of memory");
    p5_heap_insert(p, 0, NULL);
    return p;
}

void *__p5_nwl(int64_t size, int64_t ntags, const int64_t *tags) {
    if (size < 0 || ntags < 0 || ntags > 64) __p5_trap("invalid variant new");
    void *p = __pir_os_calloc(1, size > 0 ? size : 8);
    if (!p) __p5_trap("out of memory");
    p5_heap_insert(p, ntags, tags);
    return p;
}

void __p5_dsp(void *ptr, int64_t size) {
    (void)size;
    if (!ptr) __p5_trap("dispose of nil pointer");
    P5HeapEntry *e = p5_heap_find(ptr);
    if (!e) __p5_trap("dispose of invalid or already-freed pointer");
    if (e->ntags != 0) __p5_trap("new/dispose tags mismatch");
    p5_heap_release(ptr, e);
}

void __p5_dsl(void *ptr, int64_t size, int64_t ntags, const int64_t *tags) {
    (void)size;
    if (!ptr) __p5_trap("dispose of nil pointer");
    P5HeapEntry *e = p5_heap_find(ptr);
    if (!e) __p5_trap("dispose of invalid or already-freed pointer");
    if (e->ntags != 0) {
        if (e->ntags != ntags) __p5_trap("new/dispose tags mismatch");
        for (int64_t i = 0; i < ntags; i++) {
            if (e->tags[i] != tags[i]) __p5_trap("new/dispose tags mismatch");
        }
    }
    p5_heap_release(ptr, e);
}

void __p5_cta(void *ptr, int64_t off, int64_t tag_idx, int64_t val, const int64_t *vtab) {
    if (!ptr) return;
    uint8_t *base = (uint8_t *)ptr - off;
    P5HeapEntry *e = p5_heap_find(base);
    if (!e) return; /* stack/global record */
    if (e->ntags >= tag_idx && tag_idx >= 1) {
        int64_t count = vtab[0];
        int64_t lo = vtab[1];
        if (val < lo) __p5_trap_code(1);
        uint64_t idx = (uint64_t)val - (uint64_t)lo;
        if (count <= 0 || idx >= (uint64_t)count) __p5_trap_code(1);
        int64_t alloc_logical = e->tags[e->ntags - tag_idx];
        if (alloc_logical != vtab[(size_t)idx + 2]) {
            __p5_trap_code(12);
        }
    }
}

void __p5_ctp(void *ptr) {
    if (!ptr) return;
    P5HeapEntry *e = p5_heap_find(ptr);
    if (e && e->ntags != 0) {
        __p5_trap_code(13);
    }
}

/* ========================================================================= */
/* 256-bit Pascal Sets (0..255, 32 bytes = 4 x uint64_t)                     */
/* ========================================================================= */

typedef struct {
    uint64_t w[4];
} P5Set;

P5Set __p5_set_empty(void);
P5Set __p5_set_elem(int64_t x);
P5Set __p5_set_range(int64_t lo, int64_t hi);
P5Set __p5_set_union(P5Set a, P5Set b);
P5Set __p5_set_inter(P5Set a, P5Set b);
P5Set __p5_set_diff(P5Set a, P5Set b);
int64_t __p5_set_in(int64_t x, P5Set s);
int64_t __p5_set_eq(P5Set a, P5Set b);
int64_t __p5_set_ne(P5Set a, P5Set b);
int64_t __p5_set_le(P5Set a, P5Set b);
int64_t __p5_set_ge(P5Set a, P5Set b);

void __p5_set_empty_p(P5Set *out);
void __p5_set_elem_p(P5Set *out, int64_t x);
void __p5_set_range_p(P5Set *out, int64_t lo, int64_t hi);
void __p5_set_union_p(P5Set *out, const P5Set *a, const P5Set *b);
void __p5_set_inter_p(P5Set *out, const P5Set *a, const P5Set *b);
void __p5_set_diff_p(P5Set *out, const P5Set *a, const P5Set *b);
int64_t __p5_set_in_p(int64_t x, const P5Set *s);
int64_t __p5_set_eq_p(const P5Set *a, const P5Set *b);
int64_t __p5_set_ne_p(const P5Set *a, const P5Set *b);
int64_t __p5_set_le_p(const P5Set *a, const P5Set *b);
int64_t __p5_set_ge_p(const P5Set *a, const P5Set *b);
void __p5_set_chk_p(const P5Set *s, int64_t lo, int64_t hi);

void __p5_set_empty_p(P5Set *out) {
    out->w[0] = out->w[1] = out->w[2] = out->w[3] = 0;
}

void __p5_set_elem_p(P5Set *out, int64_t x) {
    if (x < 0 || x > 255) __p5_trap_code(9);
    out->w[0] = out->w[1] = out->w[2] = out->w[3] = 0;
    out->w[(uint64_t)x >> 6] = 1ULL << ((uint64_t)x & 63U);
}

void __p5_set_range_p(P5Set *out, int64_t lo, int64_t hi) {
    out->w[0] = out->w[1] = out->w[2] = out->w[3] = 0;
    if (lo > hi) return;
    if (lo < 0 || hi > 255) __p5_trap_code(9);
    for (int64_t v = lo; v <= hi; v++) {
        out->w[(uint64_t)v >> 6] |= 1ULL << ((uint64_t)v & 63U);
    }
}

void __p5_set_union_p(P5Set *out, const P5Set *a, const P5Set *b) {
    for (int i = 0; i < 4; i++) out->w[i] = a->w[i] | b->w[i];
}

void __p5_set_inter_p(P5Set *out, const P5Set *a, const P5Set *b) {
    for (int i = 0; i < 4; i++) out->w[i] = a->w[i] & b->w[i];
}

void __p5_set_diff_p(P5Set *out, const P5Set *a, const P5Set *b) {
    for (int i = 0; i < 4; i++) out->w[i] = a->w[i] & ~b->w[i];
}

int64_t __p5_set_in_p(int64_t x, const P5Set *s) {
    if (x < 0 || x > 255) return 0;
    return (s->w[(uint64_t)x >> 6] & (1ULL << ((uint64_t)x & 63U))) ? 1 : 0;
}

int64_t __p5_set_eq_p(const P5Set *a, const P5Set *b) {
    return (a->w[0] == b->w[0] && a->w[1] == b->w[1] &&
            a->w[2] == b->w[2] && a->w[3] == b->w[3]) ? 1 : 0;
}

int64_t __p5_set_ne_p(const P5Set *a, const P5Set *b) {
    return __p5_set_eq_p(a, b) ? 0 : 1;
}

int64_t __p5_set_le_p(const P5Set *a, const P5Set *b) {
    for (int i = 0; i < 4; i++) {
        if ((a->w[i] & ~b->w[i]) != 0) return 0;
    }
    return 1;
}

int64_t __p5_set_ge_p(const P5Set *a, const P5Set *b) {
    return __p5_set_le_p(b, a);
}

void __p5_set_chk_p(const P5Set *s, int64_t lo, int64_t hi) {
    for (int64_t v = 0; v < lo && v <= 255; v++) {
        if (__p5_set_in_p(v, s)) __p5_trap_code(9);
    }
    int64_t start = (hi < 0) ? 0 : (hi >= 255 ? 256 : hi + 1);
    for (int64_t v = start; v <= 255; v++) {
        if (__p5_set_in_p(v, s)) __p5_trap_code(9);
    }
}

/* By-value wrappers for boot/pascal.pml */
P5Set __p5_set_empty(void) { P5Set r; __p5_set_empty_p(&r); return r; }
P5Set __p5_set_elem(int64_t x) { P5Set r; __p5_set_elem_p(&r, x); return r; }
P5Set __p5_set_range(int64_t lo, int64_t hi) { P5Set r; __p5_set_range_p(&r, lo, hi); return r; }
P5Set __p5_set_union(P5Set a, P5Set b) { P5Set r; __p5_set_union_p(&r, &a, &b); return r; }
P5Set __p5_set_inter(P5Set a, P5Set b) { P5Set r; __p5_set_inter_p(&r, &a, &b); return r; }
P5Set __p5_set_diff(P5Set a, P5Set b) { P5Set r; __p5_set_diff_p(&r, &a, &b); return r; }
int64_t __p5_set_in(int64_t x, P5Set s) { return __p5_set_in_p(x, &s); }
int64_t __p5_set_eq(P5Set a, P5Set b) { return __p5_set_eq_p(&a, &b); }
int64_t __p5_set_ne(P5Set a, P5Set b) { return __p5_set_ne_p(&a, &b); }
int64_t __p5_set_le(P5Set a, P5Set b) { return __p5_set_le_p(&a, &b); }
int64_t __p5_set_ge(P5Set a, P5Set b) { return __p5_set_ge_p(&a, &b); }

/* ========================================================================= */
/* Memory Comparison, Packed Strings, & Math Helpers                         */
/* ========================================================================= */

int64_t __p5_cmp_mem(const uint8_t *a, const uint8_t *b, int64_t len);
void __p5_str_copy(uint8_t *dst, int64_t dst_len, const char *src);
double __p5_sin(double x);
double __p5_cos(double x);
double __p5_exp(double x);
double __p5_log(double x);
double __p5_sqt(double x);
double __p5_atn(double x);
int64_t __p5_round(double x);
int64_t __p5_trunc(double x);

int64_t __p5_cmp_mem(const uint8_t *a, const uint8_t *b, int64_t len) {
    for (int64_t i = 0; i < len; i++) {
        if (a[i] != b[i]) {
            return (a[i] < b[i]) ? -1 : 1;
        }
    }
    return 0;
}

void __p5_str_copy(uint8_t *dst, int64_t dst_len, const char *src) {
    size_t slen = src ? strlen(src) : 0;
    for (int64_t i = 0; i < dst_len; i++) {
        dst[i] = ((size_t)i < slen) ? (uint8_t)src[i] : (uint8_t)' ';
    }
}

double __p5_sin(double x) { return sin(x); }
double __p5_cos(double x) { return cos(x); }

double __p5_exp(double x) {
    double r = exp(x);
    if (!isfinite(r)) __p5_trap_code(11);
    return r;
}

double __p5_log(double x) {
    if (!(x > 0.0) || !isfinite(x)) __p5_trap_code(15);
    return log(x);
}

double __p5_sqt(double x) {
    if (!(x >= 0.0) || !isfinite(x)) __p5_trap_code(15);
    return sqrt(x);
}

double __p5_atn(double x) { return atan(x); }

static int64_t p5_f64_to_i64_checked(double v) {
    if (!isfinite(v) || !(v >= -9223372036854775808.0 && v < 9223372036854775808.0)) {
        __p5_trap_code(11);
    }
    return (int64_t)v;
}

int64_t __p5_round(double x) {
    /* C99 round() is round-half-away-from-zero, exact ISO 7185 §6.6.6.3 */
    return p5_f64_to_i64_checked(round(x));
}

int64_t __p5_trunc(double x) {
    return p5_f64_to_i64_checked(trunc(x));
}

/* ========================================================================= */
/* Bootstrap-Only Convenience Wrappers (used by boot/pascal.pml for Stage 1) */
/* ========================================================================= */

uint8_t *__p5_std_output(void);
uint8_t *__p5_std_input(void);
uint8_t *__p5_std_prd(void);
uint8_t *__p5_std_prr(void);
void __p5_boot_wrc_cstr(uint8_t *f, const char *s, int64_t w);
void __p5_boot_wrc_cstr_auto(uint8_t *f, const char *s);
uint8_t __p5_boot_peek(uint8_t *f);

static uint8_t g_boot_std_files[4][2] = {
    { P5_LFN_INPUT,  0 },
    { P5_LFN_OUTPUT, 0 },
    { P5_LFN_PRD,    0 },
    { P5_LFN_PRR,    0 }
};

uint8_t *__p5_std_input(void)  { p5_ensure_init(); return g_boot_std_files[0]; }
uint8_t *__p5_std_output(void) { p5_ensure_init(); return g_boot_std_files[1]; }
uint8_t *__p5_std_prd(void)    { p5_ensure_init(); return g_boot_std_files[2]; }
uint8_t *__p5_std_prr(void)    { p5_ensure_init(); return g_boot_std_files[3]; }

void __p5_boot_wrc_cstr(uint8_t *f, const char *s, int64_t w) {
    size_t len = s ? strlen(s) : 0;
    __p5_wrs(f, (const uint8_t *)(s ? s : ""), w, (int64_t)len);
}

void __p5_boot_wrc_cstr_auto(uint8_t *f, const char *s) {
    size_t len = s ? strlen(s) : 0;
    if (len == 0) return;
    __p5_wrs(f, (const uint8_t *)s, (int64_t)len, (int64_t)len);
}

uint8_t __p5_boot_peek(uint8_t *f) {
    __p5_fbv(f);
    return f[1];
}
