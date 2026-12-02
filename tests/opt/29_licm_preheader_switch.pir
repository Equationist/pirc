// OPT_LEVEL: -O2
// EXPECT_RET: 14
// Regression (OPT-8a): pir_loop_ensure_preheader must not reuse a multi-edge
// switch predecessor whose cases all target the header with distinct args.

@g = global i32 = 5, align 4

func @f(%k: i32) -> i32 noinline {
.entry:
    %p = addr @g
    store.i32 5, %p, align 4
    switch.i32 %k, default .hdr(0) [
        1 -> .hdr(1),
        2 -> .hdr(2)
    ]
.hdr(%i: i32):
    %c = cmp_lt_s.i32 %i, 10
    br %c, .body, .exit
.body:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1 [wrap]
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1 [wrap]
    jmp .hdr(%ni)
.exit:
    %r = load.i32 %p, align 4
    ret %r
}

export func @main() -> i32 {
.entry:
    %r = call @f(1)
    ret %r
}
