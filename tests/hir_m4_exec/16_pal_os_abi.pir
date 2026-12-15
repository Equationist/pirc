; EXPECT_EXIT: 0
; EXPECT_OUT: PAL_OK
.target "aarch64-apple-darwin"

.rodata @msg_ok, align 1
    .bytes "PAL_OK\n"
.enddata
.rodata @payload, align 1
    .bytes "HELLO_PAL"
.enddata

.proc extern @__pir_os_alloc (%sz: i64) : ptr, cc "c"

.proc extern @__pir_os_calloc (%n: i64, %sz: i64) : ptr, cc "c"

.proc extern @__pir_os_realloc (%p: ptr, %sz: i64) : ptr, cc "c"

.proc extern @__pir_os_free (%p: ptr) : void, cc "c"

.proc extern @__pir_os_clock_wall_ns () : i64, cc "c"

.proc extern @__pir_os_clock_mono_ns () : i64, cc "c"

.proc extern @__pir_os_temp_open (%path: ptr, %cap: i64) : i32, cc "c"

.proc extern @__pir_os_fd_write (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"

.proc extern @__pir_os_fd_read (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"

.proc extern @__pir_os_fd_seek (%fd: i32, %off: i64, %wh: i32) : i64, cc "c"

.proc extern @__pir_os_fd_size (%fd: i32) : i64, cc "c"

.proc extern @__pir_os_fd_close (%fd: i32) : i32, cc "c"

.proc extern @__pir_os_path_unlink (%path: ptr) : i32, cc "c"

.proc extern @__pir_os_mutex_new (%rec: i32) : ptr, cc "c"

.proc extern @__pir_os_mutex_lock (%m: ptr) : void, cc "c"

.proc extern @__pir_os_mutex_unlock (%m: ptr) : void, cc "c"

.proc extern @__pir_os_mutex_free (%m: ptr) : void, cc "c"

.proc export @main () : i32, cc "c"
entry:
    %p = call @__pir_os_calloc(4, 8)
    %z = load.i64 %p, align 8
    %c0 = cmp_ne.i64 %z, 0
    br %c0, fail, s1
s1:
    store.i64 123456789, %p, align 8
    %p2 = call @__pir_os_realloc(%p, 64)
    %v = load.i64 %p2, align 8
    call @__pir_os_free(%p2)
    %c1 = cmp_ne.i64 %v, 123456789
    br %c1, fail, s2
s2:
    %t1 = call @__pir_os_clock_mono_ns()
    %t2 = call @__pir_os_clock_mono_ns()
    %c2 = cmp_lt_s.i64 %t2, %t1
    br %c2, fail, s3
s3:
    %w = call @__pir_os_clock_wall_ns()
    %c3 = cmp_le_s.i64 %w, 0
    br %c3, fail, s4
s4:
    %mtx = call @__pir_os_mutex_new(1)
    call @__pir_os_mutex_lock(%mtx)
    call @__pir_os_mutex_lock(%mtx)
    call @__pir_os_mutex_unlock(%mtx)
    call @__pir_os_mutex_unlock(%mtx)
    call @__pir_os_mutex_free(%mtx)
    %tpath = alloca array(256, i8), align 8
    %rbuf = alloca array(32, i8), align 8
    %fd = call @__pir_os_temp_open(%tpath, 256)
    %badfd = cmp_lt_s.i32 %fd, 0
    br %badfd, fail, s5
s5:
    %pay = addr @payload
    %wn = call @__pir_os_fd_write(%fd, %pay, 9)
    %badw = cmp_ne.i64 %wn, 9
    br %badw, fail_close, s6
s6:
    %sz = call @__pir_os_fd_size(%fd)
    %badsz = cmp_ne.i64 %sz, 9
    br %badsz, fail_close, s7
s7:
    %pos = call @__pir_os_fd_seek(%fd, 0, 0)
    %badpos = cmp_ne.i64 %pos, 0
    br %badpos, fail_close, s8
s8:
    %rn = call @__pir_os_fd_read(%fd, %rbuf, 9)
    %badr = cmp_ne.i64 %rn, 9
    br %badr, fail_close, s9
s9:
    %b0 = load.i8 %rbuf, align 1
    %badb = cmp_ne.i8 %b0, 72
    br %badb, fail_close, s10
s10:
    %rc1 = call @__pir_os_fd_close(%fd)
    %rc2 = call @__pir_os_path_unlink(%tpath)
    %ok = addr @msg_ok
    %outn = call @__pir_os_fd_write(1, %ok, 7)
    ret 0
fail_close:
    %rc3 = call @__pir_os_fd_close(%fd)
    %rc4 = call @__pir_os_path_unlink(%tpath)
    jmp fail
fail:
    ret 1
.endproc
