/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Header-only OS-agnostic C99 buffered I/O helper built strictly on PIR PAL
 * (runtime/pir_os.h). Zero <stdio.h> or OS-specific header dependencies.
 */
#ifndef PIR_RT_BUFIO_H
#define PIR_RT_BUFIO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pir_os.h"

#ifndef PIR_BF_BUFSZ
#define PIR_BF_BUFSZ 4096u
#endif

#ifndef PIR_BF_PATH_MAX
#define PIR_BF_PATH_MAX 512u
#endif

typedef struct PirBufFile {
    int32_t fd;
    uint8_t rbuf[PIR_BF_BUFSZ];
    size_t  rpos;
    size_t  rlen;
    uint8_t wbuf[PIR_BF_BUFSZ];
    size_t  wlen;
    int32_t unget_char; /* -1 when empty, else 0..255 */
    int32_t eof;
    int32_t err;
    int32_t owned;      /* 1 if pir_bf_close should close fd */
    char    temp_path[PIR_BF_PATH_MAX]; /* non-empty => unlink on close */
} PirBufFile;

static inline void pir_bf_init_fd(PirBufFile *bf, int32_t fd, int32_t owned) {
    if (!bf) return;
    bf->fd = fd;
    bf->rpos = 0u;
    bf->rlen = 0u;
    bf->wlen = 0u;
    bf->unget_char = -1;
    bf->eof = 0;
    bf->err = 0;
    bf->owned = owned ? 1 : 0;
    bf->temp_path[0] = '\0';
}

static inline int32_t pir_bf_open(PirBufFile *bf, const char *path,
                                  int32_t flags, int32_t mode) {
    if (!bf) return PIR_ERR_INVAL;
    pir_bf_init_fd(bf, -1, 0);
    int32_t fd = __pir_os_fd_open(path, flags, mode);
    if (fd < 0) return fd;
    bf->fd = fd;
    bf->owned = 1;
    return PIR_OK;
}

static inline int32_t pir_bf_open_temp(PirBufFile *bf) {
    if (!bf) return PIR_ERR_INVAL;
    pir_bf_init_fd(bf, -1, 0);
    int32_t fd = __pir_os_temp_open(bf->temp_path, (int64_t)sizeof(bf->temp_path));
    if (fd < 0) {
        bf->temp_path[0] = '\0';
        return fd;
    }
    bf->fd = fd;
    bf->owned = 1;
    return PIR_OK;
}

static inline int32_t pir_bf_flush(PirBufFile *bf) {
    if (!bf || bf->fd < 0) return PIR_ERR_INVAL;
    size_t off = 0u;
    while (off < bf->wlen) {
        int64_t n = __pir_os_fd_write(bf->fd, bf->wbuf + off,
                                      (int64_t)(bf->wlen - off));
        if (n <= 0) {
            if (off > 0u) {
                memmove(bf->wbuf, bf->wbuf + off, bf->wlen - off);
                bf->wlen -= off;
            }
            bf->err = 1;
            return (n < 0) ? (int32_t)n : PIR_ERR_GENERIC;
        }
        off += (size_t)n;
    }
    bf->wlen = 0u;
    (void)__pir_os_fd_flush(bf->fd);
    return PIR_OK;
}

static inline void pir_bf_sync_read_for_write(PirBufFile *bf) {
    int64_t unread = (int64_t)(bf->rlen - bf->rpos) + (bf->unget_char >= 0 ? 1 : 0);
    if (unread > 0) {
        (void)__pir_os_fd_seek(bf->fd, -unread, PIR_SEEK_CUR);
        bf->rpos = 0u;
        bf->rlen = 0u;
        bf->unget_char = -1;
    }
}

static inline int32_t pir_bf_close(PirBufFile *bf) {
    if (!bf) return PIR_ERR_INVAL;
    int32_t rc = PIR_OK;
    if (bf->fd >= 0) {
        if (bf->wlen > 0u) {
            int32_t frc = pir_bf_flush(bf);
            if (frc < 0) rc = frc;
        }
        if (bf->owned) {
            int32_t crc = __pir_os_fd_close(bf->fd);
            if (rc == PIR_OK && crc < 0) rc = crc;
        }
        bf->fd = -1;
    }
    if (bf->temp_path[0] != '\0') {
        (void)__pir_os_path_unlink(bf->temp_path);
        bf->temp_path[0] = '\0';
    }
    bf->rpos = 0u;
    bf->rlen = 0u;
    bf->wlen = 0u;
    bf->unget_char = -1;
    bf->owned = 0;
    return rc;
}

static inline int32_t pir_bf_getc(PirBufFile *bf) {
    if (!bf || bf->fd < 0) return -1;
    if (bf->unget_char >= 0) {
        int32_t ch = bf->unget_char;
        bf->unget_char = -1;
        bf->eof = 0;
        return ch;
    }
    if (bf->wlen > 0u && pir_bf_flush(bf) < 0) return -1;
    if (bf->rpos >= bf->rlen) {
        int64_t n = __pir_os_fd_read(bf->fd, bf->rbuf, (int64_t)sizeof(bf->rbuf));
        if (n < 0) { bf->err = 1; return -1; }
        if (n == 0) { bf->eof = 1; return -1; }
        bf->rpos = 0u;
        bf->rlen = (size_t)n;
    }
    return (int32_t)bf->rbuf[bf->rpos++];
}

static inline int32_t pir_bf_ungetc(PirBufFile *bf, int32_t ch) {
    if (!bf || ch < 0) return -1;
    bf->unget_char = (int32_t)(uint8_t)ch;
    bf->eof = 0;
    return bf->unget_char;
}

static inline int32_t pir_bf_putc(PirBufFile *bf, int32_t ch) {
    if (!bf || bf->fd < 0) return -1;
    pir_bf_sync_read_for_write(bf);
    if (bf->wlen >= sizeof(bf->wbuf) && pir_bf_flush(bf) < 0) return -1;
    uint8_t b = (uint8_t)ch;
    bf->wbuf[bf->wlen++] = b;
    if (bf->wlen >= sizeof(bf->wbuf) || bf->fd == PIR_FD_STDERR ||
        (bf->fd == PIR_FD_STDOUT && b == (uint8_t)'\n')) {
        if (pir_bf_flush(bf) < 0) return -1;
    }
    return (int32_t)b;
}

static inline int64_t pir_bf_read(PirBufFile *bf, void *dst, int64_t len) {
    if (!bf || bf->fd < 0 || len < 0 || (!dst && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    if (bf->wlen > 0u) {
        int32_t frc = pir_bf_flush(bf);
        if (frc < 0) return (int64_t)frc;
    }
    uint8_t *out = (uint8_t *)dst;
    int64_t total = 0;
    if (bf->unget_char >= 0) {
        out[total++] = (uint8_t)bf->unget_char;
        bf->unget_char = -1;
        bf->eof = 0;
    }
    if (total < len && bf->rpos < bf->rlen) {
        size_t avail = bf->rlen - bf->rpos;
        size_t take = ((uint64_t)(len - total) < (uint64_t)avail)
                      ? (size_t)(len - total) : avail;
        memcpy(out + total, bf->rbuf + bf->rpos, take);
        bf->rpos += take;
        total += (int64_t)take;
    }
    while (total < len) {
        int64_t rem = len - total;
        if ((uint64_t)rem >= sizeof(bf->rbuf)) {
            int64_t n = __pir_os_fd_read(bf->fd, out + total, rem);
            if (n < 0) { bf->err = 1; return (total > 0) ? total : n; }
            if (n == 0) { bf->eof = 1; break; }
            total += n;
        } else {
            int64_t n = __pir_os_fd_read(bf->fd, bf->rbuf, (int64_t)sizeof(bf->rbuf));
            if (n < 0) { bf->err = 1; return (total > 0) ? total : n; }
            if (n == 0) { bf->eof = 1; break; }
            bf->rpos = 0u;
            bf->rlen = (size_t)n;
            size_t take = ((uint64_t)rem < (uint64_t)bf->rlen) ? (size_t)rem : bf->rlen;
            memcpy(out + total, bf->rbuf, take);
            bf->rpos = take;
            total += (int64_t)take;
        }
    }
    return total;
}

static inline int64_t pir_bf_write(PirBufFile *bf, const void *src, int64_t len) {
    if (!bf || bf->fd < 0 || len < 0 || (!src && len > 0)) return PIR_ERR_INVAL;
    if (len == 0) return 0;
    pir_bf_sync_read_for_write(bf);
    const uint8_t *p = (const uint8_t *)src;
    int64_t total = 0;
    if (bf->wlen > 0u && bf->wlen + (uint64_t)len >= sizeof(bf->wbuf)) {
        size_t space = sizeof(bf->wbuf) - bf->wlen;
        memcpy(bf->wbuf + bf->wlen, p, space);
        bf->wlen = sizeof(bf->wbuf);
        int32_t frc = pir_bf_flush(bf);
        if (frc < 0) return (int64_t)frc;
        total += (int64_t)space;
    }
    while (len - total >= (int64_t)sizeof(bf->wbuf)) {
        int64_t n = __pir_os_fd_write(bf->fd, p + total, len - total);
        if (n <= 0) {
            bf->err = 1;
            return (total > 0) ? total : ((n < 0) ? n : (int64_t)PIR_ERR_GENERIC);
        }
        total += n;
    }
    if (total < len) {
        size_t tail = (size_t)(len - total);
        memcpy(bf->wbuf + bf->wlen, p + total, tail);
        bf->wlen += tail;
        total += (int64_t)tail;
        if (bf->fd == PIR_FD_STDERR ||
            (bf->fd == PIR_FD_STDOUT && memchr(bf->wbuf, '\n', bf->wlen) != NULL)) {
            int32_t frc = pir_bf_flush(bf);
            if (frc < 0) return (int64_t)frc;
        }
    }
    return total;
}

static inline int64_t pir_bf_puts(PirBufFile *bf, const char *s) {
    if (!bf || !s) return PIR_ERR_INVAL;
    return pir_bf_write(bf, s, (int64_t)strlen(s));
}

static inline int64_t pir_bf_seek(PirBufFile *bf, int64_t offset, int32_t whence) {
    if (!bf || bf->fd < 0) return PIR_ERR_INVAL;
    if (bf->wlen > 0u) {
        int32_t frc = pir_bf_flush(bf);
        if (frc < 0) return (int64_t)frc;
    }
    if (whence == PIR_SEEK_CUR) {
        int64_t unread = (int64_t)(bf->rlen - bf->rpos) + (bf->unget_char >= 0 ? 1 : 0);
        offset -= unread;
    }
    bf->rpos = 0u;
    bf->rlen = 0u;
    bf->unget_char = -1;
    bf->eof = 0;
    return __pir_os_fd_seek(bf->fd, offset, whence);
}

static inline int64_t pir_bf_tell(PirBufFile *bf) {
    if (!bf || bf->fd < 0) return PIR_ERR_INVAL;
    if (bf->wlen > 0u) {
        int32_t frc = pir_bf_flush(bf);
        if (frc < 0) return (int64_t)frc;
    }
    int64_t pos = __pir_os_fd_seek(bf->fd, 0, PIR_SEEK_CUR);
    if (pos < 0) return pos;
    int64_t unread = (int64_t)(bf->rlen - bf->rpos) + (bf->unget_char >= 0 ? 1 : 0);
    return (pos >= unread) ? (pos - unread) : 0;
}

static inline int64_t pir_bf_size(PirBufFile *bf) {
    if (!bf || bf->fd < 0) return PIR_ERR_INVAL;
    if (bf->wlen > 0u) {
        int32_t frc = pir_bf_flush(bf);
        if (frc < 0) return (int64_t)frc;
    }
    return __pir_os_fd_size(bf->fd);
}

static inline int32_t pir_bf_truncate(PirBufFile *bf, int64_t size) {
    if (!bf || bf->fd < 0 || size < 0) return PIR_ERR_INVAL;
    if (bf->wlen > 0u) {
        int32_t frc = pir_bf_flush(bf);
        if (frc < 0) return frc;
    }
    pir_bf_sync_read_for_write(bf);
    return __pir_os_fd_truncate(bf->fd, size);
}

#endif /* PIR_RT_BUFIO_H */
