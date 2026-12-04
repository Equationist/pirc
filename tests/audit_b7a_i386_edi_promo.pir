// Regression test for Audit B7a (i386):
// 1. High register pressure across a hot loop forces spill-slot promotion into both
//    ebp (omit_fp) and edi (X64_RDI). Cross-block live values in edi must NOT be
//    treated as block-local dead scratches in i386_frame.c or i386_asm.c.
// 2. Weak function with dense switch jump table verifies .rodata jump-table entries
//    relocate against local NOTYPE anchor .Lfn_base_<idx> in i386_encode.c.
target "i386-unknown-elf"

weak func @weak_switch(%k: i32) -> i32 cc "c" noinline nounwind {
.entry:
    switch.i32 %k, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4,
        5 -> .c5
    ]
.c0: ret 13
.c1: ret 29
.c2: ret 47
.c3: ret 71
.c4: ret 97
.c5: ret 131
.def: ret 5
}

func @hot_edi_promo(%n: i32, %p0: i32, %p1: i32, %p2: i32, %p3: i32, %p4: i32, %p5: i32) -> i32 cc "c" noinline nounwind {
.entry:
    jmp .loop(0, %p0, %p1, %p2, %p3, %p4, %p5)

.loop(%i: i32, %a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit(%a, %b, %c, %d, %e, %f), .step

.step:
    %odd = and.i32 %i, 1
    %is_odd = cmp_ne.i32 %odd, 0
    br %is_odd, .odd_blk, .even_blk

.odd_blk:
    %na1 = add.i32 %a, %f [wrap]
    %nb1 = xor.i32 %b, %e
    %nc1 = add.i32 %c, %d [wrap]
    %nd1 = sub.i32 %d, %a [wrap]
    %ne1 = add.i32 %e, %b [wrap]
    %nf1 = xor.i32 %f, %c
    %ni1 = add.i32 %i, 1 [wrap]
    jmp .loop(%ni1, %na1, %nb1, %nc1, %nd1, %ne1, %nf1)

.even_blk:
    %na2 = xor.i32 %a, %b
    %nb2 = add.i32 %b, %c [wrap]
    %nc2 = xor.i32 %c, %d
    %nd2 = add.i32 %d, %e [wrap]
    %ne2 = xor.i32 %e, %f
    %nf2 = add.i32 %f, %a [wrap]
    %ni2 = add.i32 %i, 1 [wrap]
    jmp .loop(%ni2, %na2, %nb2, %nc2, %nd2, %ne2, %nf2)

.exit(%ra: i32, %rb: i32, %rc: i32, %rd: i32, %re: i32, %rf: i32):
    %s0 = add.i32 %ra, %rb [wrap]
    %s1 = add.i32 %s0, %rc [wrap]
    %s2 = add.i32 %s1, %rd [wrap]
    %s3 = add.i32 %s2, %re [wrap]
    %s4 = add.i32 %s3, %rf [wrap]
    ret %s4
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r1 = call @hot_edi_promo(16, 3, 5, 7, 11, 13, 17)
    %w0 = call @weak_switch(0)
    %w1 = call @weak_switch(1)
    %w2 = call @weak_switch(2)
    %w3 = call @weak_switch(3)
    %w4 = call @weak_switch(4)
    %w5 = call @weak_switch(5)
    %w6 = call @weak_switch(6)
    %ws0 = add.i32 %w0, %w1 [wrap]
    %ws1 = add.i32 %ws0, %w2 [wrap]
    %ws2 = add.i32 %ws1, %w3 [wrap]
    %ws3 = add.i32 %ws2, %w4 [wrap]
    %ws4 = add.i32 %ws3, %w5 [wrap]
    %ws5 = add.i32 %ws4, %w6 [wrap]
    // 13+29+47+71+97+131+5 = 393
    %ok_sw = cmp_eq.i32 %ws5, 393
    %r2 = call @hot_edi_promo(16, 3, 5, 7, 11, 13, 17)
    %ok_eq = cmp_eq.i32 %r1, %r2
    %ok = and.i8 %ok_sw, %ok_eq
    br %ok, .pass, .fail

.pass:
    ret 0
.fail:
    ret 1
}
