// OPT_LEVEL: -O3
// EXPECT_RET: 55
// Regression: SLP reduction trees must not silently drop leaves beyond 32
// (33-leaf i32 sum) and must not overflow root_ids[8] on 20-leaf f64 sums.

@arr33 = global [33 x i32] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2 }, align 16
@farr20 = global [20 x f64] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 2.0 }, align 16

func @sum33(%p: ptr) -> i32 noinline {
.entry:
    %p0  = ptr_add.i64 %p, 0
    %p1  = ptr_add.i64 %p, 4
    %p2  = ptr_add.i64 %p, 8
    %p3  = ptr_add.i64 %p, 12
    %p4  = ptr_add.i64 %p, 16
    %p5  = ptr_add.i64 %p, 20
    %p6  = ptr_add.i64 %p, 24
    %p7  = ptr_add.i64 %p, 28
    %p8  = ptr_add.i64 %p, 32
    %p9  = ptr_add.i64 %p, 36
    %p10 = ptr_add.i64 %p, 40
    %p11 = ptr_add.i64 %p, 44
    %p12 = ptr_add.i64 %p, 48
    %p13 = ptr_add.i64 %p, 52
    %p14 = ptr_add.i64 %p, 56
    %p15 = ptr_add.i64 %p, 60
    %p16 = ptr_add.i64 %p, 64
    %p17 = ptr_add.i64 %p, 68
    %p18 = ptr_add.i64 %p, 72
    %p19 = ptr_add.i64 %p, 76
    %p20 = ptr_add.i64 %p, 80
    %p21 = ptr_add.i64 %p, 84
    %p22 = ptr_add.i64 %p, 88
    %p23 = ptr_add.i64 %p, 92
    %p24 = ptr_add.i64 %p, 96
    %p25 = ptr_add.i64 %p, 100
    %p26 = ptr_add.i64 %p, 104
    %p27 = ptr_add.i64 %p, 108
    %p28 = ptr_add.i64 %p, 112
    %p29 = ptr_add.i64 %p, 116
    %p30 = ptr_add.i64 %p, 120
    %p31 = ptr_add.i64 %p, 124
    %p32 = ptr_add.i64 %p, 128
    %v0  = load.i32 %p0,  align 4
    %v1  = load.i32 %p1,  align 4
    %v2  = load.i32 %p2,  align 4
    %v3  = load.i32 %p3,  align 4
    %v4  = load.i32 %p4,  align 4
    %v5  = load.i32 %p5,  align 4
    %v6  = load.i32 %p6,  align 4
    %v7  = load.i32 %p7,  align 4
    %v8  = load.i32 %p8,  align 4
    %v9  = load.i32 %p9,  align 4
    %v10 = load.i32 %p10, align 4
    %v11 = load.i32 %p11, align 4
    %v12 = load.i32 %p12, align 4
    %v13 = load.i32 %p13, align 4
    %v14 = load.i32 %p14, align 4
    %v15 = load.i32 %p15, align 4
    %v16 = load.i32 %p16, align 4
    %v17 = load.i32 %p17, align 4
    %v18 = load.i32 %p18, align 4
    %v19 = load.i32 %p19, align 4
    %v20 = load.i32 %p20, align 4
    %v21 = load.i32 %p21, align 4
    %v22 = load.i32 %p22, align 4
    %v23 = load.i32 %p23, align 4
    %v24 = load.i32 %p24, align 4
    %v25 = load.i32 %p25, align 4
    %v26 = load.i32 %p26, align 4
    %v27 = load.i32 %p27, align 4
    %v28 = load.i32 %p28, align 4
    %v29 = load.i32 %p29, align 4
    %v30 = load.i32 %p30, align 4
    %v31 = load.i32 %p31, align 4
    %v32 = load.i32 %p32, align 4
    %s1  = add.i32 %v0,  %v1  [wrap]
    %s2  = add.i32 %s1,  %v2  [wrap]
    %s3  = add.i32 %s2,  %v3  [wrap]
    %s4  = add.i32 %s3,  %v4  [wrap]
    %s5  = add.i32 %s4,  %v5  [wrap]
    %s6  = add.i32 %s5,  %v6  [wrap]
    %s7  = add.i32 %s6,  %v7  [wrap]
    %s8  = add.i32 %s7,  %v8  [wrap]
    %s9  = add.i32 %s8,  %v9  [wrap]
    %s10 = add.i32 %s9,  %v10 [wrap]
    %s11 = add.i32 %s10, %v11 [wrap]
    %s12 = add.i32 %s11, %v12 [wrap]
    %s13 = add.i32 %s12, %v13 [wrap]
    %s14 = add.i32 %s13, %v14 [wrap]
    %s15 = add.i32 %s14, %v15 [wrap]
    %s16 = add.i32 %s15, %v16 [wrap]
    %s17 = add.i32 %s16, %v17 [wrap]
    %s18 = add.i32 %s17, %v18 [wrap]
    %s19 = add.i32 %s18, %v19 [wrap]
    %s20 = add.i32 %s19, %v20 [wrap]
    %s21 = add.i32 %s20, %v21 [wrap]
    %s22 = add.i32 %s21, %v22 [wrap]
    %s23 = add.i32 %s22, %v23 [wrap]
    %s24 = add.i32 %s23, %v24 [wrap]
    %s25 = add.i32 %s24, %v25 [wrap]
    %s26 = add.i32 %s25, %v26 [wrap]
    %s27 = add.i32 %s26, %v27 [wrap]
    %s28 = add.i32 %s27, %v28 [wrap]
    %s29 = add.i32 %s28, %v29 [wrap]
    %s30 = add.i32 %s29, %v30 [wrap]
    %s31 = add.i32 %s30, %v31 [wrap]
    %s32 = add.i32 %s31, %v32 [wrap]
    ret %s32
}

func @fsum20(%p: ptr) -> f64 noinline {
.entry:
    %p0  = ptr_add.i64 %p, 0
    %p1  = ptr_add.i64 %p, 8
    %p2  = ptr_add.i64 %p, 16
    %p3  = ptr_add.i64 %p, 24
    %p4  = ptr_add.i64 %p, 32
    %p5  = ptr_add.i64 %p, 40
    %p6  = ptr_add.i64 %p, 48
    %p7  = ptr_add.i64 %p, 56
    %p8  = ptr_add.i64 %p, 64
    %p9  = ptr_add.i64 %p, 72
    %p10 = ptr_add.i64 %p, 80
    %p11 = ptr_add.i64 %p, 88
    %p12 = ptr_add.i64 %p, 96
    %p13 = ptr_add.i64 %p, 104
    %p14 = ptr_add.i64 %p, 112
    %p15 = ptr_add.i64 %p, 120
    %p16 = ptr_add.i64 %p, 128
    %p17 = ptr_add.i64 %p, 136
    %p18 = ptr_add.i64 %p, 144
    %p19 = ptr_add.i64 %p, 152
    %v0  = load.f64 %p0,  align 8
    %v1  = load.f64 %p1,  align 8
    %v2  = load.f64 %p2,  align 8
    %v3  = load.f64 %p3,  align 8
    %v4  = load.f64 %p4,  align 8
    %v5  = load.f64 %p5,  align 8
    %v6  = load.f64 %p6,  align 8
    %v7  = load.f64 %p7,  align 8
    %v8  = load.f64 %p8,  align 8
    %v9  = load.f64 %p9,  align 8
    %v10 = load.f64 %p10, align 8
    %v11 = load.f64 %p11, align 8
    %v12 = load.f64 %p12, align 8
    %v13 = load.f64 %p13, align 8
    %v14 = load.f64 %p14, align 8
    %v15 = load.f64 %p15, align 8
    %v16 = load.f64 %p16, align 8
    %v17 = load.f64 %p17, align 8
    %v18 = load.f64 %p18, align 8
    %v19 = load.f64 %p19, align 8
    %s1  = fadd.f64 %v0,  %v1  [fast]
    %s2  = fadd.f64 %s1,  %v2  [fast]
    %s3  = fadd.f64 %s2,  %v3  [fast]
    %s4  = fadd.f64 %s3,  %v4  [fast]
    %s5  = fadd.f64 %s4,  %v5  [fast]
    %s6  = fadd.f64 %s5,  %v6  [fast]
    %s7  = fadd.f64 %s6,  %v7  [fast]
    %s8  = fadd.f64 %s7,  %v8  [fast]
    %s9  = fadd.f64 %s8,  %v9  [fast]
    %s10 = fadd.f64 %s9,  %v10 [fast]
    %s11 = fadd.f64 %s10, %v11 [fast]
    %s12 = fadd.f64 %s11, %v12 [fast]
    %s13 = fadd.f64 %s12, %v13 [fast]
    %s14 = fadd.f64 %s13, %v14 [fast]
    %s15 = fadd.f64 %s14, %v15 [fast]
    %s16 = fadd.f64 %s15, %v16 [fast]
    %s17 = fadd.f64 %s16, %v17 [fast]
    %s18 = fadd.f64 %s17, %v18 [fast]
    %s19 = fadd.f64 %s18, %v19 [fast]
    ret %s19
}

export func @main() -> i32 cc "c" {
.entry:
    %a = addr @arr33
    %f = addr @farr20
    %r1 = call @sum33(%a)
    %r2 = call @fsum20(%f)
    %i2 = fptosi.i32 %r2
    // sum33 = 34, fsum20 = 21 -> 55
    %tot = add.i32 %r1, %i2 [wrap]
    ret %tot
}
