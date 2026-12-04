// Expected failure: integer immediate explicit type mismatch.
target "x86_64-unknown-linux-gnu"

export func @bad_imm_type(%x: i64) -> i64 {
.entry:
    %r = add.i64 %x, 1: i32 [wrap]
    ret %r
}
