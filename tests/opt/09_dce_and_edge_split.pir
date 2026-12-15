; MODE: LIR
; OPT_LEVEL: -O2
; EXPECT_LIR_FORBIDS: 12345
; EXPECT_LIR_CONTAINS: @side_effect
; EXPECT_LIR_CONTAINS: trap
; EXPECT_NO_CRITICAL_EDGES: true
.target "aarch64-apple-darwin"

.proc extern @side_effect (%x: i32) : i32, cc "c", nounwind

.proc export @dce_test (%x: i32, %fail: i8) : i32, cc "c", nounwind
entry:
    %dead = mul.i32 %x, 12345
    %dead2 = add.i32 %dead, 7
    call @side_effect(%x)
    br %fail, do_trap, ok
do_trap:
    trap
ok:
    ret %x
.endproc

.proc export @critical_edge_test (%cond: i8, %a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    br %cond, join(%a), alt
alt:
    %b2 = add.i32 %b, 1
    jmp join(%b2)
join (%v: i32):
    ret %v
.endproc
