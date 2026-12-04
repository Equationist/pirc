// Regression B7b [HIGH-1]: PIC18/PIC16 atomic ops must save/disable/restore INTCON.GIE
// Exercises i8 and i16 atomic_load, atomic_store, atomic_rmw (all ops), and atomic_cmpxchg.
target "pic18-unknown-elf"

@cell16 = global i16 = 100, align 2
@cell8  = global i8  = 20, align 1

export func @test_atomic_ld16(%p: ptr) -> i16 cc "c" nounwind {
.entry:
    %v = atomic_load.i16 %p [seq_cst]
    ret %v
}

export func @test_atomic_st16(%p: ptr, %v: i16) -> void cc "c" nounwind {
.entry:
    atomic_store.i16 %v, %p [seq_cst]
    ret
}

export func @test_atomic_rmw16(%p: ptr, %v: i16) -> i16 cc "c" nounwind {
.entry:
    %r0 = atomic_rmw.add.i16 %p, %v [seq_cst]
    %r1 = atomic_rmw.sub.i16 %p, 3 [seq_cst]
    %r2 = atomic_rmw.or.i16 %p, 1 [seq_cst]
    %r3 = atomic_rmw.xor.i16 %p, 2 [seq_cst]
    %r4 = atomic_rmw.and.i16 %p, 255 [seq_cst]
    %r5 = atomic_rmw.xchg.i16 %p, %r0 [seq_cst]
    %s0 = add.i16 %r1, %r2 [wrap]
    %s1 = add.i16 %r3, %r4 [wrap]
    %s2 = add.i16 %s0, %s1 [wrap]
    %s3 = add.i16 %s2, %r5 [wrap]
    ret %s3
}

export func @test_atomic_cas16(%p: ptr, %exp: i16, %des: i16) -> i16 cc "c" nounwind {
.entry:
    %old, %ok = atomic_cmpxchg.i16 %p, %exp, %des [seq_cst, seq_cst]
    %ok16 = zext.i16 %ok
    %sum = add.i16 %old, %ok16 [wrap]
    ret %sum
}

export func @main() -> i16 cc "c" nounwind {
.entry:
    %p16 = addr @cell16
    %p8  = addr @cell8

    // 16-bit load / store / rmw / cas
    %v0 = call @test_atomic_ld16(%p16)
    call @test_atomic_st16(%p16, 50)
    %r1 = call @test_atomic_rmw16(%p16, 7)
    // After test_atomic_rmw16: cell16 was restored to 50 via xchg(%r0)
    %c_fail = call @test_atomic_cas16(%p16, 99, 77)
    %c_ok   = call @test_atomic_cas16(%p16, 50, 77)
    %v1 = atomic_load.i16 %p16 [seq_cst]

    // 8-bit load / store / rmw / cas
    atomic_store.i8 30, %p8 [seq_cst]
    %o8 = atomic_rmw.add.i8 %p8, 12 [seq_cst]
    %c8_old, %c8_ok = atomic_cmpxchg.i8 %p8, 42, 99 [seq_cst, seq_cst]
    %v8 = atomic_load.i8 %p8 [seq_cst]

    // Check expected values:
    // v0==100, c_fail==50+0==50, c_ok==50+1==51, v1==77, o8==30, c8_old==42, c8_ok==1, v8==99
    %e0 = cmp_eq.i16 %v0, 100
    %e1 = cmp_eq.i16 %c_fail, 50
    %e2 = cmp_eq.i16 %c_ok, 51
    %e3 = cmp_eq.i16 %v1, 77
    %e4 = cmp_eq.i8 %o8, 30
    %e5 = cmp_eq.i8 %c8_old, 42
    %e6 = cmp_eq.i8 %v8, 99
    %k0 = and.i8 %e0, %e1
    %k1 = and.i8 %e2, %e3
    %k2 = and.i8 %e4, %e5
    %k3 = and.i8 %e6, %c8_ok
    %a0 = and.i8 %k0, %k1
    %a1 = and.i8 %k2, %k3
    %all = and.i8 %a0, %a1
    %r1_nz = cmp_ne.i16 %r1, 0
    %ok = and.i8 %all, %r1_nz
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
