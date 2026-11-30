// MODE: HIR
// EXPECT_RET: 0
// V1-M2 executable test: explicit layout(size, align), ZSTs, iptr,
// f16 IEEE-754 arithmetic/rounding/subnormals/NaN/conversions, and addrspace(1).

type @Empty = {}
type @ZeroArr = [0 x i32]
type @LayoutRec = layout(size 16, align 8) { @0: i8, @4: f16, @8: i64 }

@g_rec = data @LayoutRec = { 17, f16:0x3e00, 123456 }, align 8
@g_empty = data @Empty = {}
@g_rom = data addrspace(1) align 2 { i16 10, i16 20, i16 30 }
@g_half = data f16 = f16:0x4000, align 2

func @zst_echo(%out: retbuf(@Empty), %in: byval(@Empty), %x: i32) -> void cc "c" nounwind {
.entry:
    ret
}

func @f16_add_mul(%a: f16, %b: f16, %c: f16) -> f16 cc "internal" nounwind {
.entry:
    %s = fadd.f16 %a, %b
    %p = fmul.f16 %s, %c
    ret %p
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. Explicit layout global & field_ptr offsets
    %rg = addr @g_rec
    %f0p = field_ptr @LayoutRec, %rg, 0
    %f1p = field_ptr @LayoutRec, %rg, 1
    %f2p = field_ptr @LayoutRec, %rg, 2
    %v0 = load.i8 %f0p, align 1
    %v1 = load.f16 %f1p, align 2
    %v2 = load.i64 %f2p, align 8
    // Verify gap byte at offset 2 was zero-initialized
    %gap_p = ptr_add.iptr %rg, 2
    %gap_b = load.i8 %gap_p, align 1
    %ok1a = cmp_eq.i8 %v0, 17
    %ok1b = cmp_eq.i8 %gap_b, 0
    %v1_bits = bitcast.i16 %v1
    %ok1c = cmp_eq.i16 %v1_bits, 0x3e00
    %ok1d = cmp_eq.i64 %v2, 123456
    %m1a = and.i8 %ok1a, %ok1b
    %m1b = and.i8 %ok1c, %ok1d
    %ok1 = and.i8 %m1a, %m1b
    br %ok1, .chk_zst, .fail(1)

.chk_zst:
    // 2. ZST alloca, alloca.ptr 0, 0-byte mem*, ZST byval/retbuf
    %e1 = alloca @Empty
    %e2 = alloca.ptr 0, align 8
    %za = alloca @ZeroArr
    %nn1 = cmp_ne.ptr %e1, null
    %nn2 = cmp_ne.ptr %e2, null
    %nn3 = cmp_ne.ptr %za, null
    memcpy %e1, %e2, 0, align 1
    memset %e1, 99, 0, align 1
    call @zst_echo(%e1, %e2, 7)
    %m2a = and.i8 %nn1, %nn2
    %ok2 = and.i8 %m2a, %nn3
    br %ok2, .chk_f16_arith, .fail(2)

.chk_f16_arith:
    // 3. f16 arithmetic: (1.5 + 2.25) * 2.0 = 7.5 (0x4780)
    %h_half = addr @g_half
    %two = load.f16 %h_half, align 2
    %res = call @f16_add_mul(f16:0x3e00, f16:0x4080, %two)
    %res_bits = bitcast.i16 %res
    %ok3a = cmp_eq.i16 %res_bits, 0x4780
    // fneg.f16(7.5) == -7.5 (0xc780)
    %neg = fneg.f16 %res
    %neg_bits = bitcast.i16 %neg
    %ok3b = cmp_eq.i16 %neg_bits, -14464
    // fcmp_olt.f16(-7.5, 7.5) == 1
    %ok3c = fcmp_olt.f16 %neg, %res
    %m3a = and.i8 %ok3a, %ok3b
    %ok3 = and.i8 %m3a, %ok3c
    br %ok3, .chk_f16_edge, .fail(3)

.chk_f16_edge:
    // 4. f16 subnormal (0x0001 = 2^-24), -0.0 (0x8000), sitofp/fptosi, fpext.f64, overflow -> Inf
    %sub = const.f16 f16:0x0001
    %sub32 = fpext.f32 %sub
    %sub_rt = fptrunc.f16 %sub32
    %sub_b = bitcast.i16 %sub_rt
    %ok4a = cmp_eq.i16 %sub_b, 0x0001

    %nz = const.f16 f16:0x8000
    %nz32 = fpext.f32 %nz
    %nz32_b = bitcast.i32 %nz32
    %ok4b = cmp_eq.i32 %nz32_b, -2147483648

    %i42 = const.i32 42
    %from_i = sitofp.f16 %i42
    %to_i = fptosi.i32 %from_i [sat]
    %ok4c = cmp_eq.i32 %to_i, 42

    // Overflow: 100000.0 -> f16 +Inf (0x7c00)
    %fbig = const.f32 100000.0
    %big = fptrunc.f16 %fbig
    %big_b = bitcast.i16 %big
    %ok4d = cmp_eq.i16 %big_b, 0x7c00

    %m4a = and.i8 %ok4a, %ok4b
    %m4b = and.i8 %ok4c, %ok4d
    %ok4 = and.i8 %m4a, %m4b
    br %ok4, .chk_iptr_as, .fail(4)

.chk_iptr_as:
    // 5. iptr + addrspace(1) + ptr<1> + addrspacecast
    %rom = addr @g_rom
    %off = const.iptr 2
    %p1 = ptr_add.iptr %rom, %off
    %w1 = load.i16 %p1, align 2
    %p2 = ptr_add.iptr %p1, %off
    %w2 = load.i16 %p2, align 2
    %flat = addrspacecast.ptr %p2
    %back = addrspacecast.ptr<1> %flat
    %w2_rt = load.i16 %back, align 2
    %sum = add.i16 %w1, %w2_rt [wrap]
    %sum64 = zext.i64 %off
    %s16 = trunc.i16 %sum64
    %tot = add.i16 %sum, %s16 [wrap]
    // 20 + 30 + 2 = 52
    %ok5 = cmp_eq.i16 %tot, 52
    br %ok5, .pass, .fail(5)

.pass:
    ret 0

.fail(%code: i32):
    ret %code
}
