; EXPECT_OUT: hello X 2a 100% 3.14
.target "x86_64-unknown-linux-gnu"

.rodata @msg, align 1
    .bytes "hello", 0
.enddata
.rodata @fmt, align 1
    .bytes "%s %c %x %d%% %.2f\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @main () : i32
entry:
    %f = addr @fmt
    %m = addr @msg
    call @printf(%f, %m, 88: i32, 42: i32, 100: i32, 3.1415899999999999: f64)
    ret 0
.endproc
