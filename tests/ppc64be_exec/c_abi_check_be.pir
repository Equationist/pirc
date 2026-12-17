.target "powerpc64-unknown-elf"

.type @S1, struct
    .field i8
.endtype
.type @S3, struct
    .field i8
    .field i8
    .field i8
.endtype
.type @S5, struct
    .field i8
    .field i8
    .field i8
    .field i8
    .field i8
.endtype
.type @S7, array, 7, i8
.type @S9, array, 9, i8
.type @S17, array, 17, i8
.type @SF1, struct
    .field f32
.endtype
.type @SF3, struct
    .field f32
    .field f32
    .field f32
.endtype
.type @HFA8F, struct
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
.endtype

.proc extern @c_be_s1 (%out: retbuf(@S1), %in: byval(@S1)) : void, cc "c", nounwind
.proc extern @c_be_s3 (%out: retbuf(@S3), %in: byval(@S3)) : void, cc "c", nounwind
.proc extern @c_be_s5 (%out: retbuf(@S5), %in: byval(@S5)) : void, cc "c", nounwind
.proc extern @c_be_s7 (%out: retbuf(@S7), %in: byval(@S7)) : void, cc "c", nounwind
.proc extern @c_be_s9 (%out: retbuf(@S9), %in: byval(@S9)) : void, cc "c", nounwind
.proc extern @c_be_s17 (%in: byval(@S17)) : i32, cc "c", nounwind
.proc extern @c_be_stk_small (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, %a7: i64, %s1: byval(@S1), %s3: byval(@S3), %s5: byval(@S5)) : i32, cc "c", nounwind
.proc extern @c_be_f32_overflow (%f0: f32, %f1: f32, %f2: f32, %f3: f32, %f4: f32, %f5: f32, %f6: f32, %f7: f32, %f8: f32, %f9: f32, %f10: f32, %f11: f32, %f12: f32, %f13: f32, %f14: f32) : f32, cc "c", nounwind
.proc extern @c_be_sf1_overflow (%d0: f64, %d1: f64, %d2: f64, %d3: f64, %d4: f64, %d5: f64, %d6: f64, %d7: f64, %d8: f64, %d9: f64, %d10: f64, %d11: f64, %d12: f64, %x: byval(@SF1)) : f32, cc "c", nounwind
.proc extern @c_be_sf3_overflow (%d0: f64, %d1: f64, %d2: f64, %d3: f64, %d4: f64, %d5: f64, %d6: f64, %d7: f64, %d8: f64, %d9: f64, %d10: f64, %d11: f64, %d12: f64, %x: byval(@SF3)) : f32, cc "c", nounwind
.proc extern @c_be_hfa8 (%out: retbuf(@HFA8F), %in: byval(@HFA8F)) : void, cc "c", nounwind
.proc extern @c_be_va (%tag: i32, ...) : i64, cc "c", nounwind
.proc extern @c_run_be_checks () : i32, cc "c", nounwind

.proc export @pir_be_s1 (%out: retbuf(@S1), %in: byval(@S1)) : void, cc "c", nounwind
entry:
    %v = load.i8 %in, align 1
    %r = add.i8 %v, 3
    store.i8 %r, %out, align 1
    ret
.endproc

.proc export @pir_be_s3 (%out: retbuf(@S3), %in: byval(@S3)) : void, cc "c", nounwind
entry:
    %i0 = field_ptr @S3, %in, 0
    %i1 = field_ptr @S3, %in, 1
    %i2 = field_ptr @S3, %in, 2
    %v0 = load.i8 %i0, align 1
    %v1 = load.i8 %i1, align 1
    %v2 = load.i8 %i2, align 1
    %r0 = add.i8 %v0, 1
    %r1 = add.i8 %v1, 2
    %r2 = add.i8 %v2, 3
    %o0 = field_ptr @S3, %out, 0
    %o1 = field_ptr @S3, %out, 1
    %o2 = field_ptr @S3, %out, 2
    store.i8 %r0, %o0, align 1
    store.i8 %r1, %o1, align 1
    store.i8 %r2, %o2, align 1
    ret
.endproc

.proc export @pir_be_s5 (%out: retbuf(@S5), %in: byval(@S5)) : void, cc "c", nounwind
entry:
    %i0 = field_ptr @S5, %in, 0
    %i1 = field_ptr @S5, %in, 1
    %i2 = field_ptr @S5, %in, 2
    %i3 = field_ptr @S5, %in, 3
    %i4 = field_ptr @S5, %in, 4
    %v0 = load.i8 %i0, align 1
    %v1 = load.i8 %i1, align 1
    %v2 = load.i8 %i2, align 1
    %v3 = load.i8 %i3, align 1
    %v4 = load.i8 %i4, align 1
    %r0 = add.i8 %v0, 1
    %r1 = add.i8 %v1, 2
    %r2 = add.i8 %v2, 3
    %r3 = add.i8 %v3, 4
    %r4 = add.i8 %v4, 5
    %o0 = field_ptr @S5, %out, 0
    %o1 = field_ptr @S5, %out, 1
    %o2 = field_ptr @S5, %out, 2
    %o3 = field_ptr @S5, %out, 3
    %o4 = field_ptr @S5, %out, 4
    store.i8 %r0, %o0, align 1
    store.i8 %r1, %o1, align 1
    store.i8 %r2, %o2, align 1
    store.i8 %r3, %o3, align 1
    store.i8 %r4, %o4, align 1
    ret
.endproc

.proc export @pir_be_s7 (%out: retbuf(@S7), %in: byval(@S7)) : void, cc "c", nounwind
entry:
    jmp lp(0)
lp (%idx: i64):
    %done = cmp_ge_s.i64 %idx, 7
    br %done, finish, body
body:
    %pi = ptr_add.i64 %in, %idx
    %po = ptr_add.i64 %out, %idx
    %v = load.i8 %pi, align 1
    %inc = add.i64 %idx, 1
    %inc8 = trunc.i8 %inc
    %r = add.i8 %v, %inc8
    store.i8 %r, %po, align 1
    jmp lp(%inc)
finish:
    ret
.endproc

.proc export @pir_be_s9 (%out: retbuf(@S9), %in: byval(@S9)) : void, cc "c", nounwind
entry:
    jmp lp(0)
lp (%idx: i64):
    %done = cmp_ge_s.i64 %idx, 9
    br %done, finish, body
body:
    %pi = ptr_add.i64 %in, %idx
    %po = ptr_add.i64 %out, %idx
    %v = load.i8 %pi, align 1
    %inc = add.i64 %idx, 1
    %inc8 = trunc.i8 %inc
    %r = add.i8 %v, %inc8
    store.i8 %r, %po, align 1
    jmp lp(%inc)
finish:
    ret
.endproc

.proc export @pir_be_s17 (%in: byval(@S17)) : i32, cc "c", nounwind
entry:
    jmp lp(0, 0)
lp (%idx: i64, %acc: i32):
    %done = cmp_ge_s.i64 %idx, 17
    br %done, finish, body
body:
    %pi = ptr_add.i64 %in, %idx
    %v = load.i8 %pi, align 1
    %v32 = zext.i32 %v
    %nidx = add.i64 %idx, 1
    %w = trunc.i32 %nidx
    %p = mul.i32 %v32, %w
    %nacc = add.i32 %acc, %p
    jmp lp(%nidx, %nacc)
finish:
    ret %acc
.endproc

.proc export @pir_be_stk_small (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, %a7: i64, %s1: byval(@S1), %s3: byval(@S3), %s5: byval(@S5)) : i32, cc "c", nounwind
entry:
    %v1 = load.i8 %s1, align 1
    %p30 = field_ptr @S3, %s3, 0
    %p31 = field_ptr @S3, %s3, 1
    %p32 = field_ptr @S3, %s3, 2
    %v30 = load.i8 %p30, align 1
    %v31 = load.i8 %p31, align 1
    %v32 = load.i8 %p32, align 1
    %p50 = field_ptr @S5, %s5, 0
    %p54 = field_ptr @S5, %s5, 4
    %v50 = load.i8 %p50, align 1
    %v54 = load.i8 %p54, align 1
    %u1 = zext.i32 %v1
    %u30 = zext.i32 %v30
    %u31 = zext.i32 %v31
    %u32 = zext.i32 %v32
    %u50 = zext.i32 %v50
    %u54 = zext.i32 %v54
    %t1 = mul.i32 %u30, 2
    %t2 = mul.i32 %u31, 3
    %t3 = mul.i32 %u32, 4
    %t4 = mul.i32 %u50, 5
    %t5 = mul.i32 %u54, 6
    %r0 = add.i32 %u1, %t1
    %r1 = add.i32 %r0, %t2
    %r2 = add.i32 %r1, %t3
    %r3 = add.i32 %r2, %t4
    %r4 = add.i32 %r3, %t5
    ret %r4
.endproc

.proc export @pir_be_f32_overflow (%f0: f32, %f1: f32, %f2: f32, %f3: f32, %f4: f32, %f5: f32, %f6: f32, %f7: f32, %f8: f32, %f9: f32, %f10: f32, %f11: f32, %f12: f32, %f13: f32, %f14: f32) : f32, cc "c", nounwind
entry:
    %s0 = fadd.f32 %f0, %f12
    %t1 = fmul.f32 %f13, 2.0
    %t2 = fmul.f32 %f14, 3.0
    %s1 = fadd.f32 %s0, %t1
    %s2 = fadd.f32 %s1, %t2
    ret %s2
.endproc

.proc export @pir_be_sf1_overflow (%d0: f64, %d1: f64, %d2: f64, %d3: f64, %d4: f64, %d5: f64, %d6: f64, %d7: f64, %d8: f64, %d9: f64, %d10: f64, %d11: f64, %d12: f64, %x: byval(@SF1)) : f32, cc "c", nounwind
entry:
    %ds = fadd.f64 %d0, %d12
    %df = fptrunc.f32 %ds
    %px = field_ptr @SF1, %x, 0
    %xa = load.f32 %px, align 4
    %t = fmul.f32 %xa, 4.0
    %r = fadd.f32 %df, %t
    ret %r
.endproc

.proc export @pir_be_sf3_overflow (%d0: f64, %d1: f64, %d2: f64, %d3: f64, %d4: f64, %d5: f64, %d6: f64, %d7: f64, %d8: f64, %d9: f64, %d10: f64, %d11: f64, %d12: f64, %x: byval(@SF3)) : f32, cc "c", nounwind
entry:
    %ds = fadd.f64 %d0, %d12
    %df = fptrunc.f32 %ds
    %p0 = field_ptr @SF3, %x, 0
    %p1 = field_ptr @SF3, %x, 1
    %p2 = field_ptr @SF3, %x, 2
    %a = load.f32 %p0, align 4
    %b = load.f32 %p1, align 4
    %c = load.f32 %p2, align 4
    %t0 = fmul.f32 %a, 2.0
    %t1 = fmul.f32 %b, 3.0
    %t2 = fmul.f32 %c, 5.0
    %s0 = fadd.f32 %df, %t0
    %s1 = fadd.f32 %s0, %t1
    %s2 = fadd.f32 %s1, %t2
    ret %s2
.endproc

.proc export @pir_be_hfa8 (%out: retbuf(@HFA8F), %in: byval(@HFA8F)) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @HFA8F, %in, 0
    %p1 = field_ptr @HFA8F, %in, 1
    %p2 = field_ptr @HFA8F, %in, 2
    %p3 = field_ptr @HFA8F, %in, 3
    %p4 = field_ptr @HFA8F, %in, 4
    %p5 = field_ptr @HFA8F, %in, 5
    %p6 = field_ptr @HFA8F, %in, 6
    %p7 = field_ptr @HFA8F, %in, 7
    %v0 = load.f32 %p0, align 4
    %v1 = load.f32 %p1, align 4
    %v2 = load.f32 %p2, align 4
    %v3 = load.f32 %p3, align 4
    %v4 = load.f32 %p4, align 4
    %v5 = load.f32 %p5, align 4
    %v6 = load.f32 %p6, align 4
    %v7 = load.f32 %p7, align 4
    %r0 = fadd.f32 %v0, 1.0
    %r1 = fadd.f32 %v1, 2.0
    %r2 = fadd.f32 %v2, 3.0
    %r3 = fadd.f32 %v3, 4.0
    %r4 = fadd.f32 %v4, 5.0
    %r5 = fadd.f32 %v5, 6.0
    %r6 = fadd.f32 %v6, 7.0
    %r7 = fadd.f32 %v7, 8.0
    %q0 = field_ptr @HFA8F, %out, 0
    %q1 = field_ptr @HFA8F, %out, 1
    %q2 = field_ptr @HFA8F, %out, 2
    %q3 = field_ptr @HFA8F, %out, 3
    %q4 = field_ptr @HFA8F, %out, 4
    %q5 = field_ptr @HFA8F, %out, 5
    %q6 = field_ptr @HFA8F, %out, 6
    %q7 = field_ptr @HFA8F, %out, 7
    store.f32 %r0, %q0, align 4
    store.f32 %r1, %q1, align 4
    store.f32 %r2, %q2, align 4
    store.f32 %r3, %q3, align 4
    store.f32 %r4, %q4, align 4
    store.f32 %r5, %q5, align 4
    store.f32 %r6, %q6, align 4
    store.f32 %r7, %q7, align 4
    ret
.endproc

.proc export @pir_be_va (%tag: i32, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %b1 = alloca @S1
    va_arg_buf @S1, %b1, %ap
    %b3 = alloca @S3
    va_arg_buf @S3, %b3, %ap
    %bf1 = alloca @SF1
    va_arg_buf @SF1, %bf1, %ap
    %b5 = alloca @S5
    va_arg_buf @S5, %b5, %ap
    %b9 = alloca @S9
    va_arg_buf @S9, %b9, %ap
    %b17 = alloca @S17
    va_arg_buf @S17, %b17, %ap
    va_end %ap

    %t64 = sext.i64 %tag
    %v1 = load.i8 %b1, align 1
    %u1 = zext.i64 %v1

    %p30 = field_ptr @S3, %b3, 0
    %p32 = field_ptr @S3, %b3, 2
    %v30 = load.i8 %p30, align 1
    %v32 = load.i8 %p32, align 1
    %u30 = zext.i64 %v30
    %u30x = mul.i64 %u30, 10
    %u32 = zext.i64 %v32

    %pf1 = field_ptr @SF1, %bf1, 0
    %vf1 = load.f32 %pf1, align 4
    %uf1 = fptosi.i64 %vf1

    %p50 = field_ptr @S5, %b5, 0
    %p54 = field_ptr @S5, %b5, 4
    %v50 = load.i8 %p50, align 1
    %v54 = load.i8 %p54, align 1
    %u50 = zext.i64 %v50
    %u54 = zext.i64 %v54

    %v90 = load.i8 %b9, align 1
    %p98 = ptr_add.i64 %b9, 8
    %v98 = load.i8 %p98, align 1
    %u90 = zext.i64 %v90
    %u98 = zext.i64 %v98

    %v170 = load.i8 %b17, align 1
    %p1716 = ptr_add.i64 %b17, 16
    %v1716 = load.i8 %p1716, align 1
    %u170 = zext.i64 %v170
    %u1716 = zext.i64 %v1716

    %s0 = add.i64 %t64, %u1
    %s1 = add.i64 %s0, %u30x
    %s2 = add.i64 %s1, %u32
    %s3 = add.i64 %s2, %uf1
    %s4 = add.i64 %s3, %u50
    %s5 = add.i64 %s4, %u54
    %s6 = add.i64 %s5, %u90
    %s7 = add.i64 %s6, %u98
    %s8 = add.i64 %s7, %u170
    %s9 = add.i64 %s8, %u1716
    ret %s9
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %cr = call @c_run_be_checks()
    %cf = cmp_ne.i32 %cr, 0
    br %cf, fail_c, t1
fail_c:
    ret %cr
t1:
    ; Test PIR calling C for S1, S3, S5, S7, S9, S17
    %i1 = alloca @S1
    %o1 = alloca @S1
    store.i8 40, %i1, align 1
    call @c_be_s1(%o1, %i1)
    %r1 = load.i8 %o1, align 1
    %ok1 = cmp_eq.i8 %r1, 43
    br %ok1, t2, f21
f21:
    ret 21
t2:
    %i3 = alloca @S3
    %o3 = alloca @S3
    %p30 = field_ptr @S3, %i3, 0
    %p31 = field_ptr @S3, %i3, 1
    %p32 = field_ptr @S3, %i3, 2
    store.i8 10, %p30, align 1
    store.i8 20, %p31, align 1
    store.i8 30, %p32, align 1
    call @c_be_s3(%o3, %i3)
    %q30 = field_ptr @S3, %o3, 0
    %q32 = field_ptr @S3, %o3, 2
    %v30 = load.i8 %q30, align 1
    %v32 = load.i8 %q32, align 1
    %ok2a = cmp_eq.i8 %v30, 11
    %ok2b = cmp_eq.i8 %v32, 33
    %ok2 = and.i8 %ok2a, %ok2b
    br %ok2, t3, f22
f22:
    ret 22
t3:
    %i5 = alloca @S5
    %o5 = alloca @S5
    %p50 = field_ptr @S5, %i5, 0
    %p51 = field_ptr @S5, %i5, 1
    %p52 = field_ptr @S5, %i5, 2
    %p53 = field_ptr @S5, %i5, 3
    %p54 = field_ptr @S5, %i5, 4
    store.i8 1, %p50, align 1
    store.i8 2, %p51, align 1
    store.i8 3, %p52, align 1
    store.i8 4, %p53, align 1
    store.i8 5, %p54, align 1
    call @c_be_s5(%o5, %i5)
    %q50 = field_ptr @S5, %o5, 0
    %q54 = field_ptr @S5, %o5, 4
    %v50 = load.i8 %q50, align 1
    %v54 = load.i8 %q54, align 1
    %ok3a = cmp_eq.i8 %v50, 2
    %ok3b = cmp_eq.i8 %v54, 10
    %ok3 = and.i8 %ok3a, %ok3b
    br %ok3, t4, f23
f23:
    ret 23
t4:
    %i9 = alloca @S9
    %o9 = alloca @S9
    store.i8 10, %i9, align 1
    %p98 = ptr_add.i64 %i9, 8
    store.i8 90, %p98, align 1
    call @c_be_s9(%o9, %i9)
    %v90 = load.i8 %o9, align 1
    %q98 = ptr_add.i64 %o9, 8
    %v98 = load.i8 %q98, align 1
    %ok4a = cmp_eq.i8 %v90, 11
    %ok4b = cmp_eq.i8 %v98, 99
    %ok4 = and.i8 %ok4a, %ok4b
    br %ok4, t5, f24
f24:
    ret 24
t5:
    ; Test PIR calling C with stack-overflow small structs & f32 overflow & SF1/SF3 overflow
    %ss1 = alloca @S1
    store.i8 9, %ss1, align 1
    %ss3 = alloca @S3
    %sp30 = field_ptr @S3, %ss3, 0
    %sp31 = field_ptr @S3, %ss3, 1
    %sp32 = field_ptr @S3, %ss3, 2
    store.i8 2, %sp30, align 1
    store.i8 3, %sp31, align 1
    store.i8 4, %sp32, align 1
    %ss5 = alloca @S5
    %sp50 = field_ptr @S5, %ss5, 0
    %sp54 = field_ptr @S5, %ss5, 4
    store.i8 5, %sp50, align 1
    store.i8 10, %sp54, align 1
    %r_stk = call @c_be_stk_small(0, 1, 2, 3, 4, 5, 6, 7, %ss1, %ss3, %ss5)
    %ok5 = cmp_eq.i32 %r_stk, 123
    br %ok5, t6, f25
f25:
    ret 25
t6:
    %r_fo = call @c_be_f32_overflow(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0, 12.0, 13.0, 14.5, 15.25)
    %ok6 = fcmp_oeq.f32 %r_fo, 88.75
    br %ok6, t7, f26
f26:
    ret 26
t7:
    %sf1 = alloca @SF1
    %psf1 = field_ptr @SF1, %sf1, 0
    store.f32 7.5, %psf1, align 4
    %r_sf1 = call @c_be_sf1_overflow(1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 2.0, %sf1)
    %ok7 = fcmp_oeq.f32 %r_sf1, 33.0
    br %ok7, t8, f27
f27:
    ret 27
t8:
    %sf3 = alloca @SF3
    %psf30 = field_ptr @SF3, %sf3, 0
    %psf31 = field_ptr @SF3, %sf3, 1
    %psf32 = field_ptr @SF3, %sf3, 2
    store.f32 2.0, %psf30, align 4
    store.f32 3.0, %psf31, align 4
    store.f32 4.0, %psf32, align 4
    %r_sf3 = call @c_be_sf3_overflow(1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 2.0, %sf3)
    %ok8 = fcmp_oeq.f32 %r_sf3, 36.0
    br %ok8, t9, f28
f28:
    ret 28
t9:
    ; Test PIR calling C varargs with S1, S3, SF1, S5, S9, S17
    %v17 = alloca @S17
    jmp init17(0)
init17 (%k: i64):
    %kd = cmp_ge_s.i64 %k, 17
    br %kd, do_va, init17_b
init17_b:
    %pk = ptr_add.i64 %v17, %k
    %nk = add.i64 %k, 1
    %b = trunc.i8 %nk
    store.i8 %b, %pk, align 1
    jmp init17(%nk)
do_va:
    %r17 = call @c_be_s17(%v17)
    %ok9a = cmp_eq.i32 %r17, 1785
    br %ok9a, t10, f29
f29:
    ret 29
t10:
    %vs1 = alloca @S1
    store.i8 7, %vs1, align 1
    %vs3 = alloca @S3
    %vp30 = field_ptr @S3, %vs3, 0
    %vp31 = field_ptr @S3, %vs3, 1
    %vp32 = field_ptr @S3, %vs3, 2
    store.i8 3, %vp30, align 1
    store.i8 4, %vp31, align 1
    store.i8 5, %vp32, align 1
    %vsf1 = alloca @SF1
    %vpf1 = field_ptr @SF1, %vsf1, 0
    store.f32 12.0, %vpf1, align 4
    %vs5 = alloca @S5
    %vp50 = field_ptr @S5, %vs5, 0
    %vp54 = field_ptr @S5, %vs5, 4
    store.i8 2, %vp50, align 1
    store.i8 8, %vp54, align 1
    %r_va = call @c_be_va(100, %vs1: byval(@S1), %vs3: byval(@S3), %vsf1: byval(@SF1), %vs5: byval(@S5), %i9: byval(@S9), %v17: byval(@S17))
    %ok10 = cmp_eq.i64 %r_va, 282
    br %ok10, done, f30
f30:
    ret 30
done:
    ret 0
.endproc
