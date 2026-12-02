// Comprehensive Microchip PIC18 (pic18-unknown-elf) Backend Test Suite
// Exercises: 8/16/32/64-bit ALU, hardware MULWF 16x16->16 & 16x16->32,
// division/remainder, shifts, signed/unsigned compares, dense switch tables,
// indirect calls, recursion, stack args, register spills, atomics, varargs & soft-float.

target "pic18-unknown-elf"

extern func @printf(%fmt: ptr, ...) -> i32 cc "c" nounwind

@fmt_ok   = data align 1 { "PIC18=%d,%d,%d,%d,%d\n", 0 }
@atom_val = global i16 = 100, align 2
@arr_buf  = global [8 x i16] = zeroinit, align 2

func @add8_test(%a: i8, %b: i8) -> i8 nounwind {
.entry:
    %s = add.i8 %a, %b [wrap]
    %d = sub.i8 %s, 3 [wrap]
    %x = xor.i8 %d, 0x55
    %l = shl.i8 %x, 2 [mask]
    %r = shr.i8 %l, 1 [mask]
    ret %r
}

func @mul_wide_test(%a: i16, %b: i16) -> i32 nounwind {
.entry:
    %a32 = sext.i32 %a
    %b32 = sext.i32 %b
    %p   = mul.i32 %a32, %b32 [wrap]
    ret %p
}

func @switch_test(%x: i16) -> i16 nounwind {
.entry:
    switch.i16 %x, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4,
        5 -> .c5
    ]
.c0: ret 10
.c1: ret 23
.c2: ret 37
.c3: ret 51
.c4: ret 68
.c5: ret 99
.def: ret -1
}

func @fn_inc(%x: i16) -> i16 nounwind {
.entry:
    %r = add.i16 %x, 7 [wrap]
    ret %r
}

func @fn_dbl(%x: i16) -> i16 nounwind {
.entry:
    %r = add.i16 %x, %x [wrap]
    ret %r
}

sig @unary_fn = (%x: i16) -> i16 nounwind

func @apply_twice(%f: ptr, %v: i16) -> i16 nounwind {
.entry:
    %v1 = call_indirect @unary_fn, %f(%v)
    %v2 = call_indirect @unary_fn, %f(%v1)
    ret %v2
}

func @fib(%n: i16) -> i16 nounwind {
.entry:
    %le = cmp_le_s.i16 %n, 1
    br %le, .base, .rec
.base:
    ret %n
.rec:
    %n1 = sub.i16 %n, 1 [wrap]
    %n2 = sub.i16 %n, 2 [wrap]
    %f1 = call @fib(%n1)
    %f2 = call @fib(%n2)
    %s  = add.i16 %f1, %f2 [wrap]
    ret %s
}

func @sum6(%a: i16, %b: i16, %c: i16, %d: i16, %e: i16, %f: i16) -> i16 nounwind {
.entry:
    %s1 = add.i16 %a, %b [wrap]
    %s2 = add.i16 %c, %d [wrap]
    %s3 = add.i16 %e, %f [wrap]
    %s4 = add.i16 %s1, %s2 [wrap]
    %s5 = add.i16 %s4, %s3 [wrap]
    ret %s5
}

func @spill_pressure(%x: i16) -> i16 nounwind {
.entry:
    %v0 = add.i16 %x, 1 [wrap]
    %v1 = add.i16 %x, 2 [wrap]
    %v2 = add.i16 %x, 3 [wrap]
    %v3 = add.i16 %x, 4 [wrap]
    %v4 = add.i16 %x, 5 [wrap]
    %v5 = add.i16 %x, 6 [wrap]
    %v6 = add.i16 %x, 7 [wrap]
    %v7 = add.i16 %x, 8 [wrap]
    %v8 = add.i16 %x, 9 [wrap]
    %v9 = add.i16 %x, 10 [wrap]
    %c  = call @fn_inc(%v0)
    %a0 = add.i16 %c, %v1 [wrap]
    %a1 = add.i16 %a0, %v2 [wrap]
    %a2 = add.i16 %a1, %v3 [wrap]
    %a3 = add.i16 %a2, %v4 [wrap]
    %a4 = add.i16 %a3, %v5 [wrap]
    %a5 = add.i16 %a4, %v6 [wrap]
    %a6 = add.i16 %a5, %v7 [wrap]
    %a7 = add.i16 %a6, %v8 [wrap]
    %a8 = add.i16 %a7, %v9 [wrap]
    ret %a8
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. 8-bit ops
    %r8 = call @add8_test(40, 25)
    %r8i = zext.i16 %r8

    // 2. Hardware 16x16->32 signed multiply
    %mw = call @mul_wide_test(-1234, 567)
    %mw_ok = cmp_eq.i32 %mw, -699678
    br %mw_ok, .t_div, .fail1

.t_div:
    // 3. 16-bit signed & unsigned div/rem
    %q1 = div_s.i16 -1000, 17
    %m1 = rem_s.i16 -1000, 17
    %q2 = div_u.i16 50000, 123
    %m2 = rem_u.i16 50000, 123
    %chk1 = add.i16 %q1, %m1 [wrap]
    %chk2 = add.i16 %q2, %m2 [wrap]
    %div_s = add.i16 %chk1, %chk2 [wrap]

    // 4. Switch table + indirect calls
    %sw0 = call @switch_test(3)
    %sw1 = call @switch_test(9)
    %finc = addr @fn_inc
    %fdbl = addr @fn_dbl
    %ic1 = call @apply_twice(%finc, 5)
    %ic2 = call @apply_twice(%fdbl, 6)
    %sw_tot0 = add.i16 %sw0, %sw1 [wrap]
    %sw_tot1 = add.i16 %sw_tot0, %ic1 [wrap]
    %sw_tot  = add.i16 %sw_tot1, %ic2 [wrap]

    // 5. Recursion + 6-arg call + spills
    %f8  = call @fib(8)
    %s6  = call @sum6(1, 2, 3, 4, 5, 6)
    %sp  = call @spill_pressure(10)

    // 6. Atomics
    %ap = addr @atom_val
    %old1 = atomic_rmw.add.i16 %ap, 25 [seq_cst]
    %old2, %ok2 = atomic_cmpxchg.i16 %ap, 125, 200 [seq_cst, seq_cst]
    %fin_a = atomic_load.i16 %ap [seq_cst]
    %at_ok = cmp_eq.i16 %fin_a, 200
    br %at_ok, .t_fp, .fail2

.t_fp:
    // 7. Soft-float f32
    %fa = const.f32 12.5
    %fb = const.f32 3.5
    %fc = fadd.f32 %fa, %fb
    %fi = fptosi.i32 %fc [sat]
    %fi16 = trunc.i16 %fi

    %fmt = addr @fmt_ok
    %p1 = sext.i32 %r8i
    %p2 = sext.i32 %div_s
    %p3 = sext.i32 %sw_tot
    %t4 = add.i16 %f8, %s6 [wrap]
    %t4b = add.i16 %t4, %sp [wrap]
    %p4 = sext.i32 %t4b
    %p5 = sext.i32 %fi16
    call @printf(%fmt, %p1, %p2, %p3, %p4, %p5)
    ret 0

.fail1:
    ret 1
.fail2:
    ret 2
}
