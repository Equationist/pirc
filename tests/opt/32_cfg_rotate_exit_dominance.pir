; OPT_LEVEL: -O2
; EXPECT_RET: 5
; Regression (OPT-10): loop rotation must verify exit block E dominates every
; external use outside dom(B) before threading header values through E.

.data @g, i32, align 4
    .i32 5
.enddata
.data @sink, i32, align 4
    .i32 0
.enddata

.proc export @main () : i32
entry:
    %p = addr @g
    %target = load.i32 %p, align 4
    jmp header(0)
header (%i: i32):
    %c = cmp_lt_s.i32 %i, 10
    br %c, body, exit
body:
    %early = cmp_eq.i32 %i, %target
    br %early, final, latch
latch:
    %ni = add.i32 %i, 1
    jmp header(%ni)
exit:
    %sp = addr @sink
    store.i32 1, %sp, align 4
    jmp final
final:
    ret %i
.endproc
