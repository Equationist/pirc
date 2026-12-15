; Round 13 PPC32 Big-Endian backend regression test:
; - Large-frame (>32 KiB) spilled parallel-copy cycle (r11/r30 scratch isolation)
; - bitcast.f32/f64 <imm_int>, bitcast.i64 %x / <imm_int>, bitcast.v2i64
; - Default (flagless) saturating fptosi/fptoui & [trap] negative fractions
; - alloca_dyn with align > 16 (32B / 64B)
; - Register-like & non-bare quoted symbols (@r0, @f1, @"foo-bar", @"r13::fn")
; - SysV SVR4 i64 gp_i==7 spill + trailing GP arg + variadic va_start gpr=8
; - 64-bit scalarized vector (v2f32) + i64 variadic alignment
; - 3B / 5B / 6B / 7B right-justified retbuf returns & acquire fence (lwsync)
.target "powerpc-unknown-elf"

.type @BigBuf, array, 40000, i8
.type @S3, array, 3, i8
.type @S5, array, 5, i8
.type @S6, array, 6, i8
.type @S7, array, 7, i8

.data @g_n, i32, align 4
    .i32 3
.enddata
.data @r0, i32, align 4
    .i32 7
.enddata
.data @"foo-bar", i32, align 4
    .i32 35
.enddata

.proc @"r13::fn" (%x: i32) : i32, nounwind
entry:
    %p = addr @"foo-bar"
    %v = load.i32 %p, align 4
    %s = add.i32 %x, %v
    ret %s
.endproc

.proc @f1 (%x: i32) : i32, nounwind
entry:
    %r = call @"r13::fn"(%x)
    ret %r
.endproc

.proc @big_pcopy (%n: i32) : i32, nounwind
entry:
    %big = alloca @BigBuf, align 16
    atomic_store.i8 42, %big [seq_cst]
    fence [acquire]
    jmp loop(%n, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28)
loop (%i: i32, %v0: i32, %v1: i32, %v2: i32, %v3: i32, %v4: i32, %v5: i32, %v6: i32, %v7: i32, %v8: i32, %v9: i32, %v10: i32, %v11: i32, %v12: i32, %v13: i32, %v14: i32, %v15: i32, %v16: i32, %v17: i32, %v18: i32, %v19: i32, %v20: i32, %v21: i32, %v22: i32, %v23: i32, %v24: i32, %v25: i32, %v26: i32, %v27: i32):
    %done = cmp_eq.i32 %i, 0
    br %done, exit, step
step:
    %ni = sub.i32 %i, 1
    jmp loop(%ni, %v1, %v2, %v3, %v4, %v5, %v6, %v7, %v8, %v9, %v10, %v11, %v12, %v13, %v14, %v15, %v16, %v17, %v18, %v19, %v20, %v21, %v22, %v23, %v24, %v25, %v26, %v27, %v0)
exit:
    %b0 = atomic_load.i8 %big [acquire]
    %b0i = zext.i32 %b0
    %w = mul.i32 %v0, 100
    %out = add.i32 %w, %b0i
    ret %out
.endproc

.proc @f2i_def (%x: f64) : i32, nounwind
entry:
    %r = fptosi.i32 %x
    ret %r
.endproc

.proc @f2u_def (%x: f64) : i32, nounwind
entry:
    %r = fptoui.i32 %x
    ret %r
.endproc

.proc @f2i8_def (%x: f64) : i8, nounwind
entry:
    %r = fptosi.i8 %x
    ret %r
.endproc

.proc @f2u_trap (%x: f64) : i32
entry:
    %r = fptoui.i32 %x [trap]
    ret %r
.endproc

.proc @f2i8_trap (%x: f64) : i8
entry:
    %r = fptosi.i8 %x [trap]
    ret %r
.endproc

.proc @f2i32_trap (%x: f64) : i32
entry:
    %r = fptosi.i32 %x [trap]
    ret %r
.endproc

.proc @check_alloca_dyn (%n: i32) : i32, nounwind
entry:
    %p32 = alloca_dyn %n, align 32
    %p64 = alloca_dyn %n, align 64
    %a32 = ptrtoint.i32 %p32
    %a64 = ptrtoint.i32 %p64
    %m32 = and.i32 %a32, 31
    %m64 = and.i32 %a64, 63
    %r = or.i32 %m32, %m64
    ret %r
.endproc

.proc @gp7_i64_va (%a1: i32, %a2: i32, %a3: i32, %a4: i32, %a5: i32, %a6: i32, %a7: i32, %q: i64, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %t1 = va_arg.i32 %ap
    %t2 = va_arg.i32 %ap
    va_end %ap
    %s1 = add.i32 %a1, %a2
    %s2 = add.i32 %a3, %a4
    %s3 = add.i32 %a5, %a6
    %s4 = add.i32 %a7, %t1
    %s5 = add.i32 %s1, %s2
    %s6 = add.i32 %s3, %s4
    %s7 = add.i32 %s5, %s6
    %s8 = add.i32 %s7, %t2
    %se = sext.i64 %s8
    %tot = add.i64 %se, %q
    ret %tot
.endproc

.proc @va_v2f32_i64 (%n: i32, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %a2 = va_arg.i32 %ap
    %a3 = va_arg.i32 %ap
    %a4 = va_arg.i32 %ap
    %a5 = va_arg.i32 %ap
    %vf = va_arg.v2f32 %ap
    %a6 = va_arg.i32 %ap
    %q = va_arg.i64 %ap
    %z = va_arg.i32 %ap
    va_end %ap
    %f0 = extract.v2f32 %vf, 0
    %i0 = fptosi.i32 %f0
    %s1 = add.i32 %n, %a2
    %s2 = add.i32 %a3, %a4
    %s3 = add.i32 %a5, %a6
    %s4 = add.i32 %i0, %z
    %s5 = add.i32 %s1, %s2
    %s6 = add.i32 %s3, %s4
    %s7 = add.i32 %s5, %s6
    %se = sext.i64 %s7
    %tot = add.i64 %se, %q
    ret %tot
.endproc

.proc @make_s3 (%out: retbuf(@S3)) : void, cc "c", nounwind
entry:
    store.i8 17, %out, align 1
    %p1 = ptr_add.i32 %out, 1
    store.i8 34, %p1, align 1
    %p2 = ptr_add.i32 %out, 2
    store.i8 51, %p2, align 1
    ret
.endproc

.proc @make_s5 (%out: retbuf(@S5)) : void, cc "c", nounwind
entry:
    store.i8 17, %out, align 1
    %p1 = ptr_add.i32 %out, 1
    store.i8 34, %p1, align 1
    %p2 = ptr_add.i32 %out, 2
    store.i8 51, %p2, align 1
    %p3 = ptr_add.i32 %out, 3
    store.i8 68, %p3, align 1
    %p4 = ptr_add.i32 %out, 4
    store.i8 85, %p4, align 1
    ret
.endproc

.proc @id_i64 (%x: i64) : i64, nounwind
entry:
    %y = bitcast.i64 %x
    %z = bitcast.i64 5
    %r = add.i64 %y, %z
    ret %r
.endproc

.proc @id_v2i64 (%v: v2i64) : i64, nounwind
entry:
    %w = bitcast.v2i64 %v
    %e0 = extract.v2i64 %w, 0
    %e1 = extract.v2i64 %w, 1
    %s = add.i64 %e0, %e1
    ret %s
.endproc

.proc export @main () : i32, cc "c"
entry:
    %pn = addr @g_n
    %n = atomic_load.i32 %pn [seq_cst]
    %r1 = call @big_pcopy(%n)
    %ok1 = cmp_eq.i32 %r1, 442
    br %ok1, t2, f1
t2:
    %bf32 = bitcast.f32 1065353216
    %bi32 = fptosi.i32 %bf32
    %bf64 = bitcast.f64 4611686018427387904
    %bi64 = fptosi.i32 %bf64
    %q1 = call @id_i64(37)
    %v0 = splat.v2i64 11
    %q2 = call @id_v2i64(%v0)
    %t2a = add.i32 %bi32, %bi64
    %q1t = trunc.i32 %q1
    %q2t = trunc.i32 %q2
    %t2b = add.i32 %q1t, %q2t
    %t2c = add.i32 %t2a, %t2b
    %ok2 = cmp_eq.i32 %t2c, 67
    br %ok2, t3, f2
t3:
    %nan = bitcast.f64 9221120237041090560
    %d1 = call @f2i_def(%nan)
    %d2 = call @f2u_def(-5.0)
    %d3 = call @f2i8_def(300.0)
    %tr1 = call @f2u_trap(-0.5)
    %tr2 = call @f2i8_trap(-128.5)
    %tr3 = call @f2i32_trap(-2147483648.5)
    %c3a = cmp_eq.i32 %d1, 0
    %c3b = cmp_eq.i32 %d2, 0
    %c3c = cmp_eq.i8 %d3, 127
    %c3d = cmp_eq.i32 %tr1, 0
    %c3e = cmp_eq.i8 %tr2, -128
    %c3f = cmp_eq.i32 %tr3, -2147483648
    %m3a = and.i8 %c3a, %c3b
    %m3b = and.i8 %c3c, %c3d
    %m3c = and.i8 %c3e, %c3f
    %m3d = and.i8 %m3a, %m3b
    %ok3 = and.i8 %m3d, %m3c
    br %ok3, t4, f3
t4:
    %alr = call @check_alloca_dyn(16)
    %ok4 = cmp_eq.i32 %alr, 0
    br %ok4, t5, f4
t5:
    %pr0 = addr @r0
    %vr0 = load.i32 %pr0, align 4
    %sr = call @f1(%vr0)
    %ok5 = cmp_eq.i32 %sr, 42
    br %ok5, t6, f5
t6:
    %va1 = call @gp7_i64_va(1, 2, 3, 4, 5, 6, 7, 1000, 100: i32, 200: i32)
    %ok6 = cmp_eq.i64 %va1, 1328
    br %ok6, t7, f6
t7:
    %vf = splat.v2f32 5.0
    %va2 = call @va_v2f32_i64(1, 2: i32, 3: i32, 4: i32, 5: i32, %vf: v2f32, 6: i32, 4294967328: i64, 99: i32)
    %ok7 = cmp_eq.i64 %va2, 4294967453
    br %ok7, t8, f7
t8:
    %b3 = alloca @S3
    call @make_s3(%b3)
    %b3_0 = load.i8 %b3, align 1
    %b3_2p = ptr_add.i32 %b3, 2
    %b3_2 = load.i8 %b3_2p, align 1
    %b5 = alloca @S5
    call @make_s5(%b5)
    %b5_0 = load.i8 %b5, align 1
    %b5_4p = ptr_add.i32 %b5, 4
    %b5_4 = load.i8 %b5_4p, align 1
    %s8a = cmp_eq.i8 %b3_0, 17
    %s8b = cmp_eq.i8 %b3_2, 51
    %s8c = cmp_eq.i8 %b5_0, 17
    %s8d = cmp_eq.i8 %b5_4, 85
    %m8a = and.i8 %s8a, %s8b
    %m8b = and.i8 %s8c, %s8d
    %ok8 = and.i8 %m8a, %m8b
    br %ok8, pass, f8
f1:
    ret 1
f2:
    ret 2
f3:
    ret 3
f4:
    ret 4
f5:
    ret 5
f6:
    ret 6
f7:
    ret 7
f8:
    ret 8
pass:
    ret 0
.endproc
