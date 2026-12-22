; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: splat.v2f32
; EXPECT_LIR_CONTAINS: fma.v2f32
; EXPECT_RET: 0
; Verifies that loop-invariant vector splats introduced by SLP vectorization
; (e.g. complex-multiply twiddle splats) are hoisted out of the hot loop by
; post-SLP LICM into the loop preheader.

.target "aarch64-apple-darwin"

.proc @cpx_mul_loop (%dst: ptr noalias, %src: ptr noalias, %n: i32, %wr: f32, %wi: f32) : void, cc "c", noinline
entry:
    %ok = cmp_lt_s.i32 0, %n
    br %ok, pre, done
pre:
    jmp loop(0)
loop (%i: i32):
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 3
    %sp0 = ptr_add.i64 %src, %off [inbounds]
    %sp1 = ptr_add.i64 %sp0, 4 [inbounds]
    %dp0 = ptr_add.i64 %dst, %off [inbounds]
    %dp1 = ptr_add.i64 %dp0, 4 [inbounds]
    %ar  = load.f32 %sp0, align 4
    %ai  = load.f32 %sp1, align 4
    %p0  = fmul.f32 %wi, %ai [fast]
    %p1  = fneg.f32 %p0
    %cr  = fma.f32 %wr, %ar, %p1 [fast]
    %q0  = fmul.f32 %wi, %ar [fast]
    %ci  = fma.f32 %wr, %ai, %q0 [fast]
    store.f32 %cr, %dp0, align 4
    store.f32 %ci, %dp1, align 4
    %in = add.i32 %i, 1 [unsafe_s]
    %c  = cmp_lt_s.i32 %in, %n
    br %c, loop(%in), done
done:
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %src = alloca.ptr 16, align 8
    %dst = alloca.ptr 16, align 8
    %s1 = ptr_add.i64 %src, 4
    %s2 = ptr_add.i64 %src, 8
    %s3 = ptr_add.i64 %src, 12
    store.f32 3.0, %src, align 4
    store.f32 4.0, %s1, align 4
    store.f32 1.0, %s2, align 4
    store.f32 2.0, %s3, align 4
    call @cpx_mul_loop(%dst, %src, 2, 5.0, 2.0)
    %d1 = ptr_add.i64 %dst, 4
    %d2 = ptr_add.i64 %dst, 8
    %d3 = ptr_add.i64 %dst, 12
    %r0 = load.f32 %dst, align 4
    %r1 = load.f32 %d1, align 4
    %r2 = load.f32 %d2, align 4
    %r3 = load.f32 %d3, align 4
    %ok0 = fcmp_oeq.f32 %r0, 7.0
    %ok1 = fcmp_oeq.f32 %r1, 26.0
    %ok2 = fcmp_oeq.f32 %r2, 1.0
    %ok3 = fcmp_oeq.f32 %r3, 12.0
    %a0  = and.i8 %ok0, %ok1
    %a1  = and.i8 %ok2, %ok3
    %all = and.i8 %a0, %a1
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
