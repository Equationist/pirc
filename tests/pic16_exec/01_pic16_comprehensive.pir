; Comprehensive Microchip PIC16 Enhanced Mid-Range (pic16-unknown-elf) Backend Test Suite
; Exercises: 8/16/32/64-bit ALU, software __mulhi3 & const-mul strength reduction,
; division/remainder, 1-TCY LSLF/LSRF/ASRF shifts, signed/unsigned compares,
; native BRW switch tables, CALLW indirect calls, MOVIW/MOVWI frame access,
; recursion, stack args, register spills, atomics, varargs & soft-float.

.target "pic16-unknown-elf"

.sig @unary_fn (%x: i16) : i16, nounwind

.rodata @fmt_ok, align 1
    .bytes "PIC16=%d,%d,%d,%d,%d\n", 0
.enddata
.data @atom_val, i16, align 2
    .i16 100
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c", nounwind

.proc @add8_test (%a: i8, %b: i8) : i8, nounwind
entry:
    %s = add.i8 %a, %b
    %d = sub.i8 %s, 3
    %x = xor.i8 %d, 85
    %l = shl.i8 %x, 2
    %r = shr.i8 %l, 1
    ret %r
.endproc

.proc @mul_test (%a: i16, %b: i16) : i32, nounwind
entry:
    %a32 = sext.i32 %a
    %b32 = sext.i32 %b
    %p = mul.i32 %a32, %b32
    ret %p
.endproc

.proc @switch_test (%x: i16) : i16, nounwind
entry:
    switch.i16 %x, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
    .endswitch
c0:
    ret 10
c1:
    ret 23
c2:
    ret 37
c3:
    ret 51
c4:
    ret 68
c5:
    ret 99
def:
    ret -1
.endproc

.proc @fn_inc (%x: i16) : i16, nounwind
entry:
    %r = add.i16 %x, 7
    ret %r
.endproc

.proc @fn_dbl (%x: i16) : i16, nounwind
entry:
    %r = mul.i16 %x, 3
    ret %r
.endproc

.proc @apply_twice (%f: ptr, %v: i16) : i16, nounwind
entry:
    %v1 = call_indirect @unary_fn, %f(%v)
    %v2 = call_indirect @unary_fn, %f(%v1)
    ret %v2
.endproc

.proc @fib (%n: i16) : i16, nounwind
entry:
    %le = cmp_le_s.i16 %n, 1
    br %le, base, rec
base:
    ret %n
rec:
    %n1 = sub.i16 %n, 1
    %n2 = sub.i16 %n, 2
    %f1 = call @fib(%n1)
    %f2 = call @fib(%n2)
    %s = add.i16 %f1, %f2
    ret %s
.endproc

.proc @sum6 (%a: i16, %b: i16, %c: i16, %d: i16, %e: i16, %f: i16) : i16, nounwind
entry:
    %s1 = add.i16 %a, %b
    %s2 = add.i16 %c, %d
    %s3 = add.i16 %e, %f
    %s4 = add.i16 %s1, %s2
    %s5 = add.i16 %s4, %s3
    ret %s5
.endproc

.proc @spill_pressure (%x: i16) : i16, nounwind
entry:
    %v0 = add.i16 %x, 1
    %v1 = add.i16 %x, 2
    %v2 = add.i16 %x, 3
    %v3 = add.i16 %x, 4
    %v4 = add.i16 %x, 5
    %v5 = add.i16 %x, 6
    %v6 = add.i16 %x, 7
    %v7 = add.i16 %x, 8
    %v8 = add.i16 %x, 9
    %v9 = add.i16 %x, 10
    %c = call @fn_inc(%v0)
    %a0 = add.i16 %c, %v1
    %a1 = add.i16 %a0, %v2
    %a2 = add.i16 %a1, %v3
    %a3 = add.i16 %a2, %v4
    %a4 = add.i16 %a3, %v5
    %a5 = add.i16 %a4, %v6
    %a6 = add.i16 %a5, %v7
    %a7 = add.i16 %a6, %v8
    %a8 = add.i16 %a7, %v9
    ret %a8
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r8 = call @add8_test(40, 25)
    %r8i = zext.i16 %r8
    %mw = call @mul_test(-1234, 567)
    %mw_ok = cmp_eq.i32 %mw, -699678
    br %mw_ok, t_div, fail1
t_div:
    %q1 = div_s.i16 -1000, 17
    %m1 = rem_s.i16 -1000, 17
    %q2 = div_u.i16 50000, 123
    %m2 = rem_u.i16 50000, 123
    %chk1 = add.i16 %q1, %m1
    %chk2 = add.i16 %q2, %m2
    %div_s = add.i16 %chk1, %chk2
    %sw0 = call @switch_test(3)
    %sw1 = call @switch_test(9)
    %finc = addr @fn_inc
    %fdbl = addr @fn_dbl
    %ic1 = call @apply_twice(%finc, 5)
    %ic2 = call @apply_twice(%fdbl, 6)
    %sw_tot0 = add.i16 %sw0, %sw1
    %sw_tot1 = add.i16 %sw_tot0, %ic1
    %sw_tot = add.i16 %sw_tot1, %ic2
    %f8 = call @fib(8)
    %s6 = call @sum6(1, 2, 3, 4, 5, 6)
    %sp = call @spill_pressure(10)
    %ap = addr @atom_val
    %old1 = atomic_rmw.add.i16 %ap, 25 [seq_cst]
    %old2, %ok2 = atomic_cmpxchg.i16 %ap, 125, 200 [seq_cst, seq_cst]
    %fin_a = atomic_load.i16 %ap [seq_cst]
    %at_ok = cmp_eq.i16 %fin_a, 200
    br %at_ok, t_fp, fail2
t_fp:
    %fa = const.f32 12.5
    %fb = const.f32 3.5
    %fc = fadd.f32 %fa, %fb
    %fi = fptosi.i32 %fc
    %fi16 = trunc.i16 %fi
    %fmt = addr @fmt_ok
    %p1 = sext.i32 %r8i
    %p2 = sext.i32 %div_s
    %p3 = sext.i32 %sw_tot
    %t4 = add.i16 %f8, %s6
    %t4b = add.i16 %t4, %sp
    %p4 = sext.i32 %t4b
    %p5 = sext.i32 %fi16
    call @printf(%fmt, %p1, %p2, %p3, %p4, %p5)
    ret 0
fail1:
    ret 1
fail2:
    ret 2
.endproc
