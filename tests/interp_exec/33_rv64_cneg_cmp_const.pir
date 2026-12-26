; Regression test: rv64_recompute_uses must not drop operand use counts of scalar
; conditional-negate SELECT fused with CMP (is_fusion_root == 17u) by matching the
; RVV vector .vx/.vi handler (also root == 17u) without checking PIR_TYPE_VECTOR.
; Dropping uses caused Pass 2c to delete PIR_OP_CONST operands of the fused CMP
; (e.g. `if (ch == 'W') lon = -lon;` in 11_nmea_at_base64), leaving uninitialized regs.
; EXPECT_RET: 0

.proc export @cneg_cmp_const_i32 (%ch: i32, %v: i32) : i32, cc "c", nounwind, noinline
entry:
    %k = const.i32 87
    %c = cmp_eq.i32 %ch, %k
    %nv = sub.i32 0, %v
    %r = select.i32 %c, %nv, %v
    ret %r
.endproc

.proc export @cneg_cmp_const_ne_i32 (%ch: i32, %v: i32) : i32, cc "c", nounwind, noinline
entry:
    %k = const.i32 83
    %c = cmp_ne.i32 %ch, %k
    %nv = sub.i32 0, %v
    %r = select.i32 %c, %v, %nv
    ret %r
.endproc

.proc export @cneg_cmp_const_i64 (%ch: i64, %v: i64) : i64, cc "c", nounwind, noinline
entry:
    %k = const.i64 1000
    %c = cmp_eq.i64 %ch, %k
    %nv = sub.i64 0, %v
    %r = select.i64 %c, %nv, %v
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = call @cneg_cmp_const_i32(87, 630337)
    %ok_a = cmp_eq.i32 %a, -630337
    br %ok_a, chk_b, fail1
chk_b:
    %b = call @cneg_cmp_const_i32(69, 123456)
    %ok_b = cmp_eq.i32 %b, 123456
    br %ok_b, chk_c, fail2
chk_c:
    %c = call @cneg_cmp_const_ne_i32(83, 480703)
    %ok_c = cmp_eq.i32 %c, -480703
    br %ok_c, chk_d, fail3
chk_d:
    %d = call @cneg_cmp_const_ne_i32(78, 654321)
    %ok_d = cmp_eq.i32 %d, 654321
    br %ok_d, chk_e, fail4
chk_e:
    %e = call @cneg_cmp_const_i64(1000, 5000000000)
    %ok_e = cmp_eq.i64 %e, -5000000000
    br %ok_e, chk_f, fail5
chk_f:
    %f = call @cneg_cmp_const_i64(999, 7000000000)
    %ok_f = cmp_eq.i64 %f, 7000000000
    br %ok_f, pass, fail6
pass:
    ret 0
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
fail6:
    ret 6
.endproc
