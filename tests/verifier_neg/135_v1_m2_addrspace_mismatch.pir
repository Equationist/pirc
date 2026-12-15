; MODE: HIR
; V1-M2: Passing ptr<1> to ptr<0> parameter without addrspacecast is rejected.
.target "x86_64-unknown-linux-gnu"

.rodata @rom, i32, addrspace 1, align 4
    .i32 42
.enddata

.proc @take_ram (%p: ptr) : i32
entry:
    %v = load.i32 %p, align 4
    ret %v
.endproc

.proc export @f () : i32
entry:
    %p = addr @rom
    %r = call @take_ram(%p)
    ret %r
.endproc
