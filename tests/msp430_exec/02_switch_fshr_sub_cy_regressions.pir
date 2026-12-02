// Regression tests for MSP430 backend correctness fixes:
//   1. Dense switch.i8 with negative case values (sign-extension for signed jump table)
//   2. MI_AVR_FSHR16I preserving scratch temp across regalloc spill-slot forwarding
//   3. 32-bit SUB carry-chain fusion guarding d_lo != a_lo when cmp reads post-sub d_lo

target "msp430-unknown-elf"

func @sw_i8_neg(%x: i8) -> i16 cc "c" nounwind noinline {
.entry:
    switch.i8 %x, default .def [
        -2 -> .c_m2,
        -1 -> .c_m1,
        0 -> .c_0,
        1 -> .c_1
    ]
.c_m2:
    ret 10
.c_m1:
    ret 20
.c_0:
    ret 30
.c_1:
    ret 40
.def:
    ret 99
}

func @fshr_scratch_preserve(%a0: i16, %a1: i16, %a2: i16, %a3: i16, %a4: i16, %a5: i16, %a6: i16, %a7: i16, %a8: i16) -> i16 cc "c" noinline nounwind {
.entry:
    %k5  = const.i16 5
    %k11 = const.i16 11
    %s1  = shr.i16 %a0, %k5
    %s2  = shl.i16 %a7, %k11
    %f0  = or.i16 %s1, %s2
    %t0  = xor.i16 %f0, %a1
    %t1  = xor.i16 %t0, %a2
    %t2  = xor.i16 %t1, %a3
    %t3  = xor.i16 %t2, %a4
    %t4  = xor.i16 %t3, %a5
    %t5  = xor.i16 %t4, %a6
    %t6  = xor.i16 %t5, %a7
    %t7  = xor.i16 %t6, %a8
    ret %t7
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
    %w0 = call @sw_i8_neg(-2)
    %w1 = call @sw_i8_neg(-1)
    %w2 = call @sw_i8_neg(0)
    %w3 = call @sw_i8_neg(1)
    %w4 = call @sw_i8_neg(2)
    %s0 = add.i16 %w0, %w1
    %s1 = add.i16 %s0, %w2
    %s2 = add.i16 %s1, %w3
    %s3 = add.i16 %s2, %w4
    %ok1 = cmp_eq.i16 %s3, 199
    br %ok1, .t2, .fail(1)

.t2:
    %r2 = call @fshr_scratch_preserve(111, 222, 333, 444, 555, 666, 777, 888, 999)
    %m2 = and.i16 %r2, 255
    %ok2 = cmp_eq.i16 %m2, 11
    br %ok2, .t3, .fail(2)

.t3:
    %r3 = call @sub_cy_alias(10, 6, 100, 0)
    %ok3 = cmp_eq.i16 %r3, 97
    br %ok3, .pass, .fail(3)

.pass:
    ret 0

.fail(%code: i16):
    ret %code
}
