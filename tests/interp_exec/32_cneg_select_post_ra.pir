; Regression test: post-RA self-move elimination in pir_mir_post_ra_opt must NOT
; delete RISC-V 5-operand conditional-negate pseudo-moves (MI_RV32_MV / MI_RV64_MV
; with aux_id=1 and ops[0] == ops[1]) lowered from select(cond, -x, x) or diamond
; if-conversion of `if (cond) x = -x`.
; EXPECT_RET: 0

.proc @cneg_diamond_i32 (%quad: i32, %v: i32) : i32, cc "c", nounwind, noinline
entry:
    %c = cmp_ge_s.i32 %quad, 2
    br %c, do_neg, done(%v)
do_neg:
    %nv = sub.i32 0, %v
    jmp done(%nv)
done (%res: i32):
    ret %res
.endproc

.proc @cneg_select_i32 (%flag: i32, %v: i32) : i32, cc "c", nounwind, noinline
entry:
    %c1 = cmp_ne.i32 %flag, 0
    %nv = sub.i32 0, %v
    %r1 = select.i32 %c1, %nv, %v
    %c2 = cmp_eq.i32 %flag, 2
    %nr1 = sub.i32 0, %r1
    %r2 = select.i32 %c2, %r1, %nr1
    ret %r2
.endproc

.proc @cneg_diamond_i64 (%flag: i64, %v: i64) : i64, cc "c", nounwind, noinline
entry:
    %c = cmp_gt_s.i64 %flag, 1
    br %c, do_neg, done(%v)
do_neg:
    %nv = sub.i64 0, %v
    jmp done(%nv)
done (%res: i64):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; cneg_diamond_i32(2, 100) == -100, cneg_diamond_i32(1, 100) == 100
    %a = call @cneg_diamond_i32(2, 100)
    %ok_a = cmp_eq.i32 %a, -100
    br %ok_a, chk_b, fail1
chk_b:
    %b = call @cneg_diamond_i32(1, 100)
    %ok_b = cmp_eq.i32 %b, 100
    br %ok_b, chk_c, fail2
chk_c:
    ; cneg_select_i32(1, 35): r1=-35, c2=0 -> r2=-(-35)=35
    ; cneg_select_i32(2, 35): r1=-35, c2=1 -> r2=-35
    ; cneg_select_i32(0, 35): r1=35,  c2=0 -> r2=-35
    %c1 = call @cneg_select_i32(1, 35)
    %c2 = call @cneg_select_i32(2, 35)
    %c3 = call @cneg_select_i32(0, 35)
    %s1 = add.i32 %c1, %c2
    %s2 = add.i32 %s1, %c3
    %ok_c = cmp_eq.i32 %s2, -35
    br %ok_c, chk_d, fail3
chk_d:
    ; cneg_diamond_i64(3, 5000000000) == -5000000000
    ; cneg_diamond_i64(0, 5000000000) ==  5000000000
    %d1 = call @cneg_diamond_i64(3, 5000000000)
    %d2 = call @cneg_diamond_i64(0, 5000000000)
    %ok_d1 = cmp_eq.i64 %d1, -5000000000
    br %ok_d1, chk_d2, fail4
chk_d2:
    %ok_d2 = cmp_eq.i64 %d2, 5000000000
    br %ok_d2, pass, fail5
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
.endproc
