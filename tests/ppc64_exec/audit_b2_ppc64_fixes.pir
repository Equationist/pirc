// Regression for Fix B2 (PowerPC64 ELFv2 backend):
//   1. ptr_add.i32 sign-extension: negative simm16, u32 bit-pattern (4294967288 = -8),
//      large negative i32 immediate (-40000, outside simm16), and register i32 offset.
//   2. Heavy spill + unaligned 8B stack slot store (exercises r30 save-mask guard).
//   3. Unsigned counted loop LSR (MI_PPC_CMPLW / MI_PPC_CMPLWI).
//   4. Vector div/rem & fptosi/fptoui [sat]/[trap] via PirVecIselHooks.cur_mblk pointer,
//      plus callee-saved VR preservation across calls.
target "powerpc64le-unknown-elf"

func @keep64(%x: i64) -> i64 cc "c" nounwind { .entry: ret %x }
func @keep32(%x: i32) -> i32 cc "c" nounwind { .entry: ret %x }
func @noop() -> void cc "c" nounwind { .entry: ret }

func @test_ptr_add_i32(%k: i32) -> i32 cc "c" nounwind {
.entry:
    %big = alloca.ptr 40032, align 8
    %e0 = ptr_add.i64 %big, 0
    %e1 = ptr_add.i64 %big, 4
    %e2 = ptr_add.i64 %big, 8
    %e3 = ptr_add.i64 %big, 12
    %end = ptr_add.i64 %big, 40004
    store.i32 11, %e0, align 4
    store.i32 22, %e1, align 4
    store.i32 33, %e2, align 4
    store.i32 44, %e3, align 4

    // Negative simm16 i32 immediate
    %p1 = ptr_add.i32 %e3, -4
    %v1 = load.i32 %p1, align 4

    // Unsigned u32 bit-pattern for -8 (0xFFFFFFF8 = 4294967288)
    %p2 = ptr_add.i32 %e3, 4294967288
    %v2 = load.i32 %p2, align 4

    // Large negative i32 immediate outside simm16: 40004 + (-40000) -> 4 (22)
    %p3 = ptr_add.i32 %end, -40000
    %v3 = load.i32 %p3, align 4

    // Unsigned u32 bit-pattern outside simm16: 40004 + (-40004) = 4294927292 -> 0 (11)
    %p4 = ptr_add.i32 %end, 4294927292
    %v4 = load.i32 %p4, align 4

    // Register negative i32 offset (with potential non-sign-extended upper 32 bits from u32 op)
    %negk = sub.i32 0, %k [wrap]
    %p5 = ptr_add.i32 %e3, %negk
    %v5 = load.i32 %p5, align 4

    %s0 = add.i32 %v1, %v2 [wrap]
    %s1 = add.i32 %s0, %v3 [wrap]
    %s2 = add.i32 %s1, %v4 [wrap]
    %s3 = add.i32 %s2, %v5 [wrap]
    // Expected when k=12: 33 + 22 + 22 + 11 + 11 = 99
    ret %s3
}

func @test_unaligned_spill(%seed: i64) -> i64 cc "c" nounwind {
.entry:
    %buf = alloca.ptr 32, align 8
    %a0  = call @keep64(%seed)
    %a1  = add.i64 %a0, 1 [wrap]
    %a2  = add.i64 %a0, 2 [wrap]
    %a3  = add.i64 %a0, 3 [wrap]
    %a4  = add.i64 %a0, 4 [wrap]
    %a5  = add.i64 %a0, 5 [wrap]
    %a6  = add.i64 %a0, 6 [wrap]
    %a7  = add.i64 %a0, 7 [wrap]
    %a8  = add.i64 %a0, 8 [wrap]
    %a9  = add.i64 %a0, 9 [wrap]
    %a10 = add.i64 %a0, 10 [wrap]
    %a11 = add.i64 %a0, 11 [wrap]
    %a12 = add.i64 %a0, 12 [wrap]
    %a13 = add.i64 %a0, 13 [wrap]
    %a14 = add.i64 %a0, 14 [wrap]
    %a15 = add.i64 %a0, 15 [wrap]
    %a16 = add.i64 %a0, 16 [wrap]
    %a17 = add.i64 %a0, 17 [wrap]
    %a18 = add.i64 %a0, 18 [wrap]
    %a19 = add.i64 %a0, 19 [wrap]
    %a20 = add.i64 %a0, 20 [wrap]
    %a21 = add.i64 %a0, 21 [wrap]
    %a22 = add.i64 %a0, 22 [wrap]
    %a23 = add.i64 %a0, 23 [wrap]
    call @noop()

    // Unaligned 8-byte stores into stack slot (disp = 1, 9, 17)
    %u1 = ptr_add.i64 %buf, 1
    %u2 = ptr_add.i64 %buf, 9
    %u3 = ptr_add.i64 %buf, 17
    store.i64 %a20, %u1, align 1
    store.i64 %a21, %u2, align 1
    store.i64 %a22, %u3, align 1

    %l1 = load.i64 %u1, align 1
    %l2 = load.i64 %u2, align 1
    %l3 = load.i64 %u3, align 1

    %s0 = add.i64 %a0, %a1 [wrap]
    %s1 = add.i64 %s0, %a2 [wrap]
    %s2 = add.i64 %s1, %a3 [wrap]
    %s3 = add.i64 %s2, %a4 [wrap]
    %s4 = add.i64 %s3, %a5 [wrap]
    %s5 = add.i64 %s4, %a6 [wrap]
    %s6 = add.i64 %s5, %a7 [wrap]
    %s7 = add.i64 %s6, %a8 [wrap]
    %s8 = add.i64 %s7, %a9 [wrap]
    %s9 = add.i64 %s8, %a10 [wrap]
    %s10 = add.i64 %s9, %a11 [wrap]
    %s11 = add.i64 %s10, %a12 [wrap]
    %s12 = add.i64 %s11, %a13 [wrap]
    %s13 = add.i64 %s12, %a14 [wrap]
    %s14 = add.i64 %s13, %a15 [wrap]
    %s15 = add.i64 %s14, %a16 [wrap]
    %s16 = add.i64 %s15, %a17 [wrap]
    %s17 = add.i64 %s16, %a18 [wrap]
    %s18 = add.i64 %s17, %a19 [wrap]
    %s19 = add.i64 %s18, %a23 [wrap]
    %s20 = add.i64 %s19, %l1 [wrap]
    %s21 = add.i64 %s20, %l2 [wrap]
    %s22 = add.i64 %s21, %l3 [wrap]
    // Sum of (seed + 0..23) = 24*seed + 276
    ret %s22
}

func @sum_unsigned_loop(%p: ptr, %n16: i16) -> i32 cc "c" nounwind {
.entry:
    %n = zext.i64 %n16
    %c0 = cmp_eq.i64 %n, 0
    br %c0, .done(0), .loop(0, 0)
.loop(%i: i64, %acc: i32):
    %off = shl.i64 %i, 2
    %ep = ptr_add.i64 %p, %off
    %v = load.i32 %ep, align 4
    %acc2 = add.i32 %acc, %v [wrap]
    %i2 = add.i64 %i, 1 [wrap]
    %lt = cmp_lt_u.i64 %i2, %n
    br %lt, .loop(%i2, %acc2), .done(%acc2)
.done(%res: i32):
    ret %res
}

func @test_vec_ops(%a: v4i32, %b: v4i32, %vf: v4f32) -> i32 cc "c" nounwind {
.entry:
    %q = div_s.v4i32 %a, %b
    %r = rem_s.v4i32 %a, %b
    call @noop()
    %fs = fptosi.v4i32 %vf [trap]
    %fu = fptoui.v4i32 %vf [trap]
    %t0 = add.v4i32 %q, %r [wrap]
    %t1 = add.v4i32 %t0, %fs [wrap]
    %t2 = add.v4i32 %t1, %fu [wrap]
    %t3 = add.v4i32 %t2, %a [wrap]
    %l0 = extract.v4i32 %t3, 0
    %l1 = extract.v4i32 %t3, 1
    %l2 = extract.v4i32 %t3, 2
    %l3 = extract.v4i32 %t3, 3
    %s0 = add.i32 %l0, %l1 [wrap]
    %s1 = add.i32 %l2, %l3 [wrap]
    %s2 = add.i32 %s0, %s1 [wrap]
    ret %s2
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. ptr_add.i32 tests
    %k12 = call @keep32(12)
    %r1 = call @test_ptr_add_i32(%k12)
    %ok1 = cmp_eq.i32 %r1, 99
    br %ok1, .t2, .fail1
.fail1:
    ret 1

.t2:
    // 2. Heavy spill + unaligned 8B stack slot store
    %r2 = call @test_unaligned_spill(10)
    // 24*10 + 276 = 516
    %ok2 = cmp_eq.i64 %r2, 516
    br %ok2, .t3, .fail2
.fail2:
    ret 2

.t3:
    // 3. Unsigned counted loop LSR
    %arr = alloca.ptr 32, align 4
    %a0 = ptr_add.i64 %arr, 0
    %a1 = ptr_add.i64 %arr, 4
    %a2 = ptr_add.i64 %arr, 8
    %a3 = ptr_add.i64 %arr, 12
    %a4 = ptr_add.i64 %arr, 16
    store.i32 3, %a0, align 4
    store.i32 7, %a1, align 4
    store.i32 11, %a2, align 4
    store.i32 13, %a3, align 4
    store.i32 17, %a4, align 4
    %r3 = call @sum_unsigned_loop(%arr, 5)
    // 3 + 7 + 11 + 13 + 17 = 51
    %ok3 = cmp_eq.i32 %r3, 51
    br %ok3, .t4, .fail3
.fail3:
    ret 3

.t4:
    // 4. Vector div/rem + fptosi/fptoui [trap] + callee-saved VR preservation
    %va0 = splat.v4i32 25
    %va1 = insert.v4i32 %va0, -17, 1
    %va2 = insert.v4i32 %va1, 100, 2
    %va3 = insert.v4i32 %va2, 42, 3
    %vb0 = splat.v4i32 4
    %vb1 = insert.v4i32 %vb0, 5, 1
    %vb2 = insert.v4i32 %vb1, 7, 2
    %vb3 = insert.v4i32 %vb2, 6, 3
    %vf0 = splat.v4f32 1.5
    %vf1 = insert.v4f32 %vf0, 2.75, 1
    %vf2 = insert.v4f32 %vf1, 3.25, 2
    %vf3 = insert.v4f32 %vf2, 4.9, 3
    %r4 = call @test_vec_ops(%va3, %vb3, %vf3)
    // q = [6, -3, 14, 7] -> sum 24
    // r = [1, -2, 2, 0] -> sum 1
    // fs = [1, 2, 3, 4] -> sum 10
    // fu = [1, 2, 3, 4] -> sum 10
    // a = [25, -17, 100, 42] -> sum 150
    // total = 24 + 1 + 10 + 10 + 150 = 195
    %ok4 = cmp_eq.i32 %r4, 195
    br %ok4, .pass, .fail4
.fail4:
    ret 4

.pass:
    ret 0
}
