; MODE: HIR
; Regression for pre-release audit: AAPCS32 §6.5 variadic functions always use the
; Base Standard (no VFP registers for fixed HFA/f32/f64 params or HFA returns).
; EXPECT_SIG: @nv_hfa (f32 stack_align 4 group_words 2, f32) : f32
; EXPECT_SIG: @va_hfa (i32 group_words 2, i32, ...) : f32
; EXPECT_SIG: @va_hfa_big (ptr, ...) : f64
; EXPECT_LIR_FORBIDS: byval
.target "armv7-unknown-linux-gnueabihf"

.type @Hfa2, struct
    .field f32
    .field f32
.endtype

.type @Hfa4d, struct
    .field f64
    .field f64
    .field f64
    .field f64
.endtype

.proc export @nv_hfa (%h: byval(@Hfa2)) : f32, cc "c", nounwind
entry:
    %p0 = field_ptr @Hfa2, %h, 0
    %p1 = field_ptr @Hfa2, %h, 1
    %a  = load.f32 %p0, align 4
    %b  = load.f32 %p1, align 4
    %r  = fadd.f32 %a, %b
    ret %r
.endproc

.proc export @va_hfa (%h: byval(@Hfa2), ...) : f32, cc "c", nounwind
entry:
    %p0 = field_ptr @Hfa2, %h, 0
    %p1 = field_ptr @Hfa2, %h, 1
    %a  = load.f32 %p0, align 4
    %b  = load.f32 %p1, align 4
    %r  = fadd.f32 %a, %b
    ret %r
.endproc

.proc export @va_hfa_big (%h: byval(@Hfa4d), ...) : f64, cc "c", nounwind
entry:
    %p0 = field_ptr @Hfa4d, %h, 0
    %a  = load.f64 %p0, align 8
    ret %a
.endproc
