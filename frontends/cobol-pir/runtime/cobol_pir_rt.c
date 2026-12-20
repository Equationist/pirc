/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Strict C99 OS-agnostic runtime library for cobol-pir (Adapted Multics
 * COBOL -> PIR v1.0.0). Zero POSIX or OS-specific headers: all memory,
 * time, and I/O route strictly through the PIR Platform Abstraction Layer
 * (runtime/pir_os.h) and PAL-backed buffered I/O (runtime/pir_rt_bufio.h).
 */

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>   /* snprintf only (zero FILE* I/O) */
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

/* ========================================================================= */
/* Forward Prototypes (-Wmissing-prototypes)                                 */
/* ========================================================================= */

void    __cobol_rt_init(int32_t argc, char **argv);
void    __cobol_rt_fini(void);

void    __cobol_display_bytes(const char *p, int32_t n);
void    __cobol_display_i64(int64_t val, int32_t digits, int32_t scale, int32_t is_signed);
void    __cobol_display_f64(double val);
void    __cobol_display_nl(void);

void    __cobol_accept_line(char *dst, int32_t n);
void    __cobol_accept_special(char *dst, int32_t n, int32_t mode);

void    __cobol_format_edit(char *dst, int32_t dlen, const char *pic, int32_t plen,
                            int64_t val, int32_t vscale, int32_t blank_zero, int32_t dec_comma);
double  __cobol_pow_f64(double a, double b);

int32_t __cobol_file_open(int32_t fid, const char *path, int32_t plen, int32_t org, int32_t mode);
int32_t __cobol_file_close(int32_t fid);
int32_t __cobol_file_read(int32_t fid, char *rec, int32_t rlen);
int32_t __cobol_file_write(int32_t fid, const char *rec, int32_t rlen, int32_t adv);

int64_t __cobol_inspect_tally(const char *s, int32_t slen, int32_t mode, int32_t dmode,
                              const char *pat, int32_t plen, const char *del, int32_t dlen);
void    __cobol_inspect_replace(char *s, int32_t slen, int32_t mode,
                                const char *pat, int32_t plen, const char *rep, int32_t rlen);
void    __cobol_inspect_convert(char *s, int32_t slen,
                                const char *from, int32_t flen, const char *to, int32_t tlen);

void    __cobol_string_begin(char *dst, int32_t dlen, int32_t ptr_val);
void    __cobol_string_piece(const char *src, int32_t slen, int32_t dmode,
                             const char *del, int32_t dlen);
int32_t __cobol_string_end(int32_t *out_ptr);

void    __cobol_unstring_begin(const char *src, int32_t slen, int32_t ptr_val);
void    __cobol_unstring_delim(const char *del, int32_t dlen, int32_t is_all);
void    __cobol_unstring_into(char *dst, int32_t dlen, char *del_dst, int32_t del_dlen,
                              int32_t *out_cnt);
int32_t __cobol_unstring_end(int32_t *out_ptr, int32_t *out_tally);

/* ========================================================================= */
/* Global Runtime State                                                      */
/* ========================================================================= */

#define MAX_COBOL_FILES 32

typedef struct {
    int        open;
    int32_t    org;   /* 1=SEQ, 2=LINE_SEQ */
    int32_t    mode;  /* 1=INPUT, 2=OUTPUT, 3=EXTEND, 4=I-O */
    PirBufFile bf;
} cobol_file_t;

static int          g_rt_inited = 0;
static int32_t      g_argc = 0;
static char       **g_argv = NULL;
static PirBufFile   g_stdout_bf;
static PirBufFile   g_stdin_bf;
static cobol_file_t g_files[MAX_COBOL_FILES + 1];

static void ensure_init(void) {
    if (g_rt_inited) return;
    pir_bf_init_fd(&g_stdout_bf, PIR_FD_STDOUT, 0);
    pir_bf_init_fd(&g_stdin_bf, PIR_FD_STDIN, 0);
    memset(g_files, 0, sizeof(g_files));
    g_rt_inited = 1;
}

void __cobol_rt_init(int32_t argc, char **argv) {
    ensure_init();
    g_argc = argc;
    g_argv = argv;
}

void __cobol_rt_fini(void) {
    if (!g_rt_inited) return;
    (void)pir_bf_flush(&g_stdout_bf);
    for (int i = 1; i <= MAX_COBOL_FILES; i++) {
        if (g_files[i].open) {
            (void)pir_bf_close(&g_files[i].bf);
            g_files[i].open = 0;
        }
    }
}

/* ========================================================================= */
/* DISPLAY & ACCEPT                                                          */
/* ========================================================================= */

void __cobol_display_bytes(const char *p, int32_t n) {
    ensure_init();
    if (!p || n <= 0) return;
    (void)pir_bf_write(&g_stdout_bf, p, (int64_t)n);
}

void __cobol_display_i64(int64_t val, int32_t digits, int32_t scale, int32_t is_signed) {
    ensure_init();
    char buf[64];
    int neg = (val < 0);
    uint64_t uv = neg ? (uint64_t)(-(val + 1)) + 1u : (uint64_t)val;

    /* Extract decimal digits right-to-left */
    char drev[32];
    int nd = 0;
    if (uv == 0u) {
        drev[nd++] = '0';
    } else {
        while (uv > 0u && nd < 30) {
            drev[nd++] = (char)('0' + (int)(uv % 10u));
            uv /= 10u;
        }
    }

    int min_dig = (digits > 0) ? digits : (scale + 1);
    if (min_dig < scale + 1) min_dig = scale + 1;
    while (nd < min_dig && nd < 30) {
        drev[nd++] = '0';
    }

    int out = 0;
    if (is_signed) {
        buf[out++] = neg ? '-' : '+';
    } else if (neg) {
        buf[out++] = '-';
    }

    if (scale > 0) {
        int int_dig = nd - scale;
        if (int_dig <= 0) {
            buf[out++] = '0';
        } else {
            for (int i = nd - 1; i >= scale; i--) {
                buf[out++] = drev[i];
            }
        }
        buf[out++] = '.';
        for (int i = scale - 1; i >= 0; i--) {
            buf[out++] = (i < nd) ? drev[i] : '0';
        }
    } else {
        for (int i = nd - 1; i >= 0; i--) {
            buf[out++] = drev[i];
        }
    }

    (void)pir_bf_write(&g_stdout_bf, buf, (int64_t)out);
}

void __cobol_display_f64(double val) {
    ensure_init();
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%.10g", val);
    if (n > 0) {
        if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
        (void)pir_bf_write(&g_stdout_bf, buf, (int64_t)n);
    }
}

void __cobol_display_nl(void) {
    ensure_init();
    char nl = '\n';
    (void)pir_bf_write(&g_stdout_bf, &nl, 1);
    (void)pir_bf_flush(&g_stdout_bf);
}

void __cobol_accept_line(char *dst, int32_t n) {
    ensure_init();
    if (!dst || n <= 0) return;
    (void)pir_bf_flush(&g_stdout_bf);
    memset(dst, ' ', (size_t)n);
    int32_t pos = 0;
    for (;;) {
        int32_t ch = pir_bf_getc(&g_stdin_bf);
        if (ch < 0 || ch == '\n') break;
        if (ch == '\r') continue;
        if (pos < n) dst[pos++] = (char)ch;
    }
}

void __cobol_accept_special(char *dst, int32_t n, int32_t mode) {
    ensure_init();
    if (!dst || n <= 0) return;
    memset(dst, ' ', (size_t)n);

    char tmp[256];
    int len = 0;
    if (mode >= 1 && mode <= 4) {
        int64_t ns = __pir_os_clock_wall_ns();
        int32_t f[8];
        memset(f, 0, sizeof(f));
        (void)__pir_os_local_time_fields(ns, f);
        /* f: 0=year, 1=mon(1..12), 2=mday(1..31), 3=hour, 4=min, 5=sec, 6=wday(0=Sun..6=Sat), 7=yday(1..366) */
        int yy = f[0] % 100;
        if (mode == 1) {
            /* DATE: YYMMDD (or YYYYMMDD if n >= 8) */
            if (n >= 8) len = snprintf(tmp, sizeof(tmp), "%04d%02d%02d", f[0], f[1], f[2]);
            else        len = snprintf(tmp, sizeof(tmp), "%02d%02d%02d", yy, f[1], f[2]);
        } else if (mode == 2) {
            /* DAY: YYDDD */
            len = snprintf(tmp, sizeof(tmp), "%02d%03d", yy, f[7]);
        } else if (mode == 3) {
            /* TIME: HHMMSSCC */
            int cc = (int)((ns / 10000000LL) % 100LL);
            if (cc < 0) cc = 0;
            len = snprintf(tmp, sizeof(tmp), "%02d%02d%02d%02d", f[3], f[4], f[5], cc);
        } else {
            /* DAY-OF-WEEK: 1=Mon..7=Sun */
            int dow = (f[6] == 0) ? 7 : f[6];
            len = snprintf(tmp, sizeof(tmp), "%d", dow);
        }
    } else if (mode == 5) {
        /* COMMAND-LINE */
        for (int32_t i = 1; i < g_argc; i++) {
            if (i > 1 && len < (int)sizeof(tmp) - 1) tmp[len++] = ' ';
            const char *a = g_argv[i];
            while (*a && len < (int)sizeof(tmp) - 1) tmp[len++] = *a++;
        }
        tmp[len] = '\0';
    }

    if (len > n) len = n;
    if (len > 0) memcpy(dst, tmp, (size_t)len);
}

/* ========================================================================= */
/* Numeric-Edited PICTURE Formatter (PIC Z,ZZ9.99-, $$$9.99, ***,**9.99 CR)  */
/* ========================================================================= */

static int expand_pic(const char *pic, int32_t plen, char *out, int cap) {
    int n = 0;
    int32_t i = 0;
    while (i < plen && n < cap) {
        char ch = pic[i++];
        int rep = 1;
        if (i < plen && pic[i] == '(') {
            i++;
            rep = 0;
            while (i < plen && pic[i] != ')') {
                if (pic[i] >= '0' && pic[i] <= '9') rep = rep * 10 + (pic[i] - '0');
                i++;
            }
            if (i < plen && pic[i] == ')') i++;
            if (rep < 1) rep = 1;
        }
        for (int k = 0; k < rep && n < cap; k++) out[n++] = ch;
    }
    return n;
}

void __cobol_format_edit(char *dst, int32_t dlen, const char *pic, int32_t plen,
                         int64_t val, int32_t vscale, int32_t blank_zero, int32_t dec_comma) {
    if (!dst || dlen <= 0) return;
    if (blank_zero && val == 0) {
        memset(dst, ' ', (size_t)dlen);
        return;
    }

    char ep[256];
    int elen = expand_pic(pic, plen, ep, (int)sizeof(ep));
    char dec_ch = dec_comma ? ',' : '.';
    char grp_ch = dec_comma ? '.' : ',';

    /* Count integer & fractional digit slots in expanded PIC */
    int dec_pos = -1;
    int int_slots = 0;
    int frac_slots = 0;
    int float_cnt_dollar = 0, float_cnt_plus = 0, float_cnt_minus = 0;
    for (int i = 0; i < elen; i++) {
        char c = ep[i];
        if (c == '$') float_cnt_dollar++;
        else if (c == '+') float_cnt_plus++;
        else if (c == '-') float_cnt_minus++;
    }

    int is_flt_dollar = (float_cnt_dollar > 1);
    int is_flt_plus   = (float_cnt_plus > 1);
    int is_flt_minus  = (float_cnt_minus > 1);
    int first_flt_seen = 0;

    for (int i = 0; i < elen; i++) {
        char c = ep[i];
        if (c == dec_ch && dec_pos < 0) {
            dec_pos = i;
            continue;
        }
        int is_slot = (c == '9' || c == 'Z' || c == '*');
        if ((c == '$' && is_flt_dollar) || (c == '+' && is_flt_plus) || (c == '-' && is_flt_minus)) {
            if (first_flt_seen) is_slot = 1;
            else first_flt_seen = 1;
        }
        if (is_slot) {
            if (dec_pos < 0) int_slots++;
            else frac_slots++;
        }
    }

    int neg = (val < 0);
    uint64_t uv = neg ? (uint64_t)(-(val + 1)) + 1u : (uint64_t)val;

    /* Adjust value from vscale to frac_slots */
    if (frac_slots > vscale) {
        for (int k = 0; k < frac_slots - vscale; k++) uv *= 10u;
    } else if (vscale > frac_slots) {
        for (int k = 0; k < vscale - frac_slots; k++) uv /= 10u;
    }

    int total_slots = int_slots + frac_slots;
    char digs[64];
    if (total_slots > 60) total_slots = 60;
    for (int k = total_slots - 1; k >= 0; k--) {
        digs[k] = (char)('0' + (int)(uv % 10u));
        uv /= 10u;
    }

    /* Emit characters left-to-right */
    int di = 0;
    int started = 0;
    int flt_placed = 0;
    int flt_last_pos = -1;
    char flt_char = 0;
    if (is_flt_dollar) flt_char = '$';
    else if (is_flt_plus) flt_char = neg ? '-' : '+';
    else if (is_flt_minus) flt_char = neg ? '-' : ' ';

    int first_flt = 0;
    int out_n = (elen < dlen) ? elen : dlen;
    memset(dst, ' ', (size_t)dlen);

    for (int i = 0; i < out_n; i++) {
        char c = ep[i];
        if (c == 'C' && i + 1 < out_n && ep[i + 1] == 'R') {
            dst[i] = neg ? 'C' : ' ';
            dst[i + 1] = neg ? 'R' : ' ';
            i++;
            continue;
        }
        if (c == 'D' && i + 1 < out_n && ep[i + 1] == 'B') {
            dst[i] = neg ? 'D' : ' ';
            dst[i + 1] = neg ? 'B' : ' ';
            i++;
            continue;
        }
        if (c == '9') {
            char d = (di < total_slots) ? digs[di++] : '0';
            if (!started) {
                started = 1;
                if (flt_char && !flt_placed && flt_last_pos >= 0) {
                    dst[flt_last_pos] = flt_char;
                    flt_placed = 1;
                }
            }
            dst[i] = d;
        } else if (c == 'Z' || c == '*') {
            char d = (di < total_slots) ? digs[di++] : '0';
            if (d != '0') started = 1;
            dst[i] = started ? d : ((c == '*') ? '*' : ' ');
        } else if ((c == '$' && is_flt_dollar) || (c == '+' && is_flt_plus) || (c == '-' && is_flt_minus)) {
            if (!first_flt) {
                first_flt = 1;
                dst[i] = ' ';
                flt_last_pos = i;
            } else {
                char d = (di < total_slots) ? digs[di++] : '0';
                if (d != '0' && !started) {
                    started = 1;
                    if (flt_last_pos >= 0 && !flt_placed) {
                        dst[flt_last_pos] = flt_char;
                        flt_placed = 1;
                    }
                    dst[i] = d;
                } else if (started) {
                    dst[i] = d;
                } else {
                    dst[i] = ' ';
                    flt_last_pos = i;
                }
            }
        } else if (c == grp_ch) {
            if (started) dst[i] = grp_ch;
            else {
                dst[i] = (i > 0 && ep[i - 1] == '*') ? '*' : ' ';
                if (flt_char && !flt_placed) flt_last_pos = i;
            }
        } else if (c == dec_ch) {
            if (!started && flt_char && !flt_placed && flt_last_pos >= 0) {
                dst[flt_last_pos] = flt_char;
                flt_placed = 1;
            }
            started = 1;
            dst[i] = dec_ch;
        } else if (c == '+') {
            dst[i] = neg ? '-' : '+';
        } else if (c == '-') {
            dst[i] = neg ? '-' : ' ';
        } else if (c == '$') {
            dst[i] = '$';
        } else if (c == 'B') {
            dst[i] = ' ';
        } else {
            dst[i] = c;
        }
    }
}

double __cobol_pow_f64(double a, double b) {
    return pow(a, b);
}

/* ========================================================================= */
/* Sequential & Line-Sequential File I/O (PAL-Backed)                        */
/* ========================================================================= */

int32_t __cobol_file_open(int32_t fid, const char *path, int32_t plen, int32_t org, int32_t mode) {
    ensure_init();
    if (fid < 1 || fid > MAX_COBOL_FILES || !path || plen <= 0) return 30;
    if (g_files[fid].open) return 41;

    char pbuf[512];
    int32_t n = plen;
    while (n > 0 && (path[n - 1] == ' ' || path[n - 1] == '\0')) n--;
    if (n <= 0) return 35;
    if (n >= (int32_t)sizeof(pbuf)) n = (int32_t)sizeof(pbuf) - 1;
    memcpy(pbuf, path, (size_t)n);
    pbuf[n] = '\0';

    int32_t flags = PIR_O_RDONLY;
    if (mode == 2) flags = PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC;
    else if (mode == 3) flags = PIR_O_WRONLY | PIR_O_CREAT | PIR_O_APPEND;
    else if (mode == 4) flags = PIR_O_RDWR | PIR_O_CREAT;

    int32_t rc = pir_bf_open(&g_files[fid].bf, pbuf, flags, 0644);
    if (rc < 0) return 35;
    g_files[fid].open = 1;
    g_files[fid].org = org;
    g_files[fid].mode = mode;
    return 0;
}

int32_t __cobol_file_close(int32_t fid) {
    ensure_init();
    if (fid < 1 || fid > MAX_COBOL_FILES) return 30;
    if (!g_files[fid].open) return 42;
    (void)pir_bf_close(&g_files[fid].bf);
    g_files[fid].open = 0;
    return 0;
}

int32_t __cobol_file_read(int32_t fid, char *rec, int32_t rlen) {
    ensure_init();
    if (fid < 1 || fid > MAX_COBOL_FILES || !g_files[fid].open || !rec || rlen <= 0) return 47;

    if (g_files[fid].org == 2) {
        /* LINE SEQUENTIAL: read up to '\n', pad remainder with spaces */
        memset(rec, ' ', (size_t)rlen);
        int32_t pos = 0;
        int got_any = 0;
        for (;;) {
            int32_t ch = pir_bf_getc(&g_files[fid].bf);
            if (ch < 0) {
                if (!got_any) return 10; /* AT END */
                break;
            }
            got_any = 1;
            if (ch == '\n') break;
            if (ch == '\r') continue;
            if (pos < rlen) rec[pos++] = (char)ch;
        }
        return 0;
    }

    /* Fixed SEQUENTIAL: read exact rlen bytes */
    int64_t got = pir_bf_read(&g_files[fid].bf, rec, (int64_t)rlen);
    if (got <= 0) return 10;
    if (got < (int64_t)rlen) memset(rec + got, ' ', (size_t)((int64_t)rlen - got));
    return 0;
}

int32_t __cobol_file_write(int32_t fid, const char *rec, int32_t rlen, int32_t adv) {
    ensure_init();
    if (fid < 1 || fid > MAX_COBOL_FILES || !g_files[fid].open || !rec || rlen <= 0) return 48;

    if (g_files[fid].org == 2) {
        /* LINE SEQUENTIAL: trim trailing spaces and append '\n' */
        int32_t n = rlen;
        while (n > 0 && rec[n - 1] == ' ') n--;
        if (n > 0) (void)pir_bf_write(&g_files[fid].bf, rec, (int64_t)n);
        char nl = '\n';
        (void)pir_bf_write(&g_files[fid].bf, &nl, 1);
        for (int32_t k = 1; k < adv; k++) {
            (void)pir_bf_write(&g_files[fid].bf, &nl, 1);
        }
        return 0;
    }

    (void)pir_bf_write(&g_files[fid].bf, rec, (int64_t)rlen);
    return 0;
}

/* ========================================================================= */
/* INSPECT (TALLYING, REPLACING, CONVERTING)                                 */
/* ========================================================================= */

static void compute_slice(const char *s, int32_t slen, int32_t dmode,
                          const char *del, int32_t dlen, int32_t *out_lo, int32_t *out_hi) {
    *out_lo = 0;
    *out_hi = slen;
    if (dmode == 0 || !del || dlen <= 0) return;
    for (int32_t i = 0; i + dlen <= slen; i++) {
        if (memcmp(s + i, del, (size_t)dlen) == 0) {
            if (dmode == 1) *out_hi = i;
            else *out_lo = i + dlen;
            return;
        }
    }
    if (dmode == 2) *out_lo = slen;
}

int64_t __cobol_inspect_tally(const char *s, int32_t slen, int32_t mode, int32_t dmode,
                              const char *pat, int32_t plen, const char *del, int32_t dlen) {
    if (!s || slen <= 0) return 0;
    int32_t lo = 0, hi = slen;
    compute_slice(s, slen, dmode, del, dlen, &lo, &hi);
    if (lo >= hi) return 0;

    if (mode == 1) {
        /* CHARACTERS */
        return (int64_t)(hi - lo);
    }
    if (!pat || plen <= 0) return 0;
    int64_t cnt = 0;
    int32_t i = lo;
    while (i + plen <= hi) {
        if (memcmp(s + i, pat, (size_t)plen) == 0) {
            cnt++;
            i += plen;
        } else {
            if (mode == 3) break; /* LEADING */
            i++;
        }
    }
    return cnt;
}

void __cobol_inspect_replace(char *s, int32_t slen, int32_t mode,
                             const char *pat, int32_t plen, const char *rep, int32_t rlen) {
    if (!s || slen <= 0 || !rep || rlen <= 0) return;
    if (mode == 1) {
        /* CHARACTERS BY rep[0] */
        memset(s, (unsigned char)rep[0], (size_t)slen);
        return;
    }
    if (!pat || plen <= 0) return;
    int32_t cp = (plen < rlen) ? plen : rlen;
    int32_t i = 0;
    while (i + plen <= slen) {
        if (memcmp(s + i, pat, (size_t)plen) == 0) {
            memcpy(s + i, rep, (size_t)cp);
            if (mode == 4) return; /* FIRST */
            i += plen;
        } else {
            if (mode == 3) return; /* LEADING */
            i++;
        }
    }
}

void __cobol_inspect_convert(char *s, int32_t slen,
                             const char *from, int32_t flen, const char *to, int32_t tlen) {
    if (!s || slen <= 0 || !from || !to || flen <= 0 || tlen <= 0) return;
    int32_t map_n = (flen < tlen) ? flen : tlen;
    for (int32_t i = 0; i < slen; i++) {
        for (int32_t j = 0; j < map_n; j++) {
            if (s[i] == from[j]) {
                s[i] = to[j];
                break;
            }
        }
    }
}

/* ========================================================================= */
/* STRING & UNSTRING                                                         */
/* ========================================================================= */

static char   *g_str_dst = NULL;
static int32_t g_str_dlen = 0;
static int32_t g_str_pos = 0;
static int32_t g_str_ovf = 0;

void __cobol_string_begin(char *dst, int32_t dlen, int32_t ptr_val) {
    g_str_dst = dst;
    g_str_dlen = dlen;
    g_str_pos = ptr_val - 1;
    g_str_ovf = (g_str_pos < 0 || g_str_pos >= dlen) ? 1 : 0;
}

void __cobol_string_piece(const char *src, int32_t slen, int32_t dmode,
                          const char *del, int32_t dlen) {
    if (g_str_ovf || !g_str_dst || !src || slen <= 0) return;
    int32_t end = slen;
    if (dmode > 0 && del && dlen > 0) {
        for (int32_t i = 0; i + dlen <= slen; i++) {
            if (memcmp(src + i, del, (size_t)dlen) == 0) {
                end = i;
                break;
            }
        }
    }
    for (int32_t i = 0; i < end; i++) {
        if (g_str_pos >= g_str_dlen) {
            g_str_ovf = 1;
            return;
        }
        g_str_dst[g_str_pos++] = src[i];
    }
}

int32_t __cobol_string_end(int32_t *out_ptr) {
    if (out_ptr) *out_ptr = g_str_pos + 1;
    return g_str_ovf;
}

typedef struct {
    const char *p;
    int32_t     len;
    int32_t     is_all;
} unstr_del_t;

static const char *g_un_src = NULL;
static int32_t     g_un_slen = 0;
static int32_t     g_un_pos = 0;
static int32_t     g_un_ovf = 0;
static int32_t     g_un_tally = 0;
static int32_t     g_un_ndels = 0;
static unstr_del_t g_un_dels[8];

void __cobol_unstring_begin(const char *src, int32_t slen, int32_t ptr_val) {
    g_un_src = src;
    g_un_slen = slen;
    g_un_pos = ptr_val - 1;
    g_un_ovf = (g_un_pos < 0 || g_un_pos >= slen) ? 1 : 0;
    g_un_tally = 0;
    g_un_ndels = 0;
}

void __cobol_unstring_delim(const char *del, int32_t dlen, int32_t is_all) {
    if (g_un_ndels < 8 && del && dlen > 0) {
        g_un_dels[g_un_ndels].p = del;
        g_un_dels[g_un_ndels].len = dlen;
        g_un_dels[g_un_ndels].is_all = is_all;
        g_un_ndels++;
    }
}

void __cobol_unstring_into(char *dst, int32_t dlen, char *del_dst, int32_t del_dlen,
                           int32_t *out_cnt) {
    if (out_cnt) *out_cnt = 0;
    if (!dst || dlen <= 0) return;
    if (del_dst && del_dlen > 0) memset(del_dst, ' ', (size_t)del_dlen);
    if (g_un_ovf || !g_un_src || g_un_pos >= g_un_slen) return;

    memset(dst, ' ', (size_t)dlen);
    int32_t start = g_un_pos;
    int32_t hit_d = -1;
    int32_t end = g_un_slen;

    if (g_un_ndels == 0) {
        end = start + dlen;
        if (end > g_un_slen) end = g_un_slen;
        g_un_pos = end;
    } else {
        for (int32_t i = start; i < g_un_slen; i++) {
            for (int32_t d = 0; d < g_un_ndels; d++) {
                int32_t dl = g_un_dels[d].len;
                if (i + dl <= g_un_slen && memcmp(g_un_src + i, g_un_dels[d].p, (size_t)dl) == 0) {
                    end = i;
                    hit_d = d;
                    goto found_d;
                }
            }
        }
found_d:
        if (hit_d >= 0) {
            int32_t dl = g_un_dels[hit_d].len;
            if (del_dst && del_dlen > 0) {
                int32_t cp = (dl < del_dlen) ? dl : del_dlen;
                memcpy(del_dst, g_un_dels[hit_d].p, (size_t)cp);
            }
            g_un_pos = end + dl;
            if (g_un_dels[hit_d].is_all) {
                while (g_un_pos + dl <= g_un_slen &&
                       memcmp(g_un_src + g_un_pos, g_un_dels[hit_d].p, (size_t)dl) == 0) {
                    g_un_pos += dl;
                }
            }
        } else {
            g_un_pos = g_un_slen;
        }
    }

    int32_t flen = end - start;
    int32_t cp = (flen < dlen) ? flen : dlen;
    if (cp > 0) memcpy(dst, g_un_src + start, (size_t)cp);
    if (out_cnt) *out_cnt = flen;
    g_un_tally++;
}

int32_t __cobol_unstring_end(int32_t *out_ptr, int32_t *out_tally) {
    if (out_ptr) *out_ptr = g_un_pos + 1;
    if (out_tally) *out_tally = g_un_tally;
    if (g_un_pos < g_un_slen) g_un_ovf = 1;
    return g_un_ovf;
}
