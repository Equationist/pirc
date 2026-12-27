; Regression test: x64 analyze_fusion FMA+FNEG peeling must update c->val_uses[xv]
; for the peeled FNEG's input operand. Otherwise CISC load-folding sees val_uses[xv]==1
; and elides the load even when FNEG is kept for another use (Case 1, dr_mp3 imdct12/36),
; when two FMAs peel the same FNEG (Case 2), or when one FMA peels it twice (Case 3).
; EXPECT_RET: 0

.proc @case1_fneg_kept (%p: ptr, %a: f32, %b: f32) : f32, cc "c", nounwind, noinline
entry:
    %x = load.f32 %p, align 4
    %nx = fneg.f32 %x
    %f = fma.f32 %a, %b, %nx
    %s = fadd.f32 %nx, %b
    %r = fadd.f32 %f, %s
    ret %r
.endproc

.proc @case2_two_fmas (%p: ptr, %a: f32, %b: f32) : f32, cc "c", nounwind, noinline
entry:
    %x = load.f32 %p, align 4
    %nx = fneg.f32 %x
    %f1 = fma.f32 %a, %b, %nx
    %f2 = fma.f32 %b, %b, %nx
    %r = fadd.f32 %f1, %f2
    ret %r
.endproc

.proc @case3_same_fma (%p: ptr, %c: f32) : f32, cc "c", nounwind, noinline
entry:
    %x = load.f32 %p, align 4
    %nx = fneg.f32 %x
    %r = fma.f32 %nx, %nx, %c
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %slot = alloca f32, align 4
    store.f32 10.0, %slot, align 4
    %r1 = call @case1_fneg_kept(%slot, 2.0, 3.0)
    %ok1 = fcmp_oeq.f32 %r1, -11.0
    br %ok1, check2, fail1
check2:
    %r2 = call @case2_two_fmas(%slot, 2.0, 3.0)
    %ok2 = fcmp_oeq.f32 %r2, -5.0
    br %ok2, check3, fail2
check3:
    %r3 = call @case3_same_fma(%slot, 5.0)
    %ok3 = fcmp_oeq.f32 %r3, 105.0
    br %ok3, pass, fail3
pass:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
.endproc
