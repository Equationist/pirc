// OPT_LEVEL: -O2
// EXPECT_LIR_CONTAINS: call @overaligned_128
// EXPECT_LIR_FORBIDS: call @vdot3
// EXPECT_RET: 0
// Regression test:
// 1) Small byval struct helpers (<= 256B, align <= 64) inline cleanly on x86_64 and
//    preserve byval mutation isolation across -O0, -O1, and -O2.
// 2) Overaligned byval params (byval_align > 64) must NOT be inlined with clamped alignment.

target "x86_64-apple-darwin"

type @Vec3 = { f64, f64, f64 }

func @vdot3(%a: byval(@Vec3), %b: byval(@Vec3)) -> f64 cc "c" inline {
.entry:
    %ax = load.f64 %a, align 8
    %bx = load.f64 %b, align 8
    // Mutate our own byval copy %a[0] = 999.0: caller's copy MUST NOT change!
    store.f64 999.0, %a, align 8
    %p0 = fmul.f64 %ax, %bx
    %a8 = ptr_add.i64 %a, 8
    %b8 = ptr_add.i64 %b, 8
    %ay = load.f64 %a8, align 8
    %by = load.f64 %b8, align 8
    %p1 = fmul.f64 %ay, %by
    %s0 = fadd.f64 %p0, %p1
    ret %s0
}

// Overaligned byval (align 128 > 64): must NOT inline (would clamp alignment to 64)!
func @overaligned_128(%p: ptr byval_size 128 byval_align 128) -> i32 cc "c" inline {
.entry:
    %v = load.i32 %p, align 4
    ret %v
}

export func @main() -> i32 cc "c" {
.entry:
    %u = alloca.ptr 24, align 8
    %v = alloca.ptr 24, align 8
    store.f64 2.0, %u, align 8
    %u8 = ptr_add.i64 %u, 8
    store.f64 3.0, %u8, align 8
    %u16 = ptr_add.i64 %u, 16
    store.f64 0.0, %u16, align 8
    store.f64 4.0, %v, align 8
    %v8 = ptr_add.i64 %v, 8
    store.f64 5.0, %v8, align 8
    %v16 = ptr_add.i64 %v, 16
    store.f64 0.0, %v16, align 8

    // Expected dot = 2*4 + 3*5 = 23.0, and %u[0] must remain 2.0!
    %d = call @vdot3(%u: byval(@Vec3), %v: byval(@Vec3))
    %u0_after = load.f64 %u, align 8
    %ok1 = fcmp_oeq.f64 %d, 23.0
    %ok2 = fcmp_oeq.f64 %u0_after, 2.0
    %ok12 = and.i8 %ok1, %ok2
    br %ok12, .t2, .fail
.t2:
    %big = alloca.ptr 128, align 128
    store.i32 77, %big, align 4
    %r = call @overaligned_128(%big byval_size 128 byval_align 128)
    %ok3 = cmp_eq.i32 %r, 77
    %ret = select.i32 %ok3, 0, 1
    ret %ret
.fail:
    ret 1
}
