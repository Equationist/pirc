; OPT_LEVEL: -O2
; EXPECT_RET: 10
; EXPECT_LIR_CONTAINS: div_s.i32
; EXPECT_LIR_FORBIDS: [trap_s]
; EXPECT_LIR_FORBIDS: [trap]
; EXPECT_LIR_FORBIDS: copy.i32
; Regression (pre-release B1): GVN must neutralize aliased trapping ops
; (CSE'd div_s and [trap_s]/[trap] algebraic identities) so DCE removes them.
.target "aarch64-apple-darwin"

.proc @compute (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %q1 = div_s.i32 %a, %b
    %q2 = div_s.i32 %a, %b
    %t1 = add.i32 %q2, 0 [trap_s]
    %t2 = sub.i32 %t1, 0 [trap_s]
    %t3 = mul.i32 %t2, 1 [trap_s]
    %t4 = shl.i32 %t3, 0 [trap]
    %s = add.i32 %q1, %t4
    ret %s
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @compute(25, 5)
    ret %r
.endproc
