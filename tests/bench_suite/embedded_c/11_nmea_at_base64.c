/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 11: IoT GPS NMEA-0183 + AT-Command Parser & Base64 Codec
 *   Zero-libc microcontroller ASCII/string firmware: NMEA XOR checksum validation,
 *   comma-delimited field parsing, ASCII-to-fixed-point lat/lon conversion (no strtod),
 *   AT-command modem response parsing, compact integer formatter, and Base64 codec.
 */

#include "emb_bench.h"

#if EMB_TINY
#define NREPS 10
#else
#define NREPS 80
#endif

static const char *const NMEA_SENTENCES[4] = {
    "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47",
    "$GPGGA,123520,4807.142,N,01131.215,E,1,09,0.8,546.2,M,46.9,M,,*41",
    "$GPRMC,225446,A,4916.45,N,12311.12,W,000.5,054.7,191194,020.3,E*68",
    "$GPGGA,092750.000,5321.6802,N,00630.3372,W,1,8,1.03,61.7,M,55.2,M,,*76"
};

static const char *const AT_LINES[4] = {
    "+CSQ: 24,99",
    "+CEREG: 1,5,\"1A2B\",\"03C4D5E6\",7",
    "+QMTRECV: 0,142,\"iot/sensor/node7\",48",
    "+CBC: 0,87,4092"
};

static const char B64_ENC[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint8_t fmt_buf[128];
static uint8_t b64_buf[180];
static uint8_t dec_buf[128];

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool nmea_verify_checksum(const char *s) {
    if (s[0] != '$') return false;
    uint8_t xr = 0u;
    size_t i = 1u;
    while (s[i] != '\0' && s[i] != '*') {
        xr ^= (uint8_t)s[i++];
    }
    if (s[i] != '*' || s[i + 1] == '\0' || s[i + 2] == '\0') return false;
    int hi = hex_val(s[i + 1]);
    int lo = hex_val(s[i + 2]);
    if (hi < 0 || lo < 0) return false;
    return xr == (uint8_t)((hi << 4) | lo);
}

/* Parse decimal string like "4807.038" into scaled integer (x 1000) without float */
static int32_t parse_fixed_milli(const char *p, size_t len) {
    static const int16_t FRAC_W[3] = { 100, 10, 1 };
    int32_t whole = 0;
    int32_t frac  = 0;
    int fidx = 0;
    bool neg = false;
    bool in_frac = false;
    size_t i = 0u;
    if (i < len && p[i] == '-') { neg = true; i++; }
    for (; i < len; ++i) {
        char c = p[i];
        if (c == '.') { in_frac = true; continue; }
        if (c < '0' || c > '9') break;
        int d = c - '0';
        if (!in_frac) {
            whole = whole * 10 + d;
        } else if (fidx < 3) {
            frac += d * (int32_t)FRAC_W[fidx++];
        }
    }
    int32_t v = whole * 1000 + frac;
    return neg ? -v : v;
}

static uint32_t parse_nmea_sentence(const char *s, int32_t *lat_out, int32_t *lon_out) {
    uint32_t h = nmea_verify_checksum(s) ? 1u : 0u;
    int field = 0;
    size_t i = 0u;
    int32_t lat = 0, lon = 0;
    while (s[i] != '\0' && s[i] != '*') {
        size_t start = i;
        while (s[i] != '\0' && s[i] != ',' && s[i] != '*') i++;
        size_t flen = i - start;
        if (flen > 0u) {
            if (field == 2 || field == 3) {
                if (s[start] >= '0' && s[start] <= '9') lat = parse_fixed_milli(s + start, flen);
                else if (s[start] == 'S') lat = -lat;
            } else if (field == 4 || field == 5) {
                if (s[start] >= '0' && s[start] <= '9') lon = parse_fixed_milli(s + start, flen);
                else if (s[start] == 'W') lon = -lon;
            } else if (field == 9) {
                h ^= (uint32_t)parse_fixed_milli(s + start, flen);
            }
            h = emb_fnv1a_bytes((const uint8_t *)(s + start), flen, h ^ (uint32_t)field);
        }
        field++;
        if (s[i] == ',') i++;
    }
    *lat_out = lat;
    *lon_out = lon;
    return h;
}

static uint32_t parse_at_line(const char *s) {
    uint32_t acc = 0u;
    size_t i = 0u;
    /* Skip prefix up to ':' */
    while (s[i] != '\0' && s[i] != ':') {
        acc = acc * 31u + (uint32_t)(uint8_t)s[i++];
    }
    if (s[i] == ':') i++;
    while (s[i] != '\0') {
        while (s[i] == ' ' || s[i] == ',' || s[i] == '"') i++;
        if (s[i] == '\0') break;
        if (s[i] >= '0' && s[i] <= '9') {
            uint32_t v = 0u;
            while (s[i] >= '0' && s[i] <= '9') {
                v = v * 10u + (uint32_t)(s[i++] - '0');
            }
            acc = (acc ^ v) * UINT32_C(2654435761);
        } else {
            while (s[i] != '\0' && s[i] != ',' && s[i] != '"') {
                acc = (acc << 5) ^ (acc >> 3) ^ (uint32_t)(uint8_t)s[i++];
            }
        }
    }
    return acc;
}

/* Division-free decimal formatter (classic 8/16-bit MCU pow10 subtraction) */
static size_t fmt_i32(uint8_t *dst, int32_t v) {
    static const uint32_t POW10[10] = {
        UINT32_C(1000000000), UINT32_C(100000000), UINT32_C(10000000),
        UINT32_C(1000000),    UINT32_C(100000),    UINT32_C(10000),
        UINT32_C(1000),       UINT32_C(100),       UINT32_C(10),
        UINT32_C(1)
    };
    size_t pos = 0u;
    uint32_t uv;
    if (v < 0) {
        dst[pos++] = '-';
        uv = (uint32_t)(-(v + 1)) + 1u;
    } else {
        uv = (uint32_t)v;
    }
    bool started = false;
    for (int i = 0; i < 10; ++i) {
        uint32_t p = POW10[i];
        uint8_t d = 0u;
        /* Binary-stepped digit extraction (0..9) avoids 32-bit hardware/libgcc div */
        if (i > 0 && uv >= (p << 3)) { uv -= (p << 3); d += 8u; }
        if (uv >= (p << 2))          { uv -= (p << 2); d += 4u; }
        if (uv >= (p << 1))          { uv -= (p << 1); d += 2u; }
        if (uv >= p)                 { uv -= p;        d += 1u; }
        if (d != 0u || started || i == 9) {
            dst[pos++] = (uint8_t)('0' + d);
            started = true;
        }
    }
    return pos;
}

static size_t b64_encode(const uint8_t *src, size_t len, uint8_t *dst) {
    size_t i = 0u, o = 0u;
    while (i + 3u <= len) {
        uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        dst[o++] = (uint8_t)B64_ENC[(v >> 18) & 63u];
        dst[o++] = (uint8_t)B64_ENC[(v >> 12) & 63u];
        dst[o++] = (uint8_t)B64_ENC[(v >> 6)  & 63u];
        dst[o++] = (uint8_t)B64_ENC[v & 63u];
        i += 3u;
    }
    if (i < len) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1u < len) v |= (uint32_t)src[i + 1u] << 8;
        dst[o++] = (uint8_t)B64_ENC[(v >> 18) & 63u];
        dst[o++] = (uint8_t)B64_ENC[(v >> 12) & 63u];
        dst[o++] = (i + 1u < len) ? (uint8_t)B64_ENC[(v >> 6) & 63u] : (uint8_t)'=';
        dst[o++] = (uint8_t)'=';
    }
    return o;
}

static int b64_val(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode(const uint8_t *src, size_t len, uint8_t *dst) {
    size_t i = 0u, o = 0u;
    while (i + 4u <= len) {
        int a = b64_val(src[i]);
        int b = b64_val(src[i + 1]);
        int c = (src[i + 2] == '=') ? 0 : b64_val(src[i + 2]);
        int d = (src[i + 3] == '=') ? 0 : b64_val(src[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0) break;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        dst[o++] = (uint8_t)((v >> 16) & 0xFFu);
        if (src[i + 2] != '=') dst[o++] = (uint8_t)((v >> 8) & 0xFFu);
        if (src[i + 3] != '=') dst[o++] = (uint8_t)(v & 0xFFu);
        i += 4u;
    }
    return o;
}

int main(void) {
    uint32_t chk = UINT32_C(2166136261);

    for (int r = 0; r < NREPS; ++r) {
        int32_t lat = 0, lon = 0;
        uint32_t nh = parse_nmea_sentence(NMEA_SENTENCES[r & 3], &lat, &lon);
        uint32_t ah = parse_at_line(AT_LINES[(r + 1) & 3]);

        /* Format compact telemetry string without stdio/printf */
        size_t pos = 0u;
        fmt_buf[pos++] = 'L'; fmt_buf[pos++] = '=';
        pos += fmt_i32(fmt_buf + pos, lat + r * 7);
        fmt_buf[pos++] = ','; fmt_buf[pos++] = 'G'; fmt_buf[pos++] = '=';
        pos += fmt_i32(fmt_buf + pos, lon - r * 5);
        fmt_buf[pos++] = ','; fmt_buf[pos++] = 'A'; fmt_buf[pos++] = '=';
        pos += fmt_i32(fmt_buf + pos, (int32_t)(ah & 0xFFFFu));

        /* Base64 encode + decode roundtrip */
        size_t elen = b64_encode(fmt_buf, pos, b64_buf);
        size_t dlen = b64_decode(b64_buf, elen, dec_buf);
        uint32_t ok = (dlen == pos) ? 1u : 0u;
        for (size_t i = 0u; i < pos && ok; ++i) {
            if (dec_buf[i] != fmt_buf[i]) ok = 0u;
        }
        chk = emb_fnv1a_bytes(b64_buf, elen, chk ^ nh ^ ah ^ ok);
    }

    emb_print_chk(chk);
    return 0;
}
