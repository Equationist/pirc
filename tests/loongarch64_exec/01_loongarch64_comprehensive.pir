// Comprehensive LoongArch64 (LP64D) backend test:
// dense switch, 64-bit & 128-bit mul.d/mulh.du + __udivti3, LP64D hardware FPU
// (uitofp/fptosi/fptoui saturating u64), amadd_db.d/ll.d/sc.d & sub-word ll.w/sc.w atomics,
// div_s.i64 [wrap] INT64_MIN / -1.

target "loongarch64-unknown-elf"

@g_atom64 = global i64 = 1000000000000, align 8
@g_atom32 = global i32 = 100, align 4
@g_atom16 = global i16 = 200, align 2
@g_atom8  = global i8  = 10, align 1

func @dense_sw(%x: i64) -> i64 cc "c" [nounwind] {
.entry:
    switch.i64 %x, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4
    ]
.c0: ret 11
.c1: ret 22
.c2: ret 33
.c3: ret 44
.c4: ret 55
.def: ret 99
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    // 1. Dense switch
    %sw0 = call @dense_sw(3)
    %sw1 = call @dense_sw(77)
    %sws = add.i64 %sw0, %sw1 [wrap]
    %ok1 = cmp_eq.i64 %sws, 143
    br %ok1, .t2, .f1
.f1: ret 1

.t2:
    // 2. 64-bit & 128-bit arithmetic (mul.d/mulh.du + __udivti3)
    %a128 = const.i128 1000000000000000000
    %b128 = const.i128 1000000000
    %p128 = mul.i128 %a128, %b128 [wrap]
    %q128 = div_u.i128 %p128, %b128 [trap]
    %ok2  = cmp_eq.i128 %q128, %a128
    br %ok2, .t3, .f2
.f2: ret 2

.t3:
    // 3. LP64D hardware FPU: uitofp.f64 (u64 >= 2^63) + saturating fptosi/fptoui i64
    %bigu = const.i64 -4096
    %uf   = uitofp.f64 %bigu
    %back = fptoui.i64 %uf [sat]
    %ok3a = cmp_eq.i64 %back, -4096
    %negf = const.f64 -1e30
    %satn = fptosi.i64 %negf [sat]
    %ok3b = cmp_eq.i64 %satn, -9223372036854775808
    %posf = const.f64 1e30
    %satp = fptoui.i64 %posf [sat]
    %ok3c = cmp_eq.i64 %satp, -1
    %ok3ab = and.i8 %ok3a, %ok3b
    %ok3   = and.i8 %ok3ab, %ok3c
    br %ok3, .t4, .f3
.f3: ret 3

.t4:
    // 4. Hardware amadd_db.d/ll.d/sc.d 64-bit + sub-word 8-bit/16-bit ll.w/sc.w atomics
    %p64 = addr @g_atom64
    %o64 = atomic_rmw.add.i64 %p64, 500 [seq_cst]
    %old64, %cok64 = atomic_cmpxchg.i64 %p64, 1000000000500, 1000000001000 [seq_cst, seq_cst]
    %cur64 = atomic_load.i64 %p64 [seq_cst]
    %p16 = addr @g_atom16
    %o16 = atomic_rmw.add.i16 %p16, 25 [seq_cst]
    %c16 = atomic_load.i16 %p16 [seq_cst]
    %p8  = addr @g_atom8
    %o8  = atomic_rmw.add.i8 %p8, 5 [seq_cst]
    %old8, %cok8 = atomic_cmpxchg.i8 %p8, 15, 42 [seq_cst, seq_cst]
    %c8  = atomic_load.i8 %p8 [seq_cst]
    %ok4a = cmp_eq.i64 %o64, 1000000000000
    %ok4b = cmp_eq.i64 %old64, 1000000000500
    %ok4c = cmp_eq.i64 %cur64, 1000000001000
    %ok4d = cmp_eq.i16 %c16, 225
    %ok4e = cmp_eq.i8  %c8, 42
    %ok4f = cmp_eq.i8  %old8, 15
    %m1 = and.i8 %ok4a, %ok4b
    %m2 = and.i8 %ok4c, %ok4d
    %m3 = and.i8 %ok4e, %ok4f
    %m4 = and.i8 %m1, %m2
    %m5 = and.i8 %m3, %m4
    %m6 = and.i8 %m5, %cok64
    %ok4 = and.i8 %m6, %cok8
    br %ok4, .t5, .f4
.f4: ret 4

.t5:
    // 5. div_s.i64 [wrap] INT64_MIN / -1
    %mn = const.i64 -9223372036854775808
    %m1v = const.i64 -1
    %dw = div_s.i64 %mn, %m1v [wrap]
    %rw = rem_s.i64 %mn, %m1v [wrap]
    %ok5a = cmp_eq.i64 %dw, -9223372036854775808
    %ok5b = cmp_eq.i64 %rw, 0
    %ok5  = and.i8 %ok5a, %ok5b
    br %ok5, .done, .f5
.f5: ret 5

.done:
    ret 0
}
