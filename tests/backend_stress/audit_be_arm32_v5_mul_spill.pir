; EXPECT_RET: 0
; Regression test for Bugs 2 & 3: ARM32 pre-ARMv6 MI_T2_MUL/MI_T2_MLA
; (rd == rn == rm) and pre-ARMv7 MI_T2_BITOP (ctz) scratch (r12/r11) clobbers
; under high register pressure (14+ live i32s triggering intra-block spill cache
; and post-RA scheduling).
.target "aarch64-apple-darwin"

.proc @mul_ctz_pressure (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %v0  = add.i32 %a, 1
    %v1  = add.i32 %a, 2
    %v2  = add.i32 %a, 3
    %v3  = add.i32 %a, 4
    %v4  = add.i32 %a, 5
    %v5  = add.i32 %a, 6
    %v6  = add.i32 %a, 7
    %v7  = add.i32 %a, 8
    %v8  = add.i32 %b, 10
    %v9  = add.i32 %b, 11
    %v10 = add.i32 %b, 12
    %v11 = add.i32 %b, 13
    %v12 = add.i32 %b, 14
    %v13 = add.i32 %b, 15

    ; Dead-input in-place squares/MLA (encourages rd == rn == rm)
    %t0   = add.i32 %v0, %v8
    %t0sq = mul.i32 %t0, %t0
    %t1   = add.i32 %v1, %v9
    %t1m  = mul.i32 %t1, %t1
    %t1sq = add.i32 %t1m, %v2

    ; Additional squares, MLA, and ctz while all v0..v13 remain live across spills
    %sq0  = mul.i32 %v0, %v0
    %tz0  = ctz.i32 %v2
    %sq1  = mul.i32 %v1, %v1
    %tz1  = ctz.i32 %v11
    %sq2  = mul.i32 %v2, %v2
    %m4   = mul.i32 %v4, %v4
    %mla1 = add.i32 %m4, %v5
    %tz2  = ctz.i32 %v6
    %sq3  = mul.i32 %v12, %v12
    %m13  = mul.i32 %v13, %v13
    %mla2 = add.i32 %m13, %v10

    ; Use all 14 live values after the mul/mla/ctz instructions
    %s01 = add.i32 %v0, %v1
    %s23 = add.i32 %v2, %v3
    %s45 = add.i32 %v4, %v5
    %s67 = add.i32 %v6, %v7
    %s89 = add.i32 %v8, %v9
    %sab = add.i32 %v10, %v11
    %scd = add.i32 %v12, %v13

    %u0  = add.i32 %s01, %s23
    %u1  = add.i32 %s45, %s67
    %u2  = add.i32 %s89, %sab
    %u3  = add.i32 %u0, %u1
    %u4  = add.i32 %u2, %scd
    %vsum = add.i32 %u3, %u4

    %r0 = add.i32 %sq0, %sq1
    %r1 = add.i32 %sq2, %mla1
    %r2 = add.i32 %sq3, %mla2
    %r3 = add.i32 %t0sq, %t1sq
    %tz = add.i32 %tz0, %tz1
    %tza = add.i32 %tz, %tz2

    %p0 = add.i32 %vsum, %r0
    %p1 = add.i32 %r1, %r2
    %p2 = add.i32 %r3, %tza
    %p3 = add.i32 %p0, %p1
    %res = add.i32 %p3, %p2
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @mul_ctz_pressure(5, 3)
    %ok = cmp_eq.i32 %r, 1876
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
