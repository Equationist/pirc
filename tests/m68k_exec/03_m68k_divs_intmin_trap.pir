; Regression test for BE32-03: default div_s must trap on INT_MIN / -1.

.proc @do_div (%a: i32, %b: i32) : i32, cc "c", nounwind, noinline
entry:
    %q = div_s.i32 %a, %b
    ret %q
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @do_div(-2147483648, -1)
    ret 0
.endproc
