/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "common/diag.h"
#include "ir/ir.h"
#include "ir/parser.h"
#include "ir/verify.h"
#include "target/target.h"

int main(void) {
    const char *src =
        ".target \"x86_64-unknown-linux-gnu\"\n"
        ".proc @cfg_test (%c: i8) : i32\n"
        "entry:\n"
        "    br %c, left, right\n"
        "left:\n"
        "    jmp merge\n"
        "right:\n"
        "    jmp merge\n"
        "merge:\n"
        "    br %c, loop, exit\n"
        "loop:\n"
        "    br %c, loop, exit\n"
        "exit:\n"
        "    ret 0\n"
        "dead:\n"
        "    unreachable\n"
        ".endproc\n";

    PirModule mod;
    pir_module_init(&mod);
    PirDiag diag;
    pir_diag_init(&diag, "<test_m1_cfg_dom>");

    assert(pir_parse_module(src, strlen(src), "<test_m1_cfg_dom>", &mod, &diag));
    PirTargetSpec target;
    assert(pir_target_from_triple("x86_64-unknown-linux-gnu", &target));
    assert(pir_verify_module(&mod, PIR_VERIFY_LIR, &target, &diag));

    const PirFunction *fn = &mod.funcs.data[0];
    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    /* Blocks: 0=entry, 1=left, 2=right, 3=merge, 4=loop, 5=exit, 6=dead */
    assert(cfg.num_blocks == 7u);
    assert(cfg.rpo_len == 6u);
    assert(cfg.reachable[0] && cfg.reachable[1] && cfg.reachable[2] &&
           cfg.reachable[3] && cfg.reachable[4] && cfg.reachable[5]);
    assert(!cfg.reachable[6]);

    assert(dom.idom[0] == 0u);
    assert(dom.idom[1] == 0u);
    assert(dom.idom[2] == 0u);
    assert(dom.idom[3] == 0u);  /* entry immediately dominates merge across diamond */
    assert(dom.idom[4] == 3u);  /* merge dominates loop */
    assert(dom.idom[5] == 3u);  /* merge dominates exit (reachable via merge and loop) */
    assert(dom.idom[6] == PIR_INVALID_ID);

    assert(pir_dom_dominates(&dom, 0u, 5u));
    assert(pir_dom_dominates(&dom, 3u, 5u));
    assert(!pir_dom_dominates(&dom, 1u, 3u));
    assert(!pir_dom_dominates(&dom, 4u, 5u));
    assert(!pir_dom_dominates(&dom, 0u, 6u));

    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    pir_module_destroy(&mod);

    /* Regression: --target override must take effect BEFORE parsing so default_ptr_int_type
     * assigns target pointer-int width (e.g. i64 on x86_64, i16 on AVR) to alloca_dyn & .dbg_value. */
    {
        const char *no_tgt_src =
            ".proc @dyn () : ptr\n"
            "entry:\n"
            "    %p = alloca_dyn 16, align 8\n"
            "    ret %p\n"
            ".endproc\n";
        PirModule m1;
        pir_module_init(&m1);
        PirDiag d1;
        pir_diag_init(&d1, "<target_override_x64>");
        assert(pir_parse_module_with_target(no_tgt_src, strlen(no_tgt_src), "<target_override_x64>",
                                            "x86_64-unknown-linux-gnu", &m1, &d1));
        PirTargetSpec t_x64;
        assert(pir_target_from_triple("x86_64-unknown-linux-gnu", &t_x64));
        assert(pir_verify_module(&m1, PIR_VERIFY_LIR, &t_x64, &d1));
        pir_module_destroy(&m1);
    }

    {
        /* File specifies x86_64, CLI overrides to AVR (16-bit max_int_bits, ptr_bytes=2). */
        const char *avr_ovr_src =
            ".target \"x86_64-unknown-linux-gnu\"\n"
            ".file 0, \"avr.c\"\n"
            ".dbg_cu !cu0, producer=\"test\", lang=\"C99\", dir=\"/tmp\", opt=0\n"
            ".dbg_base !ti16, name=\"int\", bits=16, enc=signed\n"
            ".dbg_proc_type !ft0, ret=!ti16, params=()\n"
            ".dbg_proc !fn0, name=\"f\", file=0, line=1, type=!ft0, scope=!cu0\n"
            ".dbg_var !v0, name=\"x\", type=!ti16, file=0, line=2, scope=!fn0\n"
            ".proc @f () : ptr, !dbg !fn0\n"
            "entry:\n"
            "    .dbg_value !v0, 42\n"
            "    %p = alloca_dyn 16, align 2\n"
            "    ret %p\n"
            ".endproc\n";
        PirModule m2;
        pir_module_init(&m2);
        PirDiag d2;
        pir_diag_init(&d2, "<target_override_avr>");
        assert(pir_parse_module_with_target(avr_ovr_src, strlen(avr_ovr_src), "<target_override_avr>",
                                            "avr-unknown-none", &m2, &d2));
        PirTargetSpec t_avr;
        assert(pir_target_from_triple("avr-unknown-none", &t_avr));
        assert(pir_verify_module(&m2, PIR_VERIFY_LIR, &t_avr, &d2));
        pir_module_destroy(&m2);
    }

    {
        /* Regression: Mach-O prefixes non-raw symbols with '_', so @foo and @raw"foo" are distinct,
         * while @foo and @raw"_foo" collide. */
        const char *macho_ok_src =
            ".target \"aarch64-apple-darwin\"\n"
            ".data export @foo, i32, align 4\n"
            "    .i32 1\n"
            ".enddata\n"
            ".data export @raw\"foo\", i32, align 4\n"
            "    .i32 2\n"
            ".enddata\n";
        PirModule m3;
        pir_module_init(&m3);
        PirDiag d3;
        pir_diag_init(&d3, "<macho_distinct>");
        assert(pir_parse_module(macho_ok_src, strlen(macho_ok_src), "<macho_distinct>", &m3, &d3));
        PirTargetSpec t_mac;
        assert(pir_target_from_triple("aarch64-apple-darwin", &t_mac));
        assert(pir_verify_module(&m3, PIR_VERIFY_HIR, &t_mac, &d3));
        pir_module_destroy(&m3);

        const char *macho_bad_src =
            ".target \"aarch64-apple-darwin\"\n"
            ".data export @foo, i32, align 4\n"
            "    .i32 1\n"
            ".enddata\n"
            ".data export @raw\"_foo\", i32, align 4\n"
            "    .i32 2\n"
            ".enddata\n";
        PirModule m4;
        pir_module_init(&m4);
        PirDiag d4;
        pir_diag_init(&d4, "<macho_collide>");
        assert(pir_parse_module(macho_bad_src, strlen(macho_bad_src), "<macho_collide>", &m4, &d4));
        assert(!pir_verify_module(&m4, PIR_VERIFY_HIR, &t_mac, &d4));
        pir_module_destroy(&m4);
    }

    printf("PASS: test_m1_cfg_dom\n");
    return 0;
}
