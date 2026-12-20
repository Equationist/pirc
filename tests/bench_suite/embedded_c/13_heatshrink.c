/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 13: Heatshrink LZSS Streaming Codec (v0.4.1, ISC)
 *   Upstream: atomicobject/heatshrink (zero-malloc static embedded LZSS).
 *   Exercises sliding-window hash-indexed LZSS compression & streaming
 *   decompression with bit-exact round-trip verification inside tiny MCU SRAM.
 */

#include "emb_bench.h"
#include <string.h>

#define HEATSHRINK_DYNAMIC_ALLOC 0
#define HEATSHRINK_STATIC_INPUT_BUFFER_SIZE 32
#define HEATSHRINK_STATIC_WINDOW_BITS 8
#define HEATSHRINK_STATIC_LOOKAHEAD_BITS 4
#define HEATSHRINK_DEBUGGING_LOGS 0
#define HEATSHRINK_USE_INDEX 1

#define output_info hs_enc_output_info
#define st_yield_literal hs_enc_st_yield_literal
#include "../.upstream/emb_heatshrink/heatshrink_encoder.c"
#undef output_info
#undef st_yield_literal
#define output_info hs_dec_output_info
#define st_yield_literal hs_dec_st_yield_literal
#include "../.upstream/emb_heatshrink/heatshrink_decoder.c"
#undef output_info
#undef st_yield_literal

#if EMB_TINY
#define SRC_LEN   192u
#define COMP_CAP  288u
#define ROUNDS    2u
#else
#define SRC_LEN   512u
#define COMP_CAP  768u
#define ROUNDS    12u
#endif

static heatshrink_encoder g_enc;
static heatshrink_decoder g_dec;
static uint8_t g_src[SRC_LEN];
static uint8_t g_comp[COMP_CAP];
static uint8_t g_dec_out[SRC_LEN + 16u];

static void fill_telemetry(uint8_t seed) {
    static const char hdr[] = "TLM,ID=042,TEMP=23.45,PRES=1013.2,STAT=OK;";
    const size_t hlen = sizeof(hdr) - 1u;
    for (size_t i = 0; i < SRC_LEN; ++i) {
        if ((i & 63u) < hlen) {
            uint8_t c = (uint8_t)hdr[i & 63u];
            if ((i & 63u) == 9u) c = (uint8_t)('0' + ((i >> 6) + seed) % 10u);
            g_src[i] = c;
        } else {
            g_src[i] = (uint8_t)((i * 17u + seed * 13u) & 0x7Fu);
        }
    }
}

static size_t do_compress(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap) {
    heatshrink_encoder_reset(&g_enc);
    size_t sunk = 0u, polled = 0u;
    while (sunk < in_len) {
        size_t n = 0u;
        (void)heatshrink_encoder_sink(&g_enc, (uint8_t *)(in + sunk), in_len - sunk, &n);
        sunk += n;
        HSE_poll_res pres;
        size_t pn = 0u;
        do {
            pn = 0u;
            pres = heatshrink_encoder_poll(&g_enc, out + polled, out_cap - polled, &pn);
            polled += pn;
        } while (pres == HSER_POLL_MORE && pn > 0u);
    }
    HSE_finish_res fres;
    do {
        fres = heatshrink_encoder_finish(&g_enc);
        HSE_poll_res pres;
        size_t pn = 0u;
        do {
            pn = 0u;
            pres = heatshrink_encoder_poll(&g_enc, out + polled, out_cap - polled, &pn);
            polled += pn;
        } while (pres == HSER_POLL_MORE && pn > 0u);
    } while (fres == HSER_FINISH_MORE);
    return polled;
}

static size_t do_decompress(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap) {
    heatshrink_decoder_reset(&g_dec);
    size_t sunk = 0u, polled = 0u;
    while (sunk < in_len) {
        size_t n = 0u;
        (void)heatshrink_decoder_sink(&g_dec, (uint8_t *)(in + sunk), in_len - sunk, &n);
        sunk += n;
        HSD_poll_res pres;
        size_t pn = 0u;
        do {
            pn = 0u;
            pres = heatshrink_decoder_poll(&g_dec, out + polled, out_cap - polled, &pn);
            polled += pn;
        } while (pres == HSDR_POLL_MORE && pn > 0u);
    }
    HSD_finish_res fres;
    do {
        fres = heatshrink_decoder_finish(&g_dec);
        HSD_poll_res pres;
        size_t pn = 0u;
        do {
            pn = 0u;
            pres = heatshrink_decoder_poll(&g_dec, out + polled, out_cap - polled, &pn);
            polled += pn;
        } while (pres == HSDR_POLL_MORE && pn > 0u);
    } while (fres == HSDR_FINISH_MORE);
    return polled;
}

int main(void) {
    uint32_t chk = UINT32_C(2166136261);
    for (uint8_t r = 0; r < ROUNDS; ++r) {
        fill_telemetry(r);
        size_t clen = do_compress(g_src, SRC_LEN, g_comp, COMP_CAP);
        size_t dlen = do_decompress(g_comp, clen, g_dec_out, sizeof(g_dec_out));
        if (dlen != SRC_LEN || memcmp(g_src, g_dec_out, SRC_LEN) != 0) {
            chk = 0xDEAD0013u;
            break;
        }
        chk = emb_fnv1a_u32(chk, (uint32_t)clen);
        chk = emb_fnv1a_bytes(g_comp, clen, chk);
    }
    emb_print_chk(chk);
    return 0;
}
