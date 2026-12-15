.target "aarch64-apple-darwin"

.proc @f () : i64, cc "c", signext
entry:
    ret 0
.endproc
