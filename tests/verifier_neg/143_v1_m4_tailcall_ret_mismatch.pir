// EXPECT-ERR: tailcall return type 0 mismatch with caller
target "aarch64-apple-darwin"

func @callee(%x: i32) -> i64 {
.entry:
    %r = sext.i64 %x
    ret %r
}

func @caller(%x: i32) -> i32 {
.entry:
    tailcall @callee(%x)
}
