; Regression test for BE32-06: add.i32 [trap_s] must demand all 32 bits so zext.i32 is not elided.

.proc @f (%raw: i32) : i32, cc "c", nounwind, noinline
entry:
    %t = trunc.i8 %raw
    %z = zext.i32 %t
    %s = add.i32 %z, 1 [trap_s]
    %b = trunc.i8 %s
    %r = zext.i32 %b
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @f(2147483647)
    ret %r
.endproc
