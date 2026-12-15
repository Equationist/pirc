; EXPECT_KIND: ub
.target "x86_64-unknown-linux-gnu"

; Regression test: double free of a PAL mutex handle must be caught as UB.

.proc extern @__pir_os_mutex_new (%rec: i32) : ptr, cc "c"
.proc extern @__pir_os_mutex_free (%mtx: ptr) : void, cc "c"

.proc export @main () : i32
entry:
    %m = call @__pir_os_mutex_new(0)
    call @__pir_os_mutex_free(%m)
    call @__pir_os_mutex_free(%m)
    ret 0
.endproc
