; MODE: HIR
; Regression for B3 Bug #3: IBM s390x variadic single-f32 byval struct sits at +0 in
; FP reg_save_area (high 32 bits of 64-bit FP reg) but right-justified at +4 in 8B
; overflow stack slot in .va_mem.
; EXPECT_LIR_FORBIDS: va_arg_buf
; EXPECT_LIR_CONTAINS: va_mem_2:
; EXPECT_LIR_CONTAINS: ptr_add.i64 %lld_15, 4
.target "s390x-unknown-linux-gnu"

.type @F32Box, struct
    .field f32
.endtype

.proc export @get_f32 (%n: i32, ...) : f32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %dst = alloca @F32Box
    va_arg_buf @F32Box, %dst, %ap
    va_end %ap
    %v = load.f32 %dst, align 4
    ret %v
.endproc
