/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 04: Communications & Protocols (CRC-16/32, CBOR/TLV, LwIP Checksum)
 *   Real IoT networking & telemetry stack kernel: bitwise/nibble CRC-16-CCITT & CRC-32,
 *   RFC 1071 IPv4/TCP ones'-complement checksum, and CBOR telemetry packet encode/decode.
 */

#include "emb_bench.h"

#if EMB_TINY
#define PKT_LEN  128
#define NREPS    8
#else
#define PKT_LEN  512
#define NREPS    40
#endif

static uint8_t pkt[PKT_LEN];
static uint8_t cbor[256];

static uint16_t crc16_ccitt(const uint8_t *p, size_t n) {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= (uint16_t)((uint16_t)p[i] << 8);
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x8000u) crc = (uint16_t)((crc << 1) ^ 0x1021u);
            else               crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

/* 16-entry nibble-table CRC-32 (IEEE 802.3) — standard flash-friendly MCU implementation */
static const uint32_t CRC32_NIB[16] = {
    0x00000000UL, 0x1db71064UL, 0x3b6e20c8UL, 0x26d930acUL,
    0x76dc4190UL, 0x6b6b51f4UL, 0x4db26158UL, 0x5005713cUL,
    0xedb88320UL, 0xf00f9344UL, 0xd6d6a3e8UL, 0xcb61b38cUL,
    0x9b64c2b0UL, 0x86d3d2d4UL, 0xa00ae278UL, 0xbdbdf21cUL
};

static uint32_t crc32_nibble(const uint8_t *p, size_t n) {
    uint32_t crc = UINT32_C(0xFFFFFFFF);
    for (size_t i = 0; i < n; ++i) {
        crc ^= (uint32_t)p[i];
        crc = (crc >> 4) ^ CRC32_NIB[crc & 0x0Fu];
        crc = (crc >> 4) ^ CRC32_NIB[crc & 0x0Fu];
    }
    return ~crc;
}

/* LwIP RFC 1071 Internet checksum */
static uint16_t inet_chksum(const uint8_t *p, size_t n) {
    uint32_t acc = 0u;
    size_t i = 0u;
    for (; i + 1u < n; i += 2u) {
        acc += (uint32_t)p[i] | ((uint32_t)p[i + 1u] << 8);
    }
    if (i < n) acc += (uint32_t)p[i];
    while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
    return (uint16_t)~acc;
}

/* Compact CBOR unsigned/byte-string encoder & decoder */
static size_t cbor_put_uint(uint8_t *out, uint8_t major, uint32_t val) {
    uint8_t mt = (uint8_t)(major << 5);
    if (val < 24u) {
        out[0] = (uint8_t)(mt | val);
        return 1u;
    } else if (val <= 0xFFu) {
        out[0] = (uint8_t)(mt | 24u);
        out[1] = (uint8_t)val;
        return 2u;
    } else if (val <= 0xFFFFu) {
        out[0] = (uint8_t)(mt | 25u);
        out[1] = (uint8_t)(val >> 8);
        out[2] = (uint8_t)(val & 0xFFu);
        return 3u;
    } else {
        out[0] = (uint8_t)(mt | 26u);
        out[1] = (uint8_t)(val >> 24);
        out[2] = (uint8_t)((val >> 16) & 0xFFu);
        out[3] = (uint8_t)((val >> 8) & 0xFFu);
        out[4] = (uint8_t)(val & 0xFFu);
        return 5u;
    }
}

static size_t cbor_get_uint(const uint8_t *in, uint8_t *major_out, uint32_t *val_out) {
    uint8_t b0 = in[0];
    *major_out = (uint8_t)(b0 >> 5);
    uint8_t ai = (uint8_t)(b0 & 31u);
    if (ai < 24u) { *val_out = ai; return 1u; }
    if (ai == 24u) { *val_out = in[1]; return 2u; }
    if (ai == 25u) { *val_out = ((uint32_t)in[1] << 8) | in[2]; return 3u; }
    *val_out = ((uint32_t)in[1] << 24) | ((uint32_t)in[2] << 16) |
               ((uint32_t)in[3] << 8) | in[4];
    return 5u;
}

int main(void) {
    for (int i = 0; i < PKT_LEN; ++i) pkt[i] = (uint8_t)((i * 53 + 17) & 0xFF);

    uint32_t chk = UINT32_C(2166136261);
    for (int r = 0; r < NREPS; ++r) {
        pkt[r % PKT_LEN] ^= (uint8_t)r;
        uint16_t c16 = crc16_ccitt(pkt, PKT_LEN);
        uint32_t c32 = crc32_nibble(pkt, PKT_LEN);
        uint16_t ip  = inet_chksum(pkt, PKT_LEN);

        /* Encode 12-item CBOR telemetry map */
        size_t pos = 0u;
        pos += cbor_put_uint(cbor + pos, 5u, 6u); /* map(6) */
        uint32_t vals[6] = {
            (uint32_t)r, (uint32_t)c16, c32, (uint32_t)ip,
            UINT32_C(102400) + (uint32_t)r * 13u, UINT32_C(42)
        };
        for (int k = 0; k < 6; ++k) {
            pos += cbor_put_uint(cbor + pos, 0u, (uint32_t)k);
            pos += cbor_put_uint(cbor + pos, 0u, vals[k]);
        }

        /* Decode and verify */
        size_t rp = 0u;
        uint8_t maj = 0u; uint32_t nitems = 0u;
        rp += cbor_get_uint(cbor + rp, &maj, &nitems);
        uint32_t dec_acc = nitems;
        for (uint32_t k = 0; k < nitems && rp < pos; ++k) {
            uint32_t kk = 0u, vv = 0u;
            rp += cbor_get_uint(cbor + rp, &maj, &kk);
            rp += cbor_get_uint(cbor + rp, &maj, &vv);
            dec_acc ^= (vv + kk * 31u);
        }
        chk = emb_fnv1a_u32(chk, dec_acc ^ c32 ^ ((uint32_t)c16 << 16) ^ (uint32_t)ip);
    }
    emb_print_chk(chk);
    return 0;
}
