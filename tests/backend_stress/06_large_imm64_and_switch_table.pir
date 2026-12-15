; MODE: LIR
; EXPECT_RET: 73
.target "aarch64-apple-darwin"

.proc @imm64_check () : i32, nounwind
entry:
    %a = const.i64 1311768467463790320
    %b = const.i64 18364758544493064720
    %sum = add.i64 %a, %b
    %exp1 = const.i64 1229782938247303424
    %ok1 = cmp_eq.i64 %sum, %exp1
    %c = const.i64 281470681808895
    %m1 = const.i64 -1
    %inv = xor.i64 %c, %m1
    %exp2 = const.i64 18446462603027742720
    %ok2 = cmp_eq.i64 %inv, %exp2
    %ok = and.i8 %ok1, %ok2
    br %ok, pass, fail
pass:
    ret 17
fail:
    trap
.endproc

.proc @dense_switch (%k: i32) : i32, nounwind
entry:
    switch.i32 %k, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
        .case 6, c6
        .case 7, c7
        .case 8, c8
        .case 9, c9
        .case 10, c10
        .case 11, c11
        .case 12, c12
        .case 13, c13
        .case 14, c14
        .case 15, c15
    .endswitch
c0:
    ret 1
c1:
    ret 4
c2:
    ret 7
c3:
    ret 2
c4:
    ret 5
c5:
    ret 0
c6:
    ret 3
c7:
    ret 6
c8:
    ret 1
c9:
    ret 4
c10:
    ret 7
c11:
    ret 2
c12:
    ret 5
c13:
    ret 0
c14:
    ret 3
c15:
    ret 6
def:
    ret 99
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @imm64_check()
    jmp loop(0, %r1)
loop (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, 16
    br %done, exit(%acc), step
step:
    %v = call @dense_switch(%i)
    %acc1 = add.i32 %acc, %v
    %i1 = add.i32 %i, 1
    jmp loop(%i1, %acc1)
exit (%res: i32):
    ret %res
.endproc
