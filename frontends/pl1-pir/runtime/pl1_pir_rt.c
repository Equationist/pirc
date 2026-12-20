/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Strict C99 OS-agnostic runtime library for pl1-pir (Multics PL/I -> PIR v1.0.0).
 * Zero POSIX or OS-specific headers: all memory, process, and I/O operations
 * route through the PIR Platform Abstraction Layer (runtime/pir_os.h) and
 * PAL-backed buffered I/O (runtime/pir_rt_bufio.h).
 */

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>   /* snprintf only (zero FILE* I/O) */
#include <stdlib.h>  /* strtod/strtoll only */
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ========================================================================= */
/* Forward Prototypes (strict -Wmissing-prototypes)                          */
/* ========================================================================= */

void    __pl1_rt_init_args(int32_t argc, char **argv);
void    __pl1_rt_fini(void);
int32_t __pl1_host_argc(void);
int32_t __pl1_host_argv(int32_t idx, char *buf, int32_t cap);
void   *__pl1_host_read_file(const char *path, int32_t path_len, int32_t *out_len);
void    __pl1_host_add_incdir(const char *dir, int32_t len);
void   *__pl1_host_find_include(const char *name, int32_t name_len,
                                char *out_path, int32_t out_cap,
                                int32_t *out_path_len, int32_t *out_data_len);
int32_t __pl1_host_open_out(const char *path, int32_t path_len);
void    __pl1_host_write_out(const char *data, int32_t len);
void    __pl1_host_close_out(void);
void    __pl1_host_stderr(const char *data, int32_t len);
void    __pl1_host_stdout(const char *data, int32_t len);
void    __pl1_host_exit(int32_t code);
int64_t __pl1_clock(void);

void   *__pl1_alloc(int64_t bytes);
void    __pl1_free(void *p);
void   *__pl1_area_create(void);
void   *__pl1_area_alloc(void *area_handle, int64_t bytes);
void    __pl1_area_release(void *area_handle);
void    __pl1_area_empty(void *area_ptr, int64_t bytes);

int32_t  __pl1_bit_get(const uint8_t *p, int64_t bit_off);
void     __pl1_bit_set(uint8_t *p, int64_t bit_off, int32_t val);
void     __pl1_bit_copy(uint8_t *dst, int64_t dst_off, int64_t dst_len,
                        const uint8_t *src, int64_t src_off, int64_t src_len);
int64_t  __pl1_bit_and(uint8_t *dst, int64_t dst_off,
                       const uint8_t *a, int64_t a_off, int64_t a_len,
                       const uint8_t *b, int64_t b_off, int64_t b_len);
int64_t  __pl1_bit_or(uint8_t *dst, int64_t dst_off,
                      const uint8_t *a, int64_t a_off, int64_t a_len,
                      const uint8_t *b, int64_t b_off, int64_t b_len);
int64_t  __pl1_bit_xor(uint8_t *dst, int64_t dst_off,
                       const uint8_t *a, int64_t a_off, int64_t a_len,
                       const uint8_t *b, int64_t b_off, int64_t b_len);
void     __pl1_bit_not(uint8_t *dst, int64_t dst_off,
                       const uint8_t *a, int64_t a_off, int64_t a_len);
int64_t  __pl1_bit_bool(uint8_t *dst, int64_t dst_off,
                        const uint8_t *a, int64_t a_off, int64_t a_len,
                        const uint8_t *b, int64_t b_off, int64_t b_len,
                        const uint8_t *fn4, int64_t fn_off);
int32_t  __pl1_bit_cmp(const uint8_t *a, int64_t a_off, int64_t a_len,
                       const uint8_t *b, int64_t b_off, int64_t b_len);
int32_t  __pl1_bit_any(const uint8_t *p, int64_t bit_off, int64_t len);
uint64_t __pl1_bit_to_u64(const uint8_t *p, int64_t bit_off, int64_t len);
void     __pl1_u64_to_bit(uint8_t *dst, int64_t dst_off, int64_t dst_len, uint64_t val);
int32_t  __pl1_bit_index(const uint8_t *hay, int64_t h_off, int64_t h_len,
                         const uint8_t *ndl, int64_t n_off, int64_t n_len);
void     __pl1_bit_reverse(uint8_t *dst, int64_t dst_off,
                           const uint8_t *src, int64_t src_off, int64_t len);
void     __pl1_bit_concat(uint8_t *dst, int64_t dst_off,
                          const uint8_t *a, int64_t a_off, int64_t a_len,
                          const uint8_t *b, int64_t b_off, int64_t b_len);

void    __pl1_char_copy_pad(char *dst, int64_t dst_len, const char *src, int64_t src_len);
int32_t __pl1_char_cmp(const char *a, int64_t a_len, const char *b, int64_t b_len);
int32_t __pl1_char_index(const char *h, int64_t h_len, const char *n, int64_t n_len);
int32_t __pl1_char_verify(const char *s, int64_t s_len, const char *set, int64_t set_len);
int32_t __pl1_char_search(const char *s, int64_t s_len, const char *set, int64_t set_len);
int32_t __pl1_char_index_rev(const char *h, int64_t h_len, const char *n, int64_t n_len);
int32_t __pl1_char_verify_rev(const char *s, int64_t s_len, const char *set, int64_t set_len);
int32_t __pl1_char_search_rev(const char *s, int64_t s_len, const char *set, int64_t set_len);
int32_t __pl1_char_ltrim_off(const char *s, int64_t s_len, const char *set, int64_t set_len);
int32_t __pl1_char_rtrim_len(const char *s, int64_t s_len, const char *set, int64_t set_len);
void    __pl1_char_translate(char *dst, const char *s, int64_t s_len,
                             const char *r, int64_t r_len, const char *p, int64_t p_len);
void    __pl1_char_reverse(char *dst, const char *src, int64_t len);
int64_t __pl1_char_repeat(char *dst, int64_t dst_cap, const char *src, int64_t src_len, int64_t count);

int32_t __pl1_i64_to_char(int64_t v, char *buf, int32_t cap);
int32_t __pl1_i64_to_char_fixed(int64_t v, char *buf, int32_t width);
int64_t __pl1_char_to_i64(const char *s, int64_t len);
int32_t __pl1_f64_to_char(double v, char *buf, int32_t cap);
double  __pl1_char_to_f64(const char *s, int64_t len);
int64_t __pl1_mod_i64(int64_t a, int64_t b);
double  __pl1_mod_f64(double a, double b);
int64_t __pl1_pow_i64(int64_t base, int64_t exp);
double  __pl1_pow_f64(double base, double exp);

double  __pl1_sin(double x);
double  __pl1_cos(double x);
double  __pl1_tan(double x);
double  __pl1_sind(double x);
double  __pl1_cosd(double x);
double  __pl1_tand(double x);
double  __pl1_asin(double x);
double  __pl1_acos(double x);
double  __pl1_atan(double x);
double  __pl1_atan2(double y, double x);
double  __pl1_asind(double x);
double  __pl1_acosd(double x);
double  __pl1_atand(double x);
double  __pl1_atand2(double y, double x);
double  __pl1_sqrt(double x);
double  __pl1_exp(double x);
double  __pl1_log(double x);
double  __pl1_log2(double x);
double  __pl1_log10(double x);
double  __pl1_ceil(double x);
double  __pl1_floor(double x);
double  __pl1_round(double x);
double  __pl1_trunc(double x);

void    __pl1_put_str(const char *s, int64_t len);
void    __pl1_put_i64(int64_t v);
void    __pl1_put_f64(double v);
void    __pl1_put_bit(const uint8_t *p, int64_t bit_off, int64_t bit_len);
void    __pl1_put_skip(int32_t lines);
void    __pl1_put_list_sep(void);
void    __pl1_put_flush(void);
int64_t __pl1_get_i64(void);
double  __pl1_get_f64(void);
int64_t __pl1_get_str(char *buf, int64_t cap);

typedef struct Pl1NonLocalGoto {
    void   *target_frame;
    int32_t target_label;
    int32_t pad;
} Pl1NonLocalGoto;

void   *__pl1_make_goto_exn(void *target_frame, int32_t target_label);
int32_t __pl1_match_goto_exn(void *exn, void *my_frame);
void    __pl1_trap(int32_t code, const char *msg);
void    __pl1_char_to_numeric(void *out_val, int32_t *out_type, int64_t *out_sp,
                              const char *str, int32_t len);
void    __pl1_assign_conv(void *dst, int32_t dst_type2, int64_t dst_sp,
                          const void *src, int32_t src_type2, int64_t src_sp);

/* ========================================================================= */
/* Global Runtime State                                                      */
/* ========================================================================= */

static int32_t g_argc = 0;
static char **g_argv = NULL;

#define MAX_INCDIRS 64
static char *g_incdirs[MAX_INCDIRS];
static int32_t g_nincdirs = 0;

static PirBufFile g_stdout_buf;
static bool g_stdout_inited = false;
static int32_t g_stdout_col = 0;
static bool g_list_need_sep = false;

static PirBufFile g_out_buf;
static bool g_out_open = false;

static PirBufFile g_stdin_buf;
static bool g_stdin_inited = false;

static Pl1NonLocalGoto g_goto_exn;

static void ensure_stdout(void) {
    if (!g_stdout_inited) {
        pir_bf_init_fd(&g_stdout_buf, PIR_FD_STDOUT, 0);
        g_stdout_inited = true;
    }
}

static void ensure_stdin(void) {
    if (!g_stdin_inited) {
        pir_bf_init_fd(&g_stdin_buf, PIR_FD_STDIN, 0);
        g_stdin_inited = true;
    }
}

void __pl1_rt_init_args(int32_t argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
    ensure_stdout();
}

void __pl1_rt_fini(void) {
    if (g_stdout_inited) {
        pir_bf_flush(&g_stdout_buf);
    }
    if (g_out_open) {
        pir_bf_flush(&g_out_buf);
        if (g_out_buf.fd != PIR_FD_STDOUT) {
            __pir_os_fd_close(g_out_buf.fd);
        }
        g_out_open = false;
    }
}

int32_t __pl1_host_argc(void) {
    return g_argc;
}

int32_t __pl1_host_argv(int32_t idx, char *buf, int32_t cap) {
    if (idx < 0 || idx >= g_argc || !g_argv || !g_argv[idx]) {
        return 0;
    }
    const char *s = g_argv[idx];
    size_t len = strlen(s);
    if (cap > 0 && buf) {
        size_t n = len < (size_t)cap ? len : (size_t)cap;
        memcpy(buf, s, n);
        if (n < (size_t)cap) {
            memset(buf + n, ' ', (size_t)cap - n);
        }
        return (int32_t)n;
    }
    return (int32_t)len;
}

static char *dup_trimmed_cstr(const char *s, int32_t len) {
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\0' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        len--;
    }
    char *out = (char *)__pir_os_alloc((int64_t)len + 1);
    if (!out) return NULL;
    if (len > 0) memcpy(out, s, (size_t)len);
    out[len] = '\0';
    return out;
}

void *__pl1_host_read_file(const char *path, int32_t path_len, int32_t *out_len) {
    if (out_len) *out_len = 0;
    char *cpath = dup_trimmed_cstr(path, path_len);
    if (!cpath) return NULL;
    int32_t fd = __pir_os_fd_open(cpath, PIR_O_RDONLY, 0);
    __pir_os_free(cpath);
    if (fd < 0) return NULL;

    int64_t sz = __pir_os_fd_size(fd);
    if (sz < 0) sz = 0;
    size_t cap = (size_t)(sz > 0 ? sz + 16 : 4096);
    uint8_t *buf = (uint8_t *)__pir_os_alloc((int64_t)cap);
    if (!buf) {
        __pir_os_fd_close(fd);
        return NULL;
    }
    size_t total = 0;
    for (;;) {
        if (total + 4096 > cap) {
            cap = cap * 2;
            uint8_t *nb = (uint8_t *)__pir_os_realloc(buf, (int64_t)cap);
            if (!nb) {
                __pir_os_free(buf);
                __pir_os_fd_close(fd);
                return NULL;
            }
            buf = nb;
        }
        int64_t n = __pir_os_fd_read(fd, buf + total, (int64_t)(cap - total - 1));
        if (n <= 0) break;
        total += (size_t)n;
    }
    __pir_os_fd_close(fd);
    buf[total] = '\0';
    if (out_len) *out_len = (int32_t)total;
    return buf;
}

void __pl1_host_add_incdir(const char *dir, int32_t len) {
    if (g_nincdirs >= MAX_INCDIRS) return;
    char *cdir = dup_trimmed_cstr(dir, len);
    if (cdir) {
        g_incdirs[g_nincdirs++] = cdir;
    }
}

void *__pl1_host_find_include(const char *name, int32_t name_len,
                              char *out_path, int32_t out_cap,
                              int32_t *out_path_len, int32_t *out_data_len) {
    if (out_path_len) *out_path_len = 0;
    if (out_data_len) *out_data_len = 0;
    char *cname = dup_trimmed_cstr(name, name_len);
    if (!cname) return NULL;

    char cand[1024];
    for (int32_t pass = 0; pass < 2; pass++) {
        const char *suffix = (pass == 0) ? ".incl.pl1" : "";
        for (int32_t i = 0; i < g_nincdirs; i++) {
            int n = snprintf(cand, sizeof(cand), "%s/%s%s", g_incdirs[i], cname, suffix);
            if (n > 0 && (size_t)n < sizeof(cand)) {
                int32_t dlen = 0;
                void *data = __pl1_host_read_file(cand, (int32_t)n, &dlen);
                if (data) {
                    if (out_path && out_cap > 0) {
                        int32_t cp = n < out_cap ? n : out_cap;
                        memcpy(out_path, cand, (size_t)cp);
                        if (cp < out_cap) memset(out_path + cp, ' ', (size_t)(out_cap - cp));
                        if (out_path_len) *out_path_len = cp;
                    }
                    if (out_data_len) *out_data_len = dlen;
                    __pir_os_free(cname);
                    return data;
                }
            }
        }
        /* Also try current directory */
        int n = snprintf(cand, sizeof(cand), "%s%s", cname, suffix);
        if (n > 0 && (size_t)n < sizeof(cand)) {
            int32_t dlen = 0;
            void *data = __pl1_host_read_file(cand, (int32_t)n, &dlen);
            if (data) {
                if (out_path && out_cap > 0) {
                    int32_t cp = n < out_cap ? n : out_cap;
                    memcpy(out_path, cand, (size_t)cp);
                    if (cp < out_cap) memset(out_path + cp, ' ', (size_t)(out_cap - cp));
                    if (out_path_len) *out_path_len = cp;
                }
                if (out_data_len) *out_data_len = dlen;
                __pir_os_free(cname);
                return data;
            }
        }
    }
    __pir_os_free(cname);
    return NULL;
}

int32_t __pl1_host_open_out(const char *path, int32_t path_len) {
    if (g_out_open) __pl1_host_close_out();
    char *cpath = dup_trimmed_cstr(path, path_len);
    if (!cpath) return -1;
    int32_t fd;
    if (cpath[0] == '\0' || (cpath[0] == '-' && cpath[1] == '\0')) {
        fd = PIR_FD_STDOUT;
    } else {
        fd = __pir_os_fd_open(cpath, PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0644);
    }
    __pir_os_free(cpath);
    if (fd < 0) return -1;
    pir_bf_init_fd(&g_out_buf, fd, 1);
    g_out_open = true;
    return 0;
}

void __pl1_host_write_out(const char *data, int32_t len) {
    if (!g_out_open) {
        pir_bf_init_fd(&g_out_buf, PIR_FD_STDOUT, 0);
        g_out_open = true;
    }
    if (len > 0 && data) {
        pir_bf_write(&g_out_buf, data, (int64_t)len);
    }
}

void __pl1_host_close_out(void) {
    if (g_out_open) {
        pir_bf_flush(&g_out_buf);
        if (g_out_buf.fd != PIR_FD_STDOUT) {
            __pir_os_fd_close(g_out_buf.fd);
        }
        g_out_open = false;
    }
}

void __pl1_host_stderr(const char *data, int32_t len) {
    if (len > 0 && data) {
        __pir_os_fd_write(PIR_FD_STDERR, data, (int64_t)len);
    }
}

void __pl1_host_stdout(const char *data, int32_t len) {
    ensure_stdout();
    if (len > 0 && data) {
        pir_bf_write(&g_stdout_buf, data, (int64_t)len);
    }
}

void __pl1_host_exit(int32_t code) {
    __pl1_rt_fini();
    __pir_os_exit(code);
}

int64_t __pl1_clock(void) {
    return __pir_os_clock_wall_ns() / 1000;
}

/* ========================================================================= */
/* Memory & PL/I Area Allocator                                              */
/* ========================================================================= */

void *__pl1_alloc(int64_t bytes) {
    if (bytes <= 0) bytes = 16;
    return __pir_os_calloc(1, bytes);
}

void __pl1_free(void *p) {
    if (p) __pir_os_free(p);
}

typedef struct Pl1AreaChunk {
    struct Pl1AreaChunk *next;
    size_t used;
    size_t cap;
    uint64_t align_pad;
    uint8_t data[1];
} Pl1AreaChunk;

typedef struct Pl1Area {
    Pl1AreaChunk *head;
} Pl1Area;

void *__pl1_area_create(void) {
    Pl1Area *a = (Pl1Area *)__pir_os_calloc(1, (int64_t)sizeof(Pl1Area));
    return a;
}

void *__pl1_area_alloc(void *area_handle, int64_t bytes) {
    if (bytes <= 0) bytes = 16;
    size_t sz = ((size_t)bytes + 15u) & ~(size_t)15u;
    if (!area_handle) {
        return __pir_os_calloc(1, (int64_t)sz);
    }
    Pl1Area *a = (Pl1Area *)area_handle;
    Pl1AreaChunk *c = a->head;
    if (!c || c->used + sz > c->cap) {
        size_t chunk_cap = sz > 262144u ? sz : 262144u;
        Pl1AreaChunk *nc = (Pl1AreaChunk *)__pir_os_calloc(
            1, (int64_t)(sizeof(Pl1AreaChunk) + chunk_cap));
        if (!nc) {
            __pl1_trap(1, "pl1: out of memory in area allocation");
        }
        nc->cap = chunk_cap;
        nc->used = 0;
        nc->next = a->head;
        a->head = nc;
        c = nc;
    }
    void *res = c->data + c->used;
    c->used += sz;
    return res;
}

void __pl1_area_release(void *area_handle) {
    if (!area_handle) return;
    Pl1Area *a = (Pl1Area *)area_handle;
    Pl1AreaChunk *c = a->head;
    while (c) {
        Pl1AreaChunk *nx = c->next;
        __pir_os_free(c);
        c = nx;
    }
    __pir_os_free(a);
}

void __pl1_area_empty(void *area_ptr, int64_t bytes) {
    if (area_ptr && bytes > 0) {
        memset(area_ptr, 0, (size_t)bytes);
    }
}

/* ========================================================================= */
/* PL/I Bit-String Operations (MSB-First Dense Bit Packing)                  */
/* ========================================================================= */

int32_t __pl1_bit_get(const uint8_t *p, int64_t bit_off) {
    int64_t byte_idx = bit_off >> 3;
    int32_t shift = 7 - (int32_t)(bit_off & 7);
    return (int32_t)((p[byte_idx] >> shift) & 1u);
}

void __pl1_bit_set(uint8_t *p, int64_t bit_off, int32_t val) {
    int64_t byte_idx = bit_off >> 3;
    uint8_t mask = (uint8_t)(1u << (7 - (int32_t)(bit_off & 7)));
    if (val) {
        p[byte_idx] = (uint8_t)(p[byte_idx] | mask);
    } else {
        p[byte_idx] = (uint8_t)(p[byte_idx] & (uint8_t)(~mask));
    }
}

void __pl1_bit_copy(uint8_t *dst, int64_t dst_off, int64_t dst_len,
                    const uint8_t *src, int64_t src_off, int64_t src_len) {
    if (dst_len <= 0) return;
    int64_t n = dst_len < src_len ? dst_len : src_len;
    if (n < 0) n = 0;
    /* Fast path when byte-aligned and copying whole bytes */
    if ((dst_off & 7) == 0 && (src_off & 7) == 0 && n >= 8) {
        int64_t nb = n >> 3;
        memmove(dst + (dst_off >> 3), src + (src_off >> 3), (size_t)nb);
        int64_t done = nb << 3;
        for (int64_t i = done; i < n; i++) {
            __pl1_bit_set(dst, dst_off + i, __pl1_bit_get(src, src_off + i));
        }
    } else {
        /* Handle potential overlap if dst == src */
        if (dst == src && dst_off > src_off && dst_off < src_off + n) {
            for (int64_t i = n - 1; i >= 0; i--) {
                __pl1_bit_set(dst, dst_off + i, __pl1_bit_get(src, src_off + i));
            }
        } else {
            for (int64_t i = 0; i < n; i++) {
                __pl1_bit_set(dst, dst_off + i, __pl1_bit_get(src, src_off + i));
            }
        }
    }
    for (int64_t i = n; i < dst_len; i++) {
        __pl1_bit_set(dst, dst_off + i, 0);
    }
}

int64_t __pl1_bit_and(uint8_t *dst, int64_t dst_off,
                      const uint8_t *a, int64_t a_off, int64_t a_len,
                      const uint8_t *b, int64_t b_off, int64_t b_len) {
    int64_t len = a_len > b_len ? a_len : b_len;
    for (int64_t i = 0; i < len; i++) {
        int32_t ba = (i < a_len) ? __pl1_bit_get(a, a_off + i) : 0;
        int32_t bb = (i < b_len) ? __pl1_bit_get(b, b_off + i) : 0;
        __pl1_bit_set(dst, dst_off + i, ba & bb);
    }
    return len;
}

int64_t __pl1_bit_or(uint8_t *dst, int64_t dst_off,
                     const uint8_t *a, int64_t a_off, int64_t a_len,
                     const uint8_t *b, int64_t b_off, int64_t b_len) {
    int64_t len = a_len > b_len ? a_len : b_len;
    for (int64_t i = 0; i < len; i++) {
        int32_t ba = (i < a_len) ? __pl1_bit_get(a, a_off + i) : 0;
        int32_t bb = (i < b_len) ? __pl1_bit_get(b, b_off + i) : 0;
        __pl1_bit_set(dst, dst_off + i, ba | bb);
    }
    return len;
}

int64_t __pl1_bit_xor(uint8_t *dst, int64_t dst_off,
                      const uint8_t *a, int64_t a_off, int64_t a_len,
                      const uint8_t *b, int64_t b_off, int64_t b_len) {
    int64_t len = a_len > b_len ? a_len : b_len;
    for (int64_t i = 0; i < len; i++) {
        int32_t ba = (i < a_len) ? __pl1_bit_get(a, a_off + i) : 0;
        int32_t bb = (i < b_len) ? __pl1_bit_get(b, b_off + i) : 0;
        __pl1_bit_set(dst, dst_off + i, ba ^ bb);
    }
    return len;
}

void __pl1_bit_not(uint8_t *dst, int64_t dst_off,
                   const uint8_t *a, int64_t a_off, int64_t a_len) {
    for (int64_t i = 0; i < a_len; i++) {
        __pl1_bit_set(dst, dst_off + i, __pl1_bit_get(a, a_off + i) ^ 1);
    }
}

int64_t __pl1_bit_bool(uint8_t *dst, int64_t dst_off,
                       const uint8_t *a, int64_t a_off, int64_t a_len,
                       const uint8_t *b, int64_t b_off, int64_t b_len,
                       const uint8_t *fn4, int64_t fn_off) {
    int32_t tbl[4];
    for (int32_t k = 0; k < 4; k++) {
        tbl[k] = __pl1_bit_get(fn4, fn_off + k);
    }
    int64_t len = a_len > b_len ? a_len : b_len;
    for (int64_t i = 0; i < len; i++) {
        int32_t ba = (i < a_len) ? __pl1_bit_get(a, a_off + i) : 0;
        int32_t bb = (i < b_len) ? __pl1_bit_get(b, b_off + i) : 0;
        __pl1_bit_set(dst, dst_off + i, tbl[(ba << 1) | bb]);
    }
    return len;
}

int32_t __pl1_bit_cmp(const uint8_t *a, int64_t a_off, int64_t a_len,
                      const uint8_t *b, int64_t b_off, int64_t b_len) {
    int64_t len = a_len > b_len ? a_len : b_len;
    for (int64_t i = 0; i < len; i++) {
        int32_t ba = (i < a_len) ? __pl1_bit_get(a, a_off + i) : 0;
        int32_t bb = (i < b_len) ? __pl1_bit_get(b, b_off + i) : 0;
        if (ba != bb) return ba < bb ? -1 : 1;
    }
    return 0;
}

int32_t __pl1_bit_any(const uint8_t *p, int64_t bit_off, int64_t len) {
    for (int64_t i = 0; i < len; i++) {
        if (__pl1_bit_get(p, bit_off + i)) return 1;
    }
    return 0;
}

uint64_t __pl1_bit_to_u64(const uint8_t *p, int64_t bit_off, int64_t len) {
    uint64_t v = 0;
    if (len > 64) {
        bit_off += (len - 64);
        len = 64;
    }
    for (int64_t i = 0; i < len; i++) {
        v = (v << 1) | (uint64_t)__pl1_bit_get(p, bit_off + i);
    }
    return v;
}

void __pl1_u64_to_bit(uint8_t *dst, int64_t dst_off, int64_t dst_len, uint64_t val) {
    for (int64_t i = 0; i < dst_len; i++) {
        int64_t shift = (dst_len - 1) - i;
        int32_t bit = (shift >= 0 && shift < 64) ? (int32_t)((val >> shift) & 1u) : 0;
        __pl1_bit_set(dst, dst_off + i, bit);
    }
}

int32_t __pl1_bit_index(const uint8_t *hay, int64_t h_off, int64_t h_len,
                        const uint8_t *ndl, int64_t n_off, int64_t n_len) {
    if (n_len <= 0 || n_len > h_len) return 0;
    for (int64_t i = 0; i <= h_len - n_len; i++) {
        bool ok = true;
        for (int64_t j = 0; j < n_len; j++) {
            if (__pl1_bit_get(hay, h_off + i + j) != __pl1_bit_get(ndl, n_off + j)) {
                ok = false;
                break;
            }
        }
        if (ok) return (int32_t)(i + 1);
    }
    return 0;
}

void __pl1_bit_reverse(uint8_t *dst, int64_t dst_off,
                       const uint8_t *src, int64_t src_off, int64_t len) {
    for (int64_t i = 0; i < len; i++) {
        __pl1_bit_set(dst, dst_off + i, __pl1_bit_get(src, src_off + (len - 1 - i)));
    }
}

void __pl1_bit_concat(uint8_t *dst, int64_t dst_off,
                      const uint8_t *a, int64_t a_off, int64_t a_len,
                      const uint8_t *b, int64_t b_off, int64_t b_len) {
    if (a_len > 0) __pl1_bit_copy(dst, dst_off, a_len, a, a_off, a_len);
    if (b_len > 0) __pl1_bit_copy(dst, dst_off + a_len, b_len, b, b_off, b_len);
}

/* ========================================================================= */
/* PL/I Character-String Operations                                          */
/* ========================================================================= */

void __pl1_char_copy_pad(char *dst, int64_t dst_len, const char *src, int64_t src_len) {
    if (dst_len <= 0) return;
    int64_t n = dst_len < src_len ? dst_len : src_len;
    if (n < 0) n = 0;
    if (n > 0) memmove(dst, src, (size_t)n);
    if (n < dst_len) memset(dst + n, ' ', (size_t)(dst_len - n));
}

int32_t __pl1_char_cmp(const char *a, int64_t a_len, const char *b, int64_t b_len) {
    int64_t len = a_len > b_len ? a_len : b_len;
    for (int64_t i = 0; i < len; i++) {
        uint8_t ca = (i < a_len) ? (uint8_t)a[i] : (uint8_t)' ';
        uint8_t cb = (i < b_len) ? (uint8_t)b[i] : (uint8_t)' ';
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return 0;
}

int32_t __pl1_char_index(const char *h, int64_t h_len, const char *n, int64_t n_len) {
    if (n_len <= 0 || n_len > h_len) return 0;
    for (int64_t i = 0; i <= h_len - n_len; i++) {
        if (memcmp(h + i, n, (size_t)n_len) == 0) {
            return (int32_t)(i + 1);
        }
    }
    return 0;
}

int32_t __pl1_char_verify(const char *s, int64_t s_len, const char *set, int64_t set_len) {
    for (int64_t i = 0; i < s_len; i++) {
        bool found = false;
        for (int64_t j = 0; j < set_len; j++) {
            if (s[i] == set[j]) {
                found = true;
                break;
            }
        }
        if (!found) return (int32_t)(i + 1);
    }
    return 0;
}

int32_t __pl1_char_search(const char *s, int64_t s_len, const char *set, int64_t set_len) {
    for (int64_t i = 0; i < s_len; i++) {
        for (int64_t j = 0; j < set_len; j++) {
            if (s[i] == set[j]) return (int32_t)(i + 1);
        }
    }
    return 0;
}

int32_t __pl1_char_index_rev(const char *h, int64_t h_len, const char *n, int64_t n_len) {
    if (n_len <= 0 || n_len > h_len) return 0;
    for (int64_t i = h_len - n_len; i >= 0; i--) {
        if (memcmp(h + i, n, (size_t)n_len) == 0) {
            return (int32_t)(h_len - (i + n_len) + 1);
        }
    }
    return 0;
}

int32_t __pl1_char_verify_rev(const char *s, int64_t s_len, const char *set, int64_t set_len) {
    for (int64_t i = s_len - 1; i >= 0; i--) {
        bool found = false;
        for (int64_t j = 0; j < set_len; j++) {
            if (s[i] == set[j]) {
                found = true;
                break;
            }
        }
        if (!found) return (int32_t)(s_len - i);
    }
    return 0;
}

int32_t __pl1_char_search_rev(const char *s, int64_t s_len, const char *set, int64_t set_len) {
    for (int64_t i = s_len - 1; i >= 0; i--) {
        for (int64_t j = 0; j < set_len; j++) {
            if (s[i] == set[j]) return (int32_t)(s_len - i);
        }
    }
    return 0;
}

int32_t __pl1_char_ltrim_off(const char *s, int64_t s_len, const char *set, int64_t set_len) {
    int64_t i = 0;
    while (i < s_len) {
        bool in_set = false;
        for (int64_t j = 0; j < set_len; j++) {
            if (s[i] == set[j]) {
                in_set = true;
                break;
            }
        }
        if (!in_set) break;
        i++;
    }
    return (int32_t)i;
}

int32_t __pl1_char_rtrim_len(const char *s, int64_t s_len, const char *set, int64_t set_len) {
    int64_t n = s_len;
    while (n > 0) {
        bool in_set = false;
        for (int64_t j = 0; j < set_len; j++) {
            if (s[n - 1] == set[j]) {
                in_set = true;
                break;
            }
        }
        if (!in_set) break;
        n--;
    }
    return (int32_t)n;
}

void __pl1_char_translate(char *dst, const char *s, int64_t s_len,
                          const char *r, int64_t r_len, const char *p, int64_t p_len) {
    for (int64_t i = 0; i < s_len; i++) {
        char ch = s[i];
        if (!p) {
            /* 2-argument translate(s, r): index by character code */
            int64_t idx = (int64_t)(uint8_t)ch;
            dst[i] = (idx < r_len) ? r[idx] : ' ';
        } else {
            char out = ch;
            for (int64_t j = 0; j < p_len; j++) {
                if (p[j] == ch) {
                    out = (j < r_len) ? r[j] : ' ';
                    break;
                }
            }
            dst[i] = out;
        }
    }
}

void __pl1_char_reverse(char *dst, const char *src, int64_t len) {
    for (int64_t i = 0; i < len; i++) {
        dst[i] = src[len - 1 - i];
    }
}

int64_t __pl1_char_repeat(char *dst, int64_t dst_cap, const char *src, int64_t src_len, int64_t count) {
    if (count <= 0 || src_len <= 0) return 0;
    int64_t pos = 0;
    for (int64_t k = 0; k < count && pos < dst_cap; k++) {
        int64_t n = src_len;
        if (pos + n > dst_cap) n = dst_cap - pos;
        memcpy(dst + pos, src, (size_t)n);
        pos += n;
    }
    return pos;
}

/* ========================================================================= */
/* Numeric Conversions & Math                                                */
/* ========================================================================= */

int32_t __pl1_i64_to_char(int64_t v, char *buf, int32_t cap) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%" PRId64, v);
    if (n < 0) n = 0;
    int32_t cp = n < cap ? (int32_t)n : cap;
    if (cp > 0 && buf) memcpy(buf, tmp, (size_t)cp);
    return cp;
}

int32_t __pl1_i64_to_char_fixed(int64_t v, char *buf, int32_t width) {
    if (width <= 0 || !buf) return 0;
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%" PRId64, v);
    if (n < 0) n = 0;
    if (n >= width) {
        memcpy(buf, tmp + (n - width), (size_t)width);
    } else {
        int32_t pad = width - (int32_t)n;
        memset(buf, ' ', (size_t)pad);
        memcpy(buf + pad, tmp, (size_t)n);
    }
    return width;
}

static void parse_pl1_numeric_str(const char *str, int32_t len,
                                  int64_t *out_iv, double *out_fv, bool *out_is_float);

int64_t __pl1_char_to_i64(const char *s, int64_t len) {
    int64_t iv = 0;
    double fv = 0.0;
    bool is_fl = false;
    parse_pl1_numeric_str(s, (int32_t)(len > 127 ? 127 : (len < 0 ? 0 : len)), &iv, &fv, &is_fl);
    return iv;
}

int32_t __pl1_f64_to_char(double v, char *buf, int32_t cap) {
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.15g", v);
    if (n < 0) n = 0;
    int32_t cp = n < cap ? (int32_t)n : cap;
    if (cp > 0 && buf) memcpy(buf, tmp, (size_t)cp);
    return cp;
}

double __pl1_char_to_f64(const char *s, int64_t len) {
    int64_t iv = 0;
    double fv = 0.0;
    bool is_fl = false;
    parse_pl1_numeric_str(s, (int32_t)(len > 127 ? 127 : (len < 0 ? 0 : len)), &iv, &fv, &is_fl);
    return fv;
}

int64_t __pl1_mod_i64(int64_t a, int64_t b) {
    if (b == 0) __pl1_trap(2, "pl1: mod by zero");
    int64_t ab = b < 0 ? -b : b;
    int64_t r = a % ab;
    if (r < 0) r += ab;
    return r;
}

double __pl1_mod_f64(double a, double b) {
    if (b == 0.0) __pl1_trap(2, "pl1: fmod by zero");
    double ab = fabs(b);
    double r = fmod(a, ab);
    if (r < 0.0) r += ab;
    return r;
}

int64_t __pl1_pow_i64(int64_t base, int64_t exp) {
    if (exp < 0) return 0;
    int64_t res = 1;
    int64_t b = base;
    int64_t e = exp;
    while (e > 0) {
        if (e & 1) res *= b;
        b *= b;
        e >>= 1;
    }
    return res;
}

double __pl1_pow_f64(double base, double exp) {
    return pow(base, exp);
}

double __pl1_sin(double x) { return sin(x); }
double __pl1_cos(double x) { return cos(x); }
double __pl1_tan(double x) { return tan(x); }
double __pl1_sind(double x) { return sin(x * (M_PI / 180.0)); }
double __pl1_cosd(double x) { return cos(x * (M_PI / 180.0)); }
double __pl1_tand(double x) { return tan(x * (M_PI / 180.0)); }
double __pl1_asin(double x) { return asin(x); }
double __pl1_acos(double x) { return acos(x); }
double __pl1_atan(double x) { return atan(x); }
double __pl1_atan2(double y, double x) { return atan2(y, x); }
double __pl1_asind(double x) { return asin(x) * (180.0 / M_PI); }
double __pl1_acosd(double x) { return acos(x) * (180.0 / M_PI); }
double __pl1_atand(double x) { return atan(x) * (180.0 / M_PI); }
double __pl1_atand2(double y, double x) { return atan2(y, x) * (180.0 / M_PI); }
double __pl1_sqrt(double x) { return sqrt(x); }
double __pl1_exp(double x) { return exp(x); }
double __pl1_log(double x) { return log(x); }
double __pl1_log2(double x) { return log(x) / log(2.0); }
double __pl1_log10(double x) { return log10(x); }
double __pl1_ceil(double x) { return ceil(x); }
double __pl1_floor(double x) { return floor(x); }
double __pl1_round(double x) { return (x >= 0.0) ? floor(x + 0.5) : ceil(x - 0.5); }
double __pl1_trunc(double x) { return trunc(x); }

/* ========================================================================= */
/* PL/I Stream I/O                                                           */
/* ========================================================================= */

void __pl1_put_list_sep(void) {
    ensure_stdout();
    if (g_list_need_sep) {
        pir_bf_putc(&g_stdout_buf, ' ');
        g_stdout_col++;
    }
    g_list_need_sep = true;
}

void __pl1_put_str(const char *s, int64_t len) {
    ensure_stdout();
    if (len > 0 && s) {
        pir_bf_write(&g_stdout_buf, s, len);
        g_stdout_col += (int32_t)len;
    }
}

void __pl1_put_i64(int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%" PRId64, v);
    if (n > 0) __pl1_put_str(tmp, (int64_t)n);
}

void __pl1_put_f64(double v) {
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.6g", v);
    if (n > 0) __pl1_put_str(tmp, (int64_t)n);
}

void __pl1_put_bit(const uint8_t *p, int64_t bit_off, int64_t bit_len) {
    ensure_stdout();
    pir_bf_putc(&g_stdout_buf, '"');
    for (int64_t i = 0; i < bit_len; i++) {
        pir_bf_putc(&g_stdout_buf, __pl1_bit_get(p, bit_off + i) ? '1' : '0');
    }
    pir_bf_write(&g_stdout_buf, "\"b", 2);
    g_stdout_col += (int32_t)bit_len + 3;
}

void __pl1_put_skip(int32_t lines) {
    ensure_stdout();
    if (lines <= 0) {
        pir_bf_putc(&g_stdout_buf, '\r');
    } else {
        for (int32_t i = 0; i < lines; i++) {
            pir_bf_putc(&g_stdout_buf, '\n');
        }
    }
    g_stdout_col = 0;
    g_list_need_sep = false;
}

void __pl1_put_flush(void) {
    if (g_stdout_inited) {
        pir_bf_flush(&g_stdout_buf);
    }
}

static int64_t read_token_stdin(char *buf, int64_t cap) {
    ensure_stdin();
    int32_t c;
    for (;;) {
        c = pir_bf_getc(&g_stdin_buf);
        if (c < 0) return 0;
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != ',') break;
    }
    int64_t n = 0;
    if (c == '\'' || c == '"') {
        int32_t q = c;
        for (;;) {
            c = pir_bf_getc(&g_stdin_buf);
            if (c < 0) break;
            if (c == q) {
                int32_t c2 = pir_bf_getc(&g_stdin_buf);
                if (c2 == q) {
                    if (n < cap) buf[n++] = (char)q;
                    continue;
                }
                if (c2 >= 0) pir_bf_ungetc(&g_stdin_buf, c2);
                break;
            }
            if (n < cap) buf[n++] = (char)c;
        }
        return n;
    }
    for (;;) {
        if (n < cap) buf[n++] = (char)c;
        c = pir_bf_getc(&g_stdin_buf);
        if (c < 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',') break;
    }
    return n;
}

int64_t __pl1_get_i64(void) {
    char tmp[128];
    int64_t n = read_token_stdin(tmp, 127);
    tmp[n] = '\0';
    return (int64_t)strtoll(tmp, NULL, 10);
}

double __pl1_get_f64(void) {
    char tmp[128];
    int64_t n = read_token_stdin(tmp, 127);
    tmp[n] = '\0';
    return strtod(tmp, NULL);
}

int64_t __pl1_get_str(char *buf, int64_t cap) {
    return read_token_stdin(buf, cap);
}

/* ========================================================================= */
/* Non-local GOTO & Trap Support                                             */
/* ========================================================================= */

void *__pl1_make_goto_exn(void *target_frame, int32_t target_label) {
    g_goto_exn.target_frame = target_frame;
    g_goto_exn.target_label = target_label;
    return &g_goto_exn;
}

int32_t __pl1_match_goto_exn(void *exn, void *my_frame) {
    if (!exn) return -1;
    Pl1NonLocalGoto *g = (Pl1NonLocalGoto *)exn;
    if (g->target_frame == my_frame) {
        return g->target_label;
    }
    return -1;
}

void __pl1_trap(int32_t code, const char *msg) {
    __pl1_rt_fini();
    if (msg) {
        __pir_os_fd_write(PIR_FD_STDERR, msg, (int64_t)strlen(msg));
        __pir_os_fd_write(PIR_FD_STDERR, "\n", 1);
    }
    __pir_os_exit(code ? code : 1);
}

/* ========================================================================= */
/* Multics Constant-Folding Helpers (char_to_numeric_ & assign_)             */
/* ========================================================================= */

static void pack_scale_prec(int64_t *sp, int32_t scale, int32_t prec) {
    int32_t pair[2];
    pair[0] = prec;
    pair[1] = scale;
    memcpy(sp, pair, sizeof(pair));
}

static void unpack_scale_prec(int64_t sp, int32_t *scale, int32_t *prec) {
    int32_t pair[2];
    memcpy(pair, &sp, sizeof(pair));
    *prec = pair[0];
    *scale = pair[1];
}

static void parse_pl1_numeric_str(const char *str, int32_t len,
                                  int64_t *out_iv, double *out_fv, bool *out_is_float) {
    char tmp[128];
    int32_t n = len < 127 ? len : 127;
    if (n < 0) n = 0;
    memcpy(tmp, str, (size_t)n);
    tmp[n] = '\0';

    char *s = tmp;
    while (*s == ' ' || *s == '\t') s++;
    size_t sl = strlen(s);
    while (sl > 0 && (s[sl - 1] == ' ' || s[sl - 1] == '\t')) s[--sl] = '\0';

    bool neg = false;
    if (sl > 0 && (s[0] == '+' || s[0] == '-')) {
        neg = (s[0] == '-');
        s++;
        sl--;
    }

    bool is_bin = false;
    if (sl > 1 && (s[sl - 1] == 'b' || s[sl - 1] == 'B')) {
        is_bin = true;
        s[--sl] = '\0';
    }
    /* Strip optional imaginary 'i'/'I' */
    if (sl > 1 && (s[sl - 1] == 'i' || s[sl - 1] == 'I')) {
        s[--sl] = '\0';
    }

    char *exp_pos = NULL;
    char exp_ch = '\0';
    bool has_dot = false;
    for (size_t i = 0; i < sl; i++) {
        if (s[i] == '.') has_dot = true;
        else if (s[i] == 'e' || s[i] == 'E' || s[i] == 'f' || s[i] == 'F') {
            exp_pos = &s[i];
            exp_ch = s[i];
            break;
        }
    }

    int32_t exp_val = 0;
    if (exp_pos) {
        *exp_pos = '\0';
        exp_val = (int32_t)strtol(exp_pos + 1, NULL, 10);
    }

    if (is_bin) {
        if (!has_dot && (exp_ch == '\0' || exp_ch == 'f' || exp_ch == 'F') && exp_val >= 0 && exp_val < 62) {
            int64_t mant = (int64_t)strtoll(s, NULL, 2);
            int64_t iv = mant << exp_val;
            if (neg) iv = -iv;
            *out_iv = iv;
            *out_fv = (double)iv;
            *out_is_float = false;
            return;
        }
        /* Fractional or floating binary constant */
        double mv = 0.0;
        double frac = 0.5;
        bool in_frac = false;
        for (const char *p = s; *p; p++) {
            if (*p == '.') { in_frac = true; continue; }
            int d = (*p == '1') ? 1 : 0;
            if (!in_frac) mv = mv * 2.0 + (double)d;
            else { mv += (double)d * frac; frac *= 0.5; }
        }
        double dv = ldexp(mv, exp_val);
        if (neg) dv = -dv;
        *out_fv = dv;
        *out_iv = (int64_t)dv;
        *out_is_float = true;
        return;
    }

    /* Decimal constant */
    if (!has_dot && (exp_ch == '\0' || exp_ch == 'f' || exp_ch == 'F') && exp_val >= 0 && exp_val <= 18) {
        int64_t mant = (int64_t)strtoll(s, NULL, 10);
        int64_t iv = mant;
        for (int32_t k = 0; k < exp_val; k++) iv *= 10;
        if (neg) iv = -iv;
        *out_iv = iv;
        *out_fv = (double)iv;
        *out_is_float = false;
        return;
    }

    double dv = strtod(s, NULL);
    if (exp_pos) dv *= pow(10.0, (double)exp_val);
    if (neg) dv = -dv;
    *out_fv = dv;
    *out_iv = (int64_t)dv;
    *out_is_float = true;
}

void __pl1_char_to_numeric(void *out_val, int32_t *out_type, int64_t *out_sp,
                           const char *str, int32_t len) {
    int64_t iv = 0;
    double dv = 0.0;
    bool is_float = false;
    parse_pl1_numeric_str(str, len, &iv, &dv, &is_float);

    if (is_float) {
        memcpy(out_val, &dv, sizeof(double));
        *out_type = 4 * 2; /* real_flt_bin_2_dtype * 2 */
        pack_scale_prec(out_sp, 0, 53);
        return;
    }

    if (iv >= -2147483647LL - 1LL && iv <= 2147483647LL) {
        int32_t i32 = (int32_t)iv;
        memcpy(out_val, &i32, sizeof(int32_t));
        *out_type = 1 * 2; /* real_fix_bin_1_dtype * 2 */
        pack_scale_prec(out_sp, 0, 31);
    } else {
        memcpy(out_val, &iv, sizeof(int64_t));
        *out_type = 2 * 2; /* real_fix_bin_2_dtype * 2 */
        pack_scale_prec(out_sp, 0, 63);
    }
}

void __pl1_assign_conv(void *dst, int32_t dst_type2, int64_t dst_sp,
                       const void *src, int32_t src_type2, int64_t src_sp) {
    int32_t dt = dst_type2 / 2;
    int32_t st = src_type2 / 2;
    int32_t dscale = 0, dprec = 0, sscale = 0, sprec = 0;
    unpack_scale_prec(dst_sp, &dscale, &dprec);
    unpack_scale_prec(src_sp, &sscale, &sprec);
    int32_t dlen = dprec; /* inclength/outclength overlays low 32 bits (prec) of sp */
    int32_t slen = sprec;

    /* Extract numeric value from src */
    double fv = 0.0;
    int64_t iv = 0;
    bool src_is_float = false;

    if (st == 1 || st == 33) {
        int32_t v = 0;
        memcpy(&v, src, sizeof(int32_t));
        iv = (st == 33) ? (int64_t)(uint32_t)v : (int64_t)v;
        fv = (double)iv;
    } else if (st == 2 || st == 34) {
        memcpy(&iv, src, sizeof(int64_t));
        fv = (double)iv;
    } else if (st == 3) {
        float v = 0.0f;
        memcpy(&v, src, sizeof(float));
        fv = (double)v;
        iv = (int64_t)fv;
        src_is_float = true;
    } else if (st == 4 || st == 9 || st == 10) {
        memcpy(&fv, src, sizeof(double));
        iv = (int64_t)fv;
        src_is_float = true;
    } else if (st == 19) {
        /* bit_dtype */
        iv = (int64_t)__pl1_bit_to_u64((const uint8_t *)src, 0, slen > 0 ? slen : 32);
        fv = (double)iv;
    } else if (st == 21) {
        /* char_dtype */
        parse_pl1_numeric_str((const char *)src, slen > 0 ? slen : 0, &iv, &fv, &src_is_float);
    }

    /* Store converted value into dst */
    if (dt == 1 || dt == 33) {
        int32_t v = (int32_t)iv;
        memcpy(dst, &v, sizeof(int32_t));
    } else if (dt == 2 || dt == 34) {
        memcpy(dst, &iv, sizeof(int64_t));
    } else if (dt == 3) {
        float v = (float)fv;
        memcpy(dst, &v, sizeof(float));
    } else if (dt == 4 || dt == 9 || dt == 10) {
        memcpy(dst, &fv, sizeof(double));
    } else if (dt == 19) {
        int64_t bl = dlen > 0 ? dlen : (dprec > 0 ? dprec : 32);
        if (st == 19) {
            __pl1_bit_copy((uint8_t *)dst, 0, bl, (const uint8_t *)src, 0, slen > 0 ? slen : bl);
        } else {
            __pl1_u64_to_bit((uint8_t *)dst, 0, bl, (uint64_t)iv);
        }
    } else if (dt == 21) {
        int64_t cl = dlen > 0 ? dlen : 12;
        if (st == 21) {
            __pl1_char_copy_pad((char *)dst, cl, (const char *)src, slen > 0 ? slen : cl);
        } else if (src_is_float) {
            char tmp[64];
            int32_t n = __pl1_f64_to_char(fv, tmp, 64);
            __pl1_char_copy_pad((char *)dst, cl, tmp, n);
        } else {
            __pl1_i64_to_char_fixed(iv, (char *)dst, (int32_t)cl);
        }
    }
}

/* ========================================================================= */
/* Valid-PL/I-Identifier Aliases (Multics lex rejects leading underscores)   */
/* ========================================================================= */

int32_t pl1rt_host_argc(void);
int32_t pl1rt_host_argv(int32_t idx, char *buf, int32_t cap);
void   *pl1rt_host_read_file(const char *path, int32_t path_len, int32_t *out_len);
void    pl1rt_host_add_incdir(const char *dir, int32_t dir_len);
void   *pl1rt_host_find_include(const char *name, int32_t name_len,
                                char *out_path, int32_t path_cap,
                                int32_t *out_path_len, int32_t *out_data_len);
int32_t pl1rt_host_open_out(const char *path, int32_t path_len);
void    pl1rt_host_write_out(const char *data, int32_t len);
void    pl1rt_host_close_out(void);
void    pl1rt_host_stderr(const char *data, int32_t len);
void    pl1rt_host_exit(int32_t code);
void   *pl1rt_area_create(void);
void    pl1rt_area_release(void *area);
int32_t pl1rt_i64_to_char(int64_t v, char *buf, int32_t cap);
int32_t pl1rt_i64_to_char_fixed(int64_t v, char *buf, int32_t width);
int64_t pl1rt_char_to_i64(const char *s, int64_t len);
void    pl1rt_char_to_numeric(void *out_val, int32_t *out_type, int64_t *out_sp,
                              const char *str, int32_t len);
void    pl1rt_assign_conv(void *dst, int32_t dst_type2, int64_t dst_sp,
                          const void *src, int32_t src_type2, int64_t src_sp);

int32_t pl1rt_host_argc(void) { return __pl1_host_argc(); }
int32_t pl1rt_host_argv(int32_t idx, char *buf, int32_t cap) { return __pl1_host_argv(idx, buf, cap); }
void   *pl1rt_host_read_file(const char *path, int32_t path_len, int32_t *out_len) {
    return __pl1_host_read_file(path, path_len, out_len);
}
void    pl1rt_host_add_incdir(const char *dir, int32_t dir_len) { __pl1_host_add_incdir(dir, dir_len); }
void   *pl1rt_host_find_include(const char *name, int32_t name_len,
                                char *out_path, int32_t path_cap,
                                int32_t *out_path_len, int32_t *out_data_len) {
    return __pl1_host_find_include(name, name_len, out_path, path_cap, out_path_len, out_data_len);
}
int32_t pl1rt_host_open_out(const char *path, int32_t path_len) { return __pl1_host_open_out(path, path_len); }
void    pl1rt_host_write_out(const char *data, int32_t len) { __pl1_host_write_out(data, len); }
void    pl1rt_host_close_out(void) { __pl1_host_close_out(); }
void    pl1rt_host_stderr(const char *data, int32_t len) { __pl1_host_stderr(data, len); }
void    pl1rt_host_exit(int32_t code) { __pl1_host_exit(code); }
void   *pl1rt_area_create(void) { return __pl1_area_create(); }
void    pl1rt_area_release(void *area) { __pl1_area_release(area); }
int32_t pl1rt_i64_to_char(int64_t v, char *buf, int32_t cap) { return __pl1_i64_to_char(v, buf, cap); }
int32_t pl1rt_i64_to_char_fixed(int64_t v, char *buf, int32_t width) { return __pl1_i64_to_char_fixed(v, buf, width); }
int64_t pl1rt_char_to_i64(const char *s, int64_t len) { return __pl1_char_to_i64(s, len); }
void    pl1rt_char_to_numeric(void *out_val, int32_t *out_type, int64_t *out_sp,
                              const char *str, int32_t len) {
    __pl1_char_to_numeric(out_val, out_type, out_sp, str, len);
}
void    pl1rt_assign_conv(void *dst, int32_t dst_type2, int64_t dst_sp,
                          const void *src, int32_t src_type2, int64_t src_sp) {
    __pl1_assign_conv(dst, dst_type2, dst_sp, src, src_type2, src_sp);
}

/* ========================================================================= */
/* Code Generator Support Helpers (Buffers, Pointer Maps, String Sets)       */
/* ========================================================================= */

#define PL1RT_NBUFS 8
typedef struct Pl1RtBuf {
    char   *data;
    int64_t len;
    int64_t cap;
} Pl1RtBuf;

static Pl1RtBuf g_cg_bufs[PL1RT_NBUFS];

void    __pl1_buf_reset(int32_t id);
void    __pl1_buf_write(int32_t id, const char *data, int32_t len);
void    __pl1_buf_append(int32_t dst_id, int32_t src_id);
void    __pl1_buf_flush_out(int32_t id);
void    __pl1_buf_emit_data_bytes(int32_t id, const uint8_t *data, int32_t nbytes);
void    __pl1_map_clear(int32_t map_id);
int64_t __pl1_map_get(int32_t map_id, const void *key);
void    __pl1_map_set(int32_t map_id, const void *key, int64_t val);
void    __pl1_strset_clear(int32_t set_id);
int32_t __pl1_strset_add(int32_t set_id, const char *s, int32_t len);
int32_t __pl1_read_u8(const void *p, int32_t off);
int32_t __pl1_read_i32(const void *p, int32_t off);
int64_t __pl1_read_i64(const void *p, int32_t off);
void    __pl1_write_u8(void *p, int32_t off, int32_t v);
void    __pl1_write_i32(void *p, int32_t off, int32_t v);
void    __pl1_write_i64(void *p, int32_t off, int64_t v);
void    __pl1_write_f32(void *p, int32_t off, double v);
void    __pl1_write_f64(void *p, int32_t off, double v);
int32_t __pl1_f64_to_pir(double v, char *buf, int32_t cap);

void __pl1_buf_reset(int32_t id) {
    if (id < 0 || id >= PL1RT_NBUFS) return;
    g_cg_bufs[id].len = 0;
}

void __pl1_buf_write(int32_t id, const char *data, int32_t len) {
    if (id < 0 || id >= PL1RT_NBUFS || !data || len <= 0) return;
    Pl1RtBuf *b = &g_cg_bufs[id];
    int64_t need = b->len + (int64_t)len;
    if (need > b->cap) {
        int64_t ncap = b->cap > 0 ? b->cap * 2 : 4096;
        while (ncap < need) ncap *= 2;
        char *nb = (char *)__pir_os_alloc(ncap);
        if (!nb) __pl1_trap(1, "pl1: out of memory in cg buffer");
        if (b->len > 0 && b->data) memcpy(nb, b->data, (size_t)b->len);
        if (b->data) __pir_os_free(b->data);
        b->data = nb;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, data, (size_t)len);
    b->len = need;
}

void __pl1_buf_append(int32_t dst_id, int32_t src_id) {
    if (dst_id < 0 || dst_id >= PL1RT_NBUFS || src_id < 0 || src_id >= PL1RT_NBUFS) return;
    if (dst_id == src_id) return;
    Pl1RtBuf *s = &g_cg_bufs[src_id];
    if (s->len > 0) {
        int64_t rem = s->len;
        const char *p = s->data;
        while (rem > 0) {
            int32_t chunk = rem > 1073741824LL ? 1073741824 : (int32_t)rem;
            __pl1_buf_write(dst_id, p, chunk);
            p += chunk;
            rem -= chunk;
        }
    }
    s->len = 0;
}

void __pl1_buf_flush_out(int32_t id) {
    if (id < 0 || id >= PL1RT_NBUFS) return;
    Pl1RtBuf *b = &g_cg_bufs[id];
    if (b->len > 0) {
        int64_t rem = b->len;
        const char *p = b->data;
        while (rem > 0) {
            int32_t chunk = rem > 1073741824LL ? 1073741824 : (int32_t)rem;
            __pl1_host_write_out(p, chunk);
            p += chunk;
            rem -= chunk;
        }
    }
    b->len = 0;
}

void __pl1_buf_emit_data_bytes(int32_t id, const uint8_t *data, int32_t nbytes) {
    if (nbytes <= 0) {
        const char *z = "    .zero 8\n";
        __pl1_buf_write(id, z, (int32_t)strlen(z));
        return;
    }
    bool all_zero = true;
    if (data) {
        for (int32_t i = 0; i < nbytes; i++) {
            if (data[i] != 0) { all_zero = false; break; }
        }
    }
    char line[256];
    if (all_zero || !data) {
        int n = snprintf(line, sizeof(line), "    .zero %d\n", nbytes);
        __pl1_buf_write(id, line, (int32_t)n);
        return;
    }
    for (int32_t i = 0; i < nbytes; i += 16) {
        int pos = snprintf(line, sizeof(line), "    .i8 ");
        int32_t end = (i + 16 < nbytes) ? i + 16 : nbytes;
        for (int32_t j = i; j < end; j++) {
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                            j == i ? "%u" : ", %u", (unsigned)data[j]);
        }
        line[pos++] = '\n';
        __pl1_buf_write(id, line, (int32_t)pos);
    }
}

#define PL1RT_NMAPS 12
typedef struct Pl1MapEntry {
    const void *key;
    int64_t     val;
    uint8_t     used;
} Pl1MapEntry;

typedef struct Pl1PtrMap {
    Pl1MapEntry *entries;
    int64_t      cap;
    int64_t      count;
} Pl1PtrMap;

static Pl1PtrMap g_cg_maps[PL1RT_NMAPS];

static uint64_t hash_ptr(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static void map_grow(Pl1PtrMap *m) {
    int64_t ncap = m->cap > 0 ? m->cap * 2 : 1024;
    Pl1MapEntry *ne = (Pl1MapEntry *)__pir_os_alloc(ncap * (int64_t)sizeof(Pl1MapEntry));
    if (!ne) __pl1_trap(1, "pl1: out of memory in map");
    memset(ne, 0, (size_t)ncap * sizeof(Pl1MapEntry));
    uint64_t mask = (uint64_t)(ncap - 1);
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->entries[i].used) {
            uint64_t h = hash_ptr(m->entries[i].key) & mask;
            while (ne[h].used) h = (h + 1) & mask;
            ne[h] = m->entries[i];
        }
    }
    if (m->entries) __pir_os_free(m->entries);
    m->entries = ne;
    m->cap = ncap;
}

void __pl1_map_clear(int32_t map_id) {
    if (map_id < 0 || map_id >= PL1RT_NMAPS) return;
    Pl1PtrMap *m = &g_cg_maps[map_id];
    if (m->entries && m->cap > 0) {
        memset(m->entries, 0, (size_t)m->cap * sizeof(Pl1MapEntry));
    }
    m->count = 0;
}

int64_t __pl1_map_get(int32_t map_id, const void *key) {
    if (map_id < 0 || map_id >= PL1RT_NMAPS || !key) return -1;
    Pl1PtrMap *m = &g_cg_maps[map_id];
    if (m->cap == 0) return -1;
    uint64_t mask = (uint64_t)(m->cap - 1);
    uint64_t h = hash_ptr(key) & mask;
    while (m->entries[h].used) {
        if (m->entries[h].key == key) return m->entries[h].val;
        h = (h + 1) & mask;
    }
    return -1;
}

void __pl1_map_set(int32_t map_id, const void *key, int64_t val) {
    if (map_id < 0 || map_id >= PL1RT_NMAPS || !key) return;
    Pl1PtrMap *m = &g_cg_maps[map_id];
    if (m->cap == 0 || (m->count + 1) * 10 >= m->cap * 7) {
        map_grow(m);
    }
    uint64_t mask = (uint64_t)(m->cap - 1);
    uint64_t h = hash_ptr(key) & mask;
    while (m->entries[h].used) {
        if (m->entries[h].key == key) {
            m->entries[h].val = val;
            return;
        }
        h = (h + 1) & mask;
    }
    m->entries[h].key = key;
    m->entries[h].val = val;
    m->entries[h].used = 1;
    m->count++;
}

#define PL1RT_NSETS 4
typedef struct Pl1StrEntry {
    char   *s;
    int32_t len;
} Pl1StrEntry;

typedef struct Pl1StrSet {
    Pl1StrEntry *entries;
    int64_t      cap;
    int64_t      count;
} Pl1StrSet;

static Pl1StrSet g_cg_sets[PL1RT_NSETS];

static uint64_t hash_str(const char *s, int32_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (int32_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void strset_grow(Pl1StrSet *st) {
    int64_t ncap = st->cap > 0 ? st->cap * 2 : 512;
    Pl1StrEntry *ne = (Pl1StrEntry *)__pir_os_alloc(ncap * (int64_t)sizeof(Pl1StrEntry));
    if (!ne) __pl1_trap(1, "pl1: out of memory in strset");
    memset(ne, 0, (size_t)ncap * sizeof(Pl1StrEntry));
    uint64_t mask = (uint64_t)(ncap - 1);
    for (int64_t i = 0; i < st->cap; i++) {
        if (st->entries[i].s) {
            uint64_t h = hash_str(st->entries[i].s, st->entries[i].len) & mask;
            while (ne[h].s) h = (h + 1) & mask;
            ne[h] = st->entries[i];
        }
    }
    if (st->entries) __pir_os_free(st->entries);
    st->entries = ne;
    st->cap = ncap;
}

void __pl1_strset_clear(int32_t set_id) {
    if (set_id < 0 || set_id >= PL1RT_NSETS) return;
    Pl1StrSet *st = &g_cg_sets[set_id];
    for (int64_t i = 0; i < st->cap; i++) {
        if (st->entries[i].s) {
            __pir_os_free(st->entries[i].s);
            st->entries[i].s = NULL;
        }
    }
    st->count = 0;
}

int32_t __pl1_strset_add(int32_t set_id, const char *s, int32_t len) {
    if (set_id < 0 || set_id >= PL1RT_NSETS || !s || len < 0) return 0;
    Pl1StrSet *st = &g_cg_sets[set_id];
    if (st->cap == 0 || (st->count + 1) * 10 >= st->cap * 7) {
        strset_grow(st);
    }
    uint64_t mask = (uint64_t)(st->cap - 1);
    uint64_t h = hash_str(s, len) & mask;
    while (st->entries[h].s) {
        if (st->entries[h].len == len && memcmp(st->entries[h].s, s, (size_t)len) == 0) {
            return 0; /* already present */
        }
        h = (h + 1) & mask;
    }
    char *cp = (char *)__pir_os_alloc((int64_t)len + 1);
    if (!cp) __pl1_trap(1, "pl1: out of memory in strset");
    if (len > 0) memcpy(cp, s, (size_t)len);
    cp[len] = '\0';
    st->entries[h].s = cp;
    st->entries[h].len = len;
    st->count++;
    return 1; /* newly added */
}

int32_t __pl1_read_u8(const void *p, int32_t off) {
    if (!p) return 0;
    return (int32_t)((const uint8_t *)p)[off];
}

int32_t __pl1_read_i32(const void *p, int32_t off) {
    if (!p) return 0;
    int32_t v = 0;
    memcpy(&v, (const uint8_t *)p + off, sizeof(int32_t));
    return v;
}

int64_t __pl1_read_i64(const void *p, int32_t off) {
    if (!p) return 0;
    int64_t v = 0;
    memcpy(&v, (const uint8_t *)p + off, sizeof(int64_t));
    return v;
}

void __pl1_write_u8(void *p, int32_t off, int32_t v) {
    if (!p) return;
    ((uint8_t *)p)[off] = (uint8_t)(v & 0xFF);
}

void __pl1_write_i32(void *p, int32_t off, int32_t v) {
    if (!p) return;
    memcpy((uint8_t *)p + off, &v, sizeof(int32_t));
}

void __pl1_write_i64(void *p, int32_t off, int64_t v) {
    if (!p) return;
    memcpy((uint8_t *)p + off, &v, sizeof(int64_t));
}

void __pl1_write_f32(void *p, int32_t off, double v) {
    if (!p) return;
    float fv = (float)v;
    memcpy((uint8_t *)p + off, &fv, sizeof(float));
}

void __pl1_write_f64(void *p, int32_t off, double v) {
    if (!p) return;
    memcpy((uint8_t *)p + off, &v, sizeof(double));
}

int32_t __pl1_f64_to_pir(double v, char *buf, int32_t cap) {
    if (!buf || cap <= 0) return 0;
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.17g", v);
    if (n < 0) n = 0;
    bool has_dot_or_e = false;
    for (int i = 0; i < n; i++) {
        if (tmp[i] == '.' || tmp[i] == 'e' || tmp[i] == 'E') { has_dot_or_e = true; break; }
    }
    if (!has_dot_or_e && n + 2 < (int)sizeof(tmp)) {
        tmp[n++] = '.';
        tmp[n++] = '0';
        tmp[n] = '\0';
    }
    if (n > cap) n = cap;
    memcpy(buf, tmp, (size_t)n);
    return (int32_t)n;
}

void    pl1rt_buf_reset(int32_t id);
void    pl1rt_buf_write(int32_t id, const char *data, int32_t len);
void    pl1rt_buf_append(int32_t dst_id, int32_t src_id);
void    pl1rt_buf_flush_out(int32_t id);
void    pl1rt_buf_emit_data_bytes(int32_t id, const uint8_t *data, int32_t nbytes);
void    pl1rt_map_clear(int32_t map_id);
int64_t pl1rt_map_get(int32_t map_id, const void *key);
void    pl1rt_map_set(int32_t map_id, const void *key, int64_t val);
void    pl1rt_strset_clear(int32_t set_id);
int32_t pl1rt_strset_add(int32_t set_id, const char *s, int32_t len);
int32_t pl1rt_read_u8(const void *p, int32_t off);
int32_t pl1rt_read_i32(const void *p, int32_t off);
int64_t pl1rt_read_i64(const void *p, int32_t off);
void    pl1rt_write_u8(void *p, int32_t off, int32_t v);
void    pl1rt_write_i32(void *p, int32_t off, int32_t v);
void    pl1rt_write_i64(void *p, int32_t off, int64_t v);
void    pl1rt_write_f32(void *p, int32_t off, double v);
void    pl1rt_write_f64(void *p, int32_t off, double v);
int32_t pl1rt_f64_to_pir(double v, char *buf, int32_t cap);
void   *pl1rt_alloc(int64_t bytes);
void    pl1rt_free(void *p);

void    pl1rt_buf_reset(int32_t id) { __pl1_buf_reset(id); }
void    pl1rt_buf_write(int32_t id, const char *data, int32_t len) { __pl1_buf_write(id, data, len); }
void    pl1rt_buf_append(int32_t dst_id, int32_t src_id) { __pl1_buf_append(dst_id, src_id); }
void    pl1rt_buf_flush_out(int32_t id) { __pl1_buf_flush_out(id); }
void    pl1rt_buf_emit_data_bytes(int32_t id, const uint8_t *data, int32_t nbytes) { __pl1_buf_emit_data_bytes(id, data, nbytes); }
void    pl1rt_map_clear(int32_t map_id) { __pl1_map_clear(map_id); }
int64_t pl1rt_map_get(int32_t map_id, const void *key) { return __pl1_map_get(map_id, key); }
void    pl1rt_map_set(int32_t map_id, const void *key, int64_t val) { __pl1_map_set(map_id, key, val); }
void    pl1rt_strset_clear(int32_t set_id) { __pl1_strset_clear(set_id); }
int32_t pl1rt_strset_add(int32_t set_id, const char *s, int32_t len) { return __pl1_strset_add(set_id, s, len); }
int32_t pl1rt_read_u8(const void *p, int32_t off) { return __pl1_read_u8(p, off); }
int32_t pl1rt_read_i32(const void *p, int32_t off) { return __pl1_read_i32(p, off); }
int64_t pl1rt_read_i64(const void *p, int32_t off) { return __pl1_read_i64(p, off); }
void    pl1rt_write_u8(void *p, int32_t off, int32_t v) { __pl1_write_u8(p, off, v); }
void    pl1rt_write_i32(void *p, int32_t off, int32_t v) { __pl1_write_i32(p, off, v); }
void    pl1rt_write_i64(void *p, int32_t off, int64_t v) { __pl1_write_i64(p, off, v); }
void    pl1rt_write_f32(void *p, int32_t off, double v) { __pl1_write_f32(p, off, v); }
void    pl1rt_write_f64(void *p, int32_t off, double v) { __pl1_write_f64(p, off, v); }
int32_t pl1rt_f64_to_pir(double v, char *buf, int32_t cap) { return __pl1_f64_to_pir(v, buf, cap); }
void   *pl1rt_alloc(int64_t bytes) { return __pl1_alloc(bytes); }
void    pl1rt_free(void *p) { __pl1_free(p); }

/* Standard PL/I external file control blocks (sysprint / sysin) */
uint64_t pl1_ext_sysprint[8];
uint64_t pl1_ext_sysprint_fsb[300];
uint64_t pl1_ext_sysin[8];
uint64_t pl1_ext_sysin_fsb[300];
