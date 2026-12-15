.target "armv7-unknown-eabihf"

.type @Hfa4f, struct
    .field f32
    .field f32
    .field f32
    .field f32
.endtype
.type @Hfa2d, struct
    .field f64
    .field f64
.endtype
.type @Big20, struct
    .field i32
    .field i32
    .field i32
    .field i32
    .field i32
.endtype

.tls @tls_init, i32, align 4
    .i32 287454020
.enddata
.tls @tls_zero, i32, align 4
    .zero
.enddata
.data @exn_tok, i32, align 4
    .i32 22136
.enddata

.proc @test_bitops_and_div (%a: i32, %b: i32) : i32, nounwind
entry:
    %lz = clz.i32 1048576
    %tz = ctz.i32 1048576
    %pc = popcnt.i32 4042282410
    %bs = bswap.i32 305419896
    %lo, %hi = mul_wide_u.i32 %a, %b
    %slo, %shi = mul_wide_s.i32 %a, -17
    %q = div_s.i32 %a, 7 [wrap]
    %r = rem_u.i32 %b, 13
    %t0 = xor.i32 %lo, %hi
    %t1 = xor.i32 %t0, %slo
    %t2 = xor.i32 %t1, %shi
    %t3 = add.i32 %t2, %q
    %t4 = add.i32 %t3, %r
    %t5 = add.i32 %t4, %lz
    %t6 = add.i32 %t5, %tz
    %t7 = add.i32 %t6, %pc
    %t8 = xor.i32 %t7, %bs
    ret %t8
.endproc

.proc @test_vfp_and_tls (%fa: f32, %db: f64) : i32, nounwind
entry:
    %da = fpext.f64 %fa
    %sum = fadd.f64 %da, %db
    %sq = fdiv.f64 %sum, 2.5
    %iv = fptosi.i32 %sq
    %p0 = addr @tls_init
    %p1 = addr @tls_zero
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %nv = add.i32 %v0, 33
    store.i32 %nv, %p1, align 4
    %v2 = load.i32 %p1, align 4
    %t = xor.i32 %v1, %v2
    %r = add.i32 %t, %iv
    ret %r
.endproc

.proc @test_switch (%k: i32) : i32, nounwind
entry:
    switch.i32 %k, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
    .endswitch
c0:
    ret 13
c1:
    ret 29
c2:
    ret 47
c3:
    ret 61
c4:
    ret 79
c5:
    ret 97
def:
    ret -5
.endproc

.proc @throw_fn () : i32
entry:
    %e = addr @exn_tok
    resume %e
.endproc

.proc @test_exc (%x: i32, %y: i32) : i32, nounwind
entry:
    invoke @throw_fn(), then ok(ret), unwind caught(exn)
ok (%v: i32):
    ret %v
caught (%ex: ptr):
    %ev = load.i32 %ex, align 4
    %s0 = add.i32 %x, %y
    %s1 = add.i32 %s0, %ev
    ret %s1
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r0 = call @test_bitops_and_div(-123456, 78901)
    %r1 = call @test_vfp_and_tls(9.0, 16.0)
    %s0 = call @test_switch(3)
    %s1 = call @test_switch(99)
    %r2 = add.i32 %s0, %s1
    %r3 = call @test_exc(100, 200)
    %buf = alloca.ptr 16, align 8
    atomic_store.i32 50, %buf [seq_cst]
    %oa = atomic_rmw.add.i32 %buf, 25 [seq_cst]
    %co, %cok = atomic_cmpxchg.i32 %buf, 75, 111 [seq_cst, seq_cst]
    %la = atomic_load.i32 %buf [seq_cst]
    %a0 = add.i32 %oa, %co
    %a1 = add.i32 %a0, %la
    %a2 = zext.i32 %cok
    %a3 = add.i32 %a1, %a2
    %m0 = xor.i32 %r0, %r1
    %m1 = add.i32 %m0, %r2
    %m2 = add.i32 %m1, %r3
    %m3 = add.i32 %m2, %a3
    %rc = and.i32 %m3, 127
    ret %rc
.endproc
