/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "interp/interp.h"
#include "../runtime/pir_os.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint32_t shim_pair_u32(const PirInterp *it, const PirVal *a, const PirVal *b);
static uint32_t shim_max_int_bits(const PirInterp *it);

static uint32_t shim_printf_min_rem_args(const PirInterp *it, const char *p, bool in_spec) {
    uint32_t mib = shim_max_int_bits(it);
    bool soft_fp = (it->target && !it->target->caps.has_hw_fp);
    bool long_is_64 = (it->ptr_bytes >= 8u && (!it->target || !pir_os_is_win_abi(it->target->os)));
    uint32_t need = 0u;
    while (*p != '\0') {
        if (!in_spec) {
            if (*p != '%') { p++; continue; }
            p++;
            if (*p == '\0') break;
            if (*p == '%') { p++; continue; }
            while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') p++;
            if (*p == '*') { need++; p++; }
            else { while (*p >= '0' && *p <= '9') p++; }
        }
        in_spec = false;
        if (*p == '.') {
            p++;
            if (*p == '*') { need++; p++; }
            else { while (*p >= '0' && *p <= '9') p++; }
        }
        bool is_64 = false;
        if (*p == 'h') {
            p++;
            if (*p == 'h') p++;
        } else if (*p == 'l') {
            p++;
            if (*p == 'l') { is_64 = true; p++; }
            else if (long_is_64) { is_64 = true; }
        } else if (*p == 'z' || *p == 't') {
            if (it->ptr_bytes >= 8u) is_64 = true;
            p++;
        } else if (*p == 'j') {
            is_64 = true;
            p++;
        }
        if (*p == '\0') break;
        char sp = *p++;
        if (sp == 'f' || sp == 'F' || sp == 'g' || sp == 'G' ||
            sp == 'e' || sp == 'E' || sp == 'a' || sp == 'A') {
            if (soft_fp && mib == 16u) need += 4u;
            else if (soft_fp && mib == 32u) need += 2u;
            else need += 1u;
        } else if (is_64 && (sp == 'd' || sp == 'i' || sp == 'u' ||
                             sp == 'o' || sp == 'x' || sp == 'X')) {
            if (mib == 16u) need += 4u;
            else if (mib == 32u) need += 2u;
            else need += 1u;
        } else {
            need += 1u;
        }
    }
    return need;
}

static bool read_cstr_n(PirInterp *it, PirPtr p, bool has_max, size_t max_n,
                        char **out_buf, size_t *out_len) {
    if (p.alloc_id == 0u || p.alloc_id >= it->allocs.len) {
        pir_interp_fail(it, PIR_INTERP_UB, "null or invalid pointer passed to C string function");
        return false;
    }
    const PirAlloc *a = &it->allocs.data[p.alloc_id];
    if (!a->alive) {
        pir_interp_fail(it, PIR_INTERP_UB, "use-after-free in C string read");
        return false;
    }
    if (a->is_func) {
        pir_interp_fail(it, PIR_INTERP_UB, "cannot read C string from function pointer");
        return false;
    }
    if (has_max && max_n == 0u) {
        if (p.offset < 0 || (uint64_t)p.offset > a->size) {
            pir_interp_fail(it, PIR_INTERP_UB, "out-of-bounds C string read");
            return false;
        }
        char *buf = (char *)malloc(1u);
        if (!buf) abort();
        buf[0] = '\0';
        *out_buf = buf;
        if (out_len) *out_len = 0u;
        return true;
    }
    if (p.offset < 0 || (uint64_t)p.offset >= a->size) {
        pir_interp_fail(it, PIR_INTERP_UB, "out-of-bounds C string read");
        return false;
    }
    size_t start = (size_t)p.offset;
    size_t len = 0u;
    while (start + len < a->size) {
        if (has_max && len >= max_n) {
            char *buf = (char *)malloc(len + 1u);
            if (!buf) abort();
            if (len > 0u) memcpy(buf, a->bytes + start, len);
            buf[len] = '\0';
            *out_buf = buf;
            if (out_len) *out_len = len;
            return true;
        }
        if (a->init_bits[start + len] == 0u) {
            pir_interp_fail(it, PIR_INTERP_UB, "uninitialized byte in C string");
            return false;
        }
        if (a->bytes[start + len] == 0u) {
            char *buf = (char *)malloc(len + 1u);
            if (!buf) abort();
            if (len > 0u) memcpy(buf, a->bytes + start, len);
            buf[len] = '\0';
            *out_buf = buf;
            if (out_len) *out_len = len;
            return true;
        }
        len++;
    }
    if (has_max && len == max_n) {
        char *buf = (char *)malloc(len + 1u);
        if (!buf) abort();
        if (len > 0u) memcpy(buf, a->bytes + start, len);
        buf[len] = '\0';
        *out_buf = buf;
        if (out_len) *out_len = len;
        return true;
    }
    pir_interp_fail(it, PIR_INTERP_UB, "unterminated C string (out-of-bounds)");
    return false;
}

static bool read_cstr(PirInterp *it, PirPtr p, char **out_buf, size_t *out_len) {
    return read_cstr_n(it, p, false, 0u, out_buf, out_len);
}

static bool shim_printf(PirInterp *it, const PirVal *args, uint32_t arg_count, int *out_written) {
    if (arg_count < 1u) {
        pir_interp_fail(it, PIR_INTERP_UB, "printf requires format string argument");
        return false;
    }
    char *fmt = NULL;
    if (!read_cstr(it, args[0].ptr, &fmt, NULL)) {
        return false;
    }
    int total = 0;
    uint32_t ai = 1u;
    for (const char *s = fmt; *s != '\0'; ++s) {
        if (*s != '%') {
            putchar((unsigned char)*s);
            total++;
            continue;
        }
        s++;
        if (*s == '\0') break;
        if (*s == '%') {
            putchar('%');
            total++;
            continue;
        }
        /* Capture optional flags/width/precision/length into small format buffer. */
        bool flag_minus = false, flag_plus = false, flag_space = false;
        bool flag_hash = false, flag_zero = false;
        while (*s) {
            if (*s == '-')      { flag_minus = true; s++; }
            else if (*s == '+') { flag_plus  = true; s++; }
            else if (*s == ' ') { flag_space = true; s++; }
            else if (*s == '#') { flag_hash  = true; s++; }
            else if (*s == '0') { flag_zero  = true; s++; }
            else break;
        }
        bool has_width = false;
        uint32_t width_val = 0u;
        if (*s == '*') {
            s++;
            if (ai >= arg_count) {
                free(fmt);
                pir_interp_fail(it, PIR_INTERP_UB, "printf missing dynamic width argument");
                return false;
            }
            int32_t wv = 0;
            uint32_t w_rem = shim_printf_min_rem_args(it, s, true);
            if (it->target && it->target->caps.max_int_bits == 16u &&
                arg_count >= ai + 2u + w_rem &&
                args[ai].ty.kind == PIR_TYPE_SCALAR && args[ai].ty.u.scalar == PIR_SCALAR_I16 &&
                args[ai + 1u].ty.kind == PIR_TYPE_SCALAR && args[ai + 1u].ty.u.scalar == PIR_SCALAR_I16) {
                wv = (int32_t)shim_pair_u32(it, &args[ai], &args[ai + 1u]);
                ai += 2u;
            } else if (args[ai].ty.kind == PIR_TYPE_SCALAR && args[ai].ty.u.scalar == PIR_SCALAR_I16) {
                wv = (int32_t)(int16_t)pir_val_get_u64(&args[ai++]);
            } else {
                wv = (int32_t)pir_val_get_u64(&args[ai++]);
            }
            if (wv < 0) {
                flag_minus = true;
                uint64_t mag = (uint64_t)(-(int64_t)wv);
                if (mag > 65536u) {
                    free(fmt);
                    pir_interp_fail(it, PIR_INTERP_UB, "printf format width too large");
                    return false;
                }
                width_val = (uint32_t)mag;
            } else {
                if ((uint32_t)wv > 65536u) {
                    free(fmt);
                    pir_interp_fail(it, PIR_INTERP_UB, "printf format width too large");
                    return false;
                }
                width_val = (uint32_t)wv;
            }
            has_width = true;
        } else {
            while (*s >= '0' && *s <= '9') {
                has_width = true;
                width_val = width_val * 10u + (uint32_t)(*s - '0');
                if (width_val > 65536u) {
                    free(fmt);
                    pir_interp_fail(it, PIR_INTERP_UB, "printf format width too large");
                    return false;
                }
                s++;
            }
        }
        bool has_prec = false;
        uint32_t prec_val = 0u;
        if (*s == '.') {
            s++;
            if (*s == '*') {
                s++;
                if (ai >= arg_count) {
                    free(fmt);
                    pir_interp_fail(it, PIR_INTERP_UB, "printf missing dynamic precision argument");
                    return false;
                }
                int32_t pv = 0;
                uint32_t p_rem = shim_printf_min_rem_args(it, s, true);
                if (it->target && it->target->caps.max_int_bits == 16u &&
                    arg_count >= ai + 2u + p_rem &&
                    args[ai].ty.kind == PIR_TYPE_SCALAR && args[ai].ty.u.scalar == PIR_SCALAR_I16 &&
                    args[ai + 1u].ty.kind == PIR_TYPE_SCALAR && args[ai + 1u].ty.u.scalar == PIR_SCALAR_I16) {
                    pv = (int32_t)shim_pair_u32(it, &args[ai], &args[ai + 1u]);
                    ai += 2u;
                } else if (args[ai].ty.kind == PIR_TYPE_SCALAR && args[ai].ty.u.scalar == PIR_SCALAR_I16) {
                    pv = (int32_t)(int16_t)pir_val_get_u64(&args[ai++]);
                } else {
                    pv = (int32_t)pir_val_get_u64(&args[ai++]);
                }
                if (pv >= 0) {
                    if ((uint32_t)pv > 65536u) {
                        free(fmt);
                        pir_interp_fail(it, PIR_INTERP_UB, "printf format precision too large");
                        return false;
                    }
                    has_prec = true;
                    prec_val = (uint32_t)pv;
                }
            } else {
                has_prec = true;
                while (*s >= '0' && *s <= '9') {
                    prec_val = prec_val * 10u + (uint32_t)(*s - '0');
                    if (prec_val > 65536u) {
                        free(fmt);
                        pir_interp_fail(it, PIR_INTERP_UB, "printf format precision too large");
                        return false;
                    }
                    s++;
                }
            }
        }
        enum { LEN_NONE = 0, LEN_HH, LEN_H, LEN_L, LEN_LL, LEN_Z, LEN_T, LEN_J } lmod = LEN_NONE;
        if (*s == 'h') {
            s++;
            if (*s == 'h') { lmod = LEN_HH; s++; }
            else lmod = LEN_H;
        } else if (*s == 'l') {
            s++;
            if (*s == 'l') { lmod = LEN_LL; s++; }
            else lmod = LEN_L;
        } else if (*s == 'z') {
            lmod = LEN_Z; s++;
        } else if (*s == 't') {
            lmod = LEN_T; s++;
        } else if (*s == 'j') {
            lmod = LEN_J; s++;
        }
        char spec = *s;
        if (spec == '\0') break;
        if (ai >= arg_count) {
            free(fmt);
            pir_interp_fail(it, PIR_INTERP_UB, "printf missing argument for '%%%c'", spec);
            return false;
        }
        const PirVal *av = &args[ai++];
        bool long_is_64 = (it->ptr_bytes >= 8u && (!it->target || !pir_os_is_win_abi(it->target->os)));
        bool is_64 = (lmod == LEN_LL || lmod == LEN_J ||
                      (lmod == LEN_L && long_is_64) ||
                      ((lmod == LEN_Z || lmod == LEN_T) && it->ptr_bytes >= 8u));
        uint32_t rem_min = shim_printf_min_rem_args(it, s + 1, false);
        bool is_32_on_16 = (!is_64 && lmod != LEN_HH && lmod != LEN_H &&
                            !(it->ptr_bytes == 2u && (lmod == LEN_Z || lmod == LEN_T)) &&
                            it->target && it->target->caps.max_int_bits == 16u &&
                            av->ty.kind == PIR_TYPE_SCALAR && av->ty.u.scalar == PIR_SCALAR_I16 &&
                            arg_count >= ai + 1u + rem_min &&
                            args[ai].ty.kind == PIR_TYPE_SCALAR && args[ai].ty.u.scalar == PIR_SCALAR_I16);
        bool split_64_32 = (is_64 && it->target && it->target->caps.max_int_bits == 32u &&
                            av->ty.kind == PIR_TYPE_SCALAR && av->ty.u.scalar == PIR_SCALAR_I32 &&
                            ai < arg_count &&
                            args[ai].ty.kind == PIR_TYPE_SCALAR && args[ai].ty.u.scalar == PIR_SCALAR_I32);
        bool split_64_16 = (is_64 && it->target && it->target->caps.max_int_bits == 16u &&
                            av->ty.kind == PIR_TYPE_SCALAR && av->ty.u.scalar == PIR_SCALAR_I16 &&
                            ai + 2u < arg_count);
        bool split_val = false;
        uint64_t split_64_val = 0u;
        if (split_64_32) {
            uint64_t u0 = (uint32_t)pir_val_get_u64(av);
            uint64_t u1 = (uint32_t)pir_val_get_u64(&args[ai++]);
            split_64_val = (it->target && it->target->is_big_endian)
                           ? ((u0 << 32u) | u1) : (u0 | (u1 << 32u));
            split_val = true;
        } else if (split_64_16) {
            uint64_t w0 = (uint16_t)pir_val_get_u64(av);
            uint64_t w1 = (uint16_t)pir_val_get_u64(&args[ai++]);
            uint64_t w2 = (uint16_t)pir_val_get_u64(&args[ai++]);
            uint64_t w3 = (uint16_t)pir_val_get_u64(&args[ai++]);
            split_64_val = (it->target && it->target->is_big_endian)
                           ? ((w0 << 48u) | (w1 << 32u) | (w2 << 16u) | w3)
                           : (w0 | (w1 << 16u) | (w2 << 32u) | (w3 << 48u));
            split_val = true;
        } else if (is_32_on_16 && (spec == 'd' || spec == 'i' || spec == 'u' ||
                                   spec == 'o' || spec == 'x' || spec == 'X' || spec == 'c')) {
            uint32_t w0 = (uint16_t)pir_val_get_u64(av);
            uint32_t w1 = (uint16_t)pir_val_get_u64(&args[ai++]);
            split_64_val = (uint64_t)((it->target && it->target->is_big_endian)
                                      ? ((w0 << 16u) | w1) : (w0 | (w1 << 16u)));
            split_val = true;
        }
        bool is_16 = (lmod == LEN_H ||
                      (it->ptr_bytes == 2u && (lmod == LEN_Z || lmod == LEN_T)) ||
                      (!split_val && !is_64 && lmod != LEN_HH &&
                       av->ty.kind == PIR_TYPE_SCALAR && av->ty.u.scalar == PIR_SCALAR_I16));
        char fbuf[48];
        size_t fl = 0u;
        fbuf[fl++] = '%';
        switch (spec) {
            case 'd': case 'i': {
                int64_t sv = 0;
                uint64_t raw = split_val ? split_64_val : pir_val_get_u64(av);
                if (lmod == LEN_HH)     sv = (int64_t)(int8_t)raw;
                else if (is_16)         sv = (int64_t)(int16_t)raw;
                else if (is_64)         sv = (int64_t)raw;
                else                    sv = (int64_t)(int32_t)raw;
                if (flag_minus) fbuf[fl++] = '-';
                if (flag_plus)  fbuf[fl++] = '+';
                else if (flag_space) fbuf[fl++] = ' ';
                if (flag_zero && !flag_minus && !has_prec) fbuf[fl++] = '0';
                if (has_width) fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, "%u", width_val);
                if (has_prec)  fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, ".%u", prec_val);
                snprintf(fbuf + fl, sizeof(fbuf) - fl, "lld");
                total += printf(fbuf, (long long)sv);
                break;
            }
            case 'u': case 'o': case 'x': case 'X': {
                uint64_t uv = split_val ? split_64_val : pir_val_get_u64(av);
                if (lmod == LEN_HH)     uv = (uint8_t)uv;
                else if (is_16)         uv = (uint16_t)uv;
                else if (!is_64)        uv = (uint32_t)uv;
                if (flag_minus) fbuf[fl++] = '-';
                if (flag_hash && spec != 'u') fbuf[fl++] = '#';
                if (flag_zero && !flag_minus && !has_prec) fbuf[fl++] = '0';
                if (has_width) fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, "%u", width_val);
                if (has_prec)  fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, ".%u", prec_val);
                snprintf(fbuf + fl, sizeof(fbuf) - fl, "ll%c", spec);
                total += printf(fbuf, (unsigned long long)uv);
                break;
            }
            case 'c': {
                int ch = (int)(unsigned char)(split_val ? split_64_val : pir_val_get_u64(av));
                if (flag_minus) fbuf[fl++] = '-';
                if (has_width) fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, "%u", width_val);
                fbuf[fl++] = 'c'; fbuf[fl] = '\0';
                total += printf(fbuf, ch);
                break;
            }
            case 's': {
                char *str = NULL;
                if (!read_cstr_n(it, av->ptr, has_prec, (size_t)prec_val, &str, NULL)) {
                    free(fmt);
                    return false;
                }
                if (flag_minus) fbuf[fl++] = '-';
                if (has_width) fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, "%u", width_val);
                if (has_prec)  fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, ".%u", prec_val);
                fbuf[fl++] = 's'; fbuf[fl] = '\0';
                total += printf(fbuf, str);
                free(str);
                break;
            }
            case 'p': {
                uint64_t addr = pir_interp_ptr_to_int(it, av->ptr);
                char pbuf[32];
                snprintf(pbuf, sizeof(pbuf), "0x%" PRIx64, addr);
                if (flag_minus) fbuf[fl++] = '-';
                if (has_width) fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, "%u", width_val);
                fbuf[fl++] = 's'; fbuf[fl] = '\0';
                total += printf(fbuf, pbuf);
                break;
            }
            case 'f': case 'F': case 'g': case 'G': case 'e': case 'E': case 'a': case 'A': {
                double dv = 0.0;
                if (av->ty.kind == PIR_TYPE_SCALAR && av->ty.u.scalar == PIR_SCALAR_F32) {
                    float fv = 0.0f;
                    memcpy(&fv, av->bytes, sizeof(fv));
                    dv = (double)fv;
                } else if (av->ty.kind == PIR_TYPE_SCALAR && av->ty.u.scalar == PIR_SCALAR_I16 &&
                           it->target && it->target->caps.max_int_bits == 16u && ai + 2u < arg_count) {
                    uint64_t w0 = (uint16_t)pir_val_get_u64(av);
                    uint64_t w1 = (uint16_t)pir_val_get_u64(&args[ai++]);
                    uint64_t w2 = (uint16_t)pir_val_get_u64(&args[ai++]);
                    uint64_t w3 = (uint16_t)pir_val_get_u64(&args[ai++]);
                    uint64_t bits = (it->target && it->target->is_big_endian)
                                    ? ((w0 << 48u) | (w1 << 32u) | (w2 << 16u) | w3)
                                    : (w0 | (w1 << 16u) | (w2 << 32u) | (w3 << 48u));
                    memcpy(&dv, &bits, sizeof(dv));
                } else if (av->ty.kind == PIR_TYPE_SCALAR && av->ty.u.scalar == PIR_SCALAR_I32 &&
                           it->target && it->target->caps.max_int_bits == 32u && ai < arg_count) {
                    uint64_t u0 = (uint32_t)pir_val_get_u64(av);
                    uint64_t u1 = (uint32_t)pir_val_get_u64(&args[ai++]);
                    uint64_t bits = (it->target && it->target->is_big_endian)
                                    ? ((u0 << 32u) | u1) : (u0 | (u1 << 32u));
                    memcpy(&dv, &bits, sizeof(dv));
                } else {
                    memcpy(&dv, av->bytes, sizeof(dv));
                }
                if (flag_minus) fbuf[fl++] = '-';
                if (flag_plus)  fbuf[fl++] = '+';
                else if (flag_space) fbuf[fl++] = ' ';
                if (flag_hash)  fbuf[fl++] = '#';
                if (flag_zero && !flag_minus) fbuf[fl++] = '0';
                if (has_width) fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, "%u", width_val);
                if (has_prec)  fl += (size_t)snprintf(fbuf + fl, sizeof(fbuf) - fl, ".%u", prec_val);
                fbuf[fl++] = spec; fbuf[fl] = '\0';
                total += printf(fbuf, dv);
                break;
            }
            default:
                free(fmt);
                pir_interp_fail(it, PIR_INTERP_ERR, "unsupported printf specifier '%%%c'", spec);
                return false;
        }
    }
    fflush(stdout);
    free(fmt);
    *out_written = total;
    return true;
}

/* Portable unsigned 128-bit division/remainder (binary long division). */
static void u128_divmod(uint64_t a_lo, uint64_t a_hi, uint64_t b_lo, uint64_t b_hi,
                        uint64_t *q_lo, uint64_t *q_hi, uint64_t *r_lo, uint64_t *r_hi) {
    uint64_t ql = 0u, qh = 0u, rl = 0u, rh = 0u;
    for (int bit = 127; bit >= 0; --bit) {
        /* r <<= 1 */
        rh = (rh << 1u) | (rl >> 63u);
        rl <<= 1u;
        uint64_t abit = (bit >= 64) ? ((a_hi >> (unsigned)(bit - 64)) & 1u)
                                    : ((a_lo >> (unsigned)bit) & 1u);
        rl |= abit;
        /* if r >= b */
        if (rh > b_hi || (rh == b_hi && rl >= b_lo)) {
            uint64_t borrow = (rl < b_lo) ? 1u : 0u;
            rl -= b_lo;
            rh = rh - b_hi - borrow;
            if (bit >= 64) qh |= (uint64_t)1u << (unsigned)(bit - 64);
            else           ql |= (uint64_t)1u << (unsigned)bit;
        }
    }
    *q_lo = ql; *q_hi = qh;
    *r_lo = rl; *r_hi = rh;
}

static void i128_neg(uint64_t *lo, uint64_t *hi) {
    uint64_t nlo = ~(*lo) + 1u;
    uint64_t carry = (nlo == 0u) ? 1u : 0u;
    *lo = nlo;
    *hi = ~(*hi) + carry;
}

static bool shim_is_be(const PirInterp *it) {
    return it->target && it->target->is_big_endian;
}

static uint32_t shim_max_int_bits(const PirInterp *it) {
    return (it->target && it->target->caps.max_int_bits > 0u) ? it->target->caps.max_int_bits : 64u;
}

static uint32_t shim_pair_u32(const PirInterp *it, const PirVal *a, const PirVal *b) {
    uint32_t u0 = (uint16_t)pir_val_get_u64(a);
    uint32_t u1 = (uint16_t)pir_val_get_u64(b);
    return shim_is_be(it) ? ((u0 << 16u) | u1) : (u0 | (u1 << 16u));
}

static uint64_t shim_pair_u64(const PirInterp *it, const PirVal *a, const PirVal *b) {
    uint64_t u0 = (uint32_t)pir_val_get_u64(a);
    uint64_t u1 = (uint32_t)pir_val_get_u64(b);
    return shim_is_be(it) ? ((u0 << 32u) | u1) : (u0 | (u1 << 32u));
}

static uint64_t shim_quad16_u64(const PirInterp *it, const PirVal *a) {
    uint64_t w0 = (uint16_t)pir_val_get_u64(&a[0]);
    uint64_t w1 = (uint16_t)pir_val_get_u64(&a[1]);
    uint64_t w2 = (uint16_t)pir_val_get_u64(&a[2]);
    uint64_t w3 = (uint16_t)pir_val_get_u64(&a[3]);
    if (shim_is_be(it)) {
        return (w0 << 48u) | (w1 << 32u) | (w2 << 16u) | w3;
    }
    return w0 | (w1 << 16u) | (w2 << 32u) | (w3 << 48u);
}

static void shim_encode_u32(const PirInterp *it, uint8_t *buf, uint32_t v) {
    if (shim_is_be(it)) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            buf[i] = (uint8_t)((v >> ((3u - i) * 8u)) & 0xFFu);
        }
    } else {
        memcpy(buf, &v, 4u);
    }
}

static uint32_t shim_decode_u32(const PirInterp *it, const uint8_t *buf) {
    if (shim_is_be(it)) {
        uint32_t v = 0u;
        for (uint32_t i = 0u; i < 4u; ++i) {
            v = (v << 8u) | (uint32_t)buf[i];
        }
        return v;
    }
    uint32_t v = 0u;
    memcpy(&v, buf, 4u);
    return v;
}

static void shim_encode_u64(const PirInterp *it, uint8_t *buf, uint64_t v) {
    if (shim_is_be(it)) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            buf[i] = (uint8_t)((v >> ((7u - i) * 8u)) & 0xFFu);
        }
    } else {
        memcpy(buf, &v, 8u);
    }
}

static uint64_t shim_decode_u64(const PirInterp *it, const uint8_t *buf) {
    if (shim_is_be(it)) {
        uint64_t v = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            v = (v << 8u) | (uint64_t)buf[i];
        }
        return v;
    }
    uint64_t v = 0u;
    memcpy(&v, buf, 8u);
    return v;
}

static void shim_return_ptr(PirPtr p, PirVal *out_rets, uint32_t out_ret_cap) {
    if (!out_rets || out_ret_cap == 0u) return;
    out_rets[0].ptr = p;
}

static void shim_return_u32(const PirTargetSpec *target, uint32_t val,
                            PirVal *out_rets, uint32_t out_ret_cap) {
    if (!out_rets || out_ret_cap == 0u) return;
    if (out_ret_cap >= 2u) {
        bool be = (target && target->is_big_endian);
        PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
        uint16_t lo = (uint16_t)(val & 0xFFFFu);
        uint16_t hi = (uint16_t)(val >> 16u);
        pir_val_set_u64(&out_rets[0], t16, (uint64_t)(be ? hi : lo));
        pir_val_set_u64(&out_rets[1], t16, (uint64_t)(be ? lo : hi));
    } else {
        PirType ty = (out_rets[0].ty.kind == PIR_TYPE_SCALAR &&
                      out_rets[0].ty.u.scalar != PIR_SCALAR_VOID)
                     ? out_rets[0].ty : pir_type_scalar(PIR_SCALAR_I32);
        pir_val_set_u64(&out_rets[0], ty, (uint64_t)val);
    }
}

static void shim_return_u64(const PirTargetSpec *target, uint64_t val,
                            PirVal *out_rets, uint32_t out_ret_cap) {
    if (!out_rets || out_ret_cap == 0u) return;
    bool be = (target && target->is_big_endian);
    if (out_ret_cap == 4u) {
        PirType t16 = pir_type_scalar(PIR_SCALAR_I16);
        uint16_t w0 = (uint16_t)(val & 0xFFFFu);
        uint16_t w1 = (uint16_t)((val >> 16u) & 0xFFFFu);
        uint16_t w2 = (uint16_t)((val >> 32u) & 0xFFFFu);
        uint16_t w3 = (uint16_t)((val >> 48u) & 0xFFFFu);
        pir_val_set_u64(&out_rets[0], t16, (uint64_t)(be ? w3 : w0));
        pir_val_set_u64(&out_rets[1], t16, (uint64_t)(be ? w2 : w1));
        pir_val_set_u64(&out_rets[2], t16, (uint64_t)(be ? w1 : w2));
        pir_val_set_u64(&out_rets[3], t16, (uint64_t)(be ? w0 : w3));
    } else if (out_ret_cap == 2u) {
        PirType t32 = pir_type_scalar(PIR_SCALAR_I32);
        uint32_t lo = (uint32_t)(val & 0xFFFFFFFFu);
        uint32_t hi = (uint32_t)(val >> 32u);
        pir_val_set_u64(&out_rets[0], t32, (uint64_t)(be ? hi : lo));
        pir_val_set_u64(&out_rets[1], t32, (uint64_t)(be ? lo : hi));
    } else {
        PirType ty = (out_rets[0].ty.kind == PIR_TYPE_SCALAR &&
                      out_rets[0].ty.u.scalar != PIR_SCALAR_VOID)
                     ? out_rets[0].ty : pir_type_scalar(PIR_SCALAR_I64);
        pir_val_set_u64(&out_rets[0], ty, val);
    }
}

static bool shim_read_int_arg(const PirInterp *it, const PirVal *args, uint32_t arg_count,
                              uint32_t *idx, uint32_t bits, uint64_t *out_v) {
    uint32_t mib = shim_max_int_bits(it);
    if (bits <= mib) {
        if (*idx >= arg_count) return false;
        *out_v = pir_val_get_u64(&args[(*idx)++]);
        return true;
    }
    if (bits == 32u && mib == 16u) {
        if (*idx + 2u > arg_count) return false;
        *out_v = (uint64_t)shim_pair_u32(it, &args[*idx], &args[*idx + 1u]);
        *idx += 2u;
        return true;
    }
    if (bits == 64u && mib == 32u) {
        if (*idx + 2u > arg_count) return false;
        *out_v = shim_pair_u64(it, &args[*idx], &args[*idx + 1u]);
        *idx += 2u;
        return true;
    }
    if (bits == 64u && mib == 16u) {
        if (*idx + 4u > arg_count) return false;
        *out_v = shim_quad16_u64(it, &args[*idx]);
        *idx += 4u;
        return true;
    }
    return false;
}

/* Soft-float helper shims (__addsf3 .. __pir_fcmp_df). */
static bool shim_try_soft_float(PirInterp *it, const char *name,
                                const PirVal *args, uint32_t arg_count,
                                PirType ret_ty, PirVal *out_rets, uint32_t out_ret_cap) {
    if (strcmp(name, "__pir_fcmp_sf") == 0) {
        uint32_t idx = 0u;
        uint64_t ab = 0u, bb = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &ab) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 32u, &bb)) {
            pir_interp_fail(it, PIR_INTERP_ERR, "__pir_fcmp_sf arity");
            return true;
        }
        uint32_t au = (uint32_t)ab, bu = (uint32_t)bb;
        float fa = 0.0f, fb = 0.0f;
        memcpy(&fa, &au, 4u); memcpy(&fb, &bu, 4u);
        uint8_t r = (isnan(fa) || isnan(fb)) ? 2u : (fa < fb ? (uint8_t)0xFFu : (fa > fb ? 1u : 0u));
        if (out_rets && out_ret_cap > 0u) pir_val_set_u64(&out_rets[0], ret_ty, r);
        return true;
    }
    if (strcmp(name, "__pir_fcmp_df") == 0) {
        uint32_t idx = 0u;
        uint64_t ab = 0u, bb = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &ab) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 64u, &bb)) {
            pir_interp_fail(it, PIR_INTERP_ERR, "__pir_fcmp_df arity");
            return true;
        }
        double da = 0.0, db = 0.0;
        memcpy(&da, &ab, 8u); memcpy(&db, &bb, 8u);
        uint8_t r = (isnan(da) || isnan(db)) ? 2u : (da < db ? (uint8_t)0xFFu : (da > db ? 1u : 0u));
        if (out_rets && out_ret_cap > 0u) pir_val_set_u64(&out_rets[0], ret_ty, r);
        return true;
    }
    if (strcmp(name, "__addsf3") == 0 || strcmp(name, "__subsf3") == 0 ||
        strcmp(name, "__mulsf3") == 0 || strcmp(name, "__divsf3") == 0) {
        uint32_t idx = 0u;
        uint64_t ab = 0u, bb = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &ab) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 32u, &bb)) {
            pir_interp_fail(it, PIR_INTERP_ERR, "%s arity", name);
            return true;
        }
        uint32_t au = (uint32_t)ab, bu = (uint32_t)bb, ru = 0u;
        float fa = 0.0f, fb = 0.0f, fr = 0.0f;
        memcpy(&fa, &au, 4u); memcpy(&fb, &bu, 4u);
        if (name[2] == 'a')      fr = fa + fb;
        else if (name[2] == 's') fr = fa - fb;
        else if (name[2] == 'm') fr = fa * fb;
        else                     fr = fa / fb;
        memcpy(&ru, &fr, 4u);
        shim_return_u32(it->target, ru, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "__adddf3") == 0 || strcmp(name, "__subdf3") == 0 ||
        strcmp(name, "__muldf3") == 0 || strcmp(name, "__divdf3") == 0) {
        uint32_t idx = 0u;
        uint64_t ab = 0u, bb = 0u, ru = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &ab) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 64u, &bb)) {
            pir_interp_fail(it, PIR_INTERP_ERR, "%s arity", name);
            return true;
        }
        double da = 0.0, db = 0.0, dr = 0.0;
        memcpy(&da, &ab, 8u); memcpy(&db, &bb, 8u);
        if (name[2] == 'a')      dr = da + db;
        else if (name[2] == 's') dr = da - db;
        else if (name[2] == 'm') dr = da * db;
        else                     dr = da / db;
        memcpy(&ru, &dr, 8u);
        shim_return_u64(it->target, ru, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "__extendsfdf2") == 0) {
        uint32_t idx = 0u;
        uint64_t ab = 0u, ru = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &ab)) {
            pir_interp_fail(it, PIR_INTERP_ERR, "__extendsfdf2 arity");
            return true;
        }
        uint32_t au = (uint32_t)ab;
        float fa = 0.0f; memcpy(&fa, &au, 4u);
        double dr = (double)fa; memcpy(&ru, &dr, 8u);
        shim_return_u64(it->target, ru, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "__truncdfsf2") == 0) {
        uint32_t idx = 0u;
        uint64_t ab = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &ab)) {
            pir_interp_fail(it, PIR_INTERP_ERR, "__truncdfsf2 arity");
            return true;
        }
        double da = 0.0; memcpy(&da, &ab, 8u);
        float fr = (float)da; uint32_t ru = 0u; memcpy(&ru, &fr, 4u);
        shim_return_u32(it->target, ru, out_rets, out_ret_cap);
        return true;
    }
    if (strncmp(name, "__float", 7) == 0) {
        const char *s = name + 7;
        bool is_u = (strncmp(s, "un", 2) == 0);
        if (is_u) s += 2;
        uint32_t src_bits = (strncmp(s, "si", 2) == 0) ? 32u
                          : (strncmp(s, "di", 2) == 0 ? 64u : 0u);
        bool dst_f32 = (src_bits != 0u && strcmp(s + 2, "sf") == 0);
        bool dst_f64 = (src_bits != 0u && strcmp(s + 2, "df") == 0);
        if (dst_f32 || dst_f64) {
            uint32_t idx = 0u;
            uint64_t ab = 0u;
            if (!shim_read_int_arg(it, args, arg_count, &idx, src_bits, &ab)) {
                pir_interp_fail(it, PIR_INTERP_ERR, "%s arity", name);
                return true;
            }
            if (dst_f32) {
                float fr = (src_bits == 32u)
                           ? (is_u ? (float)(uint32_t)ab : (float)(int32_t)(uint32_t)ab)
                           : (is_u ? (float)ab           : (float)(int64_t)ab);
                uint32_t ru = 0u; memcpy(&ru, &fr, 4u);
                shim_return_u32(it->target, ru, out_rets, out_ret_cap);
            } else {
                double dr = (src_bits == 32u)
                            ? (is_u ? (double)(uint32_t)ab : (double)(int32_t)(uint32_t)ab)
                            : (is_u ? (double)ab           : (double)(int64_t)ab);
                uint64_t ru = 0u; memcpy(&ru, &dr, 8u);
                shim_return_u64(it->target, ru, out_rets, out_ret_cap);
            }
            return true;
        }
    }
    if (strncmp(name, "__fix", 5) == 0) {
        const char *s = name + 5;
        bool is_u = (strncmp(s, "uns", 3) == 0);
        if (is_u) s += 3;
        bool src_f32 = (strncmp(s, "sf", 2) == 0);
        bool src_f64 = (strncmp(s, "df", 2) == 0);
        uint32_t dst_bits = ((src_f32 || src_f64) && strcmp(s + 2, "si") == 0) ? 32u
                          : (((src_f32 || src_f64) && strcmp(s + 2, "di") == 0) ? 64u : 0u);
        if (dst_bits != 0u) {
            uint32_t idx = 0u;
            uint64_t ab = 0u;
            if (!shim_read_int_arg(it, args, arg_count, &idx, src_f64 ? 64u : 32u, &ab)) {
                pir_interp_fail(it, PIR_INTERP_ERR, "%s arity", name);
                return true;
            }
            double da = 0.0;
            if (src_f64) {
                memcpy(&da, &ab, 8u);
            } else {
                uint32_t au = (uint32_t)ab;
                float fa = 0.0f; memcpy(&fa, &au, 4u);
                da = (double)fa;
            }
            uint64_t ru = 0u;
            if (dst_bits == 32u) {
                ru = is_u
                     ? ((isnan(da) || da < 0.0) ? 0u : (da >= 4294967296.0 ? UINT32_MAX : (uint32_t)da))
                     : (isnan(da) ? 0u : (da <= -2147483648.0 ? (uint32_t)INT32_MIN : (da >= 2147483648.0 ? (uint32_t)INT32_MAX : (uint32_t)(int32_t)da)));
                shim_return_u32(it->target, (uint32_t)ru, out_rets, out_ret_cap);
            } else {
                ru = is_u
                     ? ((isnan(da) || da < 0.0) ? 0u : (da >= 18446744073709551616.0 ? UINT64_MAX : (uint64_t)da))
                     : (isnan(da) ? 0u : (da <= -9223372036854775808.0 ? (uint64_t)INT64_MIN : (da >= 9223372036854775808.0 ? (uint64_t)INT64_MAX : (uint64_t)(int64_t)da)));
                shim_return_u64(it->target, ru, out_rets, out_ret_cap);
            }
            return true;
        }
    }
    return false;
}

/* 16-bit div/rem helper shim (targets without hardware div). */
static bool shim_hi3(PirInterp *it, const char *name, const PirVal *args, uint32_t arg_count,
                     PirType ret_ty, PirVal *out_rets, uint32_t out_ret_cap) {
    if (arg_count != 2u) {
        pir_interp_fail(it, PIR_INTERP_ERR, "%s expects 2 args", name);
        return false;
    }
    uint16_t a = (uint16_t)pir_val_get_u64(&args[0]);
    uint16_t b = (uint16_t)pir_val_get_u64(&args[1]);
    if (b == 0u) {
        pir_interp_fail(it, PIR_INTERP_TRAP, "16-bit division by zero in %s", name);
        return false;
    }
    uint16_t res = 0u;
    if (strcmp(name, "__divhi3") == 0) {
        if ((int16_t)a == INT16_MIN && (int16_t)b == -1) res = (uint16_t)INT16_MIN;
        else res = (uint16_t)((int16_t)a / (int16_t)b);
    } else if (strcmp(name, "__modhi3") == 0) {
        if ((int16_t)a == INT16_MIN && (int16_t)b == -1) res = 0u;
        else res = (uint16_t)((int16_t)a % (int16_t)b);
    } else if (strcmp(name, "__udivhi3") == 0) {
        res = (uint16_t)(a / b);
    } else {
        res = (uint16_t)(a % b);
    }
    if (out_rets && out_ret_cap > 0u) pir_val_set_u64(&out_rets[0], ret_ty, res);
    return true;
}

/* 32-bit div/rem helper shim (16-bit targets: (a0, a1, b0, b1) : (i16, i16), or 32-bit: (a, b) : i32). */
static bool shim_si3(PirInterp *it, const char *name, const PirVal *args, uint32_t arg_count,
                     PirVal *out_rets, uint32_t out_ret_cap) {
    if (arg_count != 4u && arg_count != 2u) {
        pir_interp_fail(it, PIR_INTERP_ERR, "%s expects 4 or 2 args", name);
        return false;
    }
    uint32_t a = (arg_count == 4u) ? shim_pair_u32(it, &args[0], &args[1]) : (uint32_t)pir_val_get_u64(&args[0]);
    uint32_t b = (arg_count == 4u) ? shim_pair_u32(it, &args[2], &args[3]) : (uint32_t)pir_val_get_u64(&args[1]);
    if (b == 0u) {
        pir_interp_fail(it, PIR_INTERP_TRAP, "32-bit division by zero in %s", name);
        return false;
    }
    uint32_t res = 0u;
    if (strcmp(name, "__divsi3") == 0) {
        if ((int32_t)a == INT32_MIN && (int32_t)b == -1) res = (uint32_t)INT32_MIN;
        else res = (uint32_t)((int32_t)a / (int32_t)b);
    } else if (strcmp(name, "__modsi3") == 0) {
        if ((int32_t)a == INT32_MIN && (int32_t)b == -1) res = 0u;
        else res = (uint32_t)((int32_t)a % (int32_t)b);
    } else if (strcmp(name, "__udivsi3") == 0) {
        res = a / b;
    } else {
        res = a % b;
    }
    shim_return_u32(it->target, res, out_rets, out_ret_cap);
    return true;
}

/* 64-bit div/rem helper shim (32-bit: 4xi32 -> (i32, i32), or 16-bit: 8xi16 -> 4xi16). */
static bool shim_di3(PirInterp *it, const char *name, const PirVal *args, uint32_t arg_count,
                     PirVal *out_rets, uint32_t out_ret_cap) {
    if (arg_count != 4u && arg_count != 8u) {
        pir_interp_fail(it, PIR_INTERP_ERR, "%s expects 4 or 8 args", name);
        return false;
    }
    uint64_t a = (arg_count == 4u) ? shim_pair_u64(it, &args[0], &args[1]) : shim_quad16_u64(it, &args[0]);
    uint64_t b = (arg_count == 4u) ? shim_pair_u64(it, &args[2], &args[3]) : shim_quad16_u64(it, &args[4]);
    if (b == 0u) {
        pir_interp_fail(it, PIR_INTERP_TRAP, "64-bit division by zero in %s", name);
        return false;
    }
    uint64_t res = 0u;
    if (strcmp(name, "__divdi3") == 0) {
        if ((int64_t)a == INT64_MIN && (int64_t)b == -1) res = (uint64_t)INT64_MIN;
        else res = (uint64_t)((int64_t)a / (int64_t)b);
    } else if (strcmp(name, "__moddi3") == 0) {
        if ((int64_t)a == INT64_MIN && (int64_t)b == -1) res = 0u;
        else res = (uint64_t)((int64_t)a % (int64_t)b);
    } else if (strcmp(name, "__udivdi3") == 0) {
        res = a / b;
    } else {
        res = a % b;
    }
    shim_return_u64(it->target, res, out_rets, out_ret_cap);
    return true;
}

/* 128-bit div/rem helper shim: expects (out_ptr, a_lo, a_hi, b_lo, b_hi) writing 16B result. */
static bool shim_ti3(PirInterp *it, const char *name, const PirVal *args, uint32_t arg_count) {
    if (arg_count != 5u && arg_count != 9u && arg_count != 17u) {
        pir_interp_fail(it, PIR_INTERP_ERR, "%s expects 5, 9, or 17 args", name);
        return false;
    }
    PirPtr out_p  = args[0].ptr;
    uint64_t a_lo = 0u, a_hi = 0u, b_lo = 0u, b_hi = 0u;
    if (arg_count == 5u) {
        a_lo = pir_val_get_u64(&args[1]);
        a_hi = pir_val_get_u64(&args[2]);
        b_lo = pir_val_get_u64(&args[3]);
        b_hi = pir_val_get_u64(&args[4]);
    } else if (arg_count == 9u) {
        a_lo = shim_pair_u64(it, &args[1], &args[2]);
        a_hi = shim_pair_u64(it, &args[3], &args[4]);
        b_lo = shim_pair_u64(it, &args[5], &args[6]);
        b_hi = shim_pair_u64(it, &args[7], &args[8]);
    } else {
        a_lo = shim_quad16_u64(it, &args[1]);
        a_hi = shim_quad16_u64(it, &args[5]);
        b_lo = shim_quad16_u64(it, &args[9]);
        b_hi = shim_quad16_u64(it, &args[13]);
    }
    if (b_lo == 0u && b_hi == 0u) {
        pir_interp_fail(it, PIR_INTERP_TRAP, "128-bit division by zero in %s", name);
        return false;
    }
    bool is_signed = (strcmp(name, "__pir_divti3") == 0 || strcmp(name, "__pir_modti3") == 0);
    bool want_rem  = (strcmp(name, "__pir_modti3") == 0 || strcmp(name, "__pir_umodti3") == 0);
    bool neg_a = false, neg_b = false;
    if (is_signed) {
        if ((a_hi >> 63u) != 0u) { neg_a = true; i128_neg(&a_lo, &a_hi); }
        if ((b_hi >> 63u) != 0u) { neg_b = true; i128_neg(&b_lo, &b_hi); }
    }
    uint64_t ql = 0u, qh = 0u, rl = 0u, rh = 0u;
    u128_divmod(a_lo, a_hi, b_lo, b_hi, &ql, &qh, &rl, &rh);
    uint64_t res_lo = want_rem ? rl : ql;
    uint64_t res_hi = want_rem ? rh : qh;
    if (is_signed && (want_rem ? neg_a : (neg_a != neg_b))) {
        i128_neg(&res_lo, &res_hi);
    }
    uint8_t buf[16];
    if (shim_is_be(it)) {
        shim_encode_u64(it, buf, res_hi);
        shim_encode_u64(it, buf + 8u, res_lo);
    } else {
        memcpy(buf, &res_lo, 8u);
        memcpy(buf + 8u, &res_hi, 8u);
    }
    return pir_interp_mem_write(it, out_p, buf, 16u, 8u);
}

static int32_t interp_map_errno(int err) {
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

static void shim_heap_alloc(PirInterp *it, uint64_t sz, bool zero_init,
                            PirVal *out_rets, uint32_t out_ret_cap) {
    PirPtr p = { 0u, 0 };
    if (sz <= (UINT64_C(1) << 30)) {
        p.alloc_id = pir_interp_alloc_new(it, (size_t)sz, 16u, false, true, false, zero_init);
    }
    shim_return_ptr(p, out_rets, out_ret_cap);
}

static void shim_heap_free(PirInterp *it, PirPtr p, const char *fn_name) {
    if (pir_ptr_is_null(p)) return;
    if (p.alloc_id == 0u || p.alloc_id >= it->allocs.len) {
        pir_interp_fail(it, PIR_INTERP_UB, "%s of invalid pointer", fn_name);
        return;
    }
    PirAlloc *a = &it->allocs.data[p.alloc_id];
    if (!a->is_heap || p.offset != 0) {
        pir_interp_fail(it, PIR_INTERP_UB, "%s of non-heap or interior pointer", fn_name);
        return;
    }
    if (!a->alive) {
        pir_interp_fail(it, PIR_INTERP_UB, "double free detected in %s", fn_name);
        return;
    }
    a->alive = false;
}

static void shim_heap_realloc(PirInterp *it, PirPtr p, uint64_t new_sz_u64,
                              bool free_on_zero, const char *fn_name,
                              PirVal *out_rets, uint32_t out_ret_cap) {
    PirPtr null_ptr = { 0u, 0 };
    if (pir_ptr_is_null(p)) {
        if (free_on_zero && new_sz_u64 == 0u) {
            shim_return_ptr(null_ptr, out_rets, out_ret_cap);
            return;
        }
        uint64_t req = (!free_on_zero && new_sz_u64 == 0u) ? 1u : new_sz_u64;
        shim_heap_alloc(it, req, false, out_rets, out_ret_cap);
        return;
    }
    if (p.alloc_id == 0u || p.alloc_id >= it->allocs.len) {
        pir_interp_fail(it, PIR_INTERP_UB, "%s of invalid pointer", fn_name);
        return;
    }
    PirAlloc *old_a = &it->allocs.data[p.alloc_id];
    if (!old_a->is_heap || !old_a->alive || p.offset != 0) {
        pir_interp_fail(it, PIR_INTERP_UB, "%s of dead/non-heap/interior pointer", fn_name);
        return;
    }
    if (free_on_zero && new_sz_u64 == 0u) {
        old_a->alive = false;
        shim_return_ptr(null_ptr, out_rets, out_ret_cap);
        return;
    }
    if (new_sz_u64 > (UINT64_C(1) << 30)) {
        shim_return_ptr(null_ptr, out_rets, out_ret_cap);
        return;
    }
    size_t new_sz = (!free_on_zero && new_sz_u64 == 0u) ? 1u : (size_t)new_sz_u64;
    size_t old_sz = old_a->size;
    uint32_t new_id = pir_interp_alloc_new(it, new_sz, 16u, false, true, false, false);
    if (new_id == 0u) {
        /* Keep old allocation alive on allocation failure. */
        shim_return_ptr(null_ptr, out_rets, out_ret_cap);
        return;
    }
    PirPtr np = { new_id, 0 };
    size_t copy_sz = old_sz < new_sz ? old_sz : new_sz;
    if (copy_sz > 0u) {
        pir_interp_mem_copy(it, np, p, copy_sz, false);
    }
    it->allocs.data[p.alloc_id].alive = false;
    shim_return_ptr(np, out_rets, out_ret_cap);
}

static int32_t interp_mkdir_one(const char *path) {
    if (mkdir(path, 0755) == 0) return PIR_OK;
    if (errno == EEXIST) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return PIR_OK;
        return PIR_ERR_EXIST;
    }
    return interp_map_errno(errno);
}

static bool shim_try_pir_os(PirInterp *it, const char *name,
                            const PirVal *args, uint32_t arg_count,
                            PirVal *out_rets, uint32_t out_ret_cap) {
    if (strncmp(name, "__pir_os_", 9u) != 0) {
        return false;
    }
    const char *sub = name + 9u;
    PirPtr null_ptr = { 0u, 0 };

    /* ---- Memory ---- */
    if (strcmp(sub, "alloc") == 0) {
        uint32_t idx = 0u;
        uint64_t sz_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &sz_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_alloc arity");
            return true;
        }
        int64_t sz = (int64_t)sz_u;
        if (sz < 0) {
            shim_return_ptr(null_ptr, out_rets, out_ret_cap);
            return true;
        }
        shim_heap_alloc(it, (sz > 0) ? (uint64_t)sz : 1u, false, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "calloc") == 0) {
        uint32_t idx = 0u;
        uint64_t cnt_u = 0u, sz_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &cnt_u) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 64u, &sz_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_calloc arity");
            return true;
        }
        int64_t cnt = (int64_t)cnt_u, sz = (int64_t)sz_u;
        if (cnt < 0 || sz < 0 || (cnt > 0 && (uint64_t)sz > (UINT64_C(1) << 30) / (uint64_t)cnt)) {
            shim_return_ptr(null_ptr, out_rets, out_ret_cap);
            return true;
        }
        uint64_t total = (cnt == 0 || sz == 0) ? 1u : ((uint64_t)cnt * (uint64_t)sz);
        shim_heap_alloc(it, total, true, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "realloc") == 0) {
        if (arg_count < 2u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_realloc arity"); return true; }
        PirPtr p = args[0].ptr;
        uint32_t idx = 1u;
        uint64_t nsz_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &nsz_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_realloc arity");
            return true;
        }
        int64_t nsz = (int64_t)nsz_u;
        if (nsz < 0) {
            shim_return_ptr(null_ptr, out_rets, out_ret_cap);
            return true;
        }
        shim_heap_realloc(it, p, (uint64_t)nsz, false, "__pir_os_realloc", out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "free") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_free arity"); return true; }
        shim_heap_free(it, args[0].ptr, "__pir_os_free");
        return true;
    }

    /* ---- Time ---- */
    if (strcmp(sub, "clock_wall_ns") == 0) {
        struct timespec ts;
        int64_t ns = (clock_gettime(CLOCK_REALTIME, &ts) == 0)
                     ? ((int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec)
                     : INT64_MIN;
        shim_return_u64(it->target, (uint64_t)ns, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "clock_mono_ns") == 0) {
        struct timespec ts;
        int64_t ns = (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
                     ? ((int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec)
                     : 0;
        shim_return_u64(it->target, (uint64_t)ns, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "sleep_ns") == 0) {
        uint32_t idx = 0u;
        uint64_t ns_u = 0u;
        if (shim_read_int_arg(it, args, arg_count, &idx, 64u, &ns_u)) {
            int64_t ns = (int64_t)ns_u;
            const int64_t max_slice = 3600LL * 1000000000LL;
            while (ns > 0) {
                int64_t chunk = (ns > max_slice) ? max_slice : ns;
                struct timespec req, rem;
                req.tv_sec  = (time_t)(chunk / 1000000000LL);
                req.tv_nsec = (long)(chunk % 1000000000LL);
                while (nanosleep(&req, &rem) != 0) {
                    if (errno != EINTR) { ns = 0; break; }
                    req = rem;
                }
                if (ns > 0) ns -= chunk;
            }
        }
        return true;
    }

    /* ---- Files / FS / Env / Process ---- */
    if (strcmp(sub, "fd_open") == 0) {
        if (arg_count < 3u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_open arity"); return true; }
        uint32_t idx = 1u;
        uint64_t flags_u = 0u, mode_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &flags_u) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 32u, &mode_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_open args");
            return true;
        }
        if (pir_ptr_is_null(args[0].ptr)) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_NOENT, out_rets, out_ret_cap);
            return true;
        }
        char *path = NULL;
        if (!read_cstr(it, args[0].ptr, &path, NULL)) return true;
        if (path[0] == '\0') {
            free(path);
            shim_return_u32(it->target, (uint32_t)PIR_ERR_NOENT, out_rets, out_ret_cap);
            return true;
        }
        int32_t flags = (int32_t)flags_u;
        int32_t mode = (int32_t)mode_u;
        int oflags = 0;
        if ((flags & PIR_O_RDWR) != 0)        oflags |= O_RDWR;
        else if ((flags & PIR_O_WRONLY) != 0) oflags |= O_WRONLY;
        else                                  oflags |= O_RDONLY;
        if ((flags & PIR_O_CREAT) != 0)  oflags |= O_CREAT;
        if ((flags & PIR_O_TRUNC) != 0)  oflags |= O_TRUNC;
        if ((flags & PIR_O_APPEND) != 0) oflags |= O_APPEND;
        if ((flags & PIR_O_EXCL) != 0)   oflags |= O_EXCL;
        int fd;
        do { fd = open(path, oflags, mode > 0 ? (mode_t)mode : (mode_t)0666); } while (fd < 0 && errno == EINTR);
        free(path);
        int32_t res = 0;
        if (fd < 0) {
            res = interp_map_errno(errno);
        } else {
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
                close(fd);
                res = PIR_ERR_ISDIR;
            } else {
                res = (int32_t)fd;
            }
        }
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_close") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_close arity");
            return true;
        }
        int fd = (int)(int32_t)fd_u;
        int32_t res = (fd < 0) ? PIR_ERR_INVAL
                    : (fd <= 2) ? PIR_OK
                    : ((close(fd) == 0) ? PIR_OK : interp_map_errno(errno));
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_read") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u, len_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u) || idx >= arg_count) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_read arity");
            return true;
        }
        PirPtr dst = args[idx++].ptr;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &len_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_read len");
            return true;
        }
        int fd = (int)(int32_t)fd_u;
        int64_t len = (int64_t)len_u;
        if (fd < 0 || len < 0 || (len > 0 && pir_ptr_is_null(dst))) {
            shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        if (len == 0) {
            shim_return_u64(it->target, 0u, out_rets, out_ret_cap);
            return true;
        }
        if (!pir_interp_check_access(it, dst, (size_t)len, 1u, true, false)) return true;
        uint8_t *tmp = (uint8_t *)malloc((size_t)len);
        if (!tmp) {
            shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_NOMEM, out_rets, out_ret_cap);
            return true;
        }
        ssize_t n;
        do { n = read(fd, tmp, (size_t)len); } while (n < 0 && errno == EINTR);
        int64_t res = (n < 0) ? (int64_t)interp_map_errno(errno) : (int64_t)n;
        if (n > 0) pir_interp_mem_write(it, dst, tmp, (size_t)n, 1u);
        free(tmp);
        shim_return_u64(it->target, (uint64_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_write") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u, len_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u) || idx >= arg_count) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_write arity");
            return true;
        }
        PirPtr src = args[idx++].ptr;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &len_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_write len");
            return true;
        }
        int fd = (int)(int32_t)fd_u;
        int64_t len = (int64_t)len_u;
        if (fd < 0 || len < 0 || (len > 0 && pir_ptr_is_null(src))) {
            shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        if (len == 0) {
            shim_return_u64(it->target, 0u, out_rets, out_ret_cap);
            return true;
        }
        if (!pir_interp_check_access(it, src, (size_t)len, 1u, false, true)) return true;
        const uint8_t *bytes = it->allocs.data[src.alloc_id].bytes + src.offset;
        int64_t res = 0;
        if (fd == PIR_FD_STDOUT || fd == PIR_FD_STDERR) {
            FILE *st = (fd == PIR_FD_STDOUT) ? stdout : stderr;
            errno = 0;
            size_t wn = fwrite(bytes, 1u, (size_t)len, st);
            fflush(st);
            res = (wn == 0u && ferror(st)) ? (int64_t)interp_map_errno(errno ? errno : EIO) : (int64_t)wn;
        } else {
            int64_t total = 0;
            while (total < len) {
                int64_t rem = len - total;
                size_t chunk = ((uint64_t)rem > (uint64_t)SSIZE_MAX) ? (size_t)SSIZE_MAX : (size_t)rem;
                ssize_t n;
                do { n = write(fd, bytes + total, chunk); } while (n < 0 && errno == EINTR);
                if (n < 0) {
                    total = (total > 0) ? total : (int64_t)interp_map_errno(errno);
                    break;
                }
                if (n == 0) break;
                total += (int64_t)n;
            }
            res = total;
        }
        shim_return_u64(it->target, (uint64_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_seek") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u, off_u = 0u, wh_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 64u, &off_u) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 32u, &wh_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_seek arity");
            return true;
        }
        int fd = (int)(int32_t)fd_u;
        int32_t wh = (int32_t)wh_u;
        int w = 0;
        if (fd < 0) {
            shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        switch (wh) {
            case PIR_SEEK_SET: w = SEEK_SET; break;
            case PIR_SEEK_CUR: w = SEEK_CUR; break;
            case PIR_SEEK_END: w = SEEK_END; break;
            default:
                shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
                return true;
        }
        off_t pos = lseek(fd, (off_t)(int64_t)off_u, w);
        int64_t res = (pos < 0) ? (int64_t)interp_map_errno(errno) : (int64_t)pos;
        shim_return_u64(it->target, (uint64_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_size") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_size arity");
            return true;
        }
        int fd = (int)(int32_t)fd_u;
        struct stat st;
        int64_t res = (fd < 0) ? (int64_t)PIR_ERR_INVAL
                    : ((fstat(fd, &st) == 0) ? (int64_t)st.st_size : (int64_t)interp_map_errno(errno));
        shim_return_u64(it->target, (uint64_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_truncate") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u, sz_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u) ||
            !shim_read_int_arg(it, args, arg_count, &idx, 64u, &sz_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_truncate arity");
            return true;
        }
        int fd = (int)(int32_t)fd_u;
        int64_t sz = (int64_t)sz_u;
        int32_t res = PIR_ERR_INVAL;
        if (fd >= 0 && sz >= 0) {
            int rc;
            do { rc = ftruncate(fd, (off_t)sz); } while (rc != 0 && errno == EINTR);
            res = (rc == 0) ? PIR_OK : interp_map_errno(errno);
        }
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_flush") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_fd_flush arity");
            return true;
        }
        int fd = (int)(int32_t)fd_u;
        if (fd < 0) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        fflush(stdout);
        fflush(stderr);
        shim_return_u32(it->target, (uint32_t)PIR_OK, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "fd_isatty") == 0) {
        uint32_t idx = 0u;
        uint64_t fd_u = 0u;
        int32_t res = 0;
        if (shim_read_int_arg(it, args, arg_count, &idx, 32u, &fd_u)) {
            int fd = (int)(int32_t)fd_u;
            res = (fd >= 0 && isatty(fd)) ? 1 : 0;
        }
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "path_unlink") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_path_unlink arity"); return true; }
        if (pir_ptr_is_null(args[0].ptr)) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_NOENT, out_rets, out_ret_cap);
            return true;
        }
        char *path = NULL;
        if (!read_cstr(it, args[0].ptr, &path, NULL)) return true;
        int32_t res = (path[0] == '\0') ? PIR_ERR_NOENT
                    : ((unlink(path) == 0) ? PIR_OK : interp_map_errno(errno));
        free(path);
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "path_exists") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_path_exists arity"); return true; }
        if (pir_ptr_is_null(args[0].ptr)) {
            shim_return_u32(it->target, 0u, out_rets, out_ret_cap);
            return true;
        }
        char *path = NULL;
        if (!read_cstr(it, args[0].ptr, &path, NULL)) return true;
        int32_t res = 0;
        if (path[0] != '\0') {
            struct stat st;
            if (stat(path, &st) == 0) {
                res = S_ISDIR(st.st_mode) ? 2 : 1;
            }
        }
        free(path);
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "mkdir_p") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_mkdir_p arity"); return true; }
        if (pir_ptr_is_null(args[0].ptr)) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        char *path = NULL;
        size_t len = 0u;
        if (!read_cstr(it, args[0].ptr, &path, &len)) return true;
        int32_t res = PIR_OK;
        if (len == 0u) {
            res = PIR_ERR_INVAL;
        } else {
            while (len > 1u && path[len - 1u] == '/') {
                path[--len] = '\0';
            }
            for (size_t i = 1u; i < len && res == PIR_OK; ++i) {
                if (path[i] == '/') {
                    path[i] = '\0';
                    res = interp_mkdir_one(path);
                    path[i] = '/';
                }
            }
            if (res == PIR_OK) {
                res = interp_mkdir_one(path);
            }
        }
        free(path);
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "spawn") == 0) {
        if (arg_count != 2u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_spawn arity"); return true; }
        if (pir_ptr_is_null(args[0].ptr) || pir_ptr_is_null(args[1].ptr)) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        char *prog = NULL;
        if (!read_cstr(it, args[0].ptr, &prog, NULL)) return true;
        if (prog[0] == '\0') {
            free(prog);
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        size_t cap = 16u;
        size_t argc = 0u;
        char **argv = (char **)malloc(cap * sizeof(char *));
        if (!argv) abort();
        bool ok = true;
        for (;;) {
            PirPtr elem_addr;
            if (!pir_ptr_offset_checked(it, args[1].ptr, (int64_t)(argc * (size_t)it->ptr_bytes), &elem_addr)) {
                ok = false;
                break;
            }
            PirPtr str_p;
            if (!pir_interp_mem_read_ptr(it, elem_addr, &str_p, it->ptr_bytes)) {
                ok = false;
                break;
            }
            if (argc + 1u >= cap) {
                cap *= 2u;
                char **nv = (char **)realloc(argv, cap * sizeof(char *));
                if (!nv) abort();
                argv = nv;
            }
            if (pir_ptr_is_null(str_p)) {
                argv[argc] = NULL;
                break;
            }
            char *s = NULL;
            if (!read_cstr(it, str_p, &s, NULL)) {
                ok = false;
                break;
            }
            argv[argc++] = s;
        }
        int32_t res = PIR_ERR_GENERIC;
        if (ok) {
            fflush(stdout);
            fflush(stderr);
            pid_t pid = fork();
            if (pid < 0) {
                res = interp_map_errno(errno);
            } else if (pid == 0) {
                execv(prog, argv);
                _exit(127);
            } else {
                int status = 0;
                pid_t wr;
                do {
                    wr = waitpid(pid, &status, 0);
                } while (wr < 0 && errno == EINTR);
                if (wr < 0) {
                    res = interp_map_errno(errno);
                } else if (WIFEXITED(status)) {
                    res = (int32_t)WEXITSTATUS(status);
                } else if (WIFSIGNALED(status)) {
                    res = (int32_t)(128 + WTERMSIG(status));
                }
            }
        }
        for (size_t i = 0u; i < argc; ++i) free(argv[i]);
        free(argv);
        free(prog);
        if (ok) {
            shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        }
        return true;
    }
    if (strcmp(sub, "temp_open") == 0) {
        if (arg_count < 2u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_temp_open arity"); return true; }
        PirPtr out_p = args[0].ptr;
        uint32_t idx = 1u;
        uint64_t cap_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &cap_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_temp_open cap");
            return true;
        }
        int64_t cap = (int64_t)cap_u;
        if (pir_ptr_is_null(out_p) || cap < 24) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        char tmpl[1024];
        const char *tmpd = getenv("TMPDIR");
        if (!tmpd || tmpd[0] == '\0') tmpd = "/tmp";
        int n = snprintf(tmpl, sizeof(tmpl), "%s/pir_tmp_XXXXXX", tmpd);
        if (n < 0 || (size_t)n >= sizeof(tmpl)) {
            n = snprintf(tmpl, sizeof(tmpl), "/tmp/pir_tmp_XXXXXX");
            if (n < 0 || (size_t)n >= sizeof(tmpl)) {
                shim_return_u32(it->target, (uint32_t)PIR_ERR_RANGE, out_rets, out_ret_cap);
                return true;
            }
        }
        int fd = mkstemp(tmpl);
        if (fd < 0) {
            shim_return_u32(it->target, (uint32_t)interp_map_errno(errno), out_rets, out_ret_cap);
            return true;
        }
        if ((int64_t)n + 1 > cap) {
            close(fd);
            unlink(tmpl);
            shim_return_u32(it->target, (uint32_t)PIR_ERR_RANGE, out_rets, out_ret_cap);
            return true;
        }
        if (!pir_interp_mem_write(it, out_p, tmpl, (size_t)n + 1u, 1u)) {
            close(fd);
            unlink(tmpl);
            return true;
        }
        shim_return_u32(it->target, (uint32_t)(int32_t)fd, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "getcwd") == 0) {
        if (arg_count < 2u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_getcwd arity"); return true; }
        PirPtr out_p = args[0].ptr;
        uint32_t idx = 1u;
        uint64_t cap_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &cap_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_getcwd cap");
            return true;
        }
        int64_t cap = (int64_t)cap_u;
        if (pir_ptr_is_null(out_p) || cap <= 1) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        size_t bsz = (cap > 65536) ? 65536u : (size_t)cap;
        char *cwd = (char *)malloc(bsz);
        if (!cwd) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_NOMEM, out_rets, out_ret_cap);
            return true;
        }
        if (!getcwd(cwd, bsz)) {
            int32_t err = interp_map_errno(errno);
            free(cwd);
            shim_return_u32(it->target, (uint32_t)err, out_rets, out_ret_cap);
            return true;
        }
        size_t len = strlen(cwd);
        if (pir_interp_mem_write(it, out_p, cwd, len + 1u, 1u)) {
            shim_return_u32(it->target, (uint32_t)len, out_rets, out_ret_cap);
        }
        free(cwd);
        return true;
    }
    if (strcmp(sub, "getenv") == 0) {
        if (arg_count < 3u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_getenv arity"); return true; }
        PirPtr out_p = args[1].ptr;
        uint32_t idx = 2u;
        uint64_t cap_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &cap_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_getenv cap");
            return true;
        }
        if (pir_ptr_is_null(args[0].ptr)) {
            shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        char *nm = NULL;
        if (!read_cstr(it, args[0].ptr, &nm, NULL)) return true;
        if (nm[0] == '\0') {
            free(nm);
            shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        const char *val = getenv(nm);
        free(nm);
        if (!val) {
            shim_return_u64(it->target, (uint64_t)(int64_t)PIR_ERR_NOENT, out_rets, out_ret_cap);
            return true;
        }
        size_t len = strlen(val);
        int64_t cap = (int64_t)cap_u;
        if (!pir_ptr_is_null(out_p) && cap > 0) {
            size_t avail = ((uint64_t)(cap - 1) > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)(cap - 1);
            size_t copy = (len < avail) ? len : avail;
            if (copy > 0u && !pir_interp_mem_write(it, out_p, val, copy, 1u)) return true;
            uint8_t z = 0u;
            PirPtr zp;
            if (pir_ptr_offset_checked(it, out_p, (int64_t)copy, &zp)) {
                pir_interp_mem_write(it, zp, &z, 1u, 1u);
            }
        }
        shim_return_u64(it->target, (uint64_t)len, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "atexit") == 0) {
        if (arg_count != 1u) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_atexit arity");
            return true;
        }
        PirPtr fp = args[0].ptr;
        if (fp.alloc_id == 0u || fp.alloc_id >= it->allocs.len ||
            !it->allocs.data[fp.alloc_id].is_func || fp.offset != 0) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        PirFuncId fid = it->allocs.data[fp.alloc_id].func_id;
        if (fid >= it->mod->funcs.len) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        const PirFunction *cb = &it->mod->funcs.data[fid];
        if (!cb->is_defined || cb->naked_asm != NULL ||
            cb->param_count != 0u || cb->is_variadic ||
            pir_fn_ret_count(cb) != 0u ||
            cb->cabi_ret.kind != PIR_CABI_RET_NONE) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        if (it->atexit_len >= 256u) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_NOMEM, out_rets, out_ret_cap);
            return true;
        }
        if (it->atexit_len == it->atexit_cap) {
            uint32_t ncap = (it->atexit_cap == 0u) ? 8u : (it->atexit_cap * 2u);
            if (ncap > 256u) ncap = 256u;
            uint32_t *nbuf = (uint32_t *)realloc(it->atexit_fns, (size_t)ncap * sizeof(uint32_t));
            if (!nbuf) {
                shim_return_u32(it->target, (uint32_t)PIR_ERR_NOMEM, out_rets, out_ret_cap);
                return true;
            }
            it->atexit_fns = nbuf;
            it->atexit_cap = ncap;
        }
        it->atexit_fns[it->atexit_len++] = fid;
        shim_return_u32(it->target, (uint32_t)PIR_OK, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "exit") == 0) {
        uint32_t idx = 0u;
        uint64_t code_u = 0u;
        int code = shim_read_int_arg(it, args, arg_count, &idx, 32u, &code_u) ? (int)(int32_t)code_u : 0;
        it->exited    = true;
        it->exit_code = code;
        return true;
    }
    if (strcmp(sub, "abort") == 0) {
        pir_interp_fail(it, PIR_INTERP_TRAP, "__pir_os_abort() called");
        return true;
    }

    /* ---- Single-threaded Sync / Thread / TLS / Fault Stubs ---- */
    if (strcmp(sub, "mutex_new") == 0) {
        uint32_t idx = 0u;
        uint64_t rec_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 32u, &rec_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_mutex_new arity");
            return true;
        }
        uint32_t aid = pir_interp_alloc_new(it, 16u, 8u, false, true, false, true);
        PirPtr p = { aid, 0 };
        if (aid != 0u) {
            uint32_t state[2] = { (rec_u != 0u) ? 1u : 0u, 0u };
            (void)pir_interp_mem_write(it, p, state, sizeof(state), 4u);
        }
        shim_return_ptr(p, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "cond_new") == 0 || strcmp(sub, "tls_key_new") == 0) {
        PirPtr p = { pir_interp_alloc_new(it, 16u, 8u, false, true, false, true), 0 };
        shim_return_ptr(p, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "mutex_free") == 0 || strcmp(sub, "cond_free") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "%s arity", name); return true; }
        shim_heap_free(it, args[0].ptr, name);
        return true;
    }
    if (strcmp(sub, "mutex_lock") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_mutex_lock arity"); return true; }
        if (pir_ptr_is_null(args[0].ptr)) return true;
        uint32_t state[2] = { 0u, 0u };
        if (!pir_interp_mem_read(it, args[0].ptr, state, sizeof(state), 4u)) return true;
        if (state[1] < UINT32_MAX) state[1]++;
        (void)pir_interp_mem_write(it, args[0].ptr, state, sizeof(state), 4u);
        return true;
    }
    if (strcmp(sub, "mutex_unlock") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_mutex_unlock arity"); return true; }
        if (pir_ptr_is_null(args[0].ptr)) return true;
        uint32_t state[2] = { 0u, 0u };
        if (!pir_interp_mem_read(it, args[0].ptr, state, sizeof(state), 4u)) return true;
        if (state[1] > 0u) state[1]--;
        (void)pir_interp_mem_write(it, args[0].ptr, state, sizeof(state), 4u);
        return true;
    }
    if (strcmp(sub, "mutex_trylock") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_mutex_trylock arity"); return true; }
        if (pir_ptr_is_null(args[0].ptr)) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_INVAL, out_rets, out_ret_cap);
            return true;
        }
        uint32_t state[2] = { 0u, 0u };
        if (!pir_interp_mem_read(it, args[0].ptr, state, sizeof(state), 4u)) return true;
        if (state[0] == 0u && state[1] > 0u) {
            shim_return_u32(it->target, (uint32_t)PIR_ERR_GENERIC, out_rets, out_ret_cap);
            return true;
        }
        if (state[1] < UINT32_MAX) state[1]++;
        if (pir_interp_mem_write(it, args[0].ptr, state, sizeof(state), 4u)) {
            shim_return_u32(it->target, (uint32_t)PIR_OK, out_rets, out_ret_cap);
        }
        return true;
    }
    if (strcmp(sub, "cond_wait") == 0 || strcmp(sub, "cond_signal") == 0 ||
        strcmp(sub, "cond_broadcast") == 0 || strcmp(sub, "thread_yield") == 0 ||
        strcmp(sub, "thread_prio_pop") == 0 || strcmp(sub, "set_stack_overflow_tag") == 0 ||
        strcmp(sub, "stack_guard_uninstall") == 0) {
        return true;
    }
    if (strcmp(sub, "thread_set_prio") == 0) {
        shim_return_u32(it->target, (uint32_t)PIR_OK, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "cond_timedwait_ns") == 0) {
        if (arg_count < 3u) { pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_cond_timedwait_ns arity"); return true; }
        uint32_t idx = 2u;
        uint64_t rel_u = 0u;
        if (!shim_read_int_arg(it, args, arg_count, &idx, 64u, &rel_u)) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_os_cond_timedwait_ns rel_ns");
            return true;
        }
        int32_t res = (pir_ptr_is_null(args[0].ptr) || pir_ptr_is_null(args[1].ptr))
                      ? PIR_ERR_INVAL : PIR_ERR_TIMEDOUT;
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "thread_prio_push") == 0) {
        shim_return_u64(it->target, 0u, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "thread_spawn") == 0 || strcmp(sub, "stack_guard_install") == 0) {
        shim_return_ptr(null_ptr, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "thread_join") == 0 || strcmp(sub, "thread_detach") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "%s arity", name); return true; }
        int32_t res = pir_ptr_is_null(args[0].ptr) ? PIR_ERR_INVAL : PIR_ERR_GENERIC;
        shim_return_u32(it->target, (uint32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(sub, "thread_exit") == 0) {
        it->exited    = true;
        it->exit_code = 0;
        return true;
    }
    if (strcmp(sub, "tls_key_set") == 0) {
        if (arg_count == 2u && !pir_ptr_is_null(args[0].ptr)) {
            pir_interp_mem_write_ptr(it, args[0].ptr, args[1].ptr, it->ptr_bytes);
        }
        return true;
    }
    if (strcmp(sub, "tls_key_get") == 0) {
        PirPtr p = { 0u, 0 };
        if (arg_count == 1u && !pir_ptr_is_null(args[0].ptr)) {
            (void)pir_interp_mem_read_ptr(it, args[0].ptr, &p, it->ptr_bytes);
        }
        shim_return_ptr(p, out_rets, out_ret_cap);
        return true;
    }
    return false;
}

static uint64_t shim_apply_rmw_u64(PirRmwOp op, uint64_t oldv, uint64_t rhs) {
    switch (op) {
        case PIR_RMW_ADD:  return oldv + rhs;
        case PIR_RMW_SUB:  return oldv - rhs;
        case PIR_RMW_AND:  return oldv & rhs;
        case PIR_RMW_OR:   return oldv | rhs;
        case PIR_RMW_XOR:  return oldv ^ rhs;
        case PIR_RMW_XCHG: return rhs;
        case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
            return oldv;
    }
    return oldv;
}

static uint64_t shim_decode_atomic_val(const PirInterp *it, const PirVal *args,
                                       uint32_t bytes, bool is_quad16) {
    if (bytes == 4u) {
        return (uint64_t)(uint16_t)pir_val_get_u64(&args[0]) |
               ((uint64_t)(uint16_t)pir_val_get_u64(&args[1]) << 16u);
    }
    if (is_quad16) return shim_quad16_u64(it, args);
    return (uint64_t)(uint32_t)pir_val_get_u64(&args[0]) |
           ((uint64_t)(uint32_t)pir_val_get_u64(&args[1]) << 32u);
}

static bool shim_pir_atomic(PirInterp *it, const char *name, const PirVal *args,
                            uint32_t arg_count, PirType ret_ty,
                            PirVal *out_rets, uint32_t out_ret_cap, uint32_t mib) {
    if (strncmp(name, "__pir_atomic_", 13) != 0) return false;
    const char *op_s = name + 13;
    const char *us   = strchr(op_s, '_');
    if (!us) return false;
    uint32_t bytes = (strcmp(us + 1, "4") == 0) ? 4u
                   : (strcmp(us + 1, "8") == 0) ? 8u
                   : (strcmp(us + 1, "16") == 0 ? 16u : 0u);
    if (bytes == 0u) return false;
    size_t op_len = (size_t)(us - op_s);
    uint32_t al_mem = (bytes == 8u && mib != 16u) ? 8u : 1u;
    uint32_t al_out = (bytes == 8u && mib != 16u) ? 4u : 1u;

    if (op_len == 4u && memcmp(op_s, "load", 4u) == 0 &&
        (bytes == 16u ? arg_count >= 2u : arg_count == 2u)) {
        uint8_t buf[16];
        if (pir_interp_mem_read(it, args[0].ptr, buf, bytes, al_mem)) {
            pir_interp_mem_write(it, args[1].ptr, buf, bytes, al_out);
        }
        return true;
    }
    if (op_len == 5u && memcmp(op_s, "store", 5u) == 0) {
        if (bytes == 16u && arg_count >= 2u) {
            uint8_t buf[16];
            if (pir_interp_mem_read(it, args[1].ptr, buf, 16u, 1u)) {
                pir_interp_mem_write(it, args[0].ptr, buf, 16u, 1u);
            }
            return true;
        }
        if (bytes < 16u && (arg_count == 3u || (bytes == 8u && arg_count == 5u))) {
            uint64_t v = shim_decode_atomic_val(it, &args[1], bytes, arg_count == 5u);
            uint8_t buf[8];
            if (bytes == 4u) shim_encode_u32(it, buf, (uint32_t)v);
            else             shim_encode_u64(it, buf, v);
            pir_interp_mem_write(it, args[0].ptr, buf, bytes, al_mem);
            return true;
        }
        return false;
    }
    if (op_len == 3u && memcmp(op_s, "rmw", 3u) == 0) {
        if (bytes == 16u && arg_count >= 4u) {
            uint32_t ai = 0u;
            uint64_t op64 = 0u;
            if (shim_read_int_arg(it, args, arg_count, &ai, 32u, &op64) && ai + 3u <= arg_count) {
                PirPtr dst_p = args[ai++].ptr;
                PirPtr val_p = args[ai++].ptr;
                PirPtr out_p = args[ai++].ptr;
                uint8_t ob[16], vb[16];
                if (pir_interp_mem_read(it, dst_p, ob, 16u, 1u) &&
                    pir_interp_mem_read(it, val_p, vb, 16u, 1u)) {
                    pir_interp_mem_write(it, out_p, ob, 16u, 1u);
                    bool be = shim_is_be(it);
                    uint64_t olo = shim_decode_u64(it, be ? ob + 8 : ob);
                    uint64_t ohi = shim_decode_u64(it, be ? ob : ob + 8);
                    uint64_t vlo = shim_decode_u64(it, be ? vb + 8 : vb);
                    uint64_t vhi = shim_decode_u64(it, be ? vb : vb + 8);
                    uint64_t nlo = olo, nhi = ohi;
                    switch ((PirRmwOp)(uint32_t)op64) {
                        case PIR_RMW_ADD:  nlo = olo + vlo; nhi = ohi + vhi + (nlo < olo ? 1u : 0u); break;
                        case PIR_RMW_SUB:  nlo = olo - vlo; nhi = ohi - vhi - (olo < vlo ? 1u : 0u); break;
                        case PIR_RMW_AND:  nlo = olo & vlo; nhi = ohi & vhi; break;
                        case PIR_RMW_OR:   nlo = olo | vlo; nhi = ohi | vhi; break;
                        case PIR_RMW_XOR:  nlo = olo ^ vlo; nhi = ohi ^ vhi; break;
                        case PIR_RMW_XCHG: nlo = vlo;       nhi = vhi;       break;
                        case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                        case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                    }
                    uint8_t nb[16];
                    shim_encode_u64(it, be ? nb + 8 : nb, nlo);
                    shim_encode_u64(it, be ? nb : nb + 8, nhi);
                    pir_interp_mem_write(it, dst_p, nb, 16u, 1u);
                }
            }
            return true;
        }
        if (bytes < 16u && (arg_count == 5u || (bytes == 8u && arg_count == 8u))) {
            uint8_t buf[8];
            if (pir_interp_mem_read(it, args[0].ptr, buf, bytes, al_mem)) {
                uint64_t oldv = (bytes == 4u) ? (uint64_t)shim_decode_u32(it, buf)
                                              : shim_decode_u64(it, buf);
                pir_interp_mem_write(it, args[1].ptr, buf, bytes, al_out);
                bool quad = (arg_count == 8u);
                uint32_t op = quad ? shim_pair_u32(it, &args[2], &args[3])
                                   : (uint32_t)pir_val_get_u64(&args[2]);
                uint64_t rhs = shim_decode_atomic_val(it, &args[quad ? 4u : 3u], bytes, quad);
                uint64_t nv = shim_apply_rmw_u64((PirRmwOp)op, oldv, rhs);
                if (bytes == 4u) shim_encode_u32(it, buf, (uint32_t)nv);
                else             shim_encode_u64(it, buf, nv);
                pir_interp_mem_write(it, args[0].ptr, buf, bytes, al_mem);
            }
            return true;
        }
        return false;
    }
    if (op_len == 7u && memcmp(op_s, "cmpxchg", 7u) == 0) {
        if (bytes == 16u && arg_count >= 4u) {
            uint8_t ob[16], eb[16], db[16];
            if (pir_interp_mem_read(it, args[0].ptr, ob, 16u, 1u) &&
                pir_interp_mem_read(it, args[1].ptr, eb, 16u, 1u) &&
                pir_interp_mem_read(it, args[2].ptr, db, 16u, 1u)) {
                pir_interp_mem_write(it, args[3].ptr, ob, 16u, 1u);
                bool eq = (memcmp(ob, eb, 16u) == 0);
                if (eq) pir_interp_mem_write(it, args[0].ptr, db, 16u, 1u);
                if (out_rets && out_ret_cap > 0u) pir_val_set_u64(&out_rets[0], ret_ty, eq ? 1u : 0u);
            }
            return true;
        }
        if (bytes < 16u && (arg_count == 6u || (bytes == 8u && arg_count == 10u))) {
            uint8_t buf[8];
            if (pir_interp_mem_read(it, args[0].ptr, buf, bytes, al_mem)) {
                uint64_t oldv = (bytes == 4u) ? (uint64_t)shim_decode_u32(it, buf)
                                              : shim_decode_u64(it, buf);
                pir_interp_mem_write(it, args[1].ptr, buf, bytes, al_out);
                bool quad = (arg_count == 10u);
                uint64_t expv = shim_decode_atomic_val(it, &args[2], bytes, quad);
                uint64_t newv = shim_decode_atomic_val(it, &args[quad ? 6u : 4u], bytes, quad);
                bool eq = (oldv == expv);
                if (eq) {
                    if (bytes == 4u) shim_encode_u32(it, buf, (uint32_t)newv);
                    else             shim_encode_u64(it, buf, newv);
                    pir_interp_mem_write(it, args[0].ptr, buf, bytes, al_mem);
                }
                if (out_rets && out_ret_cap > 0u) pir_val_set_u64(&out_rets[0], ret_ty, eq ? 1u : 0u);
            }
            return true;
        }
        return false;
    }
    return false;
}

bool pir_interp_try_shim(PirInterp *it, const char *name,
                         const PirVal *args, uint32_t arg_count,
                         PirType ret_ty, PirVal *out_rets, uint32_t out_ret_cap) {
    if (out_rets && out_ret_cap > 0u) {
        memset(out_rets, 0, out_ret_cap * sizeof(PirVal));
        out_rets[0].ty = ret_ty;
    }

    if (shim_try_soft_float(it, name, args, arg_count, ret_ty, out_rets, out_ret_cap)) {
        return true;
    }
    if (shim_try_pir_os(it, name, args, arg_count, out_rets, out_ret_cap)) {
        return true;
    }

    uint32_t mib = shim_max_int_bits(it);
    PirPtr null_ptr = { 0u, 0 };

    if (strcmp(name, "malloc") == 0) {
        uint64_t sz = 0u;
        if (arg_count == 1u) {
            sz = pir_val_get_u64(&args[0]);
        } else if (arg_count == 2u && mib == 32u) {
            sz = shim_pair_u64(it, &args[0], &args[1]);
        } else if (arg_count == 2u && mib == 16u) {
            sz = (uint64_t)shim_pair_u32(it, &args[0], &args[1]);
        } else if (arg_count == 4u && mib == 16u) {
            sz = shim_quad16_u64(it, &args[0]);
        } else {
            pir_interp_fail(it, PIR_INTERP_UB, "malloc arity");
            return true;
        }
        shim_heap_alloc(it, sz, false, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "calloc") == 0) {
        uint64_t n = 0u, s = 0u;
        if (arg_count == 2u) {
            n = pir_val_get_u64(&args[0]); s = pir_val_get_u64(&args[1]);
        } else if (arg_count == 4u && mib == 32u) {
            n = shim_pair_u64(it, &args[0], &args[1]); s = shim_pair_u64(it, &args[2], &args[3]);
        } else if (arg_count == 4u && mib == 16u) {
            n = shim_pair_u32(it, &args[0], &args[1]); s = shim_pair_u32(it, &args[2], &args[3]);
        } else if (arg_count == 8u && mib == 16u) {
            n = shim_quad16_u64(it, &args[0]); s = shim_quad16_u64(it, &args[4]);
        } else {
            pir_interp_fail(it, PIR_INTERP_UB, "calloc arity");
            return true;
        }
        if (n != 0u && s > (UINT64_C(1) << 30) / n) {
            shim_return_ptr(null_ptr, out_rets, out_ret_cap);
            return true;
        }
        shim_heap_alloc(it, n * s, true, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "free") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "free arity"); return true; }
        shim_heap_free(it, args[0].ptr, "free");
        return true;
    }
    if (strcmp(name, "realloc") == 0) {
        uint64_t new_sz_u64 = 0u;
        if (arg_count == 2u) {
            new_sz_u64 = pir_val_get_u64(&args[1]);
        } else if (arg_count == 3u && mib == 32u) {
            new_sz_u64 = shim_pair_u64(it, &args[1], &args[2]);
        } else if (arg_count == 3u && mib == 16u) {
            new_sz_u64 = shim_pair_u32(it, &args[1], &args[2]);
        } else if (arg_count == 5u && mib == 16u) {
            new_sz_u64 = shim_quad16_u64(it, &args[1]);
        } else {
            pir_interp_fail(it, PIR_INTERP_UB, "realloc arity");
            return true;
        }
        shim_heap_realloc(it, args[0].ptr, new_sz_u64, true, "realloc", out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "memcpy") == 0 || strcmp(name, "memmove") == 0) {
        size_t len = 0u;
        if (arg_count == 3u) len = (size_t)pir_val_get_u64(&args[2]);
        else if (arg_count == 4u && mib == 32u) len = (size_t)shim_pair_u64(it, &args[2], &args[3]);
        else if (arg_count == 4u && mib == 16u) len = (size_t)shim_pair_u32(it, &args[2], &args[3]);
        else if (arg_count == 6u && mib == 16u) len = (size_t)shim_quad16_u64(it, &args[2]);
        else { pir_interp_fail(it, PIR_INTERP_UB, "memcpy/memmove arity"); return true; }
        pir_interp_mem_copy(it, args[0].ptr, args[1].ptr, len, strcmp(name, "memmove") == 0);
        shim_return_ptr(args[0].ptr, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "memset") == 0) {
        uint8_t byte = 0u;
        size_t len = 0u;
        if (arg_count == 3u) {
            byte = (uint8_t)pir_val_get_u64(&args[1]);
            len = (size_t)pir_val_get_u64(&args[2]);
        } else if (arg_count == 4u && mib == 32u) {
            byte = (uint8_t)pir_val_get_u64(&args[1]);
            len = (size_t)shim_pair_u64(it, &args[2], &args[3]);
        } else if (arg_count == 4u && mib == 16u) {
            if (args[1].ty.kind == PIR_TYPE_SCALAR && args[1].ty.u.scalar == PIR_SCALAR_I8) {
                byte = (uint8_t)pir_val_get_u64(&args[1]);
                len  = (size_t)shim_pair_u32(it, &args[2], &args[3]);
            } else {
                byte = (uint8_t)shim_pair_u32(it, &args[1], &args[2]);
                len  = (size_t)pir_val_get_u64(&args[3]);
            }
        } else if (arg_count == 5u && mib == 16u) {
            byte = (uint8_t)shim_pair_u32(it, &args[1], &args[2]);
            len = (size_t)shim_pair_u32(it, &args[3], &args[4]);
        } else if (arg_count == 6u && mib == 16u) {
            byte = (uint8_t)pir_val_get_u64(&args[1]);
            len = (size_t)shim_quad16_u64(it, &args[2]);
        } else if (arg_count == 7u && mib == 16u) {
            byte = (uint8_t)shim_pair_u32(it, &args[1], &args[2]);
            len = (size_t)shim_quad16_u64(it, &args[3]);
        } else {
            pir_interp_fail(it, PIR_INTERP_UB, "memset arity");
            return true;
        }
        PirPtr dst = args[0].ptr;
        if (len > 0u && pir_interp_check_access(it, dst, len, 1u, true, false)) {
            PirAlloc *a = &it->allocs.data[dst.alloc_id];
            size_t off = (size_t)dst.offset;
            memset(a->bytes + off, byte, len);
            memset(a->init_bits + off, 1, len);
            pir_interp_clear_ptr_tags(a, off, len, it->ptr_bytes);
        }
        shim_return_ptr(dst, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "memcmp") == 0) {
        size_t len = 0u;
        if (arg_count == 3u) len = (size_t)pir_val_get_u64(&args[2]);
        else if (arg_count == 4u && mib == 32u) len = (size_t)shim_pair_u64(it, &args[2], &args[3]);
        else if (arg_count == 4u && mib == 16u) len = (size_t)shim_pair_u32(it, &args[2], &args[3]);
        else if (arg_count == 6u && mib == 16u) len = (size_t)shim_quad16_u64(it, &args[2]);
        else { pir_interp_fail(it, PIR_INTERP_UB, "memcmp arity"); return true; }
        int res = 0;
        if (len > 0u &&
            pir_interp_check_access(it, args[0].ptr, len, 1u, false, true) &&
            pir_interp_check_access(it, args[1].ptr, len, 1u, false, true)) {
            const uint8_t *b1 = it->allocs.data[args[0].ptr.alloc_id].bytes + args[0].ptr.offset;
            const uint8_t *b2 = it->allocs.data[args[1].ptr.alloc_id].bytes + args[1].ptr.offset;
            res = memcmp(b1, b2, len);
        }
        shim_return_u32(it->target, (uint32_t)(int32_t)res, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "strlen") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "strlen arity"); return true; }
        char *s = NULL;
        size_t len = 0u;
        if (read_cstr(it, args[0].ptr, &s, &len)) {
            free(s);
            if (out_ret_cap == 2u && ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_I16) {
                shim_return_u32(it->target, (uint32_t)len, out_rets, out_ret_cap);
            } else {
                shim_return_u64(it->target, (uint64_t)len, out_rets, out_ret_cap);
            }
        }
        return true;
    }
    if (strcmp(name, "putchar") == 0) {
        if (arg_count < 1u) { pir_interp_fail(it, PIR_INTERP_UB, "putchar arity"); return true; }
        int c = (arg_count == 2u && mib == 16u)
                ? (int)(uint8_t)shim_pair_u32(it, &args[0], &args[1])
                : (int)(uint8_t)pir_val_get_u64(&args[0]);
        int r = putchar(c);
        fflush(stdout);
        shim_return_u32(it->target, (uint32_t)(int32_t)r, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "puts") == 0) {
        if (arg_count != 1u) { pir_interp_fail(it, PIR_INTERP_UB, "puts arity"); return true; }
        char *s = NULL;
        if (read_cstr(it, args[0].ptr, &s, NULL)) {
            int r = puts(s);
            fflush(stdout);
            free(s);
            shim_return_u32(it->target, (uint32_t)(int32_t)r, out_rets, out_ret_cap);
        }
        return true;
    }
    if (strcmp(name, "printf") == 0) {
        int written = 0;
        if (shim_printf(it, args, arg_count, &written)) {
            shim_return_u32(it->target, (uint32_t)(int32_t)written, out_rets, out_ret_cap);
        }
        return true;
    }
    if (strcmp(name, "abort") == 0) {
        pir_interp_fail(it, PIR_INTERP_TRAP, "abort() called");
        return true;
    }
    if (strcmp(name, "exit") == 0) {
        int code = 0;
        if (arg_count == 2u && mib == 16u) code = (int)(int32_t)shim_pair_u32(it, &args[0], &args[1]);
        else if (arg_count >= 1u) code = (int)(int32_t)pir_val_get_u64(&args[0]);
        it->exited    = true;
        it->exit_code = code;
        return true;
    }
    if (strcmp(name, "__pir_setjmp") == 0) {
        /* Handled directly inside exec_function to capture frame checkpoint. */
        shim_return_u32(it->target, 0u, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "__pir_unwind_resume") == 0) {
        if (arg_count != 1u) {
            pir_interp_fail(it, PIR_INTERP_UB, "__pir_unwind_resume arity");
            return true;
        }
        PirPtr exn = args[0].ptr;
        /* Locate TLS global @__pir_exc_head and read active frame record. */
        uint32_t head_alloc = 0u;
        for (uint32_t i = 0u; i < it->mod->globals.len; ++i) {
            if (strcmp(it->mod->globals.data[i].name, "__pir_exc_head") == 0) {
                head_alloc = it->global_allocs[i];
                break;
            }
        }
        if (head_alloc == 0u) {
            pir_interp_fail(it, PIR_INTERP_TRAP, "unhandled exception (no @__pir_exc_head)");
            return true;
        }
        PirPtr head_p = { head_alloc, 0 };
        PirPtr frame_p = { 0u, 0 };
        if (!pir_interp_mem_read_ptr(it, head_p, &frame_p, it->ptr_bytes)) {
            return true;
        }
        if (frame_p.alloc_id == 0u) {
            pir_interp_fail(it, PIR_INTERP_TRAP, "unhandled exception (empty shadow stack)");
            return true;
        }
        /* Pop @__pir_exc_head = frame->prev (matching native runtime/pir_rt.c). */
        PirPtr prev_p = { 0u, 0 };
        if (!pir_interp_mem_read_ptr(it, frame_p, &prev_p, it->ptr_bytes) ||
            !pir_interp_mem_write_ptr(it, head_p, prev_p, it->ptr_bytes)) {
            return true;
        }
        /* Store exception payload at frame.exn (offset = ptr_bytes). */
        PirPtr exn_slot, jb_slot;
        if (!pir_ptr_offset_checked(it, frame_p, (int64_t)it->ptr_bytes, &exn_slot) ||
            !pir_ptr_offset_checked(it, frame_p, (int64_t)(2u * it->ptr_bytes), &jb_slot)) {
            return true;
        }
        if (!pir_interp_mem_write_ptr(it, exn_slot, exn, it->ptr_bytes)) {
            return true;
        }
        it->unwinding        = true;
        it->unwind_target_jb = jb_slot;
        it->unwind_exn       = exn;
        return true;
    }
    if (strcmp(name, "__divhi3") == 0 || strcmp(name, "__udivhi3") == 0 ||
        strcmp(name, "__modhi3") == 0 || strcmp(name, "__umodhi3") == 0) {
        shim_hi3(it, name, args, arg_count, ret_ty, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "__divsi3") == 0 || strcmp(name, "__udivsi3") == 0 ||
        strcmp(name, "__modsi3") == 0 || strcmp(name, "__umodsi3") == 0) {
        shim_si3(it, name, args, arg_count, out_rets, out_ret_cap);
        return true;
    }
    if (strcmp(name, "__pir_divti3") == 0 || strcmp(name, "__pir_udivti3") == 0 ||
        strcmp(name, "__pir_modti3") == 0 || strcmp(name, "__pir_umodti3") == 0) {
        shim_ti3(it, name, args, arg_count);
        return true;
    }
    if (strcmp(name, "__divdi3") == 0 || strcmp(name, "__udivdi3") == 0 ||
        strcmp(name, "__moddi3") == 0 || strcmp(name, "__umoddi3") == 0) {
        shim_di3(it, name, args, arg_count, out_rets, out_ret_cap);
        return true;
    }
    if (shim_pir_atomic(it, name, args, arg_count, ret_ty, out_rets, out_ret_cap, mib)) {
        return true;
    }
    /* Standard C99 libm FP math shims (works on native FP & soft-float 16/32/64-bit targets). */
    {
        enum {
            LIBM_NONE = 0, LIBM_FABS, LIBM_SQRT, LIBM_FLOOR, LIBM_CEIL, LIBM_TRUNC, LIBM_ROUND,
            LIBM_FMOD, LIBM_FMA
        } op = LIBM_NONE;
        bool is_f32 = false;
        if (strcmp(name, "fabs") == 0)       { op = LIBM_FABS; }
        else if (strcmp(name, "fabsf") == 0) { op = LIBM_FABS; is_f32 = true; }
        else if (strcmp(name, "sqrt") == 0)  { op = LIBM_SQRT; }
        else if (strcmp(name, "sqrtf") == 0) { op = LIBM_SQRT; is_f32 = true; }
        else if (strcmp(name, "floor") == 0) { op = LIBM_FLOOR; }
        else if (strcmp(name, "floorf") == 0){ op = LIBM_FLOOR; is_f32 = true; }
        else if (strcmp(name, "ceil") == 0)  { op = LIBM_CEIL; }
        else if (strcmp(name, "ceilf") == 0) { op = LIBM_CEIL; is_f32 = true; }
        else if (strcmp(name, "trunc") == 0) { op = LIBM_TRUNC; }
        else if (strcmp(name, "truncf") == 0){ op = LIBM_TRUNC; is_f32 = true; }
        else if (strcmp(name, "round") == 0) { op = LIBM_ROUND; }
        else if (strcmp(name, "roundf") == 0){ op = LIBM_ROUND; is_f32 = true; }
        else if (strcmp(name, "fmod") == 0)  { op = LIBM_FMOD; }
        else if (strcmp(name, "fmodf") == 0) { op = LIBM_FMOD; is_f32 = true; }
        else if (strcmp(name, "fma") == 0)   { op = LIBM_FMA; }
        else if (strcmp(name, "fmaf") == 0)  { op = LIBM_FMA; is_f32 = true; }
        if (op != LIBM_NONE) {
            uint32_t arity = (op == LIBM_FMA) ? 3u : (op == LIBM_FMOD ? 2u : 1u);
            bool hw_fp  = (it->target == NULL || it->target->caps.has_hw_fp);
            uint32_t bits = is_f32 ? 32u : 64u;
            uint32_t ai = 0u;
            uint64_t b0 = 0u, b1 = 0u, b2 = 0u;
            bool ok = false;
            if (hw_fp) {
                if (ai + arity <= arg_count) {
                    b0 = pir_val_get_u64(&args[ai++]);
                    if (arity >= 2u) b1 = pir_val_get_u64(&args[ai++]);
                    if (arity >= 3u) b2 = pir_val_get_u64(&args[ai++]);
                    ok = true;
                }
            } else {
                ok = shim_read_int_arg(it, args, arg_count, &ai, bits, &b0);
                if (ok && arity >= 2u) ok = shim_read_int_arg(it, args, arg_count, &ai, bits, &b1);
                if (ok && arity >= 3u) ok = shim_read_int_arg(it, args, arg_count, &ai, bits, &b2);
            }
            if (ok) {
                if (is_f32) {
                    uint32_t u0 = (uint32_t)b0, u1 = (uint32_t)b1, u2 = (uint32_t)b2;
                    float f0 = 0.0f, f1 = 0.0f, f2 = 0.0f, fr = 0.0f;
                    memcpy(&f0, &u0, 4u);
                    switch (op) {
                        case LIBM_FABS:  fr = fabsf(f0);  break;
                        case LIBM_FMA:   memcpy(&f1, &u1, 4u); memcpy(&f2, &u2, 4u); fr = fmaf(f0, f1, f2); break;
                        case LIBM_FMOD:  memcpy(&f1, &u1, 4u); fr = fmodf(f0, f1); break;
                        case LIBM_SQRT:  fr = sqrtf(f0);  break;
                        case LIBM_FLOOR: fr = floorf(f0); break;
                        case LIBM_CEIL:  fr = ceilf(f0);  break;
                        case LIBM_TRUNC: fr = truncf(f0); break;
                        case LIBM_ROUND: fr = roundf(f0); break;
                        case LIBM_NONE:  break;
                    }
                    uint32_t rb = 0u;
                    memcpy(&rb, &fr, 4u);
                    shim_return_u32(it->target, rb, out_rets, out_ret_cap);
                } else {
                    double d0 = 0.0, d1 = 0.0, d2 = 0.0, dr = 0.0;
                    memcpy(&d0, &b0, 8u);
                    switch (op) {
                        case LIBM_FABS:  dr = fabs(d0);  break;
                        case LIBM_FMA:   memcpy(&d1, &b1, 8u); memcpy(&d2, &b2, 8u); dr = fma(d0, d1, d2); break;
                        case LIBM_FMOD:  memcpy(&d1, &b1, 8u); dr = fmod(d0, d1); break;
                        case LIBM_SQRT:  dr = sqrt(d0);  break;
                        case LIBM_FLOOR: dr = floor(d0); break;
                        case LIBM_CEIL:  dr = ceil(d0);  break;
                        case LIBM_TRUNC: dr = trunc(d0); break;
                        case LIBM_ROUND: dr = round(d0); break;
                        case LIBM_NONE:  break;
                    }
                    uint64_t rb = 0u;
                    memcpy(&rb, &dr, 8u);
                    shim_return_u64(it->target, rb, out_rets, out_ret_cap);
                }
            }
            return true;
        }
    }
    return false;
}
