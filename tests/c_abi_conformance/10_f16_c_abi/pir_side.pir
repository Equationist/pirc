target "aarch64-apple-darwin"

extern func @c_take_f16_int(%h: f16, %x: i32) -> i32 cc "c" nounwind
extern func @c_ret_f16(%x: i32) -> f16 cc "c" nounwind
extern func @c_mix_f16_ints(%a: f16, %x: i32, %b: f16, %y: i32) -> f16 cc "c" nounwind

export func @pir_take_f16_int(%h: f16, %x: i32) -> i32 cc "c" nounwind {
.entry:
    %f = fpext.f32 %h
    %s = fmul.f32 %f, 4.0
    %i = fptosi.i32 %s
    %r = add.i32 %i, %x
    ret %r
}

export func @pir_ret_f16(%x: i32) -> f16 cc "c" nounwind {
.entry:
    %f = sitofp.f32 %x
    %p = fmul.f32 %f, 0.5
    %h = fptrunc.f16 %p
    ret %h
}

export func @pir_mix_f16_ints(%a: f16, %x: i32, %b: f16, %y: i32) -> f16 cc "c" nounwind {
.entry:
    %fa = fpext.f32 %a
    %fb = fpext.f32 %b
    %ab = fadd.f32 %fa, %fb
    %d  = sub.i32 %x, %y
    %fd = sitofp.f32 %d
    %s  = fadd.f32 %ab, %fd
    %h  = fptrunc.f16 %s
    ret %h
}

export func @pir_drive_c_f16() -> i32 cc "c" nounwind {
.entry:
    %h0 = const.f16 1.5
    %r1 = call @c_take_f16_int(%h0, 42)
    %ok1 = cmp_eq.i32 %r1, 48
    br %ok1, .s2, .f1
.s2:
    %r2 = call @c_ret_f16(9)
    %f2 = fpext.f32 %r2
    %ok2 = fcmp_oeq.f32 %f2, 4.5
    br %ok2, .s3, .f2
.s3:
    %ha = const.f16 2.5
    %hb = const.f16 1.5
    %r3 = call @c_mix_f16_ints(%ha, 10, %hb, 3)
    %f3 = fpext.f32 %r3
    %ok3 = fcmp_oeq.f32 %f3, 11.0
    br %ok3, .ok, .f3
.ok:
    ret 0
.f1:
    ret 1
.f2:
    ret 2
.f3:
    ret 3
}
