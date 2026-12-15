; EXPECT_OUT: 4 1 -3 -1
.target "x86_64-unknown-linux-gnu"

.rodata @fmt, align 1
    .bytes "%llu %llu %lld %lld\n", 0
.enddata

.proc extern @__pir_udivti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c"

.proc extern @__pir_umodti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c"

.proc extern @__pir_divti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c"

.proc extern @__pir_modti3 (%out: ptr, %alo: i64, %ahi: i64, %blo: i64, %bhi: i64) : void, cc "c"

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @main () : i32
entry:
    %out = alloca.ptr 16, align 8
    %d = const.i64 4611686018427387904
    call @__pir_udivti3(%out, 1, 1, %d, 0)
    %q = load.i64 %out, align 8
    call @__pir_umodti3(%out, 1, 1, %d, 0)
    %r = load.i64 %out, align 8
    call @__pir_divti3(%out, -10, -1, 3, 0)
    %sq = load.i64 %out, align 8
    call @__pir_modti3(%out, -10, -1, 3, 0)
    %sr = load.i64 %out, align 8
    %f = addr @fmt
    call @printf(%f, %q, %r, %sq, %sr)
    ret 0
.endproc
