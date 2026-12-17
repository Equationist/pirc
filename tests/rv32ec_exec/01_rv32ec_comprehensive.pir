.target "riscv32ec-unknown-elf"

.type @PairI32, struct
    .field i32
    .field i32
.endtype
.type @MixIF, struct
    .field i32
    .field f32
.endtype
.type @Big16, struct
    .field i32
    .field i32
    .field i32
    .field i32
.endtype
.type @PtrSt, struct
    .field i8
    .field ptr
.endtype

.tls @g_tls, i32, align 4
    .i32 19
.enddata

.proc @add_i64 (%a: i64, %b: i64) : i64, cc "c", nounwind
entry:
    %r = add.i64 %a, %b
    ret %r
.endproc

.proc @mul_div_i64 (%a: i64, %b: i64, %d: i64) : i64, cc "c", nounwind
entry:
    %p = mul.i64 %a, %b
    %q = div_s.i64 %p, %d
    %r = rem_s.i64 %p, %d
    %s = add.i64 %q, %r
    ret %s
.endproc

.proc @test_mul_div_i32 (%x: i32, %y: i32) : i32, cc "c", nounwind
entry:
    ; Exercise constant strength-reductions and general __mulsi3
    %m0 = mul.i32 %x, 0
    %m1 = mul.i32 %x, 1
    %mn1 = mul.i32 %x, -1
    %m3 = mul.i32 %x, 3
    %m6 = mul.i32 %x, 6
    %m7 = mul.i32 %x, 7
    %m12 = mul.i32 %x, 12
    %m15 = mul.i32 %x, 15
    %m17 = mul.i32 %x, 17
    %mg = mul.i32 %x, %y
    %s1 = add.i32 %m0, %m1
    %s2 = add.i32 %mn1, %m3
    %s3 = add.i32 %m6, %m7
    %s4 = add.i32 %m12, %m15
    %s5 = add.i32 %m17, %mg
    %a1 = add.i32 %s1, %s2
    %a2 = add.i32 %s3, %s4
    %a3 = add.i32 %a1, %a2
    %tot = add.i32 %a3, %s5
    ; Exercise __divsi3, __modsi3, __udivsi3, __umodsi3
    %ds = div_s.i32 %tot, -7
    %ms = rem_s.i32 %tot, -7
    %du = div_u.i32 %tot, 11
    %mu = rem_u.i32 %tot, 11
    %r1 = add.i32 %ds, %ms
    %r2 = add.i32 %du, %mu
    %res = add.i32 %r1, %r2
    ret %res
.endproc

.proc @test_softfp (%a: f32, %b: f64) : i32, cc "c", nounwind
entry:
    %ad = fpext.f64 %a
    %sum = fadd.f64 %ad, %b
    %prod = fmul.f64 %sum, 2.5
    %quot = fdiv.f64 %prod, 1.25
    %f32q = fptrunc.f32 %quot
    %f32p = fsub.f32 %f32q, 1.5
    %iv = fptosi.i32 %f32p
    ret %iv
.endproc

.proc @make_pair_i32 (%out: retbuf(@PairI32), %x: i32, %y: i32) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @PairI32, %out, 0
    %p1 = field_ptr @PairI32, %out, 1
    store.i32 %x, %p0, align 4
    store.i32 %y, %p1, align 4
    ret
.endproc

.proc @sum_pair_i32 (%s: byval(@PairI32)) : i32, cc "c", nounwind
entry:
    %p0 = field_ptr @PairI32, %s, 0
    %p1 = field_ptr @PairI32, %s, 1
    %a = load.i32 %p0, align 4
    %b = load.i32 %p1, align 4
    %r = add.i32 %a, %b
    ret %r
.endproc

.proc @make_mix_if (%out: retbuf(@MixIF), %a: i32, %b: f32) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @MixIF, %out, 0
    %p1 = field_ptr @MixIF, %out, 1
    store.i32 %a, %p0, align 4
    store.f32 %b, %p1, align 4
    ret
.endproc

.proc @eval_mix_if (%s: byval(@MixIF)) : i32, cc "c", nounwind
entry:
    %p0 = field_ptr @MixIF, %s, 0
    %p1 = field_ptr @MixIF, %s, 1
    %a = load.i32 %p0, align 4
    %b = load.f32 %p1, align 4
    %bi = fptosi.i32 %b
    %r = add.i32 %a, %bi
    ret %r
.endproc

.proc @make_big16 (%out: retbuf(@Big16), %a: i32, %b: i32, %c: i32, %d: i32) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @Big16, %out, 0
    %p1 = field_ptr @Big16, %out, 1
    %p2 = field_ptr @Big16, %out, 2
    %p3 = field_ptr @Big16, %out, 3
    store.i32 %a, %p0, align 4
    store.i32 %b, %p1, align 4
    store.i32 %c, %p2, align 4
    store.i32 %d, %p3, align 4
    ret
.endproc

.proc @sum_big16 (%s: byval(@Big16)) : i32, cc "c", nounwind
entry:
    %p0 = field_ptr @Big16, %s, 0
    %p1 = field_ptr @Big16, %s, 1
    %p2 = field_ptr @Big16, %s, 2
    %p3 = field_ptr @Big16, %s, 3
    %a = load.i32 %p0, align 4
    %b = load.i32 %p1, align 4
    %c = load.i32 %p2, align 4
    %d = load.i32 %p3, align 4
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %c, %d
    %r = add.i32 %s1, %s2
    ret %r
.endproc

.proc @sum_va (%n: i32, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i32 %ap
    %b = va_arg.i64 %ap
    %d = va_arg.f64 %ap
    %e = va_arg.i32 %ap
    va_end %ap
    %bi = trunc.i32 %b
    %di = fptosi.i32 %d
    %t1 = add.i32 %n, %a
    %t2 = add.i32 %bi, %di
    %t3 = add.i32 %t1, %t2
    %r = add.i32 %t3, %e
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %ps = alloca @PtrSt
    %pf1 = field_ptr @PtrSt, %ps, 1
    %d_ps = ptrtoint.i32 %ps
    %d_f1 = ptrtoint.i32 %pf1
    %poff = sub.i32 %d_f1, %d_ps
    %ok1 = cmp_eq.i32 %poff, 4
    br %ok1, t2, fail1
t2:
    %a64 = const.i64 4294967301
    %b64 = const.i64 8589934599
    %s64 = call @add_i64(%a64, %b64)
    %exp_s = const.i64 12884901900
    %ok2a = cmp_eq.i64 %s64, %exp_s
    br %ok2a, t2b, fail2
t2b:
    %md = call @mul_div_i64(-1000000000, 7, 3)
    %exp_md = const.i64 -2333333334
    %ok2b = cmp_eq.i64 %md, %exp_md
    br %ok2b, t2c, fail3
t2c:
    %f64v = sitofp.f64 %s64
    %back = fptosi.i64 %f64v
    %ok2c = cmp_eq.i64 %back, %exp_s
    br %ok2c, t2d, fail4
t2d:
    ; x=13, y=23: tot = 13*(0+1-1+3+6+7+12+15+17+23) = 13*83 = 1079
    ; ds = 1079 / -7 = -154, ms = 1079 % -7 = 1, du = 1079 / 11 = 98, mu = 1079 % 11 = 1
    ; res = -154 + 1 + 98 + 1 = -54
    %md32 = call @test_mul_div_i32(13, 23)
    %ok2d = cmp_eq.i32 %md32, -54
    br %ok2d, t2e, fail5
t2e:
    ; (3.25 + 6.75) * 2.5 / 1.25 - 1.5 = 18.5 -> 18
    %sf = call @test_softfp(3.25, 6.75)
    %ok2e = cmp_eq.i32 %sf, 18
    br %ok2e, t3, fail6
t3:
    %pi = alloca @PairI32
    call @make_pair_i32(%pi, 13, 29)
    %pis = call @sum_pair_i32(%pi)
    %ok3a = cmp_eq.i32 %pis, 42
    br %ok3a, t3b, fail7
t3b:
    %mi = alloca @MixIF
    call @make_mix_if(%mi, 17, 25.0)
    %mis = call @eval_mix_if(%mi)
    %ok3b = cmp_eq.i32 %mis, 42
    br %ok3b, t3c, fail8
t3c:
    %bg = alloca @Big16
    call @make_big16(%bg, 10, 20, 30, 40)
    %bgs = call @sum_big16(%bg)
    %ok3c = cmp_eq.i32 %bgs, 100
    br %ok3c, t4, fail9
t4:
    ; ILP32E varargs: 1 (a0), 2:i32 (a1), 3:i64 (a2:a3), 4.0:f64 (a4:a5), 5:i32 (sp+0)
    %vr = call @sum_va(1, 2: i32, 3: i64, 4.0: f64, 5: i32)
    %ok4 = cmp_eq.i32 %vr, 15
    br %ok4, t5, fail10
t5:
    %tlp = addr @g_tls
    %tlv = load.i32 %tlp, align 4
    %tlv2 = add.i32 %tlv, 23
    store.i32 %tlv2, %tlp, align 4
    %tlv3 = load.i32 %tlp, align 4
    %ok5 = cmp_eq.i32 %tlv3, 42
    br %ok5, pass, fail11
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
fail4:
    ret 4
fail5:
    ret 5
fail6:
    ret 6
fail7:
    ret 7
fail8:
    ret 8
fail9:
    ret 9
fail10:
    ret 10
fail11:
    ret 11
pass:
    ret 0
.endproc
