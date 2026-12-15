; MODE: HIR
; EXPECT_RET: 42
; Regression (Audit Issue 08): __pir_os_sleep_ns handles non-positive durations
; immediately and honors positive sleep durations without truncating.

.target "x86_64-unknown-linux-gnu"

.proc extern @__pir_os_clock_mono_ns () : i64, cc "c"
.proc extern @__pir_os_sleep_ns (%ns: i64) : void, cc "c"

.proc export @main () : i32, cc "c", nounwind
entry:
    ; Non-positive durations must return immediately without failing.
    call @__pir_os_sleep_ns(0)
    call @__pir_os_sleep_ns(-1000000)

    ; Positive 50ms sleep should elapse at least 40ms.
    %t0 = call @__pir_os_clock_mono_ns()
    call @__pir_os_sleep_ns(50000000)
    %t1 = call @__pir_os_clock_mono_ns()
    %dt = sub.i64 %t1, %t0
    %ok = cmp_ge_s.i64 %dt, 40000000
    br %ok, ok_exit, fail

ok_exit:
    ret 42

fail:
    ret 1
.endproc
