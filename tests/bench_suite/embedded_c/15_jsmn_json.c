/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 15: jsmn Embedded JSON Tokenizer (v1.1.0, MIT)
 *   Upstream: zserge/jsmn (zero-malloc single-header JSON parser used in
 *   FreeRTOS, Zephyr, and ESP-IDF firmware).
 */

#include "emb_bench.h"
#include <string.h>

#define JSMN_STATIC
#define JSMN_STRICT
#include "../.upstream/emb_jsmn/jsmn.h"

#if EMB_TINY
#define ROUNDS 4u
#else
#define ROUNDS 40u
#endif

static const char g_json[] =
    "{\"dev\":\"node-7a\",\"seq\":1042,\"ok\":true,\"err\":null,"
    "\"imu\":{\"ax\":-124,\"ay\":389,\"az\":4096,\"gx\":12,\"gy\":-7,\"gz\":3},"
    "\"bat\":{\"mv\":3842,\"pct\":87,\"chg\":false},"
    "\"adc\":[512,519,528,517,509,522,531,515],"
    "\"tags\":[\"rtos\",\"can\",\"ble\",\"ota\"],"
    "\"cfg\":{\"hz\":200,\"gain\":4,\"mode\":\"low_pwr\"}}";

static jsmntok_t g_toks[96];

static int32_t parse_int_tok(const char *s, const jsmntok_t *t) {
    int32_t sign = 1;
    int32_t val = 0;
    int i = t->start;
    if (i < t->end && s[i] == '-') {
        sign = -1;
        ++i;
    }
    for (; i < t->end; ++i) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            val = val * 10 + (int32_t)(c - '0');
        }
    }
    return sign * val;
}

int main(void) {
    const size_t jlen = sizeof(g_json) - 1u;
    uint32_t chk = UINT32_C(2166136261);

    for (uint8_t r = 0; r < ROUNDS; ++r) {
        jsmn_parser p;
        jsmn_init(&p);
        int n = jsmn_parse(&p, g_json, jlen, g_toks, 96u);
        if (n <= 0) {
            chk = 0xDEAD0015u;
            break;
        }
        chk = emb_fnv1a_u32(chk, (uint32_t)n);
        for (int i = 0; i < n; ++i) {
            const jsmntok_t *t = &g_toks[i];
            chk = emb_fnv1a_u32(chk, (uint32_t)t->type ^ ((uint32_t)t->size << 4));
            if (t->type == JSMN_PRIMITIVE) {
                char c0 = g_json[t->start];
                if (c0 == '-' || (c0 >= '0' && c0 <= '9')) {
                    int32_t v = parse_int_tok(g_json, t);
                    chk = emb_fnv1a_u32(chk, (uint32_t)(v + (int32_t)r));
                } else {
                    chk = emb_fnv1a_u32(chk, (uint32_t)(uint8_t)c0);
                }
            } else if (t->type == JSMN_STRING) {
                chk = emb_fnv1a_bytes((const uint8_t *)(g_json + t->start),
                                      (size_t)(t->end - t->start), chk);
            }
        }
    }
    emb_print_chk(chk);
    return 0;
}
