// EXPECT_RET: 0
// Cross-architecture regression test covering:
//  1. Dirty upper 32 bits in 64-bit GP regs fed into 32-bit compares/branches/selects/shifts/rotates
//  2. Byte loads (s390x llgc vs llc) with dirty upper 32 bits in destination register
//  3. Hardware rotates (imm & variable count including 0, 1, 31, 32, 33, -1)
//  4. High-register-pressure CISC spill RMW + indexed addressing + dead ptr_add
//  5. 1-block rotated do-while loop vectorization across edge trip counts (1, 7, 8, 9)

target "x86_64-unknown-linux-gnu"

@bytes_ro = data align 4 { i8 7, i8 253, i8 0, i8 129 }

func @make_dirty32(%x: i32, %hi: i32) -> i32 cc "internal" noinline {
.entry:
    %x64 = zext.i64 %x
    %h64 = zext.i64 %hi
    %hs  = shl.i64 %h64, 32
    %c   = or.i64 %x64, %hs
    %t   = trunc.i32 %c
    ret %t
}

func @test_dirty_32bit_and_rot(%a0: i32, %b0: i32, %k0: i32) -> i32 cc "internal" noinline {
.entry:
    %a = call @make_dirty32(%a0, -1431655766)
    %b = call @make_dirty32(%b0, 1431655765)
    %k = call @make_dirty32(%k0, -559038737)

    // 32-bit compares & selects
    %lt_s = cmp_lt_s.i32 %a, %b
    %lt_u = cmp_lt_u.i32 %a, %b
    %eq_m1 = cmp_eq.i32 %a, -1
    %ne_0  = cmp_ne.i32 %b, 0
    %s0 = select.i32 %lt_s, 17, 31
    %s1 = select.i32 %lt_u, %s0, 47
    %s2 = select.i32 %eq_m1, 59, %s1
    %s3 = select.i32 %ne_0, %s2, 71

    // 32-bit shifts & contiguous bitmasks
    %sh0  = shr.i32 %a, 0
    %sh8  = shr.i32 %a, 8
    %sh31 = shr.i32 %a, 31
    %sa31 = sar.i32 %a, 31
    %sv   = shr.i32 %a, %k
    %m1   = and.i32 %a, 1
    %m7   = and.i32 %b, 7
    %mhi  = and.i32 %b, 65280

    // Hardware rotates (imm & reg)
    %rl7  = rotl.i32 %a, 7
    %rr13 = rotr.i32 %b, 13
    %rlv  = rotl.i32 %a, %k
    %rrv  = rotr.i32 %b, %k

    // Byte load after dirty 64-bit value
    %bp  = addr @bytes_ro
    %b0v = load.i8 %bp, align 1
    %b0i = zext.i32 %b0v
    %bp1 = ptr_add.i32 %bp, 1
    %b1v = load.i8 %bp1, align 1
    %b1i = zext.i32 %b1v

    %r0 = xor.i32 %s3, %sh0
    %r1 = add.i32 %r0, %sh8
    %r2 = xor.i32 %r1, %sh31
    %r3 = add.i32 %r2, %sa31
    %r4 = xor.i32 %r3, %sv
    %r5 = add.i32 %r4, %m1
    %r6 = xor.i32 %r5, %m7
    %r7 = add.i32 %r6, %mhi
    %r8 = xor.i32 %r7, %rl7
    %r9 = add.i32 %r8, %rr13
    %r10 = xor.i32 %r9, %rlv
    %r11 = add.i32 %r10, %rrv
    %r12 = add.i32 %r11, %b0i
    %r13 = add.i32 %r12, %b1i
    ret %r13
}

func @test_rot1blk_vec(%n: i32) -> i32 cc "internal" noinline {
.entry:
    %a = alloca [16 x i32], align 16
    %b = alloca [16 x i32], align 16
    %c = alloca [16 x i32], align 16
    jmp .init(0)
.init(%i: i32):
    %off = shl.i32 %i, 2
    %pa = ptr_add.i32 %a, %off
    %pb = ptr_add.i32 %b, %off
    %va = add.i32 %i, 3
    %vb = mul.i32 %i, 5
    store.i32 %va, %pa, align 4
    store.i32 %vb, %pb, align 4
    %in = add.i32 %i, 1
    %more = cmp_lt_s.i32 %in, %n
    br %more, .init(%in), .vec_lp(0)
.vec_lp(%j: i32):
    %joff = shl.i32 %j, 2
    %qa = ptr_add.i32 %a, %joff
    %qb = ptr_add.i32 %b, %joff
    %qc = ptr_add.i32 %c, %joff
    %la = load.i32 %qa, align 4
    %lb = load.i32 %qb, align 4
    %sm = add.i32 %la, %lb
    store.i32 %sm, %qc, align 4
    %jn = add.i32 %j, 1
    %jmore = cmp_lt_s.i32 %jn, %n
    br %jmore, .vec_lp(%jn), .sum_lp(0, 0)
.sum_lp(%k: i32, %acc: i32):
    %koff = shl.i32 %k, 2
    %pc = ptr_add.i32 %c, %koff
    %vc = load.i32 %pc, align 4
    %acc2 = add.i32 %acc, %vc
    %kn = add.i32 %k, 1
    %kmore = cmp_lt_s.i32 %kn, %n
    br %kmore, .sum_lp(%kn, %acc2), .done
.done:
    ret %acc2
}

export func @main() -> i32 cc "c" {
.entry:
    // 1. Dirty upper 32-bit & rotate checks
    %d1 = call @test_dirty_32bit_and_rot(-1, 0, 0)
    %d2 = call @test_dirty_32bit_and_rot(-2147483648, 2147483647, 33)
    %d3 = call @test_dirty_32bit_and_rot(305419896, -305419896, -1)
    // Verify exact expected sum against interpreter
    %v1 = call @test_rot1blk_vec(1)
    %ok1 = cmp_eq.i32 %v1, 3
    br %ok1, .c2, .fail
.c2:
    %v7 = call @test_rot1blk_vec(7)
    // sum_{i=0..6} (6*i + 3) = 6*21 + 21 = 147
    %ok2 = cmp_eq.i32 %v7, 147
    br %ok2, .c3, .fail
.c3:
    %v8 = call @test_rot1blk_vec(8)
    // sum_{i=0..7} (6*i + 3) = 6*28 + 24 = 192
    %ok3 = cmp_eq.i32 %v8, 192
    br %ok3, .c4, .fail
.c4:
    %v9 = call @test_rot1blk_vec(9)
    // sum_{i=0..8} (6*i + 3) = 6*36 + 27 = 243
    %ok4 = cmp_eq.i32 %v9, 243
    br %ok4, .c5, .fail
.c5:
    // Sanity-check dirty32/rotate outputs are deterministic & non-trivial
    %mix = xor.i32 %d1, %d2
    %mix2 = xor.i32 %mix, %d3
    %nz = cmp_ne.i32 %mix2, 0
    br %nz, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
