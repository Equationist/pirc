; EXPECT_OUT: 32 32 24 3 5 78563412 -4 16
.target "x86_64-unknown-linux-gnu"

.rodata @fmt, align 1
    .bytes "%u %u %u %u %u %x %d %u\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @main () : i32
entry:
    %z = const.i32 0
    %lz0 = clz.i32 %z
    %tz0 = ctz.i32 %z
    %v = const.i32 248
    %lz = clz.i32 %v [nonzero]
    %tz = ctz.i32 %v [nonzero]
    %pc = popcnt.i32 %v
    %hex = const.i32 305419896
    %sw = bswap.i32 %hex
    %neg = const.i32 -16
    %ar = sar.i32 %neg, 2
    %sh = shl.i32 1, 36
    %f = addr @fmt
    call @printf(%f, %lz0, %tz0, %lz, %tz, %pc, %sw, %ar, %sh)
    ret 0
.endproc
