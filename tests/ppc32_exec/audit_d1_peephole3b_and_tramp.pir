; Regression test for D1_enc_ppc_mips (PPC32 asm & direct encoder):
; 1. Peephole 3b (4-insn post-inc) must preserve upper 16 bits of s.
; 2. Chained copy-trampolines (where first trampoline precedes its predecessor)
;    must not delete a still-referenced block.
; 3. Peephole 7 (lhzu + extsh -> lhau) must invalidate cr0_valid when base_r == cr0_reg.

.target "powerpc-unknown-elf"

.data @g_h16, align 2
    .i16 -10, 20, -30, 40
.enddata

.proc @postinc_hi16 (%init: i32) : i32, cc "c", nounwind, noinline
entry:
    %s0 = alloca i32, align 4
    store.i32 %init, %s0, align 4
    jmp loop(0, %init)
loop (%acc: i32, %s: i32):
    %s_next = add.i32 %s, 1
    %s_old = add.i32 %s_next, -1
    %lo16 = and.i32 %s_old, 65535
    %nz = cmp_ne.i32 %lo16, 0
    %acc1 = add.i32 %acc, %lo16
    br %nz, cont, done
cont:
    %done_c = cmp_eq.i32 %s_next, 65539
    br %done_c, done, loop(%acc1, %s_next)
done:
    %res = xor.i32 %s_next, %acc
    ret %res
.endproc

.proc @tramp_chain (%sel: i32, %a: i32, %b: i32) : i32, cc "c", nounwind, noinline
entry:
    %c0 = cmp_eq.i32 %sel, 0
    br %c0, from_zero, dispatch
tramp1 (%x1: i32, %y1: i32):
    jmp tramp2(%y1, %x1)
tramp2 (%x2: i32, %y2: i32):
    jmp join(%x2, %y2)
dispatch:
    %c1 = cmp_eq.i32 %sel, 1
    br %c1, pred_of_t1, from_other
pred_of_t1:
    %a1 = add.i32 %a, 10
    %b1 = add.i32 %b, 20
    jmp tramp1(%a1, %b1)
from_zero:
    jmp join(%a, %b)
from_other:
    %a2 = add.i32 %a, 3
    jmp join(%a2, %b)
join (%rx: i32, %ry: i32):
    %d = sub.i32 %rx, %ry
    ret %d
.endproc

.proc @sum_i16_ptr (%p: ptr, %n: i32) : i32, cc "c", nounwind, noinline
entry:
    jmp loop(%p, %n, 0)
loop (%cur: ptr, %rem: i32, %sum: i32):
    %ok = cmp_gt_s.i32 %rem, 0
    br %ok, body, done
body:
    %v16 = load.i16 %cur, align 2
    %v32 = sext.i32 %v16
    %sum1 = add.i32 %sum, %v32
    %cur1 = ptr_add.i32 %cur, 2
    %rem1 = sub.i32 %rem, 1
    %null = cmp_eq.ptr %cur1, 0
    br %null, done, loop(%cur1, %rem1, %sum1)
done:
    ret %sum
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %p1 = call @postinc_hi16(65536)
    %ok1 = cmp_eq.i32 %p1, 65537
    br %ok1, t2, f1
f1:
    ret 1
t2:
    %p2 = call @postinc_hi16(-1)
    %ok2 = cmp_eq.i32 %p2, 65534
    br %ok2, t3, f2
f2:
    ret 2
t3:
    %p3 = call @postinc_hi16(65537)
    %ok3 = cmp_eq.i32 %p3, 65538
    br %ok3, t4, f3
f3:
    ret 3
t4:
    %t1 = call @tramp_chain(1, 5, 100)
    %ok4 = cmp_eq.i32 %t1, 105
    br %ok4, t5, f4
f4:
    ret 4
t5:
    %arr = addr @g_h16
    %s16 = call @sum_i16_ptr(%arr, 4)
    %ok5 = cmp_eq.i32 %s16, 20
    br %ok5, done, f5
f5:
    ret 5
done:
    ret 0
.endproc
