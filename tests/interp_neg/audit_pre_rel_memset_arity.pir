; EXPECT_KIND: ub
.target "x86_64-unknown-linux-gnu"

; Regression test: calling @memset with 0 args must report UB arity error
; instead of dereferencing NULL args[0].

.proc extern @memset () : ptr, cc "c"

.proc export @main () : i32
entry:
    %p = call @memset()
    ret 0
.endproc
