; Regression test for BE-P2-03:
; x86-64 AVX2 256-bit vector stack arguments must trigger 32-byte RSP alignment
; via max_out_args_align in x64_isel.c / x64_frame.c.
.target "x86_64-apple-darwin"

.proc extern @check_avx2_stack_align (%a0: f64, %a1: f64, %a2: f64, %a3: f64, %a4: f64, %a5: f64, %a6: f64, %a7: f64, %v8: v8f32) : i32, cc "c", nounwind

.proc @caller (%x: f32) : i32, nounwind, noinline
entry:
    %v = splat.v8f32 %x
    %r = call @check_avx2_stack_align(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, %v)
    ret %r
.endproc

.proc @pad_16 (%x: f32) : i32, nounwind, noinline
entry:
    %r1 = call @caller(%x)
    ret %r1
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r0 = call @caller(3.5)
    %r1 = call @pad_16(3.5)
    %bad = or.i32 %r0, %r1
    ret %bad
.endproc
