; EXPECT_OUT: abab! 5 0
.target "x86_64-unknown-linux-gnu"

.rodata @src, align 1
    .bytes "abcd", 0
.enddata
.rodata @exp, align 1
    .bytes "abab!", 0
.enddata
.rodata @fmt, align 1
    .bytes "%s %lld %d\n", 0
.enddata

.proc extern @memcpy (%d: ptr, %s: ptr, %n: i64) : ptr, cc "c"

.proc extern @memmove (%d: ptr, %s: ptr, %n: i64) : ptr, cc "c"

.proc extern @memset (%d: ptr, %c: i32, %n: i64) : ptr, cc "c"

.proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c"

.proc extern @strlen (%s: ptr) : i64, cc "c"

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @main () : i32
entry:
    %buf = alloca.ptr 8, align 1
    call @memset(%buf, 0, 8)
    %s = addr @src
    call @memcpy(%buf, %s, 5)
    %b2 = ptr_add.i64 %buf, 2 [inbounds]
    call @memmove(%b2, %buf, 2)
    %b4 = ptr_add.i64 %buf, 4 [inbounds]
    store.i8 33, %b4, align 1
    %b5 = ptr_add.i64 %buf, 5 [inbounds]
    store.i8 0, %b5, align 1
    %len = call @strlen(%buf)
    %ep = addr @exp
    %cmp = call @memcmp(%buf, %ep, 6)
    %f = addr @fmt
    call @printf(%f, %buf, %len, %cmp)
    ret 0
.endproc
