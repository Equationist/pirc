; MODE: LIR
; Expected failure: LIR forbids iptr in ptrtoint and i128 in atomic_load.
.target "x86_64-unknown-linux-gnu"

.proc export @bad_lir_atomic (%p: ptr) : i128
entry:
    %v = atomic_load.i128 %p [acquire]
    ret %v
.endproc
