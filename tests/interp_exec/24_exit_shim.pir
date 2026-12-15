; EXPECT_EXIT: 7
.target "x86_64-unknown-linux-gnu"

.proc extern @exit (%code: i32) : void, cc "c", noreturn

.proc @helper () : void
entry:
    call @exit(7)
    unreachable
.endproc

.proc export @main () : i32
entry:
    call @helper()
    ret 0
.endproc
