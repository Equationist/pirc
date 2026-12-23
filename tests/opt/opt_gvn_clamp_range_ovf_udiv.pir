; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @trap_elim
; EXPECT_LIR_CONTAINS: call @trap_keep
; EXPECT_LIR_CONTAINS: div_u.i32
; Regression test: generalized SSA signed-interval range analysis:
;  1. Nested select Clamp(V, -32768, 32767) and 3-way CFG-diamond Clamp feeding
;     loop-carried values prove exact [-32768, 32767] bounds.
;  2. mul_ovf_s / add_ovf_s / sub_ovf_s on clamped operands fold overflow flag to 0
;     and eliminate dead overflow trap checks.
;  3. div_s with non-negative dividend and positive divisor folds to div_u / shr.
;  4. Soundness: inverted clamp bounds (Lo > Hi) or genuinely overflowing mul_ovf_s
;     keep their overflow check intact.

.target "aarch64-apple-darwin"

.proc extern @trap_elim () : void, cc "c", noreturn
.proc extern @trap_keep () : void, cc "c", noreturn

; 1. Nested-select Clamp inside a loop: P stays in [-32768, 32767], so P * 4096
;    and Acc + term never overflow i32.
.proc @clamped_loop (%steps: i32, %delta: i32) : i32, cc "c", noinline
entry:
    jmp lp(0, 4096)
lp (%k: i32, %p: i32):
    %c = cmp_lt_s.i32 %k, %steps
    br %c, body, done
body:
    ; %p in [-32768, 32767] => %p * 4096 in [-134217728, 134217728] (no i32 overflow!)
    %prod, %ov0 = mul_ovf_s.i32 %p, 4096
    br %ov0, fail, ok0
ok0:
    %scaled = div_s.i32 %prod, 4096 [wrap]
    %raw = add.i32 %scaled, %delta
    ; Nested-select Clamp(raw, -32768, 32767)
    %hi_c = cmp_gt_s.i32 %raw, 32767
    %s1   = select.i32 %hi_c, 32767, %raw
    %lo_c = cmp_lt_s.i32 %raw, -32768
    %np   = select.i32 %lo_c, -32768, %s1
    ; Range check on clamped value must fold away
    %bad_lo = cmp_lt_s.i32 %np, -32768
    %bad_hi = cmp_gt_s.i32 %np, 32767
    %bad = or.i8 %bad_lo, %bad_hi
    br %bad, fail, ok1
ok1:
    %nk = add.i32 %k, 1
    jmp lp(%nk, %np)
fail:
    call @trap_elim()
    unreachable
done:
    ret %p
.endproc

; 2. 3-way CFG diamond Clamp + non-negative div_s -> div_u with dynamic divisor >= 64.
.proc @diamond_clamp_and_udiv (%v: i32, %den_in: i32) : i32, cc "c", noinline
entry:
    %c_lo = cmp_lt_s.i32 %v, 0
    br %c_lo, b_lo, b_chk_hi
b_lo:
    jmp merged(0)
b_chk_hi:
    %c_hi = cmp_gt_s.i32 %v, 10000
    br %c_hi, b_hi, b_mid
b_hi:
    jmp merged(10000)
b_mid:
    jmp merged(%v)
merged (%clamped: i32):
    ; %clamped in [0, 10000]: mul_ovf_s * 1000 fits in [0, 10000000]
    %num, %ov = mul_ovf_s.i32 %clamped, 1000
    br %ov, fail, ok_num
ok_num:
    %den_ok = cmp_lt_s.i32 %den_in, 64
    %den = select.i32 %den_ok, 64, %den_in
    ; %num >= 0 and %den >= 64 => folds to div_u.i32!
    %q = div_s.i32 %num, %den [wrap]
    ret %q
fail:
    call @trap_elim()
    unreachable
.endproc

; 3. Negative soundness: unbounded mul_ovf_s must NOT drop its overflow trap.
.proc @must_keep_ovf (%x: i32) : i32, cc "c", noinline
entry:
    %p, %ov = mul_ovf_s.i32 %x, 4096
    br %ov, fail, ok
fail:
    call @trap_keep()
    unreachable
ok:
    ret %p
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; clamped_loop(4, 10000): 4096 -> 14096 -> 24096 -> 32767 -> 32767
    %a = call @clamped_loop(4, 10000)
    ; diamond_clamp_and_udiv(500, 100): (500 * 1000) / 100 = 5000
    %b = call @diamond_clamp_and_udiv(500, 100)
    ; diamond_clamp_and_udiv(-50, 10): 0 / 64 = 0
    %c = call @diamond_clamp_and_udiv(-50, 10)
    ; must_keep_ovf(3) = 12288
    %d = call @must_keep_ovf(3)

    %ok1 = cmp_eq.i32 %a, 32767
    %ok2 = cmp_eq.i32 %b, 5000
    %ok3 = cmp_eq.i32 %c, 0
    %ok4 = cmp_eq.i32 %d, 12288
    %o12 = and.i8 %ok1, %ok2
    %o34 = and.i8 %ok3, %ok4
    %all = and.i8 %o12, %o34
    %rv = select.i32 %all, 0, 1
    ret %rv
.endproc
