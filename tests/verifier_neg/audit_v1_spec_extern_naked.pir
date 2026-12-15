; MODE: HIR
; extern procedures cannot carry the naked attribute.
.target "x86_64-unknown-linux-gnu"

.proc extern @f () : void, cc "c", naked
