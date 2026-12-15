; MODE: HIR
; null with explicit non-pointer type annotation must be rejected.
.target "x86_64-unknown-linux-gnu"

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"
.rodata @fmt, align 1
    .bytes "%d\n", 0
.enddata

.proc @f () : i32
entry:
    %r = call @printf(@fmt, null: i32)
    ret %r
.endproc
