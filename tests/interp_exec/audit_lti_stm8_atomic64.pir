; MODE: LIR
; EXPECT_RET: 0
; Regression: 64-bit atomic shims on 16-bit big-endian (stm8) must decode
; (vlo_hi16, vlo_lo16, vhi_hi16, vhi_lo16) without swapping 32-bit halves.
.target "stm8-unknown-elf"

.proc export @main () : i32, cc "c", nounwind
entry:
    %slot = alloca.ptr 8, align 8
    %init = const.i64 0x1122334455667788
    atomic_store.i64 %init, %slot [seq_cst]

    %v0 = atomic_load.i64 %slot [seq_cst]
    %ok0 = cmp_eq.i64 %v0, 0x1122334455667788

    %delta = const.i64 0x0000000100000002
    %old1 = atomic_rmw.add.i64 %slot, %delta [seq_cst]
    %ok1 = cmp_eq.i64 %old1, 0x1122334455667788

    %v1 = atomic_load.i64 %slot [seq_cst]
    %ok2 = cmp_eq.i64 %v1, 0x112233455566778A

    %wrong = const.i64 0x5566778A11223345
    %des1  = const.i64 0x0102030405060708
    %cf_old, %cf_ok = atomic_cmpxchg.i64 %slot, %wrong, %des1 [seq_cst, seq_cst]
    %ok3 = cmp_eq.i64 %cf_old, 0x112233455566778A
    %ok4 = cmp_eq.i8 %cf_ok, 0

    %exp2 = const.i64 0x112233455566778A
    %des2 = const.i64 0x7766554433221100
    %cs_old, %cs_ok = atomic_cmpxchg.i64 %slot, %exp2, %des2 [seq_cst, seq_cst]
    %ok5 = cmp_eq.i64 %cs_old, 0x112233455566778A
    %ok6 = cmp_eq.i8 %cs_ok, 1

    %v2 = atomic_load.i64 %slot [seq_cst]
    %ok7 = cmp_eq.i64 %v2, 0x7766554433221100

    %a0 = and.i8 %ok0, %ok1
    %a1 = and.i8 %ok2, %ok3
    %a2 = and.i8 %ok4, %ok5
    %a3 = and.i8 %ok6, %ok7
    %b0 = and.i8 %a0, %a1
    %b1 = and.i8 %a2, %a3
    %ok = and.i8 %b0, %b1
    %rc = select.i32 %ok, 0, 1
    ret %rc
.endproc
