; MODE: HIR
; extern procedures cannot specify a section.
.target "x86_64-unknown-linux-gnu"

.proc extern @f () : void, cc "c", section ".mytext"
