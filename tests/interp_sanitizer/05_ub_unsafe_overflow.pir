; MODE: LIR
; EXPECT_SANITIZER_ERR: signed_overflow
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = const.i32 2147483647
    %b = add.i32 %a, 1 [unsafe_s]
    ret %b
.endproc
