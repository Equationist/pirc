// MODE: HIR
// EXPECT_RET: 0
// Regression for LOW-1: big-endian 64-bit i128 variadic/parameter word order on mips64.
target "mips64-unknown-elf"

func @v_i128(%n: i32, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i128 %ap
    va_end %ap
    %lo = trunc.i64 %a
    %hi128 = shr.i128 %a, 64 [mask]
    %hi = trunc.i64 %hi128
    %ok1 = cmp_eq.i64 %lo, 99
    %ok2 = cmp_eq.i64 %hi, 7
    %ok = and.i8 %ok1, %ok2
    %r = select.i32 %ok, 0, 42
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %hi = shl.i128 7, 64 [mask]
    %x = or.i128 %hi, 99
    %r = call @v_i128(1, %x: i128)
    ret %r
}
