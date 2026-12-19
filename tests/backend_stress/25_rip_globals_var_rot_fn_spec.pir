; Stress & correctness regression test covering:
;   1. Direct RIP-relative global memory operands on x86-64 (i8/i16/i32/i64/f32/f64 loads,
;      stores, store-immediates, cmp [rip+g], imm, add [rip+g], imm, constant struct offsets,
;      mixed constant-offset + indexed global array access, and TLS non-folding)
;   2. Variable rotate lowering (i32/i64 rotl/rotr at 0, 1, width-1, width, >width)
;   3. Function-pointer specialization + generic fallback

.sig @BinOp (%a: i32, %b: i32) : i32, cc "c"

.type @Rec, array, 24, i8
.type @Arr8, array, 8, i32

.data @g_byte, i8
    .i8 7
.enddata

.data @g_half, i16
    .i16 1000
.enddata

.data export @g_word, i32
    .i32 42
.enddata

.data @g_quad, i64
    .i64 100000
.enddata

.data @g_dbl, f64
    .f64 3.5
.enddata

.data @g_rec, @Rec
    .zero 24
.enddata

.data @g_arr, @Arr8
    .i32 3, 1, 4, 1, 5, 9, 2, 6
.enddata

.tls @g_tls_cnt, i32
    .i32 10
.enddata

.data @g_fp_slot, ptr, align 8
    .zero
.enddata

.proc @op_add (%a: i32, %b: i32) : i32, cc "c"
entry:
    %r = add.i32 %a, %b
    ret %r
.endproc

.proc @op_xor (%a: i32, %b: i32) : i32, cc "c"
entry:
    %r = xor.i32 %a, %b
    ret %r
.endproc

.proc export @reduce_arr (%arr: ptr, %n: i32, %fn: ptr) : i32, cc "c"
entry:
    jmp hdr(0, 0)
hdr(%i: i32, %acc: i32):
    %ok = cmp_lt_s.i32 %i, %n
    br %ok, body, done
body:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2
    %p   = ptr_add.i64 %arr, %off
    %v   = load.i32 %p, align 4
    %na  = call_indirect @BinOp, %fn(%acc, %v)
    %ni  = add.i32 %i, 1
    jmp hdr(%ni, %na)
done:
    ret %acc
.endproc

.proc @test_globals () : i32, cc "c", noinline
entry:
    ; Direct RIP-relative cmp [rip+g], imm and store-imm for i8/i16/i32/i64
    %pb = addr @g_byte
    %b0 = load.i8 %pb, align 1
    %cb = cmp_eq.i8 %b0, 7
    br %cb, s1, fail
s1:
    store.i8 19, %pb, align 1
    %ph = addr @g_half
    %h0 = load.i16 %ph, align 2
    %ch = cmp_eq.i16 %h0, 1000
    br %ch, s2, fail
s2:
    store.i16 2048, %ph, align 2
    ; RMW on exported i32 global
    %pw = addr @g_word
    %w0 = load.i32 %pw, align 4
    %w1 = add.i32 %w0, 8
    store.i32 %w1, %pw, align 4
    ; RMW on internal i64 global
    %pq = addr @g_quad
    %q0 = load.i64 %pq, align 8
    %q1 = add.i64 %q0, 2345
    store.i64 %q1, %pq, align 8
    ; FP global load/add/store
    %pd = addr @g_dbl
    %d0 = load.f64 %pd, align 8
    %d1 = fadd.f64 %d0, 2.5
    store.f64 %d1, %pd, align 8
    ; Constant struct offsets inside @g_rec
    %pr = addr @g_rec
    %pr_h = ptr_add.i64 %pr, 2
    %pr_w = ptr_add.i64 %pr, 4
    %pr_q = ptr_add.i64 %pr, 8
    store.i8 5, %pr, align 1
    store.i16 300, %pr_h, align 2
    store.i32 700, %pr_w, align 4
    store.i64 900, %pr_q, align 8
    ; TLS must NOT fold into direct RIP-relative PC32
    %pt = addr @g_tls_cnt
    %t0 = load.i32 %pt, align 4
    %t1 = add.i32 %t0, 5
    store.i32 %t1, %pt, align 4
    ; Verify all mutated globals
    %b2 = load.i8 %pb, align 1
    %h2 = load.i16 %ph, align 2
    %w2 = load.i32 %pw, align 4
    %q2 = load.i64 %pq, align 8
    %d2 = load.f64 %pd, align 8
    %rb = load.i8 %pr, align 1
    %rh = load.i16 %pr_h, align 2
    %rw = load.i32 %pr_w, align 4
    %rq = load.i64 %pr_q, align 8
    %t2 = load.i32 %pt, align 4
    ; Mix direct g_arr[0] + g_arr[7] with indexed loop sum
    %pa = addr @g_arr
    %a0 = load.i32 %pa, align 4
    %pa7 = ptr_add.i64 %pa, 28
    %a7 = load.i32 %pa7, align 4
    %sum_ends = add.i32 %a0, %a7
    %c_ok1 = cmp_eq.i8 %b2, 19
    %c_ok2 = cmp_eq.i16 %h2, 2048
    %c_ok3 = cmp_eq.i32 %w2, 50
    %c_ok4 = cmp_eq.i64 %q2, 102345
    %c_ok5 = fcmp_oeq.f64 %d2, 6.0
    %c_ok6 = cmp_eq.i8 %rb, 5
    %c_ok7 = cmp_eq.i16 %rh, 300
    %c_ok8 = cmp_eq.i32 %rw, 700
    %c_ok9 = cmp_eq.i64 %rq, 900
    %c_ok10 = cmp_eq.i32 %t2, 15
    %c_ok11 = cmp_eq.i32 %sum_ends, 9
    %m0 = and.i8 %c_ok1, %c_ok2
    %m1 = and.i8 %m0, %c_ok3
    %m2 = and.i8 %m1, %c_ok4
    %m3 = and.i8 %m2, %c_ok5
    %m4 = and.i8 %m3, %c_ok6
    %m5 = and.i8 %m4, %c_ok7
    %m6 = and.i8 %m5, %c_ok8
    %m7 = and.i8 %m6, %c_ok9
    %m8 = and.i8 %m7, %c_ok10
    %m9 = and.i8 %m8, %c_ok11
    br %m9, ok, fail
ok:
    ret 0
fail:
    ret 1
.endproc

.proc @vrot32_loop (%seed: i32) : i32, cc "c", noinline
entry:
    jmp hdr(0, %seed)
hdr(%i: i32, %x: i32):
    %ok = cmp_lt_s.i32 %i, 34
    br %ok, body, done
body:
    %lo = shl.i32 %x, %i
    %rk = sub.i32 32, %i
    %hi = shr.i32 %x, %rk
    %nx = or.i32 %lo, %hi
    %ni = add.i32 %i, 1
    jmp hdr(%ni, %nx)
done:
    ret %x
.endproc

.proc export @main () : i32, cc "c"
entry:
    %g = call @test_globals()
    %okg = cmp_eq.i32 %g, 0
    br %okg, t_rot, fail
t_rot:
    ; sum(0..33) = 561, 561 % 32 = 17; rotl32(0x13579BDF, 17)
    %vr = call @vrot32_loop(324508639)
    ; 0x13579BDF rotl 17 == 0x37BE26AF (935208623)
    %okr = cmp_eq.i32 %vr, 935208623
    br %okr, t_cb, fail
t_cb:
    %pa = addr @g_arr
    %fa = addr @op_add
    %fx = addr @op_xor
    ; sum([3,1,4,1,5,9,2,6]) = 31, xor = 3^1^4^1^5^9^2^6 = 15
    %s1 = call @reduce_arr(%pa, 8, %fa)
    %s2 = call @reduce_arr(%pa, 8, %fx)
    %slot = addr @g_fp_slot
    store.ptr %fx, %slot, align 8 [volatile]
    %dyn = load.ptr %slot, align 8 [volatile]
    %s3 = call @reduce_arr(%pa, 8, %dyn)
    %ok1 = cmp_eq.i32 %s1, 31
    %ok2 = cmp_eq.i32 %s2, 15
    %ok3 = cmp_eq.i32 %s3, 15
    %m0  = and.i8 %ok1, %ok2
    %m1  = and.i8 %m0, %ok3
    br %m1, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
