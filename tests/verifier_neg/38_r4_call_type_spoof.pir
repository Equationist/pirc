.target "aarch64-apple-darwin"

.proc extern @ext_f (i32, ...) : void, cc "c"

.proc @f (%x: i64) : void, cc "c"
entry:
    call @ext_f(0, %x: f64)
    ret
.endproc
