; MODE: HIR
; extern globals cannot specify a section.
.target "x86_64-unknown-linux-gnu"

.data extern @g, i32, section ".mysec"
