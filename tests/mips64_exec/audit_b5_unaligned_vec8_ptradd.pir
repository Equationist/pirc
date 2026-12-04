// MODE: HIR
// EXPECT_RET: 0
// Regression for Fix B5 (MIPS64):
//   1. Unaligned 8-byte vector loads/stores (v4i16, v8i8, v2i32) at offsets +1,+2,+3,+5,+7
//      via 2-insn MIPS64r2 ldl/ldr & sdl/sdr on BOTH Big-Endian & Little-Endian,
//      including sentinel-byte integrity checks and disp=32762 boundary (disp+7 > 32767).
//   2. dot_q15 unaligned v4i16 align 2 loop kernel.
//   3. ptr_add.i32 sign-extension for negative immediates (-4, 4294967288, 4294927296)
//      and zero-extended lwu register offsets.
//   4. Delegated vector div/rem & saturating fptoi lane loops.
target "mips64-unknown-elf"

@g_big = global [40032 x i8] = zeroinit, align 8

func @dot_q15(%a: ptr, %b: ptr, %n4: i64) -> i32 cc "c" nounwind {
.entry:
    %z = splat.v4i32 0
    jmp .loop(0, %z)
.loop(%i: i64, %acc: v4i32):
    %done = cmp_ge_s.i64 %i, %n4
    br %done, .exit, .body
.body:
    %byte_off = shl.i64 %i, 3
    %pa = ptr_add.i64 %a, %byte_off
    %pb = ptr_add.i64 %b, %byte_off
    %va16 = load.v4i16 %pa, align 2
    %vb16 = load.v4i16 %pb, align 2
    %va32 = sext.v4i32 %va16
    %vb32 = sext.v4i32 %vb16
    %prod = mul.v4i32 %va32, %vb32 [wrap]
    %acc2 = add.v4i32 %acc, %prod [wrap]
    %i2   = add.i64 %i, 1 [wrap]
    jmp .loop(%i2, %acc2)
.exit:
    %e0 = extract.v4i32 %acc, 0
    %e1 = extract.v4i32 %acc, 1
    %e2 = extract.v4i32 %acc, 2
    %e3 = extract.v4i32 %acc, 3
    %s0 = add.i32 %e0, %e1 [wrap]
    %s1 = add.i32 %e2, %e3 [wrap]
    %sum = add.i32 %s0, %s1 [wrap]
    ret %sum
}

func @check_unaligned_offset(%off: i64) -> i32 cc "c" nounwind {
.entry:
    %buf = alloca.ptr 32, align 8
    // Fill guard sentinels 0x5A around the 8-byte target window
    %p_pre  = ptr_add.i64 %buf, %off
    %p_bef  = ptr_add.i64 %p_pre, -1
    %p_aft  = ptr_add.i64 %p_pre, 8
    store.i8 90, %p_bef, align 1
    store.i8 -91, %p_aft, align 1

    // 1. v4i16 unaligned store + load
    %h0 = splat.v4i16 0
    %h1 = insert.v4i16 %h0, -1234, 0
    %h2 = insert.v4i16 %h1, 2345, 1
    %h3 = insert.v4i16 %h2, -3456, 2
    %h4 = insert.v4i16 %h3, 4567, 3
    store.v4i16 %h4, %p_pre, align 1
    %hl = load.v4i16 %p_pre, align 1
    %hl0 = extract.v4i16 %hl, 0
    %hl1 = extract.v4i16 %hl, 1
    %hl2 = extract.v4i16 %hl, 2
    %hl3 = extract.v4i16 %hl, 3
    %sb0 = load.i8 %p_bef, align 1
    %sa0 = load.i8 %p_aft, align 1
    %ok1 = cmp_eq.i16 %hl0, -1234
    %ok2 = cmp_eq.i16 %hl1, 2345
    %ok3 = cmp_eq.i16 %hl2, -3456
    %ok4 = cmp_eq.i16 %hl3, 4567
    %ok5 = cmp_eq.i8 %sb0, 90
    %ok6 = cmp_eq.i8 %sa0, -91

    // 2. v8i8 unaligned store + load
    %b0 = splat.v8i8 1
    %b1 = insert.v8i8 %b0, 11, 0
    %b2 = insert.v8i8 %b1, -22, 1
    %b3 = insert.v8i8 %b2, 33, 2
    %b4 = insert.v8i8 %b3, -44, 3
    %b5 = insert.v8i8 %b4, 55, 4
    %b6 = insert.v8i8 %b5, -66, 5
    %b7 = insert.v8i8 %b6, 77, 6
    %b8 = insert.v8i8 %b7, -88, 7
    store.v8i8 %b8, %p_pre, align 1
    %bl = load.v8i8 %p_pre, align 1
    %bl0 = extract.v8i8 %bl, 0
    %bl3 = extract.v8i8 %bl, 3
    %bl7 = extract.v8i8 %bl, 7
    %sb1 = load.i8 %p_bef, align 1
    %sa1 = load.i8 %p_aft, align 1
    %ok7  = cmp_eq.i8 %bl0, 11
    %ok8  = cmp_eq.i8 %bl3, -44
    %ok9  = cmp_eq.i8 %bl7, -88
    %ok10 = cmp_eq.i8 %sb1, 90
    %ok11 = cmp_eq.i8 %sa1, -91

    // 3. v2i32 unaligned store + load
    %w0 = splat.v2i32 0
    %w1 = insert.v2i32 %w0, 305419896, 0
    %w2 = insert.v2i32 %w1, -19088744, 1
    store.v2i32 %w2, %p_pre, align 1
    %wl = load.v2i32 %p_pre, align 1
    %wl0 = extract.v2i32 %wl, 0
    %wl1 = extract.v2i32 %wl, 1
    %sb2 = load.i8 %p_bef, align 1
    %sa2 = load.i8 %p_aft, align 1
    %ok12 = cmp_eq.i32 %wl0, 305419896
    %ok13 = cmp_eq.i32 %wl1, -19088744
    %ok14 = cmp_eq.i8 %sb2, 90
    %ok15 = cmp_eq.i8 %sa2, -91

    %c1  = and.i8 %ok1, %ok2
    %c2  = and.i8 %c1, %ok3
    %c3  = and.i8 %c2, %ok4
    %c4  = and.i8 %c3, %ok5
    %c5  = and.i8 %c4, %ok6
    %c6  = and.i8 %c5, %ok7
    %c7  = and.i8 %c6, %ok8
    %c8  = and.i8 %c7, %ok9
    %c9  = and.i8 %c8, %ok10
    %c10 = and.i8 %c9, %ok11
    %c11 = and.i8 %c10, %ok12
    %c12 = and.i8 %c11, %ok13
    %c13 = and.i8 %c12, %ok14
    %all = and.i8 %c13, %ok15
    %res = zext.i32 %all
    ret %res
}

func @test_disp_32762(%base: ptr) -> i32 cc "c" nounwind {
.entry:
    // Folded disp=32762 fits simm16, but disp+7=32769 overflows int16_t!
    %p = ptr_add.i64 %base, 32762
    %v0 = splat.v4i16 0
    %v1 = insert.v4i16 %v0, 111, 0
    %v2 = insert.v4i16 %v1, -222, 1
    %v3 = insert.v4i16 %v2, 333, 2
    %v4 = insert.v4i16 %v3, -444, 3
    store.v4i16 %v4, %p, align 2
    %p2 = ptr_add.i64 %base, 32762
    %vl = load.v4i16 %p2, align 2
    %e0 = extract.v4i16 %vl, 0
    %e1 = extract.v4i16 %vl, 1
    %e2 = extract.v4i16 %vl, 2
    %e3 = extract.v4i16 %vl, 3
    %ok0 = cmp_eq.i16 %e0, 111
    %ok1 = cmp_eq.i16 %e1, -222
    %ok2 = cmp_eq.i16 %e2, 333
    %ok3 = cmp_eq.i16 %e3, -444
    %a0 = and.i8 %ok0, %ok1
    %a1 = and.i8 %ok2, %ok3
    %all = and.i8 %a0, %a1
    %r = zext.i32 %all
    ret %r
}

func @test_ptr_add_i32_all(%base: ptr) -> i32 cc "c" nounwind {
.entry:
    // Store values at base+0, base+4, base+8, base+40000
    %p0 = ptr_add.i64 %base, 0
    %p1 = ptr_add.i64 %base, 4
    %p2 = ptr_add.i64 %base, 8
    %p3 = ptr_add.i64 %base, 12
    %p40k = ptr_add.i64 %base, 40000
    store.i32 101, %p0, align 4
    store.i32 202, %p1, align 4
    store.i32 303, %p2, align 4
    store.i32 404, %p3, align 4

    // 1. Negative imm -4
    %q1 = ptr_add.i32 %p3, -4
    %v1 = load.i32 %q1, align 4
    // 2. Unsigned u32 bit pattern for -8 (4294967288)
    %q2 = ptr_add.i32 %p3, 4294967288
    %v2 = load.i32 %q2, align 4
    // 3. Large negative u32 bit pattern for -40000 (4294927296)
    %q3 = ptr_add.i32 %p40k, 4294927296
    %v3 = load.i32 %q3, align 4
    // 4. Register negative i32 loaded from memory via lwu (zero-extended in 64-bit reg!)
    %off_slot = alloca.ptr 4, align 4
    store.i32 -12, %off_slot, align 4
    %reg_off = load.i32 %off_slot, align 4
    %q4 = ptr_add.i32 %p3, %reg_off
    %v4 = load.i32 %q4, align 4

    // Expected: 303 + 202 + 101 + 101 = 707
    %s1 = add.i32 %v1, %v2 [wrap]
    %s2 = add.i32 %v3, %v4 [wrap]
    %s  = add.i32 %s1, %s2 [wrap]
    ret %s
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. Test unaligned 8B loads/stores at offsets +1, +2, +3, +5, +7
    %u1 = call @check_unaligned_offset(1)
    %u2 = call @check_unaligned_offset(2)
    %u3 = call @check_unaligned_offset(3)
    %u5 = call @check_unaligned_offset(5)
    %u7 = call @check_unaligned_offset(7)
    %us1 = add.i32 %u1, %u2 [wrap]
    %us2 = add.i32 %u3, %u5 [wrap]
    %us3 = add.i32 %us1, %us2 [wrap]
    %us  = add.i32 %us3, %u7 [wrap]
    %ok_u = cmp_eq.i32 %us, 5
    br %ok_u, .t2, .f1
.f1: ret 1

.t2:
    // 2. Test dot_q15 on unaligned i16 arrays (starting at byte offset +2)
    %ba = alloca.ptr 32, align 8
    %bb = alloca.ptr 32, align 8
    %pa = ptr_add.i64 %ba, 2
    %pb = ptr_add.i64 %bb, 6
    // Fill 8 i16s: a = [1, -2, 3, -4, 5, -6, 7, -8], b = [10, 20, 30, 40, 50, 60, 70, 80]
    // Dot = 10 - 40 + 90 - 160 + 250 - 360 + 490 - 640 = -360
    %a0 = splat.v4i16 0
    %a1 = insert.v4i16 %a0, 1, 0
    %a2 = insert.v4i16 %a1, -2, 1
    %a3 = insert.v4i16 %a2, 3, 2
    %a4 = insert.v4i16 %a3, -4, 3
    store.v4i16 %a4, %pa, align 2
    %pa_hi = ptr_add.i64 %pa, 8
    %a5 = insert.v4i16 %a0, 5, 0
    %a6 = insert.v4i16 %a5, -6, 1
    %a7 = insert.v4i16 %a6, 7, 2
    %a8 = insert.v4i16 %a7, -8, 3
    store.v4i16 %a8, %pa_hi, align 2

    %b1 = insert.v4i16 %a0, 10, 0
    %b2 = insert.v4i16 %b1, 20, 1
    %b3 = insert.v4i16 %b2, 30, 2
    %b4 = insert.v4i16 %b3, 40, 3
    store.v4i16 %b4, %pb, align 2
    %pb_hi = ptr_add.i64 %pb, 8
    %b5 = insert.v4i16 %a0, 50, 0
    %b6 = insert.v4i16 %b5, 60, 1
    %b7 = insert.v4i16 %b6, 70, 2
    %b8 = insert.v4i16 %b7, 80, 3
    store.v4i16 %b8, %pb_hi, align 2

    %dot = call @dot_q15(%pa, %pb, 2)
    %ok_d = cmp_eq.i32 %dot, -360
    br %ok_d, .t3, .f2
.f2: ret 2

.t3:
    // 3. Test disp=32762 (disp+7 overflows int16_t) and ptr_add.i32 negative offsets
    %g = addr @g_big
    %ok_disp = call @test_disp_32762(%g)
    %ok3a = cmp_eq.i32 %ok_disp, 1
    br %ok3a, .t4, .f3
.f3: ret 3

.t4:
    %pa_sum = call @test_ptr_add_i32_all(%g)
    %ok4 = cmp_eq.i32 %pa_sum, 707
    br %ok4, .t5, .f4
.f4: ret 4

.t5:
    // 4. Test delegated vector div_s / rem_s and saturating fptosi
    %dv0 = splat.v4i32 100
    %dv1 = insert.v4i32 %dv0, -75, 1
    %dv2 = insert.v4i32 %dv1, -2147483648, 2
    %dv3 = insert.v4i32 %dv2, 42, 3
    %dd0 = splat.v4i32 7
    %dd1 = insert.v4i32 %dd0, 10, 1
    %dd2 = insert.v4i32 %dd1, -1, 2
    %dd3 = insert.v4i32 %dd2, -5, 3
    %dq  = div_s.v4i32 %dv3, %dd3 [wrap]
    %dr  = rem_s.v4i32 %dv3, %dd3 [wrap]
    %dq0 = extract.v4i32 %dq, 0
    %dq1 = extract.v4i32 %dq, 1
    %dq2 = extract.v4i32 %dq, 2
    %dr3 = extract.v4i32 %dr, 3

    %fv0 = splat.v4f32 12.75
    %fv1 = insert.v4f32 %fv0, -1e20, 1
    %fv2 = insert.v4f32 %fv1, 1e20, 2
    %fv3 = insert.v4f32 %fv2, -9.25, 3
    %fi  = fptosi.v4i32 %fv3 [sat]
    %fi0 = extract.v4i32 %fi, 0
    %fi1 = extract.v4i32 %fi, 1
    %fi2 = extract.v4i32 %fi, 2
    %fi3 = extract.v4i32 %fi, 3

    %k0 = cmp_eq.i32 %dq0, 14
    %k1 = cmp_eq.i32 %dq1, -7
    %k2 = cmp_eq.i32 %dq2, -2147483648
    %k3 = cmp_eq.i32 %dr3, 2
    %k4 = cmp_eq.i32 %fi0, 12
    %k5 = cmp_eq.i32 %fi1, -2147483648
    %k6 = cmp_eq.i32 %fi2, 2147483647
    %k7 = cmp_eq.i32 %fi3, -9

    %m0 = and.i8 %k0, %k1
    %m1 = and.i8 %k2, %k3
    %m2 = and.i8 %k4, %k5
    %m3 = and.i8 %k6, %k7
    %m4 = and.i8 %m0, %m1
    %m5 = and.i8 %m2, %m3
    %ok5 = and.i8 %m4, %m5
    br %ok5, .pass, .f5
.f5: ret 5

.pass:
    ret 0
}
