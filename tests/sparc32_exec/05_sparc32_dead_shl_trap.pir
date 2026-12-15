; Regression test for BE32-05: unused shl [trap] must not be DCE'd when shift >= width.

.proc @do_dead_shl_trap (%x: i32, %s: i32) : i32, cc "c", nounwind, noinline
entry:
    %dead = shl.i32 %x, %s [trap]
    ret 42
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @do_dead_shl_trap(1, 32)
    ret %r
.endproc
