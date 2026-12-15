; MODE: HIR
; EXPECT_RET: 42
; Regression (Audit PAL runtime shims):
; - Stateful mutex_new/lock/trylock/unlock (non-recursive returns PIR_ERR_GENERIC
;   when already locked; recursive succeeds; unlock restores availability)
; - fd_read / fd_write with NULL buffer & len > 0 return PIR_ERR_INVAL (-8)
; - cond_timedwait_ns / thread_join / thread_detach with NULL handles return PIR_ERR_INVAL (-8)

.target "x86_64-unknown-linux-gnu"

.proc extern @__pir_os_mutex_new (%recursive: i32) : ptr, cc "c"
.proc extern @__pir_os_mutex_free (%mtx: ptr) : void, cc "c"
.proc extern @__pir_os_mutex_lock (%mtx: ptr) : void, cc "c"
.proc extern @__pir_os_mutex_trylock (%mtx: ptr) : i32, cc "c"
.proc extern @__pir_os_mutex_unlock (%mtx: ptr) : void, cc "c"
.proc extern @__pir_os_cond_new () : ptr, cc "c"
.proc extern @__pir_os_cond_free (%cv: ptr) : void, cc "c"
.proc extern @__pir_os_cond_timedwait_ns (%cv: ptr, %mtx: ptr, %rel_ns: i64) : i32, cc "c"
.proc extern @__pir_os_thread_join (%thr: ptr) : i32, cc "c"
.proc extern @__pir_os_thread_detach (%thr: ptr) : i32, cc "c"
.proc extern @__pir_os_fd_read (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"
.proc extern @__pir_os_fd_write (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"

.proc export @main () : i32, cc "c", nounwind
entry:
    ; Non-recursive mutex: lock -> trylock must fail (-1) -> unlock -> trylock succeeds (0)
    %m0 = call @__pir_os_mutex_new(0)
    call @__pir_os_mutex_lock(%m0)
    %tl_busy = call @__pir_os_mutex_trylock(%m0)
    %ok_busy = cmp_eq.i32 %tl_busy, -1
    br %ok_busy, check_unlock, fail

check_unlock:
    call @__pir_os_mutex_unlock(%m0)
    %tl_ok = call @__pir_os_mutex_trylock(%m0)
    call @__pir_os_mutex_unlock(%m0)
    call @__pir_os_mutex_free(%m0)
    %ok_relock = cmp_eq.i32 %tl_ok, 0
    br %ok_relock, check_recursive, fail

check_recursive:
    ; Recursive mutex: lock -> trylock must succeed (0)
    %m1 = call @__pir_os_mutex_new(1)
    call @__pir_os_mutex_lock(%m1)
    %tl_rec = call @__pir_os_mutex_trylock(%m1)
    call @__pir_os_mutex_unlock(%m1)
    call @__pir_os_mutex_unlock(%m1)
    %ok_rec = cmp_eq.i32 %tl_rec, 0
    br %ok_rec, check_null_handles, fail

check_null_handles:
    ; cond_timedwait_ns with NULL cv or NULL mtx -> PIR_ERR_INVAL (-8)
    %cv = call @__pir_os_cond_new()
    %cw1 = call @__pir_os_cond_timedwait_ns(null, %m1, 1000)
    %cw2 = call @__pir_os_cond_timedwait_ns(%cv, null, 1000)
    %cw3 = call @__pir_os_cond_timedwait_ns(%cv, %m1, 1000)
    call @__pir_os_cond_free(%cv)
    call @__pir_os_mutex_free(%m1)
    %ok_cw1 = cmp_eq.i32 %cw1, -8
    %ok_cw2 = cmp_eq.i32 %cw2, -8
    %ok_cw3 = cmp_eq.i32 %cw3, -6
    %ok_cwa = and.i8 %ok_cw1, %ok_cw2
    %ok_cw = and.i8 %ok_cwa, %ok_cw3
    br %ok_cw, check_threads, fail

check_threads:
    %tj = call @__pir_os_thread_join(null)
    %td = call @__pir_os_thread_detach(null)
    %ok_tj = cmp_eq.i32 %tj, -8
    %ok_td = cmp_eq.i32 %td, -8
    %ok_th = and.i8 %ok_tj, %ok_td
    br %ok_th, check_fd_null, fail

check_fd_null:
    ; fd_read / fd_write with NULL pointer and len > 0 -> PIR_ERR_INVAL (-8)
    %fr = call @__pir_os_fd_read(0, null, 4)
    %fw = call @__pir_os_fd_write(1, null, 4)
    %fr0 = call @__pir_os_fd_read(0, null, 0)
    %fw0 = call @__pir_os_fd_write(1, null, 0)
    %ok_fr = cmp_eq.i64 %fr, -8
    %ok_fw = cmp_eq.i64 %fw, -8
    %ok_fr0 = cmp_eq.i64 %fr0, 0
    %ok_fw0 = cmp_eq.i64 %fw0, 0
    %ok_fa = and.i8 %ok_fr, %ok_fw
    %ok_fb = and.i8 %ok_fr0, %ok_fw0
    %ok_fd = and.i8 %ok_fa, %ok_fb
    br %ok_fd, ok_exit, fail

ok_exit:
    ret 42

fail:
    ret 1
.endproc
