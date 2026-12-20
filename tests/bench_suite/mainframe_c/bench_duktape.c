/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Duktape 2.7.0 (portable C89/C99 ECMAScript E5.1 VM,
 * compiler, garbage collector, JSON codec, RegExp, and object/array ops).
 */

#include "../lib/bench_common.h"
#include "duktape.h"
#include <string.h>

static const char *const JS_PROGRAM =
    "function runBench() {\n"
    "  var i, j, s = 0, items = [];\n"
    "  for (i = 0; i < 600; i++) {\n"
    "    items.push({\n"
    "      id: i,\n"
    "      name: 'item_' + (i * 17 % 997),\n"
    "      val: (i * 31 + 7) % 1009,\n"
    "      tags: ['t' + (i & 7), 'g' + ((i >> 3) & 7)]\n"
    "    });\n"
    "  }\n"
    "  items.sort(function(a, b) {\n"
    "    return (a.val !== b.val) ? (a.val - b.val) : (a.id - b.id);\n"
    "  });\n"
    "  var enc = JSON.stringify(items);\n"
    "  var dec = JSON.parse(enc);\n"
    "  var re = /^item_([0-9]+)$/;\n"
    "  for (i = 0; i < dec.length; i++) {\n"
    "    var m = re.exec(dec[i].name);\n"
    "    if (m) s = (s * 33 + parseInt(m[1], 10) + dec[i].val) % 1000000007;\n"
    "  }\n"
    "  /* Sieve + closure map/reduce */\n"
    "  var n = 2000, comp = [];\n"
    "  for (i = 0; i <= n; i++) comp[i] = 0;\n"
    "  var psum = 0;\n"
    "  for (i = 2; i <= n; i++) {\n"
    "    if (!comp[i]) {\n"
    "      psum = (psum + i * i) % 1000000007;\n"
    "      for (j = i * i; j <= n; j += i) comp[j] = 1;\n"
    "    }\n"
    "  }\n"
    "  /* Recursive expression evaluator */\n"
    "  function evalTree(d, x) {\n"
    "    if (d <= 0) return (x * 7 + 3) % 97;\n"
    "    var l = evalTree(d - 1, x + 1);\n"
    "    var r = evalTree(d - 1, x + 2);\n"
    "    return ((d & 1) ? (l + r * 3) : (l * 5 - r + 1000)) % 1000003;\n"
    "  }\n"
    "  var tr = evalTree(10, 5);\n"
    "  return (s ^ (psum * 7) ^ (tr * 13)) >>> 0;\n"
    "}\n";

static uint64_t bench_duktape_iter(void *vp) {
    (void)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    duk_context *ctx = duk_create_heap_default();
    if (!ctx) {
        fprintf(stderr, "duk_create_heap_default failed\n");
        exit(1);
    }
    if (duk_peval_string(ctx, JS_PROGRAM) != 0) {
        fprintf(stderr, "duktape compile error: %s\n", duk_safe_to_string(ctx, -1));
        exit(1);
    }
    duk_pop(ctx);

    for (int rep = 0; rep < 3; ++rep) {
        duk_get_global_string(ctx, "runBench");
        if (duk_pcall(ctx, 0) != 0) {
            fprintf(stderr, "duktape runtime error: %s\n", duk_safe_to_string(ctx, -1));
            exit(1);
        }
        uint32_t res = duk_get_uint(ctx, -1);
        duk_pop(ctx);
        chk ^= (uint64_t)res * UINT64_C(0x9e3779b97f4a7c15);
        chk *= UINT64_C(0x100000001b3);
    }

    duk_destroy_heap(ctx);
    return chk;
}

int main(void) {
    return bench_run_harness("duktape", bench_duktape_iter, NULL, 1, 7);
}
