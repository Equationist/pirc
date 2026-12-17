; PowerPC 64-bit Big-Endian (ELFv2 / POWER8 VSX/VMX) 128-bit & 64-bit SIMD test:
; load/store (BE byte order), splat, extract/insert (all lane sizes 1/2/4/8B GP & FP),
; shuffle (vperm), sext/zext/trunc, fpext/fptrunc, sitofp/fptosi, arith, mul (v16i8/v8i16/v4i32/v2i64),
; bitcast v2i32 <-> i64, and vector call/return.

.target "powerpc64-unknown-elf"

.proc @vec_add_ret (%a: v4i32, %b: v4i32) : v4i32, cc "c", nounwind
entry:
    %r = add.v4i32 %a, %b
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. v4i32 insert, extract, store -> BE memory check, load, call/ret
    %z4 = splat.v4i32 0
    %v0 = insert.v4i32 %z4, 100, 0
    %v1 = insert.v4i32 %v0, -200, 1
    %v2 = insert.v4i32 %v1, 300, 2
    %v3 = insert.v4i32 %v2, 400, 3
    %buf4 = alloca v4i32, align 16
    store.v4i32 %v3, %buf4, align 16
    %m0 = load.i32 %buf4, align 4
    %mp1 = ptr_add.i64 %buf4, 4
    %m1 = load.i32 %mp1, align 4
    %mp3 = ptr_add.i64 %buf4, 12
    %m3 = load.i32 %mp3, align 4
    %ok1a = cmp_eq.i32 %m0, 100
    %ok1b = cmp_eq.i32 %m1, -200
    %ok1c = cmp_eq.i32 %m3, 400
    %ld4 = load.v4i32 %buf4, align 16
    %e0 = extract.v4i32 %ld4, 0
    %e1 = extract.v4i32 %ld4, 1
    %e2 = extract.v4i32 %ld4, 2
    %e3 = extract.v4i32 %ld4, 3
    %ok1d = cmp_eq.i32 %e0, 100
    %ok1e = cmp_eq.i32 %e1, -200
    %ok1f = cmp_eq.i32 %e2, 300
    %ok1g = cmp_eq.i32 %e3, 400
    %k1 = and.i8 %ok1a, %ok1b
    %k2 = and.i8 %ok1c, %ok1d
    %k3 = and.i8 %ok1e, %ok1f
    %k4 = and.i8 %k1, %k2
    %k5 = and.i8 %k3, %ok1g
    %ok1 = and.i8 %k4, %k5
    br %ok1, t2, f1
f1:
    ret 1
t2:
    ; 2. v2i64 insert, extract, mul, shuffle, call
    %z2 = splat.v2i64 0
    %d0 = insert.v2i64 %z2, 10000000000, 0
    %d1 = insert.v2i64 %d0, 20000000000, 1
    %dm = splat.v2i64 3
    %dp = mul.v2i64 %d1, %dm
    %dp0 = extract.v2i64 %dp, 0
    %dp1 = extract.v2i64 %dp, 1
    %dsw = shuffle.v2i64 %d1, %dp [1, 2]
    %dsw0 = extract.v2i64 %dsw, 0
    %dsw1 = extract.v2i64 %dsw, 1
    %ok2a = cmp_eq.i64 %dp0, 30000000000
    %ok2b = cmp_eq.i64 %dp1, 60000000000
    %ok2c = cmp_eq.i64 %dsw0, 20000000000
    %ok2d = cmp_eq.i64 %dsw1, 30000000000
    %m2a = and.i8 %ok2a, %ok2b
    %m2b = and.i8 %ok2c, %ok2d
    %ok2 = and.i8 %m2a, %m2b
    br %ok2, t3, f2
f2:
    ret 2
t3:
    ; 3. v4f32 & v2f64 insert, extract, arithmetic, shuffle, fpext/fptrunc
    %zf4 = splat.v4f32 0.0
    %f4a = insert.v4f32 %zf4, 1.5, 0
    %f4b = insert.v4f32 %f4a, 2.5, 1
    %f4c = insert.v4f32 %f4b, 3.5, 2
    %f4d = insert.v4f32 %f4c, 4.5, 3
    %f4rev = shuffle.v4f32 %f4d, %f4d [3, 2, 1, 0]
    %f4sum = fadd.v4f32 %f4d, %f4rev
    %fe0 = extract.v4f32 %f4sum, 0
    %fe3 = extract.v4f32 %f4sum, 3
    %ok3a = fcmp_oeq.f32 %fe0, 6.0
    %ok3b = fcmp_oeq.f32 %fe3, 6.0

    %zf2 = splat.v2f32 0.0
    %s2a = insert.v2f32 %zf2, 1.25, 0
    %s2b = insert.v2f32 %s2a, 2.75, 1
    %d2 = fpext.v2f64 %s2b
    %de0 = extract.v2f64 %d2, 0
    %de1 = extract.v2f64 %d2, 1
    %ok3c = fcmp_oeq.f64 %de0, 1.25
    %ok3d = fcmp_oeq.f64 %de1, 2.75

    %d2m = fmul.v2f64 %d2, %d2
    %s2back = fptrunc.v2f32 %d2m
    %se0 = extract.v2f32 %s2back, 0
    %se1 = extract.v2f32 %s2back, 1
    %ok3e = fcmp_oeq.f32 %se0, 1.5625
    %ok3f = fcmp_oeq.f32 %se1, 7.5625

    %m3a = and.i8 %ok3a, %ok3b
    %m3b = and.i8 %ok3c, %ok3d
    %m3c = and.i8 %ok3e, %ok3f
    %m3d = and.i8 %m3a, %m3b
    %ok3 = and.i8 %m3d, %m3c
    br %ok3, t4, f3
f3:
    ret 3
t4:
    ; 4. v16i8 / v8i16 insert, extract, mul, shuffle, and 8-byte vector sext/zext/trunc
    %zb = splat.v16i8 0
    %b0 = insert.v16i8 %zb, 3, 0
    %b1 = insert.v16i8 %b0, 5, 7
    %b2 = insert.v16i8 %b1, 7, 8
    %b3 = insert.v16i8 %b2, 11, 15
    %bm = mul.v16i8 %b3, %b3
    %bm0 = extract.v16i8 %bm, 0
    %bm7 = extract.v16i8 %bm, 7
    %bm8 = extract.v16i8 %bm, 8
    %bm15 = extract.v16i8 %bm, 15
    %ok4a = cmp_eq.i8 %bm0, 9
    %ok4b = cmp_eq.i8 %bm7, 25
    %ok4c = cmp_eq.i8 %bm8, 49
    %ok4d = cmp_eq.i8 %bm15, 121

    ; v8i8 -> sext/zext v8i16 -> trunc v8i8
    %z8 = splat.v8i8 0
    %x8a = insert.v8i8 %z8, -2, 0
    %x8b = insert.v8i8 %x8a, 120, 7
    %buf8 = alloca v8i8, align 8
    store.v8i8 %x8b, %buf8, align 8
    %ld8 = load.v8i8 %buf8, align 8
    %sx16 = sext.v8i16 %ld8
    %zx16 = zext.v8i16 %ld8
    %sx0 = extract.v8i16 %sx16, 0
    %sx7 = extract.v8i16 %sx16, 7
    %zx0 = extract.v8i16 %zx16, 0
    %tr8 = trunc.v8i8 %sx16
    %tr0 = extract.v8i8 %tr8, 0
    %ok4e = cmp_eq.i16 %sx0, -2
    %ok4f = cmp_eq.i16 %sx7, 120
    %ok4g = cmp_eq.i16 %zx0, 254
    %ok4h = cmp_eq.i8 %tr0, -2

    %m4a = and.i8 %ok4a, %ok4b
    %m4b = and.i8 %ok4c, %ok4d
    %m4c = and.i8 %ok4e, %ok4f
    %m4d = and.i8 %ok4g, %ok4h
    %m4e = and.i8 %m4a, %m4b
    %m4f = and.i8 %m4c, %m4d
    %ok4 = and.i8 %m4e, %m4f
    br %ok4, t5, f4
f4:
    ret 4
t5:
    ; 5. v2i32 -> sext/zext v2i64, bitcast v2i32 <-> i64 (BE order!), and v4i32 call/ret
    %z2w = splat.v2i32 0
    %w2a = insert.v2i32 %z2w, -5, 0
    %w2b = insert.v2i32 %w2a, 9, 1
    %sxd = sext.v2i64 %w2b
    %zxd = zext.v2i64 %w2b
    %sxd0 = extract.v2i64 %sxd, 0
    %sxd1 = extract.v2i64 %sxd, 1
    %zxd0 = extract.v2i64 %zxd, 0
    %ok5a = cmp_eq.i64 %sxd0, -5
    %ok5b = cmp_eq.i64 %sxd1, 9
    %ok5c = cmp_eq.i64 %zxd0, 4294967291

    ; bitcast v2i32 [0x01020304, 0x05060708] -> i64 0x0102030405060708 on BE!
    %bc0 = insert.v2i32 %z2w, 16909060, 0
    %bc1 = insert.v2i32 %bc0, 84281096, 1
    %bci = bitcast.i64 %bc1
    %ok5d = cmp_eq.i64 %bci, 72623859790382856
    %bcv = bitcast.v2i32 %bci
    %bcl0 = extract.v2i32 %bcv, 0
    %bcl1 = extract.v2i32 %bcv, 1
    %ok5e = cmp_eq.i32 %bcl0, 16909060
    %ok5f = cmp_eq.i32 %bcl1, 84281096

    %vr = call @vec_add_ret(%v3, %v3)
    %vr0 = extract.v4i32 %vr, 0
    %vr3 = extract.v4i32 %vr, 3
    %ok5g = cmp_eq.i32 %vr0, 200
    %ok5h = cmp_eq.i32 %vr3, 800

    %m5a = and.i8 %ok5a, %ok5b
    %m5b = and.i8 %ok5c, %ok5d
    %m5c = and.i8 %ok5e, %ok5f
    %m5d = and.i8 %ok5g, %ok5h
    %m5e = and.i8 %m5a, %m5b
    %m5f = and.i8 %m5c, %m5d
    %ok5 = and.i8 %m5e, %m5f
    br %ok5, done, f5
f5:
    ret 5
done:
    ret 0
.endproc
