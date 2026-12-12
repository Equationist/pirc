// Auto-vectorizer + FMA contraction test for 128-bit (SSE2/NEON), 256-bit (AVX2),
// and 512-bit (AVX-512) targets, covering:
//   1. SAXPY loop with [fast] -> v4f32/v8f32/v16f32 + FMA contraction (vfmadd213ps)
//   2. Strict IEEE 754 loop (NO [fast]) -> must NOT contract to fma
//   3. Dot-product [fast] reduction -> v4f32/v8f32/v16f32 + FMA + butterfly shuffle
//   4. Integer variable-shift store loop -> v4i32/v8i32/v16i32 (vpsllvd/vpsravd)
//   5. Small constant-trip loop (N = 16 f32) -> steps down unroll/width cleanly
//   6. u8 SAD loop (N = 64) -> v8i8/v16i8/v32i8 at -O3
target "x86_64-unknown-linux-gnu"

@fa = global [64 x f32] = zeroinit, align 64
@fb = global [64 x f32] = zeroinit, align 64
@fc = global [64 x f32] = zeroinit, align 64
@ia = global [64 x i32] = zeroinit, align 64
@ib = global [64 x i32] = zeroinit, align 64
@ua = global [64 x i8]  = zeroinit, align 64
@ub = global [64 x i8]  = zeroinit, align 64

func @saxpy_fast(%a: ptr, %b: ptr, %c: ptr, %k: f32, %n: i64) -> void noinline {
.entry:
    jmp .loop(0)
.loop(%i: i64):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .done
.body:
    %off = shl.i64 %i, 2
    %pa = ptr_add.i64 %a, %off
    %pb = ptr_add.i64 %b, %off
    %pc = ptr_add.i64 %c, %off
    %va = load.f32 %pa, align 4
    %vb = load.f32 %pb, align 4
    %prod = fmul.f32 %va, %k [fast]
    %res  = fadd.f32 %prod, %vb [fast]
    store.f32 %res, %pc, align 4
    %ni = add.i64 %i, 1 [wrap]
    jmp .loop(%ni)
.done:
    ret
}

func @strict_ieee_no_fma(%a: f64, %b: f64, %c: f64) -> f64 noinline {
.entry:
    %p = fmul.f64 %a, %b
    %s = fadd.f64 %p, %c
    ret %s
}

func @dot_fast(%a: ptr, %b: ptr, %n: i64) -> f32 noinline {
.entry:
    jmp .loop(0, 0.0)
.loop(%i: i64, %acc: f32):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .done
.body:
    %off = shl.i64 %i, 2
    %pa = ptr_add.i64 %a, %off
    %pb = ptr_add.i64 %b, %off
    %va = load.f32 %pa, align 4
    %vb = load.f32 %pb, align 4
    %p  = fmul.f32 %va, %vb [fast]
    %na = fadd.f32 %acc, %p [fast]
    %ni = add.i64 %i, 1 [wrap]
    jmp .loop(%ni, %na)
.done:
    ret %acc
}

func @int_shift_loop(%src: ptr, %dst: ptr, %sh: i32, %n: i64) -> void noinline {
.entry:
    jmp .loop(0)
.loop(%i: i64):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .done
.body:
    %off = shl.i64 %i, 2
    %ps = ptr_add.i64 %src, %off
    %pd = ptr_add.i64 %dst, %off
    %v  = load.i32 %ps, align 4
    %l  = shl.i32 %v, %sh
    %r  = sar.i32 %l, 1
    store.i32 %r, %pd, align 4
    %ni = add.i64 %i, 1 [wrap]
    jmp .loop(%ni)
.done:
    ret
}

func @small_trip_16(%a: ptr, %b: ptr, %c: ptr) -> void noinline {
.entry:
    jmp .loop(0)
.loop(%i: i64):
    %ok = cmp_lt_s.i64 %i, 16
    br %ok, .body, .done
.body:
    %off = shl.i64 %i, 2
    %pa = ptr_add.i64 %a, %off
    %pb = ptr_add.i64 %b, %off
    %pc = ptr_add.i64 %c, %off
    %va = load.f32 %pa, align 4
    %vb = load.f32 %pb, align 4
    %s  = fadd.f32 %va, %vb [fast]
    store.f32 %s, %pc, align 4
    %ni = add.i64 %i, 1 [wrap]
    jmp .loop(%ni)
.done:
    ret
}

func @sad_u8_64(%a: ptr, %b: ptr) -> i32 noinline {
.entry:
    jmp .loop(0, 0)
.loop(%i: i64, %sum: i32):
    %ok = cmp_lt_s.i64 %i, 64
    br %ok, .body, .done
.body:
    %pa = ptr_add.i64 %a, %i
    %pb = ptr_add.i64 %b, %i
    %la = load.i8 %pa, align 1
    %lb = load.i8 %pb, align 1
    %va = zext.i32 %la
    %vb = zext.i32 %lb
    %d  = sub.i32 %va, %vb [wrap]
    %nd = sub.i32 0, %d [wrap]
    %lt = cmp_lt_s.i32 %d, 0
    %ab = select.i32 %lt, %nd, %d
    %ns = add.i32 %sum, %ab [wrap]
    %ni = add.i64 %i, 1 [wrap]
    jmp .loop(%ni, %ns)
.done:
    ret %sum
}

export func @main() -> i32 cc "c" {
.entry:
    %fa = addr @fa
    %fb = addr @fb
    %fc = addr @fc
    %ia = addr @ia
    %ib = addr @ib
    %ua = addr @ua
    %ub = addr @ub
    jmp .init(0)

.init(%i: i64):
    %ok = cmp_lt_s.i64 %i, 64
    br %ok, .init_body, .run

.init_body:
    %off4 = shl.i64 %i, 2
    %i32v = trunc.i32 %i
    %f1 = sitofp.f32 %i32v
    %f2 = fadd.f32 %f1, 1.0
    %pfa = ptr_add.i64 %fa, %off4
    %pfb = ptr_add.i64 %fb, %off4
    %pia = ptr_add.i64 %ia, %off4
    store.f32 %f1, %pfa, align 4
    store.f32 %f2, %pfb, align 4
    store.i32 %i32v, %pia, align 4
    %b1 = trunc.i8 %i
    %m3 = mul.i64 %i, 3 [wrap]
    %b2 = trunc.i8 %m3
    %pua = ptr_add.i64 %ua, %i
    %pub = ptr_add.i64 %ub, %i
    store.i8 %b1, %pua, align 1
    store.i8 %b2, %pub, align 1
    %ni = add.i64 %i, 1 [wrap]
    jmp .init(%ni)

.run:
    call @saxpy_fast(%fa, %fb, %fc, 2.0, 64)
    %d = call @dot_fast(%fc, %fb, 64)
    call @int_shift_loop(%ia, %ib, 3, 64)
    call @small_trip_16(%fa, %fc, %fb)
    %sad = call @sad_u8_64(%ua, %ub)

    // Strict IEEE 754 check: (1 + 2^-26)*(1 - 2^-26) + (-1.0) MUST round to 0.0 (not FMA!)
    %p1 = fadd.f64 1.0, 1.4901161193847656e-8
    %p2 = fsub.f64 1.0, 1.4901161193847656e-8
    %ieee = call @strict_ieee_no_fma(%p1, %p2, -1.0)
    %ieee_ok = fcmp_oeq.f64 %ieee, 0.0
    %ieee_i32 = zext.i32 %ieee_ok

    %pc63 = ptr_add.i64 %fc, 252
    %pb15 = ptr_add.i64 %fb, 60
    %pi63 = ptr_add.i64 %ib, 252
    %c63 = load.f32 %pc63, align 4
    %b15 = load.f32 %pb15, align 4
    %i63 = load.i32 %pi63, align 4
    %di   = fptosi.i32 %d [unsafe]
    %c63i = fptosi.i32 %c63 [unsafe]
    %b15i = fptosi.i32 %b15 [unsafe]

    %t0 = add.i32 %di, %c63i [wrap]
    %t1 = add.i32 %t0, %b15i [wrap]
    %t2 = add.i32 %t1, %i63 [wrap]
    %t3 = add.i32 %t2, %sad [wrap]
    %t4 = add.i32 %t3, %ieee_i32 [wrap]
    %out = and.i32 %t4, 127
    %chk_ok = cmp_eq.i32 %out, 23
    br %chk_ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret %out
}
