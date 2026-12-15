; Regression test for core backend fixes:
;   1. Over-aligned static stack slots (align 32/64/128) dynamically aligned on x86-64, ARM64, Wasm32
;   2. Over-aligned static stack slots combined with alloca_dyn + calls + incoming stack args
;   3. x86-64 post-RA CISC fold must not treat allocatable xmm13 as a dead scratch register
;   4. x86-64 CISC load folding must not sink non-atomic loads across atomic_load
; EXPECT_RET: 42

.proc @sink_ptr (%p: ptr, %v: i32) : i32, cc "c", noinline
entry:
    store.i32 %v, %p, align 4
    %r = load.i32 %p, align 4
    %r2 = add.i32 %r, 1
    ret %r2
.endproc

.proc @check_overalign_static (%a0: i32, %a1: i32, %a2: i32, %a3: i32, %a4: i32, %a5: i32, %a6: i32, %a7: i32, %a8: i32, %a9: i32) : i32, cc "c", noinline
entry:
    %p32  = alloca.ptr 32, align 32
    %p64  = alloca.ptr 64, align 64
    %p128 = alloca.ptr 128, align 128

    %i32  = ptrtoint.iptr %p32
    %i64  = ptrtoint.iptr %p64
    %i128 = ptrtoint.iptr %p128

    %m32  = and.iptr %i32, 31
    %m64  = and.iptr %i64, 63
    %m128 = and.iptr %i128, 127

    %ok32  = cmp_eq.iptr %m32, 0
    %ok64  = cmp_eq.iptr %m64, 0
    %ok128 = cmp_eq.iptr %m128, 0

    %r1 = call @sink_ptr(%p32, 10)
    %r2 = call @sink_ptr(%p64, 20)
    %r3 = call @sink_ptr(%p128, 30)

    %v32  = load.i32 %p32, align 4
    %v64  = load.i32 %p64, align 4
    %v128 = load.i32 %p128, align 4

    %s01 = add.i32 %a0, %a1
    %s23 = add.i32 %a2, %a3
    %s45 = add.i32 %a4, %a5
    %s67 = add.i32 %a6, %a7
    %s89 = add.i32 %a8, %a9
    %sa  = add.i32 %s01, %s23
    %sb  = add.i32 %s45, %s67
    %sc  = add.i32 %sa, %sb
    %sum = add.i32 %sc, %s89

    %vsum = add.i32 %v32, %v64
    %vsum2 = add.i32 %vsum, %v128
    %rsum = add.i32 %r1, %r2
    %rsum2 = add.i32 %rsum, %r3

    %c1 = cmp_eq.i32 %sum, 55
    %c2 = cmp_eq.i32 %vsum2, 60
    %c3 = cmp_eq.i32 %rsum2, 63

    %t0 = and.i8 %ok32, %ok64
    %t1 = and.i8 %t0, %ok128
    %t2 = and.i8 %t1, %c1
    %t3 = and.i8 %t2, %c2
    %t4 = and.i8 %t3, %c3
    %res = zext.i32 %t4
    ret %res
.endproc

.proc @perturb_and_call (%depth: i32) : i32, cc "c", noinline
entry:
    %pad = alloca.ptr 16, align 16
    store.i32 %depth, %pad, align 4
    %ok = call @check_overalign_static(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)
    %ok_b = cmp_eq.i32 %ok, 1
    br %ok_b, next, fail

next:
    %done = cmp_le_s.i32 %depth, 0
    br %done, pass, rec

rec:
    %d1 = sub.i32 %depth, 1
    %sub = call @perturb_and_call(%d1)
    %pv = load.i32 %pad, align 4
    %pv_ok = cmp_eq.i32 %pv, %depth
    %pv_i = zext.i32 %pv_ok
    %both = and.i32 %sub, %pv_i
    ret %both

pass:
    ret 1

fail:
    ret 0
.endproc

.proc @check_overalign_with_dyn (%n: iptr) : i32, cc "c", noinline
entry:
    %s64 = alloca.ptr 64, align 64
    store.i32 777, %s64, align 4

    %sp = stacksave
    %d = alloca_dyn %n, align 32
    %di = ptrtoint.iptr %d
    %dm = and.iptr %di, 31
    %dok = cmp_eq.iptr %dm, 0

    %r = call @sink_ptr(%d, 99)
    %sv = load.i32 %s64, align 4
    stackrestore %sp

    %si = ptrtoint.iptr %s64
    %sm = and.iptr %si, 63
    %sok = cmp_eq.iptr %sm, 0

    %c1 = cmp_eq.i32 %sv, 777
    %c2 = cmp_eq.i32 %r, 100
    %a0 = and.i8 %dok, %sok
    %a1 = and.i8 %a0, %c1
    %a2 = and.i8 %a1, %c2
    %res = zext.i32 %a2
    ret %res
.endproc

.proc @check_xmm13_pressure (%p: ptr) : f64, cc "c", noinline
entry:
    %p0  = ptr_add.iptr %p, 0
    %p1  = ptr_add.iptr %p, 8
    %p2  = ptr_add.iptr %p, 16
    %p3  = ptr_add.iptr %p, 24
    %p4  = ptr_add.iptr %p, 32
    %p5  = ptr_add.iptr %p, 40
    %p6  = ptr_add.iptr %p, 48
    %p7  = ptr_add.iptr %p, 56
    %p8  = ptr_add.iptr %p, 64
    %p9  = ptr_add.iptr %p, 72
    %p10 = ptr_add.iptr %p, 80
    %p11 = ptr_add.iptr %p, 88
    %p12 = ptr_add.iptr %p, 96
    %p13 = ptr_add.iptr %p, 104

    %v0  = load.f64 %p0, align 8
    %v1  = load.f64 %p1, align 8
    %v2  = load.f64 %p2, align 8
    %v3  = load.f64 %p3, align 8
    %v4  = load.f64 %p4, align 8
    %v5  = load.f64 %p5, align 8
    %v6  = load.f64 %p6, align 8
    %v7  = load.f64 %p7, align 8
    %v8  = load.f64 %p8, align 8
    %v9  = load.f64 %p9, align 8
    %v10 = load.f64 %p10, align 8
    %v11 = load.f64 %p11, align 8
    %v12 = load.f64 %p12, align 8
    %v13 = load.f64 %p13, align 8

    %a0  = fadd.f64 %v0, %v13
    %a1  = fadd.f64 %v1, %v12
    %a2  = fadd.f64 %v2, %v11
    %a3  = fadd.f64 %v3, %v10
    %a4  = fadd.f64 %v4, %v9
    %a5  = fadd.f64 %v5, %v8
    %a6  = fadd.f64 %v6, %v7

    ; Second use of v13 after an independent add so xmm13 must stay live!
    %b0  = fadd.f64 %a0, %a1
    %b1  = fadd.f64 %a2, %a3
    %b2  = fadd.f64 %a4, %a5
    %b3  = fadd.f64 %b0, %b1
    %b4  = fadd.f64 %b2, %a6
    %b5  = fadd.f64 %b3, %b4
    %fin = fadd.f64 %b5, %v13
    ret %fin
.endproc

.proc @check_load_before_atomic (%p: ptr, %flag: ptr) : i32, cc "c", noinline
entry:
    %x = load.i32 %p, align 4
    %f = atomic_load.i32 %flag [acquire]
    %s = add.i32 %x, %f
    ret %s
.endproc

.proc @check_overalign_dyn_pressure (%n: iptr, %seed: i64) : i32, cc "c", noinline
entry:
    %s64 = alloca.ptr 64, align 64
    %sp  = stacksave
    %d   = alloca_dyn %n, align 32

    ; 30 live i64 values across calls force multi-operand GP spills on both x86-64 and ARM64
    ; alongside an align-64 static slot and dynamic alloca (slot_base_via_spill).
    %x0  = add.i64 %seed, 1
    %x1  = add.i64 %seed, 2
    %x2  = add.i64 %seed, 3
    %x3  = add.i64 %seed, 4
    %x4  = add.i64 %seed, 5
    %x5  = add.i64 %seed, 6
    %x6  = add.i64 %seed, 7
    %x7  = add.i64 %seed, 8
    %x8  = add.i64 %seed, 9
    %x9  = add.i64 %seed, 10
    %x10 = add.i64 %seed, 11
    %x11 = add.i64 %seed, 12
    %x12 = add.i64 %seed, 13
    %x13 = add.i64 %seed, 14
    %x14 = add.i64 %seed, 15
    %x15 = add.i64 %seed, 16
    %x16 = add.i64 %seed, 17
    %x17 = add.i64 %seed, 18
    %x18 = add.i64 %seed, 19
    %x19 = add.i64 %seed, 20
    %x20 = add.i64 %seed, 21
    %x21 = add.i64 %seed, 22
    %x22 = add.i64 %seed, 23
    %x23 = add.i64 %seed, 24
    %x24 = add.i64 %seed, 25
    %x25 = add.i64 %seed, 26
    %x26 = add.i64 %seed, 27
    %x27 = add.i64 %seed, 28
    %x28 = add.i64 %seed, 29
    %x29 = add.i64 %seed, 30

    %r1 = call @sink_ptr(%s64, 555)
    %r2 = call @sink_ptr(%d, 333)
    %sv = load.i32 %s64, align 4

    %p0  = add.i64 %x0,  %x29
    %p1  = add.i64 %x1,  %x28
    %p2  = add.i64 %x2,  %x27
    %p3  = add.i64 %x3,  %x26
    %p4  = add.i64 %x4,  %x25
    %p5  = add.i64 %x5,  %x24
    %p6  = add.i64 %x6,  %x23
    %p7  = add.i64 %x7,  %x22
    %p8  = add.i64 %x8,  %x21
    %p9  = add.i64 %x9,  %x20
    %p10 = add.i64 %x10, %x19
    %p11 = add.i64 %x11, %x18
    %p12 = add.i64 %x12, %x17
    %p13 = add.i64 %x13, %x16
    %p14 = add.i64 %x14, %x15

    %q0 = add.i64 %p0, %p1
    %q1 = add.i64 %p2, %p3
    %q2 = add.i64 %p4, %p5
    %q3 = add.i64 %p6, %p7
    %q4 = add.i64 %p8, %p9
    %q5 = add.i64 %p10, %p11
    %q6 = add.i64 %p12, %p13
    %t0 = add.i64 %q0, %q1
    %t1 = add.i64 %q2, %q3
    %t2 = add.i64 %q4, %q5
    %t3 = add.i64 %q6, %p14
    %u0 = add.i64 %t0, %t1
    %u1 = add.i64 %t2, %t3
    %sum = add.i64 %u0, %u1

    %di  = ptrtoint.iptr %d
    %dm  = and.iptr %di, 31
    %dok = cmp_eq.iptr %dm, 0
    stackrestore %sp

    %si  = ptrtoint.iptr %s64
    %sm  = and.iptr %si, 63
    %sok = cmp_eq.iptr %sm, 0

    %c1 = cmp_eq.i64 %sum, 765
    %c2 = cmp_eq.i32 %sv, 555
    %c3 = cmp_eq.i32 %r1, 556
    %c4 = cmp_eq.i32 %r2, 334

    %ok0 = and.i8 %dok, %sok
    %ok1 = and.i8 %ok0, %c1
    %ok2 = and.i8 %ok1, %c2
    %ok3 = and.i8 %ok2, %c3
    %ok4 = and.i8 %ok3, %c4
    %res = zext.i32 %ok4
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %ok1 = call @perturb_and_call(5)
    %c1  = cmp_eq.i32 %ok1, 1
    br %c1, test2, fail1

test2:
    %n64 = const.iptr 48
    %ok2 = call @check_overalign_with_dyn(%n64)
    %c2  = cmp_eq.i32 %ok2, 1
    br %c2, test3, fail2

test3:
    %arr = alloca.ptr 112, align 8
    %q0  = ptr_add.iptr %arr, 0
    %q1  = ptr_add.iptr %arr, 8
    %q2  = ptr_add.iptr %arr, 16
    %q3  = ptr_add.iptr %arr, 24
    %q4  = ptr_add.iptr %arr, 32
    %q5  = ptr_add.iptr %arr, 40
    %q6  = ptr_add.iptr %arr, 48
    %q7  = ptr_add.iptr %arr, 56
    %q8  = ptr_add.iptr %arr, 64
    %q9  = ptr_add.iptr %arr, 72
    %q10 = ptr_add.iptr %arr, 80
    %q11 = ptr_add.iptr %arr, 88
    %q12 = ptr_add.iptr %arr, 96
    %q13 = ptr_add.iptr %arr, 104
    store.f64 1.0,  %q0,  align 8
    store.f64 2.0,  %q1,  align 8
    store.f64 3.0,  %q2,  align 8
    store.f64 4.0,  %q3,  align 8
    store.f64 5.0,  %q4,  align 8
    store.f64 6.0,  %q5,  align 8
    store.f64 7.0,  %q6,  align 8
    store.f64 8.0,  %q7,  align 8
    store.f64 9.0,  %q8,  align 8
    store.f64 10.0, %q9,  align 8
    store.f64 11.0, %q10, align 8
    store.f64 12.0, %q11, align 8
    store.f64 13.0, %q12, align 8
    store.f64 14.0, %q13, align 8
    ; sum(1..14) + 14 = 105 + 14 = 119.0
    %fsum = call @check_xmm13_pressure(%arr)
    %isum = fptosi.i32 %fsum
    %c3   = cmp_eq.i32 %isum, 119
    br %c3, test4, fail3

test4:
    %cell = alloca.ptr 8, align 4
    %p0   = ptr_add.iptr %cell, 0
    %p1   = ptr_add.iptr %cell, 4
    store.i32 17, %p0, align 4
    atomic_store.i32 25, %p1 [release]
    %ans = call @check_load_before_atomic(%p0, %p1)
    %c4  = cmp_eq.i32 %ans, 42
    br %c4, test5, fail4

test5:
    %n80  = const.iptr 80
    %ok5  = call @check_overalign_dyn_pressure(%n80, 10)
    %c5   = cmp_eq.i32 %ok5, 1
    br %c5, pass, fail5

pass:
    ret 42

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
.endproc
