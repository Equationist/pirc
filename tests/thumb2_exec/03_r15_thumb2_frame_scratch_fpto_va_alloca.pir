target "thumbv7em-none-eabihf"

// Round 15 Thumb-2 regression test:
// 1. High register pressure + large (>300B) frame + spilled pcopy cycle + 9-reg push alignment
// 2. mul_wide_u/s.i32 and mul.i32 [trap] under heavy spill pressure
// 3. Dense switch table with spilled index + empty infinite-loop block (blk_redir cycle break)
// 4. fptosi/fptoui default saturation & [trap] exact negative fractional bounds (-0.5, -128.5, -32768.5, -2147483648.5)
// 5. Variadic function with 5 fixed i32 args (odd 4B fixed stack)
// 6. HFA spill disabling subsequent VFP backfilling
// 7. Variadic function returning retbuf(@Hfa4f) via Base AAPCS hidden sret
// 8. Variadic byval(@Hfa3d) (>16B) and over-aligned {i32,i32}, align 8
// 9. Over-aligned alloca.ptr (align 16 and align 32) without neighbor corruption
// 10. Runtime malloc/calloc overflow, printf trailing '%', print_double large value

type @Hfa4f = { f32, f32, f32, f32 }
type @Hfa3d = { f64, f64, f64 }
type @Al8   = { i32, i32 }, align 8

@fmt_pct = data align 1 { "%", 0 }
@fmt_dbl = data align 1 { "%.0f\n", 0 }

extern func @malloc(%sz: i32) -> ptr cc "c"
extern func @calloc(%n: i32, %sz: i32) -> ptr cc "c"
extern func @printf(%fmt: ptr, ...) -> i32 cc "c"

// 1 & 2: High GP pressure + >300B frame + spilled pcopy cycle + mul_wide + mul [trap] + 9-reg push align
func @heavy_frame_and_pcopy(%n: i32, %a: i32, %b: i32, %c: i32) -> i32 cc "c" [nounwind] {
.entry:
    %pad = alloca.ptr 320, align 4
    store.i32 %a, %pad, align 4
    %v0 = add.i32 %a, 1 [wrap]
    %v1 = add.i32 %b, 2 [wrap]
    %v2 = add.i32 %c, 3 [wrap]
    %v3 = add.i32 %v0, %v1 [wrap]
    %v4 = add.i32 %v1, %v2 [wrap]
    %v5 = add.i32 %v2, %v3 [wrap]
    %v6 = add.i32 %v3, %v4 [wrap]
    %v7 = add.i32 %v4, %v5 [wrap]
    %v8 = add.i32 %v5, %v6 [wrap]
    %v9 = add.i32 %v6, %v7 [wrap]
    %v10 = add.i32 %v7, %v8 [wrap]
    %v11 = add.i32 %v8, %v9 [wrap]
    %v12 = add.i32 %v9, %v10 [wrap]
    %v13 = add.i32 %v10, %v11 [wrap]
    jmp .loop(%n, %v0, %v1, %v2, %v3, %v4, %v5, %v6, %v7, %v8, %v9, %v10, %v11, %v12, %v13)

.loop(%i: i32, %p0: i32, %p1: i32, %p2: i32, %p3: i32, %p4: i32, %p5: i32, %p6: i32, %p7: i32, %p8: i32, %p9: i32, %p10: i32, %p11: i32, %p12: i32, %p13: i32):
    %done = cmp_le_s.i32 %i, 0
    br %done, .exit(%p0, %p1, %p2, %p3, %p4, %p5, %p6, %p7, %p8, %p9, %p10, %p11, %p12, %p13), .step

.step:
    %ni = sub.i32 %i, 1 [wrap]
    jmp .loop(%ni, %p1, %p2, %p3, %p4, %p5, %p6, %p7, %p8, %p9, %p10, %p11, %p12, %p13, %p0)

.exit(%e0: i32, %e1: i32, %e2: i32, %e3: i32, %e4: i32, %e5: i32, %e6: i32, %e7: i32, %e8: i32, %e9: i32, %e10: i32, %e11: i32, %e12: i32, %e13: i32):
    %lo, %hi = mul_wide_u.i32 %e12, %e13
    %mt = mul.i32 %e0, %e1 [trap_s]
    %r0 = add.i32 %e0, %e1 [wrap]
    %r1 = add.i32 %r0, %e2 [wrap]
    %r2 = add.i32 %r1, %e3 [wrap]
    %r3 = add.i32 %r2, %e4 [wrap]
    %r4 = add.i32 %r3, %e5 [wrap]
    %r5 = add.i32 %r4, %e6 [wrap]
    %r6 = add.i32 %r5, %e7 [wrap]
    %r7 = add.i32 %r6, %e8 [wrap]
    %r8 = add.i32 %r7, %e9 [wrap]
    %r9 = add.i32 %r8, %e10 [wrap]
    %r10 = add.i32 %r9, %e11 [wrap]
    %r11 = add.i32 %r10, %lo [wrap]
    %r12 = add.i32 %r11, %hi [wrap]
    %r13 = add.i32 %r12, %mt [wrap]
    %ld0 = load.i32 %pad, align 4
    %res = add.i32 %r13, %ld0 [wrap]
    ret %res
}

// 3: Switch table with spilled index + empty infinite-loop block (blk_redir cycle break)
func @spilled_switch(%idx: i32, %k0: i32, %k1: i32, %k2: i32, %k3: i32) -> i32 cc "c" [nounwind] {
.entry:
    %a0 = add.i32 %k0, 1 [wrap]
    %a1 = add.i32 %k1, 2 [wrap]
    %a2 = add.i32 %k2, 3 [wrap]
    %a3 = add.i32 %k3, 4 [wrap]
    %a4 = add.i32 %a0, %a1 [wrap]
    %a5 = add.i32 %a1, %a2 [wrap]
    %a6 = add.i32 %a2, %a3 [wrap]
    %a7 = add.i32 %a3, %a4 [wrap]
    %a8 = add.i32 %a4, %a5 [wrap]
    %a9 = add.i32 %a5, %a6 [wrap]
    %a10 = add.i32 %a6, %a7 [wrap]
    %a11 = add.i32 %a7, %a8 [wrap]
    %never = cmp_eq.i32 %idx, 9999
    br %never, .inf1, .do_sw

.inf1:
    jmp .inf2

.inf2:
    jmp .inf1

.do_sw:
    switch.i32 %idx, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3
    ]

.c0:
    %s0 = add.i32 %a0, %a1 [wrap]
    jmp .join(%s0)
.c1:
    %s1 = add.i32 %a2, %a3 [wrap]
    jmp .join(%s1)
.c2:
    %s2 = add.i32 %a4, %a5 [wrap]
    jmp .join(%s2)
.c3:
    %s3 = add.i32 %a6, %a7 [wrap]
    jmp .join(%s3)
.def:
    %sd = add.i32 %a8, %a9 [wrap]
    jmp .join(%sd)

.join(%v: i32):
    %t1 = add.i32 %v, %a10 [wrap]
    %t2 = add.i32 %t1, %a11 [wrap]
    ret %t2
}

// 4: fptosi/fptoui default saturation & [trap] negative fractional bounds
func @check_fptoi() -> i32 cc "c" [nounwind] {
.entry:
    %nan_i = const.i64 0x7FF8000000000000
    %nan = bitcast.f64 %nan_i
    %s_nan = fptosi.i32 %nan
    %c0 = cmp_ne.i32 %s_nan, 0
    br %c0, .fail1, .k1

.k1:
    %u_nan = fptoui.i32 %nan
    %c1 = cmp_ne.i32 %u_nan, 0
    br %c1, .fail2, .k2

.k2:
    %big = const.f64 1.0e20
    %s_sat = fptosi.i32 %big
    %c2 = cmp_ne.i32 %s_sat, 2147483647
    br %c2, .fail3, .k3

.k3:
    %m05 = const.f64 -0.5
    %u0 = fptoui.i32 %m05 [trap]
    %c3 = cmp_ne.i32 %u0, 0
    br %c3, .fail4, .k4

.k4:
    %m1285 = const.f64 -128.5
    %s8 = fptosi.i8 %m1285 [trap]
    %s8w = sext.i32 %s8
    %c4 = cmp_ne.i32 %s8w, -128
    br %c4, .fail5, .k5

.k5:
    %m327685 = const.f64 -32768.5
    %s16 = fptosi.i16 %m327685 [trap]
    %s16w = sext.i32 %s16
    %c5 = cmp_ne.i32 %s16w, -32768
    br %c5, .fail6, .k6

.k6:
    %m2g5 = const.f64 -2147483648.5
    %s32 = fptosi.i32 %m2g5 [trap]
    %c6 = cmp_ne.i32 %s32, -2147483648
    br %c6, .fail7, .ok

.ok:
    ret 0
.fail1:
    ret 11
.fail2:
    ret 12
.fail3:
    ret 13
.fail4:
    ret 14
.fail5:
    ret 15
.fail6:
    ret 16
.fail7:
    ret 17
}

// 5: Variadic function with 5 fixed i32 args (4B fixed stack)
func @va_odd_fixed(%a0: i32, %a1: i32, %a2: i32, %a3: i32, %a4: i32, ...) -> i32 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i32 %ap
    %v1 = va_arg.i32 %ap
    va_end %ap
    %s0 = add.i32 %a0, %a1 [wrap]
    %s1 = add.i32 %s0, %a2 [wrap]
    %s2 = add.i32 %s1, %a3 [wrap]
    %s3 = add.i32 %s2, %a4 [wrap]
    %s4 = add.i32 %s3, %v0 [wrap]
    %s5 = add.i32 %s4, %v1 [wrap]
    ret %s5
}

// 6: HFA spill must disable VFP backfilling for trailing scalar f32
func @hfa_spill_no_backfill(%d0: f64, %d1: f64, %d2: f64, %d3: f64, %d4: f64, %d5: f64, %d6: f64, %h: byval(@Hfa4f), %tail: f32) -> f32 cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @Hfa4f, %h, 0
    %p3 = field_ptr @Hfa4f, %h, 3
    %h0 = load.f32 %p0, align 4
    %h3 = load.f32 %p3, align 4
    %s0 = fadd.f32 %h0, %h3
    %s1 = fadd.f32 %s0, %tail
    %t6 = fptrunc.f32 %d6
    %res = fadd.f32 %s1, %t6
    ret %res
}

// 7: Variadic function returning retbuf(@Hfa4f) via Base AAPCS hidden sret
func @va_ret_hfa(%rb: retbuf(@Hfa4f), %tag: i32, ...) -> void cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %d0 = va_arg.f64 %ap
    %d1 = va_arg.f64 %ap
    va_end %ap
    %f0 = fptrunc.f32 %d0
    %f1 = fptrunc.f32 %d1
    %ft = sitofp.f32 %tag
    %f3 = fadd.f32 %f0, %f1
    %p0 = field_ptr @Hfa4f, %rb, 0
    %p1 = field_ptr @Hfa4f, %rb, 1
    %p2 = field_ptr @Hfa4f, %rb, 2
    %p3 = field_ptr @Hfa4f, %rb, 3
    store.f32 %f0, %p0, align 4
    store.f32 %f1, %p1, align 4
    store.f32 %ft, %p2, align 4
    store.f32 %f3, %p3, align 4
    ret
}

// 8: Variadic byval(@Hfa3d) (>16B) and over-aligned @Al8 (nat_align=4)
func @va_structs(%tag: i32, ...) -> i32 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %b3 = alloca @Hfa3d
    va_arg_buf @Hfa3d, %b3, %ap
    %al = alloca @Al8
    va_arg_buf @Al8, %al, %ap
    %tail = va_arg.i32 %ap
    va_end %ap

    %px = field_ptr @Hfa3d, %b3, 0
    %pz = field_ptr @Hfa3d, %b3, 2
    %dx = load.f64 %px, align 8
    %dz = load.f64 %pz, align 8
    %sumd = fadd.f64 %dx, %dz
    %isum = fptosi.i32 %sumd

    %q0 = field_ptr @Al8, %al, 0
    %q1 = field_ptr @Al8, %al, 1
    %a0 = load.i32 %q0, align 4
    %a1 = load.i32 %q1, align 4
    %r0 = add.i32 %tag, %isum [wrap]
    %r1 = add.i32 %r0, %a0 [wrap]
    %r2 = add.i32 %r1, %a1 [wrap]
    %r3 = add.i32 %r2, %tail [wrap]
    ret %r3
}

// 9: Over-aligned allocas (align 16 and align 32) on 8-byte SP Thumb-2
func @check_overaligned_alloca() -> i32 cc "c" [nounwind] {
.entry:
    %can1 = alloca.ptr 4, align 4
    store.i32 0x5A5A5A5A, %can1, align 4
    %p16 = alloca.ptr 16, align 16
    %p32 = alloca.ptr 32, align 32
    %can2 = alloca.ptr 4, align 4
    store.i32 0xA5A5A5A5, %can2, align 4

    %i16 = ptrtoint.i32 %p16
    %m16 = and.i32 %i16, 15
    %b16 = cmp_ne.i32 %m16, 0
    br %b16, .fail1, .k1

.k1:
    %i32v = ptrtoint.i32 %p32
    %m32 = and.i32 %i32v, 31
    %b32 = cmp_ne.i32 %m32, 0
    br %b32, .fail2, .k2

.k2:
    %p32_end = ptr_add.i32 %p32, 28
    store.i32 0x12345678, %p32_end, align 4
    %c1 = load.i32 %can1, align 4
    %c2 = load.i32 %can2, align 4
    %bad1 = cmp_ne.i32 %c1, 0x5A5A5A5A
    br %bad1, .fail3, .k3

.k3:
    %bad2 = cmp_ne.i32 %c2, 0xA5A5A5A5
    br %bad2, .fail4, .ok

.ok:
    ret 0
.fail1:
    ret 21
.fail2:
    ret 22
.fail3:
    ret 23
.fail4:
    ret 24
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    %h = call @heavy_frame_and_pcopy(5, 1, 2, 3)
    %hc = cmp_eq.i32 %h, 0
    br %hc, .f1, .t2

.t2:
    %sw = call @spilled_switch(2, 10, 20, 30, 40)
    %swc = cmp_ne.i32 %sw, 396
    br %swc, .f2, .t3

.t3:
    %fr = call @check_fptoi()
    %fc = cmp_ne.i32 %fr, 0
    br %fc, .f3, .t4

.t4:
    %v100 = const.i32 100
    %v200 = const.i32 200
    %vr = call @va_odd_fixed(1, 2, 3, 4, 5, %v100, %v200)
    %vc = cmp_ne.i32 %vr, 315
    br %vc, .f4, .t5

.t5:
    %h4 = alloca @Hfa4f
    %hp0 = field_ptr @Hfa4f, %h4, 0
    %hp1 = field_ptr @Hfa4f, %h4, 1
    %hp2 = field_ptr @Hfa4f, %h4, 2
    %hp3 = field_ptr @Hfa4f, %h4, 3
    store.f32 1.0, %hp0, align 4
    store.f32 2.0, %hp1, align 4
    store.f32 3.0, %hp2, align 4
    store.f32 4.0, %hp3, align 4
    %hf = call @hfa_spill_no_backfill(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, %h4, 10.0)
    %hfi = fptosi.i32 %hf
    %hfc = cmp_ne.i32 %hfi, 22
    br %hfc, .f5, .t6

.t6:
    %rb = alloca @Hfa4f
    %vd2 = const.f64 2.0
    %vd3 = const.f64 3.0
    call @va_ret_hfa(%rb, 5, %vd2, %vd3)
    %rp2 = field_ptr @Hfa4f, %rb, 2
    %rp3 = field_ptr @Hfa4f, %rb, 3
    %rv2 = load.f32 %rp2, align 4
    %rv3 = load.f32 %rp3, align 4
    %rsum = fadd.f32 %rv2, %rv3
    %rsi = fptosi.i32 %rsum
    %rc = cmp_ne.i32 %rsi, 10
    br %rc, .f6, .t7

.t7:
    %h3 = alloca @Hfa3d
    %h3x = field_ptr @Hfa3d, %h3, 0
    %h3y = field_ptr @Hfa3d, %h3, 1
    %h3z = field_ptr @Hfa3d, %h3, 2
    store.f64 10.0, %h3x, align 8
    store.f64 20.0, %h3y, align 8
    store.f64 30.0, %h3z, align 8
    %al = alloca @Al8
    %al0 = field_ptr @Al8, %al, 0
    %al1 = field_ptr @Al8, %al, 1
    store.i32 7, %al0, align 4
    store.i32 8, %al1, align 4
    %vt9 = const.i32 9
    %vs = call @va_structs(1, %h3: byval(@Hfa3d), %al: byval(@Al8), %vt9)
    %vsc = cmp_ne.i32 %vs, 65
    br %vsc, .f7, .t8

.t8:
    %oa = call @check_overaligned_alloca()
    %oac = cmp_ne.i32 %oa, 0
    br %oac, .f8, .t9

.t9:
    %pm = call @malloc(0xFFFFFFF0)
    %pmi = ptrtoint.i32 %pm
    %pmc = cmp_ne.i32 %pmi, 0
    br %pmc, .f9, .t10

.t10:
    %pc = call @calloc(0x10000, 0x10000)
    %pci = ptrtoint.i32 %pc
    %pcc = cmp_ne.i32 %pci, 0
    br %pcc, .f10, .t11

.t11:
    %fp = addr @fmt_pct
    %pr1 = call @printf(%fp)
    %fd = addr @fmt_dbl
    %d12 = const.f64 1.0e12
    %pr2 = call @printf(%fd, %d12)
    ret 0

.f1:
    ret 1
.f2:
    ret 2
.f3:
    ret 3
.f4:
    ret 4
.f5:
    ret 5
.f6:
    ret 6
.f7:
    ret 7
.f8:
    ret 8
.f9:
    ret 9
.f10:
    ret 10
}
