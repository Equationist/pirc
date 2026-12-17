; WASI smoke test 1: synthesized _start + exit code + putchar, __pir_putc, puts,
; __pir_puti64 (0, positive, negative, INT64_MIN), write, __pir_os_fd_write.
; EXPECT_RC: 42
; EXPECT_OUT: Hi!\nhello wasi\n0 -123456789 9876543210 -9223372036854775808\nRAW+PAL\n
.target "wasm32-unknown-wasi"

.rodata @s_hello, align 1
    .bytes "hello wasi", 0
.enddata

.rodata @s_raw, align 1
    .bytes "RAW+", 0
.enddata

.rodata @s_pal, align 1
    .bytes "PAL\n", 0
.enddata

.proc extern @putchar (%c: i32) : i32, cc "c"
.proc extern @__pir_putc (%c: i32) : void, cc "c"
.proc extern @puts (%s: ptr) : i32, cc "c"
.proc extern @__pir_puti64 (%v: i64) : void, cc "c"
.proc extern @write (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"
.proc extern @__pir_os_fd_write (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"

.proc export @main () : i32, cc "c", nounwind
entry:
    ; putchar & __pir_putc
    call @putchar(72)    ; 'H'
    call @__pir_putc(105) ; 'i'
    call @putchar(33)    ; '!'
    call @__pir_putc(10) ; '\n'

    ; puts
    %sh = addr @s_hello
    call @puts(%sh)

    ; __pir_puti64: 0, -123456789, 9876543210, INT64_MIN
    call @__pir_puti64(0)
    call @__pir_putc(32)
    %neg = const.i64 -123456789
    call @__pir_puti64(%neg)
    call @__pir_putc(32)
    %pos = const.i64 9876543210
    call @__pir_puti64(%pos)
    call @__pir_putc(32)
    %imin = const.i64 -9223372036854775808
    call @__pir_puti64(%imin)
    call @__pir_putc(10)

    ; write & __pir_os_fd_write
    %sr = addr @s_raw
    %w1 = call @write(1, %sr, 4)
    %ok1 = cmp_eq.i64 %w1, 4
    br %ok1, step2, fail

step2:
    %sp = addr @s_pal
    %w2 = call @__pir_os_fd_write(1, %sp, 4)
    %ok2 = cmp_eq.i64 %w2, 4
    br %ok2, ok, fail

ok:
    ret 42
fail:
    ret 1
.endproc
