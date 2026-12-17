/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable strict-C99 runtime for fpc-pir (FreePascal 3.2.4 -> PIR v1.0.0).
 *
 * Memory layouts:
 *   - ShortString (string[N]): [N+1] uint8_t value, byte[0] = len (0..N),
 *                              bytes[1..len] = data.
 *   - AnsiString (string {$H+}): char * pointing to NUL-terminated data,
 *                                NULL = empty string "".
 *                                24-byte FpcStrHdr precedes data[0]:
 *                                  [-24] codepage:i16, [-22] elemsize:i16,
 *                                  [-20] pad:i32, [-16] refcnt:i64 (-1=immortal),
 *                                  [-8] len:i64.
 *   - UnicodeString / WideString: uint16_t * with same 24-byte FpcStrHdr
 *                                 (elemsize = 2), NULL = empty.
 *   - Dynamic array: void * pointing to elem[0], NULL = empty (len=0, high=-1).
 *                    16-byte FpcDynArrHdr precedes elem[0]:
 *                      [-16] refcnt:i64, [-8] high:i64 (len - 1).
 *   - Class instance: [0] vmt:ptr, [8+] fields.
 *   - Class VMT:      [0] inst_size:i64, [8] neg_inst_size:i64,
 *                     [16] parent_vmt:ptr, [24] class_name:ptr (C string),
 *                     [32] intf_table:ptr, [40] rtti_ptr:ptr,
 *                     [48+] virtual method table slots.
 *   - File / Text:    64-byte opaque struct holding FILE*, mode, recsize, path, etc.
 */

#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ========================================================================= */
/* Headers & Constants                                                       */
/* ========================================================================= */

typedef struct {
    uint16_t codepage;
    uint16_t elemsize;
    int32_t pad;
    int64_t refcnt;
    int64_t len;
} FpcStrHdr;

typedef struct {
    int64_t refcnt;
    int64_t high;
} FpcDynArrHdr;

typedef struct {
    FILE *fp;
    int32_t mode;     /* 0=closed, 1=read, 2=write, 3=readwrite */
    int32_t recsize;
    int32_t is_text;
    int32_t pad;
    char *path;
} FpcFileRec;

typedef char fpc_str_hdr_check[sizeof(FpcStrHdr) == 24 ? 1 : -1];
typedef char fpc_dyn_hdr_check[sizeof(FpcDynArrHdr) == 16 ? 1 : -1];

/* Declared in runtime/pir_rt.c */
extern void __pir_unwind_resume(void *exc);

/* ========================================================================= */
/* Process CLI Args & Globals                                                */
/* ========================================================================= */

static int g_argc = 0;
static char **g_argv = NULL;
static int32_t g_inoutres = 0;
static int32_t g_exitcode = 0;

void fpc_pir_set_args(int32_t argc, char **argv) {
    g_argc = (int)argc;
    g_argv = argv;
}

int32_t fpc_pir_paramcount(void) {
    return g_argc > 0 ? (int32_t)(g_argc - 1) : 0;
}

int32_t fpc_pir_get_inoutres(void) {
    int32_t r = g_inoutres;
    g_inoutres = 0;
    return r;
}

void fpc_pir_set_inoutres(int32_t v) {
    g_inoutres = v;
}

int32_t fpc_pir_get_exitcode(void) {
    return g_exitcode;
}

void fpc_pir_set_exitcode(int32_t v) {
    g_exitcode = v;
}

void fpc_pir_halt(int32_t code) {
    exit((int)code);
}

void fpc_pir_runerror(int32_t code) {
    fprintf(stderr, "Runtime error %d\n", (int)code);
    exit((int)(code ? code : 1));
}

void fpc_pir_assert_fail(const char *msg, const char *fname, int32_t line) {
    fprintf(stderr, "Assertion failed: %s (%s:%d)\n",
            msg ? msg : "", fname ? fname : "<unknown>", (int)line);
    exit(227);
}

/* ========================================================================= */
/* Memory Management                                                         */
/* ========================================================================= */

void *fpc_pir_getmem(int64_t sz) {
    if (sz <= 0) sz = 1;
    void *p = malloc((size_t)sz);
    if (!p) {
        fprintf(stderr, "fpc-pir: out of memory (%" PRId64 " bytes)\n", sz);
        exit(203);
    }
    return p;
}

void *fpc_pir_allocmem(int64_t sz) {
    if (sz <= 0) sz = 1;
    void *p = calloc(1, (size_t)sz);
    if (!p) {
        fprintf(stderr, "fpc-pir: out of memory (%" PRId64 " bytes)\n", sz);
        exit(203);
    }
    return p;
}

void fpc_pir_freemem(void *p) {
    free(p);
}

void *fpc_pir_reallocmem(void *p, int64_t sz) {
    if (sz <= 0) {
        free(p);
        return NULL;
    }
    void *np = realloc(p, (size_t)sz);
    if (!np) {
        fprintf(stderr, "fpc-pir: out of memory (realloc %" PRId64 " bytes)\n", sz);
        exit(203);
    }
    return np;
}

void fpc_pir_fillchar(void *dst, int64_t count, uint8_t val) {
    if (dst && count > 0) {
        memset(dst, (int)val, (size_t)count);
    }
}

void fpc_pir_fillword(void *dst, int64_t count, uint16_t val) {
    if (!dst || count <= 0) return;
    uint16_t *p = (uint16_t *)dst;
    for (int64_t i = 0; i < count; i++) p[i] = val;
}

void fpc_pir_filldword(void *dst, int64_t count, uint32_t val) {
    if (!dst || count <= 0) return;
    uint32_t *p = (uint32_t *)dst;
    for (int64_t i = 0; i < count; i++) p[i] = val;
}

void fpc_pir_fillqword(void *dst, int64_t count, uint64_t val) {
    if (!dst || count <= 0) return;
    uint64_t *p = (uint64_t *)dst;
    for (int64_t i = 0; i < count; i++) p[i] = val;
}

void fpc_pir_move(const void *src, void *dst, int64_t count) {
    if (src && dst && count > 0) {
        memmove(dst, src, (size_t)count);
    }
}

int64_t fpc_pir_comparebyte(const void *a, const void *b, int64_t len) {
    if (len <= 0) return 0;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int64_t i = 0; i < len; i++) {
        if (pa[i] != pb[i]) return (int64_t)pa[i] - (int64_t)pb[i];
    }
    return 0;
}

int64_t fpc_pir_indexbyte(const void *buf, int64_t len, uint8_t val) {
    if (!buf || len <= 0) return -1;
    const uint8_t *p = (const uint8_t *)buf;
    for (int64_t i = 0; i < len; i++) {
        if (p[i] == val) return i;
    }
    return -1;
}

int64_t fpc_pir_indexword(const void *buf, int64_t len, uint16_t val) {
    if (!buf || len <= 0) return -1;
    const uint16_t *p = (const uint16_t *)buf;
    for (int64_t i = 0; i < len; i++) {
        if (p[i] == val) return i;
    }
    return -1;
}

int64_t fpc_pir_indexdword(const void *buf, int64_t len, uint32_t val) {
    if (!buf || len <= 0) return -1;
    const uint32_t *p = (const uint32_t *)buf;
    for (int64_t i = 0; i < len; i++) {
        if (p[i] == val) return i;
    }
    return -1;
}

/* ========================================================================= */
/* AnsiString Runtime                                                        */
/* ========================================================================= */

char *fpc_pir_ansi_new(const char *data, int64_t len) {
    if (len <= 0) return NULL;
    FpcStrHdr *h = (FpcStrHdr *)malloc(sizeof(FpcStrHdr) + (size_t)len + 1);
    if (!h) {
        fprintf(stderr, "fpc-pir: out of memory allocating AnsiString\n");
        exit(203);
    }
    h->codepage = 65001;
    h->elemsize = 1;
    h->pad = 0;
    h->refcnt = 1;
    h->len = len;
    char *s = (char *)(h + 1);
    if (data) {
        memcpy(s, data, (size_t)len);
    } else {
        memset(s, 0, (size_t)len);
    }
    s[len] = '\0';
    return s;
}

char *fpc_pir_ansi_from_cstr(const char *cstr) {
    if (!cstr || cstr[0] == '\0') return NULL;
    return fpc_pir_ansi_new(cstr, (int64_t)strlen(cstr));
}

char *fpc_pir_ansi_from_char(uint8_t ch) {
    char c = (char)ch;
    return fpc_pir_ansi_new(&c, 1);
}

int64_t fpc_pir_ansi_len(const char *s) {
    if (!s) return 0;
    const FpcStrHdr *h = ((const FpcStrHdr *)s) - 1;
    return h->len;
}

const char *fpc_pir_ansi_pchar(const char *s) {
    return s ? s : "";
}

void fpc_pir_ansi_incref(char *s) {
    if (!s) return;
    FpcStrHdr *h = ((FpcStrHdr *)s) - 1;
    if (h->refcnt > 0) h->refcnt++;
}

void fpc_pir_ansi_decref(char *s) {
    if (!s) return;
    FpcStrHdr *h = ((FpcStrHdr *)s) - 1;
    if (h->refcnt > 0) {
        h->refcnt--;
        if (h->refcnt == 0) free(h);
    }
}

void fpc_pir_ansi_assign(char **dst, char *src) {
    if (!dst) return;
    if (*dst == src) return;
    fpc_pir_ansi_incref(src);
    fpc_pir_ansi_decref(*dst);
    *dst = src;
}

char *fpc_pir_ansi_unique(char **ps) {
    if (!ps || !*ps) return NULL;
    FpcStrHdr *h = ((FpcStrHdr *)(*ps)) - 1;
    if (h->refcnt == 1) return *ps;
    char *copy = fpc_pir_ansi_new(*ps, h->len);
    fpc_pir_ansi_decref(*ps);
    *ps = copy;
    return copy;
}

void fpc_pir_ansi_setlength(char **ps, int64_t newlen) {
    if (!ps) return;
    if (newlen <= 0) {
        *ps = NULL;
        return;
    }
    int64_t oldlen = fpc_pir_ansi_len(*ps);
    char *ns = fpc_pir_ansi_new(NULL, newlen);
    if (*ps && oldlen > 0) {
        int64_t cpy = oldlen < newlen ? oldlen : newlen;
        memcpy(ns, *ps, (size_t)cpy);
    }
    *ps = ns;
}

char *fpc_pir_ansi_concat(const char *a, const char *b) {
    int64_t la = fpc_pir_ansi_len(a);
    int64_t lb = fpc_pir_ansi_len(b);
    if (la == 0 && lb == 0) return NULL;
    char *r = fpc_pir_ansi_new(NULL, la + lb);
    if (la > 0) memcpy(r, a, (size_t)la);
    if (lb > 0) memcpy(r + la, b, (size_t)lb);
    r[la + lb] = '\0';
    return r;
}

int32_t fpc_pir_ansi_cmp(const char *a, const char *b) {
    int64_t la = fpc_pir_ansi_len(a);
    int64_t lb = fpc_pir_ansi_len(b);
    int64_t m = la < lb ? la : lb;
    if (m > 0) {
        int c = memcmp(a, b, (size_t)m);
        if (c != 0) return c < 0 ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

char *fpc_pir_ansi_copy(const char *s, int64_t idx, int64_t cnt) {
    int64_t slen = fpc_pir_ansi_len(s);
    if (slen == 0 || cnt <= 0) return NULL;
    if (idx < 1) {
        cnt -= (1 - idx);
        idx = 1;
    }
    if (idx > slen || cnt <= 0) return NULL;
    int64_t avail = slen - (idx - 1);
    if (cnt > avail) cnt = avail;
    return fpc_pir_ansi_new(s + (idx - 1), cnt);
}

void fpc_pir_ansi_delete(char **ps, int64_t idx, int64_t cnt) {
    if (!ps || !*ps || cnt <= 0) return;
    int64_t slen = fpc_pir_ansi_len(*ps);
    if (idx < 1 || idx > slen) return;
    int64_t avail = slen - (idx - 1);
    if (cnt > avail) cnt = avail;
    int64_t newlen = slen - cnt;
    if (newlen <= 0) {
        *ps = NULL;
        return;
    }
    char *ns = fpc_pir_ansi_new(NULL, newlen);
    if (idx > 1) memcpy(ns, *ps, (size_t)(idx - 1));
    int64_t tail = slen - (idx - 1 + cnt);
    if (tail > 0) memcpy(ns + (idx - 1), (*ps) + (idx - 1 + cnt), (size_t)tail);
    *ps = ns;
}

void fpc_pir_ansi_insert(const char *ins, char **ps, int64_t idx) {
    if (!ps) return;
    int64_t ilen = fpc_pir_ansi_len(ins);
    if (ilen <= 0) return;
    int64_t slen = fpc_pir_ansi_len(*ps);
    if (idx < 1) idx = 1;
    if (idx > slen + 1) idx = slen + 1;
    char *ns = fpc_pir_ansi_new(NULL, slen + ilen);
    int64_t pre = idx - 1;
    if (pre > 0) memcpy(ns, *ps, (size_t)pre);
    memcpy(ns + pre, ins, (size_t)ilen);
    int64_t post = slen - pre;
    if (post > 0) memcpy(ns + pre + ilen, (*ps) + pre, (size_t)post);
    *ps = ns;
}

int64_t fpc_pir_ansi_pos(const char *sub, const char *s) {
    int64_t nlen = fpc_pir_ansi_len(sub);
    int64_t hlen = fpc_pir_ansi_len(s);
    if (nlen <= 0 || hlen < nlen) return 0;
    for (int64_t i = 0; i <= hlen - nlen; i++) {
        if (memcmp(s + i, sub, (size_t)nlen) == 0) return i + 1;
    }
    return 0;
}

int64_t fpc_pir_ansi_pos_char(uint8_t ch, const char *s) {
    int64_t hlen = fpc_pir_ansi_len(s);
    for (int64_t i = 0; i < hlen; i++) {
        if ((uint8_t)s[i] == ch) return i + 1;
    }
    return 0;
}

char *fpc_pir_ansi_upcase(const char *s) {
    int64_t len = fpc_pir_ansi_len(s);
    if (len <= 0) return NULL;
    char *r = fpc_pir_ansi_new(s, len);
    for (int64_t i = 0; i < len; i++) {
        if (r[i] >= 'a' && r[i] <= 'z') r[i] = (char)(r[i] - 32);
    }
    return r;
}

char *fpc_pir_ansi_lowercase(const char *s) {
    int64_t len = fpc_pir_ansi_len(s);
    if (len <= 0) return NULL;
    char *r = fpc_pir_ansi_new(s, len);
    for (int64_t i = 0; i < len; i++) {
        if (r[i] >= 'A' && r[i] <= 'Z') r[i] = (char)(r[i] + 32);
    }
    return r;
}

char *fpc_pir_str_of_char(uint8_t ch, int64_t cnt) {
    if (cnt <= 0) return NULL;
    char *r = fpc_pir_ansi_new(NULL, cnt);
    memset(r, (int)ch, (size_t)cnt);
    return r;
}

char *fpc_pir_paramstr(int32_t idx) {
    if (idx < 0 || idx >= g_argc || !g_argv) return NULL;
    return fpc_pir_ansi_from_cstr(g_argv[idx]);
}

/* ========================================================================= */
/* ShortString Runtime                                                       */
/* ========================================================================= */

void fpc_pir_sstr_assign(uint8_t *dst, int64_t dst_max, const uint8_t *src) {
    if (!dst) return;
    if (dst_max < 0) dst_max = 0;
    if (dst_max > 255) dst_max = 255;
    if (!src) {
        dst[0] = 0;
        return;
    }
    int64_t n = (int64_t)src[0];
    if (n > dst_max) n = dst_max;
    dst[0] = (uint8_t)n;
    if (n > 0) memmove(dst + 1, src + 1, (size_t)n);
}

void fpc_pir_sstr_from_cstr(uint8_t *dst, int64_t dst_max, const char *cstr) {
    if (!dst) return;
    if (dst_max < 0) dst_max = 0;
    if (dst_max > 255) dst_max = 255;
    if (!cstr) {
        dst[0] = 0;
        return;
    }
    int64_t n = (int64_t)strlen(cstr);
    if (n > dst_max) n = dst_max;
    dst[0] = (uint8_t)n;
    if (n > 0) memcpy(dst + 1, cstr, (size_t)n);
}

void fpc_pir_sstr_from_ansi(uint8_t *dst, int64_t dst_max, const char *ansi) {
    if (!dst) return;
    if (dst_max < 0) dst_max = 0;
    if (dst_max > 255) dst_max = 255;
    int64_t n = fpc_pir_ansi_len(ansi);
    if (n > dst_max) n = dst_max;
    dst[0] = (uint8_t)n;
    if (n > 0) memcpy(dst + 1, ansi, (size_t)n);
}

void fpc_pir_sstr_from_char(uint8_t *dst, int64_t dst_max, uint8_t ch) {
    if (!dst) return;
    if (dst_max <= 0) {
        dst[0] = 0;
        return;
    }
    dst[0] = 1;
    dst[1] = ch;
}

char *fpc_pir_sstr_to_ansi(const uint8_t *src) {
    if (!src || src[0] == 0) return NULL;
    return fpc_pir_ansi_new((const char *)(src + 1), (int64_t)src[0]);
}

void fpc_pir_sstr_concat(uint8_t *dst, int64_t dst_max, const uint8_t *a, const uint8_t *b) {
    if (!dst) return;
    if (dst_max < 0) dst_max = 0;
    if (dst_max > 255) dst_max = 255;
    uint8_t tmp[256];
    int64_t la = a ? (int64_t)a[0] : 0;
    int64_t lb = b ? (int64_t)b[0] : 0;
    if (la > dst_max) la = dst_max;
    if (la + lb > dst_max) lb = dst_max - la;
    tmp[0] = (uint8_t)(la + lb);
    if (la > 0) memcpy(tmp + 1, a + 1, (size_t)la);
    if (lb > 0) memcpy(tmp + 1 + la, b + 1, (size_t)lb);
    memcpy(dst, tmp, (size_t)(la + lb + 1));
}

int32_t fpc_pir_sstr_cmp(const uint8_t *a, const uint8_t *b) {
    int64_t la = a ? (int64_t)a[0] : 0;
    int64_t lb = b ? (int64_t)b[0] : 0;
    int64_t m = la < lb ? la : lb;
    if (m > 0) {
        int c = memcmp(a + 1, b + 1, (size_t)m);
        if (c != 0) return c < 0 ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

void fpc_pir_sstr_copy(uint8_t *dst, int64_t dst_max, const uint8_t *src, int64_t idx, int64_t cnt) {
    if (!dst) return;
    if (dst_max > 255) dst_max = 255;
    int64_t slen = src ? (int64_t)src[0] : 0;
    if (slen == 0 || cnt <= 0 || dst_max <= 0) {
        dst[0] = 0;
        return;
    }
    if (idx < 1) {
        cnt -= (1 - idx);
        idx = 1;
    }
    if (idx > slen || cnt <= 0) {
        dst[0] = 0;
        return;
    }
    int64_t avail = slen - (idx - 1);
    if (cnt > avail) cnt = avail;
    if (cnt > dst_max) cnt = dst_max;
    dst[0] = (uint8_t)cnt;
    memmove(dst + 1, src + idx, (size_t)cnt);
}

void fpc_pir_sstr_delete(uint8_t *s, int64_t idx, int64_t cnt) {
    if (!s || cnt <= 0) return;
    int64_t slen = (int64_t)s[0];
    if (idx < 1 || idx > slen) return;
    int64_t avail = slen - (idx - 1);
    if (cnt > avail) cnt = avail;
    int64_t tail = slen - (idx - 1 + cnt);
    if (tail > 0) memmove(s + idx, s + idx + cnt, (size_t)tail);
    s[0] = (uint8_t)(slen - cnt);
}

void fpc_pir_sstr_insert(const uint8_t *ins, uint8_t *dst, int64_t dst_max, int64_t idx) {
    if (!dst || !ins) return;
    if (dst_max > 255) dst_max = 255;
    int64_t ilen = (int64_t)ins[0];
    int64_t slen = (int64_t)dst[0];
    if (ilen <= 0 || dst_max <= 0) return;
    if (idx < 1) idx = 1;
    if (idx > slen + 1) idx = slen + 1;
    uint8_t tmp[256];
    int64_t pre = idx - 1;
    int64_t out = 0;
    for (int64_t i = 0; i < pre && out < dst_max; i++) tmp[++out] = dst[1 + i];
    for (int64_t i = 0; i < ilen && out < dst_max; i++) tmp[++out] = ins[1 + i];
    for (int64_t i = pre; i < slen && out < dst_max; i++) tmp[++out] = dst[1 + i];
    tmp[0] = (uint8_t)out;
    memcpy(dst, tmp, (size_t)(out + 1));
}

int64_t fpc_pir_sstr_pos(const uint8_t *sub, const uint8_t *s) {
    int64_t nlen = sub ? (int64_t)sub[0] : 0;
    int64_t hlen = s ? (int64_t)s[0] : 0;
    if (nlen <= 0 || hlen < nlen) return 0;
    for (int64_t i = 0; i <= hlen - nlen; i++) {
        if (memcmp(s + 1 + i, sub + 1, (size_t)nlen) == 0) return i + 1;
    }
    return 0;
}

/* ========================================================================= */
/* UnicodeString / WideString Runtime                                        */
/* ========================================================================= */

uint16_t *fpc_pir_ustr_new(const uint16_t *data, int64_t len) {
    if (len <= 0) return NULL;
    FpcStrHdr *h = (FpcStrHdr *)malloc(sizeof(FpcStrHdr) + (size_t)(len + 1) * 2);
    if (!h) exit(203);
    h->codepage = 1200;
    h->elemsize = 2;
    h->pad = 0;
    h->refcnt = 1;
    h->len = len;
    uint16_t *s = (uint16_t *)(h + 1);
    if (data) memcpy(s, data, (size_t)len * 2);
    else memset(s, 0, (size_t)len * 2);
    s[len] = 0;
    return s;
}

int64_t fpc_pir_ustr_len(const uint16_t *s) {
    if (!s) return 0;
    const FpcStrHdr *h = ((const FpcStrHdr *)s) - 1;
    return h->len;
}

uint16_t *fpc_pir_ustr_from_ansi(const char *s) {
    int64_t len = fpc_pir_ansi_len(s);
    if (len <= 0) return NULL;
    uint16_t *u = fpc_pir_ustr_new(NULL, len);
    for (int64_t i = 0; i < len; i++) u[i] = (uint16_t)(uint8_t)s[i];
    return u;
}

char *fpc_pir_ustr_to_ansi(const uint16_t *u) {
    int64_t len = fpc_pir_ustr_len(u);
    if (len <= 0) return NULL;
    char *s = fpc_pir_ansi_new(NULL, len);
    for (int64_t i = 0; i < len; i++) s[i] = (char)(u[i] < 256 ? u[i] : '?');
    return s;
}

void fpc_pir_ustr_setlength(uint16_t **ps, int64_t newlen) {
    if (!ps) return;
    if (newlen <= 0) {
        *ps = NULL;
        return;
    }
    int64_t oldlen = fpc_pir_ustr_len(*ps);
    uint16_t *ns = fpc_pir_ustr_new(NULL, newlen);
    if (*ps && oldlen > 0) {
        int64_t cpy = oldlen < newlen ? oldlen : newlen;
        memcpy(ns, *ps, (size_t)cpy * 2);
    }
    *ps = ns;
}

uint16_t *fpc_pir_ustr_concat(const uint16_t *a, const uint16_t *b) {
    int64_t la = fpc_pir_ustr_len(a);
    int64_t lb = fpc_pir_ustr_len(b);
    if (la == 0 && lb == 0) return NULL;
    uint16_t *r = fpc_pir_ustr_new(NULL, la + lb);
    if (la > 0) memcpy(r, a, (size_t)la * 2);
    if (lb > 0) memcpy(r + la, b, (size_t)lb * 2);
    return r;
}

int32_t fpc_pir_ustr_cmp(const uint16_t *a, const uint16_t *b) {
    int64_t la = fpc_pir_ustr_len(a);
    int64_t lb = fpc_pir_ustr_len(b);
    int64_t m = la < lb ? la : lb;
    for (int64_t i = 0; i < m; i++) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

/* ========================================================================= */
/* Number <-> String Conversions                                             */
/* ========================================================================= */

char *fpc_pir_int_to_str(int64_t v) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%" PRId64, v);
    return fpc_pir_ansi_new(buf, (int64_t)n);
}

char *fpc_pir_uint_to_str(uint64_t v) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%" PRIu64, v);
    return fpc_pir_ansi_new(buf, (int64_t)n);
}

char *fpc_pir_float_to_str(double v) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%.17g", v);
    return fpc_pir_ansi_new(buf, (int64_t)n);
}

char *fpc_pir_int_to_hex(uint64_t v, int32_t digits) {
    char buf[64];
    if (digits < 1) digits = 1;
    if (digits > 16) digits = 16;
    int n = snprintf(buf, sizeof(buf), "%0*" PRIX64, (int)digits, v);
    return fpc_pir_ansi_new(buf, (int64_t)n);
}

int64_t fpc_pir_val_int(const char *s, int32_t *code) {
    if (!s) {
        if (code) *code = 1;
        return 0;
    }
    const char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') {
        if (code) *code = 1;
        return 0;
    }
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') { p++; }
    int base = 10;
    if (*p == '$') { base = 16; p++; }
    else if (*p == '%') { base = 2; p++; }
    else if (*p == '&') { base = 8; p++; }
    else if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base = 16; p += 2; }
    if (*p == '\0') {
        if (code) *code = (int32_t)(p - s) + 1;
        return 0;
    }
    uint64_t acc = 0;
    while (*p) {
        int d = -1;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
        if (d < 0 || d >= base) {
            if (code) *code = (int32_t)(p - s) + 1;
            return 0;
        }
        acc = acc * (uint64_t)base + (uint64_t)d;
        p++;
    }
    if (code) *code = 0;
    return neg ? -(int64_t)acc : (int64_t)acc;
}

double fpc_pir_val_float(const char *s, int32_t *code) {
    if (!s) {
        if (code) *code = 1;
        return 0.0;
    }
    const char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') {
        if (code) *code = 1;
        return 0.0;
    }
    char *endp = NULL;
    double v = strtod(p, &endp);
    if (!endp || *endp != '\0') {
        if (code) *code = endp ? (int32_t)(endp - s) + 1 : 1;
        return 0.0;
    }
    if (code) *code = 0;
    return v;
}

void fpc_pir_str_int_sstr(int64_t v, int32_t width, uint8_t *dst, int64_t dst_max) {
    char buf[128];
    if (width > 0) snprintf(buf, sizeof(buf), "%*" PRId64, (int)width, v);
    else snprintf(buf, sizeof(buf), "%" PRId64, v);
    fpc_pir_sstr_from_cstr(dst, dst_max, buf);
}

void fpc_pir_str_uint_sstr(uint64_t v, int32_t width, uint8_t *dst, int64_t dst_max) {
    char buf[128];
    if (width > 0) snprintf(buf, sizeof(buf), "%*" PRIu64, (int)width, v);
    else snprintf(buf, sizeof(buf), "%" PRIu64, v);
    fpc_pir_sstr_from_cstr(dst, dst_max, buf);
}

void fpc_pir_str_float_sstr(double v, int32_t width, int32_t prec, uint8_t *dst, int64_t dst_max) {
    char buf[128];
    if (prec >= 0) snprintf(buf, sizeof(buf), "%*.*f", width > 0 ? (int)width : 0, (int)prec, v);
    else if (width > 0) snprintf(buf, sizeof(buf), "%*g", (int)width, v);
    else snprintf(buf, sizeof(buf), "%.15g", v);
    fpc_pir_sstr_from_cstr(dst, dst_max, buf);
}

/* ========================================================================= */
/* Dynamic Arrays                                                            */
/* ========================================================================= */

int64_t fpc_pir_dynarr_len(const void *a) {
    if (!a) return 0;
    const FpcDynArrHdr *h = ((const FpcDynArrHdr *)a) - 1;
    return h->high + 1;
}

int64_t fpc_pir_dynarr_high(const void *a) {
    if (!a) return -1;
    const FpcDynArrHdr *h = ((const FpcDynArrHdr *)a) - 1;
    return h->high;
}

void fpc_pir_dynarr_setlength(void **pa, int64_t newlen, int64_t elem_sz) {
    if (!pa) return;
    if (newlen <= 0) {
        *pa = NULL;
        return;
    }
    if (elem_sz <= 0) elem_sz = 1;
    int64_t oldlen = fpc_pir_dynarr_len(*pa);
    FpcDynArrHdr *h = (FpcDynArrHdr *)calloc(1, sizeof(FpcDynArrHdr) + (size_t)newlen * (size_t)elem_sz);
    if (!h) exit(203);
    h->refcnt = 1;
    h->high = newlen - 1;
    void *na = (void *)(h + 1);
    if (*pa && oldlen > 0) {
        int64_t cpy = oldlen < newlen ? oldlen : newlen;
        memcpy(na, *pa, (size_t)cpy * (size_t)elem_sz);
    }
    *pa = na;
}

void *fpc_pir_dynarr_copy(const void *src, int64_t idx, int64_t cnt, int64_t elem_sz) {
    int64_t slen = fpc_pir_dynarr_len(src);
    if (slen == 0 || cnt <= 0 || elem_sz <= 0) return NULL;
    if (idx < 0) { cnt += idx; idx = 0; }
    if (idx >= slen || cnt <= 0) return NULL;
    if (idx + cnt > slen) cnt = slen - idx;
    void *na = NULL;
    fpc_pir_dynarr_setlength(&na, cnt, elem_sz);
    memcpy(na, (const uint8_t *)src + (size_t)idx * (size_t)elem_sz, (size_t)cnt * (size_t)elem_sz);
    return na;
}

/* ========================================================================= */
/* 256-bit Sets (32 bytes = 4 x uint64_t)                                    */
/* ========================================================================= */

void fpc_pir_set_zero(void *dst) {
    memset(dst, 0, 32);
}

void fpc_pir_set_add_elem(void *dst, int64_t e) {
    if (e < 0 || e > 255) return;
    uint8_t *p = (uint8_t *)dst;
    p[e >> 3] |= (uint8_t)(1u << (e & 7));
}

void fpc_pir_set_del_elem(void *dst, int64_t e) {
    if (e < 0 || e > 255) return;
    uint8_t *p = (uint8_t *)dst;
    p[e >> 3] &= (uint8_t)~(1u << (e & 7));
}

void fpc_pir_set_add_range(void *dst, int64_t lo, int64_t hi) {
    if (lo < 0) lo = 0;
    if (hi > 255) hi = 255;
    uint8_t *p = (uint8_t *)dst;
    for (int64_t i = lo; i <= hi; i++) {
        p[i >> 3] |= (uint8_t)(1u << (i & 7));
    }
}

int32_t fpc_pir_set_in(const void *s, int64_t e) {
    if (e < 0 || e > 255) return 0;
    const uint8_t *p = (const uint8_t *)s;
    return (p[e >> 3] & (uint8_t)(1u << (e & 7))) ? 1 : 0;
}

void fpc_pir_set_union(void *dst, const void *a, const void *b) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t *pd = (uint8_t *)dst;
    for (int i = 0; i < 32; i++) pd[i] = (uint8_t)(pa[i] | pb[i]);
}

void fpc_pir_set_diff(void *dst, const void *a, const void *b) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t *pd = (uint8_t *)dst;
    for (int i = 0; i < 32; i++) pd[i] = (uint8_t)(pa[i] & (uint8_t)~pb[i]);
}

void fpc_pir_set_inter(void *dst, const void *a, const void *b) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t *pd = (uint8_t *)dst;
    for (int i = 0; i < 32; i++) pd[i] = (uint8_t)(pa[i] & pb[i]);
}

void fpc_pir_set_symdiff(void *dst, const void *a, const void *b) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t *pd = (uint8_t *)dst;
    for (int i = 0; i < 32; i++) pd[i] = (uint8_t)(pa[i] ^ pb[i]);
}

int32_t fpc_pir_set_eq(const void *a, const void *b) {
    return memcmp(a, b, 32) == 0 ? 1 : 0;
}

int32_t fpc_pir_set_le(const void *a, const void *b) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int i = 0; i < 32; i++) {
        if ((pa[i] & (uint8_t)~pb[i]) != 0) return 0;
    }
    return 1;
}

/* ========================================================================= */
/* Classes, VMTs, Metaclasses, Interfaces                                    */
/* ========================================================================= */

static void *fpc_pir_parent_vmt(void *cur) {
    if (!cur) return NULL;
    void *p = ((void **)cur)[2]; /* parent_vmt at slot 2 (+16) */
    if (!p) return NULL;
    int64_t sz = ((int64_t *)p)[0];
    int64_t nsz = ((int64_t *)p)[1];
    if (sz > 0 && sz < (1LL << 30) && nsz == -sz) {
        return p; /* direct parent VMT */
    }
    return *(void **)p; /* FPC indirect parent VMT (VMT_*_indirect) */
}

void *fpc_pir_obj_alloc(void *vmt) {
    if (!vmt) return NULL;
    int64_t inst_sz = *(int64_t *)vmt;
    if (inst_sz < 8) inst_sz = 8;
    void *obj = calloc(1, (size_t)inst_sz);
    if (!obj) exit(203);
    *(void **)obj = vmt;
    return obj;
}

void *fpc_pir_obj_alloc_fpc(void *vmt) {
    void *obj = fpc_pir_obj_alloc(vmt);
    if (!obj) return NULL;
    int64_t inst_sz = *(int64_t *)vmt;
    if (inst_sz < 8) inst_sz = 8;
    /* Initialize interface VTable slots from VMT[10] (IntfTable) along inheritance chain.
       FPC 64-bit TInterfaceTable: +0 uint64 EntryCount, +8 Entries[0..] (56 bytes each:
       +0 IID ptr, +8 VTable ptr, +16 IOffset int64, +24 IIDStr ptr, +32 16B IID, +48 IType int32). */
    void *cur = vmt;
    for (int depth = 0; cur && depth < 128; depth++) {
        int64_t csz = ((int64_t *)cur)[0];
        int64_t cnsz = ((int64_t *)cur)[1];
        if (csz <= 0 || csz >= (1LL << 30) || cnsz != -csz) break;
        void *itbl = ((void **)cur)[10];
        if (itbl) {
            uint64_t cnt = 0;
            memcpy(&cnt, itbl, sizeof(cnt));
            if (cnt > 0 && cnt < 4096) {
                const uint8_t *base = (const uint8_t *)itbl + 8;
                for (uint64_t i = 0; i < cnt; i++) {
                    const uint8_t *e = base + i * 56u;
                    void *vtbl = NULL;
                    int64_t iofs = 0;
                    int32_t itype = 0;
                    memcpy(&vtbl, e + 8, sizeof(vtbl));
                    memcpy(&iofs, e + 16, sizeof(iofs));
                    memcpy(&itype, e + 48, sizeof(itype));
                    if (itype == 0 && vtbl != NULL && iofs > 0 && iofs + 8 <= inst_sz) {
                        void **slot = (void **)((uint8_t *)obj + iofs);
                        if (*slot == NULL) *slot = vtbl;
                    }
                }
            }
        }
        cur = fpc_pir_parent_vmt(cur);
    }
    return obj;
}

void fpc_pir_obj_free(void *obj) {
    free(obj);
}

int32_t fpc_pir_inherits_from(void *vmt, void *target_vmt) {
    if (!vmt || !target_vmt) return 0;
    void *cur = vmt;
    for (int depth = 0; cur && depth < 128; depth++) {
        if (cur == target_vmt) return 1;
        cur = fpc_pir_parent_vmt(cur);
    }
    return 0;
}

int32_t fpc_pir_is_class(void *obj, void *target_vmt) {
    if (!obj || !target_vmt) return 0;
    void *vmt = *(void **)obj;
    return fpc_pir_inherits_from(vmt, target_vmt);
}

void *fpc_pir_as_class(void *obj, void *target_vmt) {
    if (!obj) return NULL;
    if (!fpc_pir_is_class(obj, target_vmt)) {
        fprintf(stderr, "Runtime error 219: Invalid typecast\n");
        exit(219);
    }
    return obj;
}

const char *fpc_pir_class_name_cstr(void *vmt) {
    if (!vmt) return "";
    const char *nm = (const char *)(((void **)vmt)[3]);
    return nm ? nm : "";
}

char *fpc_pir_class_name_ansi(void *vmt) {
    return fpc_pir_ansi_from_cstr(fpc_pir_class_name_cstr(vmt));
}

/* ========================================================================= */
/* Exceptions: Both PIR Native Unwind (Stage 2) & setjmp Bridge (Stage 1)    */
/* ========================================================================= */

void FPC_ABSTRACTERROR(void) {
    fprintf(stderr, "Runtime error 211: Abstract method called\n");
    exit(211);
}

void fpc_pir_raise(void *exc_obj) {
    __pir_unwind_resume(exc_obj);
}

#if defined(__powerpc64__)
#define EXC_OFS_OBJ   656
#define EXC_OFS_PREV  664
#else
#define EXC_OFS_OBJ   384
#define EXC_OFS_PREV  392
#endif

#if defined(_WIN32)
#define FPC_LONGJMP(jb, val) longjmp((jb), (val))
#else
#define FPC_LONGJMP(jb, val) _longjmp((jb), (val))
#endif

static __thread void *g_exc_top = NULL;
static __thread void *g_cur_exc = NULL;

void _PushExcFrame(void *frame) {
    *(void **)((char *)frame + EXC_OFS_OBJ) = NULL;
    *(void **)((char *)frame + EXC_OFS_PREV) = g_exc_top;
    g_exc_top = frame;
}

void _PopExcFrame(void) {
    if (g_exc_top != NULL) {
        g_exc_top = *(void **)((char *)g_exc_top + EXC_OFS_PREV);
    }
}

void _Raise(void *obj) {
    g_cur_exc = obj;
    if (g_exc_top == NULL) {
        fprintf(stderr, "Unhandled Pascal exception (%p)\n", obj);
        exit(217);
    }
    void *frame = g_exc_top;
    g_exc_top = *(void **)((char *)frame + EXC_OFS_PREV);
    *(void **)((char *)frame + EXC_OFS_OBJ) = obj;
    FPC_LONGJMP(*(jmp_buf *)frame, 1);
}

void _Reraise(void *obj) {
    if (!obj) obj = g_cur_exc;
    _Raise(obj);
}

int32_t _IsInstance(void *obj, void *vmt) {
    return fpc_pir_is_class(obj, vmt);
}

void *_CurrentException(void) {
    return g_cur_exc;
}

/* Stage-1 blaise_s0 bridge helpers for 256-bit sets, dynarrs, and interfaces */
int32_t _SetIn(const void *s, int32_t o, int32_t n) {
    if (!s || o < 0 || o >= n * 8) return 0;
    const uint8_t *p = (const uint8_t *)s;
    return (p[o >> 3] & (uint8_t)(1u << (o & 7))) ? 1 : 0;
}

void _SetInclude(void *s, int32_t o, int32_t n) {
    if (!s || o < 0 || o >= n * 8) return;
    uint8_t *p = (uint8_t *)s;
    p[o >> 3] |= (uint8_t)(1u << (o & 7));
}

void _SetIncludeRange(void *s, int32_t lo, int32_t hi, int32_t n) {
    if (!s || n <= 0) return;
    if (lo < 0) lo = 0;
    if (hi >= n * 8) hi = n * 8 - 1;
    uint8_t *p = (uint8_t *)s;
    for (int32_t o = lo; o <= hi; o++) p[o >> 3] |= (uint8_t)(1u << (o & 7));
}

void _SetExclude(void *s, int32_t o, int32_t n) {
    if (!s || o < 0 || o >= n * 8) return;
    uint8_t *p = (uint8_t *)s;
    p[o >> 3] &= (uint8_t)~(1u << (o & 7));
}

int32_t _SetEqual(const void *a, const void *b, int32_t n) {
    if (n <= 0) return 1;
    return memcmp(a, b, (size_t)n) == 0 ? 1 : 0;
}

void _SetUnion(void *d, const void *a, const void *b, int32_t n) {
    uint8_t *pd = (uint8_t *)d;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < n; i++) pd[i] = (uint8_t)(pa[i] | pb[i]);
}

void _SetInter(void *d, const void *a, const void *b, int32_t n) {
    uint8_t *pd = (uint8_t *)d;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < n; i++) pd[i] = (uint8_t)(pa[i] & pb[i]);
}

void _SetDiff(void *d, const void *a, const void *b, int32_t n) {
    uint8_t *pd = (uint8_t *)d;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < n; i++) pd[i] = (uint8_t)(pa[i] & (uint8_t)~pb[i]);
}

void _SetSymDiff(void *d, const void *a, const void *b, int32_t n) {
    uint8_t *pd = (uint8_t *)d;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < n; i++) pd[i] = (uint8_t)(pa[i] ^ pb[i]);
}

int32_t _SetSubset(const void *a, const void *b, int32_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < n; i++) {
        if ((pa[i] & (uint8_t)~pb[i]) != 0) return 0;
    }
    return 1;
}

void *_DynArraySetLength(void *p, int64_t n, int32_t sz) {
    fpc_pir_dynarr_setlength(&p, n, (int64_t)sz);
    return p;
}

void *_GetItab(void *obj, void *intf_ti) {
    if (!obj || !intf_ti) return NULL;
    void *vmt = *(void **)obj;
    while (vmt) {
        void **impl = (void **)(((void **)vmt)[4]); /* slot 4 (+32) = impllist */
        if (impl) {
            while (impl[0] != NULL) {
                if (impl[0] == intf_ti) return impl[1];
                impl += 2;
            }
        }
        vmt = ((void **)vmt)[2]; /* parent_vmt */
    }
    return NULL;
}

int32_t _ImplementsInterface(void *obj, void *intf_ti) {
    return _GetItab(obj, intf_ti) != NULL ? 1 : 0;
}

/* POSIX Directory Scanning for SysUtils.FindFirst / FindNext / FindClose */
typedef struct {
    DIR *dir;
    char dir_path[1024];
    char pattern[256];
} FpcFindState;

static int fpc_glob_match(const char *pat, const char *str) {
    while (*pat && *str) {
        if (*pat == '*') {
            pat++;
            if (!*pat) return 1;
            while (*str) {
                if (fpc_glob_match(pat, str)) return 1;
                str++;
            }
            return 0;
        } else if (*pat == '?' || *pat == *str) {
            pat++; str++;
        } else {
            return 0;
        }
    }
    while (*pat == '*') pat++;
    return (*pat == '\0' && *str == '\0') ? 1 : 0;
}

int32_t fpc_pir_find_next(void *handle, char **out_name, int32_t *out_attr, int64_t *out_size, int64_t *out_time) {
    FpcFindState *st = (FpcFindState *)handle;
    if (!st || !st->dir) return -1;
    for (;;) {
        struct dirent *de = readdir(st->dir);
        if (!de) return -1;
        if (!fpc_glob_match(st->pattern, de->d_name)) continue;
        char full[1400];
        snprintf(full, sizeof(full), "%s/%s", st->dir_path, de->d_name);
        struct stat sb;
        int32_t attr = 0x20; /* faArchive */
        int64_t sz = 0, tm = 0;
        if (stat(full, &sb) == 0) {
            if (S_ISDIR(sb.st_mode)) attr = 0x10; /* faDirectory */
            sz = (int64_t)sb.st_size;
            tm = (int64_t)sb.st_mtime;
        }
        if (out_name) *out_name = fpc_pir_ansi_from_cstr(de->d_name);
        if (out_attr) *out_attr = attr;
        if (out_size) *out_size = sz;
        if (out_time) *out_time = tm;
        return 0;
    }
}

int32_t fpc_pir_find_first(const char *path, int32_t attr_mask, void **out_handle,
                           char **out_name, int32_t *out_attr, int64_t *out_size, int64_t *out_time) {
    (void)attr_mask;
    if (!path || !out_handle) return -1;
    *out_handle = NULL;
    FpcFindState *st = (FpcFindState *)calloc(1, sizeof(FpcFindState));
    if (!st) return -1;
    const char *slash = strrchr(path, '/');
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        if (dlen == 0) { strcpy(st->dir_path, "/"); }
        else {
            if (dlen >= sizeof(st->dir_path)) dlen = sizeof(st->dir_path) - 1;
            memcpy(st->dir_path, path, dlen);
            st->dir_path[dlen] = '\0';
        }
        snprintf(st->pattern, sizeof(st->pattern), "%s", slash + 1);
    } else {
        strcpy(st->dir_path, ".");
        snprintf(st->pattern, sizeof(st->pattern), "%s", path);
    }
    if (st->pattern[0] == '\0') strcpy(st->pattern, "*");
    st->dir = opendir(st->dir_path);
    if (!st->dir) {
        free(st);
        return -1;
    }
    if (fpc_pir_find_next(st, out_name, out_attr, out_size, out_time) != 0) {
        closedir(st->dir);
        free(st);
        return -1;
    }
    *out_handle = st;
    return 0;
}

void fpc_pir_find_close(void *handle) {
    FpcFindState *st = (FpcFindState *)handle;
    if (!st) return;
    if (st->dir) closedir(st->dir);
    free(st);
}

/* ========================================================================= */
/* Console & Pascal File / Text I/O                                          */
/* ========================================================================= */

static FILE *resolve_out_fp(FpcFileRec *f) {
    if (!f || !f->fp) return stdout;
    return f->fp;
}

static FILE *resolve_in_fp(FpcFileRec *f) {
    if (!f || !f->fp) return stdin;
    return f->fp;
}

void fpc_pir_write_int(FpcFileRec *f, int64_t v, int32_t width) {
    FILE *fp = resolve_out_fp(f);
    if (width > 0) fprintf(fp, "%*" PRId64, (int)width, v);
    else fprintf(fp, "%" PRId64, v);
}

void fpc_pir_write_uint(FpcFileRec *f, uint64_t v, int32_t width) {
    FILE *fp = resolve_out_fp(f);
    if (width > 0) fprintf(fp, "%*" PRIu64, (int)width, v);
    else fprintf(fp, "%" PRIu64, v);
}

void fpc_pir_write_float(FpcFileRec *f, double v, int32_t width, int32_t prec) {
    FILE *fp = resolve_out_fp(f);
    if (prec >= 0) fprintf(fp, "%*.*f", width > 0 ? (int)width : 0, (int)prec, v);
    else if (width > 0) fprintf(fp, "%*g", (int)width, v);
    else fprintf(fp, "%.15g", v);
}

void fpc_pir_write_bool(FpcFileRec *f, int32_t b, int32_t width) {
    FILE *fp = resolve_out_fp(f);
    const char *s = b ? "TRUE" : "FALSE";
    if (width > 0) fprintf(fp, "%*s", (int)width, s);
    else fputs(s, fp);
}

void fpc_pir_write_char(FpcFileRec *f, uint8_t ch, int32_t width) {
    FILE *fp = resolve_out_fp(f);
    for (int32_t i = 1; i < width; i++) fputc(' ', fp);
    fputc((int)ch, fp);
}

void fpc_pir_write_sstr(FpcFileRec *f, const uint8_t *s, int32_t width) {
    FILE *fp = resolve_out_fp(f);
    int64_t len = s ? (int64_t)s[0] : 0;
    for (int64_t i = len; i < (int64_t)width; i++) fputc(' ', fp);
    if (len > 0) fwrite(s + 1, 1, (size_t)len, fp);
}

void fpc_pir_write_ansi(FpcFileRec *f, const char *s, int32_t width) {
    FILE *fp = resolve_out_fp(f);
    int64_t len = fpc_pir_ansi_len(s);
    for (int64_t i = len; i < (int64_t)width; i++) fputc(' ', fp);
    if (len > 0) fwrite(s, 1, (size_t)len, fp);
}

void fpc_pir_write_cstr(FpcFileRec *f, const char *s, int32_t width) {
    FILE *fp = resolve_out_fp(f);
    if (!s) s = "";
    int64_t len = (int64_t)strlen(s);
    for (int64_t i = len; i < (int64_t)width; i++) fputc(' ', fp);
    if (len > 0) fwrite(s, 1, (size_t)len, fp);
}

void fpc_pir_write_nl(FpcFileRec *f) {
    FILE *fp = resolve_out_fp(f);
    fputc('\n', fp);
    fflush(fp);
}

void fpc_pir_flush(FpcFileRec *f) {
    fflush(resolve_out_fp(f));
}

void fpc_pir_file_assign(FpcFileRec *f, const char *path) {
    if (!f) return;
    memset(f, 0, sizeof(*f));
    if (path && path[0] != '\0') {
        size_t n = strlen(path);
        f->path = (char *)malloc(n + 1);
        if (f->path) memcpy(f->path, path, n + 1);
    }
}

void fpc_pir_file_reset(FpcFileRec *f, int32_t recsize, int32_t is_text) {
    if (!f) { g_inoutres = 103; return; }
    if (f->fp && f->fp != stdin && f->fp != stdout && f->fp != stderr) {
        fclose(f->fp);
        f->fp = NULL;
    }
    f->is_text = is_text;
    f->recsize = recsize > 0 ? recsize : 1;
    if (!f->path || f->path[0] == '\0') {
        f->fp = stdin;
        f->mode = 1;
        g_inoutres = 0;
        return;
    }
    f->fp = fopen(f->path, "rb");
    if (!f->fp) {
        g_inoutres = 2;
        f->mode = 0;
    } else {
        f->mode = 1;
        g_inoutres = 0;
    }
}

void fpc_pir_file_rewrite(FpcFileRec *f, int32_t recsize, int32_t is_text) {
    if (!f) { g_inoutres = 103; return; }
    if (f->fp && f->fp != stdin && f->fp != stdout && f->fp != stderr) {
        fclose(f->fp);
        f->fp = NULL;
    }
    f->is_text = is_text;
    f->recsize = recsize > 0 ? recsize : 1;
    if (!f->path || f->path[0] == '\0') {
        f->fp = stdout;
        f->mode = 2;
        g_inoutres = 0;
        return;
    }
    f->fp = fopen(f->path, "wb+");
    if (!f->fp) {
        g_inoutres = 5;
        f->mode = 0;
    } else {
        f->mode = 2;
        g_inoutres = 0;
    }
}

void fpc_pir_file_append(FpcFileRec *f) {
    if (!f) { g_inoutres = 103; return; }
    f->is_text = 1;
    f->recsize = 1;
    if (!f->path || f->path[0] == '\0') {
        f->fp = stdout;
        f->mode = 2;
        g_inoutres = 0;
        return;
    }
    f->fp = fopen(f->path, "ab");
    if (!f->fp) {
        g_inoutres = 5;
        f->mode = 0;
    } else {
        f->mode = 2;
        g_inoutres = 0;
    }
}

void fpc_pir_file_close(FpcFileRec *f) {
    if (!f) return;
    if (f->fp && f->fp != stdin && f->fp != stdout && f->fp != stderr) {
        fclose(f->fp);
    }
    f->fp = NULL;
    f->mode = 0;
    g_inoutres = 0;
}

int32_t fpc_pir_file_eof(FpcFileRec *f) {
    FILE *fp = resolve_in_fp(f);
    int c = fgetc(fp);
    if (c == EOF) return 1;
    ungetc(c, fp);
    return 0;
}

int32_t fpc_pir_file_eoln(FpcFileRec *f) {
    FILE *fp = resolve_in_fp(f);
    int c = fgetc(fp);
    if (c == EOF) return 1;
    ungetc(c, fp);
    return (c == '\n' || c == '\r') ? 1 : 0;
}

int64_t fpc_pir_file_size(FpcFileRec *f) {
    if (!f || !f->fp) { g_inoutres = 103; return 0; }
    long cur = ftell(f->fp);
    fseek(f->fp, 0, SEEK_END);
    long end = ftell(f->fp);
    fseek(f->fp, cur, SEEK_SET);
    int64_t rsz = f->recsize > 0 ? f->recsize : 1;
    return (int64_t)end / rsz;
}

int64_t fpc_pir_file_pos(FpcFileRec *f) {
    if (!f || !f->fp) { g_inoutres = 103; return 0; }
    long cur = ftell(f->fp);
    int64_t rsz = f->recsize > 0 ? f->recsize : 1;
    return (int64_t)cur / rsz;
}

void fpc_pir_file_seek(FpcFileRec *f, int64_t pos) {
    if (!f || !f->fp) { g_inoutres = 103; return; }
    int64_t rsz = f->recsize > 0 ? f->recsize : 1;
    if (fseek(f->fp, (long)(pos * rsz), SEEK_SET) != 0) g_inoutres = 100;
    else g_inoutres = 0;
}

int64_t fpc_pir_file_blockread(FpcFileRec *f, void *buf, int64_t count) {
    if (!f || !f->fp || !buf || count <= 0) return 0;
    size_t rsz = (size_t)(f->recsize > 0 ? f->recsize : 1);
    size_t got = fread(buf, rsz, (size_t)count, f->fp);
    g_inoutres = 0;
    return (int64_t)got;
}

int64_t fpc_pir_file_blockwrite(FpcFileRec *f, const void *buf, int64_t count) {
    if (!f || !f->fp || !buf || count <= 0) return 0;
    size_t rsz = (size_t)(f->recsize > 0 ? f->recsize : 1);
    size_t wrote = fwrite(buf, rsz, (size_t)count, f->fp);
    g_inoutres = (wrote == (size_t)count) ? 0 : 101;
    return (int64_t)wrote;
}

char *fpc_pir_readln_ansi(FpcFileRec *f) {
    FILE *fp = resolve_in_fp(f);
    size_t cap = 256, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) exit(203);
    int c;
    while ((c = fgetc(fp)) != EOF) {
        if (c == '\n') break;
        if (c == '\r') {
            int next = fgetc(fp);
            if (next != '\n' && next != EOF) ungetc(next, fp);
            break;
        }
        if (len + 1 >= cap) {
            cap *= 2;
            buf = (char *)realloc(buf, cap);
            if (!buf) exit(203);
        }
        buf[len++] = (char)c;
    }
    char *res = fpc_pir_ansi_new(buf, (int64_t)len);
    free(buf);
    return res;
}

void fpc_pir_file_erase(FpcFileRec *f) {
    if (!f || !f->path) { g_inoutres = 2; return; }
    g_inoutres = (unlink(f->path) == 0) ? 0 : 2;
}

void fpc_pir_file_rename(FpcFileRec *f, const char *newname) {
    if (!f || !f->path || !newname) { g_inoutres = 2; return; }
    g_inoutres = (rename(f->path, newname) == 0) ? 0 : 2;
}

/* ========================================================================= */
/* OS, Filesystem, Process & Time Helpers                                    */
/* ========================================================================= */

char *fpc_pir_getenv(const char *name) {
    if (!name) return NULL;
    const char *v = getenv(name);
    if (!v) return NULL;
    return fpc_pir_ansi_from_cstr(v);
}

const char *fpc_pir_getenv_cstr(const char *name) {
    if (!name) return NULL;
    return getenv(name);
}

int32_t fpc_pir_file_exists(const char *path) {
    if (!path || path[0] == '\0') return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISREG(st.st_mode) ? 1 : 0;
}

int32_t fpc_pir_dir_exists(const char *path) {
    if (!path || path[0] == '\0') return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 1 : 0;
}

int64_t fpc_pir_file_age(const char *path) {
    if (!path || path[0] == '\0') return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (int64_t)st.st_mtime;
}

char *fpc_pir_get_current_dir(void) {
    char buf[4096];
    if (!getcwd(buf, sizeof(buf))) return fpc_pir_ansi_from_cstr(".");
    return fpc_pir_ansi_from_cstr(buf);
}

int32_t fpc_pir_set_current_dir(const char *path) {
    if (!path) return 0;
    return chdir(path) == 0 ? 1 : 0;
}

char *fpc_pir_expand_filename(const char *path) {
    if (!path || path[0] == '\0') return fpc_pir_get_current_dir();
    char resolved[4096];
    if (realpath(path, resolved) != NULL) {
        return fpc_pir_ansi_from_cstr(resolved);
    }
    if (path[0] == '/') return fpc_pir_ansi_from_cstr(path);
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return fpc_pir_ansi_from_cstr(path);
    char full[4096];
    snprintf(full, sizeof(full), "%s/%s", cwd, path);
    return fpc_pir_ansi_from_cstr(full);
}

int32_t fpc_pir_delete_file(const char *path) {
    if (!path) return 0;
    return unlink(path) == 0 ? 1 : 0;
}

int32_t fpc_pir_rename_file(const char *oldn, const char *newn) {
    if (!oldn || !newn) return 0;
    return rename(oldn, newn) == 0 ? 1 : 0;
}

int32_t fpc_pir_mkdir(const char *path) {
    if (!path) return 0;
    return mkdir(path, 0755) == 0 ? 1 : 0;
}

int32_t fpc_pir_chmod(const char *path, int32_t mode) {
    if (!path) return -1;
    return chmod(path, (mode_t)mode);
}

int32_t fpc_pir_system(const char *cmd) {
    if (!cmd) return -1;
    int st = system(cmd);
    if (st < 0) return -1;
    if (WIFEXITED(st)) return (int32_t)WEXITSTATUS(st);
    return 127;
}

int32_t fpc_pir_getpid(void) {
    return (int32_t)getpid();
}

void fpc_pir_get_local_time(uint16_t *year, uint16_t *month, uint16_t *day,
                            uint16_t *hour, uint16_t *minute, uint16_t *second,
                            uint16_t *msec) {
    time_t now = time(NULL);
    struct tm tm_val;
    localtime_r(&now, &tm_val);
    if (year)   *year   = (uint16_t)(tm_val.tm_year + 1900);
    if (month)  *month  = (uint16_t)(tm_val.tm_mon + 1);
    if (day)    *day    = (uint16_t)tm_val.tm_mday;
    if (hour)   *hour   = (uint16_t)tm_val.tm_hour;
    if (minute) *minute = (uint16_t)tm_val.tm_min;
    if (second) *second = (uint16_t)tm_val.tm_sec;
    if (msec)   *msec   = 0;
}

/* Subprocess execution capturing stdout/stderr */
int32_t fpc_pir_run_process(const char *exe, const char *const *argv, int32_t argc, char **out_ansi) {
    if (out_ansi) *out_ansi = NULL;
    if (!exe) return -1;
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        char **av = (char **)malloc(((size_t)argc + 2) * sizeof(char *));
        if (!av) _exit(127);
        av[0] = (char *)exe;
        for (int32_t i = 0; i < argc; i++) av[i + 1] = (char *)(argv[i] ? argv[i] : "");
        av[argc + 1] = NULL;
        execvp(exe, av);
        _exit(127);
    }
    close(pipefd[1]);
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (buf) {
        for (;;) {
            if (len + 1024 > cap) {
                cap *= 2;
                char *nb = (char *)realloc(buf, cap);
                if (!nb) break;
                buf = nb;
            }
            ssize_t r = read(pipefd[0], buf + len, cap - len - 1);
            if (r <= 0) break;
            len += (size_t)r;
        }
        buf[len] = '\0';
    }
    close(pipefd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (out_ansi && buf) {
        *out_ansi = fpc_pir_ansi_new(buf, (int64_t)len);
    }
    free(buf);
    if (WIFEXITED(status)) return (int32_t)WEXITSTATUS(status);
    return -1;
}

/* ========================================================================= */
/* Math Helpers                                                              */
/* ========================================================================= */

double fpc_pir_sqrt(double x)  { return sqrt(x); }
double fpc_pir_sin(double x)   { return sin(x); }
double fpc_pir_cos(double x)   { return cos(x); }
double fpc_pir_arctan(double x){ return atan(x); }
double fpc_pir_ln(double x)    { return log(x); }
double fpc_pir_exp(double x)   { return exp(x); }
double fpc_pir_pow(double a, double b) { return pow(a, b); }
double fpc_pir_frac(double x)  { return x - trunc(x); }
double fpc_pir_int(double x)   { return trunc(x); }
int64_t fpc_pir_trunc(double x){ return (int64_t)trunc(x); }
int64_t fpc_pir_round(double x){ return (int64_t)llround(x); }

/* ========================================================================= */
/* SysUtils.Format Helper                                                    */
/* ========================================================================= */

typedef struct {
    int64_t tag;   /* 0=i64, 1=ansi, 2=f64, 3=char */
    union {
        int64_t i;
        const char *s;
        double f;
    } val;
} FpcFmtArg;

static void fmt_append(char **buf, size_t *len, size_t *cap, const char *src, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap * 2 + n + 64;
        char *nb = (char *)realloc(*buf, ncap);
        if (!nb) return;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    (*buf)[*len] = '\0';
}

char *fpc_pir_format(const char *fmt, const void *args_ptr, int32_t nargs) {
    if (!fmt) return fpc_pir_ansi_new("", 0);
    const FpcFmtArg *args = (const FpcFmtArg *)args_ptr;
    size_t cap = strlen(fmt) + 64, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) exit(203);
    out[0] = '\0';
    int32_t ai = 0;
    const char *p = fmt;
    while (*p) {
        if (*p != '%') {
            fmt_append(&out, &len, &cap, p, 1);
            p++;
            continue;
        }
        p++;
        if (*p == '%') {
            fmt_append(&out, &len, &cap, "%", 1);
            p++;
            continue;
        }
        int left_align = 0;
        if (*p == '-') { left_align = 1; p++; }
        int width = 0;
        int prec = -1;
        int zero_pad = 0;
        if (*p == '0') zero_pad = 1;
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '0') zero_pad = 1;
            while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; }
        }
        char spec = *p;
        if (spec) p++;
        char tmp[128];
        tmp[0] = '\0';
        const char *str = tmp;
        size_t slen = 0;
        int32_t idx = ai++;
        if (idx >= nargs || !args) {
            str = "";
            slen = 0;
        } else if (spec == 'd' || spec == 'D' || spec == 'u' || spec == 'U') {
            int64_t v = (args[idx].tag == 0) ? args[idx].val.i : 0;
            int min_digits = (prec > 0) ? prec : (zero_pad ? width : 0);
            int n;
            if (spec == 'u' || spec == 'U') {
                if (min_digits > 0) n = snprintf(tmp, sizeof(tmp), "%0*" PRIu64, min_digits, (uint64_t)v);
                else n = snprintf(tmp, sizeof(tmp), "%" PRIu64, (uint64_t)v);
            } else {
                if (min_digits > 0) n = snprintf(tmp, sizeof(tmp), "%0*" PRId64, min_digits, v);
                else n = snprintf(tmp, sizeof(tmp), "%" PRId64, v);
            }
            slen = (n > 0) ? (size_t)n : 0;
        } else if (spec == 'x' || spec == 'X') {
            uint64_t v = (args[idx].tag == 0) ? (uint64_t)args[idx].val.i : 0;
            int min_digits = (prec > 0) ? prec : (zero_pad ? width : 0);
            int n;
            if (min_digits > 0) n = snprintf(tmp, sizeof(tmp), (spec == 'X') ? "%0*" PRIX64 : "%0*" PRIx64, min_digits, v);
            else n = snprintf(tmp, sizeof(tmp), (spec == 'X') ? "%" PRIX64 : "%" PRIx64, v);
            slen = (n > 0) ? (size_t)n : 0;
        } else if (spec == 's' || spec == 'S') {
            str = (args[idx].tag == 1 && args[idx].val.s) ? args[idx].val.s : "";
            slen = strlen(str);
            if (prec >= 0 && (size_t)prec < slen) slen = (size_t)prec;
        } else if (spec == 'f' || spec == 'F' || spec == 'g' || spec == 'G' || spec == 'e' || spec == 'E') {
            double v = (args[idx].tag == 2) ? args[idx].val.f : (double)args[idx].val.i;
            int n;
            if (prec >= 0) n = snprintf(tmp, sizeof(tmp), "%.*f", prec, v);
            else n = snprintf(tmp, sizeof(tmp), "%.15g", v);
            slen = (n > 0) ? (size_t)n : 0;
        } else if (spec == 'c' || spec == 'C') {
            tmp[0] = (char)(args[idx].val.i & 0xFF);
            tmp[1] = '\0';
            slen = 1;
        }
        int pad = (width > (int)slen) ? (width - (int)slen) : 0;
        if (!left_align) {
            char pc = zero_pad ? '0' : ' ';
            for (int k = 0; k < pad; k++) fmt_append(&out, &len, &cap, &pc, 1);
        }
        fmt_append(&out, &len, &cap, str, slen);
        if (left_align) {
            char pc = ' ';
            for (int k = 0; k < pad; k++) fmt_append(&out, &len, &cap, &pc, 1);
        }
    }
    char *res = fpc_pir_ansi_new(out, (int64_t)len);
    free(out);
    return res;
}


/* ========================================================================= */
/* Bit Intrinsics (BSF / BSR / PopCnt / BSwap)                               */
/* ========================================================================= */

int64_t fpc_pir_bsf64(uint64_t v) {
    if (v == 0) return 255;
    int64_t n = 0;
    while ((v & 1u) == 0) { v >>= 1; n++; }
    return n;
}

int64_t fpc_pir_bsr64(uint64_t v) {
    if (v == 0) return 255;
    int64_t n = 63;
    while ((v & (UINT64_C(1) << 63)) == 0) { v <<= 1; n--; }
    return n;
}

int64_t fpc_pir_popcnt64(uint64_t v) {
    int64_t c = 0;
    while (v) { v &= (v - 1); c++; }
    return c;
}

int64_t fpc_pir_bswap(uint64_t v, int32_t nbytes) {
    if (nbytes == 2) {
        return (int64_t)(((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu));
    }
    if (nbytes == 4) {
        uint32_t x = (uint32_t)v;
        x = ((x & 0x000000FFu) << 24) | ((x & 0x0000FF00u) << 8) |
            ((x & 0x00FF0000u) >> 8)  | ((x & 0xFF000000u) >> 24);
        return (int64_t)x;
    }
    uint64_t r = 0;
    for (int i = 0; i < 8; i++) {
        r = (r << 8) | (v & 0xFFu);
        v >>= 8;
    }
    return (int64_t)r;
}

/* ========================================================================= */
/* FPC 3.2.4 Compilerproc Runtime Entrypoints (fpc_rt_*)                     */
/* ========================================================================= */

static FpcFileRec g_stdin_file  = { NULL, 1, 1, 1, 0, NULL };
static FpcFileRec g_stdout_file = { NULL, 2, 1, 1, 0, NULL };

void fpc_rt_zeromem(void *p, uint64_t len) {
    if (p && len > 0) memset(p, 0, (size_t)len);
}

void fpc_rt_sstr_setlength(uint8_t *s, int64_t len) {
    if (!s) return;
    if (len < 0) len = 0;
    if (len > 255) len = 255;
    s[0] = (uint8_t)len;
}

void fpc_rt_sstr_assign(int32_t len, const uint8_t *sstr, uint8_t *dstr) {
    fpc_pir_sstr_assign(dstr, (int64_t)len, sstr);
}

void fpc_rt_sstr_to_sstr(uint8_t *res, const uint8_t *sstr) {
    fpc_pir_sstr_assign(res, 255, sstr);
}

void fpc_rt_sstr_concat(uint8_t *dests, const uint8_t *s1, const uint8_t *s2) {
    fpc_pir_sstr_concat(dests, 255, s1, s2);
}

void fpc_rt_sstr_concat_multi(uint8_t *dests, const uint8_t *const *sarr, int64_t high_idx) {
    if (!dests) return;
    uint8_t tmp[256];
    int64_t pos = 0;
    for (int64_t i = 0; i <= high_idx && sarr; i++) {
        const uint8_t *p = sarr[i];
        if (!p) continue;
        int64_t n = (int64_t)p[0];
        if (pos + n > 255) n = 255 - pos;
        if (n > 0) {
            memcpy(tmp + 1 + pos, p + 1, (size_t)n);
            pos += n;
        }
    }
    tmp[0] = (uint8_t)pos;
    memcpy(dests, tmp, (size_t)(pos + 1));
}

void fpc_rt_sstr_append(uint8_t *s1, const uint8_t *s2) {
    if (!s1 || !s2) return;
    int64_t l1 = (int64_t)s1[0];
    int64_t l2 = (int64_t)s2[0];
    if (l1 + l2 > 255) l2 = 255 - l1;
    if (l2 > 0) {
        memcpy(s1 + 1 + l1, s2 + 1, (size_t)l2);
        s1[0] = (uint8_t)(l1 + l2);
    }
}

void fpc_rt_pchar_to_sstr(uint8_t *res, const char *p) {
    fpc_pir_sstr_from_cstr(res, 255, p);
}

int64_t fpc_rt_pchar_len(const char *p) {
    return p ? (int64_t)strlen(p) : 0;
}

int64_t fpc_rt_pwidechar_len(const uint16_t *p) {
    if (!p) return 0;
    int64_t n = 0;
    while (p[n] != 0) n++;
    return n;
}

void fpc_rt_chararr_to_sstr(uint8_t *res, const char *arr, int64_t high_idx, uint8_t zerobased) {
    if (!res) return;
    int64_t n = high_idx + 1;
    if (n < 0) n = 0;
    if (zerobased && arr) {
        int64_t zn = 0;
        while (zn < n && arr[zn] != '\0') zn++;
        n = zn;
    }
    if (n > 255) n = 255;
    res[0] = (uint8_t)n;
    if (n > 0 && arr) memcpy(res + 1, arr, (size_t)n);
}

void fpc_rt_sstr_to_chararr(char *res, int64_t high_idx, const uint8_t *src) {
    if (!res || high_idx < 0) return;
    int64_t cap = high_idx + 1;
    int64_t len = src ? (int64_t)src[0] : 0;
    if (len > cap) len = cap;
    if (len > 0) memcpy(res, src + 1, (size_t)len);
    if (len < cap) memset(res + len, ' ', (size_t)(cap - len));
}

void fpc_rt_sstr_copy(uint8_t *ret, const uint8_t *s, int64_t idx, int64_t cnt) {
    fpc_pir_sstr_copy(ret, 255, s, idx, cnt);
}

void fpc_rt_char_copy(uint8_t *ret, uint8_t c, int64_t idx, int64_t cnt) {
    if (!ret) return;
    if (idx <= 1 && cnt >= 1) { ret[0] = 1; ret[1] = c; }
    else { ret[0] = 0; }
}

void fpc_rt_sstr_insert(const uint8_t *src, uint8_t *s, int64_t idx) {
    fpc_pir_sstr_insert(src, s, 255, idx);
}

void fpc_rt_sstr_insert_char(uint8_t c, uint8_t *s, int64_t idx) {
    uint8_t tmp[2];
    tmp[0] = 1; tmp[1] = c;
    fpc_pir_sstr_insert(tmp, s, 255, idx);
}

/* Dynamic array compilerprocs */
static int64_t fpc_rt_dynarr_elesize(const void *pti) {
    int64_t esz = 8;
    if (pti) {
        const uint8_t *t = (const uint8_t *)pti;
        uint8_t nlen = t[1];
        size_t ofs = ((size_t)2 + (size_t)nlen + 7u) & ~(size_t)7u;
        int64_t v = 0;
        memcpy(&v, t + ofs, sizeof(int64_t));
        if (v > 0 && v < (1 << 20)) esz = v;
    }
    return esz;
}

void *fpc_rt_dynarr_copy(const void *psrc, void *ti, int64_t lowidx, int64_t count) {
    return fpc_pir_dynarr_copy(psrc, lowidx, count, fpc_rt_dynarr_elesize(ti));
}

void fpc_rt_dynarr_clear(void **p, void *ti) {
    (void)ti;
    if (p) *p = NULL;
}

void fpc_rt_dynarr_decr(void **p, void *ti) {
    (void)ti;
    if (!p || !*p) return;
    *p = NULL;
}

void fpc_rt_dynarr_incr(void *p) {
    if (!p) return;
    FpcDynArrHdr *h = ((FpcDynArrHdr *)p) - 1;
    if (h->refcnt >= 0) h->refcnt++;
}

void fpc_rt_dynarr_setlength(void **p, void *pti, int64_t dimcount, const int64_t *dims) {
    if (!p || dimcount <= 0 || !dims) return;
    fpc_pir_dynarr_setlength(p, dims[0], fpc_rt_dynarr_elesize(pti));
}

void fpc_rt_dynarr_assign(void **dest, void *src, void *ti) {
    (void)ti;
    if (!dest) return;
    if (src) fpc_rt_dynarr_incr(src);
    *dest = src;
}

void fpc_rt_dynarr_delete(void **p, int64_t source, int64_t count, void *pti) {
    (void)p; (void)source; (void)count; (void)pti;
}

void fpc_rt_dynarr_insert(void **p, int64_t source, void *data, int64_t count, void *pti) {
    (void)p; (void)source; (void)data; (void)count; (void)pti;
}

void fpc_rt_dynarr_concat(void **dest, void *pti, const void *src1, const void *src2) {
    if (!dest) return;
    int64_t esz = fpc_rt_dynarr_elesize(pti);
    int64_t l1 = fpc_pir_dynarr_len(src1);
    int64_t l2 = fpc_pir_dynarr_len(src2);
    void *res = NULL;
    fpc_pir_dynarr_setlength(&res, l1 + l2, esz);
    if (res && l1 > 0 && src1) memcpy(res, src1, (size_t)(l1 * esz));
    if (res && l2 > 0 && src2) memcpy((uint8_t *)res + l1 * esz, src2, (size_t)(l2 * esz));
    *dest = res;
}

void fpc_rt_dynarr_concat_multi(void **dest, void *pti, const void *const *sarr, int64_t high_idx) {
    if (!dest) return;
    int64_t esz = fpc_rt_dynarr_elesize(pti);
    int64_t tot = 0;
    for (int64_t i = 0; i <= high_idx && sarr; i++) tot += fpc_pir_dynarr_len(sarr[i]);
    void *res = NULL;
    fpc_pir_dynarr_setlength(&res, tot, esz);
    int64_t off = 0;
    for (int64_t i = 0; i <= high_idx && sarr && res; i++) {
        int64_t l = fpc_pir_dynarr_len(sarr[i]);
        if (l > 0) {
            memcpy((uint8_t *)res + off * esz, sarr[i], (size_t)(l * esz));
            off += l;
        }
    }
    *dest = res;
}

void fpc_rt_dynarr_rangecheck(void *p, int64_t i) {
    int64_t n = fpc_pir_dynarr_len(p);
    if (i < 0 || i >= n) fpc_pir_runerror(201);
}

/* Str / Val compilerprocs */
void fpc_rt_sstr_sint(int64_t v, int64_t len, uint8_t *s) {
    fpc_pir_str_int_sstr(v, (int32_t)len, s, 255);
}

void fpc_rt_sstr_uint(uint64_t v, int64_t len, uint8_t *s) {
    fpc_pir_str_uint_sstr(v, (int32_t)len, s, 255);
}

void fpc_rt_sstr_float(double d, int64_t len, int64_t fr, int64_t rt, uint8_t *s) {
    (void)rt;
    fpc_pir_str_float_sstr(d, (int32_t)len, (int32_t)fr, s, 255);
}

void fpc_rt_sstr_bool(uint8_t b, int64_t len, uint8_t *s) {
    const char *t = b ? "TRUE" : "FALSE";
    char buf[64];
    if (len > 0) snprintf(buf, sizeof(buf), "%*s", (int)len, t);
    else snprintf(buf, sizeof(buf), "%s", t);
    fpc_pir_sstr_from_cstr(s, 255, buf);
}

void fpc_rt_sstr_enum(int64_t ordinal, int64_t len, void *typinfo, void *ord2str, uint8_t *s) {
    (void)typinfo; (void)ord2str;
    fpc_pir_str_int_sstr(ordinal, (int32_t)len, s, 255);
}

void fpc_rt_sstr_curr(int64_t c, int64_t len, int64_t fr, uint8_t *s) {
    fpc_pir_str_float_sstr((double)c / 10000.0, (int32_t)len, (int32_t)fr, s, 255);
}

void fpc_rt_ansi_sint(int64_t v, int64_t len, char **s, uint16_t cp) {
    (void)cp;
    uint8_t tmp[256];
    fpc_pir_str_int_sstr(v, (int32_t)len, tmp, 255);
    if (s) *s = fpc_pir_sstr_to_ansi(tmp);
}

void fpc_rt_ansi_uint(uint64_t v, int64_t len, char **s, uint16_t cp) {
    (void)cp;
    uint8_t tmp[256];
    fpc_pir_str_uint_sstr(v, (int32_t)len, tmp, 255);
    if (s) *s = fpc_pir_sstr_to_ansi(tmp);
}

void fpc_rt_ansi_float(double d, int64_t len, int64_t fr, int64_t rt, char **s, uint16_t cp) {
    (void)rt; (void)cp;
    uint8_t tmp[256];
    fpc_pir_str_float_sstr(d, (int32_t)len, (int32_t)fr, tmp, 255);
    if (s) *s = fpc_pir_sstr_to_ansi(tmp);
}

void fpc_rt_ansi_bool(uint8_t b, int64_t len, char **s, uint16_t cp) {
    (void)cp;
    uint8_t tmp[256];
    fpc_rt_sstr_bool(b, len, tmp);
    if (s) *s = fpc_pir_sstr_to_ansi(tmp);
}

void fpc_rt_ansi_enum(int64_t ordinal, int64_t len, void *ti, void *o2s, char **s, uint16_t cp) {
    (void)ti; (void)o2s; (void)cp;
    fpc_rt_ansi_sint(ordinal, len, s, cp);
}

void fpc_rt_ansi_curr(int64_t c, int64_t len, int64_t fr, char **s, uint16_t cp) {
    fpc_rt_ansi_float((double)c / 10000.0, len, fr, 0, s, cp);
}

double fpc_rt_val_real_sstr(const uint8_t *s, int64_t *code) {
    char buf[260];
    int64_t n = s ? (int64_t)s[0] : 0;
    if (n > 255) n = 255;
    if (n > 0) memcpy(buf, s + 1, (size_t)n);
    buf[n] = '\0';
    int32_t c32 = 0;
    double r = fpc_pir_val_float(buf, &c32);
    if (code) *code = (int64_t)c32;
    return r;
}

int64_t fpc_rt_val_sint_sstr(int64_t destsize, const uint8_t *s, int64_t *code) {
    (void)destsize;
    char buf[260];
    int64_t n = s ? (int64_t)s[0] : 0;
    if (n > 255) n = 255;
    if (n > 0) memcpy(buf, s + 1, (size_t)n);
    buf[n] = '\0';
    int32_t c32 = 0;
    int64_t r = fpc_pir_val_int(buf, &c32);
    if (code) *code = (int64_t)c32;
    return r;
}

uint64_t fpc_rt_val_uint_sstr(const uint8_t *s, int64_t *code) {
    return (uint64_t)fpc_rt_val_sint_sstr(8, s, code);
}

double fpc_rt_val_real_ansi(const char *s, int64_t *code) {
    int32_t c32 = 0;
    double r = fpc_pir_val_float(s ? s : "", &c32);
    if (code) *code = (int64_t)c32;
    return r;
}

int64_t fpc_rt_val_sint_ansi(int64_t destsize, const char *s, int64_t *code) {
    (void)destsize;
    int32_t c32 = 0;
    int64_t r = fpc_pir_val_int(s ? s : "", &c32);
    if (code) *code = (int64_t)c32;
    return r;
}

uint64_t fpc_rt_val_uint_ansi(const char *s, int64_t *code) {
    return (uint64_t)fpc_rt_val_sint_ansi(8, s, code);
}

int64_t fpc_rt_val_curr_sstr(const uint8_t *s, int64_t *code) {
    return (int64_t)llround(fpc_rt_val_real_sstr(s, code) * 10000.0);
}

int64_t fpc_rt_val_curr_ansi(const char *s, int64_t *code) {
    return (int64_t)llround(fpc_rt_val_real_ansi(s, code) * 10000.0);
}

int32_t fpc_rt_val_enum_sstr(void *s2o, const uint8_t *s, int64_t *code) {
    (void)s2o;
    return (int32_t)fpc_rt_val_sint_sstr(4, s, code);
}

int32_t fpc_rt_val_enum_ansi(void *s2o, const char *s, int64_t *code) {
    (void)s2o;
    return (int32_t)fpc_rt_val_sint_ansi(4, s, code);
}

/* AnsiString & UnicodeString compilerprocs */
void fpc_rt_ansi_decr(void **ps) {
    if (!ps || !*ps) return;
    fpc_pir_ansi_decref((char *)(*ps));
    *ps = NULL;
}

void fpc_rt_ansi_concat(char **dest, const char *s1, const char *s2, uint16_t cp) {
    (void)cp;
    if (!dest) return;
    char *r = fpc_pir_ansi_concat(s1, s2);
    *dest = r;
}

void fpc_rt_ansi_concat_multi(char **dest, const char *const *sarr, int64_t high_idx, uint16_t cp) {
    (void)cp;
    if (!dest) return;
    int64_t tot = 0;
    for (int64_t i = 0; i <= high_idx && sarr; i++) tot += fpc_pir_ansi_len(sarr[i]);
    char *buf = (char *)malloc((size_t)(tot + 1));
    if (!buf) exit(203);
    int64_t off = 0;
    for (int64_t i = 0; i <= high_idx && sarr; i++) {
        int64_t l = fpc_pir_ansi_len(sarr[i]);
        if (l > 0) { memcpy(buf + off, sarr[i], (size_t)l); off += l; }
    }
    buf[off] = '\0';
    *dest = fpc_pir_ansi_new(buf, off);
    free(buf);
}

void fpc_rt_ansi_to_sstr(uint8_t *res, const char *s) {
    fpc_pir_sstr_from_ansi(res, 255, s);
}

char *fpc_rt_ansi_to_ansi(const char *s, uint16_t cp) {
    (void)cp;
    return fpc_pir_ansi_new(s, fpc_pir_ansi_len(s));
}

char *fpc_rt_sstr_to_ansi(const uint8_t *s, uint16_t cp) {
    (void)cp;
    return fpc_pir_sstr_to_ansi(s);
}

char *fpc_rt_char_to_ansi(uint8_t c, uint16_t cp) {
    (void)cp;
    return fpc_pir_ansi_from_char(c);
}

char *fpc_rt_pchar_to_ansi(const char *p, uint16_t cp) {
    (void)cp;
    return fpc_pir_ansi_from_cstr(p);
}

char *fpc_rt_chararr_to_ansi(const char *arr, int64_t high_idx, uint16_t cp, uint8_t zerobased) {
    (void)cp;
    int64_t n = high_idx + 1;
    if (n < 0 || !arr) return NULL;
    if (zerobased) {
        int64_t zn = 0;
        while (zn < n && arr[zn] != '\0') zn++;
        n = zn;
    }
    return fpc_pir_ansi_new(arr, n);
}

void fpc_rt_ansi_to_chararr(char *res, int64_t high_idx, const char *src) {
    if (!res || high_idx < 0) return;
    int64_t cap = high_idx + 1;
    int64_t len = fpc_pir_ansi_len(src);
    if (len > cap) len = cap;
    if (len > 0) memcpy(res, src, (size_t)len);
    if (len < cap) memset(res + len, ' ', (size_t)(cap - len));
}

int64_t fpc_rt_ansi_cmp(const char *a, const char *b) {
    return (int64_t)fpc_pir_ansi_cmp(a, b);
}

void fpc_rt_ansi_rangecheck(const char *p, int64_t idx) {
    int64_t n = fpc_pir_ansi_len(p);
    if (idx < 1 || idx > n) fpc_pir_runerror(201);
}

void fpc_rt_ansi_setlength(char **ps, int64_t l, uint16_t cp) {
    (void)cp;
    fpc_pir_ansi_setlength(ps, l);
}

void fpc_rt_ustr_decr(void **ps) { if (ps) *ps = NULL; }
void fpc_rt_ustr_incr(void *p) { (void)p; }
void fpc_rt_ustr_to_sstr(uint8_t *res, const uint16_t *u) {
    char *a = fpc_pir_ustr_to_ansi(u);
    fpc_pir_sstr_from_ansi(res, 255, a);
}
uint16_t *fpc_rt_sstr_to_ustr(const uint8_t *s) {
    return fpc_pir_ustr_from_ansi(fpc_pir_sstr_to_ansi(s));
}
char *fpc_rt_ustr_to_ansi(const uint16_t *u, uint16_t cp) {
    (void)cp;
    return fpc_pir_ustr_to_ansi(u);
}
void fpc_rt_ustr_assign(void **dst, void *src) { if (dst) *dst = src; }
void fpc_rt_ustr_concat(uint16_t **dst, const uint16_t *s1, const uint16_t *s2) {
    if (dst) *dst = fpc_pir_ustr_concat(s1, s2);
}
void fpc_rt_ustr_concat_multi(uint16_t **dst, const uint16_t *const *sarr, int64_t high_idx) {
    if (!dst) return;
    uint16_t *acc = NULL;
    for (int64_t i = 0; i <= high_idx && sarr; i++)
        acc = fpc_pir_ustr_concat(acc, sarr[i]);
    *dst = acc;
}
uint16_t *fpc_rt_char_to_ustr(uint8_t c) { uint16_t u = c; return fpc_pir_ustr_new(&u, 1); }
uint16_t *fpc_rt_pchar_to_ustr(const char *p) { return fpc_pir_ustr_from_ansi(p); }
int64_t fpc_rt_ustr_cmp(const uint16_t *a, const uint16_t *b) { return (int64_t)fpc_pir_ustr_cmp(a, b); }
uint16_t *fpc_rt_ustr_copy(const uint16_t *u, int64_t idx, int64_t cnt) {
    int64_t n = fpc_pir_ustr_len(u);
    if (idx < 1) idx = 1;
    if (cnt <= 0 || idx > n) return NULL;
    if (idx - 1 + cnt > n) cnt = n - (idx - 1);
    return fpc_pir_ustr_new(u + (idx - 1), cnt);
}
void *fpc_rt_ustr_unique(void **ps) { return ps ? *ps : NULL; }
uint16_t fpc_rt_char_to_uchar(uint8_t c) { return (uint16_t)c; }
uint8_t fpc_rt_uchar_to_char(uint16_t u) { return (uint8_t)(u & 0xFFu); }
uint16_t *fpc_rt_uchar_to_ustr(uint16_t u) { return fpc_pir_ustr_new(&u, 1); }
char *fpc_rt_uchar_to_ansi(uint16_t u, uint16_t cp) { (void)cp; return fpc_pir_ansi_from_char((uint8_t)(u & 0xFFu)); }
void fpc_rt_uchar_to_sstr(uint8_t *ret, uint16_t u) {
    if (!ret) return;
    ret[0] = 1; ret[1] = (uint8_t)(u & 0xFFu);
}
uint16_t *fpc_rt_pwidechar_to_ustr(const uint16_t *p) { return fpc_pir_ustr_new(p, fpc_rt_pwidechar_len(p)); }
char *fpc_rt_pwidechar_to_ansi(const uint16_t *p, uint16_t cp) {
    (void)cp;
    return fpc_pir_ustr_to_ansi(fpc_rt_pwidechar_to_ustr(p));
}
void fpc_rt_pwidechar_to_sstr(uint8_t *res, const uint16_t *p) {
    int64_t n = fpc_rt_pwidechar_len(p);
    if (n > 255) n = 255;
    if (!res) return;
    res[0] = (uint8_t)n;
    for (int64_t i = 0; i < n; i++) res[1 + i] = (uint8_t)(p[i] & 0xFFu);
}

/* Text Write / Read compilerprocs */
FpcFileRec *fpc_rt_get_input(void) { g_stdin_file.fp = stdin; return &g_stdin_file; }
FpcFileRec *fpc_rt_get_output(void) { g_stdout_file.fp = stdout; return &g_stdout_file; }
void fpc_rt_write_end(FpcFileRec *f) { fpc_pir_flush(f); }
void fpc_rt_writeln_end(FpcFileRec *f) { fpc_pir_write_nl(f); }
void fpc_rt_write_sstr(int32_t len, FpcFileRec *f, const uint8_t *s) { fpc_pir_write_sstr(f, s, len); }
void fpc_rt_write_chararr(int32_t len, FpcFileRec *f, const char *s, int64_t high_idx, uint8_t zb) {
    char *a = fpc_rt_chararr_to_ansi(s, high_idx, 65001, zb);
    fpc_pir_write_ansi(f, a, len);
}
void fpc_rt_write_pchar(int32_t len, FpcFileRec *f, const char *p) { fpc_pir_write_cstr(f, p, len); }
void fpc_rt_write_ansi(int32_t len, FpcFileRec *f, const char *s) { fpc_pir_write_ansi(f, s, len); }
void fpc_rt_write_ustr(int32_t len, FpcFileRec *f, const uint16_t *s) { fpc_pir_write_ansi(f, fpc_pir_ustr_to_ansi(s), len); }
void fpc_rt_write_i64(int32_t len, FpcFileRec *f, int64_t v) { fpc_pir_write_int(f, v, len); }
void fpc_rt_write_u64(int32_t len, FpcFileRec *f, uint64_t v) { fpc_pir_write_uint(f, v, len); }
void fpc_rt_write_f64(int32_t rt, int32_t fix, int32_t len, FpcFileRec *f, double r) {
    (void)rt;
    fpc_pir_write_float(f, r, len, fix);
}
void fpc_rt_write_bool(int32_t len, FpcFileRec *f, uint8_t b) { fpc_pir_write_bool(f, (int32_t)b, len); }
void fpc_rt_write_char(int32_t len, FpcFileRec *f, uint8_t c) { fpc_pir_write_char(f, c, len); }
void fpc_rt_write_widechar(int32_t len, FpcFileRec *f, uint16_t c) { fpc_pir_write_char(f, (uint8_t)(c & 0xFFu), len); }
void fpc_rt_write_enum(void *ti, void *o2s, int64_t len, FpcFileRec *f, int32_t ord) {
    (void)ti; (void)o2s;
    fpc_pir_write_int(f, (int64_t)ord, (int32_t)len);
}
void fpc_rt_write_curr(int32_t fix, int32_t len, FpcFileRec *f, int64_t c) {
    fpc_pir_write_float(f, (double)c / 10000.0, len, fix);
}
void fpc_rt_read_end(FpcFileRec *f) { (void)f; }
void fpc_rt_readln_end(FpcFileRec *f) {
    FILE *fp = resolve_in_fp(f);
    int c;
    while ((c = fgetc(fp)) != EOF && c != '\n') {}
}
void fpc_rt_read_sstr(FpcFileRec *f, uint8_t *s) {
    char *line = fpc_pir_readln_ansi(f);
    fpc_pir_sstr_from_ansi(s, 255, line);
}
void fpc_rt_read_ansi(FpcFileRec *f, char **s, uint16_t cp) {
    (void)cp;
    if (s) *s = fpc_pir_readln_ansi(f);
}
void fpc_rt_read_char(FpcFileRec *f, uint8_t *c) {
    int ch = fgetc(resolve_in_fp(f));
    if (c) *c = (ch == EOF) ? 0 : (uint8_t)ch;
}
void fpc_rt_read_i64(FpcFileRec *f, int64_t *l) {
    long long v = 0;
    if (fscanf(resolve_in_fp(f), "%lld", &v) != 1) g_inoutres = 106;
    if (l) *l = (int64_t)v;
}
void fpc_rt_read_u64(FpcFileRec *f, uint64_t *u) {
    unsigned long long v = 0;
    if (fscanf(resolve_in_fp(f), "%llu", &v) != 1) g_inoutres = 106;
    if (u) *u = (uint64_t)v;
}
void fpc_rt_read_f64(FpcFileRec *f, double *v) {
    double d = 0.0;
    if (fscanf(resolve_in_fp(f), "%lf", &d) != 1) g_inoutres = 106;
    if (v) *v = d;
}
void fpc_rt_read_enum(void *s2o, FpcFileRec *f, int32_t *ord) {
    (void)s2o;
    int64_t v = 0;
    fpc_rt_read_i64(f, &v);
    if (ord) *ord = (int32_t)v;
}
void fpc_rt_read_curr(FpcFileRec *f, int64_t *v) {
    double d = 0.0;
    fpc_rt_read_f64(f, &d);
    if (v) *v = (int64_t)llround(d * 10000.0);
}

/* Math, OOP, Interface, Exception, RTTI, Set, Typed File compilerprocs */
double fpc_rt_sqr_f64(double d) { return d * d; }
uint8_t fpc_rt_is(void *aclass, void *aobject) { return (uint8_t)(fpc_pir_is_class(aobject, aclass) != 0); }
void *fpc_rt_as(void *aclass, void *aobject) { return fpc_pir_as_class(aobject, aclass); }
void fpc_rt_intf_decr(void **p) { if (p) *p = NULL; }
void fpc_rt_intf_incr(void *p) { (void)p; }
void fpc_rt_intf_assign(void **d, void *s) { if (d) *d = s; }

void *fpc_rt_push_exc(int32_t ft, void *buf, void *newaddr) {
    (void)ft; (void)newaddr;
    _PushExcFrame(buf);
    return (uint8_t *)buf + 8;
}
void fpc_rt_raise(void *obj, void *addr, void *frame) {
    (void)addr; (void)frame;
    _Raise(obj);
}
/* EmitTryExceptNode manages frame push/pop via _PushExcFrame/_PopExcFrame directly.
   FPC's fpc_popaddrstack (called before fpc_reraise inside an on-handler) must NOT pop
   the outer enclosing try/except frame. */
void fpc_rt_pop_exc(void) {}
void *fpc_rt_pop_obj(void) { return _CurrentException(); }
void *fpc_rt_pop_obj2(void) { return _CurrentException(); }
void fpc_rt_reraise(void) { _Reraise(_CurrentException()); }
void *fpc_rt_catches(void *objtype) {
    void *cur = _CurrentException();
    if (cur && (!objtype || fpc_pir_is_class(cur, objtype))) return cur;
    return NULL;
}
int32_t fpc_rt_safecall_handler(void *obj) { (void)obj; return -1; }
int32_t fpc_rt_safecall_check(int32_t res) { return res; }
void fpc_rt_done_exc(void) {}
void fpc_rt_raise_nested(void) { _Reraise(_CurrentException()); }

void *fpc_rt_help_ctor(void *self, void **vmt, uint32_t vmt_pos) {
    int64_t sz = 0;
    if (vmt && *vmt) {
        sz = *(int64_t *)(*vmt);
        if (sz < 8) sz = 8;
    }
    if (!self && sz > 0) {
        self = calloc(1, (size_t)sz);
    }
    if (self && vmt && *vmt && (int64_t)vmt_pos + 8 <= sz) {
        *(void **)((uint8_t *)self + vmt_pos) = *vmt;
    }
    return self;
}
void fpc_rt_help_dtor(void *self, void *vmt, uint32_t vmt_pos) {
    (void)vmt_pos;
    if (self && vmt) free(self);
}
void fpc_rt_help_fail(void *self, void **vmt, uint32_t vmt_pos) {
    (void)vmt_pos;
    if (self && vmt && *vmt) free(self);
}
void fpc_rt_check_obj(void *vmt) { if (!vmt) fpc_pir_runerror(210); }
void fpc_rt_check_obj_ext(void *vmt, void *expvmt) {
    if (!vmt || !fpc_pir_inherits_from(vmt, expvmt)) fpc_pir_runerror(210);
}

static int64_t fpc_rt_rtti_size(const void *ti) {
    if (!ti) return 0;
    const uint8_t *p = (const uint8_t *)ti;
    uint8_t kind = p[0];
    uint8_t nlen = p[1];
    size_t ofs = ((size_t)2 + (size_t)nlen + 7u) & ~(size_t)7u;
    switch (kind) {
        case 12: { /* tkArray: int64 total_size at ofs */
            int64_t sz = 0;
            memcpy(&sz, p + ofs, sizeof(sz));
            return sz > 0 ? sz : 0;
        }
        case 13: /* tkRecord: ptr init_table at ofs, int32 size at ofs+8 */
        case 15: { /* tkObject */
            int32_t sz = 0;
            memcpy(&sz, p + ofs + 8, sizeof(sz));
            return sz > 0 ? (int64_t)sz : 0;
        }
        case 10: /* tkAString */
        case 11: /* tkWString */
        case 14: /* tkInterface */
        case 16: /* tkClass */
        case 21: /* tkDynArray */
        case 24: /* tkUString */
            return 8;
        case 7: /* tkSString */
            return (int64_t)p[ofs] + 1;
        default:
            return 0;
    }
}

void fpc_rt_init_rtti(void *data, void *ti) {
    int64_t sz = fpc_rt_rtti_size(ti);
    if (data && sz > 0) memset(data, 0, (size_t)sz);
}
void fpc_rt_fini_rtti(void *data, void *ti) { (void)data; (void)ti; }
void fpc_rt_addref_rtti(void *data, void *ti) { (void)data; (void)ti; }
void fpc_rt_decref_rtti(void *data, void *ti) { (void)data; (void)ti; }
void fpc_rt_init_arr(void *data, void *ti, int64_t cnt) {
    int64_t sz = fpc_rt_rtti_size(ti);
    if (data && sz > 0 && cnt > 0) memset(data, 0, (size_t)(sz * cnt));
}
void fpc_rt_fini_arr(void *data, void *ti, int64_t cnt) { (void)data; (void)ti; (void)cnt; }
void fpc_rt_addref_arr(void *data, void *ti, int64_t cnt) { (void)data; (void)ti; (void)cnt; }
void fpc_rt_decref_arr(void *data, void *ti, int64_t cnt) { (void)data; (void)ti; (void)cnt; }
int64_t fpc_rt_copy_rtti(void *src, void *dst, void *ti) {
    int64_t sz = fpc_rt_rtti_size(ti);
    if (src && dst && sz > 0) memcpy(dst, src, (size_t)sz);
    return sz;
}
void fpc_rt_copy_rtti_proc(void *src, void *dst, void *ti) {
    (void)fpc_rt_copy_rtti(src, dst, ti);
}

void fpc_rt_set_load(const void *l, int32_t srcsz, void *dst, int64_t sz) {
    if (!dst || sz <= 0) return;
    memset(dst, 0, (size_t)sz);
    int64_t cp = (srcsz < sz) ? (int64_t)srcsz : sz;
    if (l && cp > 0) memcpy(dst, l, (size_t)cp);
}
void fpc_rt_set_elem(int64_t b, int64_t sz, void *data) {
    if (!data || sz <= 0) return;
    memset(data, 0, (size_t)sz);
    _SetInclude(data, (int32_t)b, (int32_t)sz);
}
void fpc_rt_set_incl(const void *src, void *dst, int64_t b, int64_t sz) {
    if (!dst || sz <= 0) return;
    if (src && src != dst) memcpy(dst, src, (size_t)sz);
    _SetInclude(dst, (int32_t)b, (int32_t)sz);
}
void fpc_rt_set_excl(const void *src, void *dst, int64_t b, int64_t sz) {
    if (!dst || sz <= 0) return;
    if (src && src != dst) memcpy(dst, src, (size_t)sz);
    _SetExclude(dst, (int32_t)b, (int32_t)sz);
}
void fpc_rt_set_range(const void *org, void *dst, int64_t l, int64_t h, int64_t sz) {
    if (!dst || sz <= 0) return;
    if (org && org != dst) memcpy(dst, org, (size_t)sz);
    _SetIncludeRange(dst, (int32_t)l, (int32_t)h, (int32_t)sz);
}
void fpc_rt_set_union(const void *s1, const void *s2, void *dst, int64_t sz) { _SetUnion(dst, s1, s2, (int32_t)sz); }
void fpc_rt_set_inter(const void *s1, const void *s2, void *dst, int64_t sz) { _SetInter(dst, s1, s2, (int32_t)sz); }
void fpc_rt_set_diff(const void *s1, const void *s2, void *dst, int64_t sz) { _SetDiff(dst, s1, s2, (int32_t)sz); }
void fpc_rt_set_symdiff(const void *s1, const void *s2, void *dst, int64_t sz) { _SetSymDiff(dst, s1, s2, (int32_t)sz); }
uint8_t fpc_rt_set_eq(const void *s1, const void *s2, int64_t sz) { return (uint8_t)_SetEqual(s1, s2, (int32_t)sz); }
uint8_t fpc_rt_set_sub(const void *s1, const void *s2, int64_t sz) { return (uint8_t)_SetSubset(s1, s2, (int32_t)sz); }

void fpc_rt_objecterror(void) { fpc_pir_runerror(210); }
void fpc_rt_rangeerror(void) { fpc_pir_runerror(201); }
void fpc_rt_divbyzero(void) { fpc_pir_runerror(200); }
void fpc_rt_overflow(void) { fpc_pir_runerror(215); }
void fpc_rt_iocheck(void) { if (g_inoutres != 0) fpc_pir_runerror(g_inoutres); }
void fpc_rt_stackcheck(uint64_t sz) { (void)sz; }
void fpc_rt_init_units(void) {}
void fpc_rt_do_exit(void) {}
void fpc_rt_abstract_error(void) { fpc_pir_runerror(211); }
void fpc_rt_assert(const uint8_t *msg, const uint8_t *fname, int32_t line, void *addr) {
    (void)addr;
    fpc_pir_assert_fail(fpc_pir_sstr_to_ansi(msg), fpc_pir_sstr_to_ansi(fname), line);
}
void fpc_rt_reset_typed(FpcFileRec *f, int32_t sz) { fpc_pir_file_reset(f, sz, 0); }
void fpc_rt_rewrite_typed(FpcFileRec *f, int32_t sz) { fpc_pir_file_rewrite(f, sz, 0); }
void fpc_rt_typed_write(int32_t sz, FpcFileRec *f, const void *buf) {
    if (f) f->recsize = sz > 0 ? sz : 1;
    fpc_pir_file_blockwrite(f, buf, 1);
}
void fpc_rt_typed_read(int32_t sz, FpcFileRec *f, void *buf) {
    if (f) f->recsize = sz > 0 ? sz : 1;
    fpc_pir_file_blockread(f, buf, 1);
}
void fpc_rt_setstring_sstr(uint8_t *s, const char *buf, int64_t len) {
    if (!s) return;
    if (len < 0) len = 0;
    if (len > 255) len = 255;
    s[0] = (uint8_t)len;
    if (buf && len > 0) memcpy(s + 1, buf, (size_t)len);
}
void fpc_rt_setstring_ansi(char **s, const char *buf, int64_t len, uint16_t cp) {
    (void)cp;
    if (!s) return;
    *s = fpc_pir_ansi_new(buf, len);
}
void fpc_rt_setstring_ustr(uint16_t **s, const uint16_t *buf, int64_t len) {
    if (!s) return;
    *s = fpc_pir_ustr_new(buf, len);
}
void fpc_rt_var_init(void *v) { if (v) memset(v, 0, 24); }
void fpc_rt_var_clear(void *v) { if (v) memset(v, 0, 24); }
void fpc_rt_var_copy(void *d, const void *s) { if (d && s) memcpy(d, s, 24); }
void fpc_rt_var_copy_ow(const void *s, void *d) { if (d && s) memcpy(d, s, 24); }
int64_t fpc_rt_sar64(int64_t v, uint8_t shift) { return v >> (shift & 63u); }
