// MODE: HIR
// EXPECT_SIG: @f_empty_hfa (f32, f32) -> f32
// EXPECT_SIG: @f_wrap_zero_hfa (f32, f32) -> f32
// EXPECT_SIG: @f_zero_arr_non_hfa (i64) -> f32
// EXPECT_LIR_FORBIDS: byval
target "aarch64-unknown-linux-gnu"

type @Empty       = { }
type @EmptyHFA    = { @Empty, f32, f32 }
type @WrapZero    = { [0 x i8] }
type @WrapZeroHFA = { @WrapZero, f32, f32 }
type @ZeroArrHFA  = { [0 x f32], f32, f32 }

export func @f_empty_hfa(%s: byval(@EmptyHFA)) -> f32 cc "c" nounwind {
.entry:
    %pa = field_ptr @EmptyHFA, %s, 1
    %pb = field_ptr @EmptyHFA, %s, 2
    %a  = load.f32 %pa, align 4
    %b  = load.f32 %pb, align 4
    %r  = fadd.f32 %a, %b
    ret %r
}

export func @f_wrap_zero_hfa(%s: byval(@WrapZeroHFA)) -> f32 cc "c" nounwind {
.entry:
    %pa = field_ptr @WrapZeroHFA, %s, 1
    %pb = field_ptr @WrapZeroHFA, %s, 2
    %a  = load.f32 %pa, align 4
    %b  = load.f32 %pb, align 4
    %r  = fadd.f32 %a, %b
    ret %r
}

export func @f_zero_arr_non_hfa(%s: byval(@ZeroArrHFA)) -> f32 cc "c" nounwind {
.entry:
    %pa = field_ptr @ZeroArrHFA, %s, 1
    %pb = field_ptr @ZeroArrHFA, %s, 2
    %a  = load.f32 %pa, align 4
    %b  = load.f32 %pb, align 4
    %r  = fadd.f32 %a, %b
    ret %r
}
