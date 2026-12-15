; Regression for Issues 11 & 12: exact single-rounded IEEE-754 fma/fmaf and
; exact round/roundf (ties away from zero, no x+0.5 double rounding, signed zero).
; Uses noinline identity barriers so -O2 exercises live backend/Wasm calls as well
; as direct constant-folding paths.
; EXPECT_RET: 42

.proc @id_f64 (%x: f64) : f64, cc "internal", noinline
entry:
    ret %x
.endproc

.proc @id_f32 (%x: f32) : f32, cc "internal", noinline
entry:
    ret %x
.endproc

.proc @check_f64_bits (%val: f64, %want: i64) : i8, cc "internal"
entry:
    %got = bitcast.i64 %val
    %eq = cmp_eq.i64 %got, %want
    ret %eq
.endproc

.proc @check_f32_bits (%val: f32, %want: i32) : i8, cc "internal"
entry:
    %got = bitcast.i32 %val
    %eq = cmp_eq.i32 %got, %want
    ret %eq
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; Issue 11: fma.f64 exact cancellation: (1 + 2^-27)*(1 - 2^-27) - 1 = -2^-54
    %fa = call @id_f64(0x1.0000002p+0)
    %fb = call @id_f64(0x1.ffffffcp-1)
    %fc = call @id_f64(-1.0)
    %fma64 = fma.f64 %fa, %fb, %fc
    %c1 = call @check_f64_bits(%fma64, 0xbc90000000000000)
    br %c1, t1_const, fail

t1_const:
    %fma64c = fma.f64 0x1.0000002p+0, 0x1.ffffffcp-1, -1.0
    %c1c = call @check_f64_bits(%fma64c, 0xbc90000000000000)
    br %c1c, t2, fail

t2:
    ; fma.f32 exact cancellation: (1 + 2^-13)*(1 - 2^-13) - 1 = -2^-26
    %fa32 = call @id_f32(0x1.0008p+0)
    %fb32 = call @id_f32(0x1.fffp-1)
    %fc32 = call @id_f32(-1.0)
    %fma32 = fma.f32 %fa32, %fb32, %fc32
    %c2 = call @check_f32_bits(%fma32, 0xb2800000)
    br %c2, t3, fail

t3:
    ; Issue 12: round.f64 largest double < 0.5 must round to +0.0 (not 1.0)
    %v1 = call @id_f64(0x1.fffffffffffffp-2)
    %r1 = round.f64 %v1
    %c3 = call @check_f64_bits(%r1, 0x0000000000000000)
    br %c3, t3_const, fail

t3_const:
    %r1c = round.f64 0x1.fffffffffffffp-2
    %c3c = call @check_f64_bits(%r1c, 0x0000000000000000)
    br %c3c, t4, fail

t4:
    ; round.f64 largest magnitude negative double > -0.5 must round to -0.0
    %v2 = call @id_f64(-0x1.fffffffffffffp-2)
    %r2 = round.f64 %v2
    %c4 = call @check_f64_bits(%r2, 0x8000000000000000)
    br %c4, t5, fail

t5:
    ; round.f64 at and above +/-0.5
    %v3 = call @id_f64(0.5)
    %r3 = round.f64 %v3
    %c5 = call @check_f64_bits(%r3, 0x3ff0000000000000)
    br %c5, t6, fail

t6:
    %v4 = call @id_f64(-0.5)
    %r4 = round.f64 %v4
    %c6 = call @check_f64_bits(%r4, 0xbff0000000000000)
    br %c6, t7, fail

t7:
    %v5 = call @id_f64(0x1.0000000000001p-1)
    %r5 = round.f64 %v5
    %c7 = call @check_f64_bits(%r5, 0x3ff0000000000000)
    br %c7, t8, fail

t8:
    %v6 = call @id_f64(-0x1.0000000000001p-1)
    %r6 = round.f64 %v6
    %c8 = call @check_f64_bits(%r6, 0xbff0000000000000)
    br %c8, t9, fail

t9:
    ; round.f64 preserves -0.0
    %v7 = call @id_f64(f64:0x8000000000000000)
    %r7 = round.f64 %v7
    %c9 = call @check_f64_bits(%r7, 0x8000000000000000)
    br %c9, t10, fail

t10:
    ; round.f64 must not corrupt large odd integer 2^52 + 1 = 4503599627370497.0
    %v8 = call @id_f64(f64:0x4330000000000001)
    %r8 = round.f64 %v8
    %c10 = call @check_f64_bits(%r8, 0x4330000000000001)
    br %c10, t11, fail

t11:
    ; round.f32 below, at, above +/-0.5 and -0.0
    %vf1 = call @id_f32(0x1.fffffep-2)
    %rf1 = round.f32 %vf1
    %c11 = call @check_f32_bits(%rf1, 0x00000000)
    br %c11, t12, fail

t12:
    %vf2 = call @id_f32(-0x1.fffffep-2)
    %rf2 = round.f32 %vf2
    %c12 = call @check_f32_bits(%rf2, 0x80000000)
    br %c12, t13, fail

t13:
    %vf3 = call @id_f32(0.5)
    %rf3 = round.f32 %vf3
    %c13 = call @check_f32_bits(%rf3, 0x3f800000)
    br %c13, t14, fail

t14:
    %vf4 = call @id_f32(-0.5)
    %rf4 = round.f32 %vf4
    %c14 = call @check_f32_bits(%rf4, 0xbf800000)
    br %c14, t15, fail

t15:
    %vf5 = call @id_f32(f32:0x80000000)
    %rf5 = round.f32 %vf5
    %c15 = call @check_f32_bits(%rf5, 0x80000000)
    br %c15, pass, fail

pass:
    ret 42

fail:
    ret 7
.endproc
