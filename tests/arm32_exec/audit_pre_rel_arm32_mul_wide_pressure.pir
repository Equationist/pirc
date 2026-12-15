; Pre-release regression test for ARM32:
;   1. mul_wide_s / mul_wide_u with only high word used (dlo == dhi) under heavy
;      register pressure (ensuring smull/umull never emits UNPREDICTABLE RdLo == RdHi).
;   2. Indexed halfword load/store (MI_T2_LD_IDX / MI_T2_ST_IDX) under high register pressure.
;   3. 64-bit add/sub with carry/borrow (ADDS+ADC / SUBS+SBC).

.target "armv7-unknown-eabihf"

.type @Arr8i16, array, 8, i16

.proc @mul_wide_hi_pressure (%a: i32, %b: i32, %c: i32, %d: i32) : i32, cc "c", nounwind, noinline
entry:
    %v0 = add.i32 %a, 111
    %v1 = add.i32 %b, 222
    %v2 = add.i32 %c, 333
    %v3 = add.i32 %d, 444
    %v4 = xor.i32 %v0, %v2
    %v5 = xor.i32 %v1, %v3
    %v6 = add.i32 %v0, %v1
    %v7 = add.i32 %v2, %v3
    %v8 = sub.i32 %v6, %v4
    %v9 = sub.i32 %v7, %v5
    %v10 = add.i32 %v8, %v0
    %v11 = add.i32 %v9, %v1
    ; High-word-only wide multiplies under heavy live-value pressure (dlo == dhi):
    %lo0, %hi0 = mul_wide_s.i32 %v0, %v1
    %lo1, %hi1 = mul_wide_u.i32 %v2, %v3
    %lo2, %hi2 = mul_wide_s.i32 %v4, %v5
    %lo3, %hi3 = mul_wide_u.i32 %v6, %v7
    %lo4, %hi4 = mul_wide_s.i32 %v8, %v9
    %lo5, %hi5 = mul_wide_u.i32 %v10, %v11
    %s0 = xor.i32 %hi0, %hi1
    %s1 = xor.i32 %hi2, %hi3
    %s2 = xor.i32 %hi4, %hi5
    %s3 = add.i32 %s0, %s1
    %s4 = add.i32 %s3, %s2
    %k0 = add.i32 %v0, %v1
    %k1 = add.i32 %v2, %v3
    %k2 = add.i32 %v4, %v5
    %k3 = add.i32 %v6, %v7
    %k4 = add.i32 %v8, %v9
    %k5 = add.i32 %v10, %v11
    %kt0 = add.i32 %k0, %k1
    %kt1 = add.i32 %k2, %k3
    %kt2 = add.i32 %k4, %k5
    %kt3 = add.i32 %kt0, %kt1
    %kt4 = add.i32 %kt3, %kt2
    %res = xor.i32 %s4, %kt4
    ret %res
.endproc

.proc @idx_hw_and_i64_carry (%base: ptr, %idx: i32, %x: i64, %y: i64) : i64, cc "c", nounwind, noinline
entry:
    %sh = shl.i32 %idx, 1
    %p = ptr_add.i32 %base, %sh
    store.i16 12345, %p, align 2
    %hv = load.i16 %p, align 2
    %hz = zext.i64 %hv
    %sum = add.i64 %x, %y
    %dif = sub.i64 %sum, %hz
    %c1 = add.i64 %dif, 1
    %c2 = sub.i64 %c1, 2
    ret %c2
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @mul_wide_hi_pressure(1000000, -2000000, 3000000, 4000000)
    %r2 = call @mul_wide_hi_pressure(-1234567, 7654321, -999999, 888888)
    %buf = alloca @Arr8i16, align 4
    %x = const.i64 8589934591
    %y = const.i64 4294967297
    %r3 = call @idx_hw_and_i64_carry(%buf, 3, %x, %y)
    ; x + y - 12345 + 1 - 2 = 12884901888 - 12346 = 12884889542
    %ok3 = cmp_eq.i64 %r3, 12884889542
    br %ok3, chk_mix, fail1
chk_mix:
    %mix = xor.i32 %r1, %r2
    %nz = cmp_ne.i32 %mix, 0
    br %nz, ok, fail2
ok:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
.endproc
