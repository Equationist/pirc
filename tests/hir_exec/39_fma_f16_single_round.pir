// MODE: HIR
// EXPECT_RET: 0
// Regression for R2-L4: fma.f16 must perform single IEEE-754 rounding (via f64 + round-to-odd)
// instead of double-rounding through f32.

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Case 1: 683.0 * 6.0 + 2^-14 = 4098 + 2^-14 -> exact f16 is 4100.0 (0x6C01);
    // double-rounding through f32 loses the sticky bit and yields 4096.0 (0x6C00).
    %a1 = const.f16 683.0
    %b1 = const.f16 6.0
    %c1 = bitcast.f16 0x0400
    %r1 = fma.f16 %a1, %b1, %c1
    %bits1 = bitcast.i16 %r1
    %ok1 = cmp_eq.i16 %bits1, 0x6C01

    // Case 2: negative mirror: (-683.0) * 6.0 + (-2^-14) -> -4100.0 (0xEC01)
    %a2 = const.f16 -683.0
    %c2 = bitcast.f16 0x8400
    %r2 = fma.f16 %a2, %b1, %c2
    %bits2 = bitcast.i16 %r2
    %ok2 = cmp_eq.i16 %bits2, 0xEC01

    // Case 3: exact midpoint with zero residual: 683.0 * 6.0 + 0.0 = 4098.0 -> RNE to even 4096.0 (0x6C00)
    %c3 = const.f16 0.0
    %r3 = fma.f16 %a1, %b1, %c3
    %bits3 = bitcast.i16 %r3
    %ok3 = cmp_eq.i16 %bits3, 0x6C00

    %t0 = and.i8 %ok1, %ok2
    %ok = and.i8 %t0, %ok3
    %ret = select.i32 %ok, 0, 1
    ret %ret
}
