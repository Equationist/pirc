; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: jmp unr4x_
; EXPECT_RET: 0
; Tests -O3 partial loop unrolling (upward constant step, upward runtime step,
; downward step, overflow boundary near INT32_MAX, and GVN chained add/sext folding).

.proc @sum_up (%a: ptr, %n: i32) : i64, cc "c", noinline
entry:
    %c0 = cmp_lt_s.i32 0, %n
    br %c0, loop(0, 0), done(0)
loop (%i: i32, %acc: i64):
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 3
    %p = ptr_add.i64 %a, %off
    %v = load.i64 %p, align 8
    %nacc = add.i64 %acc, %v
    %in = add.i32 %i, 1 [unsafe_s]
    %cond = cmp_lt_s.i32 %in, %n
    br %cond, loop(%in, %nacc), done(%nacc)
done (%res: i64):
    ret %res
.endproc

.proc @mark_step (%buf: ptr, %start: i32, %limit: i32, %step: i32) : void, cc "c", noinline
entry:
    %ok = cmp_le_s.i32 %start, %limit
    br %ok, loop(%start), done
loop (%m: i32):
    %m64 = sext.i64 %m
    %p = ptr_add.i64 %buf, %m64
    store.i8 1, %p, align 1
    %mn = add.i32 %m, %step [unsafe_s]
    %c = cmp_le_s.i32 %mn, %limit
    br %c, loop(%mn), done
done:
    ret
.endproc

.proc @sum_down (%a: ptr, %n: i32) : i64, cc "c", noinline
entry:
    %start = sub.i32 %n, 1
    %ok = cmp_ge_s.i32 %start, 0
    br %ok, loop(%start, 0), done(0)
loop (%i: i32, %acc: i64):
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 3
    %p = ptr_add.i64 %a, %off
    %v = load.i64 %p, align 8
    %nacc = add.i64 %acc, %v
    %in = sub.i32 %i, 1 [unsafe_s]
    %c = cmp_ge_s.i32 %in, 0
    br %c, loop(%in, %nacc), done(%nacc)
done (%res: i64):
    ret %res
.endproc

.proc @count_near_max (%lo: i32, %hi: i32) : i32, cc "c", noinline
entry:
    %ok = cmp_lt_s.i32 %lo, %hi
    br %ok, loop(%lo, 0), done(0)
loop (%i: i32, %cnt: i32):
    %nc = add.i32 %cnt, 1
    %in = add.i32 %i, 1 [unsafe_s]
    %c = cmp_lt_s.i32 %in, %hi
    br %c, loop(%in, %nc), done(%nc)
done (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %arr = alloca.ptr 160, align 16
    %buf = alloca.ptr 32, align 16
    jmp init(0)
init (%k: i32):
    %ic = cmp_lt_s.i32 %k, 20
    br %ic, ibody, idone
ibody:
    %k64 = sext.i64 %k
    %koff = shl.i64 %k64, 3
    %ap = ptr_add.i64 %arr, %koff
    %val = add.i64 %k64, 1
    store.i64 %val, %ap, align 8
    %bp = ptr_add.i64 %buf, %k64
    store.i8 0, %bp, align 1
    %kn = add.i32 %k, 1
    jmp init(%kn)
idone:
    ; sum(1..17) = 153, sum(1..16) = 136, sum(1..3) = 6, sum(1..0) = 0
    %s17 = call @sum_up(%arr, 17)
    %s16 = call @sum_up(%arr, 16)
    %s3  = call @sum_up(%arr, 3)
    %s0  = call @sum_up(%arr, 0)
    %d17 = call @sum_down(%arr, 17)
    %d4  = call @sum_down(%arr, 4)

    ; mark indices 2, 5, 8, 11, 14, 17 (6 elements) with runtime step 3
    call @mark_step(%buf, 2, 19, 3)
    %m17p = ptr_add.i64 %buf, 17
    %m17  = load.i8 %m17p, align 1
    %m18p = ptr_add.i64 %buf, 18
    %m18  = load.i8 %m18p, align 1

    ; INT32_MAX boundary: [2147483641, 2147483647) has 6 iterations without signed overflow
    %cmax = call @count_near_max(2147483641, 2147483647)

    %ok1 = cmp_eq.i64 %s17, 153
    %ok2 = cmp_eq.i64 %s16, 136
    %ok3 = cmp_eq.i64 %s3, 6
    %ok4 = cmp_eq.i64 %s0, 0
    %ok5 = cmp_eq.i64 %d17, 153
    %ok6 = cmp_eq.i64 %d4, 10
    %ok7 = cmp_eq.i8 %m17, 1
    %ok8 = cmp_eq.i8 %m18, 0
    %ok9 = cmp_eq.i32 %cmax, 6

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %ok5, %ok6
    %a4 = and.i8 %ok7, %ok8
    %b1 = and.i8 %a1, %a2
    %b2 = and.i8 %a3, %a4
    %b3 = and.i8 %b1, %b2
    %all = and.i8 %b3, %ok9
    %retv = select.i32 %all, 0, 1
    ret %retv
.endproc
