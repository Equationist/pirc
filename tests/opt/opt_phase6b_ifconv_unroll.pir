; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: select.i32
; EXPECT_RET: 42
; Phase 6B: Generalized middle-end if-conversion (.rodata bounded table-load speculation,
; twin-ret diamond merging, mutable .data safety) and small constant-trip loop unrolling.

.rodata @lut, align 4
    .i32 3
    .i32 5
    .i32 7
    .i32 11
    .i32 13
    .i32 17
    .i32 19
    .i32 23
.enddata

.data @mut_lut, align 4
    .i32 1
    .i32 2
    .i32 3
    .i32 4
.enddata

; Bounded .rodata table lookup inside diamond -> provably safe to speculate & if-convert.
.proc @rodata_lookup (%sel: i32, %idx: i32) : i32, cc "c", noinline
entry:
    %nz = cmp_ne.i32 %sel, 0
    br %nz, do_load, ret_zero
do_load:
    %m = and.i32 %idx, 7
    %me = zext.i64 %m
    %off = shl.i64 %me, 2
    %base = addr @lut
    %p = ptr_add.i64 %base, %off
    %v = load.i32 %p, align 4
    jmp join(%v)
ret_zero:
    jmp join(0)
join (%res: i32):
    ret %res
.endproc

; Twin-ret diamond -> merged into select + single ret.
.proc @twin_ret_diamond (%cond: i32, %x: i32) : i32, cc "c", noinline
entry:
    %c = cmp_ne.i32 %cond, 0
    br %c, t_blk, f_blk
t_blk:
    %a = add.i32 %x, 3
    ret %a
f_blk:
    %b = sub.i32 %x, 5
    ret %b
.endproc

; Mutable .data load must stay guarded by branch (never speculated across branch).
.proc @mut_guarded (%ok: i32, %idx: i32) : i32, cc "c", noinline
entry:
    %c = cmp_ne.i32 %ok, 0
    br %c, do_ld, done(0)
do_ld:
    %m = and.i32 %idx, 3
    %me = zext.i64 %m
    %off = shl.i64 %me, 2
    %base = addr @mut_lut
    %p = ptr_add.i64 %base, %off
    %v = load.i32 %p, align 4
    jmp done(%v)
done (%r: i32):
    ret %r
.endproc

; Small 6-trip constant loop summing @lut[0..5] = 3+5+7+11+13+17 = 56.
.proc @small_loop_sum () : i32, cc "c", noinline
entry:
    %base = addr @lut
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, 6
    br %done, exit, body
body:
    %ie = zext.i64 %i
    %off = shl.i64 %ie, 2
    %p = ptr_add.i64 %base, %off
    %v = load.i32 %p, align 4
    %acc2 = add.i32 %acc, %v
    %i2 = add.i32 %i, 1
    jmp loop(%i2, %acc2)
exit:
    ret %acc
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; rodata_lookup(1, 3) = 11, rodata_lookup(0, 3) = 0
    %a = call @rodata_lookup(1, 3)
    %b = call @rodata_lookup(0, 3)
    ; twin_ret_diamond(1, 10) = 13, twin_ret_diamond(0, 10) = 5
    %c = call @twin_ret_diamond(1, 10)
    %d = call @twin_ret_diamond(0, 10)
    ; mut_guarded(1, 2) = 3, mut_guarded(0, 2) = 0
    %e = call @mut_guarded(1, 2)
    %f = call @mut_guarded(0, 2)
    ; small_loop_sum() = 56
    %g = call @small_loop_sum()
    ; 11 + 0 + 13 + 5 + 3 + 0 + 56 - 46 = 42
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %s1, %c
    %s3 = add.i32 %s2, %d
    %s4 = add.i32 %s3, %e
    %s5 = add.i32 %s4, %f
    %s6 = add.i32 %s5, %g
    %ans = sub.i32 %s6, 46
    ret %ans
.endproc
