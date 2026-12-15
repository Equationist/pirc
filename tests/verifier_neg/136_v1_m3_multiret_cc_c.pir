.target "aarch64-apple-darwin"

.proc @bad () : (i64, i64), cc "c"
entry:
    ret 1, 2
.endproc
