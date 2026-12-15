; EXPECT-ERR: tailcall return type 0 mismatch with caller
.target "aarch64-apple-darwin"

.proc @callee (%x: i32) : i64
entry:
    %r = sext.i64 %x
    ret %r
.endproc

.proc @caller (%x: i32) : i32
entry:
    tailcall @callee(%x)
.endproc
