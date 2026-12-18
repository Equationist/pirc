/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * POSIX Platform Abstraction Layer (macOS, Linux, BSD) for PIR runtimes.
 * Implements the frontend-independent ABI declared in runtime/pir_os.h.
 */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#else
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#endif

#include "pir_os.h"

#ifdef __APPLE__
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <crt_externs.h>
#include <mach-o/dyld.h>
#else
extern char **environ;
#endif

extern void __pir_unwind_resume(void *exn);

/* =========================================================================
 * Error Translation
 * ========================================================================= */

static int32_t pir_map_errno(int err) {
    switch (err) {
        case 0:            return PIR_OK;
        case ENOENT:
        case ENOTDIR:
        case ENAMETOOLONG: return PIR_ERR_NOENT;
        case EEXIST:       return PIR_ERR_EXIST;
        case EACCES:
        case EPERM:
        case EROFS:        return PIR_ERR_ACCES;
        case EISDIR:       return PIR_ERR_ISDIR;
        case ETIMEDOUT:    return PIR_ERR_TIMEDOUT;
        case ENOMEM:       return PIR_ERR_NOMEM;
        case EINVAL:       return PIR_ERR_INVAL;
        case EINTR:        return PIR_ERR_INTR;
        case ERANGE:       return PIR_ERR_RANGE;
        default:           return PIR_ERR_GENERIC;
    }
}

/* =========================================================================
 * Memory / Flush / Process (shared)
 * ========================================================================= */

#include "pir_os_common.inc"

/* =========================================================================
 * Time
 * ========================================================================= */

int64_t __pir_os_clock_wall_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return INT64_MIN;
    }
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

int64_t __pir_os_clock_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

void __pir_os_sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    const int64_t max_slice = 3600LL * 1000000000LL;
    while (ns > 0) {
        int64_t chunk = (ns > max_slice) ? max_slice : ns;
        struct timespec req, rem;
        req.tv_sec  = (time_t)(chunk / 1000000000LL);
        req.tv_nsec = (long)(chunk % 1000000000LL);
        while (nanosleep(&req, &rem) != 0) {
            if (errno != EINTR) return;
            req = rem;
        }
        ns -= chunk;
    }
}

int32_t __pir_os_local_time_fields(int64_t wall_ns, int32_t *out_8) {
    if (!out_8) return PIR_ERR_INVAL;
    int64_t sec = wall_ns / 1000000000LL;
    int64_t rem = wall_ns % 1000000000LL;
    if (rem < 0) {
        sec -= 1;
        rem += 1000000000LL;
    }
    time_t t = (time_t)sec;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return PIR_ERR_RANGE;
    out_8[0] = (int32_t)(tmv.tm_year + 1900);
    out_8[1] = (int32_t)(tmv.tm_mon + 1);
    out_8[2] = (int32_t)tmv.tm_mday;
    out_8[3] = (int32_t)tmv.tm_hour;
    out_8[4] = (int32_t)tmv.tm_min;
    out_8[5] = (int32_t)tmv.tm_sec;
    out_8[6] = (int32_t)(rem / 1000000LL);
    out_8[7] = (int32_t)tmv.tm_wday;
    return PIR_OK;
}

/* =========================================================================
 * Files / FS / Environment / Process
 * ========================================================================= */

int32_t __pir_os_fd_open(const char *path, int32_t flags, int32_t mode) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    int oflags = 0;
    if ((flags & PIR_O_RDWR) != 0)        oflags |= O_RDWR;
    else if ((flags & PIR_O_WRONLY) != 0) oflags |= O_WRONLY;
    else                                  oflags |= O_RDONLY;
    if ((flags & PIR_O_CREAT) != 0)  oflags |= O_CREAT;
    if ((flags & PIR_O_TRUNC) != 0)  oflags |= O_TRUNC;
    if ((flags & PIR_O_APPEND) != 0) oflags |= O_APPEND;
    if ((flags & PIR_O_EXCL) != 0)   oflags |= O_EXCL;

    mode_t pmode = (mode > 0) ? (mode_t)mode : (mode_t)0666;
    int fd;
    do {
        fd = open(path, oflags, pmode);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return pir_map_errno(errno);

    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        close(fd);
        return PIR_ERR_ISDIR;
    }
    return (int32_t)fd;
}

int32_t __pir_os_fd_close(int32_t fd) {
    if (fd < 0) return PIR_ERR_INVAL;
    if (close((int)fd) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int64_t __pir_os_fd_read(int32_t fd, void *buf, int64_t len) {
    if (fd < 0 || (!buf && len > 0) || len < 0) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    size_t chunk = ((uint64_t)len > (uint64_t)SSIZE_MAX) ? (size_t)SSIZE_MAX : (size_t)len;
    ssize_t n;
    do {
        n = read((int)fd, buf, chunk);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return (int64_t)pir_map_errno(errno);
    return (int64_t)n;
}

int64_t __pir_os_fd_write(int32_t fd, const void *buf, int64_t len) {
    if (fd < 0 || (!buf && len > 0) || len < 0) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    const uint8_t *p = (const uint8_t *)buf;
    int64_t total = 0;
    while (total < len) {
        int64_t rem = len - total;
        size_t chunk = ((uint64_t)rem > (uint64_t)SSIZE_MAX) ? (size_t)SSIZE_MAX : (size_t)rem;
        ssize_t n;
        do {
            n = write((int)fd, p + total, chunk);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            return (total > 0) ? total : (int64_t)pir_map_errno(errno);
        }
        if (n == 0) break;
        total += (int64_t)n;
    }
    return total;
}

int64_t __pir_os_fd_seek(int32_t fd, int64_t offset, int32_t whence) {
    if (fd < 0) return PIR_ERR_INVAL;
    int w;
    switch (whence) {
        case PIR_SEEK_SET: w = SEEK_SET; break;
        case PIR_SEEK_CUR: w = SEEK_CUR; break;
        case PIR_SEEK_END: w = SEEK_END; break;
        default: return PIR_ERR_INVAL;
    }
    off_t pos = lseek((int)fd, (off_t)offset, w);
    if (pos < 0) return (int64_t)pir_map_errno(errno);
    return (int64_t)pos;
}

int64_t __pir_os_fd_size(int32_t fd) {
    if (fd < 0) return PIR_ERR_INVAL;
    struct stat st;
    if (fstat((int)fd, &st) != 0) return (int64_t)pir_map_errno(errno);
    return (int64_t)st.st_size;
}

int32_t __pir_os_fd_truncate(int32_t fd, int64_t size) {
    if (fd < 0 || size < 0) return PIR_ERR_INVAL;
    int rc;
    do {
        rc = ftruncate((int)fd, (off_t)size);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int32_t __pir_os_fd_isatty(int32_t fd) {
    if (fd < 0) return 0;
    return isatty((int)fd) ? 1 : 0;
}

static void pir_copy_str_out(const char *src, size_t len, char *out_buf, int64_t out_cap) {
    if (!out_buf || out_cap <= 0) return;
    uint64_t avail_u = (uint64_t)(out_cap - 1);
    size_t avail = (avail_u > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)avail_u;
    size_t copy = (len < avail) ? len : avail;
    if (copy > 0u) memcpy(out_buf, src, copy);
    out_buf[copy] = '\0';
}

static int32_t pir_stat_kind(mode_t m) {
    if (S_ISREG(m)) return PIR_FILE_REG;
    if (S_ISDIR(m)) return PIR_FILE_DIR;
    if (S_ISLNK(m)) return PIR_FILE_LINK;
    return PIR_FILE_OTHER;
}

static void pir_fill_stat(const struct stat *st, int32_t *out_kind, int32_t *out_mode,
                          int64_t *out_size, int64_t *out_mtime_ns) {
    if (out_kind) *out_kind = pir_stat_kind(st->st_mode);
    if (out_mode) *out_mode = (int32_t)(st->st_mode & (mode_t)07777);
    if (out_size) *out_size = (int64_t)st->st_size;
    if (out_mtime_ns) {
#ifdef __APPLE__
        *out_mtime_ns = (int64_t)st->st_mtimespec.tv_sec * 1000000000LL
                      + (int64_t)st->st_mtimespec.tv_nsec;
#else
        *out_mtime_ns = (int64_t)st->st_mtim.tv_sec * 1000000000LL
                      + (int64_t)st->st_mtim.tv_nsec;
#endif
    }
}

static int32_t pir_wait_decode(int status) {
    if (WIFEXITED(status))   return (int32_t)WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return (int32_t)(128 + WTERMSIG(status));
    return PIR_ERR_GENERIC;
}

static char *pir_readlink_alloc(const char *path, size_t *out_len) {
    size_t cap = 256u;
    for (;;) {
        char *buf = (char *)malloc(cap);
        if (!buf) {
            errno = ENOMEM;
            return NULL;
        }
        ssize_t n = readlink(path, buf, cap);
        if (n < 0) {
            int saved = errno;
            free(buf);
            errno = saved;
            return NULL;
        }
        if ((size_t)n < cap) {
            buf[(size_t)n] = '\0';
            *out_len = (size_t)n;
            return buf;
        }
        free(buf);
        if (cap > (size_t)1u << 20) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        cap *= 2u;
    }
}

static void pir_resolve_temp_dir(const char **out_dir, size_t *out_len) {
    const char *tmpd = getenv("TMPDIR");
    if (!tmpd || tmpd[0] == '\0') tmpd = "/tmp";
    size_t len = strlen(tmpd);
    while (len > 1u && tmpd[len - 1u] == '/') --len;
    *out_dir = tmpd;
    *out_len = len;
}

int32_t __pir_os_fd_stat(int32_t fd, int32_t *out_kind, int32_t *out_mode,
                         int64_t *out_size, int64_t *out_mtime_ns) {
    if (fd < 0) return PIR_ERR_INVAL;
    struct stat st;
    if (fstat((int)fd, &st) != 0) return pir_map_errno(errno);
    pir_fill_stat(&st, out_kind, out_mode, out_size, out_mtime_ns);
    return PIR_OK;
}

int32_t __pir_os_fd_poll_read(int32_t fd, int64_t timeout_ns) {
    if (fd < 0) return PIR_ERR_INVAL;
    struct pollfd pfd;
    pfd.fd = (int)fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int64_t deadline = 0;
    if (timeout_ns > 0) {
        int64_t now = __pir_os_clock_mono_ns();
        deadline = (now > INT64_MAX - timeout_ns) ? INT64_MAX : (now + timeout_ns);
    }

    for (;;) {
        int timeout_ms = 0;
        if (timeout_ns < 0) {
            timeout_ms = -1;
        } else if (timeout_ns > 0) {
            int64_t rem = deadline - __pir_os_clock_mono_ns();
            if (rem <= 0) {
                timeout_ms = 0;
            } else {
                int64_t ms = (rem / 1000000LL) + ((rem % 1000000LL) != 0 ? 1LL : 0LL);
                timeout_ms = (ms > (int64_t)INT_MAX) ? INT_MAX : (int)ms;
            }
        }
        int rc = poll(&pfd, 1u, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                if (timeout_ns > 0 && __pir_os_clock_mono_ns() >= deadline) return 0;
                continue;
            }
            return pir_map_errno(errno);
        }
        if (rc == 0) return 0;
        if ((pfd.revents & POLLNVAL) != 0) return PIR_ERR_INVAL;
        if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) return 1;
        return 0;
    }
}

int32_t __pir_os_path_unlink(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (unlink(path) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int32_t __pir_os_path_exists(const char *path) {
    if (!path || path[0] == '\0') return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 2 : 1;
}

int32_t __pir_os_path_stat(const char *path, int32_t follow_links,
                           int32_t *out_kind, int32_t *out_mode,
                           int64_t *out_size, int64_t *out_mtime_ns) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    struct stat st;
    int rc = follow_links ? stat(path, &st) : lstat(path, &st);
    if (rc != 0) return pir_map_errno(errno);
    pir_fill_stat(&st, out_kind, out_mode, out_size, out_mtime_ns);
    return PIR_OK;
}

int32_t __pir_os_path_rename(const char *old_path, const char *new_path) {
    if (!old_path || !new_path) return PIR_ERR_INVAL;
    if (old_path[0] == '\0' || new_path[0] == '\0') return PIR_ERR_NOENT;
    if (rename(old_path, new_path) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int32_t __pir_os_path_chmod(const char *path, int32_t mode) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (mode < 0) return PIR_ERR_INVAL;
    if (chmod(path, (mode_t)mode) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int32_t __pir_os_path_access(const char *path, int32_t mode_mask) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (mode_mask < 0 || (mode_mask & ~(PIR_ACCESS_R | PIR_ACCESS_W | PIR_ACCESS_X)) != 0) {
        return PIR_ERR_INVAL;
    }
    int amode = 0;
    if (mode_mask == PIR_ACCESS_EXISTS) {
        amode = F_OK;
    } else {
        if ((mode_mask & PIR_ACCESS_R) != 0) amode |= R_OK;
        if ((mode_mask & PIR_ACCESS_W) != 0) amode |= W_OK;
        if ((mode_mask & PIR_ACCESS_X) != 0) amode |= X_OK;
    }
    if (access(path, amode) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int32_t __pir_os_mkdir(const char *path, int32_t mode) {
    if (!path || path[0] == '\0') return PIR_ERR_INVAL;
    mode_t pmode = (mode > 0) ? (mode_t)mode : (mode_t)0755;
    if (mkdir(path, pmode) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

static int32_t pir_mkdir_one(const char *path) {
    if (mkdir(path, 0755) == 0) return PIR_OK;
    if (errno == EEXIST) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return PIR_OK;
        return PIR_ERR_EXIST;
    }
    return pir_map_errno(errno);
}

int32_t __pir_os_mkdir_p(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_INVAL;
    size_t len = strlen(path);
    char *buf = (char *)malloc(len + 1u);
    if (!buf) return PIR_ERR_NOMEM;
    memcpy(buf, path, len + 1u);
    while (len > 1u && buf[len - 1u] == '/') {
        buf[--len] = '\0';
    }
    int32_t res = PIR_OK;
    for (size_t i = 1u; i < len && res == PIR_OK; ++i) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            res = pir_mkdir_one(buf);
            buf[i] = '/';
        }
    }
    if (res == PIR_OK) {
        res = pir_mkdir_one(buf);
    }
    free(buf);
    return res;
}

int32_t __pir_os_rmdir(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (rmdir(path) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int32_t __pir_os_chdir(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (chdir(path) != 0) return pir_map_errno(errno);
    return PIR_OK;
}

int64_t __pir_os_realpath(const char *path, char *out_buf, int64_t out_cap) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    char *resolved = realpath(path, NULL);
    if (!resolved) return (int64_t)pir_map_errno(errno);
    size_t len = strlen(resolved);
    pir_copy_str_out(resolved, len, out_buf, out_cap);
    free(resolved);
    return (int64_t)len;
}

int64_t __pir_os_readlink(const char *path, char *out_buf, int64_t out_cap) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    size_t len = 0u;
    char *target = pir_readlink_alloc(path, &len);
    if (!target) return (int64_t)pir_map_errno(errno);
    pir_copy_str_out(target, len, out_buf, out_cap);
    free(target);
    return (int64_t)len;
}

int64_t __pir_os_temp_dir(char *out_buf, int64_t out_cap) {
    const char *tmpd = NULL;
    size_t len = 0u;
    pir_resolve_temp_dir(&tmpd, &len);
    pir_copy_str_out(tmpd, len, out_buf, out_cap);
    return (int64_t)len;
}

int32_t __pir_os_mkdtemp(const char *prefix, char *out_path, int64_t out_cap) {
    if (!out_path || out_cap <= 1) return PIR_ERR_INVAL;
    char *tmpl = NULL;
    size_t need = 0u;
    if (!prefix || prefix[0] == '\0') {
        const char *tmpd = NULL;
        size_t dlen = 0u;
        pir_resolve_temp_dir(&tmpd, &dlen);
        const char *suf = (dlen == 1u && tmpd[0] == '/') ? "pir_tmp_XXXXXX" : "/pir_tmp_XXXXXX";
        size_t slen = strlen(suf);
        need = dlen + slen;
        tmpl = (char *)malloc(need + 1u);
        if (!tmpl) return PIR_ERR_NOMEM;
        memcpy(tmpl, tmpd, dlen);
        memcpy(tmpl + dlen, suf, slen + 1u);
    } else if (strchr(prefix, '/') != NULL) {
        size_t plen = strlen(prefix);
        need = plen + 6u;
        tmpl = (char *)malloc(need + 1u);
        if (!tmpl) return PIR_ERR_NOMEM;
        memcpy(tmpl, prefix, plen);
        memcpy(tmpl + plen, "XXXXXX", 7u);
    } else {
        const char *tmpd = NULL;
        size_t dlen = 0u;
        pir_resolve_temp_dir(&tmpd, &dlen);
        size_t plen = strlen(prefix);
        size_t sep = (dlen == 1u && tmpd[0] == '/') ? 0u : 1u;
        need = dlen + sep + plen + 6u;
        tmpl = (char *)malloc(need + 1u);
        if (!tmpl) return PIR_ERR_NOMEM;
        memcpy(tmpl, tmpd, dlen);
        if (sep) tmpl[dlen] = '/';
        memcpy(tmpl + dlen + sep, prefix, plen);
        memcpy(tmpl + dlen + sep + plen, "XXXXXX", 7u);
    }
    if (!mkdtemp(tmpl)) {
        int saved = errno;
        free(tmpl);
        return pir_map_errno(saved);
    }
    if ((int64_t)need + 1 > out_cap) {
        (void)rmdir(tmpl);
        free(tmpl);
        return PIR_ERR_RANGE;
    }
    memcpy(out_path, tmpl, need + 1u);
    free(tmpl);
    return PIR_OK;
}

typedef struct PirPosixDir {
    DIR    *dp;
    char   *base_path;
    size_t  base_len;
} PirPosixDir;

void *__pir_os_dir_open(const char *path) {
    if (!path || path[0] == '\0') return NULL;
    DIR *dp = opendir(path);
    if (!dp) return NULL;
    size_t blen = strlen(path);
    while (blen > 1u && path[blen - 1u] == '/') --blen;
    PirPosixDir *d = (PirPosixDir *)malloc(sizeof(PirPosixDir));
    char *bp = (char *)malloc(blen + 1u);
    if (!d || !bp) {
        free(d);
        free(bp);
        closedir(dp);
        return NULL;
    }
    memcpy(bp, path, blen);
    bp[blen] = '\0';
    d->dp = dp;
    d->base_path = bp;
    d->base_len = blen;
    return (void *)d;
}

int64_t __pir_os_dir_next(void *dir, char *out_name, int64_t out_cap, int32_t *out_kind) {
    if (!dir) return PIR_ERR_INVAL;
    PirPosixDir *d = (PirPosixDir *)dir;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(d->dp);
        if (!ent) {
            return (errno != 0) ? (int64_t)pir_map_errno(errno) : 0;
        }
        const char *nm = ent->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) {
            continue;
        }
        size_t nlen = strlen(nm);
        pir_copy_str_out(nm, nlen, out_name, out_cap);
        if (out_kind) {
            int32_t kind = PIR_FILE_NONE;
#if defined(DT_REG) && defined(DT_DIR) && defined(DT_LNK) && defined(DT_UNKNOWN)
            if (ent->d_type != DT_UNKNOWN) {
                if (ent->d_type == DT_REG)      kind = PIR_FILE_REG;
                else if (ent->d_type == DT_DIR) kind = PIR_FILE_DIR;
                else if (ent->d_type == DT_LNK) kind = PIR_FILE_LINK;
                else                            kind = PIR_FILE_OTHER;
            }
#endif
            if (kind == PIR_FILE_NONE) {
                size_t sep = (d->base_len == 1u && d->base_path[0] == '/') ? 0u : 1u;
                char *full = (char *)malloc(d->base_len + sep + nlen + 1u);
                if (full) {
                    memcpy(full, d->base_path, d->base_len);
                    if (sep) full[d->base_len] = '/';
                    memcpy(full + d->base_len + sep, nm, nlen + 1u);
                    struct stat st;
                    if (lstat(full, &st) == 0) {
                        kind = pir_stat_kind(st.st_mode);
                    } else {
                        kind = PIR_FILE_OTHER;
                    }
                    free(full);
                } else {
                    kind = PIR_FILE_OTHER;
                }
            }
            *out_kind = kind;
        }
        return (int64_t)nlen;
    }
}

int32_t __pir_os_dir_close(void *dir) {
    if (!dir) return PIR_ERR_INVAL;
    PirPosixDir *d = (PirPosixDir *)dir;
    int rc = closedir(d->dp);
    int saved = errno;
    free(d->base_path);
    free(d);
    return (rc == 0) ? PIR_OK : pir_map_errno(saved);
}

int32_t __pir_os_getpid(void) {
    return (int32_t)getpid();
}

int32_t __pir_os_shell(const char *cmd) {
    if (!cmd) return PIR_ERR_INVAL;
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return pir_map_errno(errno);
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return pir_map_errno(errno);
    }
    return pir_wait_decode(status);
}

int32_t __pir_os_spawn(const char *prog, const char *const *argv) {
    if (!prog || prog[0] == '\0' || !argv) return PIR_ERR_INVAL;
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return pir_map_errno(errno);
    if (pid == 0) {
        execv(prog, (char *const *)argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return pir_map_errno(errno);
    }
    return pir_wait_decode(status);
}

int32_t __pir_os_spawn_redir(const char *prog, const char *const *argv,
                             int32_t in_fd, int32_t out_fd, int32_t err_fd) {
    if (!prog || prog[0] == '\0' || !argv) return PIR_ERR_INVAL;
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return pir_map_errno(errno);
    if (pid == 0) {
        int fds[3] = { (int)in_fd, (int)out_fd, (int)err_fd };
        for (int i = 0; i < 3; ++i) {
            if (fds[i] >= 0) {
                if (fds[i] == i) {
                    (void)fcntl(i, F_SETFD, 0);
                } else {
                    for (int j = i + 1; j < 3; ++j) {
                        if (fds[j] == i) {
                            int nf = dup(fds[j]);
                            if (nf < 0) _exit(127);
                            fds[j] = nf;
                        }
                    }
                    while (dup2(fds[i], i) < 0) {
                        if (errno != EINTR) _exit(127);
                    }
                }
            }
        }
        execv(prog, (char *const *)argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return pir_map_errno(errno);
    }
    return pir_wait_decode(status);
}

typedef struct PirPosixProc {
    pid_t   pid;
    int     out_fd;
    int     exited;
    int32_t exit_code;
} PirPosixProc;

void *__pir_os_proc_spawn(const char *prog, const char *const *argv, int32_t flags) {
    if (!prog || prog[0] == '\0' || !argv) return NULL;
    int capture_out = (flags & PIR_PROC_CAPTURE_OUT) != 0;
    int capture_err = (flags & PIR_PROC_CAPTURE_ERR) != 0;
    int has_pipe = capture_out || capture_err;
    int pfd[2] = { -1, -1 };
    if (has_pipe) {
        if (pipe(pfd) != 0) return NULL;
        (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    }
    PirPosixProc *proc = (PirPosixProc *)malloc(sizeof(PirPosixProc));
    if (!proc) {
        if (has_pipe) { close(pfd[0]); close(pfd[1]); }
        return NULL;
    }
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        if (has_pipe) { close(pfd[0]); close(pfd[1]); }
        free(proc);
        return NULL;
    }
    if (pid == 0) {
        if (has_pipe) {
            close(pfd[0]);
            if (capture_out) {
                while (dup2(pfd[1], STDOUT_FILENO) < 0) {
                    if (errno != EINTR) _exit(127);
                }
            }
            if (capture_err) {
                while (dup2(pfd[1], STDERR_FILENO) < 0) {
                    if (errno != EINTR) _exit(127);
                }
            }
            close(pfd[1]);
        }
        if ((flags & PIR_PROC_SEARCH_PATH) != 0) {
            execvp(prog, (char *const *)argv);
        } else {
            execv(prog, (char *const *)argv);
        }
        _exit(127);
    }
    if (has_pipe) close(pfd[1]);
    proc->pid = pid;
    proc->out_fd = has_pipe ? pfd[0] : -1;
    proc->exited = 0;
    proc->exit_code = 0;
    return (void *)proc;
}

int64_t __pir_os_proc_read(void *proc, void *buf, int64_t len) {
    if (!proc || len < 0 || (!buf && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    PirPosixProc *p = (PirPosixProc *)proc;
    if (p->out_fd < 0) return 0;
    size_t chunk = ((uint64_t)len > (uint64_t)SSIZE_MAX) ? (size_t)SSIZE_MAX : (size_t)len;
    ssize_t n;
    do {
        n = read(p->out_fd, buf, chunk);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return (int64_t)pir_map_errno(errno);
    return (int64_t)n;
}

int32_t __pir_os_proc_poll(void *proc, int32_t *out_exit_code) {
    if (!proc) return PIR_ERR_INVAL;
    PirPosixProc *p = (PirPosixProc *)proc;
    if (p->exited) {
        if (out_exit_code) *out_exit_code = p->exit_code;
        return 0;
    }
    int status = 0;
    pid_t r;
    do {
        r = waitpid(p->pid, &status, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == 0) return 1;
    if (r < 0) return pir_map_errno(errno);
    p->exited = 1;
    p->exit_code = pir_wait_decode(status);
    if (out_exit_code) *out_exit_code = p->exit_code;
    return 0;
}

int32_t __pir_os_proc_wait(void *proc) {
    if (!proc) return PIR_ERR_INVAL;
    PirPosixProc *p = (PirPosixProc *)proc;
    if (p->exited) return p->exit_code;
    int status = 0;
    while (waitpid(p->pid, &status, 0) < 0) {
        if (errno != EINTR) return pir_map_errno(errno);
    }
    p->exited = 1;
    p->exit_code = pir_wait_decode(status);
    return p->exit_code;
}

void __pir_os_proc_free(void *proc) {
    if (!proc) return;
    PirPosixProc *p = (PirPosixProc *)proc;
    if (p->out_fd >= 0) {
        close(p->out_fd);
        p->out_fd = -1;
    }
    if (!p->exited && p->pid > 0) {
        int status = 0;
        (void)waitpid(p->pid, &status, WNOHANG);
    }
    free(p);
}

int32_t __pir_os_temp_open(char *out_path, int64_t out_cap) {
    if (!out_path || out_cap < 24) return PIR_ERR_INVAL;
    char tmpl[1024];
    const char *tmpd = getenv("TMPDIR");
    if (!tmpd || tmpd[0] == '\0') tmpd = "/tmp";
    int n = snprintf(tmpl, sizeof(tmpl), "%s/pir_tmp_XXXXXX", tmpd);
    if (n < 0 || (size_t)n >= sizeof(tmpl)) {
        n = snprintf(tmpl, sizeof(tmpl), "/tmp/pir_tmp_XXXXXX");
        if (n < 0 || (size_t)n >= sizeof(tmpl)) return PIR_ERR_RANGE;
    }
    int fd = mkstemp(tmpl);
    if (fd < 0) return pir_map_errno(errno);
    if ((int64_t)n + 1 > out_cap) {
        close(fd);
        unlink(tmpl);
        return PIR_ERR_RANGE;
    }
    memcpy(out_path, tmpl, (size_t)n + 1u);
    return (int32_t)fd;
}

int32_t __pir_os_getcwd(char *out_buf, int64_t out_cap) {
    if (!out_buf || out_cap <= 1) return PIR_ERR_INVAL;
    if (!getcwd(out_buf, (size_t)out_cap)) return pir_map_errno(errno);
    return (int32_t)strlen(out_buf);
}

int64_t __pir_os_getenv(const char *name, char *out_buf, int64_t out_cap) {
    if (!name || name[0] == '\0') return PIR_ERR_INVAL;
    const char *val = getenv(name);
    if (!val) return PIR_ERR_NOENT;
    size_t len = strlen(val);
    pir_copy_str_out(val, len, out_buf, out_cap);
    return (int64_t)len;
}

int32_t __pir_os_setenv(const char *name, const char *value, int32_t overwrite) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL || !value) {
        return PIR_ERR_INVAL;
    }
    return (setenv(name, value, overwrite ? 1 : 0) == 0) ? PIR_OK : pir_map_errno(errno);
}

int32_t __pir_os_unsetenv(const char *name) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL) {
        return PIR_ERR_INVAL;
    }
    return (unsetenv(name) == 0) ? PIR_OK : pir_map_errno(errno);
}

int64_t __pir_os_env_get_all(char *out_buf, int64_t out_cap) {
#ifdef __APPLE__
    char **envp = *_NSGetEnviron();
#else
    char **envp = environ;
#endif
    int64_t total = 0;
    int64_t pos = 0;
    int64_t limit = (out_buf && out_cap > 0) ? (out_cap - 1) : 0;
    if (envp) {
        for (size_t i = 0u; envp[i] != NULL; ++i) {
            size_t elen = strlen(envp[i]) + 1u;
            if (out_buf && out_cap > 0 && pos + (int64_t)elen <= limit) {
                memcpy(out_buf + pos, envp[i], elen);
                pos += (int64_t)elen;
            }
            total += (int64_t)elen;
        }
    }
    if (out_buf && out_cap > 0) {
        out_buf[pos] = '\0';
    }
    return total;
}

int64_t __pir_os_exe_path(char *out_buf, int64_t out_cap) {
#if defined(__APPLE__)
    uint32_t sz = 0u;
    (void)_NSGetExecutablePath(NULL, &sz);
    if (sz == 0u) return PIR_ERR_GENERIC;
    char *raw = (char *)malloc((size_t)sz);
    if (!raw) return PIR_ERR_NOMEM;
    if (_NSGetExecutablePath(raw, &sz) != 0) {
        free(raw);
        return PIR_ERR_GENERIC;
    }
    char *resolved = realpath(raw, NULL);
    const char *src = resolved ? resolved : raw;
    size_t len = strlen(src);
    pir_copy_str_out(src, len, out_buf, out_cap);
    free(resolved);
    free(raw);
    return (int64_t)len;
#elif defined(__linux__)
    size_t len = 0u;
    char *target = pir_readlink_alloc("/proc/self/exe", &len);
    if (!target) return (int64_t)pir_map_errno(errno);
    pir_copy_str_out(target, len, out_buf, out_cap);
    free(target);
    return (int64_t)len;
#elif defined(__FreeBSD__) || defined(__DragonFly__)
    size_t len = 0u;
    char *target = pir_readlink_alloc("/proc/curproc/file", &len);
    if (!target) return (int64_t)pir_map_errno(errno);
    pir_copy_str_out(target, len, out_buf, out_cap);
    free(target);
    return (int64_t)len;
#elif defined(__NetBSD__)
    size_t len = 0u;
    char *target = pir_readlink_alloc("/proc/curproc/exe", &len);
    if (!target) return (int64_t)pir_map_errno(errno);
    pir_copy_str_out(target, len, out_buf, out_cap);
    free(target);
    return (int64_t)len;
#else
    (void)out_buf;
    (void)out_cap;
    return PIR_ERR_GENERIC;
#endif
}

int32_t __pir_os_random_bytes(void *buf, int64_t len) {
    if (len < 0 || (!buf && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return PIR_OK;
#if defined(__APPLE__)
    uint8_t *p = (uint8_t *)buf;
    int64_t rem = len;
    while (rem > 0) {
        size_t chunk = ((uint64_t)rem > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)rem;
        arc4random_buf(p, chunk);
        p += chunk;
        rem -= (int64_t)chunk;
    }
    return PIR_OK;
#else
    int fd;
    do {
        fd = open("/dev/urandom", O_RDONLY);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return pir_map_errno(errno);
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    uint8_t *p = (uint8_t *)buf;
    int64_t total = 0;
    while (total < len) {
        int64_t rem = len - total;
        size_t chunk = ((uint64_t)rem > (uint64_t)SSIZE_MAX) ? (size_t)SSIZE_MAX : (size_t)rem;
        ssize_t n;
        do {
            n = read(fd, p + total, chunk);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            int saved = (n < 0) ? errno : EIO;
            close(fd);
            return pir_map_errno(saved);
        }
        total += (int64_t)n;
    }
    close(fd);
    return PIR_OK;
#endif
}

int32_t __pir_os_atexit(void (*fn)(void)) {
    if (!fn) return PIR_ERR_INVAL;
    return (atexit(fn) == 0) ? PIR_OK : PIR_ERR_GENERIC;
}

/* =========================================================================
 * Threads & Synchronization
 * ========================================================================= */

void *__pir_os_mutex_new(int32_t recursive) {
    pthread_mutex_t *m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    if (!m) return NULL;
    if (recursive) {
        pthread_mutexattr_t attr;
        if (pthread_mutexattr_init(&attr) != 0) { free(m); return NULL; }
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        int rc = pthread_mutex_init(m, &attr);
        pthread_mutexattr_destroy(&attr);
        if (rc != 0) { free(m); return NULL; }
    } else {
        if (pthread_mutex_init(m, NULL) != 0) { free(m); return NULL; }
    }
    return (void *)m;
}

void __pir_os_mutex_free(void *mtx) {
    if (!mtx) return;
    pthread_mutex_destroy((pthread_mutex_t *)mtx);
    free(mtx);
}

void __pir_os_mutex_lock(void *mtx) {
    if (!mtx) return;
    (void)pthread_mutex_lock((pthread_mutex_t *)mtx);
}

int32_t __pir_os_mutex_trylock(void *mtx) {
    if (!mtx) return PIR_ERR_INVAL;
    int rc = pthread_mutex_trylock((pthread_mutex_t *)mtx);
    return (rc == 0) ? PIR_OK : pir_map_errno(rc);
}

void __pir_os_mutex_unlock(void *mtx) {
    if (!mtx) return;
    (void)pthread_mutex_unlock((pthread_mutex_t *)mtx);
}

void *__pir_os_cond_new(void) {
    pthread_cond_t *c = (pthread_cond_t *)malloc(sizeof(pthread_cond_t));
    if (!c) return NULL;
    if (pthread_cond_init(c, NULL) != 0) { free(c); return NULL; }
    return (void *)c;
}

void __pir_os_cond_free(void *cv) {
    if (!cv) return;
    pthread_cond_destroy((pthread_cond_t *)cv);
    free(cv);
}

void __pir_os_cond_wait(void *cv, void *mtx) {
    if (!cv || !mtx) return;
    (void)pthread_cond_wait((pthread_cond_t *)cv, (pthread_mutex_t *)mtx);
}

int32_t __pir_os_cond_timedwait_ns(void *cv, void *mtx, int64_t rel_ns) {
    if (!cv || !mtx) return PIR_ERR_INVAL;
    if (rel_ns <= 0) return PIR_ERR_TIMEDOUT;
    const int64_t max_slice = 3600LL * 1000000000LL;
    if (rel_ns > max_slice) rel_ns = max_slice;
    struct timespec ts = { 0, 0 };
    (void)clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += (time_t)(rel_ns / 1000000000LL);
    ts.tv_nsec += (long)(rel_ns % 1000000000LL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec  += 1;
        ts.tv_nsec -= 1000000000L;
    }
    int rc = pthread_cond_timedwait((pthread_cond_t *)cv, (pthread_mutex_t *)mtx, &ts);
    return (rc == 0) ? PIR_OK : pir_map_errno(rc);
}

void __pir_os_cond_signal(void *cv) {
    if (!cv) return;
    (void)pthread_cond_signal((pthread_cond_t *)cv);
}

void __pir_os_cond_broadcast(void *cv) {
    if (!cv) return;
    (void)pthread_cond_broadcast((pthread_cond_t *)cv);
}

static int pir_map_priority(int policy, int32_t prio, struct sched_param *sp) {
    int pmin = sched_get_priority_min(policy);
    int pmax = sched_get_priority_max(policy);
    if (pmin < 0 || pmax < pmin) return 0;
    int p = (int)prio;
    if (p < 0) p = 0;
    if (p > 10) p = 10;
    sp->sched_priority = pmin + ((pmax - pmin) * p) / 10;
    return 1;
}

typedef struct PirThreadStart {
    void (*fn)(void *);
    void  *arg;
} PirThreadStart;

static void *pir_thread_trampoline(void *raw) {
    PirThreadStart *st = (PirThreadStart *)raw;
    void (*fn)(void *) = st->fn;
    void *arg = st->arg;
    free(st);
    if (fn) fn(arg);
    return NULL;
}

void *__pir_os_thread_spawn(void (*fn)(void *), void *arg,
                            int64_t stack_size, int32_t priority) {
    if (!fn) return NULL;
    pthread_t *thr = (pthread_t *)malloc(sizeof(pthread_t));
    PirThreadStart *st = (PirThreadStart *)malloc(sizeof(PirThreadStart));
    if (!thr || !st) { free(thr); free(st); return NULL; }
    st->fn  = fn;
    st->arg = arg;

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) { free(thr); free(st); return NULL; }

    if (stack_size > 0) {
        if ((uint64_t)stack_size > (uint64_t)SIZE_MAX) goto fail_attr;
        size_t req = (size_t)stack_size;
        long min_l = (long)PTHREAD_STACK_MIN;
        size_t min_sz = (min_l > 0) ? (size_t)min_l : 16384u;
        if (req < min_sz) req = min_sz;
        long pgsz = sysconf(_SC_PAGESIZE);
        if (pgsz > 0) {
            size_t p = (size_t)pgsz;
            if (req <= SIZE_MAX - p) req = (req + p - 1u) & ~(p - 1u);
        }
        if (pthread_attr_setstacksize(&attr, req) != 0) goto fail_attr;
    }

    int has_prio = (priority >= 0);
    if (has_prio) {
        int policy = SCHED_OTHER;
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        if (pthread_attr_getschedpolicy(&attr, &policy) == 0 &&
            pir_map_priority(policy, priority, &sp)) {
            (void)pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
            (void)pthread_attr_setschedparam(&attr, &sp);
        }
    }

    int rc = pthread_create(thr, &attr, pir_thread_trampoline, st);
    if (rc != 0 && has_prio) {
        (void)pthread_attr_setinheritsched(&attr, PTHREAD_INHERIT_SCHED);
        rc = pthread_create(thr, &attr, pir_thread_trampoline, st);
    }
    if (rc != 0) goto fail_attr;
    pthread_attr_destroy(&attr);
    return (void *)thr;

fail_attr:
    pthread_attr_destroy(&attr);
    free(thr);
    free(st);
    return NULL;
}

int32_t __pir_os_thread_join(void *thr) {
    if (!thr) return PIR_ERR_INVAL;
    pthread_t t = *(pthread_t *)thr;
    free(thr);
    int rc = pthread_join(t, NULL);
    return (rc == 0) ? PIR_OK : pir_map_errno(rc);
}

int32_t __pir_os_thread_detach(void *thr) {
    if (!thr) return PIR_ERR_INVAL;
    pthread_t t = *(pthread_t *)thr;
    free(thr);
    int rc = pthread_detach(t);
    return (rc == 0) ? PIR_OK : pir_map_errno(rc);
}

void __pir_os_thread_yield(void) {
    (void)sched_yield();
}

void __pir_os_thread_exit(void) {
    pthread_exit(NULL);
}

int32_t __pir_os_thread_set_prio(int32_t prio) {
    if (prio < 0) return PIR_OK;
    int policy = SCHED_OTHER;
    struct sched_param sp;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0 &&
        pir_map_priority(policy, prio, &sp)) {
        int rc = pthread_setschedparam(pthread_self(), policy, &sp);
        return (rc == 0) ? PIR_OK : pir_map_errno(rc);
    }
    return PIR_OK;
}

int64_t __pir_os_thread_prio_push(int32_t prio) {
    int policy = SCHED_OTHER;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    if (pthread_getschedparam(pthread_self(), &policy, &sp) != 0) {
        return 0;
    }
    uint64_t token = (UINT64_C(1) << 63)
                   | (((uint64_t)(uint32_t)policy & UINT64_C(0x7FFFFFFF)) << 32)
                   | (uint64_t)(uint32_t)sp.sched_priority;
    struct sched_param nsp = sp;
    if (pir_map_priority(policy, prio, &nsp)) {
        (void)pthread_setschedparam(pthread_self(), policy, &nsp);
    }
    return (int64_t)token;
}

void __pir_os_thread_prio_pop(int64_t token) {
    uint64_t u = (uint64_t)token;
    if ((u >> 63) == 0u) return;
    int policy = (int)(int32_t)((u >> 32) & UINT64_C(0x7FFFFFFF));
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = (int)(int32_t)(u & UINT64_C(0xFFFFFFFF));
    (void)pthread_setschedparam(pthread_self(), policy, &sp);
}

void *__pir_os_tls_key_new(void (*dtor)(void *)) {
    pthread_key_t *k = (pthread_key_t *)malloc(sizeof(pthread_key_t));
    if (!k) return NULL;
    if (pthread_key_create(k, dtor) != 0) { free(k); return NULL; }
    return (void *)k;
}

void __pir_os_tls_key_set(void *key, void *val) {
    if (!key) return;
    (void)pthread_setspecific(*(pthread_key_t *)key, val);
}

void *__pir_os_tls_key_get(void *key) {
    if (!key) return NULL;
    return pthread_getspecific(*(pthread_key_t *)key);
}

/* =========================================================================
 * Faults / Stack Overflow -> PIR Exception Unwind
 * ========================================================================= */

static const void *g_pir_stack_ovf_tag = NULL;
static int g_pir_sig_installed = 0;
static __thread uint64_t g_pir_emerg_stk[2048];
static __thread uintptr_t g_pir_stk_bot = 0u;
static __thread int g_pir_stk_known = 0;

void __pir_os_set_stack_overflow_tag(const void *exc_tag) {
    __atomic_store_n(&g_pir_stack_ovf_tag, exc_tag, __ATOMIC_RELEASE);
}

__attribute__((noreturn))
static void pir_stack_ovf_trampoline(void) {
    const void *tag = __atomic_load_n(&g_pir_stack_ovf_tag, __ATOMIC_ACQUIRE);
    __pir_unwind_resume((void *)tag);
    abort();
}

static void pir_cache_thread_stack_bounds(void) {
    g_pir_stk_known = 0;
    g_pir_stk_bot = 0u;
#ifdef __APPLE__
    pthread_t self = pthread_self();
    uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(self);
    size_t    sz  = pthread_get_stacksize_np(self);
    if (top > sz && sz > 0u) {
        g_pir_stk_bot = top - sz;
        g_pir_stk_known = 1;
    }
#elif defined(__linux__)
    pthread_attr_t attr;
    void *stk_addr = NULL;
    size_t stk_sz  = 0u;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        int rc = pthread_attr_getstack(&attr, &stk_addr, &stk_sz);
        pthread_attr_destroy(&attr);
        if (rc == 0 && stk_addr != NULL && stk_sz > 0u) {
            g_pir_stk_bot = (uintptr_t)stk_addr;
            g_pir_stk_known = 1;
        }
    }
#endif
}

static void pir_stack_sig_handler(int sig, siginfo_t *si, void *uc) {
    const void *tag = __atomic_load_n(&g_pir_stack_ovf_tag, __ATOMIC_ACQUIRE);
    if (tag != NULL && g_pir_stk_known && si && si->si_addr != NULL && uc != NULL) {
        uintptr_t bot = g_pir_stk_bot;
        uintptr_t fa  = (uintptr_t)si->si_addr;
        uintptr_t lo  = (bot > 262144u) ? (bot - 262144u) : 65536u;
        if (lo < 65536u) lo = 65536u;
        uintptr_t hi  = bot + 16384u;
        uintptr_t em_lo = (uintptr_t)&g_pir_emerg_stk[0];
        uintptr_t em_hi = (uintptr_t)&g_pir_emerg_stk[2048];
        if (fa >= lo && fa <= hi) {
            ucontext_t *uctx = (ucontext_t *)uc;
            uintptr_t cur_sp = 0u;
            uintptr_t esp = em_hi & ~(uintptr_t)15u;
#if defined(__APPLE__) && defined(__aarch64__)
            cur_sp = (uintptr_t)uctx->uc_mcontext->__ss.__sp;
            if (cur_sp < em_lo || cur_sp > em_hi) {
                uctx->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)&pir_stack_ovf_trampoline;
                uctx->uc_mcontext->__ss.__sp = (uint64_t)esp;
                uctx->uc_mcontext->__ss.__fp = (uint64_t)esp;
                uctx->uc_mcontext->__ss.__lr = 0u;
                return;
            }
#elif defined(__APPLE__) && defined(__x86_64__)
            cur_sp = (uintptr_t)uctx->uc_mcontext->__ss.__rsp;
            if (cur_sp < em_lo || cur_sp > em_hi) {
                uctx->uc_mcontext->__ss.__rip = (uint64_t)(uintptr_t)&pir_stack_ovf_trampoline;
                uctx->uc_mcontext->__ss.__rsp = (uint64_t)(esp - 8u);
                uctx->uc_mcontext->__ss.__rbp = (uint64_t)esp;
                return;
            }
#elif defined(__linux__) && defined(__aarch64__)
            cur_sp = (uintptr_t)uctx->uc_mcontext.sp;
            if (cur_sp < em_lo || cur_sp > em_hi) {
                uctx->uc_mcontext.pc = (uint64_t)(uintptr_t)&pir_stack_ovf_trampoline;
                uctx->uc_mcontext.sp = (uint64_t)esp;
                uctx->uc_mcontext.regs[29] = (uint64_t)esp;
                uctx->uc_mcontext.regs[30] = 0u;
                return;
            }
#elif defined(__linux__) && defined(__x86_64__)
            cur_sp = (uintptr_t)uctx->uc_mcontext.gregs[REG_RSP];
            if (cur_sp < em_lo || cur_sp > em_hi) {
                uctx->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)&pir_stack_ovf_trampoline;
                uctx->uc_mcontext.gregs[REG_RSP] = (greg_t)(esp - 8u);
                uctx->uc_mcontext.gregs[REG_RBP] = (greg_t)esp;
                return;
            }
#else
            (void)uctx; (void)cur_sp; (void)esp; (void)em_lo;
#endif
        }
    }
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
}

void *__pir_os_stack_guard_install(void) {
    pir_cache_thread_stack_bounds();
    g_pir_emerg_stk[0] = 0u;
    size_t alt_sz = 65536u;
#ifdef SIGSTKSZ
    long sys_alt = (long)SIGSTKSZ;
    if (sys_alt > 0 && (size_t)sys_alt > alt_sz) alt_sz = (size_t)sys_alt;
#endif
    void *alt_buf = malloc(alt_sz);
    if (!alt_buf) return NULL;
    stack_t ss;
    ss.ss_sp    = alt_buf;
    ss.ss_size  = alt_sz;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0) {
        free(alt_buf);
        return NULL;
    }
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_pir_sig_installed, &expected, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = pir_stack_sig_handler;
        sa.sa_flags     = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
    }
    return alt_buf;
}

void __pir_os_stack_guard_uninstall(void *token) {
    g_pir_stk_known = 0;
    if (token) {
        stack_t ss;
        memset(&ss, 0, sizeof(ss));
        ss.ss_flags = SS_DISABLE;
        (void)sigaltstack(&ss, NULL);
        free(token);
    }
}

/* Optional frontend-supplied early initialization hook (weak default no-op). */
__attribute__((weak)) void __pir_rt_early_init(void);
__attribute__((weak)) void __pir_rt_early_init(void) {}

__attribute__((constructor))
static void pir_os_posix_early_init(void) {
    __pir_rt_early_init();
}
