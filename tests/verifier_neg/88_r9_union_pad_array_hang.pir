.target "x86_64-unknown-linux-gnu"

.type @Pad4, layout, size 4, align 1
.endtype
.type @U, union
    .field @Pad4
    .field i32
.endtype
.type @A, array, 200000000, @U

.data @g, @A, align 4
    .bytes 1
.enddata

.proc export @f () : i32
entry:
    ret 0
.endproc
