// MODE: HIR
// EXPECT_RET: 0
// Regression for R2-L1: scalarized SIMD (max_simd_bits==0) variadic f32-lane vectors
// must promote each f32 lane via fpext.f64 on cc "c" calls to match va_arg lowering.
target "s390x-unknown-linux-gnu"

func @vtake(%n: i32, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v4 = va_arg.v4f32 %ap
    %vi = va_arg.v2i64 %ap
    %v2 = va_arg.v2f32 %ap
    va_end %ap

    %f0 = extract.v4f32 %v4, 0
    %f3 = extract.v4f32 %v4, 3
    %i0 = extract.v2i64 %vi, 0
    %i1 = extract.v2i64 %vi, 1
    %g1 = extract.v2f32 %v2, 1

    %ok0 = fcmp_oeq.f32 %f0, 1.5
    %ok1 = fcmp_oeq.f32 %f3, 5.25
    %ok2 = cmp_eq.i64 %i0, 10
    %ok3 = cmp_eq.i64 %i1, 20
    %ok4 = fcmp_oeq.f32 %g1, 7.5

    %a0 = and.i8 %ok0, %ok1
    %a1 = and.i8 %ok2, %ok3
    %a2 = and.i8 %a0, %a1
    %ok = and.i8 %a2, %ok4
    %r  = select.i32 %ok, 0, 1
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %z4  = splat.v4f32 1.5
    %v4  = insert.v4f32 %z4, 5.25, 3
    %zi  = splat.v2i64 10
    %vi  = insert.v2i64 %zi, 20, 1
    %z2  = splat.v2f32 2.0
    %v2  = insert.v2f32 %z2, 7.5, 1
    %r   = call @vtake(3, %v4: v4f32, %vi: v2i64, %v2: v2f32)
    ret %r
}
