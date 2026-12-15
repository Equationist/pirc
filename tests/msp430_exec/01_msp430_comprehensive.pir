.target "msp430-unknown-elf"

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
    %l = shl.i16 %a, 3
    %u = shr.i16 %b, 2
    %x = sar.i16 %d, 1
    %t0 = xor.i16 %s, %d
    %t1 = add.i16 %t0, %q
    %t2 = add.i16 %t1, %r
    %t3 = xor.i16 %t2, %l
    %t4 = add.i16 %t3, %u
    %t5 = add.i16 %t4, %x
    ret %t5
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
    %o16 = sub.i16 %p16b, %p16a
    %p32 = alloca @Pad32
    %p32_1 = field_ptr @Pad32, %p32, 1
    %p32a = ptrtoint.i16 %p32
    %p32b = ptrtoint.i16 %p32_1
    %o32 = sub.i16 %p32b, %p32a
    %p64 = alloca @Pad64
    %p64_1 = field_ptr @Pad64, %p64, 1
    %p64a = ptrtoint.i16 %p64
    %p64b = ptrtoint.i16 %p64_1
    %o64 = sub.i16 %p64b, %p64a
    %c0 = cmp_eq.i16 %o16, 2
    %c1 = cmp_eq.i16 %o32, 2
    %c2 = cmp_eq.i16 %o64, 2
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
    %sw0 = call @test_switch(2)
    %sw1 = call @test_switch(99)
    %r1 = add.i16 %sw0, %sw1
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
    %r2a = add.i16 %b0, %b1
    %r2 = add.i16 %r2a, %b2
    %r3 = call @va_sum16(3, 10: i16, 100020: i32, 30: i16)
    %fsum = fadd.f64 12.5, 7.5
    %r4 = fptosi.i16 %fsum
    %r5 = call @test_exc(11, 22)
    %abuf = alloca.ptr 4, align 2
    atomic_store.i16 50, %abuf [seq_cst]
    %ao = atomic_rmw.add.i16 %abuf, 17 [seq_cst]
    %co, %cok = atomic_cmpxchg.i16 %abuf, 67, 99 [seq_cst, seq_cst]
    %al = atomic_load.i16 %abuf [seq_cst]
    %a0 = add.i16 %ao, %co
    %a1 = add.i16 %a0, %al
    %a2 = zext.i16 %cok
    %r6 = add.i16 %a1, %a2
    %s0 = xor.i16 %r0, %r1
    %s1 = add.i16 %s0, %r2
    %s2 = add.i16 %s1, %r3
    %s3 = add.i16 %s2, %r4
    %s4 = add.i16 %s3, %r5
    %s5 = add.i16 %s4, %r6
    %s6 = xor.i16 %s5, %lv1
    %s7 = add.i16 %s6, %lv2t
    %rc = and.i16 %s7, 127
    ret %rc
.endproc
