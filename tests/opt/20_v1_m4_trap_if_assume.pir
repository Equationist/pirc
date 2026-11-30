// EXPECT-NOT: trap_if
// EXPECT-NOT: assume
// EXPECT: ret 77
target "aarch64-apple-darwin"

export func @fold_hints() -> i32 cc "c" {
.entry:
    %z = const.i8 0
    %o = const.i8 1
    trap_if %z
    assume %o
    ret 77
}
