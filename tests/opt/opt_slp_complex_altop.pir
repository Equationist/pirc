; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: fma.v2f64
; EXPECT_LIR_CONTAINS: shuffle.v2f64
; EXPECT_LIR_CONTAINS: fma.v2f32
; EXPECT_RET: 0
; Tests alternating fadd/fsub and partial-fneg complex butterfly SLP vectorization
; (both v2f64 complex multiply/addsub and v2f32 FMA complex butterfly).

.target "aarch64-apple-darwin"

.proc @cpx_mul_f64 (%out: ptr noalias, %a: ptr noalias, %b: ptr noalias) : void, cc "c", noinline
entry:
    %a1 = ptr_add.i64 %a, 8
    %b1 = ptr_add.i64 %b, 8
    %o1 = ptr_add.i64 %out, 8
    %ar = load.f64 %a, align 8
    %ai = load.f64 %a1, align 8
    %br = load.f64 %b, align 8
    %bi = load.f64 %b1, align 8
    %p0 = fmul.f64 %ar, %br [fast]
    %p1 = fmul.f64 %ai, %bi [fast]
    %cr = fsub.f64 %p0, %p1 [fast]
    %q0 = fmul.f64 %ar, %bi [fast]
    %q1 = fmul.f64 %ai, %br [fast]
    %ci = fadd.f64 %q0, %q1 [fast]
    store.f64 %cr, %out, align 8
    store.f64 %ci, %o1, align 8
    ret
.endproc

.proc @cpx_fma_f32 (%out: ptr noalias, %a: ptr noalias, %tw: ptr noalias) : void, cc "c", noinline
entry:
    %a1 = ptr_add.i64 %a, 4
    %t1 = ptr_add.i64 %tw, 4
    %o1 = ptr_add.i64 %out, 4
    %ar = load.f32 %a, align 4
    %ai = load.f32 %a1, align 4
    %tr = load.f32 %tw, align 4
    %ti = load.f32 %t1, align 4
    %m0 = fmul.f32 %ai, %ti
    %n0 = fneg.f32 %m0
    %cr = fma.f32 %ar, %tr, %n0
    %m1 = fmul.f32 %ai, %tr
    %ci = fma.f32 %ar, %ti, %m1
    store.f32 %cr, %out, align 4
    store.f32 %ci, %o1, align 4
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %a64 = alloca.ptr 16, align 8
    %b64 = alloca.ptr 16, align 8
    %o64 = alloca.ptr 16, align 8
    %a64_1 = ptr_add.i64 %a64, 8
    %b64_1 = ptr_add.i64 %b64, 8
    %o64_1 = ptr_add.i64 %o64, 8
    ; (3 + 4i) * (5 + 2i) = (15 - 8) + (6 + 20)i = 7 + 26i
    store.f64 3.0, %a64, align 8
    store.f64 4.0, %a64_1, align 8
    store.f64 5.0, %b64, align 8
    store.f64 2.0, %b64_1, align 8
    call @cpx_mul_f64(%o64, %a64, %b64)
    %r64 = load.f64 %o64, align 8
    %i64 = load.f64 %o64_1, align 8
    %ok1 = fcmp_oeq.f64 %r64, 7.0
    %ok2 = fcmp_oeq.f64 %i64, 26.0

    %a32 = alloca.ptr 8, align 4
    %b32 = alloca.ptr 8, align 4
    %o32 = alloca.ptr 8, align 4
    %a32_1 = ptr_add.i64 %a32, 4
    %b32_1 = ptr_add.i64 %b32, 4
    %o32_1 = ptr_add.i64 %o32, 4
    ; (2 + 5i) * (3 + 7i) = (6 - 35) + (14 + 15)i = -29 + 29i
    store.f32 2.0, %a32, align 4
    store.f32 5.0, %a32_1, align 4
    store.f32 3.0, %b32, align 4
    store.f32 7.0, %b32_1, align 4
    call @cpx_fma_f32(%o32, %a32, %b32)
    %r32 = load.f32 %o32, align 4
    %i32 = load.f32 %o32_1, align 4
    %ok3 = fcmp_oeq.f32 %r32, -29.0
    %ok4 = fcmp_oeq.f32 %i32, 29.0

    %t1 = and.i8 %ok1, %ok2
    %t2 = and.i8 %ok3, %ok4
    %all = and.i8 %t1, %t2
    %retv = select.i32 %all, 0, 1
    ret %retv
.endproc
