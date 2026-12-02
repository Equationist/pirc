// MODE: HIR
// EXPECT_RET: 0
// Regression for LOW-4 (Win64 ARM64 va_arg.i128 no GP pad) & LOW-17 (Win64 ARM64 variadic v128 roundtrip).
target "aarch64-pc-windows-msvc"

func @v_i128(%n: i32, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i128 %ap
    %tail = va_arg.i64 %ap
    va_end %ap
    %lo = trunc.i64 %a
    %hi128 = shr.i128 %a, 64 [mask]
    %hi = trunc.i64 %hi128
    %ok1 = cmp_eq.i64 %lo, 99
    %ok2 = cmp_eq.i64 %hi, 7
    %ok3 = cmp_eq.i64 %tail, 123
    %ok12 = and.i8 %ok1, %ok2
    %ok = and.i8 %ok12, %ok3
    %r = select.i32 %ok, 0, 1
    ret %r
}

func @v_vec(%n: i32, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v4 = va_arg.v4i32 %ap
    %tail = va_arg.i32 %ap
    va_end %ap
    %e2 = extract.v4i32 %v4, 2
    %ok1 = cmp_eq.i32 %e2, 30
    %ok2 = cmp_eq.i32 %tail, 88
    %ok = and.i8 %ok1, %ok2
    %r = select.i32 %ok, 0, 2
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %hi = shl.i128 7, 64 [mask]
    %x = or.i128 %hi, 99
    %r1 = call @v_i128(1, %x: i128, 123: i64)
    %c1 = cmp_ne.i32 %r1, 0
    br %c1, .fail(%r1), .t2

.t2:
    %v0 = splat.v4i32 10
    %v1 = insert.v4i32 %v0, 30, 2
    %r2 = call @v_vec(1, %v1: v4i32, 88: i32)
    ret %r2

.fail(%code: i32):
    ret %code
}
