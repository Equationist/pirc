/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 07: Fieldbus / UART-CAN-Modbus Firmware
 *   Authentic microcontroller communications workload: power-of-2 ring buffer,
 *   COBS byte-stuffing/unstuffing, CAN/J1939 arbitrary bit-offset signal
 *   packing & unpacking (DBC-style), and Modbus-RTU frame dispatch + CRC-16.
 */

#include "emb_bench.h"

#if EMB_TINY
#define RING_SZ   64
#define NFRAMES   16
#define NREGS     16
#else
#define RING_SZ   256
#define NFRAMES   120
#define NREGS     64
#endif

#define RING_MASK (RING_SZ - 1u)

typedef struct {
    uint8_t  buf[RING_SZ];
    uint16_t head;
    uint16_t tail;
} RingBuf;

static RingBuf rx_ring;
static uint16_t modbus_regs[NREGS];
static uint8_t raw_buf[48];
static uint8_t cobs_buf[56];
static uint8_t dec_buf[48];

static inline bool ring_push(RingBuf *r, uint8_t b) {
    uint16_t next = (uint16_t)((r->head + 1u) & RING_MASK);
    if (next == r->tail) return false;
    r->buf[r->head] = b;
    r->head = next;
    return true;
}

static inline bool ring_pop(RingBuf *r, uint8_t *out) {
    if (r->tail == r->head) return false;
    *out = r->buf[r->tail];
    r->tail = (uint16_t)((r->tail + 1u) & RING_MASK);
    return true;
}

/* COBS (Consistent Overhead Byte Stuffing) encode & decode */
static size_t cobs_encode(const uint8_t *src, size_t len, uint8_t *dst) {
    size_t code_idx = 0u;
    size_t write_idx = 1u;
    uint8_t code = 1u;
    for (size_t i = 0u; i < len; ++i) {
        if (src[i] == 0u) {
            dst[code_idx] = code;
            code_idx = write_idx++;
            code = 1u;
        } else {
            dst[write_idx++] = src[i];
            code++;
            if (code == 0xFFu) {
                dst[code_idx] = code;
                code_idx = write_idx++;
                code = 1u;
            }
        }
    }
    dst[code_idx] = code;
    dst[write_idx++] = 0u; /* frame delimiter */
    return write_idx;
}

static size_t cobs_decode(const uint8_t *src, size_t len, uint8_t *dst) {
    size_t read_idx = 0u;
    size_t write_idx = 0u;
    while (read_idx < len) {
        uint8_t code = src[read_idx++];
        if (code == 0u) break;
        for (uint8_t i = 1u; i < code && read_idx < len; ++i) {
            dst[write_idx++] = src[read_idx++];
        }
        if (code < 0xFFu && read_idx < len && src[read_idx] != 0u) {
            dst[write_idx++] = 0u;
        }
    }
    return write_idx;
}

/* CAN/J1939 arbitrary bit-offset, bit-width (1..24) little-endian signal codec */
static void can_pack_bits(uint8_t *frame, uint8_t start_bit, uint8_t bit_len, uint32_t val) {
    for (uint8_t b = 0u; b < bit_len; ++b) {
        uint8_t pos = (uint8_t)(start_bit + b);
        uint8_t byte_i = (uint8_t)(pos >> 3);
        uint8_t bit_i  = (uint8_t)(pos & 7u);
        if ((val >> b) & 1u) frame[byte_i] |= (uint8_t)(1u << bit_i);
        else                 frame[byte_i] &= (uint8_t)~(1u << bit_i);
    }
}

static uint32_t can_unpack_bits(const uint8_t *frame, uint8_t start_bit, uint8_t bit_len) {
    uint32_t val = 0u;
    for (uint8_t b = 0u; b < bit_len; ++b) {
        uint8_t pos = (uint8_t)(start_bit + b);
        uint8_t byte_i = (uint8_t)(pos >> 3);
        uint8_t bit_i  = (uint8_t)(pos & 7u);
        if ((frame[byte_i] >> bit_i) & 1u) {
            val |= (UINT32_C(1) << b);
        }
    }
    return val;
}

/* Modbus-RTU reflected CRC-16 (poly 0xA001) */
static uint16_t modbus_crc16(const uint8_t *p, size_t n) {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0u; i < n; ++i) {
        crc ^= (uint16_t)p[i];
        for (int b = 0; b < 8; ++b) {
            if (crc & 1u) crc = (uint16_t)((crc >> 1) ^ 0xA001u);
            else          crc = (uint16_t)(crc >> 1);
        }
    }
    return crc;
}

static uint32_t modbus_handle_frame(const uint8_t *req, size_t len) {
    if (len < 6u) return 0u;
    uint16_t rx_crc = (uint16_t)req[len - 2u] | (uint16_t)((uint16_t)req[len - 1u] << 8);
    if (modbus_crc16(req, len - 2u) != rx_crc) return UINT32_C(0xDEAD);

    uint8_t func = req[1];
    uint16_t addr = (uint16_t)(((uint16_t)req[2] << 8) | req[3]);
    uint16_t param = (uint16_t)(((uint16_t)req[4] << 8) | req[5]);
    uint32_t acc = 0u;

    if (func == 0x03u) { /* Read Holding Registers */
        uint16_t cnt = param;
        for (uint16_t k = 0u; k < cnt; ++k) {
            uint16_t idx = (uint16_t)((addr + k) % NREGS);
            acc = (acc * 33u) ^ modbus_regs[idx];
        }
    } else if (func == 0x06u) { /* Write Single Register */
        uint16_t idx = (uint16_t)(addr % NREGS);
        modbus_regs[idx] = param;
        acc = (uint32_t)idx ^ ((uint32_t)param << 8);
    } else if (func == 0x10u && len >= 9u) { /* Write Multiple Registers */
        uint16_t cnt = param;
        for (uint16_t k = 0u; k < cnt && (size_t)(7u + k * 2u + 1u) < len - 2u; ++k) {
            uint16_t v = (uint16_t)(((uint16_t)req[7u + k * 2u] << 8) | req[8u + k * 2u]);
            modbus_regs[(addr + k) % NREGS] = v;
            acc ^= v;
        }
    }
    return acc;
}

int main(void) {
    for (int i = 0; i < NREGS; ++i) {
        modbus_regs[i] = (uint16_t)(0x1000u + (uint16_t)(i * 137u));
    }

    uint32_t chk = UINT32_C(2166136261);
    uint32_t seed = UINT32_C(0x2468ACE1);

    for (int f = 0; f < NFRAMES; ++f) {
        seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);

        /* 1. Pack 5 CAN/J1939 bit-packed signals into 8-byte CAN payload */
        uint8_t can[8] = {0,0,0,0,0,0,0,0};
        uint32_t rpm    = (seed >> 4) & 0x3FFFu;   /* 14 bits @ bit 0 */
        uint32_t torque = (seed >> 18) & 0x3FFu;   /* 10 bits @ bit 14 */
        uint32_t temp   = (seed >> 8) & 0xFFu;     /*  8 bits @ bit 24 */
        uint32_t volt   = (seed >> 12) & 0x1FFFu;  /* 13 bits @ bit 32 */
        uint32_t flags  = (seed >> 25) & 0x7Fu;    /*  7 bits @ bit 45 */
        can_pack_bits(can,  0, 14, rpm);
        can_pack_bits(can, 14, 10, torque);
        can_pack_bits(can, 24,  8, temp);
        can_pack_bits(can, 32, 13, volt);
        can_pack_bits(can, 45,  7, flags);

        /* 2. Build a Modbus-RTU request embedding CAN data */
        size_t mlen = 0u;
        raw_buf[0] = 0x01u;
        if ((f & 3) == 0) {
            raw_buf[1] = 0x06u;
            raw_buf[2] = 0u; raw_buf[3] = (uint8_t)(f % NREGS);
            raw_buf[4] = can[0]; raw_buf[5] = can[1];
            mlen = 6u;
        } else if ((f & 3) == 1) {
            raw_buf[1] = 0x10u;
            raw_buf[2] = 0u; raw_buf[3] = (uint8_t)(f % NREGS);
            raw_buf[4] = 0u; raw_buf[5] = 4u;
            raw_buf[6] = 8u;
            for (int k = 0; k < 8; ++k) raw_buf[7 + k] = can[k];
            mlen = 15u;
        } else {
            raw_buf[1] = 0x03u;
            raw_buf[2] = 0u; raw_buf[3] = (uint8_t)(f % NREGS);
            raw_buf[4] = 0u; raw_buf[5] = 6u;
            mlen = 6u;
        }
        uint16_t crc = modbus_crc16(raw_buf, mlen);
        raw_buf[mlen++] = (uint8_t)(crc & 0xFFu);
        raw_buf[mlen++] = (uint8_t)(crc >> 8);

        /* 3. COBS-encode, push through ring buffer, pop and COBS-decode */
        size_t clen = cobs_encode(raw_buf, mlen, cobs_buf);
        for (size_t i = 0u; i < clen; ++i) ring_push(&rx_ring, cobs_buf[i]);

        size_t rlen = 0u;
        uint8_t b = 0u;
        while (ring_pop(&rx_ring, &b)) {
            cobs_buf[rlen++] = b;
            if (b == 0u) break;
        }
        size_t dlen = cobs_decode(cobs_buf, rlen, dec_buf);

        /* 4. Dispatch Modbus frame and unpack CAN signals for verification */
        uint32_t mres = modbus_handle_frame(dec_buf, dlen);
        uint32_t u_rpm  = can_unpack_bits(can,  0, 14);
        uint32_t u_trq  = can_unpack_bits(can, 14, 10);
        uint32_t u_volt = can_unpack_bits(can, 32, 13);
        chk = emb_fnv1a_u32(chk, mres ^ (u_rpm << 16) ^ (u_trq << 6) ^ u_volt);
    }

    for (int i = 0; i < NREGS; ++i) {
        chk = emb_fnv1a_u32(chk, modbus_regs[i]);
    }
    emb_print_chk(chk);
    return 0;
}
