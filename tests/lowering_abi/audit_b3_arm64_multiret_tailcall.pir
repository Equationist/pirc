// MODE: HIR
// Regression for B3 Bug #1 (ARM64): native tailcall must be lowered to call + ret
// inside PIR_CABI_RET_MULTI_REG and PIR_CABI_RET_SRET_X8 functions.
// EXPECT_LIR_FORBIDS: tailcall
// EXPECT_LIR_FORBIDS: retbuf
// EXPECT_LIR_CONTAINS: multi_ret
// EXPECT_LIR_CONTAINS: sret_x8
target "aarch64-apple-darwin"

type @Pair = { i64, i64 }
type @Big  = { i64, i64, i64 }

func @fill_pair(%p: ptr) -> void nounwind {
.entry:
    store.i64 11, %p, align 8
    %p1 = ptr_add.i64 %p, 8
    store.i64 22, %p1, align 8
    ret
}

func @fill_big(%p: ptr) -> void nounwind {
.entry:
    store.i64 33, %p, align 8
    ret
}

export func @make_pair(%out: retbuf(@Pair)) -> void cc "c" nounwind {
.entry:
    tailcall @fill_pair(%out)
}

export func @make_big(%out: retbuf(@Big)) -> void cc "c" nounwind {
.entry:
    tailcall @fill_big(%out)
}
