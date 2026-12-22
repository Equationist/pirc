; OPT_LEVEL: -O3
; EXPECT_RET: 0
;
; Phase 7D x86-64-v3 (AVX2 + FMA3 + BMI2) codegen & binary-encoding regression test:
;   1. Non-destructive 3-operand VEX FP/SIMD ops (both inputs stay live, 0 reg copies)
;   2. All 4 FMA3 sign variants: vfmadd / vfmsub / vfnmadd / vfnmsub (scalar + 256b vec)
;   3. 231 accumulator form selection (preserves loop accumulator in place)
;   4. FMA3 & VEX memory-operand folding ([base+disp] and [base+idx*scale+disp])
;   5. `bt` bit-test selection on i32 and i64 bitmasks

.target "x86_64-unknown-linux-gnu"

.proc @vex3_non_destructive (%out: ptr noalias, %a: ptr noalias, %b: ptr noalias) : void, cc "c", noinline
entry:
    %va = load.v4f64 %a, align 32
    %vb = load.v4f64 %b, align 32
    ; Both va and vb stay live across all 4 ops -> true 3-op VEX needs 0 vmovapd copies
    %s0 = fadd.v4f64 %va, %vb
    %s1 = fsub.v4f64 %va, %vb
    %s2 = fmul.v4f64 %va, %vb
    %s3 = fdiv.v4f64 %va, %vb
    %p1 = ptr_add.i64 %out, 32
    %p2 = ptr_add.i64 %out, 64
    %p3 = ptr_add.i64 %out, 96
    store.v4f64 %s0, %out, align 32
    store.v4f64 %s1, %p1, align 32
    store.v4f64 %s2, %p2, align 32
    store.v4f64 %s3, %p3, align 32
    ret
.endproc

.proc @fma3_all4_scalar (%a: f64, %b: f64, %c: f64, %out: ptr noalias) : void, cc "c", noinline
entry:
    %nc  = fneg.f64 %c
    %na  = fneg.f64 %a
    %nc2 = fneg.f64 %c
    %na2 = fneg.f64 %a
    ; 0: vfmadd  a*b + c
    %r0 = fma.f64 %a, %b, %c
    ; 1: vfmsub  a*b - c
    %r1 = fma.f64 %a, %b, %nc
    ; 2: vfnmadd -(a*b) + c
    %r2 = fma.f64 %na, %b, %c
    ; 3: vfnmsub -(a*b) - c
    %r3 = fma.f64 %na2, %b, %nc2
    %p1 = ptr_add.i64 %out, 8
    %p2 = ptr_add.i64 %out, 16
    %p3 = ptr_add.i64 %out, 24
    store.f64 %r0, %out, align 8
    store.f64 %r1, %p1, align 8
    store.f64 %r2, %p2, align 8
    store.f64 %r3, %p3, align 8
    ret
.endproc

.proc @fma3_all4_vec256 (%pa: ptr noalias, %pb: ptr noalias, %pc: ptr noalias, %out: ptr noalias) : void, cc "c", noinline
entry:
    %va = load.v4f64 %pa, align 32
    %vb = load.v4f64 %pb, align 32
    %vc = load.v4f64 %pc, align 32
    %nc  = fneg.v4f64 %vc
    %na  = fneg.v4f64 %va
    %nc2 = fneg.v4f64 %vc
    %na2 = fneg.v4f64 %va
    %r0 = fma.v4f64 %va, %vb, %vc
    %r1 = fma.v4f64 %va, %vb, %nc
    %r2 = fma.v4f64 %na, %vb, %vc
    %r3 = fma.v4f64 %na2, %vb, %nc2
    %p1 = ptr_add.i64 %out, 32
    %p2 = ptr_add.i64 %out, 64
    %p3 = ptr_add.i64 %out, 96
    store.v4f64 %r0, %out, align 32
    store.v4f64 %r1, %p1, align 32
    store.v4f64 %r2, %p2, align 32
    store.v4f64 %r3, %p3, align 32
    ret
.endproc

; Mirrors f77_slatec dcsevl_ Clenshaw recurrence -> vfmsub231sd + indexed mem-fold
.proc @fma3_231_and_memfold (%x: f64, %cs: ptr noalias, %n: i64) : f64, cc "c", noinline
entry:
    jmp loop(0, 0.0, 0.0)
loop (%i: i64, %b0: f64, %b1: f64):
    %c = cmp_lt_s.i64 %i, %n
    br %c, body, done
body:
    %off = shl.i64 %i, 3
    %p   = ptr_add.i64 %cs, %off [inbounds]
    %ci  = load.f64 %p, align 8
    %nb1 = fneg.f64 %b1
    %t   = fma.f64 %x, %b0, %nb1
    %nb0 = fadd.f64 %t, %ci
    %ni  = add.i64 %i, 1
    jmp loop(%ni, %nb0, %b0)
done:
    ret %b0
.endproc

; Vector 231 accumulator + indexed memory-operand folding (vfmadd231pd ymm, ymm, [r+r*8])
.proc @fma3_vec_memfold (%a: ptr noalias, %b: ptr noalias, %n: i64) : f64, cc "c", noinline
entry:
    %z = splat.v4f64 0.0
    jmp loop(0, %z)
loop (%i: i64, %acc: v4f64):
    %c = cmp_lt_s.i64 %i, %n
    br %c, body, done
body:
    %off = shl.i64 %i, 5
    %pa  = ptr_add.i64 %a, %off [inbounds]
    %pb  = ptr_add.i64 %b, %off [inbounds]
    %va  = load.v4f64 %pa, align 32
    %vb  = load.v4f64 %pb, align 32
    %nacc = fma.v4f64 %va, %vb, %acc
    %ni  = add.i64 %i, 1
    jmp loop(%ni, %nacc)
done:
    %e0 = extract.v4f64 %acc, 0
    %e1 = extract.v4f64 %acc, 1
    %e2 = extract.v4f64 %acc, 2
    %e3 = extract.v4f64 %acc, 3
    %s01 = fadd.f64 %e0, %e1
    %s23 = fadd.f64 %e2, %e3
    %tot = fadd.f64 %s01, %s23
    ret %tot
.endproc

; `bt` bit-test selection on i32 and i64
.proc @bt_test_i32 (%idx: i32) : i32, cc "c", noinline
entry:
    %sh  = shr.i32 0x0000FC60, %idx
    %bit = and.i32 %sh, 1
    %nz  = cmp_ne.i32 %bit, 0
    br %nz, hit, miss
hit:
    ret 1
miss:
    ret 0
.endproc

.proc @bt_test_i64 (%idx: i64) : i32, cc "c", noinline
entry:
    %one = shl.i64 1, %idx
    %m   = and.i64 %one, 0x0000000100002600
    %nz  = cmp_ne.i64 %m, 0
    br %nz, hit, miss
hit:
    ret 1
miss:
    ret 0
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; 1. vex3_non_destructive: a={8,12,16,20}, b={2,4,4,5}
    %va_buf = alloca.ptr 32, align 32
    %vb_buf = alloca.ptr 32, align 32
    %vc_buf = alloca.ptr 32, align 32
    %vo_buf = alloca.ptr 128, align 32
    store.f64 8.0,  %va_buf, align 8
    %va1 = ptr_add.i64 %va_buf, 8
    store.f64 12.0, %va1, align 8
    %va2 = ptr_add.i64 %va_buf, 16
    store.f64 16.0, %va2, align 8
    %va3 = ptr_add.i64 %va_buf, 24
    store.f64 20.0, %va3, align 8

    store.f64 2.0, %vb_buf, align 8
    %vb1 = ptr_add.i64 %vb_buf, 8
    store.f64 4.0, %vb1, align 8
    %vb2 = ptr_add.i64 %vb_buf, 16
    store.f64 4.0, %vb2, align 8
    %vb3 = ptr_add.i64 %vb_buf, 24
    store.f64 5.0, %vb3, align 8

    store.f64 1.0, %vc_buf, align 8
    %vc1 = ptr_add.i64 %vc_buf, 8
    store.f64 2.0, %vc1, align 8
    %vc2 = ptr_add.i64 %vc_buf, 16
    store.f64 3.0, %vc2, align 8
    %vc3 = ptr_add.i64 %vc_buf, 24
    store.f64 4.0, %vc3, align 8

    call @vex3_non_destructive(%vo_buf, %va_buf, %vb_buf)
    ; s0[0]=10, s1[1]=8, s2[2]=64, s3[3]=4 -> sum = 86
    %x0 = load.f64 %vo_buf, align 8
    %px1 = ptr_add.i64 %vo_buf, 40
    %x1 = load.f64 %px1, align 8
    %px2 = ptr_add.i64 %vo_buf, 80
    %x2 = load.f64 %px2, align 8
    %px3 = ptr_add.i64 %vo_buf, 120
    %x3 = load.f64 %px3, align 8
    %xs01 = fadd.f64 %x0, %x1
    %xs23 = fadd.f64 %x2, %x3
    %xtot = fadd.f64 %xs01, %xs23
    %xi   = fptosi.i32 %xtot
    %ok1  = cmp_eq.i32 %xi, 86
    br %ok1, test_fma_s, fail1

test_fma_s:
    ; 2. fma3_all4_scalar(3.0, 5.0, 2.0): r0=17, r1=13, r2=-13, r3=-17
    %fo = alloca.ptr 32, align 8
    call @fma3_all4_scalar(3.0, 5.0, 2.0, %fo)
    %f0 = load.f64 %fo, align 8
    %pf1 = ptr_add.i64 %fo, 8
    %f1 = load.f64 %pf1, align 8
    %pf2 = ptr_add.i64 %fo, 16
    %f2 = load.f64 %pf2, align 8
    %pf3 = ptr_add.i64 %fo, 24
    %f3 = load.f64 %pf3, align 8
    %i0 = fptosi.i32 %f0
    %i1 = fptosi.i32 %f1
    %i2 = fptosi.i32 %f2
    %i3 = fptosi.i32 %f3
    %c0 = cmp_eq.i32 %i0, 17
    %c1 = cmp_eq.i32 %i1, 13
    %c2 = cmp_eq.i32 %i2, -13
    %c3 = cmp_eq.i32 %i3, -17
    %a01 = and.i8 %c0, %c1
    %a23 = and.i8 %c2, %c3
    %ok2 = and.i8 %a01, %a23
    br %ok2, test_fma_v, fail2

test_fma_v:
    ; 3. fma3_all4_vec256: lane0 (8*2 +/- 1) => 17, 15, -15, -17
    call @fma3_all4_vec256(%va_buf, %vb_buf, %vc_buf, %vo_buf)
    %v0 = load.f64 %vo_buf, align 8
    %pv1 = ptr_add.i64 %vo_buf, 32
    %v1 = load.f64 %pv1, align 8
    %pv2 = ptr_add.i64 %vo_buf, 64
    %v2 = load.f64 %pv2, align 8
    %pv3 = ptr_add.i64 %vo_buf, 96
    %v3 = load.f64 %pv3, align 8
    %vi0 = fptosi.i32 %v0
    %vi1 = fptosi.i32 %v1
    %vi2 = fptosi.i32 %v2
    %vi3 = fptosi.i32 %v3
    %vcmp0 = cmp_eq.i32 %vi0, 17
    %vcmp1 = cmp_eq.i32 %vi1, 15
    %vcmp2 = cmp_eq.i32 %vi2, -15
    %vcmp3 = cmp_eq.i32 %vi3, -17
    %va01 = and.i8 %vcmp0, %vcmp1
    %va23 = and.i8 %vcmp2, %vcmp3
    %ok3  = and.i8 %va01, %va23
    br %ok3, test_231, fail3

test_231:
    ; 4. fma3_231_and_memfold(2.0, {1,2,3,4}, 4):
    ; i=0: b0=1, b1=0; i=1: b0=4, b1=1; i=2: b0=10, b1=4; i=3: b0=20, b1=10
    %r231 = call @fma3_231_and_memfold(2.0, %vc_buf, 4)
    %ri231 = fptosi.i32 %r231
    %ok4 = cmp_eq.i32 %ri231, 20
    br %ok4, test_vmf, fail4

test_vmf:
    ; 5. fma3_vec_memfold(a, b, 1) = 8*2 + 12*4 + 16*4 + 20*5 = 16+48+64+100 = 228
    %rvm = call @fma3_vec_memfold(%va_buf, %vb_buf, 1)
    %rivm = fptosi.i32 %rvm
    %ok5 = cmp_eq.i32 %rivm, 228
    br %ok5, test_bt, fail5

test_bt:
    ; 6. bt_test_i32(0xFC60 bits: 5,6,10,11,12,13,14,15) & bt_test_i64(bits 9,10,13,32)
    %b0 = call @bt_test_i32(5)
    %b1 = call @bt_test_i32(15)
    %b2 = call @bt_test_i32(7)
    %b3 = call @bt_test_i64(32)
    %b4 = call @bt_test_i64(9)
    %b5 = call @bt_test_i64(11)
    %bs1 = add.i32 %b0, %b1
    %bs2 = add.i32 %b3, %b4
    %bs3 = add.i32 %bs1, %bs2
    %bs4 = sub.i32 %bs3, %b2
    %bs5 = sub.i32 %bs4, %b5
    %ok6 = cmp_eq.i32 %bs5, 4
    br %ok6, pass, fail6

pass:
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
.endproc
