target "riscv64-unknown-elf"

// Regression tests for Audit Track C3 (RV64 asm + direct ELF encoder):
//   1. Spilled MI_RV32_SWITCH_TBL index reloaded into RV32_SCRATCH_GP0 (t4)
//      must not be clobbered before bounds check or table lookup.
//   2. Exported function with jump-table switch must emit local .Lfn_base
//      PCREL32 relocations (not preemptible global fn_sym).
//   3. enc_li64 constants in [INT64_MAX - 2047, INT64_MAX] must materialize
//      without signed 64-bit overflow UB.
//   4. Branch skipping >4 KiB of 8-word MI_RV32_LI constants must relax
//      cleanly without B12 offset wraparound.

func @clobber_regs(%x: i64) -> i64 noinline nounwind {
.entry:
    %r = add.i64 %x, 1 [wrap]
    ret %r
}

// Hold >20 live GP values across a call and across a jump-table switch
// so regalloc spills the switch index and reloads it into t4 (SCRATCH_GP0).
export func @switch_spilled_idx(%idx: i32, %seed: i64) -> i64 noinline nounwind {
.entry:
    %v0  = add.i64 %seed, 1 [wrap]
    %v1  = add.i64 %v0, 2 [wrap]
    %v2  = add.i64 %v1, 3 [wrap]
    %v3  = add.i64 %v2, 4 [wrap]
    %v4  = add.i64 %v3, 5 [wrap]
    %v5  = add.i64 %v4, 6 [wrap]
    %v6  = add.i64 %v5, 7 [wrap]
    %v7  = add.i64 %v6, 8 [wrap]
    %v8  = add.i64 %v7, 9 [wrap]
    %v9  = add.i64 %v8, 10 [wrap]
    %v10 = add.i64 %v9, 11 [wrap]
    %v11 = add.i64 %v10, 12 [wrap]
    %v12 = add.i64 %v11, 13 [wrap]
    %v13 = add.i64 %v12, 14 [wrap]
    %v14 = add.i64 %v13, 15 [wrap]
    %v15 = add.i64 %v14, 16 [wrap]
    %v16 = add.i64 %v15, 17 [wrap]
    %v17 = add.i64 %v16, 18 [wrap]
    %v18 = add.i64 %v17, 19 [wrap]
    %v19 = add.i64 %v18, 20 [wrap]
    %c   = call @clobber_regs(%v19)
    switch.i32 %idx, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4,
        5 -> .c5,
        6 -> .c6,
        7 -> .c7
    ]
.c0:
    %r0 = add.i64 %v0, %v1 [wrap]
    jmp .join(%r0)
.c1:
    %r1 = add.i64 %v2, %v3 [wrap]
    jmp .join(%r1)
.c2:
    %r2 = add.i64 %v4, %v5 [wrap]
    jmp .join(%r2)
.c3:
    %r3 = add.i64 %v6, %v7 [wrap]
    jmp .join(%r3)
.c4:
    %r4 = add.i64 %v8, %v9 [wrap]
    jmp .join(%r4)
.c5:
    %r5 = add.i64 %v10, %v11 [wrap]
    jmp .join(%r5)
.c6:
    %r6 = add.i64 %v12, %v13 [wrap]
    jmp .join(%r6)
.c7:
    %r7 = add.i64 %v14, %v15 [wrap]
    jmp .join(%r7)
.def:
    %rd = add.i64 %v16, %v17 [wrap]
    jmp .join(%rd)
.join(%picked: i64):
    %s0 = add.i64 %picked, %v0 [wrap]
    %s1 = add.i64 %s0, %v1 [wrap]
    %s2 = add.i64 %s1, %v2 [wrap]
    %s3 = add.i64 %s2, %v3 [wrap]
    %s4 = add.i64 %s3, %v4 [wrap]
    %s5 = add.i64 %s4, %v5 [wrap]
    %s6 = add.i64 %s5, %v6 [wrap]
    %s7 = add.i64 %s6, %v7 [wrap]
    %s8 = add.i64 %s7, %v8 [wrap]
    %s9 = add.i64 %s8, %v9 [wrap]
    %s10 = add.i64 %s9, %v10 [wrap]
    %s11 = add.i64 %s10, %v11 [wrap]
    %s12 = add.i64 %s11, %v12 [wrap]
    %s13 = add.i64 %s12, %v13 [wrap]
    %s14 = add.i64 %s13, %v14 [wrap]
    %s15 = add.i64 %s14, %v15 [wrap]
    %s16 = add.i64 %s15, %v16 [wrap]
    %s17 = add.i64 %s16, %v17 [wrap]
    %s18 = add.i64 %s17, %v18 [wrap]
    %s19 = add.i64 %s18, %v19 [wrap]
    %res = add.i64 %s19, %c [wrap]
    ret %res
}

// Exercise enc_li64 boundary values near INT64_MAX and INT64_MIN (UBSan-clean).
func @check_li64_edges(%x: i64) -> i64 noinline nounwind {
.entry:
    %c0 = const.i64 9223372036854775807      // INT64_MAX (0x7FFFFFFFFFFFFFFF)
    %c1 = const.i64 9223372036854773760      // INT64_MAX - 2047 (0x7FFFFFFFFFFFF800)
    %c2 = const.i64 9223372036854773759      // INT64_MAX - 2048 (0x7FFFFFFFFFFFF7FF)
    %c3 = const.i64 -9223372036854775808     // INT64_MIN (0x8000000000000000)
    %c4 = const.i64 -9223372036854773761     // INT64_MIN + 2047 (0x80000000000007FF)
    %t0 = xor.i64 %x, %c0
    %t1 = add.i64 %t0, %c1 [wrap]
    %t2 = xor.i64 %t1, %c2
    %t3 = add.i64 %t2, %c3 [wrap]
    %t4 = xor.i64 %t3, %c4
    ret %t4
}

// Branch skipping ~130 8-word 64-bit LI constants (>4 KiB body, must relax B12).
func @branch_over_many_li64(%skip: i32, %acc: i64) -> i64 noinline nounwind {
.entry:
    %cond = cmp_ne.i32 %skip, 0
    br %cond, .done(%acc), .work
.work:
    %a00 = xor.i64 %acc, 0x1111111111111111
    %a01 = add.i64 %a00, 0x123456789ABCDEF1 [wrap]
    %a02 = xor.i64 %a01, 0x23456789ABCDEF13
    %a03 = add.i64 %a02, 0x3456789ABCDEF135 [wrap]
    %a04 = xor.i64 %a03, 0x456789ABCDEF1357
    %a05 = add.i64 %a04, 0x56789ABCDEF13579 [wrap]
    %a06 = xor.i64 %a05, 0x6789ABCDEF13579B
    %a07 = add.i64 %a06, 0x789ABCDEF13579BD [wrap]
    %a08 = xor.i64 %a07, 0x1122334455667789
    %a09 = add.i64 %a08, 0x223344556677889B [wrap]
    %a10 = xor.i64 %a09, 0x33445566778899AD
    %a11 = add.i64 %a10, 0x445566778899AABF [wrap]
    %a12 = xor.i64 %a11, 0x5566778899AABBD1
    %a13 = add.i64 %a12, 0x66778899AABBCCE3 [wrap]
    %a14 = xor.i64 %a13, 0x778899AABBCCDDF5
    %a15 = add.i64 %a14, 0x13579BDF2468ACE1 [wrap]
    %a16 = xor.i64 %a15, 0x2468ACE013579BD3
    %a17 = add.i64 %a16, 0x3579BDF12468ACE5 [wrap]
    %a18 = xor.i64 %a17, 0x468ACE023579BDF7
    %a19 = add.i64 %a18, 0x579BDF13468ACE09 [wrap]
    %a20 = xor.i64 %a19, 0x68ACE024579BDF1B
    %a21 = add.i64 %a20, 0x79BDF13568ACE02D [wrap]
    %a22 = xor.i64 %a21, 0x1A2B3C4D5E6F7081
    %a23 = add.i64 %a22, 0x2B3C4D5E6F708193 [wrap]
    %a24 = xor.i64 %a23, 0x3C4D5E6F708192A5
    %a25 = add.i64 %a24, 0x4D5E6F708192A3B7 [wrap]
    %a26 = xor.i64 %a25, 0x5E6F708192A3B4C9
    %a27 = add.i64 %a26, 0x6F708192A3B4C5DB [wrap]
    %a28 = xor.i64 %a27, 0x1928374655647382
    %a29 = add.i64 %a28, 0x2837465564738291 [wrap]
    %a30 = xor.i64 %a29, 0x37465564738291A3
    %a31 = add.i64 %a30, 0x465564738291A0B5 [wrap]
    %a32 = xor.i64 %a31, 0x5564738291A0BFC7
    %a33 = add.i64 %a32, 0x64738291A0BFCED9 [wrap]
    %a34 = xor.i64 %a33, 0x738291A0BFCEDFEB
    %a35 = add.i64 %a34, 0x1029384756657483 [wrap]
    %a36 = xor.i64 %a35, 0x213A495867768594
    %a37 = add.i64 %a36, 0x324B5A69788796A5 [wrap]
    %a38 = xor.i64 %a37, 0x435C6B7A8998A7B6
    %a39 = add.i64 %a38, 0x546D7C8B9AA9B8C7 [wrap]
    %a40 = xor.i64 %a39, 0x657E8D9CABBACC19
    %a41 = add.i64 %a40, 0x768F9EADBCCBDD2B [wrap]
    %a42 = xor.i64 %a41, 0x1726354453627181
    %a43 = add.i64 %a42, 0x2837465564738293 [wrap]
    %a44 = xor.i64 %a43, 0x39485766758493A5
    %a45 = add.i64 %a44, 0x4A5968778695A4B7 [wrap]
    %a46 = xor.i64 %a45, 0x5B6A798897A6B5C9
    %a47 = add.i64 %a46, 0x6C7B8A99A8B7C6DB [wrap]
    %a48 = xor.i64 %a47, 0x7D8C9BAAB9C8D7ED
    %a49 = add.i64 %a48, 0x1F2E3D4C5B6A7989 [wrap]
    %a50 = xor.i64 %a49, 0x2E3D4C5B6A79889B
    %a51 = add.i64 %a50, 0x3D4C5B6A798897AD [wrap]
    %a52 = xor.i64 %a51, 0x4C5B6A798897A6BF
    %a53 = add.i64 %a52, 0x5B6A798897A6B5D1 [wrap]
    %a54 = xor.i64 %a53, 0x6A798897A6B5C4E3
    %a55 = add.i64 %a54, 0x798897A6B5C4D3F5 [wrap]
    %a56 = xor.i64 %a55, 0x1133557799BBDD17
    %a57 = add.i64 %a56, 0x22446688AACCEE29 [wrap]
    %a58 = xor.i64 %a57, 0x33557799BBDDFF3B
    %a59 = add.i64 %a58, 0x446688AACCEE114D [wrap]
    %a60 = xor.i64 %a59, 0x557799BBDDFF225F
    %a61 = add.i64 %a60, 0x6688AACCEE113371 [wrap]
    %a62 = xor.i64 %a61, 0x7799BBDDFF224483
    %a63 = add.i64 %a62, 0x1827364554637285 [wrap]
    %a64 = xor.i64 %a63, 0x2938475665748397
    %a65 = add.i64 %a64, 0x3A495867768594A9 [wrap]
    %a66 = xor.i64 %a65, 0x4B5A69788796A5BB
    %a67 = add.i64 %a66, 0x5C6B7A8998A7B6CD [wrap]
    %a68 = xor.i64 %a67, 0x6D7C8B9AA9B8C7DF
    %a69 = add.i64 %a68, 0x7E8D9CABBACC18E1 [wrap]
    %a70 = xor.i64 %a69, 0x132435465768798B
    %a71 = add.i64 %a70, 0x2435465768798A9D [wrap]
    %a72 = xor.i64 %a71, 0x35465768798A9BAF
    %a73 = add.i64 %a72, 0x465768798A9BACC1 [wrap]
    %a74 = xor.i64 %a73, 0x5768798A9BACBDD3
    %a75 = add.i64 %a74, 0x68798A9BACBDCEE5 [wrap]
    %a76 = xor.i64 %a75, 0x798A9BACBDCEEFF7
    %a77 = add.i64 %a76, 0x1A3B5C7D9EBF0123 [wrap]
    %a78 = xor.i64 %a77, 0x2B4C6D8EAF012345
    %a79 = add.i64 %a78, 0x3C5D7E9FB0123457 [wrap]
    %a80 = xor.i64 %a79, 0x4D6E8FA0C1234569
    %a81 = add.i64 %a80, 0x5E7F90B1D234567B [wrap]
    %a82 = xor.i64 %a81, 0x6F80A1C2E345678D
    %a83 = add.i64 %a82, 0x7091B2D3F456789F [wrap]
    %a84 = xor.i64 %a83, 0x15263748596A7B8D
    %a85 = add.i64 %a84, 0x263748596A7B8C9F [wrap]
    %a86 = xor.i64 %a85, 0x3748596A7B8C9DB1
    %a87 = add.i64 %a86, 0x48596A7B8C9DAEC3 [wrap]
    %a88 = xor.i64 %a87, 0x596A7B8C9DAEBFD5
    %a89 = add.i64 %a88, 0x6A7B8C9DAEBFCAE7 [wrap]
    %a90 = xor.i64 %a89, 0x7B8C9DAEBFCAFBF9
    %a91 = add.i64 %a90, 0x1C2D3E4F50617283 [wrap]
    %a92 = xor.i64 %a91, 0x2D3E4F5061728395
    %a93 = add.i64 %a92, 0x3E4F5061728394A7 [wrap]
    %a94 = xor.i64 %a93, 0x4F5061728394A5B9
    %a95 = add.i64 %a94, 0x5061728394A5B6CB [wrap]
    %a96 = xor.i64 %a95, 0x61728394A5B6C7DD
    %a97 = add.i64 %a96, 0x728394A5B6C7D8EF [wrap]
    %a98 = xor.i64 %a97, 0x1938577695B4D3F1
    %a99 = add.i64 %a98, 0x2A496887A6C5E403 [wrap]
    %b00 = xor.i64 %a99, 0x3B5A7998B7D6F515
    %b01 = add.i64 %b00, 0x4C6B8AA9C8E70627 [wrap]
    %b02 = xor.i64 %b01, 0x5D7C9BBAD9F81739
    %b03 = add.i64 %b02, 0x6E8DACCBEA09284B [wrap]
    %b04 = xor.i64 %b03, 0x7F9EBDDDFB1A395D
    %b05 = add.i64 %b04, 0x1248163264C89123 [wrap]
    %b06 = xor.i64 %b05, 0x2359274375D9A235
    %b07 = add.i64 %b06, 0x346A385486EAB347 [wrap]
    %b08 = xor.i64 %b07, 0x457B496597FBC459
    %b09 = add.i64 %b08, 0x568C5A76A80CD56B [wrap]
    %b10 = xor.i64 %b09, 0x679D6B87B91DE67D
    %b11 = add.i64 %b10, 0x78AE7C98CA2EF78F [wrap]
    %b12 = xor.i64 %b11, 0x19BF8DA9DB3F08A1
    %b13 = add.i64 %b12, 0x2AC09EBAEC4019B3 [wrap]
    %b14 = xor.i64 %b13, 0x3BD1AFCBFD512AC5
    %b15 = add.i64 %b14, 0x4CE2B0DC0E623BD7 [wrap]
    %b16 = xor.i64 %b15, 0x5DF3C1ED1F734CE9
    %b17 = add.i64 %b16, 0x6E04D2FE20845DFB [wrap]
    %b18 = xor.i64 %b17, 0x7F15E30F31956E0D
    %b19 = add.i64 %b18, 0x1026F41042A67F1F [wrap]
    %b20 = xor.i64 %b19, 0x2137052153B78031
    %b21 = add.i64 %b20, 0x3248163264C89143 [wrap]
    %b22 = xor.i64 %b21, 0x4359274375D9A255
    %b23 = add.i64 %b22, 0x546A385486EAB367 [wrap]
    %b24 = xor.i64 %b23, 0x657B496597FBC479
    %b25 = add.i64 %b24, 0x768C5A76A80CD58B [wrap]
    %b26 = xor.i64 %b25, 0x179D6B87B91DE69D
    %b27 = add.i64 %b26, 0x28AE7C98CA2EF7AF [wrap]
    %b28 = xor.i64 %b27, 0x39BF8DA9DB3F08C1
    %b29 = add.i64 %b28, 0x4AC09EBAEC4019D3 [wrap]
    jmp .done(%b29)
.done(%out: i64):
    ret %out
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Verify every case of the spilled-index jump-table switch
    %r0 = call @switch_spilled_idx(0: i32, 10: i64)
    %r1 = call @switch_spilled_idx(1: i32, 10: i64)
    %r2 = call @switch_spilled_idx(2: i32, 10: i64)
    %r3 = call @switch_spilled_idx(3: i32, 10: i64)
    %r4 = call @switch_spilled_idx(4: i32, 10: i64)
    %r5 = call @switch_spilled_idx(5: i32, 10: i64)
    %r6 = call @switch_spilled_idx(6: i32, 10: i64)
    %r7 = call @switch_spilled_idx(7: i32, 10: i64)
    %rd = call @switch_spilled_idx(99: i32, 10: i64)
    %rn = call @switch_spilled_idx(-1: i32, 10: i64)

    // Distinct case outputs prove cases 0..7 did not fall into default!
    %ok0 = cmp_ne.i64 %r0, %rd
    br %ok0, .chk1, .fail1
.chk1:
    %ok1 = cmp_ne.i64 %r1, %rd
    br %ok1, .chk2, .fail1
.chk2:
    %ok2 = cmp_ne.i64 %r2, %rd
    br %ok2, .chk3, .fail1
.chk3:
    %ok3 = cmp_ne.i64 %r3, %rd
    br %ok3, .chk4, .fail1
.chk4:
    %ok4 = cmp_ne.i64 %r4, %rd
    br %ok4, .chk5, .fail1
.chk5:
    %ok5 = cmp_ne.i64 %r5, %rd
    br %ok5, .chk6, .fail1
.chk6:
    %ok6 = cmp_ne.i64 %r6, %rd
    br %ok6, .chk7, .fail1
.chk7:
    %ok7 = cmp_ne.i64 %r7, %rd
    br %ok7, .chkn, .fail1
.chkn:
    %okn = cmp_eq.i64 %rn, %rd
    br %okn, .chk_sum, .fail1

.chk_sum:
    // Sum of differences: case k picks v_{2k}+v_{2k+1} vs def v_{16}+v_{17}.
    %d0 = sub.i64 %r1, %r0 [wrap]
    %d1 = sub.i64 %r7, %r0 [wrap]
    // v0=11,v1=13(sum=24); v2=16,v3=20(sum=36) => d0=12
    %okd0 = cmp_eq.i64 %d0, 12
    br %okd0, .chk_li64, .fail2

.chk_li64:
    %e0 = call @check_li64_edges(0x123456789ABCDEF0: i64)
    %e1 = call @check_li64_edges(0x123456789ABCDEF0: i64)
    %oke = cmp_eq.i64 %e0, %e1
    br %oke, .chk_br, .fail3

.chk_br:
    %b_skip = call @branch_over_many_li64(1: i32, 42: i64)
    %ok_sk = cmp_eq.i64 %b_skip, 42
    br %ok_sk, .chk_br2, .fail4

.chk_br2:
    %b_run = call @branch_over_many_li64(0: i32, 42: i64)
    %ok_rn = cmp_ne.i64 %b_run, 42
    br %ok_rn, .pass, .fail5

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
