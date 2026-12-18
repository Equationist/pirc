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
#include <stdbool.h>

#include "../../common/pir_rt_common.h"
#include "../../../runtime/pir_os.h"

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
 * PAL-Backed I/O & OOM-Checked Allocation Helpers
 * ========================================================================= */

static void nim_write_fd(int32_t fd, const char *buf, int64_t len) {
    if (buf != NULL && len > 0) {
        (void)__pir_os_fd_write(fd, buf, len);
    }
}

static void nim_write_cstr(int32_t fd, const char *s) {
    if (s != NULL && s[0] != '\0') {
        (void)__pir_os_fd_write(fd, s, (int64_t)strlen(s));
    }
}

static void nim_oom_abort(const char *op, int64_t bytes) {
    char buf[128];
    int n = snprintf(buf, sizeof(buf),
                     "nim-pir: out of memory (%s %" PRId64 " bytes)\n",
                     op, bytes);
    if (n > 0) {
        int64_t wlen = (n < (int)sizeof(buf)) ? (int64_t)n : (int64_t)(sizeof(buf) - 1);
        nim_write_fd(PIR_FD_STDERR, buf, wlen);
    }
    __pir_os_abort();
}

static void *nim_os_xalloc(int64_t sz) {
    int64_t n = (sz > 0) ? sz : 1;
    void *p = __pir_os_alloc(n);
    if (!p) nim_oom_abort("alloc", n);
    return p;
}

static void *nim_os_xcalloc(int64_t count, int64_t sz) {
    int64_t c = (count > 0 && sz > 0) ? count : 1;
    int64_t s = (count > 0 && sz > 0) ? sz : 1;
    void *p = __pir_os_calloc(c, s);
    if (!p) nim_oom_abort("calloc", (c <= INT64_MAX / s) ? (c * s) : INT64_MAX);
    return p;
}

static void *nim_os_xrealloc(void *ptr, int64_t new_sz) {
    int64_t n = (new_sz > 0) ? new_sz : 1;
    void *p = __pir_os_realloc(ptr, n);
    if (!p) nim_oom_abort("realloc", n);
    return p;
}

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
    __pir_os_exit((int32_t)code);
}

void __nim_panic(const char *msg) {
    nim_write_cstr(PIR_FD_STDERR, "Error: ");
    nim_write_cstr(PIR_FD_STDERR, msg ? msg : "fatal error");
    nim_write_fd(PIR_FD_STDERR, "\n", 1);
    __pir_os_exit(1);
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
    return nim_os_xalloc(sz);
}

void *__nim_alloc0(int64_t sz) {
    return nim_os_xcalloc(1, sz);
}

void *__nim_realloc(void *p, int64_t old_sz, int64_t new_sz) {
    (void)old_sz;
    return nim_os_xrealloc(p, new_sz);
}

void __nim_dealloc(void *p) {
    __pir_os_free(p);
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
    NimStrPayload *p = (NimStrPayload *)nim_os_xalloc((int64_t)sizeof(int64_t) + cap + 1);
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
    if (!is_lit) __pir_os_free(s->p);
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
    if (!src || src->p == NULL) {
        dst->len = 0;
        dst->p   = NULL;
        return;
    }
    if (src->len <= 0) {
        int64_t raw_cap = src->p->cap;
        bool is_lit = (raw_cap & NIM_STR_LITERAL_FLAG) != 0;
        int64_t cur_cap = raw_cap & ~NIM_STR_LITERAL_FLAG;
        if (!is_lit && cur_cap > 0) {
            dst->p   = str_alloc_payload(cur_cap);
            dst->len = 0;
        } else {
            dst->len = 0;
            dst->p   = NULL;
        }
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
        if (tmp.p) __pir_os_free(tmp.p);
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
        nim_write_fd(PIR_FD_STDOUT, s->p->data, s->len);
    }
}

void __nim_echo_nl(void) {
    nim_write_fd(PIR_FD_STDOUT, "\n", 1);
    (void)__pir_os_fd_flush(PIR_FD_STDOUT);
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
    if (!f || f == stdout) {
        __nim_echo_str(s);
        return;
    }
    if (f == stderr) {
        if (s && s->len > 0 && s->p != NULL) {
            nim_write_fd(PIR_FD_STDERR, s->p->data, s->len);
        }
        return;
    }
    if (s && s->len > 0 && s->p != NULL) {
        fwrite(s->p->data, 1u, (size_t)s->len, f);
    }
}

void __nim_file_write_nl(FILE *f) {
    if (!f || f == stdout) {
        __nim_echo_nl();
        return;
    }
    if (f == stderr) {
        nim_write_fd(PIR_FD_STDERR, "\n", 1);
        (void)__pir_os_fd_flush(PIR_FD_STDERR);
        return;
    }
    fputc('\n', f);
    fflush(f);
}

void __nim_file_flush(FILE *f) {
    if (!f || f == stdout) {
        (void)__pir_os_fd_flush(PIR_FD_STDOUT);
        return;
    }
    if (f == stderr) {
        (void)__pir_os_fd_flush(PIR_FD_STDERR);
        return;
    }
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
    nim_write_cstr(PIR_FD_STDERR, "AssertionDefect: ");
    if (msg && msg->len > 0 && msg->p != NULL) {
        nim_write_fd(PIR_FD_STDERR, msg->p->data, msg->len);
    }
    nim_write_fd(PIR_FD_STDERR, "\n", 1);
    __pir_os_exit(1);
}

/* =========================================================================
 * Sequences (NimSeq)
 * ========================================================================= */

static NimSeqPayload *seq_alloc_payload(int64_t cap, int64_t elem_size) {
    if (cap < 4) cap = 4;
    if (elem_size < 1) elem_size = 1;
    if (cap > (INT64_MAX - (int64_t)sizeof(int64_t)) / elem_size) {
        nim_oom_abort("calloc", INT64_MAX);
    }
    int64_t bytes = (int64_t)sizeof(int64_t) + cap * elem_size;
    NimSeqPayload *p = (NimSeqPayload *)nim_os_xcalloc(1, bytes);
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
        __pir_os_free(s->p);
        s->p = np;
    } else if (new_len > s->len) {
        memset(s->p->data + (size_t)s->len * (size_t)elem_size, 0,
               (size_t)(new_len - s->len) * (size_t)elem_size);
    }
    s->len = new_len;
}

void __nim_seq_copy(NimSeq *dst, const NimSeq *src, int64_t elem_size) {
    if (dst == src) return;
    if (!src || src->p == NULL) {
        dst->len = 0;
        dst->p   = NULL;
        return;
    }
    if (elem_size < 1) elem_size = 1;
    if (src->len <= 0) {
        if (src->p->cap > 0) {
            dst->p   = seq_alloc_payload(src->p->cap, elem_size);
            dst->len = 0;
        } else {
            dst->len = 0;
            dst->p   = NULL;
        }
        return;
    }
    int64_t cap = (src->p->cap > src->len) ? src->p->cap : src->len;
    NimSeqPayload *np = seq_alloc_payload(cap, elem_size);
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
        __pir_os_free(s->p);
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
    return (uint8_t)pir_rt_bitset_in(s, idx, nbytes);
}

void __nim_set_incl(uint8_t *s, int64_t idx, int64_t nbytes) {
    pir_rt_bitset_incl(s, idx, nbytes);
}

void __nim_set_excl(uint8_t *s, int64_t idx, int64_t nbytes) {
    pir_rt_bitset_excl(s, idx, nbytes);
}

int64_t __nim_set_card(const uint8_t *s, int64_t nbytes) {
    return pir_rt_bitset_card(s, nbytes);
}

void __nim_set_union(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    pir_rt_bitset_union(dst, a, b, nbytes);
}

void __nim_set_inter(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    pir_rt_bitset_inter(dst, a, b, nbytes);
}

void __nim_set_diff(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    pir_rt_bitset_diff(dst, a, b, nbytes);
}

void __nim_set_symdiff(uint8_t *dst, const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    pir_rt_bitset_symdiff(dst, a, b, nbytes);
}

uint8_t __nim_set_eq(const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    return (uint8_t)pir_rt_bitset_eq(a, b, nbytes);
}

uint8_t __nim_set_le(const uint8_t *a, const uint8_t *b, int64_t nbytes) {
    return (uint8_t)pir_rt_bitset_le(a, b, nbytes);
}

/* =========================================================================
 * Exceptions (setjmp/longjmp frame stack compatible with __pir_setjmp)
 * ========================================================================= */

typedef struct NimExcFrame {
    struct NimExcFrame *prev;
    uint64_t            handled_depth;
    union {
        jmp_buf  jb;
        uint64_t pad[752u / sizeof(uint64_t)];
    } jb_u;
} NimExcFrame;

typedef char nim_exc_frame_size_check[(sizeof(NimExcFrame) <= 768u) ? 1 : -1];
PIR_RT_EXC_ASSERT_JMPBUF_FITS(nim, 752u);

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
        PIR_RT_LONGJMP(top->jb_u.jb, 1);
    }
    const char *ename = (exc && exc->m_type && exc->m_type->name) ? exc->m_type->name : "Exception";
    const char *emsg  = exc ? __nim_str_cstr(&exc->msg) : "";
    nim_write_cstr(PIR_FD_STDERR, "Error: unhandled exception: ");
    nim_write_cstr(PIR_FD_STDERR, emsg);
    nim_write_cstr(PIR_FD_STDERR, " [");
    nim_write_cstr(PIR_FD_STDERR, ename);
    nim_write_cstr(PIR_FD_STDERR, "]\n");
    __pir_os_exit(1);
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
        NimExcObj **ns = (NimExcObj **)nim_os_xrealloc(g_handled_stack, (int64_t)(ncap * sizeof(NimExcObj *)));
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
