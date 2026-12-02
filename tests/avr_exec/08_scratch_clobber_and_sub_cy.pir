// Regression tests for AVR asm emitter scratch preservation & carry-chain aliasing:
//   1. MI_AVR_ATOMIC_LD preserving Z across regalloc spill-slot forwarding
//   2. MI_AVR_CMP_SET with immediate on low pair preserving Z
//   3. Large-frame (>63B) MI_STORE_SLOT with src == Z preserving Z across pcopy forwarding
//   4. 32-bit SUB carry-chain fusion guarding d_lo != a_lo when cmp reads post-sub d_lo

target "avr-unknown-elf"

func @atomic_ld_z_preserve(%a0: i16, %a1: i16, %a2: i16, %a3: i16, %a4: i16, %a5: i16, %a6: i16, %a7: i16, %a8: i16, %a9: i16, %a10: i16, %a11: i16) -> i16 cc "c" noinline nounwind {
.entry:
    %slot = alloca i16, align 2
    store.i16 4242, %slot, align 2
    %t0 = xor.i16 %a0, %a1
    %t1 = xor.i16 %t0, %a2
    %t2 = xor.i16 %t1, %a3
    %t3 = xor.i16 %t2, %a4
    %t4 = xor.i16 %t3, %a7
    %t5 = xor.i16 %t4, %a8
    %t6 = xor.i16 %t5, %a9
    %t7 = xor.i16 %t6, %a10
    %t8 = xor.i16 %t7, %a11
    %k0 = add.i16 %t8, %a0
    %k1 = add.i16 %k0, %a1
    %k2 = add.i16 %k1, %a2
    %k3 = add.i16 %k2, %a3
    %k4 = add.i16 %k3, %a4
    %k5 = add.i16 %k4, %a7
    %k6 = add.i16 %k5, %a8
    %k7 = add.i16 %k6, %a9
    %k8 = add.i16 %k7, %a10
    %k9 = add.i16 %k8, %a11
    %q  = xor.i16 %a5, %a6
    %av = atomic_load.i16 %slot [seq_cst]
    %u1 = xor.i16 %av, %a6
    %u2 = xor.i16 %u1, %a5
    %u3 = xor.i16 %u2, %q
    %u4 = xor.i16 %u3, %k9
    ret %u4
}

func @cmp_set_imm_z_preserve(%a0: i16, %a1: i16, %a2: i16, %a3: i16, %a4: i16, %a5: i16, %a6: i16, %a7: i16, %a8: i16, %a9: i16, %a10: i16, %a11: i16) -> i16 cc "c" noinline nounwind {
.entry:
    %t0 = xor.i16 %a0, %a1
    %t1 = xor.i16 %t0, %a2
    %t2 = xor.i16 %t1, %a3
    %t3 = xor.i16 %t2, %a4
    %t4 = xor.i16 %t3, %a7
    %t5 = xor.i16 %t4, %a8
    %t6 = xor.i16 %t5, %a9
    %t7 = xor.i16 %t6, %a10
    %t8 = xor.i16 %t7, %a11
    %k0 = add.i16 %t8, %a0
    %k1 = add.i16 %k0, %a1
    %k2 = add.i16 %k1, %a2
    %k3 = add.i16 %k2, %a3
    %k4 = add.i16 %k3, %a4
    %k5 = add.i16 %k4, %a7
    %k6 = add.i16 %k5, %a8
    %k7 = add.i16 %k6, %a9
    %k8 = add.i16 %k7, %a10
    %k9 = add.i16 %k8, %a11
    %q  = xor.i16 %a5, %a6
    %c1 = cmp_lt_u.i16 %a4, 42
    %z1 = zext.i16 %c1
    %u1 = xor.i16 %z1, %a6
    %u2 = xor.i16 %u1, %a5
    %u3 = xor.i16 %u2, %q
    %u4 = xor.i16 %u3, %k9
    ret %u4
}

func @sink43(%a0: i16, %a1: i16, %a2: i16, %a3: i16, %a4: i16, %a5: i16, %a6: i16, %a7: i16, %a8: i16, %a9: i16, %a10: i16, %a11: i16, %a12: i16, %a13: i16, %a14: i16, %a15: i16, %a16: i16, %a17: i16, %a18: i16, %a19: i16, %a20: i16, %a21: i16, %a22: i16, %a23: i16, %a24: i16, %a25: i16, %a26: i16, %a27: i16, %a28: i16, %a29: i16, %a30: i16, %a31: i16, %a32: i16, %a33: i16, %a34: i16, %a35: i16, %a36: i16, %a37: i16, %a38: i16, %a39: i16, %a40: i16, %a41: i16, %a42: i16) -> i16 cc "c" noinline nounwind {
.entry:
    %s = add.i16 %a0, %a42
    ret %s
}

func @large_frame_store_z(%cond: i8, %a0: i16, %a1: i16, %a2: i16, %a3: i16, %a4: i16, %a5: i16, %a6: i16, %a7: i16, %a8: i16, %a9: i16, %a10: i16, %a11: i16) -> i16 cc "c" noinline nounwind {
.entry:
    %c = call @sink43(%a0, %a1, %a2, %a3, %a4, %a5, %a6, %a7, %a8, %a9, %a10, %a11, %a0, %a1, %a2, %a3, %a4, %a5, %a6, %a7, %a8, %a9, %a10, %a11, %a0, %a1, %a2, %a3, %a4, %a5, %a6, %a7, %a8, %a9, %a10, %a11, %a0, %a1, %a2, %a3, %a4, %a5, %a6)
    br %cond, .join(%a10, %a10, %a11, %a11, %a9, %a9, %a8, %a8, %a7, %a7, %a6, %a6), .other
.other:
    jmp .join(%a0, %a1, %a2, %a3, %a4, %a5, %a6, %a7, %a8, %a9, %a10, %a11)
.join(%p0: i16, %p1: i16, %p2: i16, %p3: i16, %p4: i16, %p5: i16, %p6: i16, %p7: i16, %p8: i16, %p9: i16, %p10: i16, %p11: i16):
    %c2 = call @sink43(%a0, %a1, %a2, %a3, %a4, %a5, %a6, %a7, %a8, %a9, %a10, %a11, %p0, %p1, %p2, %p3, %p4, %p5, %p6, %p7, %p8, %p9, %p10, %p11, %a0, %a1, %a2, %a3, %a4, %a5, %a6, %a7, %a8, %a9, %a10, %a11, %p0, %p1, %p2, %p3, %p4, %p5, %p6)
    %r0  = add.i16 %c, %c2
    %r1  = xor.i16 %r0, %p0
    %r2  = xor.i16 %r1, %p1
    %r3  = add.i16 %r2, %p2
    %r4  = xor.i16 %r3, %p3
    %r5  = add.i16 %r4, %p4
    %r6  = xor.i16 %r5, %p5
    %r7  = add.i16 %r6, %p6
    %r8  = xor.i16 %r7, %p7
    %r9  = add.i16 %r8, %p8
    %r10 = xor.i16 %r9, %p9
    %r11 = add.i16 %r10, %p10
    %r12 = xor.i16 %r11, %p11
    %r13 = add.i16 %r12, %a0
    %r14 = xor.i16 %r13, %a1
    %r15 = add.i16 %r14, %a2
    %r16 = xor.i16 %r15, %a3
    %r17 = add.i16 %r16, %a4
    %r18 = xor.i16 %r17, %a5
    %r19 = add.i16 %r18, %a6
    %r20 = xor.i16 %r19, %a7
    %r21 = add.i16 %r20, %a8
    %r22 = xor.i16 %r21, %a9
    %r23 = add.i16 %r22, %a10
    %r24 = xor.i16 %r23, %a11
    ret %r24
}

func @sub_cy_alias(%a_lo: i16, %b_lo: i16, %a_hi: i16, %b_hi: i16) -> i16 noinline nounwind {
.entry:
    %d_lo = sub.i16 %a_lo, %b_lo
    %h0   = sub.i16 %a_hi, %b_hi
    %c    = cmp_lt_u.i16 %d_lo, %b_lo
    %cz   = zext.i16 %c
    %d_hi = sub.i16 %h0, %cz
    %t1   = xor.i16 %d_lo, %d_hi
    %res  = xor.i16 %t1, %b_lo
    ret %res
}

export func @main() -> i16 cc "c" nounwind {
.entry:
    %r1 = call @atomic_ld_z_preserve(111, 222, 333, 444, 555, 666, 777, 888, 999, 1010, 1111, 1212)
    %m1 = and.i16 %r1, 255
    %ok1 = cmp_eq.i16 %m1, 64
    br %ok1, .t2, .fail(1)

.t2:
    %r2 = call @cmp_set_imm_z_preserve(111, 222, 333, 444, 555, 666, 777, 888, 999, 1010, 1111, 1212)
    %m2 = and.i16 %r2, 255
    %ok2 = cmp_eq.i16 %m2, 210
    br %ok2, .t3, .fail(2)

.t3:
    %r3 = call @large_frame_store_z(1, 11, 22, 33, 44, 55, 66, 77, 88, 99, 111, 222, 333)
    %m3 = and.i16 %r3, 255
    %ok3 = cmp_eq.i16 %m3, 89
    br %ok3, .t4, .fail(3)

.t4:
    %r4 = call @sub_cy_alias(10, 6, 100, 0)
    %ok4 = cmp_eq.i16 %r4, 97
    br %ok4, .pass, .fail(4)

.pass:
    ret 0

.fail(%code: i16):
    ret %code
}
