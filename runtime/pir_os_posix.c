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
#endif

#include "pir_os.h"

#ifdef __APPLE__
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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
    if (WIFEXITED(status)) return (int32_t)WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return (int32_t)(128 + WTERMSIG(status));
    return PIR_ERR_GENERIC;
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
    if (out_buf && out_cap > 0) {
        size_t copy = (len < (size_t)(out_cap - 1)) ? len : (size_t)(out_cap - 1);
        if (copy > 0u) memcpy(out_buf, val, copy);
        out_buf[copy] = '\0';
    }
    return (int64_t)len;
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
