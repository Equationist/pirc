; MODE: HIR
; EXPECT_RET: 0
; Regression for pre-release audit: 512-bit cross-width vector casts must not overflow
; dst_cur[] when split into 8 pieces (e.g. max_simd_bits == 64 or scalarized).
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %b0 = splat.v16i8 3
    %b1 = insert.v16i8 %b0, -5, 1
    %b2 = insert.v16i8 %b1, 120, 15
    %w  = sext.v16i32 %b2
    %e0 = extract.v16i32 %w, 0
    %e1 = extract.v16i32 %w, 1
    %e15 = extract.v16i32 %w, 15
    %f  = sitofp.v16f32 %w
    %wi = fptosi.v16i32 %f
    %t  = trunc.v16i8 %wi
    %t1 = extract.v16i8 %t, 1
    %t15 = extract.v16i8 %t, 15
    %c0 = cmp_eq.i32 %e0, 3
    %c1 = cmp_eq.i32 %e1, -5
    %c2 = cmp_eq.i32 %e15, 120
    %c3 = cmp_eq.i8 %t1, -5
    %c4 = cmp_eq.i8 %t15, 120
    %a0 = and.i8 %c0, %c1
    %a1 = and.i8 %c2, %c3
    %a2 = and.i8 %a0, %a1
    %ok = and.i8 %a2, %c4
    %r  = select.i32 %ok, 0, 1
    ret %r
.endproc
