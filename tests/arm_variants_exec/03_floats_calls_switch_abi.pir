; ARM Variants Exec Test 03: floats (f32/f64 hard & soft), indirect calls, switch tables, structs byval/retbuf, varargs

.type @Small4, struct
    .field i8
    .field i8
    .field i16
.endtype

.type @Big20, struct
    .field i32
    .field i32
    .field i32
    .field i32
    .field i32
.endtype

.sig @bin32 (%a: i32, %b: i32) : i32, cc "c"

.proc @op_add (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %r = add.i32 %a, %b
    ret %r
.endproc

.proc @op_sub (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %r = sub.i32 %a, %b
    ret %r
.endproc

.proc @op_mul (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %r = mul.i32 %a, %b
    ret %r
.endproc

.proc @op_xor (%a: i32, %b: i32) : i32, cc "c", nounwind
entry:
    %r = xor.i32 %a, %b
    ret %r
.endproc

.proc @test_indirect (%idx: i32, %a: i32, %b: i32) : i32, nounwind
entry:
    %f0 = addr @op_add
    %f1 = addr @op_sub
    %f2 = addr @op_mul
    %f3 = addr @op_xor
    %r0 = call_indirect @bin32, %f0(%a, %b)
    %r1 = call_indirect @bin32, %f1(%a, %b)
    %r2 = call_indirect @bin32, %f2(%a, %b)
    %r3 = call_indirect @bin32, %f3(%a, %b)
    ; Also select a function pointer dynamically so it cannot be devirtualized
    %sel0 = cmp_eq.i32 %idx, 0
    %p01 = select.ptr %sel0, %f0, %f1
    %sel2 = cmp_eq.i32 %idx, 2
    %p23 = select.ptr %sel2, %f2, %f3
    %lo = cmp_lt_s.i32 %idx, 2
    %fp = select.ptr %lo, %p01, %p23
    %rd = call_indirect @bin32, %fp(%r0, %r1)
    %s1 = add.i32 %r0, %r1
    %s2 = add.i32 %s1, %r2
    %s3 = xor.i32 %s2, %r3
    %s4 = add.i32 %s3, %rd
    ret %s4
.endproc

.proc @test_switch (%k: i32) : i32, nounwind
entry:
    switch.i32 %k, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
        .case 6, c6
        .case 7, c7
        .case 8, c8
        .case 9, c9
    .endswitch
c0:
    ret 101
c1:
    ret 203
c2:
    ret 307
c3:
    ret 409
c4:
    ret 503
c5:
    ret 601
c6:
    ret 701
c7:
    ret 809
c8:
    ret 907
c9:
    ret 1009
def:
    ret -17
.endproc

.proc @fp_helper (%a: f32, %b: f64) : f64, cc "c", nounwind
entry:
    %a64 = fpext.f64 %a
    %sum = fadd.f64 %a64, %b
    %prd = fmul.f64 %sum, 1.5
    ret %prd
.endproc

.proc @test_floats () : i32, nounwind
entry:
    %i1 = const.i32 -42
    %u1 = const.i32 250
    %f1 = sitofp.f32 %i1
    %f2 = uitofp.f32 %u1
    %fa = fadd.f32 %f1, %f2
    %fs = fsub.f32 %fa, 8.0
    %fm = fmul.f32 %fs, 0.5
    %fd = fdiv.f32 %fm, 4.0
    %fn = fneg.f32 %fd
    %fabs = fabs.f32 %fn
    %ri = fptosi.i32 %fabs
    ; (-42 + 250 - 8) * 0.5 / 4.0 = 25.0
    %ok1 = cmp_eq.i32 %ri, 25
    br %ok1, d_part, fail(1)
d_part:
    %d1 = sitofp.f64 -100
    %d2 = call @fp_helper(%fabs, %d1)
    ; (25.0 + -100.0) * 1.5 = -112.5
    %d3 = fdiv.f64 %d2, -2.5
    ; -112.5 / -2.5 = 45.0
    %di = fptosi.i32 %d3
    %ok2 = cmp_eq.i32 %di, 45
    br %ok2, cmp_part, fail(2)
cmp_part:
    %lt = fcmp_olt.f64 %d2, %d3
    br %lt, cvt_part, fail(3)
cvt_part:
    %f_tr = fptrunc.f32 %d3
    %u_res = fptoui.i32 %f_tr
    %ok3 = cmp_eq.i32 %u_res, 45
    br %ok3, ok, fail(4)
ok:
    ret 0
fail (%c: i32):
    ret %c
.endproc

.proc @make_small4 (%out: retbuf(@Small4), %a: i8, %b: i8, %c: i16) : void, cc "c", nounwind
entry:
    %p0 = ptr_add.i32 %out, 0
    %p1 = ptr_add.i32 %out, 1
    %p2 = ptr_add.i32 %out, 2
    store.i8 %a, %p0, align 1
    store.i8 %b, %p1, align 1
    store.i16 %c, %p2, align 2
    ret
.endproc

.proc @make_big20 (%out: retbuf(@Big20), %base: i32) : void, cc "c", nounwind
entry:
    %p0 = ptr_add.i32 %out, 0
    %p1 = ptr_add.i32 %out, 4
    %p2 = ptr_add.i32 %out, 8
    %p3 = ptr_add.i32 %out, 12
    %p4 = ptr_add.i32 %out, 16
    %v1 = add.i32 %base, 10
    %v2 = add.i32 %base, 20
    %v3 = add.i32 %base, 30
    %v4 = add.i32 %base, 40
    store.i32 %base, %p0, align 4
    store.i32 %v1, %p1, align 4
    store.i32 %v2, %p2, align 4
    store.i32 %v3, %p3, align 4
    store.i32 %v4, %p4, align 4
    ret
.endproc

.proc @sum_big20 (%k: i32, %s: byval(@Big20)) : i32, cc "c", nounwind
entry:
    %p0 = ptr_add.i32 %s, 0
    %p1 = ptr_add.i32 %s, 4
    %p2 = ptr_add.i32 %s, 8
    %p3 = ptr_add.i32 %s, 12
    %p4 = ptr_add.i32 %s, 16
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %v4 = load.i32 %p4, align 4
    %a1 = add.i32 %v0, %v1
    %a2 = add.i32 %a1, %v2
    %a3 = add.i32 %a2, %v3
    %a4 = add.i32 %a3, %v4
    %a5 = add.i32 %a4, %k
    ret %a5
.endproc

.proc @va_sum (%tag: i32, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca.ptr 4, align 4
    va_start %ap
    %a = va_arg.i32 %ap
    %d = va_arg.f64 %ap
    %b = va_arg.i64 %ap
    %c = va_arg.i32 %ap
    va_end %ap
    %di = fptosi.i32 %d
    %bi = trunc.i32 %b
    %s1 = add.i32 %tag, %a
    %s2 = add.i32 %s1, %di
    %s3 = add.i32 %s2, %bi
    %s4 = add.i32 %s3, %c
    ret %s4
.endproc

.proc export @main () : i32, cc "c"
entry:
    %rf = call @test_floats()
    %okf = cmp_eq.i32 %rf, 0
    br %okf, s_abi, fail(%rf)
s_abi:
    %s4 = alloca @Small4, align 2
    call @make_small4(%s4, 12, -5, 1000)
    %sp0 = ptr_add.i32 %s4, 0
    %sp1 = ptr_add.i32 %s4, 1
    %sp2 = ptr_add.i32 %s4, 2
    %b0 = load.i8 %sp0, align 1
    %b1 = load.i8 %sp1, align 1
    %h2 = load.i16 %sp2, align 2
    %sb0 = sext.i32 %b0
    %sb1 = sext.i32 %b1
    %sh2 = sext.i32 %h2
    %s4sum1 = add.i32 %sb0, %sb1
    %s4sum = add.i32 %s4sum1, %sh2
    %oks4 = cmp_eq.i32 %s4sum, 1007
    br %oks4, s_big, fail(10)
s_big:
    %big = alloca @Big20, align 4
    call @make_big20(%big, 100)
    %bsum = call @sum_big20(7, %big)
    ; 100+110+120+130+140 + 7 = 607
    %okbig = cmp_eq.i32 %bsum, 607
    br %okbig, s_va, fail(11)
s_va:
    %ava = const.i32 20
    %dva = const.f64 33.0
    %bva = const.i64 1000
    %cva = const.i32 4
    %vs = call @va_sum(1, %ava, %dva, %bva, %cva)
    ; 1 + 20 + 33 + 1000 + 4 = 1058
    %okva = cmp_eq.i32 %vs, 1058
    br %okva, s_ind, fail(12)
s_ind:
    %i0 = call @test_indirect(0, 50, 17)
    %i1 = call @test_indirect(1, 50, 17)
    %i2 = call @test_indirect(2, 50, 17)
    %i3 = call @test_indirect(3, 50, 17)
    %sw0 = call @test_switch(0)
    %sw5 = call @test_switch(5)
    %sw9 = call @test_switch(9)
    %swd = call @test_switch(42)
    %t1 = xor.i32 %i0, %i1
    %t2 = xor.i32 %t1, %i2
    %t3 = xor.i32 %t2, %i3
    %t4 = add.i32 %t3, %sw0
    %t5 = add.i32 %t4, %sw5
    %t6 = add.i32 %t5, %sw9
    %t7 = add.i32 %t6, %swd
    %out = and.i32 %t7, 127
    ret %out
fail (%c: i32):
    ret %c
.endproc
