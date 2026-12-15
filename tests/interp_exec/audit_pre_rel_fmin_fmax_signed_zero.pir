; EXPECT_EXIT: 0
.target "aarch64-apple-darwin"

; Regression test: IEEE-754 signed-zero & NaN semantics of fmin/fmax in interpreter and backends.
; fmin(-0.0, +0.0) == -0.0, fmin(+0.0, -0.0) == -0.0
; fmax(-0.0, +0.0) == +0.0, fmax(+0.0, -0.0) == +0.0
; fmin/fmax(NaN, x) == x, fmin/fmax(x, NaN) == x

.proc export @main () : i32, cc "c", nounwind
entry:
    %s32 = alloca.ptr 12, align 4
    %p_nz32 = ptr_add.iptr %s32, 0
    %p_pz32 = ptr_add.iptr %s32, 4
    %p_na32 = ptr_add.iptr %s32, 8
    store.f32 f32:0x80000000, %p_nz32, align 4 [volatile]
    store.f32 f32:0x00000000, %p_pz32, align 4 [volatile]
    store.f32 f32:0x7FC00000, %p_na32, align 4 [volatile]
    %nz32 = load.f32 %p_nz32, align 4 [volatile]
    %pz32 = load.f32 %p_pz32, align 4 [volatile]
    %na32 = load.f32 %p_na32, align 4 [volatile]

    %min_np32 = fmin.f32 %nz32, %pz32
    %min_pn32 = fmin.f32 %pz32, %nz32
    %max_np32 = fmax.f32 %nz32, %pz32
    %max_pn32 = fmax.f32 %pz32, %nz32
    %min_nn32 = fmin.f32 %nz32, %nz32
    %max_nn32 = fmax.f32 %nz32, %nz32
    %min_pp32 = fmin.f32 %pz32, %pz32
    %max_pp32 = fmax.f32 %pz32, %pz32
    %min_nan1_32 = fmin.f32 %na32, %nz32
    %min_nan2_32 = fmin.f32 %pz32, %na32
    %max_nan1_32 = fmax.f32 %na32, %nz32
    %max_nan2_32 = fmax.f32 %pz32, %na32

    %b1 = bitcast.i32 %min_np32
    %b2 = bitcast.i32 %min_pn32
    %b3 = bitcast.i32 %max_np32
    %b4 = bitcast.i32 %max_pn32
    %b5 = bitcast.i32 %min_nn32
    %b6 = bitcast.i32 %max_nn32
    %b7 = bitcast.i32 %min_pp32
    %b8 = bitcast.i32 %max_pp32
    %b9 = bitcast.i32 %min_nan1_32
    %b10 = bitcast.i32 %min_nan2_32
    %b11 = bitcast.i32 %max_nan1_32
    %b12 = bitcast.i32 %max_nan2_32

    %nz32_bits = const.i32 0x80000000
    %c1  = cmp_eq.i32 %b1,  %nz32_bits
    %c2  = cmp_eq.i32 %b2,  %nz32_bits
    %c3  = cmp_eq.i32 %b3,  0
    %c4  = cmp_eq.i32 %b4,  0
    %c5  = cmp_eq.i32 %b5,  %nz32_bits
    %c6  = cmp_eq.i32 %b6,  %nz32_bits
    %c7  = cmp_eq.i32 %b7,  0
    %c8  = cmp_eq.i32 %b8,  0
    %c9  = cmp_eq.i32 %b9,  %nz32_bits
    %c10 = cmp_eq.i32 %b10, 0
    %c11 = cmp_eq.i32 %b11, %nz32_bits
    %c12 = cmp_eq.i32 %b12, 0

    %k1 = and.i8 %c1, %c2
    %k2 = and.i8 %c3, %c4
    %k3 = and.i8 %c5, %c6
    %k4 = and.i8 %c7, %c8
    %k5 = and.i8 %c9, %c10
    %k6 = and.i8 %c11, %c12
    %m1 = and.i8 %k1, %k2
    %m2 = and.i8 %k3, %k4
    %m3 = and.i8 %k5, %k6
    %m4 = and.i8 %m1, %m2
    %ok32 = and.i8 %m4, %m3
    br %ok32, test_f64, fail32

test_f64:
    %s64 = alloca.ptr 24, align 8
    %p_nz64 = ptr_add.iptr %s64, 0
    %p_pz64 = ptr_add.iptr %s64, 8
    %p_na64 = ptr_add.iptr %s64, 16
    store.f64 f64:0x8000000000000000, %p_nz64, align 8 [volatile]
    store.f64 f64:0x0000000000000000, %p_pz64, align 8 [volatile]
    store.f64 f64:0x7FF8000000000000, %p_na64, align 8 [volatile]
    %nz64 = load.f64 %p_nz64, align 8 [volatile]
    %pz64 = load.f64 %p_pz64, align 8 [volatile]
    %na64 = load.f64 %p_na64, align 8 [volatile]

    %dmin_np = fmin.f64 %nz64, %pz64
    %dmin_pn = fmin.f64 %pz64, %nz64
    %dmax_np = fmax.f64 %nz64, %pz64
    %dmax_pn = fmax.f64 %pz64, %nz64
    %dmin_nn = fmin.f64 %nz64, %nz64
    %dmax_nn = fmax.f64 %nz64, %nz64
    %dmin_pp = fmin.f64 %pz64, %pz64
    %dmax_pp = fmax.f64 %pz64, %pz64
    %dmin_nan1 = fmin.f64 %na64, %nz64
    %dmin_nan2 = fmin.f64 %pz64, %na64
    %dmax_nan1 = fmax.f64 %na64, %nz64
    %dmax_nan2 = fmax.f64 %pz64, %na64

    %db1 = bitcast.i64 %dmin_np
    %db2 = bitcast.i64 %dmin_pn
    %db3 = bitcast.i64 %dmax_np
    %db4 = bitcast.i64 %dmax_pn
    %db5 = bitcast.i64 %dmin_nn
    %db6 = bitcast.i64 %dmax_nn
    %db7 = bitcast.i64 %dmin_pp
    %db8 = bitcast.i64 %dmax_pp
    %db9 = bitcast.i64 %dmin_nan1
    %db10 = bitcast.i64 %dmin_nan2
    %db11 = bitcast.i64 %dmax_nan1
    %db12 = bitcast.i64 %dmax_nan2

    %nz64_bits = const.i64 0x8000000000000000
    %dc1  = cmp_eq.i64 %db1,  %nz64_bits
    %dc2  = cmp_eq.i64 %db2,  %nz64_bits
    %dc3  = cmp_eq.i64 %db3,  0
    %dc4  = cmp_eq.i64 %db4,  0
    %dc5  = cmp_eq.i64 %db5,  %nz64_bits
    %dc6  = cmp_eq.i64 %db6,  %nz64_bits
    %dc7  = cmp_eq.i64 %db7,  0
    %dc8  = cmp_eq.i64 %db8,  0
    %dc9  = cmp_eq.i64 %db9,  %nz64_bits
    %dc10 = cmp_eq.i64 %db10, 0
    %dc11 = cmp_eq.i64 %db11, %nz64_bits
    %dc12 = cmp_eq.i64 %db12, 0

    %dk1 = and.i8 %dc1, %dc2
    %dk2 = and.i8 %dc3, %dc4
    %dk3 = and.i8 %dc5, %dc6
    %dk4 = and.i8 %dc7, %dc8
    %dk5 = and.i8 %dc9, %dc10
    %dk6 = and.i8 %dc11, %dc12
    %dm1 = and.i8 %dk1, %dk2
    %dm2 = and.i8 %dk3, %dk4
    %dm3 = and.i8 %dk5, %dk6
    %dm4 = and.i8 %dm1, %dm2
    %ok64 = and.i8 %dm4, %dm3
    br %ok64, pass, fail64

pass:
    ret 0
fail32:
    ret 1
fail64:
    ret 2
.endproc
