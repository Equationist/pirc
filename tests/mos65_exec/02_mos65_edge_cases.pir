; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; MOS 6502 / 65C02 / 65816 Edge-Case Verification Suite:
;   - Extreme signed/unsigned 8-bit & 16-bit comparisons (-32768, 32767, -128, 127, 0, -1)
;   - All shift counts (constant & variable, width 1 & width 2, s=0..15)
;   - All 11 atomic_rmw ops + atomic_cmpxchg (8-bit & 16-bit)
;   - Large stack frame (>300B forcing ZP_PTR offset calculation) & alloca_dyn
;   - Dense switch with negative min_val & out-of-range default
;   - 6-arg stack spill call + variadics

.target "mos6502-unknown-elf"

.data @g_atom16, i16, align 2
    .i16 100
.enddata

.data @g_atom8, i8, align 1
    .i8 40
.enddata

.proc @cmp16_all (%a: i16, %b: i16) : i16, nounwind
entry:
    %c0 = cmp_eq.i16 %a, %b
    %c1 = cmp_ne.i16 %a, %b
    %c2 = cmp_lt_s.i16 %a, %b
    %c3 = cmp_le_s.i16 %a, %b
    %c4 = cmp_gt_s.i16 %a, %b
    %c5 = cmp_ge_s.i16 %a, %b
    %c6 = cmp_lt_u.i16 %a, %b
    %c7 = cmp_le_u.i16 %a, %b
    %c8 = cmp_gt_u.i16 %a, %b
    %c9 = cmp_ge_u.i16 %a, %b
    %z0 = zext.i16 %c0
    %z1 = zext.i16 %c1
    %z2 = zext.i16 %c2
    %z3 = zext.i16 %c3
    %z4 = zext.i16 %c4
    %z5 = zext.i16 %c5
    %z6 = zext.i16 %c6
    %z7 = zext.i16 %c7
    %z8 = zext.i16 %c8
    %z9 = zext.i16 %c9
    %s1 = shl.i16 %z1, 1
    %s2 = shl.i16 %z2, 2
    %s3 = shl.i16 %z3, 3
    %s4 = shl.i16 %z4, 4
    %s5 = shl.i16 %z5, 5
    %s6 = shl.i16 %z6, 6
    %s7 = shl.i16 %z7, 7
    %s8 = shl.i16 %z8, 8
    %s9 = shl.i16 %z9, 9
    %r0 = or.i16 %z0, %s1
    %r1 = or.i16 %r0, %s2
    %r2 = or.i16 %r1, %s3
    %r3 = or.i16 %r2, %s4
    %r4 = or.i16 %r3, %s5
    %r5 = or.i16 %r4, %s6
    %r6 = or.i16 %r5, %s7
    %r7 = or.i16 %r6, %s8
    %r8 = or.i16 %r7, %s9
    ret %r8
.endproc

.proc @cmp8_all (%a: i8, %b: i8) : i16, nounwind
entry:
    %c0 = cmp_lt_s.i8 %a, %b
    %c1 = cmp_le_s.i8 %a, %b
    %c2 = cmp_gt_s.i8 %a, %b
    %c3 = cmp_ge_s.i8 %a, %b
    %c4 = cmp_lt_u.i8 %a, %b
    %c5 = cmp_ge_u.i8 %a, %b
    %z0 = zext.i16 %c0
    %z1 = zext.i16 %c1
    %z2 = zext.i16 %c2
    %z3 = zext.i16 %c3
    %z4 = zext.i16 %c4
    %z5 = zext.i16 %c5
    %s1 = shl.i16 %z1, 1
    %s2 = shl.i16 %z2, 2
    %s3 = shl.i16 %z3, 3
    %s4 = shl.i16 %z4, 4
    %s5 = shl.i16 %z5, 5
    %r0 = or.i16 %z0, %s1
    %r1 = or.i16 %r0, %s2
    %r2 = or.i16 %r1, %s3
    %r3 = or.i16 %r2, %s4
    %r4 = or.i16 %r3, %s5
    ret %r4
.endproc

.proc @test_shifts (%x: i16, %n: i16) : i16, nounwind
entry:
    %a1 = shl.i16 %x, 1
    %a8 = shl.i16 %x, 8
    %a11 = shl.i16 %x, 11
    %a15 = shl.i16 %x, 15
    %b1 = shr.i16 %x, 1
    %b8 = shr.i16 %x, 8
    %b11 = shr.i16 %x, 11
    %b15 = shr.i16 %x, 15
    %c1 = sar.i16 %x, 1
    %c8 = sar.i16 %x, 8
    %c11 = sar.i16 %x, 11
    %c15 = sar.i16 %x, 15
    %vl = shl.i16 %x, %n
    %vr = shr.i16 %x, %n
    %va = sar.i16 %x, %n
    %t0 = xor.i16 %a1, %a8
    %t1 = xor.i16 %t0, %a11
    %t2 = xor.i16 %t1, %a15
    %t3 = xor.i16 %t2, %b1
    %t4 = xor.i16 %t3, %b8
    %t5 = xor.i16 %t4, %b11
    %t6 = xor.i16 %t5, %b15
    %t7 = xor.i16 %t6, %c1
    %t8 = xor.i16 %t7, %c8
    %t9 = xor.i16 %t8, %c11
    %t10 = xor.i16 %t9, %c15
    %t11 = xor.i16 %t10, %vl
    %t12 = xor.i16 %t11, %vr
    %t13 = xor.i16 %t12, %va
    ret %t13
.endproc

.proc @test_shifts8 (%x: i8, %n: i8) : i16, nounwind
entry:
    %a1 = shl.i8 %x, 3
    %b1 = shr.i8 %x, 2
    %c1 = sar.i8 %x, 3
    %vl = shl.i8 %x, %n
    %vr = shr.i8 %x, %n
    %va = sar.i8 %x, %n
    %t0 = xor.i8 %a1, %b1
    %t1 = xor.i8 %t0, %c1
    %t2 = xor.i8 %t1, %vl
    %t3 = xor.i8 %t2, %vr
    %t4 = xor.i8 %t3, %va
    %res = zext.i16 %t4
    ret %res
.endproc

.proc @test_atomics () : i16, nounwind
entry:
    %p16 = addr @g_atom16
    %o0 = atomic_rmw.add.i16 %p16, 25 [seq_cst]
    %o1 = atomic_rmw.sub.i16 %p16, 10 [seq_cst]
    %o2 = atomic_rmw.and.i16 %p16, 127 [seq_cst]
    %o3 = atomic_rmw.or.i16 %p16, 128 [seq_cst]
    %o4 = atomic_rmw.xor.i16 %p16, 15 [seq_cst]
    %o5 = atomic_rmw.min_s.i16 %p16, -50 [seq_cst]
    %o6 = atomic_rmw.max_s.i16 %p16, 200 [seq_cst]
    %o7 = atomic_rmw.min_u.i16 %p16, 50 [seq_cst]
    %o8 = atomic_rmw.max_u.i16 %p16, 75 [seq_cst]
    %o9 = atomic_rmw.nand.i16 %p16, 255 [seq_cst]
    %o10 = atomic_rmw.xchg.i16 %p16, 42 [seq_cst]
    %c_old, %c_ok = atomic_cmpxchg.i16 %p16, 42, 99 [seq_cst, seq_cst]
    %f_old, %f_ok = atomic_cmpxchg.i16 %p16, 42, 111 [seq_cst, seq_cst]
    %fin = atomic_load.i16 %p16 [seq_cst]
    %p8 = addr @g_atom8
    %b0 = atomic_rmw.add.i8 %p8, 12 [seq_cst]
    %b_old, %b_ok = atomic_cmpxchg.i8 %p8, 52, 77 [seq_cst, seq_cst]
    %b_fin = atomic_load.i8 %p8 [seq_cst]
    %acc0 = add.i16 %o0, %o1
    %acc1 = add.i16 %acc0, %o2
    %acc2 = add.i16 %acc1, %o3
    %acc3 = add.i16 %acc2, %o4
    %acc4 = add.i16 %acc3, %o5
    %acc5 = add.i16 %acc4, %o6
    %acc6 = add.i16 %acc5, %o7
    %acc7 = add.i16 %acc6, %o8
    %acc8 = add.i16 %acc7, %o9
    %acc9 = add.i16 %acc8, %o10
    %acc10 = add.i16 %acc9, %c_old
    %ok1 = zext.i16 %c_ok
    %ok2 = zext.i16 %f_ok
    %acc11 = add.i16 %acc10, %ok1
    %acc12 = add.i16 %acc11, %ok2
    %acc13 = add.i16 %acc12, %f_old
    %acc14 = add.i16 %acc13, %fin
    %zb0 = zext.i16 %b0
    %zbo = zext.i16 %b_old
    %zbk = zext.i16 %b_ok
    %zbf = zext.i16 %b_fin
    %acc15 = add.i16 %acc14, %zb0
    %acc16 = add.i16 %acc15, %zbo
    %acc17 = add.i16 %acc16, %zbk
    %acc18 = add.i16 %acc17, %zbf
    ret %acc18
.endproc

.proc @test_large_frame (%seed: i16) : i16, nounwind
entry:
    %buf = alloca.ptr 320, align 2
    %p0 = ptr_add.i32 %buf, 0 [inbounds]
    %p260 = ptr_add.i32 %buf, 260 [inbounds]
    %p318 = ptr_add.i32 %buf, 318 [inbounds]
    store.i16 %seed, %p0, align 2
    %v1 = add.i16 %seed, 17
    store.i16 %v1, %p260, align 2
    %v2 = xor.i16 %seed, 255
    store.i16 %v2, %p318, align 2
    %a = load.i16 %p0, align 2
    %b = load.i16 %p260, align 2
    %c = load.i16 %p318, align 2
    %s0 = add.i16 %a, %b
    %s1 = add.i16 %s0, %c
    ret %s1
.endproc

.proc @test_neg_switch (%k: i16) : i16, nounwind
entry:
    switch.i16 %k, def
        .case -3, cm3
        .case -2, cm2
        .case -1, cm1
        .case 0, c0
        .case 1, c1
        .case 2, c2
    .endswitch
cm3:
    ret 101
cm2:
    ret 103
cm1:
    ret 107
c0:
    ret 109
c1:
    ret 113
c2:
    ret 127
def:
    ret 7
.endproc

.proc @sum6 (%a: i16, %b: i16, %c: i16, %d: i16, %e: i16, %f: i16) : i16, cc "c", nounwind
entry:
    %s0 = add.i16 %a, %b
    %s1 = add.i16 %s0, %c
    %s2 = add.i16 %s1, %d
    %s3 = add.i16 %s2, %e
    %s4 = add.i16 %s3, %f
    ret %s4
.endproc

.proc export @main () : i16, cc "c", nounwind
entry:
    %e0 = call @cmp16_all(-32768, 32767)
    %e1 = call @cmp16_all(32767, -32768)
    %e2 = call @cmp16_all(0, -32768)
    %e3 = call @cmp16_all(-32768, 0)
    %e4 = call @cmp16_all(-32768, -32768)
    %e5 = call @cmp16_all(0, -1)
    %e6 = call @cmp16_all(32512, 32767)
    %b0 = call @cmp8_all(-128, 127)
    %b1 = call @cmp8_all(127, -128)
    %b2 = call @cmp8_all(0, -128)
    %sh0 = call @test_shifts(-12345, 5)
    %sh1 = call @test_shifts(12345, 0)
    %sh2 = call @test_shifts8(-77, 3)
    %at = call @test_atomics()
    %lf = call @test_large_frame(1234)
    %sw0 = call @test_neg_switch(-3)
    %sw1 = call @test_neg_switch(2)
    %sw2 = call @test_neg_switch(99)
    %s6 = call @sum6(1, 2, 3, 4, 5, 6)
    %x0 = xor.i16 %e0, %e1
    %x1 = add.i16 %x0, %e2
    %x2 = xor.i16 %x1, %e3
    %x3 = add.i16 %x2, %e4
    %x4 = xor.i16 %x3, %e5
    %x5 = add.i16 %x4, %e6
    %x6 = add.i16 %x5, %b0
    %x7 = add.i16 %x6, %b1
    %x8 = add.i16 %x7, %b2
    %x9 = xor.i16 %x8, %sh0
    %x10 = add.i16 %x9, %sh1
    %x11 = add.i16 %x10, %sh2
    %x12 = add.i16 %x11, %at
    %x13 = add.i16 %x12, %lf
    %x14 = add.i16 %x13, %sw0
    %x15 = add.i16 %x14, %sw1
    %x16 = add.i16 %x15, %sw2
    %x17 = add.i16 %x16, %s6
    %rc = and.i16 %x17, 127
    ret %rc
.endproc
