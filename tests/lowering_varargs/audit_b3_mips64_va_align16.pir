// MODE: HIR
// Regression for B3 Bug #4: MIPS64 N64 variadic i128 and 16-byte-aligned byval structs
// use uniform 8-byte slot alignment on the cabi.c caller side (no stack_align 16 /
// byval_align 16 mismatch against pir_abi_plan_va_arg's 8-byte cursor alignment).
// EXPECT_LIR_FORBIDS: va_arg
// EXPECT_LIR_FORBIDS: i128
// EXPECT_LIR_FORBIDS: stack_align 16
// EXPECT_LIR_FORBIDS: byval_align 16
// EXPECT_LIR_CONTAINS: byval_align 8
target "mips64-unknown-linux-gnu"

type @S16 = { i128 }
type @S24 = { i64, i64, i64 }, align 16

extern func @vsink(%a0: i64, ...) -> void cc "c" nounwind

export func @call_va(%a0: i64, %vp: ptr, %p16: ptr, %p24: ptr) -> void cc "c" nounwind {
.entry:
    %v = load.i128 %vp, align 16
    call @vsink(%a0, %v: i128, %p16: byval(@S16), %p24: byval(@S24))
    ret
}

export func @recv_va(%a0: i64, ...) -> i128 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v = va_arg.i128 %ap
    va_end %ap
    ret %v
}
