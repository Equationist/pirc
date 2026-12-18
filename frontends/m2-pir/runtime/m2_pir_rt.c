/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable strict-C99 runtime for m2-pir (Modula-2 -> PIR v1.0.0 compiler).
 * Provides the C ABI backing for stdlib/M2RT.DEF strictly over the PIR
 * Platform Abstraction Layer (runtime/pir_os.h + runtime/pir_rt_bufio.h).
 * Zero OS headers and zero OS-specific #ifdefs.
 */

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

#define M2_MAX_FILES 64

void M2__M2RT__init(void);
void M2__M2RT__Init(int32_t argc, char **argv);
void M2__M2RT__Halt(int16_t code);
int16_t M2__M2RT__ArgCount(void);
int16_t M2__M2RT__GetArg(int16_t idx, char *buf, int32_t buf_high);
int16_t M2__M2RT__GetEnv(const char *name, int32_t name_high, char *buf, int32_t buf_high);
int16_t M2__M2RT__RunCmd(const char *cmd, int32_t cmd_high);
void *M2__M2RT__Alloc(int32_t size);
void M2__M2RT__Free(void *p);
void M2__M2RT__WriteChar(uint8_t ch);
void M2__M2RT__WriteErrChar(uint8_t ch);
void M2__M2RT__WriteLn(void);
void M2__M2RT__WriteErrLn(void);
void M2__M2RT__WriteStr(const char *s, int32_t s_high);
void M2__M2RT__WriteErrStr(const char *s, int32_t s_high);
void M2__M2RT__WriteInt(int32_t v, int16_t width);
void M2__M2RT__WriteCard(int32_t v, int16_t width);
void M2__M2RT__WriteHex(int32_t v, int16_t width);
void M2__M2RT__WriteReal(double v, int16_t width);
int16_t M2__M2RT__ReadChar(uint8_t *ch);
int16_t M2__M2RT__BusyReadChar(uint8_t *ch);
int16_t M2__M2RT__ReadInt(int32_t *v);
int16_t M2__M2RT__FileOpenRead(const char *name, int32_t name_high);
int16_t M2__M2RT__FileOpenWrite(const char *name, int32_t name_high);
int16_t M2__M2RT__FileClose(int16_t fd);
int16_t M2__M2RT__FileDelete(int16_t fd);
int16_t M2__M2RT__FileReadByte(int16_t fd);
int16_t M2__M2RT__FileWriteByte(int16_t fd, int16_t b);
int16_t M2__M2RT__FileWriteBuf(int16_t fd, const void *buf, int32_t len);
int32_t M2__M2RT__FileGetPos(int16_t fd);
int16_t M2__M2RT__FileSetPos(int16_t fd, int32_t pos);
int16_t M2__M2RT__FileExists(const char *name, int32_t name_high);
int32_t M2__M2RT__RealToBits(float r);
float M2__M2RT__BitsToReal(int32_t b);
int32_t M2__M2RT__LongRealHi(double x);
int32_t M2__M2RT__LongRealLo(double x);
double M2__M2RT__BitsToLongReal(int32_t hi, int32_t lo);

static int g_argc = 0;
static char **g_argv = NULL;
static PirBufFile *g_files[M2_MAX_FILES];
static char *g_file_names[M2_MAX_FILES];

static PirBufFile g_stdin;
static PirBufFile g_stdout;
static PirBufFile g_stderr;
static int g_stdio_inited = 0;

static void m2_flush_all(void) {
    if (g_stdio_inited) {
        (void)pir_bf_flush(&g_stdout);
        (void)pir_bf_flush(&g_stderr);
    }
    for (int i = 0; i < M2_MAX_FILES; i++) {
        if (g_files[i] != NULL && g_files[i]->wlen > 0u) {
            (void)pir_bf_flush(g_files[i]);
        }
    }
}

static void m2_ensure_stdio(void) {
    if (!g_stdio_inited) {
        pir_bf_init_fd(&g_stdin, PIR_FD_STDIN, 0);
        pir_bf_init_fd(&g_stdout, PIR_FD_STDOUT, 0);
        pir_bf_init_fd(&g_stderr, PIR_FD_STDERR, 0);
        g_stdio_inited = 1;
        (void)__pir_os_atexit(m2_flush_all);
    }
}

static int fd_to_slot(int16_t fd) {
    return (fd >= 1 && fd <= M2_MAX_FILES) ? (int)(fd - 1) : -1;
}

static char *m2_dup_cstr(const char *src, int32_t high) {
    size_t cap = (src != NULL && high >= 0) ? (size_t)high + 1u : 0u;
    size_t len = 0u;
    while (len < cap && src[len] != '\0') {
        len++;
    }
    char *dst = (char *)__pir_os_alloc((int64_t)(len + 1u));
    if (dst == NULL) {
        return NULL;
    }
    if (len > 0u) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
    return dst;
}

static int16_t m2_c_to_str(const char *src, char *dst, int32_t high) {
    if (dst == NULL) return -1;
    size_t cap = (high >= 0) ? (size_t)high + 1u : 0u;
    size_t i = 0u;
    if (cap == 0u) return 0;
    while (src[i] != '\0' && i < cap) {
        dst[i] = src[i];
        i++;
    }
    if (i < cap) {
        dst[i] = '\0';
    }
    return (i > (size_t)INT16_MAX) ? INT16_MAX : (int16_t)i;
}

static size_t m2_fmt_u64(char *buf, uint64_t u, unsigned base) {
    static const char digits[] = "0123456789ABCDEF";
    char tmp[32];
    size_t n = 0u;
    do {
        tmp[n++] = digits[u % base];
        u /= base;
    } while (u != 0u);
    for (size_t i = 0u; i < n; i++) {
        buf[i] = tmp[n - 1u - i];
    }
    buf[n] = '\0';
    return n;
}

static size_t m2_fmt_i64(char *buf, int64_t v) {
    size_t pos = 0u;
    uint64_t mag;
    if (v < 0) {
        buf[pos++] = '-';
        mag = (uint64_t)(-(v + 1)) + 1u;
    } else {
        mag = (uint64_t)v;
    }
    return pos + m2_fmt_u64(buf + pos, mag, 10u);
}

static void m2_write_padded(PirBufFile *bf, const char *s, size_t len, int16_t width) {
    int32_t w = (width > 0) ? (int32_t)width : 0;
    while ((int64_t)w > (int64_t)len) {
        (void)pir_bf_putc(bf, ' ');
        w--;
    }
    if (len > 0u) {
        (void)pir_bf_write(bf, s, (int64_t)len);
    }
}

void M2__M2RT__init(void) {
    /* Runtime module initializer (no-op; M2__M2RT__Init called from main). */
}

void M2__M2RT__Init(int32_t argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
    memset(g_files, 0, sizeof(g_files));
    memset(g_file_names, 0, sizeof(g_file_names));
    m2_ensure_stdio();
}

void M2__M2RT__Halt(int16_t code) {
    m2_flush_all();
    __pir_os_exit((int32_t)code);
}

int16_t M2__M2RT__ArgCount(void) {
    if (g_argc <= 0) return 0;
    return (g_argc > INT16_MAX) ? INT16_MAX : (int16_t)g_argc;
}

int16_t M2__M2RT__GetArg(int16_t idx, char *buf, int32_t buf_high) {
    if (idx < 0 || idx >= g_argc || g_argv == NULL || g_argv[idx] == NULL) {
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    return m2_c_to_str(g_argv[idx], buf, buf_high);
}

int16_t M2__M2RT__GetEnv(const char *name, int32_t name_high,
                         char *buf, int32_t buf_high) {
    char *cname = m2_dup_cstr(name, name_high);
    if (cname == NULL) {
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    int64_t vlen = __pir_os_getenv(cname, NULL, 0);
    if (vlen < 0) {
        __pir_os_free(cname);
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    char *val = (char *)__pir_os_alloc(vlen + 1);
    if (val == NULL) {
        __pir_os_free(cname);
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    int64_t got = __pir_os_getenv(cname, val, vlen + 1);
    __pir_os_free(cname);
    if (got < 0) {
        __pir_os_free(val);
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    int16_t res = m2_c_to_str(val, buf, buf_high);
    __pir_os_free(val);
    return res;
}

int16_t M2__M2RT__RunCmd(const char *cmd, int32_t cmd_high) {
    char *ccmd = m2_dup_cstr(cmd, cmd_high);
    if (ccmd == NULL) return -1;
    m2_flush_all();
    int32_t rc = __pir_os_shell(ccmd);
    __pir_os_free(ccmd);
    if (rc < 0) return -1;
    return (int16_t)rc;
}

void *M2__M2RT__Alloc(int32_t size) {
    if (size < 0) {
        char num[32];
        m2_ensure_stdio();
        (void)m2_fmt_i64(num, (int64_t)size);
        (void)pir_bf_puts(&g_stderr, "m2-pir runtime: invalid negative allocation size (");
        (void)pir_bf_puts(&g_stderr, num);
        (void)pir_bf_puts(&g_stderr, " bytes)\n");
        (void)pir_bf_flush(&g_stderr);
        __pir_os_exit(1);
    }
    int64_t n = (size > 0) ? (int64_t)size : 1;
    void *p = __pir_os_calloc(1, n);
    if (p == NULL) {
        char num[32];
        m2_ensure_stdio();
        (void)m2_fmt_i64(num, n);
        (void)pir_bf_puts(&g_stderr, "m2-pir runtime: out of memory (");
        (void)pir_bf_puts(&g_stderr, num);
        (void)pir_bf_puts(&g_stderr, " bytes)\n");
        (void)pir_bf_flush(&g_stderr);
        __pir_os_exit(1);
    }
    return p;
}

void M2__M2RT__Free(void *p) {
    __pir_os_free(p);
}

void M2__M2RT__WriteChar(uint8_t ch) {
    m2_ensure_stdio();
    (void)pir_bf_putc(&g_stdout, (int32_t)ch);
}

void M2__M2RT__WriteErrChar(uint8_t ch) {
    m2_ensure_stdio();
    (void)pir_bf_putc(&g_stderr, (int32_t)ch);
}

void M2__M2RT__WriteLn(void) {
    m2_ensure_stdio();
    (void)pir_bf_putc(&g_stdout, '\n');
    (void)pir_bf_flush(&g_stdout);
}

void M2__M2RT__WriteErrLn(void) {
    m2_ensure_stdio();
    (void)pir_bf_putc(&g_stderr, '\n');
    (void)pir_bf_flush(&g_stderr);
}

void M2__M2RT__WriteStr(const char *s, int32_t s_high) {
    if (s == NULL) return;
    m2_ensure_stdio();
    size_t cap = (s_high >= 0) ? (size_t)s_high + 1u : 0u;
    size_t len = 0u;
    while (len < cap && s[len] != '\0') {
        len++;
    }
    if (len > 0u) {
        (void)pir_bf_write(&g_stdout, s, (int64_t)len);
    }
}

void M2__M2RT__WriteErrStr(const char *s, int32_t s_high) {
    if (s == NULL) return;
    m2_ensure_stdio();
    size_t cap = (s_high >= 0) ? (size_t)s_high + 1u : 0u;
    size_t len = 0u;
    while (len < cap && s[len] != '\0') {
        len++;
    }
    if (len > 0u) {
        (void)pir_bf_write(&g_stderr, s, (int64_t)len);
    }
}

void M2__M2RT__WriteInt(int32_t v, int16_t width) {
    char buf[32];
    m2_ensure_stdio();
    size_t len = m2_fmt_i64(buf, (int64_t)v);
    m2_write_padded(&g_stdout, buf, len, width);
}

void M2__M2RT__WriteCard(int32_t v, int16_t width) {
    char buf[32];
    m2_ensure_stdio();
    size_t len = m2_fmt_u64(buf, (uint64_t)(uint32_t)v, 10u);
    m2_write_padded(&g_stdout, buf, len, width);
}

void M2__M2RT__WriteHex(int32_t v, int16_t width) {
    char buf[32];
    m2_ensure_stdio();
    size_t len = m2_fmt_u64(buf, (uint64_t)(uint32_t)v, 16u);
    m2_write_padded(&g_stdout, buf, len, width);
}

void M2__M2RT__WriteReal(double v, int16_t width) {
    char buf[64];
    m2_ensure_stdio();
    int n = snprintf(buf, sizeof(buf), "%g", v);
    size_t len = (n > 0) ? (((size_t)n < sizeof(buf)) ? (size_t)n : (sizeof(buf) - 1u)) : 0u;
    m2_write_padded(&g_stdout, buf, len, width);
}

int16_t M2__M2RT__ReadChar(uint8_t *ch) {
    if (ch == NULL) return 0;
    m2_ensure_stdio();
    (void)pir_bf_flush(&g_stdout);
    int32_t c = pir_bf_getc(&g_stdin);
    if (c < 0) {
        *ch = 0;
        return 0;
    }
    *ch = (uint8_t)c;
    return 1;
}

int16_t M2__M2RT__BusyReadChar(uint8_t *ch) {
    if (ch == NULL) return 0;
    m2_ensure_stdio();
    (void)pir_bf_flush(&g_stdout);
    if (g_stdin.unget_char >= 0 || g_stdin.rpos < g_stdin.rlen) {
        return M2__M2RT__ReadChar(ch);
    }
    if (__pir_os_fd_poll_read(PIR_FD_STDIN, 0) <= 0) {
        *ch = 0;
        return 0;
    }
    return M2__M2RT__ReadChar(ch);
}

int16_t M2__M2RT__ReadInt(int32_t *v) {
    int32_t c;
    int neg = 0;
    uint64_t limit;
    uint64_t acc = 0u;
    int overflow = 0;

    if (v == NULL) return 0;
    m2_ensure_stdio();
    (void)pir_bf_flush(&g_stdout);
    do {
        c = pir_bf_getc(&g_stdin);
    } while (c >= 0 && isspace((unsigned char)c));
    if (c < 0) return 0;

    if (c == '+' || c == '-') {
        neg = (c == '-');
        c = pir_bf_getc(&g_stdin);
    }
    if (c < 0 || !isdigit((unsigned char)c)) {
        if (c >= 0) (void)pir_bf_ungetc(&g_stdin, c);
        return 0;
    }

    limit = neg ? ((uint64_t)INT32_MAX + 1u) : (uint64_t)INT32_MAX;
    while (c >= 0 && isdigit((unsigned char)c)) {
        uint64_t digit = (uint64_t)(c - '0');
        if (!overflow) {
            if (acc > (limit - digit) / 10u) {
                overflow = 1;
            } else {
                acc = acc * 10u + digit;
            }
        }
        c = pir_bf_getc(&g_stdin);
    }
    if (c >= 0) {
        (void)pir_bf_ungetc(&g_stdin, c);
    }
    if (overflow) {
        return 0;
    }
    if (neg) {
        *v = (acc == (uint64_t)INT32_MAX + 1u) ? INT32_MIN : -(int32_t)acc;
    } else {
        *v = (int32_t)acc;
    }
    return 1;
}

static int16_t alloc_fd(PirBufFile *bf, char *cname) {
    for (int i = 0; i < M2_MAX_FILES; i++) {
        if (g_files[i] == NULL) {
            g_files[i] = bf;
            g_file_names[i] = cname;
            return (int16_t)(i + 1);
        }
    }
    (void)pir_bf_close(bf);
    __pir_os_free(bf);
    __pir_os_free(cname);
    return -1;
}

int16_t M2__M2RT__FileOpenRead(const char *name, int32_t name_high) {
    char *cname = m2_dup_cstr(name, name_high);
    if (cname == NULL) return -1;
    PirBufFile *bf = (PirBufFile *)__pir_os_calloc(1, (int64_t)sizeof(PirBufFile));
    if (bf == NULL) {
        __pir_os_free(cname);
        return -1;
    }
    if (pir_bf_open(bf, cname, PIR_O_RDONLY, 0) != PIR_OK) {
        __pir_os_free(bf);
        __pir_os_free(cname);
        return -1;
    }
    return alloc_fd(bf, cname);
}

int16_t M2__M2RT__FileOpenWrite(const char *name, int32_t name_high) {
    char *cname = m2_dup_cstr(name, name_high);
    if (cname == NULL) return -1;
    PirBufFile *bf = (PirBufFile *)__pir_os_calloc(1, (int64_t)sizeof(PirBufFile));
    if (bf == NULL) {
        __pir_os_free(cname);
        return -1;
    }
    if (pir_bf_open(bf, cname, PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0666) != PIR_OK) {
        __pir_os_free(bf);
        __pir_os_free(cname);
        return -1;
    }
    return alloc_fd(bf, cname);
}

int16_t M2__M2RT__FileClose(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    int32_t rc = pir_bf_close(g_files[slot]);
    __pir_os_free(g_files[slot]);
    g_files[slot] = NULL;
    __pir_os_free(g_file_names[slot]);
    g_file_names[slot] = NULL;
    return (rc == PIR_OK) ? 0 : -1;
}

int16_t M2__M2RT__FileDelete(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0) return -1;
    char *cname = g_file_names[slot];
    if (g_files[slot] != NULL) {
        (void)pir_bf_close(g_files[slot]);
        __pir_os_free(g_files[slot]);
        g_files[slot] = NULL;
    }
    g_file_names[slot] = NULL;
    if (cname == NULL || cname[0] == '\0') {
        __pir_os_free(cname);
        return -1;
    }
    int32_t rc = __pir_os_path_unlink(cname);
    __pir_os_free(cname);
    return (rc == PIR_OK) ? 0 : -1;
}

int16_t M2__M2RT__FileReadByte(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    int32_t c = pir_bf_getc(g_files[slot]);
    return (c < 0) ? -1 : (int16_t)(c & 0xFF);
}

int16_t M2__M2RT__FileWriteByte(int16_t fd, int16_t b) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    return (pir_bf_putc(g_files[slot], (int32_t)(b & 0xFF)) < 0) ? -1 : 0;
}

int16_t M2__M2RT__FileWriteBuf(int16_t fd, const void *buf, int32_t len) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    if (len < 0) return -1;
    if (len == 0) return 0;
    if (buf == NULL) return -1;
    int64_t n = pir_bf_write(g_files[slot], buf, (int64_t)len);
    return (n == (int64_t)len) ? 0 : -1;
}

int32_t M2__M2RT__FileGetPos(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    int64_t pos = pir_bf_tell(g_files[slot]);
    if (pos < 0 || pos > (int64_t)INT32_MAX) return -1;
    return (int32_t)pos;
}

int16_t M2__M2RT__FileSetPos(int16_t fd, int32_t pos) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    if (pos < 0) return -1;
    return (pir_bf_seek(g_files[slot], (int64_t)pos, PIR_SEEK_SET) >= 0) ? 0 : -1;
}

int16_t M2__M2RT__FileExists(const char *name, int32_t name_high) {
    char *cname = m2_dup_cstr(name, name_high);
    if (cname == NULL) return 0;
    int32_t ex = __pir_os_path_exists(cname);
    __pir_os_free(cname);
    return (ex == 1) ? 1 : 0;
}

int32_t M2__M2RT__RealToBits(float r) {
    uint32_t u = 0u;
    memcpy(&u, &r, sizeof(u));
    return (int32_t)u;
}

float M2__M2RT__BitsToReal(int32_t b) {
    uint32_t u = (uint32_t)b;
    float r = 0.0f;
    memcpy(&r, &u, sizeof(r));
    return r;
}

int32_t M2__M2RT__LongRealHi(double x) {
    uint64_t u = 0u;
    memcpy(&u, &x, sizeof(u));
    return (int32_t)(u >> 32);
}

int32_t M2__M2RT__LongRealLo(double x) {
    uint64_t u = 0u;
    memcpy(&u, &x, sizeof(u));
    return (int32_t)(u & 0xFFFFFFFFu);
}

double M2__M2RT__BitsToLongReal(int32_t hi, int32_t lo) {
    uint64_t u = (((uint64_t)(uint32_t)hi) << 32) | (uint64_t)(uint32_t)lo;
    double x = 0.0;
    memcpy(&x, &u, sizeof(x));
    return x;
}
