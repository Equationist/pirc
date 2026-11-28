target "armv7-unknown-eabihf"

// Comprehensive ARM32 (ARMv7-A A32 + IDIV + VFPv3-D16 + TPIDRURO TLS) test

type @Hfa4f = { f32, f32, f32, f32 }
type @Hfa2d = { f64, f64 }
type @Big20 = { i32, i32, i32, i32, i32 }

@tls_init = tls i32 = 0x11223344, align 4
@tls_zero = tls i32 = zeroinit, align 4
@exn_tok  = global i32 = 0x5678, align 4

func @test_bitops_and_div(%a: i32, %b: i32) -> i32 [nounwind] {
.entry:
    %lz = clz.i32 0x00100000
    %tz = ctz.i32 0x00100000
    %pc = popcnt.i32 0xF0F055AA
    %bs = bswap.i32 0x12345678
    %lo, %hi = mul_wide_u.i32 %a, %b
    %slo, %shi = mul_wide_s.i32 %a, -17
    %q = div_s.i32 %a, 7 [wrap]
    %r = rem_u.i32 %b, 13
    %t0 = xor.i32 %lo, %hi
    %t1 = xor.i32 %t0, %slo
    %t2 = xor.i32 %t1, %shi
    %t3 = add.i32 %t2, %q [wrap]
    %t4 = add.i32 %t3, %r [wrap]
    %t5 = add.i32 %t4, %lz [wrap]
    %t6 = add.i32 %t5, %tz [wrap]
    %t7 = add.i32 %t6, %pc [wrap]
    %t8 = xor.i32 %t7, %bs
    ret %t8
}

func @test_vfp_and_tls(%fa: f32, %db: f64) -> i32 [nounwind] {
.entry:
    %da = fpext.f64 %fa
    %sum = fadd.f64 %da, %db
    %sq = fdiv.f64 %sum, 2.5
    %iv = fptosi.i32 %sq [sat]
    %p0 = addr @tls_init
    %p1 = addr @tls_zero
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %nv = add.i32 %v0, 33 [wrap]
    store.i32 %nv, %p1, align 4
    %v2 = load.i32 %p1, align 4
    %t = xor.i32 %v1, %v2
    %r = add.i32 %t, %iv [wrap]
    ret %r
}

func @test_switch(%k: i32) -> i32 [nounwind] {
.entry:
    switch.i32 %k, default .def [
        0 -> .c0, 1 -> .c1, 2 -> .c2, 3 -> .c3, 4 -> .c4, 5 -> .c5
    ]
.c0: ret 13
.c1: ret 29
.c2: ret 47
.c3: ret 61
.c4: ret 79
.c5: ret 97
.def: ret -5
}

func @throw_fn() -> i32 {
.entry:
    %e = addr @exn_tok
    resume %e
}

func @test_exc(%x: i32, %y: i32) -> i32 [nounwind] {
.entry:
    invoke @throw_fn() then .ok(ret) unwind .caught(exn)
.ok(%v: i32):
    ret %v
.caught(%ex: ptr):
    %ev = load.i32 %ex, align 4
    %s0 = add.i32 %x, %y [wrap]
    %s1 = add.i32 %s0, %ev [wrap]
    ret %s1
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    %r0 = call @test_bitops_and_div(-123456, 78901)
    %r1 = call @test_vfp_and_tls(9.0, 16.0)
    %s0 = call @test_switch(3)
    %s1 = call @test_switch(99)
    %r2 = add.i32 %s0, %s1 [wrap]
    %r3 = call @test_exc(100, 200)
    %buf = alloca.ptr 16, align 8
    atomic_store.i32 50, %buf [seq_cst]
    %oa = atomic_rmw.add.i32 %buf, 25 [seq_cst]
    %co, %cok = atomic_cmpxchg.i32 %buf, 75, 111 [seq_cst, seq_cst]
    %la = atomic_load.i32 %buf [seq_cst]
    %a0 = add.i32 %oa, %co [wrap]
    %a1 = add.i32 %a0, %la [wrap]
    %a2 = zext.i32 %cok
    %a3 = add.i32 %a1, %a2 [wrap]
    %m0 = xor.i32 %r0, %r1
    %m1 = add.i32 %m0, %r2 [wrap]
    %m2 = add.i32 %m1, %r3 [wrap]
    %m3 = add.i32 %m2, %a3 [wrap]
    %rc = and.i32 %m3, 127
    ret %rc
}
