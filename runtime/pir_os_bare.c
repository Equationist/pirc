/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Freestanding / Bare-Metal PAL stubs for single-threaded PIR targets
 * (rv32, rv64, arm32, thumb2, ppc32, i386, avr, msp430).
 * Links against each target's runtime/pir_rt_<arch>.c (malloc/calloc/realloc/free/putchar/exit/abort).
 */
#include <stddef.h>
#include <stdint.h>

#include "pir_os.h"

extern void *malloc(size_t sz);
extern void *calloc(size_t n, size_t sz);
extern void *realloc(void *p, size_t sz);
extern void  free(void *p);
extern int   putchar(int ch);
extern void  exit(int code);
extern void  abort(void);

/* ---- Memory / Flush / Process (shared) ---- */

#include "pir_os_common.inc"

/* ---- Time ---- */

int64_t __pir_os_clock_wall_ns(void) { return 0; }
int64_t __pir_os_clock_mono_ns(void) { return 0; }
void    __pir_os_sleep_ns(int64_t ns) { (void)ns; }

/* ---- Files / Console / Process ---- */

int32_t __pir_os_fd_open(const char *path, int32_t flags, int32_t mode) {
    (void)path; (void)flags; (void)mode;
    return PIR_ERR_GENERIC;
}

int32_t __pir_os_fd_close(int32_t fd) {
    (void)fd;
    return PIR_OK;
}

int64_t __pir_os_fd_read(int32_t fd, void *buf, int64_t len) {
    (void)fd; (void)buf; (void)len;
    return 0;
}

int64_t __pir_os_fd_write(int32_t fd, const void *buf, int64_t len) {
    if (fd == PIR_FD_STDOUT || fd == PIR_FD_STDERR) {
        if (len < 0 || (!buf && len > 0)) return PIR_ERR_INVAL;
        if (len == 0) return 0;
        const uint8_t *p = (const uint8_t *)buf;
        for (int64_t i = 0; i < len; ++i) {
            putchar((int)p[i]);
        }
        return len;
    }
    return PIR_ERR_GENERIC;
}

int64_t __pir_os_fd_seek(int32_t fd, int64_t offset, int32_t whence) {
    (void)fd; (void)offset; (void)whence;
    return PIR_ERR_GENERIC;
}

int64_t __pir_os_fd_size(int32_t fd) { (void)fd; return PIR_ERR_GENERIC; }
int32_t __pir_os_fd_truncate(int32_t fd, int64_t size) { (void)fd; (void)size; return PIR_ERR_GENERIC; }
int32_t __pir_os_fd_isatty(int32_t fd) { return (fd == PIR_FD_STDIN || fd == PIR_FD_STDOUT || fd == PIR_FD_STDERR) ? 1 : 0; }
int32_t __pir_os_path_unlink(const char *path) { (void)path; return PIR_ERR_GENERIC; }
int32_t __pir_os_path_exists(const char *path) { (void)path; return 0; }
int32_t __pir_os_mkdir_p(const char *path) { (void)path; return PIR_ERR_GENERIC; }
int32_t __pir_os_temp_open(char *out_path, int64_t out_cap) { (void)out_path; (void)out_cap; return PIR_ERR_GENERIC; }
int32_t __pir_os_getcwd(char *out_buf, int64_t out_cap) { (void)out_buf; (void)out_cap; return PIR_ERR_GENERIC; }
int64_t __pir_os_getenv(const char *name, char *out_buf, int64_t out_cap) { (void)name; (void)out_buf; (void)out_cap; return PIR_ERR_NOENT; }
int32_t __pir_os_spawn(const char *prog, const char *const *argv) { (void)prog; (void)argv; return PIR_ERR_GENERIC; }
int32_t __pir_os_atexit(void (*fn)(void)) { (void)fn; return PIR_OK; }

/* ---- Single-Threaded Sync / Thread Stubs ---- */

static int g_bare_dummy_lock = 0;

void   *__pir_os_mutex_new(int32_t recursive) { (void)recursive; return &g_bare_dummy_lock; }
void    __pir_os_mutex_free(void *mtx) { (void)mtx; }
void    __pir_os_mutex_lock(void *mtx) { (void)mtx; }
int32_t __pir_os_mutex_trylock(void *mtx) { return mtx ? PIR_OK : PIR_ERR_INVAL; }
void    __pir_os_mutex_unlock(void *mtx) { (void)mtx; }

void   *__pir_os_cond_new(void) { return &g_bare_dummy_lock; }
void    __pir_os_cond_free(void *cv) { (void)cv; }
void    __pir_os_cond_wait(void *cv, void *mtx) { (void)cv; (void)mtx; }
int32_t __pir_os_cond_timedwait_ns(void *cv, void *mtx, int64_t rel_ns) { (void)cv; (void)mtx; (void)rel_ns; return PIR_ERR_TIMEDOUT; }
void    __pir_os_cond_signal(void *cv) { (void)cv; }
void    __pir_os_cond_broadcast(void *cv) { (void)cv; }

void   *__pir_os_thread_spawn(void (*fn)(void *), void *arg, int64_t stack_size, int32_t priority) {
    (void)fn; (void)arg; (void)stack_size; (void)priority;
    return NULL;
}
int32_t __pir_os_thread_join(void *thr) { (void)thr; return PIR_ERR_GENERIC; }
int32_t __pir_os_thread_detach(void *thr) { (void)thr; return PIR_ERR_GENERIC; }
void    __pir_os_thread_yield(void) {}
void    __pir_os_thread_exit(void) { exit(0); }
int32_t __pir_os_thread_set_prio(int32_t prio) { (void)prio; return PIR_OK; }
int64_t __pir_os_thread_prio_push(int32_t prio) { (void)prio; return 0; }
void    __pir_os_thread_prio_pop(int64_t token) { (void)token; }

typedef struct BareTlsKey { void *val; } BareTlsKey;
void *__pir_os_tls_key_new(void (*dtor)(void *)) {
    (void)dtor;
    return calloc(1u, sizeof(BareTlsKey));
}
void  __pir_os_tls_key_set(void *key, void *val) { if (key) ((BareTlsKey *)key)->val = val; }
void *__pir_os_tls_key_get(void *key) { return key ? ((BareTlsKey *)key)->val : NULL; }

/* ---- Faults ---- */
void  __pir_os_set_stack_overflow_tag(const void *exc_tag) { (void)exc_tag; }
void *__pir_os_stack_guard_install(void) { return NULL; }
void  __pir_os_stack_guard_uninstall(void *token) { (void)token; }
