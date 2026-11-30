// MODE: HIR
// V1-M1: Legacy const.ptr @sym is rejected; canonical form is addr @sym.
target "x86_64-unknown-linux-gnu"
@g = global i32 = 1, align 4
export func @f() -> ptr cc "c" {
.entry:
    %p = const.ptr @g
    ret %p
}
