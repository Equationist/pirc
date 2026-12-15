; OPT_LEVEL: -O2
; EXPECT_LIR_FORBIDS: trap_if
; EXPECT_LIR_CONTAINS: ret 77
.target "aarch64-apple-darwin"

.proc export @fold_hints () : i32, cc "c"
entry:
    %z = const.i8 0
    trap_if %z
    ret 77
.endproc
