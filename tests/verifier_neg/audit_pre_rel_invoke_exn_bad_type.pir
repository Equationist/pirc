; MODE: HIR
; invoke unwind exn placeholder must match a ptr(0) block parameter, not ptr(1).
.target "x86_64-unknown-linux-gnu"

.proc extern @may_throw () : void

.proc @f () : void
entry:
    invoke @may_throw(), then ok(), unwind catch(exn)
ok:
    ret
catch (%e: ptr(1)):
    ret
.endproc
