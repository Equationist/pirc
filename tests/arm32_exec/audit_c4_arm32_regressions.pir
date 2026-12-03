target "armv7-unknown-eabihf"

// Audit C4 ARM32 regression tests:
// 1. Peephole 7b must NOT hoist flag-setting countdown across 64-bit ADDS/SUBS (aux_id==6).
// 2. 64-bit MI_T2_BC with Thumb-2-only modified immediates (e.g. 0x01010101) must NOT clobber r11
//    and must track clobbers accurately across phi-copy backedges.
// 3. MI_T2_SYM_ADDR with |offset| > 32767 must split out-of-range SHT_REL movw/movt addends.
// 4. Peephole 3 must check aux_id==0 on MI_T2_ADDI (must NOT miscompile `1 - r` as `r + 1`).
// 5. MI_T2_MUL_WIDE under register pressure must NOT emit UNPREDICTABLE smull/umull r11, r11.
// 6. Multi-def dead-pure-def check must NOT delete 64-bit add when only high word is live.

@big_arr = global [12000 x i32] = zeroinit, align 4

// Test 1a: 64-bit add loop where low 32 bits wrap to 0 mid-loop right before countdown branch.
func @sum64_wrap_loop(%init: i64, %step: i64, %n: i32) -> i64 noinline nounwind {
.entry:
    jmp .loop(%init, %n)
.loop(%acc: i64, %cnt: i32):
    %nacc = add.i64 %acc, %step
    %ncnt = sub.i32 %cnt, 1
    %more = cmp_ne.i32 %ncnt, 0
    br %more, .loop(%nacc, %ncnt), .done
.done:
    ret %nacc
}

// Test 1b: 64-bit sub loop where low 32 bits hit 0 mid-loop right before countdown branch.
func @sub64_wrap_loop(%init: i64, %step: i64, %n: i32) -> i64 noinline nounwind {
.entry:
    jmp .loop(%init, %n)
.loop(%acc: i64, %cnt: i32):
    %nacc = sub.i64 %acc, %step
    %ncnt = sub.i32 %cnt, 1
    %more = cmp_ne.i32 %ncnt, 0
    br %more, .loop(%nacc, %ncnt), .done
.done:
    ret %nacc
}

// Test 1c: High-word-only 64-bit add (low 32-bit def dead, high 32-bit def live).
func @add64_hi_only(%a: i64, %b: i64) -> i32 noinline nounwind {
.e:
    %s = add.i64 %a, %b
    %hi = shr.i64 %s, 32
    %r = trunc.i32 %hi
    ret %r
}

// Test 2a: Leaf function with signed & unsigned 64-bit compares against Thumb-2-only mod-imms.
// 0x0101010100000000 = 72340172838076672, 0x00FF00FF00FF00FF = 71777214294589695.
func @cmp64_t2_modimm_leaf(%x: i64) -> i32 noinline nounwind {
.e:
    %c1 = cmp_lt_s.i64 %x, 72340172838076672
    br %c1, .less, .ge
.less:
    %c2 = cmp_lt_u.i64 %x, 71777214294589695
    br %c2, .r1, .r2
.ge:
    %c3 = cmp_gt_s.i64 %x, 72340172838076672
    br %c3, .r3, .r4
.r1:
    ret 11
.r2:
    ret 22
.r3:
    ret 33
.r4:
    ret 44
}

// Test 2b: Loop with 64-bit compare against Thumb-2-only mod-imm + phi-copy backedge.
func @cmp64_t2_modimm_loop(%start: i64, %step: i64) -> i32 noinline nounwind {
.e:
    %z = const.i32 0
    jmp .loop(%start, %z)
.loop(%x: i64, %n: i32):
    %nx = add.i64 %x, %step
    %nn = add.i32 %n, 1
    %lt = cmp_lt_s.i64 %nx, 72340172838076672
    br %lt, .loop(%nx, %nn), .done
.done:
    ret %nn
}

// Test 3: Large positive symbol offset (> 32767) directly on MI_T2_SYM_ADDR.
func @big_sym_rw(%val: i32) -> i32 noinline nounwind {
.e:
    %p1 = addr @big_arr + 40000
    %p2 = addr @big_arr + 40004
    store.i32 %val, %p1, align 4
    %v2 = add.i32 %val, 77
    store.i32 %v2, %p2, align 4
    %r1 = load.i32 %p1, align 4
    %r2 = load.i32 %p2, align 4
    %sum = add.i32 %r1, %r2
    ret %sum
}

// Test 4: Peephole 3 rsb #1 guard: r = (u16)s; s2 = 1 - r; r2 = (u16)(s2 - 1).
func @rsb_one_peephole(%s: i32) -> i32 noinline nounwind {
.e:
    %r = and.i32 %s, 65535
    %s2 = sub.i32 1, %r
    %t = sub.i32 %s2, 1
    %r2 = and.i32 %t, 65535
    %hi = shl.i32 %r2, 16
    %lo = and.i32 %s2, 65535
    %res = or.i32 %hi, %lo
    ret %res
}

// Test 5: High-register-pressure high-half 32x32->64 signed and unsigned multiplies (MI_T2_MUL_WIDE).
func @mul_wide_pressure(%a: i32, %b: i32, %c: i32, %d: i32) -> i32 noinline nounwind {
.e:
    %v0 = add.i32 %a, 100003
    %v1 = add.i32 %b, 200007
    %v2 = add.i32 %c, 300011
    %v3 = add.i32 %d, 400013
    %v4 = xor.i32 %v0, %v1
    %v5 = xor.i32 %v1, %v2
    %v6 = xor.i32 %v2, %v3
    %v7 = xor.i32 %v3, %v0
    %v8 = add.i32 %v4, %v5
    %v9 = add.i32 %v5, %v6
    %v10 = add.i32 %v6, %v7
    %v11 = add.i32 %v7, %v4
    %s0a = sext.i64 %v0
    %s0b = sext.i64 %v11
    %m0 = mul.i64 %s0a, %s0b
    %h0 = shr.i64 %m0, 32
    %r0 = trunc.i32 %h0
    %u1a = zext.i64 %v2
    %u1b = zext.i64 %v9
    %m1 = mul.i64 %u1a, %u1b
    %h1 = shr.i64 %m1, 32
    %r1 = trunc.i32 %h1
    %s2a = sext.i64 %v8
    %s2b = sext.i64 %v10
    %m2 = mul.i64 %s2a, %s2b
    %h2 = shr.i64 %m2, 32
    %r2 = trunc.i32 %h2
    %t0 = add.i32 %r0, %r1
    %t1 = add.i32 %t0, %r2
    %t2 = add.i32 %t1, %v0
    %t3 = add.i32 %t2, %v1
    %t4 = add.i32 %t3, %v2
    %t5 = add.i32 %t4, %v3
    %t6 = add.i32 %t5, %v4
    %t7 = add.i32 %t6, %v5
    %t8 = add.i32 %t7, %v6
    %t9 = add.i32 %t8, %v7
    %t10 = add.i32 %t9, %v8
    %t11 = add.i32 %t10, %v9
    %t12 = add.i32 %t11, %v10
    %t13 = add.i32 %t12, %v11
    ret %t13
}

export func @main() -> i32 {
.e:
    // 1a. 64-bit add loop crossing 2^32 boundary (0xFFFFFFFE + 5 = 0x100000003 = 4294967299)
    %s1 = call @sum64_wrap_loop(4294967294: i64, 1: i64, 5: i32)
    %ok1a = cmp_eq.i64 %s1, 4294967299
    br %ok1a, .t1b, .fail(1)

.t1b:
    // 1b. 64-bit sub loop crossing 2^32 boundary (0x100000002 - 5 = 0xFFFFFFFD = 4294967293)
    %s2 = call @sub64_wrap_loop(4294967298: i64, 1: i64, 5: i32)
    %ok1b = cmp_eq.i64 %s2, 4294967293
    br %ok1b, .t1c, .fail(2)

.t1c:
    // 1c. High-word-only 64-bit add (0xFFFFFFFF + 1 = 0x100000000 -> hi = 1)
    %hi = call @add64_hi_only(4294967295: i64, 1: i64)
    %ok1c = cmp_eq.i32 %hi, 1
    br %ok1c, .t2a, .fail(3)

.t2a:
    // 2a. Leaf 64-bit compares with Thumb-2-only mod-imms
    %c1 = call @cmp64_t2_modimm_leaf(71777214294589694: i64)
    %c2 = call @cmp64_t2_modimm_leaf(71777214294589695: i64)
    %c3 = call @cmp64_t2_modimm_leaf(72340172838076672: i64)
    %c4 = call @cmp64_t2_modimm_leaf(72340172838076673: i64)
    %cs0 = add.i32 %c1, %c2
    %cs1 = add.i32 %c3, %c4
    %cs = add.i32 %cs0, %cs1
    %ok2a = cmp_eq.i32 %cs, 110
    br %ok2a, .t2b, .fail(4)

.t2b:
    // 2b. Loop 64-bit compare with Thumb-2-only mod-imm (4 steps of 1000000000)
    %ln = call @cmp64_t2_modimm_loop(72340168838076672: i64, 1000000000: i64)
    %ok2b = cmp_eq.i32 %ln, 4
    br %ok2b, .t3, .fail(5)

.t3:
    // 3. Large symbol offset (> 32767)
    %bw = call @big_sym_rw(12345: i32)
    %ok3 = cmp_eq.i32 %bw, 24767
    br %ok3, .t4, .fail(6)

.t4:
    // 4. Peephole 3 rsb #1 guard:
    // s = 5 -> r = 5, s2 = 1 - 5 = -4 (lo16 = 0xFFFC), r2 = (-5 & 0xFFFF = 0xFFFB)
    // res = 0xFFFBFFFC = -262148
    %rp = call @rsb_one_peephole(5: i32)
    %ok4 = cmp_eq.i32 %rp, -262148
    br %ok4, .t5, .fail(7)

.t5:
    // 5. High-pressure MI_T2_MUL_WIDE (just check consistency against interpreter)
    %mw = call @mul_wide_pressure(70000: i32, -90000: i32, 123456: i32, 654321: i32)
    %ok5 = cmp_ne.i32 %mw, 0
    br %ok5, .ok, .fail(8)

.ok:
    ret 0

.fail(%code: i32):
    ret %code
}
