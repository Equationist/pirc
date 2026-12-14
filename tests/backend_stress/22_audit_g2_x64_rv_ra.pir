// MODE: LIR
// EXPECT_RET: 0
target "aarch64-apple-darwin"

// Round-2 adversarial backend regressions across x86_64 (incl. BMI2), RV64, RV32, Thumb-2, ARM32:
// 1. x86_64 BMI2 BZHI + folded load must not drop the load.
// 2. RV64 chained indexed-displacement ptr_add folding must not dereference undefined reg.
// 3. RV32 Pass 1c counted-IV sext(trunc.i8(iv+1)) elision must not fire on unsigned cmp_lt_u.
// 4. Thumb-2 large-offset MI_T2_SYM_ADDR remat (>32767) must not clobber second GP scratch.
// 5. ARM32 shifted MI_T2_ST_IDX (width=2, sh=1) must invalidate post-RA spill-forwarding cache.

@big_buf = global [65536 x i8] = zeroinit, align 4
@arr64   = data [4 x i64] = { 10, 20, 30, 40 }, align 8
@sink32  = global i32 = 0, align 4
@arr16   = global [16 x i16] = zeroinit, align 2

func @bzhi_load(%p: ptr, %n: i64) -> i64 noinline nounwind {
.entry:
    %x = load.i64 %p, align 8
    %s = shl.i64 1, %n
    %m = sub.i64 %s, 1 [wrap]
    %r = and.i64 %x, %m
    ret %r
}

func @rv64_chained_ptr_disp(%base: ptr, %idx: i32, %out: ptr) -> i64 noinline nounwind {
.entry:
    %e0 = sext.i64 %idx
    %s0 = shl.i64 %e0, 3
    %p0 = ptr_add.i64 %base, %s0
    %v0 = load.i64 %p0, align 8
    %i1 = add.i32 %idx, 1 [unsafe_s]
    store.i32 %i1, %out, align 4 [volatile]
    %e1 = sext.i64 %i1
    %s1 = shl.i64 %e1, 3
    %p1 = ptr_add.i64 %base, %s1
    %v1 = load.i64 %p1, align 8
    %i2 = add.i32 %i1, 1 [unsafe_s]
    %e2 = sext.i64 %i2
    %s2 = shl.i64 %e2, 3
    %p2 = ptr_add.i64 %base, %s2
    %v2 = load.i64 %p2, align 8
    %a = add.i64 %v0, %v1 [wrap]
    %b = add.i64 %a, %v2 [wrap]
    ret %b
}

func @rv32_iv_sext_u(%p: ptr) -> i32 noinline nounwind {
.entry:
    jmp .loop(0, 0)
.loop(%iv: i32, %cnt: i32):
    %next = add.i32 %iv, 1 [wrap]
    %t = trunc.i8 %next
    %e = sext.i32 %t
    store.i32 %e, %p, align 4 [volatile]
    %ncnt = add.i32 %cnt, 1 [wrap]
    %c = cmp_lt_u.i32 %e, -1
    br %c, .loop(%e, %ncnt), .done
.done:
    ret %ncnt
}

func @t2_sym_remat(%a0: i32, %a1: i32, %a2: i32, %a3: i32, %a4: i32, %a5: i32, %a6: i32, %a7: i32, %a8: i32, %a9: i32, %v: i32) -> i32 noinline nounwind {
.entry:
    %b = addr @big_buf
    %p = ptr_add.i64 %b, 40004
    %s0 = add.i32 %a0, %a1 [wrap]
    %s1 = add.i32 %a2, %a3 [wrap]
    %s2 = add.i32 %a4, %a5 [wrap]
    %s3 = add.i32 %a6, %a7 [wrap]
    %s4 = add.i32 %a8, %a9 [wrap]
    store.i32 %v, %p, align 4
    %r0 = add.i32 %s0, %s1 [wrap]
    %r1 = add.i32 %s2, %s3 [wrap]
    %r2 = add.i32 %r0, %r1 [wrap]
    %r3 = add.i32 %r2, %s4 [wrap]
    %r4 = add.i32 %r3, %a0 [wrap]
    %r5 = add.i32 %r4, %a2 [wrap]
    %r6 = add.i32 %r5, %a4 [wrap]
    %r7 = add.i32 %r6, %a6 [wrap]
    %r8 = add.i32 %r7, %a8 [wrap]
    %ld = load.i32 %p, align 4
    %out = add.i32 %r8, %ld [wrap]
    ret %out
}

func @arm32_st_idx_cache(%arr: ptr, %idx: i32, %val: i16, %a0: i32, %a1: i32, %a2: i32, %a3: i32, %a4: i32, %a5: i32, %a6: i32, %a7: i32, %a8: i32, %spilled: i32) -> i32 noinline nounwind {
.entry:
    %t = add.i32 %spilled, 7 [wrap]
    %off32 = shl.i32 %idx, 1
    %off = zext.i64 %off32
    %p = ptr_add.i64 %arr, %off
    store.i16 %val, %p, align 2
    %u = add.i32 %t, %spilled [wrap]
    %s0 = add.i32 %a0, %a1 [wrap]
    %s1 = add.i32 %a2, %a3 [wrap]
    %s2 = add.i32 %a4, %a5 [wrap]
    %s3 = add.i32 %a6, %a7 [wrap]
    %s4 = add.i32 %s0, %s1 [wrap]
    %s5 = add.i32 %s2, %s3 [wrap]
    %s6 = add.i32 %s4, %s5 [wrap]
    %s7 = add.i32 %s6, %a8 [wrap]
    %res = add.i32 %s7, %u [wrap]
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %pa = addr @arr64
    %ps = addr @sink32
    %p16 = addr @arr16

    // 1. BZHI + folded load: 0x28 & ((1<<4)-1) == 8 (40 & 15 == 8)
    %p3 = ptr_add.i64 %pa, 24
    %r1 = call @bzhi_load(%p3, 4)
    %ok1 = cmp_eq.i64 %r1, 8
    br %ok1, .c2, .fail1

.c2:
    // 2. Chained ptr_disp: arr64[1] + arr64[2] + arr64[3] = 20 + 30 + 40 = 90
    %r2 = call @rv64_chained_ptr_disp(%pa, 1, %ps)
    %ok2 = cmp_eq.i64 %r2, 90
    br %ok2, .c3, .fail2

.c3:
    // 3. RV32 counted-IV sext with cmp_lt_u -1: 255 iterations
    %r3 = call @rv32_iv_sext_u(%ps)
    %ok3 = cmp_eq.i32 %r3, 255
    br %ok3, .c4, .fail3

.c4:
    // 4. Thumb-2 large-offset sym_addr remat: sum(1..10)+sum(1,3,5,7,9)+12345 = 55+25+12345 = 12425
    %r4 = call @t2_sym_remat(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12345)
    %ok4 = cmp_eq.i32 %r4, 12425
    br %ok4, .c5, .fail4

.c5:
    // 5. ARM32 shifted MI_T2_ST_IDX spill cache: sum(1..9) + (100+7+100) = 45 + 207 = 252
    %r5 = call @arm32_st_idx_cache(%p16, 3, 777, 1, 2, 3, 4, 5, 6, 7, 8, 9, 100)
    %ok5 = cmp_eq.i32 %r5, 252
    br %ok5, .ok, .fail5

.ok:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
.fail4:
    ret 4
.fail5:
    ret 5
}
