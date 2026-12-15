; EXPECT_KIND: ub
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32
entry:
    %p = alloca.ptr 8, align 8
    store.i64 0, %p, align 8
    %q = ptr_add.i64 %p, 1 [inbounds]
    %v = load.i32 %q, align 4
    ret %v
.endproc
