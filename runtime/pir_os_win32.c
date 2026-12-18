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
#include <time.h>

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

static int64_t pir_win_filetime_to_ns(FILETIME ft) {
    uint64_t t100 = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    /* 1601-01-01 to 1970-01-01 in 100ns ticks = 116444736000000000ULL */
    const uint64_t epoch_diff = UINT64_C(116444736000000000);
    if (t100 >= epoch_diff) {
        return (int64_t)((t100 - epoch_diff) * UINT64_C(100));
    }
    return -(int64_t)((epoch_diff - t100) * UINT64_C(100));
}

int64_t __pir_os_clock_wall_ns(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return pir_win_filetime_to_ns(ft);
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

int32_t __pir_os_local_time_fields(int64_t wall_ns, int32_t *out_8) {
    if (!out_8) return PIR_ERR_INVAL;
    int64_t sec = wall_ns / 1000000000LL;
    int64_t rem = wall_ns % 1000000000LL;
    if (rem < 0) {
        sec -= 1;
        rem += 1000000000LL;
    }
    __time64_t t64 = (__time64_t)sec;
    struct tm tmv;
    if (_localtime64_s(&tmv, &t64) != 0) return PIR_ERR_RANGE;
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

static void pir_win_copy_str_out(const char *src, size_t len, char *out_buf, int64_t out_cap) {
    if (!out_buf || out_cap <= 0) return;
    uint64_t avail_u = (uint64_t)(out_cap - 1);
    size_t avail = (avail_u > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)avail_u;
    size_t copy = (len < avail) ? len : avail;
    if (copy > 0u) memcpy(out_buf, src, copy);
    out_buf[copy] = '\0';
}

static void pir_win_fill_attr(DWORD attr, DWORD sz_hi, DWORD sz_lo, FILETIME mtime,
                              int32_t follow_links, int32_t *out_kind, int32_t *out_mode,
                              int64_t *out_size, int64_t *out_mtime_ns) {
    if (out_kind) {
        if (!follow_links && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            *out_kind = PIR_FILE_LINK;
        } else if ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            *out_kind = PIR_FILE_DIR;
        } else {
            *out_kind = PIR_FILE_REG;
        }
    }
    if (out_mode) {
        if ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            *out_mode = 0755;
        } else {
            *out_mode = ((attr & FILE_ATTRIBUTE_READONLY) != 0u) ? 0444 : 0644;
        }
    }
    if (out_size) {
        *out_size = (int64_t)(((uint64_t)sz_hi << 32) | (uint64_t)sz_lo);
    }
    if (out_mtime_ns) {
        *out_mtime_ns = pir_win_filetime_to_ns(mtime);
    }
}

static int32_t pir_win_decode_exit(DWORD code) {
    if ((code & 0x80000000u) != 0u) {
        return (int32_t)(128u + (code & 0x7Fu));
    }
    return (int32_t)code;
}

static char *pir_win_build_cmdline(const char *const *argv, const char *fallback_argv0) {
    size_t cap = 256u;
    size_t pos = 0u;
    char *cmd = (char *)malloc(cap);
    if (!cmd) return NULL;
    size_t count = 0u;
    while (argv[count] != NULL) count++;
    const char *single[2];
    const char *const *vec = argv;
    if (count == 0u && fallback_argv0 != NULL) {
        single[0] = fallback_argv0;
        single[1] = NULL;
        vec = single;
    }
    for (size_t i = 0u; vec[i] != NULL; ++i) {
        const char *a = vec[i];
        size_t alen = strlen(a);
        size_t need = pos + alen * 2u + 4u;
        if (need > cap) {
            while (need > cap) cap *= 2u;
            char *nc = (char *)realloc(cmd, cap);
            if (!nc) { free(cmd); return NULL; }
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
    return cmd;
}

int32_t __pir_os_fd_stat(int32_t fd, int32_t *out_kind, int32_t *out_mode,
                         int64_t *out_size, int64_t *out_mtime_ns) {
    if (fd < 0) return PIR_ERR_INVAL;
    intptr_t osfh = _get_osfhandle((int)fd);
    if (osfh == -1) return PIR_ERR_INVAL;
    HANDLE h = (HANDLE)osfh;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileInformationByHandle(h, &info)) {
        pir_win_fill_attr(info.dwFileAttributes, info.nFileSizeHigh, info.nFileSizeLow,
                          info.ftLastWriteTime, 1, out_kind, out_mode, out_size, out_mtime_ns);
        return PIR_OK;
    }
    DWORD ftype = GetFileType(h);
    if (ftype == FILE_TYPE_CHAR || ftype == FILE_TYPE_PIPE) {
        if (out_kind)     *out_kind     = PIR_FILE_OTHER;
        if (out_mode)     *out_mode     = 0600;
        if (out_size)     *out_size     = 0;
        if (out_mtime_ns) *out_mtime_ns = 0;
        return PIR_OK;
    }
    return pir_map_winerr(GetLastError());
}

int32_t __pir_os_fd_poll_read(int32_t fd, int64_t timeout_ns) {
    if (fd < 0) return PIR_ERR_INVAL;
    intptr_t osfh = _get_osfhandle((int)fd);
    if (osfh == -1) return PIR_ERR_INVAL;
    HANDLE h = (HANDLE)osfh;
    DWORD ftype = GetFileType(h);
    if (ftype == FILE_TYPE_DISK) return 1;
    if (ftype == FILE_TYPE_PIPE) {
        int64_t deadline = 0;
        if (timeout_ns > 0) {
            int64_t now = __pir_os_clock_mono_ns();
            deadline = (now > INT64_MAX - timeout_ns) ? INT64_MAX : (now + timeout_ns);
        }
        for (;;) {
            DWORD avail = 0u;
            if (PeekNamedPipe(h, NULL, 0u, NULL, &avail, NULL)) {
                if (avail > 0u) return 1;
            } else {
                DWORD e = GetLastError();
                if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return 1;
                return pir_map_winerr(e);
            }
            if (timeout_ns == 0) return 0;
            if (timeout_ns > 0 && __pir_os_clock_mono_ns() >= deadline) return 0;
            Sleep(1u);
        }
    }
    DWORD ms = INFINITE;
    if (timeout_ns == 0) {
        ms = 0u;
    } else if (timeout_ns > 0) {
        int64_t m64 = (timeout_ns / 1000000LL) + ((timeout_ns % 1000000LL) != 0 ? 1LL : 0LL);
        ms = (m64 > (int64_t)0x7FFFFFFFLL) ? 0x7FFFFFFFu : (DWORD)m64;
    }
    DWORD wr = WaitForSingleObject(h, ms);
    if (wr == WAIT_OBJECT_0) return 1;
    if (wr == WAIT_TIMEOUT)  return 0;
    return pir_map_winerr(GetLastError());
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

int32_t __pir_os_path_stat(const char *path, int32_t follow_links,
                           int32_t *out_kind, int32_t *out_mode,
                           int64_t *out_size, int64_t *out_mtime_ns) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        return pir_map_winerr(GetLastError());
    }
    if (follow_links && (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        HANDLE h = CreateFileA(path, 0u,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h == INVALID_HANDLE_VALUE) return pir_map_winerr(GetLastError());
        BY_HANDLE_FILE_INFORMATION info;
        BOOL ok = GetFileInformationByHandle(h, &info);
        DWORD err = ok ? 0u : GetLastError();
        CloseHandle(h);
        if (!ok) return pir_map_winerr(err);
        pir_win_fill_attr(info.dwFileAttributes, info.nFileSizeHigh, info.nFileSizeLow,
                          info.ftLastWriteTime, 1, out_kind, out_mode, out_size, out_mtime_ns);
        return PIR_OK;
    }
    pir_win_fill_attr(fad.dwFileAttributes, fad.nFileSizeHigh, fad.nFileSizeLow,
                      fad.ftLastWriteTime, follow_links, out_kind, out_mode, out_size, out_mtime_ns);
    return PIR_OK;
}

int32_t __pir_os_path_rename(const char *old_path, const char *new_path) {
    if (!old_path || !new_path) return PIR_ERR_INVAL;
    if (old_path[0] == '\0' || new_path[0] == '\0') return PIR_ERR_NOENT;
    return MoveFileExA(old_path, new_path,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
           ? PIR_OK : pir_map_winerr(GetLastError());
}

int32_t __pir_os_path_chmod(const char *path, int32_t mode) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (mode < 0) return PIR_ERR_INVAL;
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return pir_map_winerr(GetLastError());
    if ((mode & 0222) == 0) attr |= FILE_ATTRIBUTE_READONLY;
    else                    attr &= ~(DWORD)FILE_ATTRIBUTE_READONLY;
    return SetFileAttributesA(path, attr) ? PIR_OK : pir_map_winerr(GetLastError());
}

int32_t __pir_os_path_access(const char *path, int32_t mode_mask) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (mode_mask < 0 || (mode_mask & ~(PIR_ACCESS_R | PIR_ACCESS_W | PIR_ACCESS_X)) != 0) {
        return PIR_ERR_INVAL;
    }
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return pir_map_winerr(GetLastError());
    if ((mode_mask & PIR_ACCESS_W) != 0 &&
        (attr & FILE_ATTRIBUTE_READONLY) != 0u &&
        (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return PIR_ERR_ACCES;
    }
    return PIR_OK;
}

int32_t __pir_os_mkdir(const char *path, int32_t mode) {
    (void)mode;
    if (!path || path[0] == '\0') return PIR_ERR_INVAL;
    return CreateDirectoryA(path, NULL) ? PIR_OK : pir_map_winerr(GetLastError());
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

int32_t __pir_os_rmdir(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    return RemoveDirectoryA(path) ? PIR_OK : pir_map_winerr(GetLastError());
}

int32_t __pir_os_chdir(const char *path) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    return SetCurrentDirectoryA(path) ? PIR_OK : pir_map_winerr(GetLastError());
}

int64_t __pir_os_realpath(const char *path, char *out_buf, int64_t out_cap) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        return (int64_t)pir_map_winerr(GetLastError());
    }
    DWORD need = GetFullPathNameA(path, 0u, NULL, NULL);
    if (need == 0u) return (int64_t)pir_map_winerr(GetLastError());
    char *tmp = (char *)malloc((size_t)need);
    if (!tmp) return PIR_ERR_NOMEM;
    DWORD n = GetFullPathNameA(path, need, tmp, NULL);
    if (n == 0u || n >= need) {
        DWORD e = GetLastError();
        free(tmp);
        return (int64_t)pir_map_winerr(e);
    }
    pir_win_copy_str_out(tmp, (size_t)n, out_buf, out_cap);
    free(tmp);
    return (int64_t)n;
}

int64_t __pir_os_readlink(const char *path, char *out_buf, int64_t out_cap) {
    if (!path || path[0] == '\0') return PIR_ERR_NOENT;
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return (int64_t)pir_map_winerr(GetLastError());
    if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) == 0u) return PIR_ERR_INVAL;
    HANDLE h = CreateFileA(path, 0u,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return (int64_t)pir_map_winerr(GetLastError());
    DWORD need = GetFinalPathNameByHandleA(h, NULL, 0u, FILE_NAME_NORMALIZED);
    if (need == 0u) {
        DWORD e = GetLastError();
        CloseHandle(h);
        return (int64_t)pir_map_winerr(e);
    }
    char *tmp = (char *)malloc((size_t)need + 1u);
    if (!tmp) {
        CloseHandle(h);
        return PIR_ERR_NOMEM;
    }
    DWORD n = GetFinalPathNameByHandleA(h, tmp, need + 1u, FILE_NAME_NORMALIZED);
    DWORD err = (n == 0u) ? GetLastError() : 0u;
    CloseHandle(h);
    if (n == 0u) {
        free(tmp);
        return (int64_t)pir_map_winerr(err);
    }
    const char *src = tmp;
    size_t len = (size_t)n;
    if (len > 4u && memcmp(src, "\\\\?\\", 4u) == 0) {
        src += 4u;
        len -= 4u;
    }
    pir_win_copy_str_out(src, len, out_buf, out_cap);
    free(tmp);
    return (int64_t)len;
}

int64_t __pir_os_temp_dir(char *out_buf, int64_t out_cap) {
    DWORD need = GetTempPathA(0u, NULL);
    if (need == 0u) return (int64_t)pir_map_winerr(GetLastError());
    char *tmp = (char *)malloc((size_t)need + 1u);
    if (!tmp) return PIR_ERR_NOMEM;
    DWORD n = GetTempPathA(need + 1u, tmp);
    if (n == 0u) {
        DWORD e = GetLastError();
        free(tmp);
        return (int64_t)pir_map_winerr(e);
    }
    size_t len = (size_t)n;
    while (len > 1u && (tmp[len - 1u] == '\\' || tmp[len - 1u] == '/')) {
        if (len == 3u && tmp[1] == ':') break;
        --len;
    }
    pir_win_copy_str_out(tmp, len, out_buf, out_cap);
    free(tmp);
    return (int64_t)len;
}

int32_t __pir_os_mkdtemp(const char *prefix, char *out_path, int64_t out_cap) {
    if (!out_path || out_cap <= 1) return PIR_ERR_INVAL;
    char base[MAX_PATH * 2];
    size_t blen = 0u;
    if (!prefix || prefix[0] == '\0') {
        int64_t td = __pir_os_temp_dir(base, (int64_t)sizeof(base) - 32);
        if (td < 0) return (int32_t)td;
        blen = (size_t)td;
        if (blen > 0u && base[blen - 1u] != '\\' && base[blen - 1u] != '/') {
            base[blen++] = '\\';
        }
        memcpy(base + blen, "pir_tmp_", 8u);
        blen += 8u;
    } else if (strchr(prefix, '\\') != NULL || strchr(prefix, '/') != NULL) {
        size_t plen = strlen(prefix);
        if (plen + 16u >= sizeof(base)) return PIR_ERR_RANGE;
        memcpy(base, prefix, plen);
        blen = plen;
    } else {
        int64_t td = __pir_os_temp_dir(base, (int64_t)sizeof(base) - 64);
        if (td < 0) return (int32_t)td;
        blen = (size_t)td;
        if (blen > 0u && base[blen - 1u] != '\\' && base[blen - 1u] != '/') {
            base[blen++] = '\\';
        }
        size_t plen = strlen(prefix);
        if (blen + plen + 16u >= sizeof(base)) return PIR_ERR_RANGE;
        memcpy(base + blen, prefix, plen);
        blen += plen;
    }
    static const char hex[] = "0123456789abcdef";
    for (int attempt = 0; attempt < 256; ++attempt) {
        uint8_t rnd[6];
        if (__pir_os_random_bytes(rnd, (int64_t)sizeof(rnd)) != PIR_OK) {
            uint64_t mix = (uint64_t)GetTickCount64() ^ ((uint64_t)GetCurrentProcessId() << 16)
                         ^ ((uint64_t)(uint32_t)attempt * UINT64_C(2654435761));
            for (size_t k = 0u; k < 6u; ++k) {
                rnd[k] = (uint8_t)((mix >> (k * 8u)) & 0xFFu);
            }
        }
        for (size_t k = 0u; k < 6u; ++k) {
            base[blen + k] = hex[rnd[k] & 0x0Fu];
        }
        base[blen + 6u] = '\0';
        if (CreateDirectoryA(base, NULL)) {
            if ((int64_t)(blen + 7u) > out_cap) {
                RemoveDirectoryA(base);
                return PIR_ERR_RANGE;
            }
            memcpy(out_path, base, blen + 7u);
            return PIR_OK;
        }
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS) return pir_map_winerr(e);
    }
    return PIR_ERR_EXIST;
}

typedef struct PirWinDir {
    HANDLE           h;
    WIN32_FIND_DATAA fd;
    int              has_first;
    int              done;
} PirWinDir;

void *__pir_os_dir_open(const char *path) {
    if (!path || path[0] == '\0') return NULL;
    size_t len = strlen(path);
    char *pat = (char *)malloc(len + 3u);
    if (!pat) return NULL;
    memcpy(pat, path, len);
    if (len > 0u && pat[len - 1u] != '\\' && pat[len - 1u] != '/') {
        pat[len++] = '\\';
    }
    pat[len++] = '*';
    pat[len]   = '\0';

    PirWinDir *d = (PirWinDir *)malloc(sizeof(PirWinDir));
    if (!d) { free(pat); return NULL; }
    memset(d, 0, sizeof(*d));
    d->h = FindFirstFileA(pat, &d->fd);
    DWORD err = (d->h == INVALID_HANDLE_VALUE) ? GetLastError() : 0u;
    free(pat);
    if (d->h == INVALID_HANDLE_VALUE) {
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) {
            DWORD attr = GetFileAttributesA(path);
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                d->done = 1;
                return (void *)d;
            }
        }
        free(d);
        return NULL;
    }
    d->has_first = 1;
    return (void *)d;
}

int64_t __pir_os_dir_next(void *dir, char *out_name, int64_t out_cap, int32_t *out_kind) {
    if (!dir) return PIR_ERR_INVAL;
    PirWinDir *d = (PirWinDir *)dir;
    while (!d->done) {
        if (d->has_first) {
            d->has_first = 0;
        } else if (!FindNextFileA(d->h, &d->fd)) {
            DWORD e = GetLastError();
            d->done = 1;
            return (e == ERROR_NO_MORE_FILES) ? 0 : (int64_t)pir_map_winerr(e);
        }
        const char *nm = d->fd.cFileName;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) {
            continue;
        }
        size_t nlen = strlen(nm);
        pir_win_copy_str_out(nm, nlen, out_name, out_cap);
        if (out_kind) {
            DWORD a = d->fd.dwFileAttributes;
            if ((a & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) *out_kind = PIR_FILE_LINK;
            else if ((a & FILE_ATTRIBUTE_DIRECTORY) != 0u) *out_kind = PIR_FILE_DIR;
            else *out_kind = PIR_FILE_REG;
        }
        return (int64_t)nlen;
    }
    return 0;
}

int32_t __pir_os_dir_close(void *dir) {
    if (!dir) return PIR_ERR_INVAL;
    PirWinDir *d = (PirWinDir *)dir;
    int32_t res = PIR_OK;
    if (d->h != INVALID_HANDLE_VALUE && d->h != NULL) {
        if (!FindClose(d->h)) res = pir_map_winerr(GetLastError());
    }
    free(d);
    return res;
}

int32_t __pir_os_getpid(void) {
    return (int32_t)GetCurrentProcessId();
}

int32_t __pir_os_shell(const char *cmd) {
    if (!cmd) return PIR_ERR_INVAL;
    char comspec[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("COMSPEC", comspec, MAX_PATH);
    const char *sh = (n > 0u && n < MAX_PATH) ? comspec : "cmd.exe";
    size_t slen = strlen(sh);
    size_t clen = strlen(cmd);
    char *line = (char *)malloc(slen + clen + 16u);
    if (!line) return PIR_ERR_NOMEM;
    size_t p = 0u;
    line[p++] = '"';
    memcpy(line + p, sh, slen); p += slen;
    memcpy(line + p, "\" /c ", 5u); p += 5u;
    memcpy(line + p, cmd, clen); p += clen;
    line[p] = '\0';

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    BOOL ok = CreateProcessA(NULL, line, NULL, NULL, FALSE, 0u, NULL, NULL, &si, &pi);
    DWORD err = ok ? 0u : GetLastError();
    free(line);
    if (!ok) return pir_map_winerr(err);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1u;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return pir_win_decode_exit(code);
}

int32_t __pir_os_spawn(const char *prog, const char *const *argv) {
    if (!prog || prog[0] == '\0' || !argv) return PIR_ERR_INVAL;
    char *cmd = pir_win_build_cmdline(argv, prog);
    if (!cmd) return PIR_ERR_NOMEM;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    BOOL ok = CreateProcessA(prog, cmd, NULL, NULL, FALSE, 0u, NULL, NULL, &si, &pi);
    DWORD err = ok ? 0u : GetLastError();
    free(cmd);
    if (!ok) return pir_map_winerr(err);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1u;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return pir_win_decode_exit(code);
}

static HANDLE pir_win_dup_inh_fd(int32_t fd, DWORD std_id, int *out_close) {
    *out_close = 0;
    if (fd < 0) return GetStdHandle(std_id);
    intptr_t osfh = _get_osfhandle((int)fd);
    if (osfh == -1) return INVALID_HANDLE_VALUE;
    HANDLE dup_h = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)osfh, GetCurrentProcess(),
                         &dup_h, 0u, TRUE, DUPLICATE_SAME_ACCESS)) {
        return INVALID_HANDLE_VALUE;
    }
    *out_close = 1;
    return dup_h;
}

int32_t __pir_os_spawn_redir(const char *prog, const char *const *argv,
                             int32_t in_fd, int32_t out_fd, int32_t err_fd) {
    if (!prog || prog[0] == '\0' || !argv) return PIR_ERR_INVAL;
    int close_in = 0, close_out = 0, close_err = 0;
    HANDLE h_in  = pir_win_dup_inh_fd(in_fd,  STD_INPUT_HANDLE,  &close_in);
    HANDLE h_out = pir_win_dup_inh_fd(out_fd, STD_OUTPUT_HANDLE, &close_out);
    HANDLE h_err = pir_win_dup_inh_fd(err_fd, STD_ERROR_HANDLE,  &close_err);
    if ((in_fd >= 0 && h_in == INVALID_HANDLE_VALUE) ||
        (out_fd >= 0 && h_out == INVALID_HANDLE_VALUE) ||
        (err_fd >= 0 && h_err == INVALID_HANDLE_VALUE)) {
        if (close_in)  CloseHandle(h_in);
        if (close_out) CloseHandle(h_out);
        if (close_err) CloseHandle(h_err);
        return PIR_ERR_INVAL;
    }
    char *cmd = pir_win_build_cmdline(argv, prog);
    if (!cmd) {
        if (close_in)  CloseHandle(h_in);
        if (close_out) CloseHandle(h_out);
        if (close_err) CloseHandle(h_err);
        return PIR_ERR_NOMEM;
    }
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = h_in;
    si.hStdOutput = h_out;
    si.hStdError  = h_err;
    BOOL ok = CreateProcessA(prog, cmd, NULL, NULL, TRUE, 0u, NULL, NULL, &si, &pi);
    DWORD err = ok ? 0u : GetLastError();
    free(cmd);
    if (close_in)  CloseHandle(h_in);
    if (close_out) CloseHandle(h_out);
    if (close_err) CloseHandle(h_err);
    if (!ok) return pir_map_winerr(err);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1u;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return pir_win_decode_exit(code);
}

typedef struct PirWinProc {
    HANDLE  hProcess;
    HANDLE  hReadPipe;
    int     exited;
    int32_t exit_code;
} PirWinProc;

void *__pir_os_proc_spawn(const char *prog, const char *const *argv, int32_t flags) {
    if (!prog || prog[0] == '\0' || !argv) return NULL;
    int capture_out = (flags & PIR_PROC_CAPTURE_OUT) != 0;
    int capture_err = (flags & PIR_PROC_CAPTURE_ERR) != 0;
    int has_pipe = capture_out || capture_err;
    HANDLE h_read = INVALID_HANDLE_VALUE;
    HANDLE h_write = INVALID_HANDLE_VALUE;
    if (has_pipe) {
        SECURITY_ATTRIBUTES sa;
        memset(&sa, 0, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (!CreatePipe(&h_read, &h_write, &sa, 0u)) return NULL;
        (void)SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0u);
    }
    char *cmd = pir_win_build_cmdline(argv, prog);
    if (!cmd) {
        if (has_pipe) { CloseHandle(h_read); CloseHandle(h_write); }
        return NULL;
    }
    PirWinProc *proc = (PirWinProc *)malloc(sizeof(PirWinProc));
    if (!proc) {
        free(cmd);
        if (has_pipe) { CloseHandle(h_read); CloseHandle(h_write); }
        return NULL;
    }
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (has_pipe) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = capture_out ? h_write : GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError  = capture_err ? h_write : GetStdHandle(STD_ERROR_HANDLE);
    }
    const char *app = ((flags & PIR_PROC_SEARCH_PATH) != 0) ? NULL : prog;
    BOOL ok = CreateProcessA(app, cmd, NULL, NULL, has_pipe ? TRUE : FALSE,
                             0u, NULL, NULL, &si, &pi);
    free(cmd);
    if (has_pipe) CloseHandle(h_write);
    if (!ok) {
        if (has_pipe) CloseHandle(h_read);
        free(proc);
        return NULL;
    }
    CloseHandle(pi.hThread);
    proc->hProcess  = pi.hProcess;
    proc->hReadPipe = has_pipe ? h_read : INVALID_HANDLE_VALUE;
    proc->exited    = 0;
    proc->exit_code = 0;
    return (void *)proc;
}

int64_t __pir_os_proc_read(void *proc, void *buf, int64_t len) {
    if (!proc || len < 0 || (!buf && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    PirWinProc *p = (PirWinProc *)proc;
    if (p->hReadPipe == INVALID_HANDLE_VALUE || p->hReadPipe == NULL) return 0;
    DWORD chunk = (len > 0x7FFFFFFFLL) ? 0x7FFFFFFFu : (DWORD)len;
    DWORD got = 0u;
    if (!ReadFile(p->hReadPipe, buf, chunk, &got, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return 0;
        return (int64_t)pir_map_winerr(e);
    }
    return (int64_t)got;
}

int32_t __pir_os_proc_poll(void *proc, int32_t *out_exit_code) {
    if (!proc) return PIR_ERR_INVAL;
    PirWinProc *p = (PirWinProc *)proc;
    if (p->exited) {
        if (out_exit_code) *out_exit_code = p->exit_code;
        return 0;
    }
    DWORD wr = WaitForSingleObject(p->hProcess, 0u);
    if (wr == WAIT_TIMEOUT) return 1;
    if (wr != WAIT_OBJECT_0) return pir_map_winerr(GetLastError());
    DWORD code = 1u;
    GetExitCodeProcess(p->hProcess, &code);
    p->exited = 1;
    p->exit_code = pir_win_decode_exit(code);
    if (out_exit_code) *out_exit_code = p->exit_code;
    return 0;
}

int32_t __pir_os_proc_wait(void *proc) {
    if (!proc) return PIR_ERR_INVAL;
    PirWinProc *p = (PirWinProc *)proc;
    if (p->exited) return p->exit_code;
    DWORD wr = WaitForSingleObject(p->hProcess, INFINITE);
    if (wr != WAIT_OBJECT_0) return pir_map_winerr(GetLastError());
    DWORD code = 1u;
    GetExitCodeProcess(p->hProcess, &code);
    p->exited = 1;
    p->exit_code = pir_win_decode_exit(code);
    return p->exit_code;
}

void __pir_os_proc_free(void *proc) {
    if (!proc) return;
    PirWinProc *p = (PirWinProc *)proc;
    if (p->hReadPipe != INVALID_HANDLE_VALUE && p->hReadPipe != NULL) {
        CloseHandle(p->hReadPipe);
        p->hReadPipe = INVALID_HANDLE_VALUE;
    }
    if (p->hProcess != INVALID_HANDLE_VALUE && p->hProcess != NULL) {
        CloseHandle(p->hProcess);
        p->hProcess = INVALID_HANDLE_VALUE;
    }
    free(p);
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

int32_t __pir_os_setenv(const char *name, const char *value, int32_t overwrite) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL || !value) {
        return PIR_ERR_INVAL;
    }
    if (!overwrite) {
        SetLastError(0);
        DWORD n = GetEnvironmentVariableA(name, NULL, 0u);
        if (n > 0u || GetLastError() != ERROR_ENVVAR_NOT_FOUND) return PIR_OK;
    }
    return SetEnvironmentVariableA(name, value) ? PIR_OK : pir_map_winerr(GetLastError());
}

int32_t __pir_os_unsetenv(const char *name) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL) {
        return PIR_ERR_INVAL;
    }
    if (SetEnvironmentVariableA(name, NULL)) return PIR_OK;
    DWORD e = GetLastError();
    return (e == ERROR_ENVVAR_NOT_FOUND) ? PIR_OK : pir_map_winerr(e);
}

int64_t __pir_os_env_get_all(char *out_buf, int64_t out_cap) {
    LPCH env = GetEnvironmentStringsA();
    if (!env) return (int64_t)pir_map_winerr(GetLastError());
    int64_t total = 0;
    int64_t pos = 0;
    int64_t limit = (out_buf && out_cap > 0) ? (out_cap - 1) : 0;
    for (const char *p = env; *p != '\0'; ) {
        size_t elen = strlen(p) + 1u;
        if (out_buf && out_cap > 0 && pos + (int64_t)elen <= limit) {
            memcpy(out_buf + pos, p, elen);
            pos += (int64_t)elen;
        }
        total += (int64_t)elen;
        p += elen;
    }
    if (out_buf && out_cap > 0) {
        out_buf[pos] = '\0';
    }
    FreeEnvironmentStringsA(env);
    return total;
}

int64_t __pir_os_exe_path(char *out_buf, int64_t out_cap) {
    DWORD cap = MAX_PATH;
    for (;;) {
        char *tmp = (char *)malloc((size_t)cap);
        if (!tmp) return PIR_ERR_NOMEM;
        DWORD n = GetModuleFileNameA(NULL, tmp, cap);
        if (n == 0u) {
            DWORD e = GetLastError();
            free(tmp);
            return (int64_t)pir_map_winerr(e);
        }
        if (n < cap) {
            pir_win_copy_str_out(tmp, (size_t)n, out_buf, out_cap);
            free(tmp);
            return (int64_t)n;
        }
        free(tmp);
        if (cap > 0x100000u) return PIR_ERR_RANGE;
        cap *= 2u;
    }
}

typedef LONG (WINAPI *PirBCryptGenRandomFn)(void *hAlg, unsigned char *pbBuf, ULONG cbBuf, ULONG dwFlags);
typedef BOOLEAN (WINAPI *PirRtlGenRandomFn)(void *buf, ULONG len);

static INIT_ONCE g_pir_rng_once = INIT_ONCE_STATIC_INIT;
static PirBCryptGenRandomFn g_pir_bcrypt_rng = NULL;
static PirRtlGenRandomFn    g_pir_rtl_rng    = NULL;

static BOOL CALLBACK pir_win_init_rng(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    HMODULE h_bcrypt = LoadLibraryA("bcrypt.dll");
    if (h_bcrypt) {
        union { FARPROC fp; PirBCryptGenRandomFn fn; } u;
        u.fp = GetProcAddress(h_bcrypt, "BCryptGenRandom");
        g_pir_bcrypt_rng = u.fn;
    }
    if (!g_pir_bcrypt_rng) {
        HMODULE h_adv = LoadLibraryA("advapi32.dll");
        if (h_adv) {
            union { FARPROC fp; PirRtlGenRandomFn fn; } u;
            u.fp = GetProcAddress(h_adv, "SystemFunction036");
            g_pir_rtl_rng = u.fn;
        }
    }
    return TRUE;
}

int32_t __pir_os_random_bytes(void *buf, int64_t len) {
    if (len < 0 || (!buf && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return PIR_OK;
    InitOnceExecuteOnce(&g_pir_rng_once, pir_win_init_rng, NULL, NULL);
    uint8_t *p = (uint8_t *)buf;
    int64_t rem = len;
    while (rem > 0) {
        ULONG chunk = (rem > 0x7FFFFFFFLL) ? 0x7FFFFFFFu : (ULONG)rem;
        if (g_pir_bcrypt_rng) {
            /* BCRYPT_USE_SYSTEM_PREFERRED_RNG = 0x00000002 */
            if (g_pir_bcrypt_rng(NULL, p, chunk, 0x00000002u) != 0) {
                return PIR_ERR_GENERIC;
            }
        } else if (g_pir_rtl_rng) {
            if (!g_pir_rtl_rng(p, chunk)) return PIR_ERR_GENERIC;
        } else {
            return PIR_ERR_GENERIC;
        }
        p += chunk;
        rem -= (int64_t)chunk;
    }
    return PIR_OK;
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

/* Optional frontend-supplied early initialization hook (weak default no-op). */
#if defined(_MSC_VER)
void __pir_rt_early_init_default(void);
void __pir_rt_early_init_default(void) {}
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:___pir_rt_early_init=___pir_rt_early_init_default")
#else
#pragma comment(linker, "/alternatename:__pir_rt_early_init=__pir_rt_early_init_default")
#endif
extern void __pir_rt_early_init(void);
static void pir_os_win32_early_init(void) {
    __pir_rt_early_init();
}
#pragma section(".CRT$XCU", read)
extern void (*const pir_os_win32_early_init_ptr)(void);
__declspec(allocate(".CRT$XCU"))
void (*const pir_os_win32_early_init_ptr)(void) = pir_os_win32_early_init;
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) void __pir_rt_early_init(void);
__attribute__((weak)) void __pir_rt_early_init(void) {}

__attribute__((constructor))
static void pir_os_win32_early_init(void) {
    __pir_rt_early_init();
}
#endif

#endif /* _WIN32 || _WIN64 */
