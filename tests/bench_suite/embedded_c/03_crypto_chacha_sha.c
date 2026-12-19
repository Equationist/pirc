/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 03: Firmware Crypto (ChaCha20 + SHA-256 + AES-128)
 *   Real TLS/OTA/secure-boot cryptographic primitives:
 *   RFC 8439 ChaCha20, FIPS 180-4 SHA-256, and FIPS 197 AES-128 block cipher.
 */

#include "emb_bench.h"

#if EMB_TINY
#define MSG_BYTES 128
#define AES_BLKS  4
#else
#define MSG_BYTES 1024
#define AES_BLKS  32
#endif

static uint8_t msg[MSG_BYTES];

static inline uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}
static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t load_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* ---- RFC 8439 ChaCha20 ---- */
#define QR(a, b, c, d) do { \
    a += b; d ^= a; d = rotl32(d, 16); \
    c += d; b ^= c; b = rotl32(b, 12); \
    a += b; d ^= a; d = rotl32(d,  8); \
    c += d; b ^= c; b = rotl32(b,  7); \
} while (0)

static void chacha20_xor(uint8_t *buf, size_t len, const uint32_t key[8], const uint32_t nonce[3]) {
    uint32_t ctr = 1u;
    size_t off = 0u;
    while (off < len) {
        uint32_t st[16] = {
            UINT32_C(0x61707865), UINT32_C(0x3320646e), UINT32_C(0x79622d32), UINT32_C(0x6b206574),
            key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
            ctr, nonce[0], nonce[1], nonce[2]
        };
        uint32_t x[16];
        for (int i = 0; i < 16; ++i) x[i] = st[i];
        for (int r = 0; r < 10; ++r) {
            QR(x[0], x[4], x[ 8], x[12]); QR(x[1], x[5], x[ 9], x[13]);
            QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
            QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]);
            QR(x[2], x[7], x[ 8], x[13]); QR(x[3], x[4], x[ 9], x[14]);
        }
        for (int i = 0; i < 16; ++i) {
            uint32_t w = x[i] + st[i];
            for (int b = 0; b < 4 && off < len; ++b, ++off) {
                buf[off] ^= (uint8_t)((w >> (b * 8)) & 0xFFu);
            }
        }
        ctr++;
    }
}

/* ---- FIPS 180-4 SHA-256 ---- */
static const uint32_t SHA_K[64] = {
    0x428a2f98UL,0x71374491UL,0xb5c0fbcfUL,0xe9b5dba5UL,0x3956c25bUL,0x59f111f1UL,0x923f82a4UL,0xab1c5ed5UL,
    0xd807aa98UL,0x12835b01UL,0x243185beUL,0x550c7dc3UL,0x72be5d74UL,0x80deb1feUL,0x9bdc06a7UL,0xc19bf174UL,
    0xe49b69c1UL,0xefbe4786UL,0x0fc19dc6UL,0x240ca1ccUL,0x2de92c6fUL,0x4a7484aaUL,0x5cb0a9dcUL,0x76f988daUL,
    0x983e5152UL,0xa831c66dUL,0xb00327c8UL,0xbf597fc7UL,0xc6e00bf3UL,0xd5a79147UL,0x06ca6351UL,0x14292967UL,
    0x27b70a85UL,0x2e1b2138UL,0x4d2c6dfcUL,0x53380d13UL,0x650a7354UL,0x766a0abbUL,0x81c2c92eUL,0x92722c85UL,
    0xa2bfe8a1UL,0xa81a664bUL,0xc24b8b70UL,0xc76c51a3UL,0xd192e819UL,0xd6990624UL,0xf40e3585UL,0x106aa070UL,
    0x19a4c116UL,0x1e376c08UL,0x2748774cUL,0x34b0bcb5UL,0x391c0cb3UL,0x4ed8aa4aUL,0x5b9cca4fUL,0x682e6ff3UL,
    0x748f82eeUL,0x78a5636fUL,0x84c87814UL,0x8cc70208UL,0x90befffaUL,0xa4506cebUL,0xbef9a3f7UL,0xc67178f2UL
};

static void sha256_blocks(const uint8_t *data, size_t nblocks, uint32_t h[8]) {
    h[0]=0x6a09e667UL; h[1]=0xbb67ae85UL; h[2]=0x3c6ef372UL; h[3]=0xa54ff53aUL;
    h[4]=0x510e527fUL; h[5]=0x9b05688cUL; h[6]=0x1f83d9abUL; h[7]=0x5be0cd19UL;
    uint32_t w[64];
    for (size_t blk = 0; blk < nblocks; ++blk) {
        const uint8_t *p = data + blk * 64u;
        for (int i = 0; i < 16; ++i) w[i] = load_be32(p + i * 4);
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0], b=h[1], c=h[2], d=h[3], e=h[4], f=h[5], g=h[6], hh=h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + SHA_K[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
}

/* ---- FIPS 197 AES-128 ---- */
static const uint8_t AES_SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static inline uint8_t xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static void aes128_encrypt(uint8_t st[16], const uint8_t rk[176]) {
    for (int i = 0; i < 16; ++i) st[i] ^= rk[i];
    for (int r = 1; r <= 10; ++r) {
        for (int i = 0; i < 16; ++i) st[i] = AES_SBOX[st[i]];
        /* ShiftRows */
        uint8_t t;
        t = st[1];  st[1]  = st[5];  st[5]  = st[9];  st[9]  = st[13]; st[13] = t;
        t = st[2];  st[2]  = st[10]; st[10] = t;
        t = st[6];  st[6]  = st[14]; st[14] = t;
        t = st[15]; st[15] = st[11]; st[11] = st[7];  st[7]  = st[3];  st[3]  = t;
        if (r < 10) {
            for (int c = 0; c < 4; ++c) {
                uint8_t a0 = st[c*4+0], a1 = st[c*4+1], a2 = st[c*4+2], a3 = st[c*4+3];
                uint8_t xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                st[c*4+0] ^= (uint8_t)(xr ^ xtime((uint8_t)(a0 ^ a1)));
                st[c*4+1] ^= (uint8_t)(xr ^ xtime((uint8_t)(a1 ^ a2)));
                st[c*4+2] ^= (uint8_t)(xr ^ xtime((uint8_t)(a2 ^ a3)));
                st[c*4+3] ^= (uint8_t)(xr ^ xtime((uint8_t)(a3 ^ a0)));
            }
        }
        const uint8_t *k = rk + r * 16;
        for (int i = 0; i < 16; ++i) st[i] ^= k[i];
    }
}

int main(void) {
    for (int i = 0; i < MSG_BYTES; ++i) msg[i] = (uint8_t)((i * 37 + 11) & 0xFF);
    const uint32_t key[8] = {
        0x03020100UL, 0x07060504UL, 0x0b0a0908UL, 0x0f0e0d0cUL,
        0x13121110UL, 0x17161514UL, 0x1b1a1918UL, 0x1f1e1d1cUL
    };
    const uint32_t nonce[3] = { 0x09000000UL, 0x4a000000UL, 0x00000000UL };

    chacha20_xor(msg, MSG_BYTES, key, nonce);

    uint32_t digest[8];
    sha256_blocks(msg, MSG_BYTES / 64u, digest);

    /* AES-128 key schedule (11 round keys = 176 bytes) */
    uint8_t rk[176];
    static const uint8_t rcon[10] = { 0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36 };
    for (int i = 0; i < 16; ++i) rk[i] = (uint8_t)((i * 13 + 7) & 0xFF);
    for (int r = 1; r <= 10; ++r) {
        uint8_t *prev = rk + (r - 1) * 16;
        uint8_t *cur  = rk + r * 16;
        cur[0] = (uint8_t)(prev[0] ^ AES_SBOX[prev[13]] ^ rcon[r - 1]);
        cur[1] = (uint8_t)(prev[1] ^ AES_SBOX[prev[14]]);
        cur[2] = (uint8_t)(prev[2] ^ AES_SBOX[prev[15]]);
        cur[3] = (uint8_t)(prev[3] ^ AES_SBOX[prev[12]]);
        for (int j = 4; j < 16; ++j) cur[j] = (uint8_t)(prev[j] ^ cur[j - 4]);
    }
    uint8_t blk[16];
    for (int i = 0; i < 16; ++i) blk[i] = msg[i];
    for (int b = 0; b < AES_BLKS; ++b) {
        aes128_encrypt(blk, rk);
    }

    uint32_t chk = UINT32_C(2166136261);
    for (int i = 0; i < 8; ++i) chk = emb_fnv1a_u32(chk, digest[i]);
    chk = emb_fnv1a_bytes(blk, 16u, chk);
    chk = emb_fnv1a_u32(chk, load_le32(msg + MSG_BYTES - 4));
    emb_print_chk(chk);
    return 0;
}
