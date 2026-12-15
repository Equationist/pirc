; MODE: HIR
; EXPECT_RET: 42
; EXPECT_OUT: B1 A1
; Regression (Audit Issue 07): __pir_os_atexit runs registered callbacks in LIFO
; order on normal return from @main and rejects invalid pointers with PIR_ERR_INVAL.

.target "x86_64-unknown-linux-gnu"

.proc extern @__pir_os_atexit (%fn: ptr) : i32, cc "c"
.proc extern @__pir_os_fd_write (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"

.data @msg_a, array(2, i8), align 1
    .bytes "A1"
.enddata

.data @msg_b, array(3, i8), align 1
    .bytes "B1 "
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

.proc @bad_sig (%x: i32) : i32, cc "c", nounwind
entry:
    ret %x
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; Null pointer must return PIR_ERR_INVAL (-8)
    %r_null = call @__pir_os_atexit(null)
    %ok_null = cmp_eq.i32 %r_null, -8
    br %ok_null, check_bad_sig, fail

check_bad_sig:
    ; Non-void/non-0-arg function must return PIR_ERR_INVAL (-8)
    %p_bad = addr @bad_sig
    %r_bad = call @__pir_os_atexit(%p_bad)
    %ok_bad = cmp_eq.i32 %r_bad, -8
    br %ok_bad, reg_cbs, fail

reg_cbs:
    %pa = addr @cb_a
    %ra = call @__pir_os_atexit(%pa)
    %pb = addr @cb_b
    %rb = call @__pir_os_atexit(%pb)
    %ok_a = cmp_eq.i32 %ra, 0
    %ok_b = cmp_eq.i32 %rb, 0
    %ok = and.i8 %ok_a, %ok_b
    br %ok, ok_exit, fail

ok_exit:
    ret 42

fail:
    ret 1
.endproc
