// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_FORBIDS: alloca.ptr
// EXPECT_LIR_FORBIDS: call @strlen
// EXPECT_LIR_FORBIDS: div_s.i32
// Regression test for clean -O2 tweaks:
//   1. try_sink_diamond_load does not escape alloca.ptr locals (promotes `cond ? a : b`)
//   2. immutable rodata strlen(@lit) folds to constant
//   3. signed div_s by positive power of 2 lowers to exact biased sar (incl. INT32_MIN)

target "aarch64-apple-darwin"

extern func @strlen(%s: ptr) -> i64 cc "c"

@s_cat = data [8 x i8] = "catalog\0", align 1
@s_empty = data [1 x i8] = "\0", align 1

export func @ternary_locals(%c: i8, %x: i32, %y: i32) -> i32 noinline cc "c" {
.entry:
    %pa = alloca.ptr 4, align 4
    %pb = alloca.ptr 4, align 4
    store.i32 %x, %pa, align 4
    store.i32 %y, %pb, align 4
    br %c, .t, .f
.t:
    %va = load.i32 %pa, align 4
    jmp .merge(%va)
.f:
    %vb = load.i32 %pb, align 4
    jmp .merge(%vb)
.merge(%r: i32):
    ret %r
}

export func @sdiv_pow2(%x: i32) -> i32 noinline cc "c" {
.entry:
    %q1 = div_s.i32 %x, 32768
    %q2 = div_s.i32 %x, 2
    %s  = add.i32 %q1, %q2 [wrap]
    ret %s
}

export func @const_strlens() -> i64 noinline cc "c" {
.entry:
    %p1 = addr @s_cat
    %n1 = call @strlen(%p1)
    %p2 = addr @s_empty
    %n2 = call @strlen(%p2)
    %p3 = ptr_add.i64 %p1, 3
    %n3 = call @strlen(%p3)
    %a  = add.i64 %n1, %n2 [wrap]
    %b  = add.i64 %a, %n3 [wrap]
    ret %b
}

export func @main() -> i32 cc "c" {
.entry:
    %t1 = call @ternary_locals(1, 11, 22)
    %t2 = call @ternary_locals(0, 11, 22)
    %ok1 = cmp_eq.i32 %t1, 11
    %ok2 = cmp_eq.i32 %t2, 22
    %a1  = and.i8 %ok1, %ok2

    // INT32_MIN (-2147483648): /32768 = -65536, /2 = -1073741824 -> sum = -1073807360
    %d0 = call @sdiv_pow2(-2147483648)
    %ok3 = cmp_eq.i32 %d0, -1073807360
    // -1: /32768 = 0, /2 = 0 -> sum = 0
    %d1 = call @sdiv_pow2(-1)
    %ok4 = cmp_eq.i32 %d1, 0
    // -32768: /32768 = -1, /2 = -16384 -> sum = -16385
    %d2 = call @sdiv_pow2(-32768)
    %ok5 = cmp_eq.i32 %d2, -16385
    // 32767: /32768 = 0, /2 = 16383 -> sum = 16383
    %d3 = call @sdiv_pow2(32767)
    %ok6 = cmp_eq.i32 %d3, 16383
    // -3: /32768 = 0, /2 = -1 -> sum = -1
    %d4 = call @sdiv_pow2(-3)
    %ok7 = cmp_eq.i32 %d4, -1

    // strlen("catalog") + strlen("") + strlen("alog") = 7 + 0 + 4 = 11
    %sl = call @const_strlens()
    %ok8 = cmp_eq.i64 %sl, 11

    %c1 = and.i8 %a1, %ok3
    %c2 = and.i8 %c1, %ok4
    %c3 = and.i8 %c2, %ok5
    %c4 = and.i8 %c3, %ok6
    %c5 = and.i8 %c4, %ok7
    %c6 = and.i8 %c5, %ok8
    %rv = select.i32 %c6, 0, 1
    ret %rv
}
