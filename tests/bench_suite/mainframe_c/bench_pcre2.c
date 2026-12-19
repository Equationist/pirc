/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: PCRE2 (regular expression compile, NFA backtracking & DFA match).
 */

#define PCRE2_CODE_UNIT_WIDTH 8
#define PCRE2_STATIC

#include "../lib/bench_common.h"
#include "pcre2.h"
#include <string.h>

#define NPATTERNS 6

static const char *const PATTERNS[NPATTERNS] = {
    "([0-9]{1,3}\\.){3}[0-9]{1,3}:[0-9]{2,5}",
    "[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\\.[A-Za-z]{2,6}",
    "(GET|POST|PUT|DELETE)\\s+/api/v[0-9]+/[a-z_]+/[0-9]+\\s+HTTP/1\\.[01]",
    "lat_ms=([0-9]+\\.[0-9]{2,4})\\s+status=(200|201|404|500|503)",
    "<record\\s+id=\"([0-9]+)\"\\s+region=\"(us-west|us-east|eu-central|ap-south)\">",
    "\\b(error|warn|timeout|retry)\\b[^\\n]{0,40}code=0x[0-9a-fA-F]{4}"
};

typedef struct {
    char       *text;
    size_t      len;
    pcre2_code *re[NPATTERNS];
    pcre2_match_data *md;
    int         dfa_ws[2048];
} PcreCtx;

static void build_log_corpus(PcreCtx *ctx) {
    size_t cap = 260u * 1024u;
    char *buf = (char *)malloc(cap);
    if (!buf) exit(1);
    size_t pos = 0;
    static const char *const methods[4] = { "GET", "POST", "PUT", "DELETE" };
    static const char *const regions[4] = { "us-west", "us-east", "eu-central", "ap-south" };
    static const char *const statuses[5] = { "200", "201", "404", "500", "503" };
    static const char *const levels[4] = { "info", "warn", "error", "timeout" };

    for (int i = 0; i < 1600; ++i) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "2026-12-19T08:%02d:%02dZ 10.%d.%d.%d:%d user%d@svc%d.example.org "
            "%s /api/v2/items/%d HTTP/1.1 lat_ms=%d.%03d status=%s "
            "<record id=\"%d\" region=\"%s\"> %s handler code=0x%04x\n",
            (i / 60) % 60, i % 60,
            (i * 7) & 255, (i * 13) & 255, (i * 29) & 255, 1024 + (i % 50000),
            i % 997, i % 19,
            methods[i & 3], 1000 + i * 3,
            (i * 17) % 250, (i * 43) % 1000, statuses[i % 5],
            10000 + i, regions[i & 3],
            levels[i & 3], (unsigned)((i * 2654435761u) >> 16) & 0xFFFFu);
        if (pos + 256u >= cap) break;
    }
    ctx->text = buf;
    ctx->len  = pos;
}

static uint64_t bench_pcre2_iter(void *vp) {
    PcreCtx *ctx = (PcreCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    PCRE2_SPTR subj = (PCRE2_SPTR)ctx->text;

    /* Compile + NFA match scan across entire corpus for all patterns */
    for (int p = 0; p < NPATTERNS; ++p) {
        int errcode = 0;
        PCRE2_SIZE erroff = 0;
        pcre2_code *re = pcre2_compile((PCRE2_SPTR)PATTERNS[p], PCRE2_ZERO_TERMINATED,
                                       0, &errcode, &erroff, NULL);
        if (!re) { fprintf(stderr, "pcre2_compile failed %d\n", errcode); exit(1); }

        PCRE2_SIZE off = 0;
        uint64_t matches = 0;
        while (off < ctx->len) {
            int rc = pcre2_match(re, subj, ctx->len, off, 0, ctx->md, NULL);
            if (rc < 0) break;
            PCRE2_SIZE *ov = pcre2_get_ovector_pointer(ctx->md);
            matches++;
            chk ^= ((uint64_t)ov[0] << 17) ^ (uint64_t)ov[1];
            chk *= UINT64_C(0x100000001b3);
            off = (ov[1] > off) ? ov[1] : (off + 1u);
        }
        chk ^= matches * UINT64_C(0x9e3779b97f4a7c15);

        /* Also run DFA engine on first 32 KiB for patterns 0..2 */
        if (p < 3) {
            PCRE2_SIZE dlim = ctx->len < 32768u ? ctx->len : 32768u;
            PCRE2_SIZE doff = 0;
            uint64_t dmatches = 0;
            while (doff < dlim) {
                int rc = pcre2_dfa_match(re, subj, dlim, doff, 0, ctx->md, NULL,
                                         ctx->dfa_ws, 2048);
                if (rc < 0) break;
                PCRE2_SIZE *ov = pcre2_get_ovector_pointer(ctx->md);
                dmatches++;
                chk ^= (uint64_t)ov[0] ^ ((uint64_t)ov[1] << 7);
                doff = (ov[1] > doff) ? ov[1] : (doff + 1u);
            }
            chk ^= dmatches * UINT64_C(0xbf58476d1ce4e5b9);
        }

        pcre2_code_free(re);
    }
    return chk;
}

int main(void) {
    PcreCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    build_log_corpus(&ctx);
    ctx.md = pcre2_match_data_create(16, NULL);
    if (!ctx.md) return 1;

    int rc = bench_run_harness("pcre2", bench_pcre2_iter, &ctx, 1, 7);
    pcre2_match_data_free(ctx.md);
    free(ctx.text);
    return rc;
}
