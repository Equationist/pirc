; Regression test for MIPS32:
;   T4-3: Post-RA DIV/REM HI/LO reuse must treat MI_T2_MUL_WIDE as a HI/LO clobber barrier.
;   B3:   LSR Case 3 must preserve IV when latch's MI_PCOPY reads %i (%prev_i <- %i).

.proc @test_hilo (%a: i32, %b: i32, %c: i32, %d: i32) : i32, cc "c", nounwind, noinline
entry:
    %q = div_s.i32 %a, %b [unsafe]
    %lo, %hi = mul_wide_s.i32 %c, %d
    %r = rem_s.i32 %a, %b [unsafe]
    %s1 = add.i32 %q, %lo
    %s2 = add.i32 %s1, %hi
    %s3 = add.i32 %s2, %r
    ret %s3
.endproc

.proc @lsr_latch_prev_iv (%arr: ptr, %n16: i16) : i32, cc "c", nounwind, noinline
entry:
    %n = zext.i32 %n16
    %z = const.i32 0
    %neg1 = const.i32 -1
    %ok0 = cmp_ne.i32 %n, 0
    br %ok0, pre, done(%z, %neg1)
pre:
    jmp loop(%z, %neg1, %z)
loop (%i: i32, %prev_i: i32, %sum: i32):
    %off = shl.i32 %i, 2
    %p = ptr_add.i32 %arr, %off
    %v = load.i32 %p, align 4
    %nsum = add.i32 %sum, %v
    %ni = add.i32 %i, 1
    %cond = cmp_lt_u.i32 %ni, %n
    br %cond, loop(%ni, %i, %nsum), done(%nsum, %prev_i)
done (%fsum: i32, %fprev: i32):
    %res = add.i32 %fsum, %fprev
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %h = call @test_hilo(100, 9, 200000, 200000)
    %o = and.i32 %h, 255
    %ok1 = cmp_eq.i32 %o, 21
    br %ok1, c2, fail1
fail1:
    ret 1
c2:
    %buf = alloca array(8, i32), align 4
    %p0 = ptr_add.i32 %buf, 0
    %p1 = ptr_add.i32 %buf, 4
    %p2 = ptr_add.i32 %buf, 8
    %p3 = ptr_add.i32 %buf, 12
    store.i32 10, %p0, align 4
    store.i32 20, %p1, align 4
    store.i32 30, %p2, align 4
    store.i32 40, %p3, align 4
    %r = call @lsr_latch_prev_iv(%buf, 4: i16)
    %ok2 = cmp_eq.i32 %r, 102
    br %ok2, pass, fail2
fail2:
    ret 2
pass:
    ret 0
.endproc
