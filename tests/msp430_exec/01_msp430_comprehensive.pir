target "msp430-unknown-elf"

// Comprehensive TI MSP430 (16-bit pointers, soft-float, i32/i64 legalization,
// unaligned packed structs, switch jump table, varargs, atomics, exceptions)

type @Pad16  = { i8, i16 }
type @Pad32  = { i8, i32 }
type @Pad64  = { i8, i64 }
type @Packed = packed { i8, i16, i32 }
type @Mix6   = { i16, i16, i16 }

@g_val   = global i16 = 1234, align 2
@exn_tok = global i16 = 777, align 2

func @test_arith(%a: i16, %b: i16) -> i16 [nounwind] {
.entry:
    %s = add.i16 %a, %b [wrap]
    %d = sub.i16 %a, %b [wrap]
    %m = mul.i16 %a, %b [wrap]
    %q = div_s.i16 %m, 7 [wrap]
    %r = rem_u.i16 %s, 13
    %l = shl.i16 %a, 3 [mask]
    %u = shr.i16 %b, 2 [mask]
    %x = sar.i16 %d, 1 [mask]
    %t0 = xor.i16 %s, %d
    %t1 = add.i16 %t0, %q [wrap]
    %t2 = add.i16 %t1, %r [wrap]
    %t3 = xor.i16 %t2, %l
    %t4 = add.i16 %t3, %u [wrap]
    %t5 = add.i16 %t4, %x [wrap]
    ret %t5
}

func @test_switch(%k: i16) -> i16 [nounwind] {
.entry:
    switch.i16 %k, default .def [
        0 -> .c0, 1 -> .c1, 2 -> .c2, 3 -> .c3, 4 -> .c4
    ]
.c0: ret 11
.c1: ret 23
.c2: ret 37
.c3: ret 53
.c4: ret 71
.def: ret -3
}

func @test_byval_retbuf(%out: retbuf(@Mix6), %k: i16, %in: byval(@Mix6)) -> void cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @Mix6, %in, 0
    %p1 = field_ptr @Mix6, %in, 1
    %p2 = field_ptr @Mix6, %in, 2
    %v0 = load.i16 %p0, align 2
    %v1 = load.i16 %p1, align 2
    %v2 = load.i16 %p2, align 2
    %o0 = field_ptr @Mix6, %out, 0
    %o1 = field_ptr @Mix6, %out, 1
    %o2 = field_ptr @Mix6, %out, 2
    %n0 = add.i16 %v0, %k [wrap]
    %n1 = add.i16 %v1, %k [wrap]
    %n2 = add.i16 %v2, %k [wrap]
    store.i16 %n0, %o0, align 2
    store.i16 %n1, %o1, align 2
    store.i16 %n2, %o2, align 2
    ret
}

func @va_sum16(%n: i16, ...) -> i16 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a0 = va_arg.i16 %ap
    %a1 = va_arg.i32 %ap
    %a2 = va_arg.i16 %ap
    va_end %ap
    %a1t = trunc.i16 %a1
    %s0 = add.i16 %n, %a0 [wrap]
    %s1 = add.i16 %s0, %a1t [wrap]
    %s2 = add.i16 %s1, %a2 [wrap]
    ret %s2
}

func @throw_fn() -> i16 {
.entry:
    %e = addr @exn_tok
    resume %e
}

func @test_exc(%x: i16, %y: i16) -> i16 [nounwind] {
.entry:
    invoke @throw_fn() then .ok(ret) unwind .caught(exn)
.ok(%v: i16):
    ret %v
.caught(%ex: ptr):
    %ev = load.i16 %ex, align 2
    %s0 = add.i16 %x, %y [wrap]
    %s1 = add.i16 %s0, %ev [wrap]
    ret %s1
}

export func @main() -> i16 cc "c" [nounwind] {
.entry:
    // 1. Verify MSP430 2-byte alignment cap for i16/i32/i64 structs
    %p16 = alloca @Pad16
    %p16_1 = field_ptr @Pad16, %p16, 1
    %p16a = ptrtoint.i16 %p16
    %p16b = ptrtoint.i16 %p16_1
    %o16 = sub.i16 %p16b, %p16a [wrap]
    %p32 = alloca @Pad32
    %p32_1 = field_ptr @Pad32, %p32, 1
    %p32a = ptrtoint.i16 %p32
    %p32b = ptrtoint.i16 %p32_1
    %o32 = sub.i16 %p32b, %p32a [wrap]
    %p64 = alloca @Pad64
    %p64_1 = field_ptr @Pad64, %p64, 1
    %p64a = ptrtoint.i16 %p64
    %p64b = ptrtoint.i16 %p64_1
    %o64 = sub.i16 %p64b, %p64a [wrap]
    %c0 = cmp_eq.i16 %o16, 2
    %c1 = cmp_eq.i16 %o32, 2
    %c2 = cmp_eq.i16 %o64, 2
    %c01 = and.i8 %c0, %c1
    %ok_al = and.i8 %c01, %c2
    br %ok_al, .cont, .bad

.bad:
    ret 99

.cont:
    // 2. Unaligned packed struct load/store
    %pk = alloca @Packed
    %pk0 = field_ptr @Packed, %pk, 0
    %pk1 = field_ptr @Packed, %pk, 1
    %pk2 = field_ptr @Packed, %pk, 2
    store.i8 7, %pk0, align 1
    store.i16 0x1234, %pk1, align 1
    store.i32 0x00010002, %pk2, align 1
    %lv1 = load.i16 %pk1, align 1
    %lv2 = load.i32 %pk2, align 1
    %lv2t = trunc.i16 %lv2

    // 3. Arith, switch, byval/retbuf, varargs, soft-float, exceptions, atomics
    %r0 = call @test_arith(-123, 45)
    %sw0 = call @test_switch(2)
    %sw1 = call @test_switch(99)
    %r1 = add.i16 %sw0, %sw1 [wrap]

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
    %r2a = add.i16 %b0, %b1 [wrap]
    %r2 = add.i16 %r2a, %b2 [wrap]

    %r3 = call @va_sum16(3, 10: i16, 100020: i32, 30: i16)
    %fsum = fadd.f64 12.5, 7.5
    %r4 = fptosi.i16 %fsum [sat]
    %r5 = call @test_exc(11, 22)

    %abuf = alloca.ptr 4, align 2
    atomic_store.i16 50, %abuf [seq_cst]
    %ao = atomic_rmw.add.i16 %abuf, 17 [seq_cst]
    %co, %cok = atomic_cmpxchg.i16 %abuf, 67, 99 [seq_cst, seq_cst]
    %al = atomic_load.i16 %abuf [seq_cst]
    %a0 = add.i16 %ao, %co [wrap]
    %a1 = add.i16 %a0, %al [wrap]
    %a2 = zext.i16 %cok
    %r6 = add.i16 %a1, %a2 [wrap]

    %s0 = xor.i16 %r0, %r1
    %s1 = add.i16 %s0, %r2 [wrap]
    %s2 = add.i16 %s1, %r3 [wrap]
    %s3 = add.i16 %s2, %r4 [wrap]
    %s4 = add.i16 %s3, %r5 [wrap]
    %s5 = add.i16 %s4, %r6 [wrap]
    %s6 = xor.i16 %s5, %lv1
    %s7 = add.i16 %s6, %lv2t [wrap]
    %rc = and.i16 %s7, 127
    ret %rc
}
