/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable strict-C99 runtime for oberon-pir (Project Oberon-07 -> PIR v1.0.0 compiler).
 * Provides the C ABI backing for stdlib/ORRT.Mod, built strictly on the PIR PAL
 * (runtime/pir_os.h) and header-only buffered I/O (runtime/pir_rt_bufio.h).
 */

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

#define OR_MAX_FILES 64

void OR__ORRT__init(void);
void OR__ORRT___init(void);
void OR__ORRT__Init(int32_t argc, char **argv);
void OR__ORRT__Halt(int32_t code);
void OR__ORRT__Trap(int32_t trapno, int32_t pos);
int32_t OR__ORRT__ArgCount(void);
int32_t OR__ORRT__GetArg(int32_t idx, char *buf, int32_t buf_len);
void *OR__ORRT__Alloc(int32_t size);
void *OR__ORRT__New(int32_t size, void *td);
void OR__ORRT__Free(void *p);
void OR__ORRT__WriteChar(uint8_t ch);
void OR__ORRT__WriteErrChar(uint8_t ch);
void OR__ORRT__WriteLn(void);
void OR__ORRT__WriteErrLn(void);
void OR__ORRT__WriteStr(const char *s, int32_t s_len);
void OR__ORRT__WriteErrStr(const char *s, int32_t s_len);
void OR__ORRT__WriteInt(int32_t v, int32_t width);
void OR__ORRT__WriteHex(int32_t v);
void OR__ORRT__WriteReal(float v, int32_t width);
void OR__ORRT__WriteRealFix(float v, int32_t width, int32_t frac);
int32_t OR__ORRT__ReadChar(uint8_t *ch);
int32_t OR__ORRT__ReadInt(int32_t *v);
int32_t OR__ORRT__FileOpenRead(const char *name, int32_t name_len);
int32_t OR__ORRT__FileOpenWrite(const char *name, int32_t name_len);
int32_t OR__ORRT__FileClose(int32_t fd);
int32_t OR__ORRT__FileDelete(const char *name, int32_t name_len);
int32_t OR__ORRT__FileReadByte(int32_t fd);
int32_t OR__ORRT__FileWriteByte(int32_t fd, int32_t b);
int32_t OR__ORRT__FileWriteBuf(int32_t fd, const void *buf, int32_t len);
int32_t OR__ORRT__FileGetPos(int32_t fd);
int32_t OR__ORRT__FileSetPos(int32_t fd, int32_t pos);
int32_t OR__ORRT__FileLength(int32_t fd);
int32_t OR__ORRT__FileExists(const char *name, int32_t name_len);
int32_t OR__ORRT__FileRename(const char *oldn, int32_t old_len,
                             const char *newn, int32_t new_len);
int32_t OR__ORRT__RealToBits(float r);
float OR__ORRT__BitsToReal(int32_t b);
float OR__ORRT__Sqrt(float x);
float OR__ORRT__Sin(float x);
float OR__ORRT__Cos(float x);
float OR__ORRT__Exp(float x);
float OR__ORRT__Ln(float x);

static int g_argc = 0;
static char **g_argv = NULL;
static int g_stdio_inited = 0;
static PirBufFile g_stdin;
static PirBufFile g_stdout;
static PirBufFile g_stderr;
static PirBufFile *g_files[OR_MAX_FILES];
static uint8_t g_file_writable[OR_MAX_FILES];

static void or_flush_all(void) {
    if (!g_stdio_inited) return;
    (void)pir_bf_flush(&g_stdout);
    (void)pir_bf_flush(&g_stderr);
    for (int32_t i = 1; i < OR_MAX_FILES; i++) {
        if (g_files[i] != NULL) {
            (void)pir_bf_flush(g_files[i]);
        }
    }
}

static void or_ensure_stdio(void) {
    if (!g_stdio_inited) {
        pir_bf_init_fd(&g_stdin, PIR_FD_STDIN, 0);
        pir_bf_init_fd(&g_stdout, PIR_FD_STDOUT, 0);
        pir_bf_init_fd(&g_stderr, PIR_FD_STDERR, 0);
        g_stdio_inited = 1;
        (void)__pir_os_atexit(or_flush_all);
    }
}

static int or_is_space(int32_t c) {
    return (c == ' ' || c == '\t' || c == '\n' ||
            c == '\r' || c == '\v' || c == '\f');
}

static void or_write_err_cstr(const char *s) {
    or_ensure_stdio();
    if (s != NULL) {
        (void)pir_bf_puts(&g_stderr, s);
    }
}

static char *or_dup_cstr(const char *src, int32_t cap) {
    size_t max_len = (cap > 0) ? (size_t)cap : 0u;
    size_t n = 0u;
    if (src != NULL) {
        while (n < max_len && src[n] != '\0') {
            n++;
        }
    }
    char *dst = (char *)__pir_os_alloc((int64_t)n + 1);
    if (dst == NULL) return NULL;
    if (n > 0u) memcpy(dst, src, n);
    dst[n] = '\0';
    return dst;
}

static int32_t or_c_to_str(const char *src, char *dst, int32_t len) {
    size_t cap = (len > 0) ? (size_t)len : 0u;
    size_t slen = strlen(src);
    if (cap == 0u || dst == NULL) return -2;
    if (slen >= cap) {
        if (cap > 1u) memcpy(dst, src, cap - 1u);
        dst[cap - 1u] = '\0';
        return -2;
    }
    memcpy(dst, src, slen + 1u);
    return (int32_t)slen;
}

static void or_write_str_buf(PirBufFile *bf, const char *s, int32_t s_len) {
    if (s == NULL || s_len <= 0) return;
    size_t max_len = (size_t)s_len;
    size_t n = 0u;
    while (n < max_len && s[n] != '\0') {
        n++;
    }
    if (n > 0u) {
        (void)pir_bf_write(bf, s, (int64_t)n);
    }
}

void OR__ORRT__init(void) {
    /* Runtime module initializer (no-op; OR__ORRT__Init called from main). */
}

void OR__ORRT___init(void) {
    /* Runtime module initializer (ORL triple-underscore naming). */
}

void OR__ORRT__Init(int32_t argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
    memset(g_files, 0, sizeof(g_files));
    memset(g_file_writable, 0, sizeof(g_file_writable));
    or_ensure_stdio();
}

void OR__ORRT__Halt(int32_t code) {
    or_flush_all();
    __pir_os_exit(code);
}

void OR__ORRT__Trap(int32_t trapno, int32_t pos) {
    char msg[96];
    or_ensure_stdio();
    (void)pir_bf_flush(&g_stdout);
    int n = snprintf(msg, sizeof(msg), "oberon-pir runtime trap %ld at pos %ld\n",
                     (long)trapno, (long)pos);
    if (n > 0) {
        size_t len = ((size_t)n < sizeof(msg)) ? (size_t)n : (sizeof(msg) - 1u);
        (void)pir_bf_write(&g_stderr, msg, (int64_t)len);
    }
    (void)pir_bf_flush(&g_stderr);
    __pir_os_exit(1);
}

int32_t OR__ORRT__ArgCount(void) {
    return (int32_t)g_argc;
}

int32_t OR__ORRT__GetArg(int32_t idx, char *buf, int32_t buf_len) {
    if (idx < 0 || idx >= g_argc || g_argv == NULL || g_argv[idx] == NULL) {
        if (buf != NULL && buf_len > 0) buf[0] = '\0';
        return -1;
    }
    return or_c_to_str(g_argv[idx], buf, buf_len);
}

void *OR__ORRT__Alloc(int32_t size) {
    char msg[96];
    if (size < 0 || (uint64_t)size > (uint64_t)SIZE_MAX - 16u) {
        (void)snprintf(msg, sizeof(msg),
                       "oberon-pir runtime: invalid allocation size (%ld bytes)\n",
                       (long)size);
        or_write_err_cstr(msg);
        or_flush_all();
        __pir_os_exit(1);
    }
    size_t n = (size > 0) ? (size_t)size : 1u;
    void *p = __pir_os_calloc(1, (int64_t)n);
    if (p == NULL) {
        (void)snprintf(msg, sizeof(msg),
                       "oberon-pir runtime: out of memory (%lu bytes)\n",
                       (unsigned long)n);
        or_write_err_cstr(msg);
        or_flush_all();
        __pir_os_exit(1);
    }
    return p;
}

void *OR__ORRT__New(int32_t size, void *td) {
    char msg[96];
    /* Reserve a 16-byte aligned header; place the type descriptor pointer
     * directly before the returned record address at (ret - sizeof(void*)). */
    if (size < 0 || (uint64_t)size > (uint64_t)SIZE_MAX - 16u) {
        (void)snprintf(msg, sizeof(msg),
                       "oberon-pir runtime: invalid record size (%ld bytes)\n",
                       (long)size);
        or_write_err_cstr(msg);
        or_flush_all();
        __pir_os_exit(1);
    }
    size_t body = (size > 0) ? (size_t)size : 1u;
    unsigned char *raw = (unsigned char *)__pir_os_calloc(1, (int64_t)(16u + body));
    if (raw == NULL) {
        (void)snprintf(msg, sizeof(msg),
                       "oberon-pir runtime: out of memory (%lu bytes)\n",
                       (unsigned long)body);
        or_write_err_cstr(msg);
        or_flush_all();
        __pir_os_exit(1);
    }
    unsigned char *ret = raw + 16u;
    memcpy(ret - sizeof(void *), &td, sizeof(void *));
    return (void *)ret;
}

void OR__ORRT__Free(void *p) {
    __pir_os_free(p);
}

void OR__ORRT__WriteChar(uint8_t ch) {
    or_ensure_stdio();
    (void)pir_bf_putc(&g_stdout, (int32_t)ch);
}

void OR__ORRT__WriteErrChar(uint8_t ch) {
    or_ensure_stdio();
    (void)pir_bf_putc(&g_stderr, (int32_t)ch);
}

void OR__ORRT__WriteLn(void) {
    or_ensure_stdio();
    (void)pir_bf_putc(&g_stdout, '\n');
    (void)pir_bf_flush(&g_stdout);
}

void OR__ORRT__WriteErrLn(void) {
    or_ensure_stdio();
    (void)pir_bf_putc(&g_stderr, '\n');
    (void)pir_bf_flush(&g_stderr);
}

void OR__ORRT__WriteStr(const char *s, int32_t s_len) {
    or_ensure_stdio();
    or_write_str_buf(&g_stdout, s, s_len);
}

void OR__ORRT__WriteErrStr(const char *s, int32_t s_len) {
    or_ensure_stdio();
    or_write_str_buf(&g_stderr, s, s_len);
}

void OR__ORRT__WriteInt(int32_t v, int32_t width) {
    char rev[16];
    char out[16];
    int n = 0;
    int pos = 0;
    uint32_t mag;

    or_ensure_stdio();
    if (v < 0) {
        out[pos++] = '-';
        mag = (uint32_t)(-(int64_t)v);
    } else {
        mag = (uint32_t)v;
    }
    if (mag == 0u) {
        rev[n++] = '0';
    } else {
        while (mag > 0u) {
            rev[n++] = (char)('0' + (mag % 10u));
            mag /= 10u;
        }
    }
    while (n > 0) {
        out[pos++] = rev[--n];
    }
    int pad = (width > pos) ? (int)(width - pos) : 0;
    while (pad > 0) {
        (void)pir_bf_putc(&g_stdout, ' ');
        pad--;
    }
    (void)pir_bf_write(&g_stdout, out, (int64_t)pos);
}

void OR__ORRT__WriteHex(int32_t v) {
    static const char hex[] = "0123456789ABCDEF";
    char buf[9];
    uint32_t u = (uint32_t)v;

    or_ensure_stdio();
    buf[0] = ' ';
    for (int i = 0; i < 8; i++) {
        buf[1 + i] = hex[(u >> (28 - 4 * i)) & 0xFu];
    }
    (void)pir_bf_write(&g_stdout, buf, 9);
}

void OR__ORRT__WriteReal(float v, int32_t width) {
    char stack_buf[128];
    int w = (width > 0) ? (int)width : 0;

    or_ensure_stdio();
    int n = snprintf(stack_buf, sizeof(stack_buf), "%*g", w, (double)v);
    if (n < 0) return;
    if ((size_t)n < sizeof(stack_buf)) {
        (void)pir_bf_write(&g_stdout, stack_buf, (int64_t)n);
    } else {
        char *dyn = (char *)__pir_os_alloc((int64_t)n + 1);
        if (dyn != NULL) {
            int n2 = snprintf(dyn, (size_t)n + 1u, "%*g", w, (double)v);
            if (n2 > 0) {
                (void)pir_bf_write(&g_stdout, dyn, (int64_t)n2);
            }
            __pir_os_free(dyn);
        }
    }
}

void OR__ORRT__WriteRealFix(float v, int32_t width, int32_t frac) {
    char stack_buf[128];
    int w = (width > 0) ? (int)width : 0;
    int f = (frac >= 0) ? (int)frac : 0;

    or_ensure_stdio();
    int n = snprintf(stack_buf, sizeof(stack_buf), "%*.*f", w, f, (double)v);
    if (n < 0) return;
    if ((size_t)n < sizeof(stack_buf)) {
        (void)pir_bf_write(&g_stdout, stack_buf, (int64_t)n);
    } else {
        char *dyn = (char *)__pir_os_alloc((int64_t)n + 1);
        if (dyn != NULL) {
            int n2 = snprintf(dyn, (size_t)n + 1u, "%*.*f", w, f, (double)v);
            if (n2 > 0) {
                (void)pir_bf_write(&g_stdout, dyn, (int64_t)n2);
            }
            __pir_os_free(dyn);
        }
    }
}

int32_t OR__ORRT__ReadChar(uint8_t *ch) {
    or_ensure_stdio();
    int32_t c = pir_bf_getc(&g_stdin);
    if (c < 0) {
        if (ch != NULL) *ch = 0;
        return 0;
    }
    if (ch != NULL) *ch = (uint8_t)c;
    return 1;
}

int32_t OR__ORRT__ReadInt(int32_t *v) {
    int32_t c;

    or_ensure_stdio();
    while ((c = pir_bf_getc(&g_stdin)) >= 0 && or_is_space(c)) {
        /* skip leading whitespace */
    }
    if (c < 0) return 0;

    int neg = 0;
    if (c == '+' || c == '-') {
        neg = (c == '-');
        c = pir_bf_getc(&g_stdin);
    }
    if (c < '0' || c > '9') {
        if (c >= 0) (void)pir_bf_ungetc(&g_stdin, c);
        return 0;
    }

    uint32_t limit = neg ? ((uint32_t)INT32_MAX + 1u) : (uint32_t)INT32_MAX;
    uint32_t acc = 0u;
    int overflow = 0;
    while (c >= '0' && c <= '9') {
        uint32_t d = (uint32_t)(c - '0');
        if (!overflow) {
            if (acc > (limit - d) / 10u) {
                overflow = 1;
            } else {
                acc = acc * 10u + d;
            }
        }
        c = pir_bf_getc(&g_stdin);
    }
    if (c >= 0) (void)pir_bf_ungetc(&g_stdin, c);
    if (overflow) return 0;

    int32_t res;
    if (neg) {
        if (acc == (uint32_t)INT32_MAX + 1u) {
            res = INT32_MIN;
        } else {
            res = -(int32_t)acc;
        }
    } else {
        res = (int32_t)acc;
    }
    if (v != NULL) *v = res;
    return 1;
}

static int32_t alloc_fd(PirBufFile *bf, uint8_t writable) {
    for (int32_t i = 1; i < OR_MAX_FILES; i++) {
        if (g_files[i] == NULL) {
            g_files[i] = bf;
            g_file_writable[i] = writable;
            return i;
        }
    }
    return -1;
}

static int32_t or_file_open_common(const char *name, int32_t name_len,
                                   int32_t flags, int32_t mode,
                                   uint8_t writable) {
    char *path = or_dup_cstr(name, name_len);
    if (path == NULL) return -1;
    PirBufFile *bf = (PirBufFile *)__pir_os_alloc((int64_t)sizeof(PirBufFile));
    if (bf == NULL) {
        __pir_os_free(path);
        return -1;
    }
    int32_t rc = pir_bf_open(bf, path, flags, mode);
    __pir_os_free(path);
    if (rc < 0) {
        __pir_os_free(bf);
        return -1;
    }
    int32_t fd = alloc_fd(bf, writable);
    if (fd < 0) {
        (void)pir_bf_close(bf);
        __pir_os_free(bf);
        return -1;
    }
    return fd;
}

int32_t OR__ORRT__FileOpenRead(const char *name, int32_t name_len) {
    return or_file_open_common(name, name_len, PIR_O_RDONLY, 0, 0u);
}

int32_t OR__ORRT__FileOpenWrite(const char *name, int32_t name_len) {
    return or_file_open_common(name, name_len,
                               PIR_O_RDWR | PIR_O_CREAT | PIR_O_TRUNC, 0666, 1u);
}

int32_t OR__ORRT__FileClose(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    int32_t rc = pir_bf_close(g_files[fd]);
    __pir_os_free(g_files[fd]);
    g_files[fd] = NULL;
    g_file_writable[fd] = 0u;
    return (rc == PIR_OK) ? 0 : -1;
}

int32_t OR__ORRT__FileDelete(const char *name, int32_t name_len) {
    char *path = or_dup_cstr(name, name_len);
    if (path == NULL) return -1;
    int32_t rc = __pir_os_path_unlink(path);
    __pir_os_free(path);
    return (rc == PIR_OK) ? 0 : -1;
}

int32_t OR__ORRT__FileReadByte(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    int32_t c = pir_bf_getc(g_files[fd]);
    if (c < 0) return -1;
    return c & 0xFF;
}

int32_t OR__ORRT__FileWriteByte(int32_t fd, int32_t b) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    if (!g_file_writable[fd]) return -1;
    return (pir_bf_putc(g_files[fd], b & 0xFF) < 0) ? -1 : 0;
}

int32_t OR__ORRT__FileWriteBuf(int32_t fd, const void *buf, int32_t len) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    if (!g_file_writable[fd]) return -1;
    if (len < 0 || (len > 0 && buf == NULL)) return -1;
    if (len == 0) return 0;
    int64_t w = pir_bf_write(g_files[fd], buf, (int64_t)len);
    return (w == (int64_t)len) ? 0 : -1;
}

int32_t OR__ORRT__FileGetPos(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    int64_t p = pir_bf_tell(g_files[fd]);
    if (p < 0 || p > (int64_t)INT32_MAX) return -1;
    return (int32_t)p;
}

int32_t OR__ORRT__FileSetPos(int32_t fd, int32_t pos) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    if (pos < 0) pos = 0;
    int64_t r = pir_bf_seek(g_files[fd], (int64_t)pos, PIR_SEEK_SET);
    return (r < 0) ? -1 : 0;
}

int32_t OR__ORRT__FileLength(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    int64_t end = pir_bf_size(g_files[fd]);
    if (end < 0 || end > (int64_t)INT32_MAX) return -1;
    return (int32_t)end;
}

int32_t OR__ORRT__FileExists(const char *name, int32_t name_len) {
    char *path = or_dup_cstr(name, name_len);
    if (path == NULL) return 0;
    int32_t ex = __pir_os_path_exists(path);
    __pir_os_free(path);
    return (ex == 1) ? 1 : 0;
}

int32_t OR__ORRT__FileRename(const char *oldn, int32_t old_len,
                             const char *newn, int32_t new_len) {
    char *p1 = or_dup_cstr(oldn, old_len);
    char *p2 = or_dup_cstr(newn, new_len);
    if (p1 == NULL || p2 == NULL) {
        __pir_os_free(p1);
        __pir_os_free(p2);
        return -1;
    }
    int32_t rc = __pir_os_path_rename(p1, p2);
    __pir_os_free(p1);
    __pir_os_free(p2);
    return (rc == PIR_OK) ? 0 : -1;
}

int32_t OR__ORRT__RealToBits(float r) {
    int32_t b = 0;
    memcpy(&b, &r, sizeof(b));
    return b;
}

float OR__ORRT__BitsToReal(int32_t b) {
    float r = 0.0f;
    memcpy(&r, &b, sizeof(r));
    return r;
}

float OR__ORRT__Sqrt(float x) { return sqrtf(x); }
float OR__ORRT__Sin(float x)  { return sinf(x); }
float OR__ORRT__Cos(float x)  { return cosf(x); }
float OR__ORRT__Exp(float x)  { return expf(x); }
float OR__ORRT__Ln(float x)   { return logf(x); }
