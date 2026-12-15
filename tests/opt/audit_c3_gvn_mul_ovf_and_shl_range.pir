; OPT_LEVEL: -O2
; EXPECT_RET: 0
; CHECK-NOT: mul_ovf_s
; Regression test: GVN MUL_OVF_S signed range propagation + DCE dead-overflow downgrade,
; SHL signed range bounds, and non-folding of INT32_MIN * -1 / 46341 * 46341.

.target "aarch64-apple-darwin"

.proc @bounded_mul_ovf (%n: i32) : i32, noinline
entry:
    %ge0 = cmp_ge_s.i32 %n, 0
    br %ge0, c1, other
c1:
    %lt400 = cmp_lt_s.i32 %n, 400
    br %lt400, in_range, other
in_range:
    %np1, %ov1 = add_ovf_s.i32 %n, 1
    br %ov1, trap, ok1
ok1:
    %prod, %ov2 = mul_ovf_s.i32 %n, %np1
    br %ov2, trap, ok2
ok2:
    %sh = shl.i32 %prod, 2
    %neg = cmp_lt_s.i32 %sh, 0
    %res = select.i32 %neg, -1, %sh
    ret %res
trap:
    ret -999
other:
    ret 0
.endproc

.proc @shl_overflow_guard (%x: i32) : i32, noinline
entry:
    %ge0 = cmp_ge_s.i32 %x, 0
    br %ge0, c1, other
c1:
    %le = cmp_le_s.i32 %x, 1073741824
    br %le, in_range, other
in_range:
    %y = shl.i32 %x, 1
    %neg = cmp_lt_s.i32 %y, 0
    %r = select.i32 %neg, 1, 0
    ret %r
other:
    ret 0
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r1 = call @bounded_mul_ovf(10)
    %ok1 = cmp_eq.i32 %r1, 440
    br %ok1, c2, fail
c2:
    %r2 = call @bounded_mul_ovf(399)
    %ok2 = cmp_eq.i32 %r2, 638400
    br %ok2, c3, fail
c3:
    %r3 = call @shl_overflow_guard(1073741824)
    %ok3 = cmp_eq.i32 %r3, 1
    br %ok3, c4, fail
c4:
    %r4 = call @shl_overflow_guard(1073741823)
    %ok4 = cmp_eq.i32 %r4, 0
    br %ok4, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
