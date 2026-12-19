; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: shuffle.v4f32
; EXPECT_LIR_CONTAINS: shuffle.v2f64
; EXPECT_LIR_CONTAINS: fma.v2f64
; Regression test covering:
;   1. Stride-2 interleaved loop vectorization (iv+=1 with 2*iv+delta -> uzp1/uzp2 + zip1/zip2)
;   2. Stride-2 interleaved loop vectorization on f64 (iv+=2 -> v2f64 deinterleave/interleave)
;   3. 1-based Fortran reduction loop vectorization (ptr_add(ptr_add(base, (iv+1)*8), -8))
;   4. Dual lockstep IV (i64 trip counter + i32 start index) store & reduction vectorization
;   5. Balanced tree reassociation of serial [fast] FP reduction chains

.target "aarch64-apple-darwin"

.type @ArrF32, array, 20, f32
.type @ArrF64, array, 18, f64

.data @cf_in, @ArrF32
    .f32 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0
    .f32 9.0, 10.0, 11.0, 12.0, 13.0, 14.0, 15.0, 16.0
    .f32 17.0, 18.0, 19.0, 20.0
.enddata

.data @cf_out, @ArrF32
    .zero 80
.enddata

.data @cd_in, @ArrF64
    .f64 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0
    .f64 10.0, 11.0, 12.0, 13.0, 14.0, 15.0, 16.0, 17.0, 18.0
.enddata

.data @cd_out, @ArrF64
    .zero 144
.enddata

; 1. F77 passf4-style stride-2 complex scale+swap:
;    iv = 0..n-1, I = 2 + 2*iv, loads (I-1, I) via -8/-4 byte offsets -> v4f32 uzp/zip.
.proc @cpx_f32_s2 (%src: ptr noalias, %dst: ptr noalias, %n: i32) : void, cc "c", noinline
entry:
    jmp hdr(0)
hdr(%k: i32):
    %c = cmp_lt_s.i32 %k, %n
    br %c, body, done
body:
    %k2 = shl.i32 %k, 1
    %i = add.i32 %k2, 2
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2
    %sp = ptr_add.i64 %src, %off
    %sp_im = ptr_add.i64 %sp, -4
    %sp_re = ptr_add.i64 %sp, -8
    %im = load.f32 %sp_im, align 4
    %re = load.f32 %sp_re, align 4
    %ore = fsub.f32 %re, %im [fast]
    %oim = fadd.f32 %re, %im [fast]
    %dp = ptr_add.i64 %dst, %off
    %dp_re = ptr_add.i64 %dp, -8
    %dp_im = ptr_add.i64 %dp, -4
    store.f32 %ore, %dp_re, align 4
    store.f32 %oim, %dp_im, align 4
    %nk = add.i32 %k, 1
    jmp hdr(%nk)
done:
    ret
.endproc

; 2. C-style iv += 2 stride-2 complex pair loop on f64 -> v2f64 uzp/zip.
.proc @cpx_f64_step2 (%src: ptr noalias, %dst: ptr noalias, %n2: i64) : void, cc "c", noinline
entry:
    jmp hdr(0)
hdr(%i: i64):
    %c = cmp_lt_s.i64 %i, %n2
    br %c, body, done
body:
    %off = shl.i64 %i, 3
    %sp0 = ptr_add.i64 %src, %off
    %sp1 = ptr_add.i64 %sp0, 8
    %re = load.f64 %sp0, align 8
    %im = load.f64 %sp1, align 8
    %ore = fadd.f64 %re, %im [fast]
    %oim = fsub.f64 %im, %re [fast]
    %dp0 = ptr_add.i64 %dst, %off
    %dp1 = ptr_add.i64 %dp0, 8
    store.f64 %ore, %dp0, align 8
    store.f64 %oim, %dp1, align 8
    %ni = add.i64 %i, 2
    jmp hdr(%ni)
done:
    ret
.endproc

; 3. 1-based Fortran reduction loop: sum += a[iv] * a[iv] via (iv+1)*8 - 8.
.proc @f77_norm1 (%a: ptr noalias, %n: i32) : f64, cc "c", noinline
entry:
    jmp hdr(0, 0.0)
hdr(%i: i32, %acc: f64):
    %c = cmp_lt_s.i32 %i, %n
    br %c, body, done
body:
    %i1 = add.i32 %i, 1
    %e = sext.i64 %i1
    %off = shl.i64 %e, 3
    %p1 = ptr_add.i64 %a, %off
    %p0 = ptr_add.i64 %p1, -8
    %v = load.f64 %p0, align 8
    %sq = fmul.f64 %v, %v [fast]
    %na = fadd.f64 %acc, %sq [fast]
    jmp hdr(%i1, %na)
done:
    ret %acc
.endproc

; 4. Dual lockstep IV (qrfac-style DO I = J, M): reduction + axpy store.
.proc @f77_dual_iv_dot (%a: ptr noalias, %b: ptr noalias, %start: i32, %cnt: i64) : f64, cc "c", noinline
entry:
    jmp hdr(0, %start, 0.0)
hdr(%t: i64, %idx: i32, %acc: f64):
    %c = cmp_lt_s.i64 %t, %cnt
    br %c, body, done
body:
    %e = sext.i64 %idx
    %off = shl.i64 %e, 3
    %pa = ptr_add.i64 %a, %off
    %pa0 = ptr_add.i64 %pa, -8
    %va = load.f64 %pa0, align 8
    %pb = ptr_add.i64 %b, %off
    %pb0 = ptr_add.i64 %pb, -8
    %vb = load.f64 %pb0, align 8
    %p = fmul.f64 %va, %vb [fast]
    %na = fadd.f64 %acc, %p [fast]
    %nidx = add.i32 %idx, 1
    %nt = add.i64 %t, 1
    jmp hdr(%nt, %nidx, %na)
done:
    ret %acc
.endproc

.proc @f77_dual_iv_axpy (%x: ptr noalias, %y: ptr noalias, %alpha: f64, %start: i32, %cnt: i64) : void, cc "c", noinline
entry:
    jmp hdr(0, %start)
hdr(%t: i64, %idx: i32):
    %c = cmp_lt_s.i64 %t, %cnt
    br %c, body, done
body:
    %e = sext.i64 %idx
    %off = shl.i64 %e, 3
    %px = ptr_add.i64 %x, %off
    %px0 = ptr_add.i64 %px, -8
    %vx = load.f64 %px0, align 8
    %py = ptr_add.i64 %y, %off
    %py0 = ptr_add.i64 %py, -8
    %vy = load.f64 %py0, align 8
    %pr = fmul.f64 %alpha, %vx [fast]
    %nv = fadd.f64 %vy, %pr [fast]
    store.f64 %nv, %py0, align 8
    %nidx = add.i32 %idx, 1
    %nt = add.i64 %t, 1
    jmp hdr(%nt, %nidx)
done:
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %fi = addr @cf_in
    %fo = addr @cf_out
    call @cpx_f32_s2(%fi, %fo, 10)
    ; Check complex pair 0: (1-2=-1, 1+2=3) and tail pair 9: (19-20=-1, 19+20=39)
    %r0 = load.f32 %fo, align 4
    %p1 = ptr_add.i64 %fo, 4
    %i0 = load.f32 %p1, align 4
    %p18 = ptr_add.i64 %fo, 72
    %r9 = load.f32 %p18, align 4
    %p19 = ptr_add.i64 %fo, 76
    %i9 = load.f32 %p19, align 4
    %s1 = fadd.f32 %r0, %i0
    %s2 = fadd.f32 %r9, %i9
    %sf = fadd.f32 %s1, %s2
    ; Expected sf = (-1 + 3) + (-1 + 39) = 40.0
    %sf_i = fptosi.i32 %sf
    %ok1 = cmp_eq.i32 %sf_i, 40
    br %ok1, chk2, fail1

chk2:
    %di = addr @cd_in
    %do_ = addr @cd_out
    call @cpx_f64_step2(%di, %do_, 18)
    ; Pair 0: (1+2=3, 2-1=1), Pair 8 (tail): (17+18=35, 18-17=1) -> sum = 40
    %dr0 = load.f64 %do_, align 8
    %dp1 = ptr_add.i64 %do_, 8
    %di0 = load.f64 %dp1, align 8
    %dp16 = ptr_add.i64 %do_, 128
    %dr8 = load.f64 %dp16, align 8
    %dp17 = ptr_add.i64 %do_, 136
    %di8 = load.f64 %dp17, align 8
    %ds1 = fadd.f64 %dr0, %di0
    %ds2 = fadd.f64 %dr8, %di8
    %ds = fadd.f64 %ds1, %ds2
    %ds_i = fptosi.i32 %ds
    %ok2 = cmp_eq.i32 %ds_i, 40
    br %ok2, chk3, fail2

chk3:
    ; sum_{k=1..18} k^2 = 18*19*37/6 = 2109
    %nrm = call @f77_norm1(%di, 18)
    %nrm_i = fptosi.i32 %nrm
    %ok3 = cmp_eq.i32 %nrm_i, 2109
    br %ok3, chk4, fail3

chk4:
    ; dual_iv_dot(cd_in, cd_in, start=3, cnt=14) = sum_{k=3..16} k^2 = 1496 - 5 = 1491
    %dd = call @f77_dual_iv_dot(%di, %di, 3, 14)
    %dd_i = fptosi.i32 %dd
    %ok4 = cmp_eq.i32 %dd_i, 1491
    br %ok4, chk5, fail4

chk5:
    ; dual_iv_axpy(cd_in, cd_out, 2.0, start=3, cnt=14): cd_out[2] (1-based idx 3) was 3+4=7, +2*3=13
    call @f77_dual_iv_axpy(%di, %do_, 2.0, 3, 14)
    %ap2 = ptr_add.i64 %do_, 16
    %av2 = load.f64 %ap2, align 8
    %av2_i = fptosi.i32 %av2
    %ok5 = cmp_eq.i32 %av2_i, 13
    br %ok5, pass, fail5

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
pass:
    ret 0
.endproc
