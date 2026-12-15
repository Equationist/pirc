; Reject static relocation taking address of a TLS global
.target "aarch64-apple-darwin"

.tls @tls_x, i64, align 8
    .i64 1
.enddata
.data @bad, ptr, align 8
    .ptr @tls_x
.enddata

.proc export @f () : i64
entry:
    ret 0
.endproc
