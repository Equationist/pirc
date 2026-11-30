// MODE: HIR
// V1-M1: Mismatched extern and definition signatures are rejected.
target "x86_64-unknown-linux-gnu"
extern func @foo(%x: i32) -> i32 cc "c"
export func @foo(%x: i64) -> i32 cc "c" {
.entry:
    %r = trunc.i32 %x
    ret %r
}
