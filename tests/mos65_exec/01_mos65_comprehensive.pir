.target "mos6502-unknown-elf"

.type @Pad16, struct
    .field i8
    .field i16
.endtype
.type @Pad32, struct
    .field i8
    .field i32
.endtype
.type @Pad64, struct
    .field i8
    .field i64
.endtype
.type @Packed, packed
    .field i8
    .field i16
    .field i32
.endtype
.type @Mix6, struct
    .field i16
    .field i16
    .field i16
.endtype

.sig @SigI16Bin (i16, i16) : i16

.data @g_val, i16, align 2
    .i16 1234
.enddata
.data @exn_tok, i16, align 2
    .i16 777
.enddata

.proc @test_arith (%a: i16, %b: i16) : i16, nounwind
entry:
    %s = add.i16 %a, %b
    %d = sub.i16 %a, %b
    %m = mul.i16 %a, %b
    %q = div_s.i16 %m, 7 [wrap]
    %r = rem_u.i16 %s, 13
    %q2 = div_u.i16 65000, 300
    %r2 = rem_u.i16 65000, 300
    %q3 = div_u.i16 200, 7
    %r3 = rem_u.i16 200, 7
    %l = shl.i16 %a, 3
    %u = shr.i16 %b, 2
    %x = sar.i16 %d, 1
    %t0 = xor.i16 %s, %d
    %t1 = add.i16 %t0, %q
    %t2 = add.i16 %t1, %r
    %t3 = xor.i16 %t2, %l
    %t4 = add.i16 %t3, %u
    %t5 = add.i16 %t4, %x
    %t6 = add.i16 %t5, %q2
    %t7 = add.i16 %t6, %r2
    %t8 = add.i16 %t7, %q3
    %t9 = add.i16 %t8, %r3
    ret %t9
.endproc

.proc @test_mul_wide (%a: i16, %b: i16) : i32, nounwind
entry:
    %a32 = sext.i32 %a
    %b32 = sext.i32 %b
    %p = mul.i32 %a32, %b32
    ret %p
.endproc

.proc @test_switch (%k: i16) : i16, nounwind
entry:
    switch.i16 %k, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
    .endswitch
c0:
    ret 11
c1:
    ret 23
c2:
    ret 37
c3:
    ret 53
c4:
    ret 71
def:
    ret -3
.endproc

.proc @add_ind (%a: i16, %b: i16) : i16, nounwind
entry:
    %r = add.i16 %a, %b
    ret %r
.endproc

.proc @rec_fib (%n: i16) : i16, nounwind
entry:
    %le1 = cmp_le_s.i16 %n, 1
    br %le1, base, rec
base:
    ret %n
rec:
    %n1 = sub.i16 %n, 1
    %n2 = sub.i16 %n, 2
    %f1 = call @rec_fib(%n1)
    %f2 = call @rec_fib(%n2)
    %s = add.i16 %f1, %f2
    ret %s
.endproc

.proc @test_byval_retbuf (%out: retbuf(@Mix6), %k: i16, %in: byval(@Mix6)) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @Mix6, %in, 0
    %p1 = field_ptr @Mix6, %in, 1
    %p2 = field_ptr @Mix6, %in, 2
    %v0 = load.i16 %p0, align 2
    %v1 = load.i16 %p1, align 2
    %v2 = load.i16 %p2, align 2
    %o0 = field_ptr @Mix6, %out, 0
    %o1 = field_ptr @Mix6, %out, 1
    %o2 = field_ptr @Mix6, %out, 2
    %n0 = add.i16 %v0, %k
    %n1 = add.i16 %v1, %k
    %n2 = add.i16 %v2, %k
    store.i16 %n0, %o0, align 2
    store.i16 %n1, %o1, align 2
    store.i16 %n2, %o2, align 2
    ret
.endproc

.proc @va_sum16 (%n: i16, ...) : i16, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %a0 = va_arg.i16 %ap
    %a1 = va_arg.i32 %ap
    %a2 = va_arg.i16 %ap
    va_end %ap
    %a1t = trunc.i16 %a1
    %s0 = add.i16 %n, %a0
    %s1 = add.i16 %s0, %a1t
    %s2 = add.i16 %s1, %a2
    ret %s2
.endproc

.proc @throw_fn () : i16
entry:
    %e = addr @exn_tok
    resume %e
.endproc

.proc @test_exc (%x: i16, %y: i16) : i16, nounwind
entry:
    invoke @throw_fn(), then ok(ret), unwind caught(exn)
ok (%v: i16):
    ret %v
caught (%ex: ptr):
    %ev = load.i16 %ex, align 2
    %s0 = add.i16 %x, %y
    %s1 = add.i16 %s0, %ev
    ret %s1
.endproc

.proc export @main () : i16, cc "c", nounwind
entry:
    %p16 = alloca @Pad16
    %p16_1 = field_ptr @Pad16, %p16, 1
    %p16a = ptrtoint.i16 %p16
    %p16b = ptrtoint.i16 %p16_1
    %d16 = sub.i16 %p16b, %p16a
    %p32 = alloca @Pad32
    %p32_1 = field_ptr @Pad32, %p32, 1
    %p32a = ptrtoint.i16 %p32
    %p32b = ptrtoint.i16 %p32_1
    %d32 = sub.i16 %p32b, %p32a
    %p64 = alloca @Pad64
    %p64_1 = field_ptr @Pad64, %p64, 1
    %p64a = ptrtoint.i16 %p64
    %p64b = ptrtoint.i16 %p64_1
    %d64 = sub.i16 %p64b, %p64a
    %c0 = cmp_eq.i16 %d16, 2
    %c1 = cmp_eq.i16 %d32, 2
    %c2 = cmp_eq.i16 %d64, 2
    %c01 = and.i8 %c0, %c1
    %ok_al = and.i8 %c01, %c2
    br %ok_al, cont, bad
bad:
    ret 99
cont:
    %pk = alloca @Packed
    %pk0 = field_ptr @Packed, %pk, 0
    %pk1 = field_ptr @Packed, %pk, 1
    %pk2 = field_ptr @Packed, %pk, 2
    store.i8 7, %pk0, align 1
    store.i16 4660, %pk1, align 1
    store.i32 65538, %pk2, align 1
    %lv1 = load.i16 %pk1, align 1
    %lv2 = load.i32 %pk2, align 1
    %lv2t = trunc.i16 %lv2
    %r0 = call @test_arith(-123, 45)
    %mw = call @test_mul_wide(-300, 400)
    %mwt = trunc.i16 %mw
    %mwh = shr.i32 %mw, 16
    %mwht = trunc.i16 %mwh
    %sw0 = call @test_switch(2)
    %sw1 = call @test_switch(99)
    %fn = addr @add_ind
    %ir = call_indirect @SigI16Bin, %fn(17, 25)
    %fib = call @rec_fib(10)
    %mi = alloca @Mix6
    %mo = alloca @Mix6
    %mi0 = field_ptr @Mix6, %mi, 0
    %mi1 = field_ptr @Mix6, %mi, 1
    %mi2 = field_ptr @Mix6, %mi, 2
    store.i16 10, %mi0, align 2
    store.i16 20, %mi1, align 2
    store.i16 30, %mi2, align 2
    call @test_byval_retbuf(%mo, 5, %mi)
    %mo0 = field_ptr @Mix6, %mo, 0
    %mo1 = field_ptr @Mix6, %mo, 1
    %mo2 = field_ptr @Mix6, %mo, 2
    %b0 = load.i16 %mo0, align 2
    %b1 = load.i16 %mo1, align 2
    %b2 = load.i16 %mo2, align 2
    %vr = call @va_sum16(1, 2: i16, 300: i32, 4: i16)
    %fa = const.f32 1.5
    %fb = const.f32 2.25
    %fc = fadd.f32 %fa, %fb
    %fm = fmul.f32 %fc, 4.0
    %fi = fptosi.i16 %fm
    %gp = addr @g_val
    %ao = atomic_rmw.add.i16 %gp, 100 [seq_cst]
    %al = atomic_load.i16 %gp [seq_cst]
    %er = call @test_exc(11, 22)
    %acc0 = add.i16 %lv1, %lv2t
    %acc1 = add.i16 %acc0, %r0
    %acc2 = add.i16 %acc1, %mwt
    %acc3 = add.i16 %acc2, %mwht
    %acc4 = add.i16 %acc3, %sw0
    %acc5 = add.i16 %acc4, %sw1
    %acc6 = add.i16 %acc5, %ir
    %acc7 = add.i16 %acc6, %fib
    %acc8 = add.i16 %acc7, %b0
    %acc9 = add.i16 %acc8, %b1
    %acc10 = add.i16 %acc9, %b2
    %acc11 = add.i16 %acc10, %vr
    %acc12 = add.i16 %acc11, %fi
    %acc13 = add.i16 %acc12, %ao
    %acc14 = add.i16 %acc13, %al
    %acc15 = add.i16 %acc14, %er
    %res = and.i16 %acc15, 255
    ret %res
.endproc
