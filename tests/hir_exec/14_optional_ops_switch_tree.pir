; MODE: HIR
; TEST_CAPS_MINIMAL: true
; EXPECT_RET: 62
.target "x86_64-unknown-linux-gnu"

.proc @classify (%k: i32) : i32, nounwind
entry:
    switch.i32 %k, def(1)
        .case -100, hit(11)
        .case -1, hit(17)
        .case 0, hit(3)
        .case 42, hit(19)
        .case 1000, hit(11)
    .endswitch
hit (%v: i32):
    ret %v
def (%d: i32):
    ret %d
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @classify(-100)
    %r2 = call @classify(-1)
    %r3 = call @classify(0)
    %r4 = call @classify(42)
    %r5 = call @classify(1000)
    %r6 = call @classify(777)
    %s1 = add.i32 %r1, %r2
    %s2 = add.i32 %r3, %r4
    %s3 = add.i32 %r5, %r6
    %t1 = add.i32 %s1, %s2
    %res = add.i32 %t1, %s3
    ret %res
.endproc
