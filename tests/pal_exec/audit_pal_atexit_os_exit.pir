; MODE: HIR
; EXPECT_RET: 42
; EXPECT_OUT: B2 A2
; Regression (Audit Issue 07): __pir_os_atexit callbacks run in LIFO order when
; terminating via __pir_os_exit, preserving the exit code.

.target "x86_64-unknown-linux-gnu"

.proc extern @__pir_os_atexit (%fn: ptr) : i32, cc "c"
.proc extern @__pir_os_exit (%code: i32) : void, cc "c", noreturn
.proc extern @__pir_os_fd_write (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"

.data @msg_a, array(2, i8), align 1
    .bytes "A2"
.enddata

.data @msg_b, array(3, i8), align 1
    .bytes "B2 "
.enddata

.proc @cb_a () : void, cc "c", nounwind
entry:
    %p = addr @msg_a
    %w = call @__pir_os_fd_write(1, %p, 2)
    ret
.endproc

.proc @cb_b () : void, cc "c", nounwind
entry:
    %p = addr @msg_b
    %w = call @__pir_os_fd_write(1, %p, 3)
    ret
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %pa = addr @cb_a
    %ra = call @__pir_os_atexit(%pa)
    %pb = addr @cb_b
    %rb = call @__pir_os_atexit(%pb)
    %ok_a = cmp_eq.i32 %ra, 0
    %ok_b = cmp_eq.i32 %rb, 0
    %ok = and.i8 %ok_a, %ok_b
    br %ok, do_exit, fail

do_exit:
    call @__pir_os_exit(42)
    unreachable

fail:
    ret 1
.endproc
