; WASI smoke test 4: void main() synthesized _start calls proc_exit(0)
; EXPECT_RC: 0
; EXPECT_OUT: VOID_MAIN_OK\n
.target "wasm32-unknown-wasi"

.rodata @msg, align 1
    .bytes "VOID_MAIN_OK", 0
.enddata

.proc extern @puts (%s: ptr) : i32, cc "c"

.proc export @main () : void, cc "c", nounwind
entry:
    %p = addr @msg
    call @puts(%p)
    ret
.endproc
