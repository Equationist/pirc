; EXPECT_RET: 0
; Regression tests for Audit C2 (i386 asm & encoder correctness):
; 1. i386_asm.c: ADD/SUB/INC/DEC followed by signed/unsigned comparisons against 0
;    must NOT elide `test r, r` when OF or CF is consumed (e.g., 0x7FFFFFFF + 1 < 0,
;    0x80000000 - 1 >= 0, 0xFFFFFFFF + 2 >u 0).
; 2. i386_asm.c: `i386_asm_flags_live_after` must scan past non-CF readers before
;    lowering `add/sub +/-1` to `inc/dec`.
; 3. i386_asm.c & i386_encode.c: 8-bit store of esi/edi must not clobber the base
;    pointer when value and base alias (`*(uint8_t *)p = (uint8_t)(uintptr_t)p`).
.target "aarch64-apple-darwin"

.proc @add_ovf_lt0 (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %s = add.i32 %a, %b
    %lt = cmp_lt_s.i32 %s, 0
    %r = zext.i32 %lt
    ret %r
.endproc

.proc @inc_ovf_lt0 (%a: i32) : i32, nounwind, noinline
entry:
    %s = add.i32 %a, 1
    %lt = cmp_lt_s.i32 %s, 0
    %le = cmp_le_s.i32 %s, 0
    %ge = cmp_ge_s.i32 %s, 0
    %gt = cmp_gt_s.i32 %s, 0
    %t0 = zext.i32 %lt
    %t1 = zext.i32 %le
    %t2 = zext.i32 %ge
    %t3 = zext.i32 %gt
    %r0 = shl.i32 %t0, 0
    %r1 = shl.i32 %t1, 1
    %r2 = shl.i32 %t2, 2
    %r3 = shl.i32 %t3, 3
    %m0 = or.i32 %r0, %r1
    %m1 = or.i32 %r2, %r3
    %res = or.i32 %m0, %m1
    ret %res
.endproc

.proc @dec_ovf_gt0 (%a: i32) : i32, nounwind, noinline
entry:
    %s = sub.i32 %a, 1
    %gt = cmp_gt_s.i32 %s, 0
    %ge = cmp_ge_s.i32 %s, 0
    %lt = cmp_lt_s.i32 %s, 0
    %t0 = zext.i32 %gt
    %t1 = zext.i32 %ge
    %t2 = zext.i32 %lt
    %m0 = add.i32 %t0, %t1
    %m1 = shl.i32 %t2, 2
    %res = add.i32 %m0, %m1
    ret %res
.endproc

.proc @add_carry_gtu0 (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %u = add.i32 %a, %b
    %gtu = cmp_gt_u.i32 %u, 0
    %leu = cmp_le_u.i32 %u, 0
    %t0 = zext.i32 %gtu
    %t1 = zext.i32 %leu
    %r1 = shl.i32 %t1, 1
    %res = or.i32 %t0, %r1
    ret %res
.endproc

.proc @sub_borrow_gtu0 (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %u = sub.i32 %a, %b
    %gtu = cmp_gt_u.i32 %u, 0
    %r = zext.i32 %gtu
    ret %r
.endproc

.proc @i64_inc_dec_carry (%x: i64) : i64, nounwind, noinline
entry:
    %a = add.i64 %x, 1
    %b = sub.i64 %a, 1
    %c = add.i64 %b, 1
    ret %c
.endproc

.proc @noop_barrier () : void, nounwind, noinline
entry:
    ret
.endproc

.proc @self_base_alias (%d0: i32, %p: ptr) : i32, nounwind, noinline
entry:
    %i = ptrtoint.i32 %p
    %b = trunc.i8 %i
    call @noop_barrier()
    store.i8 %b, %p, align 1
    %p1 = ptr_add.i32 %p, 1
    store.i8 %b, %p1, align 1
    %l0 = load.i8 %p, align 1
    %l1 = load.i8 %p1, align 1
    %e0 = cmp_eq.i8 %l0, %b
    %e1 = cmp_eq.i8 %l1, %b
    %z0 = zext.i32 %e0
    %z1 = zext.i32 %e1
    %ok = and.i32 %z0, %z1
    %r = add.i32 %ok, %d0
    ret %r
.endproc

.proc @self_base_callee_saved (%p0: ptr, %p1: ptr, %p2: ptr) : i32, nounwind, noinline
entry:
    %i0 = ptrtoint.i32 %p0
    %b0 = trunc.i8 %i0
    %i1 = ptrtoint.i32 %p1
    %b1 = trunc.i8 %i1
    %i2 = ptrtoint.i32 %p2
    %b2 = trunc.i8 %i2
    call @noop_barrier()
    store.i8 %b0, %p0, align 1
    store.i8 %b1, %p1, align 1
    store.i8 %b2, %p2, align 1
    %l0 = load.i8 %p0, align 1
    %l1 = load.i8 %p1, align 1
    %l2 = load.i8 %p2, align 1
    %e0 = cmp_eq.i8 %l0, %b0
    %e1 = cmp_eq.i8 %l1, %b1
    %e2 = cmp_eq.i8 %l2, %b2
    %z0 = zext.i32 %e0
    %z1 = zext.i32 %e1
    %z2 = zext.i32 %e2
    %m0 = and.i32 %z0, %z1
    %m1 = and.i32 %m0, %z2
    ret %m1
.endproc

.proc @self_base_store8 (%p0: ptr, %p1: ptr, %p2: ptr, %p3: ptr, %p4: ptr, %p5: ptr) : i32, nounwind, noinline
entry:
    %i0 = ptrtoint.i32 %p0
    %i1 = ptrtoint.i32 %p1
    %i2 = ptrtoint.i32 %p2
    %i3 = ptrtoint.i32 %p3
    %i4 = ptrtoint.i32 %p4
    %i5 = ptrtoint.i32 %p5
    %b0 = trunc.i8 %i0
    %b1 = trunc.i8 %i1
    %b2 = trunc.i8 %i2
    %b3 = trunc.i8 %i3
    %b4 = trunc.i8 %i4
    %b5 = trunc.i8 %i5
    store.i8 %b0, %p0, align 1
    store.i8 %b1, %p1, align 1
    store.i8 %b2, %p2, align 1
    store.i8 %b3, %p3, align 1
    store.i8 %b4, %p4, align 1
    store.i8 %b5, %p5, align 1
    %p4_1 = ptr_add.i32 %p4, 1
    %p5_1 = ptr_add.i32 %p5, 1
    store.i8 %b4, %p4_1, align 1
    store.i8 %b5, %p5_1, align 1
    %l0 = load.i8 %p0, align 1
    %l1 = load.i8 %p1, align 1
    %l2 = load.i8 %p2, align 1
    %l3 = load.i8 %p3, align 1
    %l4 = load.i8 %p4, align 1
    %l5 = load.i8 %p5, align 1
    %l4_1 = load.i8 %p4_1, align 1
    %l5_1 = load.i8 %p5_1, align 1
    %e0 = cmp_eq.i8 %l0, %b0
    %e1 = cmp_eq.i8 %l1, %b1
    %e2 = cmp_eq.i8 %l2, %b2
    %e3 = cmp_eq.i8 %l3, %b3
    %e4 = cmp_eq.i8 %l4, %b4
    %e5 = cmp_eq.i8 %l5, %b5
    %e6 = cmp_eq.i8 %l4_1, %b4
    %e7 = cmp_eq.i8 %l5_1, %b5
    %z0 = zext.i32 %e0
    %z1 = zext.i32 %e1
    %z2 = zext.i32 %e2
    %z3 = zext.i32 %e3
    %z4 = zext.i32 %e4
    %z5 = zext.i32 %e5
    %z6 = zext.i32 %e6
    %z7 = zext.i32 %e7
    %a0 = and.i32 %z0, %z1
    %a1 = and.i32 %z2, %z3
    %a2 = and.i32 %z4, %z5
    %a3 = and.i32 %z6, %z7
    %a4 = and.i32 %a0, %a1
    %a5 = and.i32 %a2, %a3
    %r = and.i32 %a4, %a5
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @add_ovf_lt0(2147483647, 1)
    %ok1 = cmp_eq.i32 %r1, 1
    br %ok1, t2, fail1
t2:
    %r2 = call @inc_ovf_lt0(2147483647)
    %ok2 = cmp_eq.i32 %r2, 3
    br %ok2, t3, fail2
t3:
    %r3 = call @dec_ovf_gt0(-2147483648)
    %ok3 = cmp_eq.i32 %r3, 2
    br %ok3, t4, fail3
t4:
    %r4 = call @add_carry_gtu0(-1, 2)
    %ok4 = cmp_eq.i32 %r4, 1
    br %ok4, t5, fail4
t5:
    %r5 = call @sub_borrow_gtu0(0, 1)
    %ok5 = cmp_eq.i32 %r5, 1
    br %ok5, t6, fail5
t6:
    %r6 = call @i64_inc_dec_carry(4294967295)
    %ok6 = cmp_eq.i64 %r6, 4294967296
    br %ok6, t7, fail6
t7:
    %buf = alloca array(16, i8), align 4
    %p0 = ptr_add.i32 %buf, 0
    %p1 = ptr_add.i32 %buf, 2
    %p2 = ptr_add.i32 %buf, 4
    %p3 = ptr_add.i32 %buf, 6
    %p4 = ptr_add.i32 %buf, 8
    %p5 = ptr_add.i32 %buf, 10
    %r7 = call @self_base_store8(%p0, %p1, %p2, %p3, %p4, %p5)
    %ok7 = cmp_eq.i32 %r7, 1
    br %ok7, t8, fail7
t8:
    %r8 = call @self_base_callee_saved(%p0, %p1, %p2)
    %ok8 = cmp_eq.i32 %r8, 1
    br %ok8, t9, fail8
t9:
    %r9 = call @self_base_alias(10, %p0)
    %ok9 = cmp_eq.i32 %r9, 11
    br %ok9, pass, fail9
pass:
    ret 0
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
fail6:
    ret 6
fail7:
    ret 7
fail8:
    ret 8
fail9:
    ret 9
.endproc
