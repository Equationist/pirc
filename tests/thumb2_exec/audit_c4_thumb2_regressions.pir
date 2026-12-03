target "thumbv7em-none-eabihf"

// Audit C4 Thumb-2 regression tests:
// 1. MI_T2_SYM_ADDR with |offset| > 32767 must split out-of-range SHT_REL movw/movt addends
//    and thumb2_frame.c must save r11 if rd == r12.
// 2. t2_inst_max_bytes must NOT underestimate MI_T2_XORI with t2_is_mod_imm(~imm) (8B vs 4B),
//    which otherwise causes TBB [pc, idx] 8-bit table entry overflow!

@big_arr = global [12000 x i32] = zeroinit, align 4

func @big_sym_rw(%val: i32) -> i32 noinline nounwind {
.e:
    %p1 = addr @big_arr + 40000
    %p2 = addr @big_arr + 44000
    store.i32 %val, %p1, align 4
    %v2 = add.i32 %val, 55
    store.i32 %v2, %p2, align 4
    %r1 = load.i32 %p1, align 4
    %r2 = load.i32 %p2, align 4
    %sum = add.i32 %r1, %r2
    ret %sum
}

// Switch whose case blocks contain many MI_T2_XORI with ~imm encodable as Thumb-2 mod-imm
// (e.g. -2 = 0xFFFFFFFE, -3 = 0xFFFFFFFD, -5 = 0xFFFFFFFB, -9 = 0xFFFFFFF7).
// Each such XOR takes 8 bytes (mvn.w + eor.w), pushing total distance past TBB's 510B limit!
func @switch_xori_tbb_overflow(%k: i32, %x: i32) -> i32 noinline nounwind {
.e:
    switch.i32 %k, default .def [
        0 -> .c0, 1 -> .c1, 2 -> .c2, 3 -> .c3,
        4 -> .c4, 5 -> .c5, 6 -> .c6, 7 -> .c7
    ]
.c0:
    %a0 = xor.i32 %x, -2
    %a1 = add.i32 %a0, %x
    %a2 = xor.i32 %a1, -3
    %a3 = add.i32 %a2, %x
    %a4 = xor.i32 %a3, -5
    %a5 = add.i32 %a4, %x
    %a6 = xor.i32 %a5, -9
    %a7 = add.i32 %a6, %x
    %a8 = xor.i32 %a7, -17
    %a9 = add.i32 %a8, %x
    %a10 = xor.i32 %a9, -33
    ret %a10
.c1:
    %b0 = xor.i32 %x, -2
    %b1 = add.i32 %b0, %x
    %b2 = xor.i32 %b1, -3
    %b3 = add.i32 %b2, %x
    %b4 = xor.i32 %b3, -5
    %b5 = add.i32 %b4, %x
    %b6 = xor.i32 %b5, -9
    %b7 = add.i32 %b6, %x
    %b8 = xor.i32 %b7, -17
    %b9 = add.i32 %b8, %x
    %b10 = xor.i32 %b9, -65
    ret %b10
.c2:
    %d0 = xor.i32 %x, -2
    %d1 = add.i32 %d0, %x
    %d2 = xor.i32 %d1, -3
    %d3 = add.i32 %d2, %x
    %d4 = xor.i32 %d3, -5
    %d5 = add.i32 %d4, %x
    %d6 = xor.i32 %d5, -9
    %d7 = add.i32 %d6, %x
    %d8 = xor.i32 %d7, -17
    %d9 = add.i32 %d8, %x
    %d10 = xor.i32 %d9, -129
    ret %d10
.c3:
    %e0 = xor.i32 %x, -2
    %e1 = add.i32 %e0, %x
    %e2 = xor.i32 %e1, -3
    %e3 = add.i32 %e2, %x
    %e4 = xor.i32 %e3, -5
    %e5 = add.i32 %e4, %x
    %e6 = xor.i32 %e5, -9
    %e7 = add.i32 %e6, %x
    %e8 = xor.i32 %e7, -17
    %e9 = add.i32 %e8, %x
    %e10 = xor.i32 %e9, -257
    ret %e10
.c4:
    %f0 = xor.i32 %x, -2
    %f1 = add.i32 %f0, %x
    %f2 = xor.i32 %f1, -3
    %f3 = add.i32 %f2, %x
    %f4 = xor.i32 %f3, -5
    %f5 = add.i32 %f4, %x
    %f6 = xor.i32 %f5, -9
    %f7 = add.i32 %f6, %x
    %f8 = xor.i32 %f7, -17
    %f9 = add.i32 %f8, %x
    %f10 = xor.i32 %f9, -513
    ret %f10
.c5:
    %g0 = xor.i32 %x, -2
    %g1 = add.i32 %g0, %x
    %g2 = xor.i32 %g1, -3
    %g3 = add.i32 %g2, %x
    %g4 = xor.i32 %g3, -5
    %g5 = add.i32 %g4, %x
    %g6 = xor.i32 %g5, -9
    %g7 = add.i32 %g6, %x
    %g8 = xor.i32 %g7, -17
    %g9 = add.i32 %g8, %x
    %g10 = xor.i32 %g9, -1025
    ret %g10
.c6:
    %h0 = xor.i32 %x, -2
    %h1 = add.i32 %h0, %x
    %h2 = xor.i32 %h1, -3
    %h3 = add.i32 %h2, %x
    %h4 = xor.i32 %h3, -5
    %h5 = add.i32 %h4, %x
    %h6 = xor.i32 %h5, -9
    %h7 = add.i32 %h6, %x
    %h8 = xor.i32 %h7, -17
    %h9 = add.i32 %h8, %x
    %h10 = xor.i32 %h9, -2049
    ret %h10
.c7:
    %j0 = xor.i32 %x, -2
    %j1 = add.i32 %j0, %x
    %j2 = xor.i32 %j1, -3
    %j3 = add.i32 %j2, %x
    %j4 = xor.i32 %j3, -5
    %j5 = add.i32 %j4, %x
    %j6 = xor.i32 %j5, -9
    %j7 = add.i32 %j6, %x
    %j8 = xor.i32 %j7, -17
    %j9 = add.i32 %j8, %x
    %j10 = xor.i32 %j9, -4097
    ret %j10
.def:
    ret -1
}

export func @main() -> i32 {
.e:
    // 1. Large symbol offset (> 32767)
    %bw = call @big_sym_rw(1000: i32)
    %ok1 = cmp_eq.i32 %bw, 2055
    br %ok1, .t2, .fail(1)

.t2:
    // 2. Switch with many ~mod-imm MI_T2_XORI near TBB threshold
    %r0 = call @switch_xori_tbb_overflow(0: i32, 123: i32)
    %r7 = call @switch_xori_tbb_overflow(7: i32, 123: i32)
    %rd = call @switch_xori_tbb_overflow(9: i32, 123: i32)
    %ok2a = cmp_ne.i32 %r0, %r7
    %ok2b = cmp_eq.i32 %rd, -1
    %ok2 = and.i8 %ok2a, %ok2b
    br %ok2, .ok, .fail(2)

.ok:
    ret 0

.fail(%code: i32):
    ret %code
}
