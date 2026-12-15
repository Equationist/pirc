/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Portable strict-C99 runtime for Nim -> PIR v1.0.0 HIR.
 *
 * Canonical layouts:
 *   NimStr (16 bytes, align 8):  { int64_t len; NimStrPayload *p; }
 *   NimSeq (16 bytes, align 8):  { int64_t len; NimSeqPayload *p; }
 *   NimTypeInfo (16 bytes):      { const NimTypeInfo *base; const char *name; }
 *   NimExcObj:                   { const NimTypeInfo *m_type; NimStr msg; ... }
 */

#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

#include <inttypes.h>
#include <math.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NIM_STR_LITERAL_FLAG ((int64_t)1 << 62)

typedef struct {
    int64_t cap;
    char    data[1];
} NimStrPayload;

typedef struct {
    int64_t        len;
    NimStrPayload *p;
} NimStr;

typedef struct {
    int64_t cap;
    uint8_t data[1];
} NimSeqPayload;

typedef struct {
    int64_t        len;
    NimSeqPayload *p;
} NimSeq;

typedef struct NimTypeInfo {
    const struct NimTypeInfo *base;
    const char               *name;
} NimTypeInfo;

typedef struct NimExcObj {
    const NimTypeInfo *m_type;
    struct NimExcObj  *parent;
    const char        *name;
    NimStr             msg;
} NimExcObj;

/* =========================================================================
 * Process Init & OS Arguments
 * ========================================================================= */

static int32_t g_argc = 0;
static char  **g_argv = NULL;

void __nim_init(int32_t argc, char **argv);
int64_t __nim_param_count(void);
void __nim_param_str(NimStr *out, int64_t idx);
void __nim_quit(int64_t code);
void __nim_panic(const char *msg);
void __nim_assert_fail(const NimStr *msg);

void __nim_init(int32_t argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
}

int64_t __nim_param_count(void) {
    return (g_argc > 1) ? (int64_t)(g_argc - 1) : 0;
}

void __nim_quit(int64_t code) {
    exit((int)code);
}

void __nim_panic(const char *msg) {
    fprintf(stderr, "Error: %s\n", msg ? msg : "fatal error");
    exit(1);
}

/* =========================================================================
 * Heap Allocation & Runtime Type Hierarchy
 * ========================================================================= */

void *__nim_alloc(int64_t sz);
void *__nim_alloc0(int64_t sz);
void *__nim_realloc(void *p, int64_t old_sz, int64_t new_sz);
void  __nim_dealloc(void *p);
void *__nim_new_obj(int64_t sz, const NimTypeInfo *ti);
uint8_t __nim_is_subtype(const NimTypeInfo *sub, const NimTypeInfo *target);

void *__nim_alloc(int64_t sz) {
    size_t n = (sz > 0) ? (size_t)sz : 1u;
    void *p = malloc(n);
    if (!p) __nim_panic("out of memory");
    return p;
}

void *__nim_alloc0(int64_t sz) {
    size_t n = (sz > 0) ? (size_t)sz : 1u;
    void *p = calloc(1u, n);
    if (!p) __nim_panic("out of memory");
    return p;
}

void *__nim_realloc(void *p, int64_t old_sz, int64_t new_sz) {
    (void)old_sz;
    size_t n = (new_sz > 0) ? (size_t)new_sz : 1u;
    void *np = realloc(p, n);
    if (!np) __nim_panic("out of memory");
    return np;
}

void __nim_dealloc(void *p) {
    free(p);
}

void *__nim_new_obj(int64_t sz, const NimTypeInfo *ti) {
    void *p = __nim_alloc0(sz);
    if (ti != NULL && sz >= (int64_t)sizeof(void *)) {
        memcpy(p, &ti, sizeof(ti));
    }
    return p;
}

uint8_t __nim_is_subtype(const NimTypeInfo *sub, const NimTypeInfo *target) {
    if (target == NULL) return 1u;
    while (sub != NULL) {
        if (sub == target) return 1u;
        if (sub->name != NULL && target->name != NULL &&
            strcmp(sub->name, target->name) == 0) {
            return 1u;
        }
        sub = sub->base;
    }
    return 0u;
}

/* =========================================================================
 * Strings (NimStr)
 * ========================================================================= */

static NimStrPayload *str_alloc_payload(int64_t cap) {
    if (cap < 8) cap = 8;
    NimStrPayload *p = (NimStrPayload *)malloc(sizeof(int64_t) + (size_t)cap + 1u);
    if (!p) __nim_panic("out of memory");
    p->cap     = cap;
    p->data[0] = '\0';
    return p;
}

static void str_ensure_mut(NimStr *s, int64_t need_cap) {
    if (need_cap < 8) need_cap = 8;
    if (s->p == NULL) {
        s->p = str_alloc_payload(need_cap);
        s->len = 0;
        return;
    }
    int64_t raw_cap = s->p->cap;
    bool is_lit = (raw_cap & NIM_STR_LITERAL_FLAG) != 0;
    int64_t cur_cap = raw_cap & ~NIM_STR_LITERAL_FLAG;
    if (!is_lit && cur_cap >= need_cap) {
        return;
    }
    int64_t ncap = cur_cap > 8 ? cur_cap * 2 : 16;
    while (ncap < need_cap) ncap *= 2;
    NimStrPayload *np = str_alloc_payload(ncap);
    if (s->len > 0) {
        memcpy(np->data, s->p->data, (size_t)s->len);
    }
    np->data[s->len] = '\0';
    if (!is_lit) free(s->p);
    s->p = np;
}

void __nim_str_new(NimStr *out, int64_t len);
void __nim_str_new_cap(NimStr *out, int64_t cap);
void __nim_str_from_buf(NimStr *out, const char *buf, int64_t len);
void __nim_str_from_cstr(NimStr *out, const char *s);
void __nim_str_copy(NimStr *dst, const NimStr *src);
void __nim_str_set_len(NimStr *s, int64_t new_len);
void __nim_str_append_char(NimStr *dst, uint8_t ch);
void __nim_str_append_str(NimStr *dst, const NimStr *src);
void __nim_str_concat(NimStr *out, const NimStr *a, const NimStr *b);
void __nim_str_substr(NimStr *out, const NimStr *s, int64_t first, int64_t last);
const char *__nim_str_cstr(const NimStr *s);
int32_t __nim_str_cmp(const NimStr *a, const NimStr *b);
uint8_t __nim_str_eq(const NimStr *a, const NimStr *b);
uint8_t __nim_cstr_eq(const char *a, const char *b);
void __nim_int_to_str(NimStr *out, int64_t v);
void __nim_uint_to_str(NimStr *out, uint64_t v);
void __nim_float_to_str(NimStr *out, double v);
void __nim_bool_to_str(NimStr *out, uint8_t b);
void __nim_char_to_str(NimStr *out, uint8_t ch);
void __nim_echo_str(const NimStr *s);
void __nim_echo_nl(void);
FILE *__nim_get_stdin(void);
FILE *__nim_get_stdout(void);
FILE *__nim_get_stderr(void);
void __nim_file_write_str(FILE *f, const NimStr *s);
void __nim_file_write_nl(FILE *f);
void __nim_file_flush(FILE *f);
char *__nim_str_mut_data(NimStr *s);

void __nim_str_new(NimStr *out, int64_t len) {
    if (len <= 0) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    out->p   = str_alloc_payload(len);
    out->len = len;
    memset(out->p->data, 0, (size_t)len + 1u);
}

void __nim_str_new_cap(NimStr *out, int64_t cap) {
    out->len = 0;
    out->p   = (cap > 0) ? str_alloc_payload(cap) : NULL;
}

void __nim_str_from_buf(NimStr *out, const char *buf, int64_t len) {
    if (len <= 0 || buf == NULL) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    out->p   = str_alloc_payload(len);
    out->len = len;
    memcpy(out->p->data, buf, (size_t)len);
    out->p->data[len] = '\0';
}

void __nim_str_from_cstr(NimStr *out, const char *s) {
    if (!s || !s[0]) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    __nim_str_from_buf(out, s, (int64_t)strlen(s));
}

void __nim_str_copy(NimStr *dst, const NimStr *src) {
    if (dst == src) return;
    if (!src || src->len <= 0 || src->p == NULL) {
        dst->len = 0;
        dst->p   = NULL;
        return;
    }
    __nim_str_from_buf(dst, src->p->data, src->len);
}

char *__nim_str_mut_data(NimStr *s) {
    if (!s) return NULL;
    if (s->len > 0 && s->p != NULL && (s->p->cap & NIM_STR_LITERAL_FLAG) != 0) {
        str_ensure_mut(s, s->len);
    }
    return (s->p != NULL) ? s->p->data : NULL;
}

void __nim_str_set_len(NimStr *s, int64_t new_len) {
    if (new_len < 0) new_len = 0;
    if (new_len == 0) {
        s->len = 0;
        if (s->p && (s->p->cap & NIM_STR_LITERAL_FLAG) == 0) {
            s->p->data[0] = '\0';
        }
        return;
    }
    int64_t old_len = s->len;
    str_ensure_mut(s, new_len);
    if (new_len > old_len) {
        memset(s->p->data + old_len, 0, (size_t)(new_len - old_len));
    }
    s->len = new_len;
    s->p->data[new_len] = '\0';
}

void __nim_str_append_char(NimStr *dst, uint8_t ch) {
    str_ensure_mut(dst, dst->len + 1);
    dst->p->data[dst->len++] = (char)ch;
    dst->p->data[dst->len]   = '\0';
}

void __nim_str_append_str(NimStr *dst, const NimStr *src) {
    if (!src || src->len <= 0 || src->p == NULL) return;
    int64_t slen = src->len;
    /* Handle self-append safely */
    if (dst->p == src->p) {
        NimStr tmp;
        __nim_str_copy(&tmp, src);
        __nim_str_append_str(dst, &tmp);
        if (tmp.p) free(tmp.p);
        return;
    }
    str_ensure_mut(dst, dst->len + slen);
    memcpy(dst->p->data + dst->len, src->p->data, (size_t)slen);
    dst->len += slen;
    dst->p->data[dst->len] = '\0';
}

void __nim_str_concat(NimStr *out, const NimStr *a, const NimStr *b) {
    int64_t la = (a && a->p) ? a->len : 0;
    int64_t lb = (b && b->p) ? b->len : 0;
    int64_t total = la + lb;
    if (total <= 0) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    NimStrPayload *np = str_alloc_payload(total);
    if (la > 0) memcpy(np->data, a->p->data, (size_t)la);
    if (lb > 0) memcpy(np->data + la, b->p->data, (size_t)lb);
    np->data[total] = '\0';
    out->len = total;
    out->p   = np;
}

void __nim_str_substr(NimStr *out, const NimStr *s, int64_t first, int64_t last) {
    if (!s || s->len <= 0 || s->p == NULL) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    if (first < 0) first = 0;
    if (last >= s->len) last = s->len - 1;
    if (first > last) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    __nim_str_from_buf(out, s->p->data + first, last - first + 1);
}

const char *__nim_str_cstr(const NimStr *s) {
    if (!s || s->len <= 0 || s->p == NULL) return "";
    return s->p->data;
}

int32_t __nim_str_cmp(const NimStr *a, const NimStr *b) {
    int64_t la = (a && a->p) ? a->len : 0;
    int64_t lb = (b && b->p) ? b->len : 0;
    int64_t m  = (la < lb) ? la : lb;
    if (m > 0) {
        int c = memcmp(a->p->data, b->p->data, (size_t)m);
        if (c != 0) return (c < 0) ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

uint8_t __nim_str_eq(const NimStr *a, const NimStr *b) {
    int64_t la = (a && a->p) ? a->len : 0;
    int64_t lb = (b && b->p) ? b->len : 0;
    if (la != lb) return 0u;
    if (la == 0) return 1u;
    return (memcmp(a->p->data, b->p->data, (size_t)la) == 0) ? 1u : 0u;
}

uint8_t __nim_cstr_eq(const char *a, const char *b) {
    if (a == b) return 1u;
    if (!a || !b) return 0u;
    return strcmp(a, b) == 0 ? 1u : 0u;
}

void __nim_int_to_str(NimStr *out, int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRId64, v);
    __nim_str_from_buf(out, buf, (int64_t)n);
}

void __nim_uint_to_str(NimStr *out, uint64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRIu64, v);
    __nim_str_from_buf(out, buf, (int64_t)n);
}

void __nim_float_to_str(NimStr *out, double v) {
    char buf[64];
    if (isnan(v)) {
        __nim_str_from_cstr(out, "nan");
        return;
    }
    if (isinf(v)) {
        __nim_str_from_cstr(out, v < 0 ? "-inf" : "inf");
        return;
    }
    int n = snprintf(buf, sizeof(buf), "%.16g", v);
    /* Nim always prints a decimal point for integral finite floats (e.g. 3.0) */
    bool has_dot = false;
    for (int i = 0; i < n; ++i) {
        if (buf[i] == '.' || buf[i] == 'e' || buf[i] == 'E') {
            has_dot = true;
            break;
        }
    }
    if (!has_dot && n + 2 < (int)sizeof(buf)) {
        buf[n++] = '.';
        buf[n++] = '0';
        buf[n]   = '\0';
    }
    __nim_str_from_buf(out, buf, (int64_t)n);
}

void __nim_bool_to_str(NimStr *out, uint8_t b) {
    __nim_str_from_cstr(out, b ? "true" : "false");
}

void __nim_char_to_str(NimStr *out, uint8_t ch) {
    char c = (char)ch;
    __nim_str_from_buf(out, &c, 1);
}

void __nim_echo_str(const NimStr *s) {
    if (s && s->len > 0 && s->p != NULL) {
        fwrite(s->p->data, 1u, (size_t)s->len, stdout);
    }
}

void __nim_echo_nl(void) {
    fputc('\n', stdout);
    fflush(stdout);
}

FILE *__nim_get_stdin(void) {
    return stdin;
}

FILE *__nim_get_stdout(void) {
    return stdout;
}

FILE *__nim_get_stderr(void) {
    return stderr;
}

void __nim_file_write_str(FILE *f, const NimStr *s) {
    if (!f) f = stdout;
    if (s && s->len > 0 && s->p != NULL) {
        fwrite(s->p->data, 1u, (size_t)s->len, f);
    }
}

void __nim_file_write_nl(FILE *f) {
    if (!f) f = stdout;
    fputc('\n', f);
    fflush(f);
}

void __nim_file_flush(FILE *f) {
    if (!f) f = stdout;
    fflush(f);
}

void __nim_param_str(NimStr *out, int64_t idx) {
    if (idx >= 0 && idx < (int64_t)g_argc && g_argv != NULL) {
        __nim_str_from_cstr(out, g_argv[idx]);
    } else {
        out->len = 0;
        out->p   = NULL;
    }
}

void __nim_assert_fail(const NimStr *msg) {
    fprintf(stderr, "AssertionDefect: %s\n", __nim_str_cstr(msg));
    exit(1);
}

/* =========================================================================
 * Sequences (NimSeq)
 * ========================================================================= */

static NimSeqPayload *seq_alloc_payload(int64_t cap, int64_t elem_size) {
    if (cap < 4) cap = 4;
    if (elem_size < 1) elem_size = 1;
    size_t bytes = sizeof(int64_t) + (size_t)cap * (size_t)elem_size;
    NimSeqPayload *p = (NimSeqPayload *)calloc(1u, bytes);
    if (!p) __nim_panic("out of memory");
    p->cap = cap;
    return p;
}

void __nim_seq_new(NimSeq *out, int64_t len, int64_t elem_size);
void __nim_seq_new_cap(NimSeq *out, int64_t cap, int64_t elem_size);
void __nim_seq_set_len(NimSeq *s, int64_t new_len, int64_t elem_size);
void __nim_seq_copy(NimSeq *dst, const NimSeq *src, int64_t elem_size);
void __nim_seq_add(NimSeq *s, const void *elem, int64_t elem_size);
void *__nim_seq_data(const NimSeq *s);
void __nim_seq_concat(NimSeq *out, const NimSeq *a, const NimSeq *b, int64_t elem_size);

void __nim_seq_new(NimSeq *out, int64_t len, int64_t elem_size) {
    if (len <= 0) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    out->p   = seq_alloc_payload(len, elem_size);
    out->len = len;
}

void __nim_seq_new_cap(NimSeq *out, int64_t cap, int64_t elem_size) {
    out->len = 0;
    out->p   = (cap > 0) ? seq_alloc_payload(cap, elem_size) : NULL;
}

void __nim_seq_set_len(NimSeq *s, int64_t new_len, int64_t elem_size) {
    if (new_len < 0) new_len = 0;
    if (elem_size < 1) elem_size = 1;
    if (new_len == 0) {
        s->len = 0;
        return;
    }
    if (s->p == NULL || s->p->cap < new_len) {
        int64_t ncap = (s->p && s->p->cap > 4) ? s->p->cap * 2 : 8;
        while (ncap < new_len) ncap *= 2;
        NimSeqPayload *np = seq_alloc_payload(ncap, elem_size);
        if (s->p != NULL && s->len > 0) {
            memcpy(np->data, s->p->data, (size_t)s->len * (size_t)elem_size);
        }
        free(s->p);
        s->p = np;
    } else if (new_len > s->len) {
        memset(s->p->data + (size_t)s->len * (size_t)elem_size, 0,
               (size_t)(new_len - s->len) * (size_t)elem_size);
    }
    s->len = new_len;
}

void __nim_seq_copy(NimSeq *dst, const NimSeq *src, int64_t elem_size) {
    if (dst == src) return;
    if (!src || src->len <= 0 || src->p == NULL) {
        dst->len = 0;
        dst->p   = NULL;
        return;
    }
    if (elem_size < 1) elem_size = 1;
    NimSeqPayload *np = seq_alloc_payload(src->len, elem_size);
    memcpy(np->data, src->p->data, (size_t)src->len * (size_t)elem_size);
    dst->p   = np;
    dst->len = src->len;
}

void __nim_seq_add(NimSeq *s, const void *elem, int64_t elem_size) {
    if (elem_size < 1) elem_size = 1;
    int64_t idx = s->len;
    if (s->p == NULL || idx >= s->p->cap) {
        int64_t ncap = (s->p && s->p->cap > 4) ? s->p->cap * 2 : 8;
        if (ncap <= idx) ncap = idx + 1;
        NimSeqPayload *np = seq_alloc_payload(ncap, elem_size);
        if (s->p != NULL && idx > 0) {
            memcpy(np->data, s->p->data, (size_t)idx * (size_t)elem_size);
        }
        /* Copy elem before freeing old payload in case elem aliases s->p->data */
        memcpy(np->data + (size_t)idx * (size_t)elem_size, elem, (size_t)elem_size);
        free(s->p);
        s->p   = np;
        s->len = idx + 1;
        return;
    }
    memcpy(s->p->data + (size_t)idx * (size_t)elem_size, elem, (size_t)elem_size);
    s->len = idx + 1;
}

void *__nim_seq_data(const NimSeq *s) {
    return (s && s->p) ? (void *)s->p->data : NULL;
}

void __nim_seq_concat(NimSeq *out, const NimSeq *a, const NimSeq *b, int64_t elem_size) {
    if (elem_size < 1) elem_size = 1;
    int64_t la = (a && a->p) ? a->len : 0;
    int64_t lb = (b && b->p) ? b->len : 0;
    int64_t total = la + lb;
    if (total <= 0) {
        out->len = 0;
        out->p   = NULL;
        return;
    }
    NimSeqPayload *np = seq_alloc_payload(total, elem_size);
    if (la > 0) memcpy(np->data, a->p->data, (size_t)la * (size_t)elem_size);
    if (lb > 0) memcpy(np->data + (size_t)la * (size_t)elem_size, b->p->data, (size_t)lb * (size_t)elem_size);
    out->len = total;
    out->p   = np;
}

/* =========================================================================
 * Large Bitsets (> 64 bits, e.g. set[char] = 32 bytes)
 * ========================================================================= */

uint8_t __nim_set_in(const uint8_t *s, int64_t idx, int64_t nbytes);
void    __nim_set_incl(uint8_t *s, int64_t idx, int64_t nbytes);
void    __nim_set_excl(uint8_t *s, int64_t idx, int64_t nbytes);
int64_t __nim_set_card(const uint8_t *s, int64_t nbytes);
void    __nim_set_union(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes);
void    __nim_set_inter(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes);
void    __nim_set_diff(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes);
void    __nim_set_symdiff(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes);
uint8_t __nim_set_eq(const uint8_t *a, const uint8_t *b, int64_t nbytes);
uint8_t __nim_set_le(const uint8_t *a, const uint8_t *b, int64_t nbytes);

uint8_t __nim_set_in(const uint8_t *s, int64_t idx, int64_t nbytes) {
    if (idx < 0 || (idx >> 3) >= nbytes) return 0u;
    return (uint8_t)((s[idx >> 3] >> (idx & 7)) & 1u);
}

void __nim_set_incl(uint8_t *s, int64_t idx, int64_t nbytes) {
    if (idx < 0 || (idx >> 3) >= nbytes) return;
    s[idx >> 3] |= (uint8_t)(1u << (idx & 7));
}

void __nim_set_excl(uint8_t *s, int64_t idx, int64_t nbytes) {
    if (idx < 0 || (idx >> 3) >= nbytes) return;
    s[idx >> 3] &= (uint8_t)~(1u << (idx & 7));
}

int64_t __nim_set_card(const uint8_t *s, int64_t nbytes) {
    int64_t c = 0;
    for (int64_t i = 0; i < nbytes; ++i) {
        uint8_t b = s[i];
        while (b) { b &= (uint8_t)(b - 1u); c++; }
    }
    return c;
}

void __nim_set_union(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    for (int64_t i = 0; i < nbytes; ++i) dst[i] = (uint8_t)(a[i] | b[i]);
}

void __nim_set_inter(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    for (int64_t i = 0; i < nbytes; ++i) dst[i] = (uint8_t)(a[i] & b[i]);
}

void __nim_set_diff(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    for (int64_t i = 0; i < nbytes; ++i) dst[i] = (uint8_t)(a[i] & (uint8_t)~b[i]);
}

void __nim_set_symdiff(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    for (int64_t i = 0; i < nbytes; ++i) dst[i] = (uint8_t)(a[i] ^ b[i]);
}

uint8_t __nim_set_eq(const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    return (nbytes <= 0 || memcmp(a, b, (size_t)nbytes) == 0) ? 1u : 0u;
}

uint8_t __nim_set_le(const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    for (int64_t i = 0; i < nbytes; ++i) {
        if ((a[i] & (uint8_t)~b[i]) != 0u) return 0u;
    }
    return 1u;
}

/* =========================================================================
 * Exceptions (setjmp/longjmp frame stack compatible with __pir_setjmp)
 * ========================================================================= */

#if defined(_WIN32)
#define NIM_LONGJMP(jb, val) longjmp((jb), (val))
#else
#define NIM_LONGJMP(jb, val) _longjmp((jb), (val))
#endif

typedef struct NimExcFrame {
    struct NimExcFrame *prev;
    uint64_t            handled_depth;
    union {
        jmp_buf  jb;
        uint64_t pad[752u / sizeof(uint64_t)];
    } jb_u;
} NimExcFrame;

typedef char nim_exc_frame_size_check[(sizeof(NimExcFrame) <= 768u) ? 1 : -1];
typedef char nim_exc_frame_jb_check[(sizeof(jmp_buf) <= 752u) ? 1 : -1];

static NimExcFrame *g_exc_stack     = NULL;
static NimExcObj   *g_cur_exc       = NULL;
static NimExcObj  **g_handled_stack = NULL;
static size_t       g_handled_len   = 0;
static size_t       g_handled_cap   = 0;

void *__nim_exc_push(NimExcFrame *frame);
void  __nim_exc_pop(void);
void  __nim_exc_raise(NimExcObj *exc);
void  __nim_exc_reraise(void);
NimExcObj *__nim_exc_current(void);
uint8_t __nim_exc_is(const NimTypeInfo *target);
void  __nim_exc_msg(NimStr *out);
void  __nim_exc_enter(void);
void  __nim_exc_clear(void);

void *__nim_exc_push(NimExcFrame *frame) {
    frame->prev = g_exc_stack;
    frame->handled_depth = (uint64_t)g_handled_len;
    g_exc_stack = frame;
    return (void *)&frame->jb_u.jb;
}

void __nim_exc_pop(void) {
    if (g_exc_stack != NULL) {
        g_exc_stack = g_exc_stack->prev;
    }
}

void __nim_exc_raise(NimExcObj *exc) {
    g_cur_exc = exc;
    if (g_exc_stack != NULL) {
        NimExcFrame *top = g_exc_stack;
        g_exc_stack = top->prev;
        g_handled_len = (size_t)top->handled_depth;
        NIM_LONGJMP(top->jb_u.jb, 1);
    }
    const char *ename = (exc && exc->m_type && exc->m_type->name) ? exc->m_type->name : "Exception";
    const char *emsg  = exc ? __nim_str_cstr(&exc->msg) : "";
    fprintf(stderr, "Error: unhandled exception: %s [%s]\n", emsg, ename);
    exit(1);
}

void __nim_exc_reraise(void) {
    __nim_exc_raise(g_cur_exc);
}

NimExcObj *__nim_exc_current(void) {
    return g_cur_exc;
}

uint8_t __nim_exc_is(const NimTypeInfo *target) {
    if (!g_cur_exc) return 0u;
    return __nim_is_subtype(g_cur_exc->m_type, target);
}

void __nim_exc_msg(NimStr *out) {
    if (g_cur_exc) {
        __nim_str_copy(out, &g_cur_exc->msg);
    } else {
        out->len = 0;
        out->p   = NULL;
    }
}

void __nim_exc_enter(void) {
    if (g_handled_len >= g_handled_cap) {
        size_t ncap = g_handled_cap ? g_handled_cap * 2u : 16u;
        NimExcObj **ns = (NimExcObj **)realloc(g_handled_stack, ncap * sizeof(NimExcObj *));
        if (!ns) __nim_panic("out of memory");
        g_handled_stack = ns;
        g_handled_cap   = ncap;
    }
    g_handled_stack[g_handled_len++] = g_cur_exc;
}

void __nim_exc_clear(void) {
    if (g_handled_len > 0) {
        g_handled_len--;
    }
    g_cur_exc = (g_handled_len > 0) ? g_handled_stack[g_handled_len - 1] : NULL;
}
