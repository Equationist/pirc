; MODE: HIR
; EXPECT_RET: 0
; Regression for R2-L4: fma.f16 must perform single IEEE-754 rounding (via f64 + round-to-odd)
; instead of double-rounding through f32.

.proc export @main () : i32, cc "c", nounwind
entry:
    %a1 = const.f16 f16:0x6156
    %b1 = const.f16 f16:0x4600
    %c1 = bitcast.f16 1024
    %r1 = fma.f16 %a1, %b1, %c1
    %bits1 = bitcast.i16 %r1
    %ok1 = cmp_eq.i16 %bits1, 27649
    %a2 = const.f16 f16:0xe156
    %c2 = bitcast.f16 33792
    %r2 = fma.f16 %a2, %b1, %c2
    %bits2 = bitcast.i16 %r2
    %ok2 = cmp_eq.i16 %bits2, 60417
    %c3 = const.f16 f16:0x0000
    %r3 = fma.f16 %a1, %b1, %c3
    %bits3 = bitcast.i16 %r3
    %ok3 = cmp_eq.i16 %bits3, 27648
    %t0 = and.i8 %ok1, %ok2
    %ok = and.i8 %t0, %ok3
    %ret = select.i32 %ok, 0, 1
    ret %ret
.endproc
