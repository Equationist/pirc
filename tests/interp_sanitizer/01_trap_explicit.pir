; MODE: LIR
; EXPECT_TRAP
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    trap
.endproc
