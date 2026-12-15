; MODE: HIR
; EXPECT_RET: 0
; Regression for Audit A2: s390x variadic v256 (indirect ptr, must NOT also set force_mem)
; and variadic 4B single-f32 byval struct (placed at +0 in FP RSA, +4 in overflow stack).
.target "s390x-unknown-linux-gnu"

.type @SF4, struct
    .field f32
.endtype

.proc @va_check (%n: i32, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %s0 = alloca @SF4, align 4
    va_arg_buf @SF4, %s0, %ap
    %v = va_arg.v8f32 %ap
    %d1 = va_arg.f64 %ap
    %d2 = va_arg.f64 %ap
    %d3 = va_arg.f64 %ap
    %s4 = alloca @SF4, align 4
    va_arg_buf @SF4, %s4, %ap
    va_end %ap
    %p0 = field_ptr @SF4, %s0, 0
    %f0 = load.f32 %p0, align 4
    %ok0 = fcmp_oeq.f32 %f0, 3.25
    %v0 = extract.v8f32 %v, 0
    %v7 = extract.v8f32 %v, 7
    %ok1 = fcmp_oeq.f32 %v0, 1.5
    %ok2 = fcmp_oeq.f32 %v7, 9.5
    %ok3 = fcmp_oeq.f64 %d1, 10.0
    %ok4 = fcmp_oeq.f64 %d2, 20.0
    %ok5 = fcmp_oeq.f64 %d3, 30.0
    %p4 = field_ptr @SF4, %s4, 0
    %f4 = load.f32 %p4, align 4
    %ok6 = fcmp_oeq.f32 %f4, 6.75
    %a0 = and.i8 %ok0, %ok1
    %a1 = and.i8 %ok2, %ok3
    %a2 = and.i8 %ok4, %ok5
    %a3 = and.i8 %a0, %a1
    %a4 = and.i8 %a2, %ok6
    %ok = and.i8 %a3, %a4
    %r = select.i32 %ok, 0, 1
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a0 = alloca @SF4, align 4
    %pa0 = field_ptr @SF4, %a0, 0
    store.f32 3.25, %pa0, align 4
    %a4 = alloca @SF4, align 4
    %pa4 = field_ptr @SF4, %a4, 0
    store.f32 6.75, %pa4, align 4
    %z = splat.v8f32 1.5
    %v = insert.v8f32 %z, 9.5, 7
    %r = call @va_check(6, %a0: byval(@SF4), %v: v8f32, 10.0: f64, 20.0: f64, 30.0: f64, %a4: byval(@SF4))
    ret %r
.endproc
