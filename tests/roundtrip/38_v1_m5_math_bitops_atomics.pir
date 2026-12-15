; Roundtrip test for PIR v1.0 V1-M5: universal math, bitops, saturating,
; volatile mem intrinsics, extended atomic_rmw, and i128 atomics.

.proc @test_int (%a: i32, %b: i32) : i32
entry:
    %n0 = neg.i32 %a
    %n1 = not.i32 %n0
    %n2 = abs.i32 %n1
    %n3 = min_s.i32 %n2, %b
    %n4 = min_u.i32 %n3, %a
    %n5 = max_s.i32 %n4, %b
    %n6 = max_u.i32 %n5, %a
    %n7 = add_sat_s.i32 %n6, %b
    %n8 = add_sat_u.i32 %n7, %b
    %n9 = sub_sat_s.i32 %n8, %a
    %n10 = sub_sat_u.i32 %n9, %a
    %n11 = rotl.i32 %n10, 5
    %n12 = rotr.i32 %n11, %b
    %n13 = bitrev.i32 %n12
    ret %n13
.endproc

.proc @test_fp (%x: f64, %y: f64, %z: f64, %h: f16) : f64
entry:
    %f0 = fabs.f64 %x
    %f1 = fmin.f64 %f0, %y
    %f2 = fmax.f64 %f1, %z
    %f3 = fsqrt.f64 %f2
    %f4 = fma.f64 %f3, %y, %z
    %f5 = floor.f64 %f4
    %f6 = ceil.f64 %f5
    %f7 = ftrunc.f64 %f6
    %f8 = round.f64 %f7
    %h0 = fabs.f16 %h
    %h1 = fsqrt.f16 %h0
    %he = fpext.f64 %h1
    %r = fadd.f64 %f8, %he
    ret %r
.endproc

.proc @test_vec (%v: v4i32, %w: v4i32, %fv: v4f32) : v4i32
entry:
    %a = neg.v4i32 %v
    %b = not.v4i32 %a
    %c = add_sat_s.v4i32 %b, %w
    %d = fabs.v4f32 %fv
    %e = fptosi.v4i32 %d
    %r = min_s.v4i32 %c, %e
    ret %r
.endproc

.proc @test_vol_and_atomics (%p: ptr, %q: ptr, %p128: ptr, %v: i32, %v128: i128) : i32
entry:
    memcpy %p, %q, 16, align 4 [volatile]
    memmove %p, %q, 16, align 4 [volatile]
    memset %p, 85, 16, align 4 [volatile]
    %r0 = atomic_rmw.nand.i32 %p, %v [seq_cst]
    %r1 = atomic_rmw.min_s.i32 %p, %r0 [acq_rel]
    %r2 = atomic_rmw.min_u.i32 %p, %r1 [acquire]
    %r3 = atomic_rmw.max_s.i32 %p, %r2 [release]
    %r4 = atomic_rmw.max_u.i32 %p, %r3 [relaxed]
    %l128 = atomic_load.i128 %p128 [seq_cst]
    atomic_store.i128 %v128, %p128 [seq_cst]
    %a128 = atomic_rmw.add.i128 %p128, %l128 [seq_cst]
    %o128, %ok = atomic_cmpxchg.i128 %p128, %a128, %v128 [seq_cst, acquire]
    %lo = trunc.i32 %o128
    %ok32 = zext.i32 %ok
    %s0 = add.i32 %r4, %lo
    %s1 = add.i32 %s0, %ok32
    ret %s1
.endproc
