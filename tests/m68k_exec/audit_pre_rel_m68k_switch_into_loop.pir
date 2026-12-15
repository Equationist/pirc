; Pre-release regression test for m68k:
;   Dense switch (MOP_JTABLE / MI_T2_SWITCH_TBL) jumping directly into a
;   single-block pointer-incrementing loop that also has a non-switch preheader.
;   m68k_hoist_loop_ptrs_to_aregs must count the switch edge so it never hoists
;   pointer init solely into the non-switch preheader!

.target "m68k-unknown-elf"

.type @Arr8i32, array, 8, i32

.data @g_arr, @Arr8i32, align 4
    .i32 10
    .i32 20
    .i32 30
    .i32 40
    .i32 50
    .i32 60
    .i32 70
    .i32 80
.enddata

.proc @switch_into_loop (%mode: i32, %base: ptr, %n: i32) : i32, cc "c", nounwind, noinline
entry:
    %p_alt = ptr_add.i32 %base, 4
    switch.i32 %mode, pre_def
        .case 0, pre_zero
        .case 1, loop(%base, 0, %n)
        .case 2, loop(%p_alt, 0, %n)
        .case 3, pre_three
        .case 4, pre_four
        .case 5, loop(%base, 100, %n)
    .endswitch
pre_zero:
    %p0 = ptr_add.i32 %base, 8
    jmp loop(%p0, 0, %n)
pre_three:
    ret 333
pre_four:
    ret 444
pre_def:
    ret 999
loop (%p: ptr, %acc: i32, %rem: i32):
    %v = load.i32 %p, align 4
    %nacc = add.i32 %acc, %v
    %np = ptr_add.i32 %p, 4
    %nrem = sub.i32 %rem, 1
    %more = cmp_gt_s.i32 %nrem, 0
    br %more, loop(%np, %nacc, %nrem), done(%nacc)
done (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %arr = addr @g_arr
    ; mode 0 -> starts at arr[2] (30+40+50 = 120)
    %r0 = call @switch_into_loop(0, %arr, 3)
    %ok0 = cmp_eq.i32 %r0, 120
    br %ok0, c1, fail1
c1:
    ; mode 1 -> direct switch edge to loop at arr[0] (10+20+30+40 = 100)
    %r1 = call @switch_into_loop(1, %arr, 4)
    %ok1 = cmp_eq.i32 %r1, 100
    br %ok1, c2, fail2
c2:
    ; mode 2 -> direct switch edge to loop at arr[1] (20+30+40 = 90)
    %r2 = call @switch_into_loop(2, %arr, 3)
    %ok2 = cmp_eq.i32 %r2, 90
    br %ok2, c5, fail3
c5:
    ; mode 5 -> direct switch edge to loop at arr[0], init acc=100 (100+10+20 = 130)
    %r5 = call @switch_into_loop(5, %arr, 2)
    %ok5 = cmp_eq.i32 %r5, 130
    br %ok5, ok, fail4
ok:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
fail4:
    ret 4
.endproc
