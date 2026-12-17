.target "riscv32ec-unknown-elf"

.data @g_a8, i8, align 1
    .i8 10
.enddata
.data @g_a16, i16, align 2
    .i16 1000
.enddata
.data @g_a32, i32, align 4
    .i32 100
.enddata
.data @g_a64, i64, align 8
    .i64 4294967300
.enddata

; Dense switch with negative min_val
.proc @sw_neg (%x: i32) : i32, cc "c", nounwind
entry:
    switch.i32 %x, def
        .case -3, c0
        .case -2, c1
        .case -1, c2
        .case 0, c3
        .case 1, c4
        .case 2, c5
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
c5:
    ret 66
def:
    ret 99
.endproc

; Dense switch with large min_val > 2048 (forces li + sub in MI_RV32_SWITCH_TBL)
.proc @sw_hi (%x: i32) : i32, cc "c", nounwind
entry:
    switch.i32 %x, def
        .case 5000, c0
        .case 5001, c1
        .case 5002, c2
        .case 5003, c3
        .case 5004, c4
    .endswitch
c0:
    ret 7
c1:
    ret 14
c2:
    ret 21
c3:
    ret 28
c4:
    ret 35
def:
    ret 0
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1B atomic RMW & CAS
    %p8 = addr @g_a8
    %o8a = atomic_rmw.add.i8 %p8, 5 [seq_cst]
    %o8b = atomic_rmw.xor.i8 %p8, 3 [acq_rel]
    %o8c, %ok8_1 = atomic_cmpxchg.i8 %p8, 12, 77 [seq_cst, acquire]
    %o8d, %ok8_2 = atomic_cmpxchg.i8 %p8, 12, 99 [seq_cst, acquire]
    %f8 = atomic_load.i8 %p8 [acquire]
    %c1a = cmp_eq.i8 %o8a, 10
    %c1b = cmp_eq.i8 %o8b, 15
    %c1c = cmp_eq.i8 %o8c, 12
    %c1d = cmp_eq.i8 %ok8_1, 1
    %c1e = cmp_eq.i8 %o8d, 77
    %c1f = cmp_eq.i8 %ok8_2, 0
    %c1g = cmp_eq.i8 %f8, 77
    %k1 = and.i8 %c1a, %c1b
    %k2 = and.i8 %c1c, %c1d
    %k3 = and.i8 %c1e, %c1f
    %k12 = and.i8 %k1, %k2
    %k123 = and.i8 %k12, %k3
    %ok1 = and.i8 %k123, %c1g
    br %ok1, t2, fail1
t2:
    ; 2B atomic RMW & CAS
    %p16 = addr @g_a16
    %o16a = atomic_rmw.sub.i16 %p16, 250 [seq_cst]
    %o16b = atomic_rmw.or.i16 %p16, 5 [seq_cst]
    %o16c, %ok16 = atomic_cmpxchg.i16 %p16, 751, 2048 [seq_cst, acquire]
    %f16 = atomic_load.i16 %p16 [acquire]
    %c2a = cmp_eq.i16 %o16a, 1000
    %c2b = cmp_eq.i16 %o16b, 750
    %c2c = cmp_eq.i16 %o16c, 751
    %c2d = cmp_eq.i8 %ok16, 1
    %c2e = cmp_eq.i16 %f16, 2048
    %m1 = and.i8 %c2a, %c2b
    %m2 = and.i8 %c2c, %c2d
    %m12 = and.i8 %m1, %m2
    %ok2 = and.i8 %m12, %c2e
    br %ok2, t3, fail2
t3:
    ; 4B atomic RMW & CAS
    %p32 = addr @g_a32
    %o32a = atomic_rmw.add.i32 %p32, 50 [seq_cst]
    %o32b = atomic_rmw.and.i32 %p32, 127 [seq_cst]
    %o32c = atomic_rmw.xchg.i32 %p32, 333 [seq_cst]
    %o32d, %ok32_1 = atomic_cmpxchg.i32 %p32, 333, 444 [seq_cst, acquire]
    %o32e, %ok32_2 = atomic_cmpxchg.i32 %p32, 333, 555 [seq_cst, acquire]
    %f32 = atomic_load.i32 %p32 [acquire]
    %c3a = cmp_eq.i32 %o32a, 100
    %c3b = cmp_eq.i32 %o32b, 150
    %c3c = cmp_eq.i32 %o32c, 22
    %c3d = cmp_eq.i32 %o32d, 333
    %c3e = cmp_eq.i8 %ok32_1, 1
    %c3f = cmp_eq.i32 %o32e, 444
    %c3g = cmp_eq.i8 %ok32_2, 0
    %c3h = cmp_eq.i32 %f32, 444
    %n1 = and.i8 %c3a, %c3b
    %n2 = and.i8 %c3c, %c3d
    %n3 = and.i8 %c3e, %c3f
    %n4 = and.i8 %c3g, %c3h
    %n12 = and.i8 %n1, %n2
    %n34 = and.i8 %n3, %n4
    %ok3 = and.i8 %n12, %n34
    br %ok3, t4, fail3
t4:
    ; 8B atomic RMW & CAS via IRQ-masked runtime
    %p64 = addr @g_a64
    %o64a = atomic_rmw.add.i64 %p64, 5 [seq_cst]
    %exp64a = const.i64 4294967300
    %exp64b = const.i64 4294967305
    %des64 = const.i64 8589934600
    %o64b, %ok64 = atomic_cmpxchg.i64 %p64, %exp64b, %des64 [seq_cst, acquire]
    %f64 = atomic_load.i64 %p64 [acquire]
    %c4a = cmp_eq.i64 %o64a, %exp64a
    %c4b = cmp_eq.i64 %o64b, %exp64b
    %c4c = cmp_eq.i8 %ok64, 1
    %c4d = cmp_eq.i64 %f64, %des64
    %q1 = and.i8 %c4a, %c4b
    %q2 = and.i8 %c4c, %c4d
    %ok4 = and.i8 %q1, %q2
    br %ok4, t5, fail4
t5:
    ; Switch jump tables
    %s1 = call @sw_neg(-3)
    %s2 = call @sw_neg(2)
    %s3 = call @sw_neg(7)
    %s4 = call @sw_hi(5003)
    %s5 = call @sw_hi(4999)
    %a1 = add.i32 %s1, %s2
    %a2 = add.i32 %s3, %s4
    %a3 = add.i32 %a1, %a2
    %tot = add.i32 %a3, %s5
    ; 11 + 66 + 99 + 28 + 0 = 204
    %ok5 = cmp_eq.i32 %tot, 204
    br %ok5, pass, fail5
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
pass:
    ret 0
.endproc
