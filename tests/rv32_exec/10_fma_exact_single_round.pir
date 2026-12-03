// Regression test: exact single-rounding IEEE-754 fma.f64 and fma.f32 in
// runtime/pir_rt_math_a16.h (both HW-float and soft-float C runtimes).
// EXPECT_EXIT: 0

func @check_fma64(%a: f64, %b: f64, %c: f64, %want_bits: i64) -> i32 noinline nounwind {
.entry:
    %r = fma.f64 %a, %b, %c
    %rb = bitcast.i64 %r
    %ok = cmp_eq.i64 %rb, %want_bits
    %res = select.i32 %ok, 0, 1
    ret %res
}

func @check_fma32(%a: f32, %b: f32, %c: f32, %want_bits: i32) -> i32 noinline nounwind {
.entry:
    %r = fma.f32 %a, %b, %c
    %rb = bitcast.i32 %r
    %ok = cmp_eq.i32 %rb, %want_bits
    %res = select.i32 %ok, 0, 1
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1) (1 + 2^-52) * (1 - 2^-52) + (-1.0) == -2^-104 (0xB970000000000000).
    //    Naive a*b+c rounds a*b to 1.0 and yields 0.0.
    %a1 = bitcast.f64 4607182418800017409    // 0x3FF0000000000001 = 1 + 2^-52
    %b1 = bitcast.f64 4607182418800017406    // 0x3FEFFFFFFFFFFFFE = 1 - 2^-52
    %c1 = bitcast.f64 -4616189618054758400   // 0xBFF0000000000000 = -1.0
    %e1 = call @check_fma64(%a1, %b1, %c1, -5084564042388668416) // 0xB970000000000000

    // 2) Intermediate overflow avoided: 2^1023 * 2.0 + (-2^1023) == 2^1023 (0x7FE0000000000000).
    //    Naive a*b overflows to +Inf and yields +Inf.
    %a2 = bitcast.f64 9214364837600034816    // 0x7FE0000000000000 = 2^1023
    %b2 = bitcast.f64 4611686018427387904    // 0x4000000000000000 = 2.0
    %c2 = bitcast.f64 -8901926345005088768   // 0xFFE0000000000000 = -2^1023
    %e2 = call @check_fma64(%a2, %b2, %c2, 9214364837600034816)

    // 3) Signed-zero: (-0.0) * (+0.0) + (-0.0) == -0.0 (0x8000000000000000).
    %nz = bitcast.f64 -9223372036854775808   // 0x8000000000000000
    %pz = bitcast.f64 0
    %e3 = call @check_fma64(%nz, %pz, %nz, -9223372036854775808)

    // 4) Exact cancellation: 3.0 * 5.0 + (-15.0) == +0.0.
    %f3 = const.f64 3.0
    %f5 = const.f64 5.0
    %fm15 = const.f64 -15.0
    %e4 = call @check_fma64(%f3, %f5, %fm15, 0)

    // 5) f32: (1 + 2^-23) * (1 - 2^-23) + (-1.0f) == -2^-46 (0xA8800000).
    %fa1 = bitcast.f32 1065353217            // 0x3F800001
    %fb1 = bitcast.f32 1065353214            // 0x3F7FFFFE
    %fc1 = bitcast.f32 -1082130432           // 0xBF800000
    %e5 = call @check_fma32(%fa1, %fb1, %fc1, -1468006400) // 0xA8800000

    // 6) f32 intermediate overflow avoided: 2^127 * 2.0f + (-2^127) == 2^127 (0x7F000000).
    %fa2 = bitcast.f32 2130706432            // 0x7F000000
    %fb2 = bitcast.f32 1073741824            // 0x40000000
    %fc2 = bitcast.f32 -16777216             // 0xFF000000
    %e6 = call @check_fma32(%fa2, %fb2, %fc2, 2130706432)

    %s1 = add.i32 %e1, %e2 [wrap]
    %s2 = add.i32 %s1, %e3 [wrap]
    %s3 = add.i32 %s2, %e4 [wrap]
    %s4 = add.i32 %s3, %e5 [wrap]
    %s5 = add.i32 %s4, %e6 [wrap]
    ret %s5
}
