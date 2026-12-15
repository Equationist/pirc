; MODE: HIR
; Regression for B3 Bug #2: Win64 ARM64 >16B variadic HFA byval structs must pass
; indirectly via hidden pointer in 1 GP slot on BOTH caller and callee (mem_step = 8,
; double load.ptr dereference before memcpy).
; EXPECT_LIR_FORBIDS: byval
; EXPECT_LIR_FORBIDS: va_arg_buf
; EXPECT_LIR_CONTAINS: ptr_add.i64 %lld_5, 8
; EXPECT_LIR_CONTAINS: call @memcpy(%dst, %lld_7, 24)
.target "aarch64-pc-windows-msvc"

.type @Hfa3d, struct
    .field f64
    .field f64
    .field f64
.endtype

.proc extern @vsink (%n: i32, ...) : void, cc "c", nounwind

.proc export @call_hfa (%p: ptr) : void, cc "c", nounwind
entry:
    call @vsink(1, %p: byval(@Hfa3d))
    ret
.endproc

.proc export @get_hfa (%n: i32, ...) : f64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %dst = alloca @Hfa3d
    va_arg_buf @Hfa3d, %dst, %ap
    va_end %ap
    %p = field_ptr @Hfa3d, %dst, 0
    %v = load.f64 %p, align 8
    ret %v
.endproc
