// MODE: HIR
// EXPECT_RET: 0
// Regression for Audit A2: Big-Endian mips64 (--caps=msa & default) variadic v128
// requires 16-byte alignment and per-lane endian conversion (not full-vector bswap).
target "mips64-unknown-elf"

func @va_vec(%n: i32, ...) -> i32 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %tag = va_arg.i64 %ap
    %v   = va_arg.v4i32 %ap
    %end = va_arg.i64 %ap
    va_end %ap

    %ok0 = cmp_eq.i64 %tag, 111
    %e0  = extract.v4i32 %v, 0
    %e1  = extract.v4i32 %v, 1
    %e2  = extract.v4i32 %v, 2
    %e3  = extract.v4i32 %v, 3
    %ok1 = cmp_eq.i32 %e0, 0x01020304
    %ok2 = cmp_eq.i32 %e1, 0x11121314
    %ok3 = cmp_eq.i32 %e2, 0x21222324
    %ok4 = cmp_eq.i32 %e3, 0x31323334
    %ok5 = cmp_eq.i64 %end, 999

    %a0 = and.i8 %ok0, %ok1
    %a1 = and.i8 %ok2, %ok3
    %a2 = and.i8 %ok4, %ok5
    %a3 = and.i8 %a0, %a1
    %ok = and.i8 %a3, %a2
    %r  = select.i32 %ok, 0, 1
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %v0 = splat.v4i32 0x01020304
    %v1 = insert.v4i32 %v0, 0x11121314, 1
    %v2 = insert.v4i32 %v1, 0x21222324, 2
    %v3 = insert.v4i32 %v2, 0x31323334, 3
    %r  = call @va_vec(3, 111: i64, %v3: v4i32, 999: i64)
    ret %r
}
