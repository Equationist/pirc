; Pre-release regression test for SPARC64 backend:
;   1. Variadic `byval` structs containing f32 ({ f32, f32 }, { i32, f32 }, { f32 })
;      passed both in GP slots (< 6) and on the stack (>= 6).
;   2. Non-variadic grouped { i32, i32 }, { i32, f32 }, and { f32, f32 } byval structs
;      in GP/FP slots (verifying GP i32 pair OR-merge in Pass 0/2).
.target "sparc64-unknown-elf"

.type @TwoF32, struct
    .field f32
    .field f32
.endtype

.type @I32F32, struct
    .field i32
    .field f32
.endtype

.type @OneF32, struct
    .field f32
.endtype

.type @TwoI32, struct
    .field i32
    .field i32
.endtype

.proc @va_structs (%tag: i64, ...) : i32, cc "c", nounwind, noinline
entry:
    %ap = alloca va_list
    va_start %ap
    %s1 = alloca.ptr 8, align 4
    va_arg_buf @TwoF32, %s1, %ap
    %s2 = alloca.ptr 8, align 4
    va_arg_buf @I32F32, %s2, %ap
    %s3 = alloca.ptr 4, align 4
    va_arg_buf @OneF32, %s3, %ap
    %p1a = field_ptr @TwoF32, %s1, 0
    %p1b = field_ptr @TwoF32, %s1, 1
    %f1a = load.f32 %p1a, align 4
    %f1b = load.f32 %p1b, align 4
    %p2a = field_ptr @I32F32, %s2, 0
    %p2b = field_ptr @I32F32, %s2, 1
    %i2a = load.i32 %p2a, align 4
    %f2b = load.f32 %p2b, align 4
    %p3a = field_ptr @OneF32, %s3, 0
    %f3a = load.f32 %p3a, align 4
    va_end %ap
    %fs0 = fadd.f32 %f1a, %f1b
    %fs1 = fadd.f32 %fs0, %f2b
    %fs2 = fadd.f32 %fs1, %f3a
    %fi = fptosi.i32 %fs2 [trap]
    %t32 = trunc.i32 %tag
    %r0 = add.i32 %fi, %i2a
    %r1 = add.i32 %r0, %t32
    ret %r1
.endproc

.proc @va_structs_stack (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, ...) : i32, cc "c", nounwind, noinline
entry:
    %ap = alloca va_list
    va_start %ap
    %s1 = alloca.ptr 8, align 4
    va_arg_buf @TwoF32, %s1, %ap
    %s2 = alloca.ptr 8, align 4
    va_arg_buf @I32F32, %s2, %ap
    va_end %ap
    %p1a = field_ptr @TwoF32, %s1, 0
    %p1b = field_ptr @TwoF32, %s1, 1
    %f1a = load.f32 %p1a, align 4
    %f1b = load.f32 %p1b, align 4
    %p2a = field_ptr @I32F32, %s2, 0
    %p2b = field_ptr @I32F32, %s2, 1
    %i2a = load.i32 %p2a, align 4
    %f2b = load.f32 %p2b, align 4
    %fs0 = fadd.f32 %f1a, %f1b
    %fs1 = fadd.f32 %fs0, %f2b
    %fi = fptosi.i32 %fs1 [trap]
    %h = add.i64 %a0, %a5
    %h32 = trunc.i32 %h
    %r0 = add.i32 %fi, %i2a
    %r1 = add.i32 %r0, %h32
    ret %r1
.endproc

.proc @direct_structs (%a: byval(@TwoI32), %b: byval(@I32F32), %c: byval(@TwoF32)) : i32, cc "c", nounwind, noinline
entry:
    %pa0 = field_ptr @TwoI32, %a, 0
    %pa1 = field_ptr @TwoI32, %a, 1
    %va0 = load.i32 %pa0, align 4
    %va1 = load.i32 %pa1, align 4
    %pb0 = field_ptr @I32F32, %b, 0
    %pb1 = field_ptr @I32F32, %b, 1
    %vb0 = load.i32 %pb0, align 4
    %vb1 = load.f32 %pb1, align 4
    %pc0 = field_ptr @TwoF32, %c, 0
    %pc1 = field_ptr @TwoF32, %c, 1
    %vc0 = load.f32 %pc0, align 4
    %vc1 = load.f32 %pc1, align 4
    %fs0 = fadd.f32 %vb1, %vc0
    %fs1 = fadd.f32 %fs0, %vc1
    %fi = fptosi.i32 %fs1 [trap]
    %s0 = add.i32 %va0, %va1
    %s1 = add.i32 %s0, %vb0
    %s2 = add.i32 %s1, %fi
    ret %s2
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %st1 = alloca.ptr 8, align 4
    %st1_0 = field_ptr @TwoF32, %st1, 0
    %st1_1 = field_ptr @TwoF32, %st1, 1
    store.f32 10.5, %st1_0, align 4
    store.f32 20.5, %st1_1, align 4

    %st2 = alloca.ptr 8, align 4
    %st2_0 = field_ptr @I32F32, %st2, 0
    %st2_1 = field_ptr @I32F32, %st2, 1
    store.i32 7, %st2_0, align 4
    store.f32 4.0, %st2_1, align 4

    %st3 = alloca.ptr 4, align 4
    %st3_0 = field_ptr @OneF32, %st3, 0
    store.f32 5.0, %st3_0, align 4

    %r1 = call @va_structs(3, %st1: byval(@TwoF32), %st2: byval(@I32F32), %st3: byval(@OneF32))
    ; (10.5 + 20.5 + 4.0 + 5.0) + 7 + 3 = 50
    %ok1 = cmp_eq.i32 %r1, 50
    br %ok1, t2, fail1
fail1:
    ret 1
t2:
    %r2 = call @va_structs_stack(1, 2, 3, 4, 5, 6, %st1: byval(@TwoF32), %st2: byval(@I32F32))
    ; (10.5 + 20.5 + 4.0) + 7 + (1 + 6) = 49
    %ok2 = cmp_eq.i32 %r2, 49
    br %ok2, t3, fail2
fail2:
    ret 2
t3:
    %st4 = alloca.ptr 8, align 4
    %st4_0 = field_ptr @TwoI32, %st4, 0
    %st4_1 = field_ptr @TwoI32, %st4, 1
    store.i32 100, %st4_0, align 4
    store.i32 23, %st4_1, align 4
    %r3 = call @direct_structs(%st4, %st2, %st1)
    ; 100 + 23 + 7 + (4.0 + 10.5 + 20.5) = 165
    %ok3 = cmp_eq.i32 %r3, 165
    br %ok3, pass, fail3
fail3:
    ret 3
pass:
    ret 0
.endproc
