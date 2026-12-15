; Pre-release regression test for s390x:
;   1. Sign-extended stack arguments (>= 6th GP arg: i8/i16/i32 signext & zeroext)
;   2. stacksave + stackrestore without alloca_dyn (forces FP frame)

.target "s390x-unknown-elf"

.proc @sum_stack_sext (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %s8: i8 signext, %s16: i16 signext, %s32: i32 signext, %z8: i8 zeroext, %z16: i16 zeroext) : i64, cc "c", nounwind, noinline
entry:
    %e8  = sext.i64 %s8
    %e16 = sext.i64 %s16
    %e32 = sext.i64 %s32
    %u8  = zext.i64 %z8
    %u16 = zext.i64 %z16
    %t0  = add.i64 %a0, %a1
    %t1  = add.i64 %a2, %a3
    %t2  = add.i64 %t0, %t1
    %t3  = add.i64 %t2, %a4
    %t4  = add.i64 %t3, %e8
    %t5  = add.i64 %t4, %e16
    %t6  = add.i64 %t5, %e32
    %t7  = add.i64 %t6, %u8
    %res = add.i64 %t7, %u16
    ret %res
.endproc

.proc @stackrestore_only (%x: i64) : i64, cc "c", nounwind, noinline
entry:
    %sp = stacksave
    %r  = call @sum_stack_sext(%x, 2, 3, 4, 5, -7, -300, -70000, 250, 65000)
    stackrestore %sp
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; Expected: 1 + 2 + 3 + 4 + 5 - 7 - 300 - 70000 + 250 + 65000 = -5042
    %r1 = call @sum_stack_sext(1, 2, 3, 4, 5, -7, -300, -70000, 250, 65000)
    %ok1 = cmp_eq.i64 %r1, -5042
    br %ok1, chk2, fail1
chk2:
    %r2 = call @stackrestore_only(1)
    %ok2 = cmp_eq.i64 %r2, -5042
    br %ok2, ok, fail2
ok:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
.endproc
