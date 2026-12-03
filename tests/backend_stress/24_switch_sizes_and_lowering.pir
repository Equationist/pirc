// EXPECT_RET: 0
// Comprehensive switch lowering regression test covering all switch sizes & tiers:
//  - 0-case, 1-case, and 3-case switches (with block-argument switch edges)
//  - Coalesced contiguous same-target ranges (nr <= 3 from 20 point cases, all 256 i8 values)
//  - 10%+ density ASCII jump table (15 cases, span 117, all 256 i8 values)
//  - Signed negative-base jump table (-10..10)
//  - Inclusive range switch expanding to jump table (PIR lo..hi syntax)
//  - Sparse i32 switch (mixed points + coalesced ranges + INT32_MIN/-1/0/INT32_MAX -> 2-way BST)
//  - Sparse i64 switch (0, 1..3, 2^31-1, 2^31, 2^32, >2^32, UINT64_MAX-1, UINT64_MAX -> 2-way BST)
//  - Large 32-case sparse switch (stride 29, span 900 -> 5-level 2-way BST)
target "aarch64-apple-darwin"

func @sw_0(%x: i32) -> i32 nounwind {
.entry:
    switch.i32 %x, default .def []
.def:
    ret 7
}

func @sw_1(%x: i32) -> i32 nounwind {
.entry:
    switch.i32 %x, default .def [
        42 -> .c1
    ]
.c1:
    ret 100
.def:
    ret 1
}

// 3-case switch with block arguments on every edge (exercises edge-arg cloning in LIR lowering)
func @sw_3_args(%x: i32) -> i32 nounwind {
.entry:
    switch.i32 %x, default .join(99) [
        -5 -> .join(11),
        0  -> .join(22),
        17 -> .join(33)
    ]
.join(%v: i32):
    ret %v
}

// 20 point cases coalescing into 3 intervals: [0..3], [48..57], [97..102]
func @sw_coalesce_i8(%c: i8) -> i32 nounwind {
.entry:
    switch.i8 %c, default .def [
        0 -> .low, 1 -> .low, 2 -> .low, 3 -> .low,
        48 -> .dig, 49 -> .dig, 50 -> .dig, 51 -> .dig, 52 -> .dig,
        53 -> .dig, 54 -> .dig, 55 -> .dig, 56 -> .dig, 57 -> .dig,
        97 -> .hex, 98 -> .hex, 99 -> .hex, 100 -> .hex, 101 -> .hex, 102 -> .hex
    ]
.low: ret 3
.dig: ret 1
.hex: ret 2
.def: ret 0
}

// ~13% density ASCII jump table (15 cases, span 117)
func @sw_ascii_jt(%c: i8) -> i32 nounwind {
.entry:
    switch.i8 %c, default .def [
        9 -> .ws, 10 -> .ws, 13 -> .ws, 32 -> .ws,
        34 -> .str,
        44 -> .punc, 45 -> .minus, 58 -> .punc,
        91 -> .punc, 93 -> .punc,
        102 -> .kf, 110 -> .kn, 116 -> .kt,
        123 -> .punc, 125 -> .punc
    ]
.ws:    ret 10
.punc:  ret 20
.str:   ret 30
.minus: ret 40
.kt:    ret 50
.kf:    ret 60
.kn:    ret 70
.def:   ret 0
}

// Signed negative-base dense jump table (-10..10)
func @sw_neg_jt(%x: i32) -> i32 nounwind {
.entry:
    switch.i32 %x, default .def [
        -10 -> .c0, -7 -> .c1, -3 -> .c2, -1 -> .c3,
        0 -> .c4, 2 -> .c5, 5 -> .c6, 10 -> .c7
    ]
.c0: ret 1
.c1: ret 2
.c2: ret 3
.c3: ret 4
.c4: ret 5
.c5: ret 6
.c6: ret 7
.c7: ret 8
.def: ret 0
}

// Inclusive range switch eligible for jump-table expansion
func @sw_range_jt(%c: i8) -> i32 nounwind {
.entry:
    switch.i8 %c, default .def [
        9..10 -> .ws,
        32 -> .ws,
        48..57 -> .dig,
        65..70 -> .hex,
        123 -> .br
    ]
.ws:  ret 1
.dig: ret 2
.hex: ret 3
.br:  ret 4
.def: ret 0
}

// Sparse i32 switch (span > 256 -> 2-way BST with coalesced ranges + INT32_MIN/INT32_MAX)
func @sw_sparse_i32(%x: i32) -> i32 nounwind {
.entry:
    switch.i32 %x, default .def [
        -2147483648 -> .c1,
        -10000 -> .c2,
        -1 -> .c3,
        0 -> .c4,
        100 -> .c5, 101 -> .c5, 102 -> .c5, 103 -> .c5,
        200 -> .c6,
        301 -> .c7, 302 -> .c7,
        404 -> .c8,
        500 -> .c9, 501 -> .c9, 502 -> .c9, 503 -> .c9,
        100000 -> .c10,
        2147483647 -> .c11
    ]
.c1:  ret 1
.c2:  ret 2
.c3:  ret 3
.c4:  ret 4
.c5:  ret 5
.c6:  ret 6
.c7:  ret 7
.c8:  ret 8
.c9:  ret 9
.c10: ret 10
.c11: ret 11
.def: ret -1
}

// Sparse i64 switch (values across 0, 2^31, 2^32, >2^32, UINT64_MAX -> 2-way BST)
func @sw_sparse_i64(%x: i64) -> i32 nounwind {
.entry:
    switch.i64 %x, default .def [
        0 -> .c1,
        1 -> .c2, 2 -> .c2, 3 -> .c2,
        2147483647 -> .c3,
        2147483648 -> .c4,
        4294967296 -> .c5,
        4294967297 -> .c6, 4294967298 -> .c6,
        1311768467463790320 -> .c7,
        -2 -> .c8,
        -1 -> .c9
    ]
.c1:  ret 1
.c2:  ret 2
.c3:  ret 3
.c4:  ret 4
.c5:  ret 5
.c6:  ret 6
.c7:  ret 7
.c8:  ret 8
.c9:  ret 9
.def: ret 0
}

// Large 32-case sparse i32 switch (k = i * 29 for i = 0..31 -> span 900 -> 5-level BST)
func @sw_large_bst(%x: i32) -> i32 nounwind {
.entry:
    switch.i32 %x, default .def [
        0   -> .r(1),  29  -> .r(2),  58  -> .r(3),  87  -> .r(4),
        116 -> .r(5),  145 -> .r(6),  174 -> .r(7),  203 -> .r(8),
        232 -> .r(9),  261 -> .r(10), 290 -> .r(11), 319 -> .r(12),
        348 -> .r(13), 377 -> .r(14), 406 -> .r(15), 435 -> .r(16),
        464 -> .r(17), 493 -> .r(18), 522 -> .r(19), 551 -> .r(20),
        580 -> .r(21), 609 -> .r(22), 638 -> .r(23), 667 -> .r(24),
        696 -> .r(25), 725 -> .r(26), 754 -> .r(27), 783 -> .r(28),
        812 -> .r(29), 841 -> .r(30), 870 -> .r(31), 899 -> .r(32)
    ]
.r(%v: i32):
    ret %v
.def:
    ret 0
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. 0-case, 1-case, 3-case with edge args
    %a0 = call @sw_0(123)
    %ok0 = cmp_eq.i32 %a0, 7
    br %ok0, .t1, .fail(1)

.t1:
    %a1 = call @sw_1(42)
    %a2 = call @sw_1(43)
    %s1 = add.i32 %a1, %a2
    %ok1 = cmp_eq.i32 %s1, 101
    br %ok1, .t2, .fail(2)

.t2:
    %b0 = call @sw_3_args(-5)
    %b1 = call @sw_3_args(0)
    %b2 = call @sw_3_args(17)
    %b3 = call @sw_3_args(99)
    %bs0 = add.i32 %b0, %b1
    %bs1 = add.i32 %b2, %b3
    %bs  = add.i32 %bs0, %bs1
    // 11 + 22 + 33 + 99 = 165
    %ok2 = cmp_eq.i32 %bs, 165
    br %ok2, .t3_init, .fail(3)

.t3_init:
    // Sum sw_coalesce_i8, sw_ascii_jt, sw_range_jt across all 256 byte values
    jmp .t3_loop(0, 0, 0, 0)

.t3_loop(%i: i32, %sc: i32, %sa: i32, %sr: i32):
    %done = cmp_ge_s.i32 %i, 256
    br %done, .t3_check(%sc, %sa, %sr), .t3_body

.t3_body:
    %c = trunc.i8 %i
    %vc = call @sw_coalesce_i8(%c)
    %va = call @sw_ascii_jt(%c)
    %vr = call @sw_range_jt(%c)
    %sc1 = add.i32 %sc, %vc
    %sa1 = add.i32 %sa, %va
    %sr1 = add.i32 %sr, %vr
    %i1 = add.i32 %i, 1
    jmp .t3_loop(%i1, %sc1, %sa1, %sr1)

.t3_check(%fsc: i32, %fsa: i32, %fsr: i32):
    // sw_coalesce_i8: 4*3 + 10*1 + 6*2 = 34
    %ok3a = cmp_eq.i32 %fsc, 34
    br %ok3a, .t3_chk2, .fail(4)

.t3_chk2:
    // sw_ascii_jt: 4*10 + 6*20 + 30 + 40 + 50 + 60 + 70 = 410
    %ok3b = cmp_eq.i32 %fsa, 410
    br %ok3b, .t3_chk3, .fail(5)

.t3_chk3:
    // sw_range_jt: 3*1 + 10*2 + 6*3 + 1*4 = 45
    %ok3c = cmp_eq.i32 %fsr, 45
    br %ok3c, .t4_init, .fail(6)

.t4_init:
    // Sum sw_neg_jt across [-15..15]: expected 1+2+3+4+5+6+7+8 = 36
    jmp .t4_loop(-15, 0)

.t4_loop(%ni: i32, %ns: i32):
    %ndone = cmp_gt_s.i32 %ni, 15
    br %ndone, .t4_check(%ns), .t4_body

.t4_body:
    %nv = call @sw_neg_jt(%ni)
    %ns1 = add.i32 %ns, %nv
    %ni1 = add.i32 %ni, 1
    jmp .t4_loop(%ni1, %ns1)

.t4_check(%fns: i32):
    %ok4 = cmp_eq.i32 %fns, 36
    br %ok4, .t5, .fail(7)

.t5:
    // Sparse i32 checks (boundary values + hits + misses)
    %p1  = call @sw_sparse_i32(-2147483648)
    %p2  = call @sw_sparse_i32(-2147483647)
    %p3  = call @sw_sparse_i32(-10000)
    %p4  = call @sw_sparse_i32(-1)
    %p5  = call @sw_sparse_i32(0)
    %p6  = call @sw_sparse_i32(102)
    %p7  = call @sw_sparse_i32(104)
    %p8  = call @sw_sparse_i32(404)
    %p9  = call @sw_sparse_i32(503)
    %p10 = call @sw_sparse_i32(100000)
    %p11 = call @sw_sparse_i32(2147483647)
    // 1 + (-1) + 2 + 3 + 4 + 5 + (-1) + 8 + 9 + 10 + 11 = 51
    %t5a = add.i32 %p1, %p2
    %t5b = add.i32 %p3, %p4
    %t5c = add.i32 %p5, %p6
    %t5d = add.i32 %p7, %p8
    %t5e = add.i32 %p9, %p10
    %t5ab = add.i32 %t5a, %t5b
    %t5cd = add.i32 %t5c, %t5d
    %t5ef = add.i32 %t5e, %p11
    %t5s0 = add.i32 %t5ab, %t5cd
    %t5s  = add.i32 %t5s0, %t5ef
    %ok5 = cmp_eq.i32 %t5s, 51
    br %ok5, .t6, .fail(8)

.t6:
    // Sparse i64 checks (0, 2, 2^31-1, 2^31, 2^32, 2^32+2, big64, -2, -1, plus misses)
    %q1  = call @sw_sparse_i64(0)
    %q2  = call @sw_sparse_i64(2)
    %q3  = call @sw_sparse_i64(4)
    %q4  = call @sw_sparse_i64(2147483647)
    %q5  = call @sw_sparse_i64(2147483648)
    %q6  = call @sw_sparse_i64(4294967296)
    %q7  = call @sw_sparse_i64(4294967298)
    %q8  = call @sw_sparse_i64(4294967299)
    %q9  = call @sw_sparse_i64(1311768467463790320)
    %q10 = call @sw_sparse_i64(-2)
    %q11 = call @sw_sparse_i64(-1)
    // 1 + 2 + 0 + 3 + 4 + 5 + 6 + 0 + 7 + 8 + 9 = 45
    %t6a = add.i32 %q1, %q2
    %t6b = add.i32 %q3, %q4
    %t6c = add.i32 %q5, %q6
    %t6d = add.i32 %q7, %q8
    %t6e = add.i32 %q9, %q10
    %t6ab = add.i32 %t6a, %t6b
    %t6cd = add.i32 %t6c, %t6d
    %t6ef = add.i32 %t6e, %q11
    %t6s0 = add.i32 %t6ab, %t6cd
    %t6s  = add.i32 %t6s0, %t6ef
    %ok6 = cmp_eq.i32 %t6s, 45
    br %ok6, .t7_init, .fail(9)

.t7_init:
    // Sum sw_large_bst across [-5..910]: hits 1..32 -> 32*33/2 = 528
    jmp .t7_loop(-5, 0)

.t7_loop(%li: i32, %ls: i32):
    %ldone = cmp_gt_s.i32 %li, 910
    br %ldone, .t7_check(%ls), .t7_body

.t7_body:
    %lv = call @sw_large_bst(%li)
    %ls1 = add.i32 %ls, %lv
    %li1 = add.i32 %li, 1
    jmp .t7_loop(%li1, %ls1)

.t7_check(%fls: i32):
    %ok7 = cmp_eq.i32 %fls, 528
    br %ok7, .pass, .fail(10)

.pass:
    ret 0

.fail(%code: i32):
    ret %code
}
