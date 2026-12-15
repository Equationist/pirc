; MODE: HIR
; extern function with mismatched signext parameter/return attr must not merge with definition.
.target "x86_64-unknown-linux-gnu"

.proc extern @f (%x: i8 signext) : i8, signext, cc "c"
.proc export @f (%x: i8) : i8, cc "c"
entry:
    ret %x
.endproc
