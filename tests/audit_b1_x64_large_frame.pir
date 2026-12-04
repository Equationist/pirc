// MODE: HIR
// EXPECT_RET: 0
// Regression for B1: large stack frame >= 4096B (Darwin ___chkstk_darwin & Linux stack probe)
target "x86_64-apple-darwin"

func @test_large_frame(%seed: i32) -> i32 cc "c" nounwind {
.entry:
    %buf = alloca.ptr 8192, align 16
    %p0 = ptr_add.i64 %buf, 0
    %p1 = ptr_add.i64 %buf, 4096
    %p2 = ptr_add.i64 %buf, 8188
    %v1 = add.i32 %seed, 10 [wrap]
    %v2 = add.i32 %seed, 20 [wrap]
    store.i32 %seed, %p0, align 4
    store.i32 %v1, %p1, align 4
    store.i32 %v2, %p2, align 4
    %r0 = load.i32 %p0, align 4
    %r1 = load.i32 %p1, align 4
    %r2 = load.i32 %p2, align 4
    %s0 = add.i32 %r0, %r1 [wrap]
    %s1 = add.i32 %s0, %r2 [wrap]
    ret %s1
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @test_large_frame(100)
    // 100 + 110 + 120 = 330
    %ok = cmp_eq.i32 %r, 330
    %z = zext.i32 %ok
    %ret = sub.i32 1, %z [wrap]
    ret %ret
}
