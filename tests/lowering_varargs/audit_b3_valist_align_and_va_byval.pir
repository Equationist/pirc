; MODE: HIR
; Regression for B3 Bug #7: pir_lower_varargs preserves explicit over-alignment on
; `alloca va_list, align N` and preserves `: ptr` explicit type on variadic `byval(va_list)`.
; EXPECT_LIR_FORBIDS: va_list
; EXPECT_LIR_CONTAINS: %ap16 = alloca.ptr 24, align 16
; EXPECT_LIR_CONTAINS: alloca.ptr 72, align 16
; EXPECT_LIR_CONTAINS: call @vsink(1, %ap16: ptr)
.target "x86_64-unknown-linux-gnu"

.proc extern @vsink (%n: i32, ...) : void, cc "c", nounwind

.proc export @va_al (%n: i32, ...) : void, cc "c", nounwind
entry:
    %ap16 = alloca va_list, align 16
    %ap64 = alloca va_list, align 64
    va_start %ap16
    va_start %ap64
    call @vsink(1, %ap16: byval(va_list))
    va_end %ap16
    va_end %ap64
    ret
.endproc
