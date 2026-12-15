.target "x86_64-unknown-linux-gnu"

.type @Pair, struct
    .field i32
    .field i32
.endtype

.rodata @fmt_str, align 1
    .bytes "sum=%d\n", 0
.enddata

.proc extern @vprintf (%fmt: ptr, %ap: byval(va_list)) : i32, cc "c"

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @log_and_sum (%fmt: ptr, %n: i32, ...) : i32, cc "c"
entry:
    %ap = alloca va_list
    %ap2 = alloca va_list
    va_start %ap
    va_copy %ap2, %ap
    call @vprintf(%fmt, %ap2)
    va_end %ap2
    %pair = alloca @Pair
    va_arg_buf @Pair, %pair, %ap
    %first = va_arg.i32 %ap
    va_end %ap
    %f = addr @fmt_str
    call @printf(%f, %first, 42: i32, 3.1400000000000001: f64, %pair: byval(@Pair))
    ret %first
.endproc
