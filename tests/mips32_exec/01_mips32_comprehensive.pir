// Comprehensive MIPS32r2 backend stress test: 32/64-bit arithmetic, mul_wide,
// div/rem [wrap], hardware CP1 FPU, sat/trap float->int, ll/sc atomics, dense switch.

target "mips-unknown-elf"

@g_atom32 = global i32 = 100, align 4
@g_atom8  = global i8  = 10, align 1

func @dense_sw(%x: i32) -> i32 cc "c" [nounwind] {
.entry:
    switch.i32 %x, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4,
        5 -> .c5
    ]
.c0: ret 11
.c1: ret 22
.c2: ret 33
.c3: ret 44
.c4: ret 55
.c5: ret 66
.def: ret 99
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    // 1. Dense switch jump table
    %sw0 = call @dense_sw(3)
    %sw1 = call @dense_sw(99)
    %sws = add.i32 %sw0, %sw1 [wrap]
    %ok1 = cmp_eq.i32 %sws, 143
    br %ok1, .t2, .f1
.f1: ret 1

.t2:
    // 2. 64-bit multiply/divide/rem
    %a64 = const.i64 1234567890123
    %b64 = const.i64 98765
    %q64 = div_s.i64 %a64, %b64 [trap]
    %r64 = rem_s.i64 %a64, %b64 [trap]
    %chk = mul.i64 %q64, %b64 [wrap]
    %rec = add.i64 %chk, %r64 [wrap]
    %ok2 = cmp_eq.i64 %rec, %a64
    br %ok2, .t3, .f2
.f2: ret 2

.t3:
    // 3. Hardware CP1 FPU + saturating fptosi/fptoui + uitofp
    %bigu = const.i32 -100
    %uf   = uitofp.f64 %bigu
    %back = fptoui.i32 %uf [sat]
    %ok3a = cmp_eq.i32 %back, -100
    %negf = const.f64 -1e20
    %satn = fptosi.i32 %negf [sat]
    %ok3b = cmp_eq.i32 %satn, -2147483648
    %sat0 = fptoui.i32 %negf [sat]
    %ok3c = cmp_eq.i32 %sat0, 0
    %ok3ab = and.i8 %ok3a, %ok3b
    %ok3   = and.i8 %ok3ab, %ok3c
    br %ok3, .t4, .f3
.f3: ret 3

.t4:
    // 4. Hardware ll/sc 32-bit & 8-bit atomics
    %p32 = addr @g_atom32
    %o32 = atomic_rmw.add.i32 %p32, 25 [seq_cst]
    %old, %cok = atomic_cmpxchg.i32 %p32, 125, 200 [seq_cst, seq_cst]
    %cur = atomic_load.i32 %p32 [seq_cst]
    %p8  = addr @g_atom8
    %o8  = atomic_rmw.add.i8 %p8, 5 [seq_cst]
    %c8  = atomic_load.i8 %p8 [seq_cst]
    %c8w = zext.i32 %c8
    %ok4a = cmp_eq.i32 %o32, 100
    %ok4b = cmp_eq.i32 %old, 125
    %ok4c = cmp_eq.i32 %cur, 200
    %ok4d = cmp_eq.i32 %c8w, 15
    %m1   = and.i8 %ok4a, %ok4b
    %m2   = and.i8 %ok4c, %ok4d
    %m3   = and.i8 %m1, %m2
    %ok4  = and.i8 %m3, %cok
    br %ok4, .t5, .f4
.f4: ret 4

.t5:
    // 5. div_s [wrap] INT32_MIN / -1
    %mn  = const.i32 -2147483648
    %m1v = const.i32 -1
    %dw  = div_s.i32 %mn, %m1v [wrap]
    %rw  = rem_s.i32 %mn, %m1v [wrap]
    %ok5a = cmp_eq.i32 %dw, -2147483648
    %ok5b = cmp_eq.i32 %rw, 0
    %ok5  = and.i8 %ok5a, %ok5b
    br %ok5, .done, .f5
.f5: ret 5

.done:
    ret 0
}
