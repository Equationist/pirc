; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Comprehensive Intel 8086 Real Mode (i8086-unknown-elf, 16-bit Little-Endian) test:
; Exercises authentic 8086 MUL/IMUL/DIV/IDIV, mul_wide, add_ovf/sub_ovf/mul_ovf,
; add_carry/sub_borrow, shifts & rotates (const 1..3, 8, and variable CL),
; CISC folded memory-operand ALU/RMW, spill-slot promotion to DI, signed/unsigned
; boundary comparisons, little-endian layout, stack args, indirect calls,
; JMP [bx+LJT] switch tables, dynamic alloca, CLI/STI atomics & CAS,
; 32/64-bit wide ints, soft-float f32/f64, varargs/printf, and exceptions.

.target "i8086-unknown-elf"

.data @g_arr, array(4, i16), align 2
    .i16 100
    .i16 -200
    .i16 300
    .i16 -400
.enddata

.data @g_atomic16, i16, align 2
    .i16 10
.enddata

.data @g_atomic8, i8, align 1
    .i8 5
.enddata

.rodata @fmt_res, align 1
    .bytes "i8086=%d %u %ld %d %u\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c", nounwind
.proc extern @__pir_unwind_resume (%exn: ptr) : void, cc "c", noreturn

.sig @FnAdd6 (i16, i16, i16, i16, i16, i16) : i16, cc "c"

.proc @add6 (%a: i16, %b: i16, %c: i16, %d: i16, %e: i16, %f: i16) : i16, cc "c", nounwind, noinline
entry:
    %s1 = add.i16 %a, %b
    %s2 = add.i16 %s1, %c
    %s3 = add.i16 %s2, %d
    %s4 = add.i16 %s3, %e
    %s5 = add.i16 %s4, %f
    ret %s5
.endproc

.proc @test_hw_math (%ua: i16, %ub: i16, %sa: i16, %sb: i16) : i16, nounwind, noinline
entry:
    %uq = div_u.i16 %ua, %ub
    %ur = rem_u.i16 %ua, %ub
    %sq = div_s.i16 %sa, %sb
    %sr = rem_s.i16 %sa, %sb
    %m_lo, %m_hi = mul_wide_s.i16 %sa, %sb
    %u_lo, %u_hi = mul_wide_u.i16 %ua, %ub
    %ao_v, %ao_f = add_ovf_s.i16 32760, 20
    %so_v, %so_f = sub_ovf_u.i16 5, 10
    %mo_v, %mo_f = mul_ovf_s.i16 1000, 100
    %ac_v, %ac_c = add_carry.i16 65530, 10, 1
    %sb_v, %sb_b = sub_borrow.i16 3, 5, 1
    %t0 = add.i16 %uq, %ur
    %t1 = add.i16 %t0, %sq
    %t2 = add.i16 %t1, %sr
    %t3 = add.i16 %t2, %m_lo
    %t4 = add.i16 %t3, %m_hi
    %t5 = add.i16 %t4, %u_lo
    %t6 = add.i16 %t5, %u_hi
    %t7 = add.i16 %t6, %ao_v
    %t8 = add.i16 %t7, %so_v
    %t9 = add.i16 %t8, %mo_v
    %t10 = add.i16 %t9, %ac_v
    %t11 = add.i16 %t10, %sb_v
    %f0 = zext.i16 %ao_f
    %f1 = zext.i16 %so_f
    %f2 = zext.i16 %mo_f
    %f3 = zext.i16 %ac_c
    %f4 = zext.i16 %sb_b
    %t12 = add.i16 %t11, %f0
    %t13 = add.i16 %t12, %f1
    %t14 = add.i16 %t13, %f2
    %t15 = add.i16 %t14, %f3
    %t16 = add.i16 %t15, %f4
    ret %t16
.endproc

.proc @test_shifts_rots (%x: i16, %sh: i16, %b: i8, %sh8: i8) : i16, nounwind, noinline
entry:
    %s1 = shl.i16 %x, 1
    %s3 = shl.i16 %x, 3
    %s8 = shr.i16 %x, 8
    %a5 = sar.i16 %x, 5
    %rl1 = rotl.i16 %x, 1
    %rr8 = rotr.i16 %x, 8
    %rlv = rotl.i16 %x, %sh
    %rrv = rotr.i16 %x, %sh
    %slv = shl.i16 %x, %sh
    %suv = shr.i16 %x, %sh
    %ssv = sar.i16 %x, %sh
    %rl8 = rotl.i8 %b, %sh8
    %rr8b = rotr.i8 %b, %sh8
    %rl8_16 = zext.i16 %rl8
    %rr8_16 = zext.i16 %rr8b
    %t0 = add.i16 %s1, %s3
    %t1 = add.i16 %t0, %s8
    %t2 = add.i16 %t1, %a5
    %t3 = add.i16 %t2, %rl1
    %t4 = add.i16 %t3, %rr8
    %t5 = add.i16 %t4, %rlv
    %t6 = add.i16 %t5, %rrv
    %t7 = add.i16 %t6, %slv
    %t8 = add.i16 %t7, %suv
    %t9 = add.i16 %t8, %ssv
    %t10 = add.i16 %t9, %rl8_16
    %t11 = add.i16 %t10, %rr8_16
    ret %t11
.endproc

.proc @sw_test (%x: i16) : i16, nounwind, noinline
entry:
    switch.i16 %x, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
    .endswitch
c0:
    ret 11
c1:
    ret 22
c2:
    ret 33
c3:
    ret 44
c4:
    ret 55
def:
    ret 99
.endproc

.proc @test_dyn_alloca (%n: i16) : i16, nounwind, noinline
entry:
    %buf = alloca_dyn %n, align 2
    jmp loop(0, 0)
loop (%i: i16, %acc: i16):
    %done = cmp_ge_s.i16 %i, %n
    br %done, exit, body
body:
    %p = ptr_add.i16 %buf, %i
    %v = trunc.i8 %i
    %v1 = add.i8 %v, 1
    store.i8 %v1, %p, align 1
    %lv = load.i8 %p, align 1
    %lv16 = zext.i16 %lv
    %acc2 = add.i16 %acc, %lv16
    %i2 = add.i16 %i, 1
    jmp loop(%i2, %acc2)
exit:
    ret %acc
.endproc

.proc @may_throw (%do_t: i16) : i16, noinline
entry:
    %c = cmp_ne.i16 %do_t, 0
    br %c, do_throw, ok
do_throw:
    %e = inttoptr.ptr 77
    call @__pir_unwind_resume(%e)
    trap
ok:
    ret 123
.endproc

.proc export @main () : i16, cc "c"
entry:
    ; 1. Runtime hardware div/rem/mul_wide/ovf/carry
    %hw_m = call @test_hw_math(65000, 251, -12345, 37)

    ; 2. Runtime shifts & rotates
    %sh_r = call @test_shifts_rots(-12340, 5, 173, 3)

    ; 3. Signed/unsigned boundary comparisons (0x8000 vs 0x7FFF)
    %smin = const.i16 -32768
    %smax = const.i16 32767
    %c_lt_s = cmp_lt_s.i16 %smin, %smax
    %c_gt_u = cmp_gt_u.i16 %smin, %smax
    %c_ok   = and.i8 %c_lt_s, %c_gt_u
    %c_ok16 = zext.i16 %c_ok

    ; 4. Little-endian byte layout check (0x1234 -> p[0]==0x34=52, p[1]==0x12=18)
    %le_slot = alloca i16, align 2
    store.i16 4660, %le_slot, align 2
    %b0 = load.i8 %le_slot, align 1
    %p1 = ptr_add.i16 %le_slot, 1
    %b1 = load.i8 %p1, align 1
    %le_ok0 = cmp_eq.i8 %b0, 52
    %le_ok1 = cmp_eq.i8 %b1, 18
    %le_ok  = and.i8 %le_ok0, %le_ok1
    %le_16  = zext.i16 %le_ok

    ; 5. Stack arguments (6 args -> 3 in AX/DX/CX + 3 on stack) + indirect call
    %fp = addr @add6
    %sum6 = call_indirect @FnAdd6, %fp(1, 2, 3, 4, 5, 6)

    ; 6. Switch jump table (JMP [bx+LJT])
    %sw0 = call @sw_test(0)
    %sw3 = call @sw_test(3)
    %sw9 = call @sw_test(9)
    %sw_sum = add.i16 %sw0, %sw3
    %sw_tot = add.i16 %sw_sum, %sw9

    ; 7. Dynamic alloca (sum 1..8 = 36)
    %dyn = call @test_dyn_alloca(8)

    ; 8. Atomics (8-bit and 16-bit RMW + CAS)
    %pa16 = addr @g_atomic16
    %old16 = atomic_rmw.add.i16 %pa16, 7 [seq_cst]
    %cas_old, %cas_ok = atomic_cmpxchg.i16 %pa16, 17, 42 [seq_cst, seq_cst]
    %new16 = atomic_load.i16 %pa16 [seq_cst]
    %pa8 = addr @g_atomic8
    %old8 = atomic_rmw.xor.i8 %pa8, 3 [seq_cst]
    %new8 = atomic_load.i8 %pa8 [seq_cst]

    ; 9. 32-bit, 64-bit, soft-float + printf
    %v32_a = const.i32 100000
    %v32_b = const.i32 3456
    %v32_s = add.i32 %v32_a, %v32_b
    %v64_a = const.i64 5000000000
    %v64_b = const.i64 1234567
    %v64_s = add.i64 %v64_a, %v64_b
    %v64_lo = trunc.i16 %v64_s
    %fa = const.f32 12.5
    %fb = const.f32 3.5
    %fc = fadd.f32 %fa, %fb
    %fi = fptosi.i16 %fc

    ; 10. Exception invoke / catch
    invoke @may_throw(1), then normal(ret), unwind caught(exn)
normal (%nv: i16):
    jmp after_exc(%nv)
caught (%ev: ptr):
    %ei = ptrtoint.i16 %ev
    jmp after_exc(%ei)
after_exc (%exc_r: i16):
    %fmt = addr @fmt_res
    %p1_32 = sext.i32 %hw_m
    %p2_32 = zext.i32 %sh_r
    %p4_32 = sext.i32 %fi
    %p5_32 = zext.i32 %v64_lo
    call @printf(%fmt, %p1_32, %p2_32, %v32_s, %p4_32, %p5_32)

    ; Combine all checks into deterministic exit code (0..127)
    %t0 = add.i16 %hw_m, %sh_r
    %t1 = add.i16 %t0, %c_ok16
    %t2 = add.i16 %t1, %le_16
    %t3 = add.i16 %t2, %sum6
    %t4 = add.i16 %t3, %sw_tot
    %t5 = add.i16 %t4, %dyn
    %t6 = add.i16 %t5, %old16
    %t7 = add.i16 %t6, %cas_old
    %t8 = add.i16 %t7, %new16
    %o8_16 = zext.i16 %old8
    %n8_16 = zext.i16 %new8
    %t9 = add.i16 %t8, %o8_16
    %t10 = add.i16 %t9, %n8_16
    %t11 = add.i16 %t10, %exc_r
    %co16 = zext.i16 %cas_ok
    %t12 = add.i16 %t11, %co16
    %t13 = add.i16 %t12, %v64_lo
    %res = and.i16 %t13, 127
    ret %res
.endproc
