; MODE: HIR
; EXPECT_RET: 0
; V1-M2 executable test: explicit layout(size, align), ZSTs, iptr,
; f16 IEEE-754 arithmetic/rounding/subnormals/NaN/conversions, and addrspace(1).

.type @Empty, struct
.endtype
.type @ZeroArr, array, 0, i32
.type @LayoutRec, layout, size 16, align 8
    .at 0, i8
    .at 4, f16
    .at 8, i64
.endtype

.rodata @g_rec, @LayoutRec, align 8
    .i8 17
    .f16 f16:0x3e00
    .i64 123456
.enddata
.rodata @g_empty, @Empty
.enddata
.rodata @g_rom, addrspace 1, align 2
    .i16 10, 20, 30
.enddata
.rodata @g_half, f16, align 2
    .f16 f16:0x4000
.enddata

.proc @zst_echo (%out: retbuf(@Empty), %in: byval(@Empty), %x: i32) : void, cc "c", nounwind
entry:
    ret
.endproc

.proc @f16_add_mul (%a: f16, %b: f16, %c: f16) : f16, nounwind
entry:
    %s = fadd.f16 %a, %b
    %p = fmul.f16 %s, %c
    ret %p
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %rg = addr @g_rec
    %f0p = field_ptr @LayoutRec, %rg, 0
    %f1p = field_ptr @LayoutRec, %rg, 1
    %f2p = field_ptr @LayoutRec, %rg, 2
    %v0 = load.i8 %f0p, align 1
    %v1 = load.f16 %f1p, align 2
    %v2 = load.i64 %f2p, align 8
    %gap_p = ptr_add.iptr %rg, 2
    %gap_b = load.i8 %gap_p, align 1
    %ok1a = cmp_eq.i8 %v0, 17
    %ok1b = cmp_eq.i8 %gap_b, 0
    %v1_bits = bitcast.i16 %v1
    %ok1c = cmp_eq.i16 %v1_bits, 15872
    %ok1d = cmp_eq.i64 %v2, 123456
    %m1a = and.i8 %ok1a, %ok1b
    %m1b = and.i8 %ok1c, %ok1d
    %ok1 = and.i8 %m1a, %m1b
    br %ok1, chk_zst, fail(1)
chk_zst:
    %e1 = alloca @Empty
    %e2 = alloca.ptr 0, align 8
    %za = alloca @ZeroArr
    %nn1 = cmp_ne.ptr %e1, 0
    %nn2 = cmp_ne.ptr %e2, 0
    %nn3 = cmp_ne.ptr %za, 0
    memcpy %e1, %e2, 0, align 1
    memset %e1, 99, 0, align 1
    call @zst_echo(%e1, %e2, 7)
    %m2a = and.i8 %nn1, %nn2
    %ok2 = and.i8 %m2a, %nn3
    br %ok2, chk_f16_arith, fail(2)
chk_f16_arith:
    %h_half = addr @g_half
    %two = load.f16 %h_half, align 2
    %res = call @f16_add_mul(f16:0x3e00, f16:0x4080, %two)
    %res_bits = bitcast.i16 %res
    %ok3a = cmp_eq.i16 %res_bits, 18304
    %neg = fneg.f16 %res
    %neg_bits = bitcast.i16 %neg
    %ok3b = cmp_eq.i16 %neg_bits, -14464
    %ok3c = fcmp_olt.f16 %neg, %res
    %m3a = and.i8 %ok3a, %ok3b
    %ok3 = and.i8 %m3a, %ok3c
    br %ok3, chk_f16_edge, fail(3)
chk_f16_edge:
    %sub = const.f16 f16:0x0001
    %sub32 = fpext.f32 %sub
    %sub_rt = fptrunc.f16 %sub32
    %sub_b = bitcast.i16 %sub_rt
    %ok4a = cmp_eq.i16 %sub_b, 1
    %nz = const.f16 f16:0x8000
    %nz32 = fpext.f32 %nz
    %nz32_b = bitcast.i32 %nz32
    %ok4b = cmp_eq.i32 %nz32_b, -2147483648
    %i42 = const.i32 42
    %from_i = sitofp.f16 %i42
    %to_i = fptosi.i32 %from_i
    %ok4c = cmp_eq.i32 %to_i, 42
    %fbig = const.f32 100000.0
    %big = fptrunc.f16 %fbig
    %big_b = bitcast.i16 %big
    %ok4d = cmp_eq.i16 %big_b, 31744
    %m4a = and.i8 %ok4a, %ok4b
    %m4b = and.i8 %ok4c, %ok4d
    %ok4 = and.i8 %m4a, %m4b
    br %ok4, chk_iptr_as, fail(4)
chk_iptr_as:
    %rom = addr @g_rom
    %off = const.iptr 2
    %p1 = ptr_add.iptr %rom, %off
    %w1 = load.i16 %p1, align 2
    %p2 = ptr_add.iptr %p1, %off
    %w2 = load.i16 %p2, align 2
    %flat = addrspacecast.ptr %p2
    %back = addrspacecast.ptr(1) %flat
    %w2_rt = load.i16 %back, align 2
    %sum = add.i16 %w1, %w2_rt
    %sum64 = zext.i64 %off
    %s16 = trunc.i16 %sum64
    %tot = add.i16 %sum, %s16
    %ok5 = cmp_eq.i16 %tot, 52
    br %ok5, pass, fail(5)
pass:
    ret 0
fail (%code: i32):
    ret %code
.endproc
