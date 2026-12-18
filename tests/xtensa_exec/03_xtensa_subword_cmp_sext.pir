; Regression test for Xtensa sub-word (i8/i16) load/sext/cmp/const/atomic_rmw upper-bit consistency.
; Covers:
;   - sext.i32(load.i8) and sext.i16(load.i8) compared against -17, -1, -128 (fused br & materialized cmp)
;   - direct cmp_*.i8 on load.i8 against negative immediates and const.i8 values
;   - sext.i32(load.i16) and direct cmp_*.i16 (aligned & unaligned) against -321, -1, -32768
;   - wrapping i8/i16 arithmetic (dirty upper register bits) compared against negative/positive constants
;   - stack-slot (alloca) load.i8 / load.i16 with sext
;   - switch.i8 / switch.i16 with negative cases
;   - atomic_rmw min_s/max_s/min_u/max_u on i8/i16

.type @Arr5I8, array, 5, i8
.type @Arr5I16, array, 5, i16

.data @g_i8_vals, @Arr5I8, align 1
    .i8 -17
    .i8 -1
    .i8 -128
    .i8 0
    .i8 127
.enddata

.data @g_i16_vals, @Arr5I16, align 2
    .i16 -321
    .i16 -1
    .i16 -32768
    .i16 0
    .i16 32767
.enddata

.data @g_unaligned_i16, @Arr5I8, align 1
    .i8 0
    .i8 0xbf
    .i8 0xfe
    .i8 0x00
    .i8 0x80
.enddata

.data @g_rmw_i8, i8, align 1
    .i8 -17
.enddata

.data @g_rmw_i16, i16, align 2
    .i16 -321
.enddata

; Direct reproducer: if ((int32_t)(*p) != -17) return 1;
.proc @check_load_i8_sext_m17 (%p: ptr) : i32, cc "c", nounwind, noinline
entry:
    %tag = load.i8 %p, align 1
    %ext = sext.i32 %tag
    %neq = cmp_ne.i32 %ext, -17
    br %neq, bad, ok
bad:
    ret 1
ok:
    ret 0
.endproc

; Check sext.i32(load.i8) against -17, -1, -128, 0, 127 (fused & materialized & ordered)
.proc @check_load_i8_sext_all (%base: ptr) : i32, cc "c", nounwind, noinline
entry:
    %p0 = ptr_add.i32 %base, 0
    %v0 = load.i8 %p0, align 1
    %s0 = sext.i32 %v0
    %c0 = cmp_ne.i32 %s0, -17
    br %c0, fail(1), n1
n1:
    %lt0 = cmp_lt_s.i32 %s0, 0
    br %lt0, n2, fail(2)
n2:
    %p1 = ptr_add.i32 %base, 1
    %v1 = load.i8 %p1, align 1
    %s1 = sext.i32 %v1
    %c1 = cmp_eq.i32 %s1, -1
    %c1z = zext.i32 %c1
    %c1ok = cmp_eq.i32 %c1z, 1
    br %c1ok, n3, fail(3)
n3:
    %p2 = ptr_add.i32 %base, 2
    %v2 = load.i8 %p2, align 1
    %s2 = sext.i32 %v2
    %c2 = cmp_ne.i32 %s2, -128
    br %c2, fail(4), n4
n4:
    %s2_lt = cmp_lt_s.i32 %s2, -17
    br %s2_lt, n5, fail(5)
n5:
    ; sext i8 -> i16 -> i32
    %v0b = load.i8 %p0, align 1
    %h0 = sext.i16 %v0b
    %w0 = sext.i32 %h0
    %c5 = cmp_ne.i32 %w0, -17
    br %c5, fail(6), n6
n6:
    ; Positive 127 must stay +127
    %p4 = ptr_add.i32 %base, 4
    %v4 = load.i8 %p4, align 1
    %s4 = sext.i32 %v4
    %c6 = cmp_ne.i32 %s4, 127
    br %c6, fail(7), ok
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc

; Direct i8 comparisons against negative immediates and const.i8 values
.proc @check_direct_cmp_i8 (%base: ptr) : i32, cc "c", nounwind, noinline
entry:
    %p0 = ptr_add.i32 %base, 0
    %v0 = load.i8 %p0, align 1
    %k_m17 = const.i8 -17
    %k_m1  = const.i8 -1
    %k_m128 = const.i8 -128

    ; Fused cmp_ne.i8 against immediate -17
    %c0 = cmp_ne.i8 %v0, -17
    br %c0, fail(10), n1
n1:
    ; Fused cmp_eq.i8 against const.i8 -17
    %c1 = cmp_eq.i8 %v0, %k_m17
    br %c1, n2, fail(11)
n2:
    ; Materialized cmp_eq.i8 against -17
    %m0 = cmp_eq.i8 %v0, -17
    %m0z = zext.i32 %m0
    %m0ok = cmp_eq.i32 %m0z, 1
    br %m0ok, n3, fail(12)
n3:
    ; Signed vs unsigned ordering on -17 vs 0 and -17 vs -1
    %p1 = ptr_add.i32 %base, 1
    %v1 = load.i8 %p1, align 1
    %lt_s = cmp_lt_s.i8 %v0, %k_m1
    br %lt_s, n4, fail(13)
n4:
    %lt_s0 = cmp_lt_s.i8 %v0, 0
    br %lt_s0, n5, fail(14)
n5:
    ; Unsigned: -17 (239) >u 127, and -1 (255) >u -17 (239)
    %gt_u = cmp_gt_u.i8 %v0, 127
    br %gt_u, n6, fail(15)
n6:
    %lt_u = cmp_lt_u.i8 %v0, %v1
    br %lt_u, n7, fail(16)
n7:
    ; -128 checks
    %p2 = ptr_add.i32 %base, 2
    %v2 = load.i8 %p2, align 1
    %c7 = cmp_ne.i8 %v2, %k_m128
    br %c7, fail(17), n8
n8:
    %le_s = cmp_le_s.i8 %v2, -128
    br %le_s, n9, fail(18)
n9:
    %ge_s = cmp_ge_s.i8 %v2, -127
    br %ge_s, fail(19), ok
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc

; i16 load + sext + direct cmp (aligned and unaligned)
.proc @check_load_i16_all (%base: ptr, %ubase: ptr) : i32, cc "c", nounwind, noinline
entry:
    %p0 = ptr_add.i32 %base, 0
    %v0 = load.i16 %p0, align 2
    %s0 = sext.i32 %v0
    %c0 = cmp_ne.i32 %s0, -321
    br %c0, fail(20), n1
n1:
    %p2 = ptr_add.i32 %base, 4
    %v2 = load.i16 %p2, align 2
    %s2 = sext.i32 %v2
    %c1 = cmp_ne.i32 %s2, -32768
    br %c1, fail(21), n2
n2:
    ; Direct cmp_*.i16 against negative immediate & const.i16
    %v0b = load.i16 %p0, align 2
    %k_m321 = const.i16 -321
    %c2 = cmp_ne.i16 %v0b, -321
    br %c2, fail(22), n3
n3:
    %c3 = cmp_eq.i16 %v0b, %k_m321
    br %c3, n4, fail(23)
n4:
    %c4 = cmp_lt_s.i16 %v0b, 0
    br %c4, n5, fail(24)
n5:
    %c5 = cmp_gt_u.i16 %v0b, 32767
    br %c5, n6, fail(25)
n6:
    ; Unaligned load.i16 at offset 1 (-321 = 0xFEBF) and offset 3 (-32768 = 0x8000)
    %up0 = ptr_add.i32 %ubase, 1
    %uv0 = load.i16 %up0, align 1
    %us0 = sext.i32 %uv0
    %c6 = cmp_ne.i32 %us0, -321
    br %c6, fail(26), n7
n7:
    %up1 = ptr_add.i32 %ubase, 3
    %uv1 = load.i16 %up1, align 1
    %c7 = cmp_ne.i16 %uv1, -32768
    br %c7, fail(27), ok
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc

; Stack-slot alloca load.i8 and load.i16 with sext (exercises MI_LOAD_SLOT path)
.proc @check_alloca_subword (%a: i32, %b: i32) : i32, cc "c", nounwind, noinline
entry:
    %s8 = alloca i8, align 1
    %s16 = alloca i16, align 2
    %t8 = trunc.i8 %a
    %t16 = trunc.i16 %b
    store.i8 %t8, %s8, align 1
    store.i16 %t16, %s16, align 2
    %l8 = load.i8 %s8, align 1
    %e8 = sext.i32 %l8
    %c0 = cmp_ne.i32 %e8, -17
    br %c0, fail(30), n1
n1:
    %l16 = load.i16 %s16, align 2
    %e16 = sext.i32 %l16
    %c1 = cmp_ne.i32 %e16, -321
    br %c1, fail(31), ok
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc

; Computed wrapping i8/i16 arithmetic producing dirty upper register bits
.proc @check_wrapping_arith (%x: i32, %y: i32) : i32, cc "c", nounwind, noinline
entry:
    ; x = 200 (0xC8), y = 39 (0x27) -> x + y = 239 = -17 as i8 (but 0x000000EF)
    ; x = 200, z = 295 (0x127) -> (i8)200 + (i8)39 with dirty upper bits: 0x127 + 0xC8 = 0x1EF -> low 8 bits = 0xEF (-17)!
    %a8 = trunc.i8 %x
    %b8 = trunc.i8 %y
    %sum8 = add.i8 %a8, %b8
    ; sum8 has 0x1EF in register (dirty bit 8!)
    %c0 = cmp_ne.i8 %sum8, -17
    br %c0, fail(40), n1
n1:
    %k_m17 = const.i8 -17
    %c1 = cmp_eq.i8 %sum8, %k_m17
    br %c1, n2, fail(41)
n2:
    ; Signed compare on dirty-upper i8: -17 <s 0 and -17 >s -128
    %c2 = cmp_lt_s.i8 %sum8, 0
    br %c2, n3, fail(42)
n3:
    %c3 = cmp_gt_s.i8 %sum8, -128
    br %c3, n4, fail(43)
n4:
    ; Unsigned compare on dirty-upper i8: 0xEF <u 0xFF (if bit 8 leaked, 0x1EF >u 0xFF!)
    %c4 = cmp_lt_u.i8 %sum8, -1
    br %c4, n5, fail(44)
n5:
    ; Wrap to 0: sum8 + 17 = 0x200 -> low 8 bits == 0!
    %z8 = add.i8 %sum8, 17
    %c5 = cmp_eq.i8 %z8, 0
    br %c5, n6, fail(45)
n6:
    ; Materialized cmp_eq.i8 on dirty-upper wrap-to-zero
    %mz = cmp_eq.i8 %z8, 0
    %mzz = zext.i32 %mz
    %c6 = cmp_eq.i32 %mzz, 1
    br %c6, n7, fail(46)
n7:
    ; Wrapping i16: 0x18000 + 0x7EBF = 0x1FEBF -> low 16 bits = 0xFEBF (-321)
    %big1 = add.i32 %x, 98104
    %big2 = add.i32 %y, 32152
    %a16 = trunc.i16 %big1
    %b16 = trunc.i16 %big2
    %sum16 = add.i16 %a16, %b16
    %c7 = cmp_ne.i16 %sum16, -321
    br %c7, fail(47), n8
n8:
    %c8 = cmp_lt_s.i16 %sum16, 0
    br %c8, n9, fail(48)
n9:
    %c9 = cmp_lt_u.i16 %sum16, -1
    br %c9, n10, fail(49)
n10:
    ; Wrap i16 to 0: sum16 + 321 -> 0x20000 -> low 16 bits == 0!
    %z16 = add.i16 %sum16, 321
    %c10 = cmp_eq.i16 %z16, 0
    br %c10, ok, fail(50)
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc

; switch.i8 and switch.i16 with negative cases on loaded values
.proc @check_switch_subword (%p8: ptr, %p16: ptr) : i32, cc "c", nounwind, noinline
entry:
    %v8 = load.i8 %p8, align 1
    switch.i8 %v8, fail8
        .case -128, fail8
        .case -17, sw16
        .case -1, fail8
    .endswitch
sw16:
    %v16 = load.i16 %p16, align 2
    switch.i16 %v16, fail16
        .case -32768, fail16
        .case -321, ok
        .case -1, fail16
    .endswitch
ok:
    ret 0
fail8:
    ret 60
fail16:
    ret 61
.endproc

; atomic_rmw min_s/max_s/min_u/max_u on i8 and i16
.proc @check_atomic_rmw_subword (%p8: ptr, %p16: ptr) : i32, cc "c", nounwind, noinline
entry:
    ; *p8 starts at -17 (0xEF). min_s(-17, 5) must stay -17!
    %k5_8 = const.i8 5
    %old0 = atomic_rmw.min_s.i8 %p8, %k5_8 [seq_cst]
    %cur0 = load.i8 %p8, align 1
    %c0 = cmp_ne.i8 %cur0, -17
    br %c0, fail(70), n1
n1:
    ; max_s(-17, 5) must become 5!
    %old1 = atomic_rmw.max_s.i8 %p8, %k5_8 [seq_cst]
    %cur1 = load.i8 %p8, align 1
    %c1 = cmp_ne.i8 %cur1, 5
    br %c1, fail(71), n2
n2:
    ; max_u(5, -17=239) must become 239 (-17)!
    %km17_8 = const.i8 -17
    %old2 = atomic_rmw.max_u.i8 %p8, %km17_8 [seq_cst]
    %cur2 = load.i8 %p8, align 1
    %c2 = cmp_ne.i8 %cur2, -17
    br %c2, fail(72), n3
n3:
    ; *p16 starts at -321. min_s(-321, 10) must stay -321!
    %k10_16 = const.i16 10
    %old3 = atomic_rmw.min_s.i16 %p16, %k10_16 [seq_cst]
    %cur3 = load.i16 %p16, align 2
    %c3 = cmp_ne.i16 %cur3, -321
    br %c3, fail(73), n4
n4:
    ; max_s(-321, 10) must become 10!
    %old4 = atomic_rmw.max_s.i16 %p16, %k10_16 [seq_cst]
    %cur4 = load.i16 %p16, align 2
    %c4 = cmp_ne.i16 %cur4, 10
    br %c4, fail(74), ok
ok:
    ret 0
fail (%code: i32):
    ret %code
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r0 = call @check_load_i8_sext_m17(@g_i8_vals)
    %b0 = cmp_ne.i32 %r0, 0
    br %b0, done(%r0), t1
t1:
    %r1 = call @check_load_i8_sext_all(@g_i8_vals)
    %b1 = cmp_ne.i32 %r1, 0
    br %b1, done(%r1), t2
t2:
    %r2 = call @check_direct_cmp_i8(@g_i8_vals)
    %b2 = cmp_ne.i32 %r2, 0
    br %b2, done(%r2), t3
t3:
    %r3 = call @check_load_i16_all(@g_i16_vals, @g_unaligned_i16)
    %b3 = cmp_ne.i32 %r3, 0
    br %b3, done(%r3), t4
t4:
    %r4 = call @check_alloca_subword(0x1EF, 0x1FEBF)
    %b4 = cmp_ne.i32 %r4, 0
    br %b4, done(%r4), t5
t5:
    %r5 = call @check_wrapping_arith(200, 295)
    %b5 = cmp_ne.i32 %r5, 0
    br %b5, done(%r5), t6
t6:
    %r6 = call @check_switch_subword(@g_i8_vals, @g_i16_vals)
    %b6 = cmp_ne.i32 %r6, 0
    br %b6, done(%r6), t7
t7:
    %r7 = call @check_atomic_rmw_subword(@g_rmw_i8, @g_rmw_i16)
    jmp done(%r7)
done (%rc: i32):
    ret %rc
.endproc
