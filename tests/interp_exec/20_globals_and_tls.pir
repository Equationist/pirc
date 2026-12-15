; EXPECT_OUT: 47 77
.target "x86_64-unknown-linux-gnu"

.sig @Op (i32) : i32, cc "c"

.rodata @fmt, align 1
    .bytes "%d %d\n", 0
.enddata
.rodata @vtable, align 8
    .ptr @add_five
.enddata
.data @g_num, i32, align 4
    .i32 42
.enddata
.tls @t_val, i32, align 4
    .i32 77
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @add_five (%x: i32) : i32, cc "c"
entry:
    %r = add.i32 %x, 5
    ret %r
.endproc

.proc export @main () : i32
entry:
    %vt = addr @vtable
    %fn = load.ptr %vt, align 8
    %gp = addr @g_num
    %gv = load.i32 %gp, align 4
    %res = call_indirect @Op, %fn(%gv)
    %tp = addr @t_val
    %tv = load.i32 %tp, align 4
    %f = addr @fmt
    call @printf(%f, %res, %tv)
    ret 0
.endproc
