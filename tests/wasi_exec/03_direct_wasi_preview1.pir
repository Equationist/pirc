; WASI smoke test 3: direct wasi_snapshot_preview1 fd_write + proc_exit calls
; (tests direct 32-bit import on wasm32 AND automatic ptr->i32 wrapper thunk on wasm64!)
; EXPECT_RC: 7
; EXPECT_OUT: DIRECT_WASI_P1\n
.target "wasm32-unknown-wasi"

.rodata @msg, align 1
    .bytes "DIRECT_WASI_P1\n"
.enddata

.proc extern @fd_write (%fd: i32, %iovs: ptr, %iovs_len: i32, %nwritten: ptr) : i32, cc "c"
.proc extern @proc_exit (%code: i32) : void, cc "c", noreturn

.proc export @main () : i32, cc "c", nounwind
entry:
    ; WASI preview1 ciovec is ALWAYS { u32 buf, u32 len } even on wasm64!
    %iov = alloca.ptr 16, align 4
    %nw = ptr_add.i32 %iov, 8
    %mp = addr @msg
    %m32 = ptrtoint.i32 %mp
    store.i32 %m32, %iov, align 4
    %len_p = ptr_add.i32 %iov, 4
    store.i32 15, %len_p, align 4
    store.i32 0, %nw, align 4

    %err = call @fd_write(1, %iov, 1, %nw)
    %written = load.i32 %nw, align 4
    %ok1 = cmp_eq.i32 %err, 0
    %ok2 = cmp_eq.i32 %written, 15
    %ok = and.i8 %ok1, %ok2
    br %ok, good, bad

good:
    call @proc_exit(7)
    unreachable
bad:
    call @proc_exit(1)
    unreachable
.endproc
