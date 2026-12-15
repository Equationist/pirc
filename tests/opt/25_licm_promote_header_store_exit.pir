; OPT_LEVEL: -O2
; EXPECT_RET: 10
; Regression (OPT-4): LICM Case-B invariant memory promotion must write the
; post-store value on exit when the promoted store lives in the loop header.

.data @g, i32, align 4
    .i32 0
.enddata

.proc export @main () : i32
entry:
    %p = addr @g
    store.i32 0, %p, align 4
    jmp header
header:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1
    store.i32 %nv, %p, align 4
    %c = cmp_lt_s.i32 %nv, 10
    br %c, header, exit
exit:
    %res = load.i32 %p, align 4
    ret %res
.endproc
