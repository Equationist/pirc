.target "riscv32-unknown-elf"

.type @PairI32, struct
    .field i32
    .field i32
.endtype
.type @PairF32, struct
    .field f32
    .field f32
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

.data @g_atom, i32, align 4
    .i32 10
.enddata
.tls @g_tls, i32, align 4
    .i32 7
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
    va_end %ap
    %bi = trunc.i32 %b
    %di = fptosi.i32 %d
    %t1 = add.i32 %n, %a
    %t2 = add.i32 %bi, %di
    %r = add.i32 %t1, %t2
    ret %r
.endproc

.proc @sw_test (%x: i32) : i32, nounwind
entry:
    switch.i32 %x, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
    .endswitch
c0:
    ret 10
c1:
    ret 20
c2:
    ret 30
c3:
    ret 40
c4:
    ret 50
def:
    ret 99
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
    br %ok2c, t3, fail4
t3:
    %pi = alloca @PairI32
    call @make_pair_i32(%pi, 13, 29)
    %pis = call @sum_pair_i32(%pi)
    %ok3a = cmp_eq.i32 %pis, 42
    br %ok3a, t3b, fail5
t3b:
    %mi = alloca @MixIF
    call @make_mix_if(%mi, 17, 25.0)
    %mis = call @eval_mix_if(%mi)
    %ok3b = cmp_eq.i32 %mis, 42
    br %ok3b, t3c, fail6
t3c:
    %bg = alloca @Big16
    call @make_big16(%bg, 10, 20, 30, 40)
    %bgs = call @sum_big16(%bg)
    %ok3c = cmp_eq.i32 %bgs, 100
    br %ok3c, t4, fail7
t4:
    %pc = popcnt.i32 4042322160
    %lz = clz.i32 1048576
    %tz = ctz.i32 1048576
    %bs = bswap.i32 305419896
    %b1 = add.i32 %pc, %lz
    %b2 = add.i32 %b1, %tz
    %ok4a = cmp_eq.i32 %b2, 47
    %ok4b = cmp_eq.i32 %bs, 2018915346
    %ok4 = and.i8 %ok4a, %ok4b
    br %ok4, t5, fail8
t5:
    %va = splat.v4i32 5
    %vb = insert.v4i32 %va, 9, 2
    %vc = add.v4i32 %va, %vb
    %v2 = extract.v4i32 %vc, 2
    %ok5 = cmp_eq.i32 %v2, 14
    br %ok5, t6, fail9
t6:
    %vr = call @sum_va(1, 2: i32, 3: i64, 4.0: f64)
    %ok6 = cmp_eq.i32 %vr, 10
    br %ok6, t7, fail10
t7:
    %sw = call @sw_test(3)
    %ga = addr @g_atom
    %old = atomic_rmw.add.i32 %ga, 5 [seq_cst]
    %cur = atomic_load.i32 %ga [acquire]
    %tlp = addr @g_tls
    %tlv = load.i32 %tlp, align 4
    %z1 = add.i32 %sw, %old
    %z2 = add.i32 %cur, %tlv
    %tot = add.i32 %z1, %z2
    %ok7 = cmp_eq.i32 %tot, 72
    br %ok7, pass, fail11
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
