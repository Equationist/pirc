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

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../common/pir_rt_common.h"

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
typedef void (*TConvertErrHook)(void *s);
typedef void *(*TExcMessageHook)(void *obj);
typedef void (*TProgramTeardownProc)(void);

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

static void write_all(int32_t fd, const char *buf, int64_t len) {
    while (len > 0) {
        int64_t w = __pir_os_fd_write(fd, buf, len);
        if (w <= 0) break;
        buf += w;
        len -= w;
    }
}

static void write_err_cstr(const char *s) {
    if (s != NULL) {
        size_t n = strlen(s);
        if (n > 0) write_all(PIR_FD_STDERR, s, (int64_t)n);
    }
}

static void *blaise_xalloc(int64_t n) {
    int64_t req = n > 0 ? n : 1;
    void *p = __pir_os_alloc(req);
    if (!p) {
        char msg[96];
        int len = snprintf(msg, sizeof(msg),
                           "blaise-pir: out of memory (alloc %" PRId64 " bytes)\n", n);
        if (len > 0) write_all(PIR_FD_STDERR, msg, (int64_t)len);
        __pir_os_abort();
    }
    return p;
}

static void *blaise_xcalloc(int64_t count, int64_t sz) {
    int64_t c = (count > 0 && sz > 0) ? count : 1;
    int64_t s = (count > 0 && sz > 0) ? sz : 1;
    void *p = __pir_os_calloc(c, s);
    if (!p) {
        char msg[96];
        int len = snprintf(msg, sizeof(msg),
                           "blaise-pir: out of memory (calloc %" PRId64 " x %" PRId64 ")\n",
                           count, sz);
        if (len > 0) write_all(PIR_FD_STDERR, msg, (int64_t)len);
        __pir_os_abort();
    }
    return p;
}

static void *blaise_xrealloc(void *ptr, int64_t n) {
    int64_t req = n > 0 ? n : 1;
    void *p = __pir_os_realloc(ptr, req);
    if (!p) {
        char msg[96];
        int len = snprintf(msg, sizeof(msg),
                           "blaise-pir: out of memory (realloc %" PRId64 " bytes)\n", n);
        if (len > 0) write_all(PIR_FD_STDERR, msg, (int64_t)len);
        __pir_os_abort();
    }
    return p;
}

void *_BlaiseGetMem(int64_t size) {
    return blaise_xalloc(size);
}

void _BlaiseFreeMem(void *ptr) {
    __pir_os_free(ptr);
}

void *_BlaiseReallocMem(void *ptr, int64_t new_size) {
    if (new_size <= 0) {
        __pir_os_free(ptr);
        return NULL;
    }
    return blaise_xrealloc(ptr, new_size);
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
    *str_rc_ptr(data)  = 0; /* unowned, matching upstream StrAlloc contract */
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
    if (_AtomicSubInt32(rc, 1) <= 1) {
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
    if (copy != NULL) *str_rc_ptr(copy) = 1; /* caller's slot owns this ref */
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
    if (from < 0) from = 0;
    if (len == 0 || from >= len || count == 0) return NULL;
    if (count < 0 || count > len - from) count = len - from;
    return _StringFromBuf((const char *)s + from, count);
}

void *_StringDelete(void *s, int64_t idx, int64_t count) {
    int64_t len = _StringLength(s);
    if (len == 0 || count <= 0 || idx < 0 || idx >= len) {
        return len > 0 ? _StringFromBuf((const char *)s, len) : NULL;
    }
    if (count > len - idx) count = len - idx;
    int64_t new_len = len - count;
    if (new_len <= 0) return NULL;
    char *buf = (char *)str_alloc(new_len);
    if (idx > 0) memcpy(buf, s, (size_t)idx);
    if (idx + count < len) memcpy(buf + idx, (const char *)s + idx + count, (size_t)(len - idx - count));
    buf[new_len] = '\0';
    return buf;
}

void *_StringSetLength(void *s, int64_t n) {
    if (n <= 0) return NULL;
    int64_t old_len = _StringLength(s);
    char *out = (char *)str_alloc(n);
    int64_t copy_len = old_len < n ? old_len : n;
    if (copy_len > 0) memcpy(out, s, (size_t)copy_len);
    if (n > copy_len) memset(out + copy_len, 0, (size_t)(n - copy_len));
    out[n] = '\0';
    return out;
}

int64_t _StringPosEx(void *sub, void *s, int64_t start_pos) {
    int64_t slen = _StringLength(s);
    int64_t nlen = _StringLength(sub);
    if (nlen == 0) return 0;
    if (slen == 0 || nlen > slen) return -1;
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

static TConvertErrHook g_conv_err_hook = NULL;
void _SetConvertErrorHook(void *hook) { g_conv_err_hook = (TConvertErrHook)hook; }

uint8_t _ParseWholeInt(void *s, int32_t abits, uint8_t aunsigned, uint64_t *avalue) {
    if (avalue != NULL) *avalue = 0;
    int64_t len = _StringLength(s);
    if (len == 0 || s == NULL || abits <= 0) return 0;
    const unsigned char *data = (const unsigned char *)s;
    int64_t i = 0;
    int neg = 0;
    if (data[0] == '-') {
        if (aunsigned) return 0;
        neg = 1;
        i = 1;
    } else if (data[0] == '+') {
        i = 1;
    }
    uint64_t base = 10u;
    if (i < len && data[i] == '$') {
        base = 16u;
        i++;
    } else if (i + 1 < len && data[i] == '0' && (data[i + 1] == 'x' || data[i + 1] == 'X')) {
        base = 16u;
        i += 2;
    }
    if (i >= len) return 0;
    uint64_t mask = (abits >= 64) ? UINT64_MAX : ((UINT64_C(1) << abits) - UINT64_C(1));
    uint64_t limit;
    if (base == 16u || aunsigned) {
        limit = mask;
    } else if (neg) {
        limit = UINT64_C(1) << (abits - 1);
    } else {
        limit = (UINT64_C(1) << (abits - 1)) - UINT64_C(1);
    }
    uint64_t mag = 0u;
    while (i < len) {
        unsigned char c = data[i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (base == 16u && c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else if (base == 16u && c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else return 0;
        if (mag > (limit - d) / base) return 0;
        mag = mag * base + d;
        i++;
    }
    if (base == 16u && !aunsigned && abits < 64 && (((mag >> (abits - 1)) & UINT64_C(1)) == UINT64_C(1))) {
        mag |= ~mask;
    }
    if (neg) mag = (uint64_t)0 - mag;
    if (avalue != NULL) *avalue = mag;
    return 1;
}

int32_t _StrToInt(void *s) {
    if (s == NULL) return 0;
    return (int32_t)strtol((const char *)s, NULL, 10);
}

int64_t _StrToInt64(void *s) {
    if (s == NULL) return 0;
    return (int64_t)strtoll((const char *)s, NULL, 10);
}

int32_t _StrToIntChecked(void *s) {
    uint64_t v = 0;
    if (_ParseWholeInt(s, 32, 0, &v)) return (int32_t)v;
    if (g_conv_err_hook) g_conv_err_hook(s);
    return _StrToInt(s);
}

int64_t _StrToInt64Checked(void *s) {
    uint64_t v = 0;
    if (_ParseWholeInt(s, 64, 0, &v)) return (int64_t)v;
    if (g_conv_err_hook) g_conv_err_hook(s);
    return _StrToInt64(s);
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
        if (spec == 'd' || spec == 'D' || spec == 'u' || spec == 'U' || spec == 'x' || spec == 'X') {
            int n;
            /* Blaise / FPC Format: both %x and %X emit upper-case hex digits. */
            if (spec == 'x' || spec == 'X') n = snprintf(tmp, sizeof(tmp), "%" PRIX64, (uint64_t)val);
            else if (spec == 'u' || spec == 'U') n = snprintf(tmp, sizeof(tmp), "%" PRIu64, (uint64_t)val);
            else n = snprintf(tmp, sizeof(tmp), "%" PRId64, val);
            if (n < 0) plen = 0;
            else if ((size_t)n >= sizeof(tmp)) plen = sizeof(tmp) - 1;
            else plen = (size_t)n;
            /* Precision on integer conversions = minimum digit count, zero-padded after sign */
            if (prec > 0 && plen > 0) {
                size_t sign = (tmp[0] == '-') ? 1u : 0u;
                size_t digits = plen - sign;
                if ((size_t)prec > digits) {
                    size_t zpad = (size_t)prec - digits;
                    size_t new_len = plen + zpad;
                    if (new_len < sizeof(tmp)) {
                        memmove(tmp + sign + zpad, tmp + sign, digits + 1u);
                        memset(tmp + sign, '0', zpad);
                        plen = new_len;
                    } else {
                        dyn_piece = (char *)_BlaiseGetMem((int64_t)new_len + 1);
                        if (sign) dyn_piece[0] = tmp[0];
                        memset(dyn_piece + sign, '0', zpad);
                        memcpy(dyn_piece + sign + zpad, tmp + sign, digits + 1u);
                        piece = dyn_piece;
                        plen = new_len;
                    }
                }
            }
        } else if (spec == 's' || spec == 'S') {
            void *sp = (void *)(uintptr_t)val;
            if (sp != NULL && tag == 1) {
                piece = (const char *)sp;
                plen = (size_t)_StringLength(sp);
                if (prec >= 0 && (size_t)prec < plen) plen = (size_t)prec;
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
        /* Match upstream uSymbolTable.pas vt* constants:
           vtInteger(0), vtBoolean(1), vtExtended(3, boxed double*),
           vtPointer(5), vtObject(7), vtInt64(16), vtAnsiString(20), vtEnum(24). */
        if (vtype == 3) { /* vtExtended (boxed double ptr) */
            pairs[i * 2] = 2;
            const int64_t *dp = (const int64_t *)(uintptr_t)vval;
            pairs[i * 2 + 1] = dp ? *dp : 0;
        } else if (vtype == 20 || vtype == 5 || vtype == 7) { /* vtAnsiString / vtPointer / vtObject */
            pairs[i * 2] = 1;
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
    if (self == NULL) {
        void *s = _StringFromPChar("nil");
        _StringAddRef(s);
        return s;
    }
    void **vtable = *(void ***)self;
    if (vtable == NULL) {
        void *s = _StringFromPChar("TObject");
        _StringAddRef(s);
        return s;
    }
    void *ti = vtable[0];
    if (ti == NULL) {
        void *s = _StringFromPChar("TObject");
        _StringAddRef(s);
        return s;
    }
    void *cname = *(void **)((char *)ti + 16);
    if (cname == NULL) {
        void *s = _StringFromPChar("TObject");
        _StringAddRef(s);
        return s;
    }
    _StringAddRef(cname);
    return cname;
}

void TObject_AfterConstruction(void *self) { (void)self; }

void _CheckNil(void *obj) {
    if (obj == NULL) {
        write_err_cstr("Runtime error: nil object dereference\n");
        __pir_os_exit(210);
    }
}

void _AbstractMethodError(void) {
    write_err_cstr("Runtime error: abstract method called\n");
    __pir_os_exit(211);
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
            for (void *it = impl[0]; it != NULL; it = *(void **)it) {
                if (it == intf_ti) return 1;
            }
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
            for (void *it = impl[0]; it != NULL; it = *(void **)it) {
                if (it == intf_ti) return impl[1];
            }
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
void _LeakTrackString(void *ptr, int32_t is_new) { (void)ptr; (void)is_new; }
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

PIR_RT_EXC_ASSERT_JMPBUF_FITS(blaise, EXC_OFS_OBJ);

static __thread void *g_exc_top = NULL;
static __thread void *g_current_exc = NULL;
static TRuntimeErrHook g_div0_hook = NULL;
static TRuntimeErrHook g_cast_hook = NULL;
static TRuntimeErrHook g_range_hook = NULL;
static TRuntimeErrHook g_file_hook = NULL;
static TExcMessageHook g_exc_message_hook = NULL;
static void *g_program_teardown = NULL;

void _RuntimeError(int32_t code, void *msg) {
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "Runtime error %" PRId32 ": ", code);
    if (hlen > 0) write_all(PIR_FD_STDERR, hdr, (int64_t)hlen);
    if (msg != NULL) {
        int64_t len = _StringLength(msg);
        if (len > 0) write_all(PIR_FD_STDERR, (const char *)msg, len);
    }
    write_all(PIR_FD_STDERR, "\n", 1);
    __pir_os_exit(code);
}

void _SetProgramTeardown(void *teardown) {
    g_program_teardown = teardown;
}

void _RunProgramTeardown(void) {
    void *p = _AtomicXchgPtr(&g_program_teardown, NULL);
    if (p != NULL) {
        TProgramTeardownProc fn = (TProgramTeardownProc)p;
        fn();
    }
}

void _HaltProgram(int32_t code) {
    _RunProgramTeardown();
    __pir_os_exit(code);
}

void _SetExceptionMessageHook(void *hook) {
    g_exc_message_hook = (TExcMessageHook)hook;
}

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
    /* Exception.FMessage is the first field at offset +8 (after vtable at +0);
       returned borrowed (matching upstream runtime.exc.pas). */
    return *(void **)((char *)g_current_exc + 8);
}

void _Raise(void *obj) {
    /* g_current_exc is a non-owning pointer to the in-flight exception
       (matching upstream runtime.exc.pas); the caller's single +1 reference
       transfers directly to the catching try..except / try..finally handler. */
    g_current_exc = obj;
    if (g_exc_top == NULL) {
        write_err_cstr("Runtime error 217: unhandled exception");
        if (obj != NULL) {
            void **vt = *(void ***)obj;
            void *ti = vt ? vt[0] : NULL;
            void *cname = ti ? *(void **)((char *)ti + 16) : NULL;
            if (cname != NULL) {
                int64_t clen = _StringLength(cname);
                if (clen > 0) {
                    write_all(PIR_FD_STDERR, " ", 1);
                    write_all(PIR_FD_STDERR, (const char *)cname, clen);
                }
            }
            void *msg = g_exc_message_hook ? g_exc_message_hook(obj) : _CurrentExceptionMessage();
            if (msg != NULL) {
                int64_t mlen = _StringLength(msg);
                if (mlen > 0) {
                    write_all(PIR_FD_STDERR, ": ", 2);
                    write_all(PIR_FD_STDERR, (const char *)msg, mlen);
                }
            }
        }
        write_all(PIR_FD_STDERR, "\n", 1);
        __pir_os_exit(217);
    }
    void *frame = g_exc_top;
    g_exc_top = *(void **)((char *)frame + EXC_OFS_PREV);
    *(void **)((char *)frame + EXC_OFS_OBJ) = obj;
    PIR_RT_LONGJMP(*(jmp_buf *)frame, 1);
}

void _Reraise(void *exc) {
    if (exc == NULL) {
        exc = g_current_exc;
        if (exc != NULL) _ClassAddRef(exc);
    }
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
    write_err_cstr("Runtime error: division by zero\n");
    __pir_os_exit(200);
}

void _Raise_InvalidCast(void) {
    if (g_cast_hook) g_cast_hook();
    write_err_cstr("Runtime error: invalid typecast\n");
    __pir_os_exit(219);
}

void _Raise_RangeError(void) {
    if (g_range_hook) g_range_hook();
    write_err_cstr("Runtime error: range check error\n");
    __pir_os_exit(201);
}

void _UnwindInit(void *a, void *b) { (void)a; (void)b; }
int64_t _UnwindLastWalk(void) { return 0; }

/* ------------------------------------------------------------------------- */
/* Jumbo Sets (>64 elements)                                                  */
/* ------------------------------------------------------------------------- */

int32_t _SetIn(void *s, int32_t ord, int32_t nbytes) {
    return (int32_t)pir_rt_bitset_in(s, (int64_t)ord, (int64_t)nbytes);
}

void _SetInclude(void *s, int32_t ord, int32_t nbytes) {
    pir_rt_bitset_incl(s, (int64_t)ord, (int64_t)nbytes);
}

void _SetExclude(void *s, int32_t ord, int32_t nbytes) {
    pir_rt_bitset_excl(s, (int64_t)ord, (int64_t)nbytes);
}

void _SetUnion(void *dest, void *a, void *b, int32_t nbytes) {
    pir_rt_bitset_union(dest, a, b, (int64_t)nbytes);
}

void _SetInter(void *dest, void *a, void *b, int32_t nbytes) {
    pir_rt_bitset_inter(dest, a, b, (int64_t)nbytes);
}

void _SetDiff(void *dest, void *a, void *b, int32_t nbytes) {
    pir_rt_bitset_diff(dest, a, b, (int64_t)nbytes);
}

int32_t _SetEqual(void *a, void *b, int32_t nbytes) {
    return (int32_t)pir_rt_bitset_eq(a, b, (int64_t)nbytes);
}

int32_t _SetSubset(void *a, void *b, int32_t nbytes) {
    return (int32_t)pir_rt_bitset_le(a, b, (int64_t)nbytes);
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
double  _BlaiseRoundD(double x) { return rint(x); }
double  _BlaiseFabs(double x) { return fabs(x); }
double  _BlaiseScalbn(double x, int32_t n) { return scalbn(x, n); }
double  _BlaiseFMod(double x, double y) { return fmod(x, y); }

/* ------------------------------------------------------------------------- */
/* Console I/O & PAL-backed OS helpers                                       */
/* ------------------------------------------------------------------------- */

void _SysWriteStr(int32_t fd, void *s) {
    if (s == NULL) return;
    int64_t len = _StringLength(s);
    if (len > 0) write_all(fd, (const char *)s, len);
}

void _SysWriteInt(int32_t fd, int32_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId32, n);
    if (len > 0) write_all(fd, buf, (int64_t)len);
}

void _SysWriteInt64(int32_t fd, int64_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId64, n);
    if (len > 0) write_all(fd, buf, (int64_t)len);
}

void _SysWriteUInt64(int32_t fd, uint64_t n) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRIu64, n);
    if (len > 0) write_all(fd, buf, (int64_t)len);
}

void _SysWriteDouble(int32_t fd, double v) {
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%.15g", v);
    if (len > 0) write_all(fd, buf, (int64_t)len);
}

void _SysWriteSingle(int32_t fd, float v) {
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%.7g", (double)v);
    if (len > 0) write_all(fd, buf, (int64_t)len);
}

void _SysWriteBool(int32_t fd, uint8_t b) {
    if (b) write_all(fd, "True", 4);
    else   write_all(fd, "False", 5);
}

void _SysWriteNewline(int32_t fd) {
    write_all(fd, "\n", 1);
}

void _Halt(int32_t code) {
    _HaltProgram(code);
}

void _Sleep(int32_t ms) {
    if (ms <= 0) return;
    __pir_os_sleep_ns((int64_t)ms * 1000000LL);
}

int32_t _GetProcessID(void) {
    return __pir_os_getpid();
}

void *_GetEnvVar(void *name) {
    if (name == NULL) return NULL;
    char buf[4096];
    int64_t n = __pir_os_getenv((const char *)name, buf, (int64_t)sizeof(buf));
    if (n <= 0) return NULL;
    if (n < (int64_t)sizeof(buf)) return _StringFromBuf(buf, n);
    char *dyn = (char *)__pir_os_alloc(n + 1);
    if (!dyn) return NULL;
    int64_t n2 = __pir_os_getenv((const char *)name, dyn, n + 1);
    void *res = (n2 > 0) ? _StringFromBuf(dyn, n2 < n ? n2 : n) : NULL;
    __pir_os_free(dyn);
    return res;
}

void *_GetCurrentDir(void) {
    char buf[4096];
    int32_t n = __pir_os_getcwd(buf, (int64_t)sizeof(buf));
    if (n >= 0) return _StringFromBuf(buf, (int64_t)n);
    if (n != PIR_ERR_RANGE) return NULL;
    for (int64_t cap = 8192; cap <= 65536; cap *= 2) {
        char *dyn = (char *)__pir_os_alloc(cap);
        if (!dyn) return NULL;
        n = __pir_os_getcwd(dyn, cap);
        if (n >= 0) {
            void *res = _StringFromBuf(dyn, (int64_t)n);
            __pir_os_free(dyn);
            return res;
        }
        __pir_os_free(dyn);
        if (n != PIR_ERR_RANGE) return NULL;
    }
    return NULL;
}

int32_t _SetCurrentDir(void *path) {
    if (path == NULL) return 0;
    return __pir_os_chdir((const char *)path) == PIR_OK ? 1 : 0;
}

void *_GetTempDir(void) {
    char buf[4096];
    int64_t n = __pir_os_temp_dir(buf, (int64_t)sizeof(buf));
    if (n <= 0) return NULL;
    if (n < (int64_t)sizeof(buf)) return _StringFromBuf(buf, n);
    char *dyn = (char *)__pir_os_alloc(n + 1);
    if (!dyn) return NULL;
    int64_t n2 = __pir_os_temp_dir(dyn, n + 1);
    void *res = (n2 > 0) ? _StringFromBuf(dyn, n2 < n ? n2 : n) : NULL;
    __pir_os_free(dyn);
    return res;
}

int32_t _FileExists(void *path) {
    if (path == NULL) return 0;
    int32_t kind = PIR_FILE_NONE;
    if (__pir_os_path_stat((const char *)path, 1, &kind, NULL, NULL, NULL) != PIR_OK) return 0;
    return kind == PIR_FILE_REG ? 1 : 0;
}

int32_t _DirectoryExists(void *path) {
    if (path == NULL) return 0;
    int32_t kind = PIR_FILE_NONE;
    if (__pir_os_path_stat((const char *)path, 1, &kind, NULL, NULL, NULL) != PIR_OK) return 0;
    return kind == PIR_FILE_DIR ? 1 : 0;
}

void _DeleteFile(void *path) {
    if (path != NULL) (void)__pir_os_path_unlink((const char *)path);
}

int32_t _RenameFile(void *old_p, void *new_p) {
    if (!old_p || !new_p) return 0;
    return __pir_os_path_rename((const char *)old_p, (const char *)new_p) == PIR_OK ? 1 : 0;
}

void *_ReadFile(void *path) {
    if (path == NULL) return NULL;
    int32_t fd = __pir_os_fd_open((const char *)path, PIR_O_RDONLY, 0);
    if (fd < 0) return NULL;
    int64_t sz = __pir_os_fd_size(fd);
    if (sz <= 0) {
        (void)__pir_os_fd_close(fd);
        return NULL;
    }
    char *buf = (char *)str_alloc(sz);
    int64_t total = 0;
    while (total < sz) {
        int64_t r = __pir_os_fd_read(fd, buf + total, sz - total);
        if (r <= 0) break;
        total += r;
    }
    (void)__pir_os_fd_close(fd);
    if (total == 0) {
        _BlaiseFreeMem(buf - STR_HDR_SIZE);
        return NULL;
    }
    buf[total] = '\0';
    *str_len_ptr(buf) = total;
    return buf;
}

void _WriteFile(void *path, void *content) {
    if (path == NULL) return;
    int32_t fd = __pir_os_fd_open((const char *)path,
                                  PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0644);
    if (fd < 0) return;
    int64_t len = _StringLength(content);
    if (len > 0) write_all(fd, (const char *)content, len);
    (void)__pir_os_fd_close(fd);
}

void _AppendFile(void *path, void *content) {
    if (path == NULL) return;
    int32_t fd = __pir_os_fd_open((const char *)path,
                                  PIR_O_WRONLY | PIR_O_CREAT | PIR_O_APPEND, 0644);
    if (fd < 0) return;
    int64_t len = _StringLength(content);
    if (len > 0) write_all(fd, (const char *)content, len);
    (void)__pir_os_fd_close(fd);
}

int64_t _FileAge(void *path) {
    if (path == NULL) return -1;
    int64_t mtime_ns = 0;
    if (__pir_os_path_stat((const char *)path, 1, NULL, NULL, NULL, &mtime_ns) != PIR_OK) {
        return -1;
    }
    int64_t sec = mtime_ns / 1000000000LL;
    if (mtime_ns < 0 && (mtime_ns % 1000000000LL) != 0) sec -= 1;
    return sec;
}

int32_t _ForceDirectories(void *path) {
    if (path == NULL) return 0;
    return __pir_os_mkdir_p((const char *)path) == PIR_OK ? 1 : 0;
}

void _RemoveDir(void *path) {
    if (path != NULL) (void)__pir_os_rmdir((const char *)path);
}

int32_t _Exec(void *cmd) {
    if (cmd == NULL) return -1;
    return __pir_os_shell((const char *)cmd);
}

int32_t _FdOpenRead(void *path) {
    return path ? __pir_os_fd_open((const char *)path, PIR_O_RDONLY, 0) : -1;
}

int32_t _FdOpenWrite(void *path) {
    return path ? __pir_os_fd_open((const char *)path,
                                   PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0644) : -1;
}

int32_t _FdOpenAppend(void *path) {
    return path ? __pir_os_fd_open((const char *)path,
                                   PIR_O_WRONLY | PIR_O_CREAT | PIR_O_APPEND, 0644) : -1;
}

int64_t _FdRead(int32_t fd, void *buf, int64_t n) {
    return __pir_os_fd_read(fd, buf, n);
}

int64_t _FdWrite(int32_t fd, void *buf, int64_t n) {
    return __pir_os_fd_write(fd, buf, n);
}

int64_t _FdSeek(int32_t fd, int64_t off, int32_t orig) {
    int32_t whence = (orig == 0) ? PIR_SEEK_SET
                   : (orig == 1) ? PIR_SEEK_CUR
                   : (orig == 2) ? PIR_SEEK_END : orig;
    return __pir_os_fd_seek(fd, off, whence);
}

int64_t _FdSize(int32_t fd) {
    int64_t sz = __pir_os_fd_size(fd);
    return sz >= 0 ? sz : -1;
}

void _FdClose(int32_t fd) {
    if (fd >= 0) (void)__pir_os_fd_close(fd);
}

static void  *g_env_mu = NULL;
static char  *g_env_buf = NULL;
static int64_t g_env_len = 0;
static char **g_env_vec = NULL;
static char  *g_env_empty[1] = { NULL };

static void *env_mutex(void) {
    void *m = __sync_val_compare_and_swap(&g_env_mu, NULL, NULL);
    if (m != NULL) return m;
    void *nm = __pir_os_mutex_new(0);
    if (!nm) return NULL;
    if (!__sync_bool_compare_and_swap(&g_env_mu, NULL, nm)) {
        __pir_os_mutex_free(nm);
        return __sync_val_compare_and_swap(&g_env_mu, NULL, NULL);
    }
    return nm;
}

void *_EnvVector(void) {
    int64_t need = __pir_os_env_get_all(NULL, 0);
    if (need <= 0) return (void *)g_env_empty;
    char *tmp = (char *)__pir_os_alloc(need + 1);
    if (!tmp) return (void *)g_env_empty;
    int64_t got = __pir_os_env_get_all(tmp, need + 1);
    if (got > need) {
        char *nb = (char *)__pir_os_realloc(tmp, got + 1);
        if (!nb) { __pir_os_free(tmp); return (void *)g_env_empty; }
        tmp = nb;
        need = got;
        got = __pir_os_env_get_all(tmp, need + 1);
    }
    if (got <= 0) {
        __pir_os_free(tmp);
        return (void *)g_env_empty;
    }
    int64_t used = got < need ? got : need;
    tmp[used] = '\0';

    void *mu = env_mutex();
    if (mu) __pir_os_mutex_lock(mu);
    if (g_env_vec != NULL && g_env_buf != NULL &&
        g_env_len == used && memcmp(g_env_buf, tmp, (size_t)used) == 0) {
        void *cached = (void *)g_env_vec;
        if (mu) __pir_os_mutex_unlock(mu);
        __pir_os_free(tmp);
        return cached;
    }

    int64_t count = 0;
    for (int64_t p = 0; p < used; ) {
        if (tmp[p] == '\0') break;
        count++;
        while (p < used && tmp[p] != '\0') p++;
        p++;
    }
    char **vec = (char **)__pir_os_alloc((count + 1) * (int64_t)sizeof(char *));
    if (!vec) {
        void *fallback = g_env_vec ? (void *)g_env_vec : (void *)g_env_empty;
        if (mu) __pir_os_mutex_unlock(mu);
        __pir_os_free(tmp);
        return fallback;
    }
    int64_t idx = 0;
    for (int64_t p = 0; p < used && idx < count; ) {
        if (tmp[p] == '\0') break;
        vec[idx++] = tmp + p;
        while (p < used && tmp[p] != '\0') p++;
        p++;
    }
    vec[idx] = NULL;

    __pir_os_free(g_env_vec);
    __pir_os_free(g_env_buf);
    g_env_buf = tmp;
    g_env_len = used;
    g_env_vec = vec;
    if (mu) __pir_os_mutex_unlock(mu);
    return (void *)vec;
}

int32_t _IsTerminal(int32_t fd) {
    return __pir_os_fd_isatty(fd) ? 1 : 0;
}

int32_t _RandomBytes(void *buf, int64_t count) {
    if (count <= 0) return 1;
    if (buf == NULL) return 0;
    return __pir_os_random_bytes(buf, count) == PIR_OK ? 1 : 0;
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
    void *dir = __pir_os_dir_open((const char *)path);
    if (!dir) return NULL;
    size_t cap = 256;
    size_t len = 0;
    char *buf = (char *)__pir_os_alloc((int64_t)cap);
    if (!buf) { (void)__pir_os_dir_close(dir); return NULL; }
    char name[4096];
    for (;;) {
        int64_t n = __pir_os_dir_next(dir, name, (int64_t)sizeof(name), NULL);
        if (n <= 0) break;
        size_t nlen = (n < (int64_t)sizeof(name)) ? (size_t)n : (sizeof(name) - 1u);
        size_t need = len + nlen + (len > 0 ? 1u : 0u) + 1u;
        if (need > cap) {
            while (cap < need) cap *= 2u;
            char *nb = (char *)__pir_os_realloc(buf, (int64_t)cap);
            if (!nb) { __pir_os_free(buf); (void)__pir_os_dir_close(dir); return NULL; }
            buf = nb;
        }
        if (len > 0) buf[len++] = '\n';
        memcpy(buf + len, name, nlen);
        len += nlen;
    }
    (void)__pir_os_dir_close(dir);
    void *res = len > 0 ? _StringFromBuf(buf, (int64_t)len) : NULL;
    __pir_os_free(buf);
    return res;
}

void *_ReadLink(void *path) {
    if (path == NULL) return NULL;
    char buf[4096];
    int64_t n = __pir_os_readlink((const char *)path, buf, (int64_t)sizeof(buf));
    if (n <= 0) return NULL;
    if (n < (int64_t)sizeof(buf)) return _StringFromBuf(buf, n);
    char *dyn = (char *)__pir_os_alloc(n + 1);
    if (!dyn) return NULL;
    int64_t n2 = __pir_os_readlink((const char *)path, dyn, n + 1);
    void *res = (n2 > 0) ? _StringFromBuf(dyn, n2 < n ? n2 : n) : NULL;
    __pir_os_free(dyn);
    return res;
}

void *_GetTempFileName(void) {
    static int64_t seq = 0;
    char td[4096];
    int64_t dlen = __pir_os_temp_dir(td, (int64_t)sizeof(td));
    if (dlen <= 0 || dlen >= (int64_t)sizeof(td)) {
        td[0] = '.';
        td[1] = '\0';
        dlen = 1;
    }
    while (dlen > 1 && (td[dlen - 1] == '/' || td[dlen - 1] == '\\')) dlen--;
    int64_t s = __sync_add_and_fetch(&seq, 1);
    int32_t pid = __pir_os_getpid();
    char buf[4096];
    int n = (dlen == 1 && td[0] == '/')
                ? snprintf(buf, sizeof(buf), "/blaise_%" PRId32 "_%" PRId64 ".tmp", pid, s)
                : snprintf(buf, sizeof(buf), "%.*s/blaise_%" PRId32 "_%" PRId64 ".tmp",
                           (int)dlen, td, pid, s);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return NULL;
    return _StringFromBuf(buf, (int64_t)n);
}

typedef struct {
    char   *exe;
    char  **args;
    size_t  argc;
    size_t  cap;
    void   *proc;
    int     running;
    int32_t exit_code;
} BlaiseProcess;

void *_ProcessCreate(void) {
    BlaiseProcess *p = (BlaiseProcess *)blaise_xcalloc(1, (int64_t)sizeof(BlaiseProcess));
    p->proc = NULL;
    p->running = 0;
    p->exit_code = -1;
    return p;
}

void _ProcessSetExe(void *h, void *exe) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p) return;
    __pir_os_free(p->exe);
    p->exe = NULL;
    if (exe != NULL) {
        size_t n = strlen((const char *)exe);
        p->exe = (char *)__pir_os_alloc((int64_t)(n + 1u));
        if (p->exe) memcpy(p->exe, exe, n + 1u);
    }
}

void _ProcessAddArg(void *h, void *arg) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p) return;
    if (p->argc == p->cap) {
        size_t ncap = p->cap ? p->cap * 2u : 8u;
        char **na = (char **)__pir_os_realloc(p->args, (int64_t)(ncap * sizeof(char *)));
        if (!na) return;
        p->args = na;
        p->cap = ncap;
    }
    const char *s = arg ? (const char *)arg : "";
    size_t n = strlen(s);
    char *cp = (char *)__pir_os_alloc((int64_t)(n + 1u));
    if (!cp) return;
    memcpy(cp, s, n + 1u);
    p->args[p->argc++] = cp;
}

void _ProcessExecute(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || !p->exe) return;
    if (p->proc != NULL) {
        __pir_os_proc_free(p->proc);
        p->proc = NULL;
    }
    const char **argv = (const char **)blaise_xalloc(
        (int64_t)((p->argc + 2u) * sizeof(const char *)));
    argv[0] = p->exe;
    for (size_t i = 0; i < p->argc; ++i) argv[i + 1] = p->args[i];
    argv[p->argc + 1] = NULL;
    void *proc = __pir_os_proc_spawn(
        p->exe, argv,
        PIR_PROC_SEARCH_PATH | PIR_PROC_CAPTURE_OUT | PIR_PROC_CAPTURE_ERR);
    __pir_os_free(argv);
    if (!proc) {
        p->running = 0;
        p->exit_code = -1;
        return;
    }
    p->proc = proc;
    p->running = 1;
    p->exit_code = -1;
}

int32_t _ProcessRunning(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || !p->running || !p->proc) return 0;
    int32_t ec = -1;
    int32_t r = __pir_os_proc_poll(p->proc, &ec);
    if (r == 1) return 1;
    p->running = 0;
    if (r == 0) p->exit_code = ec;
    return 0;
}

void *_ProcessReadOutput(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || !p->proc) return NULL;
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)__pir_os_alloc((int64_t)cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 4096u > cap) {
            cap *= 2u;
            char *nb = (char *)__pir_os_realloc(buf, (int64_t)cap);
            if (!nb) { __pir_os_free(buf); return NULL; }
            buf = nb;
        }
        int64_t n = __pir_os_proc_read(p->proc, buf + len, (int64_t)(cap - len));
        if (n <= 0) break;
        len += (size_t)n;
    }
    void *res = len > 0 ? _StringFromBuf(buf, (int64_t)len) : NULL;
    __pir_os_free(buf);
    return res;
}

void _ProcessWaitOnExit(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p || !p->proc) return;
    if (p->running) {
        p->exit_code = __pir_os_proc_wait(p->proc);
        p->running = 0;
    }
}

int32_t _ProcessExitCode(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    return p ? p->exit_code : -1;
}

void _ProcessFree(void *h) {
    BlaiseProcess *p = (BlaiseProcess *)h;
    if (!p) return;
    if (p->proc) __pir_os_proc_free(p->proc);
    __pir_os_free(p->exe);
    for (size_t i = 0; i < p->argc; ++i) __pir_os_free(p->args[i]);
    __pir_os_free(p->args);
    __pir_os_free(p);
}

/* ------------------------------------------------------------------------- */
/* Clock & futex-like parking (Classes.TEvent / async.fibers)                */
/* ------------------------------------------------------------------------- */

int32_t _ClockMonotonicId(void) {
#if defined(__APPLE__)
    return 6;
#elif defined(__FreeBSD__) || defined(__DragonFly__)
    return 4;
#else
    return 1;
#endif
}

#define PARK_BUCKETS 64

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} BlaiseTimeSpec;

typedef struct {
    void *mu;
    void *cv;
} ParkBucket;

static ParkBucket g_park_buckets[PARK_BUCKETS];
static volatile int32_t g_park_init_state = 0; /* 0=uninit, 1=initing, 2=ready */

static void park_ensure_init(void) {
    if (__sync_fetch_and_add(&g_park_init_state, 0) == 2) return;
    if (__sync_bool_compare_and_swap(&g_park_init_state, 0, 1)) {
        for (int i = 0; i < PARK_BUCKETS; ++i) {
            g_park_buckets[i].mu = __pir_os_mutex_new(0);
            g_park_buckets[i].cv = __pir_os_cond_new();
        }
        __sync_lock_test_and_set(&g_park_init_state, 2);
    } else {
        while (__sync_fetch_and_add(&g_park_init_state, 0) != 2) {
            __pir_os_thread_yield();
        }
    }
}

static ParkBucket *park_bucket_for(void *addr) {
    park_ensure_init();
    uintptr_t h = (uintptr_t)addr;
    h ^= h >> 16;
    return &g_park_buckets[(h >> 2) & (PARK_BUCKETS - 1u)];
}

void _ParkWait(void *addr, int32_t expected, void *rel_ts_ptr) {
    if (addr == NULL) return;
    ParkBucket *b = park_bucket_for(addr);
    if (!b->mu || !b->cv) return;
    __pir_os_mutex_lock(b->mu);
    if (*(volatile int32_t *)addr == expected) {
        if (rel_ts_ptr == NULL) {
            __pir_os_cond_wait(b->cv, b->mu);
        } else {
            const BlaiseTimeSpec *rel = (const BlaiseTimeSpec *)rel_ts_ptr;
            int64_t rel_ns;
            if (rel->tv_sec < 0 || (rel->tv_sec == 0 && rel->tv_nsec <= 0)) {
                rel_ns = 0;
            } else if (rel->tv_sec > 3600) {
                rel_ns = 3600LL * 1000000000LL;
            } else {
                rel_ns = rel->tv_sec * 1000000000LL + rel->tv_nsec;
            }
            if (rel_ns > 0) {
                (void)__pir_os_cond_timedwait_ns(b->cv, b->mu, rel_ns);
            }
        }
    }
    __pir_os_mutex_unlock(b->mu);
}

void _ParkWake(void *addr, int32_t count) {
    if (addr == NULL) return;
    ParkBucket *b = park_bucket_for(addr);
    if (!b->mu || !b->cv) return;
    __pir_os_mutex_lock(b->mu);
    if (count <= 1) __pir_os_cond_signal(b->cv);
    else            __pir_os_cond_broadcast(b->cv);
    __pir_os_mutex_unlock(b->mu);
}
