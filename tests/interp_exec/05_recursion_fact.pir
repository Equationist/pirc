; EXPECT_OUT: 3628800
.target "x86_64-unknown-linux-gnu"

.rodata @fmt, align 1
    .bytes "%lld\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc @fact (%n: i64) : i64
entry:
    %base = cmp_le_s.i64 %n, 1
    br %base, one, rec
one:
    ret 1
rec:
    %n1 = sub.i64 %n, 1
    %sub = call @fact(%n1)
    %res = mul.i64 %n, %sub [trap_s]
    ret %res
.endproc

.proc export @main () : i32
entry:
    %r = call @fact(10)
    %f = addr @fmt
    call @printf(%f, %r)
    ret 0
.endproc
