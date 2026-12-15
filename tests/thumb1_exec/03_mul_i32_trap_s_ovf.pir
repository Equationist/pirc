; Regression for B7: Thumb-1 mul.i32 [trap_s] signed overflow traps cleanly (exit 132).
.target "thumbv6m-none-eabi"

.proc @f (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %r = mul.i32 %a, %b [trap_s]
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @f(100000: i32, 100000: i32)
    ret 0
.endproc
