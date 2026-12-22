; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: fma.f64
; EXPECT_LIR_CONTAINS: %lrcp_
; EXPECT_LIR_CONTAINS: %grcp_
; EXPECT_RET: 0
; Tests:
;   1. FMA contraction on Clenshaw recurrence `fsub [fast](fmul [fast](twox, b1), b2)`
;      where `fmul` depends on a loop-carried FP parameter (must contract to `fma.f64`).
;   2. `[fast]` loop-invariant `fdiv` reciprocal hoisting to preheader (`%lrcp_`).
;   3. `[fast]` same-block shared-divisor `fdiv` reciprocal CSE (`%grcp_`).
;   4. Strict IEEE 754 `fdiv` (without `[fast]`) is never converted to reciprocal.

.target "aarch64-apple-darwin"

.proc @clenshaw (%x: f64, %cs: ptr, %n: i32) : f64, cc "c", noinline
entry:
    %twox = fmul.f64 %x, 2.0 [fast]
    %ok = cmp_gt_s.i32 %n, 0
    br %ok, loop(0, 0.0, 0.0), done(0.0, 0.0)
loop (%i: i32, %b1: f64, %b2: f64):
    %idx = sub.i32 %n, %i
    %idxm1 = sub.i32 %idx, 1
    %idx64 = sext.i64 %idxm1
    %off = shl.i64 %idx64, 3
    %p = ptr_add.i64 %cs, %off
    %c = load.f64 %p, align 8
    %m = fmul.f64 %twox, %b1 [fast]
    %s = fsub.f64 %m, %b2 [fast]
    %b0 = fadd.f64 %s, %c [fast]
    %in = add.i32 %i, 1 [unsafe_s]
    %more = cmp_lt_s.i32 %in, %n
    br %more, loop(%in, %b0, %b1), done(%b0, %b2)
done (%rb0: f64, %rb2: f64):
    %d = fsub.f64 %rb0, %rb2 [fast]
    %res = fmul.f64 %d, 0.5 [fast]
    ret %res
.endproc

.proc @loop_fdiv_fast (%arr: ptr, %n: i64, %denom: f64) : f64, cc "c", noinline
entry:
    %ok = cmp_lt_s.i64 0, %n
    br %ok, loop(0, 0.0), done(0.0)
loop (%i: i64, %acc: f64):
    %off = shl.i64 %i, 3
    %p = ptr_add.i64 %arr, %off
    %v = load.f64 %p, align 8
    %q = fdiv.f64 %v, %denom [fast]
    %na = fadd.f64 %acc, %q [fast]
    %in = add.i64 %i, 1
    %more = cmp_lt_s.i64 %in, %n
    br %more, loop(%in, %na), done(%na)
done (%res: f64):
    ret %res
.endproc

.proc @pair_fdiv_fast (%a: f64, %b: f64, %d: f64) : f64, cc "c", noinline
entry:
    %q1 = fdiv.f64 %a, %d [fast]
    %q2 = fdiv.f64 %b, %d [fast]
    %s  = fadd.f64 %q1, %q2 [fast]
    ret %s
.endproc

.proc @pair_fdiv_strict (%a: f64, %b: f64, %d: f64) : f64, cc "c", noinline
entry:
    %q1 = fdiv.f64 %a, %d
    %q2 = fdiv.f64 %b, %d
    %s  = fadd.f64 %q1, %q2
    ret %s
.endproc

.proc export @main () : i32, cc "c"
entry:
    %cs = alloca.ptr 32, align 8
    %p0 = ptr_add.i64 %cs, 0
    %p1 = ptr_add.i64 %cs, 8
    %p2 = ptr_add.i64 %cs, 16
    %p3 = ptr_add.i64 %cs, 24
    store.f64 4.0, %p0, align 8
    store.f64 2.0, %p1, align 8
    store.f64 1.0, %p2, align 8
    store.f64 0.5, %p3, align 8

    ; Clenshaw at x=0.5:
    ; i=0: c=0.5 -> b0=0.5, b1=0, b2=0
    ; i=1: c=1.0 -> b0=1*0.5 - 0 + 1.0 = 1.5, b1=0.5, b2=0
    ; i=2: c=2.0 -> b0=1*1.5 - 0.5 + 2.0 = 3.0, b1=1.5, b2=0.5
    ; i=3: c=4.0 -> b0=1*3.0 - 1.5 + 4.0 = 5.5, b1=3.0, b2=1.5
    ; res = 0.5 * (5.5 - 1.5) = 2.0
    %r1 = call @clenshaw(0.5, %cs, 4)
    %r2 = call @loop_fdiv_fast(%cs, 4, 2.5)
    ; (4 + 2 + 1 + 0.5) / 2.5 = 7.5 / 2.5 = 3.0
    %r3 = call @pair_fdiv_fast(10.0, 20.0, 4.0)
    ; 2.5 + 5.0 = 7.5
    %r4 = call @pair_fdiv_strict(10.0, 20.0, 4.0)

    %e1 = fsub.f64 %r1, 2.0
    %a1 = fabs.f64 %e1
    %ok1 = fcmp_olt.f64 %a1, 0.0001
    %e2 = fsub.f64 %r2, 3.0
    %a2 = fabs.f64 %e2
    %ok2 = fcmp_olt.f64 %a2, 0.0001
    %e3 = fsub.f64 %r3, 7.5
    %a3 = fabs.f64 %e3
    %ok3 = fcmp_olt.f64 %a3, 0.0001
    %ok4 = fcmp_oeq.f64 %r4, 7.5

    %t1 = and.i8 %ok1, %ok2
    %t2 = and.i8 %ok3, %ok4
    %all = and.i8 %t1, %t2
    %retv = select.i32 %all, 0, 1
    ret %retv
.endproc
