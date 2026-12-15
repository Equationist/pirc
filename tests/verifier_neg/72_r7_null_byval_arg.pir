.target "aarch64-apple-darwin"

.type @S, struct
    .field i64
    .field i64
.endtype

.proc extern @take_s (byval(@S)) : i64, cc "c"

.proc @bad_call () : i64
entry:
    %r = call @take_s(0)
    ret %r
.endproc
