.target "aarch64-apple-darwin"

.type @S, struct
    .field i64
.endtype

.proc @bad_meta (%p: ptr) : i64
entry:
    %v = add.i64 1, 2: byval(@S)
    ret %v
.endproc
