.target "aarch64-apple-darwin"

.type @S, struct
    .field i64
    .field i64
.endtype

.proc @f (%p: byval(@S) stack_align 16) : void, cc "c"
entry:
    ret
.endproc

.proc export @main () : i32
entry:
    ret 0
.endproc
