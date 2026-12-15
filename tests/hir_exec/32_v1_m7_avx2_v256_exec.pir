; EXPECT: 0
; End-to-end 256-bit SIMD test (exercises native x86-64 AVX2 YMM codegen under
; --caps=avx2 as well as portable 128-bit splitting on ARM64 / SSE2 / scalar).

.proc @vec_axpy (%a: v8i32, %b: v8i32, %k: i32) : v8i32, nounwind
entry:
    %vk = splat.v8i32 %k
    %p = mul.v8i32 %a, %vk
    %s = add.v8i32 %p, %b
    ret %s
.endproc

.proc export @main () : i32
entry:
    %a0 = splat.v8i32 3
    %a1 = insert.v8i32 %a0, 10, 5
    %b0 = splat.v8i32 7
    %b1 = insert.v8i32 %b0, 2, 5
    %r = call @vec_axpy(%a1, %b1, 4)
    %e0 = extract.v8i32 %r, 0
    %e5 = extract.v8i32 %r, 5
    %ok0 = cmp_eq.i32 %e0, 19
    %ok1 = cmp_eq.i32 %e5, 42
    %m0 = and.i8 %ok0, %ok1
    br %m0, f32_test, fail1
f32_test:
    %buf = alloca v8f32, align 32
    %fv = sitofp.v8f32 %r
    %two = splat.v8f32 2.0
    %fd = fmul.v8f32 %fv, %two
    %cmp = fcmp_ogt.v8f32 %fd, %two
    %z = splat.v8f32 0.0
    %sel = select.v8f32 %cmp, %fd, %z
    store.v8f32 %sel, %buf, align 32
    %ld = load.v8f32 %buf, align 32
    %iv = fptosi.v8i32 %ld [unsafe]
    %f0 = extract.v8i32 %iv, 0
    %f5 = extract.v8i32 %iv, 5
    %ok2 = cmp_eq.i32 %f0, 38
    %ok3 = cmp_eq.i32 %f5, 84
    %m1 = and.i8 %ok2, %ok3
    br %m1, f64_test, fail2
f64_test:
    %d0 = splat.v4f64 1.5
    %d1 = insert.v4f64 %d0, 4.5, 3
    %dn = fneg.v4f64 %d1
    %ds = fadd.v4f64 %d1, %dn
    %dl = extract.v4f64 %ds, 3
    %ok4 = fcmp_oeq.f64 %dl, 0.0
    br %ok4, done, fail3
done:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
.endproc
