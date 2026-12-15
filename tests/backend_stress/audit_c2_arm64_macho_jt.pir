; EXPECT_RET: 0
; Regression test for Audit C2 (ARM64 Mach-O direct-obj jump tables):
; - Jump tables inside export, internal, and weak functions must NOT emit
;   atom-splitting `l_pir_jt_*` symbols under MH_SUBSECTIONS_VIA_SYMBOLS.
; - Multiple switch tables within one function and across functions must link
;   and run cleanly under Apple ld64 (-dead_strip, atom reordering).
.target "aarch64-apple-darwin"

.proc @jt_internal (%x: i32) : i32, nounwind, noinline
entry:
    switch.i32 %x, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
        .case 6, c6
        .case 7, c7
    .endswitch
c0:
    ret 11
c1:
    ret 22
c2:
    ret 33
c3:
    ret 44
c4:
    ret 55
c5:
    ret 66
c6:
    ret 77
c7:
    ret 88
def:
    ret 99
.endproc

.proc weak @jt_weak (%x: i32) : i32, nounwind, noinline
entry:
    switch.i32 %x, def
        .case -4, m4
        .case -3, m3
        .case -2, m2
        .case -1, m1
        .case 0, z0
        .case 1, p1
        .case 2, p2
        .case 3, p3
    .endswitch
m4:
    ret 101
m3:
    ret 102
m2:
    ret 103
m1:
    ret 104
z0:
    ret 105
p1:
    ret 106
p2:
    ret 107
p3:
    ret 108
def:
    ret 0
.endproc

.proc export @jt_two_tables (%a: i32, %b: i32) : i32, cc "c", nounwind, noinline
entry:
    switch.i32 %a, a_def
        .case 0, a0
        .case 1, a1
        .case 2, a2
        .case 3, a3
        .case 4, a4
        .case 5, a5
    .endswitch
a0:
    jmp second(10)
a1:
    jmp second(20)
a2:
    jmp second(30)
a3:
    jmp second(40)
a4:
    jmp second(50)
a5:
    jmp second(60)
a_def:
    jmp second(70)
second (%base: i32):
    switch.i32 %b, b_def
        .case 10, b0
        .case 11, b1
        .case 12, b2
        .case 13, b3
        .case 14, b4
        .case 15, b5
    .endswitch
b0:
    %r0 = add.i32 %base, 1
    ret %r0
b1:
    %r1 = add.i32 %base, 2
    ret %r1
b2:
    %r2 = add.i32 %base, 3
    ret %r2
b3:
    %r3 = add.i32 %base, 4
    ret %r3
b4:
    %r4 = add.i32 %base, 5
    ret %r4
b5:
    %r5 = add.i32 %base, 6
    ret %r5
b_def:
    ret %base
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    jmp loop1(0, 0)
loop1 (%i: i32, %acc1: i32):
    %c1 = cmp_le_s.i32 %i, 8
    br %c1, body1, check1
body1:
    %v1 = call @jt_internal(%i)
    %na1 = add.i32 %acc1, %v1
    %ni = add.i32 %i, 1
    jmp loop1(%ni, %na1)
check1:
    %ok1 = cmp_eq.i32 %acc1, 495
    br %ok1, start2, fail1
start2:
    jmp loop2(-5, 0)
loop2 (%j: i32, %acc2: i32):
    %c2 = cmp_le_s.i32 %j, 4
    br %c2, body2, check2
body2:
    %v2 = call @jt_weak(%j)
    %na2 = add.i32 %acc2, %v2
    %nj = add.i32 %j, 1
    jmp loop2(%nj, %na2)
check2:
    %ok2 = cmp_eq.i32 %acc2, 836
    br %ok2, start3, fail2
start3:
    %t0 = call @jt_two_tables(0, 10)
    %t1 = call @jt_two_tables(3, 14)
    %t2 = call @jt_two_tables(5, 15)
    %t3 = call @jt_two_tables(9, 99)
    %s0 = add.i32 %t0, %t1
    %s1 = add.i32 %t2, %t3
    %tot = add.i32 %s0, %s1
    %ok3 = cmp_eq.i32 %tot, 192
    br %ok3, pass, fail3
pass:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
.endproc
