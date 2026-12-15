; MODE: HIR
; EXPECT_SIG: @f_empty_hfa (f32, f32) : f32
; EXPECT_SIG: @f_wrap_zero_hfa (f32, f32) : f32
; EXPECT_SIG: @f_zero_arr_non_hfa (i64) : f32
; EXPECT_LIR_FORBIDS: byval
.target "aarch64-unknown-linux-gnu"

.type @Empty, struct
.endtype
.type @EmptyHFA, struct
    .field @Empty
    .field f32
    .field f32
.endtype
.type @WrapZero, struct
    .field array(0, i8)
.endtype
.type @WrapZeroHFA, struct
    .field @WrapZero
    .field f32
    .field f32
.endtype
.type @ZeroArrHFA, struct
    .field array(0, f32)
    .field f32
    .field f32
.endtype

.proc export @f_empty_hfa (%s: byval(@EmptyHFA)) : f32, cc "c", nounwind
entry:
    %pa = field_ptr @EmptyHFA, %s, 1
    %pb = field_ptr @EmptyHFA, %s, 2
    %a = load.f32 %pa, align 4
    %b = load.f32 %pb, align 4
    %r = fadd.f32 %a, %b
    ret %r
.endproc

.proc export @f_wrap_zero_hfa (%s: byval(@WrapZeroHFA)) : f32, cc "c", nounwind
entry:
    %pa = field_ptr @WrapZeroHFA, %s, 1
    %pb = field_ptr @WrapZeroHFA, %s, 2
    %a = load.f32 %pa, align 4
    %b = load.f32 %pb, align 4
    %r = fadd.f32 %a, %b
    ret %r
.endproc

.proc export @f_zero_arr_non_hfa (%s: byval(@ZeroArrHFA)) : f32, cc "c", nounwind
entry:
    %pa = field_ptr @ZeroArrHFA, %s, 1
    %pb = field_ptr @ZeroArrHFA, %s, 2
    %a = load.f32 %pa, align 4
    %b = load.f32 %pb, align 4
    %r = fadd.f32 %a, %b
    ret %r
.endproc
