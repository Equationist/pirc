; OPT_LEVEL: -O2
; EXPECT_RET: 14
; Regression (OPT-8a): pir_loop_ensure_preheader must not reuse a multi-edge
; switch predecessor whose cases all target the header with distinct args.

.data @g, i32, align 4
    .i32 5
.enddata

.proc @f (%k: i32) : i32, noinline
entry:
    %p = addr @g
    store.i32 5, %p, align 4
    switch.i32 %k, hdr(0)
        .case 1, hdr(1)
        .case 2, hdr(2)
    .endswitch
hdr (%i: i32):
    %c = cmp_lt_s.i32 %i, 10
    br %c, body, exit
body:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1
    jmp hdr(%ni)
exit:
    %r = load.i32 %p, align 4
    ret %r
.endproc

.proc export @main () : i32
entry:
    %r = call @f(1)
    ret %r
.endproc
