/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: yyjson (real-world high-speed JSON parsing, DOM walk, and serialization).
 */

#include "../lib/bench_common.h"
#include "yyjson.h"
#include <string.h>

typedef struct {
    char  *json;
    size_t len;
} JsonCtx;

static void build_json_doc(JsonCtx *ctx) {
    size_t cap = 600u * 1024u;
    char *buf = (char *)malloc(cap);
    if (!buf) exit(1);
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos, "{\"service\":\"pirc-telemetry\",\"records\":[");
    static const char *const regions[4] = { "us-west", "us-east", "eu-central", "ap-northeast" };
    for (int i = 0; i < 1800; ++i) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "%s{\"id\":%d,\"host\":\"node-%04d.%s\",\"ok\":%s,\"lat_ms\":%.4f,"
            "\"tags\":[\"c99\",\"opt\",\"b%d\"],\"counts\":[%d,%d,%d,%d]}",
            (i > 0 ? "," : ""), i, i, regions[i & 3], (i % 5 != 0 ? "true" : "false"),
            1.25 + (double)((i * 37) % 1000) * 0.0137, i & 7,
            i * 3, (i * 7) % 997, (i * 13) % 509, (i * 29) % 251);
    }
    pos += (size_t)snprintf(buf + pos, cap - pos, "]}");
    ctx->json = buf;
    ctx->len  = pos;
}

static uint64_t bench_yyjson_iter(void *vp) {
    JsonCtx *ctx = (JsonCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    for (int rep = 0; rep < 12; ++rep) {
        yyjson_doc *doc = yyjson_read(ctx->json, ctx->len, 0);
        if (!doc) { fprintf(stderr, "yyjson_read failed\n"); exit(1); }
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *recs = yyjson_obj_get(root, "records");
        size_t idx, max;
        yyjson_val *item;
        yyjson_arr_foreach(recs, idx, max, item) {
            int64_t id = yyjson_get_sint(yyjson_obj_get(item, "id"));
            double lat = yyjson_get_real(yyjson_obj_get(item, "lat_ms"));
            const char *host = yyjson_get_str(yyjson_obj_get(item, "host"));
            chk ^= (uint64_t)id * UINT64_C(0x9e3779b97f4a7c15);
            chk ^= (uint64_t)(int64_t)(lat * 100.0);
            if (host) chk = bench_fnv1a(host, strlen(host), chk);
        }
        if (rep == 0) {
            size_t out_len = 0;
            char *out = yyjson_write(doc, 0, &out_len);
            if (!out) exit(1);
            chk = bench_fnv1a(out, out_len, chk);
            free(out);
        }
        yyjson_doc_free(doc);
    }
    return chk;
}

int main(void) {
    JsonCtx ctx;
    build_json_doc(&ctx);
    int rc = bench_run_harness("yyjson", bench_yyjson_iter, &ctx, 1, 7);
    free(ctx.json);
    return rc;
}
