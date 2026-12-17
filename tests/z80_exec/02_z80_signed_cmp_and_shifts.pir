; Comprehensive Z80 signed/unsigned comparison boundary & shift test.
; Exercises all 6 comparison classes at 8-bit and 16-bit overflow boundaries
; (-32768, -1, 0, 1, 32767, 65535; -128, -1, 0, 1, 127, 255) plus const & var shifts.
.target "z80-unknown-elf"

.proc @cmp16_all (%a: i16, %b: i16) : i16, nounwind
entry:
    %eq = cmp_eq.i16 %a, %b
    %ne = cmp_ne.i16 %a, %b
    %lts = cmp_lt_s.i16 %a, %b
    %les = cmp_le_s.i16 %a, %b
    %gts = cmp_gt_s.i16 %a, %b
    %ges = cmp_ge_s.i16 %a, %b
    %ltu = cmp_lt_u.i16 %a, %b
    %leu = cmp_le_u.i16 %a, %b
    %gtu = cmp_gt_u.i16 %a, %b
    %geu = cmp_ge_u.i16 %a, %b
    %b0 = zext.i16 %eq
    %e1 = zext.i16 %ne
    %b1 = shl.i16 %e1, 1
    %r0 = or.i16 %b0, %b1
    %e2 = zext.i16 %lts
    %s2 = shl.i16 %e2, 2
    %r1 = or.i16 %r0, %s2
    %e3 = zext.i16 %les
    %s3 = shl.i16 %e3, 3
    %r2 = or.i16 %r1, %s3
    %e4 = zext.i16 %gts
    %s4 = shl.i16 %e4, 4
    %r3 = or.i16 %r2, %s4
    %e5 = zext.i16 %ges
    %s5 = shl.i16 %e5, 5
    %r4 = or.i16 %r3, %s5
    %e6 = zext.i16 %ltu
    %s6 = shl.i16 %e6, 6
    %r5 = or.i16 %r4, %s6
    %e7 = zext.i16 %leu
    %s7 = shl.i16 %e7, 7
    %r6 = or.i16 %r5, %s7
    %e8 = zext.i16 %gtu
    %s8 = shl.i16 %e8, 8
    %r7 = or.i16 %r6, %s8
    %e9 = zext.i16 %geu
    %s9 = shl.i16 %e9, 9
    %r8 = or.i16 %r7, %s9
    ret %r8
.endproc

.proc @cmp8_all (%a: i8, %b: i8) : i16, nounwind
entry:
    %eq = cmp_eq.i8 %a, %b
    %lts = cmp_lt_s.i8 %a, %b
    %ges = cmp_ge_s.i8 %a, %b
    %ltu = cmp_lt_u.i8 %a, %b
    %gtu = cmp_gt_u.i8 %a, %b
    %e0 = zext.i16 %eq
    %e1 = zext.i16 %lts
    %s1 = shl.i16 %e1, 1
    %r0 = or.i16 %e0, %s1
    %e2 = zext.i16 %ges
    %s2 = shl.i16 %e2, 2
    %r1 = or.i16 %r0, %s2
    %e3 = zext.i16 %ltu
    %s3 = shl.i16 %e3, 3
    %r2 = or.i16 %r1, %s3
    %e4 = zext.i16 %gtu
    %s4 = shl.i16 %e4, 4
    %r3 = or.i16 %r2, %s4
    ret %r3
.endproc

.proc @test_shifts (%x: i16, %n: i16) : i16, nounwind
entry:
    %a = shl.i16 %x, 1
    %b = shl.i16 %x, 7
    %c = shl.i16 %x, 8
    %d = shl.i16 %x, 13
    %e = shr.i16 %x, 1
    %f = shr.i16 %x, 5
    %g = shr.i16 %x, 8
    %h = shr.i16 %x, 15
    %i = sar.i16 %x, 1
    %j = sar.i16 %x, 6
    %k = sar.i16 %x, 8
    %l = sar.i16 %x, 15
    %v1 = shl.i16 %x, %n
    %v2 = shr.i16 %x, %n
    %v3 = sar.i16 %x, %n
    %t0 = xor.i16 %a, %b
    %t1 = xor.i16 %t0, %c
    %t2 = xor.i16 %t1, %d
    %t3 = xor.i16 %t2, %e
    %t4 = xor.i16 %t3, %f
    %t5 = xor.i16 %t4, %g
    %t6 = xor.i16 %t5, %h
    %t7 = xor.i16 %t6, %i
    %t8 = xor.i16 %t7, %j
    %t9 = xor.i16 %t8, %k
    %t10 = xor.i16 %t9, %l
    %t11 = xor.i16 %t10, %v1
    %t12 = xor.i16 %t11, %v2
    %t13 = xor.i16 %t12, %v3
    ret %t13
.endproc

.proc export @main () : i16, cc "c", nounwind
entry:
    ; Signed overflow boundary pairs for 16-bit
    %c0 = call @cmp16_all(-32768, 32767)
    %c1 = call @cmp16_all(32767, -32768)
    %c2 = call @cmp16_all(-32768, 1)
    %c3 = call @cmp16_all(32767, -1)
    %c4 = call @cmp16_all(-1, 0)
    %c5 = call @cmp16_all(0, -32768)
    %c6 = call @cmp16_all(-32768, -32768)
    ; 8-bit signed overflow boundary pairs
    %d0 = call @cmp8_all(-128, 127)
    %d1 = call @cmp8_all(127, -128)
    %d2 = call @cmp8_all(-1, 0)
    %d3 = call @cmp8_all(-128, 1)
    ; Constant & variable shifts on negative and positive values
    %s0 = call @test_shifts(-21845, 0)
    %s1 = call @test_shifts(-21845, 5)
    %s2 = call @test_shifts(13579, 11)
    ; Combine all results into a deterministic checksum mod 251
    %x0 = xor.i16 %c0, %c1
    %x1 = add.i16 %x0, %c2
    %x2 = xor.i16 %x1, %c3
    %x3 = add.i16 %x2, %c4
    %x4 = xor.i16 %x3, %c5
    %x5 = add.i16 %x4, %c6
    %x6 = xor.i16 %x5, %d0
    %x7 = add.i16 %x6, %d1
    %x8 = xor.i16 %x7, %d2
    %x9 = add.i16 %x8, %d3
    %x10 = xor.i16 %x9, %s0
    %x11 = add.i16 %x10, %s1
    %x12 = xor.i16 %x11, %s2
    %res = rem_u.i16 %x12, 251
    ret %res
.endproc
