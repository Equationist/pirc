// EXPECT_RET: 0
// Regression test for Audit C2 (ARM64 Mach-O direct-obj jump tables):
// - Jump tables inside export, internal, and weak functions must NOT emit
//   atom-splitting `l_pir_jt_*` symbols under MH_SUBSECTIONS_VIA_SYMBOLS.
// - Multiple switch tables within one function and across functions must link
//   and run cleanly under Apple ld64 (-dead_strip, atom reordering).
target "aarch64-apple-darwin"

func @jt_internal(%x: i32) -> i32 noinline nounwind {
.entry:
    switch.i32 %x, default .def [
        0 -> .c0, 1 -> .c1, 2 -> .c2, 3 -> .c3,
        4 -> .c4, 5 -> .c5, 6 -> .c6, 7 -> .c7
    ]
.c0: ret 11
.c1: ret 22
.c2: ret 33
.c3: ret 44
.c4: ret 55
.c5: ret 66
.c6: ret 77
.c7: ret 88
.def: ret 99
}

weak func @jt_weak(%x: i32) -> i32 noinline nounwind {
.entry:
    switch.i32 %x, default .def [
        -4 -> .m4, -3 -> .m3, -2 -> .m2, -1 -> .m1,
        0 -> .z0, 1 -> .p1, 2 -> .p2, 3 -> .p3
    ]
.m4: ret 101
.m3: ret 102
.m2: ret 103
.m1: ret 104
.z0: ret 105
.p1: ret 106
.p2: ret 107
.p3: ret 108
.def: ret 0
}

export func @jt_two_tables(%a: i32, %b: i32) -> i32 cc "c" noinline nounwind {
.entry:
    switch.i32 %a, default .a_def [
        0 -> .a0, 1 -> .a1, 2 -> .a2, 3 -> .a3, 4 -> .a4, 5 -> .a5
    ]
.a0: jmp .second(10)
.a1: jmp .second(20)
.a2: jmp .second(30)
.a3: jmp .second(40)
.a4: jmp .second(50)
.a5: jmp .second(60)
.a_def: jmp .second(70)

.second(%base: i32):
    switch.i32 %b, default .b_def [
        10 -> .b0, 11 -> .b1, 12 -> .b2, 13 -> .b3, 14 -> .b4, 15 -> .b5
    ]
.b0: %r0 = add.i32 %base, 1 [wrap]
     ret %r0
.b1: %r1 = add.i32 %base, 2 [wrap]
     ret %r1
.b2: %r2 = add.i32 %base, 3 [wrap]
     ret %r2
.b3: %r3 = add.i32 %base, 4 [wrap]
     ret %r3
.b4: %r4 = add.i32 %base, 5 [wrap]
     ret %r4
.b5: %r5 = add.i32 %base, 6 [wrap]
     ret %r5
.b_def:
     ret %base
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Sum jt_internal(0..8) = 11+22+33+44+55+66+77+88+99 = 495
    jmp .loop1(0, 0)
.loop1(%i: i32, %acc1: i32):
    %c1 = cmp_le_s.i32 %i, 8
    br %c1, .body1, .check1
.body1:
    %v1 = call @jt_internal(%i)
    %na1 = add.i32 %acc1, %v1 [wrap]
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop1(%ni, %na1)

.check1:
    %ok1 = cmp_eq.i32 %acc1, 495
    br %ok1, .start2, .fail1

.start2:
    // Sum jt_weak(-5..4) = 0 + (101..108) + 0 = 836
    jmp .loop2(-5, 0)
.loop2(%j: i32, %acc2: i32):
    %c2 = cmp_le_s.i32 %j, 4
    br %c2, .body2, .check2
.body2:
    %v2 = call @jt_weak(%j)
    %na2 = add.i32 %acc2, %v2 [wrap]
    %nj = add.i32 %j, 1 [wrap]
    jmp .loop2(%nj, %na2)

.check2:
    %ok2 = cmp_eq.i32 %acc2, 836
    br %ok2, .start3, .fail2

.start3:
    %t0 = call @jt_two_tables(0, 10)
    %t1 = call @jt_two_tables(3, 14)
    %t2 = call @jt_two_tables(5, 15)
    %t3 = call @jt_two_tables(9, 99)
    // 11 + 45 + 66 + 70 = 192
    %s0 = add.i32 %t0, %t1 [wrap]
    %s1 = add.i32 %t2, %t3 [wrap]
    %tot = add.i32 %s0, %s1 [wrap]
    %ok3 = cmp_eq.i32 %tot, 192
    br %ok3, .pass, .fail3

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
}
