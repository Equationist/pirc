target "riscv64-unknown-elf"

@tls_init = tls i64 = 0x1122334455667788, align 8
@tls_zero = tls i64 = zeroinit, align 8
@exn_tok  = global i64 = 0xABCD, align 8

func @test_atomics() -> i64 [nounwind] {
.entry:
    %buf = alloca.ptr 16, align 8
    store.i64 0x0807060504030201, %buf, align 8

    // 1-byte atomic RMW & CAS at offset 1 (must preserve bytes 0, 2, 3)
    %p1 = ptr_add.i64 %buf, 1
    %old1 = atomic_rmw.add.i8 %p1, 0x10 [seq_cst]
    %c1_old, %c1_ok = atomic_cmpxchg.i8 %p1, 0x12, 0x5A [seq_cst, seq_cst]
    %c1_bad_old, %c1_bad_ok = atomic_cmpxchg.i8 %p1, 0x99, 0xFF [seq_cst, seq_cst]

    // 2-byte atomic RMW & CAS at offset 4 (must preserve bytes 6, 7)
    %p2 = ptr_add.i64 %buf, 4
    %old2 = atomic_rmw.xor.i16 %p2, 0x0F0F [seq_cst]
    %c2_old, %c2_ok = atomic_cmpxchg.i16 %p2, 0x090A, 0x3344 [seq_cst, seq_cst]

    %after_sub = load.i64 %buf, align 8

    // 4-byte & 8-byte native amo/lr/sc atomics
    %p4 = ptr_add.i64 %buf, 8
    atomic_store.i32 100, %p4 [seq_cst]
    %o4 = atomic_rmw.add.i32 %p4, 55 [seq_cst]
    %c4_old, %c4_ok = atomic_cmpxchg.i32 %p4, 155, 222 [seq_cst, seq_cst]
    %l4 = atomic_load.i32 %p4 [seq_cst]

    atomic_store.i64 0x1000000000000001, %buf [seq_cst]
    %o8 = atomic_rmw.add.i64 %buf, 0x2000000000000002 [seq_cst]
    %c8_old, %c8_ok = atomic_cmpxchg.i64 %buf, 0x3000000000000003, 0x7777777777777777 [seq_cst, seq_cst]
    %l8 = atomic_load.i64 %buf [seq_cst]
    fence [seq_cst]

    %a0  = zext.i64 %old1
    %a1  = zext.i64 %c1_old
    %a2  = zext.i64 %c1_ok
    %a3  = zext.i64 %c1_bad_old
    %a4  = zext.i64 %c1_bad_ok
    %a5  = zext.i64 %old2
    %a6  = zext.i64 %c2_old
    %a7  = zext.i64 %c2_ok
    %a8  = zext.i64 %o4
    %a9  = zext.i64 %c4_old
    %a10 = zext.i64 %c4_ok
    %a11 = zext.i64 %l4

    %r0  = xor.i64 %after_sub, %l8
    %r1  = xor.i64 %r0, %o8
    %r2  = xor.i64 %r1, %c8_old
    %r3  = add.i64 %r2, %a0 [wrap]
    %r4  = add.i64 %r3, %a1 [wrap]
    %r5  = add.i64 %r4, %a2 [wrap]
    %r6  = add.i64 %r5, %a3 [wrap]
    %r7  = add.i64 %r6, %a4 [wrap]
    %r8  = add.i64 %r7, %a5 [wrap]
    %r9  = add.i64 %r8, %a6 [wrap]
    %r10 = add.i64 %r9, %a7 [wrap]
    %r11 = add.i64 %r10, %a8 [wrap]
    %r12 = add.i64 %r11, %a9 [wrap]
    %r13 = add.i64 %r12, %a10 [wrap]
    %r14 = add.i64 %r13, %a11 [wrap]
    %r15 = zext.i64 %c8_ok
    %res = add.i64 %r14, %r15 [wrap]
    ret %res
}

func @test_tls() -> i64 [nounwind] {
.entry:
    %p0 = addr @tls_init
    %p1 = addr @tls_zero
    %v0 = load.i64 %p0, align 8
    %v1 = load.i64 %p1, align 8
    %nv = add.i64 %v0, 42 [wrap]
    store.i64 %nv, %p1, align 8
    %v2 = load.i64 %p1, align 8
    %r  = xor.i64 %v1, %v2
    ret %r
}

func @test_fcmp_all(%a: f64, %b: f64) -> i32 [nounwind] {
.entry:
    %c0  = fcmp_oeq.f64 %a, %b
    %c1  = fcmp_one.f64 %a, %b
    %c2  = fcmp_olt.f64 %a, %b
    %c3  = fcmp_ole.f64 %a, %b
    %c4  = fcmp_ogt.f64 %a, %b
    %c5  = fcmp_oge.f64 %a, %b
    %c6  = fcmp_ueq.f64 %a, %b
    %c7  = fcmp_une.f64 %a, %b
    %c8  = fcmp_ult.f64 %a, %b
    %c9  = fcmp_ule.f64 %a, %b
    %c10 = fcmp_ugt.f64 %a, %b
    %c11 = fcmp_uge.f64 %a, %b

    %z0  = zext.i32 %c0
    %z1t = zext.i32 %c1
    %z1  = shl.i32 %z1t, 1 [mask]
    %m0  = or.i32 %z0, %z1
    %z2  = zext.i32 %c2
    %s2  = shl.i32 %z2, 2 [mask]
    %m1  = or.i32 %m0, %s2
    %z3  = zext.i32 %c3
    %s3  = shl.i32 %z3, 3 [mask]
    %m2  = or.i32 %m1, %s3
    %z4  = zext.i32 %c4
    %s4  = shl.i32 %z4, 4 [mask]
    %m3  = or.i32 %m2, %s4
    %z5  = zext.i32 %c5
    %s5  = shl.i32 %z5, 5 [mask]
    %m4  = or.i32 %m3, %s5
    %z6  = zext.i32 %c6
    %s6  = shl.i32 %z6, 6 [mask]
    %m5  = or.i32 %m4, %s6
    %z7  = zext.i32 %c7
    %s7  = shl.i32 %z7, 7 [mask]
    %m6  = or.i32 %m5, %s7
    %z8  = zext.i32 %c8
    %s8  = shl.i32 %z8, 8 [mask]
    %m7  = or.i32 %m6, %s8
    %z9  = zext.i32 %c9
    %s9  = shl.i32 %z9, 9 [mask]
    %m8  = or.i32 %m7, %s9
    %z10 = zext.i32 %c10
    %s10 = shl.i32 %z10, 10 [mask]
    %m9  = or.i32 %m8, %s10
    %z11 = zext.i32 %c11
    %s11 = shl.i32 %z11, 11 [mask]
    %m10 = or.i32 %m9, %s11
    ret %m10
}

func @throw_helper(%do_throw: i32) -> i64 {
.entry:
    %nz = cmp_ne.i32 %do_throw, 0
    br %nz, .do_t, .ok
.do_t:
    %e = addr @exn_tok
    resume %e
.ok:
    ret 777
}

func @test_exc_preserve(%g1: i64, %g2: i64, %f1: f64, %f2: f64) -> i64 [nounwind] {
.entry:
    invoke @throw_helper(1) then .normal(ret) unwind .caught(exn)
.normal(%v: i64):
    ret %v
.caught(%exn: ptr):
    %ev = load.i64 %exn, align 8
    %fp = fadd.f64 %f1, %f2
    %fi = fptosi.i64 %fp [sat]
    %s0 = add.i64 %g1, %g2 [wrap]
    %s1 = add.i64 %s0, %fi [wrap]
    %s2 = add.i64 %s1, %ev [wrap]
    ret %s2
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    %r0  = call @test_atomics()
    %r1  = call @test_tls()
    %nan = fdiv.f64 0.0, 0.0
    %f0  = call @test_fcmp_all(1.5, 2.5)
    %f1  = call @test_fcmp_all(3.0, 3.0)
    %f2  = call @test_fcmp_all(%nan, 1.0)
    %e0  = call @test_exc_preserve(1000, 2000, 12.5, 7.5)

    %fe   = add.i32 %f0, %f1 [wrap]
    %fe2  = add.i32 %fe, %f2 [wrap]
    %fe64 = zext.i64 %fe2
    %t0   = xor.i64 %r0, %r1
    %t1   = add.i64 %t0, %fe64 [wrap]
    %t2   = add.i64 %t1, %e0 [wrap]
    %m    = and.i64 %t2, 127
    %rc   = trunc.i32 %m
    ret %rc
}
