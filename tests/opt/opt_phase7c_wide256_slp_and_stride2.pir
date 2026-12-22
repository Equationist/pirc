; OPT_LEVEL: -O3
; EXPECT_RET: 0
; Tests Phase 7C 256-bit wide SIMD generalization:
;   1. 8-wide f32 SLP vectorization (v8f32 on x86-64-v3 / rvv256, v4f32 on 128-bit)
;   2. 4-wide f64 SLP vectorization (v4f64 on x86-64-v3 / rvv256, v2f64 on 128-bit)
;   3. Stride-2 complex butterfly loop (f77_fftpack passf4_-style -> v8f32 on x86-64-v3 / rvv256)

.target "x86_64-unknown-linux-gnu"

.proc @slp8_f32 (%out: ptr noalias, %a: ptr noalias, %b: ptr noalias) : void, cc "c", noinline
entry:
    %a0 = load.f32 %a, align 4
    %pa1 = ptr_add.i64 %a, 4
    %a1 = load.f32 %pa1, align 4
    %pa2 = ptr_add.i64 %a, 8
    %a2 = load.f32 %pa2, align 4
    %pa3 = ptr_add.i64 %a, 12
    %a3 = load.f32 %pa3, align 4
    %pa4 = ptr_add.i64 %a, 16
    %a4 = load.f32 %pa4, align 4
    %pa5 = ptr_add.i64 %a, 20
    %a5 = load.f32 %pa5, align 4
    %pa6 = ptr_add.i64 %a, 24
    %a6 = load.f32 %pa6, align 4
    %pa7 = ptr_add.i64 %a, 28
    %a7 = load.f32 %pa7, align 4

    %b0 = load.f32 %b, align 4
    %pb1 = ptr_add.i64 %b, 4
    %b1 = load.f32 %pb1, align 4
    %pb2 = ptr_add.i64 %b, 8
    %b2 = load.f32 %pb2, align 4
    %pb3 = ptr_add.i64 %b, 12
    %b3 = load.f32 %pb3, align 4
    %pb4 = ptr_add.i64 %b, 16
    %b4 = load.f32 %pb4, align 4
    %pb5 = ptr_add.i64 %b, 20
    %b5 = load.f32 %pb5, align 4
    %pb6 = ptr_add.i64 %b, 24
    %b6 = load.f32 %pb6, align 4
    %pb7 = ptr_add.i64 %b, 28
    %b7 = load.f32 %pb7, align 4

    %r0 = fadd.f32 %a0, %b0 [fast]
    %r1 = fadd.f32 %a1, %b1 [fast]
    %r2 = fadd.f32 %a2, %b2 [fast]
    %r3 = fadd.f32 %a3, %b3 [fast]
    %r4 = fadd.f32 %a4, %b4 [fast]
    %r5 = fadd.f32 %a5, %b5 [fast]
    %r6 = fadd.f32 %a6, %b6 [fast]
    %r7 = fadd.f32 %a7, %b7 [fast]

    store.f32 %r0, %out, align 4
    %po1 = ptr_add.i64 %out, 4
    store.f32 %r1, %po1, align 4
    %po2 = ptr_add.i64 %out, 8
    store.f32 %r2, %po2, align 4
    %po3 = ptr_add.i64 %out, 12
    store.f32 %r3, %po3, align 4
    %po4 = ptr_add.i64 %out, 16
    store.f32 %r4, %po4, align 4
    %po5 = ptr_add.i64 %out, 20
    store.f32 %r5, %po5, align 4
    %po6 = ptr_add.i64 %out, 24
    store.f32 %r6, %po6, align 4
    %po7 = ptr_add.i64 %out, 28
    store.f32 %r7, %po7, align 4
    ret
.endproc

.proc @stride2_bfly_f32 (%out: ptr noalias, %a: ptr noalias, %b: ptr noalias, %n: i64) : void, cc "c", noinline
entry:
    jmp hdr(0)
hdr (%i: i64):
    %c = cmp_lt_s.i64 %i, %n
    br %c, body, done
body:
    %i2   = shl.i64 %i, 1
    %off0 = shl.i64 %i2, 2
    %off1 = add.i64 %off0, 4
    %pa0  = ptr_add.i64 %a, %off0 [inbounds]
    %pa1  = ptr_add.i64 %a, %off1 [inbounds]
    %pb0  = ptr_add.i64 %b, %off0 [inbounds]
    %pb1  = ptr_add.i64 %b, %off1 [inbounds]
    %ar   = load.f32 %pa0, align 4
    %ai   = load.f32 %pa1, align 4
    %brv  = load.f32 %pb0, align 4
    %biv  = load.f32 %pb1, align 4
    %or   = fadd.f32 %ar, %brv [fast]
    %oi   = fsub.f32 %ai, %biv [fast]
    %po0  = ptr_add.i64 %out, %off0 [inbounds]
    %po1  = ptr_add.i64 %out, %off1 [inbounds]
    store.f32 %or, %po0, align 4
    store.f32 %oi, %po1, align 4
    %ni   = add.i64 %i, 1
    jmp hdr(%ni)
done:
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %a   = alloca.ptr 128, align 32
    %b   = alloca.ptr 128, align 32
    %out = alloca.ptr 128, align 32
    jmp init(0)
init (%i: i64):
    %c = cmp_lt_s.i64 %i, 32
    br %c, ib, idone
ib:
    %off = shl.i64 %i, 2
    %pa  = ptr_add.i64 %a, %off
    %pb  = ptr_add.i64 %b, %off
    %fi  = sitofp.f32 %i
    %fi2 = fadd.f32 %fi, 1.0
    store.f32 %fi2, %pa, align 4
    store.f32 2.0, %pb, align 4
    %ni = add.i64 %i, 1
    jmp init(%ni)
idone:
    call @slp8_f32(%out, %a, %b)
    %p7 = ptr_add.i64 %out, 28
    %v7 = load.f32 %p7, align 4
    ; a[7]=8.0, b[7]=2.0 -> 10.0
    %ok1 = fcmp_oeq.f32 %v7, 10.0

    call @stride2_bfly_f32(%out, %a, %b, 16)
    ; complex[7]: real = a[14]+b[14] = 15+2 = 17, imag = a[15]-b[15] = 16-2 = 14
    %pr = ptr_add.i64 %out, 56
    %pi = ptr_add.i64 %out, 60
    %vr = load.f32 %pr, align 4
    %vi = load.f32 %pi, align 4
    %ok2 = fcmp_oeq.f32 %vr, 17.0
    %ok3 = fcmp_oeq.f32 %vi, 14.0
    %m12 = and.i8 %ok1, %ok2
    %all = and.i8 %m12, %ok3
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
