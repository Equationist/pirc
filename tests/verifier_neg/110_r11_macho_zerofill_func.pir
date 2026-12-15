.target "aarch64-apple-darwin"

.proc export @f () : i32, section "__DATA,__mybss,zerofill"
entry:
    ret 1
.endproc

.proc export @main () : i32
entry:
    ret 0
.endproc
