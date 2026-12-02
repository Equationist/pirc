// MODE: HIR
// EXPECT_RET: 0
// Regression for LOW-9: direct f64 -> f16 RNE rounding without double rounding via f32.

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. x = 0x3FF005FFFFC00000 < H (1 + 3*2^-11): direct=0x3C01 (15361), double-round=0x3C02
    %b1 = const.i64 4607189015865589760
    %x1 = bitcast.f64 %b1
    %h1 = fptrunc.f16 %x1
    %r1 = bitcast.i16 %h1
    %ok1 = cmp_eq.i16 %r1, 15361

    // 2. x = 0x3FF0020000000001 > H_even (1 + 2^-11): direct=0x3C01 (15361), double-round=0x3C00
    %b2 = const.i64 4607184617823272961
    %x2 = bitcast.f64 %b2
    %h2 = fptrunc.f16 %x2
    %r2 = bitcast.i16 %h2
    %ok2 = cmp_eq.i16 %r2, 15361

    // 3. Exact midpoint with odd LSB: 0x3FF0060000000000 -> 0x3C02 (15362)
    %b3 = const.i64 4607189015869784064
    %x3 = bitcast.f64 %b3
    %h3 = fptrunc.f16 %x3
    %r3 = bitcast.i16 %h3
    %ok3 = cmp_eq.i16 %r3, 15362

    // 4. Subnormal midpoint + 1 ULP: 0x3E60000000000001 -> 0x0001
    %b4 = const.i64 4494592428115755009
    %x4 = bitcast.f64 %b4
    %h4 = fptrunc.f16 %x4
    %r4 = bitcast.i16 %h4
    %ok4 = cmp_eq.i16 %r4, 1

    // 5. Exact subnormal midpoint: 0x3E60000000000000 -> 0x0000 (RNE to even)
    %b5 = const.i64 4494592428115755008
    %x5 = bitcast.f64 %b5
    %h5 = fptrunc.f16 %x5
    %r5 = bitcast.i16 %h5
    %ok5 = cmp_eq.i16 %r5, 0

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %a1, %a2
    %ok = and.i8 %a3, %ok5
    %r  = select.i32 %ok, 0, 42
    ret %r
}
