// MODE: HIR
// V1-M2: layout field exceeding explicit layout size is rejected.
target "x86_64-unknown-linux-gnu"
type @Bad = layout(size 16, align 8) { @0: i8, @12: i64 }
export func @f() -> i32 { .entry: ret 0 }
