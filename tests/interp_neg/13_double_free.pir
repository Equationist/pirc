; EXPECT_KIND: ub
.target "x86_64-unknown-linux-gnu"

.proc extern @malloc (%n: i64) : ptr, cc "c"

.proc extern @free (%p: ptr) : void, cc "c"

.proc export @main () : i32
entry:
    %p = call @malloc(16)
    call @free(%p)
    call @free(%p)
    ret 0
.endproc
