/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable strict-C99 runtime for m2-pir (Modula-2 -> PIR v1.0.0 compiler).
 * Provides the C ABI backing for stdlib/M2RT.DEF.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <conio.h>
#endif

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
static FILE *g_files[M2_MAX_FILES];
static char *g_file_names[M2_MAX_FILES];

static int fd_to_slot(int16_t fd) {
    return (fd >= 1 && fd <= M2_MAX_FILES) ? (int)(fd - 1) : -1;
}

static char *m2_dup_cstr(const char *src, int32_t high) {
    size_t cap = (src != NULL && high >= 0) ? (size_t)high + 1u : 0u;
    size_t len = 0;
    while (len < cap && src[len] != '\0') {
        len++;
    }
    char *dst = (char *)malloc(len + 1u);
    if (dst == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
    return dst;
}

static int16_t m2_c_to_str(const char *src, char *dst, int32_t high) {
    if (dst == NULL) return -1;
    size_t cap = (high >= 0) ? (size_t)high + 1u : 0u;
    size_t i = 0;
    if (cap == 0) return 0;
    while (src[i] != '\0' && i < cap) {
        dst[i] = src[i];
        i++;
    }
    if (i < cap) {
        dst[i] = '\0';
    }
    return (i > (size_t)INT16_MAX) ? INT16_MAX : (int16_t)i;
}

void M2__M2RT__init(void) {
    /* Runtime module initializer (no-op; M2__M2RT__Init called from main). */
}

void M2__M2RT__Init(int32_t argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
    memset(g_files, 0, sizeof(g_files));
    memset(g_file_names, 0, sizeof(g_file_names));
}

void M2__M2RT__Halt(int16_t code) {
    fflush(stdout);
    fflush(stderr);
    exit((int)code);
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
    const char *val;
    if (cname == NULL) {
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    val = getenv(cname);
    free(cname);
    if (val == NULL) {
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    return m2_c_to_str(val, buf, buf_high);
}

int16_t M2__M2RT__RunCmd(const char *cmd, int32_t cmd_high) {
    char *ccmd = m2_dup_cstr(cmd, cmd_high);
    int rc;
    if (ccmd == NULL) return -1;
    fflush(NULL);
    rc = system(ccmd);
    free(ccmd);
    if (rc < 0) return -1;
#ifndef _WIN32
    if (WIFEXITED(rc)) {
        return (int16_t)WEXITSTATUS(rc);
    }
    if (WIFSIGNALED(rc)) {
        return (int16_t)(128 + WTERMSIG(rc));
    }
    return -1;
#else
    return (int16_t)rc;
#endif
}

void *M2__M2RT__Alloc(int32_t size) {
    if (size < 0) {
        fprintf(stderr, "m2-pir runtime: invalid negative allocation size (%ld bytes)\n", (long)size);
        exit(1);
    }
    size_t n = (size > 0) ? (size_t)size : 1u;
    void *p = calloc(1u, n);
    if (p == NULL) {
        fprintf(stderr, "m2-pir runtime: out of memory (%ld bytes)\n", (long)n);
        exit(1);
    }
    return p;
}

void M2__M2RT__Free(void *p) {
    free(p);
}

void M2__M2RT__WriteChar(uint8_t ch) {
    putchar((int)ch);
}

void M2__M2RT__WriteErrChar(uint8_t ch) {
    fputc((int)ch, stderr);
}

void M2__M2RT__WriteLn(void) {
    putchar('\n');
    fflush(stdout);
}

void M2__M2RT__WriteErrLn(void) {
    fputc('\n', stderr);
    fflush(stderr);
}

void M2__M2RT__WriteStr(const char *s, int32_t s_high) {
    if (s == NULL) return;
    size_t n = (s_high >= 0) ? (size_t)s_high + 1u : 0u;
    for (size_t i = 0; i < n && s[i] != '\0'; i++) {
        putchar((unsigned char)s[i]);
    }
}

void M2__M2RT__WriteErrStr(const char *s, int32_t s_high) {
    if (s == NULL) return;
    size_t n = (s_high >= 0) ? (size_t)s_high + 1u : 0u;
    for (size_t i = 0; i < n && s[i] != '\0'; i++) {
        fputc((unsigned char)s[i], stderr);
    }
}

void M2__M2RT__WriteInt(int32_t v, int16_t width) {
    int w = (width > 0) ? (int)width : 0;
    printf("%*ld", w, (long)v);
}

void M2__M2RT__WriteCard(int32_t v, int16_t width) {
    int w = (width > 0) ? (int)width : 0;
    printf("%*lu", w, (unsigned long)(uint32_t)v);
}

void M2__M2RT__WriteHex(int32_t v, int16_t width) {
    int w = (width > 0) ? (int)width : 0;
    printf("%*lX", w, (unsigned long)(uint32_t)v);
}

void M2__M2RT__WriteReal(double v, int16_t width) {
    int w = (width > 0) ? (int)width : 0;
    printf("%*g", w, v);
}

int16_t M2__M2RT__ReadChar(uint8_t *ch) {
    if (ch == NULL) return 0;
    int c = getchar();
    if (c == EOF) {
        *ch = 0;
        return 0;
    }
    *ch = (uint8_t)c;
    return 1;
}

int16_t M2__M2RT__BusyReadChar(uint8_t *ch) {
    if (ch == NULL) return 0;
#ifndef _WIN32
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) {
        *ch = 0;
        return 0;
    }
    return M2__M2RT__ReadChar(ch);
#else
    if (!_kbhit()) {
        *ch = 0;
        return 0;
    }
    return M2__M2RT__ReadChar(ch);
#endif
}

int16_t M2__M2RT__ReadInt(int32_t *v) {
    int c;
    int neg = 0;
    uint64_t limit;
    uint64_t acc = 0;
    int overflow = 0;

    if (v == NULL) return 0;
    do {
        c = getchar();
    } while (c != EOF && isspace((unsigned char)c));
    if (c == EOF) return 0;

    if (c == '+' || c == '-') {
        neg = (c == '-');
        c = getchar();
    }
    if (c == EOF || !isdigit((unsigned char)c)) {
        if (c != EOF) ungetc(c, stdin);
        return 0;
    }

    limit = neg ? ((uint64_t)INT32_MAX + 1u) : (uint64_t)INT32_MAX;
    while (c != EOF && isdigit((unsigned char)c)) {
        uint64_t digit = (uint64_t)(c - '0');
        if (!overflow) {
            if (acc > (limit - digit) / 10u) {
                overflow = 1;
            } else {
                acc = acc * 10u + digit;
            }
        }
        c = getchar();
    }
    if (c != EOF) {
        ungetc(c, stdin);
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

static int16_t alloc_fd(FILE *fp, char *cname) {
    for (int i = 0; i < M2_MAX_FILES; i++) {
        if (g_files[i] == NULL) {
            g_files[i] = fp;
            g_file_names[i] = cname;
            return (int16_t)(i + 1);
        }
    }
    fclose(fp);
    free(cname);
    return -1;
}

int16_t M2__M2RT__FileOpenRead(const char *name, int32_t name_high) {
    char *cname = m2_dup_cstr(name, name_high);
    FILE *fp;
    if (cname == NULL) return -1;
#ifndef _WIN32
    {
        struct stat st;
        if (stat(cname, &st) == 0 && S_ISDIR(st.st_mode)) {
            free(cname);
            return -1;
        }
    }
#endif
    fp = fopen(cname, "rb");
    if (fp == NULL) {
        free(cname);
        return -1;
    }
    return alloc_fd(fp, cname);
}

int16_t M2__M2RT__FileOpenWrite(const char *name, int32_t name_high) {
    char *cname = m2_dup_cstr(name, name_high);
    FILE *fp;
    if (cname == NULL) return -1;
    fp = fopen(cname, "wb");
    if (fp == NULL) {
        free(cname);
        return -1;
    }
    return alloc_fd(fp, cname);
}

int16_t M2__M2RT__FileClose(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    int rc = fclose(g_files[slot]);
    g_files[slot] = NULL;
    free(g_file_names[slot]);
    g_file_names[slot] = NULL;
    return (rc == 0) ? 0 : -1;
}

int16_t M2__M2RT__FileDelete(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0) return -1;
    char *cname = g_file_names[slot];
    if (g_files[slot] != NULL) {
        fclose(g_files[slot]);
        g_files[slot] = NULL;
    }
    g_file_names[slot] = NULL;
    if (cname == NULL || cname[0] == '\0') {
        free(cname);
        return -1;
    }
    int rc = remove(cname);
    free(cname);
    return (rc == 0) ? 0 : -1;
}

int16_t M2__M2RT__FileReadByte(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    int c = fgetc(g_files[slot]);
    return (c == EOF) ? -1 : (int16_t)(c & 0xFF);
}

int16_t M2__M2RT__FileWriteByte(int16_t fd, int16_t b) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    return (fputc((int)(b & 0xFF), g_files[slot]) == EOF) ? -1 : 0;
}

int16_t M2__M2RT__FileWriteBuf(int16_t fd, const void *buf, int32_t len) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    if (len < 0) return -1;
    if (len == 0) return 0;
    if (buf == NULL) return -1;
    size_t n = fwrite(buf, 1u, (size_t)len, g_files[slot]);
    return (n == (size_t)len) ? 0 : -1;
}

int32_t M2__M2RT__FileGetPos(int16_t fd) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    long pos = ftell(g_files[slot]);
    if (pos < 0 || (int64_t)pos > INT32_MAX) return -1;
    return (int32_t)pos;
}

int16_t M2__M2RT__FileSetPos(int16_t fd, int32_t pos) {
    int slot = fd_to_slot(fd);
    if (slot < 0 || g_files[slot] == NULL) return -1;
    if (pos < 0) return -1;
    return (fseek(g_files[slot], (long)pos, SEEK_SET) == 0) ? 0 : -1;
}

int16_t M2__M2RT__FileExists(const char *name, int32_t name_high) {
    char *cname = m2_dup_cstr(name, name_high);
    FILE *fp;
    if (cname == NULL) return 0;
#ifndef _WIN32
    {
        struct stat st;
        if (stat(cname, &st) == 0 && S_ISDIR(st.st_mode)) {
            free(cname);
            return 0;
        }
    }
#endif
    fp = fopen(cname, "rb");
    free(cname);
    if (fp == NULL) return 0;
    fclose(fp);
    return 1;
}

int32_t M2__M2RT__RealToBits(float r) {
    uint32_t u = 0;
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
    uint64_t u = 0;
    memcpy(&u, &x, sizeof(u));
    return (int32_t)(u >> 32);
}

int32_t M2__M2RT__LongRealLo(double x) {
    uint64_t u = 0;
    memcpy(&u, &x, sizeof(u));
    return (int32_t)(u & 0xFFFFFFFFu);
}

double M2__M2RT__BitsToLongReal(int32_t hi, int32_t lo) {
    uint64_t u = (((uint64_t)(uint32_t)hi) << 32) | (uint64_t)(uint32_t)lo;
    double x = 0.0;
    memcpy(&x, &u, sizeof(x));
    return x;
}
