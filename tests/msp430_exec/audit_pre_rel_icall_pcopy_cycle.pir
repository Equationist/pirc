; Regression: MSP430 call_indirect target register must not collide with
; pcopy_cyc_gp (MSP_R11) when argument moves form a parallel-copy cycle.
.target "msp430-unknown-elf"

.sig @F2 (i16, i16) : i16, cc "c", nounwind
.sig @F4 (i16, i16, i16, i16) : i16, nounwind

.proc @target2 (%a: i16, %b: i16) : i16, cc "c", nounwind, noinline
entry:
    %t = shl.i16 %a, 2
    %r = add.i16 %t, %b
    ret %r
.endproc

; %a enters in r12, %b in r13, %fp in r14.
; call_indirect swaps (%b, %a) -> (r12, r13) while moving %fp -> ind_v!
.proc @caller2 (%a: i16, %b: i16, %fp: ptr) : i16, cc "c", nounwind, noinline
entry:
    %r = call_indirect @F2, %fp(%b, %a)
    ret %r
.endproc

.proc @target4 (%a: i16, %b: i16, %c: i16, %d: i16) : i16, nounwind, noinline
entry:
    %s1 = add.i16 %a, %b
    %s2 = shl.i16 %c, 2
    %s3 = add.i16 %s1, %s2
    %s4 = add.i16 %s3, %d
    ret %s4
.endproc

; Double swap cycle across all 4 arg regs (r12<->r13, r14<->r15) + stack %fp.
.proc @caller4 (%a: i16, %b: i16, %c: i16, %d: i16, %fp: ptr) : i16, nounwind, noinline
entry:
    %r = call_indirect @F4, %fp(%b, %a, %d, %c)
    ret %r
.endproc

.proc export @main () : i32, nounwind
entry:
    %fp2 = addr @target2
    %fp4 = addr @target4
    %r2 = call @caller2(3, 10, %fp2)
    %r4 = call @caller4(1, 2, 3, 4, %fp4)
    %sum = add.i16 %r2, %r4
    %res = zext.i32 %sum
    ret %res
.endproc
