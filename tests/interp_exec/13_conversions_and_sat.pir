; EXPECT_OUT: 0 127 -128 255 3f800000
.target "x86_64-unknown-linux-gnu"

.rodata @fmt, align 1
    .bytes "%d %d %d %u %x\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @main () : i32
entry:
    %n = fptosi.i32 nan
    %hi = fptosi.i8 999.0
    %lo = fptosi.i8 -999.0
    %uh = fptoui.i8 500.0
    %h32 = sext.i32 %hi
    %l32 = sext.i32 %lo
    %u32 = zext.i32 %uh
    %f1 = const.f32 1.0
    %bc = bitcast.i32 %f1
    %f = addr @fmt
    call @printf(%f, %n, %h32, %l32, %u32, %bc)
    ret 0
.endproc
