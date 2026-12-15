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
.type @PairI64, struct
    .field i64
    .field i64
.endtype
.type @Big24, struct
    .field i64
    .field i64
    .field i64
.endtype

.proc extern @c_sum_many (%g0: i64, %g1: i64, %g2: i64, %g3: i64, %g4: i64, %g5: i64, %g6: i64, %g7: i64, %g8: i64, %g9: i64, %f0: f64, %f1: f64, %f2: f64, %f3: f64, %f4: f64, %f5: f64, %f6: f64, %f7: f64, %f8: f64, %f9: f64) : i64, cc "c", nounwind

.proc extern @c_ret_pair_f64 (%out: retbuf(@PairF64), %in: byval(@PairF64)) : void, cc "c", nounwind

.proc extern @c_ret_mix_di (%out: retbuf(@MixDI), %in: byval(@MixDI)) : void, cc "c", nounwind

.proc extern @c_ret_mix_fi (%out: retbuf(@MixFI), %in: byval(@MixFI)) : void, cc "c", nounwind

.proc extern @c_ret_pair_i64 (%out: retbuf(@PairI64), %in: byval(@PairI64)) : void, cc "c", nounwind

.proc extern @c_ret_big24 (%out: retbuf(@Big24), %in: byval(@Big24)) : void, cc "c", nounwind

.proc extern @c_i128_align (%tag: i32, %x: i128) : i128, cc "c", nounwind

.proc extern @c_variadic_mix (%tag: i32, ...) : i64, cc "c", nounwind

.proc extern @c_split_a7_stack (%g0: i64, %g1: i64, %g2: i64, %g3: i64, %g4: i64, %g5: i64, %g6: i64, %sp: byval(@PairI64)) : i64, cc "c", nounwind

.proc extern @run_c_calls_pir () : i32, cc "c", nounwind

.proc export @pir_mix_di (%out: retbuf(@MixDI), %in: byval(@MixDI)) : void, cc "c", nounwind
entry:
    %fd = field_ptr @MixDI, %in, 0
    %fi = field_ptr @MixDI, %in, 1
    %d = load.f64 %fd, align 8
    %k = load.i32 %fi, align 4
    %d2 = fmul.f64 %d, 2.5
    %k2 = add.i32 %k, 17
    %od = field_ptr @MixDI, %out, 0
    %oi = field_ptr @MixDI, %out, 1
    store.f64 %d2, %od, align 8
    store.i32 %k2, %oi, align 4
    ret
.endproc

.proc export @pir_pair_f64 (%out: retbuf(@PairF64), %in: byval(@PairF64)) : void, cc "c", nounwind
entry:
    %f0 = field_ptr @PairF64, %in, 0
    %f1 = field_ptr @PairF64, %in, 1
    %a = load.f64 %f0, align 8
    %b = load.f64 %f1, align 8
    %s = fadd.f64 %a, %b
    %d = fsub.f64 %a, %b
    %o0 = field_ptr @PairF64, %out, 0
    %o1 = field_ptr @PairF64, %out, 1
    store.f64 %s, %o0, align 8
    store.f64 %d, %o1, align 8
    ret
.endproc

.proc export @pir_big24 (%out: retbuf(@Big24), %in: byval(@Big24)) : void, cc "c", nounwind
entry:
    %f0 = field_ptr @Big24, %in, 0
    %f1 = field_ptr @Big24, %in, 1
    %f2 = field_ptr @Big24, %in, 2
    %a = load.i64 %f0, align 8
    %b = load.i64 %f1, align 8
    %c = load.i64 %f2, align 8
    %o0 = field_ptr @Big24, %out, 0
    %o1 = field_ptr @Big24, %out, 1
    %o2 = field_ptr @Big24, %out, 2
    %r0 = add.i64 %a, %b
    %r1 = add.i64 %b, %c
    %r2 = add.i64 %a, %c
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    store.i64 %r2, %o2, align 8
    ret
.endproc

.proc export @pir_i128_align (%tag: i32, %x: i128) : i128, cc "c", nounwind
entry:
    %x2 = add.i128 %x, %x
    %t = sext.i128 %tag
    %r = add.i128 %x2, %t
    ret %r
.endproc

.proc export @pir_split_a7_stack (%g0: i64, %g1: i64, %g2: i64, %g3: i64, %g4: i64, %g5: i64, %g6: i64, %sp: byval(@PairI64)) : i64, cc "c", nounwind
entry:
    %fa = field_ptr @PairI64, %sp, 0
    %fb = field_ptr @PairI64, %sp, 1
    %sa = load.i64 %fa, align 8
    %sb = load.i64 %fb, align 8
    %s0 = add.i64 %g0, %g1
    %s1 = add.i64 %s0, %g2
    %s2 = add.i64 %s1, %g3
    %s3 = add.i64 %s2, %g4
    %s4 = add.i64 %s3, %g5
    %s5 = add.i64 %s4, %g6
    %ma = mul.i64 %sa, 10
    %mb = mul.i64 %sb, 100
    %s6 = add.i64 %s5, %ma
    %s7 = add.i64 %s6, %mb
    ret %s7
.endproc

.proc export @pir_variadic_sum (%tag: i32, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i32 %ap
    %v1 = va_arg.f64 %ap
    %v2 = va_arg.i64 %ap
    %v3 = va_arg.i128 %ap
    va_end %ap
    %t64 = sext.i64 %tag
    %i0 = sext.i64 %v0
    %i1 = fptosi.i64 %v1
    %lo = trunc.i64 %v3
    %hi128 = shr.i128 %v3, 64
    %hi = trunc.i64 %hi128
    %s0 = add.i64 %t64, %i0
    %s1 = add.i64 %s0, %i1
    %s2 = add.i64 %s1, %v2
    %s3 = add.i64 %s2, %lo
    %s4 = add.i64 %s3, %hi
    ret %s4
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @c_sum_many(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0)
    %ok1 = cmp_eq.i64 %r1, 469
    br %ok1, t2, fail(10)
t2:
    %pf_in = alloca @PairF64
    %pf_out = alloca @PairF64
    %pfa = field_ptr @PairF64, %pf_in, 0
    %pfb = field_ptr @PairF64, %pf_in, 1
    store.f64 7.0, %pfa, align 8
    store.f64 3.0, %pfb, align 8
    call @c_ret_pair_f64(%pf_out, %pf_in)
    %poa = field_ptr @PairF64, %pf_out, 0
    %pob = field_ptr @PairF64, %pf_out, 1
    %va = load.f64 %poa, align 8
    %vb = load.f64 %pob, align 8
    %vai = fptosi.i64 %va
    %vbi = fptosi.i64 %vb
    %ok2a = cmp_eq.i64 %vai, 17
    %ok2b = cmp_eq.i64 %vbi, 4
    %ok2 = and.i8 %ok2a, %ok2b
    br %ok2, t3, fail(11)
t3:
    %md_in = alloca @MixDI
    %md_out = alloca @MixDI
    %md0 = field_ptr @MixDI, %md_in, 0
    %md1 = field_ptr @MixDI, %md_in, 1
    store.f64 8.5, %md0, align 8
    store.i32 10, %md1, align 4
    call @c_ret_mix_di(%md_out, %md_in)
    %mo0 = field_ptr @MixDI, %md_out, 0
    %mo1 = field_ptr @MixDI, %md_out, 1
    %mv0 = load.f64 %mo0, align 8
    %mv1 = load.i32 %mo1, align 4
    %mv0i = fptosi.i64 %mv0
    %ok3a = cmp_eq.i64 %mv0i, 10
    %ok3b = cmp_eq.i32 %mv1, 37
    %ok3 = and.i8 %ok3a, %ok3b
    br %ok3, t4, fail(12)
t4:
    %mf_in = alloca @MixFI
    %mf_out = alloca @MixFI
    %mf0 = field_ptr @MixFI, %mf_in, 0
    %mf1 = field_ptr @MixFI, %mf_in, 1
    store.f32 3.5, %mf0, align 4
    store.i32 25, %mf1, align 4
    call @c_ret_mix_fi(%mf_out, %mf_in)
    %mfo0 = field_ptr @MixFI, %mf_out, 0
    %mfo1 = field_ptr @MixFI, %mf_out, 1
    %mfv0 = load.f32 %mfo0, align 4
    %mfv1 = load.i32 %mfo1, align 4
    %mfv0i = fptosi.i32 %mfv0
    %ok4a = cmp_eq.i32 %mfv0i, 14
    %ok4b = cmp_eq.i32 %mfv1, 20
    %ok4 = and.i8 %ok4a, %ok4b
    br %ok4, t5, fail(13)
t5:
    %pi_in = alloca @PairI64
    %pi_out = alloca @PairI64
    %pi0 = field_ptr @PairI64, %pi_in, 0
    %pi1 = field_ptr @PairI64, %pi_in, 1
    store.i64 50, %pi0, align 8
    store.i64 17, %pi1, align 8
    call @c_ret_pair_i64(%pi_out, %pi_in)
    %pio0 = field_ptr @PairI64, %pi_out, 0
    %pio1 = field_ptr @PairI64, %pi_out, 1
    %piv0 = load.i64 %pio0, align 8
    %piv1 = load.i64 %pio1, align 8
    %ok5a = cmp_eq.i64 %piv0, 67
    %ok5b = cmp_eq.i64 %piv1, 33
    %ok5 = and.i8 %ok5a, %ok5b
    br %ok5, t6, fail(14)
t6:
    %b_in = alloca @Big24
    %b_out = alloca @Big24
    %b0 = field_ptr @Big24, %b_in, 0
    %b1 = field_ptr @Big24, %b_in, 1
    %b2 = field_ptr @Big24, %b_in, 2
    store.i64 100, %b0, align 8
    store.i64 200, %b1, align 8
    store.i64 300, %b2, align 8
    call @c_ret_big24(%b_out, %b_in)
    %bo0 = field_ptr @Big24, %b_out, 0
    %bo1 = field_ptr @Big24, %b_out, 1
    %bo2 = field_ptr @Big24, %b_out, 2
    %bv0 = load.i64 %bo0, align 8
    %bv1 = load.i64 %bo1, align 8
    %bv2 = load.i64 %bo2, align 8
    %ok6a = cmp_eq.i64 %bv0, 101
    %ok6b = cmp_eq.i64 %bv1, 202
    %ok6c = cmp_eq.i64 %bv2, 303
    %ok6t = and.i8 %ok6a, %ok6b
    %ok6 = and.i8 %ok6t, %ok6c
    br %ok6, t7, fail(15)
t7:
    %hi = shl.i128 2, 64
    %x128 = or.i128 %hi, 40
    %r128 = call @c_i128_align(5, %x128)
    %rlo = trunc.i64 %r128
    %rhi128 = shr.i128 %r128, 64
    %rhi = trunc.i64 %rhi128
    %ok7a = cmp_eq.i64 %rlo, 125
    %ok7b = cmp_eq.i64 %rhi, 6
    %ok7 = and.i8 %ok7a, %ok7b
    br %ok7, t8, fail(16)
t8:
    %vh = shl.i128 4, 64
    %vx = or.i128 %vh, 70
    %vr = call @c_variadic_mix(1, 10: i32, 20.0: f64, 30: i64, 40.0: f32, %vx: i128)
    %ok8 = cmp_eq.i64 %vr, 175
    br %ok8, t9, fail(17)
t9:
    %sp = alloca @PairI64
    %spa = field_ptr @PairI64, %sp, 0
    %spb = field_ptr @PairI64, %sp, 1
    store.i64 13, %spa, align 8
    store.i64 29, %spb, align 8
    %sr = call @c_split_a7_stack(1, 2, 3, 4, 5, 6, 7, %sp)
    %ok9 = cmp_eq.i64 %sr, 3058
    br %ok9, t10, fail(18)
t10:
    %cr = call @run_c_calls_pir()
    ret %cr
fail (%code: i32):
    ret %code
.endproc
