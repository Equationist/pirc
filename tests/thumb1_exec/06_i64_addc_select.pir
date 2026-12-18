.target "thumbv6m-none-eabi"

; Regression test for Thumb-1 Peephole 5 mis-fusing 6-operand 64-bit ADDC64/SUBC64
; (MI_T2_ADD / MI_T2_SUB with aux_id == 6) with a following MI_T2_SELECT / MI_T2_CMP_SELECT.

.proc @euclid_mod_i64 (%a: i64, %b: i64) : i64, nounwind, noinline
entry:
    %r = rem_s.i64 %a, %b
    %neg = cmp_lt_s.i64 %r, 0
    %adj = add.i64 %r, %b
    %res = select.i64 %neg, %adj, %r
    ret %res
.endproc

.proc @euclid_mod_i64_trunc (%a: i64, %b: i64) : i32, nounwind, noinline
entry:
    %r = rem_s.i64 %a, %b
    %neg = cmp_lt_s.i64 %r, 0
    %adj = add.i64 %r, %b
    %res = select.i64 %neg, %adj, %r
    %hi = shr.i64 %res, 32
    %lo32 = trunc.i32 %res
    %hi32 = trunc.i32 %hi
    %mix = xor.i32 %lo32, %hi32
    ret %mix
.endproc

.proc @cond_add_i64_tf (%c: i32, %x: i64, %y: i64) : i64, nounwind, noinline
entry:
    %b = cmp_ne.i32 %c, 0
    %sum = add.i64 %x, %y
    %res = select.i64 %b, %sum, %x
    ret %res
.endproc

.proc @cond_add_i64_ft (%c: i32, %x: i64, %y: i64) : i64, nounwind, noinline
entry:
    %b = cmp_ne.i32 %c, 0
    %sum = add.i64 %x, %y
    %res = select.i64 %b, %x, %sum
    ret %res
.endproc

.proc @cond_sub_i64_tf (%c: i32, %x: i64, %y: i64) : i64, nounwind, noinline
entry:
    %b = cmp_ne.i32 %c, 0
    %diff = sub.i64 %x, %y
    %res = select.i64 %b, %diff, %x
    ret %res
.endproc

.proc @cond_sub_i64_ft (%c: i32, %x: i64, %y: i64) : i64, nounwind, noinline
entry:
    %b = cmp_ne.i32 %c, 0
    %diff = sub.i64 %x, %y
    %res = select.i64 %b, %x, %diff
    ret %res
.endproc

.proc @cond_add_i64_imm (%c: i32, %x: i64) : i64, nounwind, noinline
entry:
    %b = cmp_ne.i32 %c, 0
    %sum = add.i64 %x, 5
    %res = select.i64 %b, %sum, %x
    ret %res
.endproc

.proc @cond_sub_i64_imm (%c: i32, %x: i64) : i64, nounwind, noinline
entry:
    %b = cmp_ne.i32 %c, 0
    %diff = sub.i64 %x, 5
    %res = select.i64 %b, %diff, %x
    ret %res
.endproc

; Ensure 32-bit predicated ALU + select still works cleanly
.proc @cond_alu_i32 (%c: i32, %x: i32, %y: i32) : i32, nounwind, noinline
entry:
    %b = cmp_ne.i32 %c, 0
    %a = add.i32 %x, %y
    %s1 = select.i32 %b, %a, %x
    %d = sub.i32 %s1, %y
    %s2 = select.i32 %b, %s1, %d
    %xr = xor.i32 %s2, %y
    %s3 = select.i32 %b, %xr, %s2
    ret %s3
.endproc

.proc export @main () : i32
entry:
    ; 1. Euclidean mod: -17 mod 5 == 3 (low-word carry from -2 + 5)
    %m1 = call @euclid_mod_i64(-17: i64, 5: i64)
    %ok1 = cmp_eq.i64 %m1, 3
    br %ok1, t2, fail(1)
t2:
    ; 2. Euclidean mod: 17 mod 5 == 2 (condition false)
    %m2 = call @euclid_mod_i64(17: i64, 5: i64)
    %ok2 = cmp_eq.i64 %m2, 2
    br %ok2, t3, fail(2)
t3:
    ; 3. Euclidean mod with 64-bit divisor & high-word carry
    ; -5000000003 % 5000000000 = -3 -> -3 + 5000000000 = 4999999997
    %m3 = call @euclid_mod_i64(-5000000003: i64, 5000000000: i64)
    %ok3 = cmp_eq.i64 %m3, 4999999997
    br %ok3, t4, fail(3)
t4:
    ; 4. cond_add_i64_tf true with carry across 32-bit boundary:
    ; 0x00000001_FFFFFFFF (8589934591) + 5 = 0x00000002_00000004 (8589934596)
    %a1 = call @cond_add_i64_tf(1: i32, 8589934591: i64, 5: i64)
    %ok4 = cmp_eq.i64 %a1, 8589934596
    br %ok4, t5, fail(4)
t5:
    ; 5. cond_add_i64_tf false: unchanged
    %a2 = call @cond_add_i64_tf(0: i32, 8589934591: i64, 5: i64)
    %ok5 = cmp_eq.i64 %a2, 8589934591
    br %ok5, t6, fail(5)
t6:
    ; 6. cond_add_i64_ft false (takes sum) with negative -> positive carry
    %a3 = call @cond_add_i64_ft(0: i32, -2: i64, 5: i64)
    %ok6 = cmp_eq.i64 %a3, 3
    br %ok6, t7, fail(6)
t7:
    ; 7. cond_sub_i64_tf true with borrow across 32-bit boundary:
    ; 0x00000002_00000002 (8589934594) - 5 = 0x00000001_FFFFFFFD (8589934589)
    %s1 = call @cond_sub_i64_tf(1: i32, 8589934594: i64, 5: i64)
    %ok7 = cmp_eq.i64 %s1, 8589934589
    br %ok7, t8, fail(7)
t8:
    ; 8. cond_sub_i64_ft false (takes diff) with borrow into negative: 2 - 5 = -3
    %s2 = call @cond_sub_i64_ft(0: i32, 2: i64, 5: i64)
    %ok8 = cmp_eq.i64 %s2, -3
    br %ok8, t9, fail(8)
t9:
    ; 9. cond_add_i64_imm true with carry: 4294967294 (0xFFFFFFFE) + 5 = 4294967299 (0x100000003)
    %i1 = call @cond_add_i64_imm(1: i32, 4294967294: i64)
    %ok9 = cmp_eq.i64 %i1, 4294967299
    br %ok9, t10, fail(9)
t10:
    ; 10. cond_sub_i64_imm true with borrow: 4294967298 (0x100000002) - 5 = 4294967293 (0xFFFFFFFD)
    %i2 = call @cond_sub_i64_imm(1: i32, 4294967298: i64)
    %ok10 = cmp_eq.i64 %i2, 4294967293
    br %ok10, t11, fail(10)
t11:
    ; 11. 32-bit predicated ALU + select
    %u1 = call @cond_alu_i32(1: i32, 100: i32, 7: i32)
    ; b=1 -> s1=107, s2=107, s3=107^7=108
    %ok11 = cmp_eq.i32 %u1, 108
    br %ok11, t12, fail(11)
t12:
    %u2 = call @cond_alu_i32(0: i32, 100: i32, 7: i32)
    ; b=0 -> s1=100, s2=93, s3=93
    %ok12 = cmp_eq.i32 %u2, 93
    br %ok12, t13, fail(12)
t13:
    ; 13. Euclidean mod inside i32-returning proc (-17 mod 5 == 3, hi=0 -> 3^0=3)
    %et1 = call @euclid_mod_i64_trunc(-17: i64, 5: i64)
    %ok13 = cmp_eq.i32 %et1, 3
    br %ok13, t14, fail(13)
t14:
    ; 14. Euclidean mod inside i32-returning proc with high word:
    ; -5000000003 mod 5000000000 = 4999999997 = 0x1_2A05F1FD -> 0x2A05F1FD ^ 1 = 0x2A05F1FC (705032700)
    %et2 = call @euclid_mod_i64_trunc(-5000000003: i64, 5000000000: i64)
    %ok14 = cmp_eq.i32 %et2, 705032700
    br %ok14, ok, fail(14)
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc
