; OPT_LEVEL: -O2
; EXPECT_RET: 37
; Regression (OPT-9): licm_try_sink_past_inner_loop must check switch default
; target arguments (via pir_inst_uses_val) before sinking preheader values.

.data @g, i32, align 4
    .i32 7
.enddata

.proc export @main () : i32
entry:
    %p = addr @g
    %x = load.i32 %p, align 4
    %k = add.i32 %x, 10
    jmp header(0, 0)
header (%i: i32, %acc: i32):
    %c = cmp_lt_s.i32 %i, 3
    br %c, body, exit
body:
    %ni = add.i32 %i, 1
    switch.i32 %i, latch(%k)
        .case 0, latch(1)
        .case 1, latch(2)
    .endswitch
latch (%val: i32):
    %nacc = add.i32 %acc, %val
    jmp header(%ni, %nacc)
exit:
    %r = add.i32 %acc, %k
    ret %r
.endproc
