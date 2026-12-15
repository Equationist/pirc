/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable strict-C99 runtime for m2-pir (Modula-2 -> PIR v1.0.0 compiler).
 * Provides the C ABI backing for stdlib/M2RT.DEF.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/wait.h>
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
static char g_file_names[M2_MAX_FILES][512];

static void m2_str_to_c(const char *src, int32_t high, char *dst, size_t cap) {
    size_t n = (high >= 0) ? (size_t)high + 1u : 0u;
    size_t i = 0;
    if (cap == 0) return;
    while (i < n && i + 1 < cap && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int16_t m2_c_to_str(const char *src, char *dst, int32_t high) {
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
    return (int16_t)i;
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
    return (int16_t)g_argc;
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
    char cname[256];
    const char *val;
    m2_str_to_c(name, name_high, cname, sizeof(cname));
    val = getenv(cname);
    if (val == NULL) {
        if (buf != NULL && buf_high >= 0) buf[0] = '\0';
        return -1;
    }
    return m2_c_to_str(val, buf, buf_high);
}

int16_t M2__M2RT__RunCmd(const char *cmd, int32_t cmd_high) {
    char ccmd[4096];
    int rc;
    m2_str_to_c(cmd, cmd_high, ccmd, sizeof(ccmd));
    fflush(stdout);
    fflush(stderr);
    rc = system(ccmd);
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
    size_t n = (s_high >= 0) ? (size_t)s_high + 1u : 0u;
    for (size_t i = 0; i < n && s[i] != '\0'; i++) {
        putchar((unsigned char)s[i]);
    }
}

void M2__M2RT__WriteErrStr(const char *s, int32_t s_high) {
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
    int c = getchar();
    if (c == EOF) {
        *ch = 0;
        return 0;
    }
    *ch = (uint8_t)c;
    return 1;
}

int16_t M2__M2RT__ReadInt(int32_t *v) {
    long tmp = 0;
    if (scanf("%ld", &tmp) == 1) {
        *v = (int32_t)tmp;
        return 1;
    }
    return 0;
}

static int16_t alloc_fd(FILE *fp, const char *name) {
    for (int i = 0; i < M2_MAX_FILES; i++) {
        if (g_files[i] == NULL) {
            g_files[i] = fp;
            snprintf(g_file_names[i], sizeof(g_file_names[i]), "%s", name);
            return (int16_t)i;
        }
    }
    fclose(fp);
    return -1;
}

int16_t M2__M2RT__FileOpenRead(const char *name, int32_t name_high) {
    char cname[512];
    FILE *fp;
    m2_str_to_c(name, name_high, cname, sizeof(cname));
    fp = fopen(cname, "rb");
    if (fp == NULL) return -1;
    return alloc_fd(fp, cname);
}

int16_t M2__M2RT__FileOpenWrite(const char *name, int32_t name_high) {
    char cname[512];
    FILE *fp;
    m2_str_to_c(name, name_high, cname, sizeof(cname));
    fp = fopen(cname, "wb");
    if (fp == NULL) return -1;
    return alloc_fd(fp, cname);
}

int16_t M2__M2RT__FileClose(int16_t fd) {
    if (fd < 0 || fd >= M2_MAX_FILES || g_files[fd] == NULL) return -1;
    int rc = fclose(g_files[fd]);
    g_files[fd] = NULL;
    g_file_names[fd][0] = '\0';
    return (rc == 0) ? 0 : -1;
}

int16_t M2__M2RT__FileDelete(int16_t fd) {
    char cname[512];
    if (fd < 0 || fd >= M2_MAX_FILES) return -1;
    snprintf(cname, sizeof(cname), "%s", g_file_names[fd]);
    if (g_files[fd] != NULL) {
        fclose(g_files[fd]);
        g_files[fd] = NULL;
    }
    g_file_names[fd][0] = '\0';
    if (cname[0] == '\0') return -1;
    return (remove(cname) == 0) ? 0 : -1;
}

int16_t M2__M2RT__FileReadByte(int16_t fd) {
    if (fd < 0 || fd >= M2_MAX_FILES || g_files[fd] == NULL) return -1;
    int c = fgetc(g_files[fd]);
    return (c == EOF) ? -1 : (int16_t)(c & 0xFF);
}

int16_t M2__M2RT__FileWriteByte(int16_t fd, int16_t b) {
    if (fd < 0 || fd >= M2_MAX_FILES || g_files[fd] == NULL) return -1;
    return (fputc((int)(b & 0xFF), g_files[fd]) == EOF) ? -1 : 0;
}

int16_t M2__M2RT__FileWriteBuf(int16_t fd, const void *buf, int32_t len) {
    if (fd < 0 || fd >= M2_MAX_FILES || g_files[fd] == NULL) return -1;
    if (len <= 0) return 0;
    size_t n = fwrite(buf, 1u, (size_t)len, g_files[fd]);
    return (n == (size_t)len) ? 0 : -1;
}

int32_t M2__M2RT__FileGetPos(int16_t fd) {
    if (fd < 0 || fd >= M2_MAX_FILES || g_files[fd] == NULL) return -1;
    long pos = ftell(g_files[fd]);
    return (pos < 0) ? -1 : (int32_t)pos;
}

int16_t M2__M2RT__FileSetPos(int16_t fd, int32_t pos) {
    if (fd < 0 || fd >= M2_MAX_FILES || g_files[fd] == NULL) return -1;
    return (fseek(g_files[fd], (long)pos, SEEK_SET) == 0) ? 0 : -1;
}

int16_t M2__M2RT__FileExists(const char *name, int32_t name_high) {
    char cname[512];
    FILE *fp;
    m2_str_to_c(name, name_high, cname, sizeof(cname));
    fp = fopen(cname, "rb");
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
