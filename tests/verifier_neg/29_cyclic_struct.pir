; MODE: HIR
; EXPECT_ERR: recursive/cyclic aggregate type '@Node'
.target "x86_64-unknown-linux-gnu"

.type @Node, struct
    .field i32
    .field @Node
.endtype

.proc @bad () : void
entry:
    ret
.endproc
