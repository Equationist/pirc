; MODE: LIR
; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: fadd.f64
; EXPECT_LIR_CONTAINS: fmul.f64
; EXPECT_LIR_FORBIDS: ret 0
; EXPECT_LIR_FORBIDS: ret -2147483648
.target "aarch64-apple-darwin"

.proc export @trap_div0 () : i32, cc "c", nounwind
entry:
    %r = div_s.i32 10, 0
    ret %r
.endproc

.proc export @trap_ovf () : i32, cc "c", nounwind
entry:
    %r = add.i32 2147483647, 1 [trap_s]
    ret %r
.endproc

.proc export @strict_ieee (%x: f64) : f64, cc "c", nounwind
entry:
    %a = fadd.f64 %x, 0.0
    %b = fmul.f64 %a, 0.0
    ret %b
.endproc
