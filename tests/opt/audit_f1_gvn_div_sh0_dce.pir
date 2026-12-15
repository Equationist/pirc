; OPT_LEVEL: -O2
; EXPECT_RET: 100
; EXPECT_LIR_FORBIDS: div_s.i32
; Regression: Granlund-Montgomery sh == 0 fast path must neutralize the original
; trapping div_s/div_u instruction in place so DCE removes it and GVN does not
; re-emit duplicate mul_wide instructions.

.proc @div3_nonneg (%x: i32) : i32, noinline
entry:
    %y = and.i32 %x, 1023
    %q = div_s.i32 %y, 3
    ret %q
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r = call @div3_nonneg(301)
    ret %r
.endproc
