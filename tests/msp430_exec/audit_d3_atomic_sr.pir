// Regression D3: MSP430 atomic ops save/restore SR (push r2; dint; nop; ...; pop r2)
// with proper stack nesting (including save_r12 inside push r2/pop r2) instead of eint.
target "msp430-unknown-elf"

@g16 = global i16 = 100, align 2
@g8  = global i8 = 20, align 1

func @test_atomics(%a: i16, %b: i16, %c: i16) -> i16 cc "c" noinline nounwind {
.entry:
    %p16 = addr @g16
    %p8  = addr @g8

    atomic_store.i16 %a, %p16 [seq_cst]
    %o0 = atomic_rmw.add.i16 %p16, %b [seq_cst]
    %o1 = atomic_rmw.sub.i16 %p16, %c [seq_cst]
    %o2 = atomic_rmw.xor.i16 %p16, 15 [seq_cst]
    %o3 = atomic_rmw.min_s.i16 %p16, 200 [seq_cst]
    %o4 = atomic_rmw.xchg.i16 %p16, 77 [seq_cst]
    %co1, %ok1 = atomic_cmpxchg.i16 %p16, 77, 88 [seq_cst, seq_cst]
    %co2, %ok2 = atomic_cmpxchg.i16 %p16, 77, 99 [seq_cst, seq_cst]
    %l16 = atomic_load.i16 %p16 [seq_cst]

    atomic_store.i8 10, %p8 [seq_cst]
    %b0 = atomic_rmw.add.i8 %p8, 5 [seq_cst]
    %bc, %bok = atomic_cmpxchg.i8 %p8, 15, 42 [seq_cst, seq_cst]
    %l8 = atomic_load.i8 %p8 [seq_cst]

    %t0 = add.i16 %o0, %o1 [wrap]
    %t1 = add.i16 %t0, %o2 [wrap]
    %t2 = add.i16 %t1, %o3 [wrap]
    %t3 = add.i16 %t2, %o4 [wrap]
    %t4 = add.i16 %t3, %co1 [wrap]
    %t5 = add.i16 %t4, %co2 [wrap]
    %t6 = add.i16 %t5, %l16 [wrap]
    %z1 = zext.i16 %ok1
    %z2 = zext.i16 %ok2
    %z3 = zext.i16 %b0
    %z4 = zext.i16 %bc
    %z5 = zext.i16 %bok
    %z6 = zext.i16 %l8
    %u0 = add.i16 %z1, %z2 [wrap]
    %u1 = add.i16 %u0, %z3 [wrap]
    %u2 = add.i16 %u1, %z4 [wrap]
    %u3 = add.i16 %u2, %z5 [wrap]
    %u4 = add.i16 %u3, %z6 [wrap]
    %res = add.i16 %t6, %u4 [wrap]
    ret %res
}

export func @main() -> i16 cc "c" nounwind {
.entry:
    %r = call @test_atomics(50, 30, 10)
    // o0=50, o1=80, o2=70, o3=73 (70^15), o4=73, co1=77(ok1=1), co2=88(ok2=0), l16=88
    // b0=10, bc=15(bok=1), l8=42
    // sum = 50+80+70+73+73+77+88+88 + 1+0+10+15+1+42 = 599 + 69 = 668
    %ok = cmp_eq.i16 %r, 668
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
