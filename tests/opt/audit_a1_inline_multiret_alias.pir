// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_CONTAINS: call @swap_pair
// Regression test: multi_ret callee must NOT be inlined when a derived pointer aliases rbuf.

target "aarch64-apple-darwin"

func @swap_pair(%out: ptr, %in: ptr) -> void cc "c" inline multi_ret(i64, i64, size 16, align 8) {
.entry:
    %in1 = ptr_add.i64 %in, 8
    %a = load.i64 %in, align 8
    %b = load.i64 %in1, align 8
    store.i64 %b, %out, align 8
    %out1 = ptr_add.i64 %out, 8
    store.i64 %a, %out1, align 8
    ret
}

export func @main() -> i32 cc "c" {
.entry:
    %buf = alloca.ptr 16, align 8
    store.i64 11, %buf, align 8
    %buf1 = ptr_add.i64 %buf, 8
    store.i64 22, %buf1, align 8
    // Pass derived pointer (ptr_add %buf, 0) aliasing %buf: must NOT inline!
    %alias_p = ptr_add.i64 %buf, 0
    call @swap_pair(%buf, %alias_p)
    %r0 = load.i64 %buf, align 8
    %r1 = load.i64 %buf1, align 8
    %ok0 = cmp_eq.i64 %r0, 22
    %ok1 = cmp_eq.i64 %r1, 11
    %ok = and.i8 %ok0, %ok1
    %res = select.i32 %ok, 0, 1
    ret %res
}
