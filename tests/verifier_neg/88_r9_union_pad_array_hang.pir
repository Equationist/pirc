target "x86_64-unknown-linux-gnu"
type @Pad4 = layout(size 4, align 1) {}
type @U = union { @Pad4, i32 }
type @A = [200000000 x @U]
@g = global @A = { 1 }, align 4
export func @f() -> i32 { .entry: ret 0 }
