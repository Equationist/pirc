/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable strict-C99 runtime for oberon-pir (Project Oberon-07 -> PIR v1.0.0 compiler).
 * Provides the C ABI backing for stdlib/ORRT.Mod.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
static FILE *g_files[OR_MAX_FILES];
static uint8_t g_file_mode[OR_MAX_FILES]; /* 0 = none, 1 = read, 2 = write */

static char *or_dup_cstr(const char *src, int32_t cap) {
    size_t max_len = (cap > 0) ? (size_t)cap : 0u;
    size_t n = 0u;
    if (src != NULL) {
        while (n < max_len && src[n] != '\0') {
            n++;
        }
    }
    char *dst = (char *)malloc(n + 1u);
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
    memset(g_file_mode, 0, sizeof(g_file_mode));
}

void OR__ORRT__Halt(int32_t code) {
    fflush(stdout);
    fflush(stderr);
    exit((int)code);
}

void OR__ORRT__Trap(int32_t trapno, int32_t pos) {
    fflush(stdout);
    fprintf(stderr, "oberon-pir runtime trap %ld at pos %ld\n",
            (long)trapno, (long)pos);
    fflush(stderr);
    exit(1);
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
    if (size < 0 || (uint64_t)size > (uint64_t)SIZE_MAX - 16u) {
        fprintf(stderr, "oberon-pir runtime: invalid allocation size (%ld bytes)\n", (long)size);
        exit(1);
    }
    size_t n = (size > 0) ? (size_t)size : 1u;
    void *p = calloc(1u, n);
    if (p == NULL) {
        fprintf(stderr, "oberon-pir runtime: out of memory (%lu bytes)\n", (unsigned long)n);
        exit(1);
    }
    return p;
}

void *OR__ORRT__New(int32_t size, void *td) {
    /* Reserve a 16-byte aligned header; place the type descriptor pointer
     * directly before the returned record address at (ret - sizeof(void*)). */
    if (size < 0 || (uint64_t)size > (uint64_t)SIZE_MAX - 16u) {
        fprintf(stderr, "oberon-pir runtime: invalid record size (%ld bytes)\n", (long)size);
        exit(1);
    }
    size_t body = (size > 0) ? (size_t)size : 1u;
    unsigned char *raw = (unsigned char *)calloc(1u, 16u + body);
    if (raw == NULL) {
        fprintf(stderr, "oberon-pir runtime: out of memory (%lu bytes)\n", (unsigned long)body);
        exit(1);
    }
    unsigned char *ret = raw + 16u;
    memcpy(ret - sizeof(void *), &td, sizeof(void *));
    return (void *)ret;
}

void OR__ORRT__Free(void *p) {
    free(p);
}

void OR__ORRT__WriteChar(uint8_t ch) {
    putchar((int)ch);
}

void OR__ORRT__WriteErrChar(uint8_t ch) {
    fputc((int)ch, stderr);
}

void OR__ORRT__WriteLn(void) {
    putchar('\n');
    fflush(stdout);
}

void OR__ORRT__WriteErrLn(void) {
    fputc('\n', stderr);
    fflush(stderr);
}

void OR__ORRT__WriteStr(const char *s, int32_t s_len) {
    size_t n = (s_len > 0) ? (size_t)s_len : 0u;
    for (size_t i = 0; i < n && s[i] != '\0'; i++) {
        putchar((unsigned char)s[i]);
    }
}

void OR__ORRT__WriteErrStr(const char *s, int32_t s_len) {
    size_t n = (s_len > 0) ? (size_t)s_len : 0u;
    for (size_t i = 0; i < n && s[i] != '\0'; i++) {
        fputc((unsigned char)s[i], stderr);
    }
}

void OR__ORRT__WriteInt(int32_t v, int32_t width) {
    int w = (width > 0) ? (int)width : 0;
    printf("%*ld", w, (long)v);
}

void OR__ORRT__WriteHex(int32_t v) {
    printf(" %08lX", (unsigned long)(uint32_t)v);
}

void OR__ORRT__WriteReal(float v, int32_t width) {
    int w = (width > 0) ? (int)width : 0;
    printf("%*g", w, (double)v);
}

void OR__ORRT__WriteRealFix(float v, int32_t width, int32_t frac) {
    int w = (width > 0) ? (int)width : 0;
    int f = (frac >= 0) ? (int)frac : 0;
    printf("%*.*f", w, f, (double)v);
}

int32_t OR__ORRT__ReadChar(uint8_t *ch) {
    int c = getchar();
    if (c == EOF) {
        if (ch != NULL) *ch = 0;
        return 0;
    }
    if (ch != NULL) *ch = (uint8_t)c;
    return 1;
}

int32_t OR__ORRT__ReadInt(int32_t *v) {
    int c;
    while ((c = getchar()) != EOF && isspace((unsigned char)c)) {
        /* skip leading whitespace */
    }
    if (c == EOF) return 0;

    int neg = 0;
    if (c == '+' || c == '-') {
        neg = (c == '-');
        c = getchar();
    }
    if (c < '0' || c > '9') {
        if (c != EOF) (void)ungetc(c, stdin);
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
        c = getchar();
    }
    if (c != EOF) (void)ungetc(c, stdin);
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

static int32_t alloc_fd(FILE *fp) {
    for (int32_t i = 1; i < OR_MAX_FILES; i++) {
        if (g_files[i] == NULL) {
            g_files[i] = fp;
            g_file_mode[i] = 0u;
            return i;
        }
    }
    return -1;
}

int32_t OR__ORRT__FileOpenRead(const char *name, int32_t name_len) {
    char *path = or_dup_cstr(name, name_len);
    if (path == NULL) return -1;
    FILE *fp = fopen(path, "rb");
    free(path);
    if (fp == NULL) return -1;
    int32_t fd = alloc_fd(fp);
    if (fd < 0) {
        fclose(fp);
        return -1;
    }
    return fd;
}

int32_t OR__ORRT__FileOpenWrite(const char *name, int32_t name_len) {
    char *path = or_dup_cstr(name, name_len);
    if (path == NULL) return -1;
    FILE *fp = fopen(path, "w+b");
    free(path);
    if (fp == NULL) return -1;
    int32_t fd = alloc_fd(fp);
    if (fd < 0) {
        fclose(fp);
        return -1;
    }
    return fd;
}

int32_t OR__ORRT__FileClose(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    int rc = fclose(g_files[fd]);
    g_files[fd] = NULL;
    g_file_mode[fd] = 0u;
    return (rc == 0) ? 0 : -1;
}

int32_t OR__ORRT__FileDelete(const char *name, int32_t name_len) {
    char *path = or_dup_cstr(name, name_len);
    if (path == NULL) return -1;
    int rc = remove(path);
    free(path);
    return (rc == 0) ? 0 : -1;
}

int32_t OR__ORRT__FileReadByte(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    if (g_file_mode[fd] == 2u) {
        if (fseek(g_files[fd], 0L, SEEK_CUR) != 0) return -1;
    }
    g_file_mode[fd] = 1u;
    int c = fgetc(g_files[fd]);
    if (c == EOF) return -1;
    return (int32_t)(c & 0xFF);
}

int32_t OR__ORRT__FileWriteByte(int32_t fd, int32_t b) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    if (g_file_mode[fd] == 1u) {
        if (fseek(g_files[fd], 0L, SEEK_CUR) != 0) return -1;
    }
    g_file_mode[fd] = 2u;
    return (fputc((int)(b & 0xFF), g_files[fd]) == EOF) ? -1 : 0;
}

int32_t OR__ORRT__FileWriteBuf(int32_t fd, const void *buf, int32_t len) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    if (len < 0 || (len > 0 && buf == NULL)) return -1;
    if (len == 0) return 0;
    if (g_file_mode[fd] == 1u) {
        if (fseek(g_files[fd], 0L, SEEK_CUR) != 0) return -1;
    }
    g_file_mode[fd] = 2u;
    size_t w = fwrite(buf, 1u, (size_t)len, g_files[fd]);
    return (w == (size_t)len) ? 0 : -1;
}

int32_t OR__ORRT__FileGetPos(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    long p = ftell(g_files[fd]);
    if (p < 0 || (uint64_t)p > (uint64_t)INT32_MAX) return -1;
    return (int32_t)p;
}

int32_t OR__ORRT__FileSetPos(int32_t fd, int32_t pos) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    if (pos < 0) pos = 0;
    if (fseek(g_files[fd], (long)pos, SEEK_SET) != 0) return -1;
    g_file_mode[fd] = 0u;
    return 0;
}

int32_t OR__ORRT__FileLength(int32_t fd) {
    if (fd <= 0 || fd >= OR_MAX_FILES || g_files[fd] == NULL) return -1;
    FILE *fp = g_files[fd];
    long cur = ftell(fp);
    if (cur < 0) return -1;
    if (fseek(fp, 0L, SEEK_END) != 0) return -1;
    long end = ftell(fp);
    (void)fseek(fp, cur, SEEK_SET);
    g_file_mode[fd] = 0u;
    if (end < 0 || (uint64_t)end > (uint64_t)INT32_MAX) return -1;
    return (int32_t)end;
}

int32_t OR__ORRT__FileExists(const char *name, int32_t name_len) {
    char *path = or_dup_cstr(name, name_len);
    if (path == NULL) return 0;
    FILE *fp = fopen(path, "rb");
    free(path);
    if (fp == NULL) return 0;
    fclose(fp);
    return 1;
}

int32_t OR__ORRT__FileRename(const char *oldn, int32_t old_len,
                             const char *newn, int32_t new_len) {
    char *p1 = or_dup_cstr(oldn, old_len);
    char *p2 = or_dup_cstr(newn, new_len);
    if (p1 == NULL || p2 == NULL) {
        free(p1);
        free(p2);
        return -1;
    }
    int rc = rename(p1, p2);
    free(p1);
    free(p2);
    return (rc == 0) ? 0 : -1;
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
