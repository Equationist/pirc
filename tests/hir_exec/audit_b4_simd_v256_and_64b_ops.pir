// MODE: HIR
// EXPECT_RET: 0
// Regression for B4:
//   Exercises 64-bit-lane vectors (v2i64/v4i64/v2f64) and 256-bit narrow vectors
//   (v8i32/v8i16) across splat/extract/insert/shuffle/cmp/select/casts.
target "aarch64-apple-darwin"

export func @main() -> i32 cc "c" nounwind {
.entry:
    // v2i64 splat, insert, extract, shuffle, cmp, select
    %a64 = splat.v2i64 10
    %a64_1 = insert.v2i64 %a64, 25, 1
    %b64 = splat.v2i64 20
    %b64_1 = insert.v2i64 %b64, 5, 1
    %sh64 = shuffle.v2i64 %a64_1, %b64_1 [ 1, 2 ]
    %m64 = cmp_gt_s.v2i64 %a64_1, %b64_1
    %sel64 = select.v2i64 %m64, %a64_1, %b64_1
    %s0 = extract.v2i64 %sel64, 0
    %s1 = extract.v2i64 %sel64, 1
    %sh0 = extract.v2i64 %sh64, 0
    %sh1 = extract.v2i64 %sh64, 1
    %ok1 = cmp_eq.i64 %s0, 20
    %ok2 = cmp_eq.i64 %s1, 25
    %ok3 = cmp_eq.i64 %sh0, 25
    %ok4 = cmp_eq.i64 %sh1, 20

    // v2f64 splat, insert, fcmp, select
    %af = splat.v2f64 1.5
    %af1 = insert.v2f64 %af, 4.5, 1
    %bf = splat.v2f64 3.0
    %mf = fcmp_olt.v2f64 %af1, %bf
    %sf = select.v2f64 %mf, %af1, %bf
    %sf0 = extract.v2f64 %sf, 0
    %sf1 = extract.v2f64 %sf, 1
    %ok5 = fcmp_oeq.f64 %sf0, 1.5
    %ok6 = fcmp_oeq.f64 %sf1, 3.0

    // v8i32 insert/extract at lanes >= 4 (pieces 2 and 3 on 64-bit SIMD) + cross-piece shuffle
    %v8 = splat.v8i32 1
    %v8_1 = insert.v8i32 %v8, 10, 0
    %v8_2 = insert.v8i32 %v8_1, 50, 5
    %v8_3 = insert.v8i32 %v8_2, 70, 7
    %w8 = splat.v8i32 2
    %w8_1 = insert.v8i32 %w8, 90, 6
    %sh8 = shuffle.v8i32 %v8_3, %w8_1 [ 5, 7, 14, 0, 1, 2, 3, 4 ]
    %e5 = extract.v8i32 %v8_3, 5
    %sh8_0 = extract.v8i32 %sh8, 0
    %sh8_1 = extract.v8i32 %sh8, 1
    %sh8_2 = extract.v8i32 %sh8, 2
    %ok7 = cmp_eq.i32 %e5, 50
    %ok8 = cmp_eq.i32 %sh8_0, 50
    %ok9 = cmp_eq.i32 %sh8_1, 70
    %ok10 = cmp_eq.i32 %sh8_2, 90

    // Cross-width casts: v8i32 -> v8i16 -> v8i32 and v4i32 -> v4i64
    %t16 = trunc.v8i16 %sh8
    %e16 = sext.v8i32 %t16
    %ce2 = extract.v8i32 %e16, 2
    %ok11 = cmp_eq.i32 %ce2, 90

    %v4 = splat.v4i32 7
    %v4_1 = insert.v4i32 %v4, 42, 3
    %v4_64 = sext.v4i64 %v4_1
    %c64_3 = extract.v4i64 %v4_64, 3
    %ok12 = cmp_eq.i64 %c64_3, 42

    %p1 = and.i8 %ok1, %ok2
    %p2 = and.i8 %p1, %ok3
    %p3 = and.i8 %p2, %ok4
    %p4 = and.i8 %p3, %ok5
    %p5 = and.i8 %p4, %ok6
    %p6 = and.i8 %p5, %ok7
    %p7 = and.i8 %p6, %ok8
    %p8 = and.i8 %p7, %ok9
    %p9 = and.i8 %p8, %ok10
    %p10 = and.i8 %p9, %ok11
    %p11 = and.i8 %p10, %ok12
    %z = zext.i32 %p11
    %ret = sub.i32 1, %z [wrap]
    ret %ret
}
