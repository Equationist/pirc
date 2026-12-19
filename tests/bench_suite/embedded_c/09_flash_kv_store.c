/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 09: LittleFS/NVS-Style NOR-Flash Key-Value Store
 *   Authentic MCU persistent storage middleware: simulated NOR flash sectors
 *   with 0xFF erase and bit-clear write semantics, CRC-8 TLV record framing,
 *   key updates/deletes, sector compaction/GC, and wear-leveling counters.
 */

#include "emb_bench.h"

#if EMB_TINY
#define NUM_SECTORS 4
#define SECTOR_SZ   256
#define NOPS        64
#define NKEYS       16
#else
#define NUM_SECTORS 8
#define SECTOR_SZ   512
#define NOPS        240
#define NKEYS       32
#endif

#define REC_MAGIC   0xA5u
#define FLAG_VALID  0x01u
#define FLAG_DEL    0x02u

/* Simulated NOR flash memory + erase count table */
static uint8_t  flash_mem[NUM_SECTORS][SECTOR_SZ];
static uint16_t erase_cnt[NUM_SECTORS];
static uint8_t  active_sec = 0u;
static uint16_t write_off  = 0u;

static uint8_t crc8_smbus(const uint8_t *p, size_t n) {
    uint8_t crc = 0u;
    for (size_t i = 0u; i < n; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x80u) crc = (uint8_t)((crc << 1) ^ 0x07u);
            else             crc = (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static void flash_erase_sector(uint8_t sec) {
    for (int i = 0; i < SECTOR_SZ; ++i) flash_mem[sec][i] = 0xFFu;
    erase_cnt[sec]++;
}

/* NOR flash program: can only clear bits (1 -> 0) */
static void flash_program(uint8_t sec, uint16_t off, const uint8_t *data, size_t len) {
    for (size_t i = 0u; i < len; ++i) {
        flash_mem[sec][off + i] &= data[i];
    }
}

/* Record header: [magic:1][flags:1][key_lo:1][key_hi:1][len:1][crc8:1] = 6 bytes */
static bool kv_append_raw(uint8_t sec, uint16_t *offp, uint16_t key,
                          uint8_t flags, const uint8_t *val, uint8_t len) {
    uint16_t need = (uint16_t)(6u + len);
    if ((uint16_t)(*offp + need) > SECTOR_SZ) return false;
    uint8_t hdr[6];
    hdr[0] = REC_MAGIC;
    hdr[1] = flags;
    hdr[2] = (uint8_t)(key & 0xFFu);
    hdr[3] = (uint8_t)(key >> 8);
    hdr[4] = len;
    uint8_t c = crc8_smbus(hdr, 5u);
    for (uint8_t i = 0u; i < len; ++i) {
        uint8_t b = val[i];
        c ^= b;
        for (int bit = 0; bit < 8; ++bit) {
            c = (c & 0x80u) ? (uint8_t)((c << 1) ^ 0x07u) : (uint8_t)(c << 1);
        }
    }
    hdr[5] = c;
    flash_program(sec, *offp, hdr, 6u);
    if (len > 0u) flash_program(sec, (uint16_t)(*offp + 6u), val, len);
    *offp = (uint16_t)(*offp + need);
    return true;
}

static bool kv_get_in_sector(uint8_t sec, uint16_t key, uint8_t *out, uint8_t *out_len) {
    uint16_t off = 0u;
    bool found = false;
    while (off + 6u <= SECTOR_SZ) {
        const uint8_t *p = &flash_mem[sec][off];
        if (p[0] == 0xFFu) break; /* unwritten erased tail */
        if (p[0] != REC_MAGIC) break;
        uint8_t flags = p[1];
        uint16_t rkey = (uint16_t)p[2] | (uint16_t)((uint16_t)p[3] << 8);
        uint8_t rlen  = p[4];
        if ((uint16_t)(off + 6u + rlen) > SECTOR_SZ) break;

        /* Verify record CRC-8 */
        uint8_t c = crc8_smbus(p, 5u);
        for (uint8_t i = 0u; i < rlen; ++i) {
            c ^= p[6u + i];
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 0x80u) ? (uint8_t)((c << 1) ^ 0x07u) : (uint8_t)(c << 1);
            }
        }
        if (c == p[5] && rkey == key) {
            if (flags == FLAG_DEL) {
                found = false;
                *out_len = 0u;
            } else if (flags == FLAG_VALID) {
                for (uint8_t i = 0u; i < rlen; ++i) out[i] = p[6u + i];
                *out_len = rlen;
                found = true;
            }
        }
        off = (uint16_t)(off + 6u + rlen);
    }
    return found;
}

/* Compact live keys from active_sec into least-worn spare sector */
static void kv_gc_compact(void) {
    uint8_t dst = (uint8_t)((active_sec + 1u) % NUM_SECTORS);
    for (uint8_t s = 0u; s < NUM_SECTORS; ++s) {
        if (s != active_sec && erase_cnt[s] < erase_cnt[dst]) dst = s;
    }
    flash_erase_sector(dst);
    uint16_t dst_off = 0u;
    uint8_t tmp[24];
    uint8_t tlen = 0u;

    for (uint16_t k = 0u; k < NKEYS; ++k) {
        if (kv_get_in_sector(active_sec, k, tmp, &tlen)) {
            kv_append_raw(dst, &dst_off, k, FLAG_VALID, tmp, tlen);
        }
    }
    flash_erase_sector(active_sec);
    active_sec = dst;
    write_off  = dst_off;
}

static void kv_put(uint16_t key, const uint8_t *val, uint8_t len) {
    if (!kv_append_raw(active_sec, &write_off, key, FLAG_VALID, val, len)) {
        kv_gc_compact();
        kv_append_raw(active_sec, &write_off, key, FLAG_VALID, val, len);
    }
}

static void kv_del(uint16_t key) {
    if (!kv_append_raw(active_sec, &write_off, key, FLAG_DEL, NULL, 0u)) {
        kv_gc_compact();
    }
}

int main(void) {
    for (uint8_t s = 0u; s < NUM_SECTORS; ++s) {
        erase_cnt[s] = 0u;
        flash_erase_sector(s);
    }
    active_sec = 0u;
    write_off  = 0u;

    uint32_t seed = UINT32_C(0xCAFEBABE);
    uint32_t chk  = UINT32_C(2166136261);
    uint8_t val[16];
    uint8_t rd[24];

    for (int op = 0; op < NOPS; ++op) {
        seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
        uint16_t key = (uint16_t)((seed >> 8) & (uint32_t)(NKEYS - 1));
        uint8_t kind = (uint8_t)(seed & 7u);

        if (kind < 5u) {
            uint8_t len = (uint8_t)(4u + ((seed >> 16) & 7u));
            for (uint8_t i = 0u; i < len; ++i) {
                val[i] = (uint8_t)((seed >> (i & 15)) ^ (uint32_t)(op + i * 19));
            }
            kv_put(key, val, len);
        } else if (kind == 5u) {
            kv_del(key);
        } else {
            uint8_t rlen = 0u;
            if (kv_get_in_sector(active_sec, key, rd, &rlen)) {
                chk = emb_fnv1a_bytes(rd, rlen, chk);
            } else {
                chk = emb_fnv1a_u32(chk, (uint32_t)key ^ UINT32_C(0x55));
            }
        }
    }

    for (uint16_t k = 0u; k < NKEYS; ++k) {
        uint8_t rlen = 0u;
        if (kv_get_in_sector(active_sec, k, rd, &rlen)) {
            chk = emb_fnv1a_bytes(rd, rlen, chk);
        }
    }
    for (uint8_t s = 0u; s < NUM_SECTORS; ++s) {
        chk = emb_fnv1a_u32(chk, erase_cnt[s]);
    }
    emb_print_chk(chk);
    return 0;
}
