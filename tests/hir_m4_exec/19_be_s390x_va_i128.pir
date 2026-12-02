// MODE: HIR
// EXPECT_RET: 0
// Regression for LOW-1 (BE i128 pair order) & LOW-2 (s390x va_arg.i128 2-reg step + spill boundary).
target "s390x-unknown-linux-gnu"

func @fixed_i128(%a: i128) -> i32 cc "c" nounwind {
.entry:
    %lo = trunc.i64 %a
    %hi128 = shr.i128 %a, 64 [mask]
    %hi = trunc.i64 %hi128
    %ok1 = cmp_eq.i64 %lo, 99
    %ok2 = cmp_eq.i64 %hi, 7
    %ok = and.i8 %ok1, %ok2
    %r = select.i32 %ok, 0, 1
    ret %r
}

func @v_i128_step(%n: i32, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i128 %ap
    %next = va_arg.i64 %ap
    va_end %ap
    %lo = trunc.i64 %a
    %hi128 = shr.i128 %a, 64 [mask]
    %hi = trunc.i64 %hi128
    %ok1 = cmp_eq.i64 %lo, 99
    %ok2 = cmp_eq.i64 %hi, 7
    %ok3 = cmp_eq.i64 %next, 999
    %ok12 = and.i8 %ok1, %ok2
    %ok = and.i8 %ok12, %ok3
    %r = select.i32 %ok, 0, 2
    ret %r
}

// 4 fixed GP args leave only 1 GP reg on s390x (r6), forcing i128 onto overflow_arg_area.
func @v_i128_spill(%a0: i64, %a1: i64, %a2: i64, %a3: i64, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %x = va_arg.i128 %ap
    %tail = va_arg.i64 %ap
    va_end %ap
    %lo = trunc.i64 %x
    %hi128 = shr.i128 %x, 64 [mask]
    %hi = trunc.i64 %hi128
    %ok1 = cmp_eq.i64 %lo, 555
    %ok2 = cmp_eq.i64 %hi, 13
    %ok3 = cmp_eq.i64 %tail, 777
    %ok12 = and.i8 %ok1, %ok2
    %ok = and.i8 %ok12, %ok3
    %r = select.i32 %ok, 0, 3
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %hi = shl.i128 7, 64 [mask]
    %x = or.i128 %hi, 99
    %r1 = call @fixed_i128(%x)
    %c1 = cmp_ne.i32 %r1, 0
    br %c1, .fail(%r1), .t2

.t2:
    %r2 = call @v_i128_step(1, %x: i128, 999: i64)
    %c2 = cmp_ne.i32 %r2, 0
    br %c2, .fail(%r2), .t3

.t3:
    %hi2 = shl.i128 13, 64 [mask]
    %x2 = or.i128 %hi2, 555
    %r3 = call @v_i128_spill(1, 2, 3, 4, %x2: i128, 777: i64)
    ret %r3

.fail(%code: i32):
    ret %code
}
