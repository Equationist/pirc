/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: LibYAML (YAML 1.1 lexer, streaming event parser,
 * DOM document builder & walk, and YAML emitter).
 */

#include "../lib/bench_common.h"
#include "yaml.h"
#include <string.h>

typedef struct {
    unsigned char *yaml;
    size_t         len;
    unsigned char *out;
    size_t         out_cap;
} YamlCtx;

static void build_yaml_doc(YamlCtx *ctx) {
    size_t cap = 256u * 1024u;
    char *buf = (char *)malloc(cap);
    if (!buf) exit(1);
    size_t pos = 0;
    static const char *const envs[4] = { "prod", "staging", "canary", "dev" };
    pos += (size_t)snprintf(buf + pos, cap - pos,
        "apiVersion: v2\n"
        "cluster: pirc-mesh\n"
        "defaults: &std_limits\n"
        "  cpu_ms: 250\n"
        "  mem_mb: 512\n"
        "services:\n");
    for (int i = 0; i < 420; ++i) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "  - name: svc-%04d\n"
            "    env: %s\n"
            "    replicas: %d\n"
            "    enabled: %s\n"
            "    limits: *std_limits\n"
            "    ports: [%d, %d, %d]\n"
            "    labels:\n"
            "      tier: \"t%d\"\n"
            "      hash: \"h-%04x\"\n",
            i, envs[i & 3], 1 + (i % 7), (i % 3 != 0 ? "true" : "false"),
            8000 + (i % 500), 9000 + (i % 250), 443,
            i % 5, (unsigned)((i * 2654435761u) & 0xFFFFu));
    }
    ctx->yaml    = (unsigned char *)buf;
    ctx->len     = pos;
    ctx->out_cap = cap * 2u;
    ctx->out     = (unsigned char *)malloc(ctx->out_cap);
    if (!ctx->out) exit(1);
}

static uint64_t bench_libyaml_iter(void *vp) {
    YamlCtx *ctx = (YamlCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    /* 1. Streaming event parser (3 passes) */
    for (int rep = 0; rep < 3; ++rep) {
        yaml_parser_t parser;
        yaml_event_t event;
        if (!yaml_parser_initialize(&parser)) exit(1);
        yaml_parser_set_input_string(&parser, ctx->yaml, ctx->len);
        uint64_t ev_cnt = 0;
        for (;;) {
            if (!yaml_parser_parse(&parser, &event)) {
                fprintf(stderr, "yaml_parser_parse failed\n");
                exit(1);
            }
            ev_cnt++;
            chk ^= (uint64_t)event.type * UINT64_C(0x9e3779b97f4a7c15);
            if (event.type == YAML_SCALAR_EVENT) {
                chk = bench_fnv1a(event.data.scalar.value, event.data.scalar.length, chk);
            }
            int done = (event.type == YAML_STREAM_END_EVENT);
            yaml_event_delete(&event);
            if (done) break;
        }
        chk ^= ev_cnt;
        yaml_parser_delete(&parser);
    }

    /* 2. DOM document load + emit round-trip */
    yaml_parser_t parser;
    yaml_document_t doc;
    if (!yaml_parser_initialize(&parser)) exit(1);
    yaml_parser_set_input_string(&parser, ctx->yaml, ctx->len);
    if (!yaml_parser_load(&parser, &doc)) {
        fprintf(stderr, "yaml_parser_load failed\n");
        exit(1);
    }
    yaml_parser_delete(&parser);

    yaml_emitter_t emitter;
    size_t written = 0;
    if (!yaml_emitter_initialize(&emitter)) exit(1);
    yaml_emitter_set_output_string(&emitter, ctx->out, ctx->out_cap, &written);
    if (!yaml_emitter_open(&emitter) || !yaml_emitter_dump(&emitter, &doc) ||
        !yaml_emitter_close(&emitter)) {
        fprintf(stderr, "yaml_emitter_dump failed\n");
        exit(1);
    }
    yaml_emitter_delete(&emitter);
    /* yaml_emitter_dump deletes doc */

    chk = bench_fnv1a(ctx->out, written, chk);
    return chk;
}

int main(void) {
    YamlCtx ctx;
    build_yaml_doc(&ctx);
    int rc = bench_run_harness("libyaml", bench_libyaml_iter, &ctx, 1, 7);
    free(ctx.yaml);
    free(ctx.out);
    return rc;
}
