// EXPECT: 0
// End-to-end execution test for V1-M5 i128 atomics (linked with pir_rt.c).

export func @main() -> i32 {
.entry:
    %slot = alloca i128, align 16
    %init = const.i128 100
    atomic_store.i128 %init, %slot [seq_cst]
    %l0 = atomic_load.i128 %slot [seq_cst]
    %ok0 = cmp_eq.i128 %l0, %init
    br %ok0, .s1, .fail1
.s1:
    %delta = const.i128 23
    %old1 = atomic_rmw.add.i128 %slot, %delta [seq_cst]
    %ok1 = cmp_eq.i128 %old1, 100
    br %ok1, .s2, .fail2
.s2:
    %old2 = atomic_rmw.max_u.i128 %slot, 200 [seq_cst]
    %ok2 = cmp_eq.i128 %old2, 123
    br %ok2, .s3, .fail3
.s3:
    %cur3 = atomic_load.i128 %slot [seq_cst]
    %ok3 = cmp_eq.i128 %cur3, 200
    br %ok3, .s4, .fail4
.s4:
    // Successful cmpxchg 200 -> 500
    %o4, %s4 = atomic_cmpxchg.i128 %slot, 200, 500 [seq_cst, acquire]
    %c4a = cmp_eq.i128 %o4, 200
    %c4b = cmp_eq.i8 %s4, 1
    %ok4 = and.i8 %c4a, %c4b
    br %ok4, .s5, .fail5
.s5:
    // Failed cmpxchg (expected 200, actual 500)
    %o5, %s5 = atomic_cmpxchg.i128 %slot, 200, 999 [seq_cst, acquire]
    %c5a = cmp_eq.i128 %o5, 500
    %c5b = cmp_eq.i8 %s5, 0
    %ok5 = and.i8 %c5a, %c5b
    br %ok5, .s6, .fail6
.s6:
    // atomic_rmw.xchg + sub
    %o6 = atomic_rmw.xchg.i128 %slot, 77 [seq_cst]
    %o7 = atomic_rmw.sub.i128 %slot, 7 [seq_cst]
    %cur7 = atomic_load.i128 %slot [seq_cst]
    %c6a = cmp_eq.i128 %o6, 500
    %c6b = cmp_eq.i128 %o7, 77
    %c6c = cmp_eq.i128 %cur7, 70
    %ca = and.i8 %c6a, %c6b
    %ok6 = and.i8 %ca, %c6c
    br %ok6, .done, .fail7
.done:
    ret 0
.fail1: ret 1
.fail2: ret 2
.fail3: ret 3
.fail4: ret 4
.fail5: ret 5
.fail6: ret 6
.fail7: ret 7
}
