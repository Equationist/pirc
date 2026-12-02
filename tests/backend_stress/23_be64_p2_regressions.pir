// Regression tests for ARM64 & x86-64 backend correctness fixes:
//   - BE-P2-01: inttoptr.ptr of negative i32 constants & values must zero-extend to 64 bits.
//   - BE-P2-02: SysV x86-64 PIR_CABI_RET_MULTI_REG must honor has_reg_offsets/reg_offsets[]
//               (e.g. { f32, i64 } with regs=[f32, i64], reg_offsets=[0, 8]).
target "aarch64-apple-darwin"

type @S_F32_I64 = { f32, i64 }
type @S_F32_I32_I8 = { f32, i32, i8 }

func @inttoptr_neg_i32_const() -> i64 noinline nounwind {
.entry:
    %c = const.i32 -1
    %p = inttoptr.ptr %c
    %r = ptrtoint.i64 %p
    ret %r
}

func @inttoptr_neg_i32_min() -> i64 noinline nounwind {
.entry:
    %c = const.i32 -2147483648
    %p = inttoptr.ptr %c
    %r = ptrtoint.i64 %p
    ret %r
}

func @inttoptr_neg_i32_dyn(%x: i32) -> i64 noinline nounwind {
.entry:
    %p = inttoptr.ptr %x
    %r = ptrtoint.i64 %p
    ret %r
}

func @make_f32_i64(%out: retbuf(@S_F32_I64), %x: i64) -> void cc "c" noinline nounwind {
.entry:
    %p0 = field_ptr @S_F32_I64, %out, 0
    store.f32 1.5, %p0, align 4
    %p1 = field_ptr @S_F32_I64, %out, 1
    store.i64 %x, %p1, align 8
    ret
}

func @make_f32_i32_i8(%out: retbuf(@S_F32_I32_I8), %a: i32, %b: i8) -> void cc "c" noinline nounwind {
.entry:
    %p0 = field_ptr @S_F32_I32_I8, %out, 0
    store.f32 2.25, %p0, align 4
    %p1 = field_ptr @S_F32_I32_I8, %out, 1
    store.i32 %a, %p1, align 4
    %p2 = field_ptr @S_F32_I32_I8, %out, 2
    store.i8 %b, %p2, align 1
    ret
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. BE-P2-01: inttoptr zero-extension for negative i32 constants & runtime values
    %r1 = call @inttoptr_neg_i32_const()
    %ok1 = cmp_eq.i64 %r1, 4294967295
    br %ok1, .t2, .fail1

.t2:
    %r2 = call @inttoptr_neg_i32_min()
    %ok2 = cmp_eq.i64 %r2, 2147483648
    br %ok2, .t3, .fail2

.t3:
    %neg = const.i32 -42
    %r3 = call @inttoptr_neg_i32_dyn(%neg)
    %ok3 = cmp_eq.i64 %r3, 4294967254
    br %ok3, .t4, .fail3

.t4:
    // 2. BE-P2-02: SysV multi-reg return { f32, i64 } with reg_offsets=[0, 8]
    %buf = alloca @S_F32_I64
    %b0 = ptr_add.i64 %buf, 0
    store.i64 0, %b0, align 8
    %b8 = ptr_add.i64 %buf, 8
    store.i64 0, %b8, align 8
    call @make_f32_i64(%buf, 0x1122334455667788)
    %f0p = field_ptr @S_F32_I64, %buf, 0
    %f0  = load.f32 %f0p, align 4
    %f0_ok = fcmp_oeq.f32 %f0, 1.5
    %f1p = field_ptr @S_F32_I64, %buf, 1
    %f1  = load.i64 %f1p, align 8
    %f1_ok = cmp_eq.i64 %f1, 0x1122334455667788
    %ok4 = and.i8 %f0_ok, %f1_ok
    br %ok4, .t5, .fail4

.t5:
    // 3. BE-P2-02: SysV partial trailing multi-reg return { f32, i32, i8 } (12B)
    %buf2 = alloca @S_F32_I32_I8
    call @make_f32_i32_i8(%buf2, 0x12345678, 0x5A)
    %q0p = field_ptr @S_F32_I32_I8, %buf2, 0
    %q0  = load.f32 %q0p, align 4
    %q0_ok = fcmp_oeq.f32 %q0, 2.25
    %q1p = field_ptr @S_F32_I32_I8, %buf2, 1
    %q1  = load.i32 %q1p, align 4
    %q1_ok = cmp_eq.i32 %q1, 0x12345678
    %q2p = field_ptr @S_F32_I32_I8, %buf2, 2
    %q2  = load.i8 %q2p, align 1
    %q2_ok = cmp_eq.i8 %q2, 0x5A
    %ok5a = and.i8 %q0_ok, %q1_ok
    %ok5  = and.i8 %ok5a, %q2_ok
    br %ok5, .pass, .fail5

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
.fail4:
    ret 4
.fail5:
    ret 5
}
