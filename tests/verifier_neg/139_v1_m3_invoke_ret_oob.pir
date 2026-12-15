.target "aarch64-apple-darwin"

.proc @pair () : (i64, i64)
entry:
    ret 1, 2
.endproc

.proc export @main () : i32, cc "c"
entry:
    invoke @pair(), then ok(ret.0, ret.2), unwind err(exn)
ok (%a: i64, %b: i64):
    ret 0
err (%e: ptr):
    ret 1
.endproc
