/* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Portable C99 runtime for dmd-pir (DMD v2.114.0 frontend -> PIR v1.0.0 HIR).
 * Zero direct OS headers or syscalls: all OS operations route through the
 * PIR Platform Abstraction Layer (runtime/pir_os.h).
 */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../runtime/pir_os.h"

/* ========================================================================= */
/* PIR Exception Runtime Integration (runtime/pir_rt.c)                      */
/* ========================================================================= */

extern void __pir_unwind_resume(void *exn);

/* ========================================================================= */
/* Portable PAL-Backed Shims & Driver Helpers                                */
/* ========================================================================= */

static int g_dmd_pir_errno = 0;

static int dmd_pir_map_err(int32_t rc) {
    switch (rc) {
        case PIR_OK:        return 0;
        case PIR_ERR_NOENT: return 2;   /* ENOENT */
        case PIR_ERR_INTR:  return 4;   /* EINTR */
        case PIR_ERR_NOMEM: return 12;  /* ENOMEM */
        case PIR_ERR_ACCES: return 13;  /* EACCES */
        case PIR_ERR_EXIST: return 17;  /* EEXIST */
        case PIR_ERR_ISDIR: return 21;  /* EISDIR */
        case PIR_ERR_INVAL: return 22;  /* EINVAL */
        case PIR_ERR_RANGE: return 34;  /* ERANGE */
        default:            return 5;   /* EIO */
    }
}

static int dmd_pir_set_err(int32_t rc) {
    g_dmd_pir_errno = dmd_pir_map_err(rc);
    return -1;
}

FILE *__dmd_pir_stdin(void)  { return stdin; }
FILE *__dmd_pir_stdout(void) { return stdout; }
FILE *__dmd_pir_stderr(void) { return stderr; }
int  *__dmd_pir_errno_ptr(void) { return &g_dmd_pir_errno; }

int __dmd_pir_isnan(double x)    { return isnan(x) ? 1 : 0; }
int __dmd_pir_isinf(double x)    { return isinf(x) ? 1 : 0; }
int __dmd_pir_isfinite(double x) { return isfinite(x) ? 1 : 0; }

typedef struct {
    uint32_t st_mode;
    uint32_t _pad;
    int64_t  st_size;
    int64_t  st_mtime;
} PirStat;

static void fill_pir_stat_pal(PirStat *dst, int32_t kind, int32_t mode,
                              int64_t size, int64_t mtime_ns) {
    memset(dst, 0, sizeof(*dst));
    uint32_t m = (uint32_t)(mode & 07777);
    if (kind == PIR_FILE_DIR)       m |= 0x4000u;
    else if (kind == PIR_FILE_REG)  m |= 0x8000u;
    else if (kind == PIR_FILE_LINK) m |= 0xA000u;
    dst->st_mode  = m;
    dst->st_size  = size;
    dst->st_mtime = mtime_ns / 1000000000LL;
}

int __dmd_pir_stat(const char *path, PirStat *buf) {
    int32_t kind = 0, mode = 0;
    int64_t size = 0, mtime_ns = 0;
    int32_t rc = __pir_os_path_stat(path, 1, &kind, &mode, &size, &mtime_ns);
    if (rc != PIR_OK) return dmd_pir_set_err(rc);
    if (buf) fill_pir_stat_pal(buf, kind, mode, size, mtime_ns);
    return 0;
}

int __dmd_pir_lstat(const char *path, PirStat *buf) {
    int32_t kind = 0, mode = 0;
    int64_t size = 0, mtime_ns = 0;
    int32_t rc = __pir_os_path_stat(path, 0, &kind, &mode, &size, &mtime_ns);
    if (rc != PIR_OK) return dmd_pir_set_err(rc);
    if (buf) fill_pir_stat_pal(buf, kind, mode, size, mtime_ns);
    return 0;
}

int __dmd_pir_fstat(int fd, PirStat *buf) {
    int32_t kind = 0, mode = 0;
    int64_t size = 0, mtime_ns = 0;
    int32_t rc = __pir_os_fd_stat((int32_t)fd, &kind, &mode, &size, &mtime_ns);
    if (rc != PIR_OK) return dmd_pir_set_err(rc);
    if (buf) fill_pir_stat_pal(buf, kind, mode, size, mtime_ns);
    return 0;
}

int __dmd_pir_open(const char *path, int flags, ...) {
    int32_t pflags = 0;
    int acc = flags & 3;
    if (acc == 0)      pflags |= PIR_O_RDONLY;
    else if (acc == 1) pflags |= PIR_O_WRONLY;
    else if (acc == 2) pflags |= PIR_O_RDWR;
    if (flags & 0x0100) pflags |= PIR_O_CREAT;
    if (flags & 0x0200) pflags |= PIR_O_TRUNC;
    if (flags & 0x0400) pflags |= PIR_O_APPEND;
    int32_t mode = 0666;
    if (flags & 0x0100) {
        va_list ap;
        va_start(ap, flags);
        mode = (int32_t)va_arg(ap, int);
        va_end(ap);
    }
    int32_t fd = __pir_os_fd_open(path, pflags, mode);
    if (fd < 0) return dmd_pir_set_err(fd);
    return (int)fd;
}

int __dmd_pir_close(int fd) {
    int32_t rc = __pir_os_fd_close((int32_t)fd);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

int64_t __dmd_pir_read(int fd, void *buf, size_t count) {
    int64_t n = __pir_os_fd_read((int32_t)fd, buf, (int64_t)count);
    if (n < 0) return (int64_t)dmd_pir_set_err((int32_t)n);
    return n;
}

int64_t __dmd_pir_write(int fd, const void *buf, size_t count) {
    int64_t n = __pir_os_fd_write((int32_t)fd, buf, (int64_t)count);
    if (n < 0) return (int64_t)dmd_pir_set_err((int32_t)n);
    return n;
}

int __dmd_pir_unlink(const char *path) {
    int32_t rc = __pir_os_path_unlink(path);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

int __dmd_pir_rmdir(const char *path) {
    int32_t rc = __pir_os_rmdir(path);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

int __dmd_pir_isatty(int fd) {
    return (int)__pir_os_fd_isatty((int32_t)fd);
}

char *__dmd_pir_getcwd(char *buf, size_t size) {
    int allocated = 0;
    size_t cap = size;
    char *dst = buf;
    if (!dst) {
        cap = size ? size : 4096u;
        dst = (char *)__pir_os_alloc((int64_t)cap);
        if (!dst) {
            g_dmd_pir_errno = 12;
            return NULL;
        }
        allocated = 1;
    }
    int32_t rc = __pir_os_getcwd(dst, (int64_t)cap);
    if (rc != PIR_OK) {
        if (allocated) __pir_os_free(dst);
        (void)dmd_pir_set_err(rc);
        return NULL;
    }
    return dst;
}

int __dmd_pir_ftruncate(int fd, int64_t length) {
    int32_t rc = __pir_os_fd_truncate((int32_t)fd, length);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

int __dmd_pir_getpid(void) {
    return (int)__pir_os_getpid();
}

int __dmd_pir_access(const char *path, int mode) {
    int32_t mask = PIR_ACCESS_EXISTS;
    if (mode & 1) mask |= PIR_ACCESS_X;
    if (mode & 2) mask |= PIR_ACCESS_W;
    if (mode & 4) mask |= PIR_ACCESS_R;
    int32_t rc = __pir_os_path_access(path, mask);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

int __dmd_pir_mkdir(const char *path, uint32_t mode) {
    int32_t rc = __pir_os_mkdir(path, (int32_t)mode);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

typedef struct {
    uint64_t d_ino;
    uint8_t  d_type;
    char     d_name[256];
} PirDirent;

static PirDirent g_pir_dirent;

void *__dmd_pir_opendir(const char *name) {
    void *d = __pir_os_dir_open(name);
    if (!d) g_dmd_pir_errno = 2;
    return d;
}

int __dmd_pir_closedir(void *dirp) {
    int32_t rc = __pir_os_dir_close(dirp);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

PirDirent *__dmd_pir_readdir(void *dirp) {
    int32_t kind = PIR_FILE_NONE;
    memset(&g_pir_dirent, 0, sizeof(g_pir_dirent));
    int64_t rc = __pir_os_dir_next(dirp, g_pir_dirent.d_name,
                                   (int64_t)sizeof(g_pir_dirent.d_name), &kind);
    if (rc <= 0) {
        if (rc < 0) (void)dmd_pir_set_err((int32_t)rc);
        return NULL;
    }
    g_pir_dirent.d_ino = 1;
    if (kind == PIR_FILE_DIR)       g_pir_dirent.d_type = 4;  /* DT_DIR */
    else if (kind == PIR_FILE_REG)  g_pir_dirent.d_type = 8;  /* DT_REG */
    else if (kind == PIR_FILE_LINK) g_pir_dirent.d_type = 10; /* DT_LNK */
    else                            g_pir_dirent.d_type = 0;  /* DT_UNKNOWN */
    return &g_pir_dirent;
}

int __dmd_pir_setenv(const char *name, const char *value, int overwrite) {
    int32_t rc = __pir_os_setenv(name, value, (int32_t)overwrite);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

int __dmd_pir_unsetenv(const char *name) {
    int32_t rc = __pir_os_unsetenv(name);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

char *__dmd_pir_realpath(const char *path, char *resolved_path) {
    if (resolved_path) {
        int64_t n = __pir_os_realpath(path, resolved_path, 4096);
        if (n < 0) {
            (void)dmd_pir_set_err((int32_t)n);
            return NULL;
        }
        return resolved_path;
    }
    int64_t need = __pir_os_realpath(path, NULL, 0);
    if (need < 0) {
        (void)dmd_pir_set_err((int32_t)need);
        return NULL;
    }
    char *buf = (char *)__pir_os_alloc(need + 1);
    if (!buf) {
        g_dmd_pir_errno = 12;
        return NULL;
    }
    int64_t n = __pir_os_realpath(path, buf, need + 1);
    if (n < 0) {
        __pir_os_free(buf);
        (void)dmd_pir_set_err((int32_t)n);
        return NULL;
    }
    return buf;
}

int64_t __dmd_pir_monotime_ns(void) {
    return __pir_os_clock_mono_ns();
}

int __dmd_pir_mkdtemp(const char *prefix, char *out_buf, size_t out_cap) {
    int32_t rc = __pir_os_mkdtemp(prefix, out_buf, (int64_t)out_cap);
    return rc == PIR_OK ? 0 : dmd_pir_set_err(rc);
}

int __dmd_pir_run_process(const char *const *argv) {
    if (!argv || !argv[0]) return 1;
    void *proc = __pir_os_proc_spawn(argv[0], argv, PIR_PROC_SEARCH_PATH);
    if (!proc) {
        fprintf(stderr, "dmd-pir: failed to execute '%s'\n", argv[0]);
        return 127;
    }
    int32_t rc = __pir_os_proc_wait(proc);
    __pir_os_proc_free(proc);
    return rc < 0 ? 1 : (int)rc;
}

int __dmd_pir_run_process_capture(const char *const *argv, char *out_buf,
                                  size_t out_cap, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (out_buf && out_cap > 0) out_buf[0] = '\0';
    if (!argv || !argv[0]) return 1;
    void *proc = __pir_os_proc_spawn(argv[0], argv,
                                     PIR_PROC_SEARCH_PATH | PIR_PROC_CAPTURE_OUT);
    if (!proc) return 127;
    size_t total = 0;
    char drain[256];
    for (;;) {
        if (out_buf && out_cap > 1 && total + 1 < out_cap) {
            int64_t n = __pir_os_proc_read(proc, out_buf + total,
                                           (int64_t)(out_cap - 1 - total));
            if (n <= 0) break;
            total += (size_t)n;
        } else {
            int64_t n = __pir_os_proc_read(proc, drain, (int64_t)sizeof(drain));
            if (n <= 0) break;
        }
    }
    if (out_buf && out_cap > 0) out_buf[total] = '\0';
    if (out_len) *out_len = total;
    int32_t rc = __pir_os_proc_wait(proc);
    __pir_os_proc_free(proc);
    return rc < 0 ? 1 : (int)rc;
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
    __pir_os_abort();
}

void *__dmd_pir_alloc(size_t sz) {
    void *p = __pir_os_calloc(1, (int64_t)(sz ? sz : 1));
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
    void *p = __pir_os_alloc((int64_t)(bytes + 1));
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
    unsigned char *out = (unsigned char *)__pir_os_alloc((int64_t)(bytes + 1));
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
    unsigned char *p = (unsigned char *)__pir_os_alloc((int64_t)(new_bytes + 1));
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

void *_d_arrayappendcd(void *arr_v, uint32_t c) {
    DSlice *arr = (DSlice *)arr_v;
    unsigned char buf[4];
    size_t n = 0;
    if (c <= 0x7Fu) {
        buf[0] = (unsigned char)c;
        n = 1;
    } else if (c <= 0x7FFu) {
        buf[0] = (unsigned char)(0xC0u | (c >> 6));
        buf[1] = (unsigned char)(0x80u | (c & 0x3Fu));
        n = 2;
    } else if (c <= 0xFFFFu) {
        buf[0] = (unsigned char)(0xE0u | (c >> 12));
        buf[1] = (unsigned char)(0x80u | ((c >> 6) & 0x3Fu));
        buf[2] = (unsigned char)(0x80u | (c & 0x3Fu));
        n = 3;
    } else if (c <= 0x10FFFFu) {
        buf[0] = (unsigned char)(0xF0u | (c >> 18));
        buf[1] = (unsigned char)(0x80u | ((c >> 12) & 0x3Fu));
        buf[2] = (unsigned char)(0x80u | ((c >> 6) & 0x3Fu));
        buf[3] = (unsigned char)(0x80u | (c & 0x3Fu));
        n = 4;
    } else {
        buf[0] = 0xEFu;
        buf[1] = 0xBFu;
        buf[2] = 0xBDu;
        n = 3;
    }
    size_t old_len = arr->length;
    unsigned char *p = (unsigned char *)_d_arrayappendcTX(1, arr_v, n);
    memcpy(p + old_len, buf, n);
    return p;
}

void *_d_arrayappendwd(void *arr_v, uint32_t c) {
    DSlice *arr = (DSlice *)arr_v;
    uint16_t buf[2];
    size_t n = 0;
    if (c <= 0xFFFFu) {
        buf[0] = (uint16_t)c;
        n = 1;
    } else if (c <= 0x10FFFFu) {
        uint32_t u = c - 0x10000u;
        buf[0] = (uint16_t)(0xD800u | (u >> 10));
        buf[1] = (uint16_t)(0xDC00u | (u & 0x3FFu));
        n = 2;
    } else {
        buf[0] = 0xFFFDu;
        n = 1;
    }
    size_t old_len = arr->length;
    uint16_t *p = (uint16_t *)_d_arrayappendcTX(2, arr_v, n);
    memcpy(p + old_len, buf, n * sizeof(uint16_t));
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
    unsigned char *p = (unsigned char *)__pir_os_alloc((int64_t)(new_bytes + 1));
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
 * Returns: -1 (lt), 0 (eq), 1 (gt), or 2 (unordered / IEEE-754 NaN).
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
                    if (pa[i] != pb[i]) return 2;
                }
                break;
            }
            case 9: {
                const double *pa = (const double *)a;
                const double *pb = (const double *)b;
                for (size_t i = 0; i < n; i++) {
                    if (pa[i] < pb[i]) return -1;
                    if (pa[i] > pb[i]) return 1;
                    if (pa[i] != pb[i]) return 2;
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
    void *obj = __pir_os_calloc(1, (int64_t)sz);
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

static int iface_find_offset(const PirClassInfo *iface_ci, const PirClassInfo *target,
                             size_t cur_off, size_t *out_off) {
    if (!iface_ci) return 0;
    if (iface_ci == target) {
        *out_off = cur_off;
        return 1;
    }
    const PirInterface *bases = (const PirInterface *)iface_ci->interfaces.ptr;
    for (size_t i = 0; i < iface_ci->interfaces.length; i++) {
        if (iface_find_offset(bases[i].classinfo, target, cur_off + bases[i].offset, out_off)) {
            return 1;
        }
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
            size_t found_off = 0;
            if (iface_find_offset(ifaces[i].classinfo, target, ifaces[i].offset, &found_off)) {
                return (unsigned char *)obj + found_off;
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
    int          key_kind; /* 0 = bytes, >0 = DSlice elem size, -4 = f32, -8 = f64 */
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
            __pir_os_free(ks->ptr);
        }
        __pir_os_free(e->key);
        e->key = NULL;
    }
    if (e->val) {
        __pir_os_free(e->val);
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
    if (key_kind == -4 && key_size == sizeof(float)) {
        float fv;
        memcpy(&fv, key, sizeof(fv));
        if (fv == 0.0f) fv = 0.0f;
        return aa_hash_bytes((const unsigned char *)&fv, sizeof(fv));
    }
    if (key_kind == -8 && key_size == sizeof(double)) {
        double dv;
        memcpy(&dv, key, sizeof(dv));
        if (dv == 0.0) dv = 0.0;
        return aa_hash_bytes((const unsigned char *)&dv, sizeof(dv));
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
    if (key_kind == -4 && key_size == sizeof(float)) {
        float fa, fb;
        memcpy(&fa, a, sizeof(fa));
        memcpy(&fb, b, sizeof(fb));
        if (fa == 0.0f) fa = 0.0f;
        if (fb == 0.0f) fb = 0.0f;
        return memcmp(&fa, &fb, sizeof(fa)) == 0;
    }
    if (key_kind == -8 && key_size == sizeof(double)) {
        double da, db;
        memcpy(&da, a, sizeof(da));
        memcpy(&db, b, sizeof(db));
        if (da == 0.0) da = 0.0;
        if (db == 0.0) db = 0.0;
        return memcmp(&da, &db, sizeof(da)) == 0;
    }
    return memcmp(a, b, key_size) == 0;
}

void *_d_aa_new(size_t keySize, size_t valSize, int keyKind) {
    PirAA *aa = (PirAA *)__pir_os_calloc(1, (int64_t)sizeof(PirAA));
    if (!aa) _d_oom_error();
    aa->cap = 16;
    aa->entries = (PirAAEntry *)__pir_os_calloc((int64_t)aa->cap, (int64_t)sizeof(PirAAEntry));
    if (!aa->entries) _d_oom_error();
    aa->key_size = keySize;
    aa->val_size = valSize;
    aa->key_kind = keyKind;
    return aa;
}

static void aa_grow(PirAA *aa) {
    size_t new_cap = (aa->len * 2 >= aa->cap) ? (aa->cap * 2) : aa->cap;
    PirAAEntry *ne = (PirAAEntry *)__pir_os_calloc((int64_t)new_cap, (int64_t)sizeof(PirAAEntry));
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
    __pir_os_free(aa->entries);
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
            dst->key = __pir_os_alloc((int64_t)(aa->key_size ? aa->key_size : 1));
            dst->val = __pir_os_calloc(1, (int64_t)(aa->val_size ? aa->val_size : 1));
            if (!dst->key || !dst->val) _d_oom_error();
            memcpy(dst->key, key, aa->key_size);
            if (aa->key_kind > 0) {
                DSlice *ks = (DSlice *)dst->key;
                ks->ptr = _d_arraydup((size_t)aa->key_kind, ks->ptr, ks->length);
            } else if (aa->key_kind == -4 && aa->key_size == sizeof(float)) {
                float fv;
                memcpy(&fv, dst->key, sizeof(fv));
                if (fv == 0.0f) { fv = 0.0f; memcpy(dst->key, &fv, sizeof(fv)); }
            } else if (aa->key_kind == -8 && aa->key_size == sizeof(double)) {
                double dv;
                memcpy(&dv, dst->key, sizeof(dv));
                if (dv == 0.0) { dv = 0.0; memcpy(dst->key, &dv, sizeof(dv)); }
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
    unsigned char *buf = (unsigned char *)__pir_os_alloc((int64_t)(aa->len * keySize + 1));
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
    unsigned char *buf = (unsigned char *)__pir_os_alloc((int64_t)(aa->len * valSize + 1));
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
    __pir_os_abort();
}

void _d_assert_msg(DSlice msg, DSlice file, uint32_t line) {
    fprintf(stderr, "Assertion failure at %.*s:%u: %.*s\n",
            (int)file.length, file.ptr ? (const char *)file.ptr : "<unknown>", line,
            (int)msg.length, msg.ptr ? (const char *)msg.ptr : "");
    __pir_os_abort();
}

void _d_assertp(const char *file, uint32_t line) {
    fprintf(stderr, "Assertion failure at %s:%u\n", file ? file : "<unknown>", line);
    __pir_os_abort();
}

void _d_arraybounds(DSlice file, uint32_t line) {
    fprintf(stderr, "Range violation at %.*s:%u\n",
            (int)file.length, file.ptr ? (const char *)file.ptr : "<unknown>", line);
    __pir_os_abort();
}

void _d_switch_error(DSlice file, uint32_t line) {
    fprintf(stderr, "Final switch failure at %.*s:%u\n",
            (int)file.length, file.ptr ? (const char *)file.ptr : "<unknown>", line);
    __pir_os_abort();
}

void _d_throw(void *obj) {
    __pir_unwind_resume(obj);
}
