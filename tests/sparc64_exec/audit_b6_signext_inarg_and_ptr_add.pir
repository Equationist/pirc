// Regression test for B6 SPARC64 fixes:
// 1. 7th+ signext stack parameters (i8, i16, i32) must load sign-extended (ldsb/ldsh/ldsw)
//    matching pir_isel_analyze_int_props PIR_VPROP_SEXT8/16/32 assumptions.
// 2. ptr_add.i32 must sign-extend negative 32-bit offsets (signed imm, u32 bit-pattern
//    4294967288 == -8, and register offset) to 64 bits at both -O0 and -O2.
// 3. 8-register f32 struct return (32 bytes across %f0..%f7) must not overflow ret_vs.
target "sparc64-unknown-elf"

type @Vec8f = { f32, f32, f32, f32, f32, f32, f32, f32 }

func @make_vec8f(%out: retbuf(@Vec8f), %base: f32) -> void cc "c" noinline nounwind {
.entry:
    %c1 = const.f32 1.0
    %c2 = const.f32 2.0
    %c3 = const.f32 3.0
    %c4 = const.f32 4.0
    %c5 = const.f32 5.0
    %c6 = const.f32 6.0
    %c7 = const.f32 7.0
    %v1 = fadd.f32 %base, %c1
    %v2 = fadd.f32 %base, %c2
    %v3 = fadd.f32 %base, %c3
    %v4 = fadd.f32 %base, %c4
    %v5 = fadd.f32 %base, %c5
    %v6 = fadd.f32 %base, %c6
    %v7 = fadd.f32 %base, %c7
    %p0 = field_ptr @Vec8f, %out, 0
    %p1 = field_ptr @Vec8f, %out, 1
    %p2 = field_ptr @Vec8f, %out, 2
    %p3 = field_ptr @Vec8f, %out, 3
    %p4 = field_ptr @Vec8f, %out, 4
    %p5 = field_ptr @Vec8f, %out, 5
    %p6 = field_ptr @Vec8f, %out, 6
    %p7 = field_ptr @Vec8f, %out, 7
    store.f32 %base, %p0, align 4
    store.f32 %v1, %p1, align 4
    store.f32 %v2, %p2, align 4
    store.f32 %v3, %p3, align 4
    store.f32 %v4, %p4, align 4
    store.f32 %v5, %p5, align 4
    store.f32 %v6, %p6, align 4
    store.f32 %v7, %p7, align 4
    ret
}

func @check_stack_signext(%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %s8: i8 signext, %s16: i16 signext, %s32: i32 signext, %u8: i8 zeroext, %u16: i16 zeroext, %u32: i32 zeroext) -> i64 cc "c" noinline nounwind {
.entry:
    %e8  = sext.i64 %s8
    %e16 = sext.i64 %s16
    %e32 = sext.i64 %s32
    %z8  = zext.i64 %u8
    %z16 = zext.i64 %u16
    %z32 = zext.i64 %u32
    %t0  = add.i64 %a0, %a5 [wrap]
    %t1  = add.i64 %t0, %e8 [wrap]
    %t2  = add.i64 %t1, %e16 [wrap]
    %t3  = add.i64 %t2, %e32 [wrap]
    %t4  = add.i64 %t3, %z8 [wrap]
    %t5  = add.i64 %t4, %z16 [wrap]
    %t6  = add.i64 %t5, %z32 [wrap]
    ret %t6
}

func @check_ptr_add_i32(%neg_reg: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %arr = alloca.ptr 32, align 8
    %e0 = ptr_add.i64 %arr, 0
    %e1 = ptr_add.i64 %arr, 4
    %e2 = ptr_add.i64 %arr, 8
    %e3 = ptr_add.i64 %arr, 12
    store.i32 11, %e0, align 4
    store.i32 22, %e1, align 4
    store.i32 33, %e2, align 4
    store.i32 44, %e3, align 4
    // Negative signed i32 immediate: e3 + (-4) -> e2 (33)
    %pm1 = ptr_add.i32 %e3, -4
    %lm1 = load.i32 %pm1, align 4
    // Unsigned 32-bit bit-pattern for -8 (0xFFFFFFF8 = 4294967288): e3 + (-8) -> e1 (22)
    %pm2 = ptr_add.i32 %e3, 4294967288
    %lm2 = load.i32 %pm2, align 4
    // Register negative i32 offset (-12): e3 + (-12) -> e0 (11)
    %pm3 = ptr_add.i32 %e3, %neg_reg
    %lm3 = load.i32 %pm3, align 4
    %s1 = add.i32 %lm1, %lm2 [wrap]
    %s2 = add.i32 %s1, %lm3 [wrap]
    ret %s2
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1 + 6 + (-5) + (-1000) + (-100000) + 251 + 64536 + 4294867296
    // = 7 - 101005 + 64787 + 4294867296 = 4294831085
    %r1 = call @check_stack_signext(1, 2, 3, 4, 5, 6, -5, -1000, -100000, -5, -1000, -100000)
    %ok1 = cmp_eq.i64 %r1, 4294831085
    br %ok1, .c2, .fail1

.c2:
    %r2 = call @check_ptr_add_i32(-12)
    %ok2 = cmp_eq.i32 %r2, 66
    br %ok2, .c3, .fail2

.c3:
    %vbuf = alloca.ptr 32, align 4
    call @make_vec8f(%vbuf, 10.0)
    %q0 = field_ptr @Vec8f, %vbuf, 0
    %q4 = field_ptr @Vec8f, %vbuf, 4
    %q7 = field_ptr @Vec8f, %vbuf, 7
    %f0 = load.f32 %q0, align 4
    %f4 = load.f32 %q4, align 4
    %f7 = load.f32 %q7, align 4
    %fs0 = fadd.f32 %f0, %f4
    %fs1 = fadd.f32 %fs0, %f7
    // 10.0 + 14.0 + 17.0 = 41.0
    %i41 = fptosi.i32 %fs1 [trap]
    %ok3 = cmp_eq.i32 %i41, 41
    br %ok3, .pass, .fail3

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
}
