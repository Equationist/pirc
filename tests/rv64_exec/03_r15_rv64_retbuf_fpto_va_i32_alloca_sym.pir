.target "riscv64-unknown-elf"

.type @S13, struct
    .field i64
    .field i32
    .field i8
.endtype
.type @Pack9, packed
    .field i64
    .field i8
.endtype

.rodata @fmt_pct, align 1
    .bytes "%", 0
.enddata
.rodata @fmt_dbl, align 1
    .bytes "%.0f\n", 0
.enddata

.proc extern @malloc (%sz: i64) : ptr, cc "c"

.proc extern @calloc (%n: i64, %sz: i64) : ptr, cc "c"

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc @make_s13 (%rb: retbuf(@S13), %a: i64, %b: i32, %c: i8) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @S13, %rb, 0
    %p1 = field_ptr @S13, %rb, 1
    %p2 = field_ptr @S13, %rb, 2
    store.i64 %a, %p0, align 8
    store.i32 %b, %p1, align 4
    store.i8 %c, %p2, align 1
    ret
.endproc

.proc @test_retbuf_narrow () : i32, cc "c", nounwind
entry:
    %raw = alloca.ptr 24, align 8
    %p0 = ptr_add.i64 %raw, 0
    %p8 = ptr_add.i64 %raw, 8
    %p16 = ptr_add.i64 %raw, 16
    store.i64 14757395258967641292, %p0, align 8
    store.i64 14757395258967641292, %p8, align 8
    store.i64 14757395258967641292, %p16, align 8
    call @make_s13(%raw, 1234605616436508552, 2578103244, 90)
    %v0 = load.i64 %p0, align 8
    %v1 = load.i32 %p8, align 4
    %p12 = ptr_add.i64 %raw, 12
    %v2 = load.i8 %p12, align 1
    %can = load.i64 %p16, align 8
    %b0 = cmp_ne.i64 %v0, 1234605616436508552
    br %b0, f1, k1
k1:
    %b1 = cmp_ne.i32 %v1, 2578103244
    br %b1, f2, k2
k2:
    %b2 = cmp_ne.i8 %v2, 90
    br %b2, f3, k3
k3:
    %b3 = cmp_ne.i64 %can, 14757395258967641292
    br %b3, f4, ok
ok:
    ret 0
f1:
    ret 11
f2:
    ret 12
f3:
    ret 13
f4:
    ret 14
.endproc

.proc @make_pack9 (%rb: retbuf(@Pack9), %a: i64, %b: i8) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @Pack9, %rb, 0
    %p1 = field_ptr @Pack9, %rb, 1
    store.i64 %a, %p0, align 1
    store.i8 %b, %p1, align 1
    ret
.endproc

.proc @test_pack9_no_clobber () : i32, cc "c", nounwind
entry:
    %raw = alloca.ptr 16, align 8
    store.i64 12297829382473034410, %raw, align 8
    %p8 = ptr_add.i64 %raw, 8
    store.i64 8603657889541918976, %p8, align 8
    call @make_pack9(%raw, 72623859790382856, 238)
    %v0 = load.i64 %raw, align 8
    %b0 = cmp_ne.i64 %v0, 72623859790382856
    br %b0, f1, k1
k1:
    %v8 = load.i64 %p8, align 8
    %b1 = cmp_ne.i64 %v8, 8603657889541919214
    br %b1, f2, ok
ok:
    ret 0
f1:
    ret 21
f2:
    ret 22
.endproc

.proc @test_fptoi () : i32, cc "c", nounwind
entry:
    %nan_i = const.i64 9221120237041090560
    %nan = bitcast.f64 %nan_i
    %sn = fptosi.i64 %nan
    %c0 = cmp_ne.i64 %sn, 0
    br %c0, f1, k1
k1:
    %un = fptoui.i64 %nan
    %c1 = cmp_ne.i64 %un, 0
    br %c1, f2, k2
k2:
    %big = const.f64 1e+30
    %ss = fptosi.i64 %big
    %c2 = cmp_ne.i64 %ss, 9223372036854775807
    br %c2, f3, k3
k3:
    %m05 = const.f64 -0.5
    %u0 = fptoui.i64 %m05 [trap]
    %c3 = cmp_ne.i64 %u0, 0
    br %c3, f4, k4
k4:
    %m1285 = const.f64 -128.5
    %s8 = fptosi.i8 %m1285 [trap]
    %s8w = sext.i32 %s8
    %c4 = cmp_ne.i32 %s8w, -128
    br %c4, f5, k5
k5:
    %m327685 = const.f64 -32768.5
    %s16 = fptosi.i16 %m327685 [trap]
    %s16w = sext.i32 %s16
    %c5 = cmp_ne.i32 %s16w, -32768
    br %c5, f6, k6
k6:
    %m2g5 = const.f64 -2147483648.5
    %s32 = fptosi.i32 %m2g5 [trap]
    %c6 = cmp_ne.i32 %s32, -2147483648
    br %c6, f7, ok
ok:
    ret 0
f1:
    ret 31
f2:
    ret 32
f3:
    ret 33
f4:
    ret 34
f5:
    ret 35
f6:
    ret 36
f7:
    ret 37
.endproc

.proc @va_nine_fixed (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, %a7: i64, %a8: i64, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i64 %ap
    %v1 = va_arg.i64 %ap
    va_end %ap
    %s0 = add.i64 %a0, %a8
    %s1 = add.i64 %s0, %v0
    %s2 = add.i64 %s1, %v1
    ret %s2
.endproc

.proc @test_i32_ptr_and_alloca_dyn (%raw_sz: i64) : i32, cc "c", nounwind
entry:
    %c32 = const.i32 2147488308
    %p32 = inttoptr.ptr %c32
    %p64 = ptrtoint.i64 %p32
    %b0 = cmp_ne.i64 %p64, 2147488308
    br %b0, f1, k1
k1:
    %i32v = ptrtoint.i32 %p32
    %b1 = cmp_ne.i32 %i32v, 2147488308
    br %b1, f2, k2
k2:
    %arr = alloca.ptr 32, align 8
    %end = ptr_add.i64 %arr, 16
    store.i64 14627333965257922168, %arr, align 8
    %neg16 = add.i32 0, -16
    %back = ptr_add.i32 %end, %neg16
    %lv = load.i64 %back, align 8
    %b2 = cmp_ne.i64 %lv, 14627333965257922168
    br %b2, f3, k3
k3:
    %sp_save = stacksave
    %sz32 = trunc.i32 %raw_sz
    %dyn = alloca_dyn %sz32, align 4096
    %da = ptrtoint.i64 %dyn
    %dm = and.i64 %da, 4095
    store.i64 3735928559, %dyn, align 8
    %dv = load.i64 %dyn, align 8
    stackrestore %sp_save
    %b3 = cmp_ne.i64 %dm, 0
    br %b3, f4, k4
k4:
    %b4 = cmp_ne.i64 %dv, 3735928559
    br %b4, f5, ok
ok:
    ret 0
f1:
    ret 41
f2:
    ret 42
f3:
    ret 43
f4:
    ret 44
f5:
    ret 45
.endproc

.proc @"a-b" (%x: i64) : i64, cc "c", nounwind
entry:
    %c = cmp_eq.i64 %x, -999999
    br %c, inf1, done
inf1:
    jmp inf2
inf2:
    jmp inf1
done:
    %r = add.i64 %x, 42
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @test_retbuf_narrow()
    %c1 = cmp_ne.i32 %r1, 0
    br %c1, fail1, t2
t2:
    %r2 = call @test_pack9_no_clobber()
    %c2 = cmp_ne.i32 %r2, 0
    br %c2, fail2, t3
t3:
    %r3 = call @test_fptoi()
    %c3 = cmp_ne.i32 %r3, 0
    br %c3, fail3, t4
t4:
    %v100 = const.i64 100
    %v200 = const.i64 200
    %r4 = call @va_nine_fixed(1, 2, 3, 4, 5, 6, 7, 8, 9, %v100, %v200)
    %c4 = cmp_ne.i64 %r4, 310
    br %c4, fail4, t5
t5:
    %r5 = call @test_i32_ptr_and_alloca_dyn(18446462598732841024)
    %c5 = cmp_ne.i32 %r5, 0
    br %c5, fail5, t6
t6:
    %r6 = call @"a-b"(10)
    %c6 = cmp_ne.i64 %r6, 52
    br %c6, fail6, t7
t7:
    %pm = call @malloc(18446744073709551600)
    %pmi = ptrtoint.i64 %pm
    %c7 = cmp_ne.i64 %pmi, 0
    br %c7, fail7, t8
t8:
    %pc = call @calloc(4294967296, 4294967296)
    %pci = ptrtoint.i64 %pc
    %c8 = cmp_ne.i64 %pci, 0
    br %c8, fail8, t9
t9:
    %fp = addr @fmt_pct
    %pr1 = call @printf(%fp)
    %fd = addr @fmt_dbl
    %d12 = const.f64 1000000000000.0
    %pr2 = call @printf(%fd, %d12)
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
fail4:
    ret 4
fail5:
    ret 5
fail6:
    ret 6
fail7:
    ret 7
fail8:
    ret 8
.endproc
