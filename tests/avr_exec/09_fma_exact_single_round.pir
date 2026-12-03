// Regression test: exact single-rounding IEEE-754 fma.f64 and fma.f32 on
// soft-float AVR (runtime/pir_rt_math_a16.h with PIR_RT_SOFT_FLOAT=1).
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
    %a1 = bitcast.f64 4607182418800017409
    %b1 = bitcast.f64 4607182418800017406
    %c1 = bitcast.f64 -4616189618054758400
    %e1 = call @check_fma64(%a1, %b1, %c1, -5084564042388668416)

    %a2 = bitcast.f64 9214364837600034816
    %b2 = bitcast.f64 4611686018427387904
    %c2 = bitcast.f64 -8901926345005088768
    %e2 = call @check_fma64(%a2, %b2, %c2, 9214364837600034816)

    %nz = bitcast.f64 -9223372036854775808
    %pz = bitcast.f64 0
    %e3 = call @check_fma64(%nz, %pz, %nz, -9223372036854775808)

    %fa1 = bitcast.f32 1065353217
    %fb1 = bitcast.f32 1065353214
    %fc1 = bitcast.f32 -1082130432
    %e4 = call @check_fma32(%fa1, %fb1, %fc1, -1468006400)

    %fa2 = bitcast.f32 2130706432
    %fb2 = bitcast.f32 1073741824
    %fc2 = bitcast.f32 -16777216
    %e5 = call @check_fma32(%fa2, %fb2, %fc2, 2130706432)

    %s1 = add.i32 %e1, %e2 [wrap]
    %s2 = add.i32 %s1, %e3 [wrap]
    %s3 = add.i32 %s2, %e4 [wrap]
    %s4 = add.i32 %s3, %e5 [wrap]
    ret %s4
}
