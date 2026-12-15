; EXPECT_RET: 0
; Regression B3: 16 FP arguments (f64 and f32) with spill pressure across call & callee entry.
; On SPARC64, FP arg 13 occupies %f26 (which is also SPARC_SCRATCH_FP0); direct spill-reload
; and spill-store folding ensures arg 13 is never clobbered when reloading args 14..15 (%f28, %f30)
; or spilling incoming params 0..12 in the callee.
.target "aarch64-apple-darwin"

.proc @sum16_f64 (%a0: f64, %a1: f64, %a2: f64, %a3: f64, %a4: f64, %a5: f64, %a6: f64, %a7: f64, %a8: f64, %a9: f64, %a10: f64, %a11: f64, %a12: f64, %a13: f64, %a14: f64, %a15: f64) : f64, cc "c", nounwind, noinline
entry:
    ; Weight each argument distinctly so any swap or clobber is caught immediately:
    ; sum_{k=0..15} (k+1) * a_k
    %w0  = fmul.f64 %a0,  1.0
    %w1  = fmul.f64 %a1,  2.0
    %w2  = fmul.f64 %a2,  3.0
    %w3  = fmul.f64 %a3,  4.0
    %w4  = fmul.f64 %a4,  5.0
    %w5  = fmul.f64 %a5,  6.0
    %w6  = fmul.f64 %a6,  7.0
    %w7  = fmul.f64 %a7,  8.0
    %w8  = fmul.f64 %a8,  9.0
    %w9  = fmul.f64 %a9,  10.0
    %w10 = fmul.f64 %a10, 11.0
    %w11 = fmul.f64 %a11, 12.0
    %w12 = fmul.f64 %a12, 13.0
    %w13 = fmul.f64 %a13, 14.0
    %w14 = fmul.f64 %a14, 15.0
    %w15 = fmul.f64 %a15, 16.0

    %s0  = fadd.f64 %w0,  %w1
    %s1  = fadd.f64 %s0,  %w2
    %s2  = fadd.f64 %s1,  %w3
    %s3  = fadd.f64 %s2,  %w4
    %s4  = fadd.f64 %s3,  %w5
    %s5  = fadd.f64 %s4,  %w6
    %s6  = fadd.f64 %s5,  %w7
    %s7  = fadd.f64 %s6,  %w8
    %s8  = fadd.f64 %s7,  %w9
    %s9  = fadd.f64 %s8,  %w10
    %s10 = fadd.f64 %s9,  %w11
    %s11 = fadd.f64 %s10, %w12
    %s12 = fadd.f64 %s11, %w13
    %s13 = fadd.f64 %s12, %w14
    %s14 = fadd.f64 %s13, %w15
    ret %s14
.endproc

.proc @sum16_f32 (%a0: f32, %a1: f32, %a2: f32, %a3: f32, %a4: f32, %a5: f32, %a6: f32, %a7: f32, %a8: f32, %a9: f32, %a10: f32, %a11: f32, %a12: f32, %a13: f32, %a14: f32, %a15: f32) : f32, cc "c", nounwind, noinline
entry:
    %w0  = fmul.f32 %a0,  1.0
    %w1  = fmul.f32 %a1,  2.0
    %w2  = fmul.f32 %a2,  3.0
    %w3  = fmul.f32 %a3,  4.0
    %w4  = fmul.f32 %a4,  5.0
    %w5  = fmul.f32 %a5,  6.0
    %w6  = fmul.f32 %a6,  7.0
    %w7  = fmul.f32 %a7,  8.0
    %w8  = fmul.f32 %a8,  9.0
    %w9  = fmul.f32 %a9,  10.0
    %w10 = fmul.f32 %a10, 11.0
    %w11 = fmul.f32 %a11, 12.0
    %w12 = fmul.f32 %a12, 13.0
    %w13 = fmul.f32 %a13, 14.0
    %w14 = fmul.f32 %a14, 15.0
    %w15 = fmul.f32 %a15, 16.0

    %s0  = fadd.f32 %w0,  %w1
    %s1  = fadd.f32 %s0,  %w2
    %s2  = fadd.f32 %s1,  %w3
    %s3  = fadd.f32 %s2,  %w4
    %s4  = fadd.f32 %s3,  %w5
    %s5  = fadd.f32 %s4,  %w6
    %s6  = fadd.f32 %s5,  %w7
    %s7  = fadd.f32 %s6,  %w8
    %s8  = fadd.f32 %s7,  %w9
    %s9  = fadd.f32 %s8,  %w10
    %s10 = fadd.f32 %s9,  %w11
    %s11 = fadd.f32 %s10, %w12
    %s12 = fadd.f32 %s11, %w13
    %s13 = fadd.f32 %s12, %w14
    %s14 = fadd.f32 %s13, %w15
    ret %s14
.endproc

.proc @caller_f64 (%base: f64) : f64, cc "c", nounwind, noinline
entry:
    ; Materialize 16 distinct live f64 values simultaneously to force FP spills on SPARC64
    %v0  = fadd.f64 %base, 1.0
    %v1  = fadd.f64 %base, 2.0
    %v2  = fadd.f64 %base, 3.0
    %v3  = fadd.f64 %base, 4.0
    %v4  = fadd.f64 %base, 5.0
    %v5  = fadd.f64 %base, 6.0
    %v6  = fadd.f64 %base, 7.0
    %v7  = fadd.f64 %base, 8.0
    %v8  = fadd.f64 %base, 9.0
    %v9  = fadd.f64 %base, 10.0
    %v10 = fadd.f64 %base, 11.0
    %v11 = fadd.f64 %base, 12.0
    %v12 = fadd.f64 %base, 13.0
    %v13 = fadd.f64 %base, 14.0
    %v14 = fadd.f64 %base, 15.0
    %v15 = fadd.f64 %base, 16.0
    %r1 = call @sum16_f64(%v0, %v1, %v2, %v3, %v4, %v5, %v6, %v7, %v8, %v9, %v10, %v11, %v12, %v13, %v14, %v15)
    ; Also keep %v13, %v14, %v15 live across the first call to force spills into stack slots
    %r2 = fadd.f64 %r1, %v13
    %r3 = fadd.f64 %r2, %v14
    %r4 = fadd.f64 %r3, %v15
    ret %r4
.endproc

.proc @caller_f32 (%base: f32) : f32, cc "c", nounwind, noinline
entry:
    %v0  = fadd.f32 %base, 1.0
    %v1  = fadd.f32 %base, 2.0
    %v2  = fadd.f32 %base, 3.0
    %v3  = fadd.f32 %base, 4.0
    %v4  = fadd.f32 %base, 5.0
    %v5  = fadd.f32 %base, 6.0
    %v6  = fadd.f32 %base, 7.0
    %v7  = fadd.f32 %base, 8.0
    %v8  = fadd.f32 %base, 9.0
    %v9  = fadd.f32 %base, 10.0
    %v10 = fadd.f32 %base, 11.0
    %v11 = fadd.f32 %base, 12.0
    %v12 = fadd.f32 %base, 13.0
    %v13 = fadd.f32 %base, 14.0
    %v14 = fadd.f32 %base, 15.0
    %v15 = fadd.f32 %base, 16.0
    %r1 = call @sum16_f32(%v0, %v1, %v2, %v3, %v4, %v5, %v6, %v7, %v8, %v9, %v10, %v11, %v12, %v13, %v14, %v15)
    %r2 = fadd.f32 %r1, %v13
    %r3 = fadd.f32 %r2, %v14
    %r4 = fadd.f32 %r3, %v15
    ret %r4
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; With base=0: sum_{k=1..16} k^2 = 16*17*33/6 = 1496; plus 14+15+16 = 45 => 1541
    %d = call @caller_f64(0.0)
    %di = fptosi.i32 %d
    %ok1 = cmp_eq.i32 %di, 1541
    br %ok1, test_f32, fail1

test_f32:
    %f = call @caller_f32(0.0)
    %fi = fptosi.i32 %f
    %ok2 = cmp_eq.i32 %fi, 1541
    br %ok2, pass, fail2

fail1:
    ret 1
fail2:
    ret 2
pass:
    ret 0
.endproc
