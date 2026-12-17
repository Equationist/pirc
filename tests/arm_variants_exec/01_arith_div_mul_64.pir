; ARM Variants Exec Test 01: 32-bit/64-bit arithmetic, mul/mla/mls, mul_wide, div/rem CSE

.proc @mul_pressure (%a: i32, %b: i32, %c: i32, %d: i32) : i32, nounwind
entry:
    ; Exercise Rd == Rm / register pressure for ARMv4T/v5TE mul/mla and mls vs mul+sub
    %p1 = mul.i32 %a, %b
    %p2 = mul.i32 %b, %c
    %p3 = mul.i32 %c, %d
    %p4 = mul.i32 %a, %a
    %m1 = sub.i32 %d, %p1
    %m2 = add.i32 %m1, %p2
    %m3 = sub.i32 %m2, %p3
    %m4 = add.i32 %m3, %p4
    %sq = mul.i32 %m4, %m4
    %res = add.i32 %sq, %m4
    ret %res
.endproc

.proc @div_rem_cse (%x: i32, %y: i32) : i32, nounwind
entry:
    ; Signed and unsigned div+rem pairs (tests intra-block CSE on !has_hw_div & sdiv/udiv on v8m)
    %qs = div_s.i32 %x, %y
    %rs = rem_s.i32 %x, %y
    %chk1 = mul.i32 %qs, %y
    %chk2 = add.i32 %chk1, %rs
    %ok1 = cmp_eq.i32 %chk2, %x
    br %ok1, u_div, fail(1)
u_div:
    %ux = xor.i32 %x, -1094795586
    %uy = or.i32 %y, 1
    %qu = div_u.i32 %ux, %uy
    %ru = rem_u.i32 %ux, %uy
    %uc1 = mul.i32 %qu, %uy
    %uc2 = add.i32 %uc1, %ru
    %ok2 = cmp_eq.i32 %uc2, %ux
    br %ok2, c_div, fail(2)
c_div:
    ; Constant divisors + wrap MIN/-1
    %qc = div_s.i32 %x, 7 [wrap]
    %rc = rem_s.i32 %x, 7 [wrap]
    %cc1 = mul.i32 %qc, 7
    %cc2 = add.i32 %cc1, %rc
    %ok3 = cmp_eq.i32 %cc2, %x
    br %ok3, min_div, fail(3)
min_div:
    %mn = const.i32 -2147483648
    %m1 = const.i32 -1
    %qw = div_s.i32 %mn, %m1 [wrap]
    %rw = rem_s.i32 %mn, %m1 [wrap]
    %ok4 = cmp_eq.i32 %qw, %mn
    br %ok4, min_rem, fail(4)
min_rem:
    %ok5 = cmp_eq.i32 %rw, 0
    br %ok5, ok, fail(5)
ok:
    %acc1 = add.i32 %qs, %rs
    %acc2 = add.i32 %acc1, %qu
    %acc3 = add.i32 %acc2, %ru
    ret %acc3
fail (%code: i32):
    ret %code
.endproc

.proc @math_64 (%a: i64, %b: i64) : i64, nounwind
entry:
    %s = add.i64 %a, %b
    %d = sub.i64 %a, %b
    %p = mul.i64 %s, %d
    %sh1 = shl.i64 %p, 5
    %sh2 = shr.i64 %sh1, 3
    %sh3 = sar.i64 %d, 4
    %q = div_s.i64 %a, 13 [wrap]
    %r = rem_s.i64 %a, 13 [wrap]
    %uq = div_u.i64 %b, 17
    %ur = rem_u.i64 %b, 17
    %t1 = xor.i64 %sh2, %sh3
    %t2 = add.i64 %t1, %q
    %t3 = add.i64 %t2, %r
    %t4 = add.i64 %t3, %uq
    %t5 = add.i64 %t4, %ur
    ret %t5
.endproc

.proc @mul_wide_check (%a: i32, %b: i32) : i32, nounwind
entry:
    %ulo, %uhi = mul_wide_u.i32 %a, %b
    %slo, %shi = mul_wide_s.i32 %a, -12345
    %r1 = xor.i32 %ulo, %uhi
    %r2 = xor.i32 %slo, %shi
    %r3 = add.i32 %r1, %r2
    ret %r3
.endproc

.proc export @main () : i32, cc "c"
entry:
    %m1 = call @mul_pressure(7, -13, 29, 41)
    %m2 = call @mul_pressure(-101, 203, -307, 409)
    %d1 = call @div_rem_cse(-1234567, 97)
    %d2 = call @div_rem_cse(9876543, -53)
    %w1 = call @mul_wide_check(305419896, -2023406815)
    %x64 = call @math_64(1234567890123, -98765432109)
    %xlo = trunc.i32 %x64
    %xhi64 = shr.i64 %x64, 32
    %xhi = trunc.i32 %xhi64
    %s1 = xor.i32 %m1, %m2
    %s2 = xor.i32 %s1, %d1
    %s3 = xor.i32 %s2, %d2
    %s4 = xor.i32 %s3, %w1
    %s5 = xor.i32 %s4, %xlo
    %s6 = xor.i32 %s5, %xhi
    ; Verify exact deterministic checksum against interpreter
    %chk = and.i32 %s6, 255
    %c0 = cmp_ne.i32 %s6, 0
    br %c0, done, fail
done:
    ; Return low 7 bits (deterministic non-zero check against interp)
    %out = and.i32 %chk, 127
    ret %out
fail:
    ret 126
.endproc
