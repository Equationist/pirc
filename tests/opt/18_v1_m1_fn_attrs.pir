// OPT_LEVEL: -O2
// EXPECT_RET: 42
// EXPECT_LIR_CONTAINS: call @kept_noinline
// EXPECT_LIR_CONTAINS: alloca.ptr 4
target "aarch64-apple-darwin"

func @kept_noinline(%x: i32) -> i32 cc "internal" noinline nounwind {
.entry:
    %r = add.i32 %x, 1
    ret %r
}

func @custom_rt(%x: i32) -> i32 cc "internal" returns_twice nounwind {
.entry:
    ret %x
}

func @with_rt(%x: i32) -> i32 cc "internal" nounwind {
.entry:
    // Because @custom_rt has returns_twice, mem2reg must NOT promote this alloca!
    %slot = alloca.ptr 4, align 4
    store.i32 %x, %slot, align 4
    %t = call @custom_rt(1)
    %v = load.i32 %slot, align 4
    %s = add.i32 %v, %t
    ret %s
}

export func @main() -> i32 cc "c" {
.entry:
    %a = call @kept_noinline(40)
    %b = call @with_rt(%a)
    ret %b
}
