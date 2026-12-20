/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 16: nanopb Protocol Buffers Codec (v0.4.9, zlib)
 *   Upstream: nanopb/nanopb (zero-malloc embedded Protobuf encoder/decoder).
 *   Encodes and decodes nested MCU telemetry frames (varint, sint32 zigzag,
 *   fixed32, strings, repeated submessages) with round-trip verification.
 */

#include "emb_bench.h"
#include <string.h>

#define PB_NO_ERRMSG 1
#define PB_NO_PACKED_STRUCTS 1
#define PB_PROGMEM
#define PB_PROGMEM_READU32(x) (x)

#include "../.upstream/emb_nanopb/pb_common.c"
#include "../.upstream/emb_nanopb/pb_encode.c"
#include "../.upstream/emb_nanopb/pb_decode.c"

typedef struct {
    uint32_t channel;
    int32_t  reading;
    uint32_t flags;
} SensorSample;

typedef struct {
    uint32_t     device_id;
    uint32_t     uptime_ms;
    int32_t      temp_mc;
    bool         has_alert;
    char         tag[16];
    pb_size_t    samples_count;
    SensorSample samples[6];
} TelemetryPacket;

#define SensorSample_FIELDLIST(X, a) \
    X(a, STATIC, SINGULAR, UINT32,  channel, 1) \
    X(a, STATIC, SINGULAR, SINT32,  reading, 2) \
    X(a, STATIC, SINGULAR, FIXED32, flags,   3)
#define SensorSample_CALLBACK NULL
#define SensorSample_DEFAULT  NULL

#define TelemetryPacket_FIELDLIST(X, a) \
    X(a, STATIC, SINGULAR, UINT32,  device_id, 1) \
    X(a, STATIC, SINGULAR, UINT32,  uptime_ms, 2) \
    X(a, STATIC, SINGULAR, SINT32,  temp_mc,   3) \
    X(a, STATIC, SINGULAR, BOOL,    has_alert, 4) \
    X(a, STATIC, SINGULAR, STRING,  tag,       5) \
    X(a, STATIC, REPEATED, MESSAGE, samples,   6)
#define TelemetryPacket_CALLBACK NULL
#define TelemetryPacket_DEFAULT  NULL
#define TelemetryPacket_samples_MSGTYPE SensorSample

PB_BIND(SensorSample, SensorSample, AUTO)
PB_BIND(TelemetryPacket, TelemetryPacket, AUTO)

#if EMB_TINY
#define ROUNDS 4u
#else
#define ROUNDS 40u
#endif

static uint8_t g_wire[256];
static TelemetryPacket g_tx;
static TelemetryPacket g_rx;

int main(void) {
    uint32_t chk = UINT32_C(2166136261);

    for (uint32_t r = 0; r < ROUNDS; ++r) {
        memset(&g_tx, 0, sizeof(g_tx));
        g_tx.device_id = 0x1000u + r;
        g_tx.uptime_ms = 50000u + r * 1023u;
        g_tx.temp_mc   = 23450 - (int32_t)(r * 137u);
        g_tx.has_alert = ((r & 3u) == 0u);
        g_tx.tag[0] = 'n'; g_tx.tag[1] = 'o'; g_tx.tag[2] = 'd'; g_tx.tag[3] = 'e';
        g_tx.tag[4] = '_'; g_tx.tag[5] = (char)('0' + (r % 10u)); g_tx.tag[6] = '\0';
        g_tx.samples_count = 6u;
        for (uint32_t i = 0; i < 6u; ++i) {
            g_tx.samples[i].channel = i + 1u;
            g_tx.samples[i].reading = (int32_t)((r * 31u + i * 97u) % 2000u) - 1000;
            g_tx.samples[i].flags   = UINT32_C(0xA5000000) | (r << 8) | i;
        }

        pb_ostream_t os = pb_ostream_from_buffer(g_wire, sizeof(g_wire));
        if (!pb_encode(&os, &TelemetryPacket_msg, &g_tx)) {
            chk = 0xDEAD0016u;
            break;
        }
        size_t wlen = os.bytes_written;

        memset(&g_rx, 0, sizeof(g_rx));
        pb_istream_t is = pb_istream_from_buffer(g_wire, wlen);
        if (!pb_decode(&is, &TelemetryPacket_msg, &g_rx)) {
            chk = 0xDEAD0116u;
            break;
        }
        if (g_rx.device_id != g_tx.device_id ||
            g_rx.temp_mc != g_tx.temp_mc ||
            g_rx.samples_count != g_tx.samples_count ||
            g_rx.samples[5].reading != g_tx.samples[5].reading) {
            chk = 0xDEAD0216u;
            break;
        }
        chk = emb_fnv1a_u32(chk, (uint32_t)wlen);
        chk = emb_fnv1a_bytes(g_wire, wlen, chk);
    }
    emb_print_chk(chk);
    return 0;
}
