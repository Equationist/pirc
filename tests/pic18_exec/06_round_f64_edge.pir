; Regression: IEEE-754 round.f64 edge cases (0.5 - ulp, 2^52 + 1, -0.0, +/-0.5).
.target "pic18-unknown-elf"

.rodata @fmt, align 1
    .bytes "R=%lld,%lld,%lld,%lld\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c", nounwind

.proc @main () : i32, nounwind
entry:
    %b1 = const.i64 4602678819172646911
    %x1 = bitcast.f64 %b1
    %r1 = round.f64 %x1
    %o1 = bitcast.i64 %r1
    %b2 = const.i64 4841369599423283201
    %x2 = bitcast.f64 %b2
    %r2 = round.f64 %x2
    %o2 = bitcast.i64 %r2
    %b3 = const.i64 9223372036854775808
    %x3 = bitcast.f64 %b3
    %r3 = round.f64 %x3
    %o3 = bitcast.i64 %r3
    %b4 = const.i64 13826050856027422720
    %x4 = bitcast.f64 %b4
    %r4 = round.f64 %x4
    %o4 = bitcast.i64 %r4
    %fp = addr @fmt
    %_ = call @printf(%fp, %o1, %o2, %o3, %o4)
    ret 0
.endproc
