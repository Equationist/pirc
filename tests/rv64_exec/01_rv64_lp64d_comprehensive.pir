.target "riscv64-unknown-elf"

.type @PairF64, struct
    .field f64
    .field f64
.endtype
.type @MixDI, struct
    .field f64
    .field i32
.endtype
.type @MixFI, struct
    .field f32
    .field i32
.endtype
.type @Big24, struct
    .field i64
    .field i64
    .field i64
.endtype

.proc @test_i64_and_w (%a: i32, %b: i32, %x: i64, %y: i64) : i64, nounwind
entry:
    %w_add = add.i32 %a, %b
    %w_sub = sub.i32 %a, %b
    %w_mul = mul.i32 %w_add, %w_sub
    %w_div = div_s.i32 %w_mul, 3 [wrap]
    %w_rem = rem_s.i32 %w_mul, 5 [wrap]
    %w_shl = shl.i32 %a, 3
    %w_sar = sar.i32 %w_shl, 1
    %w_shr = shr.i32 %b, 2
    %w_s1 = add.i32 %w_div, %w_rem
    %w_s2 = add.i32 %w_sar, %w_shr
    %w_tot = add.i32 %w_s1, %w_s2
    %w_ext = sext.i64 %w_tot
    %mw_u_lo, %mw_u_hi = mul_wide_u.i64 %x, %y
    %mw_s_lo, %mw_s_hi = mul_wide_s.i64 %x, -7
    %d64 = div_s.i64 %x, 13 [wrap]
    %r64 = rem_u.i64 %y, 97
    %sh64 = shl.i64 %r64, 5
    %t0 = add.i64 %w_ext, %mw_u_lo
    %t1 = add.i64 %t0, %mw_u_hi
    %t2 = add.i64 %t1, %mw_s_lo
    %t3 = add.i64 %t2, %mw_s_hi
    %t4 = add.i64 %t3, %d64
    %t5 = add.i64 %t4, %sh64
    ret %t5
.endproc

.proc @test_i128_ops (%tag: i32, %a: i128, %b: i128) : i128, cc "c", nounwind
entry:
    %sum = add.i128 %a, %b
    %dif = sub.i128 %a, %b
    %prd = mul.i128 %sum, 3
    %quo = div_s.i128 %prd, %b [wrap]
    %rem = rem_u.i128 %dif, 1000003
    %sh = shl.i128 %rem, 2
    %t = sext.i128 %tag
    %r0 = add.i128 %quo, %sh
    %r1 = add.i128 %r0, %t
    ret %r1
.endproc

.proc @test_fp_and_cvts (%fa: f32, %db: f64, %iv: i64) : i64, nounwind
entry:
    %da = fpext.f64 %fa
    %sum = fadd.f64 %da, %db
    %sq0 = fdiv.f64 %sum, 2.5
    %sq = fneg.f64 %sq0
    %f32v = fptrunc.f32 %sq
    %back = fpext.f64 %f32v
    %ivf = sitofp.f64 %iv
    %uiv = uitofp.f32 %iv
    %uivd = fpext.f64 %uiv
    %p0 = fadd.f64 %back, %ivf
    %p1 = fsub.f64 %p0, %uivd
    %r0 = fptosi.i64 %p1
    %nan = fdiv.f64 0.0, 0.0
    %rn = fptosi.i32 %nan
    %rnu = fptoui.i64 %nan
    %big = fptosi.i8 500.0
    %neg = fptoui.i16 -42.0
    %c0 = sext.i64 %rn
    %c1 = sext.i64 %big
    %c2 = zext.i64 %neg
    %a0 = add.i64 %r0, %c0
    %a1 = add.i64 %a0, %rnu
    %a2 = add.i64 %a1, %c1
    %a3 = add.i64 %a2, %c2
    ret %a3
.endproc

.proc @struct_pair_f64 (%out: retbuf(@PairF64), %in: byval(@PairF64)) : void, cc "c", nounwind
entry:
    %a = field_ptr @PairF64, %in, 0
    %b = field_ptr @PairF64, %in, 1
    %av = load.f64 %a, align 8
    %bv = load.f64 %b, align 8
    %s = fadd.f64 %av, %bv
    %d = fsub.f64 %av, %bv
    %oa = field_ptr @PairF64, %out, 0
    %ob = field_ptr @PairF64, %out, 1
    store.f64 %s, %oa, align 8
    store.f64 %d, %ob, align 8
    ret
.endproc

.proc @struct_mix_di (%out: retbuf(@MixDI), %in: byval(@MixDI)) : void, cc "c", nounwind
entry:
    %fd = field_ptr @MixDI, %in, 0
    %fi = field_ptr @MixDI, %in, 1
    %dv = load.f64 %fd, align 8
    %iv = load.i32 %fi, align 4
    %dv2 = fmul.f64 %dv, 2.5
    %iv2 = add.i32 %iv, 17
    %od = field_ptr @MixDI, %out, 0
    %oi = field_ptr @MixDI, %out, 1
    store.f64 %dv2, %od, align 8
    store.i32 %iv2, %oi, align 4
    ret
.endproc

.proc @struct_big24 (%out: retbuf(@Big24), %in: byval(@Big24)) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @Big24, %in, 0
    %p1 = field_ptr @Big24, %in, 1
    %p2 = field_ptr @Big24, %in, 2
    %v0 = load.i64 %p0, align 8
    %v1 = load.i64 %p1, align 8
    %v2 = load.i64 %p2, align 8
    %q0 = field_ptr @Big24, %out, 0
    %q1 = field_ptr @Big24, %out, 1
    %q2 = field_ptr @Big24, %out, 2
    %r0 = add.i64 %v0, %v1
    %r1 = add.i64 %v1, %v2
    %r2 = xor.i64 %v0, %v2
    store.i64 %r0, %q0, align 8
    store.i64 %r1, %q1, align 8
    store.i64 %r2, %q2, align 8
    ret
.endproc

.proc @dense_switch (%k: i32) : i32, nounwind
entry:
    switch.i32 %k, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
        .case 6, c6
        .case 7, c7
        .case 8, c8
        .case 9, c9
    .endswitch
c0:
    ret 11
c1:
    ret 23
c2:
    ret 37
c3:
    ret 41
c4:
    ret 53
c5:
    ret 67
c6:
    ret 71
c7:
    ret 83
c8:
    ret 97
c9:
    ret 101
def:
    ret -1
.endproc

.proc @va_sum (%n: i32, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %a0 = va_arg.i32 %ap
    %a1 = va_arg.f64 %ap
    %a2 = va_arg.i64 %ap
    %a3 = va_arg.f32 %ap
    %a4 = va_arg.i128 %ap
    va_end %ap
    %i0 = sext.i64 %a0
    %i1 = fptosi.i64 %a1
    %i3 = fptosi.i64 %a3
    %i4 = trunc.i64 %a4
    %s0 = add.i64 %i0, %i1
    %s1 = add.i64 %s0, %a2
    %s2 = add.i64 %s1, %i3
    %s3 = add.i64 %s2, %i4
    %ne = sext.i64 %n
    %s4 = add.i64 %s3, %ne
    ret %s4
.endproc

.proc @test_dyn_alloca (%n: i64) : i64, nounwind
entry:
    %bytes = mul.i64 %n, 8
    %buf = alloca_dyn %bytes, align 16
    jmp loop(0, 0)
loop (%i: i64, %acc: i64):
    %done = cmp_ge_s.i64 %i, %n
    br %done, exit(%acc), body
body:
    %off = mul.i64 %i, 8
    %p = ptr_add.i64 %buf, %off
    %v = mul.i64 %i, 7
    store.i64 %v, %p, align 8
    %lv = load.i64 %p, align 8
    %nacc = add.i64 %acc, %lv
    %ni = add.i64 %i, 1
    jmp loop(%ni, %nacc)
exit (%res: i64):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @test_i64_and_w(-19, 43, 1000000000003, 9876543210123)
    %a128 = const.i128 1000000000000000000
    %b128 = const.i128 7777777
    %a_big = shl.i128 %a128, 20
    %r2_128 = call @test_i128_ops(5, %a_big, %b128)
    %r2 = trunc.i64 %r2_128
    %r3 = call @test_fp_and_cvts(9.0, 16.0, 123456)
    %pf_in = alloca @PairF64
    %pf_out = alloca @PairF64
    %pf0 = field_ptr @PairF64, %pf_in, 0
    %pf1 = field_ptr @PairF64, %pf_in, 1
    store.f64 10.5, %pf0, align 8
    store.f64 3.25, %pf1, align 8
    call @struct_pair_f64(%pf_out, %pf_in)
    %po0 = field_ptr @PairF64, %pf_out, 0
    %po1 = field_ptr @PairF64, %pf_out, 1
    %pv0 = load.f64 %po0, align 8
    %pv1 = load.f64 %po1, align 8
    %pf_sum = fadd.f64 %pv0, %pv1
    %r4 = fptosi.i64 %pf_sum
    %md_in = alloca @MixDI
    %md_out = alloca @MixDI
    %md0 = field_ptr @MixDI, %md_in, 0
    %md1 = field_ptr @MixDI, %md_in, 1
    store.f64 4.0, %md0, align 8
    store.i32 25, %md1, align 4
    call @struct_mix_di(%md_out, %md_in)
    %mo0 = field_ptr @MixDI, %md_out, 0
    %mo1 = field_ptr @MixDI, %md_out, 1
    %mv0 = load.f64 %mo0, align 8
    %mv1 = load.i32 %mo1, align 4
    %mv0i = fptosi.i64 %mv0
    %mv1i = sext.i64 %mv1
    %r5 = add.i64 %mv0i, %mv1i
    %b_in = alloca @Big24
    %b_out = alloca @Big24
    %bi0 = field_ptr @Big24, %b_in, 0
    %bi1 = field_ptr @Big24, %b_in, 1
    %bi2 = field_ptr @Big24, %b_in, 2
    store.i64 100, %bi0, align 8
    store.i64 200, %bi1, align 8
    store.i64 350, %bi2, align 8
    call @struct_big24(%b_out, %b_in)
    %bo0 = field_ptr @Big24, %b_out, 0
    %bo1 = field_ptr @Big24, %b_out, 1
    %bo2 = field_ptr @Big24, %b_out, 2
    %bv0 = load.i64 %bo0, align 8
    %bv1 = load.i64 %bo1, align 8
    %bv2 = load.i64 %bo2, align 8
    %b_t = add.i64 %bv0, %bv1
    %r6 = add.i64 %b_t, %bv2
    %sw0 = call @dense_switch(3)
    %sw1 = call @dense_switch(8)
    %sw2 = call @dense_switch(99)
    %swt = add.i32 %sw0, %sw1
    %swr = add.i32 %swt, %sw2
    %r7 = sext.i64 %swr
    %v128 = const.i128 999
    %r8 = call @va_sum(5, 10: i32, 20.0: f64, 30: i64, 40.0: f32, %v128: i128)
    %r9 = call @test_dyn_alloca(12)
    %s0 = xor.i64 %r1, %r2
    %s1 = add.i64 %s0, %r3
    %s2 = add.i64 %s1, %r4
    %s3 = add.i64 %s2, %r5
    %s4 = add.i64 %s3, %r6
    %s5 = add.i64 %s4, %r7
    %s6 = add.i64 %s5, %r8
    %s7 = add.i64 %s6, %r9
    %m = and.i64 %s7, 127
    %rc = trunc.i32 %m
    ret %rc
.endproc
