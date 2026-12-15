.target "aarch64-apple-darwin"

.proc export @foo (%p: ptr byval_size 16) : void, cc "c"
entry:
    ret
.endproc
