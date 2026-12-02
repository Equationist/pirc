target "thumbv6m-none-eabi"

// Regression test for:
//   - B1: Thumb-1 fallthrough into raw .ltorg literal pool at inverted cond-branch backedge
//   - B2: Counted-loop LSR miscompiling multi-use pointer IV (load + modify + store)

func @ltorg_fallthrough_loop(%x: i32, %n: i32) -> i32 noinline nounwind {
.entry:
    %z = const.i32 0
    jmp .loop(%z, %x)
.loop(%i: i32, %acc: i32):
    %k0 = const.i32 -570368512
    %a0 = xor.i32 %x, %k0
    %a1 = add.i32 %a0, 2
    %a2 = add.i32 %a1, 3
    %a3 = add.i32 %a2, 4
    %a4 = add.i32 %a3, 5
    %a5 = add.i32 %a4, 6
    %a6 = add.i32 %a5, 7
    %a7 = add.i32 %a6, 1
    %a8 = add.i32 %a7, 2
    %a9 = add.i32 %a8, 3
    %a10 = add.i32 %a9, 4
    %a11 = add.i32 %a10, 5
    %a12 = add.i32 %a11, 6
    %a13 = add.i32 %a12, 7
    %a14 = add.i32 %a13, 1
    %a15 = add.i32 %a14, 2
    %a16 = add.i32 %a15, 3
    %a17 = add.i32 %a16, 4
    %a18 = add.i32 %a17, 5
    %a19 = add.i32 %a18, 6
    %a20 = add.i32 %a19, 7
    %a21 = add.i32 %a20, 1
    %a22 = add.i32 %a21, 2
    %a23 = add.i32 %a22, 3
    %a24 = add.i32 %a23, 4
    %a25 = add.i32 %a24, 5
    %a26 = add.i32 %a25, 6
    %a27 = add.i32 %a26, 7
    %a28 = add.i32 %a27, 1
    %a29 = add.i32 %a28, 2
    %a30 = add.i32 %a29, 3
    %a31 = add.i32 %a30, 4
    %a32 = add.i32 %a31, 5
    %a33 = add.i32 %a32, 6
    %a34 = add.i32 %a33, 7
    %a35 = add.i32 %a34, 1
    %a36 = add.i32 %a35, 2
    %a37 = add.i32 %a36, 3
    %a38 = add.i32 %a37, 4
    %a39 = add.i32 %a38, 5
    %a40 = add.i32 %a39, 6
    %a41 = add.i32 %a40, 7
    %a42 = add.i32 %a41, 1
    %a43 = add.i32 %a42, 2
    %a44 = add.i32 %a43, 3
    %a45 = add.i32 %a44, 4
    %a46 = add.i32 %a45, 5
    %a47 = add.i32 %a46, 6
    %a48 = add.i32 %a47, 7
    %a49 = add.i32 %a48, 1
    %a50 = add.i32 %a49, 2
    %a51 = add.i32 %a50, 3
    %a52 = add.i32 %a51, 4
    %a53 = add.i32 %a52, 5
    %a54 = add.i32 %a53, 6
    %a55 = add.i32 %a54, 7
    %a56 = add.i32 %a55, 1
    %a57 = add.i32 %a56, 2
    %a58 = add.i32 %a57, 3
    %a59 = add.i32 %a58, 4
    %a60 = add.i32 %a59, 5
    %a61 = add.i32 %a60, 6
    %a62 = add.i32 %a61, 7
    %a63 = add.i32 %a62, 1
    %a64 = add.i32 %a63, 2
    %a65 = add.i32 %a64, 3
    %a66 = add.i32 %a65, 4
    %a67 = add.i32 %a66, 5
    %a68 = add.i32 %a67, 6
    %a69 = add.i32 %a68, 7
    %a70 = add.i32 %a69, 1
    %a71 = add.i32 %a70, 2
    %a72 = add.i32 %a71, 3
    %a73 = add.i32 %a72, 4
    %a74 = add.i32 %a73, 5
    %a75 = add.i32 %a74, 6
    %a76 = add.i32 %a75, 7
    %a77 = add.i32 %a76, 1
    %a78 = add.i32 %a77, 2
    %a79 = add.i32 %a78, 3
    %a80 = add.i32 %a79, 4
    %a81 = add.i32 %a80, 5
    %a82 = add.i32 %a81, 6
    %a83 = add.i32 %a82, 7
    %a84 = add.i32 %a83, 1
    %a85 = add.i32 %a84, 2
    %a86 = add.i32 %a85, 3
    %a87 = add.i32 %a86, 4
    %a88 = add.i32 %a87, 5
    %a89 = add.i32 %a88, 6
    %a90 = add.i32 %a89, 7
    %a91 = add.i32 %a90, 1
    %a92 = add.i32 %a91, 2
    %a93 = add.i32 %a92, 3
    %a94 = add.i32 %a93, 4
    %a95 = add.i32 %a94, 5
    %a96 = add.i32 %a95, 6
    %a97 = add.i32 %a96, 7
    %a98 = add.i32 %a97, 1
    %a99 = add.i32 %a98, 2
    %a100 = add.i32 %a99, 3
    %a101 = add.i32 %a100, 4
    %a102 = add.i32 %a101, 5
    %a103 = add.i32 %a102, 6
    %a104 = add.i32 %a103, 7
    %a105 = add.i32 %a104, 1
    %a106 = add.i32 %a105, 2
    %a107 = add.i32 %a106, 3
    %a108 = add.i32 %a107, 4
    %a109 = add.i32 %a108, 5
    %a110 = add.i32 %a109, 6
    %a111 = add.i32 %a110, 7
    %a112 = add.i32 %a111, 1
    %a113 = add.i32 %a112, 2
    %a114 = add.i32 %a113, 3
    %a115 = add.i32 %a114, 4
    %a116 = add.i32 %a115, 5
    %a117 = add.i32 %a116, 6
    %a118 = add.i32 %a117, 7
    %a119 = add.i32 %a118, 1
    %a120 = add.i32 %a119, 2
    %a121 = add.i32 %a120, 3
    %a122 = add.i32 %a121, 4
    %a123 = add.i32 %a122, 5
    %a124 = add.i32 %a123, 6
    %a125 = add.i32 %a124, 7
    %a126 = add.i32 %a125, 1
    %a127 = add.i32 %a126, 2
    %a128 = add.i32 %a127, 3
    %a129 = add.i32 %a128, 4
    %a130 = add.i32 %a129, 5
    %a131 = add.i32 %a130, 6
    %a132 = add.i32 %a131, 7
    %a133 = add.i32 %a132, 1
    %a134 = add.i32 %a133, 2
    %a135 = add.i32 %a134, 3
    %a136 = add.i32 %a135, 4
    %a137 = add.i32 %a136, 5
    %a138 = add.i32 %a137, 6
    %a139 = add.i32 %a138, 7
    %a140 = add.i32 %a139, 1
    %a141 = add.i32 %a140, 2
    %a142 = add.i32 %a141, 3
    %a143 = add.i32 %a142, 4
    %a144 = add.i32 %a143, 5
    %a145 = add.i32 %a144, 6
    %a146 = add.i32 %a145, 7
    %a147 = add.i32 %a146, 1
    %a148 = add.i32 %a147, 2
    %a149 = add.i32 %a148, 3
    %a150 = add.i32 %a149, 4
    %a151 = add.i32 %a150, 5
    %a152 = add.i32 %a151, 6
    %a153 = add.i32 %a152, 7
    %a154 = add.i32 %a153, 1
    %a155 = add.i32 %a154, 2
    %a156 = add.i32 %a155, 3
    %a157 = add.i32 %a156, 4
    %a158 = add.i32 %a157, 5
    %a159 = add.i32 %a158, 6
    %a160 = add.i32 %a159, 7
    %a161 = add.i32 %a160, 1
    %a162 = add.i32 %a161, 2
    %a163 = add.i32 %a162, 3
    %a164 = add.i32 %a163, 4
    %a165 = add.i32 %a164, 5
    %a166 = add.i32 %a165, 6
    %a167 = add.i32 %a166, 7
    %a168 = add.i32 %a167, 1
    %a169 = add.i32 %a168, 2
    %a170 = add.i32 %a169, 3
    %a171 = add.i32 %a170, 4
    %a172 = add.i32 %a171, 5
    %a173 = add.i32 %a172, 6
    %a174 = add.i32 %a173, 7
    %a175 = add.i32 %a174, 1
    %a176 = add.i32 %a175, 2
    %a177 = add.i32 %a176, 3
    %a178 = add.i32 %a177, 4
    %a179 = add.i32 %a178, 5
    %a180 = add.i32 %a179, 6
    %a181 = add.i32 %a180, 7
    %a182 = add.i32 %a181, 1
    %a183 = add.i32 %a182, 2
    %a184 = add.i32 %a183, 3
    %a185 = add.i32 %a184, 4
    %a186 = add.i32 %a185, 5
    %a187 = add.i32 %a186, 6
    %a188 = add.i32 %a187, 7
    %a189 = add.i32 %a188, 1
    %a190 = add.i32 %a189, 2
    %a191 = add.i32 %a190, 3
    %a192 = add.i32 %a191, 4
    %a193 = add.i32 %a192, 5
    %a194 = add.i32 %a193, 6
    %a195 = add.i32 %a194, 7
    %a196 = add.i32 %a195, 1
    %a197 = add.i32 %a196, 2
    %a198 = add.i32 %a197, 3
    %a199 = add.i32 %a198, 4
    %a200 = add.i32 %a199, 5
    %a201 = add.i32 %a200, 6
    %a202 = add.i32 %a201, 7
    %ni = add.i32 %i, 1
    %done = cmp_ge_s.i32 %ni, %n
    br %done, .exit, .loop(%ni, %a202)
.exit:
    ret %a202
}

func @lsr_rmw_all(%arr: ptr) -> i32 noinline nounwind {
.entry:
    %z = const.i32 0
    jmp .loop(%z)
.loop(%i: i32):
    %off = shl.i32 %i, 2
    %p = ptr_add.i32 %arr, %off
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1
    %cond = cmp_lt_s.i32 %ni, 4
    br %cond, .loop(%ni), .done
.done:
    ret 0
}

export func @main() -> i32 {
.entry:
    %r1 = call @ltorg_fallthrough_loop(5: i32, 1: i32)
    %m1 = and.i32 %r1, 127
    %ok1 = cmp_eq.i32 %m1, 48
    br %ok1, .check_lsr, .fail(1)

.check_lsr:
    %buf = alloca [4 x i32], align 4
    %p0 = ptr_add.i32 %buf, 0
    %p1 = ptr_add.i32 %buf, 4
    %p2 = ptr_add.i32 %buf, 8
    %p3 = ptr_add.i32 %buf, 12
    store.i32 10, %p0, align 4
    store.i32 20, %p1, align 4
    store.i32 30, %p2, align 4
    store.i32 40, %p3, align 4
    %ign = call @lsr_rmw_all(%buf)
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %s0 = add.i32 %v0, %v1
    %s1 = add.i32 %v2, %v3
    %s = add.i32 %s0, %s1
    %ok2 = cmp_eq.i32 %s, 104
    br %ok2, .ok, .fail(2)

.ok:
    ret 0

.fail(%code: i32):
    ret %code
}
