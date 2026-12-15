; EXPECT_KIND: ub
.target "x86_64-unknown-linux-gnu"

.rodata @ro, align 1
    .bytes "const", 0
.enddata

.proc export @main () : i32
entry:
    %p = addr @ro
    store.i8 65, %p, align 1
    ret 0
.endproc
