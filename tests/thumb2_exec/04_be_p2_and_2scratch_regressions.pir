// Regression tests for Thumb-2 backend & regalloc correctness fixes:
//   - BE-P2-04: isel_call i8/i16 arg extension indexing when call has hidden retbuf (first_arg == 2).
//   - BE-P2-05: MI_T2_CMP_SELECT with non-modified immediate must not clobber spilled tv/fv in r12/r11.
//   - BE-P1-T2: regalloc t2_try_lower_2scratch must sign-extend low 16 bits for MI_T2_MLA aux_id==1 (smlabb).
target "thumbv7em-none-eabihf"

type @HFA2 = { f32, f32 }

func @make_hfa(%out: retbuf(@HFA2), %a: i8, %b: i16) -> void cc "c" noinline nounwind {
.entry:
    %a32 = zext.i32 %a
    %b32 = zext.i32 %b
    %fa = uitofp.f32 %a32
    %fb = uitofp.f32 %b32
    %p0 = field_ptr @HFA2, %out, 0
    store.f32 %fa, %p0, align 4
    %p1 = field_ptr @HFA2, %out, 1
    store.f32 %fb, %p1, align 4
    ret
}

func @get_val(%p: ptr) -> i32 noinline nounwind {
.entry:
    %v = load.i32 %p, align 4
    ret %v
}

func @sel_spill(%arr: ptr, %x: i32, %n: i32) -> i32 noinline nounwind {
.entry:
    %p14 = ptr_add.i32 %arr, 56
    %v14 = call @get_val(%p14)
    %p0 = ptr_add.i32 %arr, 0
    %v0 = load.i32 %p0, align 4
    %p1 = ptr_add.i32 %arr, 4
    %v1 = load.i32 %p1, align 4
    %p2 = ptr_add.i32 %arr, 8
    %v2 = load.i32 %p2, align 4
    %p3 = ptr_add.i32 %arr, 12
    %v3 = load.i32 %p3, align 4
    %p4 = ptr_add.i32 %arr, 16
    %v4 = load.i32 %p4, align 4
    %p5 = ptr_add.i32 %arr, 20
    %v5 = load.i32 %p5, align 4
    %p6 = ptr_add.i32 %arr, 24
    %v6 = load.i32 %p6, align 4
    %p7 = ptr_add.i32 %arr, 28
    %v7 = load.i32 %p7, align 4
    %p8 = ptr_add.i32 %arr, 32
    %v8 = load.i32 %p8, align 4
    %p9 = ptr_add.i32 %arr, 36
    %v9 = load.i32 %p9, align 4
    %p10 = ptr_add.i32 %arr, 40
    %v10 = load.i32 %p10, align 4
    %p11 = ptr_add.i32 %arr, 44
    %v11 = load.i32 %p11, align 4
    %p12 = ptr_add.i32 %arr, 48
    %v12 = load.i32 %p12, align 4
    %p13 = ptr_add.i32 %arr, 52
    %v13 = load.i32 %p13, align 4
    jmp .lp(0, 0)

.lp(%i: i32, %acc: i32):
    %lc = cmp_lt_s.i32 %i, %n
    br %lc, .body, .after

.body:
    %tx = xor.i32 %acc, %x
    %m0 = xor.i32 %tx, %v0
    %t0 = add.i32 %m0, %i [wrap]
    %m1 = xor.i32 %t0, %v1
    %t1 = add.i32 %m1, %i [wrap]
    %m2 = xor.i32 %t1, %v2
    %t2 = add.i32 %m2, %i [wrap]
    %m3 = xor.i32 %t2, %v3
    %t3 = add.i32 %m3, %i [wrap]
    %m4 = xor.i32 %t3, %v4
    %t4 = add.i32 %m4, %i [wrap]
    %m5 = xor.i32 %t4, %v5
    %t5 = add.i32 %m5, %i [wrap]
    %m6 = xor.i32 %t5, %v6
    %t6 = add.i32 %m6, %i [wrap]
    %m7 = xor.i32 %t6, %v7
    %t7 = add.i32 %m7, %i [wrap]
    %m8 = xor.i32 %t7, %v8
    %t8 = add.i32 %m8, %i [wrap]
    %m9 = xor.i32 %t8, %v9
    %t9 = add.i32 %m9, %i [wrap]
    %m10 = xor.i32 %t9, %v10
    %t10 = add.i32 %m10, %i [wrap]
    %m11 = xor.i32 %t10, %v11
    %t11 = add.i32 %m11, %i [wrap]
    %m12 = xor.i32 %t11, %v12
    %t12 = add.i32 %m12, %i [wrap]
    %m13 = xor.i32 %t12, %v13
    %t13 = add.i32 %m13, %i [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    jmp .lp(%i2, %t13)

.after:
    %c1 = cmp_eq.i32 %x, 12345
    %s1 = select.i32 %c1, %v14, %v13
    %sum1 = add.i32 %s1, %acc [wrap]
    %out = and.i32 %sum1, 127
    ret %out
}

func @sink(%x: i32) -> i32 noinline nounwind {
.entry:
    %r = add.i32 %x, 1 [wrap]
    ret %r
}

func @smlabb_spill(%p: ptr) -> i32 noinline nounwind {
.entry:
    %p0 = ptr_add.i32 %p, 0
    %p1 = ptr_add.i32 %p, 4
    %p2 = ptr_add.i32 %p, 8
    %p3 = ptr_add.i32 %p, 12
    %p4 = ptr_add.i32 %p, 16
    %p5 = ptr_add.i32 %p, 20
    %p6 = ptr_add.i32 %p, 24
    %p7 = ptr_add.i32 %p, 28
    %p8 = ptr_add.i32 %p, 32
    %p9 = ptr_add.i32 %p, 36
    %p10 = ptr_add.i32 %p, 40
    %p11 = ptr_add.i32 %p, 44
    %p12 = ptr_add.i32 %p, 48
    %p13 = ptr_add.i32 %p, 52
    %p14 = ptr_add.i32 %p, 56
    %p15 = ptr_add.i32 %p, 60

    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %v4 = load.i32 %p4, align 4
    %v5 = load.i32 %p5, align 4
    %v6 = load.i32 %p6, align 4
    %v7 = load.i32 %p7, align 4
    %v8 = load.i32 %p8, align 4
    %v9 = load.i32 %p9, align 4
    %v10 = load.i32 %p10, align 4
    %v11 = load.i32 %p11, align 4
    %v12 = load.i32 %p12, align 4
    %v13 = load.i32 %p13, align 4
    %v14 = load.i32 %p14, align 4
    %v15 = load.i32 %p15, align 4

    %t0 = trunc.i16 %v0
    %t1 = trunc.i16 %v1
    %t3 = trunc.i16 %v3
    %t4 = trunc.i16 %v4
    %t5 = trunc.i16 %v5
    %t6 = trunc.i16 %v6
    %t7 = trunc.i16 %v7
    %t8 = trunc.i16 %v8
    %t9 = trunc.i16 %v9
    %t10 = trunc.i16 %v10
    %t11 = trunc.i16 %v11
    %t12 = trunc.i16 %v12
    %t13 = trunc.i16 %v13
    %t14 = trunc.i16 %v14
    %t15 = trunc.i16 %v15

    %k = call @sink(%v2)

    %s0 = sext.i32 %t0
    %s1 = sext.i32 %t1
    %m0 = mul.i32 %s0, %s1 [wrap]
    %a0 = add.i32 %m0, %v2 [wrap]

    %s3 = sext.i32 %t3
    %s4 = sext.i32 %t4
    %m1 = mul.i32 %s3, %s4 [wrap]
    %a1 = add.i32 %m1, %v5 [wrap]

    %s6 = sext.i32 %t6
    %s7 = sext.i32 %t7
    %m2 = mul.i32 %s6, %s7 [wrap]
    %a2 = add.i32 %m2, %v8 [wrap]

    %s9 = sext.i32 %t9
    %s10 = sext.i32 %t10
    %m3 = mul.i32 %s9, %s10 [wrap]
    %a3 = add.i32 %m3, %v11 [wrap]

    %s12 = sext.i32 %t12
    %s13 = sext.i32 %t13
    %m4 = mul.i32 %s12, %s13 [wrap]
    %a4 = add.i32 %m4, %v14 [wrap]

    %s15 = sext.i32 %t15
    %m5 = mul.i32 %s15, %s15 [wrap]
    %a5 = add.i32 %m5, %k [wrap]

    %u0 = add.i32 %a0, %a1 [wrap]
    %u1 = add.i32 %u0, %a2 [wrap]
    %u2 = add.i32 %u1, %a3 [wrap]
    %u3 = add.i32 %u2, %a4 [wrap]
    %u4 = add.i32 %u3, %a5 [wrap]
    %u5 = add.i32 %u4, %v0 [wrap]
    %u6 = add.i32 %u5, %v1 [wrap]
    %u7 = add.i32 %u6, %v3 [wrap]
    %u8 = add.i32 %u7, %v4 [wrap]
    %u9 = add.i32 %u8, %v6 [wrap]
    %u10 = add.i32 %u9, %v7 [wrap]
    %u11 = add.i32 %u10, %v9 [wrap]
    %u12 = add.i32 %u11, %v10 [wrap]
    %u13 = add.i32 %u12, %v12 [wrap]
    %u14 = add.i32 %u13, %v13 [wrap]
    %u15 = add.i32 %u14, %v15 [wrap]
    ret %u15
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. BE-P2-04: multi-reg return with narrow i8/i16 args
    %buf = alloca @HFA2
    call @make_hfa(%buf, 17, 42)
    %hp0 = field_ptr @HFA2, %buf, 0
    %hp1 = field_ptr @HFA2, %buf, 1
    %hf0 = load.f32 %hp0, align 4
    %hf1 = load.f32 %hp1, align 4
    %hi0 = fptosi.i32 %hf0 [sat]
    %hi1 = fptosi.i32 %hf1 [sat]
    %hok0 = cmp_eq.i32 %hi0, 17
    %hok1 = cmp_eq.i32 %hi1, 42
    %hok = and.i8 %hok0, %hok1
    br %hok, .t2, .fail1

.t2:
    // 2. BE-P2-05: MI_T2_CMP_SELECT with non-modified imm (12345) and spilled tv/fv
    %sarr = alloca [15 x i32]
    %sq0 = ptr_add.i32 %sarr, 0
    store.i32 3, %sq0, align 4
    %sq1 = ptr_add.i32 %sarr, 4
    store.i32 4, %sq1, align 4
    %sq2 = ptr_add.i32 %sarr, 8
    store.i32 5, %sq2, align 4
    %sq3 = ptr_add.i32 %sarr, 12
    store.i32 6, %sq3, align 4
    %sq4 = ptr_add.i32 %sarr, 16
    store.i32 7, %sq4, align 4
    %sq5 = ptr_add.i32 %sarr, 20
    store.i32 8, %sq5, align 4
    %sq6 = ptr_add.i32 %sarr, 24
    store.i32 9, %sq6, align 4
    %sq7 = ptr_add.i32 %sarr, 28
    store.i32 10, %sq7, align 4
    %sq8 = ptr_add.i32 %sarr, 32
    store.i32 11, %sq8, align 4
    %sq9 = ptr_add.i32 %sarr, 36
    store.i32 12, %sq9, align 4
    %sq10 = ptr_add.i32 %sarr, 40
    store.i32 13, %sq10, align 4
    %sq11 = ptr_add.i32 %sarr, 44
    store.i32 14, %sq11, align 4
    %sq12 = ptr_add.i32 %sarr, 48
    store.i32 15, %sq12, align 4
    %sq13 = ptr_add.i32 %sarr, 52
    store.i32 16, %sq13, align 4
    %sq14 = ptr_add.i32 %sarr, 56
    store.i32 17, %sq14, align 4
    %sr = call @sel_spill(%sarr, 12345, 2)
    %sok = cmp_eq.i32 %sr, 31
    br %sok, .t3, .fail2

.t3:
    // 3. BE-P1-T2: 2-scratch smlabb with non-zero upper 16 bits
    %arr = alloca [16 x i32]
    %q0 = ptr_add.i32 %arr, 0
    %q1 = ptr_add.i32 %arr, 4
    %q2 = ptr_add.i32 %arr, 8
    %q3 = ptr_add.i32 %arr, 12
    %q4 = ptr_add.i32 %arr, 16
    %q5 = ptr_add.i32 %arr, 20
    %q6 = ptr_add.i32 %arr, 24
    %q7 = ptr_add.i32 %arr, 28
    %q8 = ptr_add.i32 %arr, 32
    %q9 = ptr_add.i32 %arr, 36
    %q10 = ptr_add.i32 %arr, 40
    %q11 = ptr_add.i32 %arr, 44
    %q12 = ptr_add.i32 %arr, 48
    %q13 = ptr_add.i32 %arr, 52
    %q14 = ptr_add.i32 %arr, 56
    %q15 = ptr_add.i32 %arr, 60
    store.i32 65538, %q0, align 4
    store.i32 131075, %q1, align 4
    store.i32 10, %q2, align 4
    store.i32 196612, %q3, align 4
    store.i32 262149, %q4, align 4
    store.i32 20, %q5, align 4
    store.i32 327686, %q6, align 4
    store.i32 393223, %q7, align 4
    store.i32 30, %q8, align 4
    store.i32 458760, %q9, align 4
    store.i32 524297, %q10, align 4
    store.i32 40, %q11, align 4
    store.i32 589834, %q12, align 4
    store.i32 655371, %q13, align 4
    store.i32 50, %q14, align 4
    store.i32 720908, %q15, align 4
    %r = call @smlabb_spill(%arr)
    %hi = shr.i32 %r, 16 [mask]
    %mix = xor.i32 %r, %hi
    %m = and.i32 %mix, 127
    %mok = cmp_eq.i32 %m, 58
    br %mok, .pass, .fail3

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
}
