; Regression test: wrapping void WASI import proc_exit with a non-void return type
; must emit valid Wasm bytecode (unreachable after proc_exit) rather than leaving an
; empty value stack for the declared result type.
; EXPECT_RC: 11
; EXPECT_OUT: PROC_EXIT_OK\n
.target "wasm32-unknown-wasi"

.rodata @msg, align 1
    .bytes "PROC_EXIT_OK", 0
.enddata

.proc extern @puts (%s: ptr) : i32, cc "c"
.proc extern @proc_exit (%code: i32) : i32, cc "c"

.proc export @main () : i32, cc "c", nounwind
entry:
    %p = addr @msg
    call @puts(%p)
    %r = call @proc_exit(11)
    ret %r
.endproc
