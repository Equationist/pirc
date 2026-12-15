/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable C99 runtime support library for blaise-pir (Blaise -> PIR backend).
 * Matches upstream Blaise's exact ABI and memory layouts:
 *   - UTF-8 ARC string:   24-byte header before data ptr
 *                         [-24] Capacity:i64, [-16] pad:i32, [-12] RefCount:i32, [-8] Length:i64
 *   - Dynamic array:      32-byte header before element 0 ptr
 *                         [-32] pad:i64, [-24] ElemHook:ptr, [-16] pad:i32, [-12] RefCount:i32, [-8] Length:i64
 *   - Class instance:     16-byte header before user ptr (vtable ptr at [0])
 *                         [-16] RefCount:i32, [-12] pad:i32, [-8] Cleanup:ptr
 *   - TypeInfo (72B):     [0] ParentTI, [8] ImplList, [16] ClassNameStr, [24] PubMethods,
 *                         [32] TotalSize:i64, [40] FieldCleanup, [48] VTable,
 *                         [56] ClassAttrs, [64] MethodAttrs
 *   - Exception frame:    768-byte stack buffer; [0..383] jmp_buf, [384] exc, [392] prev
 *                         (on PPC64: [0..655] jmp_buf, [656] exc, [664] prev, matching pir_rt.c)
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

/* ------------------------------------------------------------------------- */
/* Layout constants (matching upstream Blaise runtime.*)                      */
/* ------------------------------------------------------------------------- */

#define STR_HDR_SIZE   24
#define STR_CAP_OFS   (-24)
#define STR_RC_OFS    (-12)
#define STR_LEN_OFS   (-8)

#define DA_HDR_SIZE    32
#define DA_HOOK_OFS   (-24)
#define DA_RC_OFS     (-12)
#define DA_LEN_OFS    (-8)

#define CLASS_HDR      16
#define CLASS_DYING    0x3FFFFFFF

typedef void (*TFieldCleanupProc)(void *self);
typedef void (*TDynElemHook)(void *data, int64_t count, int32_t retain);
typedef void *(*TAttrThunk)(void);
typedef void (*TRuntimeErrHook)(void);

/* ------------------------------------------------------------------------- */
/* Forward declarations                                                       */
/* ------------------------------------------------------------------------- */

void *_BlaiseGetMem(int64_t size);
void  _BlaiseFreeMem(void *ptr);
void *_BlaiseReallocMem(void *ptr, int64_t new_size);
void  _BlaiseMove(void *src, void *dst, int64_t n);
void  _BlaiseFillByte(void *dst, int64_t n, int32_t val);

void  _StringAddRef(void *ptr);
void  _StringRelease(void *ptr);
int64_t _StringLength(void *s);
int32_t _StringEquals(void *s1, void *s2);
void *_StringFromBuf(const char *buf, int64_t len);
void *_StringFromPChar(const char *p);

void  _DynArrayAddRef(void *ptr);
void  _DynArrayRelease(void *ptr);

void  _ClassAddRef(void *user_ptr);
void  _ClassRelease(void *user_ptr);
void  _WeakZeroSlots(void *target);

/* ------------------------------------------------------------------------- */
/* Atomics                                                                    */
/* ------------------------------------------------------------------------- */

int32_t _AtomicAddInt32(void *ptr, int32_t delta) {
    return __sync_fetch_and_add((volatile int32_t *)ptr, delta);
}

int32_t _AtomicSubInt32(void *ptr, int32_t delta) {
    return __sync_fetch_and_sub((volatile int32_t *)ptr, delta);
}

uint8_t _AtomicCASPtr(void *ptr, void *expected, void *new_val) {
    return __sync_bool_compare_and_swap((void *volatile *)ptr, expected, new_val) ? 1 : 0;
}

void *_AtomicXchgPtr(void *ptr, void *new_val) {
    void *old;
    do {
        old = *(void *volatile *)ptr;
    } while (!__sync_bool_compare_and_swap((void *volatile *)ptr, old, new_val));
    return old;
}

int64_t _AtomicAddInt64(void *ptr, int64_t delta) {
    return __sync_fetch_and_add((volatile int64_t *)ptr, delta);
}

/* ------------------------------------------------------------------------- */
/* Memory & initialization                                                    */
/* ------------------------------------------------------------------------- */

static int    g_argc = 0;
static char **g_argv = NULL;

void _SetArgs(int32_t argc, char **argv) {
    g_argc = (int)argc;
    g_argv = argv;
}

int32_t _ParamCount(void) {
    return g_argc > 0 ? (int32_t)(g_argc - 1) : 0;
}

void *_ParamStr(int32_t idx) {
    if (idx < 0 || idx >= g_argc || g_argv == NULL) return NULL;
    return _StringFromPChar(g_argv[idx]);
}

void _BlaiseInit(void) {
    /* Portable C runtime requires no special arena boot. */
}

void *_BlaiseGetMem(int64_t size) {
    if (size <= 0) size = 1;
    void *p = malloc((size_t)size);
    if (!p) {
        fprintf(stderr, "blaise-pir: out of memory (%lld bytes)\n", (long long)size);
        abort();
    }
    return p;
}

void _BlaiseFreeMem(void *ptr) {
    free(ptr);
}

void *_BlaiseReallocMem(void *ptr, int64_t new_size) {
    if (new_size <= 0) {
        free(ptr);
        return NULL;
    }
    void *p = realloc(ptr, (size_t)new_size);
    if (!p) {
        fprintf(stderr, "blaise-pir: out of memory in realloc (%lld bytes)\n", (long long)new_size);
        abort();
    }
    return p;
}

void _BlaiseMove(void *src, void *dst, int64_t n) {
    if (n <= 0 || src == NULL || dst == NULL) return;
    memmove(dst, src, (size_t)n);
}

void _BlaiseFillByte(void *dst, int64_t n, int32_t val) {
    if (n <= 0 || dst == NULL) return;
    memset(dst, val & 0xFF, (size_t)n);
}

void _ThreadVarArm(void *node) { (void)node; }
void _ThreadVarsRelease(void) {}
void _StaticSlotRegister(void *slot, void *release_fn) { (void)slot; (void)release_fn; }
void _StaticSlotsRelease(void) {}

/* ------------------------------------------------------------------------- */
/* UTF-8 ARC Strings                                                          */
/* ------------------------------------------------------------------------- */

static inline int64_t *str_cap_ptr(void *s) { return (int64_t *)((char *)s + STR_CAP_OFS); }
static inline int32_t *str_rc_ptr(void *s)  { return (int32_t *)((char *)s + STR_RC_OFS); }
static inline int64_t *str_len_ptr(void *s) { return (int64_t *)((char *)s + STR_LEN_OFS); }

static void *str_alloc(int64_t len) {
    if (len <= 0) return NULL;
    int64_t cap = len < 16 ? 16 : len;
    char *raw = (char *)_BlaiseGetMem(STR_HDR_SIZE + cap + 1);
    memset(raw, 0, STR_HDR_SIZE);
    char *data = raw + STR_HDR_SIZE;
    *str_cap_ptr(data) = cap;
    *str_rc_ptr(data)  = 1;
    *str_len_ptr(data) = len;
    data[len] = '\0';
    return data;
}

void *_StringFromBuf(const char *buf, int64_t len) {
    if (len <= 0 || buf == NULL) return NULL;
    char *data = (char *)str_alloc(len);
    memcpy(data, buf, (size_t)len);
    data[len] = '\0';
    return data;
}

void *_StringFromPChar(const char *p) {
    if (p == NULL || *p == '\0') return NULL;
    return _StringFromBuf(p, (int64_t)strlen(p));
}

void _StringAddRef(void *ptr) {
    if (ptr == NULL) return;
    int32_t *rc = str_rc_ptr(ptr);
    if (*rc < 0) return; /* immortal */
    _AtomicAddInt32(rc, 1);
}

void _StringRetain(void *ptr) {
    _StringAddRef(ptr);
}

void _StringRelease(void *ptr) {
    if (ptr == NULL) return;
    int32_t *rc = str_rc_ptr(ptr);
    if (*rc < 0) return; /* immortal */
    if (_AtomicSubInt32(rc, 1) == 1) {
        _BlaiseFreeMem((char *)ptr - STR_HDR_SIZE);
    }
}

int64_t _StringLength(void *s) {
    if (s == NULL) return 0;
    return *str_len_ptr(s);
}

void *_StringUnique(void *s) {
    if (s == NULL) return NULL;
    int32_t rc = *str_rc_ptr(s);
    if (rc == 1) return s;
    int64_t len = *str_len_ptr(s);
    void *copy = _StringFromBuf((const char *)s, len);
    _StringRelease(s);
    return copy;
}

void *_StringConcat(void *s1, void *s2) {
    int64_t l1 = _StringLength(s1);
    int64_t l2 = _StringLength(s2);
    if (l1 == 0 && l2 == 0) return NULL;
    if (l1 == 0) {
        return _StringFromBuf((const char *)s2, l2);
    }
    if (l2 == 0) {
        return _StringFromBuf((const char *)s1, l1);
    }
    char *out = (char *)str_alloc(l1 + l2);
    memcpy(out, s1, (size_t)l1);
    memcpy(out + l1, s2, (size_t)l2);
    out[l1 + l2] = '\0';
    return out;
}

int32_t _StringEquals(void *s1, void *s2) {
    if (s1 == s2) return 1;
    int64_t l1 = _StringLength(s1);
    int64_t l2 = _StringLength(s2);
    if (l1 != l2) return 0;
    if (l1 == 0) return 1;
    return memcmp(s1, s2, (size_t)l1) == 0 ? 1 : 0;
}

int32_t _StringCompare(void *s1, void *s2) {
    int64_t l1 = _StringLength(s1);
    int64_t l2 = _StringLength(s2);
    int64_t m = l1 < l2 ? l1 : l2;
    if (m > 0) {
        int c = memcmp(s1, s2, (size_t)m);
        if (c != 0) return c < 0 ? -1 : 1;
    }
    if (l1 < l2) return -1;
    if (l1 > l2) return 1;
    return 0;
}

int32_t _StringCompareText(void *s1, void *s2) {
    int64_t l1 = _StringLength(s1);
    int64_t l2 = _StringLength(s2);
    int64_t m = l1 < l2 ? l1 : l2;
    const unsigned char *a = (const unsigned char *)s1;
    const unsigned char *b = (const unsigned char *)s2;
    for (int64_t i = 0; i < m; ++i) {
        int ca = tolower(a[i]);
        int cb = tolower(b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (l1 < l2) return -1;
    if (l1 > l2) return 1;
    return 0;
}

int32_t _StringSameText(void *s1, void *s2) {
    return _StringCompareText(s1, s2) == 0 ? 1 : 0;
}

void *_StringCopy(void *s, int64_t from, int64_t count) {
    int64_t len = _StringLength(s);
    if (len == 0 || count <= 0) return NULL;
    if (from < 0) {
        count += from;
        from = 0;
    }
    if (from >= len || count <= 0) return NULL;
    if (count > len - from) count = len - from;
    return _StringFromBuf((const char *)s + from, count);
}

void *_StringDelete(void *s, int64_t idx, int64_t count) {
    int64_t len = _StringLength(s);
    if (len == 0 || count <= 0 || idx >= len) return s;
    if (idx < 0) {
        count += idx;
        idx = 0;
    }
    if (count <= 0) return s;
    if (count > len - idx) count = len - idx;
    int64_t new_len = len - count;
    void *out = NULL;
    if (new_len > 0) {
        char *buf = (char *)str_alloc(new_len);
        if (idx > 0) memcpy(buf, s, (size_t)idx);
        if (idx + count < len) memcpy(buf + idx, (const char *)s + idx + count, (size_t)(len - idx - count));
        buf[new_len] = '\0';
        out = buf;
    }
    _StringRelease(s);
    return out;
}

void *_StringSetLength(void *s, int64_t n) {
    if (n <= 0) {
        _StringRelease(s);
        return NULL;
    }
    int64_t old_len = _StringLength(s);
    char *out = (char *)str_alloc(n);
    int64_t copy_len = old_len < n ? old_len : n;
    if (copy_len > 0) memcpy(out, s, (size_t)copy_len);
    if (n > copy_len) memset(out + copy_len, 0, (size_t)(n - copy_len));
    out[n] = '\0';
    _StringRelease(s);
    return out;
}

int64_t _StringPosEx(void *sub, void *s, int64_t start_pos) {
    int64_t slen = _StringLength(s);
    int64_t nlen = _StringLength(sub);
    if (nlen == 0 || slen == 0 || nlen > slen) return -1;
    if (start_pos < 0) start_pos = 0;
    if (start_pos > slen - nlen) return -1;
    const char *hay = (const char *)s;
    const char *ndl = (const char *)sub;
    for (int64_t i = start_pos; i <= slen - nlen; ++i) {
        if (memcmp(hay + i, ndl, (size_t)nlen) == 0) return i;
    }
    return -1;
}

int64_t _StringPos(void *sub, void *s) {
    return _StringPosEx(sub, s, 0);
}

void *_StringUpperCase(void *s) {
    int64_t len = _StringLength(s);
    if (len == 0) return NULL;
    char *out = (char *)str_alloc(len);
    const unsigned char *in = (const unsigned char *)s;
    for (int64_t i = 0; i < len; ++i) out[i] = (char)toupper(in[i]);
    out[len] = '\0';
    return out;
}

void *_StringLowerCase(void *s) {
    int64_t len = _StringLength(s);
    if (len == 0) return NULL;
    char *out = (char *)str_alloc(len);
    const unsigned char *in = (const unsigned char *)s;
    for (int64_t i = 0; i < len; ++i) out[i] = (char)tolower(in[i]);
    out[len] = '\0';
    return out;
}

void *_StringTrim(void *s) {
    int64_t len = _StringLength(s);
    if (len == 0) return NULL;
    const unsigned char *p = (const unsigned char *)s;
    int64_t a = 0, b = len;
    while (a < b && p[a] <= 32) ++a;
    while (b > a && p[b - 1] <= 32) --b;
    return _StringFromBuf((const char *)p + a, b - a);
}

void *_IntToStr(int32_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId32, n);
    return _StringFromBuf(buf, len);
}

void *_Int64ToStr(int64_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId64, n);
    return _StringFromBuf(buf, len);
}

void *_UInt64ToStr(uint64_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRIu64, n);
    return _StringFromBuf(buf, len);
}

static TRuntimeErrHook g_conv_err_hook = NULL;
void _SetConvertErrorHook(void *hook) { g_conv_err_hook = (TRuntimeErrHook)hook; }

int32_t _StrToInt(void *s) {
    if (s == NULL) return 0;
    return (int32_t)strtol((const char *)s, NULL, 10);
}

int64_t _StrToInt64(void *s) {
    if (s == NULL) return 0;
    return (int64_t)strtoll((const char *)s, NULL, 10);
}

int32_t _StrToIntChecked(void *s) {
    if (s == NULL) {
        if (g_conv_err_hook) g_conv_err_hook();
        return 0;
    }
    char *end = NULL;
    long v = strtol((const char *)s, &end, 10);
    if (end == (const char *)s || *end != '\0') {
        if (g_conv_err_hook) g_conv_err_hook();
    }
    return (int32_t)v;
}

int64_t _StrToInt64Checked(void *s) {
    if (s == NULL) {
        if (g_conv_err_hook) g_conv_err_hook();
        return 0;
    }
    char *end = NULL;
    long long v = strtoll((const char *)s, &end, 10);
    if (end == (const char *)s || *end != '\0') {
        if (g_conv_err_hook) g_conv_err_hook();
    }
    return (int64_t)v;
}

void *_DoubleToStr(double v) {
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%.15g", v);
    return _StringFromBuf(buf, len);
}

void *_SingleToStr(float v) {
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%.7g", (double)v);
    return _StringFromBuf(buf, len);
}

double _StrToDouble(void *s) {
    if (s == NULL) return 0.0;
    return strtod((const char *)s, NULL);
}

void *_FormatFloatSpec(double v, int32_t spec, int32_t prec) {
    char sc;
    switch (spec) {
        case 'e': case 'E':
        case 'f': case 'F':
        case 'g': case 'G':
        case 'a': case 'A':
            sc = (char)spec;
            break;
        default:
            sc = 'g';
            break;
    }
    char fmt[32];
    char buf[128];
    if (prec >= 0) snprintf(fmt, sizeof(fmt), "%%.%d%c", (int)prec, sc);
    else           snprintf(fmt, sizeof(fmt), "%%%c", sc);
    int len = snprintf(buf, sizeof(buf), fmt, v);
    if (len < 0) return _StringFromBuf("", 0);
    if ((size_t)len < sizeof(buf)) return _StringFromBuf(buf, (int64_t)len);
    char *dyn = (char *)_BlaiseGetMem((int64_t)len + 1);
    int len2 = snprintf(dyn, (size_t)len + 1, fmt, v);
    void *res = _StringFromBuf(dyn, (len2 > 0 && len2 <= len) ? (int64_t)len2 : 0);
    _BlaiseFreeMem(dyn);
    return res;
}

int32_t _OrdAt(void *s, int64_t idx) {
    int64_t len = _StringLength(s);
    if (s == NULL || idx < 0 || idx >= len) return 0;
    return (int32_t)((const unsigned char *)s)[idx];
}

void *_Chr(int32_t n) {
    char c = (char)(n & 0xFF);
    return _StringFromBuf(&c, 1);
}

void *_UpCase(int32_t n) {
    char c = (char)toupper(n & 0xFF);
    return _StringFromBuf(&c, 1);
}

int64_t _Utf8DecodeAt(void *s, int64_t idx) {
    int64_t len = _StringLength(s);
    if (s == NULL || idx < 0 || idx >= len) return 0;
    const unsigned char *p = (const unsigned char *)s + idx;
    unsigned char b0 = p[0];
    uint32_t cp = b0;
    int64_t adv = 1;
    if ((b0 & 0x80) == 0) {
        cp = b0; adv = 1;
    } else if ((b0 & 0xE0) == 0xC0 && idx + 1 < len) {
        cp = ((uint32_t)(b0 & 0x1F) << 6) | (p[1] & 0x3F); adv = 2;
    } else if ((b0 & 0xF0) == 0xE0 && idx + 2 < len) {
        cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); adv = 3;
    } else if ((b0 & 0xF8) == 0xF0 && idx + 3 < len) {
        cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
             ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F); adv = 4;
    }
    return (adv << 32) | (int64_t)(cp & 0x1FFFFFu);
}

int64_t _Utf8CountCodePoints(void *data, int64_t len) {
    if (data == NULL || len <= 0) return 0;
    const unsigned char *p = (const unsigned char *)data;
    int64_t n = 0;
    for (int64_t i = 0; i < len; ++i) {
        if ((p[i] & 0xC0) != 0x80) ++n;
    }
    return n;
}

/* Format([args]) */
void *_StringFormatN(void *fmt_ptr, void *args_ptr, int32_t count) {
    if (fmt_ptr == NULL) return NULL;
    const char *fmt = (const char *)fmt_ptr;
    int64_t flen = _StringLength(fmt_ptr);
    const int64_t *args = (const int64_t *)args_ptr;
    size_t cap = (size_t)flen + 64;
    char *out = (char *)_BlaiseGetMem((int64_t)cap);
    size_t olen = 0;
    int32_t ai = 0;

    for (int64_t i = 0; i < flen; ) {
        if (fmt[i] != '%') {
            if (olen + 2 >= cap) { cap *= 2; out = (char *)_BlaiseReallocMem(out, (int64_t)cap); }
            out[olen++] = fmt[i++];
            continue;
        }
        ++i;
        if (i >= flen) break;
        if (fmt[i] == '%') {
            if (olen + 2 >= cap) { cap *= 2; out = (char *)_BlaiseReallocMem(out, (int64_t)cap); }
            out[olen++] = '%';
            ++i;
            continue;
        }
        int left = 0, width = 0, prec = -1;
        if (fmt[i] == '-') { left = 1; ++i; }
        while (i < flen && fmt[i] >= '0' && fmt[i] <= '9') {
            width = width * 10 + (fmt[i] - '0');
            ++i;
        }
        if (i < flen && fmt[i] == '.') {
            ++i;
            prec = 0;
            while (i < flen && fmt[i] >= '0' && fmt[i] <= '9') {
                prec = prec * 10 + (fmt[i] - '0');
                ++i;
            }
        }
        if (i >= flen) break;
        char spec = fmt[i++];
        char tmp[128];
        char *dyn_piece = NULL;
        const char *piece = tmp;
        size_t plen = 0;
        int64_t tag = (ai < count && args) ? args[ai * 2] : 0;
        int64_t val = (ai < count && args) ? args[ai * 2 + 1] : 0;
        ++ai;
        if (spec == 'd' || spec == 'D' || spec == 'u' || spec == 'x' || spec == 'X') {
            int n;
            if (spec == 'x') n = snprintf(tmp, sizeof(tmp), "%" PRIx64, (uint64_t)val);
            else if (spec == 'X') n = snprintf(tmp, sizeof(tmp), "%" PRIX64, (uint64_t)val);
            else if (spec == 'u') n = snprintf(tmp, sizeof(tmp), "%" PRIu64, (uint64_t)val);
            else n = snprintf(tmp, sizeof(tmp), "%" PRId64, val);
            if (n < 0) plen = 0;
            else if ((size_t)n >= sizeof(tmp)) plen = sizeof(tmp) - 1;
            else plen = (size_t)n;
        } else if (spec == 's' || spec == 'S') {
            void *sp = (void *)(uintptr_t)val;
            if (sp != NULL && tag == 1) {
                piece = (const char *)sp;
                plen = (size_t)_StringLength(sp);
            } else {
                piece = "";
                plen = 0;
            }
        } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' || spec == 'g' || spec == 'G') {
            double dv = 0.0;
            memcpy(&dv, &val, sizeof(double));
            char fspec[32];
            if (prec >= 0) snprintf(fspec, sizeof(fspec), "%%.%d%c", prec, spec);
            else snprintf(fspec, sizeof(fspec), "%%%c", spec);
            int n = snprintf(tmp, sizeof(tmp), fspec, dv);
            if (n < 0) {
                plen = 0;
            } else if ((size_t)n < sizeof(tmp)) {
                plen = (size_t)n;
            } else {
                dyn_piece = (char *)_BlaiseGetMem((int64_t)n + 1);
                int n2 = snprintf(dyn_piece, (size_t)n + 1, fspec, dv);
                piece = dyn_piece;
                plen = (n2 > 0 && n2 <= n) ? (size_t)n2 : 0;
            }
        } else {
            tmp[0] = spec; tmp[1] = '\0'; plen = 1;
        }
        size_t pad = (width > 0 && (size_t)width > plen) ? ((size_t)width - plen) : 0;
        while (olen + plen + pad + 2 >= cap) { cap *= 2; out = (char *)_BlaiseReallocMem(out, (int64_t)cap); }
        if (!left && pad > 0) { memset(out + olen, ' ', pad); olen += pad; }
        if (plen > 0) { memcpy(out + olen, piece, plen); olen += plen; }
        if (left && pad > 0) { memset(out + olen, ' ', pad); olen += pad; }
        if (dyn_piece != NULL) { _BlaiseFreeMem(dyn_piece); }
    }
    void *res = _StringFromBuf(out, (int64_t)olen);
    _BlaiseFreeMem(out);
    return res;
}

void *_StringFormatVarRecs(void *fmt_ptr, void *varrecs, int32_t count) {
    if (count <= 0 || varrecs == NULL) return _StringFormatN(fmt_ptr, NULL, 0);
    int64_t *pairs = (int64_t *)_BlaiseGetMem((int64_t)count * 16);
    const unsigned char *vr = (const unsigned char *)varrecs;
    for (int32_t i = 0; i < count; ++i) {
        uint8_t vtype = vr[i * 16];
        int64_t vval = 0;
        memcpy(&vval, vr + i * 16 + 8, 8);
        if (vtype == 3 || vtype == 11) { /* vtString / vtAnsiString */
            pairs[i * 2] = 1;
            pairs[i * 2 + 1] = vval;
        } else if (vtype == 2) { /* vtExtended / float */
            pairs[i * 2] = 2;
            pairs[i * 2 + 1] = vval;
        } else {
            pairs[i * 2] = 0;
            pairs[i * 2 + 1] = vval;
        }
    }
    void *res = _StringFormatN(fmt_ptr, pairs, count);
    _BlaiseFreeMem(pairs);
    return res;
}

/* File-path string helpers */
void *_ExtractFileName(void *path) {
    int64_t len = _StringLength(path);
    if (len == 0) return NULL;
    const char *p = (const char *)path;
    for (int64_t i = len - 1; i >= 0; --i) {
        if (p[i] == '/' || p[i] == '\\') return _StringFromBuf(p + i + 1, len - i - 1);
    }
    return _StringFromBuf(p, len);
}

void *_ExtractFilePath(void *path) {
    int64_t len = _StringLength(path);
    if (len == 0) return NULL;
    const char *p = (const char *)path;
    for (int64_t i = len - 1; i >= 0; --i) {
        if (p[i] == '/' || p[i] == '\\') return _StringFromBuf(p, i + 1);
    }
    return NULL;
}

void *_ExtractFileDir(void *path) {
    int64_t len = _StringLength(path);
    if (len == 0) return NULL;
    const char *p = (const char *)path;
    for (int64_t i = len - 1; i >= 0; --i) {
        if (p[i] == '/' || p[i] == '\\') return _StringFromBuf(p, i);
    }
    return NULL;
}

void *_ExtractFileExt(void *path) {
    int64_t len = _StringLength(path);
    if (len == 0) return NULL;
    const char *p = (const char *)path;
    for (int64_t i = len - 1; i >= 0; --i) {
        if (p[i] == '.') return _StringFromBuf(p + i, len - i);
        if (p[i] == '/' || p[i] == '\\') break;
    }
    return NULL;
}

void *_ChangeFileExt(void *path, void *ext) {
    int64_t len = _StringLength(path);
    int64_t elen = _StringLength(ext);
    const char *p = path ? (const char *)path : "";
    int64_t cut = len;
    for (int64_t i = len - 1; i >= 0; --i) {
        if (p[i] == '.') { cut = i; break; }
        if (p[i] == '/' || p[i] == '\\') break;
    }
    if (cut + elen == 0) return NULL;
    char *out = (char *)str_alloc(cut + elen);
    if (cut > 0) memcpy(out, p, (size_t)cut);
    if (elen > 0) memcpy(out + cut, ext, (size_t)elen);
    out[cut + elen] = '\0';
    return out;
}

void *_IncludeTrailingPathDelimiter(void *path) {
    int64_t len = _StringLength(path);
    if (len == 0) return _StringFromBuf("/", 1);
    const char *p = (const char *)path;
    if (p[len - 1] == '/') return _StringFromBuf(p, len);
    char *out = (char *)str_alloc(len + 1);
    memcpy(out, p, (size_t)len);
    out[len] = '/';
    out[len + 1] = '\0';
    return out;
}

void *_ExcludeTrailingPathDelimiter(void *path) {
    int64_t len = _StringLength(path);
    if (len == 0) return NULL;
    const char *p = (const char *)path;
    if (len > 1 && p[len - 1] == '/') return _StringFromBuf(p, len - 1);
    return _StringFromBuf(p, len);
}

/* ------------------------------------------------------------------------- */
/* Dynamic Arrays                                                             */
/* ------------------------------------------------------------------------- */

static inline TDynElemHook *da_hook_ptr(void *d) { return (TDynElemHook *)((char *)d + DA_HOOK_OFS); }
static inline int32_t      *da_rc_ptr(void *d)   { return (int32_t *)((char *)d + DA_RC_OFS); }
static inline int64_t      *da_len_ptr(void *d)  { return (int64_t *)((char *)d + DA_LEN_OFS); }

void _DynElemsString(void *data, int64_t count, int32_t retain) {
    void **elems = (void **)data;
    for (int64_t i = 0; i < count; ++i) {
        if (retain) _StringAddRef(elems[i]);
        else        _StringRelease(elems[i]);
    }
}

void _DynElemsClass(void *data, int64_t count, int32_t retain) {
    void **elems = (void **)data;
    for (int64_t i = 0; i < count; ++i) {
        if (retain) _ClassAddRef(elems[i]);
        else        _ClassRelease(elems[i]);
    }
}

void _DynElemsDynArray(void *data, int64_t count, int32_t retain) {
    void **elems = (void **)data;
    for (int64_t i = 0; i < count; ++i) {
        if (retain) _DynArrayAddRef(elems[i]);
        else        _DynArrayRelease(elems[i]);
    }
}

void _DynElemsIntf(void *data, int64_t count, int32_t retain) {
    void **elems = (void **)data;
    for (int64_t i = 0; i < count; ++i) {
        void *obj = elems[i * 2];
        if (retain) _ClassAddRef(obj);
        else        _ClassRelease(obj);
    }
}

void _DynElemsRefEnv(void *data, int64_t count, int32_t retain) {
    void **elems = (void **)data;
    for (int64_t i = 0; i < count; ++i) {
        void *env = elems[i * 2 + 1];
        if (retain) _ClassAddRef(env);
        else        _ClassRelease(env);
    }
}

void _DynArrayAddRef(void *ptr) {
    if (ptr == NULL) return;
    int32_t *rc = da_rc_ptr(ptr);
    if (*rc < 0) return;
    _AtomicAddInt32(rc, 1);
}

void _DynArrayRelease(void *ptr) {
    if (ptr == NULL) return;
    int32_t *rc = da_rc_ptr(ptr);
    if (*rc < 0) return;
    if (_AtomicSubInt32(rc, 1) == 1) {
        TDynElemHook hook = *da_hook_ptr(ptr);
        int64_t len = *da_len_ptr(ptr);
        if (hook && len > 0) hook(ptr, len, 0);
        _BlaiseFreeMem((char *)ptr - DA_HDR_SIZE);
    }
}

int64_t _DynArrayLength(void *ptr) {
    if (ptr == NULL) return 0;
    return *da_len_ptr(ptr);
}

static void *da_alloc(int64_t len, int32_t elem_size, TDynElemHook hook) {
    if (len <= 0) return NULL;
    int64_t bytes = DA_HDR_SIZE + len * (int64_t)elem_size;
    char *raw = (char *)_BlaiseGetMem(bytes);
    memset(raw, 0, (size_t)bytes);
    char *data = raw + DA_HDR_SIZE;
    *da_hook_ptr(data) = hook;
    *da_rc_ptr(data)   = 1;
    *da_len_ptr(data)  = len;
    return data;
}

void *_DynArraySetLengthM(void *ptr, int64_t new_len, int32_t elem_size, void *hook_p) {
    TDynElemHook hook = (TDynElemHook)hook_p;
    if (hook == NULL && ptr != NULL) hook = *da_hook_ptr(ptr);
    if (new_len <= 0) {
        _DynArrayRelease(ptr);
        return NULL;
    }
    int64_t old_len = _DynArrayLength(ptr);
    void *dst = da_alloc(new_len, elem_size, hook);
    int64_t copy_n = old_len < new_len ? old_len : new_len;
    if (copy_n > 0) {
        memcpy(dst, ptr, (size_t)(copy_n * (int64_t)elem_size));
        if (hook) hook(dst, copy_n, 1);
    }
    _DynArrayRelease(ptr);
    return dst;
}

void *_DynArraySetLength(void *ptr, int64_t new_len, int32_t elem_size) {
    return _DynArraySetLengthM(ptr, new_len, elem_size, NULL);
}

void *_DynArrayCopy(void *src, int64_t idx, int64_t count, int32_t elem_size, void *hook_p) {
    TDynElemHook hook = (TDynElemHook)hook_p;
    if (hook == NULL && src != NULL) hook = *da_hook_ptr(src);
    int64_t len = _DynArrayLength(src);
    if (len == 0 || count <= 0) return NULL;
    if (idx < 0) { count += idx; idx = 0; }
    if (idx >= len || count <= 0) return NULL;
    if (idx + count > len) count = len - idx;
    void *dst = da_alloc(count, elem_size, hook);
    memcpy(dst, (const char *)src + idx * (int64_t)elem_size, (size_t)(count * (int64_t)elem_size));
    if (hook) hook(dst, count, 1);
    return dst;
}

void *_DynArrayConcat(void *a, void *b, int32_t elem_size, void *hook_p) {
    TDynElemHook hook = (TDynElemHook)hook_p;
    if (hook == NULL && a != NULL) hook = *da_hook_ptr(a);
    if (hook == NULL && b != NULL) hook = *da_hook_ptr(b);
    int64_t la = _DynArrayLength(a);
    int64_t lb = _DynArrayLength(b);
    if (la + lb == 0) return NULL;
    void *dst = da_alloc(la + lb, elem_size, hook);
    if (la > 0) memcpy(dst, a, (size_t)(la * (int64_t)elem_size));
    if (lb > 0) memcpy((char *)dst + la * (int64_t)elem_size, b, (size_t)(lb * (int64_t)elem_size));
    if (hook) hook(dst, la + lb, 1);
    return dst;
}

void *_DynArrayDelete(void *ptr, int64_t idx, int64_t count, int32_t elem_size, void *hook_p) {
    TDynElemHook hook = (TDynElemHook)hook_p;
    if (hook == NULL && ptr != NULL) hook = *da_hook_ptr(ptr);
    int64_t len = _DynArrayLength(ptr);
    if (len == 0 || count <= 0 || idx >= len) return ptr;
    if (idx < 0) { count += idx; idx = 0; }
    if (count <= 0) return ptr;
    if (idx + count > len) count = len - idx;
    int64_t new_len = len - count;
    void *dst = NULL;
    if (new_len > 0) {
        dst = da_alloc(new_len, elem_size, hook);
        if (idx > 0) memcpy(dst, ptr, (size_t)(idx * (int64_t)elem_size));
        int64_t tail = len - (idx + count);
        if (tail > 0) {
            memcpy((char *)dst + idx * (int64_t)elem_size,
                   (const char *)ptr + (idx + count) * (int64_t)elem_size,
                   (size_t)(tail * (int64_t)elem_size));
        }
        if (hook) hook(dst, new_len, 1);
    }
    _DynArrayRelease(ptr);
    return dst;
}

void *_DynArrayInsert(void *ptr, void *src, int64_t idx, int32_t elem_size, void *hook_p) {
    TDynElemHook hook = (TDynElemHook)hook_p;
    if (hook == NULL && ptr != NULL) hook = *da_hook_ptr(ptr);
    if (hook == NULL && src != NULL) hook = *da_hook_ptr(src);
    int64_t len = _DynArrayLength(ptr);
    int64_t slen = _DynArrayLength(src);
    if (slen == 0) return ptr;
    if (idx < 0) idx = 0;
    if (idx > len) idx = len;
    void *dst = da_alloc(len + slen, elem_size, hook);
    if (idx > 0) memcpy(dst, ptr, (size_t)(idx * (int64_t)elem_size));
    memcpy((char *)dst + idx * (int64_t)elem_size, src, (size_t)(slen * (int64_t)elem_size));
    if (len - idx > 0) {
        memcpy((char *)dst + (idx + slen) * (int64_t)elem_size,
               (const char *)ptr + idx * (int64_t)elem_size,
               (size_t)((len - idx) * (int64_t)elem_size));
    }
    if (hook) hook(dst, len + slen, 1);
    _DynArrayRelease(ptr);
    return dst;
}

/* ------------------------------------------------------------------------- */
/* Weak references                                                            */
/* ------------------------------------------------------------------------- */

typedef struct WeakEntry {
    void **slot;
    void  *target;
} WeakEntry;

static WeakEntry *g_weak_tab = NULL;
static size_t     g_weak_len = 0;
static size_t     g_weak_cap = 0;

void _WeakClear(void *slot_p) {
    void **slot = (void **)slot_p;
    if (slot == NULL) return;
    *slot = NULL;
    for (size_t i = 0; i < g_weak_len; ) {
        if (g_weak_tab[i].slot == slot) {
            g_weak_tab[i] = g_weak_tab[--g_weak_len];
        } else {
            ++i;
        }
    }
}

void _WeakAssign(void *slot_p, void *new_target) {
    void **slot = (void **)slot_p;
    if (slot == NULL) return;
    _WeakClear(slot);
    *slot = new_target;
    if (new_target == NULL) return;
    if (g_weak_len == g_weak_cap) {
        g_weak_cap = g_weak_cap ? g_weak_cap * 2 : 32;
        g_weak_tab = (WeakEntry *)_BlaiseReallocMem(g_weak_tab, (int64_t)(g_weak_cap * sizeof(WeakEntry)));
    }
    g_weak_tab[g_weak_len].slot = slot;
    g_weak_tab[g_weak_len].target = new_target;
    g_weak_len++;
}

void _WeakZeroSlots(void *target) {
    if (target == NULL) return;
    for (size_t i = 0; i < g_weak_len; ) {
        if (g_weak_tab[i].target == target) {
            *(g_weak_tab[i].slot) = NULL;
            g_weak_tab[i] = g_weak_tab[--g_weak_len];
        } else {
            ++i;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Classes, ARC, TypeInfo, VTables, Interfaces & Attributes                   */
/* ------------------------------------------------------------------------- */

void *_ClassAlloc(int64_t size, void *cleanup) {
    int64_t total = size + CLASS_HDR;
    char *base = (char *)_BlaiseGetMem(total);
    memset(base, 0, (size_t)total);
    void **cleanup_slot = (void **)(base + 8);
    *cleanup_slot = cleanup;
    return base + CLASS_HDR;
}

void _ClassAddRef(void *user_ptr) {
    if (user_ptr == NULL) return;
    int32_t *rc = (int32_t *)((char *)user_ptr - CLASS_HDR);
    _AtomicAddInt32(rc, 1);
}

void _ClassRelease(void *user_ptr) {
    if (user_ptr == NULL) return;
    char *base = (char *)user_ptr - CLASS_HDR;
    int32_t *rc = (int32_t *)base;
    if (_AtomicSubInt32(rc, 1) == 1) {
        _WeakZeroSlots(user_ptr);
        *rc = CLASS_DYING;
        TFieldCleanupProc cleanup = *(TFieldCleanupProc *)(base + 8);
        if (cleanup != NULL) {
            cleanup(user_ptr);
        }
        _BlaiseFreeMem(base);
    }
}

void _ClassFree(void *user_ptr) {
    _ClassRelease(user_ptr);
}

void *_ClassCreate(void *tinfo) {
    if (tinfo == NULL) return NULL;
    int64_t size = *(int64_t *)((char *)tinfo + 32);
    void *cleanup = *(void **)((char *)tinfo + 40);
    void *vtable  = *(void **)((char *)tinfo + 48);
    void *user_ptr = _ClassAlloc(size, cleanup);
    *(void **)user_ptr = vtable;
    _ClassAddRef(user_ptr);
    return user_ptr;
}

void TObject_Destroy(void *self) { (void)self; }

void *TObject_ToString(void *self) {
    if (self == NULL) return _StringFromPChar("nil");
    void **vtable = *(void ***)self;
    if (vtable == NULL) return _StringFromPChar("TObject");
    void *ti = vtable[0];
    if (ti == NULL) return _StringFromPChar("TObject");
    void *cname = *(void **)((char *)ti + 16);
    if (cname == NULL) return _StringFromPChar("TObject");
    _StringAddRef(cname);
    return cname;
}

void TObject_AfterConstruction(void *self) { (void)self; }

void _CheckNil(void *obj) {
    if (obj == NULL) {
        fprintf(stderr, "Runtime error: nil object dereference\n");
        exit(210);
    }
}

void _AbstractMethodError(void) {
    fprintf(stderr, "Runtime error: abstract method called\n");
    exit(211);
}

int32_t _IsInstance(void *obj, void *target) {
    if (obj == NULL || target == NULL) return 0;
    void **vtable = *(void ***)obj;
    void *ti = vtable ? vtable[0] : NULL;
    while (ti != NULL) {
        if (ti == target) return 1;
        ti = *(void **)ti;
    }
    return 0;
}

uint8_t _InheritsFrom(void *child, void *parent) {
    if (child == NULL || parent == NULL) return 0;
    void *ti = child;
    while (ti != NULL) {
        if (ti == parent) return 1;
        ti = *(void **)ti;
    }
    return 0;
}

int32_t _ImplementsInterface(void *obj, void *intf_ti) {
    if (obj == NULL || intf_ti == NULL) return 0;
    void **vtable = *(void ***)obj;
    void *ti = vtable ? vtable[0] : NULL;
    while (ti != NULL) {
        void **impl = *(void ***)((char *)ti + 8);
        while (impl != NULL && impl[0] != NULL) {
            if (impl[0] == intf_ti) return 1;
            impl += 2;
        }
        ti = *(void **)ti;
    }
    return 0;
}

void *_GetItab(void *obj, void *intf_ti) {
    if (obj == NULL || intf_ti == NULL) return NULL;
    void **vtable = *(void ***)obj;
    void *ti = vtable ? vtable[0] : NULL;
    while (ti != NULL) {
        void **impl = *(void ***)((char *)ti + 8);
        while (impl != NULL && impl[0] != NULL) {
            if (impl[0] == intf_ti) return impl[1];
            impl += 2;
        }
        ti = *(void **)ti;
    }
    return NULL;
}

void *_MethodAddress(void *self, void *name) {
    if (self == NULL || name == NULL) return NULL;
    void **vtable = *(void ***)self;
    void *ti = vtable ? vtable[0] : NULL;
    while (ti != NULL) {
        void *pub = *(void **)((char *)ti + 24);
        if (pub != NULL) {
            int64_t cnt = *(int64_t *)pub;
            void **ent = (void **)((char *)pub + 8);
            for (int64_t i = 0; i < cnt; ++i) {
                if (_StringEquals(ent[i * 2], name)) return ent[i * 2 + 1];
            }
        }
        ti = *(void **)ti;
    }
    return NULL;
}

uint8_t _HasClassAttribute(void *class_ti, void *attr_ti) {
    if (class_ti == NULL || attr_ti == NULL) return 0;
    void *cur = class_ti;
    while (cur != NULL) {
        void *attrs = *(void **)((char *)cur + 56);
        if (attrs != NULL) {
            int64_t cnt = *(int64_t *)attrs;
            void **ent = (void **)((char *)attrs + 8);
            for (int64_t i = 0; i < cnt; ++i) {
                if (ent[i * 2] == attr_ti) return 1;
            }
        }
        cur = *(void **)cur;
    }
    return 0;
}

void *_GetClassAttribute(void *class_ti, void *attr_ti) {
    if (class_ti == NULL || attr_ti == NULL) return NULL;
    void *cur = class_ti;
    while (cur != NULL) {
        void *attrs = *(void **)((char *)cur + 56);
        if (attrs != NULL) {
            int64_t cnt = *(int64_t *)attrs;
            void **ent = (void **)((char *)attrs + 8);
            for (int64_t i = 0; i < cnt; ++i) {
                if (ent[i * 2] == attr_ti) {
                    TAttrThunk thunk = (TAttrThunk)ent[i * 2 + 1];
                    return thunk ? thunk() : NULL;
                }
            }
        }
        cur = *(void **)cur;
    }
    return NULL;
}

uint8_t _HasMethodAttribute(void *class_ti, void *name, void *attr_ti) {
    void *cur = class_ti;
    while (cur != NULL) {
        void *attrs = *(void **)((char *)cur + 64);
        if (attrs != NULL) {
            int64_t cnt = *(int64_t *)attrs;
            void **ent = (void **)((char *)attrs + 8);
            for (int64_t i = 0; i < cnt; ++i) {
                if (_StringEquals(ent[i * 3], name) && ent[i * 3 + 1] == attr_ti) return 1;
            }
        }
        cur = *(void **)cur;
    }
    return 0;
}

void *_GetMethodAttribute(void *class_ti, void *name, void *attr_ti) {
    void *cur = class_ti;
    while (cur != NULL) {
        void *attrs = *(void **)((char *)cur + 64);
        if (attrs != NULL) {
            int64_t cnt = *(int64_t *)attrs;
            void **ent = (void **)((char *)attrs + 8);
            for (int64_t i = 0; i < cnt; ++i) {
                if (_StringEquals(ent[i * 3], name) && ent[i * 3 + 1] == attr_ti) {
                    TAttrThunk thunk = (TAttrThunk)ent[i * 3 + 2];
                    return thunk ? thunk() : NULL;
                }
            }
        }
        cur = *(void **)cur;
    }
    return NULL;
}

int32_t _MethodAttributeCount(void *class_ti, void *name) {
    int32_t total = 0;
    void *cur = class_ti;
    while (cur != NULL) {
        void *attrs = *(void **)((char *)cur + 64);
        if (attrs != NULL) {
            int64_t cnt = *(int64_t *)attrs;
            void **ent = (void **)((char *)attrs + 8);
            for (int64_t i = 0; i < cnt; ++i) {
                if (_StringEquals(ent[i * 3], name)) total++;
            }
        }
        cur = *(void **)cur;
    }
    return total;
}

void *_GetMethodAttributeAt(void *class_ti, void *name, int32_t idx) {
    int32_t seen = 0;
    void *cur = class_ti;
    while (cur != NULL) {
        void *attrs = *(void **)((char *)cur + 64);
        if (attrs != NULL) {
            int64_t cnt = *(int64_t *)attrs;
            void **ent = (void **)((char *)attrs + 8);
            for (int64_t i = 0; i < cnt; ++i) {
                if (_StringEquals(ent[i * 3], name)) {
                    if (seen == idx) {
                        TAttrThunk thunk = (TAttrThunk)ent[i * 3 + 2];
                        return thunk ? thunk() : NULL;
                    }
                    seen++;
                }
            }
        }
        cur = *(void **)cur;
    }
    return NULL;
}

void _LeakTrackerEnable(void) {}
void _LeakTrackDynArray(void *ptr, int32_t is_new) { (void)ptr; (void)is_new; }
void _LeakTrackerRegister(void *p, void *cn, void *un, int64_t line) { (void)p; (void)cn; (void)un; (void)line; }
uint8_t _LeakTrackerSuspend(void) { return 0; }
void _LeakTrackerResume(uint8_t prev) { (void)prev; }
uint8_t _LeakTrackerIsEnabled(void) { return 0; }

/* ------------------------------------------------------------------------- */
/* Exceptions (portable jmp_buf at offset 0 of 768-byte BlaiseExcFrame)       */
/* ------------------------------------------------------------------------- */

#if defined(__powerpc64__)
#define EXC_OFS_OBJ   656
#define EXC_OFS_PREV  664
#else
#define EXC_OFS_OBJ   384
#define EXC_OFS_PREV  392
#endif

typedef char blaise_exc_jmpbuf_check[(sizeof(jmp_buf) <= EXC_OFS_OBJ) ? 1 : -1];

#if defined(_WIN32)
#define BLAISE_LONGJMP(jb, val) longjmp((jb), (val))
#else
#define BLAISE_LONGJMP(jb, val) _longjmp((jb), (val))
#endif

static __thread void *g_exc_top = NULL;
static __thread void *g_current_exc = NULL;
static TRuntimeErrHook g_div0_hook = NULL;
static TRuntimeErrHook g_cast_hook = NULL;
static TRuntimeErrHook g_range_hook = NULL;
static TRuntimeErrHook g_file_hook = NULL;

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

void *_ExcGetTop(void) { return g_exc_top; }
void  _ExcSetTop(void *f) { g_exc_top = f; }
void *_ExcGetCurrent(void) { return g_current_exc; }
void  _ExcSetCurrent(void *e) { g_current_exc = e; }
void *_CurrentException(void) { return g_current_exc; }

void *_CurrentExceptionMessage(void) {
    if (g_current_exc == NULL) return NULL;
    /* Exception.FMessage is the first field at offset +8 (after vtable at +0). */
    void *msg = *(void **)((char *)g_current_exc + 8);
    if (msg != NULL) _StringAddRef(msg);
    return msg;
}

void _Raise(void *obj) {
    if (obj != NULL) _ClassAddRef(obj);
    if (g_current_exc != NULL) _ClassRelease(g_current_exc);
    g_current_exc = obj;
    if (g_exc_top == NULL) {
        void *msg = _CurrentExceptionMessage();
        fprintf(stderr, "Unhandled exception");
        if (msg != NULL) {
            fprintf(stderr, ": %.*s", (int)_StringLength(msg), (const char *)msg);
            _StringRelease(msg);
        }
        fprintf(stderr, "\n");
        exit(1);
    }
    void *frame = g_exc_top;
    g_exc_top = *(void **)((char *)frame + EXC_OFS_PREV);
    *(void **)((char *)frame + EXC_OFS_OBJ) = obj;
    BLAISE_LONGJMP(*(jmp_buf *)frame, 1);
}

void _Reraise(void *exc) {
    if (exc == NULL) exc = g_current_exc;
    _Raise(exc);
}

void _SetRuntimeErrorHooks(void *div0, void *cast_err) {
    g_div0_hook = (TRuntimeErrHook)div0;
    g_cast_hook = (TRuntimeErrHook)cast_err;
}

void _SetRangeErrorHook(void *hook) { g_range_hook = (TRuntimeErrHook)hook; }
void _SetFileErrorHook(void *hook)  { g_file_hook  = (TRuntimeErrHook)hook; }

void _DivByZero(void) {
    if (g_div0_hook) g_div0_hook();
    fprintf(stderr, "Runtime error: division by zero\n");
    exit(200);
}

void _Raise_InvalidCast(void) {
    if (g_cast_hook) g_cast_hook();
    fprintf(stderr, "Runtime error: invalid typecast\n");
    exit(219);
}

void _Raise_RangeError(void) {
    if (g_range_hook) g_range_hook();
    fprintf(stderr, "Runtime error: range check error\n");
    exit(201);
}

void _UnwindInit(void *a, void *b) { (void)a; (void)b; }
int64_t _UnwindLastWalk(void) { return 0; }

/* ------------------------------------------------------------------------- */
/* Jumbo Sets (>64 elements)                                                  */
/* ------------------------------------------------------------------------- */

int32_t _SetIn(void *s, int32_t ord, int32_t nbytes) {
    if (s == NULL || nbytes <= 0 || ord < 0 || (ord >> 3) >= nbytes) return 0;
    const uint8_t *b = (const uint8_t *)s;
    return (b[ord >> 3] & (1u << (ord & 7))) ? 1 : 0;
}

void _SetInclude(void *s, int32_t ord, int32_t nbytes) {
    if (s == NULL || nbytes <= 0 || ord < 0 || (ord >> 3) >= nbytes) return;
    ((uint8_t *)s)[ord >> 3] |= (uint8_t)(1u << (ord & 7));
}

void _SetExclude(void *s, int32_t ord, int32_t nbytes) {
    if (s == NULL || nbytes <= 0 || ord < 0 || (ord >> 3) >= nbytes) return;
    ((uint8_t *)s)[ord >> 3] &= (uint8_t)~(1u << (ord & 7));
}

void _SetUnion(void *dest, void *a, void *b, int32_t nbytes) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < nbytes; ++i) d[i] = (uint8_t)(pa[i] | pb[i]);
}

void _SetInter(void *dest, void *a, void *b, int32_t nbytes) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < nbytes; ++i) d[i] = (uint8_t)(pa[i] & pb[i]);
}

void _SetDiff(void *dest, void *a, void *b, int32_t nbytes) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < nbytes; ++i) d[i] = (uint8_t)(pa[i] & ~pb[i]);
}

int32_t _SetEqual(void *a, void *b, int32_t nbytes) {
    return memcmp(a, b, (size_t)nbytes) == 0 ? 1 : 0;
}

int32_t _SetSubset(void *a, void *b, int32_t nbytes) {
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (int32_t i = 0; i < nbytes; ++i) {
        if ((pa[i] & ~pb[i]) != 0) return 0;
    }
    return 1;
}

void _SetCopy(void *dest, void *src, int32_t nbytes) {
    memcpy(dest, src, (size_t)nbytes);
}

/* ------------------------------------------------------------------------- */
/* Math                                                                       */
/* ------------------------------------------------------------------------- */

int32_t _AbsInt(int32_t n)   { return n < 0 ? (int32_t)(-(uint32_t)n) : n; }
int64_t _AbsInt64(int64_t n) { return n < 0 ? (int64_t)(-(uint64_t)n) : n; }
double  _BlaiseSin(double x) { return sin(x); }
double  _BlaiseCos(double x) { return cos(x); }
double  _BlaiseTan(double x) { return tan(x); }
double  _BlaiseArcSin(double x) { return asin(x); }
double  _BlaiseArcCos(double x) { return acos(x); }
double  _BlaiseArcTan(double x) { return atan(x); }
double  _BlaiseArcTan2(double y, double x) { return atan2(y, x); }
double  _BlaiseExp(double x) { return exp(x); }
double  _BlaiseExpm1(double x) { return expm1(x); }
double  _BlaiseLn(double x) { return log(x); }
double  _BlaiseLog2(double x) { return log2(x); }
double  _BlaiseLog10(double x) { return log10(x); }
double  _BlaisePow(double x, double y) { return pow(x, y); }
double  _BlaiseSinh(double x) { return sinh(x); }
double  _BlaiseCosh(double x) { return cosh(x); }
double  _BlaiseTanh(double x) { return tanh(x); }
double  _BlaiseSqrtD(double x) { return sqrt(x); }
double  _BlaiseFloorD(double x) { return floor(x); }
double  _BlaiseCeilD(double x) { return ceil(x); }
double  _BlaiseRoundD(double x) { return round(x); }
double  _BlaiseFabs(double x) { return fabs(x); }
double  _BlaiseScalbn(double x, int32_t n) { return scalbn(x, n); }
double  _BlaiseFMod(double x, double y) { return fmod(x, y); }

/* ------------------------------------------------------------------------- */
/* Console I/O & OS helpers                                                   */
/* ------------------------------------------------------------------------- */

static void write_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t w = write(fd, buf, len);
        if (w <= 0) break;
        buf += w;
        len -= (size_t)w;
    }
}

void _SysWriteStr(int32_t fd, void *s) {
    if (s == NULL) return;
    int64_t len = _StringLength(s);
    if (len > 0) write_all(fd, (const char *)s, (size_t)len);
}

void _SysWriteInt(int32_t fd, int32_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId32, n);
    if (len > 0) write_all(fd, buf, (size_t)len);
}

void _SysWriteInt64(int32_t fd, int64_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId64, n);
    if (len > 0) write_all(fd, buf, (size_t)len);
}

void _SysWriteUInt64(int32_t fd, uint64_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRIu64, n);
    if (len > 0) write_all(fd, buf, (size_t)len);
}

void _SysWriteDouble(int32_t fd, double v) {
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%.15g", v);
    if (len > 0) write_all(fd, buf, (size_t)len);
}

void _SysWriteSingle(int32_t fd, float v) {
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%.7g", (double)v);
    if (len > 0) write_all(fd, buf, (size_t)len);
}

void _SysWriteBool(int32_t fd, uint8_t b) {
    if (b) write_all(fd, "True", 4);
    else   write_all(fd, "False", 5);
}

void _SysWriteNewline(int32_t fd) {
    write_all(fd, "\n", 1);
}

void _Halt(int32_t code) {
    exit((int)code);
}

void _Sleep(int32_t ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

int32_t _GetProcessID(void) {
    return (int32_t)getpid();
}

void *_GetEnvVar(void *name) {
    if (name == NULL) return NULL;
    const char *v = getenv((const char *)name);
    return _StringFromPChar(v);
}

void *_GetCurrentDir(void) {
    char buf[4096];
    if (!getcwd(buf, sizeof(buf))) return NULL;
    return _StringFromPChar(buf);
}

int32_t _SetCurrentDir(void *path) {
    if (path == NULL) return 0;
    return chdir((const char *)path) == 0 ? 1 : 0;
}

void *_GetTempDir(void) {
    const char *t = getenv("TMPDIR");
    return _StringFromPChar(t && *t ? t : "/tmp");
}

int32_t _FileExists(void *path) {
    if (path == NULL) return 0;
    struct stat st;
    if (stat((const char *)path, &st) != 0) return 0;
    return S_ISREG(st.st_mode) ? 1 : 0;
}

int32_t _DirectoryExists(void *path) {
    if (path == NULL) return 0;
    struct stat st;
    if (stat((const char *)path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 1 : 0;
}

void _DeleteFile(void *path) {
    if (path != NULL) unlink((const char *)path);
}

int32_t _RenameFile(void *old_p, void *new_p) {
    if (!old_p || !new_p) return 0;
    return rename((const char *)old_p, (const char *)new_p) == 0 ? 1 : 0;
}

void *_ReadFile(void *path) {
    if (path == NULL) return NULL;
    FILE *f = fopen((const char *)path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    char *buf = (char *)str_alloc((int64_t)sz);
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    *str_len_ptr(buf) = (int64_t)rd;
    return buf;
}

void _WriteFile(void *path, void *content) {
    if (path == NULL) return;
    FILE *f = fopen((const char *)path, "wb");
    if (!f) return;
    int64_t len = _StringLength(content);
    if (len > 0) fwrite(content, 1, (size_t)len, f);
    fclose(f);
}

void _AppendFile(void *path, void *content) {
    if (path == NULL) return;
    FILE *f = fopen((const char *)path, "ab");
    if (!f) return;
    int64_t len = _StringLength(content);
    if (len > 0) fwrite(content, 1, (size_t)len, f);
    fclose(f);
}

int64_t _FileAge(void *path) {
    if (path == NULL) return -1;
    struct stat st;
    if (stat((const char *)path, &st) != 0) return -1;
    return (int64_t)st.st_mtime;
}

int32_t _ForceDirectories(void *path) {
    if (path == NULL) return 0;
    const char *p = (const char *)path;
    size_t len = strlen(p);
    char *tmp = (char *)_BlaiseGetMem((int64_t)len + 2);
    memcpy(tmp, p, len + 1);
    for (size_t i = 1; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    int ok = (mkdir(tmp, 0755) == 0 || errno == EEXIST) ? 1 : 0;
    _BlaiseFreeMem(tmp);
    return ok;
}

void _RemoveDir(void *path) {
    if (path != NULL) rmdir((const char *)path);
}

int32_t _Exec(void *cmd) {
    if (cmd == NULL) return -1;
    return (int32_t)system((const char *)cmd);
}

int32_t _FdOpenRead(void *path)   { return path ? open((const char *)path, O_RDONLY) : -1; }
int32_t _FdOpenWrite(void *path)  { return path ? open((const char *)path, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1; }
int32_t _FdOpenAppend(void *path) { return path ? open((const char *)path, O_WRONLY | O_CREAT | O_APPEND, 0644) : -1; }
int64_t _FdRead(int32_t fd, void *buf, int64_t n)  { return (int64_t)read(fd, buf, (size_t)n); }
int64_t _FdWrite(int32_t fd, void *buf, int64_t n) { return (int64_t)write(fd, buf, (size_t)n); }
int64_t _FdSeek(int32_t fd, int64_t off, int32_t orig) { return (int64_t)lseek(fd, (off_t)off, orig); }
int64_t _FdSize(int32_t fd) { struct stat st; return fstat(fd, &st) == 0 ? (int64_t)st.st_size : -1; }
void    _FdClose(int32_t fd) { if (fd >= 0) close(fd); }

extern char **environ;

void *_EnvVector(void) {
    return (void *)environ;
}

int32_t _IsTerminal(int32_t fd) {
    return isatty((int)fd) ? 1 : 0;
}

int32_t _RandomBytes(void *buf, int64_t count) {
    if (count <= 0) return 1;
    if (buf == NULL) return 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return 0;
    unsigned char *p = (unsigned char *)buf;
    int64_t left = count;
    while (left > 0) {
        ssize_t r = read(fd, p, (size_t)left);
        if (r <= 0) { close(fd); return 0; }
        p += r;
        left -= r;
    }
    close(fd);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Directory listing, symlinks, temp files, and subprocesses                 */
/* ------------------------------------------------------------------------- */

void *_ListDir(void *path);
void *_ReadLink(void *path);
void *_GetTempFileName(void);
void *_ProcessCreate(void);
void  _ProcessSetExe(void *h, void *exe);
void  _ProcessAddArg(void *h, void *arg);
void  _ProcessExecute(void *h);
int32_t _ProcessRunning(void *h);
void *_ProcessReadOutput(void *h);
void  _ProcessWaitOnExit(void *h);
int32_t _ProcessExitCode(void *h);
void  _ProcessFree(void *h);

void *_ListDir(void *path) {
    if (path == NULL) return NULL;
    DIR *dir = opendir((const char *)path);
    if (!dir) return NULL;
    size_t cap = 256;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) { closedir(dir); return NULL; }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *nm = ent->d_name;
        if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0) continue;
        size_t nlen = strlen(nm);
        size_t need = len + nlen + (len > 0 ? 1u : 0u) + 1u;
        if (need > cap) {
            while (cap < need) cap *= 2u;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); closedir(dir); return NULL; }
            buf = nb;
        }
        if (len > 0) buf[len++] = '\n';
        memcpy(buf + len, nm, nlen);
        len += nlen;
    }
    closedir(dir);
    void *res = len > 0 ? _StringFromBuf(buf, (int64_t)len) : NULL;
    free(buf);
    return res;
}

void *_ReadLink(void *path) {
    if (path == NULL) return NULL;
    char buf[4096];
    ssize_t n = readlink((const char *)path, buf, sizeof(buf) - 1);
    if (n <= 0) return NULL;
    return _StringFromBuf(buf, (int64_t)n);
}

void *_GetTempFileName(void) {
    static unsigned long seq = 0;
    const char *td = getenv("TMPDIR");
    if (!td || td[0] == '\0') td = "/tmp";
    size_t dlen = strlen(td);
    while (dlen > 1 && td[dlen - 1] == '/') dlen--;
    char buf[4096];
    int n = (dlen == 1 && td[0] == '/')
                ? snprintf(buf, sizeof(buf), "/blaise_%ld_%lu.tmp",
                           (long)getpid(), ++seq)
                : snprintf(buf, sizeof(buf), "%.*s/blaise_%ld_%lu.tmp",
                           (int)dlen, td, (long)getpid(), ++seq);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return NULL;
    return _StringFromBuf(buf, (int64_t)n);
}

typedef struct {
    char  *exe;
    char **args;
    size_t argc;
    size_t cap;
    pid_t  pid;
    int    out_fd;
    int    running;
    int    exit_code;
} BlaiseProcess;

void *_ProcessCreate(void) {
    BlaiseProcess *p = (BlaiseProcess *)calloc(1, sizeof(BlaiseProcess));
    if (!p) return NULL;
    p->pid = -1;
    p->out_fd = -1;
    p->exit_code = -1;
    return p;
}

void _ProcessSetExe(void *h, void *exe) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p) return;
    free(p->exe);
    p->exe = NULL;
    if (exe != NULL) {
        size_t n = strlen((const char *)exe);
        p->exe = (char *)malloc(n + 1);
        if (p->exe) memcpy(p->exe, exe, n + 1);
    }
}

void _ProcessAddArg(void *h, void *arg) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p) return;
    if (p->argc == p->cap) {
        size_t ncap = p->cap ? p->cap * 2u : 8u;
        char **na = (char **)realloc(p->args, ncap * sizeof(char *));
        if (!na) return;
        p->args = na;
        p->cap = ncap;
    }
    const char *s = arg ? (const char *)arg : "";
    size_t n = strlen(s);
    char *cp = (char *)malloc(n + 1);
    if (!cp) return;
    memcpy(cp, s, n + 1);
    p->args[p->argc++] = cp;
}

void _ProcessExecute(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || !p->exe) return;
    if (p->out_fd >= 0) {
        close(p->out_fd);
        p->out_fd = -1;
    }
    int pfd[2];
    if (pipe(pfd) != 0) return;
    char **argv = (char **)malloc((p->argc + 2u) * sizeof(char *));
    if (!argv) { close(pfd[0]); close(pfd[1]); return; }
    argv[0] = p->exe;
    for (size_t i = 0; i < p->argc; ++i) argv[i + 1] = p->args[i];
    argv[p->argc + 1] = NULL;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        execvp(p->exe, argv);
        _exit(127);
    }
    free(argv);
    close(pfd[1]);
    if (pid < 0) {
        close(pfd[0]);
        return;
    }
    p->pid = pid;
    p->out_fd = pfd[0];
    p->running = 1;
    p->exit_code = -1;
}

int32_t _ProcessRunning(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || !p->running || p->pid <= 0) return 0;
    int st = 0;
    pid_t r = waitpid(p->pid, &st, WNOHANG);
    if (r == p->pid) {
        p->running = 0;
        p->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        return 0;
    }
    return 1;
}

void *_ProcessReadOutput(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || p->out_fd < 0) return NULL;
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 4096u > cap) {
            cap *= 2u;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        ssize_t n = read(p->out_fd, buf + len, cap - len);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(p->out_fd);
    p->out_fd = -1;
    void *res = len > 0 ? _StringFromBuf(buf, (int64_t)len) : NULL;
    free(buf);
    return res;
}

void _ProcessWaitOnExit(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || p->pid <= 0) return;
    if (p->running) {
        int st = 0;
        if (waitpid(p->pid, &st, 0) == p->pid) {
            p->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        }
        p->running = 0;
    }
}

int32_t _ProcessExitCode(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    return p ? (int32_t)p->exit_code : -1;
}

void _ProcessFree(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p) return;
    if (p->out_fd >= 0) close(p->out_fd);
    free(p->exe);
    for (size_t i = 0; i < p->argc; ++i) free(p->args[i]);
    free(p->args);
    free(p);
}
