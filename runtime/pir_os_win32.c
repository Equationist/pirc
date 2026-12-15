/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Win32 Platform Abstraction Layer (Windows x64 / arm64) for PIR runtimes.
 * Implements the identical frontend-independent ABI declared in runtime/pir_os.h.
 */
#if defined(_WIN32) || defined(_WIN64)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "pir_os.h"

static int32_t pir_map_crt_errno(int e) {
    switch (e) {
        case 0:       return PIR_OK;
        case ENOENT:  return PIR_ERR_NOENT;
        case EEXIST:  return PIR_ERR_EXIST;
        case EACCES:  return PIR_ERR_ACCES;
        case EISDIR:  return PIR_ERR_ISDIR;
        case ENOMEM:  return PIR_ERR_NOMEM;
        case EINVAL:  return PIR_ERR_INVAL;
        case EINTR:   return PIR_ERR_INTR;
        case ERANGE:  return PIR_ERR_RANGE;
        default:      return PIR_ERR_GENERIC;
    }
}

static int32_t pir_map_winerr(DWORD err) {
    switch (err) {
        case ERROR_SUCCESS:            return PIR_OK;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_NAME:       return PIR_ERR_NOENT;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:     return PIR_ERR_EXIST;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:  return PIR_ERR_ACCES;
        case ERROR_DIRECTORY:          return PIR_ERR_ISDIR;
        case ERROR_TIMEOUT:            return PIR_ERR_TIMEDOUT;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:        return PIR_ERR_NOMEM;
        case ERROR_INVALID_PARAMETER:  return PIR_ERR_INVAL;
        default:                       return PIR_ERR_GENERIC;
    }
}

/* ---- Memory / Flush / Process (shared) ---- */

#include "pir_os_common.inc"

/* ---- Time ---- */

int64_t __pir_os_clock_wall_ns(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t100 = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    /* 1601-01-01 to 1970-01-01 in 100ns ticks = 116444736000000000ULL */
    const uint64_t epoch_diff = UINT64_C(116444736000000000);
    if (t100 < epoch_diff) return 0;
    return (int64_t)((t100 - epoch_diff) * UINT64_C(100));
}

static INIT_ONCE g_pir_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER g_pir_qpc_freq = {0};

static BOOL CALLBACK pir_init_qpc_freq(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    QueryPerformanceFrequency(&g_pir_qpc_freq);
    return TRUE;
}

int64_t __pir_os_clock_mono_ns(void) {
    InitOnceExecuteOnce(&g_pir_qpc_once, pir_init_qpc_freq, NULL, NULL);
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    if (g_pir_qpc_freq.QuadPart <= 0) return 0;
    int64_t sec = cnt.QuadPart / g_pir_qpc_freq.QuadPart;
    int64_t rem = cnt.QuadPart % g_pir_qpc_freq.QuadPart;
    return sec * 1000000000LL + (rem * 1000000000LL) / g_pir_qpc_freq.QuadPart;
}

void __pir_os_sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    int64_t ms = (ns / 1000000LL) + ((ns % 1000000LL) != 0 ? 1LL : 0LL);
    while (ms > 0) {
        DWORD slice = (ms > 60000LL) ? 60000u : (DWORD)ms;
        Sleep(slice);
        ms -= (int64_t)slice;
    }
}

/* ---- Files / FS / Environment / Process ---- */

int32_t __pir_os_fd_open(const char *path, int32_t flags, int32_t mode) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    DWORD attrs = GetFileAttributesA(path);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return PIR_ERR_ISDIR;
    }
    int oflags = _O_BINARY;
    if ((flags & PIR_O_RDWR) != 0)        oflags |= _O_RDWR;
    else if ((flags & PIR_O_WRONLY) != 0) oflags |= _O_WRONLY;
    else                                  oflags |= _O_RDONLY;
    if ((flags & PIR_O_CREAT) != 0)  oflags |= _O_CREAT;
    if ((flags & PIR_O_TRUNC) != 0)  oflags |= _O_TRUNC;
    if ((flags & PIR_O_APPEND) != 0) oflags |= _O_APPEND;
    if ((flags & PIR_O_EXCL) != 0)   oflags |= _O_EXCL;
    int pmode = _S_IREAD | _S_IWRITE;
    if (mode != 0 && (mode & 0222) == 0) pmode = _S_IREAD;
    int fd = _open(path, oflags, pmode);
    if (fd < 0) return pir_map_crt_errno(errno);
    return (int32_t)fd;
}

int32_t __pir_os_fd_close(int32_t fd) {
    if (fd < 0) return PIR_ERR_INVAL;
    return (_close((int)fd) == 0) ? PIR_OK : pir_map_crt_errno(errno);
}

int64_t __pir_os_fd_read(int32_t fd, void *buf, int64_t len) {
    if (fd < 0 || len < 0 || (!buf && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    unsigned int chunk = (len > 0x7FFFFFFFLL) ? 0x7FFFFFFFu : (unsigned int)len;
    int n = _read((int)fd, buf, chunk);
    return (n < 0) ? pir_map_crt_errno(errno) : (int64_t)n;
}

int64_t __pir_os_fd_write(int32_t fd, const void *buf, int64_t len) {
    if (fd < 0 || len < 0 || (!buf && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    const uint8_t *p = (const uint8_t *)buf;
    int64_t total = 0;
    while (total < len) {
        int64_t rem = len - total;
        unsigned int chunk = (rem > 0x7FFFFFFFLL) ? 0x7FFFFFFFu : (unsigned int)rem;
        int n = _write((int)fd, p + total, chunk);
        if (n < 0) return (total > 0) ? total : pir_map_crt_errno(errno);
        if (n == 0) break;
        total += (int64_t)n;
    }
    return total;
}

int64_t __pir_os_fd_seek(int32_t fd, int64_t offset, int32_t whence) {
    if (fd < 0) return PIR_ERR_INVAL;
    int w;
    if (whence == PIR_SEEK_SET)      w = SEEK_SET;
    else if (whence == PIR_SEEK_CUR) w = SEEK_CUR;
    else if (whence == PIR_SEEK_END) w = SEEK_END;
    else return PIR_ERR_INVAL;
    __int64 pos = _lseeki64((int)fd, (__int64)offset, w);
    return (pos < 0) ? pir_map_crt_errno(errno) : (int64_t)pos;
}

int64_t __pir_os_fd_size(int32_t fd) {
    if (fd < 0) return PIR_ERR_INVAL;
    __int64 sz = _filelengthi64((int)fd);
    return (sz < 0) ? pir_map_crt_errno(errno) : (int64_t)sz;
}

int32_t __pir_os_fd_truncate(int32_t fd, int64_t size) {
    if (fd < 0 || size < 0) return PIR_ERR_INVAL;
    int err = _chsize_s((int)fd, (__int64)size);
    return (err == 0) ? PIR_OK : pir_map_crt_errno(err);
}

int32_t __pir_os_fd_isatty(int32_t fd) {
    if (fd < 0) return 0;
    return _isatty((int)fd) ? 1 : 0;
}

int32_t __pir_os_path_unlink(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    return DeleteFileA(path) ? PIR_OK : pir_map_winerr(GetLastError());
}

int32_t __pir_os_path_exists(const char *path) {
    if (!path || path[0] == '\0') return 0;
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    return (attr & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
}

static int32_t pir_win_mkdir_one(const char *path) {
    if (CreateDirectoryA(path, NULL)) return PIR_OK;
    DWORD e = GetLastError();
    if (e == ERROR_ALREADY_EXISTS) {
        DWORD attr = GetFileAttributesA(path);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            return PIR_OK;
        }
        return PIR_ERR_EXIST;
    }
    return pir_map_winerr(e);
}

int32_t __pir_os_mkdir_p(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_INVAL;
    size_t len = strlen(path);
    char *buf = (char *)malloc(len + 1u);
    if (!buf) return PIR_ERR_NOMEM;
    memcpy(buf, path, len + 1u);
    while (len > 1u && (buf[len - 1u] == '/' || buf[len - 1u] == '\\')) {
        if (len == 3u && buf[1] == ':') break;
        buf[--len] = '\0';
    }
    int32_t res = PIR_OK;
    for (size_t i = 1u; i < len && res == PIR_OK; ++i) {
        if (buf[i] == '/' || buf[i] == '\\') {
            char saved = buf[i];
            buf[i] = '\0';
            if (!(i == 2u && buf[1] == ':')) {
                res = pir_win_mkdir_one(buf);
            }
            buf[i] = saved;
        }
    }
    if (res == PIR_OK &&
        !((len == 2u && buf[1] == ':') ||
          (len == 3u && buf[1] == ':' && (buf[2] == '/' || buf[2] == '\\')))) {
        res = pir_win_mkdir_one(buf);
    }
    free(buf);
    return res;
}

int32_t __pir_os_spawn(const char *prog, const char *const *argv) {
    if (!prog || prog[0] == '\0' || !argv) return PIR_ERR_INVAL;
    size_t cap = 256u;
    size_t pos = 0u;
    char *cmd = (char *)malloc(cap);
    if (!cmd) return PIR_ERR_NOMEM;
    for (size_t i = 0u; argv[i] != NULL; ++i) {
        const char *a = argv[i];
        size_t alen = strlen(a);
        size_t need = pos + alen * 2u + 4u;
        if (need > cap) {
            while (need > cap) cap *= 2u;
            char *nc = (char *)realloc(cmd, cap);
            if (!nc) { free(cmd); return PIR_ERR_NOMEM; }
            cmd = nc;
        }
        if (i > 0u) cmd[pos++] = ' ';
        cmd[pos++] = '"';
        size_t bs = 0u;
        for (size_t j = 0u; j < alen; ++j) {
            if (a[j] == '\\') {
                bs++;
            } else if (a[j] == '"') {
                for (size_t k = 0u; k < bs * 2u + 1u; ++k) cmd[pos++] = '\\';
                cmd[pos++] = '"';
                bs = 0u;
            } else {
                for (size_t k = 0u; k < bs; ++k) cmd[pos++] = '\\';
                bs = 0u;
                cmd[pos++] = a[j];
            }
        }
        for (size_t k = 0u; k < bs * 2u; ++k) cmd[pos++] = '\\';
        cmd[pos++] = '"';
    }
    cmd[pos] = '\0';
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    BOOL ok = CreateProcessA(prog, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    free(cmd);
    if (!ok) return pir_map_winerr(GetLastError());
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if ((code & 0x80000000u) != 0u) {
        return (int32_t)(128u + (code & 0x7Fu));
    }
    return (int32_t)code;
}

int32_t __pir_os_temp_open(char *out_path, int64_t out_cap) {
    if (!out_path || out_cap < 24) return PIR_ERR_INVAL;
    char dir[MAX_PATH];
    DWORD dlen = GetTempPathA(MAX_PATH, dir);
    if (dlen == 0 || dlen >= MAX_PATH) return PIR_ERR_GENERIC;
    char name[MAX_PATH];
    if (GetTempFileNameA(dir, "pir", 0, name) == 0) return pir_map_winerr(GetLastError());
    size_t nlen = strlen(name);
    if ((int64_t)nlen + 1 > out_cap) { DeleteFileA(name); return PIR_ERR_RANGE; }
    memcpy(out_path, name, nlen + 1u);
    int fd = _open(name, _O_RDWR | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
    if (fd < 0) { DeleteFileA(name); return pir_map_crt_errno(errno); }
    return (int32_t)fd;
}

int32_t __pir_os_getcwd(char *out_buf, int64_t out_cap) {
    if (!out_buf || out_cap <= 1) return PIR_ERR_INVAL;
    DWORD cap = (out_cap > (int64_t)UINT32_MAX) ? UINT32_MAX : (DWORD)out_cap;
    DWORD n = GetCurrentDirectoryA(cap, out_buf);
    if (n == 0 || n >= cap) return PIR_ERR_RANGE;
    return (int32_t)n;
}

int64_t __pir_os_getenv(const char *name, char *out_buf, int64_t out_cap) {
    if (!name || name[0] == '\0') return PIR_ERR_INVAL;
    DWORD cap = 0u;
    if (out_buf && out_cap > 0) {
        cap = (out_cap > (int64_t)UINT32_MAX) ? UINT32_MAX : (DWORD)out_cap;
    }
    SetLastError(0);
    DWORD n = GetEnvironmentVariableA(name, cap ? out_buf : NULL, cap);
    if (n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return PIR_ERR_NOENT;
    if (cap == 0u) return (n > 0u) ? (int64_t)(n - 1u) : 0;
    if (n >= cap) {
        if (cap == 1u) {
            out_buf[0] = '\0';
        } else {
            char *tmp = (char *)malloc((size_t)n);
            if (tmp) {
                DWORD n2 = GetEnvironmentVariableA(name, tmp, n);
                if (n2 > 0u && n2 < n) {
                    size_t copy = ((size_t)n2 < (size_t)(cap - 1u)) ? (size_t)n2 : (size_t)(cap - 1u);
                    if (copy > 0u) memcpy(out_buf, tmp, copy);
                    out_buf[copy] = '\0';
                } else {
                    out_buf[0] = '\0';
                }
                free(tmp);
            } else {
                out_buf[0] = '\0';
            }
        }
        return (int64_t)(n - 1u);
    }
    return (int64_t)n;
}

int32_t __pir_os_atexit(void (*fn)(void)) {
    if (!fn) return PIR_ERR_INVAL;
    return (atexit(fn) == 0) ? PIR_OK : PIR_ERR_GENERIC;
}

/* ---- Threads & Synchronization ---- */

typedef struct PirWinMutex {
    CRITICAL_SECTION cs;
} PirWinMutex;

void *__pir_os_mutex_new(int32_t recursive) {
    (void)recursive; /* Win32 CRITICAL_SECTION is natively recursive */
    PirWinMutex *m = (PirWinMutex *)malloc(sizeof(PirWinMutex));
    if (!m) return NULL;
    InitializeCriticalSection(&m->cs);
    return m;
}

void __pir_os_mutex_free(void *mtx) {
    if (!mtx) return;
    DeleteCriticalSection(&((PirWinMutex *)mtx)->cs);
    free(mtx);
}

void __pir_os_mutex_lock(void *mtx) {
    if (mtx) EnterCriticalSection(&((PirWinMutex *)mtx)->cs);
}

int32_t __pir_os_mutex_trylock(void *mtx) {
    if (!mtx) return PIR_ERR_INVAL;
    return TryEnterCriticalSection(&((PirWinMutex *)mtx)->cs) ? PIR_OK : PIR_ERR_GENERIC;
}

void __pir_os_mutex_unlock(void *mtx) {
    if (mtx) LeaveCriticalSection(&((PirWinMutex *)mtx)->cs);
}

void *__pir_os_cond_new(void) {
    CONDITION_VARIABLE *c = (CONDITION_VARIABLE *)malloc(sizeof(CONDITION_VARIABLE));
    if (!c) return NULL;
    InitializeConditionVariable(c);
    return c;
}

void __pir_os_cond_free(void *cv) { free(cv); }

void __pir_os_cond_wait(void *cv, void *mtx) {
    if (cv && mtx) {
        SleepConditionVariableCS((CONDITION_VARIABLE *)cv,
                                 &((PirWinMutex *)mtx)->cs, INFINITE);
    }
}

int32_t __pir_os_cond_timedwait_ns(void *cv, void *mtx, int64_t rel_ns) {
    if (!cv || !mtx) return PIR_ERR_INVAL;
    if (rel_ns <= 0) return PIR_ERR_TIMEDOUT;
    int64_t ms = (rel_ns / 1000000LL) + ((rel_ns % 1000000LL) != 0 ? 1LL : 0LL);
    DWORD timeout = (ms > 3600000LL) ? 3600000u : (DWORD)ms;
    BOOL ok = SleepConditionVariableCS((CONDITION_VARIABLE *)cv,
                                       &((PirWinMutex *)mtx)->cs, timeout);
    if (ok) return PIR_OK;
    return (GetLastError() == ERROR_TIMEOUT) ? PIR_ERR_TIMEDOUT : PIR_ERR_GENERIC;
}

void __pir_os_cond_signal(void *cv) {
    if (cv) WakeConditionVariable((CONDITION_VARIABLE *)cv);
}

void __pir_os_cond_broadcast(void *cv) {
    if (cv) WakeAllConditionVariable((CONDITION_VARIABLE *)cv);
}

typedef struct PirWinThreadStart {
    void (*fn)(void *);
    void  *arg;
} PirWinThreadStart;

static DWORD WINAPI pir_win_trampoline(LPVOID raw) {
    PirWinThreadStart *st = (PirWinThreadStart *)raw;
    void (*fn)(void *) = st->fn;
    void *arg = st->arg;
    free(st);
    if (fn) fn(arg);
    return 0;
}

static int pir_win_prio(int32_t prio) {
    if (prio <= 2) return THREAD_PRIORITY_LOWEST;
    if (prio <= 4) return THREAD_PRIORITY_BELOW_NORMAL;
    if (prio <= 6) return THREAD_PRIORITY_NORMAL;
    if (prio <= 8) return THREAD_PRIORITY_ABOVE_NORMAL;
    return THREAD_PRIORITY_HIGHEST;
}

void *__pir_os_thread_spawn(void (*fn)(void *), void *arg,
                            int64_t stack_size, int32_t priority) {
    if (!fn) return NULL;
    PirWinThreadStart *st = (PirWinThreadStart *)malloc(sizeof(PirWinThreadStart));
    if (!st) return NULL;
    st->fn  = fn;
    st->arg = arg;
    HANDLE h = CreateThread(NULL, (SIZE_T)(stack_size > 0 ? stack_size : 0),
                            pir_win_trampoline, st, 0, NULL);
    if (!h) { free(st); return NULL; }
    if (priority >= 0) SetThreadPriority(h, pir_win_prio(priority));
    return (void *)h;
}

int32_t __pir_os_thread_join(void *thr) {
    if (!thr) return PIR_ERR_INVAL;
    WaitForSingleObject((HANDLE)thr, INFINITE);
    CloseHandle((HANDLE)thr);
    return PIR_OK;
}

int32_t __pir_os_thread_detach(void *thr) {
    if (!thr) return PIR_ERR_INVAL;
    CloseHandle((HANDLE)thr);
    return PIR_OK;
}

void __pir_os_thread_yield(void) { SwitchToThread(); }
void __pir_os_thread_exit(void)  { ExitThread(0); }

int32_t __pir_os_thread_set_prio(int32_t prio) {
    if (prio < 0) return PIR_OK;
    return SetThreadPriority(GetCurrentThread(), pir_win_prio(prio)) ? PIR_OK : PIR_ERR_GENERIC;
}

int64_t __pir_os_thread_prio_push(int32_t prio) {
    int prev = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), pir_win_prio(prio));
    return (int64_t)((UINT64_C(1) << 63) | (uint64_t)(uint32_t)prev);
}

void __pir_os_thread_prio_pop(int64_t token) {
    uint64_t u = (uint64_t)token;
    if ((u >> 63) == 0u) return;
    SetThreadPriority(GetCurrentThread(), (int)(int32_t)(u & UINT64_C(0xFFFFFFFF)));
}

typedef struct PirWinFlsKey { DWORD idx; } PirWinFlsKey;

void *__pir_os_tls_key_new(void (*dtor)(void *)) {
    PirWinFlsKey *k = (PirWinFlsKey *)malloc(sizeof(PirWinFlsKey));
    if (!k) return NULL;
    k->idx = FlsAlloc((PFLS_CALLBACK_FUNCTION)dtor);
    if (k->idx == FLS_OUT_OF_INDEXES) { free(k); return NULL; }
    return k;
}

void __pir_os_tls_key_set(void *key, void *val) {
    if (key) FlsSetValue(((PirWinFlsKey *)key)->idx, val);
}

void *__pir_os_tls_key_get(void *key) {
    return key ? FlsGetValue(((PirWinFlsKey *)key)->idx) : NULL;
}

/* ---- Faults / Stack Overflow ---- */

void __pir_os_set_stack_overflow_tag(const void *exc_tag) {
    (void)exc_tag;
}

void *__pir_os_stack_guard_install(void) {
    ULONG guar = 65536u;
    SetThreadStackGuarantee(&guar);
    return NULL;
}

void __pir_os_stack_guard_uninstall(void *token) {
    (void)token;
}

#endif /* _WIN32 || _WIN64 */
