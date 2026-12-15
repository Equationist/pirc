.target "aarch64-apple-darwin"

.type @H2, struct
    .field f16
    .field f16
.endtype

.proc extern @c_take_f16_int (%h: f16, %x: i32) : i32, cc "c", nounwind

.proc extern @c_ret_f16 (%x: i32) : f16, cc "c", nounwind

.proc extern @c_mix_f16_ints (%a: f16, %x: i32, %b: f16, %y: i32) : f16, cc "c", nounwind

.proc extern @c_sum_h2 (%h: byval(@H2)) : f16, cc "c", nounwind

.proc export @pir_take_f16_int (%h: f16, %x: i32) : i32, cc "c", nounwind
entry:
    %f = fpext.f32 %h
    %s = fmul.f32 %f, 4.0
    %i = fptosi.i32 %s
    %r = add.i32 %i, %x
    ret %r
.endproc

.proc export @pir_ret_f16 (%x: i32) : f16, cc "c", nounwind
entry:
    %f = sitofp.f32 %x
    %p = fmul.f32 %f, 0.5
    %h = fptrunc.f16 %p
    ret %h
.endproc

.proc export @pir_mix_f16_ints (%a: f16, %x: i32, %b: f16, %y: i32) : f16, cc "c", nounwind
entry:
    %fa = fpext.f32 %a
    %fb = fpext.f32 %b
    %ab = fadd.f32 %fa, %fb
    %d = sub.i32 %x, %y
    %fd = sitofp.f32 %d
    %s = fadd.f32 %ab, %fd
    %h = fptrunc.f16 %s
    ret %h
.endproc

.proc export @pir_sum_h2 (%p: byval(@H2)) : f16, cc "c", nounwind
entry:
    %p0 = field_ptr @H2, %p, 0
    %p1 = field_ptr @H2, %p, 1
    %a = load.f16 %p0, align 2
    %b = load.f16 %p1, align 2
    %fa = fpext.f32 %a
    %fb = fpext.f32 %b
    %s = fadd.f32 %fa, %fb
    %h = fptrunc.f16 %s
    ret %h
.endproc

.proc export @pir_sum_h2_spill (%d0: f64, %d1: f64, %d2: f64, %d3: f64, %d4: f64, %d5: f64, %d6: f64, %p: byval(@H2)) : f16, cc "c", nounwind
entry:
    %p0 = field_ptr @H2, %p, 0
    %p1 = field_ptr @H2, %p, 1
    %a = load.f16 %p0, align 2
    %b = load.f16 %p1, align 2
    %fa = fpext.f32 %a
    %fb = fpext.f32 %b
    %s = fadd.f32 %fa, %fb
    %h = fptrunc.f16 %s
    ret %h
.endproc

.proc export @pir_make_h2 (%out: retbuf(@H2), %a: f16, %b: f16) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @H2, %out, 0
    %p1 = field_ptr @H2, %out, 1
    store.f16 %a, %p0, align 2
    store.f16 %b, %p1, align 2
    ret
.endproc

.proc export @pir_drive_c_f16 () : i32, cc "c", nounwind
entry:
    %h0 = const.f16 f16:0x3e00
    %r1 = call @c_take_f16_int(%h0, 42)
    %ok1 = cmp_eq.i32 %r1, 48
    br %ok1, s2, f1
s2:
    %r2 = call @c_ret_f16(9)
    %f2 = fpext.f32 %r2
    %ok2 = fcmp_oeq.f32 %f2, 4.5
    br %ok2, s3, f2
s3:
    %ha = const.f16 f16:0x4100
    %hb = const.f16 f16:0x3e00
    %r3 = call @c_mix_f16_ints(%ha, 10, %hb, 3)
    %f3 = fpext.f32 %r3
    %ok3 = fcmp_oeq.f32 %f3, 11.0
    br %ok3, s4, f3
s4:
    %buf = alloca.ptr 4, align 2
    %bp0 = field_ptr @H2, %buf, 0
    %bp1 = field_ptr @H2, %buf, 1
    store.f16 %ha, %bp0, align 2
    store.f16 %hb, %bp1, align 2
    %r4 = call @c_sum_h2(%buf)
    %f4 = fpext.f32 %r4
    %ok4 = fcmp_oeq.f32 %f4, 4.0
    br %ok4, ok, f4
ok:
    ret 0
f1:
    ret 1
f2:
    ret 2
f3:
    ret 3
f4:
    ret 4
.endproc
