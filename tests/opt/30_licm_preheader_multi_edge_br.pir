// OPT_LEVEL: -O2
// EXPECT_RET: 26
// Regression (OPT-8b): pir_loop_ensure_preheader must not reuse a multi-edge
// br predecessor targeting the same header with different arguments.

func @f(%p: ptr, %flag: i8) -> i32 noinline {
.entry:
    br %flag, .hdr(0, 1, 2, 3, 4), .hdr(10, 5, 6, 7, 8)
.hdr(%i: i32, %a: i32, %b: i32, %d: i32, %e: i32):
    %c = cmp_lt_s.i32 %i, 10
    br %c, .body, .exit
.body:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1 [wrap]
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1 [wrap]
    jmp .hdr(%ni, %a, %b, %d, %e)
.exit:
    %s1 = add.i32 %a, %b [wrap]
    %s2 = add.i32 %d, %e [wrap]
    %s3 = add.i32 %s1, %s2 [wrap]
    ret %s3
}

export func @main() -> i32 {
.entry:
    %z = const.i64 0
    %nullp = inttoptr.ptr %z
    %r = call @f(%nullp, 0)
    ret %r
}
