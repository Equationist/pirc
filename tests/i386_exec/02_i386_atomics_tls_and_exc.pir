.target "i386-unknown-elf"

.tls @tls_init, i32, align 4
    .i32 287454020
.enddata
.tls @tls_zero, i32, align 4
    .zero
.enddata
.data @exn_tok, i32, align 4
    .i32 22136
.enddata

.proc @test_atomics () : i32, nounwind
entry:
    %buf = alloca.ptr 16, align 8
    store.i32 67305985, %buf, align 4
    %p1 = ptr_add.i32 %buf, 1
    %old1 = atomic_rmw.add.i8 %p1, 16 [seq_cst]
    %c1_old, %c1_ok = atomic_cmpxchg.i8 %p1, 18, 90 [seq_cst, seq_cst]
    %c1_bad_old, %c1_bad_ok = atomic_cmpxchg.i8 %p1, 153, 255 [seq_cst, seq_cst]
    %p2 = ptr_add.i32 %buf, 2
    %old2 = atomic_rmw.xor.i16 %p2, 3855 [seq_cst]
    %c2_old, %c2_ok = atomic_cmpxchg.i16 %p2, 2828, 13124 [seq_cst, seq_cst]
    %after_sub = load.i32 %buf, align 4
    %p4 = ptr_add.i32 %buf, 4
    atomic_store.i32 100, %p4 [seq_cst]
    %o4 = atomic_rmw.add.i32 %p4, 55 [seq_cst]
    %o4s = atomic_rmw.sub.i32 %p4, 15 [seq_cst]
    %c4_old, %c4_ok = atomic_cmpxchg.i32 %p4, 140, 222 [seq_cst, seq_cst]
    %l4 = atomic_load.i32 %p4 [seq_cst]
    %p8 = ptr_add.i32 %buf, 8
    atomic_store.i64 1152921504606846977, %p8 [seq_cst]
    %o8 = atomic_rmw.add.i64 %p8, 2305843009213693954 [seq_cst]
    %c8_old, %c8_ok = atomic_cmpxchg.i64 %p8, 3458764513820540931, 8608480567731124087 [seq_cst, seq_cst]
    %l8 = atomic_load.i64 %p8 [seq_cst]
    fence [seq_cst]
    %a0 = zext.i32 %old1
    %a1 = zext.i32 %c1_old
    %a2 = zext.i32 %c1_ok
    %a3 = zext.i32 %c1_bad_old
    %a4 = zext.i32 %c1_bad_ok
    %a5 = zext.i32 %old2
    %a6 = zext.i32 %c2_old
    %a7 = zext.i32 %c2_ok
    %a8 = zext.i32 %c4_ok
    %a9 = zext.i32 %c8_ok
    %l8t = trunc.i32 %l8
    %o8t = trunc.i32 %o8
    %c8t = trunc.i32 %c8_old
    %r0 = xor.i32 %after_sub, %l8t
    %r1 = xor.i32 %r0, %o8t
    %r2 = xor.i32 %r1, %c8t
    %r3 = add.i32 %r2, %a0
    %r4 = add.i32 %r3, %a1
    %r5 = add.i32 %r4, %a2
    %r6 = add.i32 %r5, %a3
    %r7 = add.i32 %r6, %a4
    %r8 = add.i32 %r7, %a5
    %r9 = add.i32 %r8, %a6
    %r10 = add.i32 %r9, %a7
    %r11 = add.i32 %r10, %o4
    %r12 = add.i32 %r11, %o4s
    %r13 = add.i32 %r12, %c4_old
    %r14 = add.i32 %r13, %a8
    %r15 = add.i32 %r14, %l4
    %res = add.i32 %r15, %a9
    ret %res
.endproc

.proc @test_tls () : i32, nounwind
entry:
    %p0 = addr @tls_init
    %p1 = addr @tls_zero
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %nv = add.i32 %v0, 42
    store.i32 %nv, %p1, align 4
    %v2 = load.i32 %p1, align 4
    %r = xor.i32 %v1, %v2
    ret %r
.endproc

.proc @test_fcmp_all (%a: f64, %b: f64) : i32, nounwind
entry:
    %c0 = fcmp_oeq.f64 %a, %b
    %c1 = fcmp_one.f64 %a, %b
    %c2 = fcmp_olt.f64 %a, %b
    %c3 = fcmp_ole.f64 %a, %b
    %c4 = fcmp_ogt.f64 %a, %b
    %c5 = fcmp_oge.f64 %a, %b
    %c6 = fcmp_ueq.f64 %a, %b
    %c7 = fcmp_une.f64 %a, %b
    %c8 = fcmp_ult.f64 %a, %b
    %c9 = fcmp_ule.f64 %a, %b
    %c10 = fcmp_ugt.f64 %a, %b
    %c11 = fcmp_uge.f64 %a, %b
    %z0 = zext.i32 %c0
    %z1t = zext.i32 %c1
    %z1 = shl.i32 %z1t, 1
    %m0 = or.i32 %z0, %z1
    %z2 = zext.i32 %c2
    %s2 = shl.i32 %z2, 2
    %m1 = or.i32 %m0, %s2
    %z3 = zext.i32 %c3
    %s3 = shl.i32 %z3, 3
    %m2 = or.i32 %m1, %s3
    %z4 = zext.i32 %c4
    %s4 = shl.i32 %z4, 4
    %m3 = or.i32 %m2, %s4
    %z5 = zext.i32 %c5
    %s5 = shl.i32 %z5, 5
    %m4 = or.i32 %m3, %s5
    %z6 = zext.i32 %c6
    %s6 = shl.i32 %z6, 6
    %m5 = or.i32 %m4, %s6
    %z7 = zext.i32 %c7
    %s7 = shl.i32 %z7, 7
    %m6 = or.i32 %m5, %s7
    %z8 = zext.i32 %c8
    %s8 = shl.i32 %z8, 8
    %m7 = or.i32 %m6, %s8
    %z9 = zext.i32 %c9
    %s9 = shl.i32 %z9, 9
    %m8 = or.i32 %m7, %s9
    %z10 = zext.i32 %c10
    %s10 = shl.i32 %z10, 10
    %m9 = or.i32 %m8, %s10
    %z11 = zext.i32 %c11
    %s11 = shl.i32 %z11, 11
    %m10 = or.i32 %m9, %s11
    ret %m10
.endproc

.proc @throw_helper (%do_throw: i32) : i32
entry:
    %nz = cmp_ne.i32 %do_throw, 0
    br %nz, do_t, ok
do_t:
    %e = addr @exn_tok
    resume %e
ok:
    ret 777
.endproc

.proc @test_exc_preserve (%g1: i32, %g2: i32, %g3: i32) : i32, nounwind
entry:
    invoke @throw_helper(1), then normal(ret), unwind caught(exn)
normal (%v: i32):
    ret %v
caught (%exn: ptr):
    %ev = load.i32 %exn, align 4
    %s0 = add.i32 %g1, %g2
    %s1 = add.i32 %s0, %g3
    %s2 = add.i32 %s1, %ev
    ret %s2
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r0 = call @test_atomics()
    %r1 = call @test_tls()
    %nan = fdiv.f64 0.0, 0.0
    %f0 = call @test_fcmp_all(1.5, 2.5)
    %f1 = call @test_fcmp_all(3.0, 3.0)
    %f2 = call @test_fcmp_all(%nan, 1.0)
    %e0 = call @test_exc_preserve(1000, 2000, 3000)
    %fe = add.i32 %f0, %f1
    %fe2 = add.i32 %fe, %f2
    %t0 = xor.i32 %r0, %r1
    %t1 = add.i32 %t0, %fe2
    %t2 = add.i32 %t1, %e0
    %rc = and.i32 %t2, 127
    ret %rc
.endproc
