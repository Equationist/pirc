target "i386-unknown-elf"

type @PadD  = { i8, f64 }
type @PadI64 = { i8, i64 }
type @MixDI = { f64, i32 }
type @Big24 = { i64, i64, i64 }

func @test_arith_and_bitops(%a: i32, %b: i32) -> i32 [nounwind] {
.entry:
    %s1, %ov1 = add_ovf_s.i32 %a, %b
    %s2, %ov2 = sub_ovf_u.i32 %a, %b
    %s3, %ov3 = mul_ovf_s.i32 %a, %b
    %ac, %co  = add_carry.i32 %a, %b, 1
    %sb, %bw  = sub_borrow.i32 %a, %b, 1
    %mw_lo, %mw_hi = mul_wide_u.i32 %a, %b
    %ms_lo, %ms_hi = mul_wide_s.i32 %a, -17
    %dv = div_s.i32 %s1, 3 [wrap]
    %rm = rem_u.i32 %ac, 7
    %lz = clz.i32 0x00100000
    %tz = ctz.i32 0x00100000
    %pc = popcnt.i32 0xF0F055AA
    %bs = bswap.i32 0x12345678
    %o1 = zext.i32 %ov1
    %o2 = zext.i32 %ov2
    %o3 = zext.i32 %ov3
    %c1 = zext.i32 %co
    %c2 = zext.i32 %bw
    %t0 = xor.i32 %s1, %s2
    %t1 = xor.i32 %t0, %s3
    %t2 = add.i32 %t1, %ac [wrap]
    %t3 = add.i32 %t2, %sb [wrap]
    %t4 = xor.i32 %t3, %mw_lo
    %t5 = xor.i32 %t4, %mw_hi
    %t6 = xor.i32 %t5, %ms_lo
    %t7 = xor.i32 %t6, %ms_hi
    %t8 = add.i32 %t7, %dv [wrap]
    %t9 = add.i32 %t8, %rm [wrap]
    %t10 = add.i32 %t9, %lz [wrap]
    %t11 = add.i32 %t10, %tz [wrap]
    %t12 = add.i32 %t11, %pc [wrap]
    %t13 = xor.i32 %t12, %bs
    %t14 = add.i32 %t13, %o1 [wrap]
    %t15 = add.i32 %t14, %o2 [wrap]
    %t16 = add.i32 %t15, %o3 [wrap]
    %t17 = add.i32 %t16, %c1 [wrap]
    %t18 = add.i32 %t17, %c2 [wrap]
    ret %t18
}

func @test_i64_and_fp(%a: i64, %b: i64, %fa: f32, %db: f64) -> i64 cc "c" [nounwind] {
.entry:
    %sum = add.i64 %a, %b [wrap]
    %mul = mul.i64 %sum, 7 [wrap]
    %quo = div_s.i64 %mul, 13 [wrap]
    %rem = rem_u.i64 %a, 97

    %da   = fpext.f64 %fa
    %fsum = fadd.f64 %da, %db
    %fneg = fneg.f64 %fsum
    %fdiv = fdiv.f64 %fneg, 2.5
    %f32v = fptrunc.f32 %fdiv
    %fbck = fpext.f64 %f32v
    %fi   = fptosi.i32 %fbck [sat]
    %u32v = fptoui.i32 3000000000.0 [sat]
    %uf   = uitofp.f64 %u32v
    %ufb  = fptoui.i32 %uf [sat]

    %nan  = fdiv.f64 0.0, 0.0
    %ns   = fptosi.i32 %nan [sat]
    %nu   = fptoui.i32 %nan [sat]
    %sat8 = fptosi.i8 500.0 [sat]
    %satu = fptoui.i16 -5.0 [sat]

    %e0 = sext.i64 %fi
    %e1 = zext.i64 %ufb
    %e2 = sext.i64 %ns
    %e3 = zext.i64 %nu
    %e4 = sext.i64 %sat8
    %e5 = zext.i64 %satu
    %r0 = add.i64 %quo, %rem [wrap]
    %r1 = add.i64 %r0, %e0 [wrap]
    %r2 = add.i64 %r1, %e1 [wrap]
    %r3 = add.i64 %r2, %e2 [wrap]
    %r4 = add.i64 %r3, %e3 [wrap]
    %r5 = add.i64 %r4, %e4 [wrap]
    %r6 = add.i64 %r5, %e5 [wrap]
    ret %r6
}

func @struct_mix_di(%out: retbuf(@MixDI), %in: byval(@MixDI)) -> void cc "c" [nounwind] {
.entry:
    %fd  = field_ptr @MixDI, %in, 0
    %fi  = field_ptr @MixDI, %in, 1
    %dv  = load.f64 %fd, align 4
    %iv  = load.i32 %fi, align 4
    %dv2 = fmul.f64 %dv, 2.5
    %iv2 = add.i32 %iv, 17 [wrap]
    %od  = field_ptr @MixDI, %out, 0
    %oi  = field_ptr @MixDI, %out, 1
    store.f64 %dv2, %od, align 4
    store.i32 %iv2, %oi, align 4
    ret
}

func @dense_switch(%k: i32) -> i32 [nounwind] {
.entry:
    switch.i32 %k, default .def [
        0 -> .c0, 1 -> .c1, 2 -> .c2, 3 -> .c3, 4 -> .c4,
        5 -> .c5, 6 -> .c6, 7 -> .c7
    ]
.c0: ret 11
.c1: ret 23
.c2: ret 37
.c3: ret 41
.c4: ret 53
.c5: ret 67
.c6: ret 71
.c7: ret 83
.def: ret -1
}

func @va_sum(%n: i32, ...) -> i64 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a0 = va_arg.i32 %ap
    %a1 = va_arg.f64 %ap
    %a2 = va_arg.i64 %ap
    %a3 = va_arg.f32 %ap
    va_end %ap
    %i0 = sext.i64 %a0
    %i1 = fptosi.i64 %a1 [sat]
    %i3 = fptosi.i64 %a3 [sat]
    %ne = sext.i64 %n
    %s0 = add.i64 %i0, %i1 [wrap]
    %s1 = add.i64 %s0, %a2 [wrap]
    %s2 = add.i64 %s1, %i3 [wrap]
    %s3 = add.i64 %s2, %ne [wrap]
    ret %s3
}

func @test_dyn_alloca(%n: i32) -> i32 [nounwind] {
.entry:
    %bytes = mul.i32 %n, 4 [wrap]
    %buf = alloca_dyn %bytes, align 16
    jmp .loop(0, 0)
.loop(%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit(%acc), .body
.body:
    %off = mul.i32 %i, 4 [wrap]
    %p = ptr_add.i32 %buf, %off
    %v = mul.i32 %i, 9 [wrap]
    store.i32 %v, %p, align 4
    %lv = load.i32 %p, align 4
    %nacc = add.i32 %acc, %lv [wrap]
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %nacc)
.exit(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    // Verify SysV i386 4-byte alignment of f64 & i64 inside structs
    %pd  = alloca @PadD
    %pd1 = field_ptr @PadD, %pd, 1
    %pd_a = ptrtoint.i32 %pd
    %pd_b = ptrtoint.i32 %pd1
    %o_pd = sub.i32 %pd_b, %pd_a [wrap]
    %pi  = alloca @PadI64
    %pi1 = field_ptr @PadI64, %pi, 1
    %pi_a = ptrtoint.i32 %pi
    %pi_b = ptrtoint.i32 %pi1
    %o_pi = sub.i32 %pi_b, %pi_a [wrap]
    %ok_d = cmp_eq.i32 %o_pd, 4
    %ok_i = cmp_eq.i32 %o_pi, 4
    %ok_al = and.i8 %ok_d, %ok_i
    br %ok_al, .cont, .bad_al

.bad_al:
    ret 99

.cont:
    %r1 = call @test_arith_and_bitops(-123456, 78901)
    %r2 = call @test_i64_and_fp(1000000000003, -555555555, 9.5, 16.25)

    %md_in  = alloca @MixDI
    %md_out = alloca @MixDI
    %md0 = field_ptr @MixDI, %md_in, 0
    %md1 = field_ptr @MixDI, %md_in, 1
    store.f64 4.0, %md0, align 4
    store.i32 25, %md1, align 4
    call @struct_mix_di(%md_out, %md_in)
    %mo0 = field_ptr @MixDI, %md_out, 0
    %mo1 = field_ptr @MixDI, %md_out, 1
    %mv0 = load.f64 %mo0, align 4
    %mv1 = load.i32 %mo1, align 4
    %mv0i = fptosi.i32 %mv0 [sat]
    %r3 = add.i32 %mv0i, %mv1 [wrap]

    %sw0 = call @dense_switch(2)
    %sw1 = call @dense_switch(7)
    %sw2 = call @dense_switch(42)
    %swt = add.i32 %sw0, %sw1 [wrap]
    %r4  = add.i32 %swt, %sw2 [wrap]

    %r5 = call @va_sum(5, 10: i32, 20.0: f64, 3000000000: i64, 40.0: f32)
    %r6 = call @test_dyn_alloca(10)

    %r2t = trunc.i32 %r2
    %r5t = trunc.i32 %r5
    %s0  = xor.i32 %r1, %r2t
    %s1  = add.i32 %s0, %r3 [wrap]
    %s2  = add.i32 %s1, %r4 [wrap]
    %s3  = add.i32 %s2, %r5t [wrap]
    %s4  = add.i32 %s3, %r6 [wrap]
    %rc  = and.i32 %s4, 127
    ret %rc
}
