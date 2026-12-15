; MODE: HIR
; Direct call : @Sig override must match the callee's calling convention.
.target "x86_64-unknown-linux-gnu"

.sig @CSig (i32) : i32, cc "c"

.proc @callee (%x: i32) : i32
entry:
    ret %x
.endproc

.proc @caller () : i32
entry:
    %r = call @callee : @CSig(1)
    ret %r
.endproc
