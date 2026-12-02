// OPT_LEVEL: -O2
// EXPECT_RET: 42
// Regression (OPT-1): DSE must treat readonly nounwind calls as memory reads
// so preceding stores observed by the callee are not deleted.

@g = global i32 = 0, align 4

func @read_g() -> i32 noinline readonly nounwind {
.entry:
    %p = addr @g
    %v = load.i32 %p, align 4
    ret %v
}

export func @main() -> i32 {
.entry:
    %p = addr @g
    store.i32 42, %p, align 4
    %v = call @read_g()
    store.i32 99, %p, align 4
    ret %v
}
