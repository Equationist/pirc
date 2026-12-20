/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: cmark (CommonMark reference Markdown parser,
 * AST builder, delimiter/emphasis resolver, iterator walk, and HTML renderer).
 */

#include "../lib/bench_common.h"
#include "cmark.h"
#include <string.h>

typedef struct {
    char  *md;
    size_t len;
} MdCtx;

static void build_markdown(MdCtx *ctx) {
    size_t cap = 256u * 1024u;
    char *buf = (char *)malloc(cap);
    if (!buf) exit(1);
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos,
        "# PIRC Compiler Engineering Manual\n\n"
        "A comprehensive *CommonMark* document exercising **nested emphasis**, "
        "`inline code`, [reference links][ref0], and block structures.\n\n");

    for (int s = 0; s < 140; ++s) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "## Section %d: Pass Pipeline & Target %d\n\n"
            "The *optimizer* runs **GVN**, _LICM_, and `mem2reg` on block `%d` "
            "before emitting [IR spec](https://example.org/pir/%d \"PIR %d\").\n\n"
            "> Note %d: invariant loads & pure calls (`abs`, `min_s`, `max_s`) "
            "are hoisted when *dominance* and **aliasing** checks succeed.\n\n"
            "- Item A%d: *scalar* `i64` arithmetic with **overflow** checks\n"
            "  - Subitem A%d.1: [ref link][ref%d] and `x * y + z`\n"
            "  - Subitem A%d.2: escaped \\*asterisks\\* &amp; entities &#42;\n"
            "- Item B%d: ordered list verification:\n"
            "  1. Parse UTF-8 source &amp; normalize line endings\n"
            "  2. Build **AST** with _inline_ emphasis delimiters\n\n"
            "```c\n"
            "int kernel_%d(const int *a, int n) {\n"
            "    int acc = %d;\n"
            "    for (int i = 0; i < n; ++i) acc += a[i] * 3;\n"
            "    return acc;\n"
            "}\n"
            "```\n\n"
            "[ref%d]: https://example.org/docs/section-%d \"Section %d\"\n\n",
            s, s & 15, s * 7, s, s, s, s, s, s & 7, s, s, s, s + 1, s, s, s);
    }
    ctx->md  = buf;
    ctx->len = pos;
}

static void *bench_cmark_calloc(size_t nmem, size_t size) {
    void *p = calloc(nmem ? nmem : 1u, size ? size : 1u);
    if (!p) { fprintf(stderr, "cmark calloc failed\n"); exit(1); }
    return p;
}

static void *bench_cmark_realloc(void *ptr, size_t size) {
    void *p = realloc(ptr, size ? size : 1u);
    if (!p) { fprintf(stderr, "cmark realloc failed\n"); exit(1); }
    return p;
}

static cmark_mem bench_cmark_mem = { bench_cmark_calloc, bench_cmark_realloc, free };

static uint64_t bench_cmark_iter(void *vp) {
    MdCtx *ctx = (MdCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    for (int rep = 0; rep < 8; ++rep) {
        cmark_parser *parser = cmark_parser_new_with_mem(CMARK_OPT_SMART, &bench_cmark_mem);
        if (!parser) {
            fprintf(stderr, "cmark_parser_new_with_mem failed\n");
            exit(1);
        }
        cmark_parser_feed(parser, ctx->md, ctx->len);
        cmark_node *doc = cmark_parser_finish(parser);
        cmark_parser_free(parser);
        if (!doc) {
            fprintf(stderr, "cmark_parser_finish failed\n");
            exit(1);
        }

        /* Walk AST with iterator */
        cmark_iter *it = cmark_iter_new(doc);
        cmark_event_type ev;
        uint64_t node_count = 0;
        while ((ev = cmark_iter_next(it)) != CMARK_EVENT_DONE) {
            cmark_node *cur = cmark_iter_get_node(it);
            if (ev == CMARK_EVENT_ENTER) {
                node_count++;
                chk ^= (uint64_t)cmark_node_get_type(cur) * UINT64_C(0x9e3779b97f4a7c15);
                const char *lit = cmark_node_get_literal(cur);
                if (lit) chk ^= (uint64_t)(unsigned char)lit[0] + node_count;
            }
        }
        cmark_iter_free(it);
        chk ^= node_count * UINT64_C(0x100000001b3);

        /* Render to HTML */
        char *html = cmark_render_html(doc, CMARK_OPT_DEFAULT);
        if (!html) exit(1);
        chk = bench_fnv1a(html, strlen(html), chk);
        free(html);

        /* Also render back to CommonMark on rep 0 */
        if (rep == 0) {
            char *cm = cmark_render_commonmark(doc, CMARK_OPT_DEFAULT, 80);
            if (!cm) exit(1);
            chk = bench_fnv1a(cm, strlen(cm), chk);
            free(cm);
        }

        cmark_node_free(doc);
    }
    return chk;
}

int main(void) {
    MdCtx ctx;
    build_markdown(&ctx);
    int rc = bench_run_harness("cmark", bench_cmark_iter, &ctx, 1, 7);
    free(ctx.md);
    return rc;
}
