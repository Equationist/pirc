// OPT_LEVEL: -O2
// EXPECT_RET: 42
// Regression (OPT-7): LICM invariant memory promotion must not hoist a load
// into the preheader when an early exit inside the loop can skip the store.

func @f(%p: ptr) -> i32 noinline {
.entry:
    jmp .header(0)
.header(%i: i32):
    %c = cmp_lt_s.i32 %i, 10
    br %c, .body, .exit
.body:
    %z = const.i64 0
    %nullp = inttoptr.ptr %z
    %isnull = cmp_eq.ptr %p, %nullp
    br %isnull, .exit, .latch
.latch:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1 [wrap]
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1 [wrap]
    jmp .header(%ni)
.exit:
    ret 42
}

export func @main() -> i32 {
.entry:
    %z = const.i64 0
    %nullp = inttoptr.ptr %z
    %r = call @f(%nullp)
    ret %r
}
