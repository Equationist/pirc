; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: .data @g
; EXPECT_LIR_CONTAINS: .rodata @imm
; EXPECT_RET: 42
; Regression: pir_opt_promote_readonly_internal_globals must scan zero-SSA
; functions (fn->values.len == 0) that directly store to internal globals,
; while still promoting truly read-only internal globals to .rodata.

.data @g, i32, align 4
    .i32 0
.enddata

.data @imm, i32, align 4
    .i32 10
.enddata

.proc @write_g () : void, cc "c", noinline
entry:
    store.i32 32, @g, align 4
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    call @write_g()
    %a = load.i32 @g, align 4
    %b = load.i32 @imm, align 4
    %r = add.i32 %a, %b
    ret %r
.endproc
