; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: rotl.i32
; EXPECT_LIR_CONTAINS: rotr.i32
; EXPECT_LIR_CONTAINS: rotl.i64
; EXPECT_LIR_CONTAINS: count_pairs_outer__pir_spec_0
; Regression test covering:
;   1. Variable rotate recognition (i32 rotl/rotr, masked counts, i64 with narrow count)
;   2. Safety against invalid variable rotate folding (XOR/ADD at k=0, different inputs, non-complementary)
;   3. Bounded multi-hop function-pointer specialization (two comparators, exported generic fallback,
;      self-recursive callback helper, and runtime-selected callback)

.target "x86_64-unknown-linux-gnu"

.sig @CmpSig (%a: i32, %b: i32) : i32, cc "c"

.type @Arr4, array, 4, i32

.data @g_cb_slot, ptr
    .zero 8
.enddata

.data @g_arr1, @Arr4
    .i32 40, 10, 30, 20
.enddata

.data @g_arr2, @Arr4
    .i32 40, 10, 30, 20
.enddata

.proc @vrotl32 (%x: i32, %k: i32) : i32, cc "c", noinline
entry:
    %lo = shl.i32 %x, %k
    %rk = sub.i32 32, %k
    %hi = shr.i32 %x, %rk
    %r  = or.i32 %lo, %hi
    ret %r
.endproc

.proc @vrotr32_masked (%x: i32, %k: i32) : i32, cc "c", noinline
entry:
    %km = and.i32 %k, 31
    %hi = shr.i32 %x, %km
    %nk = sub.i32 0, %k
    %nm = and.i32 %nk, 31
    %lo = shl.i32 %x, %nm
    %r  = or.i32 %hi, %lo
    ret %r
.endproc

.proc @vrotl64_from_i32 (%x: i64, %k32: i32) : i64, cc "c", noinline
entry:
    %k64  = zext.i64 %k32
    %lo   = shl.i64 %x, %k64
    %rk32 = sub.i32 64, %k32
    %rk64 = sext.i64 %rk32
    %hi   = shr.i64 %x, %rk64
    %r    = or.i64 %lo, %hi
    ret %r
.endproc

; Must NOT fold XOR or ADD into variable rotate because at k=0:
; x ^ x == 0 != x and x + x == 2*x != x!
.proc @not_rot_xor (%x: i32, %k: i32) : i32, cc "c", noinline
entry:
    %lo = shl.i32 %x, %k
    %rk = sub.i32 32, %k
    %hi = shr.i32 %x, %rk
    %r  = xor.i32 %lo, %hi
    ret %r
.endproc

.proc @not_rot_add (%x: i32, %k: i32) : i32, cc "c", noinline
entry:
    %lo = shl.i32 %x, %k
    %rk = sub.i32 32, %k
    %hi = shr.i32 %x, %rk
    %r  = add.i32 %lo, %hi
    ret %r
.endproc

.proc @not_rot_noncomp (%x: i32, %k: i32) : i32, cc "c", noinline
entry:
    %lo = shl.i32 %x, %k
    %rk = sub.i32 31, %k
    %hi = shr.i32 %x, %rk
    %r  = or.i32 %lo, %hi
    ret %r
.endproc

.proc @cmp_lt (%a: i32, %b: i32) : i32, cc "c"
entry:
    %c = cmp_lt_s.i32 %a, %b
    %r = zext.i32 %c
    ret %r
.endproc

.proc @cmp_gt (%a: i32, %b: i32) : i32, cc "c"
entry:
    %c = cmp_gt_s.i32 %a, %b
    %r = zext.i32 %c
    ret %r
.endproc

.proc @count_pairs_inner (%arr: ptr, %n: i32, %cmp: ptr) : i32, cc "c"
entry:
    jmp hdr(0, 0)
hdr(%i: i32, %acc: i32):
    %n1 = sub.i32 %n, 1
    %ok = cmp_lt_s.i32 %i, %n1
    br %ok, body, done
body:
    %i64 = sext.i64 %i
    %o0  = shl.i64 %i64, 2
    %p0  = ptr_add.i64 %arr, %o0
    %p1  = ptr_add.i64 %p0, 4
    %a   = load.i32 %p0, align 4
    %b   = load.i32 %p1, align 4
    %hit = call_indirect @CmpSig, %cmp(%a, %b)
    %na  = add.i32 %acc, %hit
    %ni  = add.i32 %i, 1
    jmp hdr(%ni, %na)
done:
    ret %acc
.endproc

.proc export @count_pairs_outer (%arr: ptr, %n: i32, %cmp: ptr) : i32, cc "c"
entry:
    %r = call @count_pairs_inner(%arr, %n, %cmp)
    ret %r
.endproc

.proc @rec_fold_cmp (%n: i32, %cmp: ptr) : i32, cc "c"
entry:
    %done = cmp_le_s.i32 %n, 0
    br %done, base, step
base:
    ret 0
step:
    %prev = sub.i32 %n, 1
    %hit  = call_indirect @CmpSig, %cmp(%prev, %n)
    %sub  = call @rec_fold_cmp(%prev, %cmp)
    %sum  = add.i32 %hit, %sub
    ret %sum
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; 1. Variable rotl32 at k=0, 1, 7, 31, 32, 35
    %r0 = call @vrotl32(305419896, 0)
    %ok0 = cmp_eq.i32 %r0, 305419896
    br %ok0, t1, fail
t1:
    %r1 = call @vrotl32(305419896, 4)
    ; 0x12345678 rotl 4 == 0x23456781 (591751041)
    %ok1 = cmp_eq.i32 %r1, 591751041
    br %ok1, t2, fail
t2:
    %r2 = call @vrotl32(305419896, 36)
    %ok2 = cmp_eq.i32 %r2, 591751041
    br %ok2, t3, fail
t3:
    ; rotr32 masked at k=0 and k=4: 0x12345678 rotr 4 == 0x81234567 (-2128394905)
    %r3 = call @vrotr32_masked(305419896, 0)
    %ok3 = cmp_eq.i32 %r3, 305419896
    br %ok3, t4, fail
t4:
    %r4 = call @vrotr32_masked(305419896, 4)
    %ok4 = cmp_eq.i32 %r4, -2128394905
    br %ok4, t5, fail
t5:
    ; rotl64 from i32 count at k=0 and k=8
    %r5 = call @vrotl64_from_i32(81985529216486895, 0)
    %ok5 = cmp_eq.i64 %r5, 81985529216486895
    br %ok5, t6, fail
t6:
    ; 0x0123456789ABCDEF rotl 8 == 0x23456789ABCDEF01 (2541551405711093505)
    %r6 = call @vrotl64_from_i32(81985529216486895, 8)
    %ok6 = cmp_eq.i64 %r6, 2541551405711093505
    br %ok6, t7, fail
t7:
    ; Safety: XOR at k=0 must be 0; ADD at k=0 must be 2*x; non-comp at k=1 must match shift-or
    %nx = call @not_rot_xor(12345, 0)
    %ok7 = cmp_eq.i32 %nx, 0
    br %ok7, t8, fail
t8:
    %na = call @not_rot_add(12345, 0)
    %ok8 = cmp_eq.i32 %na, 24690
    br %ok8, t9, fail
t9:
    ; (1 << 1) | (1 >> 30) = 2
    %nc = call @not_rot_noncomp(1, 1)
    %ok9 = cmp_eq.i32 %nc, 2
    br %ok9, t10, fail
t10:
    ; Function-pointer specialization: two distinct comparators on [40, 10, 30, 20]
    ; cmp_lt pairs: (40<10)=0, (10<30)=1, (30<20)=0 => 1
    ; cmp_gt pairs: (40>10)=1, (10>30)=0, (30>20)=1 => 2
    %a1 = addr @g_arr1
    %a2 = addr @g_arr2
    %flt = addr @cmp_lt
    %fgt = addr @cmp_gt
    %c1 = call @count_pairs_outer(%a1, 4, %flt)
    %c2 = call @count_pairs_outer(%a2, 4, %fgt)
    %ok10 = cmp_eq.i32 %c1, 1
    br %ok10, t11, fail
t11:
    %ok11 = cmp_eq.i32 %c2, 2
    br %ok11, t12, fail
t12:
    ; Runtime-selected callback via volatile load exercises generic exported entry
    %slot = addr @g_cb_slot
    store.ptr %fgt, %slot, align 8 [volatile]
    %dyn = load.ptr %slot, align 8 [volatile]
    %c3 = call @count_pairs_outer(%a1, 4, %dyn)
    %ok12 = cmp_eq.i32 %c3, 2
    br %ok12, t13, fail
t13:
    ; Self-recursive callback specialization: rec_fold_cmp(5, cmp_lt) == 5, (5, cmp_gt) == 0
    %rc1 = call @rec_fold_cmp(5, %flt)
    %rc2 = call @rec_fold_cmp(5, %fgt)
    %ok13 = cmp_eq.i32 %rc1, 5
    br %ok13, t14, fail
t14:
    %ok14 = cmp_eq.i32 %rc2, 0
    br %ok14, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
