.target "x86_64-unknown-linux-gnu"

.type @Point, struct
    .field i32
    .field i32
.endtype

.sig @BinOp (i32, i32) : i32, cc "c"

.proc extern @make_point (%out: retbuf(@Point), %x: i32, %y: i32) : void, cc "c"

.proc extern @point_area (%p: byval(@Point)) : i32, cc "c"

.proc export @_Z7run_abii (%cb: ptr, %k: i32) : i32, cc "c"
entry:
    %p = alloca @Point
    call @make_point(%p, %k, 10)
    %a = call @point_area(%p)
    %r = call_indirect @BinOp, %cb(%a, %k)
    ret %r
.endproc
