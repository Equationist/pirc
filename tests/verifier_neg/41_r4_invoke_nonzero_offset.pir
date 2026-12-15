.target "aarch64-apple-darwin"

.proc extern @callee () : void, cc "c"

.proc @f () : void, cc "c"
entry:
    invoke @callee + 4(), then ok, unwind lp(exn)
ok:
    ret
lp (%e: ptr):
    resume %e
.endproc
