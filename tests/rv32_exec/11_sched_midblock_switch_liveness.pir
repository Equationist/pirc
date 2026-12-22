; Regression test: post-RA scheduler GP liveness must honor mid-block
; conditional branches introduced by switch tail-duplication so defs in
; the cloned switch tail cannot kill registers live along the taken branch.

.proc @sift_and_dispatch (%arr: ptr, %n: i32, %st: i32) : i32, nounwind, noinline
entry:
    %z = const.i32 0
    jmp sift(%z, %st, %z)

sift (%i: i32, %state: i32, %acc: i32):
    %l = shl.i32 %i, 1
    %c = add.i32 %l, 1
    %has_c = cmp_lt_s.i32 %c, %n
    br %has_c, chk_r(%c), sw_hdr(%state, %acc)

chk_r (%c0: i32):
    %r = add.i32 %c0, 1
    %has_r = cmp_lt_s.i32 %r, %n
    br %has_r, cmp_lr(%c0, %r), do_cmp(%c0)

cmp_lr (%c1: i32, %r1: i32):
    %off_c = shl.i32 %c1, 2
    %off_r = shl.i32 %r1, 2
    %pc = ptr_add.i32 %arr, %off_c
    %pr = ptr_add.i32 %arr, %off_r
    %vc = load.i32 %pc, align 4
    %vr = load.i32 %pr, align 4
    %r_lt = cmp_lt_u.i32 %vr, %vc
    %best = select.i32 %r_lt, %r1, %c1
    jmp do_cmp(%best)

do_cmp (%cb: i32):
    %off_cb = shl.i32 %cb, 2
    %pcb = ptr_add.i32 %arr, %off_cb
    %vcb = load.i32 %pcb, align 4
    %off_i = shl.i32 %i, 2
    %pi = ptr_add.i32 %arr, %off_i
    %vi = load.i32 %pi, align 4
    %lt = cmp_lt_u.i32 %vcb, %vi
    br %lt, do_swap(%cb, %vcb), sw_hdr(%state, %acc)

do_swap (%cb2: i32, %vcb2: i32):
    %nacc = add.i32 %acc, %vcb2
    %nst = and.i32 %vcb2, 3
    jmp sift(%cb2, %nst, %nacc)

sw_hdr (%s: i32, %a: i32):
    %idx = and.i32 %s, 255
    switch.i32 %idx, sw_def(%a)
        .case 0, sw0(%a)
        .case 1, sw1(%a)
        .case 2, sw2(%a)
        .case 3, sw3(%a)
    .endswitch

sw0 (%a0: i32):
    %r0 = add.i32 %a0, 17
    ret %r0
sw1 (%a1: i32):
    %r1s = xor.i32 %a1, 85
    ret %r1s
sw2 (%a2: i32):
    %r2 = add.i32 %a2, 101
    ret %r2
sw3 (%a3: i32):
    %r3 = xor.i32 %a3, 42405
    ret %r3
sw_def (%ad: i32):
    %rd = add.i32 %ad, 1
    ret %rd
.endproc

.proc export @main () : i32
entry:
    %buf = alloca array(8, i32), align 4
    %p0 = ptr_add.i32 %buf, 0
    %p1 = ptr_add.i32 %buf, 4
    %p2 = ptr_add.i32 %buf, 8
    %p3 = ptr_add.i32 %buf, 12
    %p4 = ptr_add.i32 %buf, 16
    %p5 = ptr_add.i32 %buf, 20
    %p6 = ptr_add.i32 %buf, 24
    store.i32 50, %p0, align 4
    store.i32 40, %p1, align 4
    store.i32 30, %p2, align 4
    store.i32 20, %p3, align 4
    store.i32 10, %p4, align 4
    store.i32 25, %p5, align 4
    store.i32 5,  %p6, align 4
    ; Path from i=0 (50): children 1(40), 2(30) -> best=2(30), 30<50 -> acc=30, st=2, i=2
    ; From i=2 (30): children 5(25), 6(5) -> best=6(5), 5<30 -> acc=35, st=1, i=6
    ; From i=6: c=13 >= 7 -> sw1(35) = 35 ^ 85 = 118
    %res = call @sift_and_dispatch(%buf, 7: i32, 0: i32)
    %ok = cmp_eq.i32 %res, 118
    br %ok, pass, fail
fail:
    ret 1
pass:
    ret 0
.endproc
