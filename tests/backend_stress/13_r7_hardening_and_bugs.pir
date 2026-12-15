.target "aarch64-apple-darwin"

.type @Pair16, struct
    .field i64
    .field i64
.endtype
.type @Pad16, layout, size 16, align 1
.endtype
.type @PadBig, array, 1024, @Pad16

.rodata @g_negz_f32, f32, align 4
    .f32 -0.0
.enddata
.rodata @g_negz_f64, f64, align 8
    .f64 -0.0
.enddata
.rodata @g_negz_vec, v2f64, align 16
    .f64 -0.0, 0.0
.enddata
.rodata @g_zero_vec, v4i32, align 16
    .zero 16
.enddata
.rodata @g_pad_big, @PadBig, align 16
    .zero
.enddata

.proc @test_negzero_globals () : i32, nounwind
entry:
    %pf32 = addr @g_negz_f32
    %f32v = load.f32 %pf32, align 4
    %b32 = bitcast.i32 %f32v
    %ok1 = cmp_eq.i32 %b32, 2147483648
    %pf64 = addr @g_negz_f64
    %f64v = load.f64 %pf64, align 8
    %b64 = bitcast.i64 %f64v
    %ok2 = cmp_eq.i64 %b64, 9223372036854775808
    %pvec = addr @g_negz_vec
    %l0 = load.i64 %pvec, align 8
    %p1 = ptr_add.i64 %pvec, 8
    %l1 = load.i64 %p1, align 8
    %ok3 = cmp_eq.i64 %l0, 9223372036854775808
    %ok4 = cmp_eq.i64 %l1, 0
    %pzv = addr @g_zero_vec
    %zv = load.i64 %pzv, align 8
    %ok5 = cmp_eq.i64 %zv, 0
    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %a1, %a2
    %a4 = and.i8 %a3, %ok5
    %r = zext.i32 %a4
    ret %r
.endproc

.proc @test_gvn_inttoptr_and_inbounds (%cond: i8) : i32, nounwind
entry:
    %a = alloca i32, align 4
    %b = alloca i32, align 4
    store.i32 10, %a, align 4
    store.i32 20, %b, align 4
    %ia = ptrtoint.i64 %a
    %p1 = inttoptr.ptr %ia
    %p2 = inttoptr.ptr %ia
    store.i32 33, %p1, align 4
    %v = load.i32 %p2, align 4
    %c = cmp_ne.i8 %cond, 0
    br %c, yes, no
yes:
    %q = ptr_add.i64 %b, 0 [inbounds]
    %vb = load.i32 %q, align 4
    %sum = add.i32 %v, %vb
    jmp done(%sum)
no:
    jmp done(%v)
done (%res: i32):
    ret %res
.endproc

.proc @test_diamond_negzero (%c: i8, %x: f64) : i64, nounwind
entry:
    %b = cmp_ne.i8 %c, 0
    br %b, t, f
t:
    %r1 = fadd.f64 %x, -0.0
    jmp m(%r1)
f:
    %r2 = fadd.f64 %x, 0.0
    jmp m(%r2)
m (%v: f64):
    %bits = bitcast.i64 %v
    ret %bits
.endproc

.proc @test_byval_rec (%s: byval(@Pair16), %n: i32) : i64, cc "c", nounwind
entry:
    %p0 = field_ptr @Pair16, %s, 0
    %p1 = field_ptr @Pair16, %s, 1
    %v0 = load.i64 %p0, align 8
    %v1 = load.i64 %p1, align 8
    %done = cmp_le_s.i32 %n, 0
    br %done, base, rec
base:
    %ans = add.i64 %v0, %v1
    ret %ans
rec:
    %tmp = alloca @Pair16, align 8
    %tp0 = field_ptr @Pair16, %tmp, 0
    %tp1 = field_ptr @Pair16, %tmp, 1
    %nv0 = add.i64 %v0, 1
    %nv1 = add.i64 %v1, 2
    store.i64 %nv0, %tp0, align 8
    store.i64 %nv1, %tp1, align 8
    %nn = sub.i32 %n, 1
    %r = call @test_byval_rec(%tmp, %nn)
    ret %r
.endproc

.proc @test_unreach_ssa (%x: i32) : i32, nounwind
entry:
    %y = add.i32 %x, 7
    jmp merge(%y)
dead:
    %z = add.i32 %y, 1
    jmp merge(%z)
merge (%out: i32):
    ret %out
.endproc

.proc @test_loop_vec_neg_imm (%arr: ptr, %n: i64) : i32, nounwind
entry:
    jmp loop(0)
loop (%i: i64):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, body, exit
body:
    %off = shl.i64 %i, 2
    %p = ptr_add.i64 %arr, %off
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, -3
    store.i32 %nv, %p, align 4
    %ni = add.i64 %i, 1
    jmp loop(%ni)
exit:
    %p0 = ptr_add.i64 %arr, 0
    %r0 = load.i32 %p0, align 4
    %p7 = ptr_add.i64 %arr, 28
    %r7 = load.i32 %p7, align 4
    %sum = add.i32 %r0, %r7
    ret %sum
.endproc

.proc @test_large_frame_spill (%a: i64, %b: i64) : i64, nounwind
entry:
    %big = alloca array(5000, i8), align 8
    %v0 = add.i64 %a, 1
    %v1 = add.i64 %b, 2
    %v2 = add.i64 %v0, %v1
    %v3 = xor.i64 %v2, 85
    %v4 = add.i64 %v3, %v0
    %v5 = add.i64 %v4, %v1
    %v6 = add.i64 %v5, %v2
    %v7 = add.i64 %v6, %v3
    %v8 = add.i64 %v7, %v4
    %v9 = add.i64 %v8, %v5
    %v10 = add.i64 %v9, %v6
    %v11 = add.i64 %v10, %v7
    %v12 = add.i64 %v11, %v8
    %v13 = add.i64 %v12, %v9
    %v14 = add.i64 %v13, %v10
    %v15 = add.i64 %v14, %v11
    %v16 = add.i64 %v15, %v12
    %v17 = add.i64 %v16, %v13
    %v18 = add.i64 %v17, %v14
    %v19 = add.i64 %v18, %v15
    %v20 = add.i64 %v19, %v16
    %v21 = add.i64 %v20, %v17
    %v22 = add.i64 %v21, %v18
    %v23 = add.i64 %v22, %v19
    %p = ptr_add.i64 %big, 4900
    store.i64 %v23, %p, align 4
    %ld = load.i64 %p, align 4
    %s1 = add.i64 %ld, %v0
    %s2 = add.i64 %s1, %v5
    %s3 = add.i64 %s2, %v11
    %s4 = add.i64 %s3, %v17
    %s5 = add.i64 %s4, %v22
    %out = and.i64 %s5, 65535
    ret %out
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r1 = call @test_negzero_globals()
    %ok1 = cmp_eq.i32 %r1, 1
    %r2a = call @test_gvn_inttoptr_and_inbounds(1)
    %r2b = call @test_gvn_inttoptr_and_inbounds(0)
    %ok2a = cmp_eq.i32 %r2a, 53
    %ok2b = cmp_eq.i32 %r2b, 33
    %r3a = call @test_diamond_negzero(1, -0.0)
    %r3b = call @test_diamond_negzero(0, -0.0)
    %ok3a = cmp_eq.i64 %r3a, 9223372036854775808
    %ok3b = cmp_eq.i64 %r3b, 0
    %pair = alloca @Pair16, align 8
    %pp0 = field_ptr @Pair16, %pair, 0
    %pp1 = field_ptr @Pair16, %pair, 1
    store.i64 10, %pp0, align 8
    store.i64 20, %pp1, align 8
    %r4 = call @test_byval_rec(%pair, 5)
    %ok4 = cmp_eq.i64 %r4, 45
    %r5 = call @test_unreach_ssa(35)
    %ok5 = cmp_eq.i32 %r5, 42
    %buf = alloca array(16, i32), align 16
    jmp init(0)
init (%k: i64):
    %klt = cmp_lt_s.i64 %k, 16
    br %klt, init_b, init_done
init_b:
    %koff = shl.i64 %k, 2
    %kp = ptr_add.i64 %buf, %koff
    %kv = trunc.i32 %k
    %kv2 = add.i32 %kv, 10
    store.i32 %kv2, %kp, align 4
    %kn = add.i64 %k, 1
    jmp init(%kn)
init_done:
    %r6 = call @test_loop_vec_neg_imm(%buf, 16)
    %ok6 = cmp_eq.i32 %r6, 21
    %r7 = call @test_large_frame_spill(3, 5)
    %ok7 = cmp_ne.i64 %r7, 0
    %m1 = and.i8 %ok1, %ok2a
    %m2 = and.i8 %ok2b, %ok3a
    %m3 = and.i8 %ok3b, %ok4
    %m4 = and.i8 %ok5, %ok6
    %m5 = and.i8 %m1, %m2
    %m6 = and.i8 %m3, %m4
    %m7 = and.i8 %m5, %m6
    %all = and.i8 %m7, %ok7
    %bad = xor.i8 %all, 1
    %rc = zext.i32 %bad
    ret %rc
.endproc
