; EXPECT-ERR: tailcall requires non-variadic cc "internal" callee
.target "aarch64-apple-darwin"

.proc @c_fn (%x: i32) : i32, cc "c"
entry:
    ret %x
.endproc

.proc @caller (%x: i32) : i32
entry:
    tailcall @c_fn(%x)
.endproc
