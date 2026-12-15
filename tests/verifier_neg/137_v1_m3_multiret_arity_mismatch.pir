.target "aarch64-apple-darwin"

.proc @pair () : (i64, i64)
entry:
    ret 1, 2
.endproc

.proc export @main () : i32, cc "c"
entry:
    %only_one = call @pair()
    %r = trunc.i32 %only_one
    ret %r
.endproc
