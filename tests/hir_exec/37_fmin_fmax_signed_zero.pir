// MODE: HIR
// EXPECT_RET: 0
// Regression for LOW-10: fmin/fmax lowering preserves IEEE-754 signed-zero semantics (-0.0 < +0.0).
target "x86_64-apple-darwin"

export func @main() -> i32 cc "c" nounwind {
.entry:
    // f32 signed zero: fmin(-0.0, +0.0) == -0.0, fmin(+0.0, -0.0) == -0.0
    %neg0_i = const.i32 2147483648
    %neg0   = bitcast.f32 %neg0_i
    %pos0   = const.f32 0.0
    %m1     = fmin.f32 %neg0, %pos0
    %m2     = fmin.f32 %pos0, %neg0
    %m1_i   = bitcast.i32 %m1
    %m2_i   = bitcast.i32 %m2
    %ok1    = cmp_eq.i32 %m1_i, 2147483648
    %ok2    = cmp_eq.i32 %m2_i, 2147483648

    // f32 signed zero: fmax(+0.0, -0.0) == +0.0, fmax(-0.0, +0.0) == +0.0
    %M1     = fmax.f32 %pos0, %neg0
    %M2     = fmax.f32 %neg0, %pos0
    %M1_i   = bitcast.i32 %M1
    %M2_i   = bitcast.i32 %M2
    %ok3    = cmp_eq.i32 %M1_i, 0
    %ok4    = cmp_eq.i32 %M2_i, 0

    // f64 signed zero: fmin(-0.0, +0.0) == -0.0, fmax(+0.0, -0.0) == +0.0
    %dneg0_i = const.i64 9223372036854775808
    %dneg0   = bitcast.f64 %dneg0_i
    %dpos0   = const.f64 0.0
    %dm1     = fmin.f64 %dneg0, %dpos0
    %dM1     = fmax.f64 %dpos0, %dneg0
    %dm1_i   = bitcast.i64 %dm1
    %dM1_i   = bitcast.i64 %dM1
    %ok5     = cmp_eq.i64 %dm1_i, 9223372036854775808
    %ok6     = cmp_eq.i64 %dM1_i, 0

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %ok5, %ok6
    %b1 = and.i8 %a1, %a2
    %ok = and.i8 %b1, %a3
    %r  = select.i32 %ok, 0, 42
    ret %r
}
