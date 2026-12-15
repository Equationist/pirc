; MODE: HIR
; AVR forbids nonzero offset on function pointer relocation, including 1-hop function aliases.
.target "avr-unknown-none"

.proc export @f () : void
entry:
    ret
.endproc

.alias export @fa, @f

.rodata @tbl, align 2
    .ptr @fa + 2
.enddata
