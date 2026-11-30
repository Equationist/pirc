// MODE: HIR
// V1-M1: Legacy bracketed function attribute [nounwind] is rejected.
target "x86_64-unknown-linux-gnu"
export func @f() -> i32 cc "c" [nounwind] {
.entry:
    ret 0
}
