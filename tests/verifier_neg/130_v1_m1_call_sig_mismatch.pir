// MODE: HIR
// V1-M1: Direct call signature override arity mismatch is rejected.
target "x86_64-unknown-linux-gnu"
sig @TwoArgs = (i32, i32) -> i32 cc "c"
extern func @callee(%a: i32) -> i32 cc "c"
export func @main() -> i32 cc "c" {
.entry:
    %r = call @callee : @TwoArgs(1)
    ret %r
}
