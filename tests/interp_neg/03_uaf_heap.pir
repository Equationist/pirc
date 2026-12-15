; EXPECT_KIND: ub
.target "x86_64-unknown-linux-gnu"

.proc extern @malloc (%n: i64) : ptr, cc "c"

.proc extern @free (%p: ptr) : void, cc "c"

.proc export @main () : i32
entry:
    %p = call @malloc(4)
    store.i32 7, %p, align 4
    call @free(%p)
    %v = load.i32 %p, align 4
    ret %v
.endproc
