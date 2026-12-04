/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PIR Platform Abstraction Layer (PAL) — Frontend- and Arch-Independent OS ABI.
 *
 * Design rules:
 *   1. Zero OS struct layouts or OS header constants cross this boundary.
 *   2. All exported symbols pass/return fixed-width PIR scalar types (i32, i64, ptr).
 *   3. Synchronization/thread/TLS objects are opaque heap pointers.
 *   4. Time/timeouts are normalized to i64 nanoseconds; sizes/offsets to i64 bytes.
 *   5. Open flags, seek modes, and error codes use canonical PIR_* constants below.
 */
#ifndef PIR_OS_H
#define PIR_OS_H

#include <stdint.h>

/* Canonical file open flags (bitmask) */
#define PIR_O_RDONLY  1
#define PIR_O_WRONLY  2
#define PIR_O_RDWR    4
#define PIR_O_CREAT   8
#define PIR_O_TRUNC   16
#define PIR_O_APPEND  32
#define PIR_O_EXCL    64

/* Canonical seek origins */
#define PIR_SEEK_SET  0
#define PIR_SEEK_CUR  1
#define PIR_SEEK_END  2

/* Canonical standard file descriptors */
#define PIR_FD_STDIN  0
#define PIR_FD_STDOUT 1
#define PIR_FD_STDERR 2

/* Canonical error codes (negative values; >= 0 indicates success) */
#define PIR_OK            0
#define PIR_ERR_GENERIC  -1
#define PIR_ERR_NOENT    -2
#define PIR_ERR_EXIST    -3
#define PIR_ERR_ACCES    -4
#define PIR_ERR_ISDIR    -5
#define PIR_ERR_TIMEDOUT -6
#define PIR_ERR_NOMEM    -7
#define PIR_ERR_INVAL    -8
#define PIR_ERR_INTR     -9
#define PIR_ERR_RANGE    -10

/* ---- Memory ---- */
void   *__pir_os_alloc(int64_t size);
void   *__pir_os_calloc(int64_t count, int64_t size);
void   *__pir_os_realloc(void *ptr, int64_t new_size);
void    __pir_os_free(void *ptr);

/* ---- Time ---- */
int64_t __pir_os_clock_wall_ns(void);
int64_t __pir_os_clock_mono_ns(void);
void    __pir_os_sleep_ns(int64_t ns);

/* ---- Files / FS / Environment / Process ---- */
int32_t __pir_os_fd_open(const char *path, int32_t flags, int32_t mode);
int32_t __pir_os_fd_close(int32_t fd);
int64_t __pir_os_fd_read(int32_t fd, void *buf, int64_t len);
int64_t __pir_os_fd_write(int32_t fd, const void *buf, int64_t len);
int64_t __pir_os_fd_seek(int32_t fd, int64_t offset, int32_t whence);
int64_t __pir_os_fd_size(int32_t fd);
int32_t __pir_os_fd_truncate(int32_t fd, int64_t size);
int32_t __pir_os_fd_flush(int32_t fd);
int32_t __pir_os_fd_isatty(int32_t fd);
int32_t __pir_os_path_unlink(const char *path);
int32_t __pir_os_path_exists(const char *path);
int32_t __pir_os_mkdir_p(const char *path);
int32_t __pir_os_temp_open(char *out_path, int64_t out_cap);
int32_t __pir_os_getcwd(char *out_buf, int64_t out_cap);
int64_t __pir_os_getenv(const char *name, char *out_buf, int64_t out_cap);
int32_t __pir_os_spawn(const char *prog, const char *const *argv);
int32_t __pir_os_atexit(void (*fn)(void));
void    __pir_os_exit(int32_t code);
void    __pir_os_abort(void);

/* ---- Threads & Synchronization ---- */
void   *__pir_os_mutex_new(int32_t recursive);
void    __pir_os_mutex_free(void *mtx);
void    __pir_os_mutex_lock(void *mtx);
int32_t __pir_os_mutex_trylock(void *mtx);
void    __pir_os_mutex_unlock(void *mtx);

void   *__pir_os_cond_new(void);
void    __pir_os_cond_free(void *cv);
void    __pir_os_cond_wait(void *cv, void *mtx);
int32_t __pir_os_cond_timedwait_ns(void *cv, void *mtx, int64_t rel_ns);
void    __pir_os_cond_signal(void *cv);
void    __pir_os_cond_broadcast(void *cv);

void   *__pir_os_thread_spawn(void (*fn)(void *), void *arg,
                              int64_t stack_size, int32_t priority);
int32_t __pir_os_thread_join(void *thr);
int32_t __pir_os_thread_detach(void *thr);
void    __pir_os_thread_yield(void);
void    __pir_os_thread_exit(void);
int32_t __pir_os_thread_set_prio(int32_t prio);
int64_t __pir_os_thread_prio_push(int32_t prio);
void    __pir_os_thread_prio_pop(int64_t token);

void   *__pir_os_tls_key_new(void (*dtor)(void *));
void    __pir_os_tls_key_set(void *key, void *val);
void   *__pir_os_tls_key_get(void *key);

/* ---- Faults / Stack Overflow ---- */
void    __pir_os_set_stack_overflow_tag(const void *exc_tag);
void   *__pir_os_stack_guard_install(void);
void    __pir_os_stack_guard_uninstall(void *token);

#endif /* PIR_OS_H */
