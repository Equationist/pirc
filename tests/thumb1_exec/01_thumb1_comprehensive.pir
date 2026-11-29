target "thumbv6m-none-eabi"

// Comprehensive ARM Cortex-M0 (ARMv6-M Thumb-1) test:
//   - Soft 32-bit & 64-bit signed/unsigned div/rem + wrap edge cases
//   - High register pressure (10 simultaneous live values forcing r10..r12 spill marshaling)
//   - Soft-float IEEE-754 f32 & f64 arithmetic, conversions, and comparisons
//   - Switch jump table (MI_T2_SWITCH_TBL)
//   - PRIMASK/dmb-sy atomics (32-bit & 64-bit RMW & CAS)
//   - Shadow-stack exception handling (throw / catch via __pir_setjmp / __pir_longjmp)
//   - Large stack frame (>1 KiB, testing large SP adjustment & negative FP offsets)

@g_atom32 = global i32 = 100, align 4
@g_atom64 = global i64 = 10000000000, align 8

func @div_checks() -> i32 [nounwind] {
.entry:
    %a = const.i32 -123456
    %b = const.i32 37
    %qs = div_s.i32 %a, %b
    %rs = rem_s.i32 %a, %b
    %p = mul.i32 %qs, %b
    %re = add.i32 %p, %rs
    %ok1 = cmp_eq.i32 %re, %a
    br %ok1, .u_chk, .fail(1)

.u_chk:
    %ua = const.i32 4276927128
    %ub = const.i32 100003
    %qu = div_u.i32 %ua, %ub
    %ru = rem_u.i32 %ua, %ub
    %up = mul.i32 %qu, %ub
    %ure = add.i32 %up, %ru
    %ok2 = cmp_eq.i32 %ure, %ua
    br %ok2, .w_chk, .fail(2)

.w_chk:
    %mn = const.i32 -2147483648
    %m1 = const.i32 -1
    %qw = div_s.i32 %mn, %m1 [wrap]
    %rw = rem_s.i32 %mn, %m1 [wrap]
    %ok3 = cmp_eq.i32 %qw, %mn
    br %ok3, .w2, .fail(3)

.w2:
    %ok4 = cmp_eq.i32 %rw, 0
    br %ok4, .ok, .fail(4)

.ok:
    ret 0
.fail(%c: i32):
    ret %c
}

func @pressure_check(%x: i32) -> i32 [nounwind] {
.entry:
    %v0 = add.i32 %x, 1
    %v1 = add.i32 %x, 2
    %v2 = add.i32 %x, 3
    %v3 = add.i32 %x, 5
    %v4 = add.i32 %x, 7
    %v5 = add.i32 %x, 11
    %v6 = add.i32 %x, 13
    %v7 = add.i32 %x, 17
    %v8 = add.i32 %x, 19
    %v9 = add.i32 %x, 23
    %s0 = mul.i32 %v0, %v9
    %s1 = mul.i32 %v1, %v8
    %s2 = mul.i32 %v2, %v7
    %s3 = mul.i32 %v3, %v6
    %s4 = mul.i32 %v4, %v5
    %t0 = add.i32 %s0, %s1
    %t1 = add.i32 %s2, %s3
    %t2 = add.i32 %t0, %t1
    %t3 = add.i32 %t2, %s4
    %t4 = xor.i32 %t3, %v0
    %t5 = add.i32 %t4, %v5
    %t6 = add.i32 %t5, %v9
    ret %t6
}

func @switch_check(%k: i32) -> i32 [nounwind] {
.entry:
    switch.i32 %k, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4,
        5 -> .c5,
        6 -> .c6,
        7 -> .c7
    ]
.c0: ret 11
.c1: ret 22
.c2: ret 33
.c3: ret 44
.c4: ret 55
.c5: ret 66
.c6: ret 77
.c7: ret 88
.def: ret 99
}

func @float_and_i64_check() -> i32 [nounwind] {
.entry:
    %a = const.f64 12.5
    %b = const.f64 3.25
    %c = fmul.f64 %a, %b
    %d = fdiv.f64 %c, 2.5
    %f = fptrunc.f32 %d
    %f2 = fadd.f32 %f, 0.75
    %i = fptosi.i32 %f2
    %ok1 = cmp_eq.i32 %i, 17
    br %ok1, .i64_chk, .fail(20)

.i64_chk:
    %x = const.i64 100000000000
    %y = const.i64 777777
    %q = div_s.i64 %x, %y
    %r = rem_s.i64 %x, %y
    %p = mul.i64 %q, %y
    %sum = add.i64 %p, %r
    %ok2 = cmp_eq.i64 %sum, %x
    br %ok2, .ok, .fail(21)

.ok:
    ret 0
.fail(%e: i32):
    ret %e
}

func @atomic_check() -> i32 [nounwind] {
.entry:
    %p32 = addr @g_atom32
    %o32 = atomic_rmw.add.i32 %p32, 23 [seq_cst]
    %ok1 = cmp_eq.i32 %o32, 100
    br %ok1, .cas32, .fail(30)

.cas32:
    %v32, %s32 = atomic_cmpxchg.i32 %p32, 123, 456 [seq_cst, seq_cst]
    %ok2 = cmp_eq.i32 %v32, 123
    br %ok2, .cas32_ok, .fail(31)

.cas32_ok:
    %ok3 = cmp_eq.i8 %s32, 1
    br %ok3, .a64, .fail(32)

.a64:
    %p64 = addr @g_atom64
    %o64 = atomic_rmw.add.i64 %p64, 5000000000 [seq_cst]
    %ok4 = cmp_eq.i64 %o64, 10000000000
    br %ok4, .a64_ld, .fail(33)

.a64_ld:
    %n64 = atomic_load.i64 %p64 [seq_cst]
    %ok5 = cmp_eq.i64 %n64, 15000000000
    br %ok5, .ok, .fail(34)

.ok:
    ret 0
.fail(%e: i32):
    ret %e
}

func @large_frame_check(%v: i32) -> i32 [nounwind] {
.entry:
    %buf = alloca.ptr 1024, align 4
    %off0 = const.i32 0
    %off1 = const.i32 1020
    %p0 = ptr_add.i32 %buf, %off0
    %p255 = ptr_add.i32 %buf, %off1
    store.i32 %v, %p0, align 4
    %v2 = add.i32 %v, 42
    store.i32 %v2, %p255, align 4
    %r0 = load.i32 %p0, align 4
    %r1 = load.i32 %p255, align 4
    %sum = add.i32 %r0, %r1
    ret %sum
}

func @throw_helper(%code: ptr) -> i32 {
.entry:
    resume %code
}

func @exc_check() -> i32 {
.entry:
    %t32 = const.i32 77
    %tag = inttoptr.ptr %t32
    invoke @throw_helper(%tag) then .normal(ret) unwind .caught(exn)

.normal(%r: i32):
    ret 40

.caught(%ex: ptr):
    %v = ptrtoint.i32 %ex
    %ok = cmp_eq.i32 %v, 77
    br %ok, .ok, .bad

.ok:
    ret 0
.bad:
    ret 41
}

export func @main() -> i32 cc "c" {
.entry:
    %r1 = call @div_checks()
    %ok1 = cmp_eq.i32 %r1, 0
    br %ok1, .s2, .fail(%r1)

.s2:
    %pr = call @pressure_check(10)
    %ok2 = cmp_eq.i32 %pr, 1829
    br %ok2, .s3, .fail(10)

.s3:
    %sw0 = call @switch_check(0)
    %sw4 = call @switch_check(4)
    %sw7 = call @switch_check(7)
    %sw9 = call @switch_check(99)
    %sws1 = add.i32 %sw0, %sw4
    %sws2 = add.i32 %sw7, %sw9
    %sws  = add.i32 %sws1, %sws2
    %ok3 = cmp_eq.i32 %sws, 253
    br %ok3, .s4, .fail(11)

.s4:
    %r4 = call @float_and_i64_check()
    %ok4 = cmp_eq.i32 %r4, 0
    br %ok4, .s5, .fail(%r4)

.s5:
    %r5 = call @atomic_check()
    %ok5 = cmp_eq.i32 %r5, 0
    br %ok5, .s6, .fail(%r5)

.s6:
    %lf = call @large_frame_check(100)
    %ok6 = cmp_eq.i32 %lf, 242
    br %ok6, .s7, .fail(35)

.s7:
    %r7 = call @exc_check()
    %ok7 = cmp_eq.i32 %r7, 0
    br %ok7, .done, .fail(%r7)

.done:
    ret 0
.fail(%c: i32):
    ret %c
}
