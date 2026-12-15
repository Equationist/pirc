/* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable C99 runtime for dmd-pir (DMD v2.114.0 frontend -> PIR v1.0.0 HIR).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* ========================================================================= */
/* PIR Exception Runtime Integration (runtime/pir_rt.c)                      */
/* ========================================================================= */

extern void __pir_unwind_resume(void *exn);

/* ========================================================================= */
/* Portable POSIX / C99 Shims                                                */
/* ========================================================================= */

FILE *__dmd_pir_stdin(void)  { return stdin; }
FILE *__dmd_pir_stdout(void) { return stdout; }
FILE *__dmd_pir_stderr(void) { return stderr; }
int  *__dmd_pir_errno_ptr(void) { return &errno; }

int __dmd_pir_isnan(double x)    { return isnan(x) ? 1 : 0; }
int __dmd_pir_isinf(double x)    { return isinf(x) ? 1 : 0; }
int __dmd_pir_isfinite(double x) { return isfinite(x) ? 1 : 0; }

typedef struct {
    uint32_t st_mode;
    uint32_t _pad;
    int64_t  st_size;
    int64_t  st_mtime;
} PirStat;

static void fill_pir_stat(PirStat *dst, const struct stat *src) {
    memset(dst, 0, sizeof(*dst));
    uint32_t m = (uint32_t)(src->st_mode & 07777u);
    if (S_ISDIR(src->st_mode))      m |= 0x4000u;
    else if (S_ISREG(src->st_mode)) m |= 0x8000u;
    else if (S_ISLNK(src->st_mode)) m |= 0xA000u;
    dst->st_mode  = m;
    dst->st_size  = (int64_t)src->st_size;
    dst->st_mtime = (int64_t)src->st_mtime;
}

int __dmd_pir_stat(const char *path, PirStat *buf) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    fill_pir_stat(buf, &st);
    return 0;
}

int __dmd_pir_lstat(const char *path, PirStat *buf) {
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    fill_pir_stat(buf, &st);
    return 0;
}

int __dmd_pir_fstat(int fd, PirStat *buf) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    fill_pir_stat(buf, &st);
    return 0;
}

int __dmd_pir_open(const char *path, int flags, ...) {
    int os_flags = 0;
    int acc = flags & 3;
    if (acc == 0)      os_flags |= O_RDONLY;
    else if (acc == 1) os_flags |= O_WRONLY;
    else if (acc == 2) os_flags |= O_RDWR;
    if (flags & 0x0100) os_flags |= O_CREAT;
    if (flags & 0x0200) os_flags |= O_TRUNC;
    if (flags & 0x0400) os_flags |= O_APPEND;
    if (flags & 0x0100) {
        va_list ap;
        va_start(ap, flags);
        int mode = va_arg(ap, int);
        va_end(ap);
        return open(path, os_flags, (mode_t)mode);
    }
    return open(path, os_flags);
}

typedef struct {
    uint64_t d_ino;
    uint8_t  d_type;
    char     d_name[256];
} PirDirent;

static PirDirent g_pir_dirent;

PirDirent *__dmd_pir_readdir(DIR *dirp) {
    struct dirent *de = readdir(dirp);
    if (!de) return NULL;
    memset(&g_pir_dirent, 0, sizeof(g_pir_dirent));
    g_pir_dirent.d_ino = (uint64_t)de->d_ino;
    g_pir_dirent.d_type = 0;
    size_t n = strlen(de->d_name);
    if (n >= sizeof(g_pir_dirent.d_name)) n = sizeof(g_pir_dirent.d_name) - 1;
    memcpy(g_pir_dirent.d_name, de->d_name, n);
    g_pir_dirent.d_name[n] = '\0';
    return &g_pir_dirent;
}

int64_t __dmd_pir_monotime_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* ========================================================================= */
/* D Slice & Memory Allocation Helpers                                       */
/* ========================================================================= */

typedef struct {
    size_t length;
    void  *ptr;
} DSlice;

void _d_oom_error(void) {
    fprintf(stderr, "Fatal: Out of memory\n");
    abort();
}

void *__dmd_pir_alloc(size_t sz) {
    void *p = calloc(1, sz ? sz : 1);
    if (!p) _d_oom_error();
    return p;
}

#ifndef DMD_PIR_NO_ALLOCMEMORY
void *_d_allocmemory(size_t sz) {
    return __dmd_pir_alloc(sz);
}
#endif

void *_d_arraydup(size_t elemSize, const void *ptr, size_t len) {
    size_t bytes = len * elemSize;
    void *p = malloc(bytes + 1);
    if (!p) _d_oom_error();
    if (bytes > 0 && ptr != NULL) {
        memcpy(p, ptr, bytes);
    }
    ((unsigned char *)p)[bytes] = 0;
    return p;
}

void *_d_arraycatnTX(size_t elemSize, size_t count, const void *slices_v) {
    const DSlice *slices = (const DSlice *)slices_v;
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        total += slices[i].length;
    }
    size_t bytes = total * elemSize;
    unsigned char *out = (unsigned char *)malloc(bytes + 1);
    if (!out) _d_oom_error();
    size_t off = 0;
    for (size_t i = 0; i < count; i++) {
        size_t nb = slices[i].length * elemSize;
        if (nb > 0 && slices[i].ptr != NULL) {
            memcpy(out + off, slices[i].ptr, nb);
            off += nb;
        }
    }
    out[bytes] = 0;
    return out;
}

void *_d_arrayappendcTX(size_t elemSize, void *arr_v, size_t n) {
    DSlice *arr = (DSlice *)arr_v;
    size_t old_len = arr->length;
    size_t new_len = old_len + n;
    size_t old_bytes = old_len * elemSize;
    size_t new_bytes = new_len * elemSize;
    unsigned char *p = (unsigned char *)malloc(new_bytes + 1);
    if (!p) _d_oom_error();
    if (old_bytes > 0 && arr->ptr != NULL) {
        memcpy(p, arr->ptr, old_bytes);
    }
    if (new_bytes > old_bytes) {
        memset(p + old_bytes, 0, new_bytes - old_bytes);
    }
    p[new_bytes] = 0;
    arr->ptr = p;
    arr->length = new_len;
    return p;
}

void *_d_arraysetlengthT(size_t elemSize, size_t newLen, void *arr_v) {
    DSlice *arr = (DSlice *)arr_v;
    if (newLen <= arr->length) {
        arr->length = newLen;
        return arr->ptr;
    }
    size_t old_bytes = arr->length * elemSize;
    size_t new_bytes = newLen * elemSize;
    unsigned char *p = (unsigned char *)malloc(new_bytes + 1);
    if (!p) _d_oom_error();
    if (old_bytes > 0 && arr->ptr != NULL) {
        memcpy(p, arr->ptr, old_bytes);
    }
    memset(p + old_bytes, 0, new_bytes - old_bytes);
    p[new_bytes] = 0;
    arr->ptr = p;
    arr->length = newLen;
    return p;
}

int _d_arrayeq(size_t elemSize, const void *a, size_t alen, const void *b, size_t blen) {
    if (alen != blen) return 0;
    if (alen == 0) return 1;
    if (a == b) return 1;
    if (!a || !b) return 0;
    return memcmp(a, b, alen * elemSize) == 0 ? 1 : 0;
}

int _d_arraycmp(size_t elemSize, const void *a, size_t alen, const void *b, size_t blen) {
    size_t n = alen < blen ? alen : blen;
    if (n > 0 && a && b) {
        int c = memcmp(a, b, n * elemSize);
        if (c != 0) return c;
    }
    if (alen < blen) return -1;
    if (alen > blen) return 1;
    return 0;
}

/*
 * Typed element-wise lexicographic array comparison.
 * kind:
 *   0 = raw bytes / u8 (memcmp)
 *   1 = i8, 2 = u16, 3 = i16, 4 = u32, 5 = i32,
 *   6 = u64, 7 = i64, 8 = f32, 9 = f64
 */
int _d_arraycmp_typed(int kind, size_t elemSize, const void *a, size_t alen, const void *b, size_t blen) {
    size_t n = alen < blen ? alen : blen;
    if (n > 0 && a && b) {
        switch (kind) {
            case 1: {
                const int8_t *pa = (const int8_t *)a;
                const int8_t *pb = (const int8_t *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 2: {
                const uint16_t *pa = (const uint16_t *)a;
                const uint16_t *pb = (const uint16_t *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 3: {
                const int16_t *pa = (const int16_t *)a;
                const int16_t *pb = (const int16_t *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 4: {
                const uint32_t *pa = (const uint32_t *)a;
                const uint32_t *pb = (const uint32_t *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 5: {
                const int32_t *pa = (const int32_t *)a;
                const int32_t *pb = (const int32_t *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 6: {
                const uint64_t *pa = (const uint64_t *)a;
                const uint64_t *pb = (const uint64_t *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 7: {
                const int64_t *pa = (const int64_t *)a;
                const int64_t *pb = (const int64_t *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 8: {
                const float *pa = (const float *)a;
                const float *pb = (const float *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            case 9: {
                const double *pa = (const double *)a;
                const double *pb = (const double *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                }
                break;
            }
            default: {
                int c = memcmp(a, b, n * elemSize);
                if (c != 0) return c < 0 ? -1 : 1;
                break;
            }
        }
    }
    if (alen < blen) return -1;
    if (alen > blen) return 1;
    return 0;
}

/* ========================================================================= */
/* Class Allocation & Dynamic Cast (D Object / TypeInfo_Class Layout)        */
/* ========================================================================= */

typedef struct PirClassInfo PirClassInfo;

typedef struct {
    PirClassInfo *classinfo;
    DSlice        vtbl;
    size_t        offset;
} PirInterface;

struct PirClassInfo {
    void         *vtbl_ptr;   /* Object header: vtable */
    void         *monitor;    /* Object header: monitor */
    DSlice        m_init;     /* Initializer bytes */
    DSlice        name;       /* Class name string */
    DSlice        vtbl;       /* Vtable slice */
    DSlice        interfaces; /* PirInterface[] */
    PirClassInfo *base;       /* Base ClassInfo */
};

void *_d_newclass(const void *ci_v) {
    const PirClassInfo *ci = (const PirClassInfo *)ci_v;
    if (!ci) _d_oom_error();
    size_t sz = ci->m_init.length;
    if (sz < 2 * sizeof(void *)) sz = 2 * sizeof(void *);
    void *obj = calloc(1, sz);
    if (!obj) _d_oom_error();
    if (ci->m_init.ptr != NULL && ci->m_init.length > 0) {
        memcpy(obj, ci->m_init.ptr, ci->m_init.length);
    } else {
        /* Set vtable pointer at offset 0 */
        void **slots = (void **)obj;
        slots[0] = ci->vtbl.ptr;
    }
    return obj;
}

static const PirClassInfo *obj_classinfo(const void *obj) {
    if (!obj) return NULL;
    void *const *vptr = *(void *const *const *)obj;
    if (!vptr) return NULL;
    return (const PirClassInfo *)vptr[0];
}

static int classinfo_is_base_of(const PirClassInfo *derived, const PirClassInfo *target) {
    for (const PirClassInfo *c = derived; c != NULL; c = c->base) {
        if (c == target) return 1;
    }
    return 0;
}

void *_d_dynamic_cast(void *obj, const void *target_v) {
    if (!obj || !target_v) return NULL;
    const PirClassInfo *target = (const PirClassInfo *)target_v;
    const PirClassInfo *ci = obj_classinfo(obj);
    if (!ci) return NULL;
    if (classinfo_is_base_of(ci, target)) return obj;
    for (const PirClassInfo *c = ci; c != NULL; c = c->base) {
        const PirInterface *ifaces = (const PirInterface *)c->interfaces.ptr;
        for (size_t i = 0; i < c->interfaces.length; i++) {
            if (ifaces[i].classinfo == target) {
                return (unsigned char *)obj + ifaces[i].offset;
            }
        }
    }
    return NULL;
}

void *_d_interface_cast(void *iface_obj, const void *target_v) {
    if (!iface_obj || !target_v) return NULL;
    /* Interface vtable slot 0 points to PirInterface descriptor with offset */
    void *const *vptr = *(void *const *const *)iface_obj;
    if (!vptr) return NULL;
    const PirInterface *iface = (const PirInterface *)vptr[0];
    void *base_obj = (unsigned char *)iface_obj - iface->offset;
    return _d_dynamic_cast(base_obj, target_v);
}

/* ========================================================================= */
/* Associative Array (AA) Runtime                                            */
/* ========================================================================= */

typedef struct PirAAEntry {
    uint64_t hash;
    void    *key;
    void    *val;
    int      occupied;
} PirAAEntry;

typedef uint64_t (*PirAAHashFn)(const void *);
typedef int      (*PirAAEqFn)(const void *, const void *);

typedef struct {
    PirAAEntry  *entries;
    size_t       cap;
    size_t       len;
    size_t       used;     /* live entries + tombstones */
    size_t       key_size;
    size_t       val_size;
    int          key_kind; /* 0 = scalar/bytes, >0 = DSlice element size in bytes */
    PirAAHashFn  hash_fn;
    PirAAEqFn    eq_fn;
} PirAA;

static size_t aa_slice_byte_len(const DSlice *s, int key_kind) {
    size_t elem_size = (size_t)key_kind;
    if (s->length > SIZE_MAX / elem_size) _d_oom_error();
    return s->length * elem_size;
}

static void aa_free_entry_kv(PirAAEntry *e, int key_kind) {
    if (e->key) {
        if (key_kind > 0) {
            DSlice *ks = (DSlice *)e->key;
            free(ks->ptr);
        }
        free(e->key);
        e->key = NULL;
    }
    if (e->val) {
        free(e->val);
        e->val = NULL;
    }
}

static uint64_t aa_hash_bytes(const unsigned char *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static uint64_t aa_hash_key_ex(const void *key, size_t key_size, int key_kind, PirAAHashFn hash_fn) {
    if (hash_fn) {
        uint64_t h = hash_fn(key);
        return h ? h : 1;
    }
    if (key_kind > 0) {
        const DSlice *s = (const DSlice *)key;
        return aa_hash_bytes((const unsigned char *)s->ptr, aa_slice_byte_len(s, key_kind));
    }
    return aa_hash_bytes((const unsigned char *)key, key_size);
}

static int aa_key_eq_ex(const void *a, const void *b, size_t key_size, int key_kind, PirAAEqFn eq_fn) {
    if (eq_fn) {
        return eq_fn(a, b) != 0;
    }
    if (key_kind > 0) {
        const DSlice *sa = (const DSlice *)a;
        const DSlice *sb = (const DSlice *)b;
        if (sa->length != sb->length) return 0;
        if (sa->length == 0) return 1;
        return memcmp(sa->ptr, sb->ptr, aa_slice_byte_len(sa, key_kind)) == 0;
    }
    return memcmp(a, b, key_size) == 0;
}

void *_d_aa_new(size_t keySize, size_t valSize, int keyKind) {
    PirAA *aa = (PirAA *)calloc(1, sizeof(PirAA));
    if (!aa) _d_oom_error();
    aa->cap = 16;
    aa->entries = (PirAAEntry *)calloc(aa->cap, sizeof(PirAAEntry));
    if (!aa->entries) _d_oom_error();
    aa->key_size = keySize;
    aa->val_size = valSize;
    aa->key_kind = keyKind;
    return aa;
}

static void aa_grow(PirAA *aa) {
    size_t new_cap = (aa->len * 2 >= aa->cap) ? (aa->cap * 2) : aa->cap;
    PirAAEntry *ne = (PirAAEntry *)calloc(new_cap, sizeof(PirAAEntry));
    if (!ne) _d_oom_error();
    for (size_t i = 0; i < aa->cap; i++) {
        if (aa->entries[i].occupied == 1) {
            size_t idx = (size_t)(aa->entries[i].hash & (new_cap - 1));
            while (ne[idx].occupied == 1) idx = (idx + 1) & (new_cap - 1);
            ne[idx] = aa->entries[i];
        } else if (aa->entries[i].occupied == 2) {
            aa_free_entry_kv(&aa->entries[i], aa->key_kind);
        }
    }
    free(aa->entries);
    aa->entries = ne;
    aa->cap = new_cap;
    aa->used = aa->len;
}

void *_d_aa_get_ex(void **aa_ptr, const void *key, size_t keySize, size_t valSize, int keyKind,
                   PirAAHashFn hash_fn, PirAAEqFn eq_fn) {
    if (!*aa_ptr) {
        *aa_ptr = _d_aa_new(keySize, valSize, keyKind);
    }
    PirAA *aa = (PirAA *)(*aa_ptr);
    if (hash_fn && !aa->hash_fn) aa->hash_fn = hash_fn;
    if (eq_fn && !aa->eq_fn) aa->eq_fn = eq_fn;
    if ((aa->used + 1) * 2 >= aa->cap) {
        aa_grow(aa);
    }
    PirAAHashFn hfn = hash_fn ? hash_fn : aa->hash_fn;
    PirAAEqFn efn = eq_fn ? eq_fn : aa->eq_fn;
    uint64_t h = aa_hash_key_ex(key, aa->key_size, aa->key_kind, hfn);
    size_t idx = (size_t)(h & (aa->cap - 1));
    size_t first_tomb = aa->cap;
    for (;;) {
        PirAAEntry *e = &aa->entries[idx];
        if (e->occupied == 0) {
            size_t slot = (first_tomb < aa->cap) ? first_tomb : idx;
            PirAAEntry *dst = &aa->entries[slot];
            if (dst->occupied == 2) {
                aa_free_entry_kv(dst, aa->key_kind);
            } else {
                aa->used++;
            }
            dst->hash = h;
            dst->key = malloc(aa->key_size ? aa->key_size : 1);
            dst->val = calloc(1, aa->val_size ? aa->val_size : 1);
            if (!dst->key || !dst->val) _d_oom_error();
            memcpy(dst->key, key, aa->key_size);
            if (aa->key_kind > 0) {
                DSlice *ks = (DSlice *)dst->key;
                ks->ptr = _d_arraydup((size_t)aa->key_kind, ks->ptr, ks->length);
            }
            dst->occupied = 1;
            aa->len++;
            return dst->val;
        }
        if (e->occupied == 1 && e->hash == h && aa_key_eq_ex(e->key, key, aa->key_size, aa->key_kind, efn)) {
            return e->val;
        }
        if (e->occupied == 2 && first_tomb == aa->cap) {
            first_tomb = idx;
        }
        idx = (idx + 1) & (aa->cap - 1);
    }
}

void *_d_aa_get(void **aa_ptr, const void *key, size_t keySize, size_t valSize, int keyKind) {
    return _d_aa_get_ex(aa_ptr, key, keySize, valSize, keyKind, NULL, NULL);
}

void *_d_aa_in_ex(void *aa_v, const void *key, size_t keySize, int keyKind,
                  PirAAHashFn hash_fn, PirAAEqFn eq_fn) {
    if (!aa_v) return NULL;
    PirAA *aa = (PirAA *)aa_v;
    PirAAHashFn hfn = hash_fn ? hash_fn : aa->hash_fn;
    PirAAEqFn efn = eq_fn ? eq_fn : aa->eq_fn;
    uint64_t h = aa_hash_key_ex(key, keySize, keyKind, hfn);
    size_t idx = (size_t)(h & (aa->cap - 1));
    for (size_t step = 0; step < aa->cap; step++) {
        PirAAEntry *e = &aa->entries[idx];
        if (e->occupied == 0) return NULL;
        if (e->occupied == 1 && e->hash == h && aa_key_eq_ex(e->key, key, keySize, keyKind, efn)) {
            return e->val;
        }
        idx = (idx + 1) & (aa->cap - 1);
    }
    return NULL;
}

void *_d_aa_in(void *aa_v, const void *key, size_t keySize, int keyKind) {
    return _d_aa_in_ex(aa_v, key, keySize, keyKind, NULL, NULL);
}

int _d_aa_del_ex(void *aa_v, const void *key, size_t keySize, int keyKind,
                 PirAAHashFn hash_fn, PirAAEqFn eq_fn) {
    if (!aa_v) return 0;
    PirAA *aa = (PirAA *)aa_v;
    PirAAHashFn hfn = hash_fn ? hash_fn : aa->hash_fn;
    PirAAEqFn efn = eq_fn ? eq_fn : aa->eq_fn;
    uint64_t h = aa_hash_key_ex(key, keySize, keyKind, hfn);
    size_t idx = (size_t)(h & (aa->cap - 1));
    for (size_t step = 0; step < aa->cap; step++) {
        PirAAEntry *e = &aa->entries[idx];
        if (e->occupied == 0) return 0;
        if (e->occupied == 1 && e->hash == h && aa_key_eq_ex(e->key, key, keySize, keyKind, efn)) {
            e->occupied = 2;
            aa->len--;
            return 1;
        }
        idx = (idx + 1) & (aa->cap - 1);
    }
    return 0;
}

int _d_aa_del(void *aa_v, const void *key, size_t keySize, int keyKind) {
    return _d_aa_del_ex(aa_v, key, keySize, keyKind, NULL, NULL);
}

size_t _d_aa_len(void *aa_v) {
    if (!aa_v) return 0;
    return ((PirAA *)aa_v)->len;
}

void _d_aa_keys(void *aa_v, size_t keySize, void *outSlice_v) {
    DSlice *out = (DSlice *)outSlice_v;
    if (!aa_v) { out->length = 0; out->ptr = NULL; return; }
    PirAA *aa = (PirAA *)aa_v;
    unsigned char *buf = (unsigned char *)malloc(aa->len * keySize + 1);
    if (!buf) _d_oom_error();
    size_t k = 0;
    for (size_t i = 0; i < aa->cap; i++) {
        if (aa->entries[i].occupied == 1) {
            memcpy(buf + k * keySize, aa->entries[i].key, keySize);
            k++;
        }
    }
    out->length = k;
    out->ptr = buf;
}

void _d_aa_values(void *aa_v, size_t valSize, void *outSlice_v) {
    DSlice *out = (DSlice *)outSlice_v;
    if (!aa_v) { out->length = 0; out->ptr = NULL; return; }
    PirAA *aa = (PirAA *)aa_v;
    unsigned char *buf = (unsigned char *)malloc(aa->len * valSize + 1);
    if (!buf) _d_oom_error();
    size_t k = 0;
    for (size_t i = 0; i < aa->cap; i++) {
        if (aa->entries[i].occupied == 1) {
            memcpy(buf + k * valSize, aa->entries[i].val, valSize);
            k++;
        }
    }
    out->length = k;
    out->ptr = buf;
}

int _d_aa_iter(void *aa_v, size_t *idx, void **outKey, void **outVal) {
    if (!aa_v) return 0;
    PirAA *aa = (PirAA *)aa_v;
    while (*idx < aa->cap) {
        size_t cur = (*idx)++;
        if (aa->entries[cur].occupied == 1) {
            if (outKey) *outKey = aa->entries[cur].key;
            if (outVal) *outVal = aa->entries[cur].val;
            return 1;
        }
    }
    return 0;
}

/* ========================================================================= */
/* Assertions, Bounds Errors, Exceptions, and Main Wrapper                   */
/* ========================================================================= */

void _d_assert(DSlice file, uint32_t line) {
    fprintf(stderr, "Assertion failure at %.*s:%u\n",
            (int)file.length, file.ptr ? (const char *)file.ptr : "<unknown>", line);
    abort();
}

void _d_assert_msg(DSlice msg, DSlice file, uint32_t line) {
    fprintf(stderr, "Assertion failure at %.*s:%u: %.*s\n",
            (int)file.length, file.ptr ? (const char *)file.ptr : "<unknown>", line,
            (int)msg.length, msg.ptr ? (const char *)msg.ptr : "");
    abort();
}

void _d_assertp(const char *file, uint32_t line) {
    fprintf(stderr, "Assertion failure at %s:%u\n", file ? file : "<unknown>", line);
    abort();
}

void _d_arraybounds(DSlice file, uint32_t line) {
    fprintf(stderr, "Range violation at %.*s:%u\n",
            (int)file.length, file.ptr ? (const char *)file.ptr : "<unknown>", line);
    abort();
}

void _d_switch_error(DSlice file, uint32_t line) {
    fprintf(stderr, "Final switch failure at %.*s:%u\n",
            (int)file.length, file.ptr ? (const char *)file.ptr : "<unknown>", line);
    abort();
}

void _d_throw(void *obj) {
    __pir_unwind_resume(obj);
}
