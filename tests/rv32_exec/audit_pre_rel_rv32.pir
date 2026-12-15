; Regression tests for pre-release Tier-1 audit on RV32:
; 1. PIR_OP_SELECT XOR-fusion with fv == 0: rv32_match_xor_select must run before
;    fv_is_const && fv_imm == 0 so the fused XOR result vreg is never read uninitialized.
; 2. Counted-IV self-loop edge check when block b has two self-edges to b.

.proc @rv32_xor_select_zero_fv (%cond: i32, %k: i32) : i32, cc "c", nounwind, noinline
entry:
    %c = cmp_ne.i32 %cond, 0
    %z = const.i32 0
    %x = xor.i32 %z, %k
    %r = select.i32 %c, %x, %z
    ret %r
.endproc

.proc @rv32_xor_select_zero_fv_imm (%cond: i32) : i32, cc "c", nounwind, noinline
entry:
    %c = cmp_ne.i32 %cond, 0
    %z = const.i32 0
    %x = xor.i32 %z, 0x12345
    %r = select.i32 %c, %x, %z
    ret %r
.endproc

.proc @rv32_self_loop_two_edges (%n: i32, %init: i32) : i32, cc "c", nounwind, noinline
entry:
    jmp hdr(0, %init, 0)
hdr (%i: i32, %flag: i32, %acc: i32):
    %t = trunc.i8 %i
    %iv = zext.i32 %t
    %acc2 = add.i32 %acc, %iv
    %ni = add.i32 %iv, 1
    %lt = cmp_lt_u.i32 %ni, %n
    %f_nz = cmp_ne.i32 %flag, 0
    br %f_nz, reset_chk, normal_chk
reset_chk:
    ; Self-edge passing 250 (not 0) on the first iteration when flag != 0!
    br %lt, hdr(%ni, 0, %acc2), done(%acc2)
normal_chk:
    br %lt, hdr(%ni, 0, %acc2), done(%acc2)
done (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @rv32_xor_select_zero_fv(1, 0x55AA1234)
    %ok1 = cmp_eq.i32 %r1, 0x55AA1234
    br %ok1, t2, f1

t2:
    %r2 = call @rv32_xor_select_zero_fv(0, 0x55AA1234)
    %ok2 = cmp_eq.i32 %r2, 0
    br %ok2, t3, f2

t3:
    %r3 = call @rv32_xor_select_zero_fv_imm(1)
    %ok3 = cmp_eq.i32 %r3, 0x12345
    br %ok3, t4, f3

t4:
    %r4 = call @rv32_xor_select_zero_fv_imm(0)
    %ok4 = cmp_eq.i32 %r4, 0
    br %ok4, t5, f4

t5:
    %r5 = call @rv32_self_loop_two_edges(5, 1)
    ; 0 + 1 + 2 + 3 + 4 = 10
    %ok5 = cmp_eq.i32 %r5, 10
    br %ok5, pass, f5

f1:
    ret 1
f2:
    ret 2
f3:
    ret 3
f4:
    ret 4
f5:
    ret 5
pass:
    ret 0
.endproc
