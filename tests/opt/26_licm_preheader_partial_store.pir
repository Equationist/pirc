// OPT_LEVEL: -O2
// EXPECT_RET: 8
// Regression (OPT-5): LICM preheader store forwarding must not skip over
// intervening aliasing stores of a different type.

@g = global i32 = 0, align 4

export func @main() -> i32 {
.entry:
    %p = addr @g
    store.i32 0, %p, align 4
    store.i8 5, %p, align 1
    jmp .header(0)
.header(%i: i32):
    %c = cmp_lt_s.i32 %i, 3
    br %c, .body, .exit
.body:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1 [wrap]
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1 [wrap]
    jmp .header(%ni)
.exit:
    %res = load.i32 %p, align 4
    ret %res
}
